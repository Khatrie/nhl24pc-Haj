// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native G4GPU): the native operations a G4GPU context records in place of PM4.
//
// The context slots run on the engine's job threads. Each slot that used to write packets into
// the Gnmx command buffer appends one of these records to an OpBatch instead. A batch is executed
// on the GPU thread, in command-buffer order, by an Executor (g4_exec.h). Records are plain data:
// every guest value the GPU work depends on is captured when the slot runs, exactly as the PS4
// captured it in the packet.

#pragma once

#include <array>
#include <variant>
#include <vector>

#include "g4_guest.h"

namespace Vulkan::NativeG4 {

inline constexpr u32 NumUserSgprs = 16;

/// Everything a compute dispatch needs, in register terms the fork's recompiler keys on.
struct ComputeState {
    u64 code_address{};          // COMPUTE_PGM_LO << 8 (PGM_HI is always 0, checked by Gnm)
    u32 rsrc1{};
    u32 rsrc2{};
    std::array<u32, 3> num_threads{}; // COMPUTE_NUM_THREAD_X/Y/Z raw (full | partial << 16)
    u32 dispatch_initiator{1};   // (flags & 0x18) + 1, as sceGnmDispatchDirect writes it
    bool predicated{};           // DrawCommandBuffer+0x28 bit0 (I: never set by G4GPU passes)
    std::array<u32, NumUserSgprs> user_data{};
};

/// One stage of a graphics draw (VS or PS).
struct StageState {
    u64 code_address{};
    u32 rsrc1{};
    u32 rsrc2{};
    std::array<u32, 8> extra{}; // remaining Gnmx stage registers, raw (I: order per GnmxVs/Ps)
    std::array<u32, NumUserSgprs> user_data{};
};

struct OpDispatch {
    ComputeState cs;
    std::array<u32, 3> groups{};
};

struct OpDispatchIndirect {
    ComputeState cs;
    u64 args_address{}; // the buffer's GPU address (args buffer vf 0xd0)
    u32 args_offset{};
};

/// Replaces EOP + WAIT_REG_MEM drains (0x7cfd950 / 0x7cfdea0) and ACQUIRE_MEM / EVENT_WRITE
/// cache operations (0x5bfa480). On the fork these are ordering-only: no CPU wait.
struct OpBarrier {
    enum class Kind : u8 {
        Pending,   // bits from ctx+0x60274 (Layout::BarrierBits)
        WaitIdle,  // slots 119/120/121 and auto-sync: all prior work before all later work
    };
    Kind kind{};
    u32 bits{};          // Pending: BarrierBits; WaitIdle: Gnm cache action (0x10, 0x38, 0x3b)
};

/// A GPU-side label write (EOP / RELEASE_MEM in the original). The CPU sees the value once the
/// GPU reaches this point.
struct OpWriteLabel {
    u64 address{};
    u64 value{};
    u32 bytes{8};
};

/// A GPU-side wait on a label written by another queue (slots 120-ish cross-queue waits).
struct OpWaitLabel {
    u64 address{};
    u32 reference{};
    u32 mask{0xffffffffu};
    enum class Compare : u8 { Equal, GreaterEqual } compare{Compare::Equal};
};

/// Append/consume counters (GDS dwords) around a dispatch (0x5c0a590 / 0x5c0a740).
struct OpGdsCounters {
    struct Counter {
        u32 gds_dword{};
        bool from_memory{};      // initial value from the counter buffer instead of immediate
        u32 initial{};
        u64 buffer_address{};    // counter buffer, also where the count is written back
    };
    std::vector<Counter> counters;
    bool load{};                 // true: before the dispatch; false: write back after it
};

struct OpCopyBuffer {
    u64 dst{};
    u64 src{};
    u64 bytes{};
};

/// A colour or depth clear through vkCmdClear* (replaces CMASK/HTILE fills and clear draws).
struct OpClear {
    u64 view{};              // engine render target view*, resolved on the GPU thread
    u32 rt_mask{};           // bits 0-7
    bool depth{};
    bool stencil{};
    std::array<float, 4> color{};
    float depth_value{};
    u8 stencil_value{};
};

/// Texture copy (CsMicroCode copy kernels and copyResource/copySubresourceRegion texture paths).
struct OpCopyImage {
    std::array<u32, 8> dst_tsharp{};
    std::array<u32, 8> src_tsharp{};
    std::array<s32, 3> dst_offset{};
    std::array<s32, 3> src_offset{};
    std::array<u32, 3> extent{};
    u32 src_mip{};
    u32 dst_mip{};
    u32 src_slice{};
    u32 dst_slice{};
};

/// A CsMicroCode dispatch the copy decoder could not turn into OpCopyImage: run the kernel.
using OpMicrocodeDispatch = OpDispatch;

/// Graphics draw (slots 64-71). Draft: register-level state for the fork's graphics path.
struct OpDraw {
    StageState vs;
    StageState ps;
    u64 render_target_set{};  // engine RenderTargetSet* (resolved on GPU thread, (I))
    u32 pa_su_sc_mode_cntl{};
    u32 db_depth_control{};
    u32 db_stencil_control{};
    std::array<u16, 4> viewport{};
    std::array<s32, 4> scissor{};
    bool scissor_enable{};
    std::array<u8, 0x1c * 8> blend{};
    bool independent_blend{};
    u8 stencil_ref{};
    u8 stencil_read_mask{};
    u8 stencil_write_mask{};
    u32 primitive{};          // Gnm primitive type (after table 0x952c1b8)
    u32 vertex_count{};
    u32 instance_count{1};
    bool indexed{};
    u64 index_address{};
    bool index16{};
    u32 first_index{};
    s32 vertex_offset{};
    bool indirect{};
    u64 args_address{};
    u32 args_offset{};
};

/// Context registers a native slot sets where the guest wrote SET_CONTEXT_REG packets, in guest
/// packet order. `extents` are the size hints of the NOPs that follow CB_COLORn_BASE and
/// DB_Z_INFO in those packets, which the fork keeps per target (Liverpool::last_cb_extent).
struct OpSetContextRegs {
    static constexpr u8 DepthTarget = 8;
    struct Write {
        u32 offset{}; // context register offset (0xa000-based register minus 0xa000)
        u32 value{};
    };
    struct Extent {
        u8 target{}; // colour target 0-7, or DepthTarget
        u32 raw{};
    };
    std::vector<Write> writes;
    std::vector<Extent> extents;
};

struct OpEliminateColorClear {
    std::array<u32, 16> target{};
};

using Op = std::variant<OpDispatch, OpDispatchIndirect, OpBarrier, OpWriteLabel, OpWaitLabel,
                        OpGdsCounters, OpCopyBuffer, OpClear, OpCopyImage, OpDraw,
                        OpEliminateColorClear, OpSetContextRegs>;

/// Ops recorded between two non-native packets of one command buffer. One NOP in the command
/// buffer points at the batch, so it executes exactly where the PM4 would have.
struct OpBatch {
    u64 id{};
    u32 generation{};
    u64 command_buffer{};  // dcb / ccb the batch belongs to
    u64 frame{};           // engine frame counter when the batch opened (for reclaim)
    std::vector<Op> ops;
    size_t next{};         // GPU thread: index of the next op to run (waits resume here)
};

/// NOP payload tag. Next to the fork's own 0x6875xxxx payloads in PM4CmdNop::PayloadType.
inline constexpr u32 NativeBatchPayload = 0x68750790u;
/// NOP layout: header, tag, id lo, id hi, generation.
inline constexpr u32 NativeBatchNopDwords = 5;

} // namespace Vulkan::NativeG4

// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native G4GPU): native implementations of the G4GPU context slots that used to write
// packets. Slots that only write CPU state (setters 103-108, 112/113, 56-59, 73-85, markers ...)
// keep running as the engine's own code: they write the binding block B and dirty bits, which the
// native flush below reads exactly as the guest flush did.
//
// Native here (both vtables 0xa4b1a50 graphics and 0xa4b15f0 compute):
//   114 dispatch, 115 dispatchIndirect           -> OpDispatch / OpDispatchIndirect
//   119 enableAutoSync, 120/121 waitIdle         -> OpBarrier WaitIdle (no CPU wait)
//   122 flushAllCaches, 123 barrier(flags)       -> OpBarrier Pending
//   60 decompressColor, 61 decompressDepth       -> nothing (images are not compressed in the
//                                                   fork); pending barriers are kept
//   131 setUserSrtData                           -> user SGPR shadow
// Still engine code that writes packets (a NOP batch boundary, see g4_recorder.h), each listed
// with what blocks it in README.md: 54 clear (OpClear is drafted, the render-target capture
// is not), 17/18 resets, 50/53 render targets, 64-71 draws, 31/33/132
// copies, 41 generateMips, 111 HTILE copy, 116/117 ordered append, 130 kick, 133 microcode,
// 137 MSAA resolve.

#pragma once

#include <array>
#include <vector>

#include "g4_lcue.h"
#include "g4_ops.h"

namespace Vulkan::NativeG4 {

/// Host-side state the guest kept in GPU registers: user SGPRs per stage.
struct ContextState {
    std::array<UserData, 3> user{};
};

ContextState& StateFor(u64 ctx);

/// True for the async compute context (ctx+0x18 == 2): its command buffer is gfx+0xc0.
bool IsComputeContext(u64 ctx);
/// The Gnmx command buffer this context records into (dcb gfx+0xe8 or ccb gfx+0xc0).
u64 CommandBufferOf(u64 ctx);
u64 EngineFrame();

/// Native slot bodies. Signatures follow CONTEXT_SLOTS.md section 9 (rdi = ctx).
namespace Slots {
void PS4_SYSV_ABI CopyBufferWord(u64 ctx, u64 destination, u32 offset, u64 source); // 38
void PS4_SYSV_ABI SetRenderTargets(u64 ctx, u64 set);                               // 50
void PS4_SYSV_ABI SetRenderTargetsAndUavs(u64 ctx, u64 set, u32 count, u32 first,
                                          const u64* uavs);                        // 51
void PS4_SYSV_ABI SetRenderTargetsFromDesc(u64 ctx, u64 desc);                     // 53
void PS4_SYSV_ABI Dispatch(u64 ctx, u64 name, u32 x, u32 y, u32 z);                // 114
void PS4_SYSV_ABI DispatchIndirect(u64 ctx, u64 name, u64 args_buffer, u32 offset); // 115
void PS4_SYSV_ABI EnableAutoSync(u64 ctx);                                          // 119
void PS4_SYSV_ABI WaitIdleL1(u64 ctx);                                              // 120
void PS4_SYSV_ABI WaitIdleL2(u64 ctx);                                              // 121
void PS4_SYSV_ABI FlushAllCaches(u64 ctx);                                          // 122
void PS4_SYSV_ABI Barrier(u64 ctx, u32 flags);                                      // 123
void PS4_SYSV_ABI DecompressColor(u64 ctx, u64 view);                               // 60
void PS4_SYSV_ABI DecompressDepth(u64 ctx, u64 view);                               // 61
void PS4_SYSV_ABI SetUserSrtData(u64 ctx, u32 gnm_stage, u64 data, u32 dwords);     // 131
} // namespace Slots

/// Native compute flush (0x5c0a4e0 + 0x5c0a590 + 0x7c89cb0): resolves pending barriers,
/// samplers, SRVs, UAVs, constants and append counters into the LCUE table, commits it, and
/// returns the ComputeState for the dispatch. Exposed for tests.
bool FlushCompute(u64 ctx, ComputeState& out, OpGdsCounters& counters_load);

/// Records the pending-barrier bits at ctx+0x60274 (and clears them), like 0x5bfa480.
void FlushPendingBarriers(u64 ctx);

/// Native ops appended so far per slot (bring-up coverage report).
struct SlotCounters {
    u64 dispatch{}, dispatch_indirect{}, barrier{}, wait_idle{}, decompress_skipped{}, user_srt{},
        record_failed{}, tracker_added{}, srv_decompress{}, srv_color{}, srv_depth{},
        copy_buffer_word{}, render_targets{}, rt_verified{}, rt_mismatched{}, rt_verify_skipped{};
    /// First render target verify mismatch: write index, guest {reg, value}, native {reg, value}.
    std::array<u32, 5> rt_first_mismatch{};
};
SlotCounters GetSlotCounters();

/// NHLPORT_G4_VERIFY_RT: mismatches per kind, and the guest packets and native writes of the
/// first one.
struct RenderTargetVerifyDump {
    enum Kind : u32 { Length, Value, Extent, State, Kinds };
    std::array<u64, Kinds> by_kind{};
    bool captured{};
    u32 kind{};
    std::vector<u32> guest_packets;
    std::vector<OpSetContextRegs::Write> native_writes;
};
RenderTargetVerifyDump GetRenderTargetVerifyDump();

} // namespace Vulkan::NativeG4

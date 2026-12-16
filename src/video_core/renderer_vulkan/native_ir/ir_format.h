// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native IR, Stage 4): the RenderCore2 IR record format, as read from
// Engine.Render.Core2.PlatformPs4.prx (see nhl24-zero-emu/DRAW_COMMANDS.md) and checked against
// run 7 of the tracer (native/STAGE4_COMMAND_STREAM.md).
//
// A record is `u8 op`, `u16 recordSize` at +1, payload from +3. Records are packed and
// unaligned, so every field is read with memcpy. Offsets below are the spec's `rec+N`.
//
// Confidence follows the spec: C = read in the PRX code, T = seen in a trace, I = inferred.

#pragma once

#include <algorithm>
#include <array>
#include <cstring>

#include "common/types.h"

namespace Vulkan::NativeIr {

enum class Op : u8 {
    Nop = 0,
    End = 1,
    BeginRenderPass = 2,
    EndRenderPass = 3,
    DrawInstanced = 4,
    DrawIndirect = 5,
    DrawIndexedInstanced = 6,
    DrawIndexedIndirect = 7,
    Dispatch = 8,
    DispatchIndirect = 9,
    Marker = 10,
    DebugFeature = 11,
    CallCommandList = 12,
    CallPlatformCommandList = 13,
    MoveResource = 14,
    DiscardResource = 15,
    GenerateMipmaps = 16,
    CopyResource = 17,
    CopySubresource = 18,
    UpdateSubresource = 19,
    ResolveSubresource = 20,
    BlendFactor = 21,
    StencilRef = 22,
    Viewports = 23,
    Scissors = 24,
    RasterizerState = 25,
    DepthStencilState = 26,
    BlendState = 27,
    SampleMask = 28,
    VertexBufferViews = 29,
    VertexBufferViewDescs = 30,
    VertexBufferTable = 31,
    IndexBufferView = 32,
    IndexBufferViewDesc = 33,
    Pipeline = 34,
    GraphicsLocalConstants = 35,
    GraphicsLocalTables = 36,
    GraphicsPermTables = 37,
    ComputeLocalConstants = 38,
    ComputeLocalTables = 39,
    ComputePermTables = 40,
    ResourceTransition = 41,
    ResourceAliasingBarrier = 42,
    Fence = 43,
    ClearUav = 44,
    ClearCounter = 45,
    Op46 = 46,
    DepthBounds = 47,
    LocalShaderTable = 48,
    DispatchRays = 49,
    BuildAccelerationStructure = 50,
    PostBuildASInfo = 51,
    CopyAS = 52,
    Query = 53,
    ResolveQueryHeap = 54,
};
constexpr u32 NumOps = 55;

/// Record sizes the PS4 handlers step by (spec section 3; 0 = variable or not stepped by the
/// handler). Used only to check recordSize once per op; the walker always steps by recordSize.
constexpr std::array<u16, NumOps> FixedRecordSize = {
    0,   0,    0x11c, 0x13, 0x14, 0x14, 0x18, 0x14, 0x9,  0x13, // 0-9
    0,   0,    0x13,  0,    0x3,  0,    0,    0x13, 0x48, 0x6b, // 10-19
    0x3, 0x13, 0x4,   0,    0,    0xb,  0xa,  0,    0x4,  0,    // 20-29
    0,   0,    0xb,   0x1b, 0xc,  0,    0,    0,    0,    0,    // 30-39
    0,   0,    0,     0x15, 0xf,  0xf,  0x43, 0xb,  0,    0,    // 40-49
    0,   0,    0,     0x11, 0x1f,                               // 50-54
};

/// Unaligned little-endian read of a record or guest-memory field.
template <typename T>
[[nodiscard]] inline T Rd(const u8* p, u32 off) noexcept {
    T v;
    std::memcpy(&v, p + off, sizeof(T));
    return v;
}

/// Reads a field of a guest object (guest addresses are host addresses in this fork).
template <typename T>
[[nodiscard]] inline T RdGuest(u64 guest_ptr, u32 off) noexcept {
    return Rd<T>(reinterpret_cast<const u8*>(guest_ptr), off);
}

[[nodiscard]] inline Op RecOp(const u8* rec) noexcept {
    return static_cast<Op>(rec[0]);
}
[[nodiscard]] inline u16 RecSize(const u8* rec) noexcept {
    return Rd<u16>(rec, 1);
}

// ---------------------------------------------------------------------------------------------
// Command list containers (NATIVE_MODULE_DESIGN 3.6, C)
// ---------------------------------------------------------------------------------------------

/// A command list is a chain of chunks {u8* begin +0, u32 size +8, next chunk +0x10}.
struct ChunkView {
    static constexpr u32 OffBegin = 0x0;
    static constexpr u32 OffSize = 0x8;
    static constexpr u32 OffNext = 0x10;
};

/// CallCommandList, op 12, 0x13 bytes (C, PRX thunk 0x647f0 -> 0x33310): +3 is a zero u64,
/// +0xb is the called command list object, and its node chain starts at [list+0xb8]. Each node
/// is {record pointer +0, next +0x10}; the records of each node run until End.
/// DRAW_COMMANDS.md 5.14 says "+3 u64 list"; the thunk and the eboot writer (0x5bfc390,
/// OP13_PRODUCERS.md) both use +0xb, so +0xb is used here.
struct CallNodeView {
    static constexpr u32 OffRecords = 0x0;
    static constexpr u32 OffNext = 0x10;
};
constexpr u32 CallListOffset = 0xb;
constexpr u32 CallListFirstNode = 0xb8;
inline u64 DecodeCallCommandListHead(const u8* r) noexcept {
    const u64 list = Rd<u64>(r, CallListOffset);
    return list ? RdGuest<u64>(list, CallListFirstNode) : 0;
}

// ---------------------------------------------------------------------------------------------
// Decoded records. Each Decode* reads exactly the fields the spec lists for that op.
// ---------------------------------------------------------------------------------------------

/// BeginRenderPass, op 2, 0x11c bytes (C; spec 5.1).
struct BeginRenderPassRec {
    u8 color_count;             // +0xf
    bool full_viewport;         // +0x10
    bool full_scissor;          // +0x11
    std::array<u64, 8> color;   // +0x13, guest pointers to 0x40-byte CB register blocks
    u64 extra_color;            // +0x4b, special mode only
    u64 depth;                  // +0x53, guest pointer to a 0x34-byte DB register block
    std::array<u8, 8> rt_flags; // +0x5b, bit0 = clear
    u16 ds_clear_flags;         // +0x63
    std::array<std::array<u32, 4>, 8> clear_color; // +0x67, raw 16-byte clear values
    f32 clear_depth;                               // +0xe7
    u8 clear_stencil;                              // +0xeb
    std::array<u8, 3> special;                     // +0xff..+0x101 (T: always 0 in run 7)
    u32 sample_mode;                               // +0x103 (T: 0xff low byte every time in run 7)
    bool depth_bounds;                             // +0x11b
};

inline BeginRenderPassRec DecodeBeginRenderPass(const u8* r) noexcept {
    BeginRenderPassRec b{};
    b.color_count = r[0xf];
    b.full_viewport = r[0x10] != 0;
    b.full_scissor = r[0x11] != 0;
    for (u32 i = 0; i < 8; ++i) {
        b.color[i] = Rd<u64>(r, 0x13 + 8 * i);
        b.rt_flags[i] = r[0x5b + i];
        for (u32 c = 0; c < 4; ++c) {
            b.clear_color[i][c] = Rd<u32>(r, 0x67 + 16 * i + 4 * c);
        }
    }
    b.extra_color = Rd<u64>(r, 0x4b);
    b.depth = Rd<u64>(r, 0x53);
    b.ds_clear_flags = Rd<u16>(r, 0x63);
    b.clear_depth = Rd<f32>(r, 0xe7);
    b.clear_stencil = r[0xeb];
    b.special = {r[0xff], r[0x100], r[0x101]};
    b.sample_mode = Rd<u32>(r, 0x103);
    b.depth_bounds = r[0x11b] != 0;
    return b;
}

/// BeginRenderPassRec::ds_clear_flags is two byte flags (C, 0x33fb7 masks the u16 with 0x0101):
/// +0x63 bit 0 and +0x64 bit 0. Which byte is depth and which is stencil is inferred (I) from the
/// order of the clear paths in 0x33720 (depth value +0xe7 is used before stencil value +0xeb).
/// TODO(dump 4 extension): log +0x63/+0x64 with the depth view's stencil format to confirm.
constexpr u16 DsClearDepth = 0x0001;
constexpr u16 DsClearStencil = 0x0100;

/// Draw records, ops 4 and 6 (C, T: prim is 4 in all 2.83M draws of run 7).
struct DrawRec {
    u8 prim;
    u32 count; // vertexCount or indexCount
    u32 instance_count;
    u32 first;       // startVertex or startIndex
    s32 base_vertex; // indexed only
    u32 first_instance;
};

inline DrawRec DecodeDrawInstanced(const u8* r) noexcept {
    return {r[3], Rd<u32>(r, 4), Rd<u32>(r, 8), Rd<u32>(r, 0xc), 0, Rd<u32>(r, 0x10)};
}

inline DrawRec DecodeDrawIndexedInstanced(const u8* r) noexcept {
    return {
        r[3], Rd<u32>(r, 4), Rd<u32>(r, 8), Rd<u32>(r, 0xc), Rd<s32>(r, 0x10), Rd<u32>(r, 0x14)};
}

/// IndexBufferView, op 32 (C). bit 0 = 32-bit, bits 2-39 = address, bits 40-63 = index count.
struct IndexBufferRec {
    u64 address;
    u32 size_bytes;
    bool is_32bit;
};

inline IndexBufferRec DecodeIndexBufferView(const u8* r) noexcept {
    const u64 packed = Rd<u64>(r, 3);
    const bool is32 = (packed & 1) != 0;
    const u64 count = packed >> 40;
    return {packed & 0xfffffffffcull, static_cast<u32>(count << (is32 ? 2 : 1)), is32};
}

/// IndexBufferViewDesc, op 33 (C): +3 resource, +0xb offset, +0x13 size bytes, +0x17 format.
struct IndexBufferDescRec {
    u64 resource;
    u64 offset;
    u32 size_bytes;
    u32 format; // 2 = 16-bit, anything else 32-bit
};

inline IndexBufferDescRec DecodeIndexBufferViewDesc(const u8* r) noexcept {
    return {Rd<u64>(r, 3), Rd<u64>(r, 0xb), Rd<u32>(r, 0x13), Rd<u32>(r, 0x17)};
}

/// A PS4 buffer resource object: [res+0x108] = GPU address, [res+0x20] == 1 for buffers,
/// [res+0xc] = size in bytes, [res+0xf8] = counter base (C, spec 5.4 / 5.8).
struct Rc2Resource {
    static constexpr u32 OffKind = 0x20;
    static constexpr u32 OffSize = 0xc;
    static constexpr u32 OffGpuAddress = 0x108;
    static constexpr u32 OffCounterBase = 0xf8;
};

/// RC2 pipeline object fields the draw path reads (C, spec section 4).
struct Rc2Pipeline {
    static constexpr u32 OffType = 0xd; // 1/2 graphics, 3 compute
    static constexpr u32 OffVertexTableSgpr = 0x90;
    static constexpr u32 OffTessellation = 0x91; // 0xff = none
    static constexpr u32 OffGdsSlot = 0x126;     // 0xff = no GDS counters
};

/// The VS and PS register blocks of an RC2 graphics pipeline, in Gnm stage-register order.
struct Rc2VsRegs {
    u32 pgm_lo;
    u32 pgm_hi;
    u32 rsrc1;
    u32 rsrc2;
    u32 vs_out_config;
    u32 pos_format;
    u32 vs_out_cntl;
};
struct Rc2PsRegs {
    u32 pgm_lo;
    u32 pgm_hi;
    u32 rsrc1;
    u32 rsrc2;
    u32 z_format;
    u32 col_format;
    u32 input_ena;
    u32 input_addr;
    u32 in_control;
    u32 baryc_cntl;
    u32 db_shader_control;
    u32 cb_shader_mask;
};
constexpr u32 Rc2PipelineVsRegs = 0xa8;
constexpr u32 Rc2PipelinePsRegs = 0xe0;
inline Rc2VsRegs DecodePipelineVs(u64 pipeline) noexcept {
    return RdGuest<Rc2VsRegs>(pipeline, Rc2PipelineVsRegs);
}
inline Rc2PsRegs DecodePipelinePs(u64 pipeline) noexcept {
    return RdGuest<Rc2PsRegs>(pipeline, Rc2PipelinePsRegs);
}

/// One vertex stream as the IR describes it, before address translation.
struct VertexStreamRec {
    u64 address;
    u32 stride;
    u32 size_bytes;
};

/// VertexBufferViews, op 29 (C, handler 0x64af0): u64 pointers from +4, indexed by input slot,
/// each to a prebuilt 16-byte V#. The handler adds the attribute's byte offset to qword 0 and
/// ORs the pipeline's per-attribute word into dword 3 (destination select / format), so the
/// stride is the V#'s own (dword1 bits 16-29). DRAW_COMMANDS.md called that word "likely
/// stride"; 0x64af0 shows it is dword 3.
inline VertexStreamRec DecodeVertexBufferView(u64 view) noexcept {
    const u32 w0 = RdGuest<u32>(view, 0);
    const u32 w1 = RdGuest<u32>(view, 4);
    const u32 num_records = RdGuest<u32>(view, 8);
    const u32 stride = (w1 >> 16) & 0x3fff;
    const u64 base = u64(w0) | (u64(w1 & 0xfff) << 32);
    return {base, stride, stride ? num_records * stride : num_records};
}
inline u32 VertexBufferViewCount(u16 rec_size) noexcept {
    return rec_size > 4 ? (rec_size - 4u) / 8u : 0u;
}

/// VertexBufferViewDescs, op 30 (C, handler 0x64be0; T: byte 3 = 1-9 streams in run 7).
/// 24-byte descriptors from +4, indexed by input slot:
///   +0 u64 resource (may be null), +8 u64 offset (plus [resource+0x108] when set),
///   +0x10 u32 size in bytes, +0x14 u32 stride.
constexpr u32 VbDescOffset = 4;
constexpr u32 VbDescStride = 24;
inline VertexStreamRec DecodeVertexBufferDesc(const u8* r, u32 slot) noexcept {
    const u8* d = r + VbDescOffset + VbDescStride * slot;
    const u64 resource = Rd<u64>(d, 0);
    u64 address = Rd<u64>(d, 8);
    if (resource) {
        address += RdGuest<u64>(resource, 0x108);
    }
    return {address, Rd<u32>(d, 0x14), Rd<u32>(d, 0x10)};
}

/// VertexBufferTable, op 31 (C): +3 table object, [obj+0x48] = prebuilt V# table address.
/// Not seen in run 7.
inline u64 DecodeVertexBufferTable(const u8* r) noexcept {
    const u64 obj = Rd<u64>(r, 3);
    return obj ? RdGuest<u64>(obj, 0x48) : 0;
}

/// The vertex fetch table RC2 builds for ops 29 and 30 (handlers 0x64af0, 0x64be0): one V# per
/// attribute of the bound pipeline's vertex layout (pipeline+0x208: u64 attribute array of
/// 32-byte entries, u64 count), combined with the pipeline's slot table at +0x68 (12-byte
/// entries: u32 stream, u32 byte offset, u32 word3 bits).
constexpr u32 MaxVertexAttributes = 32;
using VertexSharp = std::array<u32, 4>;

/// Word 3 source bits by DXGI format (table at PRX 0x71b94, index format - 1).
constexpr std::array<u32, 99> VertexFormatWords = {
    0xfac70e, 0xfac70e, 0xfac40e, 0xfac50e, 0x3ac70d, 0x3ac70d, 0x1ac40d, 0x1ac50d, 0xfac70c,
    0xfac70c, 0xfac00c, 0xfac40c, 0xfac10c, 0xfac50c, 0x22c70b, 0x22c70b, 0x2c40b,  0x2c50b,
    0x0,      0x0,      0x0,      0x0,      0x0,      0xfac009, 0xfac409, 0x3ac706, 0x0,
    0xfac00a, 0xfac90a, 0xfac40a, 0xfac10a, 0xfac50a, 0x22c705, 0x22c705, 0x22c005, 0x2c405,
    0x22c105, 0x2c505,  0x204704, 0x204704, 0x204704, 0x4404,   0x4504,   0x0,      0x0,
    0x0,      0x0,      0x0,      0x22c003, 0x2c403,  0x22c103, 0x2c503,  0x204702, 0x204702,
    0x204002, 0x204002, 0x4402,   0x204102, 0x4502,   0x0,      0x204001, 0x4401,   0x204101,
    0x4501,   0x800001, 0x20403b, 0x3ac722, 0x0,      0x0,      0x0,      0xfac023, 0xfac923,
    0x0,      0xfac024, 0xfac924, 0x0,      0xfac025, 0xfac925, 0x0,      0x204026, 0x204126,
    0x0,      0x22c027, 0x22c127, 0x32e010, 0xf2e011, 0xf2e00a, 0x32e00a, 0x0,      0x0,
    0xf2e90a, 0xf2e00a, 0x32e90a, 0x3ac028, 0x3ac028, 0x3ac128, 0x0,      0xfac029, 0xfac929,
};

inline VertexSharp MakeVertexSharp(u64 address, u32 stride, u32 num_records, u32 format) noexcept {
    u32 swizzle_bits = 0;
    if (!(format & 0x800)) {
        const u32 c = format & 0xff;
        if (c - 1 <= 0xd) {
            const u32 bits = (c & 0xf) << 15;
            if ((format & 0xf00) == 0x700 || (c & 0xfe) != 6) {
                swizzle_bits = bits;
            }
        }
    }
    return {static_cast<u32>(address),
            static_cast<u32>((address >> 32) & 0xfff) | ((stride << 16) & 0x3fff0000), num_records,
            ((format >> 12) & 0xfff) | ((format << 4) & 0x7000) | swizzle_bits | 0x20000000};
}

inline u32 BuildVertexTable(const u8* r, u64 pipeline,
                            std::array<VertexSharp, MaxVertexAttributes>& out) noexcept {
    const u64 attributes = RdGuest<u64>(pipeline, 0x208);
    const u32 count = std::min<u32>(RdGuest<u32>(pipeline, 0x210), MaxVertexAttributes);
    const u64 slots = RdGuest<u64>(pipeline, 0x68);
    for (u32 i = 0; i < count; ++i) {
        const u64 slot = slots + 12 * i;
        const u32 offset = RdGuest<u32>(slot, 4);
        const u32 word = RdGuest<u32>(slot, 8);
        if (r[0] == static_cast<u8>(Op::VertexBufferViews)) {
            const u64 view = Rd<u64>(r, 4 + 8 * RdGuest<u32>(slot, 0));
            const u64 q0 = RdGuest<u64>(view, 0) + offset;
            const u64 q1 = RdGuest<u64>(view, 8) | (u64{word} << 32);
            out[i] = {static_cast<u32>(q0), static_cast<u32>(q0 >> 32), static_cast<u32>(q1),
                      static_cast<u32>(q1 >> 32)};
            continue;
        }
        const u64 attribute = attributes + 32 * i;
        const u32 desc = 4 + VbDescStride * RdGuest<u32>(attribute, 0x10);
        const u64 resource = Rd<u64>(r, desc);
        u64 address = Rd<u64>(r, desc + 8);
        const u32 size = Rd<u32>(r, desc + 0x10);
        const u32 stride = Rd<u32>(r, desc + 0x14);
        if (resource) {
            address += RdGuest<u64>(resource, 0x108);
        }
        const u8 dxgi = RdGuest<u8>(attribute, 0xc);
        const u32 format = dxgi - 1u < VertexFormatWords.size() ? VertexFormatWords[dxgi - 1] : 0;
        VertexSharp v = MakeVertexSharp(address, stride, stride ? size / stride : 0, format);
        v[0] += offset;
        v[3] |= word;
        out[i] = v;
    }
    return count;
}

/// Ops 35-40 (STAGE3_LAYOUTS_v2 section 2, C): +3 count, +4 first range, +5 u64 values.
struct BindRangesRec {
    u8 count;
    u8 first;
    const u8* values; // unaligned u64[count]
};

inline BindRangesRec DecodeBindRanges(const u8* r) noexcept {
    return {r[3], r[4], r + 5};
}

/// Viewports op 23 / Scissors op 24: only the first entry is used (C, T: always one).
struct ViewportRec {
    f32 x, y, w, h, min_z, max_z;
};
inline ViewportRec DecodeViewport(const u8* r) noexcept {
    return {Rd<f32>(r, 3),   Rd<f32>(r, 7),    Rd<f32>(r, 0xb),
            Rd<f32>(r, 0xf), Rd<f32>(r, 0x13), Rd<f32>(r, 0x17)};
}
struct ScissorRec {
    s32 left, top, right, bottom;
};
inline ScissorRec DecodeScissor(const u8* r) noexcept {
    return {Rd<s32>(r, 3), Rd<s32>(r, 7), Rd<s32>(r, 0xb), Rd<s32>(r, 0xf)};
}

/// RasterizerState, op 25 (C).
struct RasterizerRec {
    f32 slope_scale;
    s16 depth_bias;
    u8 flags; // bit0 wireframe, bits1-2 cull, bit3 front CCW, bit4 depth clip on
};
inline RasterizerRec DecodeRasterizer(const u8* r) noexcept {
    return {Rd<f32>(r, 3), Rd<s16>(r, 7), r[0xa]};
}

/// DepthStencilState, op 26 (C).
struct DepthStencilRec {
    u8 flags; // bit0 depth test, bit1 depth write, bit2 stencil, bits3-5 compare
    u8 read_mask;
    u8 write_mask;
    u16 front; // bits 0-2 fail, 3-5 depth fail, 8-10 pass, 11-13 compare
    u16 back;
};
inline DepthStencilRec DecodeDepthStencil(const u8* r) noexcept {
    return {r[3], r[4], r[5], Rd<u16>(r, 6), Rd<u16>(r, 8)};
}

/// BlendState, op 27 (C): +3 flags (0x40 independent), 5-byte entries from +4.
constexpr u8 BlendIndependentFlag = 0x40;
struct BlendEntryRec {
    u32 bits;
    u8 write_mask;
};
inline u32 BlendEntryCount(u16 rec_size) noexcept {
    return rec_size > 4 ? (rec_size - 4u) / 5u : 0u;
}
inline BlendEntryRec DecodeBlendEntry(const u8* r, u32 i) noexcept {
    return {Rd<u32>(r, 4 + 5 * i), r[4 + 5 * i + 4]};
}

/// One entry of a ResourceTransition record (spec 5.9).
struct TransitionEntry {
    u16 flags;
    u16 before;
    u16 after;
    std::array<u8, 8> range;
    u64 resource;
};

/// ResourceTransition, op 41 (C, handler 0x2fd50): +0xb u8 count, then 22-byte entries from
/// +0xc: +0 u16 flags, +2 u16 before, +4 u16 after, +6 8 bytes range, +0xe u64 resource.
/// Checked in 0x2fd50 (entry index * 22, flags at +0xc, before +0xe, after +0x10, resource
/// +0x1a), so DRAW_COMMANDS.md is right. Run 7's notes read the same 34 bytes one byte off
/// ("+0x1b a second object"); a one-entry record is 0xc + 22 = 34 bytes, which fits the code.
/// 0x2fd50 also treats a state with bit 0x1 or 0x2 as 0x8 (unordered access).
constexpr u32 TransitionCountOffset = 0xb;
constexpr u32 TransitionFirstEntry = 0xc;
constexpr u32 TransitionEntrySize = 22;
inline u32 TransitionCount(const u8* r, u16 rec_size) noexcept {
    const u32 by_size = rec_size > TransitionFirstEntry
                            ? (rec_size - TransitionFirstEntry) / TransitionEntrySize
                            : 0u;
    const u32 declared = r[TransitionCountOffset];
    return declared < by_size ? declared : by_size;
}
inline TransitionEntry DecodeTransition(const u8* r, u32 i) noexcept {
    const u8* e = r + TransitionFirstEntry + TransitionEntrySize * i;
    TransitionEntry t{};
    t.flags = Rd<u16>(e, 0);
    t.before = Rd<u16>(e, 2);
    t.after = Rd<u16>(e, 4);
    std::memcpy(t.range.data(), e + 6, 8);
    t.resource = Rd<u64>(e, 0xe);
    return t;
}
/// Entry kind = low nibble of flags: 1 texture, 9 ignored, others buffer or null (I).
constexpr u16 TransitionKindTexture = 1;
constexpr u16 TransitionKindIgnored = 9;

/// CopyResource, op 17 (C): +3 dst, +0xb src.
struct CopyResourceRec {
    u64 dst;
    u64 src;
};
inline CopyResourceRec DecodeCopyResource(const u8* r) noexcept {
    return {Rd<u64>(r, 3), Rd<u64>(r, 0xb)};
}

/// CopySubresource, op 18 (C for fields read, I for names).
struct CopySubresourceRec {
    u64 dst;
    u64 dst_sub;
    u64 src;
    u64 src_sub;
    std::array<u32, 3> dst_xyz;
    std::array<u32, 6> src_box; // left, top, front, right, bottom, back
    bool box_valid;
};
inline CopySubresourceRec DecodeCopySubresource(const u8* r) noexcept {
    CopySubresourceRec c{};
    c.dst = Rd<u64>(r, 3);
    c.dst_sub = Rd<u64>(r, 0xb);
    c.src = Rd<u64>(r, 0x13);
    c.src_sub = Rd<u64>(r, 0x1b);
    for (u32 i = 0; i < 3; ++i) {
        c.dst_xyz[i] = Rd<u32>(r, 0x23 + 4 * i);
    }
    for (u32 i = 0; i < 6; ++i) {
        c.src_box[i] = Rd<u32>(r, 0x2f + 4 * i);
    }
    c.box_valid = r[0x47] != 0;
    return c;
}

/// UpdateSubresource, op 19 (partly C). Not seen in run 7.
struct UpdateSubresourceRec {
    u64 dst;
    u32 subresource;
    std::array<u32, 6> box;
    u64 src_address;
    u64 src_offset;
    u64 src_pitch;
};
inline UpdateSubresourceRec DecodeUpdateSubresource(const u8* r) noexcept {
    UpdateSubresourceRec u{};
    u.dst = Rd<u64>(r, 3);
    u.subresource = Rd<u32>(r, 0xb);
    for (u32 i = 0; i < 6; ++i) {
        u.box[i] = Rd<u32>(r, 0x13 + 4 * i);
    }
    u.src_address = Rd<u64>(r, 0x2b);
    u.src_offset = Rd<u64>(r, 0x43);
    u.src_pitch = Rd<u64>(r, 0x5b);
    return u;
}

/// Marker, op 10 (C): +3 phase, +4 kind, +6 encoding, CPU timestamp written to +0xf when phase
/// is 0, string at +0x27 for kind 1.
constexpr u32 MarkerTimestampOffset = 0xf;
constexpr u32 MarkerStringOffset = 0x27;

/// The pipeline's ApplyResourceMeta program (pipeline+0x60 .. +0x68, run 6: 64 of 64 parse).
/// Per draw it yields the user-SGPR packets of every stage and the flattened table behind them.
struct ResourceMetaProgram {
    u64 base = 0;
    u32 template_dwords = 0;
    u32 range_patches = 0;
    u32 table_patches = 0;
    u32 cb_sharps = 0;
    u32 desc_copies = 0;
    u32 fixed_descs = 0;
    u32 total_dwords = 0;
    u32 table_bytes = 0;

    u64 Template() const {
        return base + 0xc;
    }
    u64 RangePatches() const {
        return Template() + 4 * template_dwords;
    }
    u64 TablePatches() const {
        return RangePatches() + range_patches;
    }
    u64 CbSharps() const {
        return TablePatches() + table_patches;
    }
};

inline bool DecodeResourceMeta(u64 pipeline, ResourceMetaProgram& p) noexcept {
    p.base = RdGuest<u64>(pipeline, 0x60);
    if (!p.base) {
        return false;
    }
    p.template_dwords = RdGuest<u8>(p.base, 0);
    p.range_patches = RdGuest<u8>(p.base, 1);
    p.table_patches = RdGuest<u8>(p.base, 2);
    p.cb_sharps = RdGuest<u8>(p.base, 3);
    p.desc_copies = RdGuest<u8>(p.base, 4);
    p.fixed_descs = RdGuest<u8>(p.base, 5);
    p.total_dwords = RdGuest<u16>(p.base, 8);
    p.table_bytes = RdGuest<u16>(p.base, 0xa);
    return p.total_dwords >= p.template_dwords;
}

/// LocalConstants range value (ops 35 and 38): address bits 4-47, size in dwords bits 48-63.
inline u64 ConstantRangeAddress(u64 range) noexcept {
    return range & 0xfffffffffff0ull;
}
inline u32 ConstantRangeBytes(u64 range) noexcept {
    return static_cast<u32>(range >> 46) & ~3u;
}

/// Constant buffer V# from an op 35 range value (0x50500).
inline std::array<u32, 4> MakeConstantSharp(u64 range) noexcept {
    const u64 address = ConstantRangeAddress(range);
    const u32 size_bytes = ConstantRangeBytes(range);
    constexpr u32 Stride = 16;
    return {static_cast<u32>(address), static_cast<u32>(address >> 32) | (Stride << 16),
            size_bytes / Stride, 0x20077fac};
}

/// Writes the patched template and the table into `block` (total_dwords long). `table_address`
/// is where block[template_dwords] will live for the GPU.
inline void ApplyResourceMeta(const ResourceMetaProgram& p, const u64* shadow, u32* block,
                              u64 table_address) noexcept {
    for (u32 i = 0; i < p.total_dwords; ++i) {
        block[i] = i < p.template_dwords ? RdGuest<u32>(p.Template(), 4 * i) : 0;
    }
    const auto patch = [&](u32 dword, u64 value) { std::memcpy(block + dword, &value, 8); };
    const auto read = [&](u32 dword) {
        u64 value;
        std::memcpy(&value, block + dword, 8);
        return value;
    };
    for (u32 i = 0; i < p.range_patches; ++i) {
        const u32 a = RdGuest<u8>(p.RangePatches(), i);
        const u64 q = read(a);
        patch(a, shadow[q & 0xff] + (q >> 8));
    }
    for (u32 i = 0; i < p.table_patches; ++i) {
        const u32 b = RdGuest<u8>(p.TablePatches(), i);
        patch(b, read(b) + table_address);
    }
    for (u32 i = 0; i < p.cb_sharps; ++i) {
        const u16 off = RdGuest<u16>(p.CbSharps(), 4 * i);
        const u8 range = RdGuest<u8>(p.CbSharps(), 4 * i + 2);
        const auto sharp = MakeConstantSharp(shadow[range]);
        std::memcpy(block + p.template_dwords + off, sharp.data(), sizeof(sharp));
    }
}

/// Op 34: +4 u64 Pipeline* (C).
inline u64 DecodePipeline(const u8* r) noexcept {
    return Rd<u64>(r, 4);
}

} // namespace Vulkan::NativeIr

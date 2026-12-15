// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native G4GPU): object layouts read from eboot 1.00 (image base 0).
// Source: g4gpu_native/analysis/CONTEXT_SLOTS.md and FRAME_RESOURCES.md. Every value is marked
// (C) = read in the code, or (I) = inferred and needing a live check (README, tracer checks).

#pragma once

#include "g4_guest.h"

namespace Vulkan::NativeG4::Layout {

// --- eboot addresses (C) ----------------------------------------------------------------------
inline constexpr u64 GfxContextVtable = 0xa4b1a50;     // 138 slots
inline constexpr u64 ComputeContextVtable = 0xa4b15f0; // same slot meanings, async ring
inline constexpr u32 ContextSlots = 138;
inline constexpr u64 EngineGlobals = 0xbb001a8;        // [x]+0x70c = frame counter
inline constexpr u32 EngineFrameCounter = 0x70c;
inline constexpr u64 ShaderDatabase = 0xba155a8;       // Ps4ShaderProgramDatabase*
inline constexpr u64 SrvTextureClassRange = 0xa974cf0; // u16 first, u16 last (texture views)
inline constexpr u64 UavBufferClassRange = 0xa974e70;  // u16 first, u16 last (buffer UAVs)
inline constexpr u64 CopyConstantsToTransient = 0x5c0b0d0; // (out*, device, size, src): CPU only
// Per-frame resource tracker (C: 0x5bf3560, called from the SRV flushes 0x5c0ab80 / 0x5c17180):
// (tracker = ctx+0x60280, resource - 0x10) -> u32 tracker slot. AddRef (vf 0x18) on the
// resource, appends it to the tracker list and two 4+4n-byte state records. CPU only: grows
// through 0x5bf38b0 / 0xde2f80 (allocators, memmove). Slot 130 (0x5bf9900) releases the list.
inline constexpr u64 TrackerAdd = 0x5bf3560;
inline constexpr u64 EngineToGnmStage = 0x952c1e0;     // u8[5], index engineStage-1, default 2

// --- G4GPU context object (ctx = this) (C) ----------------------------------------------------
namespace Ctx {
inline constexpr u32 Type = 0x18;                // 2 = compute/async context
inline constexpr u32 CbSizeBase = 0x28;          // + engineStage*4
inline constexpr u32 CbStagingBase = 0x40;       // + gnmStage*0x10000 (VS 0x40, PS 0x10040, CS 0x50040)
inline constexpr u32 CbStagingStride = 0x10000;
inline constexpr u32 CsCbStaging = 0x50040;     // CS constants source (C: 0x5c0a4e0)
inline constexpr u32 VsProgram = 0x60048;
inline constexpr u32 PsProgram = 0x60050;
inline constexpr u32 Gfx = 0x60070;              // Gnmx GfxContext*
inline constexpr u32 Device = 0x60088;
inline constexpr u32 Binding = 0x60090;          // binding block B*
inline constexpr u32 DispatchCounter = 0x6009c;
inline constexpr u32 AutoSyncDisabled = 0x600a4; // byte: 0 = full GPU wait after each dispatch
inline constexpr u32 AaFragmentsLog2 = 0x600a5;  // s8: MSAA setup last written (C: 0x5c0d870)
inline constexpr u32 CsProgram = 0x600b0;
inline constexpr u32 PsProgramCached = 0x600c0;
inline constexpr u32 VsProgramCached = 0x600c8;
inline constexpr u32 PendingBarriers = 0x60274;  // u32, consumed by 0x5bfa480
inline constexpr u32 Tracker = 0x60280;          // resource tracker object (0x5bf3560 this)
inline constexpr u32 TrackerIndex = 0x60288;     // u32 per-context tracker number n
inline constexpr u32 TrackerEntryRecords = 0x60ab8; // u64* [slot] -> record (state at first use)
inline constexpr u32 TrackerStateRecords = 0x612e0; // u64* [slot] -> record (current state)
} // namespace Ctx

// --- Gnmx GfxContext (gfx = [ctx+0x60070]) (C) -------------------------------------------------
namespace Gfx {
inline constexpr u32 ComputeCb = 0xc0;  // ComputeCommandBuffer (compute ctx)
inline constexpr u32 DrawCb = 0xe8;     // DrawCommandBuffer (graphics ctx)
inline constexpr u32 Cue = 0x128;       // LCUE
} // namespace Gfx

// --- Gnm command buffer (dcb / ccb) (C, from 0x74d5d70 / 0x74d6080) -------------------------
namespace Cb {
inline constexpr u32 End = 0x8;
inline constexpr u32 CmdPtr = 0x10;
inline constexpr u32 ReserveFn = 0x18;   // bool(*)(cb, dwords, user)
inline constexpr u32 ReserveUser = 0x20;
inline constexpr u32 Flags = 0x28;       // bit0 -> predicated dispatch
} // namespace Cb

// --- LCUE (cue = gfx+0x128) (C, from 0x7c89cb0 and the setters 0x7c8abf0..0x7c8ae20) ----------
namespace Cue {
inline constexpr u32 GrowFn = 0x0;       // void*(*)(cue, dwords, u32* outDwords, user)
inline constexpr u32 GrowUser = 0x8;
inline constexpr u32 RingPtr = 0x20;
inline constexpr u32 RingBase = 0x28;
inline constexpr u32 RingEnd = 0x30;
inline constexpr u32 GlobalTable = 0x38;
inline constexpr u32 PrefetchL2 = 0x40;  // byte
inline constexpr u32 Shadow = 0x48;      // + lcueStage*0x1800, 6 KB flat-table shadow
inline constexpr u32 ShadowStride = 0x1800;
inline constexpr u32 Dcb = 0xa848;
inline constexpr u32 BoundShader = 0xa850; // + lcueStage*8
inline constexpr u32 AppendRange = 0xa888; // u32
inline constexpr u32 GdsRange = 0xa8a4;    // u32
inline constexpr u32 Iro = 0xa918;         // + lcueStage*8
inline constexpr u32 ShaderDirty = 0xa9d8; // + lcueStage
inline constexpr u32 ResourcesDirty = 0xa9df; // + lcueStage
} // namespace Cue

/// The compute context's constant engine (ccue = gfx+0x100, C: 0x7c898f0 commit, 0x7c89b50 rw
/// setter, 0x5c16c10 counters). One stage only; same table format and ring/grow fields.
namespace Ccue {
inline constexpr u32 Ccb = 0x48;
inline constexpr u32 Shadow = 0x50;
inline constexpr u32 BoundShader = 0x1850;
inline constexpr u32 AppendRange = 0x1858;
inline constexpr u32 GdsRange = 0x185c;
inline constexpr u32 Iro = 0x1860;
inline constexpr u32 ShaderDirty = 0x1868;
inline constexpr u32 ResourcesDirty = 0x1869;
inline constexpr u32 FromGfx = 0x100;
/// Counters of the compute context live 8 dwords into GDS; the append range carries that
/// base: (count*4) | (0x20 << 16) (C: 0x5c16c10).
inline constexpr u32 GdsFirstDword = 8;
} // namespace Ccue

/// Where a constant engine keeps its per-stage fields. Graphics: LCUE, three stages.
/// Compute context: CCUE, stage stride 0.
struct CueLayout {
    u32 shadow, shadow_stride;
    u32 bound_shader, iro;       // u64 per stage
    u32 shader_dirty, resources_dirty; // u8 per stage
    u32 append_range, gds_range;
    bool single_stage;
};
inline constexpr CueLayout GfxCue{Cue::Shadow, Cue::ShadowStride, Cue::BoundShader, Cue::Iro,
                                  Cue::ShaderDirty, Cue::ResourcesDirty, Cue::AppendRange,
                                  Cue::GdsRange, false};
inline constexpr CueLayout ComputeCue{Ccue::Shadow, 0, Ccue::BoundShader, Ccue::Iro,
                                      Ccue::ShaderDirty, Ccue::ResourcesDirty, Ccue::AppendRange,
                                      Ccue::GdsRange, true};

/// LCUE / Gnm stage numbers used by the cue and B (C): CS 0, PS 1, VS 2.
enum class Stage : u32 { Cs = 0, Ps = 1, Vs = 2 };

// --- Binding block B = [ctx+0x60090] (C) --------------------------------------------------------
namespace B {
inline constexpr u32 PaSuScModeCntl = 0x0;
inline constexpr u32 DbDepthControl = 0x4;
inline constexpr u32 DbStencilControl = 0x8;
inline constexpr u32 Samplers = 0xc;      // + stage*0x100 + slot*16, 16 slots
inline constexpr u32 SamplerStageStride = 0x100;
inline constexpr u32 Srvs = 0x710;        // + stage*0x200 + slot*8, 64 slots
inline constexpr u32 SrvStageStride = 0x200;
inline constexpr u32 Uavs = 0x1510;       // + stage*0x40 + slot*8, 8 slots
inline constexpr u32 UavStageStride = 0x40;
inline constexpr u32 UavCounters = 0x16d0; // + i*16: {buffer*, u32 initialCount (-1 = load)}
inline constexpr u32 CountersActive = 0x1750;
inline constexpr u32 Blend = 0x1754;      // + rt*0x1c
inline constexpr u32 IndependentBlend = 0x1834;
inline constexpr u32 Viewport = 0x1838;   // u16 x, y, w, h
inline constexpr u32 Scissor = 0x1840;    // s32 l, t, r, b
inline constexpr u32 ScissorEnable = 0x1850;
inline constexpr u32 RenderTargetSet = 0x1880;
inline constexpr u32 RenderStateDirty = 0x1888;
inline constexpr u32 TargetMask = 0x188c; // u32 CB_TARGET_MASK last written
inline constexpr u32 DepthBoundsMin = 0x18b4;
inline constexpr u32 DepthBoundsMax = 0x18b8;
inline constexpr u32 SamplerDirty = 0x18c0;
inline constexpr u32 SrvDirty = 0x18c8;
inline constexpr u32 UavDirty = 0x18d0;
inline constexpr u32 StencilRef = 0x18e8;
inline constexpr u32 StencilReadMask = 0x18ea;
inline constexpr u32 StencilWriteMask = 0x18eb;
inline constexpr u32 Flags = 0x18ec;
} // namespace B

// --- Shader program objects from the shader DB (C) ---------------------------------------------
namespace CsPsProgram {
inline constexpr u32 CbSize = 0x4;
inline constexpr u32 Iro = 0xd8;          // InputResourceOffsets, inline
inline constexpr u32 RwIroWords = 0x176;  // = Iro + 0x9e
inline constexpr u32 SamplerMask = 0x200;
inline constexpr u32 SrvMask = 0x208;
inline constexpr u32 UavMask = 0x210;
inline constexpr u32 GnmxShader = 0x218;
} // namespace CsPsProgram
namespace VsProgram {
inline constexpr u32 CbSize = 0x4;
inline constexpr u32 Iro = 0x340;
inline constexpr u32 SamplerMask = 0x468;
inline constexpr u32 SrvMask = 0x470;
inline constexpr u32 GnmxShader = 0x480;
} // namespace VsProgram

// --- Gnmx InputResourceOffsets (C) -------------------------------------------------------------
namespace Iro {
inline constexpr u32 RequiredDwords = 0x0; // u16
inline constexpr u32 SgprFetch = 0x4;
inline constexpr u32 SgprVbTable = 0x5;
inline constexpr u32 SgprStreamout = 0x6;
inline constexpr u32 SgprFlatTable = 0x7;
inline constexpr u32 SgprCbTable = 0x8;
inline constexpr u32 SgprResourceTable = 0x9;
inline constexpr u32 SgprRwTable = 0xa;
inline constexpr u32 SgprSamplerTable = 0xb;
inline constexpr u32 SgprGlobalTable = 0xc;
inline constexpr u32 SgprAppendConsume = 0xd;
inline constexpr u32 SgprGdsRange = 0xe;
inline constexpr u32 SgprUserSrt = 0x10;
inline constexpr u32 UserSrtDwords = 0x11;
inline constexpr u32 OffCbTable = 0x12;      // u16 dword offsets of sub-tables
inline constexpr u32 OffVbTable = 0x14;
inline constexpr u32 OffResourceTable = 0x16;
inline constexpr u32 OffRwTable = 0x18;
inline constexpr u32 OffSamplerTable = 0x1a;
inline constexpr u32 Resource = 0x1e;   // u16[64]
inline constexpr u32 Rw = 0x9e;         // u16[8]
inline constexpr u32 Sampler = 0xae;    // u16[16]
inline constexpr u32 Cb = 0xce;         // u16[20]
inline constexpr u32 Vb = 0xf6;         // u16[16]
inline constexpr u16 Unused = 0xffff;
inline constexpr u16 InUserSgpr = 0x8000; // low 14 bits = SGPR index
inline constexpr u16 ValueMask = 0x3fff;  // dword offset in the shadow, or SGPR
inline constexpr u8 NoSgpr = 0xff;
} // namespace Iro

// --- Gnmx shaders (C for CS; I for VS/PS register order) ----------------------------------------
namespace GnmxCs {
inline constexpr u32 Common = 0x0;       // dword0 & 0x7fffff = code size in bytes
inline constexpr u32 Regs = 0x8;         // PGM_LO, PGM_HI(0), RSRC1, RSRC2, NUM_THREAD_X/Y/Z
inline constexpr u32 OrderedAppend = 0x24;
} // namespace GnmxCs
namespace GnmxVs {
inline constexpr u32 Regs = 0x8;          // (I) PGM_LO, PGM_HI, RSRC1, RSRC2, ...
inline constexpr u32 IndirectSgprs = 0x27; // (I) low nibble base vertex, high nibble start instance
} // namespace GnmxVs
namespace GnmxPs {
inline constexpr u32 Regs = 0x8;          // (I) PGM_LO, PGM_HI, RSRC1, RSRC2, ...
} // namespace GnmxPs

// --- Engine resource views (C) ------------------------------------------------------------------
namespace View {
inline constexpr u32 Resource = 0x10;    // backing texture / buffer object
inline constexpr u32 FrameStamp = 0x28;  // u32, graphics SRV buffer views
inline constexpr u32 SrvBufferVSharp = 0xc8; // -> 16 B V#
inline constexpr u32 UavBufferVSharp = 0xd0; // -> 16 B V#
inline constexpr u32 SubresourceBits = 0x100; // u8: subresource count as a shift (C)
inline constexpr u32 DecompressFlags = 0x106; // bit0 colour, bit1 depth
inline constexpr u32 SubresourceMask = 0x10a; // u8: subresources this view covers (C)
inline constexpr u32 SrvTSharp = 0x148;  // 32 B T# inline
inline constexpr u32 ClearTarget = 0x190; // -> register blocks, 0x40 per mip (CB) / one DB block
inline constexpr u32 DepthFlags = 0x7b;   // u8
inline constexpr u32 DepthSampleSetupBit = 0x40;
inline constexpr u32 WidthVf = 0x88;
inline constexpr u32 HeightVf = 0x90;
inline constexpr u32 UavTSharp = 0x168;  // 32 B T# inline
} // namespace View
// --- Engine render target set (C: setRenderTargets 0x5c052e0, builder 0x5c0de60) -------------
inline constexpr u32 NumColorTargets = 8;
namespace RtSet {
inline constexpr u32 NumSamples = 0x18;
inline constexpr u32 NumFragments = 0x1c;
inline constexpr u32 ColorCount = 0x20;
inline constexpr u32 HasDepth = 0x24;       // u8
inline constexpr u32 HasExtraTarget = 0x29; // u8: ExtraView is bound at colour slot 7
inline constexpr u32 StencilTiled = 0x2a;   // u8: 0 sets DB_STENCIL_INFO.TILE_STENCIL_DISABLE
inline constexpr u32 ColorMip = 0x2c;       // u32 + i*8 (depth at DepthOnlyOffset)
inline constexpr u32 ColorSlice = 0x30;     // u32 + i*8
inline constexpr u32 DepthSlice = 0x70;
inline constexpr u32 ColorViews = 0xe8; // + i*8
inline constexpr u32 DepthView = 0x128;
inline constexpr u32 ExtraView = 0x130;
inline constexpr u32 DepthOnlyOffset = 0x40; // ColorViews/ColorMip + this = the depth target's
inline constexpr u32 HasDepthVf = 0x68;
inline constexpr u32 HasStencilVf = 0x78;
} // namespace RtSet
namespace RtDesc {
inline constexpr u32 FirstColor = 0x0;
inline constexpr u32 Depth = 0x40;
} // namespace RtDesc
namespace Resource {
inline constexpr u32 UavFrameStamp = 0x18; // [[view+0x10]+0x18] = frame counter (UAV flush)
inline constexpr u32 TrackFlags = 0xc;     // u8: bit1 = tracked per frame, bit3 = count inline at +0x20
inline constexpr u32 TrackedBits = 0x20;   // u8 [n]: bit0 = already in tracker n this frame
inline constexpr u32 TrackerSlot = 0x30;   // u16 [n]: slot in tracker n
inline constexpr u32 TrackerBias = 0x10;   // 0x5bf3560 takes the object 0x10 below this pointer
} // namespace Resource

// --- Tracker state record (C: 0x5c0ab80, 0x5bf97b0, 0x7317e10) ----------------------------------
// u64 header 0x01010001, then u8 masks: +4 needs-decompress, +5 written, +6/+7 shadow copies.
// A read triggers the decompress when [+4] & [+5] & view mask is non-zero.
namespace TrackerRecord {
inline constexpr u64 Header = 0x01010001;
inline constexpr u32 NeedsDecompress = 4;
inline constexpr u32 Written = 5;
inline constexpr u32 Shadow = 6;
} // namespace TrackerRecord

// --- Barrier flags at ctx+0x60274 (C, 0x5bfa480) ------------------------------------------------
namespace BarrierBits {
inline constexpr u32 CbDest = 0x1;     // ACQUIRE_MEM CB0-7 dest base
inline constexpr u32 DbDest = 0x2;     // ACQUIRE_MEM DB dest base
inline constexpr u32 TcAction = 0x4;   // (I) TC write back / invalidate
inline constexpr u32 CbAction = 0x8;
inline constexpr u32 DbAction = 0x10;
inline constexpr u32 CsPartialFlush = 0x20;
inline constexpr u32 FlushDbMeta = 0x40;
inline constexpr u32 FlushCbMeta = 0x80;
} // namespace BarrierBits

} // namespace Vulkan::NativeG4::Layout

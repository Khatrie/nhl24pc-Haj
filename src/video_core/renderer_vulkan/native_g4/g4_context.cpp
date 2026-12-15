// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "g4_context.h"
#include "g4_install.h"
#include "g4_recorder.h"

namespace Vulkan::NativeG4 {

using namespace Layout;

namespace {

std::mutex g_state_mutex;
std::unordered_map<u64, std::unique_ptr<ContextState>> g_states;

struct AtomicCounters {
    std::atomic<u64> dispatch{}, dispatch_indirect{}, barrier{}, wait_idle{}, decompress_skipped{},
        user_srt{}, record_failed{}, tracker_added{}, srv_color{}, srv_depth{}, copy_buffer_word{},
        render_targets{}, rt_verified{}, rt_mismatched{}, rt_verify_skipped{};
} g_counters;
std::mutex g_rt_mismatch_mutex;
std::array<u32, 5> g_rt_first_mismatch{};
RenderTargetVerifyDump g_rt_dump;

// Context vtable slots of the decompress functions (C: g4_install.cpp entries 60/61).
inline constexpr u32 SlotDecompressColor = 60;
inline constexpr u32 SlotDecompressDepth = 61;

u64 GfxOf(u64 ctx) {
    return Rd<u64>(ctx + Ctx::Gfx);
}
u64 Binding(u64 ctx) {
    return Rd<u64>(ctx + Ctx::Binding);
}

NativeLcue LcueFor(u64 ctx) {
    if (IsComputeContext(ctx)) {
        return NativeLcue{GfxOf(ctx) + Ccue::FromGfx, StateFor(ctx).user, ComputeCue};
    }
    return NativeLcue{GfxOf(ctx) + Gfx::Cue, StateFor(ctx).user, GfxCue};
}

/// First GDS dword of the append counters: 0 on graphics contexts, 8 on the compute context
/// (C: 0x5c0a590 offsets i*4, 0x5c16c10 offsets 0x20 + i*4).
u32 CounterGdsBase(u64 ctx) {
    return IsComputeContext(ctx) ? Ccue::GdsFirstDword : 0;
}

void Record(u64 ctx, Op op) {
    if (!BatchPool::Instance().Append(CommandBufferOf(ctx), std::move(op), EngineFrame())) {
        ++g_counters.record_failed;
    }
}

bool InClassRange(u64 type_object, u64 range_image_offset) {
    // Engine RTTI check used by 0x5c0ab80 / 0x5c0ae80 (C): u16 class id at type+0x30 compared
    // with the {first, last} pair stored at the range address.
    const u16 id = Rd<u16>(type_object + 0x30);
    const u64 range = Image::At(range_image_offset);
    return id >= Rd<u16>(range) && id <= Rd<u16>(range + 2);
}

/// Visits set bits high to low, like the guest loops (bsr).
template <typename F>
void ForEachBitHighFirst(u64 mask, F&& f) {
    while (mask) {
        const u32 bit = 63u - static_cast<u32>(__builtin_clzll(mask));
        f(bit);
        mask &= ~(1ull << bit);
    }
}

// 0x5c0a4e0 step 2: CS samplers. mask = B+0x18c0 & [prog+0x200]; S# at B+0xc+slot*16. (C)
void FlushSamplers(u64 ctx, const CsProgramView& prog, NativeLcue& lcue) {
    const u64 b = Binding(ctx);
    const u64 mask = Rd<u64>(b + B::SamplerDirty) & prog.SamplerMask();
    ForEachBitHighFirst(mask, [&](u32 slot) {
        lcue.SetSampler(Stage::Cs, slot, b + B::Samplers + slot * 16ull);
    });
}

// SRV side of the per-frame resource tracker, as 0x5c0ab80 (graphics) and 0x5c17180 (compute)
// run it for a texture SRV before binding it. (C) Both are byte-for-byte the same here:
//  - first use this frame: 0x5bf3560 adds the resource (AddRef, released by slot 130 at the
//    end-of-frame kick) and both state records are set to "all subresources, clean";
//  - later use: if the current record says the view's subresources were written compressed,
//    the context's decompress runs. That is vtable slot 60 (colour) / 61 (depth), which is
//    the same function the guest calls directly (0x5c06620/0x5c06c80, compute 0x5c127c0/
//    0x5c13200), so whatever is installed there (native or guest) handles it.
// Without this, a texture read only by native compute had no keep-alive until the kick, and
// later binds in the same frame saw a tracker that never heard of the read (G1 / T7).
void TrackSrvTexture(u64 ctx, u64 view) {
    const u64 res = Rd<u64>(view + View::Resource);
    if (res == 0 || (Rd<u8>(res + Resource::TrackFlags) & 2) == 0) {
        return;
    }
    const u32 n = Rd<u32>(ctx + Ctx::TrackerIndex);
    const u8 view_mask = Rd<u8>(view + View::SubresourceMask);
    if ((Rd<u8>(res + Resource::TrackedBits + n) & 1) == 0) {
        const u32 slot = CallImage<u32>(TrackerAdd, ctx + Ctx::Tracker, res - Resource::TrackerBias);
        // (C) esi = 0xffffffff << [view+0x100] (x86 masks the count to 5 bits), low byte inverted.
        const u32 shifted = 0xffffffffu << (Rd<u8>(view + View::SubresourceBits) & 31u);
        const u8 clean = static_cast<u8>(~shifted) | view_mask;
        for (const u32 list : {Ctx::TrackerEntryRecords, Ctx::TrackerStateRecords}) {
            const u64 rec = Rd<u64>(Rd<u64>(ctx + list) + slot * 8ull);
            Wr<u64>(rec, TrackerRecord::Header);
            Wr<u8>(rec + TrackerRecord::Shadow, clean);
            Wr<u8>(rec + TrackerRecord::NeedsDecompress, clean);
        }
        ++g_counters.tracker_added;
        return;
    }
    const u16 slot = Rd<u16>(res + Resource::TrackerSlot + n * 2ull);
    const u64 rec = Rd<u64>(Rd<u64>(ctx + Ctx::TrackerStateRecords) + slot * 8ull);
    const u8 hazard = Rd<u8>(rec + TrackerRecord::NeedsDecompress) &
                      Rd<u8>(rec + TrackerRecord::Written) & view_mask;
    if (hazard == 0) {
        return;
    }
    const u16 kind = Rd<u16>(view + View::DecompressFlags);
    if (kind & 2) {
        CallVirtual<void>(ctx, SlotDecompressDepth * 8u, view);
        ++g_counters.srv_depth;
    } else if (kind & 1) {
        CallVirtual<void>(ctx, SlotDecompressColor * 8u, view, u64{0}, u32{0});
        ++g_counters.srv_color;
    }
}

// 0x5c0ab80(ctx, 0) graphics / 0x5c17180(ctx, 0) compute: CS SRVs. (C)
void FlushSrvs(u64 ctx, const CsProgramView& prog, NativeLcue& lcue, u32 frame) {
    const u64 b = Binding(ctx);
    const bool stamp = Rd<u32>(ctx + Ctx::Type) == 0;
    const u64 mask = Rd<u64>(b + B::SrvDirty) & prog.SrvMask();
    ForEachBitHighFirst(mask, [&](u32 slot) {
        const u64 view = Rd<u64>(b + B::Srvs + slot * 8ull);
        if (view == 0) {
            return; // (I) the guest dereferences unconditionally; an empty slot never has its
                    // mask bit set in the captures, so this only guards against a crash
        }
        const u64 type = CallVirtual<u64>(view, 0);
        if (InClassRange(type, SrvTextureClassRange)) {
            TrackSrvTexture(ctx, view); // guest order: tracker, frame stamp, LCUE
            if (stamp) {
                Wr<u32>(view + View::FrameStamp, frame);
            }
            lcue.SetTexture(Stage::Cs, slot, view + View::SrvTSharp);
        } else {
            if (stamp) {
                Wr<u32>(view + View::FrameStamp, frame);
            }
            lcue.SetBuffer(Stage::Cs, slot, Rd<u64>(view + View::SrvBufferVSharp));
        }
    });
}

// 0x5c0ae80(ctx, 0): CS UAVs. (C) The frame stamp is written only for the two classes the
// guest binds (buffer UAV, texture); any other class is skipped entirely, as the guest does
// (G3: stamping an unknown class would write into an object of another layout).
void FlushUavs(u64 ctx, const CsProgramView& prog, NativeLcue& lcue, u32 frame) {
    const u64 b = Binding(ctx);
    const u64 mask = Rd<u64>(b + B::UavDirty) & prog.UavMask();
    ForEachBitHighFirst(mask, [&](u32 slot) {
        const u64 view = Rd<u64>(b + B::Uavs + slot * 8ull);
        if (view == 0) {
            return;
        }
        const u64 type = CallVirtual<u64>(view, 0);
        if (InClassRange(type, UavBufferClassRange)) {
            lcue.SetRwBuffer(Stage::Cs, slot, Rd<u64>(view + View::UavBufferVSharp));
        } else if (InClassRange(type, SrvTextureClassRange)) {
            lcue.SetRwTexture(Stage::Cs, slot, view + View::UavTSharp);
        } else {
            return;
        }
        if (const u64 res = Rd<u64>(view + View::Resource)) {
            Wr<u32>(res + Resource::UavFrameStamp, frame);
        }
    });
}

// 0x5c0a4e0 step 5: CS constants. The guest copies ctx+0x50040 into a transient buffer with
// 0x5c0b0d0 (pure CPU: linear allocation from the device, memcpy, no command buffer writes) and
// binds that buffer's V# as CB 0. We call the same helper so the buffer comes from the same
// allocator and is recycled on the same schedule.
void FlushConstants(u64 ctx, const CsProgramView& prog, NativeLcue& lcue) {
    const u32 size = prog.CbSize();
    if (size == 0) {
        return;
    }
    u64 buffer = 0;
    CallImage<void>(CopyConstantsToTransient, reinterpret_cast<u64>(&buffer),
                    Rd<u64>(ctx + Ctx::Device), size, ctx + Ctx::CsCbStaging);
    if (buffer != 0) {
        lcue.SetConstantBuffer(Stage::Cs, 0, Rd<u64>(buffer + 0xc8));
    }
}

/// Counter slots in use by the bound CS program and their buffers (0x5c0a590 / 0x5c0a740).
std::vector<OpGdsCounters::Counter> ActiveCounters(u64 ctx, const CsProgramView& prog,
                                                   NativeLcue* lcue, u32& highest) {
    std::vector<OpGdsCounters::Counter> out;
    const u64 b = Binding(ctx);
    highest = 0;
    for (u32 i = 0; i < 8; ++i) {
        if (Rd<u16>(prog.obj + CsPsProgram::RwIroWords + i * 2) == Iro::Unused) {
            continue;
        }
        const u64 obj = Rd<u64>(b + B::UavCounters + i * 16);
        if (obj == 0) {
            continue;
        }
        OpGdsCounters::Counter c;
        c.gds_dword = CounterGdsBase(ctx) + i;
        c.initial = Rd<u32>(b + B::UavCounters + i * 16 + 8);
        c.from_memory = c.initial == 0xffffffffu;
        c.buffer_address = CallVirtual<u64>(obj, 0xc8); // (C) same getter both functions use
        out.push_back(c);
        if (lcue) {
            // (C) 0x5c0a590 re-binds the counter buffer's own V# at rw slot i.
            lcue->SetRwBuffer(Stage::Cs, i, Rd<u64>(obj + View::UavBufferVSharp));
        }
        highest = i + 1;
    }
    return out;
}

} // namespace

ContextState& StateFor(u64 ctx) {
    std::scoped_lock lk{g_state_mutex};
    auto& slot = g_states[ctx];
    if (!slot) {
        slot = std::make_unique<ContextState>();
    }
    return *slot;
}

bool IsComputeContext(u64 ctx) {
    // (C) the compute context is the object whose vtable is 0xa4b15f0; its slots flush through
    // 0x5c16a70/0x5c16c10/0x5c16db0 on the ccue at gfx+0x100 and record into ccb gfx+0xc0.
    return Rd<u64>(ctx) == Image::At(ComputeContextVtable);
}

u64 CommandBufferOf(u64 ctx) {
    // (C) graphics: dcb = gfx+0xe8; compute: ccb = gfx+0xc0 (0x5c15c30). (I) the ccb has the
    // same CommandBuffer field layout (README T3).
    return GfxOf(ctx) + (IsComputeContext(ctx) ? Gfx::ComputeCb : Gfx::DrawCb);
}

u64 EngineFrame() {
    const u64 globals = Rd<u64>(Image::At(EngineGlobals));
    return globals ? Rd<u32>(globals + EngineFrameCounter) : 0;
}

void FlushPendingBarriers(u64 ctx) {
    const u32 bits = Rd<u32>(ctx + Ctx::PendingBarriers);
    if (bits == 0) {
        return;
    }
    Wr<u32>(ctx + Ctx::PendingBarriers, 0);
    // (C) the compute context only ever performs the CS partial flush.
    const u32 effective = IsComputeContext(ctx) ? (bits & BarrierBits::CsPartialFlush) : bits;
    if (effective != 0) {
        Record(ctx, OpBarrier{OpBarrier::Kind::Pending, effective});
        ++g_counters.barrier;
    }
}

bool FlushCompute(u64 ctx, ComputeState& out, OpGdsCounters& counters_load) {
    const CsProgramView prog{Rd<u64>(ctx + Ctx::CsProgram)};
    if (prog.obj == 0) {
        return false;
    }
    NativeLcue lcue = LcueFor(ctx);
    const u32 frame = static_cast<u32>(EngineFrame());

    FlushPendingBarriers(ctx);
    FlushSamplers(ctx, prog, lcue);
    FlushSrvs(ctx, prog, lcue, frame);
    FlushUavs(ctx, prog, lcue, frame);
    FlushConstants(ctx, prog, lcue);

    // 0x5c0a590: append/consume counters.
    u32 highest = 0;
    counters_load.counters = ActiveCounters(ctx, prog, &lcue, highest);
    counters_load.load = true;
    if (highest != 0) {
        if (lcue.Iro(Stage::Cs).Sgpr(Iro::SgprAppendConsume) != Iro::NoSgpr) {
            const u32 base_bytes = CounterGdsBase(ctx) * 4;
            Wr<u32>(lcue.Address() + lcue.Fields().append_range,
                    highest * 4 | (base_bytes << 16));
        }
        lcue.MarkResourcesDirty(Stage::Cs);
        Wr<u8>(Binding(ctx) + B::CountersActive, 1);
    }

    // 0x7c89cb0: commit. Shader registers come from the bound Gnmx CsShader.
    const u64 shader = lcue.BoundShader(Stage::Cs);
    if (shader == 0) {
        return false;
    }
    ApplyCsShader(DecodeCsShader(shader), out);
    if (!lcue.CommitCompute()) {
        return false;
    }
    out.user_data = StateFor(ctx).user[static_cast<u32>(Stage::Cs)].sgpr;
    out.predicated = (Rd<u64>(CommandBufferOf(ctx) + Cb::Flags) & 1) != 0;
    out.dispatch_initiator = 1; // (C) G4GPU always passes flags = predicate bit only
    Wr<u32>(ctx + Ctx::DispatchCounter, Rd<u32>(ctx + Ctx::DispatchCounter) + 1);
    return true;
}

namespace {

// 0x5c0a740: counters back to memory, then the range is cleared. (C)
void ReadBackCounters(u64 ctx) {
    const CsProgramView prog{Rd<u64>(ctx + Ctx::CsProgram)};
    const u64 b = Binding(ctx);
    if (prog.obj != 0) {
        u32 highest = 0;
        OpGdsCounters store;
        store.counters = ActiveCounters(ctx, prog, nullptr, highest);
        store.load = false;
        if (!store.counters.empty()) {
            Record(ctx, std::move(store)); // executor orders it after the dispatch (CS flush)
        }
    }
    if (Rd<u8>(b + B::CountersActive) != 0) {
        // (C) graphics 0x5c0a740; (I) compute 0x5c16db0 does the same on the ccue.
        NativeLcue lcue = LcueFor(ctx);
        if (lcue.Iro(Stage::Cs).Sgpr(Iro::SgprAppendConsume) != Iro::NoSgpr) {
            Wr<u32>(lcue.Address() + lcue.Fields().append_range, 0);
        }
        lcue.MarkResourcesDirty(Stage::Cs);
        Wr<u8>(b + B::CountersActive, 0);
    }
}

void AutoSync(u64 ctx) {
    static const bool elide = [] {
        const auto* value = std::getenv("NHLPORT_G4_ELIDE_AUTOSYNC");
        return value && *value == '1';
    }();
    if (Rd<u8>(ctx + Ctx::AutoSyncDisabled) == 0) {
        if (!elide) {
            Record(ctx, OpBarrier{OpBarrier::Kind::WaitIdle, 0x38});
        }
        ++g_counters.wait_idle;
    }
}

/// Context register offsets the render target slots write (C: 0x5c0d870 and its Gnm helpers).
namespace RtReg {
constexpr u32 DbDepthView = 0x2;
constexpr u32 DbHtileDataBase = 0x5;
constexpr u32 DbDepthInfo = 0xf;
constexpr u32 DbZInfo = 0x10;
constexpr u32 DbStencilInfo = 0x11;
constexpr u32 CbTargetMask = 0x8e;
constexpr u32 DbEqaa = 0x201;
constexpr u32 PaScModeCntl0 = 0x292;
constexpr u32 DbHtileSurface = 0x2af;
constexpr u32 DbAlphaToMask = 0x2dc;
constexpr u32 PaSuPolyOffsetDbFmtCntl = 0x2de;
constexpr u32 PaScCentroidPriority = 0x2f5;
constexpr u32 PaScAaConfig = 0x2f8;
constexpr u32 PaScAaSampleLocs = 0x2fe;
constexpr u32 CbColor0Base = 0x318;
constexpr u32 CbColorInfo = 4;
constexpr u32 CbColorCmask = 7;
constexpr u32 CbColorStride = 15;
constexpr u32 CbColorRegs = 14;
constexpr u32 DbZRegs = 8;
} // namespace RtReg

// Gnm surface size helpers the packet writers use to decide whether a target is bound (C:
// 0x74d4900 -> 0x74d9590 colour, 0x74d49e0 -> 0x74d3a10 depth / 0x74d3d40 stencil). Pure math
// on the register block.
constexpr u64 GnmColorTargetSize = 0x74d9590;
constexpr u64 GnmDepthTargetZSize = 0x74d3a10;
constexpr u64 GnmDepthTargetStencilSize = 0x74d3d40;
// Render target set cache lookup of slot 53 (C: 0x5c05701).
constexpr u64 RenderTargetSetCacheGet = 0x5c0d7c0;
// Sample-location setup slot 50 runs after binding a depth target whose view has
// View::DepthSampleSetupBit (C: 0x5c05537). It is still a packet writer.
constexpr u64 DepthSampleSetup = 0x5bf8b70;

constexpr u32 SlotSetRenderTargets = 50;
constexpr u32 SlotSetRenderTargetsAndUavs = 51;
constexpr u32 SlotSetRenderTargetsFromDesc = 53;
constexpr u32 DispatchCounterSnapshot = 0x600a0;
constexpr u32 PendingRenderTargetBarriers = 0x1f;

/// Everything 0x5c052e0 + 0x5c0d870 produce for one render target set: the context register
/// writes in guest packet order, the NOP size hints, and the CPU-side state they leave.
struct RenderTargetPlan {
    OpSetContextRegs op;
    u32 target_mask{};
    u64 viewport{};
    bool viewport_changed{};
    std::int8_t aa_fragments_log2{};
    bool aa_changed{};
    bool depth_sample_setup{};
};

void WriteRegs(OpSetContextRegs& op, u32 first, const u32* values, u32 count) {
    for (u32 i = 0; i < count; ++i) {
        op.writes.push_back({first + i, values[i]});
    }
}

// Gnm setRenderTarget (0x74d4900): 14 CB_COLORn registers and the size NOP, or only
// CB_COLORn_INFO = 0 when there is no target.
void PlanColorTarget(OpSetContextRegs& op, u32 slot, const u32* target) {
    const u32 base = RtReg::CbColor0Base + slot * RtReg::CbColorStride;
    if (target && CallImage<u32>(GnmColorTargetSize, reinterpret_cast<u64>(target)) != 0) {
        WriteRegs(op, base, target, RtReg::CbColorRegs);
        op.extents.push_back({static_cast<u8>(slot), target[15]});
        return;
    }
    op.writes.push_back({base + RtReg::CbColorInfo, 0});
}

// Gnm setDepthRenderTarget (0x74d49e0).
void PlanDepthTarget(OpSetContextRegs& op, const u32* target) {
    const u64 address = reinterpret_cast<u64>(target);
    if (target && (CallImage<u32>(GnmDepthTargetZSize, address) != 0 ||
                   CallImage<u32>(GnmDepthTargetStencilSize, address) != 0)) {
        WriteRegs(op, RtReg::DbZInfo, target, RtReg::DbZRegs);
        op.writes.push_back({RtReg::DbDepthInfo, target[11]});
        op.writes.push_back({RtReg::DbDepthView, target[8]});
        op.writes.push_back({RtReg::DbHtileDataBase, target[9]});
        op.writes.push_back({RtReg::DbHtileSurface, target[10]});
        op.extents.push_back({OpSetContextRegs::DepthTarget, target[12]});
        return;
    }
    op.writes.push_back({RtReg::DbZInfo, 0});
    op.writes.push_back({RtReg::DbStencilInfo, 0});
    op.extents.push_back({OpSetContextRegs::DepthTarget, 0});
}

// MSAA setup of 0x5c0d870 when the fragment count changes (0x74d4600, 0x74d6740, 0x74d6830,
// 0x74d67b0). Sample locations, centroid priorities and maximum sample distance per log2
// fragment count come from the jump table at 0x5c0dd2d and its constants. The guest wraps the
// sample locations in debug markers, which the fork only turns into Vulkan labels.
void PlanAaSetup(OpSetContextRegs& op, u32 samples_log2, u32 fragments_log2) {
    constexpr u32 EqaaFixedBits = 0x10000 | 0x40000 | 0x100000;
    constexpr u32 EqaaMask = 0xf3f7777;
    const u32 eqaa = (samples_log2 & 7) | ((fragments_log2 & 7) << 12) | EqaaFixedBits;
    op.writes.push_back({RtReg::DbEqaa, eqaa & EqaaMask});
    op.writes.push_back({RtReg::PaScModeCntl0, fragments_log2 != 0 ? 3u : 2u});
    std::array<u32, 16> locations{};
    u64 centroid = 0;
    u32 max_sample_distance = 0;
    const auto fill = [&](std::initializer_list<u32> pattern) {
        for (size_t i = 0; i < locations.size(); ++i) {
            locations[i] = pattern.begin()[i % pattern.size()];
        }
    };
    switch (fragments_log2) {
    case 1:
        fill({0xcc44cc44});
        centroid = 0x1010101010101010ull;
        max_sample_distance = 4;
        break;
    case 2:
        fill({0xe22e66aa});
        centroid = 0x3210321032103210ull;
        max_sample_distance = 6;
        break;
    case 3:
        fill({0xb15b8967, 0xf51f9d73});
        centroid = 0x7654321076543210ull;
        max_sample_distance = 8;
        break;
    case 4:
        fill({0xb15b8967, 0xf51f9d73, 0xd23ea824, 0xc60aec40});
        centroid = 0x8513ea40b9f26cd7ull;
        max_sample_distance = 8;
        break;
    default:
        break;
    }
    WriteRegs(op, RtReg::PaScAaSampleLocs, locations.data(), static_cast<u32>(locations.size()));
    op.writes.push_back({RtReg::PaScCentroidPriority, static_cast<u32>(centroid)});
    op.writes.push_back({RtReg::PaScCentroidPriority + 1, static_cast<u32>(centroid >> 32)});
    const u32 fragments = fragments_log2 & 7;
    op.writes.push_back(
        {RtReg::PaScAaConfig, fragments | (fragments << 20) | ((max_sample_distance & 0xf) << 13)});
}

// (C) tables 0x9524208 (samples, indexed by n - 2) and 0x8f465c0 (fragments, indexed by
// ror(n - 2, 1)): only the sample table stops at 8.
u32 Log2Samples(u32 count) {
    return count == 2 ? 1 : count == 4 ? 2 : count == 8 ? 3 : 0;
}
u32 Log2Fragments(u32 count) {
    return count == 16 ? 4 : Log2Samples(count);
}

// The rest of 0x5c0d870 once the blocks are built. `colors` holds `count` 0x40-byte CB blocks,
// `extra` the block bound at colour slot 7 when the set has one, `depth` the 0x34-byte DB block.
void PlanEmit(u64 ctx, u64 set, u32 count, const u32* colors, const u32* depth, const u32* extra,
              RenderTargetPlan& plan) {
    constexpr u32 AlphaToMaskDefault = 0xaa00;
    constexpr std::array<u32, 4> PolyOffsetDbFormat{0x0, 0xf0, 0xe8, 0x1e9};
    OpSetContextRegs& op = plan.op;
    op.writes.push_back({RtReg::DbAlphaToMask, AlphaToMaskDefault});
    for (u32 slot = 0; slot < NumColorTargets; ++slot) {
        PlanColorTarget(op, slot, slot < count ? colors + slot * 16 : nullptr);
    }
    PlanColorTarget(op, NumColorTargets - 1, extra);
    u32 mask = count >= NumColorTargets ? 0xffffffffu : (1u << (4 * count)) - 1;
    if (extra) {
        mask |= 0xf0000000u;
    }
    op.writes.push_back({RtReg::CbTargetMask, mask});
    plan.target_mask = mask;
    PlanDepthTarget(op, depth);
    if (depth) {
        op.writes.push_back({RtReg::PaSuPolyOffsetDbFmtCntl, PolyOffsetDbFormat[depth[0] & 3]});
    }
    u32 samples_log2 = 0;
    u32 fragments_log2 = 0;
    if (set) {
        const u32 samples = Rd<u32>(set + RtSet::NumSamples);
        const u32 fragments = Rd<u32>(set + RtSet::NumFragments);
        samples_log2 = Log2Samples(samples);
        fragments_log2 = Log2Fragments(fragments != 0 ? fragments : samples);
        const u32 target = Rd<u32>(set + RtSet::ColorCount) == 0 ? RtSet::DepthOnlyOffset : 0;
        const u64 view = Rd<u64>(set + RtSet::ColorViews + target);
        const u32 mip = Rd<u8>(set + RtSet::ColorMip + target) & 31;
        const auto extent = [&](u32 vtable_offset) {
            const u16 size = static_cast<u16>(CallVirtual<u32>(view, vtable_offset) >> mip);
            return u64{size < 2 ? u16{1} : size};
        };
        plan.viewport = (extent(View::WidthVf) << 32) | (extent(View::HeightVf) << 48);
        plan.viewport_changed = Rd<u64>(Binding(ctx) + B::Viewport) != plan.viewport;
    }
    plan.aa_fragments_log2 = static_cast<std::int8_t>(fragments_log2);
    plan.aa_changed = static_cast<s32>(fragments_log2) != Rd<std::int8_t>(ctx + Ctx::AaFragmentsLog2);
    if (plan.aa_changed) {
        PlanAaSetup(op, samples_log2, fragments_log2);
    }
}

// A view's register block for `mip`, with CB_COLOR_VIEW / DB_DEPTH_VIEW narrowed to one slice
// as 0x5c052e0 does (dword 3 of a CB block, dword 8 of a DB block).
template <size_t N>
void SnapshotTarget(std::array<u32, N>& out, u64 view, u32 mip, u32 view_dword, u32 slice) {
    const u64 blocks = Rd<u64>(view + View::ClearTarget);
    std::memcpy(out.data(), reinterpret_cast<const void*>(blocks + mip * 0x40ull), N * 4);
    out[view_dword] =
        (out[view_dword] & 0xff001800u) | (slice & 0x7ff) | ((slice << 13) & 0xffe000);
}

RenderTargetPlan PlanRenderTargets(u64 ctx, u64 set) {
    RenderTargetPlan plan;
    if (set == 0) {
        PlanEmit(ctx, 0, 0, nullptr, nullptr, nullptr, plan);
        return plan;
    }
    const u32 count = std::min(Rd<u32>(set + RtSet::ColorCount), NumColorTargets);
    std::array<std::array<u32, 16>, NumColorTargets> colors{};
    for (u32 i = 0; i < count; ++i) {
        SnapshotTarget(colors[i], Rd<u64>(set + RtSet::ColorViews + i * 8),
                       Rd<u32>(set + RtSet::ColorMip + i * 8), 3,
                       Rd<u32>(set + RtSet::ColorSlice + i * 8));
    }
    std::array<u32, 16> extra{};
    const bool has_extra = Rd<u8>(set + RtSet::HasExtraTarget) != 0;
    if (has_extra) {
        SnapshotTarget(extra, Rd<u64>(set + RtSet::ExtraView), 0, 3, 0);
    }
    const bool depth_bound =
        CallVirtual<bool>(set, RtSet::HasDepthVf) || CallVirtual<bool>(set, RtSet::HasStencilVf);
    std::array<u32, 13> depth{};
    if (depth_bound && Rd<u8>(set + RtSet::HasDepth) != 0) {
        SnapshotTarget(depth, Rd<u64>(set + RtSet::DepthView), 0, 8,
                       Rd<u32>(set + RtSet::DepthSlice));
        if (depth[0] & (1u << 29)) {
            const u32 tile_stencil_disable = Rd<u8>(set + RtSet::StencilTiled) == 0 ? 1 : 0;
            depth[1] = (depth[1] & ~(1u << 29)) | (tile_stencil_disable << 29);
        }
    }
    PlanEmit(ctx, set, count, colors[0].data(), depth_bound ? depth.data() : nullptr,
             has_extra ? extra.data() : nullptr, plan);
    plan.depth_sample_setup =
        depth_bound && (Rd<u8>(Rd<u64>(set + RtSet::DepthView) + View::DepthFlags) &
                        View::DepthSampleSetupBit) != 0;
    return plan;
}

void ApplyRenderTargets(u64 ctx, u64 set, RenderTargetPlan&& plan) {
    const u64 b = Binding(ctx);
    Wr<u64>(b + B::RenderTargetSet, set);
    Wr<u32>(ctx + Ctx::PendingBarriers,
            Rd<u32>(ctx + Ctx::PendingBarriers) | PendingRenderTargetBarriers);
    Record(ctx, std::move(plan.op));
    Wr<u32>(b + B::TargetMask, plan.target_mask);
    Wr<u8>(b + B::RenderStateDirty, Rd<u8>(b + B::RenderStateDirty) | 0x20);
    if (plan.viewport_changed) {
        Wr<u8>(b + B::RenderStateDirty + 1, Rd<u8>(b + B::RenderStateDirty + 1) | 1);
        Wr<u64>(b + B::Viewport, plan.viewport);
    }
    if (plan.aa_changed) {
        Wr<std::int8_t>(ctx + Ctx::AaFragmentsLog2, plan.aa_fragments_log2);
    }
    ++g_counters.render_targets;
    if (plan.depth_sample_setup) {
        CallImage<void>(DepthSampleSetup, ctx, u32{1}, u32{0}, u32{0});
    }
    Wr<u32>(ctx + DispatchCounterSnapshot, Rd<u32>(ctx + Ctx::DispatchCounter));
}

/// The context register writes and size hints the fork's command processor takes from the
/// packets in [begin, end), as Liverpool::ProcessGraphics does for SET_CONTEXT_REG.
bool DecodeGuestRegisterPackets(u64 begin, u64 end, OpSetContextRegs& out) {
    constexpr u32 SetContextReg = 0x69;
    constexpr u32 SizeHintNop = 0xc0001000;
    const auto* p = reinterpret_cast<const u32*>(begin);
    const auto* const stop = reinterpret_cast<const u32*>(end);
    while (p < stop) {
        if ((*p >> 30) != 3) {
            return false;
        }
        const u32 count = (*p >> 16) & 0x3fff;
        if (p + count + 2 > stop) {
            return false;
        }
        if (((*p >> 8) & 0xff) == SetContextReg) {
            const u32 reg = p[1];
            const u32* payload = p + 2;
            const auto hint = [&](u32 index) -> u32 {
                if (payload + index + 1 >= stop || payload[index] != SizeHintNop) {
                    return 0;
                }
                return payload[index + 1];
            };
            WriteRegs(out, reg, payload, count);
            const u32 cb = reg - RtReg::CbColor0Base;
            if (reg >= RtReg::CbColor0Base && cb / RtReg::CbColorStride < NumColorTargets) {
                const u8 target = static_cast<u8>(cb / RtReg::CbColorStride);
                if (cb % RtReg::CbColorStride == 0) {
                    const bool hinted = count == 0x0e || count == 0x0d || count == 0x0b;
                    out.extents.push_back({target, hinted ? hint(count) : 0});
                } else if (cb % RtReg::CbColorStride == RtReg::CbColorCmask && count == 4) {
                    out.extents.push_back({target, hint(count)});
                }
            } else if (reg == RtReg::DbZInfo) {
                out.extents.push_back({OpSetContextRegs::DepthTarget, count == 8 ? hint(20) : 0});
            }
        }
        p += count + 2;
    }
    return true;
}

void NoteRenderTargetMismatch(u32 index, const OpSetContextRegs::Write& guest,
                              const OpSetContextRegs::Write& native, u32 kind, u64 begin = 0,
                              u64 end = 0, const OpSetContextRegs* planned = nullptr) {
    ++g_counters.rt_mismatched;
    std::scoped_lock lk{g_rt_mismatch_mutex};
    ++g_rt_dump.by_kind[kind];
    if (g_rt_dump.captured) {
        return;
    }
    g_rt_dump.captured = true;
    g_rt_dump.kind = kind;
    g_rt_first_mismatch = {index, guest.offset, guest.value, native.offset, native.value};
    constexpr u64 MaxDumpDwords = 256;
    const u64 dwords = std::min<u64>((end - begin) / 4, MaxDumpDwords);
    if (dwords != 0) {
        const auto* packets = reinterpret_cast<const u32*>(begin);
        g_rt_dump.guest_packets.assign(packets, packets + dwords);
    }
    if (planned) {
        g_rt_dump.native_writes = planned->writes;
    }
}

/// NHLPORT_G4_VERIFY_RT=1: runs the guest slot instead of the native one and checks that the
/// packets it wrote and the state it left match the native plan for the same call.
template <u32 SlotIndex, typename... Args>
void VerifyRenderTargets(u64 ctx, u64 set, const RenderTargetPlan& plan, Args... guest_args) {
    const u64 cb = CommandBufferOf(ctx);
    const u64 begin = Rd<u64>(cb + Cb::CmdPtr);
    const u64 chunk_end = Rd<u64>(cb + Cb::End);
    using Slot = void(PS4_SYSV_ABI*)(u64, Args...);
    reinterpret_cast<Slot>(OriginalSlot(false, SlotIndex))(ctx, guest_args...);
    const u64 end = Rd<u64>(cb + Cb::CmdPtr);
    const bool same_chunk = Rd<u64>(cb + Cb::End) == chunk_end && end >= begin;
    const u32 snapshot = Rd<u32>(ctx + DispatchCounterSnapshot);
    const u32 counter = Rd<u32>(ctx + Ctx::DispatchCounter);
    if (snapshot != counter) {
        NoteRenderTargetMismatch(0xffffffffu, {DispatchCounterSnapshot, snapshot},
                                 {DispatchCounterSnapshot, counter}, RenderTargetVerifyDump::State,
                                 begin, same_chunk ? end : begin, &plan.op);
        return;
    }
    OpSetContextRegs guest;
    if (!same_chunk || !DecodeGuestRegisterPackets(begin, end, guest)) {
        ++g_counters.rt_verify_skipped;
        return;
    }
    const auto& native = plan.op;
    const bool extra_allowed = plan.depth_sample_setup;
    if (guest.writes.size() < native.writes.size() ||
        (!extra_allowed && guest.writes.size() != native.writes.size())) {
        const u32 index = static_cast<u32>(std::min(guest.writes.size(), native.writes.size()));
        NoteRenderTargetMismatch(
            index, index < guest.writes.size() ? guest.writes[index] : OpSetContextRegs::Write{},
            index < native.writes.size() ? native.writes[index] : OpSetContextRegs::Write{},
            RenderTargetVerifyDump::Length, begin, end, &native);
        return;
    }
    for (u32 i = 0; i < native.writes.size(); ++i) {
        if (guest.writes[i].offset != native.writes[i].offset ||
            guest.writes[i].value != native.writes[i].value) {
            NoteRenderTargetMismatch(i, guest.writes[i], native.writes[i],
                                     RenderTargetVerifyDump::Value, begin, end, &native);
            return;
        }
    }
    const bool extents_match = guest.extents.size() >= native.extents.size() &&
                               std::equal(native.extents.begin(), native.extents.end(),
                                          guest.extents.begin(), [](const auto& a, const auto& b) {
                                              return a.target == b.target && a.raw == b.raw;
                                          });
    const u64 b = Binding(ctx);
    const bool state_matches =
        Rd<u64>(b + B::RenderTargetSet) == set && Rd<u32>(b + B::TargetMask) == plan.target_mask &&
        (set == 0 || Rd<u64>(b + B::Viewport) == plan.viewport) &&
        (extra_allowed || Rd<std::int8_t>(ctx + Ctx::AaFragmentsLog2) == plan.aa_fragments_log2);
    if (!extents_match || !state_matches) {
        NoteRenderTargetMismatch(0xffffffffu, {extents_match ? 1u : 0u, 0},
                                 {state_matches ? 1u : 0u, 0},
                                 extents_match ? RenderTargetVerifyDump::State
                                               : RenderTargetVerifyDump::Extent,
                                 begin, end, &native);
        return;
    }
    ++g_counters.rt_verified;
}

bool VerifyRenderTargetsEnabled() {
    static const bool verify = [] {
        const auto* value = std::getenv("NHLPORT_G4_VERIFY_RT");
        return value && *value == '1';
    }();
    return verify;
}

template <u32 SlotIndex, typename... Args>
bool SetRenderTargetsNative(u64 ctx, u64 set, Args... guest_args) {
    RenderTargetPlan plan = PlanRenderTargets(ctx, set);
    if (VerifyRenderTargetsEnabled()) {
        VerifyRenderTargets<SlotIndex>(ctx, set, plan, guest_args...);
        return false;
    }
    ApplyRenderTargets(ctx, set, std::move(plan));
    return true;
}

} // namespace

namespace Slots {

void PS4_SYSV_ABI CopyBufferWord(u64 ctx, u64 destination, u32 offset, u64 source) {
    constexpr u32 SourceAddressVtableOffset = 0xc8;
    constexpr u32 DestinationBaseOffset = 0xb0;
    constexpr u32 DmaIgnoredDestinationLo = 0x3022c;
    const u64 source_address = CallVirtual<u64>(source, SourceAddressVtableOffset);
    const u64 destination_address = Rd<u64>(destination + DestinationBaseOffset) + offset;
    if (static_cast<u32>(destination_address) == DmaIgnoredDestinationLo) {
        return;
    }
    Record(ctx, OpCopyBuffer{destination_address, source_address, sizeof(u32)});
    ++g_counters.copy_buffer_word;
}

void PS4_SYSV_ABI SetRenderTargets(u64 ctx, u64 set) {
    SetRenderTargetsNative<SlotSetRenderTargets>(ctx, set, set);
}

// 0x5c055c0: slot 50, then the pixel shader UAV slots [first, first + count).
void PS4_SYSV_ABI SetRenderTargetsAndUavs(u64 ctx, u64 set, u32 count, u32 first, const u64* uavs) {
    if (!SetRenderTargetsNative<SlotSetRenderTargetsAndUavs>(ctx, set, set, count, first, uavs)) {
        return;
    }
    const u64 b = Binding(ctx);
    for (u32 i = 0; i < count; ++i) {
        const u32 slot = first + i;
        Wr<u64>(b + B::Uavs + B::UavStageStride + slot * 8ull, uavs[i]);
        Wr<u64>(b + B::UavDirty, Rd<u64>(b + B::UavDirty) | (1ull << (slot & 63)));
    }
}

// 0x5c05640: unbinds inline for an empty description; otherwise resolves the set and tail-calls 50.
void PS4_SYSV_ABI SetRenderTargetsFromDesc(u64 ctx, u64 desc) {
    if ((Rd<u64>(desc + RtDesc::FirstColor) | Rd<u64>(desc + RtDesc::Depth)) != 0) {
        const u64 set = CallImage<u64>(RenderTargetSetCacheGet, Rd<u64>(ctx + Ctx::Device), desc);
        SetRenderTargets(ctx, set);
        return;
    }
    SetRenderTargetsNative<SlotSetRenderTargetsFromDesc>(ctx, 0, desc);
}

void PS4_SYSV_ABI Dispatch(u64 ctx, u64 /*name*/, u32 x, u32 y, u32 z) {
    OpDispatch op;
    OpGdsCounters load;
    if (!FlushCompute(ctx, op.cs, load)) {
        ++g_counters.record_failed;
        return;
    }
    if (!load.counters.empty()) {
        Record(ctx, std::move(load));
    }
    op.groups = {x, y, z};
    Record(ctx, std::move(op));
    ++g_counters.dispatch;
    ReadBackCounters(ctx);
    AutoSync(ctx);
}

void PS4_SYSV_ABI DispatchIndirect(u64 ctx, u64 /*name*/, u64 args_buffer, u32 offset) {
    OpDispatchIndirect op;
    OpGdsCounters load;
    if (args_buffer == 0 || !FlushCompute(ctx, op.cs, load)) {
        ++g_counters.record_failed;
        return;
    }
    if (!load.counters.empty()) {
        Record(ctx, std::move(load));
    }
    // (C) the guest takes the args buffer's GPU address from vf 0xd0 and writes it with
    // SET_BASE; DispatchIndirect then reads the 12-byte {x, y, z} at base + offset.
    op.args_address = CallVirtual<u64>(args_buffer, 0xd0);
    op.args_offset = offset;
    Record(ctx, std::move(op));
    ++g_counters.dispatch_indirect;
    ReadBackCounters(ctx);
    AutoSync(ctx);
}

void PS4_SYSV_ABI EnableAutoSync(u64 ctx) {
    Wr<u8>(ctx + Ctx::AutoSyncDisabled, 0);
    Record(ctx, OpBarrier{OpBarrier::Kind::WaitIdle, 0x38});
    ++g_counters.wait_idle;
}

void PS4_SYSV_ABI WaitIdleL1(u64 ctx) {
    Record(ctx, OpBarrier{OpBarrier::Kind::WaitIdle, 0x10});
    ++g_counters.wait_idle;
}

void PS4_SYSV_ABI WaitIdleL2(u64 ctx) {
    Record(ctx, OpBarrier{OpBarrier::Kind::WaitIdle, 0x38});
    ++g_counters.wait_idle;
}

void PS4_SYSV_ABI FlushAllCaches(u64 ctx) {
    Wr<u32>(ctx + Ctx::PendingBarriers, Rd<u32>(ctx + Ctx::PendingBarriers) | 0x1f);
    FlushPendingBarriers(ctx);
}

void PS4_SYSV_ABI Barrier(u64 ctx, u32 flags) {
    u32 bits = 0;
    if (flags & 1) {
        bits |= BarrierBits::CbAction;
    }
    if (flags & 2) {
        bits |= BarrierBits::DbAction;
    }
    if (flags & 4) {
        bits |= BarrierBits::FlushCbMeta;
    }
    if (flags & 8) {
        bits |= BarrierBits::FlushDbMeta;
    }
    Wr<u32>(ctx + Ctx::PendingBarriers, Rd<u32>(ctx + Ctx::PendingBarriers) | bits);
    FlushPendingBarriers(ctx);
}

void PS4_SYSV_ABI DecompressColor(u64 ctx, u64 view) {
    static const bool eliminate = [] {
        const auto* value = std::getenv("NHLPORT_G4_NATIVE_COLOR_CLEAR");
        return value && *value == '1';
    }();
    if (eliminate && view && (Rd<u16>(view + View::DecompressFlags) & 0xa1)) {
        const u64 target = Rd<u64>(view + View::ClearTarget);
        if (target && (Rd<u32>(target + 0x10) & (1u << 13))) {
            OpEliminateColorClear op;
            op.target = Rd<decltype(op.target)>(target);
            Record(ctx, std::move(op));
            return;
        }
    }
    ++g_counters.decompress_skipped;
}

void PS4_SYSV_ABI DecompressDepth(u64 ctx, u64 /*view*/) {
    (void)ctx;
    ++g_counters.decompress_skipped;
}

void PS4_SYSV_ABI SetUserSrtData(u64 ctx, u32 gnm_stage, u64 data, u32 dwords) {
    if (gnm_stage > static_cast<u32>(Stage::Vs) || data == 0) {
        return;
    }
    NativeLcue lcue = LcueFor(ctx);
    lcue.SetUserSrt(static_cast<Stage>(gnm_stage), data, dwords);
    ++g_counters.user_srt;
}

} // namespace Slots

RenderTargetVerifyDump GetRenderTargetVerifyDump() {
    std::scoped_lock lk{g_rt_mismatch_mutex};
    return g_rt_dump;
}

SlotCounters GetSlotCounters() {
    SlotCounters c;
    c.dispatch = g_counters.dispatch;
    c.dispatch_indirect = g_counters.dispatch_indirect;
    c.barrier = g_counters.barrier;
    c.wait_idle = g_counters.wait_idle;
    c.decompress_skipped = g_counters.decompress_skipped;
    c.user_srt = g_counters.user_srt;
    c.record_failed = g_counters.record_failed;
    c.tracker_added = g_counters.tracker_added;
    c.srv_color = g_counters.srv_color;
    c.srv_depth = g_counters.srv_depth;
    c.srv_decompress = c.srv_color + c.srv_depth;
    c.copy_buffer_word = g_counters.copy_buffer_word;
    c.render_targets = g_counters.render_targets;
    c.rt_verified = g_counters.rt_verified;
    c.rt_mismatched = g_counters.rt_mismatched;
    c.rt_verify_skipped = g_counters.rt_verify_skipped;
    {
        std::scoped_lock lk{g_rt_mismatch_mutex};
        c.rt_first_mismatch = g_rt_first_mismatch;
    }
    return c;
}

} // namespace Vulkan::NativeG4

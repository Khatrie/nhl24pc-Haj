// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "g4_context.h"
#include "g4_recorder.h"

namespace Vulkan::NativeG4 {

using namespace Layout;

namespace {

std::mutex g_state_mutex;
std::unordered_map<u64, std::unique_ptr<ContextState>> g_states;

struct AtomicCounters {
    std::atomic<u64> dispatch{}, dispatch_indirect{}, barrier{}, wait_idle{}, decompress_skipped{},
        user_srt{}, record_failed{}, tracker_added{}, srv_color{}, srv_depth{}, copy_buffer_word{};
} g_counters;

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
    return c;
}

} // namespace Vulkan::NativeG4

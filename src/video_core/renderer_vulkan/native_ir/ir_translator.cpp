// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>

#include <xxhash.h>

#include "common/assert.h"
#include "common/logging/log.h"
#include "video_core/renderer_vulkan/native_ir/ir_tables.h"
#include "video_core/renderer_vulkan/native_ir/ir_translator.h"

namespace Vulkan::NativeIr {

namespace {

/// Nesting limit for CallCommandList. The PS4 code has none; a list calling itself would hang.
constexpr u32 MaxCallDepth = 8;

/// Records per node before the walker gives up (a missing End would otherwise run off into
/// unrelated memory). The largest list in run 7 is far below this.
constexpr u64 MaxRecordsPerNode = u64{1} << 24;

/// Offset of the node chain in a command list object (C for called lists, 0x647f0).
constexpr u32 ListFirstNode = CallListFirstNode;

constexpr vk::AccessFlags2 AnyWrite =
    vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eShaderStorageWrite |
    vk::AccessFlagBits2::eColorAttachmentWrite | vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
    vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eMemoryWrite;

u32 MipExtent(u32 v, u32 mip) {
    return std::max(v >> mip, 1u);
}

vk::StencilOpState DecodeFace(u16 w) {
    return vk::StencilOpState{
        .failOp = MapStencilOp(w & 7),
        .passOp = MapStencilOp((w >> 8) & 7),
        .depthFailOp = MapStencilOp((w >> 3) & 7),
        .compareOp = MapCompare((w >> 11) & 7),
        .compareMask = 0xff,
        .writeMask = 0xff,
        .reference = 0,
    };
}

} // Anonymous namespace

IrTranslator::IrTranslator(const Backend& backend) : be{backend} {
    ASSERT_MSG(be.target && be.resolver && be.images && be.pipelines && be.bindings && be.upload &&
                   be.host,
               "native IR translator needs every backend interface");
    for (u32 i = 0; i < 8; ++i) {
        ds.blend_eq[i] = vk::ColorBlendEquationEXT{
            .srcColorBlendFactor = vk::BlendFactor::eOne,
            .dstColorBlendFactor = vk::BlendFactor::eZero,
            .colorBlendOp = vk::BlendOp::eAdd,
            .srcAlphaBlendFactor = vk::BlendFactor::eOne,
            .dstAlphaBlendFactor = vk::BlendFactor::eZero,
            .alphaBlendOp = vk::BlendOp::eAdd,
        };
        ds.write_mask[i] = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                           vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
    }
    ds.front = DecodeFace(0x0800 * 7); // compare ALWAYS, ops KEEP
    ds.back = ds.front;
    scratch_barriers.reserve(32);
}

IrTranslator::IrTranslator(ResourceResolver& resolver, DrawPlanner& planner_)
    : be{.resolver = &resolver}, planner{&planner_} {}

// ---------------------------------------------------------------------------------------------
// Walking
// ---------------------------------------------------------------------------------------------

void IrTranslator::TranslateList(u64 list_object) {
    if (!list_object) {
        return;
    }
    // Something else (the fork's own rasterizer, a cache) may have recorded into the command
    // buffer since the last list, so nothing we emitted earlier is trusted.
    InvalidateRecorded();
    TranslateChunks(RdGuest<u64>(list_object, ListFirstNode));
}

bool SnapshotList(u64 list_object, ListSnapshot& out) {
    out.bytes.clear();
    out.runs.clear();
    if (!list_object) {
        return true;
    }
    for (u64 node = RdGuest<u64>(list_object, ListFirstNode); node != 0;
         node = RdGuest<u64>(node, ChunkView::OffNext)) {
        const u64 records = RdGuest<u64>(node, ChunkView::OffBegin);
        if (!records) {
            continue;
        }
        const u8* begin = reinterpret_cast<const u8*>(records);
        const u8* rec = begin;
        for (u64 n = 0;; ++n) {
            if (n == MaxRecordsPerNode) {
                return false;
            }
            const u8 op = rec[0];
            const u16 size = op == static_cast<u8>(Op::End) ? 3 : RecSize(rec);
            if (op >= NumOps || size < 3) {
                return false;
            }
            rec += size;
            if (op == static_cast<u8>(Op::End)) {
                break;
            }
        }
        out.runs.push_back(static_cast<u32>(out.bytes.size()));
        out.bytes.insert(out.bytes.end(), begin, rec);
    }
    return true;
}

namespace {

void CollectFromRecords(const u8* rec, u32 depth, std::vector<std::pair<u64, u32>>& out) {
    for (u64 n = 0; n < MaxRecordsPerNode; ++n) {
        const u8 op = rec[0];
        if (op == static_cast<u8>(Op::End)) {
            return;
        }
        const u16 size = RecSize(rec);
        if (op >= NumOps || size < 3) {
            return; // the translator reports and drops the list
        }
        if (op == static_cast<u8>(Op::GraphicsLocalConstants) ||
            op == static_cast<u8>(Op::ComputeLocalConstants)) {
            const BindRangesRec b = DecodeBindRanges(rec);
            const u32 count = std::min<u32>(b.count, size > 5 ? (size - 5u) / 8u : 0u);
            for (u32 k = 0; k < count; ++k) {
                const u64 range = Rd<u64>(b.values, 8 * k);
                const u64 address = ConstantRangeAddress(range);
                const u32 bytes = ConstantRangeBytes(range);
                if (address != 0 && bytes != 0) {
                    out.emplace_back(address, bytes);
                }
            }
        } else if (op == static_cast<u8>(Op::CallCommandList) && depth < MaxCallDepth) {
            for (u64 node = DecodeCallCommandListHead(rec); node != 0;
                 node = RdGuest<u64>(node, ChunkView::OffNext)) {
                const u64 records = RdGuest<u64>(node, ChunkView::OffBegin);
                if (records) {
                    CollectFromRecords(reinterpret_cast<const u8*>(records), depth + 1, out);
                }
            }
        }
        rec += size;
    }
}

constexpr u64 EncoderDescriptorPages = 0x958;

template <typename T>
void Wr(u8* r, u32 off, T value) {
    std::memcpy(r + off, &value, sizeof(T));
}

void FreezePointer(ListSnapshot& snapshot, u8* r, u32 off) {
    const u64 guest = Rd<u64>(r, off);
    if (!guest) {
        return;
    }
    auto& block = snapshot.blocks.emplace_back();
    std::memcpy(block.data(), reinterpret_cast<const void*>(guest), block.size());
    Wr<u64>(r, off, reinterpret_cast<u64>(block.data()));
}

void FoldResource(u8* r, u32 resource_off, u32 offset_off) {
    const u64 resource = Rd<u64>(r, resource_off);
    if (!resource) {
        return;
    }
    Wr<u64>(r, offset_off, Rd<u64>(r, offset_off) + RdGuest<u64>(resource, 0x108));
    Wr<u64>(r, resource_off, 0);
}

u64 ResolveBindRange(u32 kind, u64 raw, u64 encoder) {
    if (kind == 2) {
        return raw ? RdGuest<u64>(raw, 0x48) : 0;
    }
    const u32 heap = static_cast<u32>(raw & 1);
    const u32 page = static_cast<u32>((raw >> 13) & 0xfff);
    const u64 offset = heap == 0 ? (raw >> 36) & 0xfffffe0ull : (raw >> 37) & 0x7fffff0ull;
    const u64 pages = RdGuest<u64>(encoder, EncoderDescriptorPages + 8 * heap);
    const u64 base = pages ? RdGuest<u64>(pages, 8 * page) : 0;
    return base ? base + offset : 0;
}

} // Anonymous namespace

void CollectConstantRanges(const ListSnapshot& snapshot, std::vector<std::pair<u64, u32>>& out) {
    for (const u32 run : snapshot.runs) {
        CollectFromRecords(snapshot.bytes.data() + run, 0, out);
    }
}

void FreezeRecord(ListSnapshot& snapshot, std::size_t offset, u64 encoder) {
    u8* r = snapshot.bytes.data() + offset;
    const Op op = RecOp(r);
    const u16 size = RecSize(r);
    switch (op) {
    case Op::BeginRenderPass:
        for (u32 i = 0; i < std::min<u32>(r[0xf], 8); ++i) {
            FreezePointer(snapshot, r, 0x13 + 8 * i);
        }
        FreezePointer(snapshot, r, 0x4b);
        FreezePointer(snapshot, r, 0x53);
        return;
    case Op::VertexBufferViews:
        for (u32 i = 0; i < VertexBufferViewCount(size); ++i) {
            FreezePointer(snapshot, r, 4 + 8 * i);
        }
        return;
    case Op::VertexBufferViewDescs:
        for (u32 d = VbDescOffset; d + VbDescStride <= size; d += VbDescStride) {
            FoldResource(r, d, d + 8);
        }
        return;
    case Op::IndexBufferViewDesc:
        FoldResource(r, 3, 0xb);
        return;
    case Op::GraphicsLocalTables:
    case Op::GraphicsPermTables:
    case Op::ComputeLocalTables:
    case Op::ComputePermTables: {
        const u32 kind = (static_cast<u32>(op) - static_cast<u32>(Op::GraphicsLocalConstants)) % 3;
        const u32 count = std::min<u32>(r[3], size > 5 ? (size - 5u) / 8u : 0u);
        for (u32 k = 0; k < count; ++k) {
            if (Rc2BindStatsEnabled()) {
                snapshot.frozen_handles.push_back(
                    {static_cast<u32>(offset), static_cast<SlotKind>(kind), Rd<u64>(r, 5 + 8 * k)});
            }
            Wr<u64>(r, 5 + 8 * k, ResolveBindRange(kind, Rd<u64>(r, 5 + 8 * k), encoder));
        }
        r[0] = static_cast<u8>(static_cast<u32>(op) - kind);
        return;
    }
    default:
        return;
    }
}

void IrTranslator::TranslateSnapshot(const ListSnapshot& snapshot) {
    InvalidateRecorded();
    called_records = 0;
    note_draws = !planner && Rc2BindStatsEnabled();
    current_snapshot = &snapshot;
    ++identity.list_serial;
    for (const u32 run : snapshot.runs) {
        TranslateRecords(snapshot.bytes.data() + run);
    }
    current_snapshot = nullptr;
    if (draw_plan &&
        (plan_cursor != draw_plan->draws.size() || called_records != draw_plan->called_records)) {
        InvalidatePlan();
    }
}

void IrTranslator::PlanSnapshot(const ListSnapshot& snapshot, DrawPlan& plan) {
    output_plan = &plan.draws;
    TranslateSnapshot(snapshot);
    plan.called_records = called_records;
    output_plan = nullptr;
}

void IrTranslator::SetDrawPlan(const DrawPlan* plan, bool enabled) {
    draw_plan = plan;
    plan_cursor = 0;
    plan_enabled = enabled;
    if (plan) {
        stats.planned_draws += std::ranges::count_if(
            plan->draws, [](const auto& entry) { return bool(entry.info.pipeline); });
    }
}

void IrTranslator::TranslateChunks(u64 first_chunk) {
    for (u64 node = first_chunk; node != 0; node = RdGuest<u64>(node, ChunkView::OffNext)) {
        const u64 records = RdGuest<u64>(node, ChunkView::OffBegin);
        if (records) {
            TranslateRecords(reinterpret_cast<const u8*>(records));
        }
    }
}

void IrTranslator::TranslateRecords(const u8* records) {
    const u8* rec = records;
    for (u64 n = 0; n < MaxRecordsPerNode; ++n) {
        const u8 op = rec[0];
        if (op == static_cast<u8>(Op::End)) {
            return;
        }
        const u16 size = RecSize(rec);
        if (op >= NumOps || size < 3) {
            LOG_ERROR(Render_Vulkan, "native IR: bad record op={} size={:#x} at {:#x}, list dropped",
                      op, size, reinterpret_cast<uintptr_t>(rec));
            return;
        }
        ++stats.records;
        if (call_depth && (planner || draw_plan)) {
            called_records = XXH3_64bits_withSeed(rec, size, called_records);
        }
        Dispatch(rec, size);
        rec += size;
    }
    LOG_ERROR(Render_Vulkan, "native IR: no End within {} records from {:#x}", MaxRecordsPerNode,
              reinterpret_cast<uintptr_t>(records));
}

void IrTranslator::FinishSubmit() {
    InvalidateRecorded();
}

void IrTranslator::CheckSize(Op op, u16 size) {
    const u16 fixed = FixedRecordSize[static_cast<u8>(op)];
    if (fixed && fixed != size && !logged_size[static_cast<u8>(op)]) {
        logged_size.set(static_cast<u8>(op));
        LOG_WARNING(Render_Vulkan, "native IR: op {} record size {:#x}, spec says {:#x}",
                    static_cast<u32>(op), size, fixed);
    }
}

void IrTranslator::Stub(Op op, const char* what) {
    if (planner) {
        return;
    }
    ++stats.stubs_hit;
    if (!logged_stub[static_cast<u8>(op)]) {
        logged_stub.set(static_cast<u8>(op));
        LOG_WARNING(Render_Vulkan, "native IR: UNSEEN op {} skipped ({})", static_cast<u32>(op),
                    what);
    }
}

void IrTranslator::Dispatch(const u8* rec, u16 size) {
    const Op op = RecOp(rec);
    if (planner) {
        switch (op) {
        case Op::BeginRenderPass:
        case Op::EndRenderPass:
        case Op::DrawInstanced:
        case Op::DrawIndexedInstanced:
        case Op::DrawIndirect:
        case Op::DrawIndexedIndirect:
        case Op::CallCommandList:
        case Op::RasterizerState:
        case Op::DepthStencilState:
        case Op::BlendState:
        case Op::VertexBufferViews:
        case Op::VertexBufferViewDescs:
        case Op::IndexBufferView:
        case Op::IndexBufferViewDesc:
        case Op::Pipeline:
        case Op::GraphicsLocalConstants:
        case Op::GraphicsLocalTables:
        case Op::GraphicsPermTables:
            break;
        default:
            return;
        }
    } else {
        CheckSize(op, size);
    }
    switch (op) {
    // Ops the PS4 encoder steps over without emitting anything (spec section 3, C).
    case Op::Nop:
    case Op::DebugFeature:
    case Op::MoveResource:
    case Op::DiscardResource:
    case Op::GenerateMipmaps:
    case Op::ResolveSubresource:
    case Op::SampleMask:
    case Op::Op46:
    case Op::LocalShaderTable:
    case Op::DispatchRays:
    case Op::BuildAccelerationStructure:
    case Op::PostBuildASInfo:
    case Op::CopyAS:
        return;
    case Op::End:
        return; // handled by the walker
    case Op::BeginRenderPass:
        BeginRenderPass(rec);
        return;
    case Op::EndRenderPass:
        EndRenderPass();
        return;
    case Op::DrawInstanced:
        Draw(rec, DecodeDrawInstanced(rec), false);
        return;
    case Op::DrawIndexedInstanced:
        Draw(rec, DecodeDrawIndexedInstanced(rec), true);
        return;
    case Op::DrawIndirect:
    case Op::DrawIndexedIndirect:
        if (planner) {
            output_plan->emplace_back().record = rec;
            output_plan->back().called_records = called_records;
        } else if (plan_enabled) {
            NextPlanEntry(rec);
            ++stats.plan_fallbacks;
        }
        // TODO(dump 8): args are a V# at +4 plus offset +0xc; vkCmdDraw(Indexed)Indirect with
        // the buffer the resolver returns for the V# base. Never ran in run 7.
        Stub(op, "indirect draw, needs dump 8 for the argument layout");
        return;
    case Op::Dispatch:
    case Op::DispatchIndirect:
        // TODO(dump 7, 12): compute pipelines from the RC2 pipeline (type 3), GDS counters as
        // buffer atomics (spec 5.7). Never ran in run 7; copies 17/18 are the only compute work.
        Stub(op, "dispatch, needs compute pipelines and dumps 7/12");
        return;
    case Op::Marker:
        // Profiler push/pop (spec 5.14). Phase 0 gets the CPU timestamp the PS4 handler writes
        // into the record itself (I: the game's profiler may read it). No GPU label: capture
        // tools see the pass structure without it.
        if (rec[3] == 0 && size >= MarkerTimestampOffset + 8) {
            const u64 now = be.host->ProcessTimeCounter();
            std::memcpy(const_cast<u8*>(rec) + MarkerTimestampOffset, &now, sizeof(now));
        }
        return;
    case Op::CallCommandList:
        CallCommandList(rec);
        return;
    case Op::CallPlatformCommandList:
        // TODO(dump 3, OP13_PRODUCERS.md): raw PM4 buffers; replace their producer. Never ran.
        Stub(op, "raw PM4 call list, see OP13_PRODUCERS.md");
        return;
    case Op::CopyResource:
        CopyResource(rec);
        return;
    case Op::CopySubresource:
        CopySubresource(rec);
        return;
    case Op::UpdateSubresource:
        // TODO: copy from the staging address (+0x2b, +0x43) with the pitch at +0x5b (I). A
        // dump of a few records settles the pitch field. Never ran in run 7.
        Stub(op, "update subresource, pitch field at +0x5b unconfirmed");
        return;
    case Op::BlendFactor: // never ran in run 7; plain dynamic state
        for (u32 i = 0; i < 4; ++i) {
            ds.blend_constants[i] = Rd<f32>(rec, 3 + 4 * i);
        }
        dirty |= DirtyBlendConstants;
        return;
    case Op::StencilRef:
        ds.stencil_ref = rec[3];
        dirty |= DirtyStencilRef;
        return;
    case Op::Viewports:
        if (size >= 0x1b) {
            const ViewportRec v = DecodeViewport(rec);
            // D3D-style y-down setup (spec 5.5): flip with a negative height.
            ds.viewport = vk::Viewport{v.x, v.y + v.h, v.w, -v.h, v.min_z, v.max_z};
            dirty |= DirtyViewport;
        }
        return;
    case Op::Scissors:
        if (size >= 0x13) {
            const ScissorRec s = DecodeScissor(rec);
            const s32 l = std::max(s.left, 0);
            const s32 t = std::max(s.top, 0);
            ds.scissor = vk::Rect2D{{l, t},
                                    {static_cast<u32>(std::max(s.right - l, 0)),
                                     static_cast<u32>(std::max(s.bottom - t, 0))}};
            dirty |= DirtyScissor;
        }
        return;
    case Op::RasterizerState:
        SetRasterizer(rec);
        return;
    case Op::DepthStencilState:
        SetDepthStencil(rec);
        return;
    case Op::BlendState:
        SetBlend(rec, size);
        return;
    case Op::VertexBufferViews:
        SetVertexBufferViews(rec, size);
        return;
    case Op::VertexBufferViewDescs:
        SetVertexBufferViews(rec, size);
        return;
    case Op::VertexBufferTable:
        // TODO: [obj+0x48] is a prebuilt V# table; read stream_count V#s from it (the count is
        // the pipeline's slot count). Never ran in run 7.
        Stub(op, "prebuilt vertex buffer table");
        return;
    case Op::IndexBufferView: {
        const IndexBufferRec ib = DecodeIndexBufferView(rec);
        index.address = ib.address;
        index.size_bytes = ib.size_bytes;
        index.is_32bit = ib.is_32bit;
        index.valid = ib.address != 0;
        return;
    }
    case Op::IndexBufferViewDesc: {
        const IndexBufferDescRec ib = DecodeIndexBufferViewDesc(rec);
        u64 address = ib.offset;
        if (ib.resource) {
            address += RdGuest<u64>(ib.resource, Rc2Resource::OffGpuAddress);
        }
        index.address = address;
        index.size_bytes = ib.size_bytes;
        index.is_32bit = ib.format != 2;
        index.valid = address != 0;
        return;
    }
    case Op::Pipeline: {
        const u64 p = DecodePipeline(rec);
        const u8 type = p ? RdGuest<u8>(p, Rc2Pipeline::OffType) : 0;
        if (type == 3) {
            Stub(op, "compute pipeline on the graphics encoder");
            return;
        }
        if (type != 1 && type != 2) {
            return;
        }
        rc2_pipeline = p;
        native_regs.SetPipeline(p);
        if (note_draws) [[unlikely]] {
            be.bindings->NotePipeline(p);
        }
        return;
    }
    case Op::GraphicsLocalConstants:
    case Op::GraphicsLocalTables:
    case Op::GraphicsPermTables:
    case Op::ComputeLocalConstants:
    case Op::ComputeLocalTables:
    case Op::ComputePermTables:
        SetBindRanges(rec, size, op);
        return;
    case Op::ResourceTransition:
        ResourceTransition(rec, size);
        return;
    case Op::ResourceAliasingBarrier:
        // TODO: global ALL_COMMANDS barrier, then the aliased images start from UNDEFINED; needs
        // the allocator's alias list (Stage 2). Never ran in run 7.
        Stub(op, "aliasing barrier, needs Stage 2 alias tracking");
        return;
    case Op::Fence:
        // TODO(dump 5): split the command buffer and signal/wait a timeline semaphore. Never ran.
        Stub(op, "fence, would split the submit");
        return;
    case Op::ClearUav:
    case Op::ClearCounter:
        // TODO: vkCmdFillBuffer over [res+0x108] / the counter word (spec 5.8). Never ran.
        Stub(op, "buffer clear");
        return;
    case Op::DepthBounds: // never ran in run 7; plain dynamic state
        ds.depth_bounds_min = Rd<f32>(rec, 3);
        ds.depth_bounds_max = Rd<f32>(rec, 7);
        dirty |= DirtyDepthBounds;
        return;
    case Op::Query:
    case Op::ResolveQueryHeap:
        // TODO(dump 6): occlusion and timestamp queries, timestamp scaling. Never ran.
        Stub(op, "query");
        return;
    }
}

// ---------------------------------------------------------------------------------------------
// Render passes
// ---------------------------------------------------------------------------------------------

void IrTranslator::BeginRenderPass(const u8* rec) {
    EndRenderPass();
    const BeginRenderPassRec b = DecodeBeginRenderPass(rec);
    native_regs.SetPass(b);
    if (!planner && (b.special[0] | b.special[1] | b.special[2]) != 0 && !pass.special_logged) {
        // Spec 8.3 (checkerboard / ID buffer). Run 7 saw it in none of 4,083 samples.
        pass.special_logged = true;
        LOG_WARNING(Render_Vulkan, "native IR: special render mode {:#x}/{:#x}/{:#x} ignored",
                    b.special[0], b.special[1], b.special[2]);
    }

    const bool special_logged = pass.special_logged;
    pass = Pass{};
    pass.special_logged = special_logged;
    pass.open = true;
    ++stats.passes;

    PassDesc& d = pass.desc;
    d.color_count = std::min<u32>(b.color_count, 8);
    bool have_size = false;
    for (u32 i = 0; i < d.color_count; ++i) {
        if (!b.color[i] || !be.resolver->ResolveColorTarget(b.color[i], pass.color[i])) {
            continue;
        }
        pass.color_valid[i] = true;
        if (!planner) {
            const bool explicit_clear = (b.rt_flags[i] & 1) != 0;
            d.color[i] = PassColor{
                .view = pass.color[i].view,
                .layout = vk::ImageLayout::eColorAttachmentOptimal,
                .clear = explicit_clear || pass.color[i].pending_clear,
                .clear_value = explicit_clear ? b.clear_color[i] : pass.color[i].pending_color,
            };
        }
        if (!have_size) {
            d.width = pass.color[i].width;
            d.height = pass.color[i].height;
            d.layers = pass.color[i].layers;
            have_size = true;
        }
    }
    if (b.depth && be.resolver->ResolveDepthTarget(b.depth, pass.depth)) {
        pass.depth_valid = true;
        const AttachmentRef& z = pass.depth;
        if (!planner) {
            const bool explicit_clear = (b.ds_clear_flags & DsClearDepth) != 0;
            d.depth = PassDepth{
                .view = z.view,
                .layout = vk::ImageLayout::eDepthStencilAttachmentOptimal,
                .has_depth = z.has_depth,
                .has_stencil = z.has_stencil,
                .clear_depth = z.has_depth && (explicit_clear || z.pending_clear),
                .clear_stencil = z.has_stencil && (b.ds_clear_flags & DsClearStencil) != 0,
                .depth_value = explicit_clear ? b.clear_depth : native_regs.Get().depth_clear,
                .stencil_value = b.clear_stencil,
            };
        }
        if (!have_size) {
            d.width = z.width;
            d.height = z.height;
            d.layers = z.layers;
            have_size = true;
        }
    }
    if (planner) {
        return;
    }
    if (!have_size) {
        LOG_WARNING(Render_Vulkan, "native IR: pass with no resolvable attachment, draws skipped");
        return;
    }

    // Pass-level state (spec 5.1). Depth range: the PS4 takes it from [device+0x70]; the
    // default 0..1 is used here (I: confirm the device default with a dump of that field).
    pass.depth_bounds = b.depth_bounds;
    ds.depth_bounds_test = b.depth_bounds && pass.depth_valid;
    dirty |= DirtyDepthBoundsEnable;
    if (b.full_viewport) {
        const f32 w = static_cast<f32>(d.width);
        const f32 h = static_cast<f32>(d.height);
        ds.viewport = vk::Viewport{0.0f, h, w, -h, 0.0f, 1.0f};
        dirty |= DirtyViewport;
    }
    if (b.full_scissor) {
        ds.scissor = vk::Rect2D{{0, 0}, {d.width, d.height}};
        dirty |= DirtyScissor;
    }

    if (CollectPassCensus()) [[unlikely]] {
        NoteCensusPass();
    }
    if (PassTraceEnabled()) [[unlikely]] {
        pass.trace = be.bindings->BeginPassTrace(d.width, d.height);
        if (pass.trace) {
            const bool depth_only = d.color_count == 0 && d.width == 2048 && d.height == 1024 &&
                                    pass.depth.format == vk::Format::eD16Unorm;
            const bool rgba =
                ((d.width == 768 && d.height == 432) || (d.width == 960 && d.height == 540)) &&
                pass.color[0].format == vk::Format::eR16G16B16A16Sfloat &&
                pass.depth.format == vk::Format::eD32Sfloat;
            const bool r16 = d.width == 512 && d.height == 256 &&
                             pass.color[0].format == vk::Format::eR16Sfloat &&
                             pass.depth.format == vk::Format::eD16Unorm;
            const bool color_depth = d.color_count == 1 && pass.color_valid[0] && (rgba || r16);
            pass.trace = pass.depth_valid && (depth_only || color_depth);
        }
    }

    // Begin now: a pass that only clears has no draw to begin it later.
    be.target->FlushPendingBarriers();
    SyncCommandBuffer();
    TransitionAttachments();
    be.target->BeginRendering(d);
    if (pass.trace) [[unlikely]] {
        TracePassWrites(true);
    }
    // Later resumes (after a barrier, copy or cache upload) must keep the contents.
    for (PassColor& c : d.color) {
        c.clear = false;
    }
    d.depth.clear_depth = false;
    d.depth.clear_stencil = false;
}

void IrTranslator::EndRenderPass() {
    if (!pass.open) {
        return;
    }
    if (!planner) {
        if (CollectPassCensus()) [[unlikely]] {
            be.bindings->NotePassEnd();
        }
        if (PassTraceEnabled()) [[unlikely]] {
            be.bindings->EndPassTrace();
        }
        LeaveRendering();
    }
    pass.open = false;
}

void IrTranslator::Barrier(const vk::MemoryBarrier2* mem) {
    if (scratch_barriers.empty() && !mem) {
        return;
    }
    const vk::DependencyInfo dep{
        .memoryBarrierCount = mem ? 1u : 0u,
        .pMemoryBarriers = mem,
        .imageMemoryBarrierCount = static_cast<u32>(scratch_barriers.size()),
        .pImageMemoryBarriers = scratch_barriers.data(),
    };
    Record([&](auto& cmd) { cmd.pipelineBarrier2(dep); });
    scratch_barriers.clear();
    ++stats.barriers;
}

void IrTranslator::TransitionAttachments() {
    scratch_barriers.clear();
    for (u32 i = 0; i < pass.desc.color_count; ++i) {
        if (pass.color_valid[i]) {
            be.images->Transition(pass.color[i].image, pass.color[i].range,
                                  vk::ImageLayout::eColorAttachmentOptimal,
                                  vk::AccessFlagBits2::eColorAttachmentRead |
                                      vk::AccessFlagBits2::eColorAttachmentWrite,
                                  vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                  scratch_barriers);
        }
    }
    if (pass.depth_valid) {
        // TODO(dump 1): a depth target sampled while bound needs DEPTH_STENCIL_READ_ONLY_OPTIMAL
        // with a read-only attachment (spec 5.9); the transition states will show if it happens.
        be.images->Transition(pass.depth.image, pass.depth.range,
                              vk::ImageLayout::eDepthStencilAttachmentOptimal,
                              vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                  vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
                              vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                  vk::PipelineStageFlagBits2::eLateFragmentTests,
                              scratch_barriers);
    }
    Barrier(nullptr);
}

bool IrTranslator::EnsureRendering() {
    if (!pass.open || pass.desc.width == 0) {
        return false;
    }
    if (be.target->IsRenderingPass(pass.desc)) {
        return true;
    }
    LeaveRendering();
    SyncCommandBuffer();
    TransitionAttachments();
    be.target->BeginRendering(pass.desc);
    ++stats.render_resumes;
    return true;
}

void IrTranslator::LeaveRendering() {
    if (be.target->IsRendering()) {
        be.target->EndRendering();
    }
}

// ---------------------------------------------------------------------------------------------
// Draws
// ---------------------------------------------------------------------------------------------

void IrTranslator::InvalidateRecorded() {
    recorded_cmd = vk::CommandBuffer{};
}

void IrTranslator::SyncCommandBuffer() {
    const vk::CommandBuffer cmd = be.target->CurrentCmd();
    if (cmd == recorded_cmd) {
        return;
    }
    recorded_cmd = cmd;
    dirty = DirtyAll;
    bound_pipeline = vk::Pipeline{};
    index.needs_bind = true;
}

GraphicsKey IrTranslator::MakeGraphicsKey() const {
    GraphicsKey key{};
    key.pipeline = rc2_pipeline;
    key.color_count = static_cast<u8>(pass.desc.color_count);
    bool have_samples = false;
    for (u32 i = 0; i < pass.desc.color_count; ++i) {
        if (pass.color_valid[i]) {
            key.color[i] = pass.color[i].format;
            if (!have_samples) {
                key.samples = pass.color[i].samples;
                have_samples = true;
            }
        }
    }
    if (pass.depth_valid) {
        key.depth = pass.depth.has_depth ? pass.depth.format : vk::Format::eUndefined;
        key.stencil = pass.depth.has_stencil ? pass.depth.format : vk::Format::eUndefined;
        if (!have_samples) {
            key.samples = pass.depth.samples;
        }
    }
    key.state_digest = native_regs.Digest();
    return key;
}

bool IrTranslator::PreparePipeline(const GraphicsKey& key) {
    if (!rc2_pipeline) {
        return false;
    }
    pipeline_info = be.pipelines->GetGraphics(key, native_regs.Get());
    return pipeline_info && pipeline_info->pipeline;
}

bool IrTranslator::PrepareUserData(DrawPlanEntry* entry) {
    std::array<u64, MaxBindRanges> shadow{};
    for (u32 i = 0; i < MaxBindRanges; ++i) {
        const BindRange& r = ranges[i];
        shadow[i] = r.op == static_cast<u8>(Op::GraphicsLocalConstants) ? r.raw : r.address;
    }
    if (!native_regs.SetUserData(shadow.data(), entry ? &entry->user_data : nullptr)) {
        Stub(Op::Pipeline, "resource meta program with descriptor copies");
        return false;
    }
    if (vertex_rec_valid) {
        const u32 count = BuildVertexTable(vertex_rec.data(), rc2_pipeline, vertex_sharps);
        vertex_sharp_count = count;
        native_regs.SetVertexTable(count ? reinterpret_cast<u64>(vertex_sharps.data()) : 0);
        if (entry) {
            entry->vertex_table.assign(vertex_sharps.begin(), vertex_sharps.begin() + count);
        }
    }
    return true;
}

bool IrTranslator::PrepareIndexBuffer() {
    if (!index.valid || index.size_bytes == 0) {
        return false;
    }
    BufferRef b{};
    if (!be.resolver->ResolveBuffer(index.address, index.size_bytes, false, b)) {
        LOG_WARNING(Render_Vulkan, "native IR: index buffer at {:#x} not resolvable",
                    index.address);
        return false;
    }
    if (b.buffer != index.buffer || b.offset != index.offset ||
        index.is_32bit != index.bound_32bit) {
        index.buffer = b.buffer;
        index.offset = b.offset;
        index.bound_32bit = index.is_32bit;
        index.needs_bind = true;
    }
    return true;
}

bool IrTranslator::SetDrawPrimitive(const DrawRec& d, bool indexed) {
    if (d.prim != ds.last_prim) {
        vk::PrimitiveTopology topology{};
        if (!MapPrimitive(d.prim, topology)) {
            // Spec 8.2 (QUAD/RECT/POLYGON). Run 7 saw only triangle lists.
            Stub(indexed ? Op::DrawIndexedInstanced : Op::DrawInstanced,
                 "primitive type without a Vulkan match");
            return false;
        }
        ds.topology = topology;
        ds.last_prim = d.prim;
        native_regs.SetPrimitive(d.prim);
        dirty |= DirtyTopology;
    }
    return true;
}

void IrTranslator::PlanDraw(const u8* rec, const DrawRec& d, bool indexed) {
    auto& entry = output_plan->emplace_back();
    entry.record = rec;
    entry.called_records = called_records;
    entry.eligible = pass.open && pass.desc.width && SetDrawPrimitive(d, indexed);
    if (!entry.eligible || !rc2_pipeline) {
        return;
    }
    entry.key = MakeGraphicsKey();
    if (PrepareUserData(&entry) && entry.key.state_digest == native_regs.Digest() &&
        (!indexed || (index.valid && index.size_bytes))) {
        planner->ResolveDraw(entry, native_regs.Get());
    }
}

const DrawPlanEntry* IrTranslator::NextPlanEntry(const u8* rec) {
    if (!draw_plan || !plan_state_valid) {
        return nullptr;
    }
    if (plan_cursor >= draw_plan->draws.size()) {
        InvalidatePlan();
        return nullptr;
    }
    const auto& entry = draw_plan->draws[plan_cursor++];
    if (entry.record != rec || entry.called_records != called_records) {
        InvalidatePlan();
        return nullptr;
    }
    return &entry;
}

void IrTranslator::InvalidatePlan() {
    if (plan_state_valid) {
        plan_state_valid = false;
        LOG_WARNING(Render_Vulkan, "native IR: planning disabled after draw state diverged");
    }
}

void IrTranslator::Draw(const u8* rec, const DrawRec& d, bool indexed) {
    if (planner) {
        PlanDraw(rec, d, indexed);
        return;
    }
    const auto* entry = NextPlanEntry(rec);
    const bool eligible = pass.open && pass.desc.width && SetDrawPrimitive(d, indexed);
    if (entry && entry->eligible != eligible) {
        InvalidatePlan();
        entry = nullptr;
    }
    if (!eligible) {
        stats.plan_fallbacks += plan_enabled;
        ++stats.draws_skipped;
        return;
    }

    bool planned = false;
    if (entry && entry->info.pipeline) {
        planned = entry->key == MakeGraphicsKey();
        stats.plan_key_mismatches += !planned;
    }
    if (!planned) {
        stats.plan_fallbacks += plan_enabled;
        if (!PrepareUserData() || (indexed && !PrepareIndexBuffer()) ||
            !PreparePipeline(MakeGraphicsKey()) ||
            !be.bindings->Prepare(*pipeline_info, native_regs.Get())) {
            ++stats.draws_skipped;
            return;
        }
    } else {
        native_regs.ApplyUserData(entry->user_data);
        if (vertex_rec_valid) {
            std::ranges::copy(entry->vertex_table, vertex_sharps.begin());
            vertex_sharp_count = static_cast<u32>(entry->vertex_table.size());
            native_regs.SetVertexTable(
                entry->vertex_table.empty() ? 0 : reinterpret_cast<u64>(vertex_sharps.data()));
        }
        if (indexed && !PrepareIndexBuffer()) {
            ++stats.plan_fallbacks;
            ++stats.draws_skipped;
            return;
        }
        if (be.bindings->PreparePlanned(entry->packet)) {
            pipeline_info = &entry->info;
            ++stats.plan_used;
        } else {
            ++stats.plan_fallbacks;
            if (!PrepareUserData() || !PreparePipeline(MakeGraphicsKey()) ||
                !be.bindings->Prepare(*pipeline_info, native_regs.Get())) {
                ++stats.draws_skipped;
                return;
            }
        }
    }
    const GraphicsPipelineInfo& info = *pipeline_info;

    be.target->FlushPendingBarriers();

    // 2. Then rendering, and only plain recording from here on.
    if (!EnsureRendering()) {
        ++stats.draws_skipped;
        return;
    }
    SyncCommandBuffer();
    Record([&](auto& cmd) {
        if (bound_pipeline != info.pipeline) {
            cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, info.pipeline);
            bound_pipeline = info.pipeline;
            ++stats.pipeline_binds;
        }
        be.bindings->Record(info);
        if (indexed && index.needs_bind) {
            cmd.bindIndexBuffer(index.buffer, index.offset,
                                index.bound_32bit ? vk::IndexType::eUint32
                                                  : vk::IndexType::eUint16);
            index.needs_bind = false;
        }
        FlushDynamicState(cmd);

        // Real bases go to Vulkan; the recompiled shader reads gl_BaseVertex / gl_BaseInstance
        // where GCN read the user SGPRs at pipeline+0x124/+0x125 (spec 5.2).
        const u32 instances = d.instance_count ? d.instance_count : 1; // GCN treats 0 as 1
        if (indexed) {
            cmd.drawIndexed(d.count, instances, d.first, d.base_vertex, d.first_instance);
        } else {
            cmd.draw(d.count, instances, d.first, d.first_instance);
        }
    });
    be.target->EndDraw();
    ++stats.draws;
    if (CollectPassCensus()) [[unlikely]] {
        NoteCensusDraw(d, indexed);
    }
    if (pass.trace && d.count != 0) [[unlikely]] {
        TracePassWrites(false);
    }
    if (note_draws) [[unlikely]] {
        NoteDrawIdentity();
    }
}

void IrTranslator::TracePassWrites(bool clear) {
    const auto note = [&](u32 slot, const AttachmentRef& attachment, bool written) {
        if (!written || (!clear && (pass.trace_writes & (1u << slot)))) {
            return;
        }
        be.bindings->NotePassTraceWrite({
            .attachment = attachment,
            .viewport = ds.viewport,
            .scissor = ds.scissor,
            .pipeline = clear ? 0 : rc2_pipeline,
            .graphics = clear ? nullptr : pipeline_info,
            .slot = slot,
            .layers = pass.desc.layers,
            .clear = clear,
        });
        if (!clear) {
            pass.trace_writes |= 1u << slot;
        }
    };
    if (pass.color_valid[0]) {
        note(0, pass.color[0], clear ? pass.desc.color[0].clear : bool(ds.write_mask[0]));
    }
    note(8, pass.depth, clear ? pass.desc.depth.clear_depth : ds.depth_test && ds.depth_write);
}

void IrTranslator::NoteCensusPass() {
    CensusPass info{};
    info.color_count = pass.desc.color_count;
    info.width = pass.desc.width;
    info.height = pass.desc.height;
    info.layers = pass.desc.layers;
    for (u32 i = 0; i < pass.desc.color_count; ++i) {
        if (!pass.color_valid[i]) {
            continue;
        }
        info.color_views[i] = reinterpret_cast<u64>(static_cast<VkImageView>(pass.color[i].view));
        info.color[i] = pass.color[i].format;
        info.color_samples[i] = static_cast<u32>(pass.color[i].samples);
        info.samples = std::max(info.samples, info.color_samples[i]);
        info.clear_color_mask |= u32{pass.desc.color[i].clear} << i;
    }
    if (pass.depth_valid) {
        info.depth_view = reinterpret_cast<u64>(static_cast<VkImageView>(pass.depth.view));
        info.depth = pass.depth.format;
        info.depth_samples = static_cast<u32>(pass.depth.samples);
        info.samples = std::max(info.samples, info.depth_samples);
        info.clear_depth = pass.desc.depth.clear_depth;
        info.clear_stencil = pass.desc.depth.clear_stencil;
    }
    be.bindings->NotePass(info);
}

void IrTranslator::NoteCensusDraw(const DrawRec& d, bool indexed) {
    std::array<u64, MaxVertexAttributes> addresses{};
    u32 count = 0;
    if (vertex_rec_valid) {
        // PrepareUserData (or the planned draw) already rebuilt the table.
        count = vertex_sharp_count;
        for (u32 i = 0; i < count; ++i) {
            addresses[i] = u64{vertex_sharps[i][0]} | u64{vertex_sharps[i][1] & 0xfff} << 32;
        }
    }
    CensusDraw draw{.pipeline = rc2_pipeline,
                    .index_address = indexed ? index.address : 0,
                    .vertex_addresses = std::span{addresses}.first(count),
                    .vertex_table_hash =
                        XXH3_64bits(vertex_sharps.data(), count * sizeof(VertexSharp)),
                    .first = d.first,
                    .count = d.count,
                    .base_vertex = indexed ? static_cast<s32>(d.base_vertex) : 0,
                    .instances = d.instance_count ? d.instance_count : 1,
                    .first_instance = d.first_instance,
                    .index_bits = indexed ? (index.bound_32bit ? 32u : 16u) : 0u,
                    .primitive = d.prim,
                    .indexed = indexed};
    be.bindings->NoteCensusDraw(draw);
}

void IrTranslator::NoteDrawIdentity() {
    identity.pipeline = rc2_pipeline;
    be.bindings->NoteDraw(identity);
}

/// The handle FreezeRecord replaced in value `index` of the record, null when it replaced none.
const ListSnapshot::FrozenHandle* IrTranslator::FindFrozenHandle(const u8* rec, u32 index) const {
    if (!current_snapshot || current_snapshot->frozen_handles.empty()) {
        return nullptr;
    }
    const auto& bytes = current_snapshot->bytes;
    const auto at = reinterpret_cast<uintptr_t>(rec);
    const auto begin = reinterpret_cast<uintptr_t>(bytes.data());
    if (at < begin || at >= begin + bytes.size()) {
        return nullptr; // a called list, never frozen
    }
    const u32 offset = static_cast<u32>(at - begin);
    const auto& handles = current_snapshot->frozen_handles;
    const auto it =
        std::ranges::lower_bound(handles, offset, {}, &ListSnapshot::FrozenHandle::record);
    if (handles.end() - it <= static_cast<std::ptrdiff_t>(index) || it[index].record != offset) {
        return nullptr;
    }
    return &it[index];
}

template <typename Cmd>
void IrTranslator::FlushDynamicState(Cmd& cmd) {
    if (!dirty) {
        return;
    }
    if (dirty & DirtyViewport) {
        cmd.setViewportWithCount(ds.viewport);
    }
    if (dirty & DirtyScissor) {
        cmd.setScissorWithCount(ds.scissor);
    }
    if (dirty & DirtyRaster) {
        cmd.setCullMode(ds.cull);
        cmd.setFrontFace(ds.front_face);
        cmd.setPolygonModeEXT(ds.polygon_mode);
        cmd.setDepthClampEnableEXT(ds.depth_clamp);
        cmd.setDepthBiasEnable(ds.depth_bias);
        cmd.setDepthBias(ds.bias_constant, 0.0f, ds.bias_slope);
    }
    if (dirty & DirtyDepthStencil) {
        cmd.setDepthTestEnable(ds.depth_test);
        cmd.setDepthWriteEnable(ds.depth_write);
        cmd.setDepthCompareOp(ds.depth_compare);
        cmd.setStencilTestEnable(ds.stencil_test);
        cmd.setStencilOp(vk::StencilFaceFlagBits::eFront, ds.front.failOp, ds.front.passOp,
                         ds.front.depthFailOp, ds.front.compareOp);
        cmd.setStencilOp(vk::StencilFaceFlagBits::eBack, ds.back.failOp, ds.back.passOp,
                         ds.back.depthFailOp, ds.back.compareOp);
        cmd.setStencilCompareMask(vk::StencilFaceFlagBits::eFrontAndBack, ds.stencil_read_mask);
        cmd.setStencilWriteMask(vk::StencilFaceFlagBits::eFrontAndBack, ds.stencil_write_mask);
    }
    if (dirty & DirtyStencilRef) {
        cmd.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack, ds.stencil_ref);
    }
    if (dirty & DirtyDepthBoundsEnable) {
        cmd.setDepthBoundsTestEnable(ds.depth_bounds_test);
    }
    if (dirty & DirtyDepthBounds) {
        cmd.setDepthBounds(ds.depth_bounds_min, ds.depth_bounds_max);
    }
    if (dirty & DirtyBlend) {
        cmd.setColorBlendEnableEXT(0, ds.blend_enable);
        cmd.setColorBlendEquationEXT(0, ds.blend_eq);
        cmd.setColorWriteMaskEXT(0, ds.write_mask);
    }
    if (dirty & DirtyBlendConstants) {
        cmd.setBlendConstants(ds.blend_constants.data());
    }
    if (dirty & DirtyTopology) {
        cmd.setPrimitiveTopology(ds.topology);
    }
    if (dirty & DirtyFixed) {
        cmd.setRasterizerDiscardEnable(false);
        cmd.setPrimitiveRestartEnable(false);
        cmd.setLineWidth(1.0f);
    }
    dirty = 0;
}

// ---------------------------------------------------------------------------------------------
// State records
// ---------------------------------------------------------------------------------------------

void IrTranslator::SetVertexBufferViews(const u8* rec, u16 size) {
    vertex_rec_valid = size <= MaxVertexRecord;
    if (vertex_rec_valid) {
        std::memcpy(vertex_rec.data(), rec, size);
    }
}

void IrTranslator::SetBindRanges(const u8* rec, u16 size, Op op) {
    const BindRangesRec b = DecodeBindRanges(rec);
    const u32 by_size = size > 5 ? (size - 5u) / 8u : 0u;
    const u32 count = std::min<u32>(b.count, by_size);
    const u32 kind = (static_cast<u32>(op) - static_cast<u32>(Op::GraphicsLocalConstants)) % 3;
    const bool compute = op >= Op::ComputeLocalConstants;
    BindRanges& dst = compute ? compute_ranges : ranges;
    for (u32 k = 0; k < count; ++k) {
        const u32 i = b.first + k;
        if (i >= MaxBindRanges) {
            LOG_ERROR(Render_Vulkan, "native IR: bind range {} out of bounds", i);
            break;
        }
        BindRange r{.op = static_cast<u8>(op), .raw = Rd<u64>(b.values, 8 * k)};
        switch (kind) {
        case 0: // LocalConstants (STAGE3 2, 3A)
            r.address = ConstantRangeAddress(r.raw);
            r.size = ConstantRangeBytes(r.raw);
            break;
        case 1: { // LocalTables: heap bit 0, page bits 13-24, offset per heap
            const u32 heap = static_cast<u32>(r.raw & 1);
            const u32 page = static_cast<u32>((r.raw >> 13) & 0xfff);
            const u64 offset =
                heap == 0 ? (r.raw >> 36) & 0xfffffe0ull : (r.raw >> 37) & 0x7fffff0ull;
            const u64 base = be.resolver->DescriptorPageAddress(heap, page);
            r.address = base ? base + offset : 0;
            if (r.address) {
                be.resolver->NoteTableRead(r.address);
            }
            break;
        }
        default: // PermTables: object pointer, GPU address at +0x48
            r.address = r.raw ? RdGuest<u64>(r.raw, 0x48) : 0;
            break;
        }
        dst[i] = r;
        if (note_draws && !compute) [[unlikely]] {
            const auto* frozen = kind == 0 ? FindFrozenHandle(rec, k) : nullptr;
            identity.kinds[i] = frozen ? frozen->kind : static_cast<SlotKind>(kind);
            identity.values[i] = frozen ? frozen->raw : r.raw;
            // A frozen record's value is the table address the handle resolved to.
            identity.addresses[i] = frozen ? r.raw : r.address;
        }
    }
    if (compute) {
        // Kept so a compute path can start from them; nothing consumes them yet.
        Stub(op, "compute bind ranges stored, no compute path");
    }
}

void IrTranslator::SetRasterizer(const u8* rec) {
    const RasterizerRec r = DecodeRasterizer(rec);
    ds.polygon_mode = (r.flags & 1) ? vk::PolygonMode::eLine : vk::PolygonMode::eFill;
    ds.cull = MapCull(r.flags);
    ds.front_face = (r.flags & 8) ? vk::FrontFace::eCounterClockwise : vk::FrontFace::eClockwise;
    ds.depth_clamp = (r.flags & 0x10) == 0;
    ds.depth_bias = r.depth_bias != 0 || r.slope_scale != 0.0f;
    // Constant in units of the format's minimum difference, slope unscaled (spec 5.5, I: check
    // shadow acne on D32 targets in a capture).
    ds.bias_constant = static_cast<f32>(r.depth_bias);
    ds.bias_slope = r.slope_scale;
    native_regs.SetRasterizer(r);
    dirty |= DirtyRaster;
}

void IrTranslator::SetDepthStencil(const u8* rec) {
    const DepthStencilRec r = DecodeDepthStencil(rec);
    ds.depth_test = (r.flags & 1) != 0;
    ds.depth_write = (r.flags & 2) != 0;
    ds.stencil_test = (r.flags & 4) != 0;
    ds.depth_compare = MapCompare((r.flags >> 3) & 7);
    ds.stencil_read_mask = r.read_mask;
    ds.stencil_write_mask = r.write_mask;
    ds.front = DecodeFace(r.front);
    ds.back = DecodeFace(r.back);
    native_regs.SetDepthStencilEnabled((r.flags & 7) != 0);
    dirty |= DirtyDepthStencil;
}

void IrTranslator::SetBlend(const u8* rec, u16 size) {
    const u32 n = BlendEntryCount(size);
    const bool independent = (rec[3] & BlendIndependentFlag) != 0;
    for (u32 i = 0; i < 8; ++i) {
        const u32 src = independent ? i : 0;
        if (src >= n) {
            ds.blend_enable[i] = vk::False;
            ds.write_mask[i] = {};
            continue;
        }
        const BlendEntryRec e = DecodeBlendEntry(rec, src);
        ds.blend_enable[i] = (e.bits & 1) ? vk::True : vk::False;
        ds.blend_eq[i] = vk::ColorBlendEquationEXT{
            .srcColorBlendFactor = MapBlendFactor((e.bits >> 1) & 0x1f, false),
            .dstColorBlendFactor = MapBlendFactor((e.bits >> 8) & 0x1f, false),
            .colorBlendOp = MapBlendOp((e.bits >> 13) & 7),
            .srcAlphaBlendFactor = MapBlendFactor((e.bits >> 16) & 0x1f, true),
            .dstAlphaBlendFactor = MapBlendFactor((e.bits >> 24) & 0x1f, true),
            .alphaBlendOp = MapBlendOp((e.bits >> 29) & 7),
        };
        // RGBA bits 0-3 match VkColorComponentFlags.
        ds.write_mask[i] = vk::ColorComponentFlags(e.write_mask & 0xf);
    }
    u32 target_mask = 0;
    for (u32 i = 0; i < 8; ++i) {
        target_mask |= static_cast<u32>(ds.write_mask[i]) << (4 * i);
    }
    native_regs.SetColorTargetMask(target_mask);
    native_regs.SetBlend(rec, size);
    dirty |= DirtyBlend;
}

// ---------------------------------------------------------------------------------------------
// Barriers and copies
// ---------------------------------------------------------------------------------------------

void IrTranslator::ResourceTransition(const u8* rec, u16 size) {
    const u32 n = TransitionCount(rec, size);
    scratch_barriers.clear();
    vk::MemoryBarrier2 mem{};
    bool need_mem = false;
    for (u32 i = 0; i < n; ++i) {
        const TransitionEntry e = DecodeTransition(rec, i);
        if ((e.flags & 0xf) == TransitionKindIgnored) {
            continue;
        }
        if ((e.flags & 0x200) && !logged_size[static_cast<u8>(Op::ResourceTransition)]) {
            // TODO(dump 1): decode the 8 range bytes; the whole resource is transitioned now.
            logged_size.set(static_cast<u8>(Op::ResourceTransition));
            LOG_WARNING(Render_Vulkan, "native IR: subresource transition, whole image used");
        }
        const StateSync before = MapState(e.before, false);
        if (e.resource) {
            const ResourceRef r = be.resolver->ResolveResource(e.resource, false);
            if (r.kind == ResourceRef::Kind::Image) {
                const bool depth = static_cast<bool>(
                    r.image.aspect & (vk::ImageAspectFlagBits::eDepth |
                                      vk::ImageAspectFlagBits::eStencil));
                const StateSync after = MapState(e.after, depth);
                // The tracker supplies the real old layout; the record's "before" is not trusted.
                be.images->Transition(r.image, SubRange{}, after.layout, after.access,
                                      after.stages, scratch_barriers);
                continue;
            }
            if (r.kind == ResourceRef::Kind::None) {
                continue; // nothing we own
            }
        }
        // Null resource (global barrier) or a buffer: a memory dependency.
        const StateSync after = MapState(e.after, false);
        mem.srcStageMask |= before.stages;
        mem.srcAccessMask |= before.access & AnyWrite;
        mem.dstStageMask |= after.stages;
        mem.dstAccessMask |= after.access;
        need_mem = true;
    }
    if (scratch_barriers.empty() && !need_mem) {
        return;
    }
    // Barriers can't sit inside dynamic rendering (spec 5.9): end it, the next draw resumes
    // with LOAD.
    be.target->FlushPendingBarriers();
    LeaveRendering();
    if (need_mem && !mem.srcAccessMask) {
        mem.srcAccessMask = vk::AccessFlagBits2::eMemoryWrite;
    }
    Barrier(need_mem ? &mem : nullptr);
}

void IrTranslator::BufferCopyBarrier(vk::CommandBuffer cmd, bool before) {
    const vk::MemoryBarrier2 mem =
        before ? vk::MemoryBarrier2{
                     .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                     .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                     .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
                     .dstAccessMask =
                         vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite,
                 }
               : vk::MemoryBarrier2{
                     .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
                     .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                     .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                     .dstAccessMask =
                         vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                 };
    cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &mem});
}

void IrTranslator::CopyResource(const u8* rec) {
    const CopyResourceRec c = DecodeCopyResource(rec);
    const ResourceRef src = be.resolver->ResolveResource(c.src, false);
    const ResourceRef dst = be.resolver->ResolveResource(c.dst, true);
    if (src.kind == ResourceRef::Kind::None || dst.kind == ResourceRef::Kind::None) {
        LOG_WARNING(Render_Vulkan, "native IR: CopyResource with an unresolved resource");
        return;
    }
    if (src.kind != dst.kind) {
        // TODO: buffer <-> image needs the buffer's row pitch and tiling (PS4 copies these with
        // the retiling shader 0x31950). Run 7 doesn't say which kinds its 94 copies used.
        Stub(Op::CopyResource, "buffer/image copy");
        return;
    }
    be.target->FlushPendingBarriers();
    LeaveRendering();
    SyncCommandBuffer();
    if (src.kind == ResourceRef::Kind::Buffer) {
        const u64 bytes = std::min(src.buffer.size, dst.buffer.size);
        if (!bytes) {
            return;
        }
        const vk::CommandBuffer cmd = be.target->Cmd();
        BufferCopyBarrier(cmd, true);
        cmd.copyBuffer(src.buffer.buffer, dst.buffer.buffer,
                       vk::BufferCopy{src.buffer.offset, dst.buffer.offset, bytes});
        BufferCopyBarrier(cmd, false);
        ++stats.copies;
        return;
    }

    const ImageRef& s = src.image;
    const ImageRef& t = dst.image;
    scratch_barriers.clear();
    be.images->Transition(s, SubRange{}, vk::ImageLayout::eTransferSrcOptimal,
                          vk::AccessFlagBits2::eTransferRead, vk::PipelineStageFlagBits2::eCopy,
                          scratch_barriers);
    be.images->Transition(t, SubRange{}, vk::ImageLayout::eTransferDstOptimal,
                          vk::AccessFlagBits2::eTransferWrite, vk::PipelineStageFlagBits2::eCopy,
                          scratch_barriers);
    Barrier(nullptr);
    // Formats are assumed copy-compatible: the PS4 copies bit for bit with a shader.
    const vk::ImageAspectFlags aspect = s.aspect & t.aspect;
    const u32 mips = std::min(s.mips, t.mips);
    const u32 layers = std::min(s.layers, t.layers);
    std::array<vk::ImageCopy, 16> regions{};
    const u32 count = std::min<u32>(mips, static_cast<u32>(regions.size()));
    for (u32 m = 0; m < count; ++m) {
        regions[m] = vk::ImageCopy{
            .srcSubresource = {aspect, m, 0, layers},
            .srcOffset = {0, 0, 0},
            .dstSubresource = {aspect, m, 0, layers},
            .dstOffset = {0, 0, 0},
            .extent = {std::min(MipExtent(s.width, m), MipExtent(t.width, m)),
                       std::min(MipExtent(s.height, m), MipExtent(t.height, m)),
                       std::min(MipExtent(s.depth, m), MipExtent(t.depth, m))},
        };
    }
    be.target->Cmd().copyImage(s.image, vk::ImageLayout::eTransferSrcOptimal, t.image,
                               vk::ImageLayout::eTransferDstOptimal, count, regions.data());
    ++stats.copies;
}

void IrTranslator::CopySubresource(const u8* rec) {
    const CopySubresourceRec c = DecodeCopySubresource(rec);
    const ResourceRef src = be.resolver->ResolveResource(c.src, false);
    const ResourceRef dst = be.resolver->ResolveResource(c.dst, true);
    if (src.kind == ResourceRef::Kind::None || dst.kind == ResourceRef::Kind::None) {
        LOG_WARNING(Render_Vulkan, "native IR: CopySubresource with an unresolved resource");
        return;
    }
    if (src.kind != dst.kind) {
        // TODO: same as CopyResource; needs the pitch of the buffer side.
        Stub(Op::CopySubresource, "buffer/image copy");
        return;
    }
    be.target->FlushPendingBarriers();
    LeaveRendering();
    SyncCommandBuffer();
    if (src.kind == ResourceRef::Kind::Buffer) {
        // Box left/right as the byte range (I).
        const u64 src_off = c.box_valid ? c.src_box[0] : 0;
        const u64 dst_off = c.dst_xyz[0];
        if (src_off >= src.buffer.size || dst_off >= dst.buffer.size) {
            return;
        }
        u64 bytes = c.box_valid ? u64(c.src_box[3]) - c.src_box[0] : src.buffer.size;
        bytes = std::min({bytes, src.buffer.size - src_off, dst.buffer.size - dst_off});
        if (!bytes || (c.box_valid && c.src_box[3] <= c.src_box[0])) {
            return;
        }
        const vk::CommandBuffer cmd = be.target->Cmd();
        BufferCopyBarrier(cmd, true);
        cmd.copyBuffer(
            src.buffer.buffer, dst.buffer.buffer,
            vk::BufferCopy{src.buffer.offset + src_off, dst.buffer.offset + dst_off, bytes});
        BufferCopyBarrier(cmd, false);
        ++stats.copies;
        return;
    }

    // D3D subresource index: mip = sub % mips, layer = sub / mips (I).
    const ImageRef& s = src.image;
    const ImageRef& t = dst.image;
    const u32 smips = std::max(s.mips, 1u);
    const u32 tmips = std::max(t.mips, 1u);
    const u32 smip = static_cast<u32>(c.src_sub % smips);
    const u32 slayer = static_cast<u32>(c.src_sub / smips);
    const u32 tmip = static_cast<u32>(c.dst_sub % tmips);
    const u32 tlayer = static_cast<u32>(c.dst_sub / tmips);
    if (slayer >= std::max(s.layers, 1u) || tlayer >= std::max(t.layers, 1u)) {
        LOG_WARNING(Render_Vulkan, "native IR: CopySubresource index out of range");
        return;
    }
    vk::Offset3D src_offset{0, 0, 0};
    vk::Extent3D extent{MipExtent(s.width, smip), MipExtent(s.height, smip),
                        MipExtent(s.depth, smip)};
    if (c.box_valid) {
        src_offset = vk::Offset3D{static_cast<s32>(c.src_box[0]), static_cast<s32>(c.src_box[1]),
                                  static_cast<s32>(c.src_box[2])};
        extent = vk::Extent3D{c.src_box[3] - c.src_box[0], c.src_box[4] - c.src_box[1],
                              std::max(c.src_box[5] - c.src_box[2], 1u)};
    }
    const vk::Offset3D dst_offset{static_cast<s32>(c.dst_xyz[0]), static_cast<s32>(c.dst_xyz[1]),
                                  static_cast<s32>(c.dst_xyz[2])};
    // Clamp to the destination mip so a wrong guess can't write out of bounds.
    extent.width = std::min(extent.width, MipExtent(t.width, tmip) - std::min<u32>(
                                                                          dst_offset.x,
                                                                          MipExtent(t.width, tmip)));
    extent.height = std::min(extent.height, MipExtent(t.height, tmip) -
                                                std::min<u32>(dst_offset.y, MipExtent(t.height, tmip)));
    extent.depth = std::min(extent.depth, MipExtent(t.depth, tmip) -
                                              std::min<u32>(dst_offset.z, MipExtent(t.depth, tmip)));
    if (!extent.width || !extent.height || !extent.depth) {
        return;
    }
    scratch_barriers.clear();
    be.images->Transition(s, SubRange{smip, 1, slayer, 1}, vk::ImageLayout::eTransferSrcOptimal,
                          vk::AccessFlagBits2::eTransferRead, vk::PipelineStageFlagBits2::eCopy,
                          scratch_barriers);
    be.images->Transition(t, SubRange{tmip, 1, tlayer, 1}, vk::ImageLayout::eTransferDstOptimal,
                          vk::AccessFlagBits2::eTransferWrite, vk::PipelineStageFlagBits2::eCopy,
                          scratch_barriers);
    Barrier(nullptr);
    const vk::ImageAspectFlags aspect = s.aspect & t.aspect;
    const vk::ImageCopy region{
        .srcSubresource = {aspect, smip, slayer, 1},
        .srcOffset = src_offset,
        .dstSubresource = {aspect, tmip, tlayer, 1},
        .dstOffset = dst_offset,
        .extent = extent,
    };
    be.target->Cmd().copyImage(s.image, vk::ImageLayout::eTransferSrcOptimal, t.image,
                               vk::ImageLayout::eTransferDstOptimal, 1, &region);
    ++stats.copies;
}

// ---------------------------------------------------------------------------------------------
// Calls
// ---------------------------------------------------------------------------------------------

void IrTranslator::CallCommandList(const u8* rec) {
    const u64 head = DecodeCallCommandListHead(rec);
    if (!head) {
        return;
    }
    if (call_depth >= MaxCallDepth) {
        LOG_ERROR(Render_Vulkan, "native IR: CallCommandList nested deeper than {}",
                  MaxCallDepth);
        return;
    }
    // Same encoder state, same command buffer (spec 5.14): translate inline.
    ++call_depth;
    TranslateChunks(head);
    --call_depth;
}

} // namespace Vulkan::NativeIr

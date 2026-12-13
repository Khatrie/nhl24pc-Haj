// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native IR, Stage 4): translates RenderCore2 IR command lists straight into Vulkan
// commands. This replaces what the PS4 encoder (handlers at [encoder+8+8*op], dispatcher
// 0x2f640) did with PM4. Spec: nhl24-zero-emu/DRAW_COMMANDS.md; record layouts: ir_format.h.
//
// Coverage (run 7, native/STAGE4_COMMAND_STREAM.md): the 23 ops a live match runs are
// translated fully (1, 2, 3, 4, 6, 10, 17, 18, 22, 23, 24, 25, 26, 27, 29, 30, 32, 33, 34,
// 35-37, 41), plus the two pure state ops 21 and 47 and the call op 12. Ops the match never ran
// (5, 7, 8, 9, 13, 19, 31, 38-40, 42-45, 53, 54) are stubs: each logs once with "UNSEEN" and is
// skipped. A stub is reached only if the game does something run 7 didn't see, so that log is
// the signal to finish it.

#pragma once

#include <array>
#include <bitset>
#include <unordered_map>
#include <vector>

#include "video_core/renderer_vulkan/native_ir/ir_format.h"
#include "video_core/renderer_vulkan/native_ir/native_backend.h"

namespace Vulkan::NativeIr {

/// Counters for one Translate call (and running totals), for the diagnostic log and the test.
struct TranslateStats {
    u64 records = 0;
    u64 draws = 0;
    u64 draws_skipped = 0; ///< no pipeline, no pass, unknown primitive
    u64 passes = 0;
    u64 render_resumes = 0; ///< rendering re-begun after a barrier, copy or cache upload
    u64 barriers = 0;
    u64 pipeline_binds = 0;
    u64 vertex_tables = 0;
    u64 copies = 0;
    u64 stubs_hit = 0;
};

class IrTranslator {
public:
    explicit IrTranslator(const Backend& backend);

    /// Translates the command list object an execute call receives. Its chunk chain starts at
    /// [list+0xb8] (C for called lists, 0x647f0; I that submitted lists use the same field).
    void TranslateList(u64 list_object);

    /// Translates a chain of nodes {u8* records +0, next +0x10}. Each node's records run until
    /// End (op 1), as in 0x33310; the u32 at +8 (chunk size in 3.6) is not read there, so it is
    /// not trusted here either.
    void TranslateChunks(u64 first_chunk);

    /// Translates one run of records until End.
    void TranslateRecords(const u8* records);

    /// Ends an open pass (the IR should have closed it) and forgets per-command-buffer state.
    /// Call when the caller is about to submit the command buffer.
    void FinishSubmit();

    [[nodiscard]] const TranslateStats& Stats() const noexcept {
        return stats;
    }

private:
    // --- dispatch -------------------------------------------------------------------------
    void Dispatch(const u8* rec, u16 size);
    void Stub(Op op, const char* what);
    void CheckSize(Op op, u16 size);

    // --- render passes ----------------------------------------------------------------------
    void BeginRenderPass(const u8* rec);
    void EndRenderPass();
    void TransitionAttachments();
    void Barrier(const vk::MemoryBarrier2* mem);
    bool EnsureRendering();
    void LeaveRendering();

    // --- draws ------------------------------------------------------------------------------
    void Draw(const DrawRec& d, bool indexed);
    bool PreparePipeline();
    bool PrepareVertexTable();
    bool PrepareIndexBuffer();
    void SyncCommandBuffer();
    void InvalidateRecorded();
    void FlushDynamicState(vk::CommandBuffer cmd);

    // --- state records ----------------------------------------------------------------------
    void SetVertexBufferViews(const u8* rec, u16 size);
    void SetVertexBufferViewDescs(const u8* rec, u16 size);
    void SetBindRanges(const u8* rec, u16 size, Op op);
    void SetRasterizer(const u8* rec);
    void SetDepthStencil(const u8* rec);
    void SetBlend(const u8* rec, u16 size);

    // --- barriers and copies ----------------------------------------------------------------
    void ResourceTransition(const u8* rec, u16 size);
    void CopyResource(const u8* rec);
    void CopySubresource(const u8* rec);
    void BufferCopyBarrier(vk::CommandBuffer cmd, bool before);

    // --- calls ------------------------------------------------------------------------------
    void CallCommandList(const u8* rec);

    Backend be;
    TranslateStats stats{};
    u32 call_depth = 0;
    std::bitset<NumOps> logged_stub{};
    std::bitset<NumOps> logged_size{};

    // Command buffer the state below was recorded into. When the target hands out another one
    // (a cache submitted), everything is re-emitted.
    vk::CommandBuffer recorded_cmd{};

    // Render pass.
    struct Pass {
        bool open = false;
        bool special_logged = false;
        u64 serial = 0;
        PassDesc desc{};
        std::array<AttachmentRef, 8> color{};
        std::array<bool, 8> color_valid{};
        AttachmentRef depth{};
        bool depth_valid = false;
        bool depth_bounds = false;
    } pass;

    // Pipeline.
    u64 rc2_pipeline = 0;
    u64 key_pass_serial = ~0ull;
    u64 key_pipeline = 0;
    const GraphicsPipelineInfo* pipeline_info = nullptr;
    const GraphicsPipelineInfo* bound_info = nullptr;
    std::unordered_map<GraphicsKey, const GraphicsPipelineInfo*, GraphicsKeyHash> pipeline_memo;

    // Vertex streams (ops 29/30), by input slot.
    static constexpr u32 MaxVertexStreams = 32;
    std::array<VertexStreamRec, MaxVertexStreams> streams{};
    u32 stream_count = 0;
    std::array<VertexStreamEntry, MaxVertexStreams> table{}; ///< last table written
    u32 table_count = ~0u;
    u64 vertex_table_address = 0;
    bool push_dirty = true;

    // Index buffer (ops 32/33). Resolved again on every indexed draw (the cache uploads CPU
    // writes on lookup), rebound only when the result changes.
    struct Index {
        u64 address = 0;
        u32 size_bytes = 0;
        bool is_32bit = false;
        bool valid = false;
        bool needs_bind = true;
        vk::Buffer buffer{};
        u64 offset = 0;
        bool bound_32bit = false;
    } index;

    std::vector<vk::ImageMemoryBarrier2> scratch_barriers;

    // Bindings (ops 35-37 graphics, 38-40 compute).
    BindRanges ranges{};
    BindRanges compute_ranges{};
    u32 ranges_dirty = ~0u;
    bool bindings_full = true;

    // Dynamic state the IR asked for, flushed before each draw by dirty group.
    enum Dirty : u32 {
        DirtyViewport = 1u << 0,
        DirtyScissor = 1u << 1,
        DirtyRaster = 1u << 2,
        DirtyDepthStencil = 1u << 3,
        DirtyStencilRef = 1u << 4,
        DirtyDepthBoundsEnable = 1u << 5,
        DirtyDepthBounds = 1u << 6,
        DirtyBlend = 1u << 7,
        DirtyBlendConstants = 1u << 8,
        DirtyTopology = 1u << 9,
        DirtyFixed = 1u << 10,
        DirtyAll = (1u << 11) - 1,
    };
    u32 dirty = DirtyAll;
    struct DynState {
        vk::Viewport viewport{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
        vk::Rect2D scissor{{0, 0}, {1, 1}};
        vk::CullModeFlags cull = vk::CullModeFlagBits::eNone;
        vk::FrontFace front_face = vk::FrontFace::eClockwise;
        vk::PolygonMode polygon_mode = vk::PolygonMode::eFill;
        bool depth_clamp = false;
        bool depth_bias = false;
        f32 bias_constant = 0.0f;
        f32 bias_slope = 0.0f;
        bool depth_test = false;
        bool depth_write = false;
        vk::CompareOp depth_compare = vk::CompareOp::eAlways;
        bool stencil_test = false;
        vk::StencilOpState front{};
        vk::StencilOpState back{};
        u32 stencil_read_mask = 0xff;
        u32 stencil_write_mask = 0xff;
        u32 stencil_ref = 0;
        bool depth_bounds_test = false;
        f32 depth_bounds_min = 0.0f;
        f32 depth_bounds_max = 1.0f;
        std::array<vk::Bool32, 8> blend_enable{};
        std::array<vk::ColorBlendEquationEXT, 8> blend_eq{};
        std::array<vk::ColorComponentFlags, 8> write_mask{};
        std::array<f32, 4> blend_constants{};
        vk::PrimitiveTopology topology = vk::PrimitiveTopology::eTriangleList;
        u8 last_prim = 4;
    } ds;
};

} // namespace Vulkan::NativeIr

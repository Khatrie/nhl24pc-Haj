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
#include <deque>
#include <vector>

#include "video_core/renderer_vulkan/native_ir/ir_format.h"
#include "video_core/renderer_vulkan/native_ir/native_backend.h"
#include "video_core/renderer_vulkan/native_ir/native_regs.h"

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
    u64 planned_draws = 0;
    u64 plan_used = 0;
    u64 plan_key_mismatches = 0;
    u64 plan_fallbacks = 0;
};

struct DrawPlanEntry {
    const u8* record = nullptr;
    u64 called_records = 0;
    bool eligible = false;
    GraphicsKey key{};
    GraphicsPipelineInfo info{};
    NativeRegs::UserData user_data;
    std::vector<VertexSharp> vertex_table;
    u32 packet = 0;
};

struct DrawPlan {
    std::vector<DrawPlanEntry> draws;
    u64 called_records = 0;
};

class DrawPlanner {
public:
    virtual ~DrawPlanner() = default;
    virtual void ResolveDraw(DrawPlanEntry& entry, const AmdGpu::Regs& regs) = 0;
};

/// A command list's record runs, copied when the game executes the list so the translator can
/// run it later on the GPU thread after the game has recycled the list memory.
struct ListSnapshot {
    std::vector<u8> bytes;    ///< every run, each ending with its End record
    std::vector<u32> runs;    ///< start offset of each run in `bytes`
    u64 encoder = 0;          ///< the RC2 encoder the list was executed on
    std::deque<std::array<u8, 0x40>> blocks; ///< guest blocks the records point at, copied
    /// Bind stats only: the table handles FreezeRecord replaced with addresses, one entry per
    /// value, in record order.
    struct FrozenHandle {
        u32 record; ///< offset of the record in `bytes`
        SlotKind kind;
        u64 raw;
    };
    std::vector<FrozenHandle> frozen_handles;
};

/// Copies the record runs of a list (chunk chain at [list+0xb8]). False when a run is malformed.
bool SnapshotList(u64 list_object, ListSnapshot& out);

/// Appends the (address, bytes) of every LocalConstants range in the list and the lists it calls.
void CollectConstantRanges(const ListSnapshot& snapshot, std::vector<std::pair<u64, u32>>& out);

/// Rewrites the record at `offset` in `snapshot.bytes` so it no longer depends on guest memory
/// the game reuses before the GPU thread translates it (encoder pages, CB/DB blocks, vertex views,
/// resource GPU addresses). Runs on the encoding thread, right after the record is copied.
void FreezeRecord(ListSnapshot& snapshot, std::size_t offset, u64 encoder);

class IrTranslator {
public:
    explicit IrTranslator(const Backend& backend);
    IrTranslator(ResourceResolver& resolver, DrawPlanner& planner);

    /// Translates the command list object an execute call receives. Its chunk chain starts at
    /// [list+0xb8] (C for called lists, 0x647f0; I that submitted lists use the same field).
    void TranslateList(u64 list_object);

    /// Translates a list copied by SnapshotList.
    void TranslateSnapshot(const ListSnapshot& snapshot);
    void PlanSnapshot(const ListSnapshot& snapshot, DrawPlan& plan);
    void SetDrawPlan(const DrawPlan* plan, bool enabled);
    bool PlanStateValid() const {
        return plan_state_valid;
    }
    /// Seeds the registers the IR never sets from the command stream's live state.
    void SeedRegs(std::span<const u32> seed) {
        native_regs.Seed(seed);
    }

    /// Translates a chain of nodes {u8* records +0, next +0x10}. Each node's records run until
    /// End (op 1), as in 0x33310; the u32 at +8 (chunk size in 3.6) is not read there, so it is
    /// not trusted here either.
    void TranslateChunks(u64 first_chunk);

    /// Translates one run of records until End.
    void TranslateRecords(const u8* records);

    /// Leaves rendering and forgets per-command-buffer state. An open pass stays open: a list may
    /// continue it, and the next draw resumes it.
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
    void Draw(const u8* rec, const DrawRec& d, bool indexed);
    GraphicsKey MakeGraphicsKey() const;
    bool PreparePipeline(const GraphicsKey& key);
    bool PrepareUserData(DrawPlanEntry* entry = nullptr);
    bool SetDrawPrimitive(const DrawRec& d, bool indexed);
    void PlanDraw(const u8* rec, const DrawRec& d, bool indexed);
    const DrawPlanEntry* NextPlanEntry(const u8* rec);
    void InvalidatePlan();
    bool PrepareIndexBuffer();
    void SyncCommandBuffer();
    void InvalidateRecorded();
    template <typename Cmd>
    void FlushDynamicState(Cmd& cmd);
    /// Calls record with the target's stream, or with its command buffer when it has none.
    template <typename F>
    void Record(F&& record) {
        if (auto* stream = be.target->Stream()) {
            record(*stream);
        } else {
            vk::CommandBuffer cmd = be.target->Cmd();
            record(cmd);
        }
    }

    // --- state records ----------------------------------------------------------------------
    void SetVertexBufferViews(const u8* rec, u16 size);
    void SetBindRanges(const u8* rec, u16 size, Op op);
    const ListSnapshot::FrozenHandle* FindFrozenHandle(const u8* rec, u32 index) const;
    void NoteDrawIdentity();
    void NoteCensusPass();
    void TracePassWrites(bool clear);
    void NoteCensusDraw(const DrawRec& d, bool indexed);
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
    DrawPlanner* planner = nullptr;
    std::vector<DrawPlanEntry>* output_plan = nullptr;
    const DrawPlan* draw_plan = nullptr;
    size_t plan_cursor = 0;
    bool plan_enabled = false;
    bool plan_state_valid = true;
    u64 called_records = 0;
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
        PassDesc desc{};
        std::array<AttachmentRef, 8> color{};
        std::array<bool, 8> color_valid{};
        AttachmentRef depth{};
        bool depth_valid = false;
        bool depth_bounds = false;
        bool trace = false;
        u32 trace_writes = 0;
    } pass;

    // Pipeline.
    u64 rc2_pipeline = 0;
    NativeRegs native_regs;
    const GraphicsPipelineInfo* pipeline_info = nullptr;
    vk::Pipeline bound_pipeline{};

    // Vertex streams (ops 29/30): the last record, rebuilt into the V# table the fetch shader
    // reads on every draw (the table depends on the bound pipeline's layout).
    static constexpr u32 MaxVertexRecord = 0x400;
    std::array<u8, MaxVertexRecord> vertex_rec{};
    bool vertex_rec_valid = false;
    std::array<VertexSharp, MaxVertexAttributes> vertex_sharps{};
    u32 vertex_sharp_count{};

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

    // Bind stats (Rc2BindStatsEnabled): the graphics root slots and the list they come from.
    bool note_draws = false;
    DrawIdentity identity{};
    const ListSnapshot* current_snapshot = nullptr;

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

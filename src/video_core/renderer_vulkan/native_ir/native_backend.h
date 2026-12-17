// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native IR, Stage 4): what the IR translator needs from the rest of the renderer.
// The translator only records Vulkan commands; everything it has to look up or own (images,
// buffers, pipelines, descriptor writes, upload memory) comes through these interfaces. That
// keeps it free of Scheduler/TextureCache headers, so it builds and runs in a standalone test,
// and lets Stage 2 (native allocator) and Stage 3 (pipelines and bindings) replace the fork's
// caches later without touching the translator. bridge/fork_backend.* implements them on the
// fork's Scheduler, BufferCache and TextureCache.

#pragma once

#include <array>
#include <cstdlib>
#include <span>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_command_stream.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace AmdGpu {
union Regs;
}

namespace Vulkan::NativeIr {

/// Opaque per-image handle the resolver hands out (0 = none). The bridge uses the texture
/// cache's ImageId; the standalone tracker uses the vk::Image value.
using ImageHandle = u64;

/// A mip/layer range. `mips`/`layers` of ~0u mean "to the end".
struct SubRange {
    u32 base_mip = 0;
    u32 mips = ~0u;
    u32 base_layer = 0;
    u32 layers = ~0u;
};

struct ImageRef {
    ImageHandle handle = 0;
    vk::Image image{};
    vk::Format format = vk::Format::eUndefined;
    vk::ImageAspectFlags aspect = vk::ImageAspectFlagBits::eColor;
    u32 width = 0;
    u32 height = 0;
    u32 depth = 1;
    u32 mips = 1;
    u32 layers = 1;
};

struct BufferRef {
    vk::Buffer buffer{};
    u64 offset = 0;         ///< byte offset of the requested address inside `buffer`
    u64 size = 0;           ///< bytes available from `offset`
    u64 device_address = 0; ///< BDA of the requested address, 0 if the buffer has none
};

/// A render pass attachment resolved from a CB (0x40-byte) or DB (0x34-byte) register block.
struct AttachmentRef {
    ImageRef image{};
    SubRange range{};
    vk::ImageView view{};
    vk::Format format = vk::Format::eUndefined;
    vk::SampleCountFlagBits samples = vk::SampleCountFlagBits::e1;
    u32 width = 0;
    u32 height = 0;
    u32 layers = 1;
    bool has_depth = false;   ///< depth attachments only
    bool has_stencil = false; ///< depth attachments only
    bool pending_clear = false;
    std::array<u32, 4> pending_color{};
    u64 trace_guest_address = 0; ///< CB base / DB write base, only populated for pass tracing
    u64 trace_image_uid = 0;
};

/// A resource object referenced by copies and transitions (Rc2Ps4Buffer / Rc2Ps4Texture).
struct ResourceRef {
    enum class Kind : u8 { None, Buffer, Image };
    Kind kind = Kind::None;
    BufferRef buffer{};
    ImageRef image{};
};

/// Looks up the Vulkan objects behind guest pointers and addresses. Any call may record
/// uploads into the current command buffer and end dynamic rendering (the fork's caches do),
/// so the translator calls these before it begins rendering for a draw, never in between.
class ResourceResolver {
public:
    virtual ~ResourceResolver() = default;
    /// `cb_block` points at the 0x40-byte CB register block of a color view.
    virtual bool ResolveColorTarget(u64 cb_block, AttachmentRef& out) = 0;
    /// `db_block` points at the 0x34-byte DB register block of a depth view.
    virtual bool ResolveDepthTarget(u64 db_block, AttachmentRef& out) = 0;
    /// A GPU address range (vertex streams, index buffers, constants).
    virtual bool ResolveBuffer(u64 gpu_address, u64 size, bool is_written, BufferRef& out) = 0;
    /// A resource object pointer (`[res+0x20] == 1` buffer, otherwise texture).
    virtual ResourceRef ResolveResource(u64 rc2_resource, bool is_written) = 0;
    /// Address of a descriptor heap page (the PS4 array at encoder+0x958 + 8*heap), for op 36.
    virtual u64 DescriptorPageAddress(u32 heap, u32 page) = 0;
    /// A descriptor table the list reads through user data, before anything reads it.
    virtual void NoteTableRead(u64 address) {}
};

/// Tracks the real layout and last access of every image subresource and produces the
/// barriers that move a range to a new state. The bridge uses VideoCore::Image::GetBarriers so
/// the texture cache and the translator agree; LayoutTracker (layout_tracker.h) is the
/// standalone version used by the test and by a future native allocator.
class ImageStates {
public:
    virtual ~ImageStates() = default;
    virtual void Transition(const ImageRef& image, const SubRange& range, vk::ImageLayout layout,
                            vk::AccessFlags2 access, vk::PipelineStageFlags2 stages,
                            std::vector<vk::ImageMemoryBarrier2>& out) = 0;
};

/// Everything a graphics pipeline depends on (DRAW_COMMANDS.md section 4 with EDS3, so no
/// fixed-function state is baked).
struct GraphicsKey {
    u64 pipeline = 0; ///< RC2 Pipeline* (op 34)
    std::array<vk::Format, 8> color{};
    vk::Format depth = vk::Format::eUndefined;
    vk::Format stencil = vk::Format::eUndefined;
    vk::SampleCountFlagBits samples = vk::SampleCountFlagBits::e1;
    u8 color_count = 0;
    u64 state_digest = 0; ///< NativeRegs::Digest of the registers the lookup reads

    bool operator==(const GraphicsKey&) const = default;
};

struct GraphicsKeyHash {
    size_t operator()(const GraphicsKey& k) const noexcept {
        u64 h = k.pipeline * 0x9e3779b97f4a7c15ull;
        for (const vk::Format f : k.color) {
            h = (h ^ static_cast<u64>(f)) * 0x100000001b3ull;
        }
        h = (h ^ static_cast<u64>(k.depth)) * 0x100000001b3ull;
        h = (h ^ static_cast<u64>(k.stencil)) * 0x100000001b3ull;
        h = (h ^ (static_cast<u64>(k.samples) << 8 | k.color_count)) * 0x100000001b3ull;
        return static_cast<size_t>(h ^ (h >> 29));
    }
};

/// What the translator needs to know about a compiled pipeline.
struct GraphicsPipelineInfo {
    vk::Pipeline pipeline{};
    vk::PipelineLayout layout{};
    const void* backend = nullptr; ///< the provider's own pipeline object
};

/// Compiles or finds pipelines from the native register state (shader permutations depend on
/// the user data, so the lookup runs on every draw).
class PipelineProvider {
public:
    virtual ~PipelineProvider() = default;
    /// Returns nullptr when the pipeline can't be built yet (the draw is skipped). The pointer
    /// stays valid for the provider's lifetime.
    virtual const GraphicsPipelineInfo* GetGraphics(const GraphicsKey& key,
                                                    const AmdGpu::Regs& regs) = 0;
};

/// One range of the bound pipeline's binding signature, as ops 35-37 set it
/// (STAGE3_LAYOUTS section 2). `address` is the decoded GPU address the shader reads through.
struct BindRange {
    u8 op = 0;      ///< 35 constants, 36 descriptor table, 37 persistent table, 0 unset
    u64 raw = 0;    ///< the record's u64 as written
    u64 address = 0;
    u32 size = 0;   ///< bytes, constants only
};
constexpr u32 MaxBindRanges = 32;
using BindRanges = std::array<BindRange, MaxBindRanges>;

/// NHLPORT_RC2_BIND_STATS=1: a diagnostic run that measures how well the RC2 identity of a draw
/// predicts the descriptors it binds.
inline bool Rc2BindStatsEnabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("NHLPORT_RC2_BIND_STATS");
        return v && v[0] == '1';
    }();
    return enabled;
}

/// What a root slot holds, for the bind stats.
enum class SlotKind : u8 { Constants, LocalTable, PermTable };

/// The RC2 state one graphics draw was recorded with, for the bind stats.
struct DrawIdentity {
    u64 pipeline = 0; ///< RC2 Pipeline*
    std::array<SlotKind, MaxBindRanges> kinds{};
    /// Op 35 value, op 36 handle (only stable within its list) or op 37 table object.
    std::array<u64, MaxBindRanges> values{};
    std::array<u64, MaxBindRanges> addresses{}; ///< op 36 slots: the table in the heap page
    u64 list_serial = 0;
};

inline bool PassTraceEnabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("NHLPORT_PASS_TRACE");
        return v && v[0] == '1';
    }();
    return enabled;
}

/// NHLPORT_PASS_CENSUS=1, or the bind stats: count each frame's passes.
inline bool CollectPassCensus() {
    static const bool enabled = [] {
        const char* v = std::getenv("NHLPORT_PASS_CENSUS");
        return (v && v[0] == '1') || Rc2BindStatsEnabled();
    }();
    return enabled;
}

/// Gate for the existing ordered guest-flip callback. Tracing alone does not count geometry.
inline bool PassCensusEnabled() {
    return CollectPassCensus() || PassTraceEnabled();
}

/// The attachments of a BeginRenderPass record, for the census.
struct CensusPass {
    std::array<u64, 8> color_views{}; ///< identity of each target, subresource included
    u64 depth_view = 0;
    std::array<vk::Format, 8> color{};
    std::array<u32, 8> color_samples{};
    vk::Format depth = vk::Format::eUndefined;
    u32 depth_samples = 0;
    u32 color_count = 0;
    u32 width = 0;
    u32 height = 0;
    u32 layers = 0;
    u32 samples = 1;
    u32 clear_color_mask = 0;
    bool clear_depth = false;
    bool clear_stencil = false;
};

/// One recorded draw, for the census.
struct CensusDraw {
    u64 pipeline = 0;      ///< RC2 Pipeline*
    u64 index_address = 0; ///< 0 without indices
    std::span<const u64> vertex_addresses;
    u64 vertex_table_hash = 0;
    u32 first = 0;
    u32 count = 0;
    s32 base_vertex = 0;
    u32 instances = 1;
    u32 first_instance = 0;
    u32 index_bits = 0;
    u8 primitive = 0;
    bool indexed = false;
};

struct PassTraceWrite {
    const AttachmentRef& attachment;
    vk::Viewport viewport;
    vk::Rect2D scissor;
    u64 pipeline;
    const GraphicsPipelineInfo* graphics;
    u32 slot; ///< color index, or 8 for depth
    u32 layers;
    bool clear;
};

/// Resolves and records the draw's descriptors and vertex inputs from the native registers.
class BindingSink {
public:
    virtual ~BindingSink() = default;
    /// Called after each recorded draw, and for each pipeline record, when
    /// Rc2BindStatsEnabled().
    virtual void NoteDraw(const DrawIdentity&) {}
    virtual void NotePipeline(u64 rc2_pipeline) {}
    /// Called for each render pass and recorded draw when CollectPassCensus().
    virtual void NotePass(const CensusPass&) {}
    virtual void NotePassEnd() {}
    virtual void NoteCensusDraw(const CensusDraw&) {}
    virtual bool BeginPassTrace(u32, u32) {
        return false;
    }
    virtual void EndPassTrace() {}
    virtual void NotePassTraceWrite(const PassTraceWrite&) {}
    /// Resolves what the draw needs (may record uploads and end rendering). No commands that
    /// must survive into the draw may be recorded here. False skips the draw.
    virtual bool Prepare(const GraphicsPipelineInfo& info, const AmdGpu::Regs& regs) = 0;
    virtual bool PreparePlanned(u32) {
        return false;
    }
    /// Records the descriptors and vertex inputs Prepare resolved, into the target's Stream()
    /// when it has one.
    virtual void Record(const GraphicsPipelineInfo& info) = 0;
};

/// Small per-frame allocations the GPU reads by device address.
struct UploadSlice {
    u8* cpu = nullptr;
    u64 device_address = 0;
};
class UploadRing {
public:
    virtual ~UploadRing() = default;
    virtual UploadSlice Allocate(u32 size, u32 alignment) = 0;
};

/// Color and depth attachments of the open pass, in the form a CommandTarget begins.
struct PassColor {
    vk::ImageView view{};
    vk::ImageLayout layout = vk::ImageLayout::eColorAttachmentOptimal;
    bool clear = false;
    std::array<u32, 4> clear_value{}; ///< raw bits, copied into VkClearColorValue
};
struct PassDepth {
    vk::ImageView view{};
    vk::ImageLayout layout = vk::ImageLayout::eDepthStencilAttachmentOptimal;
    bool has_depth = false;
    bool has_stencil = false;
    bool clear_depth = false;
    bool clear_stencil = false;
    f32 depth_value = 0.0f;
    u32 stencil_value = 0;
};
struct PassDesc {
    std::array<PassColor, 8> color{};
    u32 color_count = 0; ///< attachments 0..color_count-1, null views allowed in between
    PassDepth depth{};
    u32 width = 0;
    u32 height = 0;
    u32 layers = 1;
};

/// Where commands go. The bridge wraps Vulkan::Scheduler.
class CommandTarget {
public:
    virtual ~CommandTarget() = default;
    /// The command buffer to record into now. It can change after a resolver call (a cache may
    /// submit); the translator re-emits its state when it does.
    virtual vk::CommandBuffer Cmd() = 0;
    /// The command buffer recording goes into, without waiting for streamed commands.
    virtual vk::CommandBuffer CurrentCmd() const = 0;
    /// Where draws, barriers and rendering scopes are recorded: a recorder thread's stream,
    /// which keeps Vulkan's recording cost off this thread, or null for Cmd().
    virtual CommandStream::Writer* Stream() = 0;
    /// Hands what was streamed for a draw to the recorder.
    virtual void EndDraw() = 0;
    virtual bool IsRendering() const = 0;
    /// Whether the open rendering is the one pass began; the fork may have begun its own.
    virtual bool IsRenderingPass(const PassDesc& pass) const = 0;
    virtual void BeginRendering(const PassDesc& pass) = 0;
    virtual void EndRendering() = 0;
    /// Records barriers the caches queued while resolving (the fork's Runtime batches buffer
    /// hazards). May end rendering. Called after the resolves of a draw, transition or copy and
    /// before the translator records its own commands, so the order matches the IR.
    virtual void FlushPendingBarriers() = 0;
};

/// Host services the IR's profiler records use.
class HostServices {
public:
    virtual ~HostServices() = default;
    /// sceKernelGetProcessTimeCounter equivalent, written into Marker records (op 10).
    virtual u64 ProcessTimeCounter() = 0;
};

struct Backend {
    CommandTarget* target = nullptr;
    ResourceResolver* resolver = nullptr;
    ImageStates* images = nullptr;
    PipelineProvider* pipelines = nullptr;
    BindingSink* bindings = nullptr;
    UploadRing* upload = nullptr;
    HostServices* host = nullptr;
};

} // namespace Vulkan::NativeIr

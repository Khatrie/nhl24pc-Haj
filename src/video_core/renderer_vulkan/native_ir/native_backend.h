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
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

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
    /// Number of vertex input slots the fetch code reads (size of the vertex stream table).
    u32 vertex_stream_count = 0;
    /// Stages that see the vertex stream table push constant (VERTEX, or the LS stage's
    /// Vulkan equivalent when the RC2 pipeline is tessellated).
    vk::ShaderStageFlags vertex_table_stages = vk::ShaderStageFlagBits::eVertex;
};

/// Push constant bytes [0, 16) are reserved for the translator: u64 device address of the
/// vertex stream table at offset 0. Stage 3 layouts start their own push constants at 16.
constexpr u32 VertexTablePushOffset = 0;
constexpr u32 ReservedPushBytes = 16;

/// One vertex stream table entry the recompiled fetch code reads by input slot
/// (DRAW_COMMANDS.md 5.3 choice A). The shader applies the attribute's own offset and format.
struct VertexStreamEntry {
    u64 address; ///< buffer device address of the stream start
    u32 stride;
    u32 size_bytes; ///< for bounds checks in the fetch code; 0 = unbound slot
};
static_assert(sizeof(VertexStreamEntry) == 16);

/// Compiles or finds pipelines. Stage 3 owns this (shader recompiler and pipeline cache).
class PipelineProvider {
public:
    virtual ~PipelineProvider() = default;
    /// Returns nullptr when the pipeline can't be built yet (the draw is skipped).
    virtual const GraphicsPipelineInfo* GetGraphics(const GraphicsKey& key) = 0;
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

/// Applies the shadow binding array to the bound pipeline, the native ApplyResourceMeta
/// (0x65aa0). Stage 3 owns this. `dirty` has bit i set when range i changed since the last
/// draw, or all bits after a pipeline change.
class BindingSink {
public:
    virtual ~BindingSink() = default;
    /// Resolves what the draw needs (may record uploads and end rendering). No commands that
    /// must survive into the draw may be recorded here.
    virtual void Prepare(u64 rc2_pipeline, const GraphicsPipelineInfo& info,
                         const BindRanges& ranges, u32 dirty) = 0;
    /// Records descriptor binds / push constants (offset >= ReservedPushBytes) for the draw.
    /// `rebind_all` is set when the command buffer or the pipeline layout changed, so nothing
    /// recorded earlier can be relied on.
    virtual void Record(vk::CommandBuffer cmd, const GraphicsPipelineInfo& info,
                        bool rebind_all) = 0;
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
    virtual bool IsRendering() const = 0;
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

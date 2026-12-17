// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native IR, Stage 4): the translator's backend on the fork's existing renderer
// (Scheduler, Runtime, BufferCache, TextureCache). This is the bring-up path: it lets the
// translator run in the current build before Stage 2's native allocator owns images and
// buffers. Pipelines and bindings (PipelineProvider, BindingSink) are Stage 3's and are passed in.

#pragma once

#include <array>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

#include "video_core/renderer_vulkan/native_ir/ir_translator.h"

namespace VideoCore {
struct StreamBuffer;
}

namespace Vulkan {
class GraphicsPipeline;
class Instance;
class Rasterizer;
} // namespace Vulkan

namespace Vulkan::NativeIr {

const GraphicsPipeline* LookupGraphics(Rasterizer& rasterizer, const GraphicsKey& key,
                                       const AmdGpu::Regs& regs);
bool PredictColorTarget(u64 cb_block, AttachmentRef& out);
bool PredictDepthTarget(u64 db_block, AttachmentRef& out);
u64 ResolveDescriptorPage(u64 encoder, u32 heap, u32 page);

class BindStats;
class BindingMapLog;
class PassCensus;

/// Stage 3 on the fork: pipelines from the fork's PipelineCache and bindings through the
/// Rasterizer's resource resolve, both fed from the translator's native register state.
class ForkPipelines final : public PipelineProvider, public BindingSink {
public:
    explicit ForkPipelines(Rasterizer& rasterizer);
    ~ForkPipelines() override;

    const GraphicsPipelineInfo* GetGraphics(const GraphicsKey& key,
                                            const AmdGpu::Regs& regs) override;
    bool Prepare(const GraphicsPipelineInfo& info, const AmdGpu::Regs& regs) override;
    bool PreparePlanned(u32 packet) override;
    void Record(const GraphicsPipelineInfo& info) override;
    void NoteDraw(const DrawIdentity& identity) override;
    void NotePipeline(u64 rc2_pipeline) override;
    void NotePass(const CensusPass& pass) override;
    void NotePassEnd() override;
    void NoteCensusDraw(const CensusDraw& draw) override;
    bool BeginPassTrace(u32 width, u32 height) override;
    void EndPassTrace() override;
    void NotePassTraceWrite(const PassTraceWrite& write) override;
    /// Writes the bind stats of the frame that ended.
    void EndFrame(u32 flip);
    void EndCensusFrame(u64 flip);

private:
    Rasterizer& rasterizer;
    std::unique_ptr<BindStats> bind_stats;
    std::unique_ptr<BindingMapLog> map_log;
    std::unique_ptr<PassCensus> census;
    std::unordered_map<const void*, GraphicsPipelineInfo> infos;
    std::unique_lock<std::mutex> lookup_lock;
};

class ForkBackend final : public CommandTarget,
                          public ResourceResolver,
                          public ImageStates,
                          public UploadRing,
                          public HostServices {
public:
    ForkBackend(const Instance& instance, Rasterizer& rasterizer, PipelineProvider& pipelines,
                BindingSink& bindings);
    ~ForkBackend() override;

    /// False when the device lacks a dynamic state the translator sets (see
    /// Instance::IsNativeIrDynamicStateSupported). The native path has no fallback that bakes
    /// state into pipelines; on such a device the module can't run.
    static bool DeviceSupported(const Instance& instance);

    [[nodiscard]] Backend Get() noexcept;

    /// Translates one submitted command list on the GPU thread, then tells the fork's own
    /// state trackers that the translator recorded behind their back.
    void Execute(IrTranslator& translator, const ListSnapshot& snapshot);

    /// The RC2 encoder whose descriptor page arrays (encoder+0x958) op 36 ranges index.
    void SetEncoder(u64 rc2_encoder);

    // CommandTarget
    vk::CommandBuffer Cmd() override;
    vk::CommandBuffer CurrentCmd() const override;
    CommandStream::Writer* Stream() override;
    void EndDraw() override;
    bool IsRendering() const override;
    bool IsRenderingPass(const PassDesc& pass) const override;
    void BeginRendering(const PassDesc& pass) override;
    void EndRendering() override;
    void FlushPendingBarriers() override;

    // ResourceResolver
    bool ResolveColorTarget(u64 cb_block, AttachmentRef& out) override;
    bool ResolveDepthTarget(u64 db_block, AttachmentRef& out) override;
    bool ResolveBuffer(u64 gpu_address, u64 size, bool is_written, BufferRef& out) override;
    ResourceRef ResolveResource(u64 rc2_resource, bool is_written) override;
    u64 DescriptorPageAddress(u32 heap, u32 page) override;

    // ImageStates
    void Transition(const ImageRef& image, const SubRange& range, vk::ImageLayout layout,
                    vk::AccessFlags2 access, vk::PipelineStageFlags2 stages,
                    std::vector<vk::ImageMemoryBarrier2>& out) override;

    // UploadRing
    UploadSlice Allocate(u32 size, u32 alignment) override;

    // HostServices
    u64 ProcessTimeCounter() override;

private:
    const Instance& instance;
    Rasterizer& rasterizer;
    PipelineProvider& pipelines;
    BindingSink& bindings;
    std::unique_ptr<VideoCore::StreamBuffer> ring;
    u64 encoder = 0;

    /// FreezeRecord copies CB/DB blocks into temporary snapshot storage.
    struct TargetMemo {
        std::array<u8, 0x40> block{};
        u64 generation = ~0ull;
        vk::Image vk_image{};
        u32 image_index = 0;
        u32 samples = 0;
        u32 block_size = 0;
        AttachmentRef ref{};
    };
    std::unordered_map<u64, TargetMemo> target_memo;
    u64 target_memo_hits = 0;
    u64 target_memo_misses = 0;

    bool ReplayTarget(u64 block, u32 block_size, bool depth, AttachmentRef& out);
    void KeepTarget(u64 block, u32 block_size, u32 image_index, u32 samples,
                    const AttachmentRef& ref);
};

/// The native IR path on the fork's renderer: one translator and its backend, run on the GPU
/// thread for each list the game executes.
class NativeIrRunner {
public:
    NativeIrRunner(const Instance& instance, Rasterizer& rasterizer);
    ~NativeIrRunner();

    bool Execute(const ListSnapshot& snapshot, std::span<const u32> seed, const DrawPlan* plan,
                 bool plan_enabled);
    void EndFrame(u32 flip) {
        pipelines.EndFrame(flip);
    }
    void EndCensusFrame(u64 flip) {
        pipelines.EndCensusFrame(flip);
    }

private:
    ForkPipelines pipelines;
    ForkBackend backend;
    IrTranslator translator;
    u64 lists = 0;
};

} // namespace Vulkan::NativeIr

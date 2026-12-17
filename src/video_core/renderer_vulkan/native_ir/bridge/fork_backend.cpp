// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>

#include <xxhash.h>

#include "common/assert.h"
#include "common/diag_log.h"
#include "common/logging/log.h"
#include "core/libraries/kernel/time.h"
#include "core/native_rc2.h"
#include "core/native_rc2_resources.h"
#include "video_core/amdgpu/cb_db_extent.h"
#include "video_core/amdgpu/regs_color.h"
#include "video_core/amdgpu/regs_depth.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/perf_counters.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/native_ir/binding_map.h"
#include "video_core/renderer_vulkan/native_ir/bridge/bind_stats.h"
#include "video_core/renderer_vulkan/native_ir/bridge/fork_backend.h"
#include "video_core/renderer_vulkan/native_ir/bridge/pass_census.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan::NativeIr {

namespace {

/// Upload ring for vertex stream tables: 16 bytes x 9 streams x 2,400 draws at peak is about
/// 350 KB a frame, so 4 MB holds several frames in flight.
constexpr u64 RingSize = 4_MB;

/// Offsets inside the PRX's DB register block (0x34 bytes, verified live against op 2's emit):
/// DB_Z_INFO .. DB_DEPTH_SLICE, then DB_DEPTH_VIEW, DB_HTILE_DATA_BASE and w | h << 16 at +0x30.
constexpr u32 DbOffDepthView = 0x20;
constexpr u32 DbOffHtileBase = 0x24;
constexpr u32 DbOffExtent = 0x30;
/// The PRX's CB block is 0x40 bytes: the 15 CB_COLOR* registers in hardware order (C: +0 base,
/// +0x10 CB_COLOR_INFO, which is AmdGpu::ColorBuffer's layout) then w | h << 16 at +0x3c (C).
constexpr u32 CbOffExtent = 0x3c;
constexpr u32 CbBlockSize = 0x40;
constexpr u32 DbBlockSize = 0x34;
/// Stage 2: target memo entries before the memo is cleared (a match has a few hundred views).
constexpr size_t TargetMemoLimit = 4096;
/// The encoder's per-heap descriptor page arrays (op 36 shadow = page + offset; run 17).
constexpr u32 EncoderDescriptorPages = 0x958;
static_assert(sizeof(AmdGpu::ColorBuffer) == CbOffExtent);
static_assert(sizeof(AmdGpu::DepthBuffer) == DbOffDepthView);

ImageHandle ToHandle(VideoCore::ImageId id) {
    return ImageHandle{id.index} + 1; // 0 stays "none"
}
VideoCore::ImageId FromHandle(ImageHandle h) {
    return VideoCore::ImageId{static_cast<u32>(h - 1)};
}

ImageRef MakeImageRef(VideoCore::ImageId id, const VideoCore::Image& image) {
    return ImageRef{
        .handle = ToHandle(id),
        .image = image.GetImage(),
        .format = image.info.pixel_format,
        .aspect = image.aspect_mask,
        .width = image.info.size.width,
        .height = image.info.size.height,
        .depth = std::max(image.info.size.depth, 1u),
        .mips = std::max<u32>(image.info.resources.levels, 1u),
        .layers = std::max<u32>(image.info.resources.layers, 1u),
    };
}

SubRange ToSubRange(const VideoCore::SubresourceRange& r) {
    return SubRange{r.base.level, r.extent.levels, r.base.layer, r.extent.layers};
}

vk::SampleCountFlagBits ToSamples(u32 n) {
    return static_cast<vk::SampleCountFlagBits>(std::max(n, 1u));
}

VideoCore::TextureCache::ImageDesc DescribeColor(u64 block, const AmdGpu::ColorBuffer& cb) {
    return {cb, AmdGpu::CbDbExtent{.raw = RdGuest<u32>(block, CbOffExtent)}};
}

VideoCore::TextureCache::ImageDesc DescribeDepth(u64 block, const AmdGpu::DepthBuffer& db) {
    const auto view = RdGuest<AmdGpu::DepthView>(block, DbOffDepthView);
    const VAddr htile = VAddr{RdGuest<u32>(block, DbOffHtileBase)} << 8;
    const AmdGpu::CbDbExtent hint{.raw = RdGuest<u32>(block, DbOffExtent)};
    AmdGpu::DepthControl ctl{};
    ctl.depth_enable = 1;
    ctl.depth_write_enable = 1;
    ctl.stencil_enable = db.StencilValid() ? 1 : 0;
    return {db, view, ctl, htile, hint};
}

bool ConsumeAttachmentClear(VideoCore::TextureCache& cache, VAddr address, u32 slice) {
    if (!address || slice >= 32 || !cache.IsMetaCleared(address, slice)) {
        return false;
    }
    cache.TouchMeta(address, slice, false);
    return true;
}

} // Anonymous namespace

bool PredictColorTarget(u64 cb_block, AttachmentRef& out) {
    const auto cb = RdGuest<AmdGpu::ColorBuffer>(cb_block, 0);
    if (!cb) {
        return false;
    }
    const auto desc = DescribeColor(cb_block, cb);
    out.format = desc.view_info.format;
    out.samples = ToSamples(cb.NumSamples());
    out.width = std::max(desc.info.size.width >> desc.view_info.range.base.level, 1u);
    return true;
}

bool PredictDepthTarget(u64 db_block, AttachmentRef& out) {
    const auto db = RdGuest<AmdGpu::DepthBuffer>(db_block, 0);
    if (!db.DepthValid() && !db.StencilValid()) {
        return false;
    }
    const auto desc = DescribeDepth(db_block, db);
    out.format = desc.view_info.format;
    out.samples = ToSamples(desc.info.num_samples);
    out.width = desc.info.size.width;
    out.has_depth = db.DepthValid();
    out.has_stencil = desc.info.props.has_stencil != 0;
    return true;
}

ForkBackend::ForkBackend(const Instance& instance_, Rasterizer& rasterizer_,
                         PipelineProvider& pipelines_, BindingSink& bindings_)
    : instance{instance_}, rasterizer{rasterizer_}, pipelines{pipelines_}, bindings{bindings_},
      ring{std::make_unique<VideoCore::StreamBuffer>(instance, rasterizer.GetScheduler(),
                                                     VideoCore::MemoryType::Stream, RingSize)} {}

ForkBackend::~ForkBackend() = default;

bool ForkBackend::DeviceSupported(const Instance& instance) {
    return instance.IsNativeIrDynamicStateSupported();
}

Backend ForkBackend::Get() noexcept {
    return Backend{
        .target = this,
        .resolver = this,
        .images = this,
        .pipelines = &pipelines,
        .bindings = &bindings,
        .upload = this,
        .host = this,
    };
}

void ForkBackend::Execute(IrTranslator& translator, const ListSnapshot& snapshot) {
    Scheduler& scheduler = rasterizer.GetScheduler();
    rasterizer.FlushNativeBarriers(Stream());
    SetEncoder(snapshot.encoder);
    translator.TranslateSnapshot(snapshot);
    translator.FinishSubmit();
    if (Stream()) {
        scheduler.PublishStream();
    }
    // The translator set dynamic state and bound pipelines directly; the fork's caches of both
    // are stale now.
    scheduler.GetDynamicState().Invalidate();
    scheduler.InvalidateBoundPipelines();
}

void ForkBackend::SetEncoder(u64 rc2_encoder) {
    encoder = rc2_encoder;
}

// --- CommandTarget ---------------------------------------------------------------------------

vk::CommandBuffer ForkBackend::Cmd() {
    return rasterizer.GetScheduler().CommandBuffer();
}

vk::CommandBuffer ForkBackend::CurrentCmd() const {
    return rasterizer.GetScheduler().CurrentCommandBuffer();
}

CommandStream::Writer* ForkBackend::Stream() {
    return rasterizer.GetScheduler().TailWriter();
}

void ForkBackend::EndDraw() {
    rasterizer.EndNativeDraw();
    if (Stream()) {
        rasterizer.GetScheduler().EndTail();
    }
}

bool ForkBackend::IsRendering() const {
    return rasterizer.GetScheduler().IsRendering();
}

bool ForkBackend::IsRenderingPass(const PassDesc& pass) const {
    const Scheduler& scheduler = rasterizer.GetScheduler();
    if (!scheduler.IsRendering()) {
        return false;
    }
    const RenderState& state = scheduler.GetRenderState();
    if (state.num_color_attachments != pass.color_count ||
        state.depth_stencil_attachment.image_view != pass.depth.view) {
        return false;
    }
    for (u32 i = 0; i < pass.color_count; ++i) {
        if (state.color_attachments[i].image_view != pass.color[i].view) {
            return false;
        }
    }
    return true;
}
void ForkBackend::BeginRendering(const PassDesc& pass) {
    RenderState state{};
    state.width = static_cast<u16>(pass.width);
    state.height = static_cast<u16>(pass.height);
    state.num_layers = static_cast<u16>(std::max(pass.layers, 1u));
    state.num_color_attachments = static_cast<u16>(pass.color_count);
    for (u32 i = 0; i < pass.color_count; ++i) {
        const PassColor& c = pass.color[i];
        RenderAttachment& a = state.color_attachments[i];
        if (!c.view) {
            continue; // null view: VK_NULL_HANDLE attachment, writes discarded
        }
        a.image_view = c.view;
        a.image_layout = c.layout;
        a.clear_value = c.clear_value;
        a.is_clear = c.clear ? 1u : 0u;
    }
    if (pass.depth.view) {
        RenderAttachment& d = state.depth_stencil_attachment;
        d.image_view = pass.depth.view;
        d.image_layout = pass.depth.layout;
        d.clear_value[0] = std::bit_cast<u32>(pass.depth.depth_value);
        d.clear_value[1] = pass.depth.stencil_value;
        d.has_depth = pass.depth.has_depth;
        d.depth_clear = pass.depth.clear_depth;
        d.has_stencil = pass.depth.has_stencil;
        d.stencil_clear = pass.depth.clear_stencil;
    }
    Scheduler& scheduler = rasterizer.GetScheduler();
    if (auto* stream = Stream()) {
        scheduler.BeginRendering(*stream, state);
    } else {
        scheduler.BeginRendering(state);
    }
}

void ForkBackend::EndRendering() {
    Scheduler& scheduler = rasterizer.GetScheduler();
    if (auto* stream = Stream()) {
        scheduler.EndRendering(*stream);
    } else {
        scheduler.EndRendering();
    }
}

void ForkBackend::FlushPendingBarriers() {
    rasterizer.FlushNativeBarriers(Stream());
}

// --- ResourceResolver ------------------------------------------------------------------------

bool ForkBackend::ResolveColorTarget(u64 cb_block, AttachmentRef& out) {
    const auto cb = RdGuest<AmdGpu::ColorBuffer>(cb_block, 0);
    if (ReplayTarget(cb_block, CbBlockSize, false, out)) {
        out.pending_clear =
            ConsumeAttachmentClear(rasterizer.GetTextureCache(), cb.CmaskAddress(),
                                   out.range.base_layer);
        if (out.pending_clear) {
            out.pending_color = LiverpoolToVK::ColorBufferClearValue(cb).color.uint32;
        }
        return true;
    }
    if (!cb) {
        return false;
    }
    auto& tc = rasterizer.GetTextureCache();
    auto desc = DescribeColor(cb_block, cb);
    const VideoCore::ImageId id = tc.FindImage(desc);
    if (!id) {
        return false;
    }
    tc.UpdateImage(id);
    VideoCore::Image& image = tc.GetImage(id);
    rasterizer.GetRuntime().SetBackingSamples(&image, cb.NumSamples());
    const VideoCore::ImageView& view = tc.FindRenderTarget(id, desc);
    const u32 mip = view.info.range.base.level;
    out.image = MakeImageRef(id, image);
    out.range = ToSubRange(view.info.range);
    out.view = *view.image_view;
    out.format = view.info.format;
    out.samples = ToSamples(cb.NumSamples());
    out.width = std::max(image.info.size.width >> mip, 1u);
    out.height = std::max(image.info.size.height >> mip, 1u);
    out.layers = std::max<u32>(view.info.range.extent.layers, 1u);
    image.usage.render_target = 1u;
    image.flags |= VideoCore::ImageFlagBits::GpuModified;
    if (PassTraceEnabled()) [[unlikely]] {
        out.trace_guest_address = cb.Address();
        out.trace_image_uid = image.image_uid;
    }
    KeepTarget(cb_block, CbBlockSize, id.index, cb.NumSamples(), out);
    out.pending_clear = ConsumeAttachmentClear(tc, cb.CmaskAddress(), out.range.base_layer);
    if (out.pending_clear) {
        out.pending_color = LiverpoolToVK::ColorBufferClearValue(cb).color.uint32;
    }
    return true;
}

bool ForkBackend::ResolveDepthTarget(u64 db_block, AttachmentRef& out) {
    const VAddr htile = VAddr{RdGuest<u32>(db_block, DbOffHtileBase)} << 8;
    if (ReplayTarget(db_block, DbBlockSize, true, out)) {
        out.pending_clear =
            ConsumeAttachmentClear(rasterizer.GetTextureCache(), htile, out.range.base_layer);
        return true;
    }
    const auto db = RdGuest<AmdGpu::DepthBuffer>(db_block, 0);
    if (!db.DepthValid() && !db.StencilValid()) {
        return false;
    }
    auto& tc = rasterizer.GetTextureCache();
    auto desc = DescribeDepth(db_block, db);
    const VideoCore::ImageId id = tc.FindImage(desc);
    if (!id) {
        return false;
    }
    const VideoCore::ImageView& view = tc.FindDepthTarget(id, desc);
    VideoCore::Image& image = tc.GetImage(id);
    out.image = MakeImageRef(id, image);
    out.range = ToSubRange(view.info.range);
    out.view = *view.image_view;
    out.format = view.info.format;
    out.samples = ToSamples(image.info.num_samples);
    out.width = image.info.size.width;
    out.height = image.info.size.height;
    out.layers = std::max<u32>(view.info.range.extent.layers, 1u);
    out.has_depth = db.DepthValid();
    out.has_stencil = image.info.props.has_stencil != 0;
    image.flags |= VideoCore::ImageFlagBits::GpuModified;
    if (PassTraceEnabled()) [[unlikely]] {
        out.trace_guest_address = db.DepthWriteValid() ? db.DepthWriteAddress() : db.DepthAddress();
        out.trace_image_uid = image.image_uid;
    }
    KeepTarget(db_block, DbBlockSize, id.index, 0, out);
    out.pending_clear = ConsumeAttachmentClear(tc, htile, out.range.base_layer);
    return true;
}

bool ForkBackend::ReplayTarget(u64 block, u32 block_size, bool depth, AttachmentRef& out) {
    if (!Core::NativeRc2::Stage2Enabled()) {
        return false;
    }
    const auto* data = reinterpret_cast<const void*>(block);
    const auto it = target_memo.find(XXH3_64bits(data, block_size));
    if (it == target_memo.end()) {
        ++target_memo_misses;
        return false;
    }
    TargetMemo& m = it->second;
    auto& tc = rasterizer.GetTextureCache();
    const VideoCore::ImageId id{m.image_index};
    if (!tc.IsImageRegistered(id) || m.block_size != block_size ||
        std::memcmp(m.block.data(), data, block_size) != 0) {
        target_memo.erase(it);
        ++target_memo_misses;
        return false;
    }
    VideoCore::Image& image = tc.GetImage(id);
    if (!tc.ImageSetUntouched(m.generation, image.info.guest_address,
                              image.info.guest_address + image.info.guest_size)) {
        target_memo.erase(it);
        ++target_memo_misses;
        return false;
    }
    m.generation = tc.ImageSetGeneration();
    if (!depth) {
        rasterizer.GetRuntime().SetBackingSamples(&image, m.samples);
    }
    if (image.GetImage() != m.vk_image) {
        target_memo.erase(it);
        ++target_memo_misses;
        return false;
    }
    tc.ReplayTarget(id, depth);
    out = m.ref;
    if ((++target_memo_hits & 0xFFFF) == 0) {
        LOG_INFO(Render_Vulkan, "Stage 2: target memo {} hits, {} misses, {} entries",
                 target_memo_hits, target_memo_misses, target_memo.size());
    }
    return true;
}

void ForkBackend::KeepTarget(u64 block, u32 block_size, u32 image_index, u32 samples,
                             const AttachmentRef& ref) {
    if (!Core::NativeRc2::Stage2Enabled()) {
        return;
    }
    if (target_memo.size() >= TargetMemoLimit) {
        target_memo.clear();
    }
    auto& tc = rasterizer.GetTextureCache();
    const VideoCore::ImageId id{image_index};
    TargetMemo m{};
    std::memcpy(m.block.data(), reinterpret_cast<const void*>(block), block_size);
    m.block_size = block_size;
    m.generation = tc.ImageSetGeneration();
    m.vk_image = tc.GetImage(id).GetImage();
    m.image_index = image_index;
    m.samples = samples;
    m.ref = ref;
    target_memo.insert_or_assign(XXH3_64bits(m.block.data(), block_size), m);
}

bool ForkBackend::ResolveBuffer(u64 gpu_address, u64 size, bool is_written, BufferRef& out) {
    if (!gpu_address || !size) {
        return false;
    }
    const u32 bytes = static_cast<u32>(std::min<u64>(size, 0xffffffffu));
    if (!is_written && Core::NativeRc2::RingBacked(gpu_address, bytes)) {
        // Stage 2: a range in an RC2 upload page is copied, never cached or protected.
        auto& stream = rasterizer.GetBufferCache().GetStreamBuffer();
        const u64 offset = stream.Copy(gpu_address, bytes, instance.StorageMinAlignment());
        out.buffer = stream.Handle();
        out.offset = offset;
        out.size = bytes;
        out.device_address = stream.BufferDeviceAddress() + offset;
        return true;
    }
    const auto [buffer, offset] =
        rasterizer.GetBufferCache().ObtainBuffer(gpu_address, bytes, is_written);
    if (!buffer) {
        return false;
    }
    out.buffer = buffer->Handle();
    out.offset = offset;
    out.size = bytes;
    out.device_address = buffer->BufferDeviceAddress() + offset;
    rasterizer.NoteNativeBuffer(buffer, offset, bytes, is_written);
    return true;
}

ResourceRef ForkBackend::ResolveResource(u64 res, bool is_written) {
    ResourceRef r{};
    if (!res) {
        return r;
    }
    if (RdGuest<u32>(res, Rc2Resource::OffKind) == 1) {
        // Rc2Ps4Buffer: GPU address +0x108, size +0xc (C).
        const u64 address = RdGuest<u64>(res, Rc2Resource::OffGpuAddress);
        const u32 size = RdGuest<u32>(res, Rc2Resource::OffSize);
        if (ResolveBuffer(address, size, is_written, r.buffer)) {
            r.kind = ResourceRef::Kind::Buffer;
        }
        return r;
    }
    // Rc2Ps4Texture: GPU address +0x120 (C, slots 22/36). The texture cache is searched by
    // address (I: an exact-address match is enough while each texture has its own memory;
    // Stage 2's allocator will map the object to its VkImage directly).
    constexpr u32 TextureOffGpuAddress = 0x120;
    const u64 address = RdGuest<u64>(res, TextureOffGpuAddress);
    auto& tc = rasterizer.GetTextureCache();
    const VideoCore::ImageId id = tc.FindImageFromRange(address, 1, false);
    if (!id) {
        return r;
    }
    VideoCore::Image& image = tc.GetImage(id);
    if (is_written) {
        image.flags |= VideoCore::ImageFlagBits::GpuModified;
    }
    r.kind = ResourceRef::Kind::Image;
    r.image = MakeImageRef(id, image);
    return r;
}

u64 ResolveDescriptorPage(u64 encoder, u32 heap, u32 page) {
    if (!encoder || heap > 1) {
        return 0;
    }
    const u64 pages = RdGuest<u64>(encoder, EncoderDescriptorPages + 8 * heap);
    return pages ? RdGuest<u64>(pages, 8 * page) : 0;
}

u64 ForkBackend::DescriptorPageAddress(u32 heap, u32 page) {
    return ResolveDescriptorPage(encoder, heap, page);
}

// --- ImageStates -----------------------------------------------------------------------------

void ForkBackend::Transition(const ImageRef& ref, const SubRange& range, vk::ImageLayout layout,
                             vk::AccessFlags2 access, vk::PipelineStageFlags2 stages,
                             std::vector<vk::ImageMemoryBarrier2>& out) {
    // The texture cache's own per-subresource state, so the fork's paths and the translator
    // agree on every image's layout.
    VideoCore::Image& image = rasterizer.GetTextureCache().GetImage(FromHandle(ref.handle));
    std::optional<VideoCore::SubresourceRange> r;
    if (range.base_mip != 0 || range.base_layer != 0 || range.mips != ~0u ||
        range.layers != ~0u) {
        const u32 mips = range.mips == ~0u ? ref.mips - std::min(range.base_mip, ref.mips - 1)
                                           : range.mips;
        const u32 layers = range.layers == ~0u
                               ? ref.layers - std::min(range.base_layer, ref.layers - 1)
                               : range.layers;
        r = VideoCore::SubresourceRange{
            .base = {static_cast<u16>(range.base_mip), static_cast<u16>(range.base_layer)},
            .extent = {static_cast<u16>(mips), static_cast<u16>(layers)},
        };
    }
    VideoCore::Image::Barriers barriers;
    image.GetBarriers(barriers, layout, access, stages, r);
    out.insert(out.end(), barriers.begin(), barriers.end());
}

// --- UploadRing / HostServices ---------------------------------------------------------------

UploadSlice ForkBackend::Allocate(u32 size, u32 alignment) {
    const auto [data, offset] = ring->Map(size, alignment);
    if (!data) {
        return {};
    }
    ring->Commit();
    return UploadSlice{data, ring->BufferDeviceAddress() + offset};
}

u64 ForkBackend::ProcessTimeCounter() {
    return Libraries::Kernel::sceKernelGetProcessTimeCounter();
}

// --- ForkPipelines ---------------------------------------------------------------------------

ForkPipelines::ForkPipelines(Rasterizer& rasterizer_) : rasterizer{rasterizer_} {
    if (Rc2BindStatsEnabled()) {
        bind_stats = std::make_unique<BindStats>();
    }
    if (BindingMapLog::Enabled()) {
        map_log = std::make_unique<BindingMapLog>();
    }
    if (CollectPassCensus()) {
        census = std::make_unique<PassCensus>();
    }
}

ForkPipelines::~ForkPipelines() = default;

void ForkPipelines::NoteDraw(const DrawIdentity& identity) {
    if (bind_stats) {
        const auto& hashes = rasterizer.NativeSharpHashes();
        bind_stats->Draw(identity, {hashes[0], hashes[1], hashes[2]}, rasterizer.NativeImageSlots(),
                         rasterizer.NativeSamplerSlots());
    }
}

void ForkPipelines::NotePass(const CensusPass& pass) {
    if (census) {
        census->Begin(pass);
    }
}

void ForkPipelines::NoteCensusDraw(const CensusDraw& draw) {
    if (census) {
        census->Draw(draw);
    }
}

void ForkPipelines::NotePassEnd() {
    if (census) {
        census->EndPass();
    }
}

void ForkPipelines::NotePipeline(u64 rc2_pipeline) {
    if (bind_stats) {
        bind_stats->Pipeline(rc2_pipeline);
    }
}

void ForkPipelines::EndFrame(u32 flip) {
    if (bind_stats) {
        bind_stats->EndFrame(flip);
    }
}

bool ForkPipelines::BeginPassTrace(u32 width, u32 height) {
    return rasterizer.BeginNativePassTrace(width, height);
}

void ForkPipelines::EndPassTrace() {
    rasterizer.EndNativePassTrace();
}

void ForkPipelines::NotePassTraceWrite(const PassTraceWrite& write) {
    rasterizer.NoteNativePassTraceWrite(write);
}

void ForkPipelines::EndCensusFrame(u64 flip) {
    if (census) {
        census->EndFrame(flip);
    }
}

const GraphicsPipeline* LookupGraphics(Rasterizer& rasterizer, const GraphicsKey& key,
                                       const AmdGpu::Regs& regs) {
    static const auto digest_mode =
        Diag::ReadSwitch("NHLPORT_NATIVE_PIPELINE_DIGEST", Diag::SwitchMode::On);
    const bool use_digest = digest_mode == Diag::SwitchMode::On ||
                            (digest_mode == Diag::SwitchMode::Ab && Diag::AbArmOn());
    auto& cache = rasterizer.GetPipelineCache();
    return use_digest ? cache.GetGraphicsPipeline(regs, key.state_digest)
                      : cache.GetGraphicsPipeline(regs);
}

const GraphicsPipelineInfo* ForkPipelines::GetGraphics(const GraphicsKey& key,
                                                       const AmdGpu::Regs& regs) {
    // Held until Prepare has resolved the draw's resources: a lookup on the command thread
    // rewrites the shader infos those are resolved from.
    if (!lookup_lock.owns_lock()) {
        lookup_lock = rasterizer.LockPipelineLookup();
    }
    const auto* pipeline = LookupGraphics(rasterizer, key, regs);
    if (!pipeline || !pipeline->Handle()) {
        lookup_lock.unlock();
        return nullptr;
    }
    if (map_log) [[unlikely]] {
        map_log->Note(key.pipeline, pipeline->GetStages());
    }
    const auto [it, is_new] = infos.try_emplace(pipeline);
    if (is_new) {
        it->second = GraphicsPipelineInfo{
            .pipeline = pipeline->Handle(),
            .layout = pipeline->GetLayout(),
            .backend = pipeline,
        };
    }
    return &it->second;
}

bool ForkPipelines::PreparePlanned(u32 packet) {
    return rasterizer.BindPlannedNativeDraw(packet);
}

bool ForkPipelines::Prepare(const GraphicsPipelineInfo& info, const AmdGpu::Regs& regs) {
    const auto* pipeline = static_cast<const GraphicsPipeline*>(info.backend);
    rasterizer.ResolveNativeDraw(pipeline, regs);
    if (lookup_lock.owns_lock()) {
        lookup_lock.unlock();
    }
    return rasterizer.BindNativeDraw();
}

void ForkPipelines::Record(const GraphicsPipelineInfo& info) {
    rasterizer.RecordNativeBinds(static_cast<const GraphicsPipeline*>(info.backend));
}


// --- NativeIrRunner --------------------------------------------------------------------------

NativeIrRunner::NativeIrRunner(const Instance& instance, Rasterizer& rasterizer)
    : pipelines{rasterizer}, backend{instance, rasterizer, pipelines, pipelines},
      translator{backend.Get()} {}

NativeIrRunner::~NativeIrRunner() = default;

bool NativeIrRunner::Execute(const ListSnapshot& snapshot, std::span<const u32> seed,
                             const DrawPlan* plan, bool plan_enabled) {
    translator.SeedRegs(seed);
    translator.SetDrawPlan(plan, plan_enabled);
    const u64 draws_before = translator.Stats().draws;
    backend.Execute(translator, snapshot);
    translator.SetDrawPlan(nullptr, false);
    VideoCore::Perf::draws.fetch_add(translator.Stats().draws - draws_before,
                                     std::memory_order_relaxed);
    if (++lists % 2000 == 0) {
        const TranslateStats& s = translator.Stats();
        LOG_INFO(Render_Vulkan,
                 "native IR: lists={} records={} passes={} resumes={} barriers={} draws={} "
                 "skipped={} binds={} copies={} stubs={} planned={} plan_used={} "
                 "plan_key_mismatches={} plan_fallbacks={}",
                 lists, s.records, s.passes, s.render_resumes, s.barriers, s.draws, s.draws_skipped,
                 s.pipeline_binds, s.copies, s.stubs_hit, s.planned_draws, s.plan_used,
                 s.plan_key_mismatches, s.plan_fallbacks);
    }
    return translator.PlanStateValid();
}

} // namespace Vulkan::NativeIr

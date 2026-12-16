// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <boost/container/small_vector.hpp>
#include "common/alignment.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/blit_helper.h"
#include "video_core/texture_cache/image.h"

#include <vulkan/vulkan_format_traits.hpp>

namespace Vulkan {

static vk::ImageType ConvertImageType(AmdGpu::ImageType type) noexcept {
    switch (type) {
    case AmdGpu::ImageType::Color1D:
    case AmdGpu::ImageType::Color1DArray:
    case AmdGpu::ImageType::Color2D:
    case AmdGpu::ImageType::Color2DMsaa:
    case AmdGpu::ImageType::Color2DArray:
    case AmdGpu::ImageType::Cube:
        return vk::ImageType::e2D;
    case AmdGpu::ImageType::Color3D:
        return vk::ImageType::e3D;
    default:
        UNREACHABLE_MSG("Unexpected image type {}", u32(type));
    }
}

static std::pair<u32, u32> SanitizeCopyLayers(const VideoCore::ImageInfo& src_info,
                                              const VideoCore::ImageInfo& dst_info,
                                              const u32 depth) {
    const auto vk_src_type = ConvertImageType(src_info.type);
    const auto vk_dst_type = ConvertImageType(dst_info.type);

    u32 src_layers = src_info.resources.layers;
    u32 dst_layers = dst_info.resources.layers;

    // 3D images can only use 1 layer.
    if (vk_src_type == vk::ImageType::e3D && src_layers != 1) {
        LOG_WARNING(Render_Vulkan, "Coercing copy 3D source layers {} to 1.", src_layers);
        src_layers = 1;
    }
    if (vk_dst_type == vk::ImageType::e3D && dst_layers != 1) {
        LOG_WARNING(Render_Vulkan, "Coercing copy 3D destination layers {} to 1.", dst_layers);
        dst_layers = 1;
    }

    // If the image type is equal, layer count must match. Take the minimum of both.
    if (vk_src_type == vk_dst_type) {
        if (src_layers != dst_layers) {
            LOG_WARNING(Render_Vulkan,
                        "Coercing copy source layers {} and destination layers {} to minimum.",
                        src_layers, dst_layers);
            src_layers = dst_layers = std::min(src_layers, dst_layers);
        }
    } else {
        // For 2D <-> 3D copies, 2D layer count must equal 3D depth.
        if (vk_src_type == vk::ImageType::e2D && vk_dst_type == vk::ImageType::e3D &&
            src_layers != depth) {
            LOG_WARNING(Render_Vulkan,
                        "Coercing copy 2D source layers {} to 3D destination depth {}", src_layers,
                        depth);
            src_layers = depth;
        }
        if (vk_src_type == vk::ImageType::e3D && vk_dst_type == vk::ImageType::e2D &&
            dst_layers != depth) {
            LOG_WARNING(Render_Vulkan,
                        "Coercing copy 2D destination layers {} to 3D source depth {}", dst_layers,
                        depth);
            dst_layers = depth;
        }
    }

    return std::make_pair(src_layers, dst_layers);
}

static u32 BufferImageCopySize(const vk::BufferImageCopy& copy, const vk::Format pixel_format) {
    const u32 row_length = copy.bufferRowLength ? copy.bufferRowLength : copy.imageExtent.width;
    const u32 height = copy.bufferImageHeight ? copy.bufferImageHeight : copy.imageExtent.height;

    const auto block = vk::blockExtent(pixel_format);
    const u32 block_size = vk::blockSize(pixel_format);
    const u32 row_pitch = (row_length / block[0]) * block_size;
    const u32 slice_pitch = (height / block[1]) * row_pitch;

    const u32 width_in_blocks = (copy.imageExtent.width + block[0] - 1) / block[0];
    const u32 height_in_blocks = (copy.imageExtent.height + block[1] - 1) / block[1];
    const u32 num_slices = copy.imageExtent.depth * copy.imageSubresource.layerCount;

    return (num_slices - 1) * slice_pitch + (height_in_blocks - 1) * row_pitch +
           width_in_blocks * block_size;
}

static bool CoversWholeImage(const vk::ImageCreateInfo& image_ci,
                             std::span<const vk::BufferImageCopy> copies) {
    for (u32 mip = 0; mip < image_ci.mipLevels; ++mip) {
        const vk::Extent3D extent{std::max(image_ci.extent.width >> mip, 1u),
                                  std::max(image_ci.extent.height >> mip, 1u),
                                  std::max(image_ci.extent.depth >> mip, 1u)};
        const bool covered = std::ranges::any_of(copies, [&](const vk::BufferImageCopy& copy) {
            return copy.imageSubresource.mipLevel == mip &&
                   copy.imageSubresource.baseArrayLayer == 0 &&
                   copy.imageSubresource.layerCount == image_ci.arrayLayers &&
                   copy.imageOffset == vk::Offset3D{} && copy.imageExtent == extent;
        });
        if (!covered) {
            return false;
        }
    }
    return true;
}

Runtime::Runtime(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_}, staging_pool{instance_, scheduler_} {
    blit_helper = std::make_unique<VideoCore::BlitHelper>(instance, scheduler);

    memory_barrier.dstStageMask = vk::PipelineStageFlagBits2::eAllCommands;
    memory_barrier.dstAccessMask =
        vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;

    // nhlport (TR P2-F): exact, cheaper buffer barrier tracking; default off.
    const auto env_is_1 = [](const char* name) {
        const char* v = std::getenv(name);
        return v && v[0] == '1' && v[1] == '\0';
    };
    if (env_is_1("NHLPORT_OPT_BARRIER_FAST")) {
        barrier_fast_mode =
            env_is_1("NHLPORT_OPT_BARRIER_FAST_VERIFY") ? BARRIER_FAST_VERIFY : BARRIER_FAST_ON;
        LOG_INFO(Render_Vulkan, "Barrier fast tracking on (NHLPORT_OPT_BARRIER_FAST=1){}",
                 barrier_fast_mode == BARRIER_FAST_VERIFY ? ", verify mode" : "");
    }
}

void Runtime::TickFrame() {
    staging_pool.TickFrame();
}

void Runtime::CopyBuffer(const VideoCore::Buffer* src, const VideoCore::Buffer* dst,
                         std::span<const vk::BufferCopy> copies) {
    auto* writer = scheduler.CopyWriter();
    if (writer) {
        scheduler.EndRendering(*writer);
    } else {
        scheduler.EndRendering();
    }

    bool needs_flush{};
    for (const auto& copy : copies) {
        needs_flush |= IsBufferAccessed(src, copy.srcOffset, copy.size);
        needs_flush |= IsBufferAccessed(dst, copy.dstOffset, copy.size, true);
    }
    if (needs_flush) {
        FlushBarriers(writer);
    }

    if (writer) {
        writer->copyBuffer(src->Handle(), dst->Handle(), copies);
        scheduler.PublishStream();
    } else {
        scheduler.CommandBuffer().copyBuffer(src->Handle(), dst->Handle(), copies);
    }

    for (const auto& copy : copies) {
        AccessBuffer(src, copy.srcOffset, copy.size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferRead);
        AccessBuffer(dst, copy.dstOffset, copy.size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferWrite);
    }
}

void Runtime::FillBuffer(const VideoCore::Buffer* dst, u64 offset, u64 size, u32 value) {
    auto* writer = scheduler.CopyWriter();
    if (writer) {
        scheduler.EndRendering(*writer);
    } else {
        scheduler.EndRendering();
    }

    if (IsBufferAccessed(dst, offset, size, true)) {
        FlushBarriers(writer);
    }

    if (writer) {
        writer->fillBuffer(dst->Handle(), offset, size, value);
        scheduler.PublishStream();
    } else {
        scheduler.CommandBuffer().fillBuffer(dst->Handle(), offset, size, value);
    }

    AccessBuffer(dst, offset, size, vk::PipelineStageFlagBits2::eClear,
                 vk::AccessFlagBits2::eTransferWrite);
}

void Runtime::InlineData(VideoCore::Buffer* dst, u64 offset, u32 value) {
    InlineData(dst, offset, &value, sizeof(value));
}

void Runtime::InlineData(const VideoCore::Buffer* dst, u64 offset, const void* data, u32 size) {
    auto* writer = scheduler.CopyWriter();
    if (writer) {
        scheduler.EndRendering(*writer);
    } else {
        scheduler.EndRendering();
    }

    if (IsBufferAccessed(dst, offset, size, true)) {
        FlushBarriers(writer);
    }

    if (writer) {
        writer->updateBuffer(dst->Handle(), offset, size, data);
        scheduler.PublishStream();
    } else {
        scheduler.CommandBuffer().updateBuffer(dst->Handle(), offset, size, data);
    }

    AccessBuffer(dst, offset, size, vk::PipelineStageFlagBits2::eCopy,
                 vk::AccessFlagBits2::eTransferWrite);
}

bool Runtime::Transit(VideoCore::Image* image, vk::ImageLayout dst_layout,
                      vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access,
                      std::optional<VideoCore::SubresourceRange> subres_range) {
    const size_t prev_num_barriers = static_cast<size_t>(image_barriers.size());
    image->GetBarriers(image_barriers, dst_layout, dst_access, dst_stage, subres_range);
    return image_barriers.size() != prev_num_barriers;
}

void Runtime::UploadImage(VideoCore::Image* dst, const VideoCore::Buffer* src,
                          std::span<const vk::BufferImageCopy> upload_copies) {
    SetBackingSamples(dst, dst->info.num_samples, false);
    scheduler.EndRendering();

    // The copy defines every texel, depth uploads leave stencil out.
    if (dst->backing->needs_init && !dst->info.props.is_depth &&
        CoversWholeImage(dst->backing->image.image_ci, upload_copies)) {
        dst->backing->needs_init = false;
    }

    bool needs_flush =
        Transit(dst, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferWrite);
    for (const auto& copy : upload_copies) {
        const auto copy_size = BufferImageCopySize(copy, dst->info.pixel_format);
        needs_flush |= IsBufferAccessed(src, copy.bufferOffset, copy_size);
    }
    if (needs_flush) {
        FlushBarriers();
    }

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.copyBufferToImage(src->Handle(), dst->GetImage(), vk::ImageLayout::eTransferDstOptimal,
                             upload_copies);

    for (const auto& copy : upload_copies) {
        const auto copy_size = BufferImageCopySize(copy, dst->info.pixel_format);
        AccessBuffer(src, copy.bufferOffset, copy_size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferRead);
    }

    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::DownloadImage(VideoCore::Image* src, const VideoCore::Buffer* dst,
                            std::span<const vk::BufferImageCopy> download_copies) {
    SetBackingSamples(src, src->info.num_samples);
    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    for (const auto& copy : download_copies) {
        const auto copy_size = BufferImageCopySize(copy, src->info.pixel_format);
        needs_flush |= IsBufferAccessed(dst, copy.bufferOffset, copy_size, true);
    }
    if (needs_flush) {
        FlushBarriers();
    }

    auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.copyImageToBuffer(src->GetImage(), vk::ImageLayout::eTransferSrcOptimal, dst->Handle(),
                             download_copies);

    for (const auto& copy : download_copies) {
        const auto copy_size = BufferImageCopySize(copy, src->info.pixel_format);
        AccessBuffer(dst, copy.bufferOffset, copy_size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferWrite);
    }
}

void Runtime::CopyImage(VideoCore::Image* src, VideoCore::Image* dst) {
    const u32 num_mips = std::min(src->info.resources.levels, dst->info.resources.levels);

    // Format mismatch warning (safe but useful)
    if (src->info.pixel_format != dst->info.pixel_format) {
        LOG_DEBUG(Render_Vulkan,
                  "Copy between different formats: src={}, dst={}. "
                  "Result may be undefined.",
                  vk::to_string(src->info.pixel_format), vk::to_string(dst->info.pixel_format));
    }

    const u32 base_width = std::min(src->info.size.width, dst->info.size.width);
    const u32 base_height = std::min(src->info.size.height, dst->info.size.height);
    const u32 base_depth =
        dst->info.type == AmdGpu::ImageType::Color3D ? dst->info.size.depth : src->info.size.depth;

    // Match sample count before copying
    SetBackingSamples(dst, dst->info.num_samples, false);
    SetBackingSamples(src, src->info.num_samples);

    SmallVector<vk::ImageCopy, 8> regions;

    const vk::ImageAspectFlags src_aspect = src->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;
    const vk::ImageAspectFlags dst_aspect = dst->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;

    const bool src_is_2d = ConvertImageType(src->info.type) == vk::ImageType::e2D;
    const bool src_is_3d = ConvertImageType(src->info.type) == vk::ImageType::e3D;

    const bool dst_is_2d = ConvertImageType(dst->info.type) == vk::ImageType::e2D;
    const bool dst_is_3d = ConvertImageType(dst->info.type) == vk::ImageType::e3D;

    const bool is_2d_to_3d = src_is_2d && dst_is_3d;
    const bool is_3d_to_2d = src_is_3d && dst_is_2d;
    const bool is_same_type = !is_2d_to_3d && !is_3d_to_2d;

    for (u32 mip = 0; mip < num_mips; ++mip) {
        const u32 mip_w = std::max(base_width >> mip, 1u);
        const u32 mip_h = std::max(base_height >> mip, 1u);
        const u32 mip_d = std::max(base_depth >> mip, 1u);

        const auto [src_layers, dst_layers] = SanitizeCopyLayers(src->info, dst->info, mip_d);

        vk::ImageCopy region{};
        region.srcSubresource.aspectMask = src_aspect;
        region.srcSubresource.mipLevel = mip;
        region.srcSubresource.baseArrayLayer = 0;
        region.dstSubresource.aspectMask = dst_aspect;
        region.dstSubresource.mipLevel = mip;
        region.dstSubresource.baseArrayLayer = 0;

        if (is_same_type) {
            // 2D->2D OR 3D->3D
            if (src_is_3d) {
                // 3D images must use layerCount=1
                region.srcSubresource.layerCount = 1;
                region.dstSubresource.layerCount = 1;
                region.extent = vk::Extent3D(mip_w, mip_h, mip_d);
            } else {
                // Array images
                const u32 copy_layers = std::min(src_layers, dst_layers);
                region.srcSubresource.layerCount = copy_layers;
                region.dstSubresource.layerCount = copy_layers;
                region.extent = vk::Extent3D(mip_w, mip_h, 1);
            }
        } else if (is_2d_to_3d) {
            // 2D array -> 3D volume
            region.srcSubresource.layerCount = src_layers;
            region.dstSubresource.layerCount = 1;
            region.extent = vk::Extent3D(mip_w, mip_h, src_layers);
        } else if (is_3d_to_2d) {
            // 3D volume -> 2D array
            region.srcSubresource.layerCount = 1;
            region.dstSubresource.layerCount = dst_layers;
            region.extent = vk::Extent3D(mip_w, mip_h, dst_layers);
        }

        regions.push_back(region);
    }

    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.copyImage(src->GetImage(), vk::ImageLayout::eTransferSrcOptimal, dst->GetImage(),
                     vk::ImageLayout::eTransferDstOptimal, regions);

    dst->flags |= (src->flags & VideoCore::ImageFlagBits::GpuModified);
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::CopyImageWithBuffer(VideoCore::Image* src, VideoCore::Image* dst,
                                  const VideoCore::Buffer* buffer, u64 offset) {
    const u32 num_mips = std::min(src->info.resources.levels, dst->info.resources.levels);
    const u32 num_layers = std::min(src->info.resources.layers, dst->info.resources.layers);
    // nhlport: NHL 24 (Frostbite) aliases a depth buffer with a colour image that carries a full
    // mip chain (and sometimes a different layer count). Copy every common mip level through the
    // staging buffer instead of only level 0: the lower levels feed depth-of-field / blur chains in
    // the pre-game cutscenes and were left uninitialised (noise) before.
    if (src->info.resources.layers != dst->info.resources.layers) {
        LOG_WARNING(Render_Vulkan,
                    "Image copy through buffer with different layer counts: src {} dst {}, copying {}",
                    src->info.resources.layers, dst->info.resources.layers, num_layers);
    }

    SetBackingSamples(dst, dst->info.num_samples, false);
    SetBackingSamples(src, src->info.num_samples);

    boost::container::small_vector<vk::BufferImageCopy, 16> copies;
    u64 running_offset = offset;
    for (u32 mip = 0; mip < num_mips; ++mip) {
        vk::BufferImageCopy buffer_copy = {
            .bufferOffset = running_offset,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource{
                .aspectMask = src->aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = num_layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {std::max(src->info.size.width >> mip, 1u),
                            std::max(src->info.size.height >> mip, 1u),
                            std::max(src->info.size.depth >> mip, 1u)},
        };
        const auto level_size = BufferImageCopySize(buffer_copy, src->info.pixel_format);
        running_offset = Common::AlignUp(running_offset + level_size, 16);
        copies.push_back(buffer_copy);
    }
    const u64 copy_size = running_offset - offset;

    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    needs_flush |= IsBufferAccessed(buffer, offset, copy_size);
    if (needs_flush) {
        FlushBarriers();
    }

    auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.copyImageToBuffer(src->GetImage(), vk::ImageLayout::eTransferSrcOptimal,
                             buffer->Handle(), copies);

    const vk::MemoryBarrier2 post_copy_barrier = {
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
        .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
    };
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .dependencyFlags = vk::DependencyFlagBits::eByRegion,
        .memoryBarrierCount = 1u,
        .pMemoryBarriers = &post_copy_barrier,
    });

    for (auto& copy : copies) {
        copy.imageSubresource.aspectMask = dst->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;
    }
    cmdbuf.copyBufferToImage(buffer->Handle(), dst->GetImage(),
                             vk::ImageLayout::eTransferDstOptimal, copies);

    dst->flags |= (src->flags & VideoCore::ImageFlagBits::GpuModified);
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::CopyMip(VideoCore::Image* src, VideoCore::Image* dst, u32 mip, u32 slice) {
    const auto dst_dim = dst->info.props.is_block ? 2 : 0;
    const auto mip_block_w = std::max(dst->info.size.width >> (mip + dst_dim), 1u);
    const auto mip_block_h = std::max(dst->info.size.height >> (mip + dst_dim), 1u);
    const auto mip_block_p = std::max<u32>(dst->info.mips_layout[mip].pitch >> dst_dim, 1u);

    const auto src_dim = src->info.props.is_block ? 2 : 0;
    ASSERT(mip_block_w == (src->info.size.width >> src_dim));
    ASSERT(mip_block_h == (src->info.size.height >> src_dim));
    ASSERT(mip_block_p == (src->info.pitch >> src_dim));

    const auto [src_layers, dst_layers] =
        SanitizeCopyLayers(src->info, dst->info, src->info.size.depth);

    const vk::ImageCopy image_copy{
        .srcSubresource{
            .aspectMask = src->aspect_mask,
            .mipLevel = 0,
            .baseArrayLayer = 0,
            .layerCount = src_layers,
        },
        .dstSubresource{
            .aspectMask = src->aspect_mask,
            .mipLevel = mip,
            .baseArrayLayer = slice,
            .layerCount = dst_layers,
        },
        .extent = {src->info.size.width, src->info.size.height, src->info.size.depth},
    };

    SetBackingSamples(dst, dst->info.num_samples);
    SetBackingSamples(src, src->info.num_samples);

    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.copyImage(src->GetImage(), vk::ImageLayout::eTransferSrcOptimal, dst->GetImage(),
                     vk::ImageLayout::eTransferDstOptimal, image_copy);

    dst->flags |= (src->flags & VideoCore::ImageFlagBits::GpuModified);
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::CopyColorAndDepth(VideoCore::Image* src, VideoCore::Image* dst) {
    if (src->info.num_samples == 1 && dst->info.num_samples == 1) {
        if ((instance.IsMaintenance8Supported() ||
             src->info.props.is_depth == dst->info.props.is_depth) &&
            src->aspect_mask == dst->aspect_mask) {
            CopyImage(src, dst);
        } else {
            // Perform depth from/to color copy using the intermediate copy buffer.
            static constexpr size_t COPY_BUFFER_SIZE = 128_MB;
            const auto copy_ref =
                staging_pool.Request(COPY_BUFFER_SIZE, VideoCore::MemoryType::DeviceLocal);
            CopyImageWithBuffer(src, dst, copy_ref.buffer, copy_ref.offset);
        }
    } else if (src->info.num_samples == 1 && dst->info.num_samples > 1 &&
               dst->info.props.is_depth) {
        // Perform a rendering pass to transfer the channels of source as samples in dest.
        bool needs_flush =
            Transit(src, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead);
        needs_flush |= Transit(dst, vk::ImageLayout::eDepthStencilAttachmentOptimal,
                               vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                   vk::PipelineStageFlagBits2::eLateFragmentTests,
                               vk::AccessFlagBits2::eDepthStencilAttachmentWrite);
        if (needs_flush) {
            FlushBarriers();
        }

        blit_helper->ReinterpretColorAsMsDepth(
            dst->info.size.width, dst->info.size.height, dst->info.num_samples,
            src->info.pixel_format, dst->info.pixel_format, src->GetImage(), dst->GetImage());
    } else if (src->info.num_samples > 1 && dst->info.num_samples == 1 &&
               src->info.props.is_depth && !dst->info.props.is_depth) {
        SetBackingSamples(dst, dst->info.num_samples, false);
        SetBackingSamples(src, src->info.num_samples);
        bool needs_flush =
            Transit(src, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead);
        needs_flush |= Transit(dst, vk::ImageLayout::eColorAttachmentOptimal,
                               vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                               vk::AccessFlagBits2::eColorAttachmentWrite);
        if (needs_flush) {
            FlushBarriers();
        }

        blit_helper->CopyBetweenMsImages(dst->info.size.width, dst->info.size.height, 1,
                                         dst->info.pixel_format, true, src->GetImage(),
                                         dst->GetImage(), src->info.pixel_format,
                                         vk::ImageAspectFlagBits::eDepth);
        dst->flags |= VideoCore::ImageFlagBits::GpuModified;
        dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
    } else {
        LOG_WARNING(Render_Vulkan, "Unimplemented depth overlap copy: {} samples {} -> {} samples {}",
                    vk::to_string(src->info.pixel_format), src->info.num_samples,
                    vk::to_string(dst->info.pixel_format), dst->info.num_samples);
    }
}

void Runtime::CopyDepthStencil(VideoCore::Image* src, VideoCore::Image* dst,
                               const VideoCore::SubresourceRange& sub_range) {
    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    const auto aspect_mask = src->aspect_mask & dst->aspect_mask;

    const vk::ImageCopy region = {
        .srcSubresource{
            .aspectMask = aspect_mask,
            .mipLevel = 0,
            .baseArrayLayer = sub_range.base.layer,
            .layerCount = sub_range.extent.layers,
        },
        .srcOffset = {0, 0, 0},
        .dstSubresource{
            .aspectMask = aspect_mask,
            .mipLevel = 0,
            .baseArrayLayer = sub_range.base.layer,
            .layerCount = sub_range.extent.layers,
        },
        .dstOffset = {0, 0, 0},
        .extent = {dst->info.size.width, dst->info.size.height, 1},
    };

    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.copyImage(src->GetImage(), vk::ImageLayout::eTransferSrcOptimal, dst->GetImage(),
                     vk::ImageLayout::eTransferDstOptimal, region);

    dst->flags |= VideoCore::ImageFlagBits::GpuModified;
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::ResolveImage(VideoCore::Image* src, VideoCore::Image* dst,
                           const VideoCore::SubresourceRange& src_range,
                           const VideoCore::SubresourceRange& dst_range) {
    SetBackingSamples(dst, 1, false);
    scheduler.EndRendering();

    const bool needs_resolve = src->backing->num_samples != 1;
    const auto dst_stage =
        needs_resolve ? vk::PipelineStageFlagBits2::eResolve : vk::PipelineStageFlagBits2::eCopy;

    bool needs_flush = Transit(src, vk::ImageLayout::eTransferSrcOptimal, dst_stage,
                               vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal, dst_stage,
                           vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    const auto cmdbuf = scheduler.CommandBuffer();
    const auto [src_layers, dst_layers] = SanitizeCopyLayers(src->info, dst->info, 1);
    if (!needs_resolve) {
        const vk::ImageCopy region = {
            .srcSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = src_range.base.layer,
                .layerCount = src_layers,
            },
            .srcOffset = {0, 0, 0},
            .dstSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = dst_range.base.layer,
                .layerCount = dst_layers,
            },
            .dstOffset = {0, 0, 0},
            .extent = {src->info.size.width, src->info.size.height, 1},
        };
        cmdbuf.copyImage(src->GetImage(), vk::ImageLayout::eTransferSrcOptimal, dst->GetImage(),
                         vk::ImageLayout::eTransferDstOptimal, region);
    } else {
        const vk::ImageResolve region = {
            .srcSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = src_range.base.layer,
                .layerCount = src_layers,
            },
            .srcOffset = {0, 0, 0},
            .dstSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = dst_range.base.layer,
                .layerCount = dst_layers,
            },
            .dstOffset = {0, 0, 0},
            .extent = {src->info.size.width, src->info.size.height, 1},
        };
        cmdbuf.resolveImage(src->GetImage(), vk::ImageLayout::eTransferSrcOptimal, dst->GetImage(),
                            vk::ImageLayout::eTransferDstOptimal, region);
    }

    dst->flags |= VideoCore::ImageFlagBits::GpuModified;
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::ClearImage(VideoCore::Image* dst, const VideoCore::SubresourceRange& range,
                         const vk::ClearValue& clear_value) {
    scheduler.EndRendering();

    const bool needs_flush =
        Transit(dst, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eClear,
                vk::AccessFlagBits2::eTransferWrite, range);
    if (needs_flush) {
        FlushBarriers();
    }

    const vk::ImageSubresourceRange vk_range = {
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = range.base.level,
        .levelCount = range.extent.levels,
        .baseArrayLayer = range.base.layer,
        .layerCount = range.extent.layers,
    };
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.clearColorImage(dst->GetImage(), vk::ImageLayout::eTransferDstOptimal, clear_value.color,
                           vk_range);

    dst->flags |= VideoCore::ImageFlagBits::GpuModified;
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::SetBackingSamples(VideoCore::Image* image, u32 num_samples, bool copy_backing) {
    auto& backing = image->backing;
    auto& backing_images = image->backing_images;
    const auto& info = image->info;
    if (!backing || backing->num_samples == num_samples) {
        return;
    }
    ASSERT_MSG(!image->info.props.is_depth, "Swapping samples is only valid for color images");
    VideoCore::Image::BackingImage* new_backing;
    auto it = std::ranges::find(backing_images, num_samples,
                                &VideoCore::Image::BackingImage::num_samples);
    if (it == backing_images.end()) {
        auto new_image_ci = backing->image.image_ci;
        new_image_ci.samples = LiverpoolToVK::NumSamples(num_samples, image->supported_samples);

        new_backing = &backing_images.emplace_back();
        new_backing->num_samples = num_samples;
        new_backing->image = VideoCore::UniqueImage{instance.GetDevice(), instance.GetAllocator()};
        new_backing->image.Create(new_image_ci, true);
        new_backing->needs_init = new_backing->image.pooled;

        Vulkan::SetObjectName(instance.GetDevice(), new_backing->image.image,
                              "Image {}x{}x{} {} {} {:#x}:{:#x} L:{} M:{} S:{} (backing)",
                              info.size.width, info.size.height, info.size.depth,
                              AmdGpu::NameOf(info.tile_mode), vk::to_string(info.pixel_format),
                              info.guest_address, info.guest_size, info.resources.layers,
                              info.resources.levels, num_samples);
    } else {
        new_backing = std::addressof(*it);
    }

    if (copy_backing) {
        scheduler.EndRendering();
        ASSERT(image->info.resources.levels == 1 && image->info.resources.layers == 1);

        // Transition current backing to shader read layout
        Transit(image, vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead);

        // Transition dest backing to color attachment layout, not caring of previous contents
        constexpr auto dst_stage = vk::PipelineStageFlagBits2::eColorAttachmentOutput;
        constexpr auto dst_access =
            vk::AccessFlagBits2::eColorAttachmentRead | vk::AccessFlagBits2::eColorAttachmentWrite;
        constexpr auto dst_layout = vk::ImageLayout::eColorAttachmentOptimal;
        image_barriers.push_back(vk::ImageMemoryBarrier2{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_access,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = dst_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = new_backing->image,
            .subresourceRange{
                .aspectMask = image->aspect_mask,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = image->info.resources.layers,
            },
        });
        FlushBarriers();

        // Copy between ms and non ms backing images
        blit_helper->CopyBetweenMsImages(
            info.size.width, info.size.height, new_backing->num_samples, info.pixel_format,
            backing->num_samples > 1, backing->image, new_backing->image);

        // The blit wrote the whole backing.
        new_backing->needs_init = false;

        // Update current layout in tracker to new backings layout
        new_backing->state.layout = dst_layout;
        new_backing->state.access_mask = dst_access;
        new_backing->state.pl_stage = dst_stage;
    }

    backing = new_backing;
}

void Runtime::InitBacking(VideoCore::Image* image) {
    auto& backing = *image->backing;
    backing.needs_init = false;
    const auto& image_ci = backing.image.image_ci;
    const vk::Image handle = backing.image;

    // The recorder records into buffers of the same command pool.
    scheduler.DrainCommandStream();
    const auto cmdbuf = scheduler.UploadCommandBuffer();

    const bool is_depth = static_cast<bool>(image->aspect_mask & vk::ImageAspectFlagBits::eDepth);
    const vk::ImageSubresourceRange range = {
        .aspectMask = image->aspect_mask,
        .baseMipLevel = 0,
        .levelCount = VK_REMAINING_MIP_LEVELS,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };
    constexpr auto stages = vk::PipelineStageFlagBits2::eClear | vk::PipelineStageFlagBits2::eCopy;
    const vk::ImageMemoryBarrier2 barrier = {
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = stages,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = handle,
        .subresourceRange = range,
    };
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &barrier,
    });

    if (is_depth) {
        cmdbuf.clearDepthStencilImage(handle, vk::ImageLayout::eTransferDstOptimal,
                                      vk::ClearDepthStencilValue{}, range);
    } else if (vk::blockExtent(image_ci.format)[0] == 1) {
        cmdbuf.clearColorImage(handle, vk::ImageLayout::eTransferDstOptimal, vk::ClearColorValue{},
                               range);
    } else {
        // Compressed formats cannot be cleared. A pooled one is at most half a block, so is
        // any of its mips.
        constexpr u64 ZeroSize = VideoCore::UniqueImage::TexturePoolBlockSize / 2;
        if (!zero_buffer) {
            zero_buffer = std::make_unique<VideoCore::Buffer>(
                instance, 0, ZeroSize, VideoCore::MemoryType::DeviceLocal, "Image zero buffer");
            cmdbuf.fillBuffer(zero_buffer->Handle(), 0, ZeroSize, 0);
            const vk::MemoryBarrier2 filled = {
                .srcStageMask = vk::PipelineStageFlagBits2::eClear,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .memoryBarrierCount = 1,
                .pMemoryBarriers = &filled,
            });
        }
        boost::container::small_vector<vk::BufferImageCopy, 16> copies;
        for (u32 mip = 0; mip < image_ci.mipLevels; ++mip) {
            copies.push_back({
                .imageSubresource{
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .mipLevel = mip,
                    .baseArrayLayer = 0,
                    .layerCount = image_ci.arrayLayers,
                },
                .imageExtent = {std::max(image_ci.extent.width >> mip, 1u),
                                std::max(image_ci.extent.height >> mip, 1u),
                                std::max(image_ci.extent.depth >> mip, 1u)},
            });
        }
        cmdbuf.copyBufferToImage(zero_buffer->Handle(), handle,
                                 vk::ImageLayout::eTransferDstOptimal, copies);
    }

    // The first use transitions from here, which also orders it after the zeroing.
    backing.state = {
        .pl_stage = stages,
        .access_mask = vk::AccessFlagBits2::eTransferWrite,
        .layout = vk::ImageLayout::eTransferDstOptimal,
    };
}

bool Runtime::IsBufferAccessed(const VideoCore::Buffer* handle, u64 offset, u64 size,
                               bool check_read_access) {
    if ((handle == untracked_read_buffer ||
         (untracked_host_read_buffer && handle == untracked_host_read_buffer)) &&
        !check_read_access) {
        // Writes to it are never recorded, so a read-side check can never find one.
        return false;
    }
    // nhlport (TR P2-F)
    bool fast_access = false;
    if (barrier_fast_mode != BARRIER_FAST_OFF) {
        fast_access = IsBufferAccessedFast(handle, offset, size, check_read_access);
        if (barrier_fast_mode == BARRIER_FAST_ON) {
            return fast_access;
        }
    }
    MakeCurrent(handle);
    bool has_access = resource->write_ranges.Overlaps(offset, offset + size);
    if (check_read_access && !has_access) {
        has_access |= resource->read_ranges.Overlaps(offset, offset + size);
    }
    if (barrier_fast_mode == BARRIER_FAST_VERIFY) [[unlikely]] {
        VerifyBarrierFast(fast_access != has_access);
    }
    return has_access;
}

void Runtime::AccessBuffer(const VideoCore::Buffer* handle, u64 offset, u64 size,
                           vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access) {
    if ((handle == untracked_read_buffer ||
         (untracked_host_read_buffer && handle == untracked_host_read_buffer)) &&
        !(src_access & (vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eTransferWrite |
                        vk::AccessFlagBits2::eMemoryWrite))) {
        // A read of a region nothing on the GPU writes needs no write-after-read barrier.
        return;
    }
    // nhlport (TR P2-F): the fast tracker replaces this lookup when it is on alone.
    if (barrier_fast_mode != BARRIER_FAST_ON) {
        MakeCurrent(handle);
    }

    const Interval range = {
        .start = offset,
        .end = offset + size,
    };

    constexpr static vk::AccessFlags2 READ_MASK =
        vk::AccessFlagBits2::eIndexRead | vk::AccessFlagBits2::eVertexAttributeRead |
        vk::AccessFlagBits2::eUniformRead | vk::AccessFlagBits2::eShaderRead |
        vk::AccessFlagBits2::eColorAttachmentRead |
        vk::AccessFlagBits2::eDepthStencilAttachmentRead | vk::AccessFlagBits2::eTransferRead |
        vk::AccessFlagBits2::eMemoryRead;

    constexpr static vk::AccessFlags2 WRITE_MASK =
        vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eColorAttachmentWrite |
        vk::AccessFlagBits2::eDepthStencilAttachmentWrite | vk::AccessFlagBits2::eTransferWrite |
        vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eTransformFeedbackWriteEXT;

    // nhlport (TR P2-F): the barrier masks below are the same either way; only the range sets
    // (which feed IsBufferAccessed) are kept by the fast tracker.
    if (barrier_fast_mode != BARRIER_FAST_OFF) {
        AccessBufferFast(handle, range, static_cast<bool>(src_access & WRITE_MASK),
                         static_cast<bool>(src_access & READ_MASK));
    }
    if (barrier_fast_mode != BARRIER_FAST_ON) {
        if (src_access & WRITE_MASK) {
            resource->write_ranges.Add(range);
        }
        if (src_access & READ_MASK) {
            resource->read_ranges.Add(range);
        }
        if (barrier_fast_mode == BARRIER_FAST_VERIFY) [[unlikely]] {
            const auto same = [](const BufferBarriers::AccessList& a,
                                 const BufferBarriers::AccessList& b) {
                return std::ranges::equal(a, b, [](const Interval& x, const Interval& y) {
                    return x.start == y.start && x.end == y.end;
                });
            };
            const bool differs = fast_resource->handle != resource->handle ||
                                 !same(fast_resource->read_ranges, resource->read_ranges) ||
                                 !same(fast_resource->write_ranges, resource->write_ranges);
            VerifyBarrierFast(false);
            if (differs) {
                ++barrier_fast_stats.range_mismatches;
            }
        }
    }

    memory_barrier.srcStageMask |= src_stage;
    memory_barrier.srcAccessMask |= src_access & WRITE_MASK;
}

void Runtime::FlushBarriers(CommandStream::Writer* writer, std::source_location loc) {
    vk::DependencyInfo dep_info{};

    if (memory_barrier.srcStageMask) {
        dep_info.pMemoryBarriers = &memory_barrier;
        dep_info.memoryBarrierCount = 1U;
    }
    if (!image_barriers.empty()) {
        dep_info.pImageMemoryBarriers = image_barriers.data();
        dep_info.imageMemoryBarrierCount = static_cast<u32>(image_barriers.size());
    }

    if (!dep_info.memoryBarrierCount && !dep_info.imageMemoryBarrierCount) {
        return;
    }

    if (writer) {
        scheduler.EndRendering(*writer);
    } else {
        scheduler.EndRendering(loc);
    }
    // nhlport (from the Be a Pro fork, R8): a depth attachment that is also sampled still does its
    // attachment store at EndRendering, after resource binding may have recorded ShaderRead only.
    // Include that store in the source scope of the transitions (Vulkan validation:
    // SYNC-HAZARD-WRITE-AFTER-WRITE on D32SfloatS8Uint attachments).
    for (auto& barrier : image_barriers) {
        if ((barrier.subresourceRange.aspectMask &
             (vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil)) &&
            barrier.oldLayout != vk::ImageLayout::eUndefined &&
            barrier.srcQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED &&
            barrier.dstQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED) {
            barrier.srcStageMask |= vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                    vk::PipelineStageFlagBits2::eLateFragmentTests;
            barrier.srcAccessMask |= vk::AccessFlagBits2::eDepthStencilAttachmentWrite;
            // nhlport (Vulkan validation, SYNC-HAZARD-READ-AFTER-WRITE at vkCmdBeginRendering):
            // the same depth image is then often loaded as the attachment without another
            // transition, so the transition must also be visible to the attachment load.
            barrier.dstStageMask |= vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                    vk::PipelineStageFlagBits2::eLateFragmentTests;
            barrier.dstAccessMask |= vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                     vk::AccessFlagBits2::eDepthStencilAttachmentWrite;
        }
    }
    if (writer) {
        writer->pipelineBarrier2(dep_info);
    } else {
        scheduler.CommandBuffer(loc).pipelineBarrier2(dep_info);
    }

    memory_barrier.srcStageMask = vk::PipelineStageFlagBits2::eNone;
    memory_barrier.srcAccessMask = vk::AccessFlagBits2::eNone;

    image_barriers.clear();
    // nhlport (TR P2-F): keep the entries and their storage; only the live ones are reset.
    if (barrier_fast_mode == BARRIER_FAST_VERIFY && fast_active != resources.size()) [[unlikely]] {
        ++barrier_fast_stats.flush_mismatches;
    }
    for (std::size_t i = 0; i < fast_active; ++i) {
        auto& entry = fast_resources[i];
        entry.read_ranges.Clear();
        entry.write_ranges.Clear();
        entry.last_read = {};
        entry.last_write = {};
        entry.handle = nullptr;
        fast_handles[i] = nullptr;
    }
    fast_active = 0;
    fast_resource = nullptr;
    for (auto& resource : resources) {
        resource.read_ranges.Clear();
        resource.write_ranges.Clear();
    }
    resources.clear();
    resource = nullptr;
}

void Runtime::MakeCurrent(const VideoCore::Buffer* handle) {
    if (resource && resource->handle == handle) {
        return;
    }
    auto it = std::ranges::find(resources, handle, &BufferBarriers::handle);
    if (it != resources.end()) {
        resource = std::addressof(*it);
        return;
    }
    resource = &resources.emplace_back(handle);
}

// nhlport (TR P2-F): same lookup as MakeCurrent over a dense handle array; entries past
// fast_active are reused with their interval storage instead of being allocated again.
Runtime::FastBarriers& Runtime::MakeCurrentFast(const VideoCore::Buffer* handle) {
    if (fast_resource && fast_resource->handle == handle) {
        return *fast_resource;
    }
    for (std::size_t i = 0; i < fast_active; ++i) {
        if (fast_handles[i] == handle) {
            fast_resource = &fast_resources[i];
            return *fast_resource;
        }
    }
    if (fast_active == fast_resources.size()) {
        fast_resources.emplace_back();
        fast_handles.push_back(nullptr);
    }
    FastBarriers& entry = fast_resources[fast_active];
    entry.handle = handle;
    fast_handles[fast_active] = handle;
    ++fast_active;
    fast_resource = &entry;
    return entry;
}

bool Runtime::IsBufferAccessedFast(const VideoCore::Buffer* handle, u64 offset, u64 size,
                                   bool check_read_access) {
    const FastBarriers& entry = MakeCurrentFast(handle);
    const u64 end = offset + size;
    bool has_access = entry.write_ranges.Overlaps(offset, end);
    if (check_read_access && !has_access) {
        has_access = entry.read_ranges.Overlaps(offset, end);
    }
    return has_access;
}

void Runtime::AccessBufferFast(const VideoCore::Buffer* handle, const Interval& range,
                               bool is_write, bool is_read) {
    FastBarriers& entry = MakeCurrentFast(handle);
    // A range inside an interval already in the set leaves the set unchanged, as with Add().
    const auto update = [&](BufferBarriers::AccessList& list, Interval& last) {
        if (range.start >= last.start && range.end <= last.end) {
            ++barrier_fast_stats.skipped;
            return;
        }
        if (range.start < range.end) {
            last = list.AddMerge(range);
        }
    };
    if (is_write) {
        update(entry.write_ranges, entry.last_write);
    }
    if (is_read) {
        update(entry.read_ranges, entry.last_read);
    }
    if (++barrier_fast_stats.accesses >= barrier_fast_stats.next_log) [[unlikely]] {
        barrier_fast_stats.next_log += 1ULL << 20;
        LOG_INFO(Render_Vulkan,
                 "Barrier fast: accesses={} skipped={} live_buffers={} pooled={} | verify "
                 "checks={} decision_mismatch={} range_mismatch={} flush_mismatch={}",
                 barrier_fast_stats.accesses, barrier_fast_stats.skipped, fast_active,
                 fast_resources.size(), barrier_fast_stats.checks,
                 barrier_fast_stats.decision_mismatches, barrier_fast_stats.range_mismatches,
                 barrier_fast_stats.flush_mismatches);
    }
}

void Runtime::VerifyBarrierFast(bool decision_mismatch) {
    ++barrier_fast_stats.checks;
    if (decision_mismatch) {
        ++barrier_fast_stats.decision_mismatches;
        // Bounded: the first few, then only the periodic counter line.
        if (barrier_fast_stats.decision_mismatches <= 8) {
            LOG_INFO(Render_Vulkan, "Barrier fast verify: IsBufferAccessed differs (#{})",
                     barrier_fast_stats.decision_mismatches);
        }
    }
}

} // namespace Vulkan

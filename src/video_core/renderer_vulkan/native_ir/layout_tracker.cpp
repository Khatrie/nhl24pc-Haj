// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>

#include "video_core/renderer_vulkan/native_ir/layout_tracker.h"

namespace Vulkan::NativeIr {

namespace {

constexpr vk::AccessFlags2 WriteAccess = vk::AccessFlagBits2::eTransferWrite |
                                         vk::AccessFlagBits2::eShaderWrite |
                                         vk::AccessFlagBits2::eShaderStorageWrite |
                                         vk::AccessFlagBits2::eMemoryWrite;

vk::AccessFlags2 SrcAccess(vk::AccessFlags2 a) {
    // A barrier needs a source access when the previous use is unknown.
    return a ? a : vk::AccessFlags2(vk::AccessFlagBits2::eMemoryWrite);
}

} // Anonymous namespace

void LayoutTracker::Transition(const ImageRef& image, const SubRange& range,
                               vk::ImageLayout layout, vk::AccessFlags2 access,
                               vk::PipelineStageFlags2 stages,
                               std::vector<vk::ImageMemoryBarrier2>& out) {
    const u32 mips = std::max(image.mips, 1u);
    const u32 layers = std::max(image.layers, 1u);
    Entry& e = images[image.handle];
    if (e.sub.empty() || e.mips != mips || e.layers != layers) {
        e.mips = mips;
        e.layers = layers;
        e.sub.assign(size_t(mips) * layers, State{});
    }
    const u32 mip0 = std::min(range.base_mip, mips - 1);
    const u32 mip1 = range.mips == ~0u ? mips : std::min(mips, mip0 + std::max(range.mips, 1u));
    const u32 layer0 = std::min(range.base_layer, layers - 1);
    const u32 layer1 =
        range.layers == ~0u ? layers : std::min(layers, layer0 + std::max(range.layers, 1u));

    // One barrier per run of layers with the same old state on a mip, so a whole-image change
    // from a uniform state is one barrier.
    for (u32 mip = mip0; mip < mip1; ++mip) {
        u32 layer = layer0;
        while (layer < layer1) {
            const State old = e.sub[size_t(mip) * layers + layer];
            u32 end = layer + 1;
            while (end < layer1) {
                const State& s = e.sub[size_t(mip) * layers + end];
                if (s.layout != old.layout || s.access != old.access || s.stages != old.stages) {
                    break;
                }
                ++end;
            }
            const bool was_write = static_cast<bool>(old.access & WriteAccess);
            if (old.layout != layout || old.access != access || was_write) {
                out.push_back(vk::ImageMemoryBarrier2{
                    .srcStageMask = old.stages,
                    .srcAccessMask = SrcAccess(old.access),
                    .dstStageMask = stages,
                    .dstAccessMask = access,
                    .oldLayout = old.layout,
                    .newLayout = layout,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = image.image,
                    .subresourceRange{
                        .aspectMask = image.aspect,
                        .baseMipLevel = mip,
                        .levelCount = 1,
                        .baseArrayLayer = layer,
                        .layerCount = end - layer,
                    },
                });
            }
            for (u32 l = layer; l < end; ++l) {
                e.sub[size_t(mip) * layers + l] = State{layout, access, stages};
            }
            layer = end;
        }
    }
}

void LayoutTracker::Forget(ImageHandle handle) {
    images.erase(handle);
}

vk::ImageLayout LayoutTracker::LayoutOf(ImageHandle handle, u32 mip, u32 layer) const {
    const auto it = images.find(handle);
    if (it == images.end() || mip >= it->second.mips || layer >= it->second.layers) {
        return vk::ImageLayout::eUndefined;
    }
    return it->second.sub[size_t(mip) * it->second.layers + layer].layout;
}

} // namespace Vulkan::NativeIr

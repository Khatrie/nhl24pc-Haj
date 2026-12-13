// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native IR, Stage 4): standalone image layout tracker. Same rules as
// VideoCore::Image::GetBarriers (a barrier when the layout or access changes, or the last access
// wrote), so the test exercises the behaviour the bridge gets from the texture cache. Stage 2's
// native allocator can use it directly for the images it owns.

#pragma once

#include <unordered_map>
#include <vector>

#include "video_core/renderer_vulkan/native_ir/native_backend.h"

namespace Vulkan::NativeIr {

class LayoutTracker final : public ImageStates {
public:
    void Transition(const ImageRef& image, const SubRange& range, vk::ImageLayout layout,
                    vk::AccessFlags2 access, vk::PipelineStageFlags2 stages,
                    std::vector<vk::ImageMemoryBarrier2>& out) override;

    /// Forgets an image (destroyed or aliased; the next use starts from UNDEFINED).
    void Forget(ImageHandle handle);

    /// Layout of one subresource, UNDEFINED if never seen.
    vk::ImageLayout LayoutOf(ImageHandle handle, u32 mip, u32 layer) const;

private:
    struct State {
        vk::ImageLayout layout = vk::ImageLayout::eUndefined;
        vk::AccessFlags2 access{};
        vk::PipelineStageFlags2 stages = vk::PipelineStageFlagBits2::eAllCommands;
    };
    struct Entry {
        u32 mips = 1;
        u32 layers = 1;
        std::vector<State> sub; ///< mip * layers + layer
    };
    std::unordered_map<ImageHandle, Entry> images;
};

} // namespace Vulkan::NativeIr

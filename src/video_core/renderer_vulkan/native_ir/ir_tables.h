// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native IR, Stage 4): enum and state tables from DRAW_COMMANDS.md sections 5.2, 5.5,
// 5.6 and 5.9. Kept separate from the translator so the test can check every entry.

#pragma once

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan::NativeIr {

/// GCN VGT primitive type (draw record +3) to Vulkan topology (spec 5.2, C).
/// Returns false for RECTLIST, QUADLIST, QUADSTRIP and POLYGON, which have no Vulkan match
/// (spec 8.2). Run 7 saw only 4 (triangle list) in 2.83M draws.
constexpr bool MapPrimitive(u8 prim, vk::PrimitiveTopology& out) noexcept {
    switch (prim) {
    case 1:
        out = vk::PrimitiveTopology::ePointList;
        return true;
    case 2:
        out = vk::PrimitiveTopology::eLineList;
        return true;
    case 3:
        out = vk::PrimitiveTopology::eLineStrip;
        return true;
    case 4:
        out = vk::PrimitiveTopology::eTriangleList;
        return true;
    case 5:
        out = vk::PrimitiveTopology::eTriangleFan;
        return true;
    case 6:
        out = vk::PrimitiveTopology::eTriangleStrip;
        return true;
    case 9:
        out = vk::PrimitiveTopology::ePatchList;
        return true;
    default:
        return false;
    }
}

/// Record blend factor (5 bits) to VkBlendFactor (spec 5.6; record enum C, table I).
/// `alpha` picks CONSTANT_ALPHA for BLEND_FACTOR in the alpha equation, like D3D.
constexpr vk::BlendFactor MapBlendFactor(u32 f, bool alpha) noexcept {
    switch (f) {
    case 0:
        return vk::BlendFactor::eZero;
    case 1:
        return vk::BlendFactor::eOne;
    case 2:
        return vk::BlendFactor::eSrcColor;
    case 3:
        return vk::BlendFactor::eOneMinusSrcColor;
    case 4:
        return vk::BlendFactor::eSrcAlpha;
    case 5:
        return vk::BlendFactor::eOneMinusSrcAlpha;
    case 6:
        return vk::BlendFactor::eDstColor;
    case 7:
        return vk::BlendFactor::eOneMinusDstColor;
    case 8:
        return vk::BlendFactor::eDstAlpha;
    case 9:
        return vk::BlendFactor::eOneMinusDstAlpha;
    case 10:
        return vk::BlendFactor::eSrcAlphaSaturate;
    case 11:
        return alpha ? vk::BlendFactor::eConstantAlpha : vk::BlendFactor::eConstantColor;
    case 12:
        return alpha ? vk::BlendFactor::eOneMinusConstantAlpha
                     : vk::BlendFactor::eOneMinusConstantColor;
    case 13:
        return vk::BlendFactor::eSrc1Color;
    case 14:
        return vk::BlendFactor::eOneMinusSrc1Color;
    case 15:
        return vk::BlendFactor::eSrc1Alpha;
    case 16:
        return vk::BlendFactor::eOneMinusSrc1Alpha;
    default:
        return vk::BlendFactor::eOne; // what the PS4 code does for values above 16
    }
}

/// Blend ops 0-4 equal VkBlendOp (C). Values 5-7 are not defined; ADD is the safe reading.
constexpr vk::BlendOp MapBlendOp(u32 op) noexcept {
    return op <= 4 ? static_cast<vk::BlendOp>(op) : vk::BlendOp::eAdd;
}

/// Compare functions and stencil ops are written raw into ZFUNC / STENCILFUNC / STENCILOP and
/// match the Vulkan enums value for value (spec section 0, C).
constexpr vk::CompareOp MapCompare(u32 v) noexcept {
    return static_cast<vk::CompareOp>(v & 7);
}
constexpr vk::StencilOp MapStencilOp(u32 v) noexcept {
    return static_cast<vk::StencilOp>(v & 7);
}

/// RasterizerState cull bits 1-2: 0 none, 1 front, 2 or 3 back (C).
constexpr vk::CullModeFlags MapCull(u8 flags) noexcept {
    switch ((flags >> 1) & 3) {
    case 0:
        return vk::CullModeFlagBits::eNone;
    case 1:
        return vk::CullModeFlagBits::eFront;
    default:
        return vk::CullModeFlagBits::eBack;
    }
}

/// One resource state of a ResourceTransition entry, as Vulkan sync2 terms.
struct StateSync {
    vk::ImageLayout layout;
    vk::PipelineStageFlags2 stages;
    vk::AccessFlags2 access;
    bool known; ///< false when the state had bits the table doesn't cover
};

/// Known state bits (spec 5.9, I until dump 1 is decoded; 0x1/0x2 are treated as 0x8 by
/// 0x2fd50, C).
constexpr u16 StateUav = 0x0008;
constexpr u16 StateRenderTarget = 0x0010;
constexpr u16 StateDepthWrite = 0x0020;
constexpr u16 StateShaderRead = 0x0040 | 0x0080 | 0x0100 | 0x0200;
constexpr u16 StateCopyDest = 0x0400;
constexpr u16 StateCopySource = 0x1000;
constexpr u16 StateKnownBits = 0x0003 | StateUav | StateRenderTarget | StateDepthWrite |
                               StateShaderRead | StateCopyDest | StateCopySource;

/// Maps a state word to layout, stages and access. When more than one layout fits (for
/// example render target plus shader read), GENERAL is used, which is valid for every use.
/// State 0 (D3D12 "common", the most frequent after-state in run 7) and unknown bits fall back
/// to GENERAL with ALL_COMMANDS and full memory access, so a wrong guess costs speed, not
/// correctness. TODO(dump 1): replace the fallbacks once the state words are decoded.
constexpr StateSync MapState(u16 state, bool depth_image) noexcept {
    using L = vk::ImageLayout;
    using S = vk::PipelineStageFlagBits2;
    using A = vk::AccessFlagBits2;
    if (state & 0x3) {
        state = static_cast<u16>((state & ~0x3) | StateUav);
    }
    const bool known = (state & ~StateKnownBits) == 0 && state != 0;
    if (!known) {
        return {L::eGeneral, S::eAllCommands, A::eMemoryRead | A::eMemoryWrite, false};
    }
    u32 layouts = 0;
    L layout = L::eGeneral;
    vk::PipelineStageFlags2 stages{};
    vk::AccessFlags2 access{};
    if (state & StateUav) {
        ++layouts;
        layout = L::eGeneral;
        stages |= S::eComputeShader | S::eFragmentShader | S::eVertexShader;
        access |= A::eShaderStorageRead | A::eShaderStorageWrite;
    }
    if (state & StateRenderTarget) {
        ++layouts;
        layout = L::eColorAttachmentOptimal;
        stages |= S::eColorAttachmentOutput;
        access |= A::eColorAttachmentRead | A::eColorAttachmentWrite;
    }
    if (state & StateDepthWrite) {
        ++layouts;
        layout = L::eDepthStencilAttachmentOptimal;
        stages |= S::eEarlyFragmentTests | S::eLateFragmentTests;
        access |= A::eDepthStencilAttachmentRead | A::eDepthStencilAttachmentWrite;
    }
    if (state & StateShaderRead) {
        ++layouts;
        layout = L::eShaderReadOnlyOptimal;
        stages |= S::eVertexShader | S::eFragmentShader | S::eComputeShader;
        access |= A::eShaderSampledRead | A::eShaderStorageRead | A::eUniformRead;
    }
    if (state & StateCopyDest) {
        ++layouts;
        layout = L::eTransferDstOptimal;
        stages |= S::eCopy;
        access |= A::eTransferWrite;
    }
    if (state & StateCopySource) {
        ++layouts;
        layout = L::eTransferSrcOptimal;
        stages |= S::eCopy;
        access |= A::eTransferRead;
    }
    if (layouts > 1) {
        // Depth targets that are also sampled keep a read-only depth layout when only depth
        // write and shader read are set; anything else mixed is GENERAL.
        if (depth_image && state == (state & (StateDepthWrite | StateShaderRead)) &&
            (state & StateShaderRead)) {
            layout = L::eDepthStencilReadOnlyOptimal;
            access &= ~vk::AccessFlags2(A::eDepthStencilAttachmentWrite);
        } else {
            layout = L::eGeneral;
        }
    }
    if (layout == L::eShaderReadOnlyOptimal && depth_image) {
        layout = L::eDepthStencilReadOnlyOptimal;
    }
    return {layout, stages, access, true};
}

} // namespace Vulkan::NativeIr

// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <bitset>
#include <cstring>

#include "common/types.h"
#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/profile.h"

namespace Shader {

struct VsAttribSpecialization {
    u32 divisor{};
    AmdGpu::NumberClass num_class{};
    AmdGpu::CompMapping dst_select{};

    bool operator==(const VsAttribSpecialization&) const = default;
};

struct BufferSpecialization {
    u32 stride : 14;
    u32 is_formatted : 1;
    u32 swizzle_enable : 1;
    u32 data_format : 6;
    u32 num_format : 4;
    u32 index_stride : 2;
    u32 element_size : 2;
    AmdGpu::CompMapping dst_select{};
    AmdGpu::NumberConversion num_conversion{};

    bool operator==(const BufferSpecialization& other) const {
        return stride == other.stride && is_formatted == other.is_formatted &&
               swizzle_enable == other.swizzle_enable &&
               (!is_formatted ||
                (data_format == other.data_format && num_format == other.num_format &&
                 dst_select == other.dst_select && num_conversion == other.num_conversion)) &&
               (!swizzle_enable ||
                (index_stride == other.index_stride && element_size == other.element_size));
    }
};

struct ImageSpecialization {
    AmdGpu::ImageType type = AmdGpu::ImageType::Color2D;
    bool is_integer = false;
    bool is_storage = false;
    bool is_srgb = false;
    AmdGpu::CompMapping dst_select{};
    AmdGpu::NumberConversion num_conversion{};
    // FIXME any pipeline cache changes needed?
    u32 num_bindings = 0;

    bool operator==(const ImageSpecialization&) const = default;
};

struct FMaskSpecialization {
    u32 width;
    u32 height;

    bool operator==(const FMaskSpecialization&) const = default;
};

struct SamplerSpecialization {
    u8 force_unnormalized : 1;
    u8 force_degamma : 1;

    bool operator==(const SamplerSpecialization&) const = default;
};

/**
 * Alongside runtime information, this structure also checks bound resources
 * for compatibility. Can be used as a key for storing shader permutations.
 * Is separate from runtime information, because resource layout can only be deduced
 * after the first compilation of a module.
 */
struct StageSpecialization {
    static constexpr size_t MaxStageResources = 128;

    const Info* info{};
    RuntimeInfo runtime_info{};
    std::bitset<MaxStageResources> bitset{};
    Gcn::FetchShaderData fetch_shader_data{};
    SmallVector<VsAttribSpecialization, 32> vs_attribs;
    SmallVector<BufferSpecialization, 16> buffers;
    SmallVector<ImageSpecialization, 16> images;
    SmallVector<FMaskSpecialization, 8> fmasks;
    SmallVector<SamplerSpecialization, 16> samplers;
    Backend::Bindings start{};

    StageSpecialization() = default;
    StageSpecialization(const Info& info_, RuntimeInfo runtime_info_, const Profile& profile_,
                        Backend::Bindings start_) {
        Assign(info_, runtime_info_, profile_, start_);
    }

    /// nhlport (M01): refills this object in place, giving the same result as constructing a new
    /// one, so a reused object keeps its storage instead of being built and destroyed per draw.
    void Assign(const Info& info_, RuntimeInfo runtime_info_, const Profile& profile_,
                Backend::Bindings start_) {
        info = &info_;
        runtime_info = runtime_info_;
        start = start_;
        bitset.reset();
        fetch_shader_data.size = 0;
        fetch_shader_data.attributes.clear();
        fetch_shader_data.vertex_offset_sgpr = -1;
        fetch_shader_data.instance_offset_sgpr = -1;
        vs_attribs.clear();
        buffers.clear();
        images.clear();
        fmasks.clear();
        samplers.clear();
        // nhlport (CP60-05): memoized parse, same result (NHLPORT_OPT_FETCH_MEMO=1).
        if (info_.sw_stage == SwStage::Vertex &&
            Gcn::ParseFetchShaderMemo(info_, fetch_shader_data)) {
            // Specialize shader on VS input number types to follow spec.
            ForEachSharp(vs_attribs, fetch_shader_data.attributes,
                         [this](auto& spec, const auto& desc, AmdGpu::Buffer sharp) {
                             using InstanceIdType = Shader::Gcn::VertexAttribute::InstanceIdType;
                             if (const auto step_rate = desc.GetStepRate();
                                 step_rate != InstanceIdType::None) {
                                 spec.divisor = step_rate == InstanceIdType::OverStepRate0
                                                    ? runtime_info.sw.vs.step_rate_0
                                                    : (step_rate == InstanceIdType::OverStepRate1
                                                           ? runtime_info.sw.vs.step_rate_1
                                                           : 1);
                             }
                             spec.num_class = AmdGpu::GetNumberClass(sharp.GetNumberFmt());
                             spec.dst_select = sharp.DstSelect();
                         });
        }
        u32 binding{};
        ForEachSharp(binding, buffers, info->buffers,
                     [](auto& spec, const auto& desc, AmdGpu::Buffer sharp) {
                         spec.stride = sharp.GetStride();
                         spec.is_formatted = desc.is_formatted;
                         spec.swizzle_enable = sharp.swizzle_enable;
                         if (spec.is_formatted) {
                             spec.data_format = static_cast<u32>(sharp.GetDataFmt());
                             spec.num_format = static_cast<u32>(sharp.GetNumberFmt());
                             spec.dst_select = sharp.DstSelect();
                             spec.num_conversion = sharp.GetNumberConversion();
                         }
                         if (spec.swizzle_enable) {
                             spec.index_stride = sharp.index_stride;
                             spec.element_size = sharp.element_size;
                         }
                     });
        ForEachSharp(binding, images, info->images,
                     [&](auto& spec, const auto& desc, AmdGpu::Image sharp) {
                         spec.type = sharp.GetViewType(desc.is_array);
                         spec.is_integer = AmdGpu::IsInteger(sharp.GetNumberFmt());
                         spec.is_storage = desc.is_written;
                         if (spec.is_storage) {
                             spec.dst_select = sharp.DstSelect();
                         } else {
                             spec.is_srgb = sharp.GetNumberFmt() == AmdGpu::NumberFormat::Srgb;
                         }
                         spec.num_conversion = sharp.GetNumberConversion();
                         spec.num_bindings = desc.NumBindings(*info);
                     });
        ForEachSharp(binding, fmasks, info->fmasks,
                     [](auto& spec, const auto& desc, AmdGpu::Image sharp) {
                         spec.width = sharp.width;
                         spec.height = sharp.height;
                     });
        ForEachSharp(samplers, info->samplers,
                     [](auto& spec, const auto& desc, AmdGpu::Sampler sharp) {
                         spec.force_unnormalized = sharp.force_unnormalized;
                         spec.force_degamma = sharp.force_degamma;
                     });

        // Initialize runtime_info fields that rely on analysis in tessellation passes
        if (info->sw_stage == SwStage::TessellationControl ||
            info->sw_stage == SwStage::TessellationEval) {
            TessellationDataConstantBuffer tess_constants{};
            info->ReadTessConstantBuffer(tess_constants);
            runtime_info.InitFromTessConstants(tess_constants);
        }
    }

    /// nhlport (P2-G signature): feeds `sink` every guest bit Assign reads from the stage's
    /// sharps, taken after the same GetSharp post-ops, in a fixed order. For one info, runtime
    /// info, start binding and fetch shader, two walks that feed the same words give the same
    /// specialization. Keep in step with Assign: a sharp field Assign starts reading has to be
    /// fed here too. `sink(u32)` returns false to stop the walk; the walk then returns false.
    template <typename Sink>
    static bool WalkSignature(const Info& info, const Gcn::FetchShaderData& fetch, Sink&& sink) {
        const auto word = [](const auto& sharp, u32 index) {
            u32 value;
            std::memcpy(&value, reinterpret_cast<const u8*>(&sharp) + index * sizeof(u32),
                        sizeof(u32));
            return value;
        };
        // V#: dst_sel 0-11, num_format 12-14, data_format 15-18 of word 3.
        constexpr u32 BufferFormatBits = 0x0007FFFFu;
        // V#: element_size 19-20, index_stride 21-22 of word 3, read with swizzle_enable.
        constexpr u32 BufferSwizzleBits = 0x00780000u;
        // V#: stride 16-29 and swizzle_enable 31 of word 1.
        constexpr u32 BufferStrideBits = 0xBFFF0000u;
        constexpr u32 BufferSwizzleEnable = 0x80000000u;
        // T#: data_format 20-25 and num_format 26-29 of word 1.
        constexpr u32 ImageFormatBits = 0x3FF00000u;
        // T#: dst_sel 0-11, base_level 12-15, last_level 16-19 and type 28-31 of word 3.
        constexpr u32 ImageViewBits = 0xF00FFFFFu;
        // T#: width 0-13 and height 14-27 of word 2 (FMASK).
        constexpr u32 FmaskSizeBits = 0x0FFFFFFFu;
        // S#: force_unnormalized 15 and force_degamma 20 of word 0.
        constexpr u32 SamplerBits = (1u << 15) | (1u << 20);

        for (const auto& attrib : fetch.attributes) {
            const auto sharp = attrib.GetSharp(info);
            const bool valid = static_cast<bool>(sharp);
            if (!sink(valid ? 1u : 0u) || (valid && !sink(word(sharp, 3) & BufferFormatBits))) {
                return false;
            }
        }
        for (const auto& desc : info.buffers) {
            const auto sharp = desc.GetSharp(info);
            const bool valid = static_cast<bool>(sharp);
            if (!sink(valid ? 1u : 0u)) {
                return false;
            }
            if (!valid) {
                continue;
            }
            const u32 w1 = word(sharp, 1);
            const u32 w3_mask = (desc.is_formatted ? BufferFormatBits : 0u) |
                                ((w1 & BufferSwizzleEnable) ? BufferSwizzleBits : 0u);
            if (!sink(w1 & BufferStrideBits) || !sink(word(sharp, 3) & w3_mask)) {
                return false;
            }
        }
        for (const auto& desc : info.images) {
            const auto sharp = desc.GetSharp(info);
            const bool valid = static_cast<bool>(sharp);
            if (!sink(valid ? 1u : 0u) ||
                (valid && (!sink(word(sharp, 1) & ImageFormatBits) ||
                           !sink(word(sharp, 3) & ImageViewBits)))) {
                return false;
            }
        }
        for (const auto& desc : info.fmasks) {
            const auto sharp = desc.GetSharp(info);
            const bool valid = static_cast<bool>(sharp);
            if (!sink(valid ? 1u : 0u) || (valid && !sink(word(sharp, 2) & FmaskSizeBits))) {
                return false;
            }
        }
        for (const auto& desc : info.samplers) {
            // A null S# leaves the default (zero) specialization, which zero bits give as well.
            if (!sink(word(desc.GetSharp(info), 0) & SamplerBits)) {
                return false;
            }
        }
        return true;
    }

    void ForEachSharp(auto& spec_list, auto& desc_list, auto&& func) {
        for (const auto& desc : desc_list) {
            auto& spec = spec_list.emplace_back();
            const auto sharp = desc.GetSharp(*info);
            if (!sharp) {
                continue;
            }
            func(spec, desc, sharp);
        }
    }

    void ForEachSharp(u32& binding, auto& spec_list, auto& desc_list, auto&& func) {
        for (const auto& desc : desc_list) {
            auto& spec = spec_list.emplace_back();
            const auto sharp = desc.GetSharp(*info);
            if (!sharp) {
                binding++;
                continue;
            }
            bitset[binding++] = true;
            func(spec, desc, sharp);
        }
    }

    [[nodiscard]] bool Valid() const {
        return info != nullptr;
    }

    bool operator==(const StageSpecialization& other) const {
        if (!Valid()) {
            return false;
        }

        if (vs_attribs != other.vs_attribs) {
            return false;
        }

        if (runtime_info != other.runtime_info) {
            return false;
        }

        if (fetch_shader_data != other.fetch_shader_data) {
            return false;
        }

        if (fmasks != other.fmasks) {
            return false;
        }

        // For VS which only generates geometry and doesn't have any inputs, its start
        // bindings still may change as they depend on previously processed FS. The check below
        // handles this case and prevents generation of redundant permutations. This is also safe
        // for other types of shaders with no bindings.
        if (buffers.empty() && images.empty() && samplers.empty()) {
            return true;
        }

        if (start != other.start) {
            return false;
        }

        u32 binding{};
        for (u32 i = 0; i < buffers.size(); i++) {
            if (other.bitset[binding++] && buffers[i] != other.buffers[i]) {
                return false;
            }
        }
        for (u32 i = 0; i < images.size(); i++) {
            if (other.bitset[binding++] && images[i] != other.images[i]) {
                return false;
            }
        }

        for (u32 i = 0; i < samplers.size(); i++) {
            if (samplers[i] != other.samplers[i]) {
                return false;
            }
        }
        return true;
    }

    void Serialize(Serialization::Archive& ar) const;
    bool Deserialize(Serialization::Archive& ar);
};

} // namespace Shader

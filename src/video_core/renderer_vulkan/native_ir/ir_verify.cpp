// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <optional>
#include <vector>
#include <fmt/format.h>

#include "video_core/amdgpu/regs.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/native_ir/ir_verify.h"

namespace Vulkan::NativeIr {

namespace {

namespace LtoV = LiverpoolToVK;

constexpr u32 OpSetContextReg = 0x69;
constexpr u32 OpSetUconfigReg = 0x79;
constexpr u32 OpSetShReg = 0x76;
constexpr u32 OpDrawIndex2 = 0x27;
constexpr u32 OpDrawIndexAuto = 0x2d;
constexpr u32 OpNumInstances = 0x2f;
constexpr u32 OpIndexType = 0x2a;

struct EmittedState {
    AmdGpu::Regs regs{};
    std::vector<bool> written = std::vector<bool>(AmdGpu::Regs::NumRegs);
    std::vector<u32> written_list;
    std::optional<u32> draw_count;
    std::optional<u32> num_instances;
    std::optional<u32> index_type;

    void Reset() {
        for (const u32 index : written_list) {
            written[index] = false;
        }
        written_list.clear();
        draw_count.reset();
        num_instances.reset();
        index_type.reset();
    }

    void Write(u32 index, u32 value) {
        if (index >= AmdGpu::Regs::NumRegs) {
            return;
        }
        regs.reg_array[index] = value;
        if (!written[index]) {
            written[index] = true;
            written_list.push_back(index);
        }
    }

    bool Has(const void* field) const {
        const auto index =
            static_cast<size_t>(reinterpret_cast<const u32*>(field) - regs.reg_array.data());
        return index < written.size() && written[index];
    }

    void Parse(std::span<const u32> pm4) {
        size_t i = 0;
        while (i < pm4.size()) {
            const u32 header = pm4[i];
            if ((header >> 30) != 3) {
                ++i;
                continue;
            }
            const u32 count = ((header >> 16) & 0x3fff) + 1;
            const u32 opcode = (header >> 8) & 0xff;
            const auto body = pm4.subspan(i + 1, std::min<size_t>(count, pm4.size() - i - 1));
            i += 1 + count;
            if (body.empty()) {
                continue;
            }
            u32 base = 0;
            switch (opcode) {
            case OpSetContextReg:
                base = AmdGpu::Regs::ContextRegWordOffset;
                break;
            case OpSetUconfigReg:
                base = AmdGpu::Regs::UconfigRegWordOffset;
                break;
            case OpSetShReg:
                base = AmdGpu::Regs::ShRegWordOffset;
                break;
            case OpDrawIndex2:
                if (body.size() >= 4) {
                    draw_count = body[3];
                }
                continue;
            case OpDrawIndexAuto:
                draw_count = body[0];
                continue;
            case OpNumInstances:
                num_instances = body[0];
                continue;
            case OpIndexType:
                index_type = body[0] & 3;
                continue;
            default:
                continue;
            }
            const u32 first = base + (body[0] & 0xffff);
            for (size_t k = 1; k < body.size(); ++k) {
                Write(first + static_cast<u32>(k - 1), body[k]);
            }
        }
    }
};

class Diff {
public:
    bool checked{};

    void Int(const char* name, s64 rec, s64 hw) {
        checked = true;
        if (rec != hw) {
            text += fmt::format("{} rec={} hw={}; ", name, rec, hw);
        }
    }

    void Float(const char* name, float rec, float hw) {
        checked = true;
        if (std::fabs(rec - hw) > 1e-3f * std::max(1.0f, std::fabs(rec))) {
            text += fmt::format("{} rec={} hw={}; ", name, rec, hw);
        }
    }

    template <typename T>
    void Enum(const char* name, T rec, T hw) {
        checked = true;
        if (rec != hw) {
            text += fmt::format("{} rec={} hw={}; ", name, vk::to_string(rec), vk::to_string(hw));
        }
    }

    VerifyOutcome Outcome() {
        return {checked, checked && text.empty(), std::move(text)};
    }

private:
    std::string text;
};

class Record {
public:
    explicit Record(std::span<const u8> bytes_) : bytes{bytes_} {}

    template <typename T>
    T At(size_t offset) const {
        T value{};
        if (offset + sizeof(T) <= bytes.size()) {
            std::memcpy(&value, bytes.data() + offset, sizeof(T));
        }
        return value;
    }

    size_t Size() const {
        return bytes.size();
    }

private:
    std::span<const u8> bytes;
};

vk::BlendFactor RecordBlendFactor(u32 factor, bool alpha) {
    static constexpr std::array<vk::BlendFactor, 17> Factors{
        vk::BlendFactor::eZero,
        vk::BlendFactor::eOne,
        vk::BlendFactor::eSrcColor,
        vk::BlendFactor::eOneMinusSrcColor,
        vk::BlendFactor::eSrcAlpha,
        vk::BlendFactor::eOneMinusSrcAlpha,
        vk::BlendFactor::eDstColor,
        vk::BlendFactor::eOneMinusDstColor,
        vk::BlendFactor::eDstAlpha,
        vk::BlendFactor::eOneMinusDstAlpha,
        vk::BlendFactor::eSrcAlphaSaturate,
        vk::BlendFactor::eConstantColor,
        vk::BlendFactor::eOneMinusConstantColor,
        vk::BlendFactor::eSrc1Color,
        vk::BlendFactor::eOneMinusSrc1Color,
        vk::BlendFactor::eSrc1Alpha,
        vk::BlendFactor::eOneMinusSrc1Alpha,
    };
    if (factor >= Factors.size()) {
        return vk::BlendFactor::eOne;
    }
    if (alpha && factor == 11) {
        return vk::BlendFactor::eConstantAlpha;
    }
    if (alpha && factor == 12) {
        return vk::BlendFactor::eOneMinusConstantAlpha;
    }
    return Factors[factor];
}

vk::BlendFactor HardwareBlendFactor(AmdGpu::BlendControl::BlendFactor factor, bool alpha) {
    const vk::BlendFactor result = LtoV::BlendFactor(factor);
    if (alpha && result == vk::BlendFactor::eConstantColor) {
        return vk::BlendFactor::eConstantAlpha;
    }
    if (alpha && result == vk::BlendFactor::eOneMinusConstantColor) {
        return vk::BlendFactor::eOneMinusConstantAlpha;
    }
    return result;
}

void VerifyStencilRef(const Record& rec, const EmittedState& hw, Diff& diff) {
    if (hw.Has(&hw.regs.stencil_ref_front)) {
        diff.Int("ref_front", rec.At<u8>(3), hw.regs.stencil_ref_front.stencil_test_val);
    }
    if (hw.Has(&hw.regs.stencil_ref_back)) {
        diff.Int("ref_back", rec.At<u8>(3), hw.regs.stencil_ref_back.stencil_test_val);
    }
}

void VerifyViewport(const Record& rec, const EmittedState& hw, Diff& diff) {
    const auto& vp = hw.regs.viewports[0];
    if (!hw.Has(&vp.xscale) || !hw.Has(&vp.zoffset)) {
        return;
    }
    const float x = rec.At<float>(3);
    const float y = rec.At<float>(7);
    const float w = rec.At<float>(0xb);
    const float h = rec.At<float>(0xf);
    diff.Float("x", x, vp.xoffset - vp.xscale);
    diff.Float("y", y + h, vp.yoffset + vp.yscale - 2.0f * vp.yscale);
    diff.Float("width", w, 2.0f * vp.xscale);
    diff.Float("height", -h, 2.0f * vp.yscale);
    diff.Float("min_depth", rec.At<float>(0x13), vp.zoffset);
    diff.Float("max_depth", rec.At<float>(0x17), vp.zoffset + vp.zscale);
    if (hw.Has(&hw.regs.viewport_depths[0])) {
        diff.Float("zmin", rec.At<float>(0x13), hw.regs.viewport_depths[0].zmin);
        diff.Float("zmax", rec.At<float>(0x17), hw.regs.viewport_depths[0].zmax);
    }
}

void VerifyScissor(const Record& rec, const EmittedState& hw, Diff& diff) {
    const auto& sc = hw.regs.window_scissor;
    if (!hw.Has(&sc)) {
        return;
    }
    const auto clamp = [](s32 v) { return std::clamp(v, 0, 0x4000); };
    diff.Int("left", clamp(rec.At<s32>(3)), sc.top_left_x);
    diff.Int("top", clamp(rec.At<s32>(7)), sc.top_left_y);
    diff.Int("right", clamp(rec.At<s32>(0xb)), sc.bottom_right_x);
    diff.Int("bottom", clamp(rec.At<s32>(0xf)), sc.bottom_right_y);
}

void VerifyRasterizer(const Record& rec, const EmittedState& hw, Diff& diff) {
    const auto& pc = hw.regs.polygon_control;
    if (!hw.Has(&pc)) {
        return;
    }
    const float slope = rec.At<float>(3);
    const s16 bias = rec.At<s16>(7);
    const u8 flags = rec.At<u8>(0xa);
    const u32 cull_bits = (flags >> 1) & 3;
    const vk::CullModeFlags cull = cull_bits == 0   ? vk::CullModeFlagBits::eNone
                                   : cull_bits == 1 ? vk::CullModeFlagBits::eFront
                                                    : vk::CullModeFlagBits::eBack;
    diff.Enum("polygon_mode", (flags & 1) ? vk::PolygonMode::eLine : vk::PolygonMode::eFill,
              LtoV::PolygonMode(pc.PolyMode()));
    diff.Enum("cull_mode", cull, LtoV::CullMode(pc.CullingMode()));
    diff.Enum("front_face",
              (flags & 8) ? vk::FrontFace::eCounterClockwise : vk::FrontFace::eClockwise,
              LtoV::FrontFace(pc.front_face));
    if (hw.Has(&hw.regs.clipper_control)) {
        diff.Int("depth_clamp", (flags & 0x10) == 0, !hw.regs.clipper_control.ZclipEnable());
    }
    diff.Int("depth_bias_enable", bias != 0 || slope != 0.0f, pc.NeedsBias());
    if (hw.Has(&hw.regs.poly_offset.front_offset)) {
        diff.Float("depth_bias", static_cast<float>(bias), hw.regs.poly_offset.front_offset);
        diff.Float("depth_bias_slope", slope * 16.0f, hw.regs.poly_offset.front_scale);
    }
}

struct RecordStencilFace {
    vk::StencilOp fail;
    vk::StencilOp depth_fail;
    vk::StencilOp pass;
    vk::CompareOp compare;
};

RecordStencilFace DecodeFace(u16 face) {
    return {static_cast<vk::StencilOp>(face & 7), static_cast<vk::StencilOp>((face >> 3) & 7),
            static_cast<vk::StencilOp>((face >> 8) & 7),
            static_cast<vk::CompareOp>((face >> 11) & 7)};
}

void VerifyDepthStencil(const Record& rec, const EmittedState& hw, Diff& diff) {
    const auto& dc = hw.regs.depth_control;
    if (!hw.Has(&dc)) {
        return;
    }
    const u8 flags = rec.At<u8>(3);
    const bool depth_test = flags & 1;
    const bool stencil_test = flags & 4;
    diff.Int("depth_test", depth_test, dc.depth_enable);
    diff.Int("depth_write", (flags & 2) != 0, dc.depth_write_enable);
    if (depth_test) {
        diff.Enum("depth_compare", static_cast<vk::CompareOp>((flags >> 3) & 7),
                  LtoV::CompareOp(dc.depth_func));
    }
    diff.Int("stencil_test", stencil_test, dc.stencil_enable);
    if (!stencil_test || !dc.stencil_enable) {
        return;
    }
    const auto front = DecodeFace(rec.At<u16>(6));
    const auto back = DecodeFace(rec.At<u16>(8));
    diff.Enum("front_compare", front.compare, LtoV::CompareOp(dc.stencil_ref_func));
    diff.Enum("back_compare", back.compare,
              LtoV::CompareOp(dc.backface_enable ? dc.stencil_bf_func : dc.stencil_ref_func));
    if (hw.Has(&hw.regs.stencil_control)) {
        const auto& sc = hw.regs.stencil_control;
        diff.Enum("front_fail", front.fail, LtoV::StencilOp(sc.stencil_fail_front));
        diff.Enum("front_depth_fail", front.depth_fail, LtoV::StencilOp(sc.stencil_zfail_front));
        diff.Enum("front_pass", front.pass, LtoV::StencilOp(sc.stencil_zpass_front));
        if (dc.backface_enable) {
            diff.Enum("back_fail", back.fail, LtoV::StencilOp(sc.stencil_fail_back));
            diff.Enum("back_depth_fail", back.depth_fail, LtoV::StencilOp(sc.stencil_zfail_back));
            diff.Enum("back_pass", back.pass, LtoV::StencilOp(sc.stencil_zpass_back));
        }
    }
    if (hw.Has(&hw.regs.stencil_ref_front)) {
        diff.Int("read_mask", rec.At<u8>(4), hw.regs.stencil_ref_front.stencil_mask);
        diff.Int("write_mask", rec.At<u8>(5), hw.regs.stencil_ref_front.stencil_write_mask);
    }
}

void VerifyBlend(const Record& rec, const EmittedState& hw, Diff& diff) {
    if (rec.Size() < 9) {
        return;
    }
    const bool independent = rec.At<u8>(3) & 0x40;
    const u32 count = static_cast<u32>((rec.Size() - 4) / 5);
    for (u32 i = 0; i < AmdGpu::NUM_COLOR_BUFFERS; ++i) {
        const u32 entry_index = independent ? i : 0;
        if (entry_index >= count) {
            break;
        }
        const u32 entry = rec.At<u32>(4 + 5 * entry_index);
        const u8 mask = rec.At<u8>(8 + 5 * entry_index);
        const auto& bc = hw.regs.blend_control[i];
        const std::string prefix = fmt::format("rt{}_", i);
        if (hw.Has(&bc)) {
            const bool enable = entry & 1;
            diff.Int((prefix + "enable").c_str(), enable, bc.enable);
            if (enable && bc.enable) {
                diff.Enum((prefix + "src_color").c_str(),
                          RecordBlendFactor((entry >> 1) & 0x1f, false),
                          HardwareBlendFactor(bc.color_src_factor, false));
                diff.Enum((prefix + "dst_color").c_str(),
                          RecordBlendFactor((entry >> 8) & 0x1f, false),
                          HardwareBlendFactor(bc.color_dst_factor, false));
                diff.Enum((prefix + "color_op").c_str(),
                          static_cast<vk::BlendOp>((entry >> 13) & 7),
                          LtoV::BlendOp(bc.color_func));
                if (bc.separate_alpha_blend) {
                    diff.Enum((prefix + "src_alpha").c_str(),
                              RecordBlendFactor((entry >> 16) & 0x1f, true),
                              HardwareBlendFactor(bc.alpha_src_factor, true));
                    diff.Enum((prefix + "dst_alpha").c_str(),
                              RecordBlendFactor((entry >> 24) & 0x1f, true),
                              HardwareBlendFactor(bc.alpha_dst_factor, true));
                    diff.Enum((prefix + "alpha_op").c_str(),
                              static_cast<vk::BlendOp>((entry >> 29) & 7),
                              LtoV::BlendOp(bc.alpha_func));
                }
            }
        }
        if (hw.Has(&hw.regs.color_target_mask)) {
            const u32 hw_mask = (hw.regs.color_target_mask.raw >> (4 * i)) & 0xf;
            if (hw_mask != 0) {
                diff.Int((prefix + "write_mask").c_str(), mask & 0xf, hw_mask);
            }
        }
    }
}

void VerifyDraw(const Record& rec, const EmittedState& hw, Diff& diff) {
    if (hw.Has(&hw.regs.primitive_type)) {
        diff.Int("primitive", rec.At<u8>(3), static_cast<s64>(hw.regs.primitive_type));
    }
    if (hw.draw_count) {
        diff.Int("count", rec.At<u32>(4), *hw.draw_count);
    }
    if (hw.num_instances) {
        diff.Int("instances", rec.At<u32>(8), *hw.num_instances);
    }
}

void VerifyIndexType(bool index32, const EmittedState& hw, Diff& diff) {
    if (hw.index_type) {
        diff.Int("index32", index32, *hw.index_type == 1);
    }
}

} // Anonymous namespace

VerifyOutcome VerifyRecord(std::span<const u8> record, std::span<const u32> pm4) {
    if (record.size() < 3) {
        return {};
    }
    thread_local auto state = std::make_unique<EmittedState>();
    state->Reset();
    state->Parse(pm4);
    const Record rec{record};
    Diff diff;
    switch (record[0]) {
    case 4:
    case 6:
        VerifyDraw(rec, *state, diff);
        break;
    case 22:
        VerifyStencilRef(rec, *state, diff);
        break;
    case 23:
        VerifyViewport(rec, *state, diff);
        break;
    case 24:
        VerifyScissor(rec, *state, diff);
        break;
    case 25:
        VerifyRasterizer(rec, *state, diff);
        break;
    case 26:
        VerifyDepthStencil(rec, *state, diff);
        break;
    case 27:
        VerifyBlend(rec, *state, diff);
        break;
    case 32:
        VerifyIndexType(rec.At<u8>(3) & 1, *state, diff);
        break;
    case 33:
        VerifyIndexType(rec.At<u32>(0x17) != 2, *state, diff);
        break;
    default:
        break;
    }
    return diff.Outcome();
}

} // namespace Vulkan::NativeIr

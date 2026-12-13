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
#include "video_core/renderer_vulkan/native_ir/ir_format.h"
#include "video_core/renderer_vulkan/native_ir/ir_tables.h"
#include "video_core/renderer_vulkan/native_ir/ir_verify.h"
#include "video_core/renderer_vulkan/native_ir/native_regs.h"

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
constexpr u32 MaxShadowRanges = 0x108 / 8;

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
    u32 coverage{};

    void Cover(Coverage bit) {
        coverage |= static_cast<u32>(bit);
    }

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

    bool Failed() const {
        return !text.empty();
    }

    void Note(std::string_view note) {
        text += note;
    }

    VerifyOutcome Outcome() {
        return {checked, checked && text.empty(), coverage, std::move(text)};
    }

private:
    std::string text;
};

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

void VerifyStencilRef(const u8* r, const EmittedState& hw, Diff& diff) {
    if (hw.Has(&hw.regs.stencil_ref_front)) {
        diff.Int("ref_front", r[3], hw.regs.stencil_ref_front.stencil_test_val);
    }
    if (hw.Has(&hw.regs.stencil_ref_back)) {
        diff.Int("ref_back", r[3], hw.regs.stencil_ref_back.stencil_test_val);
    }
}

void VerifyViewport(const u8* r, const EmittedState& hw, Diff& diff) {
    const auto& vp = hw.regs.viewports[0];
    if (!hw.Has(&vp.xscale) || !hw.Has(&vp.zoffset)) {
        return;
    }
    const ViewportRec v = DecodeViewport(r);
    diff.Float("x", v.x, vp.xoffset - vp.xscale);
    diff.Float("y", v.y + v.h, vp.yoffset - vp.yscale);
    diff.Float("width", v.w, 2.0f * vp.xscale);
    diff.Float("height", -v.h, 2.0f * vp.yscale);
    diff.Float("min_depth", v.min_z, vp.zoffset);
    diff.Float("max_depth", v.max_z, vp.zoffset + vp.zscale);
    if (hw.Has(&hw.regs.viewport_depths[0])) {
        diff.Float("zmin", v.min_z, hw.regs.viewport_depths[0].zmin);
        diff.Float("zmax", v.max_z, hw.regs.viewport_depths[0].zmax);
    }
}

void VerifyScissor(const u8* r, const EmittedState& hw, Diff& diff) {
    const auto& sc = hw.regs.window_scissor;
    if (!hw.Has(&sc)) {
        return;
    }
    const ScissorRec s = DecodeScissor(r);
    const auto clamp = [](s32 v) { return std::clamp(v, 0, 0x4000); };
    diff.Int("left", clamp(s.left), sc.top_left_x);
    diff.Int("top", clamp(s.top), sc.top_left_y);
    diff.Int("right", clamp(s.right), sc.bottom_right_x);
    diff.Int("bottom", clamp(s.bottom), sc.bottom_right_y);
}

void VerifyRasterizer(const u8* r, const EmittedState& hw, Diff& diff) {
    const auto& pc = hw.regs.polygon_control;
    if (!hw.Has(&pc)) {
        return;
    }
    const RasterizerRec rs = DecodeRasterizer(r);
    diff.Enum("polygon_mode", (rs.flags & 1) ? vk::PolygonMode::eLine : vk::PolygonMode::eFill,
              LtoV::PolygonMode(pc.PolyMode()));
    diff.Enum("cull_mode", MapCull(rs.flags), LtoV::CullMode(pc.CullingMode()));
    diff.Enum("front_face",
              (rs.flags & 8) ? vk::FrontFace::eCounterClockwise : vk::FrontFace::eClockwise,
              LtoV::FrontFace(pc.front_face));
    if (hw.Has(&hw.regs.clipper_control)) {
        diff.Int("depth_clamp", (rs.flags & 0x10) == 0, !hw.regs.clipper_control.ZclipEnable());
    }
    diff.Int("depth_bias_enable", rs.depth_bias != 0 || rs.slope_scale != 0.0f, pc.NeedsBias());
    if (hw.Has(&hw.regs.poly_offset.front_offset)) {
        diff.Cover(Coverage::DepthBias);
        diff.Float("depth_bias", static_cast<float>(rs.depth_bias),
                   hw.regs.poly_offset.front_offset);
        diff.Float("depth_bias_slope", rs.slope_scale * 16.0f, hw.regs.poly_offset.front_scale);
    }
}

void VerifyDepthStencil(const u8* r, const EmittedState& hw, Diff& diff) {
    const auto& dc = hw.regs.depth_control;
    if (!hw.Has(&dc)) {
        return;
    }
    const DepthStencilRec ds = DecodeDepthStencil(r);
    const bool depth_test = ds.flags & 1;
    const bool stencil_test = ds.flags & 4;
    diff.Int("depth_test", depth_test, dc.depth_enable);
    diff.Int("depth_write", (ds.flags & 2) != 0, dc.depth_write_enable);
    if (depth_test) {
        diff.Enum("depth_compare", MapCompare(ds.flags >> 3), LtoV::CompareOp(dc.depth_func));
    }
    diff.Int("stencil_test", stencil_test, dc.stencil_enable);
    if (!stencil_test || !dc.stencil_enable) {
        return;
    }
    diff.Cover(Coverage::Stencil);
    diff.Enum("front_compare", MapCompare(ds.front >> 11), LtoV::CompareOp(dc.stencil_ref_func));
    diff.Enum("back_compare", MapCompare(ds.back >> 11),
              LtoV::CompareOp(dc.backface_enable ? dc.stencil_bf_func : dc.stencil_ref_func));
    if (hw.Has(&hw.regs.stencil_control)) {
        const auto& sc = hw.regs.stencil_control;
        diff.Enum("front_fail", MapStencilOp(ds.front), LtoV::StencilOp(sc.stencil_fail_front));
        diff.Enum("front_depth_fail", MapStencilOp(ds.front >> 3),
                  LtoV::StencilOp(sc.stencil_zfail_front));
        diff.Enum("front_pass", MapStencilOp(ds.front >> 8),
                  LtoV::StencilOp(sc.stencil_zpass_front));
        if (dc.backface_enable) {
            diff.Cover(Coverage::BackFaceStencil);
            diff.Enum("back_fail", MapStencilOp(ds.back), LtoV::StencilOp(sc.stencil_fail_back));
            diff.Enum("back_depth_fail", MapStencilOp(ds.back >> 3),
                      LtoV::StencilOp(sc.stencil_zfail_back));
            diff.Enum("back_pass", MapStencilOp(ds.back >> 8),
                      LtoV::StencilOp(sc.stencil_zpass_back));
        }
    }
    if (hw.Has(&hw.regs.stencil_ref_front)) {
        diff.Int("read_mask", ds.read_mask, hw.regs.stencil_ref_front.stencil_mask);
        diff.Int("write_mask", ds.write_mask, hw.regs.stencil_ref_front.stencil_write_mask);
    }
}

void VerifyBlend(const u8* r, u16 size, const EmittedState& hw, Diff& diff) {
    const u32 count = BlendEntryCount(size);
    if (count == 0) {
        return;
    }
    const bool independent = r[3] & BlendIndependentFlag;
    if (independent) {
        diff.Cover(Coverage::IndependentBlend);
    }
    for (u32 i = 0; i < AmdGpu::NUM_COLOR_BUFFERS; ++i) {
        const u32 entry_index = independent ? i : 0;
        if (entry_index >= count) {
            break;
        }
        const BlendEntryRec entry = DecodeBlendEntry(r, entry_index);
        const u32 bits = entry.bits;
        const auto& bc = hw.regs.blend_control[i];
        const std::string prefix = fmt::format("rt{}_", i);
        if (hw.Has(&bc)) {
            const bool enable = bits & 1;
            diff.Int((prefix + "enable").c_str(), enable, bc.enable);
            if (enable && bc.enable) {
                diff.Enum((prefix + "src_color").c_str(), MapBlendFactor((bits >> 1) & 0x1f, false),
                          HardwareBlendFactor(bc.color_src_factor, false));
                diff.Enum((prefix + "dst_color").c_str(), MapBlendFactor((bits >> 8) & 0x1f, false),
                          HardwareBlendFactor(bc.color_dst_factor, false));
                diff.Enum((prefix + "color_op").c_str(), MapBlendOp((bits >> 13) & 7),
                          LtoV::BlendOp(bc.color_func));
                if (bc.separate_alpha_blend) {
                    diff.Cover(Coverage::SeparateAlpha);
                    diff.Enum((prefix + "src_alpha").c_str(),
                              MapBlendFactor((bits >> 16) & 0x1f, true),
                              HardwareBlendFactor(bc.alpha_src_factor, true));
                    diff.Enum((prefix + "dst_alpha").c_str(),
                              MapBlendFactor((bits >> 24) & 0x1f, true),
                              HardwareBlendFactor(bc.alpha_dst_factor, true));
                    diff.Enum((prefix + "alpha_op").c_str(), MapBlendOp((bits >> 29) & 7),
                              LtoV::BlendOp(bc.alpha_func));
                }
            }
        }
        if (hw.Has(&hw.regs.color_target_mask)) {
            const u32 hw_mask = hw.regs.color_target_mask.GetMask(i);
            if (hw_mask != 0) {
                diff.Int((prefix + "write_mask").c_str(), entry.write_mask & 0xf, hw_mask);
            }
        }
    }
}

void VerifyDraw(const DrawRec& draw, const EmittedState& hw, Diff& diff) {
    if (hw.Has(&hw.regs.primitive_type)) {
        vk::PrimitiveTopology topology{};
        diff.Int("primitive_mapped", MapPrimitive(draw.prim, topology), true);
        diff.Enum("topology", topology,
                  LtoV::PrimitiveType(static_cast<AmdGpu::PrimitiveType>(hw.regs.primitive_type)));
    }
    if (hw.draw_count) {
        diff.Int("count", draw.count, *hw.draw_count);
    }
    if (hw.num_instances) {
        diff.Int("instances", draw.instance_count, *hw.num_instances);
    }
}

void VerifyPipeline(const u8* r, const EmittedState& hw, Diff& diff) {
    const u64 pipeline = DecodePipeline(r);
    if (pipeline == 0 || RdGuest<u8>(pipeline, Rc2Pipeline::OffType) == 3) {
        return;
    }
    const auto check = [&](const char* name, u32 index, u32 value) {
        if (hw.written[index]) {
            diff.Int(name, value, hw.regs.reg_array[index]);
        }
    };
    const Rc2VsRegs vs = DecodePipelineVs(pipeline);
    check("vs_pgm_lo", 0x2c48, vs.pgm_lo);
    check("vs_pgm_hi", 0x2c49, vs.pgm_hi);
    check("vs_rsrc1", 0x2c4a, vs.rsrc1);
    check("vs_rsrc2", 0x2c4b, vs.rsrc2);
    check("vs_out_config", 0xa1b1, vs.vs_out_config);
    check("pos_format", 0xa1c3, vs.pos_format);
    check("vs_out_cntl", 0xa207, vs.vs_out_cntl);
    const Rc2PsRegs ps = DecodePipelinePs(pipeline);
    check("ps_pgm_lo", 0x2c08, ps.pgm_lo);
    check("ps_pgm_hi", 0x2c09, ps.pgm_hi);
    check("ps_rsrc1", 0x2c0a, ps.rsrc1);
    check("ps_rsrc2", 0x2c0b, ps.rsrc2);
    check("z_format", 0xa1c4, ps.z_format);
    check("col_format", 0xa1c5, ps.col_format);
    check("input_ena", 0xa1b3, ps.input_ena);
    check("input_addr", 0xa1b4, ps.input_addr);
    check("in_control", 0xa1b6, ps.in_control);
    check("baryc_cntl", 0xa1b8, ps.baryc_cntl);
    check("db_shader_control", 0xa203, ps.db_shader_control);
    check("cb_shader_mask", 0xa08f, ps.cb_shader_mask);

    thread_local NativeRegs native;
    native.SetPipeline(pipeline);
    constexpr std::array<std::pair<u32, u32>, 2> NativeRanges{{
        {0xa191, 32},
        {0xa2d5, 1},
    }};
    for (const auto& [first, count] : NativeRanges) {
        for (u32 reg = first; reg < first + count; ++reg) {
            const std::string name = fmt::format("native{:#x}", reg);
            check(name.c_str(), reg, native.Get().reg_array[reg]);
        }
    }
}

void VerifyBlock(const char* kind, u32 index, u64 block, u32 dword, u32 reg, const EmittedState& hw,
                 Diff& diff) {
    if (!hw.written[reg]) {
        return;
    }
    const std::string name = fmt::format("{}{}+{:#x}/{:#x}", kind, index, dword * 4, reg);
    diff.Int(name.c_str(), RdGuest<u32>(block, dword * 4), hw.regs.reg_array[reg]);
}

std::string DescribeDbWrites(std::span<const u32> pm4) {
    std::string out;
    for (size_t i = 0; i < pm4.size();) {
        const u32 header = pm4[i];
        const u32 count = ((header >> 16) & 0x3fff) + 1;
        const u32 opcode = (header >> 8) & 0xff;
        if ((header >> 30) == 3 && opcode == 0x69 && i + 1 < pm4.size()) {
            const u32 reg = (pm4[i + 1] & 0xffff) + 0xa000;
            for (u32 k = 0; k + 1 < count && i + 2 + k < pm4.size(); ++k) {
                const u32 r = reg + k;
                if (r == 0xa010 || r == 0xa005 || r == 0xa000 || r == 0xa001) {
                    out += fmt::format("{:#x}={:#x} ", r, pm4[i + 2 + k]);
                }
            }
        } else if ((header >> 30) == 3 && opcode != 0x69 && opcode != 0x76 && opcode != 0x79 &&
                   opcode != 0x10) {
            out += fmt::format("pkt{:#x} ", opcode);
        }
        i += (header >> 30) == 3 ? count + 1 : 1;
    }
    return out;
}

void VerifyBeginRenderPass(const u8* r, std::span<const u32> pm4, const EmittedState& hw,
                           Diff& diff) {
    const BeginRenderPassRec b = DecodeBeginRenderPass(r);
    for (u32 i = 0; i < std::min<u32>(b.color_count, 8); ++i) {
        if (!b.color[i]) {
            continue;
        }
        for (u32 k = 0; k < 15; ++k) {
            VerifyBlock("cb", i, b.color[i], k, 0xa318 + 15 * i + k, hw, diff);
        }
    }
    if (b.depth) {
        constexpr u32 TileSurfaceEnable = 1u << 29;
        const bool htile_dropped = hw.written[0xa010] &&
                                   !(hw.regs.reg_array[0xa010] & TileSurfaceEnable) &&
                                   (RdGuest<u32>(b.depth, 0) & TileSurfaceEnable);
        if (htile_dropped) {
            diff.Int("db0 z_info without htile", RdGuest<u32>(b.depth, 0) & ~TileSurfaceEnable,
                     hw.regs.reg_array[0xa010]);
        } else {
            VerifyBlock("db", 0, b.depth, 0, 0xa010, hw, diff);
        }
        for (u32 k = 1; k < 8; ++k) {
            VerifyBlock("db", 0, b.depth, k, 0xa010 + k, hw, diff);
        }
        VerifyBlock("db", 0, b.depth, 8, 0xa002, hw, diff);
        if (!htile_dropped) {
            VerifyBlock("db", 0, b.depth, 9, 0xa005, hw, diff);
        }
        VerifyBlock("db", 0, b.depth, 10, 0xa001, hw, diff);
        VerifyBlock("db", 0, b.depth, 11, 0xa003, hw, diff);
    }
    if (diff.Failed()) {
        diff.Note(
            fmt::format("ds_clear={:#x} rt0={:#x} db_block=", b.ds_clear_flags, b.rt_flags[0]));
        for (u32 k = 0; b.depth && k < 13; ++k) {
            diff.Note(fmt::format("{:08x} ", RdGuest<u32>(b.depth, k * 4)));
        }
        diff.Note(fmt::format("writes: {}", DescribeDbWrites(pm4)));
    }
}

void VerifyVertexTable(const u8* r, u64 pipeline, const EmittedState& hw, Diff& diff) {
    if (!pipeline) {
        return;
    }
    const bool tessellated = RdGuest<u8>(pipeline, Rc2Pipeline::OffTessellation) != 0xff;
    const u32 sgpr = RdGuest<u8>(pipeline, Rc2Pipeline::OffVertexTableSgpr);
    const u32 reg = (tessellated ? 0x2d4c : 0x2c4c) + sgpr;
    if (!hw.written[reg] || !hw.written[reg + 1]) {
        return;
    }
    const u64 table = hw.regs.reg_array[reg] | (u64{hw.regs.reg_array[reg + 1]} << 32);
    std::array<VertexSharp, MaxVertexAttributes> sharps{};
    const u32 count = BuildVertexTable(r, pipeline, sharps);
    for (u32 i = 0; i < count; ++i) {
        for (u32 k = 0; k < 4; ++k) {
            const std::string name = fmt::format("v#{}.{}", i, k);
            diff.Int(name.c_str(), sharps[i][k], RdGuest<u32>(table, 16 * i + 4 * k));
        }
    }
}

void VerifyResourceMeta(std::span<const u32> pm4, u64 pipeline, const u64* shadow, Diff& diff) {
    ResourceMetaProgram p{};
    if (!pipeline || !DecodeResourceMeta(pipeline, p) || p.desc_copies || p.fixed_descs ||
        p.total_dwords > 0x400 || p.template_dwords == 0) {
        return;
    }
    std::vector<bool> patched(p.template_dwords);
    for (u32 i = 0; i < p.range_patches; ++i) {
        const u32 a = RdGuest<u8>(p.RangePatches(), i);
        patched[a] = patched[a + 1] = true;
    }
    for (u32 i = 0; i < p.table_patches; ++i) {
        const u32 b = RdGuest<u8>(p.TablePatches(), i);
        patched[b] = patched[b + 1] = true;
    }
    size_t at = pm4.size();
    for (size_t i = 0; i + p.total_dwords <= pm4.size() && at == pm4.size(); ++i) {
        bool same = true;
        for (u32 k = 0; k < p.template_dwords && same; ++k) {
            same = patched[k] || pm4[i + k] == RdGuest<u32>(p.Template(), 4 * k);
        }
        if (same) {
            at = i;
        }
    }
    if (at == pm4.size()) {
        diff.Note("resource meta template not found; ");
        return;
    }
    std::vector<u32> block(p.total_dwords);
    const u64 table = reinterpret_cast<u64>(pm4.data() + at + p.template_dwords);
    ApplyResourceMeta(p, shadow, block.data(), table);
    for (u32 k = 0; k < p.template_dwords; ++k) {
        if (patched[k]) {
            const std::string name = fmt::format("ud[{}]", k);
            diff.Int(name.c_str(), block[k], pm4[at + k]);
        }
    }
    for (u32 i = 0; i < p.cb_sharps; ++i) {
        const u32 off = p.template_dwords + RdGuest<u16>(p.CbSharps(), 4 * i);
        for (u32 k = 0; k < 4; ++k) {
            const std::string name = fmt::format("cb{}.{}", i, k);
            diff.Int(name.c_str(), block[off + k], pm4[at + off + k]);
        }
    }
}

void VerifyBindShadow(const u8* r, u16 size, Op op, u64 encoder, const u64* shadow, Diff& diff) {
    if (!shadow) {
        return;
    }
    const BindRangesRec b = DecodeBindRanges(r);
    const u32 count = std::min<u32>(b.count, size > 5 ? (size - 5u) / 8u : 0u);
    for (u32 k = 0; k < count && b.first + k < MaxShadowRanges; ++k) {
        const u64 raw = Rd<u64>(b.values, 8 * k);
        u64 expected = raw;
        std::string extra;
        if (op == Op::GraphicsPermTables && raw) {
            expected = RdGuest<u64>(raw, 0x48);
        } else if (op == Op::GraphicsLocalTables) {
            const u32 heap = static_cast<u32>(raw & 1);
            const u32 page = static_cast<u32>((raw >> 13) & 0xfff);
            const u64 offset = heap == 0 ? (raw >> 36) & 0xfffffe0ull : (raw >> 37) & 0x7fffff0ull;
            const u64 pages = RdGuest<u64>(encoder, 0x958 + 8 * heap);
            const u64 base = pages > 0x10000 ? RdGuest<u64>(pages, 8 * page) : 0;
            expected = base ? base + offset : 0;
            extra =
                fmt::format(" heap={} page={} off={:#x} pages={:#x}", heap, page, offset, pages);
        }
        const std::string name = fmt::format("shadow[{}] op{} raw={:#x}{}", b.first + k,
                                             static_cast<u32>(op), raw, extra);
        diff.Int(name.c_str(), static_cast<s64>(expected), static_cast<s64>(shadow[b.first + k]));
    }
}

void VerifyIndexType(bool index32, const EmittedState& hw, Diff& diff) {
    if (hw.index_type) {
        diff.Int("index32", index32, *hw.index_type == 1);
    }
}

} // Anonymous namespace

VerifyOutcome VerifyRecord(std::span<const u8> record, std::span<const u32> pm4, u64 encoder) {
    const u64 pipeline = encoder ? RdGuest<u64>(encoder, 0xb28) : 0;
    const u64* shadow = encoder ? reinterpret_cast<const u64*>(encoder + 0xa28) : nullptr;
    if (record.size() < 3) {
        return {};
    }
    const u8* r = record.data();
    const u16 size = Rd<u16>(r, 1);
    if (size != record.size() ||
        (r[0] < NumOps && FixedRecordSize[r[0]] != 0 && FixedRecordSize[r[0]] != size)) {
        return {};
    }
    thread_local auto state = std::make_unique<EmittedState>();
    state->Reset();
    state->Parse(pm4);
    Diff diff;
    switch (static_cast<Op>(r[0])) {
    case Op::DrawInstanced:
        VerifyDraw(DecodeDrawInstanced(r), *state, diff);
        VerifyResourceMeta(pm4, pipeline, shadow, diff);
        break;
    case Op::DrawIndexedInstanced:
        VerifyDraw(DecodeDrawIndexedInstanced(r), *state, diff);
        VerifyResourceMeta(pm4, pipeline, shadow, diff);
        break;
    case Op::StencilRef:
        VerifyStencilRef(r, *state, diff);
        break;
    case Op::Viewports:
        VerifyViewport(r, *state, diff);
        break;
    case Op::Scissors:
        VerifyScissor(r, *state, diff);
        break;
    case Op::RasterizerState:
        VerifyRasterizer(r, *state, diff);
        break;
    case Op::DepthStencilState:
        VerifyDepthStencil(r, *state, diff);
        break;
    case Op::BlendState:
        VerifyBlend(r, size, *state, diff);
        break;
    case Op::BeginRenderPass:
        VerifyBeginRenderPass(r, pm4, *state, diff);
        break;
    case Op::Pipeline:
        VerifyPipeline(r, *state, diff);
        break;
    case Op::VertexBufferViews:
    case Op::VertexBufferViewDescs:
        VerifyVertexTable(r, pipeline, *state, diff);
        break;
    case Op::GraphicsLocalConstants:
    case Op::GraphicsLocalTables:
    case Op::GraphicsPermTables:
        VerifyBindShadow(r, size, static_cast<Op>(r[0]), encoder, shadow, diff);
        break;
    case Op::IndexBufferView:
        VerifyIndexType(DecodeIndexBufferView(r).is_32bit, *state, diff);
        break;
    case Op::IndexBufferViewDesc:
        VerifyIndexType(DecodeIndexBufferViewDesc(r).format != 2, *state, diff);
        break;
    default:
        break;
    }
    return diff.Outcome();
}

} // namespace Vulkan::NativeIr

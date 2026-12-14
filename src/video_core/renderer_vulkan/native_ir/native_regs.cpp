// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>

#include "video_core/renderer_vulkan/native_ir/native_regs.h"

namespace Vulkan::NativeIr {

namespace {

constexpr u32 OpSetContextReg = 0x69;
constexpr u32 OpSetShReg = 0x76;
constexpr u32 OpSetUconfigReg = 0x79;

constexpr u32 RegVsPgmLo = 0x2c48;
constexpr u32 RegVsUserData = 0x2c4c;
constexpr u32 RegLsUserData = 0x2d4c;
constexpr u32 RegPsPgmLo = 0x2c08;
constexpr u32 RegPsUserData = 0x2c0c;
constexpr u32 UserDataRegs = 16;
constexpr u32 RegCbShaderMask = 0xa08f;
constexpr u32 RegCbTargetMask = 0xa08e;
constexpr u32 RegPsInputCntl = 0xa191;
constexpr u32 RegVsOutConfig = 0xa1b1;
constexpr u32 RegPsInputEna = 0xa1b3;
constexpr u32 RegPsInputAddr = 0xa1b4;
constexpr u32 RegPsInControl = 0xa1b6;
constexpr u32 RegBarycCntl = 0xa1b8;
constexpr u32 RegPosFormat = 0xa1c3;
constexpr u32 RegZFormat = 0xa1c4;
constexpr u32 RegColFormat = 0xa1c5;
constexpr u32 RegColorControl = 0xa202;
constexpr u32 RegDbShaderControl = 0xa203;
constexpr u32 RegVsOutCntl = 0xa207;
constexpr u32 RegStagesEn = 0xa2d5;
constexpr u32 RegCbColor0 = 0xa318;
constexpr u32 RegDbZInfo = 0xa010;
constexpr u32 RegDbHtileBase = 0xa005;
constexpr u32 ZInfoTileSurfaceEnable = 1u << 29;
constexpr u32 RegPrimitiveType = 0xc242;

constexpr u32 ColorControlNormalCopy = (1u << 4) | (0xccu << 16);

constexpr u32 OffPsInputList = 0x110;
constexpr u32 OffPsInputCount = 0x120;
constexpr u32 OffFetchShaderSgpr = 0xc4;
constexpr u32 OffFetchShader = 0xc8;

} // Anonymous namespace

void WriteRegPackets(std::span<const u32> pm4, AmdGpu::Regs& regs) {
    for (size_t i = 0; i < pm4.size();) {
        const u32 header = pm4[i];
        if ((header >> 30) != 3) {
            ++i;
            continue;
        }
        const u32 count = ((header >> 16) & 0x3fff) + 1;
        const u32 opcode = (header >> 8) & 0xff;
        const size_t body = i + 1;
        const size_t end = std::min(pm4.size(), body + count);
        i = body + count;
        u32 base = 0;
        switch (opcode) {
        case OpSetContextReg:
            base = AmdGpu::Regs::ContextRegWordOffset;
            break;
        case OpSetShReg:
            base = AmdGpu::Regs::ShRegWordOffset;
            break;
        case OpSetUconfigReg:
            base = AmdGpu::Regs::UconfigRegWordOffset;
            break;
        default:
            continue;
        }
        if (body >= end) {
            continue;
        }
        const u32 first = base + (pm4[body] & 0xffff);
        for (size_t k = body + 1; k < end; ++k) {
            const u32 index = first + static_cast<u32>(k - body - 1);
            if (index < AmdGpu::Regs::NumRegs) {
                regs.reg_array[index] = pm4[k];
            }
        }
    }
}

NativeRegs::NativeRegs() : regs{std::make_unique<AmdGpu::Regs>()}, owned(AmdGpu::Regs::NumRegs) {
    for (const u32 base : {RegVsUserData, RegLsUserData, RegPsUserData}) {
        std::fill_n(owned.begin() + base, UserDataRegs, true);
    }
    Write(RegColorControl, ColorControlNormalCopy);
    Write(RegPrimitiveType, static_cast<u32>(AmdGpu::PrimitiveType::TriangleList));
}

void NativeRegs::Write(u32 index, u32 value) {
    regs->reg_array[index] = value;
    owned[index] = true;
}

std::vector<u32> CaptureSeed(const AmdGpu::Regs& live) {
    std::vector<u32> seed;
    seed.reserve(SeedRanges.size() * 0x400);
    for (const auto [first, last] : SeedRanges) {
        seed.insert(seed.end(), live.reg_array.begin() + first, live.reg_array.begin() + last);
    }
    return seed;
}

void NativeRegs::Seed(std::span<const u32> seed) {
    const u32* value = seed.data();
    for (const auto [first, last] : SeedRanges) {
        for (u32 i = first; i < last; ++i, ++value) {
            if (!owned[i]) {
                regs->reg_array[i] = *value;
            }
        }
    }
}

void NativeRegs::SetPipeline(u64 rc2_pipeline) {
    pipeline = rc2_pipeline;
    if (!pipeline) {
        return;
    }
    tessellated = RdGuest<u8>(pipeline, Rc2Pipeline::OffTessellation) != 0xff;
    const Rc2VsRegs vs = DecodePipelineVs(pipeline);
    Write(RegVsPgmLo, vs.pgm_lo);
    Write(RegVsPgmLo + 1, vs.pgm_hi);
    Write(RegVsPgmLo + 2, vs.rsrc1);
    Write(RegVsPgmLo + 3, vs.rsrc2);
    Write(RegVsOutConfig, vs.vs_out_config);
    Write(RegPosFormat, vs.pos_format);
    Write(RegVsOutCntl, vs.vs_out_cntl);
    const Rc2PsRegs ps = DecodePipelinePs(pipeline);
    Write(RegPsPgmLo, ps.pgm_lo);
    Write(RegPsPgmLo + 1, ps.pgm_hi);
    Write(RegPsPgmLo + 2, ps.rsrc1);
    Write(RegPsPgmLo + 3, ps.rsrc2);
    Write(RegZFormat, ps.z_format);
    Write(RegColFormat, ps.col_format);
    Write(RegPsInputEna, ps.input_ena);
    Write(RegPsInputAddr, ps.input_addr);
    Write(RegPsInControl, ps.in_control);
    Write(RegBarycCntl, ps.baryc_cntl);
    Write(RegDbShaderControl, ps.db_shader_control);
    Write(RegCbShaderMask, ps.cb_shader_mask);
    Write(RegStagesEn, tessellated ? 0x45u : 0u);
    if (const u64 fetch = RdGuest<u64>(pipeline, OffFetchShader)) {
        WriteVsPointer(RdGuest<u8>(pipeline, OffFetchShaderSgpr), fetch);
    }
    const u64 inputs = RdGuest<u64>(pipeline, OffPsInputList);
    const u32 count = inputs ? std::min<u32>(RdGuest<u8>(pipeline, OffPsInputCount), 32) : 0;
    for (u32 i = 0; i < count; ++i) {
        Write(RegPsInputCntl + i, RdGuest<u32>(inputs, 4 * i));
    }
}

void NativeRegs::SetPass(const BeginRenderPassRec& pass) {
    for (u32 i = 0; i < AmdGpu::NUM_COLOR_BUFFERS; ++i) {
        const u64 block = i < pass.color_count ? pass.color[i] : 0;
        for (u32 k = 0; k < 15; ++k) {
            Write(RegCbColor0 + 15 * i + k, block ? RdGuest<u32>(block, 4 * k) : 0);
        }
    }
    constexpr std::array<std::pair<u32, u32>, 8> DbLayout{{
        {1, 0xa011},
        {2, 0xa012},
        {3, 0xa013},
        {4, 0xa014},
        {5, 0xa015},
        {6, 0xa016},
        {7, 0xa017},
        {8, 0xa002},
    }};
    for (const auto& [dword, reg] : DbLayout) {
        Write(reg, pass.depth ? RdGuest<u32>(pass.depth, 4 * dword) : 0);
    }
    z_info = pass.depth ? RdGuest<u32>(pass.depth, 0) : 0;
    htile_base = pass.depth ? RdGuest<u32>(pass.depth, 4 * 9) : 0;
    WriteHtile();
}

void NativeRegs::SetDepthStencilEnabled(bool enabled) {
    depth_stencil_enabled = enabled;
    WriteHtile();
}

void NativeRegs::WriteHtile() {
    Write(RegDbZInfo, depth_stencil_enabled ? z_info : z_info & ~ZInfoTileSurfaceEnable);
    Write(RegDbHtileBase, depth_stencil_enabled ? htile_base : 0);
}

void NativeRegs::SetColorTargetMask(u32 mask) {
    Write(RegCbTargetMask, mask);
}

void NativeRegs::SetPrimitive(u8 prim) {
    Write(RegPrimitiveType, prim);
}

bool NativeRegs::SetUserData(const u64* shadow) {
    ResourceMetaProgram p{};
    if (!pipeline || !DecodeResourceMeta(pipeline, p) || p.desc_copies || p.fixed_descs) {
        return false;
    }
    user_block.resize(p.total_dwords);
    ApplyResourceMeta(p, shadow, user_block.data(),
                      reinterpret_cast<u64>(user_block.data() + p.template_dwords));
    WritePackets({user_block.data(), p.template_dwords});
    return true;
}

void NativeRegs::SetVertexTable(u64 table) {
    if (!pipeline) {
        return;
    }
    WriteVsPointer(RdGuest<u8>(pipeline, Rc2Pipeline::OffVertexTableSgpr), table);
}

void NativeRegs::WriteVsPointer(u32 sgpr, u64 address) {
    const u32 reg = (tessellated ? RegLsUserData : RegVsUserData) + sgpr;
    Write(reg, static_cast<u32>(address));
    Write(reg + 1, static_cast<u32>(address >> 32));
}

void NativeRegs::WritePackets(std::span<const u32> pm4) {
    WriteRegPackets(pm4, *regs);
}

} // namespace Vulkan::NativeIr

// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "common/logging/log.h"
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
constexpr u32 RegBlendControl0 = 0xa1e0;
constexpr u32 RegClipCntl = 0xa204;
constexpr u32 RegScModeCntl = 0xa205;
constexpr u32 RegLsPgmLo = 0x2d48;
constexpr u32 RegHsPgmLo = 0x2d08;
constexpr u32 RegHosMaxTessLevel = 0xa286;
constexpr u32 RegLsHsConfig = 0xa2d6;
constexpr u32 RegTfParam = 0xa2db;

// PA_CL_CLIP_CNTL from the RasterizerState handler (PRX 0x31140): DX_CLIP_SPACE_DEF, plus
// ZCLIP_NEAR/FAR_DISABLE when the record's depth clip bit is clear. UCP_ENA and CLIP_DISABLE are
// never set by RC2 (C).
constexpr u32 ClipCntlDxClipSpace = 1u << 19;
constexpr u32 ClipCntlZclipDisable = (1u << 26) | (1u << 27);
// PA_SU_SC_MODE_CNTL starts from 0x240 (both polygon types triangles) (PRX 0x54f50) (C).
constexpr u32 ScModeBase = 0x240;

// Pipeline object tessellation blocks (Pipeline handler 0x64f50, tessellated branch) (C):
// +0x130 LsStageRegisters {pgm lo, pgm hi, rsrc1, rsrc2} -> sceGnmSetLsShader;
// +0x140 HsStageRegisters {pgm lo, pgm hi, rsrc1, rsrc2, VGT_TF_PARAM, HOS max, HOS min};
// +0x15c VGT_LS_HS_CONFIG, refreshed at bind from patches +0x1b0, input CPs +0x160 and output
// CPs +0x170 (0x58120) -> sceGnmSetHsShader.
constexpr u32 OffLsRegs = 0x130;
constexpr u32 OffHsRegs = 0x140;
constexpr u32 OffLsHsConfig = 0x15c;
constexpr u32 OffHsInputCp = 0x160;
constexpr u32 OffHsOutputCp = 0x170;
constexpr u32 OffNumPatches = 0x1b0;

// RC2 blend factor and op enums to CB_BLEND_CONTROL (BlendState handler 0x30b40, tables 0x71d3c,
// 0x71d80 and 0x6fbb0). Factors past 16 become ONE (C).
constexpr std::array<u8, 17> BlendColorFactor{0, 1, 2, 3, 4, 5, 8, 9, 6, 7, 10, 13, 14, 15, 16, 17, 18};
constexpr std::array<u8, 17> BlendAlphaFactor{0, 1, 2, 3, 4, 5, 8, 9, 6, 7, 10, 19, 20, 15, 16, 17, 18};
constexpr std::array<u8, 8> BlendFunc{0, 1, 4, 2, 3, 0, 0, 0};

u32 MapFactor(u32 f, bool alpha) {
    if (f > 16) {
        return 1;
    }
    return alpha ? BlendAlphaFactor[f] : BlendColorFactor[f];
}

u32 BlendControl(u32 bits) {
    if ((bits & 1) == 0) {
        return 0;
    }
    u32 v = 1u << 30; // ENABLE
    v |= MapFactor((bits >> 1) & 0x1f, false);
    v |= u32{BlendFunc[(bits >> 13) & 7]} << 5;
    v |= MapFactor((bits >> 8) & 0x1f, false) << 8;
    v |= MapFactor((bits >> 16) & 0x1f, true) << 16;
    v |= u32{BlendFunc[(bits >> 29) & 7]} << 21;
    v |= MapFactor((bits >> 24) & 0x1f, true) << 24;
    v |= 1u << 29; // SEPARATE_ALPHA_BLEND, always set by the handler
    return v;
}

constexpr u32 ColorControlNormalCopy = (1u << 4) | (0xccu << 16);

constexpr u32 OffPsInputList = 0x110;
constexpr u32 OffPsInputCount = 0x120;
constexpr u32 OffFetchShaderSgpr = 0xc4;
constexpr u32 OffFetchShader = 0xc8;

constexpr u32 RegCsUserData = 0x2e40;

bool IsUserData(u32 index) {
    if (index >= RegPsUserData && index < RegLsUserData + UserDataRegs) {
        return (index - RegPsUserData) % 0x40 < UserDataRegs;
    }
    return index >= RegCsUserData && index < RegCsUserData + UserDataRegs;
}

u64 DigestTerm(u32 index, u32 value) {
    if (value == 0) {
        return 0;
    }
    u64 x = (u64{index} << 32 | value) + 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

template <typename F>
void ForEachRegWrite(std::span<const u32> pm4, F&& write) {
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
                write(index, pm4[k]);
            }
        }
    }
}

} // Anonymous namespace

void WriteRegPackets(std::span<const u32> pm4, AmdGpu::Regs& regs) {
    ForEachRegWrite(pm4, [&regs](u32 index, u32 value) { regs.reg_array[index] = value; });
}

NativeRegs::NativeRegs() : regs{std::make_unique<AmdGpu::Regs>()}, owned(AmdGpu::Regs::NumRegs) {
    for (const u32 base : {RegVsUserData, RegLsUserData, RegPsUserData}) {
        std::fill_n(owned.begin() + base, UserDataRegs, true);
    }
    Write(RegColorControl, ColorControlNormalCopy);
    Write(RegPrimitiveType, static_cast<u32>(AmdGpu::PrimitiveType::TriangleList));
    // Clip, raster and blend come from RC2's state records, never from whatever the legacy
    // passes between two lists left behind. Defaults until a list's first record arrives.
    Write(RegClipCntl, ClipCntlDxClipSpace);
    Write(RegScModeCntl, ScModeBase);
    for (u32 i = 0; i < 8; ++i) {
        Write(RegBlendControl0 + i, 0);
    }
}

void NativeRegs::Store(u32 index, u32 value) {
    u32& reg = regs->reg_array[index];
    if (reg != value) {
        if (!IsUserData(index)) {
            digest ^= DigestTerm(index, reg) ^ DigestTerm(index, value);
        }
        reg = value;
    }
}

void NativeRegs::Write(u32 index, u32 value) {
    Store(index, value);
    if (!owned[index]) {
        owned[index] = true;
        seed_copies_dirty = true;
    }
}

std::vector<u32> CaptureSeed(const AmdGpu::Regs& live) {
    std::vector<u32> seed;
    seed.reserve(SeedRanges.size() * 0x400);
    for (const auto [first, last] : SeedRanges) {
        seed.insert(seed.end(), live.reg_array.begin() + first, live.reg_array.begin() + last);
    }
    return seed;
}

void NativeRegs::BuildSeedCopies() {
    seed_copies.clear();
    u32 source_base = 0;
    for (const auto [first, last] : SeedRanges) {
        for (u32 reg = first; reg < last;) {
            if (owned[reg]) {
                ++reg;
                continue;
            }
            const u32 begin = reg++;
            while (reg < last && !owned[reg]) {
                ++reg;
            }
            seed_copies.push_back({begin, source_base + begin - first, reg - begin});
        }
        source_base += last - first;
    }
    seed_copies_dirty = false;
}

void NativeRegs::Seed(std::span<const u32> seed) {
    static const bool copy_spans = [] {
        const auto* value = std::getenv("NHLPORT_NATIVE_SEED_COPY");
        return !value || *value != '0';
    }();
    if (copy_spans) {
        if (seed_copies_dirty) {
            BuildSeedCopies();
        }
        for (const auto& copy : seed_copies) {
            const u32* source = seed.data() + copy.source;
            if (std::memcmp(regs->reg_array.data() + copy.destination, source,
                            copy.count * sizeof(u32)) == 0) {
                continue;
            }
            for (u32 i = 0; i < copy.count; ++i) {
                Store(copy.destination + i, source[i]);
            }
        }
        return;
    }
    const u32* value = seed.data();
    for (const auto [first, last] : SeedRanges) {
        for (u32 i = first; i < last; ++i, ++value) {
            if (!owned[i]) {
                Store(i, *value);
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
    if (tessellated) {
        // LS and HS as sceGnmSetLsShader / sceGnmSetHsShader write them (PGM_HI is always 0).
        Write(RegLsPgmLo, RdGuest<u32>(pipeline, OffLsRegs));
        Write(RegLsPgmLo + 1, 0);
        Write(RegLsPgmLo + 2, RdGuest<u32>(pipeline, OffLsRegs + 8));
        Write(RegLsPgmLo + 3, RdGuest<u32>(pipeline, OffLsRegs + 12));
        Write(RegHsPgmLo, RdGuest<u32>(pipeline, OffHsRegs));
        Write(RegHsPgmLo + 1, 0);
        Write(RegHsPgmLo + 2, RdGuest<u32>(pipeline, OffHsRegs + 8));
        Write(RegHsPgmLo + 3, RdGuest<u32>(pipeline, OffHsRegs + 12));
        Write(RegTfParam, RdGuest<u32>(pipeline, OffHsRegs + 16));
        Write(RegHosMaxTessLevel, RdGuest<u32>(pipeline, OffHsRegs + 20));
        Write(RegHosMaxTessLevel + 1, RdGuest<u32>(pipeline, OffHsRegs + 24));
        const u32 ls_hs = (RdGuest<u32>(pipeline, OffLsHsConfig) & 0xfff00000u) |
                          RdGuest<u8>(pipeline, OffNumPatches) |
                          ((RdGuest<u32>(pipeline, OffHsInputCp) & 0x3f) << 8) |
                          ((RdGuest<u32>(pipeline, OffHsOutputCp) & 0x3f) << 14);
        Write(RegLsHsConfig, ls_hs);
        if (!tess_logged) {
            tess_logged = true;
            LOG_INFO(Render_Vulkan,
                     "native IR: tessellated pipeline {:#x} ls={:#x} hs={:#x} ls_hs_config={:#x}",
                     pipeline, u64{RdGuest<u32>(pipeline, OffLsRegs)} << 8,
                     u64{RdGuest<u32>(pipeline, OffHsRegs)} << 8, ls_hs);
        }
    }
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

void NativeRegs::SetRasterizer(const RasterizerRec& r) {
    Write(RegClipCntl, ClipCntlDxClipSpace | ((r.flags & 0x10) ? 0u : ClipCntlZclipDisable));
    // Cull: 0 none, 1 front, 2 or 3 back. FACE = !front CCW. Wireframe: POLY_MODE on, both
    // polygon types lines. Offset enables when bias or slope is non-zero (C, 0x31140).
    const u32 cull = (r.flags >> 1) & 3;
    u32 mode = ScModeBase;
    mode |= cull == 0 ? 0u : (cull == 1 ? 1u : 2u);
    mode |= (r.flags & 8) ? 0u : 4u;
    if (r.flags & 1) {
        mode = (mode & ~0x7f8u) | 0x8u | (1u << 5) | (1u << 8);
    }
    if (r.depth_bias != 0 || r.slope_scale != 0.0f) {
        mode |= (1u << 11) | (1u << 12);
    }
    Write(RegScModeCntl, mode);
}

void NativeRegs::SetBlend(const u8* rec, u16 size) {
    const u32 n = BlendEntryCount(size);
    const bool independent = (rec[3] & BlendIndependentFlag) != 0;
    for (u32 i = 0; i < 8; ++i) {
        const u32 src = independent ? i : 0;
        Write(RegBlendControl0 + i, src < n ? BlendControl(DecodeBlendEntry(rec, src).bits) : 0u);
    }
}

void NativeRegs::SetPrimitive(u8 prim) {
    Write(RegPrimitiveType, prim);
}

bool NativeRegs::SetUserData(const u64* shadow, UserData* prepared) {
    ResourceMetaProgram p{};
    if (!pipeline || !DecodeResourceMeta(pipeline, p) || p.desc_copies || p.fixed_descs) {
        return false;
    }
    user_block.resize(p.total_dwords);
    if (prepared) {
        prepared->template_dwords = p.template_dwords;
        prepared->block.resize(p.total_dwords);
        const auto* patches = reinterpret_cast<const u8*>(p.TablePatches());
        prepared->table_patches.assign(patches, patches + p.table_patches);
        ApplyResourceMeta(p, shadow, prepared->block.data(), 0);
        ApplyUserData(*prepared);
    } else {
        ApplyResourceMeta(p, shadow, user_block.data(),
                          reinterpret_cast<u64>(user_block.data() + p.template_dwords));
        WritePackets({user_block.data(), p.template_dwords});
    }
    return true;
}

void NativeRegs::ApplyUserData(const UserData& prepared) {
    user_block.assign(prepared.block.begin(), prepared.block.end());
    const u64 table = reinterpret_cast<u64>(user_block.data() + prepared.template_dwords);
    for (const u8 offset : prepared.table_patches) {
        u64 address;
        std::memcpy(&address, user_block.data() + offset, sizeof(address));
        address += table;
        std::memcpy(user_block.data() + offset, &address, sizeof(address));
    }
    WritePackets({user_block.data(), prepared.template_dwords});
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
    ForEachRegWrite(pm4, [this](u32 index, u32 value) { Store(index, value); });
}

} // namespace Vulkan::NativeIr

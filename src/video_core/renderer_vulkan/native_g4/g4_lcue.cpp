// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "g4_lcue.h"

namespace Vulkan::NativeG4 {

using namespace Layout;

void UserData::Write(u32 first, std::span<const u32> values) {
    for (u32 i = 0; i < values.size() && first + i < NumUserSgprs; ++i) {
        sgpr[first + i] = values[i];
    }
}

void UserData::WritePointer(u32 first, u64 address) {
    const u32 v[2] = {static_cast<u32>(address), static_cast<u32>(address >> 32)};
    Write(first, v);
}

u64 NativeLcue::Shadow(Stage stage) const {
    return cue + lay.shadow + Index(stage) * lay.shadow_stride;
}

u64 NativeLcue::BoundShader(Stage stage) const {
    return Rd<u64>(cue + lay.bound_shader + Index(stage) * 8);
}

IroView NativeLcue::Iro(Stage stage) const {
    return IroView{Rd<u64>(cue + lay.iro + Index(stage) * 8)};
}

bool NativeLcue::ShaderDirty(Stage stage) const {
    return Rd<u8>(cue + lay.shader_dirty + Index(stage)) != 0;
}

void NativeLcue::ClearShaderDirty(Stage stage) {
    Wr<u8>(cue + lay.shader_dirty + Index(stage), 0);
}

// Same placement as the guest setters: entry 0xffff = unused; bit 15 = straight into user SGPR
// (entry & 0x3fff) - the guest wrote SET_SH_REG here, we write the host shadow; otherwise the
// dword offset in the stage's 6 KB shadow. Every setter marks the stage's resources dirty.
void NativeLcue::Place(Stage stage, u16 entry, u64 src, u32 dwords) {
    if (entry != Layout::Iro::Unused) {
        const u32 value = entry & Layout::Iro::ValueMask;
        if (entry & Layout::Iro::InUserSgpr) {
            std::array<u32, 8> data{};
            Copy(reinterpret_cast<u64>(data.data()), src, dwords * 4ull);
            user[static_cast<u32>(stage)].Write(value, std::span<const u32>{data.data(), dwords});
        } else {
            Copy(Shadow(stage) + value * 4ull, src, dwords * 4ull);
        }
    }
    MarkResourcesDirty(stage);
}

void NativeLcue::MarkResourcesDirty(Stage stage) {
    Wr<u8>(cue + lay.resources_dirty + Index(stage), 1);
}

void NativeLcue::SetBuffer(Stage stage, u32 slot, u64 v) {
    Place(stage, Iro(stage).Resource(slot), v, 4);
}
void NativeLcue::SetTexture(Stage stage, u32 slot, u64 t) {
    Place(stage, Iro(stage).Resource(slot), t, 8);
}
void NativeLcue::SetRwBuffer(Stage stage, u32 slot, u64 v) {
    Place(stage, Iro(stage).Rw(slot), v, 4);
}
void NativeLcue::SetRwTexture(Stage stage, u32 slot, u64 t) {
    Place(stage, Iro(stage).Rw(slot), t, 8);
}
void NativeLcue::SetSampler(Stage stage, u32 slot, u64 s) {
    Place(stage, Iro(stage).Sampler(slot), s, 4);
}
void NativeLcue::SetConstantBuffer(Stage stage, u32 slot, u64 v) {
    Place(stage, Iro(stage).Cb(slot), v, 4);
}

void NativeLcue::SetUserSrt(Stage stage, u64 data, u32 dwords) {
    const IroView iro = Iro(stage);
    const u8 sgpr = iro.Sgpr(Layout::Iro::SgprUserSrt);
    if (sgpr == Layout::Iro::NoSgpr || iro.Address() == 0) {
        return;
    }
    std::array<u32, NumUserSgprs> v{};
    dwords = std::min<u32>(dwords, NumUserSgprs);
    Copy(reinterpret_cast<u64>(v.data()), data, dwords * 4ull);
    user[static_cast<u32>(stage)].Write(sgpr, std::span<const u32>{v.data(), dwords});
}

u64 NativeLcue::AllocateRing(u32 dwords) {
    u64 ptr = Rd<u64>(cue + Cue::RingPtr);
    const u64 end = Rd<u64>(cue + Cue::RingEnd);
    if ((end - ptr) / 4 < dwords) {
        // Guest grow callback, as 0x7c89cb0 calls it: (cue, dwords, u32* outDwords, user).
        // It only hands back memory; it writes no command buffer.
        const u64 grow = Rd<u64>(cue + Cue::GrowFn);
        if (grow == 0) {
            return 0;
        }
        u32 got = 0;
        using GrowFn = u64(PS4_SYSV_ABI*)(u64, u32, u32*, u64);
        const u64 base = reinterpret_cast<GrowFn>(grow)(cue, dwords, &got,
                                                       Rd<u64>(cue + Cue::GrowUser));
        if (base == 0) {
            return 0;
        }
        Wr<u64>(cue + Cue::RingBase, base);
        Wr<u64>(cue + Cue::RingEnd, base + got * 4ull);
        ptr = base;
    }
    Wr<u64>(cue + Cue::RingPtr, ptr + dwords * 4ull);
    return ptr;
}

namespace {
/// Sub-table pointers every stage gets (C: 0x7c89cb0 / 0x7c89f00 write them in this order).
struct SubTable {
    u32 sgpr_field;
    u32 offset_field; // 0 = start of the flat table
};
constexpr SubTable kSubTables[] = {
    {Layout::Iro::SgprFlatTable, 0},
    {Layout::Iro::SgprCbTable, Layout::Iro::OffCbTable},
    {Layout::Iro::SgprResourceTable, Layout::Iro::OffResourceTable},
    {Layout::Iro::SgprRwTable, Layout::Iro::OffRwTable},
    {Layout::Iro::SgprSamplerTable, Layout::Iro::OffSamplerTable},
};
} // namespace

bool NativeLcue::CommitCompute() {
    return CommitStage(Stage::Cs);
}

bool NativeLcue::CommitStage(Stage stage) {
    const u32 s = static_cast<u32>(stage);
    // Shader registers are taken by the caller from BoundShader(); the dirty byte only gates the
    // L2 prefetch the guest issued, which has no Vulkan counterpart.
    ClearShaderDirty(stage);
    if (Rd<u8>(cue + lay.resources_dirty + Index(stage)) == 0) {
        return true; // registers keep the previous table, as on hardware
    }
    const IroView iro = Iro(stage);
    bool ok = true;
    if (iro.Address() != 0) {
        const u32 dwords = iro.RequiredDwords();
        const u64 table = AllocateRing(dwords);
        ok = table != 0 || dwords == 0;
        // The guest copies even into a null ring on failure (it would fault); we skip instead.
        if (table != 0) {
            Copy(table, Shadow(stage), dwords * 4ull);
        }
        UserData& ud = user[s];
        for (const SubTable& t : kSubTables) {
            const u8 sgpr = iro.Sgpr(t.sgpr_field);
            if (sgpr == Layout::Iro::NoSgpr) {
                continue;
            }
            const u64 at = table + (t.offset_field ? iro.SubTableOffset(t.offset_field) * 4ull : 0);
            ud.WritePointer(sgpr, at);
        }
        if (stage == Stage::Vs) {
            // (I) 0x7c89f00 writes three more pointers for VS; the vertex-buffer table is one of
            // them (IRO+5 / +0x14). Fetch and streamout stay unused: G4GPU binds no fetch
            // shader (slot 72 sets it to 0) and no streamout.
            const u8 vb = iro.Sgpr(Layout::Iro::SgprVbTable);
            if (vb != Layout::Iro::NoSgpr) {
                ud.WritePointer(vb, table + iro.SubTableOffset(Layout::Iro::OffVbTable) * 4ull);
            }
        }
        if (const u8 g = iro.Sgpr(Layout::Iro::SgprGlobalTable); g != Layout::Iro::NoSgpr) {
            ud.WritePointer(g, Rd<u64>(cue + Cue::GlobalTable));
        }
        if (const u8 a = iro.Sgpr(Layout::Iro::SgprAppendConsume); a != Layout::Iro::NoSgpr) {
            const u32 v = Rd<u32>(cue + lay.append_range);
            ud.Write(a, std::span<const u32>{&v, 1});
        }
        if (const u8 g = iro.Sgpr(Layout::Iro::SgprGdsRange); g != Layout::Iro::NoSgpr) {
            const u32 v = Rd<u32>(cue + lay.gds_range);
            ud.Write(g, std::span<const u32>{&v, 1});
        }
    }
    Wr<u8>(cue + lay.resources_dirty + Index(stage), 0);
    return ok;
}

} // namespace Vulkan::NativeG4

// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>

#include "g4_passes.h"
#include "g4_shader.h"

namespace Vulkan::NativeG4 {

namespace {
struct ShaderNameEntry {
    u32 id;
    const char* name;
};
} // namespace

#include "g4_pass_table.inc"

CsShaderRegs DecodeCsShader(u64 shader) {
    CsShaderRegs r{};
    r.code_size = Rd<u32>(shader + Layout::GnmxCs::Common) & 0x7fffffu;
    const u64 regs = shader + Layout::GnmxCs::Regs;
    const u32 pgm_lo = Rd<u32>(regs + 0x0);
    const u32 pgm_hi = Rd<u32>(regs + 0x4);
    // sceGnmSetCsShaderWithModifier rejects PGM_HI != 0 and writes PGM_HI = 0.
    r.code_address = (static_cast<u64>(pgm_hi) << 40) | (static_cast<u64>(pgm_lo) << 8);
    r.rsrc1 = Rd<u32>(regs + 0x8);
    r.rsrc2 = Rd<u32>(regs + 0xc);
    r.num_threads = {Rd<u32>(regs + 0x10), Rd<u32>(regs + 0x14), Rd<u32>(regs + 0x18)};
    r.ordered_append = Rd<u32>(shader + Layout::GnmxCs::OrderedAppend) & 3u;
    return r;
}

void ApplyCsShader(const CsShaderRegs& regs, ComputeState& cs) {
    cs.code_address = regs.code_address;
    cs.rsrc1 = regs.rsrc1; // modifier 0 (commit 0x7c89cb0 passes none)
    cs.rsrc2 = regs.rsrc2;
    cs.num_threads = regs.num_threads;
}

const char* ShaderNameForId(u32 id) {
    const auto it = std::lower_bound(std::begin(kShaderNames), std::end(kShaderNames), id,
                                     [](const ShaderNameEntry& e, u32 v) { return e.id < v; });
    return it != std::end(kShaderNames) && it->id == id ? it->name : nullptr;
}

std::span<const PassEntry> Passes() {
    return {kPasses, std::size(kPasses)};
}

} // namespace Vulkan::NativeG4

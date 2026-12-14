// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native G4GPU): shader program objects, Gnmx shaders and InputResourceOffsets.

#pragma once

#include <string_view>

#include "g4_layout.h"
#include "g4_ops.h"

namespace Vulkan::NativeG4 {

/// Read-only view of a Gnmx InputResourceOffsets table in guest memory (C).
class IroView {
public:
    explicit IroView(u64 address) : addr{address} {}

    u64 Address() const {
        return addr;
    }
    u32 RequiredDwords() const {
        return Rd<u16>(addr + Layout::Iro::RequiredDwords);
    }
    u8 Sgpr(u32 field) const {
        return Rd<u8>(addr + field);
    }
    u16 SubTableOffset(u32 field) const {
        return Rd<u16>(addr + field);
    }
    u16 Resource(u32 slot) const {
        return Rd<u16>(addr + Layout::Iro::Resource + slot * 2);
    }
    u16 Rw(u32 slot) const {
        return Rd<u16>(addr + Layout::Iro::Rw + slot * 2);
    }
    u16 Sampler(u32 slot) const {
        return Rd<u16>(addr + Layout::Iro::Sampler + slot * 2);
    }
    u16 Cb(u32 slot) const {
        return Rd<u16>(addr + Layout::Iro::Cb + slot * 2);
    }
    u16 Vb(u32 slot) const {
        return Rd<u16>(addr + Layout::Iro::Vb + slot * 2);
    }

private:
    u64 addr;
};

/// CS program from the shader DB (slot 112 result at ctx+0x600b0).
struct CsProgramView {
    u64 obj{};
    u32 CbSize() const {
        return Rd<u32>(obj + Layout::CsPsProgram::CbSize);
    }
    IroView Iro() const {
        return IroView{obj + Layout::CsPsProgram::Iro};
    }
    u64 SamplerMask() const {
        return Rd<u64>(obj + Layout::CsPsProgram::SamplerMask);
    }
    u64 SrvMask() const {
        return Rd<u64>(obj + Layout::CsPsProgram::SrvMask);
    }
    u64 UavMask() const {
        return Rd<u64>(obj + Layout::CsPsProgram::UavMask);
    }
    u64 GnmxShader() const {
        return Rd<u64>(obj + Layout::CsPsProgram::GnmxShader);
    }
};

struct CsShaderRegs {
    u64 code_address{};
    u32 code_size{};
    u32 rsrc1{};
    u32 rsrc2{};
    std::array<u32, 3> num_threads{};
    u32 ordered_append{};
};

/// Decodes a Gnmx CsShader (C: +0 size, +8 PGM_LO, +0xc PGM_HI (must be 0), +0x10 RSRC1,
/// +0x14 RSRC2, +0x18..+0x20 NUM_THREAD_X/Y/Z, +0x24 orderedAppendMode).
CsShaderRegs DecodeCsShader(u64 gnmx_cs_shader);

/// Fills the shader half of a ComputeState from a decoded shader.
void ApplyCsShader(const CsShaderRegs& regs, ComputeState& cs);

/// Engine shader id: djb2-xor over "ShaderProgram_<Name>" (C, PASSES.md: checked on every
/// slot-112 immediate that resolves).
constexpr u32 ShaderIdHash(std::string_view full_name) {
    u32 h = 5381;
    for (const char c : full_name) {
        h = (h * 33u) ^ static_cast<u8>(c);
    }
    return h;
}

/// Name of a shader id for logs, from the generated pass table (nullptr when unknown).
const char* ShaderNameForId(u32 id);

} // namespace Vulkan::NativeG4

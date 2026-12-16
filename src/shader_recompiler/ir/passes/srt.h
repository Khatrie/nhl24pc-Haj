// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>
#include <boost/container/set.hpp>
#include <boost/container/small_vector.hpp>
#include "common/types.h"

namespace Serialization {
struct Archive;
}

namespace Shader {

using PFN_SrtWalker = void PS4_SYSV_ABI (*)(const u32* /*user_data*/, u32* /*flat_dst*/);
PFN_SrtWalker RegisterWalkerCode(const u8* ptr, size_t size);

/// nhlport: where the walker reads one flattened dword. With p the 48-bit pointer in user SGPRs
/// `sgpr` and `sgpr + 1`: at depth 0 it is p[offset]; at depth 1 the pointer at dword
/// `pointer_offset` of p is followed first. Dynamic means an offset is computed at run time or
/// the chain is longer.
struct SrtSource {
    u32 pointer_offset;
    u32 offset;
    u8 sgpr;
    u8 depth;
    u8 dynamic;
    u8 reserved;
};
static_assert(sizeof(SrtSource) == 12);

struct PersistentSrtInfo {
    // Special case when fetch shader uses step rates.
    struct SrtSharpReservation {
        u32 sgpr_base;
        u32 dword_offset;
        u32 num_dwords;
    };

    PFN_SrtWalker walker_func{};
    size_t walker_func_size{};
    u32 flattened_bufsize_dw = 16; // NumUserDataRegs
    /// nhlport: one entry per walked dword, in flattened order from dword 16.
    std::vector<SrtSource> sources;

    void Serialize(Serialization::Archive& ar) const;
    bool Deserialize(Serialization::Archive& ar);
};

} // namespace Shader

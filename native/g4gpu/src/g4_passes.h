// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native G4GPU): the 87 legacy passes, from analysis/passes.json (hottest first).
// Used for logs and the bring-up coverage report: each pass function is the return-address
// range that a slot call comes from, so the recorder can count native ops per pass.

#pragma once

#include <span>

#include "g4_guest.h"

namespace Vulkan::NativeG4 {

struct PassEntry {
    u64 fn;             // eboot image offset of the pass function
    u32 hot_rank;       // 1 = hottest (PASSES.md score)
    const char* family;
    char freq;          // F every frame, M per model/player, C conditional, U on update, R rare
    u32 dispatch_sites; // static sites (loops multiply these at run time)
    u32 draw_sites;
};

std::span<const PassEntry> Passes();

} // namespace Vulkan::NativeG4

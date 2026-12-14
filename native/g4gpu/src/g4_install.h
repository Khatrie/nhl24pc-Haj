// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native G4GPU): puts the native slot bodies into the two G4GPU context vtables.
//
// Called once from Linker::Execute after the eboot is relocated (patches/0003). Each slot is
// checked against the function the analysis read (CONTEXT_SLOTS.md section 9) before it is
// replaced, so a different eboot build leaves every slot as it was and logs why.

#pragma once

#include "g4_guest.h"

namespace Vulkan::NativeG4 {

struct InstallResult {
    u32 patched{};
    u32 mismatched{}; // slot held another function than expected: left alone
    bool ok{};
};

/// image_base = the eboot module's base address. Idempotent.
InstallResult Install(u64 image_base);

/// The guest function a patched slot held (for the tracer and the bring-up log).
u64 OriginalSlot(bool compute_vtable, u32 slot);

} // namespace Vulkan::NativeG4

// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native G4GPU): bring-up tracer, enabled with NHLPORT_G4TRACE=1. Counts calls to every
// context slot that is not native (both vtables) and logs them with the batch, exec and slot
// stats every few hundred flips.

#pragma once

#include "g4_guest.h"

namespace Vulkan::NativeG4::Trace {

bool Enabled();
void Install();
void OnFlip();
void NoteIndirect(u64 args_address, u32 offset);

} // namespace Vulkan::NativeG4::Trace

// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Core {
class Module;
}

namespace Core::VtableTracer {

/// NHLPORT_VTRACE=<module name> wraps every virtual table slot of that module with a logging
/// forwarder before the module starts.
void InstallIfRequested(Module* module);

bool IsActive();
void NoteGnmCall(const char* function, u64 return_address);
/// Logs the first submits' command buffer addresses and sizes.
void NoteSubmit(u32 count, const u32* const* dcb_addrs, const u32* dcb_sizes);

} // namespace Core::VtableTracer

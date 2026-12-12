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
void NoteGnmSubmit(const char* function, u64 return_address);

} // namespace Core::VtableTracer

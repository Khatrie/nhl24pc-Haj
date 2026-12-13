// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace Core {
class Module;
}

namespace Core::NativeRc2 {

/// NHLPORT_NATIVE_IR=1: the RC2 module's graphics command lists run through the native IR
/// translator. Each encoder handler still runs (its state is kept) but the PM4 it writes is
/// dropped; the list's records go to the GPU thread in a NativeIrList NOP instead.
void InstallIfEnabled(Module* module);

} // namespace Core::NativeRc2

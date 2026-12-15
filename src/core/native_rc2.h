// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <utility>
#include <vector>

#include "common/types.h"

namespace Core {
class Module;
}

namespace Core::NativeRc2 {

/// The RC2 module's graphics command lists run through the native IR translator (mode 2 unless
/// NHLPORT_NATIVE_IR names 1 or 3; 0 turns it off).
/// Each encoder handler still runs (its state is kept) but the PM4 it writes is
/// dropped; the list's records go to the GPU thread in a NativeIrList NOP instead.
void InstallIfEnabled(Module* module);

/// Stage 2 (on unless NHLPORT_STAGE2_ALLOC=0): at RC2 module load, puts the native resource observer on the
/// eboot's default observer object (native_rc2_observer.cpp).
void InstallResourceObserver(Module* module);

void InstallSharedVectorProbe(const Module& module);
void ObserveSharedVectorWriteFault(u64 address, u64 pc);
void ObserveSharedVectorReadFault(u64 address);
/// The CPU bytes of SharedVectorBuffer reserved since the previous GNM submit, copied at it.
struct SharedVectorBatch {
    std::vector<std::pair<u32, u32>> ranges; ///< offset from SharedVectorMappingBase, size
    std::vector<u8> bytes;                   ///< the ranges' bytes, back to back
};
inline constexpr u64 SharedVectorMappingBase = 0x10de000000;
inline constexpr u64 SharedVectorMappingSize = 0xae0000;

/// The renderer owns the mapping and takes the CPU writes from the batches instead of page
/// protection. Off only under the NHLPORT_SHARED_VECTOR_PROBE/VERIFY diagnostics.
bool SharedVectorNativeEnabled();

/// Called under the GNM submit lock before work is handed to the GPU thread.
void PublishSharedVectors(bool async_compute);

/// The batches published since the last call, oldest first. GPU thread.
std::vector<SharedVectorBatch> TakeSharedVectorBatches();
void NoteSharedVectorGpuWrite(u64 address, u64 size);

/// Stage 2: installs the observer into PRX+0x400140 once createDevice has run, unless it is
/// already ours. Cheap after the first success; safe to call from any thread.
void EnsureResourceObserver();

/// True once either install path has put the observer in place.
bool ResourceObserverActive();

/// Stage 2: true when Stage 2 is on and [addr, addr + size) lies inside one RC2 upload
/// page (and is at most RingCopyMaxSize). Such a read-only bind is copied into the stream ring
/// instead of going through the buffer cache. Called on the GPU and bind threads.
bool RingBacked(u64 addr, u64 size);

} // namespace Core::NativeRc2

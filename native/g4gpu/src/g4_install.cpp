// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstdlib>
#include <mutex>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include "g4_context.h"
#include "g4_install.h"
#include "g4_layout.h"

namespace Vulkan::NativeG4 {

namespace {

struct SlotPatch {
    u32 slot;
    u64 gfx_expected;     // eboot image offset the graphics vtable holds (C)
    u64 compute_expected; // same slot in the compute vtable (C); 0: graphics vtable only
    void* native;
};

constexpr u32 BufferCopyWordSlot = 38;

bool IsRenderTargetSlot(u32 slot) {
    return slot == 50 || slot == 51 || slot == 53;
}

const std::array<SlotPatch, 14> kPatches{{
    {BufferCopyWordSlot, 0x5c04810, 0x5c10a20, reinterpret_cast<void*>(&Slots::CopyBufferWord)},
    {50, 0x5c052e0, 0, reinterpret_cast<void*>(&Slots::SetRenderTargets)},
    {51, 0x5c055c0, 0, reinterpret_cast<void*>(&Slots::SetRenderTargetsAndUavs)},
    {53, 0x5c05640, 0, reinterpret_cast<void*>(&Slots::SetRenderTargetsFromDesc)},
    {60, 0x5c06620, 0x5c127c0, reinterpret_cast<void*>(&Slots::DecompressColor)},
    {61, 0x5c06c80, 0x5c13200, reinterpret_cast<void*>(&Slots::DecompressDepth)},
    {114, 0x5c09660, 0x5c15c30, reinterpret_cast<void*>(&Slots::Dispatch)},
    {115, 0x5c09700, 0x5c15d20, reinterpret_cast<void*>(&Slots::DispatchIndirect)},
    {119, 0x5c09b50, 0x5c16150, reinterpret_cast<void*>(&Slots::EnableAutoSync)},
    {120, 0x5c09ba0, 0x5c161a0, reinterpret_cast<void*>(&Slots::WaitIdleL1)},
    {121, 0x5c09bf0, 0x5c161f0, reinterpret_cast<void*>(&Slots::WaitIdleL2)},
    {122, 0x5c09c40, 0x5c16240, reinterpret_cast<void*>(&Slots::FlushAllCaches)},
    {123, 0x5c09c50, 0x5c16250, reinterpret_cast<void*>(&Slots::Barrier)},
    {131, 0x5c09cd0, 0x5c162d0, reinterpret_cast<void*>(&Slots::SetUserSrtData)},
}};

std::mutex g_mutex;
bool g_installed = false;
std::array<u64, Layout::ContextSlots> g_original_gfx{};
std::array<u64, Layout::ContextSlots> g_original_compute{};

bool MakeWritable(u64 addr, u64 size) {
#ifdef _WIN32
    DWORD old{};
    return VirtualProtect(reinterpret_cast<void*>(addr), size, PAGE_READWRITE, &old) != 0;
#else
    const u64 page = addr & ~u64{0xfff};
    return mprotect(reinterpret_cast<void*>(page), (addr + size) - page,
                    PROT_READ | PROT_WRITE) == 0;
#endif
}

} // namespace

InstallResult Install(u64 image_base) {
    std::scoped_lock lk{g_mutex};
    InstallResult result;
    if (g_installed) {
        result.ok = true;
        return result;
    }
    Image::base = image_base;
    const u64 gfx = Image::At(Layout::GfxContextVtable);
    const u64 compute = Image::At(Layout::ComputeContextVtable);
    for (u32 i = 0; i < Layout::ContextSlots; ++i) {
        g_original_gfx[i] = Rd<u64>(gfx + i * 8ull);
        g_original_compute[i] = Rd<u64>(compute + i * 8ull);
    }
    const char* copy_buffer_word = std::getenv("NHLPORT_G4_NATIVE_COPY_WORD");
    const bool enable_copy = copy_buffer_word && *copy_buffer_word == '1';
    // Check every enabled slot first: a different build must not get a half-native vtable.
    for (const SlotPatch& p : kPatches) {
        if (p.slot == BufferCopyWordSlot && !enable_copy) {
            continue;
        }
        if (g_original_gfx[p.slot] != Image::At(p.gfx_expected) ||
            (p.compute_expected != 0 &&
             g_original_compute[p.slot] != Image::At(p.compute_expected))) {
            ++result.mismatched;
        }
    }
    if (result.mismatched != 0) {
        return result;
    }
    if (!MakeWritable(gfx, Layout::ContextSlots * 8ull) ||
        !MakeWritable(compute, Layout::ContextSlots * 8ull)) {
        return result;
    }
    const char* color = std::getenv("NHLPORT_G4_GUEST_COLOR");
    const char* guest_targets = std::getenv("NHLPORT_G4_GUEST_RENDER_TARGETS");
    for (const SlotPatch& p : kPatches) {
        if ((p.slot == 60 && color && *color == '1') ||
            (p.slot == BufferCopyWordSlot && !enable_copy) ||
            (IsRenderTargetSlot(p.slot) && guest_targets && *guest_targets == '1')) {
            continue;
        }
        Wr<u64>(gfx + p.slot * 8ull, reinterpret_cast<u64>(p.native));
        ++result.patched;
        if (p.compute_expected != 0) {
            Wr<u64>(compute + p.slot * 8ull, reinterpret_cast<u64>(p.native));
            ++result.patched;
        }
    }
    g_installed = true;
    result.ok = true;
    return result;
}

u64 OriginalSlot(bool compute_vtable, u32 slot) {
    if (slot >= Layout::ContextSlots) {
        return 0;
    }
    return compute_vtable ? g_original_compute[slot] : g_original_gfx[slot];
}

} // namespace Vulkan::NativeG4

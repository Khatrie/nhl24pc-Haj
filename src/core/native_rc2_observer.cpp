// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Stage 2 native allocator: the RC2 resource observer.
//
// The PRX calls `observer->vtable[0](observer, res, name)` after it creates a resource and
// `vtable[1](observer, res)` before it destroys one (0x13bb6, 0x28291; 0x3ef1a, 0x2a1aa, 0x2a4ee,
// 0x3f5ce). The observer pointer is PRX+0x400140, which createDevice (0x45970) copies from
// DeviceDesc+0xe0, so a pointer written there at PRX load is overwritten
// (native/NATIVE_DRAW_PATH_PLAN.md, "Upload pages and the resource observer (Q11)").
// Two ways in, both chaining to whatever was there before:
//  1. At PRX load: the eboot's default observer object (eboot 0xa874e00, vtable 0xa664dc8, a no-op
//     that 0x5a36f10 puts into DeviceDesc+0xe0 when the caller left it null) gets our vtable. Every
//     resource from the first one on is then seen, and createDevice copies the same object.
//  2. After createDevice (PRX+0x400100 set): if PRX+0x400140 is not already ours, our own object
//     replaces it and forwards to the old one. Resources created before this are not in the table
//     and keep the old path.

#include <array>
#include <atomic>
#include <mutex>

#include "common/logging/log.h"
#include "common/singleton.h"
#include "common/types.h"
#include "core/linker.h"
#include "core/module.h"
#include "core/native_rc2.h"
#include "core/native_rc2_resources.h"

namespace Core::NativeRc2 {

namespace {

constexpr std::string_view ModuleName = "Engine.Render.Core2.PlatformPs4.prx";
constexpr u64 PrxObserverGlobal = 0x400140;    // = DeviceDesc+0xe0 after createDevice (C)
constexpr u64 PrxFrameDataProvider = 0x400100; // set by createDevice (C)
constexpr u64 EbootDefaultObserver = 0xa874e00;
constexpr u64 EbootDefaultObserverVtable = 0xa664dc8;
constexpr u32 ForwardedSlots = 4; // the eboot's default vtable has 4 entries (C)
constexpr u32 OwnSlots = 8;

using GuestSlot = u64 PS4_SYSV_ABI (*)(u64 self, u64 a, u64 b, u64 c, u64 d, u64 e);

std::array<u64, OwnSlots> own_vtable{};
struct GuestObject {
    const u64* vtable;
};
GuestObject own_object{};

u64 prx_base{};
u64 eboot_object{};         // the eboot default object we gave our vtable (way 1), or 0
const u64* eboot_vtable{};  // its original vtable
std::atomic<u64> chained{}; // object that own_object forwards to (way 2), or 0
std::atomic<bool> late_done{};
std::mutex install_mutex;

u64 Forward(u32 slot, u64 self, u64 a, u64 b, u64 c, u64 d, u64 e) {
    if (slot >= ForwardedSlots) {
        return 0;
    }
    if (self == eboot_object && eboot_vtable) {
        return reinterpret_cast<GuestSlot>(eboot_vtable[slot])(self, a, b, c, d, e);
    }
    const u64 next = chained.load(std::memory_order_acquire);
    if (!next) {
        return 0;
    }
    const u64* vtable = *reinterpret_cast<const u64* const*>(next);
    return reinterpret_cast<GuestSlot>(vtable[slot])(next, a, b, c, d, e);
}

u64 PS4_SYSV_ABI OnCreate(u64 self, u64 res, u64 name, u64 c, u64 d, u64 e) {
    Resources().HandleCreate(reinterpret_cast<const u8*>(res), reinterpret_cast<const char*>(name));
    return Forward(0, self, res, name, c, d, e);
}

u64 PS4_SYSV_ABI OnDestroy(u64 self, u64 res, u64 b, u64 c, u64 d, u64 e) {
    Resources().HandleDestroy(res);
    return Forward(1, self, res, b, c, d, e);
}

template <u32 Slot>
u64 PS4_SYSV_ABI Pass(u64 self, u64 a, u64 b, u64 c, u64 d, u64 e) {
    return Forward(Slot, self, a, b, c, d, e);
}

void BuildVtable() {
    own_vtable[0] = reinterpret_cast<u64>(&OnCreate);
    own_vtable[1] = reinterpret_cast<u64>(&OnDestroy);
    own_vtable[2] = reinterpret_cast<u64>(&Pass<2>);
    own_vtable[3] = reinterpret_cast<u64>(&Pass<3>);
    for (u32 s = ForwardedSlots; s < OwnSlots; ++s) {
        own_vtable[s] = reinterpret_cast<u64>(&Pass<ForwardedSlots>); // returns 0
    }
    own_object.vtable = own_vtable.data();
}

Module* FindEboot() {
    auto* linker = Common::Singleton<Core::Linker>::Instance();
    for (s32 i = 0; i < 256; ++i) {
        Module* m = linker->GetModule(i);
        if (!m) {
            break;
        }
        if (m->name == "eboot.bin") {
            return m;
        }
    }
    return nullptr;
}

/// Way 1: give the eboot's default observer object our vtable.
void PatchEbootDefault() {
    Module* eboot = FindEboot();
    if (!eboot) {
        LOG_WARNING(Loader, "Stage 2: eboot.bin not found; observer waits for createDevice");
        return;
    }
    const u64 base = eboot->GetBaseAddress();
    const u64 object = base + EbootDefaultObserver;
    if (object + 8 > base + eboot->aligned_base_size) {
        LOG_WARNING(Loader, "Stage 2: eboot too small for the default observer; other build?");
        return;
    }
    u64& vtable_ptr = *reinterpret_cast<u64*>(object);
    const u64 expected = base + EbootDefaultObserverVtable;
    if (vtable_ptr != expected) {
        LOG_WARNING(Loader,
                    "Stage 2: eboot default observer holds {:#x}, expected {:#x}; observer waits "
                    "for createDevice",
                    vtable_ptr, expected);
        return;
    }
    eboot_vtable = reinterpret_cast<const u64*>(expected);
    eboot_object = object;
    std::atomic_ref<u64>{vtable_ptr}.store(reinterpret_cast<u64>(own_vtable.data()),
                                           std::memory_order_release);
    LOG_INFO(Loader, "Stage 2: resource observer on the eboot default object at {:#x}", object);
}

} // Anonymous namespace

void InstallResourceObserver(Module* module) {
    if (!Stage2Enabled() || module->name != ModuleName || prx_base) {
        return;
    }
    prx_base = module->GetBaseAddress();
    BuildVtable();
    PatchEbootDefault();
}

void EnsureResourceObserver() {
    if (late_done.load(std::memory_order_acquire) || !prx_base) {
        return;
    }
    std::scoped_lock lock{install_mutex};
    if (late_done.load(std::memory_order_relaxed)) {
        return;
    }
    if (*reinterpret_cast<const u64*>(prx_base + PrxFrameDataProvider) == 0) {
        return; // createDevice has not run; it would overwrite the global
    }
    u64& global = *reinterpret_cast<u64*>(prx_base + PrxObserverGlobal);
    const u64 current = std::atomic_ref<u64>{global}.load(std::memory_order_acquire);
    if (current != 0 &&
        *reinterpret_cast<const u64*>(current) == reinterpret_cast<u64>(own_vtable.data())) {
        LOG_INFO(Loader, "Stage 2: createDevice kept the observer ({} resources so far)",
                 Resources().table.Size());
        late_done.store(true, std::memory_order_release);
        return;
    }
    chained.store(current, std::memory_order_release);
    std::atomic_ref<u64>{global}.store(reinterpret_cast<u64>(&own_object),
                                       std::memory_order_release);
    late_done.store(true, std::memory_order_release);
    LOG_INFO(Loader, "Stage 2: resource observer installed after createDevice, chained to {:#x}",
             current);
}

bool RingBacked(u64 addr, u64 size) {
    if (!Stage2Enabled() || size > RingCopyMaxSize) {
        return false;
    }
    EnsureResourceObserver();
    auto& res = Resources();
    if (res.pending.Count() != 0) {
        res.PromotePending();
    }
    return res.pages.Contains(addr, size);
}

bool ResourceObserverActive() {
    return late_done.load(std::memory_order_acquire) || eboot_object != 0;
}

} // namespace Core::NativeRc2

// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "mutex.h"

#include <cstdlib>
#include <string_view>

#include "common/assert.h"

#ifdef _WIN64
#pragma comment(lib, "Synchronization.lib")
#endif

namespace Libraries::Kernel {

#ifdef _WIN64
// nhlport: unless NHLPORT_FAST_GUEST_MUTEX=0, take and release uncontended guest mutexes with one atomic
// operation and only enter the kernel to wait.
const bool TimedMutex::fast_path = [] {
    const char* v = std::getenv("NHLPORT_FAST_GUEST_MUTEX");
    return !v || std::string_view{v} != "0";
}();

void TimedMutex::WaitContended(u32 timeout_ms) {
    u32 contended = Contended;
    WaitOnAddress(&state, &contended, sizeof(contended), timeout_ms);
}
#endif

TimedMutex::TimedMutex() {
#ifdef _WIN64
    mtx = CreateMutex(nullptr, false, nullptr);
    ASSERT(mtx);
#endif
}

TimedMutex::~TimedMutex() {
#ifdef _WIN64
    CloseHandle(mtx);
#endif
}

void TimedMutex::lock() {
#ifdef _WIN64
    if (fast_path) {
        if (TryLockFast()) {
            return;
        }
        while (state.exchange(Contended, std::memory_order_acquire) != Unlocked) {
            WaitContended(INFINITE);
        }
        return;
    }
    for (;;) {
        u64 res = WaitForSingleObjectEx(mtx, INFINITE, true);
        if (res == WAIT_OBJECT_0) {
            return;
        }
    }
#else
    mtx.lock();
#endif
}

bool TimedMutex::try_lock() {
#ifdef _WIN64
    if (fast_path) {
        return TryLockFast();
    }
    return WaitForSingleObjectEx(mtx, 0, true) == WAIT_OBJECT_0;
#else
    return mtx.try_lock();
#endif
}

void TimedMutex::unlock() {
#ifdef _WIN64
    if (fast_path) {
        if (state.exchange(Unlocked, std::memory_order_release) == Contended) {
            WakeByAddressSingle(&state);
        }
        return;
    }
    ReleaseMutex(mtx);
#else
    mtx.unlock();
#endif
}

} // namespace Libraries::Kernel
// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native G4GPU): guest memory and guest-call helpers.
//
// The fork maps guest virtual addresses 1:1 into the host process, so a guest pointer is a host
// pointer. All reads go through memcpy so unaligned fields in engine objects are safe.
// Addresses in this module are eboot image offsets (image base 0, as in the analysis files);
// Image::At() adds the runtime load base.

#pragma once

#include <cstdint>
#include <cstring>

#ifndef PS4_SYSV_ABI
#if defined(_WIN32)
#define PS4_SYSV_ABI __attribute__((sysv_abi))
#else
#define PS4_SYSV_ABI
#endif
#endif

namespace Vulkan::NativeG4 {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s32 = std::int32_t;

template <typename T>
inline T Rd(u64 addr) {
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(addr), sizeof(T));
    return v;
}

template <typename T>
inline void Wr(u64 addr, const T& v) {
    std::memcpy(reinterpret_cast<void*>(addr), &v, sizeof(T));
}

inline void Copy(u64 dst, u64 src, u64 bytes) {
    std::memcpy(reinterpret_cast<void*>(dst), reinterpret_cast<const void*>(src), bytes);
}

/// eboot load base. Set once by Install() from the fork's module list.
struct Image {
    static inline u64 base = 0;
    static u64 At(u64 image_offset) {
        return base + image_offset;
    }
};

/// Calls a guest virtual function: slot byte offset into the object's vtable.
template <typename R, typename... Args>
inline R CallVirtual(u64 object, u32 vtable_byte_offset, Args... args) {
    using Fn = R(PS4_SYSV_ABI*)(u64, Args...);
    const u64 vtable = Rd<u64>(object);
    const auto fn = reinterpret_cast<Fn>(Rd<u64>(vtable + vtable_byte_offset));
    return fn(object, args...);
}

/// Calls a guest function by eboot image offset. Only used for pure-CPU engine helpers that
/// write no command buffer (each use names the function and why it is safe).
template <typename R, typename... Args>
inline R CallImage(u64 image_offset, Args... args) {
    using Fn = R(PS4_SYSV_ABI*)(Args...);
    return reinterpret_cast<Fn>(Image::At(image_offset))(args...);
}

} // namespace Vulkan::NativeG4

// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <map>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "common/types.h"

// Stage 2 native allocator, part 1: the RC2 resource table and the upload-page set.
//
// The PRX calls a resource observer (DeviceDesc+0xe0, kept at PRX+0x400140) for every resource it
// creates (slot 0, onCreate(this, res, name)) and right before it destroys one (slot 1,
// onDestroy(this, res)). The observer installed by native_rc2_observer.cpp feeds these calls into
// NativeResources, which the GPU thread reads:
//  - the resource table: RC2 object -> {kind, GPU address, size, format, ...};
//  - the upload-page set: GPU ranges of "Rc2::UploadBufferPage" buffers. A read-only bind whose
//    range lies inside one of them is copied into the stream ring and bound from there, so those
//    guest pages are never tracked, protected or turned into cached buffers.
//
// This file depends only on common/types.h and the standard library, so native/tests can build it
// on its own. Layout notes: native/STAGE2_RESOURCES.md section 2 (C = confirmed in code).

namespace Core::NativeRc2 {

/// RC2 resource object fields (C, STAGE2_RESOURCES.md 2).
struct ResourceLayout {
    static constexpr u32 OffSize = 0x0c;      // u32, buffer size in bytes
    static constexpr u32 OffMips = 0x16;      // u8
    static constexpr u32 OffStride = 0x18;    // u32
    static constexpr u32 OffBindFlags = 0x1c; // u16
    static constexpr u32 OffFormat = 0x1e;    // u8
    static constexpr u32 OffHeapKind = 0x1f;  // u8
    static constexpr u32 OffDimension = 0x20; // u32, 1 = buffer
    static constexpr u32 OffArraySize = 0x29; // u8
    static constexpr u32 OffQueue = 0xd8;     // owning queue
    static constexpr u32 OffBufferGpu = 0x108;
    static constexpr u32 OffTextureGpu = 0x120;
    static constexpr u32 MinObjectSize = 0x128;
};

/// Name the PRX gives its constant upload pages (allocPage 0x13750, C).
inline constexpr std::string_view UploadPageName = "Rc2::UploadBufferPage";

/// Buffers at least this large keep their name, so a hot address can be traced to its creator.
inline constexpr u64 NamedBufferMinSize = 1_MB;

/// Largest single range the ring path copies. Op 35 ranges are at most 0xfffc bytes (C); anything
/// bigger takes the old path.
inline constexpr u64 RingCopyMaxSize = 1_MB;

enum class ResourceKind : u8 { Unknown, Buffer, Texture };

struct ResourceInfo {
    u64 object = 0;
    u64 gpu_address = 0;
    u64 size = 0; // buffers only; 0 for textures
    u32 dimension = 0;
    u16 bind_flags = 0;
    u8 format = 0;
    u8 heap_kind = 0;
    u8 mips = 0;
    ResourceKind kind = ResourceKind::Unknown;
    bool upload_page = false;
    std::string name; // kept for upload pages and buffers >= NamedBufferMinSize
};

/// Reads an RC2 resource object as the PRX left it at onCreate. `object` must point at a live
/// object of at least ResourceLayout::MinObjectSize bytes. `name` may be null.
ResourceInfo ReadResource(const u8* object, const char* name);

/// GPU ranges of the PRX's upload pages. Writers: observer threads. Reader: the GPU/bind thread,
/// once per buffer bind, so Contains() first checks an atomic count and takes a shared lock only
/// when pages are known.
class UploadPageSet {
public:
    /// Adds [begin, end) for `object`. A second Add for the same object replaces its range.
    void Add(u64 object, u64 begin, u64 end);
    /// Removes the range of `object`. Returns false if it was not present.
    bool Remove(u64 object);
    /// True when [addr, addr + size) lies entirely inside one page.
    [[nodiscard]] bool Contains(u64 addr, u64 size) const;
    [[nodiscard]] u32 Count() const noexcept {
        return count.load(std::memory_order_acquire);
    }

private:
    struct Range {
        u64 end;
        u64 object;
    };
    mutable std::shared_mutex lock;
    std::map<u64, Range> by_begin;
    std::unordered_map<u64, u64> begin_of;
    std::atomic<u32> count{0};
};

/// The table of live RC2 resources, fed by the observer.
class ResourceTable {
public:
    /// Inserts or replaces `info.object`. Bumps the generation.
    void OnCreate(ResourceInfo info);
    /// Removes `object`. Bumps the generation. Returns false if it was not present.
    bool OnDestroy(u64 object);
    [[nodiscard]] std::optional<ResourceInfo> Find(u64 object) const;
    /// The named buffer (>= NamedBufferMinSize) whose range holds `addr`, if any.
    [[nodiscard]] std::optional<ResourceInfo> FindNamedBuffer(u64 addr) const;
    [[nodiscard]] u64 Generation() const noexcept {
        return generation.load(std::memory_order_acquire);
    }
    [[nodiscard]] size_t Size() const;

    /// Named buffers whose GPU address was 0 at onCreate: calls `read(object)` (under the lock
    /// OnDestroy takes, so the object is alive) and files those that now have one.
    template <typename ReadFn>
    void RefreshUnaddressed(ReadFn&& read) {
        std::unique_lock guard{lock};
        for (auto it = unaddressed.begin(); it != unaddressed.end();) {
            const u64 gpu = read(*it);
            const auto obj = objects.find(*it);
            if (obj == objects.end()) {
                it = unaddressed.erase(it);
            } else if (gpu != 0) {
                obj->second.gpu_address = gpu;
                named_buffers[gpu] = *it;
                it = unaddressed.erase(it);
            } else {
                ++it;
            }
        }
    }
    [[nodiscard]] size_t UnaddressedCount() const;

private:
    mutable std::shared_mutex lock;
    std::unordered_map<u64, ResourceInfo> objects;
    std::map<u64, u64> named_buffers; // gpu begin -> object
    std::vector<u64> unaddressed;     // named buffers created with GPU address 0
    std::atomic<u64> generation{0};
};

/// Upload pages whose GPU address was 0 at onCreate (the PRX maps after the observer call on some
/// paths). They are promoted by Promote() on the GPU thread, under the same lock onDestroy takes,
/// so the object cannot be destroyed while it is read.
class PendingPages {
public:
    void Add(u64 object);
    bool Remove(u64 object);
    /// Calls `read(object)` for each pending page; a non-empty result moves the page to `pages`.
    template <typename ReadFn>
    void Promote(UploadPageSet& pages, ReadFn&& read) {
        if (count.load(std::memory_order_acquire) == 0) {
            return;
        }
        std::scoped_lock guard{lock};
        for (auto it = objects.begin(); it != objects.end();) {
            const auto [begin, end] = read(*it);
            if (begin != 0 && end > begin) {
                pages.Add(*it, begin, end);
                it = objects.erase(it);
            } else {
                ++it;
            }
        }
        count.store(static_cast<u32>(objects.size()), std::memory_order_release);
    }
    [[nodiscard]] u32 Count() const noexcept {
        return count.load(std::memory_order_acquire);
    }

private:
    std::mutex lock;
    std::vector<u64> objects;
    std::atomic<u32> count{0};
};

struct NativeResources {
    ResourceTable table;
    UploadPageSet pages;
    PendingPages pending;
    std::atomic<u64> creates{0};
    std::atomic<u64> destroys{0};
    std::atomic<u64> ring_copies{0};
    std::atomic<u64> ring_bytes{0};

    /// Observer slot 0 body: records the resource and, for upload pages, its range.
    void HandleCreate(const u8* object, const char* name);
    /// Observer slot 1 body.
    void HandleDestroy(u64 object);
    /// GPU thread: moves pending upload pages whose GPU address is now set into `pages`.
    void PromotePending();
    /// The named buffer (>= NamedBufferMinSize) holding `addr`, re-reading buffers that had no
    /// GPU address at onCreate if the first lookup misses.
    std::optional<ResourceInfo> NamedBufferAt(u64 addr);
};

/// The process-wide instance.
NativeResources& Resources();

/// NHLPORT_STAGE2_ALLOC=1 turns the Stage 2 allocator on. Test switch only: once the laptop has
/// A/B'd it, the default flips to on and the switch goes away (Khat: full native, no switches
/// except for testing). Read once.
bool Stage2Enabled();

} // namespace Core::NativeRc2

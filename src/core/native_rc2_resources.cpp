// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "core/native_rc2_resources.h"

namespace Core::NativeRc2 {

namespace {

template <typename T>
T Rd(const u8* base, u32 offset) {
    T value;
    std::memcpy(&value, base + offset, sizeof(T));
    return value;
}

/// Names come from the eboot's or the PRX's string tables; never read more than this.
constexpr size_t MaxNameLength = 128;

std::string CopyName(const char* name) {
    if (!name) {
        return {};
    }
    const void* nul = std::memchr(name, 0, MaxNameLength);
    const size_t length =
        nul ? static_cast<size_t>(static_cast<const char*>(nul) - name) : MaxNameLength;
    return std::string(name, length);
}

bool IsUploadPageName(const char* name) {
    if (!name) {
        return false;
    }
    return std::strncmp(name, UploadPageName.data(), UploadPageName.size() + 1) == 0;
}

} // Anonymous namespace

ResourceInfo ReadResource(const u8* object, const char* name) {
    ResourceInfo info{};
    info.object = reinterpret_cast<u64>(object);
    info.dimension = Rd<u32>(object, ResourceLayout::OffDimension);
    info.bind_flags = Rd<u16>(object, ResourceLayout::OffBindFlags);
    info.format = Rd<u8>(object, ResourceLayout::OffFormat);
    info.heap_kind = Rd<u8>(object, ResourceLayout::OffHeapKind);
    info.mips = Rd<u8>(object, ResourceLayout::OffMips);
    if (info.dimension == 1) {
        info.kind = ResourceKind::Buffer;
        info.size = Rd<u32>(object, ResourceLayout::OffSize);
        info.gpu_address = Rd<u64>(object, ResourceLayout::OffBufferGpu);
        info.upload_page = IsUploadPageName(name);
        if (info.upload_page || info.size >= NamedBufferMinSize) {
            info.name = CopyName(name);
        }
    } else if (info.dimension != 0) {
        info.kind = ResourceKind::Texture;
        info.gpu_address = Rd<u64>(object, ResourceLayout::OffTextureGpu);
    }
    return info;
}

// --- UploadPageSet ---------------------------------------------------------------------------

void UploadPageSet::Add(u64 object, u64 begin, u64 end) {
    if (end <= begin) {
        return;
    }
    std::unique_lock guard{lock};
    if (const auto it = begin_of.find(object); it != begin_of.end()) {
        by_begin.erase(it->second);
        begin_of.erase(it);
    }
    // A range that starts where an old one started replaces it (the old page was destroyed
    // without an onDestroy, e.g. before the observer was installed).
    if (const auto old = by_begin.find(begin); old != by_begin.end()) {
        begin_of.erase(old->second.object);
        by_begin.erase(old);
    }
    by_begin.emplace(begin, Range{end, object});
    begin_of.emplace(object, begin);
    count.store(static_cast<u32>(by_begin.size()), std::memory_order_release);
}

bool UploadPageSet::Remove(u64 object) {
    std::unique_lock guard{lock};
    const auto it = begin_of.find(object);
    if (it == begin_of.end()) {
        return false;
    }
    by_begin.erase(it->second);
    begin_of.erase(it);
    count.store(static_cast<u32>(by_begin.size()), std::memory_order_release);
    return true;
}

bool UploadPageSet::Contains(u64 addr, u64 size) const {
    if (count.load(std::memory_order_acquire) == 0 || size == 0 || addr + size < addr) {
        return false;
    }
    std::shared_lock guard{lock};
    auto it = by_begin.upper_bound(addr);
    if (it == by_begin.begin()) {
        return false;
    }
    --it;
    return addr >= it->first && addr + size <= it->second.end;
}

// --- ResourceTable ---------------------------------------------------------------------------

void ResourceTable::OnCreate(ResourceInfo info) {
    std::unique_lock guard{lock};
    const u64 object = info.object;
    if (const auto it = objects.find(object); it != objects.end()) {
        // The PRX reuses the allocation of a destroyed object; drop the stale entry.
        if (!it->second.name.empty() && it->second.kind == ResourceKind::Buffer) {
            named_buffers.erase(it->second.gpu_address);
        }
        objects.erase(it);
    }
    std::erase(unaddressed, object);
    if (info.kind == ResourceKind::Buffer && info.size >= NamedBufferMinSize) {
        if (info.gpu_address != 0) {
            named_buffers[info.gpu_address] = object;
        } else {
            unaddressed.push_back(object);
        }
    }
    objects.emplace(object, std::move(info));
    generation.fetch_add(1, std::memory_order_acq_rel);
}

bool ResourceTable::OnDestroy(u64 object) {
    std::unique_lock guard{lock};
    const auto it = objects.find(object);
    if (it == objects.end()) {
        return false;
    }
    std::erase(unaddressed, object);
    if (it->second.kind == ResourceKind::Buffer) {
        const auto named = named_buffers.find(it->second.gpu_address);
        if (named != named_buffers.end() && named->second == object) {
            named_buffers.erase(named);
        }
    }
    objects.erase(it);
    generation.fetch_add(1, std::memory_order_acq_rel);
    return true;
}

std::optional<ResourceInfo> ResourceTable::Find(u64 object) const {
    std::shared_lock guard{lock};
    const auto it = objects.find(object);
    if (it == objects.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::optional<ResourceInfo> ResourceTable::FindNamedBuffer(u64 addr) const {
    std::shared_lock guard{lock};
    auto it = named_buffers.upper_bound(addr);
    if (it == named_buffers.begin()) {
        return std::nullopt;
    }
    --it;
    const auto obj = objects.find(it->second);
    if (obj == objects.end() || addr >= it->first + obj->second.size) {
        return std::nullopt;
    }
    return obj->second;
}

size_t ResourceTable::Size() const {
    std::shared_lock guard{lock};
    return objects.size();
}

size_t ResourceTable::UnaddressedCount() const {
    std::shared_lock guard{lock};
    return unaddressed.size();
}

// --- PendingPages ----------------------------------------------------------------------------

void PendingPages::Add(u64 object) {
    std::scoped_lock guard{lock};
    if (std::find(objects.begin(), objects.end(), object) == objects.end()) {
        objects.push_back(object);
    }
    count.store(static_cast<u32>(objects.size()), std::memory_order_release);
}

bool PendingPages::Remove(u64 object) {
    if (count.load(std::memory_order_acquire) == 0) {
        return false;
    }
    std::scoped_lock guard{lock};
    const auto it = std::find(objects.begin(), objects.end(), object);
    if (it == objects.end()) {
        return false;
    }
    objects.erase(it);
    count.store(static_cast<u32>(objects.size()), std::memory_order_release);
    return true;
}

// --- NativeResources -------------------------------------------------------------------------

void NativeResources::HandleCreate(const u8* object, const char* name) {
    if (!object) {
        return;
    }
    creates.fetch_add(1, std::memory_order_relaxed);
    ResourceInfo info = ReadResource(object, name);
    if (info.upload_page) {
        if (info.gpu_address != 0 && info.size != 0) {
            pages.Add(info.object, info.gpu_address, info.gpu_address + info.size);
        } else {
            pending.Add(info.object);
        }
    }
    table.OnCreate(std::move(info));
}

void NativeResources::HandleDestroy(u64 object) {
    if (!object) {
        return;
    }
    destroys.fetch_add(1, std::memory_order_relaxed);
    // Pending first: Remove() takes the lock Promote() reads the object under, so once it returns
    // nobody reads the object again and the PRX may run its destructor.
    pending.Remove(object);
    pages.Remove(object);
    table.OnDestroy(object);
}

void NativeResources::PromotePending() {
    pending.Promote(pages, [](u64 object) -> std::pair<u64, u64> {
        const u8* p = reinterpret_cast<const u8*>(object);
        const u64 gpu = Rd<u64>(p, ResourceLayout::OffBufferGpu);
        const u64 size = Rd<u32>(p, ResourceLayout::OffSize);
        return {gpu, gpu + size};
    });
}

std::optional<ResourceInfo> NativeResources::NamedBufferAt(u64 addr) {
    if (auto info = table.FindNamedBuffer(addr)) {
        return info;
    }
    if (table.UnaddressedCount() == 0) {
        return std::nullopt;
    }
    table.RefreshUnaddressed([](u64 object) {
        return Rd<u64>(reinterpret_cast<const u8*>(object), ResourceLayout::OffBufferGpu);
    });
    return table.FindNamedBuffer(addr);
}

NativeResources& Resources() {
    static NativeResources instance;
    return instance;
}

bool Stage2Enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("NHLPORT_STAGE2_ALLOC");
        return !value || std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

} // namespace Core::NativeRc2

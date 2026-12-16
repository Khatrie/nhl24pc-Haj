// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native table, 0b phase 1): the translated descriptor slots of native IR draws, keyed
// by what the slot holds (the T# or S# words and what the shader declares for them), so a slot
// is translated once and draws only read it. Translation (the list step) is the only part that
// looks up the texture cache; an entry is checked in full once per epoch.

#pragma once

#include <array>
#include <bit>
#include <deque>
#include <boost/container/small_vector.hpp>
#include <tsl/robin_map.h>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

struct NativeImageKey {
    std::array<u64, 4> tsharp{};
    u64 declaration{}; ///< the shader's is_depth/is_written/is_array/is_r128/mip mode
    bool operator==(const NativeImageKey&) const = default;
};

struct NativeSamplerKey {
    std::array<u64, 2> ssharp{};
    u64 declaration{}; ///< is_depth and the border colour base
    bool operator==(const NativeSamplerKey&) const = default;
};

struct NativeKeyHash {
    static u64 Mix(u64 h, u64 value) {
        h = (h ^ value) * 0x9E3779B97F4A7C15ULL;
        return h ^ (h >> 29);
    }
    size_t operator()(const NativeImageKey& k) const noexcept {
        return Mix(Mix(Mix(Mix(k.declaration, k.tsharp[0]), k.tsharp[1]), k.tsharp[2]),
                   k.tsharp[3]);
    }
    size_t operator()(const NativeSamplerKey& k) const noexcept {
        return Mix(Mix(k.declaration, k.ssharp[0]), k.ssharp[1]);
    }
};

/// One image descriptor of a translated T# slot.
struct NativeImage {
    VideoCore::ImageId requested;  ///< what the lookup returned
    VideoCore::ImageId id;         ///< what is bound: `requested` or its depth image
    VideoCore::ImageId depth_link; ///< the depth image `requested` pointed at
    VAddr guest_begin{};
    VAddr guest_end{};
    u64 uid{};
    const void* backing{};
    vk::ImageView view;
    VideoCore::SubresourceRange range;
};

struct NativeImageSlot {
    u64 epoch{};      ///< trusted without a full check while this is the current one
    u64 generation{}; ///< image set generation the images were last checked at
    bool reusable{};  ///< may be checked and kept in a later epoch
    /// Empty for a T# that binds nothing.
    boost::container::small_vector<NativeImage, 1> images;
};

struct NativeSamplerSlot {
    u64 epoch{};
    vk::Sampler sampler;
};

class NativeTable {
public:
    struct Stats {
        u64 lookups{};
        u64 hits{};        ///< trusted in the current epoch
        u64 revalidated{}; ///< checked in full and kept
        u64 misses{};      ///< translated
        u64 sampler_lookups{};
        u64 sampler_misses{};
    } stats;

    /// Starts a new list: everything is checked again on first use.
    void BeginList() {
        ++epoch;
        if (image_slots.size() > MaxSlots) {
            image_index.clear();
            image_slots.clear();
        }
        if (sampler_slots.size() > MaxSlots) {
            sampler_index.clear();
            sampler_slots.clear();
        }
    }

    /// The epoch for this scheduler tick (which keeps the images' last use current) and image
    /// set generation.
    u64 Epoch(u64 tick, u64 generation) {
        if (tick != last_tick || generation != last_generation) {
            last_tick = tick;
            last_generation = generation;
            ++epoch;
        }
        return epoch;
    }

    /// Slots stay where they are until the next BeginList.
    NativeImageSlot& Image(const NativeImageKey& key) {
        const auto [it, inserted] =
            image_index.try_emplace(key, static_cast<u32>(image_slots.size()));
        if (inserted) {
            image_slots.emplace_back();
        }
        return image_slots[it->second];
    }

    NativeSamplerSlot& Sampler(const NativeSamplerKey& key) {
        const auto [it, inserted] =
            sampler_index.try_emplace(key, static_cast<u32>(sampler_slots.size()));
        if (inserted) {
            sampler_slots.emplace_back();
        }
        return sampler_slots[it->second];
    }

private:
    static constexpr size_t MaxSlots = 8192;

    tsl::robin_map<NativeImageKey, u32, NativeKeyHash> image_index;
    tsl::robin_map<NativeSamplerKey, u32, NativeKeyHash> sampler_index;
    std::deque<NativeImageSlot> image_slots;
    std::deque<NativeSamplerSlot> sampler_slots;
    u64 epoch{1};
    u64 last_tick{};
    u64 last_generation{};
};

} // namespace Vulkan

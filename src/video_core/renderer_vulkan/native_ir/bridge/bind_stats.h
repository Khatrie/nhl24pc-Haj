// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (NHLPORT_RC2_BIND_STATS=1): measures on real frames whether the RC2 identity of a draw
// (pipeline and descriptor table contents) predicts the sharps it binds (native/CLOUD_ANSWERS.md
// Q27). One CSV row per frame in log/nhl24_rc2_bind.csv; in the log, the resource meta header of
// each pipeline once and about every 10 s the passes of the heaviest frame.
// One thread only: the one that translates the lists.
//
// A table's identity is what it holds: for op 36 a hash of the whole table in the heap page (the
// handle carries its slot count in bits 25-40), for op 37 the table object. Op 36 handles
// themselves are per-list offsets, so anything keyed on them is named within_list.

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <string>
#include <vector>
#include <fmt/format.h>
#include <tsl/robin_map.h>
#include <tsl/robin_set.h>
#include <xxhash.h>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/memory.h"
#include "video_core/renderer_vulkan/native_ir/ir_format.h"
#include "video_core/renderer_vulkan/native_ir/native_backend.h"

namespace Vulkan::NativeIr {

/// Hashes of the sharps one draw bound.
struct SharpHashes {
    u64 all = 0;      ///< T#, V# and S#
    u64 textures = 0; ///< T# and S#
    u64 images = 0;   ///< T#
};

class BindStats {
public:
    BindStats()
        : csv{Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "nhl24_rc2_bind.csv",
              std::ios::trunc} {
        csv << "frame,flip,draws,passes,lists,pipeline_changes,content_set_changes,"
               "content_same_as_previous,"
               "keys,ambiguous_ts,ambiguous_all,reused_pct,reused_same_ts_pct,"
               "keys_with_constants,const_ambiguous_ts,const_ambiguous_all,const_reused_pct,"
               "const_reused_same_all_pct,"
               "distinct_t_sets,t_slots,t_slots_reused,s_slots,s_slots_reused,"
               "within_list_handle_changes,within_list_same_as_previous,within_list_handle_keys,"
               "within_list_handle_ambiguous_ts,"
               "bad_tables,a_offset_outside_table\n";
    }

    void Pipeline(u64 pipeline) {
        Meta(pipeline);
    }

    void Draw(const DrawIdentity& id, const SharpHashes& sharps,
              const std::vector<u64>& image_slots, const std::vector<u64>& sampler_slots) {
        if (id.list_serial != list_serial) {
            list_serial = id.list_serial;
            table_hashes.clear();
            list_drawn = false;
        }
        // Slots the pipeline's resource program never reads are stale state from earlier draws.
        const PipelineMeta& meta = Meta(id.pipeline);
        Slots content{id.pipeline, {}};
        Slots constants{id.pipeline, {}};
        Slots handles{id.pipeline, {}};
        for (u32 i = 0; i < MaxBindRanges; ++i) {
            if (!(meta.used & (1u << i))) {
                continue;
            }
            switch (id.kinds[i]) {
            case SlotKind::Constants:
                constants.values[i] = id.values[i];
                break;
            case SlotKind::LocalTable:
                content.values[i] = TableHash(id.addresses[i], id.values[i]);
                handles.values[i] = id.values[i];
                break;
            case SlotKind::PermTable:
                content.values[i] = id.values[i];
                handles.values[i] = id.values[i];
                break;
            }
        }
        for (const auto& [slot, offset] : meta.pointers) {
            if (id.kinds[slot] == SlotKind::LocalTable) {
                outside_table += offset >= TableBytes(id.values[slot]);
            }
        }

        const u64 set = XXH3_64bits(content.values.data(), sizeof(content.values));
        const u64 key = XXH3_64bits(&content, sizeof(content));
        const u64 const_key = XXH3_64bits_withSeed(&constants, sizeof(constants), key);
        const u64 handle_set = XXH3_64bits(handles.values.data(), sizeof(handles.values));
        const u64 handle_key = XXH3_64bits_withSeed(&handles, sizeof(handles), list_serial);

        if (draws != 0) {
            pipeline_changes += id.pipeline != last_pipeline;
            set_changes += set != last_set;
            same_as_previous += key == last_key;
        }
        if (list_drawn) {
            handle_changes += handle_set != last_handle_set;
            handle_same += handle_key == last_handle_key;
        } else {
            list_drawn = true;
            ++lists;
        }
        last_pipeline = id.pipeline;
        last_set = set;
        last_key = key;
        last_handle_set = handle_set;
        last_handle_key = handle_key;
        ++draws;

        Add(keys, key, sharps);
        Add(const_keys, const_key, sharps);
        Add(handle_keys, handle_key, sharps);
        image_sets.insert(sharps.images);
        images.insert(image_slots.begin(), image_slots.end());
        samplers.insert(sampler_slots.begin(), sampler_slots.end());

        if (passes.empty() || id.pass_serial != pass_serial) {
            pass_serial = id.pass_serial;
            passes.push_back({id.color, id.color_count, id.depth, id.width, id.height, 0, 0});
            pass_keys.clear();
        }
        ++passes.back().draws;
        passes.back().keys += pass_keys.insert(key).second;
    }

    void EndFrame(u32 flip) {
        ++frame;
        if (draws != 0) {
            WriteRow(flip);
        }
        if (draws > heavy_draws) {
            heavy_draws = draws;
            heavy_frame = frame;
            heavy_passes = passes;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - window_start >= std::chrono::seconds{10}) {
            window_start = now;
            LogHeaviest();
        }
        prev_keys.swap(keys);
        prev_const_keys.swap(const_keys);
        prev_images.swap(images);
        prev_samplers.swap(samplers);
        keys.clear();
        const_keys.clear();
        handle_keys.clear();
        images.clear();
        samplers.clear();
        image_sets.clear();
        passes.clear();
        list_drawn = false;
        draws = lists = pipeline_changes = set_changes = same_as_previous = 0;
        handle_changes = handle_same = bad_tables = outside_table = 0;
    }

private:
    /// Hashed as a whole: no padding.
    struct Slots {
        u64 pipeline;
        std::array<u64, MaxBindRanges> values;
    };

    struct Key {
        u64 all;
        u64 textures;
        bool many_all;
        bool many_textures;
    };
    using Keys = tsl::robin_map<u64, Key>;

    struct PipelineMeta {
        u32 used = ~0u;                            ///< root slots the program reads
        std::vector<std::pair<u32, u64>> pointers; ///< A records: slot, byte offset
    };

    struct PassInfo {
        std::array<vk::Format, 8> color;
        u32 color_count;
        vk::Format depth;
        u32 width;
        u32 height;
        u32 draws;
        u32 keys;
    };

    struct Compared {
        u64 ambiguous_ts = 0;
        u64 ambiguous_all = 0;
        u64 reused = 0;
        u64 same_ts = 0;
        u64 same_all = 0;
    };

    /// Bytes of an op 36 table: 32 per slot in heap 0 (handle bit 0), 16 in heap 1.
    static u64 TableBytes(u64 handle) {
        return ((handle >> 25) & 0xffff) * ((handle & 1) ? 16 : 32);
    }

    /// Hash of a table's contents, remembered for the rest of its list.
    u64 TableHash(u64 address, u64 handle) {
        const u64 bytes = TableBytes(handle);
        const auto [it, inserted] = table_hashes.try_emplace(address ^ (bytes << 44), 0);
        if (inserted) {
            constexpr u64 MaxTableBytes = 64_KB;
            table_bytes.clear();
            if (address && bytes <= MaxTableBytes) {
                // Unbacked pages read as zero, so a wrong address or count cannot fault.
                table_bytes.resize(bytes);
                Core::Memory::Instance()->CopySparseMemory(address, table_bytes.data(), bytes);
            }
            if (std::ranges::all_of(table_bytes, [](u8 b) { return b == 0; })) {
                ++bad_tables;
                it.value() = handle;
            } else {
                it.value() = XXH3_64bits(table_bytes.data(), bytes);
            }
        }
        return it->second;
    }

    static void Add(Keys& map, u64 key, const SharpHashes& sharps) {
        const auto [it, inserted] =
            map.try_emplace(key, Key{sharps.all, sharps.textures, false, false});
        if (!inserted) {
            Key& k = it.value();
            k.many_all |= k.all != sharps.all;
            k.many_textures |= k.textures != sharps.textures;
        }
    }

    static Compared Compare(const Keys& map, const Keys& previous) {
        Compared c{};
        for (const auto& [key, k] : map) {
            c.ambiguous_ts += k.many_textures;
            c.ambiguous_all += k.many_all;
            if (const auto it = previous.find(key); it != previous.end()) {
                const Key& p = it->second;
                ++c.reused;
                c.same_ts += !k.many_textures && !p.many_textures && k.textures == p.textures;
                c.same_all += !k.many_all && !p.many_all && k.all == p.all;
            }
        }
        return c;
    }

    static u64 CountShared(const tsl::robin_set<u64>& now, const tsl::robin_set<u64>& previous) {
        u64 shared = 0;
        for (const u64 v : now) {
            shared += previous.contains(v);
        }
        return shared;
    }

    /// Reads the pipeline's ApplyResourceMeta program the first time it is seen.
    const PipelineMeta& Meta(u64 pipeline) {
        const auto [it, inserted] = pipelines.try_emplace(pipeline, PipelineMeta{});
        ResourceMetaProgram p{};
        if (!inserted || !pipeline) {
            return it->second;
        }
        if (!DecodeResourceMeta(pipeline, p)) {
            LOG_INFO(Render_Vulkan, "RC2 bind stats: pipeline {:#x} has no resource meta",
                     pipeline);
            return it->second;
        }
        LOG_INFO(
            Render_Vulkan,
            "RC2 bind stats: pipeline {:#x} meta template {} A {} B {} C {} D {} E {} total {}",
            pipeline, p.template_dwords, p.range_patches, p.table_patches, p.cb_sharps,
            p.desc_copies, p.fixed_descs, p.total_dwords);
        PipelineMeta& meta = it.value();
        meta.used = 0;
        for (u32 i = 0; i < p.range_patches; ++i) {
            const u32 at = RdGuest<u8>(p.RangePatches(), i);
            const u64 q = at + 1 < p.template_dwords ? RdGuest<u64>(p.Template(), 4 * at) : u64{0};
            const u32 slot = q & 0xff;
            if (slot < MaxBindRanges) {
                meta.used |= 1u << slot;
                meta.pointers.emplace_back(slot, q >> 8);
            }
        }
        for (u32 i = 0; i < p.cb_sharps; ++i) {
            const u32 slot = RdGuest<u8>(p.CbSharps(), 4 * i + 2);
            if (slot < MaxBindRanges) {
                meta.used |= 1u << slot;
            }
        }
        return meta;
    }

    static double Percent(u64 part, u64 whole) {
        return whole ? 100.0 * static_cast<double>(part) / static_cast<double>(whole) : 0.0;
    }

    void WriteRow(u32 flip) {
        const Compared main = Compare(keys, prev_keys);
        const Compared with_constants = Compare(const_keys, prev_const_keys);
        // Handle keys include the list, so there is nothing to compare across frames.
        const Compared within = Compare(handle_keys, Keys{});
        // The "same" columns are shares of the reused keys.
        csv << fmt::format("{},{},{},{},{},{},{},{},", frame, flip, draws, passes.size(), lists,
                           pipeline_changes, set_changes, same_as_previous)
            << fmt::format("{},{},{},{:.1f},{:.1f},", keys.size(), main.ambiguous_ts,
                           main.ambiguous_all, Percent(main.reused, keys.size()),
                           Percent(main.same_ts, main.reused))
            << fmt::format("{},{},{},{:.1f},{:.1f},", const_keys.size(),
                           with_constants.ambiguous_ts, with_constants.ambiguous_all,
                           Percent(with_constants.reused, const_keys.size()),
                           Percent(with_constants.same_all, with_constants.reused))
            << fmt::format("{},{},{},{},{},", image_sets.size(), images.size(),
                           CountShared(images, prev_images), samplers.size(),
                           CountShared(samplers, prev_samplers))
            << fmt::format("{},{},{},{},{},{}\n", handle_changes, handle_same, handle_keys.size(),
                           within.ambiguous_ts, bad_tables, outside_table);
        if (frame % 60 == 0) {
            csv.flush();
        }
    }

    void LogHeaviest() {
        if (heavy_draws == 0) {
            return;
        }
        LOG_INFO(Render_Vulkan, "RC2 bind stats: heaviest frame {} has {} draws in {} passes",
                 heavy_frame, heavy_draws, heavy_passes.size());
        for (size_t i = 0; i < heavy_passes.size(); ++i) {
            const PassInfo& pass = heavy_passes[i];
            std::string formats;
            for (u32 c = 0; c < std::min<u32>(pass.color_count, 8); ++c) {
                formats += vk::to_string(pass.color[c]) + " ";
            }
            LOG_INFO(Render_Vulkan,
                     "RC2 bind stats: pass {} {}x{} color [ {}] depth {}: {} draws, {} keys", i,
                     pass.width, pass.height, formats, vk::to_string(pass.depth), pass.draws,
                     pass.keys);
        }
        heavy_draws = 0;
        csv.flush();
    }

    std::ofstream csv;
    u64 frame = 0;
    u64 draws = 0;
    u64 lists = 0;
    u64 pipeline_changes = 0;
    u64 set_changes = 0;
    u64 same_as_previous = 0;
    u64 handle_changes = 0;
    u64 handle_same = 0;
    u64 bad_tables = 0;
    u64 outside_table = 0;
    u64 list_serial = 0;
    bool list_drawn = false;
    u64 last_pipeline = 0;
    u64 last_set = 0;
    u64 last_key = 0;
    u64 last_handle_set = 0;
    u64 last_handle_key = 0;
    Keys keys;
    Keys prev_keys;
    Keys const_keys;
    Keys prev_const_keys;
    Keys handle_keys;
    tsl::robin_set<u64> image_sets;
    tsl::robin_set<u64> images;
    tsl::robin_set<u64> prev_images;
    tsl::robin_set<u64> samplers;
    tsl::robin_set<u64> prev_samplers;
    tsl::robin_set<u64> pass_keys;
    tsl::robin_map<u64, u64> table_hashes; ///< of the current list
    std::vector<u8> table_bytes;
    tsl::robin_map<u64, PipelineMeta> pipelines;
    u64 pass_serial = 0;
    std::vector<PassInfo> passes;
    std::vector<PassInfo> heavy_passes;
    u64 heavy_draws = 0;
    u64 heavy_frame = 0;
    std::chrono::steady_clock::time_point window_start = std::chrono::steady_clock::now();
};

} // namespace Vulkan::NativeIr

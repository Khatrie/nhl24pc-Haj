// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (NHLPORT_PASS_CENSUS=1, also on with the bind stats): where the draws of a frame come
// from. log/nhl24_pass_census.csv gets one row per pass for every frame of 2000 draws or more and
// every 300th frame; the log gets the passes of the heaviest frame about every 10 s.
//
// A pass is a run of draws into one set of attachments: consecutive BeginRenderPass records with
// the same ones and no clear are one pass (`begins` counts them). `repeat_draws` compares draw
// arguments, index binding and ordered vertex descriptors against earlier passes, not buffer
// contents, shader behavior, or instance data bound outside the vertex table.
//
// One thread only: the one that translates the lists.

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <optional>
#include <string>
#include <vector>
#include <fmt/format.h>
#include <tsl/robin_map.h>
#include <tsl/robin_set.h>
#include <xxhash.h>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "video_core/renderer_vulkan/native_ir/native_backend.h"

namespace Vulkan::NativeIr {

class PassCensus {
public:
    PassCensus()
        : csv{Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "nhl24_pass_census.csv",
              std::ios::trunc} {
        csv << "frame,flip,frame_draws,pass,begins,width,height,samples,color_formats,color_"
               "samples,"
               "depth_format,depth_samples,clear_color_mask,clear_depth,clear_stencil,draws,"
               "indexed,instanced,"
               "instances,pipelines,index_buffers,vertex_addresses,unkeyed_draws,geometries,"
               "repeat_draws,"
               "repeat_from,repeat_from_draws,repeat_first_pass_counts,layers,color_views,"
               "depth_view,first_pipeline\n";
        if (!csv) {
            LOG_WARNING(Render_Vulkan, "pass census: could not open nhl24_pass_census.csv");
        }
    }

    void Begin(const CensusPass& pass) {
        open_pass = pass;
        const bool clears = pass.clear_color_mask != 0 || pass.clear_depth || pass.clear_stencil;
        if (!rows.empty() && !clears && SameTargets(rows.back().pass, pass)) {
            ++rows.back().begins;
            return;
        }
        Finish();
        rows.push_back({.pass = pass});
    }

    void EndPass() {
        open_pass.reset();
    }

    void Draw(const CensusDraw& draw) {
        if (!open_pass) {
            return;
        }
        if (rows.empty()) {
            CensusPass carried = *open_pass;
            carried.clear_color_mask = 0;
            carried.clear_depth = false;
            carried.clear_stencil = false;
            rows.push_back({.pass = carried, .begins = 0});
        }
        Row& row = rows.back();
        const u32 index = static_cast<u32>(rows.size() - 1);
        if (row.draws == 0) {
            row.first_pipeline = draw.pipeline;
        }
        ++row.draws;
        row.indexed += draw.indexed;
        row.instanced += draw.instances > 1;
        row.instances += draw.instances;
        pipelines.insert(draw.pipeline);
        if (draw.indexed) {
            index_buffers.insert(draw.index_address);
        }
        bool has_vertex_address = false;
        for (const u64 address : draw.vertex_addresses) {
            if (address) {
                has_vertex_address = true;
                vertex_buffers.insert(address);
            }
        }
        if ((!has_vertex_address && !draw.index_address) || draw.count == 0) {
            ++row.unkeyed_draws;
            return;
        }
        const Geometry geometry{
            draw.index_address, draw.vertex_table_hash, u64{draw.first} << 32 | draw.count,
            u64{static_cast<u32>(draw.base_vertex)} << 32 | draw.instances,
            u64{draw.first_instance} << 32 | u64{draw.index_bits} << 8 | draw.primitive,
        };
        geometries.insert(geometry);
        const auto [it, inserted] = first_pass.try_emplace(geometry, index);
        if (!inserted && it->second != index) {
            ++row.repeat_draws;
            ++repeat_sources[it->second];
        }
    }

    void EndFrame(u64 flip) {
        ++frame;
        Finish();
        u64 draws = 0;
        for (const Row& row : rows) {
            draws += row.draws;
        }
        if (draws >= HeavyDraws || flip % SampleFrames == 0) {
            for (size_t i = 0; i < rows.size(); ++i) {
                Write(flip, draws, i, rows[i]);
            }
            csv.flush();
        }
        if (draws > heaviest_draws) {
            heaviest_draws = draws;
            heaviest_frame = frame;
            heaviest = rows;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - window_start >= std::chrono::seconds{10}) {
            window_start = now;
            LogHeaviest();
        }
        rows.clear();
        first_pass.clear();
    }

private:
    static constexpr u64 HeavyDraws = 2000;
    static constexpr u64 SampleFrames = 300;

    struct Row {
        CensusPass pass;
        u32 begins = 1;
        u64 draws = 0;
        u64 indexed = 0;
        u64 instanced = 0;
        u64 instances = 0;
        u64 pipelines = 0;
        u64 first_pipeline = 0;
        u64 index_buffers = 0;
        u64 vertex_buffers = 0;
        u64 unkeyed_draws = 0;
        u64 geometries = 0;
        u64 repeat_draws = 0;
        s64 repeat_from = -1;
        u64 repeat_from_draws = 0;
        std::string repeat_breakdown;
    };

    using Geometry = std::array<u64, 5>;
    struct GeometryHash {
        size_t operator()(const Geometry& geometry) const noexcept {
            return XXH3_64bits(geometry.data(), sizeof(geometry));
        }
    };

    static bool SameTargets(const CensusPass& a, const CensusPass& b) {
        return a.color_views == b.color_views && a.depth_view == b.depth_view &&
               a.color_count == b.color_count && a.width == b.width && a.height == b.height &&
               a.layers == b.layers &&
               a.color_samples == b.color_samples && a.depth_samples == b.depth_samples &&
               a.color == b.color && a.depth == b.depth;
    }

    /// Closes the counts of the last pass.
    void Finish() {
        if (rows.empty()) {
            return;
        }
        Row& row = rows.back();
        if (!pipelines.empty()) {
            row.pipelines = pipelines.size();
            row.index_buffers = index_buffers.size();
            row.vertex_buffers = vertex_buffers.size();
            row.geometries = geometries.size();
            std::vector<std::pair<u32, u64>> sorted(repeat_sources.begin(), repeat_sources.end());
            std::ranges::sort(sorted);
            for (const auto& [pass, count] : sorted) {
                fmt::format_to(std::back_inserter(row.repeat_breakdown), "{}{}:{}",
                               row.repeat_breakdown.empty() ? "" : " ", pass, count);
                if (count > row.repeat_from_draws) {
                    row.repeat_from = pass;
                    row.repeat_from_draws = count;
                }
            }
        }
        pipelines.clear();
        index_buffers.clear();
        vertex_buffers.clear();
        geometries.clear();
        repeat_sources.clear();
    }

    static std::string Colors(const CensusPass& pass) {
        std::string out;
        for (u32 i = 0; i < std::min<u32>(pass.color_count, 8); ++i) {
            out += (i ? " " : "") + vk::to_string(pass.color[i]);
        }
        return out;
    }

    void Write(u64 flip, u64 frame_draws, size_t index, const Row& row) {
        const CensusPass& p = row.pass;
        std::string samples;
        std::string views;
        for (u32 i = 0; i < p.color_count; ++i) {
            fmt::format_to(std::back_inserter(samples), "{}{}", i ? " " : "", p.color_samples[i]);
            fmt::format_to(std::back_inserter(views), "{}{:#x}", i ? " " : "", p.color_views[i]);
        }
        csv << fmt::format("{},{},{},{},{},{},{},{},{},{},{},{},{:#x},{},{},", frame, flip,
                           frame_draws, index, row.begins, p.width, p.height, p.samples, Colors(p),
                           samples, vk::to_string(p.depth), p.depth_samples, p.clear_color_mask,
                           u32{p.clear_depth}, u32{p.clear_stencil})
            << fmt::format("{},{},{},{},{},{},{},{},{},{},{},{},{},", row.draws, row.indexed,
                           row.instanced, row.instances, row.pipelines, row.index_buffers,
                           row.vertex_buffers, row.unkeyed_draws, row.geometries, row.repeat_draws,
                           row.repeat_from, row.repeat_from_draws, row.repeat_breakdown)
            << fmt::format("{},{},{:#x},{:#x}\n", p.layers, views, p.depth_view,
                           row.first_pipeline);
    }

    void LogHeaviest() {
        if (heaviest_draws == 0) {
            return;
        }
        LOG_INFO(Render_Vulkan, "pass census: heaviest frame {} has {} draws in {} passes",
                 heaviest_frame, heaviest_draws, heaviest.size());
        for (size_t i = 0; i < heaviest.size(); ++i) {
            const Row& row = heaviest[i];
            LOG_INFO(Render_Vulkan,
                     "pass census: {} {}x{}x{} color [{}] depth {}: {} draws ({} instances), {} "
                     "pipelines, {} geometries, {} repeated (most from pass {})",
                     i, row.pass.width, row.pass.height, row.pass.samples, Colors(row.pass),
                     vk::to_string(row.pass.depth), row.draws, row.instances, row.pipelines,
                     row.geometries, row.repeat_draws, row.repeat_from);
        }
        heaviest_draws = 0;
    }

    std::ofstream csv;
    u64 frame = 0;
    std::vector<Row> rows;
    std::optional<CensusPass> open_pass;
    std::vector<Row> heaviest;
    u64 heaviest_draws = 0;
    u64 heaviest_frame = 0;
    std::chrono::steady_clock::time_point window_start = std::chrono::steady_clock::now();
    // Of the pass being counted.
    tsl::robin_set<u64> pipelines;
    tsl::robin_set<u64> index_buffers;
    tsl::robin_set<u64> vertex_buffers;
    tsl::robin_set<Geometry, GeometryHash> geometries;
    tsl::robin_map<u32, u64> repeat_sources;
    // Of the frame.
    tsl::robin_map<Geometry, u32, GeometryHash> first_pass;
};

} // namespace Vulkan::NativeIr

// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <fmt/format.h>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "video_core/renderer_vulkan/native_ir/native_backend.h"

namespace Vulkan::NativeIr {

// NHLPORT_PASS_TRACE=1, then create user/captures/passtrace in the desired scene (one shot
// per process). Alternatively set NHLPORT_PASS_TRACE_START_FLIP to the first flip to record.
// Set NHLPORT_PASS_TRACE_START_SHADOW=N to arm at the Nth 512x256 pass of a flip at or after that flip.
// Use NHLPORT_PASS_TRACE_960=1 to also follow the 960x540 RGBA16F+D32 scale variant.
//
// Command-recording order, on the same thread as the census, not GPU execution order. Epochs
// are the last observed target clear / first draw with writes enabled per raw RC2 pass and
// subresource, not proof of pixel coverage or actual shader accesses. Attachment reads, other
// writers (including PM4 targets, copies, HLE, shader stores and uploads) and aliases going
// through distinct Vulkan backings are not tracked. A storage bind may be write-only. No labels
// are inferred from formats. The first effective draw VP/scissor is metadata, not the area
// used for matching (which is the aspect/mip/layer intersection).
class PassTrace {
public:
    enum class Path : u8 { Rc2, Pm4Graphics, Pm4Compute };

    PassTrace() {
        if (const auto* value = std::getenv("NHLPORT_PASS_TRACE_START_FLIP")) {
            start_flip = std::strtoull(value, nullptr, 10);
        }
        if (const auto* value = std::getenv("NHLPORT_PASS_TRACE_960")) {
            scale960 = value[0] == '1';
        }
        if (const auto* value = std::getenv("NHLPORT_PASS_TRACE_START_SHADOW")) {
            start_shadow = std::strtoul(value, nullptr, 10);
        }
    }

    bool Active() const {
        return remaining != 0;
    }

    bool BeginPass(u32 width, u32 height) {
        if (start_shadow && !done && !Active() && next_flip >= start_flip && width == 512 &&
            height == 256 && ++shadow_passes == start_shadow) {
            Arm();
        }
        if (!Active()) {
            return false;
        }
        pass = ++serial;
        pass_width = width;
        pass_height = height;
        return true;
    }

    void EndPass() {
        pass = 0;
    }

    void Write(const PassTraceWrite& write, u64 uid, u64 backing, u64 guest_base, u64 guest_size,
               u64 vs, u64 ps) {
        const auto& attachment = write.attachment;
        if (!Active() || !pass || (!scale960 && pass_width == 960)) {
            return;
        }
        constexpr vk::ImageAspectFlags color = vk::ImageAspectFlagBits::eColor;
        constexpr vk::ImageAspectFlags depth = vk::ImageAspectFlagBits::eDepth;
        const auto aspect = write.slot == 8 ? depth : color;
        const auto& r = attachment.range;
        const u32 mips = Count(r.base_mip, r.mips, attachment.image.mips);
        const u32 layers =
            Count(r.base_layer, std::min(r.layers, write.layers), attachment.image.layers);
        if (!mips || !layers || u64{mips} * layers > MaxCells || epoch == MaxEpochs ||
            line_count == MaxLines) {
            writes.erase(uid); // do not report stale epochs if this write could not be tracked
            truncated = true;
            return;
        }
        const u64 version = ++epoch;
        auto& cells = writes[uid];
        for (u32 mip = r.base_mip; mip < r.base_mip + mips; ++mip) {
            for (u32 layer = r.base_layer; layer < r.base_layer + layers; ++layer) {
                const auto it = std::ranges::find_if(cells, [&](const Cell& cell) {
                    return cell.backing == backing && cell.aspect == aspect && cell.mip == mip &&
                           cell.layer == layer;
                });
                if (it == cells.end()) {
                    cells.push_back({backing, aspect, mip, layer, version});
                } else {
                    it->epoch = version;
                }
            }
        }
        const auto& vp = write.viewport;
        const auto& sc = write.scissor;
        Line("write flip={} pass={} epoch={} kind={} pass_size={}x{} attachment={} format={} "
             "uid={} vk_image={:#x} raw={:#x} alloc={:#x}+{:#x} aspect={:#x} "
             "mip={}+{} layer={}+{} pipeline={:#x} vs={:#x} ps={:#x} "
             "vp=[{} {} {} {} {} {}] sc=[{} {} {} {}]\n",
             next_flip, pass, version, write.clear ? "clear" : "draw", pass_width, pass_height,
             write.slot, vk::to_string(attachment.format), uid, backing,
             attachment.trace_guest_address, guest_base, guest_size, static_cast<u32>(aspect),
             r.base_mip, mips, r.base_layer, layers, write.pipeline, vs, ps, vp.x, vp.y, vp.width,
             vp.height, vp.minDepth, vp.maxDepth, sc.offset.x, sc.offset.y, sc.extent.width,
             sc.extent.height);
    }

    bool Watches(u64 uid) const {
        return Active() && line_count < MaxLines && writes.contains(uid);
    }

    void BeginBinds(bool native, bool compute) {
        pending.clear(); // also discards any candidates from a draw that failed before recording
        path = native ? Path::Rc2 : compute ? Path::Pm4Compute : Path::Pm4Graphics;
    }

    void Bind(u64 uid, u64 backing, vk::ImageAspectFlags aspect, const SubRange& r, u64 raw,
              u64 shader, u32 stage, u32 slot, u32 element, bool storage) {
        const auto it = writes.find(uid);
        if (it == writes.end()) {
            return;
        }
        for (const Cell& cell : it->second) {
            if (cell.backing != backing || !(cell.aspect & aspect) ||
                !Contains(r.base_mip, r.mips, cell.mip) ||
                !Contains(r.base_layer, r.layers, cell.layer)) {
                continue;
            }
            const Consumer key{cell.epoch, shader, stage, path, storage};
            // Packets may have arrays or multiple views into one epoch. Keep the first actual
            // overlapping bind for this producer epoch and consumer shader/stage/path/access.
            if (seen.contains(key) ||
                std::ranges::find(pending, key, &BindEvent::key) != pending.end()) {
                continue;
            }
            if (pending.size() == MaxPending) {
                truncated = true;
                return;
            }
            pending.push_back({key, uid, backing, raw, cell.aspect, cell.mip, cell.layer,
                               slot, element});
        }
    }

    void CommitBinds() {
        for (const auto& event : pending) {
            const auto& key = event.key;
            if (line_count == MaxLines) {
                truncated = true;
                break;
            }
            seen.insert(key);
            const u64 consumer_pass = key.path == Path::Rc2 ? pass : 0;
            Line("bind flip={} pass={} pass_size={}x{} epoch={} path={} shader={:#x} stage={} "
                 "slot={} element={} access={} uid={} vk_image={:#x} tsharp={:#x} "
                 "overlap_aspect={:#x} mip={} layer={}\n",
                 next_flip, consumer_pass, consumer_pass ? pass_width : 0,
                 consumer_pass ? pass_height : 0, key.epoch,
                 PathName(key.path), key.shader, key.stage, event.slot, event.element,
                 key.storage ? "storage" : "sampled", event.uid, event.backing, event.raw,
                 static_cast<u32>(event.aspect), event.mip, event.layer);
        }
        pending.clear();
    }

    void EndFlip(u64 flip) {
        next_flip = flip + 1;
        shadow_passes = 0;
        if (done) {
            return;
        }
        if (remaining) {
            if (--remaining == 0) {
                Finish(flip);
            }
            return;
        }
        if (start_shadow) {
            return;
        }
        const auto trigger = Common::FS::GetUserPath(Common::FS::PathType::CapturesDir) /
                             "passtrace";
        std::error_code ec;
        const bool arm = start_flip
                             ? next_flip >= start_flip
                             : flip % 16 == 0 && std::filesystem::is_regular_file(trigger, ec) &&
                                   std::filesystem::remove(trigger, ec);
        if (arm) {
            Arm();
        }
    }

private:
    void Arm() {
        remaining = CaptureFlips;
        first_flip = next_flip;
        LOG_INFO(Render_Vulkan, "pass trace: armed for guest flips {}-{}", first_flip,
                 first_flip + CaptureFlips - 1);
    }

    static constexpr u32 CaptureFlips = 4;
    static constexpr u32 MaxCells = 32; ///< per epoch
    static constexpr u32 MaxEpochs = 256;
    static constexpr u32 MaxLines = 4096;
    static constexpr u32 MaxPending = 64; ///< overlapping binds per draw/dispatch

    struct Cell {
        u64 backing;
        vk::ImageAspectFlags aspect;
        u32 mip;
        u32 layer;
        u64 epoch;
    };
    struct Consumer {
        u64 epoch;
        u64 shader;
        u32 stage;
        Path path;
        bool storage;
        bool operator==(const Consumer&) const = default;
    };
    struct ConsumerHash {
        size_t operator()(const Consumer& key) const noexcept {
            return key.shader ^ (key.epoch * 0x9e3779b97f4a7c15ull) ^ (u64{key.stage} << 8) ^
                   (static_cast<u64>(key.path) << 1) ^ u64{key.storage};
        }
    };
    struct BindEvent {
        Consumer key;
        u64 uid;
        u64 backing;
        u64 raw;
        vk::ImageAspectFlags aspect;
        u32 mip;
        u32 layer;
        u32 slot;
        u32 element;
    };

    static u32 Count(u32 base, u32 extent, u32 total) {
        return base >= total ? 0 : std::min(extent, total - base);
    }

    static bool Contains(u32 base, u32 count, u32 value) {
        return value >= base && value - base < count;
    }

    static const char* PathName(Path p) {
        switch (p) {
        case Path::Rc2:
            return "rc2";
        case Path::Pm4Graphics:
            return "pm4-gfx";
        case Path::Pm4Compute:
            return "pm4-cs";
        }
        return "unknown";
    }

    template <typename... Args>
    void Line(fmt::format_string<Args...> format, Args&&... args) {
        fmt::format_to(std::back_inserter(lines), format, std::forward<Args>(args)...);
        ++line_count;
    }

    void Finish(u64 flip) {
        const auto file = Common::FS::GetUserPath(Common::FS::PathType::LogDir) /
                          "nhl24_pass_trace.log";
        std::ofstream out{file, std::ios::trunc};
        out << "# guest flips " << first_flip << '-' << flip << " tracked epochs " << epoch
            << " truncated " << truncated << '\n';
        out << lines;
        if (!out) {
            LOG_WARNING(Render_Vulkan, "pass trace: failed to write nhl24_pass_trace.log");
        }
        done = true;
        lines.clear();
        writes.clear();
        seen.clear();
        pending.clear();
    }

    std::unordered_map<u64, std::vector<Cell>> writes; ///< cache image lifetime uid -> backing cells
    std::unordered_set<Consumer, ConsumerHash> seen;
    std::vector<BindEvent> pending;
    std::string lines;
    u64 next_flip{};
    u64 start_flip{};
    u64 first_flip{};
    u64 serial{};
    u64 pass{};
    u64 epoch{};
    u32 pass_width{};
    u32 pass_height{};
    u32 line_count{};
    u32 remaining{};
    Path path{};
    bool scale960{};
    u32 start_shadow{};
    u32 shadow_passes{};
    bool done{};
    bool truncated{};
};

} // namespace Vulkan::NativeIr

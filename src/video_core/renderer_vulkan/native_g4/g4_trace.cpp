// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstring>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <string>

#include <fmt/format.h>
#include <xbyak/xbyak.h>

#include "common/alignment.h"
#include "common/logging/log.h"
#include "video_core/renderer_vulkan/native_g4/g4_context.h"
#include "video_core/renderer_vulkan/native_g4/g4_exec.h"
#include "video_core/renderer_vulkan/native_g4/g4_install.h"
#include "video_core/renderer_vulkan/native_g4/g4_layout.h"
#include "video_core/renderer_vulkan/native_g4/g4_recorder.h"
#include "video_core/renderer_vulkan/native_g4/g4_trace.h"

namespace Vulkan::NativeG4::Trace {

namespace {

constexpr u32 FlipsPerReport = 600;
constexpr u32 IndirectSamples = 16;

bool g_enabled = false;
std::unique_ptr<Xbyak::CodeGenerator> g_code;
std::array<std::array<std::atomic<u64>, Layout::ContextSlots>, 2> g_calls{};
std::array<std::array<u64, Layout::ContextSlots>, 2> g_reported{};
std::atomic<u32> g_indirect_logged{};
u64 g_flips = 0;
bool g_rt_dump_logged = false;

u64 EmitCountingThunk(Xbyak::CodeGenerator& c, std::atomic<u64>* counter, u64 target) {
    using namespace Xbyak::util;
    c.align(16);
    const u64 entry = reinterpret_cast<u64>(c.getCurr());
    c.mov(r11, reinterpret_cast<u64>(counter));
    c.lock();
    c.inc(qword[r11]);
    c.mov(r11, target);
    c.jmp(r11);
    return entry;
}

} // namespace

bool Enabled() {
    return g_enabled;
}

void Install() {
    const char* env = std::getenv("NHLPORT_G4TRACE");
    if (!env || *env != '1') {
        const char* verify = std::getenv("NHLPORT_G4_VERIFY_RT");
        g_enabled = verify && *verify == '1';
        return;
    }
    g_code = std::make_unique<Xbyak::CodeGenerator>(
        Common::AlignUp(u64{2 * Layout::ContextSlots * 48 + 4096}, 4096));
    u32 wrapped = 0;
    for (u32 v = 0; v < 2; ++v) {
        const u64 table = Image::At(v ? Layout::ComputeContextVtable : Layout::GfxContextVtable);
        for (u32 s = 0; s < Layout::ContextSlots; ++s) {
            const u64 original = OriginalSlot(v != 0, s);
            const u64 current = Rd<u64>(table + s * 8ull);
            if (original == 0 || current != original) {
                continue;
            }
            Wr<u64>(table + s * 8ull, EmitCountingThunk(*g_code, &g_calls[v][s], original));
            ++wrapped;
        }
    }
    g_code->setProtectModeRE();
    g_enabled = true;
    LOG_INFO(Render_Vulkan, "native G4GPU trace: {} non-native slots counted", wrapped);
}

void NoteIndirect(u64 args_address, u32 offset) {
    if (!g_enabled || g_indirect_logged.fetch_add(1) >= IndirectSamples) {
        return;
    }
    u32 dims[3]{};
    if (args_address != 0) {
        std::memcpy(dims, reinterpret_cast<const void*>(args_address + offset), sizeof(dims));
    }
    LOG_INFO(Render_Vulkan,
             "native G4GPU trace: indirect args {:#x}+{:#x} cpu dims {}x{}x{}",
             args_address, offset, dims[0], dims[1], dims[2]);
}

void OnFlip() {
    if (!g_enabled || ++g_flips % FlipsPerReport != 0) {
        return;
    }
    const auto pool = BatchPool::Instance().GetStats();
    const auto exec = GetExecStats();
    const auto slots = GetSlotCounters();
    LOG_INFO(
        Render_Vulkan,
        "native G4GPU trace @{} flips: batches {} ops {} reclaimed {} stale {} | run {} "
        "unsupported {} blocked {} unknown {} | dispatch {} indirect {} barrier {} "
        "wait_idle {} decompress_skipped {} user_srt {} record_failed {} | srv tracker added {} "
        "srv decompress {} (color {} depth {}) | copy words {} | render targets {} "
        "verified {} mismatched {} skipped {}",
        g_flips, pool.batches_opened, pool.ops, pool.reclaimed, pool.stale_nops, exec.ops_run,
        exec.ops_unsupported, exec.blocked, exec.unknown, slots.dispatch, slots.dispatch_indirect,
        slots.barrier, slots.wait_idle, slots.decompress_skipped, slots.user_srt,
        slots.record_failed, slots.tracker_added, slots.srv_decompress, slots.srv_color,
        slots.srv_depth, slots.copy_buffer_word, slots.render_targets, slots.rt_verified,
        slots.rt_mismatched, slots.rt_verify_skipped);
    if (slots.rt_mismatched != 0 && !g_rt_dump_logged) {
        g_rt_dump_logged = true;
        const auto dump = GetRenderTargetVerifyDump();
        std::string packets;
        for (const u32 dword : dump.guest_packets) {
            packets += fmt::format(" {:08x}", dword);
        }
        std::string writes;
        for (const auto& write : dump.native_writes) {
            writes += fmt::format(" {:x}={:x}", write.offset, write.value);
        }
        LOG_INFO(Render_Vulkan, "native G4GPU trace: render target mismatch kind {} guest packets:{}",
                 dump.kind, packets);
        LOG_INFO(Render_Vulkan, "native G4GPU trace: render target native writes:{}", writes);
    }
    if (slots.rt_mismatched != 0) {
        const auto dump = GetRenderTargetVerifyDump();
        LOG_INFO(Render_Vulkan,
                 "native G4GPU trace: render target mismatches length {} value {} extent {} state {}",
                 dump.by_kind[0], dump.by_kind[1], dump.by_kind[2], dump.by_kind[3]);
        const auto& m = slots.rt_first_mismatch;
        LOG_INFO(Render_Vulkan,
                 "native G4GPU trace: first render target mismatch at write {}: guest {:#x}={:#x} "
                 "native {:#x}={:#x}",
                 m[0], m[1], m[2], m[3], m[4]);
    }
    for (u32 v = 0; v < 2; ++v) {
        std::string line;
        for (u32 s = 0; s < Layout::ContextSlots; ++s) {
            const u64 now = g_calls[v][s].load(std::memory_order_relaxed);
            if (now != g_reported[v][s]) {
                line += fmt::format(" {}:{}", s, now - g_reported[v][s]);
                g_reported[v][s] = now;
            }
        }
        LOG_INFO(Render_Vulkan, "native G4GPU trace @{} flips: {} slot calls since last:{}",
                 g_flips, v ? "compute" : "gfx", line.empty() ? " none" : line);
    }
}

} // namespace Vulkan::NativeG4::Trace

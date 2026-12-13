// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <xbyak/xbyak.h>
#include <xxhash.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include "common/alignment.h"
#include "common/assert.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/singleton.h"
#include "common/thread.h"
#include "common/types.h"
#include "core/linker.h"
#include "core/memory.h"
#include "core/module.h"
#include "core/vtable_tracer.h"
#include "video_core/renderer_vulkan/native_ir/ir_verify.h"

namespace Core::VtableTracer {

namespace {

constexpr u64 DeviceVtable = 0x200ef0;
constexpr u64 QueueVtable = 0x201408;
constexpr u64 ResourceBuilderVtable = 0x2017a8;
constexpr u64 ShaderVtable = 0x2020f8;
constexpr u64 ShaderBaseVtable = 0x200d40;
constexpr u32 FrameSlot = 8;
constexpr u64 GraphicsEncoderVtable = 0x201398;
constexpr u64 ComputeEncoderVtable = 0x2013d0;
constexpr u32 EncoderHandlers = 55;
constexpr u64 BoundPipelineOffset = 0xb28;
constexpr u64 RangeMapOffset = 0x70;
constexpr u64 ShadowRangesOffset = 0xa28;
constexpr u64 DcbOffset = 0x900;
constexpr u64 DcbCursorOffset = 0x10;
constexpr u64 EmitsLoggedPerOpcode = 64;
constexpr u64 EmitsVerifiedEvery = 97;
constexpr u64 MismatchesLoggedPerOpcode = 16;
struct KnownVtable {
    u64 offset;
    u32 slots;
};
constexpr KnownVtable KnownVtables[] = {
    {0x200010, 4},  {0x200040, 7},  {0x200088, 3},   {0x2000b0, 34}, {0x2001d0, 6},
    {0x200210, 8},  {0x200288, 8},  {0x2002d8, 8},   {0x200328, 8},  {0x200378, 4},
    {0x2003a8, 9},  {0x200400, 5},  {0x200438, 5},   {0x200470, 6},  {0x2004b0, 18},
    {0x200550, 3},  {0x200578, 18}, {0x200618, 3},   {0x200640, 18}, {0x2006e0, 3},
    {0x200708, 3},  {0x200730, 11}, {0x200798, 102}, {0x200af8, 5},  {0x200b30, 3},
    {0x200b58, 45}, {0x200cd0, 3},  {0x200cf8, 2},   {0x200d18, 3},  {0x200d40, 9},
    {0x200d98, 11}, {0x200e00, 5},  {0x200e38, 7},   {0x200e80, 7},  {0x200ec8, 3},
    {0x200ef0, 34}, {0x201010, 6},  {0x201050, 9},   {0x2010a8, 5},  {0x2010e0, 5},
    {0x201118, 3},  {0x201140, 18}, {0x2011e0, 3},   {0x201208, 18}, {0x2012a8, 3},
    {0x2012d0, 18}, {0x201370, 3},  {0x201398, 5},   {0x2013d0, 5},  {0x201408, 102},
    {0x201748, 5},  {0x201780, 3},  {0x2017a8, 9},   {0x201800, 5},  {0x201838, 3},
    {0x201860, 47}, {0x2019e8, 3},  {0x201a10, 47},  {0x201b98, 3},  {0x201bc0, 47},
    {0x201d48, 3},  {0x201d70, 47}, {0x201ef8, 3},   {0x201f20, 47}, {0x2020a8, 3},
    {0x2020d0, 3},  {0x2020f8, 9},  {0x202150, 11},  {0x2021b8, 5},  {0x2021f0, 5},
    {0x202228, 3},  {0x202250, 3},  {0x202278, 5},   {0x202bf0, 13}, {0x202c60, 1},
    {0x202c80, 2}};

enum class SlotKind : u8 { Plain, BindingSignature, Shader, PipelineLibrary, Pipeline, Resource };

struct Slot {
    u64 vtable_offset;
    u32 index;
    u64 original;
    SlotKind kind{SlotKind::Plain};
    std::atomic<u64> calls{};
    u64 calls_at_frame_start{};
    u64 max_per_frame{};
};

struct SavedRegs {
    u64 rdi, rsi, rdx, rcx, r8, r9;
};

struct PendingReturn {
    u64 return_address;
    u32 slot;
    u64 self;
    std::array<u64, 4> args;
};

constexpr size_t OpcodeCount = 256;
constexpr u64 RecordsLoggedPerOpcode = 16;
constexpr u64 DescBytes = 0x200;

std::mutex pending_mutex;
std::unordered_map<u64, PendingReturn> pending_returns;

struct Opcode {
    std::atomic<u64> count{};
    u64 count_at_frame_start{};
    u64 max_per_frame{};
    u32 min_size{~0u};
    u32 max_size{};
    std::array<std::atomic<u64>, 256> byte3{};
    std::atomic<u64> verified{};
    std::atomic<u64> mismatched{};
    std::array<std::atomic<u64>, Vulkan::NativeIr::CoverageBits> covered{};
};

std::vector<std::unique_ptr<Slot>> slots;
std::array<Opcode, OpcodeCount> opcodes;
std::unique_ptr<Xbyak::CodeGenerator> code;
u64 post_thunk{};
std::unique_ptr<Xbyak::CodeGenerator> encoder_code;
std::set<u64> patched_encoders;
std::map<std::pair<u64, u64>, u64> handler_thunks;
u64 exec_begin{};
u64 exec_end{};
u64 module_base{};
u64 module_end{};
u64 calls_logged_per_slot{64};
u64 sample_every{1000};
std::FILE* out{};
std::filesystem::path log_dir;
std::mutex out_mutex;
constexpr u32 DcbsLogged = 256;
std::set<u64> dcbs_seen;
u32 dcbs_logged{};
constexpr u32 SubmitsLogged = 64;
u32 submits_logged{};
std::chrono::steady_clock::time_point start_time;
std::atomic<u64> next_summary_ms{10000};
std::atomic<u64> frame{};
std::set<u64> dumped_shaders;
std::set<u64> seen_descs;
std::array<u32, 8> shader_meta_dumped{};
u32 pipelines_dumped{};
std::map<std::string, u64> gnm_submits;
std::atomic<bool> active{};

u64 Nanos() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
                                                                start_time)
        .count();
}

bool Readable(u64 addr, u64 size) {
    if (addr < 0x10000) {
        return false;
    }
#ifdef _WIN32
    const u64 end = addr + size;
    while (addr < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<const void*>(addr), &info, sizeof(info)) == 0 ||
            info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
            return false;
        }
        addr = reinterpret_cast<u64>(info.BaseAddress) + info.RegionSize;
    }
    return true;
#else
    return Core::Memory::Instance()->IsValidMapping(addr, size);
#endif
}

std::string Hex(u64 addr, u64 size) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string s;
    s.reserve(size * 2);
    const u8* p = reinterpret_cast<const u8*>(addr);
    for (u64 i = 0; i < size; ++i) {
        s.push_back(digits[p[i] >> 4]);
        s.push_back(digits[p[i] & 0xF]);
    }
    return s;
}

const char* Origin(u64 address) {
    if (address >= module_base && address < module_end) {
        return "prx";
    }
    auto* linker = Common::Singleton<Core::Linker>::Instance();
    if (const auto* m = linker->FindByAddress(address); m && m->name == "eboot.bin") {
        return "eboot";
    }
    return "other";
}

void WriteSummary() {
    const auto path = log_dir / "nhl24_vtrace_summary.json";
    std::FILE* f = std::fopen(path.string().c_str(), "w");
    if (!f) {
        return;
    }
    const u64 frames = frame.load();
    std::fprintf(f, "{\"t\":%llu,\"frames\":%llu,\"slots\":[\n",
                 static_cast<unsigned long long>(Nanos()), static_cast<unsigned long long>(frames));
    bool first = true;
    u64 never = 0;
    for (const auto& s : slots) {
        const u64 calls = s->calls.load(std::memory_order_relaxed);
        if (calls == 0) {
            ++never;
            continue;
        }
        std::fprintf(f,
                     "%s{\"vt\":\"%#llx\",\"slot\":%u,\"fn\":\"%#llx\",\"calls\":%llu,\"max_per_"
                     "frame\":%llu}",
                     first ? "" : ",\n", static_cast<unsigned long long>(s->vtable_offset),
                     s->index, static_cast<unsigned long long>(s->original - module_base),
                     static_cast<unsigned long long>(calls),
                     static_cast<unsigned long long>(s->max_per_frame));
        first = false;
    }
    std::fprintf(f, "],\n\"never_called\":%llu,\"opcodes\":[\n",
                 static_cast<unsigned long long>(never));
    first = true;
    for (size_t op = 0; op < OpcodeCount; ++op) {
        const auto& o = opcodes[op];
        const u64 count = o.count.load(std::memory_order_relaxed);
        if (count == 0) {
            continue;
        }
        std::fprintf(
            f,
            "%s{\"op\":%zu,\"count\":%llu,\"max_per_frame\":%llu,\"min_size\":%u,\"max_size\":%u,"
            "\"verified\":%llu,\"mismatched\":%llu,\"covered\":[%llu,%llu,%llu,%llu,%llu],"
            "\"byte3\":{",
            first ? "" : ",\n", op, static_cast<unsigned long long>(count),
            static_cast<unsigned long long>(o.max_per_frame), o.min_size, o.max_size,
            static_cast<unsigned long long>(o.verified.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(o.mismatched.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(o.covered[0].load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(o.covered[1].load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(o.covered[2].load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(o.covered[3].load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(o.covered[4].load(std::memory_order_relaxed)));
        bool first_value = true;
        for (u32 v = 0; v < o.byte3.size(); ++v) {
            const u64 n = o.byte3[v].load(std::memory_order_relaxed);
            if (n != 0) {
                std::fprintf(f, "%s\"%u\":%llu", first_value ? "" : ",", v,
                             static_cast<unsigned long long>(n));
                first_value = false;
            }
        }
        std::fprintf(f, "}}");
        first = false;
    }
    std::fprintf(f, "],\n\"gnm\":{");
    first = true;
    for (const auto& [key, count] : gnm_submits) {
        std::fprintf(f, "%s\"%s\":%llu", first ? "" : ",", key.c_str(),
                     static_cast<unsigned long long>(count));
        first = false;
    }
    std::fprintf(f, "},\"shaders\":%zu}\n", dumped_shaders.size());
    std::fclose(f);
}

void MaybeSummarize() {
    const u64 now_ms = Nanos() / 1'000'000;
    u64 due = next_summary_ms.load(std::memory_order_relaxed);
    if (now_ms >= due && next_summary_ms.compare_exchange_strong(due, now_ms + 10000)) {
        std::scoped_lock lock{out_mutex};
        WriteSummary();
        std::fflush(out);
    }
}

void EndFrameLocked() {
    for (auto& s : slots) {
        const u64 calls = s->calls.load(std::memory_order_relaxed);
        s->max_per_frame = std::max(s->max_per_frame, calls - s->calls_at_frame_start);
        s->calls_at_frame_start = calls;
    }
    for (auto& o : opcodes) {
        const u64 count = o.count.load(std::memory_order_relaxed);
        o.max_per_frame = std::max(o.max_per_frame, count - o.count_at_frame_start);
        o.count_at_frame_start = count;
    }
    frame.fetch_add(1, std::memory_order_relaxed);
}

void DumpBytesLocked(const char* what, u64 addr, u64 size, int arg) {
    if (size == 0 || !Readable(addr, size)) {
        return;
    }
    std::fprintf(out,
                 "{\"t\":%llu,\"frame\":%llu,\"k\":\"bytes\",\"what\":\"%s\",\"arg\":%d,"
                 "\"addr\":\"%#llx\",\"bytes\":\"%s\"}\n",
                 static_cast<unsigned long long>(Nanos()),
                 static_cast<unsigned long long>(frame.load()), what, arg,
                 static_cast<unsigned long long>(addr), Hex(addr, size).c_str());
}

void DumpDescLocked(const char* what, u64 addr, int arg) {
    if (!Readable(addr, DescBytes)) {
        return;
    }
    const u64 crc = XXH3_64bits(reinterpret_cast<const void*>(addr), DescBytes);
    if (!seen_descs.insert(crc).second) {
        return;
    }
    std::fprintf(
        out,
        "{\"t\":%llu,\"frame\":%llu,\"k\":\"desc\",\"what\":\"%s\",\"arg\":%d,\"addr\":\"%#"
        "llx\",\"crc\":\"%016llx\",\"bytes\":\"%s\"}\n",
        static_cast<unsigned long long>(Nanos()), static_cast<unsigned long long>(frame.load()),
        what, arg, static_cast<unsigned long long>(addr), static_cast<unsigned long long>(crc),
        Hex(addr, DescBytes).c_str());
}

const char* KindName(SlotKind kind) {
    switch (kind) {
    case SlotKind::BindingSignature:
        return "BindingSignature";
    case SlotKind::Shader:
        return "Shader";
    case SlotKind::PipelineLibrary:
        return "PipelineLibrary";
    case SlotKind::Pipeline:
        return "Pipeline";
    case SlotKind::Resource:
        return "Resource";
    default:
        return "";
    }
}

void DumpEntryDescsLocked(const Slot& slot, const SavedRegs* regs) {
    const char* what = KindName(slot.kind);
    const u64 args[] = {regs->rsi, regs->rdx, regs->rcx, regs->r8, regs->r9};
    for (int i = 0; i < 5; ++i) {
        DumpDescLocked(what, args[i], i + 1);
    }
    if (slot.kind == SlotKind::BindingSignature && Readable(regs->rsi, 16)) {
        const u32 range_count = *reinterpret_cast<const u32*>(regs->rsi);
        const u64 ranges = *reinterpret_cast<const u64*>(regs->rsi + 8);
        const u32 shown = std::min(range_count, 64u);
        DumpBytesLocked("BindingSignatureRanges", ranges, shown * 16, 0);
        for (u32 r = 0; r < shown && Readable(ranges + r * 16, 16); ++r) {
            const u64 entries = *reinterpret_cast<const u64*>(ranges + r * 16);
            const u8 entry_count = *reinterpret_cast<const u8*>(ranges + r * 16 + 8);
            DumpBytesLocked("BindingSignatureEntries", entries, entry_count * 8u,
                            static_cast<int>(r));
        }
    }
    if (slot.kind == SlotKind::Shader && Readable(regs->rdx, 8)) {
        DumpDescLocked("ShaderBlob", *reinterpret_cast<const u64*>(regs->rdx), 0x200);
    }
}

void DumpShaderLocked(u64 obj) {
    if (!Readable(obj, 0x70)) {
        return;
    }
    const u64 vtable = *reinterpret_cast<const u64*>(obj) - module_base;
    if (vtable != ShaderVtable && vtable != ShaderBaseVtable) {
        return;
    }
    const u64 code_addr = *reinterpret_cast<const u64*>(obj + 0x40);
    const u64 size = *reinterpret_cast<const u32*>(obj + 0x50);
    if (size == 0 || size > 0x100000 || !Readable(code_addr, size)) {
        return;
    }
    const u64 hash = XXH3_64bits(reinterpret_cast<const void*>(code_addr), size);
    const bool fresh = dumped_shaders.insert(hash).second;
    char name[32];
    std::snprintf(name, sizeof(name), "%016llx.bin", static_cast<unsigned long long>(hash));
    if (fresh) {
        const auto dir = log_dir / "vtrace_shaders";
        std::filesystem::create_directories(dir);
        if (std::FILE* f = std::fopen((dir / name).string().c_str(), "wb")) {
            std::fwrite(reinterpret_cast<const void*>(code_addr), 1, size, f);
            std::fclose(f);
        }
    }
    const u8 kind = *reinterpret_cast<const u8*>(obj + 0x30);
    if (fresh && kind < shader_meta_dumped.size() && shader_meta_dumped[kind] < 8) {
        ++shader_meta_dumped[kind];
        DumpBytesLocked("ShaderMeta", obj + 0x30, 0x6c0, kind);
    }
    std::fprintf(
        out,
        "{\"t\":%llu,\"frame\":%llu,\"k\":\"shader\",\"obj\":\"%#llx\",\"hash\":\"%016llx\","
        "\"stage\":%u,\"kind\":%u,\"bytes\":%llu,\"new\":%s,\"file\":\"vtrace_shaders/%s\"}\n",
        static_cast<unsigned long long>(Nanos()), static_cast<unsigned long long>(frame.load()),
        static_cast<unsigned long long>(obj), static_cast<unsigned long long>(hash),
        *reinterpret_cast<const u8*>(obj + 8), *reinterpret_cast<const u8*>(obj + 0x30),
        static_cast<unsigned long long>(size), fresh ? "true" : "false", name);
}

void PatchEncoderLocked(u64 encoder, u64 kind);

u64 PS4_SYSV_ABI PreHook(u64 slot_id, const SavedRegs* regs, u64* return_slot) {
    Slot& slot = *slots[slot_id];
    const u64 n = slot.calls.fetch_add(1, std::memory_order_relaxed);
    MaybeSummarize();
    const bool is_frame_end = slot.vtable_offset == QueueVtable && slot.index == FrameSlot;
    const bool track = slot.kind != SlotKind::Plain;
    const bool logged = track || n < calls_logged_per_slot || n % sample_every == 0;
    const bool is_encoder =
        slot.vtable_offset == GraphicsEncoderVtable || slot.vtable_offset == ComputeEncoderVtable;
    if (!logged && !is_frame_end && !is_encoder) {
        return 0;
    }
    {
        std::scoped_lock lock{out_mutex};
        if (is_frame_end) {
            EndFrameLocked();
        }
        if (slot.vtable_offset == GraphicsEncoderVtable ||
            slot.vtable_offset == ComputeEncoderVtable) {
            PatchEncoderLocked(regs->rdi, slot.vtable_offset == ComputeEncoderVtable);
        }
        if (logged) {
            const u64 ret = *return_slot;
            std::fprintf(
                out,
                "{\"t\":%llu,\"frame\":%llu,\"k\":\"slot\",\"vt\":\"%#llx\",\"slot\":%u,"
                "\"n\":%llu,\"thr\":\"%s\",\"this\":\"%#llx\",\"ret\":\"%#llx\",\"in\":\"%s\","
                "\"a\":[\"%#llx\",\"%#llx\",\"%#llx\",\"%#llx\",\"%#llx\"]}\n",
                static_cast<unsigned long long>(Nanos()),
                static_cast<unsigned long long>(frame.load()),
                static_cast<unsigned long long>(slot.vtable_offset), slot.index,
                static_cast<unsigned long long>(n), Common::GetCurrentThreadName().c_str(),
                static_cast<unsigned long long>(regs->rdi),
                static_cast<unsigned long long>(
                    ret >= module_base && ret < module_end ? ret - module_base : ret),
                Origin(ret), static_cast<unsigned long long>(regs->rsi),
                static_cast<unsigned long long>(regs->rdx),
                static_cast<unsigned long long>(regs->rcx),
                static_cast<unsigned long long>(regs->r8),
                static_cast<unsigned long long>(regs->r9));
            if (track) {
                DumpEntryDescsLocked(slot, regs);
            }
        }
    }
    if (track) {
        std::scoped_lock lock{pending_mutex};
        pending_returns[reinterpret_cast<u64>(return_slot)] = {
            *return_slot,
            static_cast<u32>(slot_id),
            regs->rdi,
            {regs->rsi, regs->rdx, regs->rcx, regs->r8}};
        *return_slot = post_thunk;
    }
    return 0;
}

u64 PS4_SYSV_ABI PostHook(u64 rax, u64 return_slot) {
    PendingReturn entry;
    {
        std::scoped_lock lock{pending_mutex};
        const auto it = pending_returns.find(return_slot);
        ASSERT_MSG(it != pending_returns.end(), "vtable tracer: no pending return at {:#x}",
                   return_slot);
        entry = it->second;
        pending_returns.erase(it);
    }
    const Slot& slot = *slots[entry.slot];
    std::scoped_lock lock{out_mutex};
    std::fprintf(
        out,
        "{\"t\":%llu,\"frame\":%llu,\"k\":\"ret\",\"vt\":\"%#llx\",\"slot\":%u,\"this\":\"%#"
        "llx\",\"rax\":\"%#llx\"}\n",
        static_cast<unsigned long long>(Nanos()), static_cast<unsigned long long>(frame.load()),
        static_cast<unsigned long long>(slot.vtable_offset), slot.index,
        static_cast<unsigned long long>(entry.self), static_cast<unsigned long long>(rax));
    if (slot.kind == SlotKind::Pipeline && pipelines_dumped < 64 && Readable(entry.args[3], 8)) {
        ++pipelines_dumped;
        const u64 pipeline = *reinterpret_cast<const u64*>(entry.args[3]);
        DumpBytesLocked("PipelineObject", pipeline, 0x220, static_cast<int>(slot.index));
        if (Readable(pipeline + 0x60, 16)) {
            const u64 program = *reinterpret_cast<const u64*>(pipeline + 0x60);
            const u64 program_end = *reinterpret_cast<const u64*>(pipeline + 0x68);
            if (program_end > program && program_end - program <= 0x1000) {
                DumpBytesLocked("ApplyResourceMeta", program, program_end - program,
                                static_cast<int>(slot.index));
            }
        }
    }
    if (slot.kind == SlotKind::Shader) {
        DumpShaderLocked(rax);
        for (const u64 arg : entry.args) {
            if (Readable(arg, 8)) {
                DumpShaderLocked(*reinterpret_cast<const u64*>(arg));
            }
        }
    }
    return entry.return_address;
}

struct PendingEmit {
    u64 encoder;
    u64 id;
    u64 record;
    u64 cursor;
    bool log;
};

thread_local PendingEmit pending_emit{};

u64 DcbCursor(u64 encoder) {
    if (!Readable(encoder + DcbOffset, 8)) {
        return 0;
    }
    const u64 dcb = *reinterpret_cast<const u64*>(encoder + DcbOffset);
    return Readable(dcb + DcbCursorOffset, 8) ? *reinterpret_cast<const u64*>(dcb + DcbCursorOffset)
                                              : 0;
}

void NoteDcb(u64 encoder) {
    if (!Readable(encoder + DcbOffset, 8)) {
        return;
    }
    const u64 dcb = *reinterpret_cast<const u64*>(encoder + DcbOffset);
    if (!Readable(dcb, 0x18)) {
        return;
    }
    const auto* words = reinterpret_cast<const u64*>(dcb);
    std::scoped_lock lock{out_mutex};
    if (dcbs_logged >= DcbsLogged || !dcbs_seen.insert(dcb ^ (words[0] << 1)).second) {
        return;
    }
    ++dcbs_logged;
    std::fprintf(out,
                 "{\"t\":%llu,\"frame\":%llu,\"k\":\"dcb\",\"encoder\":\"%#llx\",\"dcb\":\"%#llx\","
                 "\"begin\":\"%#llx\",\"end\":\"%#llx\",\"cursor\":\"%#llx\"}\n",
                 static_cast<unsigned long long>(Nanos()),
                 static_cast<unsigned long long>(frame.load()),
                 static_cast<unsigned long long>(encoder), static_cast<unsigned long long>(dcb),
                 static_cast<unsigned long long>(words[0]), static_cast<unsigned long long>(words[1]),
                 static_cast<unsigned long long>(words[2]));
}

void FlushEmit(u64 encoder) {
    const PendingEmit emit = std::exchange(pending_emit, {});
    if (emit.encoder != encoder || emit.cursor == 0) {
        return;
    }
    const u64 cursor = DcbCursor(encoder);
    if (cursor < emit.cursor || cursor - emit.cursor > 0x1000 ||
        !Readable(emit.cursor, cursor - emit.cursor)) {
        return;
    }
    const u16 size =
        Readable(emit.record, 3) ? *reinterpret_cast<const u16*>(emit.record + 1) : u16{0};
    const u64 record_size = Readable(emit.record, size) ? std::min<u64>(size, 0x400) : 0;
    const u8 op = static_cast<u8>(emit.id);
    const auto outcome = Vulkan::NativeIr::VerifyRecord(
        {reinterpret_cast<const u8*>(emit.record), record_size},
        {reinterpret_cast<const u32*>(emit.cursor), (cursor - emit.cursor) / 4},
        Readable(encoder + 0xa28, 0x108) ? encoder : 0);
    Opcode& o = opcodes[op];
    if (outcome.checked) {
        o.verified.fetch_add(1, std::memory_order_relaxed);
        for (u32 bit = 0; bit < o.covered.size(); ++bit) {
            if (outcome.coverage & (1u << bit)) {
                o.covered[bit].fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    const bool mismatch = outcome.checked && !outcome.matched;
    const bool log_mismatch = mismatch && o.mismatched.fetch_add(1, std::memory_order_relaxed) <
                                              MismatchesLoggedPerOpcode;
    if (!emit.log && !log_mismatch) {
        return;
    }
    std::scoped_lock lock{out_mutex};
    if (log_mismatch) {
        std::fprintf(out,
                     "{\"t\":%llu,\"frame\":%llu,\"k\":\"verify\",\"op\":%u,\"detail\":\"%s\"}\n",
                     static_cast<unsigned long long>(Nanos()),
                     static_cast<unsigned long long>(frame.load()), op, outcome.detail.c_str());
    }
    std::fprintf(
        out,
        "{\"t\":%llu,\"frame\":%llu,\"k\":\"emit\",\"op\":%u,\"compute\":%s,"
        "\"record\":\"%s\",\"pm4\":\"%s\"}\n",
        static_cast<unsigned long long>(Nanos()), static_cast<unsigned long long>(frame.load()),
        static_cast<u8>(emit.id), (emit.id >> 8) ? "true" : "false",
        Hex(emit.record, Readable(emit.record, size) ? std::min<u64>(size, 0x400) : 0).c_str(),
        Hex(emit.cursor, cursor - emit.cursor).c_str());
}

u64 PS4_SYSV_ABI IrHook(u64 id, const SavedRegs* regs, u64*) {
    const u8 op = static_cast<u8>(id);
    const u64 record = regs->rsi;
    FlushEmit(regs->rdi);
    const bool has_record = Readable(record, 3) && *reinterpret_cast<const u8*>(record) == op;
    const u16 size = has_record ? *reinterpret_cast<const u16*>(record + 1) : 0;
    Opcode& o = opcodes[op];
    const u64 n = o.count.fetch_add(1, std::memory_order_relaxed);
    if (has_record && (size < o.min_size || size > o.max_size)) {
        std::scoped_lock lock{out_mutex};
        o.min_size = std::min<u32>(o.min_size, size);
        o.max_size = std::max<u32>(o.max_size, size);
    }
    if (has_record && size > 3) {
        o.byte3[*reinterpret_cast<const u8*>(record + 3)].fetch_add(1, std::memory_order_relaxed);
    }
    if (n < EmitsLoggedPerOpcode || n % EmitsVerifiedEvery == 0) {
        pending_emit = {regs->rdi, id, record, DcbCursor(regs->rdi), n < EmitsLoggedPerOpcode};
    }
    NoteDcb(regs->rdi);
    const bool dense = op == 2 || op == 41;
    if (n < RecordsLoggedPerOpcode || n % (dense ? 100 : 100000) == 0) {
        std::scoped_lock lock{out_mutex};
        const u64 logged = has_record && Readable(record, size) ? std::min<u64>(size, 0x400) : 0;
        std::string map;
        if ((op == 4 || op == 6) && Readable(regs->rdi + ShadowRangesOffset, 32 * 8)) {
            map = Hex(regs->rdi + ShadowRangesOffset, 32 * 8);
        }
        if (op >= 35 && op <= 40 && Readable(regs->rdi + BoundPipelineOffset, 8)) {
            const u64 pipeline = *reinterpret_cast<const u64*>(regs->rdi + BoundPipelineOffset);
            if (Readable(pipeline + RangeMapOffset, 0x20)) {
                map = Hex(pipeline + RangeMapOffset, 0x20);
            }
        }
        std::fprintf(
            out,
            "{\"t\":%llu,\"frame\":%llu,\"k\":\"ir\",\"op\":%u,\"compute\":%s,\"size\":%u,"
            "\"encoder\":\"%#llx\",\"record\":\"%#llx\",\"bytes\":\"%s\",\"map\":\"%s\"}\n",
            static_cast<unsigned long long>(Nanos()), static_cast<unsigned long long>(frame.load()),
            op, (id >> 8) ? "true" : "false", size, static_cast<unsigned long long>(regs->rdi),
            static_cast<unsigned long long>(regs->rsi), Hex(record, logged).c_str(), map.c_str());
    }
    return 0;
}

void EmitPostThunk(Xbyak::CodeGenerator& c) {
    using namespace Xbyak::util;
    post_thunk = reinterpret_cast<u64>(c.getCurr());
    c.sub(rsp, 0x40);
    c.mov(ptr[rsp + 0x00], rax);
    c.mov(ptr[rsp + 0x08], rdx);
    c.movdqu(ptr[rsp + 0x10], xmm0);
    c.movdqu(ptr[rsp + 0x20], xmm1);
    c.mov(rdi, rax);
    c.lea(rsi, ptr[rsp + 0x38]);
    c.mov(rax, reinterpret_cast<u64>(&PostHook));
    c.call(rax);
    c.mov(r11, rax);
    c.mov(rax, ptr[rsp + 0x00]);
    c.mov(rdx, ptr[rsp + 0x08]);
    c.movdqu(xmm0, ptr[rsp + 0x10]);
    c.movdqu(xmm1, ptr[rsp + 0x20]);
    c.add(rsp, 0x40);
    c.jmp(r11);
}

u64 EmitHookThunk(Xbyak::CodeGenerator& c, u64 hook, u64 id, u64 target) {
    using namespace Xbyak::util;
    const u64 entry = reinterpret_cast<u64>(c.getCurr());
    constexpr u32 frame_size = 0xB8;
    c.sub(rsp, frame_size);
    c.mov(ptr[rsp + 0x00], rdi);
    c.mov(ptr[rsp + 0x08], rsi);
    c.mov(ptr[rsp + 0x10], rdx);
    c.mov(ptr[rsp + 0x18], rcx);
    c.mov(ptr[rsp + 0x20], r8);
    c.mov(ptr[rsp + 0x28], r9);
    for (int i = 0; i < 8; ++i) {
        c.movdqu(ptr[rsp + 0x30 + i * 16], Xbyak::Xmm(i));
    }
    c.mov(ptr[rsp + 0xB0], rax);
    c.mov(rdi, id);
    c.lea(rsi, ptr[rsp]);
    c.lea(rdx, ptr[rsp + frame_size]);
    c.mov(rax, hook);
    c.call(rax);
    c.mov(rdi, ptr[rsp + 0x00]);
    c.mov(rsi, ptr[rsp + 0x08]);
    c.mov(rdx, ptr[rsp + 0x10]);
    c.mov(rcx, ptr[rsp + 0x18]);
    c.mov(r8, ptr[rsp + 0x20]);
    c.mov(r9, ptr[rsp + 0x28]);
    for (int i = 0; i < 8; ++i) {
        c.movdqu(Xbyak::Xmm(i), ptr[rsp + 0x30 + i * 16]);
    }
    c.mov(rax, ptr[rsp + 0xB0]);
    c.add(rsp, frame_size);
    c.mov(r11, target);
    c.jmp(r11);
    return entry;
}

bool Reprotect(u64 addr, u64 size, bool writable, bool executable) {
#ifdef _WIN32
    DWORD old{};
    const DWORD prot = executable ? (writable ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ)
                                  : (writable ? PAGE_READWRITE : PAGE_READONLY);
    return VirtualProtect(reinterpret_cast<void*>(addr), size, prot, &old) != 0;
#else
    const u64 page = addr & ~u64{0xFFF};
    const int prot = PROT_READ | (writable ? PROT_WRITE : 0) | (executable ? PROT_EXEC : 0);
    return mprotect(reinterpret_cast<void*>(page), (addr + size) - page, prot) == 0;
#endif
}

SlotKind KindOf(u64 vtable, u32 index) {
    if (vtable == DeviceVtable) {
        switch (index) {
        case 3:
            return SlotKind::BindingSignature;
        case 4:
            return SlotKind::Shader;
        case 5:
            return SlotKind::PipelineLibrary;
        }
    }
    if (vtable == QueueVtable && (index == 59 || index == 60)) {
        return SlotKind::Pipeline;
    }
    if (vtable == ResourceBuilderVtable && index == 5) {
        return SlotKind::Resource;
    }
    return SlotKind::Plain;
}

void PatchEncoderLocked(u64 encoder, u64 kind) {
    if (!patched_encoders.insert(encoder).second || !Readable(encoder + 8, EncoderHandlers * 8)) {
        return;
    }
    u64* table = reinterpret_cast<u64*>(encoder + 8);
    for (u32 op = 0; op < EncoderHandlers; ++op) {
        const u64 original = table[op];
        if (original < exec_begin || original >= exec_end) {
            continue;
        }
        const u64 id = (kind << 8) | op;
        auto [it, fresh] = handler_thunks.try_emplace({id, original}, 0);
        if (fresh) {
            it->second = EmitHookThunk(*encoder_code, reinterpret_cast<u64>(&IrHook), id, original);
        }
        table[op] = it->second;
    }
}

} // namespace

bool IsActive() {
    return active.load(std::memory_order_relaxed);
}

void NoteGnmCall(const char* function, u64 return_address) {
    if (!IsActive()) {
        return;
    }
    auto* linker = Common::Singleton<Core::Linker>::Instance();
    auto* m = linker->FindByAddress(return_address);
    const std::string caller =
        m ? fmt::format("{}+{:#x}", m->name, return_address - m->GetBaseAddress())
          : fmt::format("{:#x}", return_address);
    std::scoped_lock lock{out_mutex};
    ++gnm_submits[fmt::format("{}@{}", function, caller)];
}

void NoteSubmit(u32 count, const u32* const* dcb_addrs, const u32* dcb_sizes) {
    if (!IsActive() || !dcb_addrs || !dcb_sizes) {
        return;
    }
    std::scoped_lock lock{out_mutex};
    if (submits_logged >= SubmitsLogged) {
        return;
    }
    ++submits_logged;
    std::string list;
    for (u32 i = 0; i < count; ++i) {
        list += fmt::format("{}\"{:#x}+{:#x}\"", i ? "," : "",
                            reinterpret_cast<u64>(dcb_addrs[i]), dcb_sizes[i]);
    }
    std::fprintf(out, "{\"t\":%llu,\"frame\":%llu,\"k\":\"submit\",\"dcbs\":[%s]}\n",
                 static_cast<unsigned long long>(Nanos()),
                 static_cast<unsigned long long>(frame.load()), list.c_str());
}

void InstallIfRequested(Module* module) {
    const char* target = std::getenv("NHLPORT_VTRACE");
    if (!target || module->name != target || code) {
        return;
    }
    if (const char* n = std::getenv("NHLPORT_VTRACE_CALLS"); n && *n) {
        calls_logged_per_slot = std::strtoull(n, nullptr, 10);
    }
    module_base = module->GetBaseAddress();
    module_end = module_base + module->aligned_base_size;
    exec_begin = ~u64{0};
    exec_end = 0;
    for (const auto& phdr : module->elf.GetProgramHeader()) {
        if (phdr.p_memsz == 0) {
            continue;
        }
        const u64 begin = module_base + phdr.p_vaddr;
        const u64 end = begin + phdr.p_memsz;
        if (phdr.p_type == PT_LOAD && (phdr.p_flags & PF_EXEC)) {
            exec_begin = std::min(exec_begin, begin);
            exec_end = std::max(exec_end, end);
        }
    }
    const auto is_code = [&](u64 v) { return v >= exec_begin && v < exec_end && (v & 0xF) == 0; };
    std::map<u64, u32> vtables;
    for (const auto& known : KnownVtables) {
        vtables[module_base + known.offset] = known.slots;
    }

    size_t total_slots = 0;
    for (const auto& [addr, count] : vtables) {
        total_slots += count;
    }
    code = std::make_unique<Xbyak::CodeGenerator>(Common::AlignUp(8192 + total_slots * 400, 4096));
    EmitPostThunk(*code);

    log_dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir);
    const auto path = log_dir / "nhl24_vtrace.txt";
    out = std::fopen(path.string().c_str(), "w");
    if (!out) {
        LOG_ERROR(Loader, "vtable tracer: cannot open {}", path.string());
        return;
    }
    start_time = std::chrono::steady_clock::now();
    std::fprintf(out,
                 "{\"k\":\"module\",\"name\":\"%s\",\"base\":\"%#llx\",\"code_end\":\"%#llx\","
                 "\"vtables\":%zu,\"slots\":%zu}\n",
                 module->name.c_str(), static_cast<unsigned long long>(module_base),
                 static_cast<unsigned long long>(exec_end - module_base), vtables.size(),
                 total_slots);
    for (const auto& [addr, count] : vtables) {
        u64* entries = reinterpret_cast<u64*>(addr);
        const u64 offset = addr - module_base;
        if (!Reprotect(addr, count * 8, true, false)) {
            LOG_ERROR(Loader, "vtable tracer: cannot write vtable at {:#x}", addr);
            continue;
        }
        std::string fns;
        for (u32 s = 0; s < count; ++s) {
            if (!is_code(entries[s])) {
                continue;
            }
            auto slot = std::make_unique<Slot>();
            slot->vtable_offset = offset;
            slot->index = s;
            slot->original = entries[s];
            slot->kind = KindOf(offset, s);
            const u64 id = slots.size();
            entries[s] = EmitHookThunk(*code, reinterpret_cast<u64>(&PreHook), id, slot->original);
            char buf[24];
            std::snprintf(buf, sizeof(buf), "%s\"%u:%#llx\"", fns.empty() ? "" : ",", s,
                          static_cast<unsigned long long>(slot->original - module_base));
            fns += buf;
            slots.push_back(std::move(slot));
        }
        std::fprintf(out, "{\"k\":\"vtable\",\"vt\":\"%#llx\",\"slots\":%u,\"fn\":[%s]}\n",
                     static_cast<unsigned long long>(offset), count, fns.c_str());
    }
    encoder_code = std::make_unique<Xbyak::CodeGenerator>(Common::AlignUp(u64{256 * 400}, 4096));
    std::fflush(out);
    code->setProtectModeRE();
    active = true;
    LOG_INFO(Loader, "vtable tracer: {} vtables, {} slots wrapped in {}", vtables.size(),
             total_slots, module->name);
}

} // namespace Core::VtableTracer

// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <xbyak/xbyak.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include "common/alignment.h"
#include "common/logging/log.h"
#include "common/types.h"
#include "core/module.h"
#include "core/native_rc2.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/renderer_vulkan/native_ir/ir_translator.h"

namespace Core::NativeRc2 {

namespace {

using Vulkan::NativeIr::ListSnapshot;
using Vulkan::NativeIr::Op;

constexpr std::string_view ModuleName = "Engine.Render.Core2.PlatformPs4.prx";
constexpr u64 GraphicsEncoderVtable = 0x201398;
constexpr u32 GraphicsEncoderSlots = 5;
constexpr u32 EncoderHandlers = 55;
constexpr u64 EncoderHandlerTable = 8;
constexpr u64 EncoderDcb = 0x900;
constexpr u64 DcbBegin = 0;
constexpr u64 DcbEnd = 8;
constexpr u64 DcbCursor = 0x10;

constexpr u32 NopDwords = 4;
constexpr u32 NopHeader = (3u << 30) | ((NopDwords - 2) << 16) | (0x10u << 8);
constexpr std::array<u8, 3> EndRecord = {static_cast<u8>(Op::End), 3, 0};

struct Segment {
    u64 dcb = 0;
    u64 begin = 0;
    u64 cursor = 0;
    ListSnapshot* snapshot = nullptr;
};

std::mutex mutex;
std::unordered_map<u64, Segment> segments;
std::unordered_map<u64, u64> cursors_before;
std::map<u64, u64> handler_thunks;
std::unique_ptr<Xbyak::CodeGenerator> slot_code;
std::unique_ptr<Xbyak::CodeGenerator> handler_code;
u64 exec_begin{};
u64 exec_end{};

template <typename T>
T& At(u64 address) {
    return *reinterpret_cast<T*>(address);
}

bool MakeWritable(u64 addr, u64 size) {
#ifdef _WIN32
    DWORD old{};
    return VirtualProtect(reinterpret_cast<void*>(addr), size, PAGE_READWRITE, &old) != 0;
#else
    const u64 page = addr & ~u64{0xFFF};
    return mprotect(reinterpret_cast<void*>(page), (addr + size) - page, PROT_READ | PROT_WRITE) ==
           0;
#endif
}

void AppendRecord(ListSnapshot& snapshot, const u8* record, u16 size) {
    auto& bytes = snapshot.bytes;
    bytes.resize(bytes.size() - EndRecord.size());
    bytes.insert(bytes.end(), record, record + size);
    bytes.insert(bytes.end(), EndRecord.begin(), EndRecord.end());
}

/// Starts a snapshot for the encoder's current DCB segment and writes the NOP that hands it to
/// the GPU thread. False when the segment has no room for the NOP.
bool BeginSegment(u64 dcb, Segment& segment) {
    const u64 cursor = At<u64>(dcb + DcbCursor);
    if (cursor + NopDwords * 4 > At<u64>(dcb + DcbEnd)) {
        return false;
    }
    auto snapshot = std::make_unique<ListSnapshot>();
    snapshot->runs.push_back(0);
    snapshot->bytes.assign(EndRecord.begin(), EndRecord.end());
    const u64 pointer = reinterpret_cast<u64>(snapshot.get());
    u32* nop = reinterpret_cast<u32*>(cursor);
    nop[0] = NopHeader;
    nop[1] = AmdGpu::PM4CmdNop::PayloadType::NativeIrList;
    nop[2] = static_cast<u32>(pointer);
    nop[3] = static_cast<u32>(pointer >> 32);
    At<u64>(dcb + DcbCursor) = cursor + NopDwords * 4;
    segment = {dcb, At<u64>(dcb + DcbBegin), cursor + NopDwords * 4, snapshot.release()};
    return true;
}

void PS4_SYSV_ABI BeforeHandler(u64 encoder, const u8* record) {
    const u64 dcb = At<u64>(encoder + EncoderDcb);
    std::scoped_lock lock{mutex};
    Segment& segment = segments[encoder];
    const bool moved = segment.dcb != dcb || segment.begin != At<u64>(dcb + DcbBegin) ||
                       segment.cursor != At<u64>(dcb + DcbCursor);
    if (moved && !BeginSegment(dcb, segment)) {
        LOG_ERROR(Render_Vulkan, "native RC2: no room for the list NOP, record kept as PM4");
        segments.erase(encoder);
        cursors_before.erase(encoder);
        return;
    }
    segment.snapshot->encoder = encoder;
    const u16 size = *reinterpret_cast<const u16*>(record + 1);
    AppendRecord(*segment.snapshot, record, size);
    cursors_before[encoder] = At<u64>(dcb + DcbCursor);
}

void PS4_SYSV_ABI AfterHandler(u64 encoder) {
    const u64 dcb = At<u64>(encoder + EncoderDcb);
    std::scoped_lock lock{mutex};
    const auto it = cursors_before.find(encoder);
    if (it == cursors_before.end()) {
        return;
    }
    Segment& segment = segments[encoder];
    const u64 begin = At<u64>(dcb + DcbBegin);
    if (segment.dcb == dcb && segment.begin == begin) {
        At<u64>(dcb + DcbCursor) = it->second;
        segment.cursor = it->second;
    } else {
        // The handler filled the segment and the DCB moved on to a new one; the list's NOP is
        // in the old segment, so the new one starts empty.
        At<u64>(dcb + DcbCursor) = begin;
        segment.dcb = dcb;
        segment.begin = begin;
        segment.cursor = begin;
    }
}

/// Calls BeforeHandler(encoder, record), the original handler, then AfterHandler(encoder).
u64 EmitHandlerThunk(Xbyak::CodeGenerator& c, u64 original) {
    using namespace Xbyak::util;
    const u64 entry = reinterpret_cast<u64>(c.getCurr());
    constexpr u32 frame = 0x58;
    c.sub(rsp, frame);
    c.mov(ptr[rsp + 0x00], rdi);
    c.mov(ptr[rsp + 0x08], rsi);
    c.mov(ptr[rsp + 0x10], rdx);
    c.mov(ptr[rsp + 0x18], rcx);
    c.mov(ptr[rsp + 0x20], r8);
    c.mov(ptr[rsp + 0x28], r9);
    c.mov(rax, reinterpret_cast<u64>(&BeforeHandler));
    c.call(rax);
    c.mov(rdi, ptr[rsp + 0x00]);
    c.mov(rsi, ptr[rsp + 0x08]);
    c.mov(rdx, ptr[rsp + 0x10]);
    c.mov(rcx, ptr[rsp + 0x18]);
    c.mov(r8, ptr[rsp + 0x20]);
    c.mov(r9, ptr[rsp + 0x28]);
    c.mov(rax, original);
    c.call(rax);
    c.mov(ptr[rsp + 0x30], rax);
    c.mov(ptr[rsp + 0x38], rdx);
    c.mov(rdi, ptr[rsp + 0x00]);
    c.mov(rax, reinterpret_cast<u64>(&AfterHandler));
    c.call(rax);
    c.mov(rax, ptr[rsp + 0x30]);
    c.mov(rdx, ptr[rsp + 0x38]);
    c.add(rsp, frame);
    c.ret();
    return entry;
}

bool Captured(u32 op) {
    return op != static_cast<u32>(Op::Nop) && op != static_cast<u32>(Op::End);
}

void PS4_SYSV_ABI PatchEncoder(u64 encoder) {
    std::scoped_lock lock{mutex};
    u64* table = reinterpret_cast<u64*>(encoder + EncoderHandlerTable);
    for (u32 op = 0; op < EncoderHandlers; ++op) {
        const u64 handler = table[op];
        if (!Captured(op) || handler < exec_begin || handler >= exec_end) {
            continue;
        }
        auto [it, fresh] = handler_thunks.try_emplace(handler, 0);
        if (fresh) {
            it->second = EmitHandlerThunk(*handler_code, handler);
        }
        table[op] = it->second;
    }
}

/// Calls PatchEncoder(this) and then jumps to the original slot with the arguments intact.
u64 EmitSlotThunk(Xbyak::CodeGenerator& c, u64 original) {
    using namespace Xbyak::util;
    const u64 entry = reinterpret_cast<u64>(c.getCurr());
    constexpr u32 frame = 0xB8;
    c.sub(rsp, frame);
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
    c.mov(rax, reinterpret_cast<u64>(&PatchEncoder));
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
    c.add(rsp, frame);
    c.mov(r11, original);
    c.jmp(r11);
    return entry;
}

} // Anonymous namespace

void InstallIfEnabled(Module* module) {
    const char* enabled = std::getenv("NHLPORT_NATIVE_IR");
    if (!enabled || std::strcmp(enabled, "1") != 0 || module->name != ModuleName || slot_code) {
        return;
    }
    const u64 base = module->GetBaseAddress();
    exec_begin = ~u64{0};
    exec_end = 0;
    for (const auto& phdr : module->elf.GetProgramHeader()) {
        if (phdr.p_type == PT_LOAD && (phdr.p_flags & PF_EXEC)) {
            exec_begin = std::min(exec_begin, base + phdr.p_vaddr);
            exec_end = std::max(exec_end, base + phdr.p_vaddr + phdr.p_memsz);
        }
    }
    slot_code = std::make_unique<Xbyak::CodeGenerator>(4096);
    handler_code =
        std::make_unique<Xbyak::CodeGenerator>(Common::AlignUp(u64{EncoderHandlers * 160}, 4096));
    const u64 vtable = base + GraphicsEncoderVtable;
    if (!MakeWritable(vtable, GraphicsEncoderSlots * 8)) {
        LOG_ERROR(Loader, "native RC2: cannot write the graphics encoder vtable");
        return;
    }
    u64* entries = reinterpret_cast<u64*>(vtable);
    for (u32 s = 0; s < GraphicsEncoderSlots; ++s) {
        if (entries[s] >= exec_begin && entries[s] < exec_end) {
            entries[s] = EmitSlotThunk(*slot_code, entries[s]);
        }
    }
    slot_code->setProtectModeRE();
    LOG_INFO(Loader, "native RC2: graphics command lists go to the native IR translator");
}

} // namespace Core::NativeRc2

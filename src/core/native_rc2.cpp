// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <atomic>
#include <chrono>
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
constexpr u64 DcbCallback = 0x18;
constexpr u64 DcbCallbackData = 0x20;
constexpr u64 ChunkHeadroom = 0x800;

constexpr u32 NopDwords = 5;
constexpr u32 EndNopDwords = 2;
constexpr u32 NopHeader = (3u << 30) | ((NopDwords - 2) << 16) | (0x10u << 8);
constexpr std::array<u8, 3> EndRecord = {static_cast<u8>(Op::End), 3, 0};

struct Segment {
    u64 dcb = 0;
    u64 begin = 0;
    u64 end = 0;
    u64 cursor = 0;
    u64 pending = 0;
    u32 depth = 0;
    bool in_list = false;
    bool emulated = false;
    bool split = false;
    ListSnapshot* snapshot = nullptr;
};

struct alignas(64) EncoderSegments {
    std::mutex mutex;
    std::unordered_map<u64, Segment> segments;
};

constexpr size_t EncoderStripeCount = 16;
std::array<EncoderSegments, EncoderStripeCount> encoder_segments;
std::mutex patch_mutex;
std::mutex signature_mutex;
std::map<u64, u64> handler_thunks;
std::unique_ptr<Xbyak::CodeGenerator> slot_code;
std::unique_ptr<Xbyak::CodeGenerator> handler_code;
u64 exec_begin{};
u64 exec_end{};
std::atomic<u32> chunk_switches{};
u64 module_base{};
u32 native_mask = ~0u;
bool skip_mode{};
AmdGpu::PM4CmdNop::NativeIrPacketMode packet_mode = AmdGpu::PM4CmdNop::NativeIrCompacted;
u64 excluded_signature = ~0ull;
std::unordered_map<u64, u32> signatures;

struct EncoderLockSample {
    using Clock = std::chrono::steady_clock;
    Clock::time_point start{};
    Clock::time_point acquired{};

    ~EncoderLockSample() {
        if (acquired == Clock::time_point{}) {
            return;
        }
        static std::atomic<u64> samples{};
        static std::atomic<u64> wait_ns{};
        static std::atomic<u64> hold_ns{};
        const auto now = Clock::now();
        const auto wait = std::chrono::duration_cast<std::chrono::nanoseconds>(acquired - start);
        const auto hold = std::chrono::duration_cast<std::chrono::nanoseconds>(now - acquired);
        wait_ns.fetch_add(wait.count(), std::memory_order_relaxed);
        hold_ns.fetch_add(hold.count(), std::memory_order_relaxed);
        const u64 count = samples.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count % 4096 == 0) {
            LOG_INFO(Render_Vulkan, "Native encoder mutex: {} samples, wait {} ns, hold {} ns",
                     count, wait_ns.load(std::memory_order_relaxed) / count,
                     hold_ns.load(std::memory_order_relaxed) / count);
        }
    }
};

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

void AppendRecord(ListSnapshot& snapshot, const u8* record, u16 size, u64 encoder) {
    auto& bytes = snapshot.bytes;
    const std::size_t offset = bytes.size() - EndRecord.size();
    bytes.resize(offset);
    bytes.insert(bytes.end(), record, record + size);
    bytes.insert(bytes.end(), EndRecord.begin(), EndRecord.end());
    Vulkan::NativeIr::FreezeRecord(snapshot, offset, encoder);
}

/// Starts a snapshot at the DCB cursor and writes the NOP that hands it to the GPU thread. False
/// when the chunk has no room for the NOP.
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
    nop[4] = packet_mode;
    At<u64>(dcb + DcbCursor) = cursor + NopDwords * 4;
    segment.snapshot = snapshot.release();
    return true;
}

/// Skip mode: marks where the PM4 of a natively drawn list ends.
void EndSegment(u64 dcb) {
    const u64 cursor = At<u64>(dcb + DcbCursor);
    if (cursor + EndNopDwords * 4 > At<u64>(dcb + DcbEnd)) {
        LOG_ERROR(Render_Vulkan, "native RC2: no room for the list end NOP");
        return;
    }
    u32* nop = reinterpret_cast<u32*>(cursor);
    nop[0] = (3u << 30) | ((EndNopDwords - 2) << 16) | (0x10u << 8);
    nop[1] = AmdGpu::PM4CmdNop::PayloadType::NativeIrListEnd;
    At<u64>(dcb + DcbCursor) = cursor + EndNopDwords * 4;
}

/// Moves the packets of [begin, end) that write memory or synchronise to the front of the range and
/// returns their end. Labels the game polls or waits on must still be written once the record's
/// drawing is native.
u64 KeepSideEffects(u64 begin, u64 end) {
    u64 out = begin;
    for (u64 at = begin; at + 4 <= end;) {
        const u32 header = At<u32>(at);
        u64 size = 4;
        bool keep = false;
        if ((header >> 30) == 3) {
            size = 4 * (u64{(header >> 16) & 0x3fff} + 2);
            switch ((header >> 8) & 0xff) {
            case 0x37: // WRITE_DATA
            case 0x3c: // WAIT_REG_MEM
            case 0x40: // COPY_DATA
            case 0x42: // PFP_SYNC_ME
            case 0x46: // EVENT_WRITE
            case 0x47: // EVENT_WRITE_EOP
            case 0x48: // EVENT_WRITE_EOS
            case 0x49: // RELEASE_MEM
            case 0x58: // ACQUIRE_MEM
                keep = true;
                break;
            default:
                break;
            }
        }
        if (at + size > end) {
            break;
        }
        if (keep) {
            std::memmove(reinterpret_cast<void*>(out), reinterpret_cast<const void*>(at), size);
            out += size;
        }
        at += size;
    }
    return out;
}

bool Captured(u8 op) {
    switch (static_cast<Op>(op)) {
    case Op::Nop:
    case Op::End:
    case Op::CallCommandList:
    case Op::GenerateMipmaps:
    case Op::CopyResource:
    case Op::CopySubresource:
    case Op::UpdateSubresource:
    case Op::ResolveSubresource:
        return false;
    default:
        return true;
    }
}

/// Bisect aid: whether a list goes native, by a hash of its first render target (or pipeline)
/// against NHLPORT_NATIVE_IR_MASK (32 buckets).
bool NativeForList(const u8* first) {
    if (!skip_mode || (native_mask == ~0u && excluded_signature == ~0ull)) {
        return true;
    }
    u64 signature = 0;
    u32 info = 0;
    const u8* rec = first;
    for (u32 n = 0; n < 100000 && rec[0] != static_cast<u8>(Op::End); ++n) {
        if (rec[0] == static_cast<u8>(Op::BeginRenderPass)) {
            const u64 color = *reinterpret_cast<const u64*>(rec + 0x13);
            const u64 depth = *reinterpret_cast<const u64*>(rec + 0x53);
            const u64 block = rec[0xf] && color ? color : depth;
            if (block) {
                signature = At<u32>(block);
                info = At<u32>(block + 16);
            }
            break;
        }
        if (rec[0] == static_cast<u8>(Op::Pipeline) && !signature) {
            signature = *reinterpret_cast<const u64*>(rec + 4);
        }
        rec += *reinterpret_cast<const u16*>(rec + 1);
    }
    const u32 bucket = static_cast<u32>((signature * 0x9E3779B97F4A7C15ull) >> 59);
    std::scoped_lock lock{signature_mutex};
    if (signatures.size() < 256 && signatures.try_emplace(signature, bucket).second) {
        LOG_INFO(Render_Vulkan, "native RC2 list bucket {:2} sig {:#x} info {:#x}", bucket,
                 signature, info);
    }
    return signature != excluded_signature && ((native_mask >> bucket) & 1);
}

/// Runs before every handler. Handlers chain to the next record with a tail jump, so this is also
/// the point where the previous record's PM4 is complete: it is dropped, and the record about to
/// run is copied into the encoder's snapshot instead.
void PS4_SYSV_ABI BeforeHandler(u64 encoder, const u8* record) {
    const u64 dcb = At<u64>(encoder + EncoderDcb);
    static const bool use_stripes = [] {
        const auto* value = std::getenv("NHLPORT_NATIVE_ENCODER_STRIPES");
        return !value || *value != '0';
    }();
    const u64 stripe = ((encoder >> 4) ^ (encoder >> 12) ^ (encoder >> 20)) &
                       (EncoderStripeCount - 1);
    auto& encoders = encoder_segments[use_stripes ? stripe : 0];
    static const bool measure_lock = [] {
        const auto* value = std::getenv("NHLPORT_NATIVE_ENCODER_STATS");
        return value && *value == '1';
    }();
    thread_local u32 sequence = 0;
    const bool sample_lock = measure_lock && skip_mode && (++sequence & 1023u) == 0;
    EncoderLockSample timing;
    if (sample_lock) {
        timing.start = EncoderLockSample::Clock::now();
    }
    std::unique_lock lock{encoders.mutex};
    if (sample_lock) {
        timing.acquired = EncoderLockSample::Clock::now();
    }
    Segment& segment = encoders.segments[encoder];
    if (segment.pending) {
        if (segment.dcb == dcb && segment.begin == At<u64>(dcb + DcbBegin) &&
            segment.end == At<u64>(dcb + DcbEnd)) {
            At<u64>(dcb + DcbCursor) = KeepSideEffects(segment.pending, At<u64>(dcb + DcbCursor));
        } else {
            if (chunk_switches.fetch_add(1, std::memory_order_relaxed) < 8) {
                LOG_WARNING(Render_Vulkan, "native RC2: DCB chunk switched inside op {} record",
                            record[0]);
            }
            At<u64>(dcb + DcbCursor) = At<u64>(dcb + DcbBegin);
        }
        segment.pending = 0;
        segment.cursor = At<u64>(dcb + DcbCursor);
    }
    if (!segment.in_list) {
        segment.in_list = true;
        segment.emulated = !NativeForList(record);
    }
    const u8 op = record[0];
    if (op == static_cast<u8>(Op::CallCommandList)) {
        ++segment.depth;
    } else if (op == static_cast<u8>(Op::End)) {
        if (segment.depth > 0) {
            --segment.depth;
        } else {
            if (skip_mode && segment.snapshot) {
                EndSegment(dcb);
            }
            segment.snapshot = nullptr;
            segment.in_list = false;
        }
    }
    if (segment.emulated) {
        return;
    }
    if (!Captured(op)) {
        segment.split = op != static_cast<u8>(Op::Nop) && op != static_cast<u8>(Op::End);
        if (skip_mode && segment.split && segment.snapshot) {
            EndSegment(dcb);
            segment.snapshot = nullptr;
        }
        segment.cursor = At<u64>(dcb + DcbCursor);
        return;
    }
    if (!skip_mode && At<u64>(dcb + DcbEnd) - At<u64>(dcb + DcbCursor) < ChunkHeadroom) {
        const auto chunk_full =
            reinterpret_cast<bool(PS4_SYSV_ABI*)(u64, u32, u64)>(At<u64>(dcb + DcbCallback));
        lock.unlock();
        const bool switched =
            chunk_full && chunk_full(dcb, ChunkHeadroom / 4, At<u64>(dcb + DcbCallbackData));
        lock.lock();
        if (switched && segment.snapshot) {
            segment.cursor = At<u64>(dcb + DcbCursor);
        }
    }
    const u64 begin = At<u64>(dcb + DcbBegin);
    const u64 end = At<u64>(dcb + DcbEnd);
    const u64 cursor = At<u64>(dcb + DcbCursor);
    const bool continues =
        segment.snapshot && (skip_mode ? !segment.split : segment.cursor == cursor);
    segment.split = false;
    if (!continues && !BeginSegment(dcb, segment)) {
        LOG_ERROR(Render_Vulkan, "native RC2: no room for the list NOP, record kept as PM4");
        segment = {};
        return;
    }
    segment.dcb = dcb;
    segment.begin = begin;
    segment.end = end;
    segment.snapshot->encoder = encoder;
    AppendRecord(*segment.snapshot, record, *reinterpret_cast<const u16*>(record + 1), encoder);
    segment.cursor = At<u64>(dcb + DcbCursor);
    segment.pending = skip_mode ? 0 : segment.cursor;
}

/// Calls BeforeHandler(encoder, record) and jumps to the original handler with the arguments
/// intact, leaving the stack as the dispatcher's tail jumps expect it.
u64 EmitHandlerThunk(Xbyak::CodeGenerator& c, u64 original) {
    using namespace Xbyak::util;
    const u64 entry = reinterpret_cast<u64>(c.getCurr());
    constexpr u32 frame = 0x38;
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
    c.add(rsp, frame);
    c.mov(r11, original);
    c.jmp(r11);
    return entry;
}

void PS4_SYSV_ABI PatchEncoder(u64 encoder) {
    // Encoders exist only after createDevice, so this is a safe point for the late install.
    EnsureResourceObserver();
    std::scoped_lock lock{patch_mutex};
    u64* table = reinterpret_cast<u64*>(encoder + EncoderHandlerTable);
    for (u32 op = 0; op < EncoderHandlers; ++op) {
        const u64 handler = table[op];
        if (handler < exec_begin || handler >= exec_end) {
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
    if (!enabled || !*enabled) {
        enabled = "2";
    }
    if (enabled[0] < '1' || enabled[0] > '3' || enabled[1] != '\0' ||
        module->name != ModuleName || slot_code) {
        return;
    }
    packet_mode = static_cast<AmdGpu::PM4CmdNop::NativeIrPacketMode>(enabled[0] - '1');
    skip_mode = packet_mode != AmdGpu::PM4CmdNop::NativeIrCompacted;
    const u64 base = module->GetBaseAddress();
    module_base = base;
    if (const char* mask = std::getenv("NHLPORT_NATIVE_IR_MASK")) {
        native_mask = static_cast<u32>(std::strtoul(mask, nullptr, 16));
    }
    if (const char* exclude = std::getenv("NHLPORT_NATIVE_IR_EXCLUDE")) {
        excluded_signature = std::strtoull(exclude, nullptr, 16);
    }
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

// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <xbyak/xbyak.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include "common/alignment.h"
#include "common/assert.h"
#include "common/diag_log.h"
#include "common/logging/log.h"
#include "common/types.h"
#include "core/memory.h"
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

#ifdef _WIN32
constexpr u64 SharedVectorAllocator = 0x5a16f10;
constexpr u64 SharedVectorBase = 0x10de000000;
constexpr u32 SharedVectorSize = 712000 * 16;
constexpr u64 SharedVectorEnd = SharedVectorBase + SharedVectorSize;
constexpr u64 SharedVectorBaseOffset = 0x100;
constexpr std::array<u8, 27> SharedVectorSignature{
    0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48,
    0x83, 0xec, 0x28, 0x49, 0x89, 0xfd, 0x48, 0x81, 0xc7, 0x90, 0x00, 0x00, 0x00,
};
constexpr size_t SharedVectorPrologueSize = 17;

using AllocateSharedVectors = u64 PS4_SYSV_ABI (*)(u64 manager, u32 id, u32 count);
struct FreeExecutablePage {
    void operator()(u8* page) const {
        VirtualFree(page, 0, MEM_RELEASE);
    }
};
std::unique_ptr<u8, FreeExecutablePage> shared_vector_trampoline;
std::atomic<bool> shared_vector_probe{};
std::atomic<u64> shared_vector_matched_faults{};
std::atomic<u64> shared_vector_read_faults{};
std::atomic<u64> shared_vector_write_faults{};
std::atomic<u64> shared_vector_other_faults{};
std::atomic<u64> shared_vector_first_other_fault{};
std::atomic<u64> shared_vector_first_other_pc{};
std::atomic<u64> shared_vector_allocations{};
std::atomic<u64> shared_vector_allocated_bytes{};
thread_local u64 shared_vector_last_begin{};
thread_local u64 shared_vector_last_end{};

struct SharedVectorRange {
    u32 begin;
    u32 end;
};

struct SharedVectorVerifier {
    std::mutex mutex;
    std::vector<SharedVectorRange> pending;
    std::vector<SharedVectorRange> gpu_pending;
    u64 gpu_bytes{};
    std::vector<SharedVectorRange> publishing;
    std::vector<u8> shadow;
    std::vector<u8> snapshot;
    std::vector<u32> published_at;
    std::array<u64, 8> late_by_age{};
    u64 graphics{};
    u64 compute{};
    u64 mismatches{};
    u64 pending_first_gap{};
    u64 failed_reads{};
    u64 total_bytes{};
    bool seeded{};

    void NoteGpuWrite(u32 begin, u32 end) {
        const std::scoped_lock lock{mutex};
        gpu_pending.push_back({begin, end});
    }

    void Reserve(u32 begin, u32 end) {
        const std::scoped_lock lock{mutex};
        pending.push_back({begin, end});
    }

    // Both publication callers hold the GNM submit lock.
    void Verify(bool async_compute) {
        {
            const std::scoped_lock lock{mutex};
            if (!seeded && pending.empty()) {
                return;
            }
            publishing.swap(pending);
            for (const auto& range : gpu_pending) {
                gpu_bytes += range.end - range.begin;
            }
            publishing.insert(publishing.end(), gpu_pending.begin(), gpu_pending.end());
            gpu_pending.clear();
        }
        snapshot.resize(SharedVectorSize);
        SIZE_T captured{};
        if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(SharedVectorBase),
                               snapshot.data(), snapshot.size(), &captured) ||
            captured != snapshot.size()) {
            {
                const std::scoped_lock lock{mutex};
                pending.insert(pending.end(), publishing.begin(), publishing.end());
                publishing.clear();
            }
            if (++failed_reads == 1) {
                LOG_WARNING(Loader, "SharedVectorBuffer publication: cannot capture the mapping");
            }
            return;
        }
        if (!seeded) {
            shadow = snapshot;
            published_at.assign(SharedVectorSize / 16, 0);
            seeded = true;
            publishing.clear();
            LOG_INFO(Loader, "SharedVectorBuffer publication: seeded at {} submission",
                     async_compute ? "async compute" : "graphics");
            return;
        }
        ++(async_compute ? compute : graphics);
        std::ranges::sort(publishing, {}, &SharedVectorRange::begin);
        const size_t reservations = publishing.size();
        u64 bytes = 0;
        for (size_t i = 0; i < reservations;) {
            auto [begin, end] = publishing[i++];
            while (i < reservations && publishing[i].begin <= end) {
                end = std::max(end, publishing[i++].end);
            }
            std::memcpy(shadow.data() + begin, snapshot.data() + begin, end - begin);
            std::fill(published_at.begin() + begin / 16, published_at.begin() + (end + 15) / 16,
                      static_cast<u32>(graphics + compute));
            bytes += end - begin;
        }
        total_bytes += bytes;
        publishing.clear();

        const u64 submits = graphics + compute;
        const auto count_late_vectors = [&] {
            for (u32 v = 0; v < published_at.size(); ++v) {
                if (std::memcmp(shadow.data() + v * 16, snapshot.data() + v * 16, 16) == 0) {
                    continue;
                }
                const u32 at = published_at[v];
                const u64 age = submits - at;
                const size_t bucket = at == 0     ? 0
                                      : age <= 4  ? age
                                      : age <= 8  ? 5
                                      : age <= 64 ? 6
                                                  : 7;
                ++late_by_age[bucket];
            }
        };
        if (std::memcmp(shadow.data(), snapshot.data(), snapshot.size()) != 0) {
            ++mismatches;
            count_late_vectors();
            const auto [expected, actual] = std::ranges::mismatch(snapshot, shadow);
            const u32 offset = static_cast<u32>(expected - snapshot.begin());
            bool pending_range{};
            {
                const std::scoped_lock lock{mutex};
                pending_range = std::ranges::any_of(pending, [offset](const auto& range) {
                    return range.begin <= offset && offset < range.end;
                });
            }
            pending_first_gap += pending_range;
            if (mismatches <= 8) {
                LOG_WARNING(Loader,
                            "SharedVectorBuffer publication: {} submit {} missing change at "
                            "{:#x}: captured {:#x}, replayed {:#x} ({} reservations, {} bytes, "
                            "first gap in pending range: {})",
                            async_compute ? "async compute" : "graphics", submits,
                            SharedVectorBase + offset, *expected, *actual, reservations, bytes,
                            pending_range);
            }
            shadow.swap(snapshot);
        }
        if (submits % 600 == 0) {
            LOG_INFO(Loader,
                     "SharedVectorBuffer publication: {} graphics, {} compute, {} mismatched, "
                     "{} read faults, {} write faults, {} first gaps pending, {} failed reads, {} "
                     "coalesced bytes ({} GPU "
                     "writeback); changed "
                     "vectors by submits since last reservation 1:{} 2:{} 3:{} 4:{} 5-8:{} "
                     "9-64:{} older:{} never:{}",
                     graphics, compute, mismatches,
                     shared_vector_read_faults.load(std::memory_order_relaxed),
                     shared_vector_write_faults.load(std::memory_order_relaxed), pending_first_gap,
                     failed_reads, total_bytes, gpu_bytes, late_by_age[1], late_by_age[2],
                     late_by_age[3], late_by_age[4], late_by_age[5], late_by_age[6], late_by_age[7],
                     late_by_age[0]);
        }
    }
};
std::unique_ptr<SharedVectorVerifier> shared_vector_verifier;

struct SharedVectorPublisher {
    std::mutex mutex;
    std::vector<SharedVectorRange> pending;
    std::vector<SharedVectorRange> publishing;
    std::vector<SharedVectorBatch> batches;
    u64 published_bytes{};
    u64 published{};

    void Reserve(u32 begin, u32 end) {
        const std::scoped_lock lock{mutex};
        pending.push_back({begin, end});
    }

    // Both callers hold the GNM submit lock, so `publishing` has one user.
    void Publish() {
        {
            const std::scoped_lock lock{mutex};
            if (pending.empty()) {
                return;
            }
            publishing.swap(pending);
        }
        std::ranges::sort(publishing, {}, &SharedVectorRange::begin);
        SharedVectorBatch batch;
        u64 bytes = 0;
        for (size_t i = 0; i < publishing.size();) {
            auto [begin, end] = publishing[i++];
            while (i < publishing.size() && publishing[i].begin <= end) {
                end = std::max(end, publishing[i++].end);
            }
            batch.ranges.emplace_back(begin, end - begin);
            bytes += end - begin;
        }
        publishing.clear();
        batch.bytes.resize(bytes);
        u8* out = batch.bytes.data();
        auto* memory = Core::Memory::Instance();
        for (const auto [offset, size] : batch.ranges) {
            memory->CopySparseMemory(SharedVectorBase + offset, out, size);
            out += size;
        }
        const std::scoped_lock lock{mutex};
        published_bytes += bytes;
        if (++published % 3600 == 0) {
            LOG_INFO(Loader,
                     "SharedVectorBuffer native: {} batches, {} bytes published, {} write faults",
                     published, published_bytes,
                     shared_vector_write_faults.load(std::memory_order_relaxed));
        }
        batches.push_back(std::move(batch));
    }

    std::vector<SharedVectorBatch> Take() {
        const std::scoped_lock lock{mutex};
        return std::exchange(batches, {});
    }
};
std::unique_ptr<SharedVectorPublisher> shared_vector_publisher;

u64 PS4_SYSV_ABI ProbeSharedVectorAllocation(u64 manager, u32 id, u32 count) {
    const auto allocate = reinterpret_cast<AllocateSharedVectors>(shared_vector_trampoline.get());
    const u64 address = allocate(manager, id, count);
    shared_vector_last_begin = shared_vector_last_end = 0;
    const u64 size = u64{count} * 16;
    if (address < SharedVectorBase || address >= SharedVectorEnd || size == 0 ||
        size > SharedVectorEnd - address ||
        *reinterpret_cast<const u64*>(manager + SharedVectorBaseOffset) != SharedVectorBase) {
        return address;
    }
    shared_vector_last_begin = address;
    shared_vector_last_end = address + size;
    const u32 offset = static_cast<u32>(address - SharedVectorBase);
    if (shared_vector_verifier) {
        shared_vector_verifier->Reserve(offset, offset + static_cast<u32>(size));
    }
    if (shared_vector_publisher) {
        shared_vector_publisher->Reserve(offset, offset + static_cast<u32>(size));
    }
    shared_vector_allocated_bytes.fetch_add(size, std::memory_order_relaxed);
    const u64 n = shared_vector_allocations.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 16 || n % 0x4000 == 0) {
        LOG_INFO(
            Loader,
            "SharedVectorBuffer probe: allocation {} id {} [{:#x}, {:#x}); requested {} bytes, "
            "faults {} in latest same-thread range, {} outside (first {:#x} at pc {:#x})",
            n, id, address, address + size,
            shared_vector_allocated_bytes.load(std::memory_order_relaxed),
            shared_vector_matched_faults.load(std::memory_order_relaxed),
            shared_vector_other_faults.load(std::memory_order_relaxed),
            shared_vector_first_other_fault.load(std::memory_order_relaxed),
            shared_vector_first_other_pc.load(std::memory_order_relaxed));
    }
    return address;
}

void WriteAbsoluteJump(u8* code, u64 address) {
    constexpr std::array<u8, 6> jump{0xff, 0x25, 0, 0, 0, 0};
    std::memcpy(code, jump.data(), jump.size());
    std::memcpy(code + jump.size(), &address, sizeof(address));
}
#endif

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

// NHLPORT_G4_RING_PROBE=1: walks the G4GPU draw contexts' InstanceBuffer and InlineVertexBuffer
// rings at every GNM submit (cloud Q17) and records their pages, so the working-set watch can
// tell how many VideoShared faults land in them. Reads only.
namespace G4Rings {
constexpr u64 OwnerGlobal = 0xbbea7f8;
constexpr u64 ContextsBegin = 0x800;
constexpr u64 ContextsEnd = 0x808;
constexpr u64 FrameIndex = 0x230;
constexpr std::array<u64, 2> RingSets{0x2d0, 0x498};
constexpr u64 RingStride = 0x98;
constexpr u64 RingCursor = 0x08;
constexpr u64 RingCapacity = 0x0c;
constexpr u64 RingCpu = 0x18;
constexpr u64 RingPageIndex = 0x20;
constexpr u64 RingPages = 0x28;
constexpr u64 PageStride = 0x58;
constexpr u64 PageCpu = 0x08;
constexpr u64 VideoSharedBase = 0x10d4000000;
constexpr u64 VideoSharedSize = 0x4800000;

std::atomic<u64> eboot_base{0};
std::mutex mutex;
std::map<u64, u64> pages; // CPU base -> capacity
u64 walks{};
u64 contexts{};
u64 current_bytes{};
u64 full_page_bytes{};
u64 outside_video_shared{};
u64 unreadable{};

template <typename T>
bool Read(u64 addr, T& out) {
    if (addr == 0 || !Core::Memory::Instance()->IsValidMapping(addr, sizeof(T))) {
        ++unreadable;
        return false;
    }
    std::memcpy(&out, reinterpret_cast<const void*>(addr), sizeof(T));
    return true;
}

void NotePage(u64 cpu, u64 capacity) {
    if (cpu - VideoSharedBase >= VideoSharedSize) {
        ++outside_video_shared;
    }
    pages.emplace(cpu, capacity);
}

void Walk() {
    const u64 base = eboot_base.load(std::memory_order_relaxed);
    u64 owner{}, begin{}, end{};
    const std::scoped_lock lock{mutex};
    if (!base || !Read(base + OwnerGlobal, owner) || !Read(owner + ContextsBegin, begin) ||
        !Read(owner + ContextsEnd, end) || end < begin || end - begin > 64 * 8) {
        return;
    }
    ++walks;
    contexts += (end - begin) / 8;
    for (u64 slot = begin; slot < end; slot += 8) {
        u64 ctx{};
        u32 frame{};
        if (!Read(slot, ctx) || !Read(ctx + FrameIndex, frame) || frame >= 3) {
            continue;
        }
        for (const u64 set : RingSets) {
            const u64 ring = ctx + set + frame * RingStride;
            u32 index{}, capacity{}, cursor{};
            u64 cpu{}, vector{};
            if (!Read(ring + RingPageIndex, index) || index == ~0u ||
                !Read(ring + RingCapacity, capacity) || !Read(ring + RingCursor, cursor) ||
                !Read(ring + RingCpu, cpu) || !Read(ring + RingPages, vector) || index > 4096) {
                continue;
            }
            for (u32 i = 0; i < index; ++i) {
                u64 page{};
                if (Read(vector + i * PageStride + PageCpu, page)) {
                    NotePage(page, capacity);
                    full_page_bytes += capacity;
                }
            }
            NotePage(cpu, capacity);
            current_bytes += cursor;
        }
    }
    if (walks % 3600 == 0) {
        u64 min_align = ~0ull;
        u64 total = 0;
        for (const auto [cpu, capacity] : pages) {
            min_align = std::min(min_align, cpu & ~(cpu - 1));
            total += capacity;
        }
        LOG_INFO(Loader,
                 "G4 ring probe: {} walks, {:.1f} contexts, {} pages ({} KB, min alignment {:#x}, "
                 "{} outside VideoShared), {:.0f} current-page + {:.0f} full-page bytes per walk, "
                 "{} unreadable",
                 walks, double(contexts) / walks, pages.size(), total >> 10, min_align,
                 outside_video_shared, double(current_bytes) / walks,
                 double(full_page_bytes) / walks, unreadable);
    }
}

bool InRingPage(u64 va) {
    const std::scoped_lock lock{mutex};
    auto it = pages.upper_bound(va);
    if (it == pages.begin()) {
        return false;
    }
    --it;
    return va - it->first < it->second;
}

const bool enabled = [] {
    const char* value = std::getenv("NHLPORT_G4_RING_PROBE");
    return value && std::string_view{value} == "1";
}();
} // namespace G4Rings

} // Anonymous namespace

void InstallSharedVectorProbe(const Module& module) {
#ifdef _WIN32
    const auto enabled = [](const char* name) {
        const char* value = std::getenv(name);
        return value && std::string_view{value} == "1";
    };
    const bool verify = enabled("NHLPORT_SHARED_VECTOR_VERIFY");
    const bool native = !verify && !enabled("NHLPORT_SHARED_VECTOR_PROBE");
    if (module.name != "eboot.bin") {
        return;
    }
    if (G4Rings::enabled) {
        G4Rings::eboot_base.store(module.GetBaseAddress(), std::memory_order_relaxed);
        Diag::SetFaultClassifier("G4 rings", &G4Rings::InRingPage);
        LOG_INFO(Loader, "G4 ring probe: eboot base {:#x}", module.GetBaseAddress());
    }
    const bool in_text = std::ranges::any_of(module.elf.GetProgramHeader(), [](const auto& phdr) {
        return phdr.p_type == PT_LOAD && (phdr.p_flags & PF_EXEC) &&
               phdr.p_vaddr <= SharedVectorAllocator &&
               phdr.p_memsz >= SharedVectorAllocator - phdr.p_vaddr + SharedVectorSignature.size();
    });
    const u64 target = module.GetBaseAddress() + SharedVectorAllocator;
    auto* entry = reinterpret_cast<u8*>(target);
    if (!in_text ||
        std::memcmp(entry, SharedVectorSignature.data(), SharedVectorSignature.size())) {
        LOG_WARNING(Loader, "SharedVectorBuffer probe: allocator signature mismatch");
        return;
    }

    constexpr size_t trampoline_size = SharedVectorPrologueSize + 14;
    std::unique_ptr<u8, FreeExecutablePage> trampoline{static_cast<u8*>(
        VirtualAlloc(nullptr, trampoline_size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))};
    if (!trampoline) {
        LOG_ERROR(Loader, "SharedVectorBuffer probe: cannot allocate trampoline page");
        return;
    }
    std::memcpy(trampoline.get(), entry, SharedVectorPrologueSize);
    WriteAbsoluteJump(trampoline.get() + SharedVectorPrologueSize,
                      target + SharedVectorPrologueSize);
    DWORD trampoline_previous{};
    if (!VirtualProtect(trampoline.get(), trampoline_size, PAGE_EXECUTE_READ,
                        &trampoline_previous) ||
        !FlushInstructionCache(GetCurrentProcess(), trampoline.get(), trampoline_size)) {
        LOG_ERROR(Loader, "SharedVectorBuffer probe: cannot finalize allocator trampoline");
        return;
    }

    DWORD previous{};
    if (!VirtualProtect(entry, SharedVectorPrologueSize, PAGE_EXECUTE_READWRITE, &previous)) {
        LOG_ERROR(Loader, "SharedVectorBuffer probe: cannot patch allocator");
        return;
    }
    shared_vector_trampoline = std::move(trampoline);
    if (verify) {
        shared_vector_verifier = std::make_unique<SharedVectorVerifier>();
    }
    if (native) {
        shared_vector_publisher = std::make_unique<SharedVectorPublisher>();
    }
    std::array<u8, SharedVectorPrologueSize> jump{};
    jump.fill(0x90);
    WriteAbsoluteJump(jump.data(), reinterpret_cast<u64>(&ProbeSharedVectorAllocation));
    std::memcpy(entry, jump.data(), jump.size());
    DWORD unused{};
    ASSERT(VirtualProtect(entry, jump.size(), previous, &unused));
    ASSERT(FlushInstructionCache(GetCurrentProcess(), entry, jump.size()));
    shared_vector_probe.store(true, std::memory_order_release);
    LOG_INFO(Loader,
             "SharedVectorBuffer probe: observing allocator at {:#x}, publication verify {}, "
             "native {}",
             target, verify, native);
#endif
}

void NoteSharedVectorGpuWrite(u64 address, u64 size) {
#ifdef _WIN32
    if (!shared_vector_verifier || address >= SharedVectorEnd ||
        address + size <= SharedVectorBase) {
        return;
    }
    const u64 begin = std::max(address, SharedVectorBase) - SharedVectorBase;
    const u64 end = std::min(address + size, SharedVectorEnd) - SharedVectorBase;
    shared_vector_verifier->NoteGpuWrite(static_cast<u32>(begin), static_cast<u32>(end));
#endif
}

void PublishSharedVectors(bool async_compute) {
#ifdef _WIN32
    if (G4Rings::enabled) {
        G4Rings::Walk();
    }
    if (shared_vector_verifier) {
        shared_vector_verifier->Verify(async_compute);
    }
    if (shared_vector_publisher) {
        shared_vector_publisher->Publish();
    }
#endif
}

bool SharedVectorNativeEnabled() {
#ifdef _WIN32
    return shared_vector_publisher != nullptr;
#else
    return false;
#endif
}

std::vector<SharedVectorBatch> TakeSharedVectorBatches() {
#ifdef _WIN32
    if (shared_vector_publisher) {
        return shared_vector_publisher->Take();
    }
#endif
    return {};
}

void ObserveSharedVectorReadFault(u64 address) {
#ifdef _WIN32
    if (address >= SharedVectorBase && address < SharedVectorEnd) {
        shared_vector_read_faults.fetch_add(1, std::memory_order_relaxed);
    }
#endif
}

void ObserveSharedVectorWriteFault(u64 address, u64 pc) {
#ifdef _WIN32
    if (address >= SharedVectorBase && address < SharedVectorEnd) {
        shared_vector_write_faults.fetch_add(1, std::memory_order_relaxed);
    }
    if (address < SharedVectorBase || address >= SharedVectorEnd ||
        !shared_vector_probe.load(std::memory_order_acquire)) {
        return;
    }
    if (address >= shared_vector_last_begin && address < shared_vector_last_end) {
        shared_vector_matched_faults.fetch_add(1, std::memory_order_relaxed);
    } else {
        shared_vector_other_faults.fetch_add(1, std::memory_order_relaxed);
        u64 empty = 0;
        if (shared_vector_first_other_fault.compare_exchange_strong(empty, address,
                                                                    std::memory_order_relaxed)) {
            shared_vector_first_other_pc.store(pc, std::memory_order_relaxed);
        }
    }
#endif
}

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

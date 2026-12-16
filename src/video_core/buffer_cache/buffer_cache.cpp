// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <magic_enum/magic_enum.hpp>

#include "common/alignment.h"
#include "common/diag_log.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/memory.h"
#include "core/native_rc2.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/buffer_cache/memory_tracker.h"
#include "video_core/buffer_cache/region_definitions.h"
#include "video_core/perf_counters.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

#include <vk_mem_alloc.h>

namespace VideoCore {

static constexpr size_t GDS_BUFFER_SIZE = 64_KB;
static constexpr size_t STREAM_BUFFER_SIZE = 128_MB;

// nhlport (TR P1-B): NHLPORT_OPT_STREAM_COPY=1 sends the read-only guest copies of ObtainBuffer
// to a separate stream buffer in host memory, so they go to system RAM instead of across PCIe
// (BAR). Every other stream_buffer user (LDS, flatbuf, clip planes, detile params) is unchanged.
static bool StreamCopyHostMemory() {
    const char* v = std::getenv("NHLPORT_OPT_STREAM_COPY");
    return v && v[0] == '1';
}

static constexpr auto ARENA_USAGE =
    vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst |
    vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
    vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eVertexBuffer |
    vk::BufferUsageFlagBits::eIndirectBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress;

std::optional<u32> FindMemoryType(const vk::PhysicalDeviceMemoryProperties& properties,
                                  vk::MemoryPropertyFlags wanted, u32 memory_type_bits) {
    for (u32 i = 0; i < properties.memoryTypeCount; ++i) {
        if (((memory_type_bits >> i) & 1) == 0) {
            continue;
        }
        const auto flags = properties.memoryTypes[i].propertyFlags;
        if ((flags & wanted) == wanted) {
            return i;
        }
    }
    return std::nullopt;
}

BufferCache::BufferCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                         Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                         TextureCache& texture_cache_, PageManager& tracker)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      staging_pool{runtime_.GetStagingPool()}, liverpool{liverpool_},
      memory{Core::Memory::Instance()}, parallel_copy{memory}, texture_cache{texture_cache_},
      memory_tracker{std::make_unique<MemoryTracker>(tracker)},
      stream_buffer{instance, scheduler, MemoryType::Stream, STREAM_BUFFER_SIZE},
      gds_buffer{instance, 0, GDS_BUFFER_SIZE, MemoryType::Stream, "GDS Buffer"},
      transfer_semaphore{instance}, memory_semaphore{instance} {
    // nhlport (TR P1-B): host-memory copy target, stream-copy counters and the repeat probe.
    {
        const char* verify_env = std::getenv("NHLPORT_OPT_STREAM_COPY_VERIFY");
        stream_copy_probe = verify_env && verify_env[0] == '1';
        if (StreamCopyHostMemory()) {
            host_stream_buffer = std::make_unique<StreamBuffer>(
                instance, scheduler, MemoryType::HostUncached, STREAM_BUFFER_SIZE);
            // Same rule as the rasterizer's NHLPORT_OPT_STREAM_UNTRACKED (default on). The GPU
            // never writes this buffer, so its reads need no barrier tracking either.
            const char* untracked_env = std::getenv("NHLPORT_OPT_STREAM_UNTRACKED");
            if (!(untracked_env && untracked_env[0] == '0')) {
                runtime.SetUntrackedHostReadBuffer(host_stream_buffer.get());
            }
        }
        stream_copy_stats = host_stream_buffer || stream_copy_probe;
        if (stream_copy_probe) {
            stream_copy_probes.resize(STREAM_COPY_PROBE_ENTRIES);
        }
        if (stream_copy_stats) {
            const StreamBuffer& target = host_stream_buffer ? *host_stream_buffer : stream_buffer;
            VkMemoryPropertyFlags flags{};
            vmaGetAllocationMemoryProperties(instance.GetAllocator(), target.buffer.allocation,
                                             &flags);
            LOG_INFO(Render,
                     "P1-B stream copies: {} buffer, flags {:#x} (device local {}, coherent {}, "
                     "cached {}), repeat probe {}",
                     host_stream_buffer ? "host" : "stream", flags,
                     (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0,
                     (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0,
                     (flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0,
                     stream_copy_probe ? "on" : "off");
        }
    }
    // nhlport (CP60-04): same-tick reuse of read-only stream copies, off unless
    // NHLPORT_OPT_STREAM_REUSE=1; NHLPORT_OPT_STREAM_REUSE_VERIFY=1 hashes instead of reusing.
    {
        const char* env = std::getenv("NHLPORT_OPT_STREAM_REUSE");
        stream_reuse = env && env[0] == '1';
        const char* verify_env = std::getenv("NHLPORT_OPT_STREAM_REUSE_VERIFY");
        stream_reuse_verify = stream_reuse && verify_env && verify_env[0] == '1';
        if (stream_reuse) {
            stream_reuse_entries.resize(STREAM_REUSE_ENTRIES);
            LOG_INFO(Render, "CP60-04 stream copy reuse enabled (verify {})",
                     stream_reuse_verify ? "on: copies every time and compares hashes" : "off");
        }
    }
    // nhlport (CP60-07/08): read-only stream copies on a worker thread, on by default;
    // NHLPORT_GUEST_COPY_WORKER=0 restores the command-thread copies and
    // NHLPORT_GUEST_COPY_WORKER_VERIFY=1 also checks every copy. NHLPORT_OPT_COPY_BATCH (CP60-09b,
    // on unless =0) publishes the copies of one draw's resource binding together.
    {
        const char* env = std::getenv("NHLPORT_GUEST_COPY_WORKER");
        if (!(env && env[0] == '0')) {
            const char* verify_env = std::getenv("NHLPORT_GUEST_COPY_WORKER_VERIFY");
            const bool verify = verify_env && verify_env[0] == '1';
            if (stream_buffer.mapped_data.empty() || !stream_buffer.is_coherent) {
                LOG_WARNING(Render, "CP60-07 copy worker needs a coherent mapped stream buffer, "
                                    "keeping copies on the command thread");
            } else {
                const char* batch_env = std::getenv("NHLPORT_OPT_COPY_BATCH");
                const bool batch = !(batch_env && batch_env[0] == '0');
                copy_worker = std::make_unique<GuestCopyWorker>(memory, verify, batch);
                memory->SetGuestWriteHook(&GuestCopyWorker::GuestWriteHook, copy_worker.get());
                const char* uploads_env = std::getenv("NHLPORT_GUEST_COPY_UPLOADS");
                copy_worker_uploads = uploads_env && uploads_env[0] == '1';
                LOG_INFO(Render, "CP60-07 copy worker enabled (verify {}, uploads {}, batch {})",
                         verify ? "on" : "off", copy_worker_uploads ? "on" : "off",
                         batch ? "on" : "off");
            }
        }
    }
    // nhlport (CP60-09a): memo of the cached ObtainBuffer branch, on unless
    // NHLPORT_OPT_OBTAIN_MEMO=0; NHLPORT_OPT_OBTAIN_MEMO_VERIFY=1 runs the full path on every hit
    // and compares. NHLPORT_OPT_OBTAIN_MEMO=ab follows the in-run A/B arm (CP60-10 M1).
    {
        const auto mode = Diag::ReadSwitch("NHLPORT_OPT_OBTAIN_MEMO", Diag::SwitchMode::On);
        obtain_memo = mode != Diag::SwitchMode::Off;
        obtain_memo_ab = mode == Diag::SwitchMode::Ab;
        const char* verify_env = std::getenv("NHLPORT_OPT_OBTAIN_MEMO_VERIFY");
        obtain_memo_verify = obtain_memo && verify_env && verify_env[0] == '1';
        if (obtain_memo) {
            obtain_memo_entries.resize(OBTAIN_MEMO_ENTRIES);
            LOG_INFO(Render, "CP60-09a obtain memo enabled (verify {}, A/B arm {})",
                     obtain_memo_verify ? "on: runs the full path on every hit and compares"
                                        : "off",
                     obtain_memo_ab ? "on" : "off");
        }
    }
    // nhlport: readback copies on a second queue (NHLPORT_READBACK_DRAIN=1 restores Finish()).
    {
        const char* env = std::getenv("NHLPORT_READBACK_DRAIN");
        transfer_readbacks = instance.HasTransferQueue() && !(env && env[0] == '1');
        if (transfer_readbacks) {
            const vk::CommandPoolCreateInfo pool_ci = {
                .flags = vk::CommandPoolCreateFlagBits::eTransient |
                         vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
                .queueFamilyIndex = instance.GetGraphicsQueueFamilyIndex(),
            };
            auto [pool_result, pool] = instance.GetDevice().createCommandPoolUnique(pool_ci);
            ASSERT_MSG(pool_result == vk::Result::eSuccess, "Failed to create transfer pool: {}",
                       vk::to_string(pool_result));
            transfer_pool = std::move(pool);
            const vk::CommandBufferAllocateInfo alloc_info = {
                .commandPool = *transfer_pool,
                .level = vk::CommandBufferLevel::ePrimary,
                .commandBufferCount = 1,
            };
            const auto alloc_result =
                instance.GetDevice().allocateCommandBuffers(&alloc_info, &transfer_cmdbuf);
            ASSERT_MSG(alloc_result == vk::Result::eSuccess, "Failed to allocate transfer cmdbuf");
            LOG_INFO(Render, "Readbacks use the transfer queue (per-range submission waits)");
            // Async readback is on by default; NHLPORT_ASYNC_READBACK=0 restores the blocking path.
            const char* async_env = std::getenv("NHLPORT_ASYNC_READBACK");
            async_readbacks = !(async_env && async_env[0] == '0');
            // Readback merge (T0-08) is on by default; NHLPORT_READBACK_MERGE=0 turns it off.
            const char* merge_env = std::getenv("NHLPORT_READBACK_MERGE");
            merge_readbacks = async_readbacks && !(merge_env && merge_env[0] == '0');
            if (async_readbacks) {
                std::array<vk::CommandBuffer, MAX_PENDING_READBACKS> slot_cmdbufs{};
                const vk::CommandBufferAllocateInfo slot_alloc_info = {
                    .commandPool = *transfer_pool,
                    .level = vk::CommandBufferLevel::ePrimary,
                    .commandBufferCount = static_cast<u32>(MAX_PENDING_READBACKS),
                };
                const auto slot_alloc_result = instance.GetDevice().allocateCommandBuffers(
                    &slot_alloc_info, slot_cmdbufs.data());
                ASSERT_MSG(slot_alloc_result == vk::Result::eSuccess,
                           "Failed to allocate readback cmdbufs");
                for (size_t i = 0; i < MAX_PENDING_READBACKS; ++i) {
                    readback_slots[i].cmdbuf = slot_cmdbufs[i];
                }
                readback_thread =
                    std::jthread(std::bind_front(&BufferCache::ReadbackThread, this));
                LOG_INFO(Render, "Readback waits run off the GPU thread (async readback, merge {})",
                         merge_readbacks ? "on" : "off");
            }
        }
    }
    const vk::BufferCreateInfo probe_ci = {
        .flags =
            vk::BufferCreateFlagBits::eSparseBinding | vk::BufferCreateFlagBits::eSparseResidency,
        .size = ARENA_PAGE_SIZE,
        .usage = ARENA_USAGE,
        .sharingMode = vk::SharingMode::eExclusive,
    };
    const vk::DeviceBufferMemoryRequirements req_info = {
        .pCreateInfo = &probe_ci,
    };
    const auto device = instance.GetDevice();
    const auto reqs = device.getBufferMemoryRequirements(req_info).memoryRequirements;
    block_size = Common::AlignUp(std::max<u64>(reqs.alignment, MIN_BLOCK_SIZE), reqs.alignment);
    ASSERT_MSG(std::popcount(block_size) == 1, "Sparse block size {} is not a power of 2",
               block_size);
    block_shift = std::bit_width(block_size) - 1;
    blocks_per_arena_page = ARENA_PAGE_SIZE / block_size;
    blocks_per_arena_page_shift = ARENA_PAGE_BITS - block_shift;
    arena_memory_type_index =
        FindMemoryType(instance.GetMemoryProperties(), vk::MemoryPropertyFlagBits::eDeviceLocal,
                       reqs.memoryTypeBits)
            .value();
    const auto& memory_props = instance.GetMemoryProperties();
    const u32 arena_heap = memory_props.memoryTypes[arena_memory_type_index].heapIndex;
    for (u32 i = 0; i < memory_props.memoryTypeCount; ++i) {
        if (((reqs.memoryTypeBits >> i) & 1) != 0 &&
            memory_props.memoryTypes[i].heapIndex != arena_heap) {
            arena_fallback_memory_type_index = i;
            break;
        }
    }

    const u64 bda_pagetable_size =
        (blocks_per_arena_page * NUM_ARENA_PAGES) * sizeof(vk::DeviceAddress);
    fault_manager = std::make_unique<FaultManager>(instance, scheduler, *this, block_shift,
                                                   blocks_per_arena_page * NUM_ARENA_PAGES);
    bda_pagetable_buffer = std::make_unique<Buffer>(
        instance, 0, bda_pagetable_size, MemoryType::DeviceLocal, "BDA Page Table Buffer");
    runtime.FillBuffer(bda_pagetable_buffer.get(), 0u, bda_pagetable_size, 0u);
}

BufferCache::~BufferCache() {
    if (readback_thread.joinable()) {
        readback_thread.request_stop();
        readback_thread.join();
    }
    if (copy_worker) {
        memory->SetGuestWriteHook(nullptr, nullptr);
        copy_worker.reset();
    }
    for (auto& slot : readback_slots) {
        if (slot.state.load(std::memory_order_acquire) != PendingReadback::State::Free) {
            slot.waiter.done->release();
        }
    }
}

void BufferCache::TickFrame() {
    if (std::exchange(fault_process_pending, false)) {
        fault_manager->ProcessFaultBuffer();
    }
}

void BufferCache::InvalidateMemory(VAddr device_addr, u64 size, bool assume_locks) {
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        VideoCore::Perf::DrawLog(fmt::format(
            "buf-inval f{} addr {:#x} size {:#x} gpumod {} thread {}",
            VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), device_addr, size,
            IsRegionGpuModified(device_addr, size) ? 1 : 0, Common::GetCurrentThreadName()));
    }
    memory_tracker->InvalidateRegion(device_addr, size, [this, device_addr, size, assume_locks] {
        ReadMemory(device_addr, size, true, assume_locks);
    });
}

void BufferCache::ReadMemory(VAddr device_addr, u64 size, bool is_write, bool assume_locks) {
    // nhlport: which guest regions force GPU->CPU readbacks (first 40, then every 1000th)
    {
        static std::atomic<u64> count{0};
        const u64 n = count.fetch_add(1, std::memory_order_relaxed);
        if (n < 40 || n % 1000 == 0) {
            LOG_INFO(Render, "readback #{}: addr {:#x} size {:#x} {} thread {} pm4 {:#x}", n, device_addr,
                     size, is_write ? "cpu-write" : "cpu-read", Common::GetCurrentThreadName(),
                     VideoCore::Perf::current_pm4);
        }
    }
    (is_write ? Diag::C::readback_cpu_write : Diag::C::readback_cpu_read)
        .fetch_add(1, std::memory_order_relaxed);
    const auto download_window = [this, device_addr, size](ReadbackWaiter* waiter) {
        const u32 first_block = device_addr >> block_shift;
        const u32 last_block = (device_addr + size - 1) >> block_shift;
        const auto* arena = GetArena(first_block, last_block);

        // GPU-modified ranges come as many small scattered islands,
        // so the download is widened to a window around the request
        constexpr u64 WindowSize = 512_KB;
        const VAddr arena_end = arena->cpu_addr + arena->size_bytes;
        const VAddr window_start =
            std::max<VAddr>(Common::AlignDown(device_addr, WindowSize), arena->cpu_addr);
        const VAddr window_end = std::min<VAddr>(
            std::max<VAddr>(window_start + WindowSize, device_addr + size), arena_end);
        return DownloadMemory(arena, window_start, window_end - window_start, waiter);
    };
    const auto flush_request = [this, &download_window, device_addr, size, is_write] {
        download_window(nullptr);
        if (is_write) {
            memory_tracker->MarkRegionAsCpuModified(device_addr, size);
        }
    };
    if (assume_locks) {
        flush_request();
        return;
    }
    if (!async_readbacks) {
        liverpool->SendCommand<true>(flush_request);
        return;
    }
    // nhlport (NHLPORT_ASYNC_READBACK): the GPU thread submits the copy and moves on; this thread
    // is released once the data is in guest memory and the pages are unprotected.
    std::binary_semaphore done{0};
    ReadbackWaiter waiter{&done, device_addr, size, is_write};
    liverpool->SendCommand<false>([this, &download_window, &waiter] {
        if (download_window(&waiter) != DownloadResult::Async) {
            if (waiter.is_write) {
                memory_tracker->MarkRegionAsCpuModified(waiter.fault_addr, waiter.fault_size);
            }
            waiter.done->release();
        }
    });
    u32 waited_s = 0;
    while (!done.try_acquire_for(std::chrono::seconds(5))) {
        waited_s += 5;
        LOG_WARNING(Render, "readback: thread {} waited {}s for its data",
                    Common::GetCurrentThreadName(), waited_s);
    }
}

bool BufferCache::InlineData(VAddr address, const void* data, u32 num_bytes) {
    if (address % 4 != 0 || num_bytes % 4 != 0 || num_bytes == 0 || num_bytes > 65536) {
        return false;
    }
    // Labels outside the guest mappings (e.g. emulator-side addresses above the GPU range) keep
    // the plain store; TryWriteBacking asserts on them.
    if (!memory->IsValidGpuMapping(address, num_bytes) || !memory->IsValidMapping(address, num_bytes)) {
        return false;
    }
    ResolvePendingReadbacks(address, num_bytes, true);
    if (!memory->TryWriteBacking(std::bit_cast<void*>(address), data, num_bytes)) {
        return false;
    }
    if (IsRegionGpuModified(address, num_bytes)) {
        // The GPU copy is authoritative; patch it so shaders and later readbacks see the write.
        const auto [buffer, offset] = ObtainBuffer(address, num_bytes, true);
        runtime.InlineData(buffer, offset, data, num_bytes);
        return true;
    }
    // nhlport: a resident GPU copy gets the value as well instead of marking the page
    // CPU-modified. The next upload of a CPU-modified page copies the whole host page over
    // GPU-written ranges that share it, and unlike a guest write this path has no readback first:
    // NHL 24 keeps its fence labels next to the tile counters and indirect dispatch arguments of
    // the deferred lighting, which lost tile columns (black rectangles) in cutscenes whenever the
    // dynamic resolution changed between frames.
    const u64 first_block = address >> block_shift;
    const u64 last_block = (address + num_bytes - 1) >> block_shift;
    bool resident = true;
    resident_ranges.ForEachGap(first_block, last_block + 1, [&](u64, u64) { resident = false; });
    if (!resident) {
        memory_tracker->MarkRegionAsCpuModified(address, num_bytes);
        if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
            VideoCore::Perf::DrawLog(fmt::format(
                "inline f{} addr {:#x} size {} not-resident cpu-marked",
                VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), address, num_bytes));
        }
        return true;
    }
    const auto* arena = GetArena(first_block, last_block);
    runtime.InlineData(arena, arena->Offset(address), data, num_bytes);
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        VideoCore::Perf::DrawLog(fmt::format("inline f{} addr {:#x} size {} gpu-patched",
                                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                             address, num_bytes));
    }
    return true;
}

void BufferCache::NoteGpuWrite(VAddr device_addr, u64 size) {
    const u64 tick = scheduler.CurrentTick();
    const u64 first = device_addr >> WRITE_TICK_WINDOW_BITS;
    const u64 last = (device_addr + size - 1) >> WRITE_TICK_WINDOW_BITS;
    for (u64 w = first; w <= last; ++w) {
        gpu_write_ticks[w] = tick;
    }
}

BufferCache::DownloadResult BufferCache::DownloadMemory(const Buffer* arena, VAddr device_addr,
                                                        u64 size, ReadbackWaiter* waiter) {
    // nhlport (NHLPORT_READBACK_MERGE): a fault-driven readback does not wait for in-flight
    // readbacks of the same window. Their ranges are already out of gpu_modified_ranges, so the
    // new copy only takes ranges written since; the transfer queue and the completion thread keep
    // the two in order. The window is unprotected only by the last readback of it to finalize.
    const bool merge_submit = waiter && async_readbacks && merge_readbacks;
    if (!merge_submit) {
        ResolvePendingReadbacks(device_addr, size);
    }
    boost::container::small_vector<vk::BufferCopy, 1> copies;
    u64 total_size_bytes = 0;
    const VAddr arena_base = arena->cpu_addr;
    memory_tracker->ForEachDownloadRange<false>(device_addr, size, [&](u64 address, u64 size) {
        const auto add_download = [&](VAddr start, VAddr end) {
            const u64 new_offset = start - arena_base;
            const u64 new_size = end - start;
            copies.push_back(vk::BufferCopy{
                .srcOffset = new_offset,
                .dstOffset = total_size_bytes,
                .size = new_size,
            });
            // Align up to avoid cache conflicts
            constexpr u64 align = 64ULL;
            constexpr u64 mask = ~(align - 1ULL);
            total_size_bytes += (new_size + align - 1) & mask;
        };
        gpu_modified_ranges.ForEachInRange(address, size, add_download);
        gpu_modified_ranges.Subtract(address, size);
        BumpObtainMemoGeneration(address, address + size);
    });
    // nhlport: the submission that has to be complete before the copy may read the data.
    u64 max_tick = 0;
    bool ticks_known = true;
    for (const auto& copy : copies) {
        const VAddr start = arena_base + copy.srcOffset;
        const u64 first = start >> WRITE_TICK_WINDOW_BITS;
        const u64 last = (start + copy.size - 1) >> WRITE_TICK_WINDOW_BITS;
        for (u64 w = first; w <= last; ++w) {
            const auto it = gpu_write_ticks.find(w);
            if (it == gpu_write_ticks.end()) {
                ticks_known = false;
            } else {
                max_tick = std::max(max_tick, it->second);
            }
        }
    }
    if (ticks_known) {
        VideoCore::Perf::readback_tick_known.fetch_add(1, std::memory_order_relaxed);
        if (max_tick < scheduler.CurrentTick()) {
            VideoCore::Perf::readback_tick_old.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (total_size_bytes == 0) {
        if (merge_submit) {
            // Nothing new to download: the fault waits for the pending readback of its window.
            if (PendingReadback* pending = FindCoveringReadback(arena, device_addr, size, nullptr)) {
                pending->extra_waiters.push_back(*waiter);
                NoteReadbackMerge(false);
                return DownloadResult::Async;
            }
            ResolvePendingReadbacks(device_addr, size);
        }
        return DownloadResult::None;
    }
    const bool async = waiter && async_readbacks;
    const auto download =
        staging_pool.Request(total_size_bytes, VideoCore::MemoryType::HostCached, 0, async);
    for (auto& copy : copies) {
        copy.dstOffset += download.offset;
    }
    VideoCore::Perf::readback_calls.fetch_add(1, std::memory_order_relaxed);
    VideoCore::Perf::readback_bytes.fetch_add(total_size_bytes, std::memory_order_relaxed);
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        std::string ranges;
        for (size_t i = 0; i < copies.size() && i < 8; ++i) {
            ranges += fmt::format(" [{:#x}+{:#x}]", arena_base + copies[i].srcOffset, copies[i].size);
        }
        VideoCore::Perf::DrawLog(fmt::format(
            "readback f{} window {:#x}+{:#x} ranges {} bytes {} max_tick {} known {} current {} thread {}:{}",
            VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), device_addr, size,
            copies.size(), total_size_bytes, max_tick, ticks_known ? 1 : 0, scheduler.CurrentTick(),
            Common::GetCurrentThreadName(), ranges));
    }
    // nhlport: which GPU-written ranges a readback actually downloads (first 40, then every 500th)
    if (Diag::Enabled()) {
        static std::atomic<u64> count{0};
        const u64 n = count.fetch_add(1, std::memory_order_relaxed);
        if (n < 40 || n % 500 == 0) {
            std::string ranges;
            for (size_t i = 0; i < copies.size() && i < 6; ++i) {
                ranges += fmt::format(" [{:#x}+{:#x}]", arena_base + copies[i].srcOffset, copies[i].size);
            }
            LOG_INFO(Render, "readback ranges #{}: window {:#x}+{:#x} -> {} ranges, {} bytes:{}{}", n, device_addr,
                     size, copies.size(), total_size_bytes, ranges, copies.size() > 6 ? " ..." : "");
        }
    }
    if (async) {
        SubmitAsyncReadback(arena, device_addr, size, {copies.data(), copies.size()}, download,
                            ticks_known, max_tick, *waiter);
        return DownloadResult::Async;
    }
    if (transfer_readbacks) {
        const u64 signal_value = SubmitReadbackCopy(
            transfer_cmdbuf, arena, download, {copies.data(), copies.size()}, ticks_known,
            max_tick);
        VideoCore::Perf::gpu_waits.fetch_add(1, std::memory_order_relaxed);
        const auto wait_start = std::chrono::steady_clock::now();
        transfer_semaphore.Wait(signal_value);
        const auto waited_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - wait_start)
                                   .count();
        VideoCore::Perf::gpu_stall_ns.fetch_add(waited_ns, std::memory_order_relaxed);
        Diag::C::readback_wait_ns.fetch_add(static_cast<u64>(waited_ns), std::memory_order_relaxed);
        if (waited_ns > 1000000000LL) {
            LOG_WARNING(Render, "readback waited {} ms: graphics tick {} (current {}, known {}), "
                                "transfer value {} (known {}), {} ranges {} bytes, window {:#x}",
                        waited_ns / 1000000, max_tick, scheduler.CurrentTick(),
                        scheduler.GetWorkSemaphore()->KnownGpuTick(), signal_value,
                        transfer_semaphore.KnownGpuTick(), copies.size(), total_size_bytes,
                        device_addr);
        }
    } else {
        runtime.CopyBuffer(arena, download.buffer, copies);
        const auto finish_start = std::chrono::steady_clock::now();
        scheduler.Finish();
        Diag::C::readback_wait_ns.fetch_add(
            static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now() - finish_start)
                                 .count()),
            std::memory_order_relaxed);
    }

    download.buffer->Invalidate(download.offset, download.size);
    for (const auto& copy : copies) {
        auto* dst_addr = std::bit_cast<u8*>(arena_base + copy.srcOffset);
        memory->TryWriteBacking(dst_addr, download.mapped + (copy.dstOffset - download.offset),
                                copy.size);
        Core::NativeRc2::NoteSharedVectorGpuWrite(arena_base + copy.srcOffset, copy.size);
    }
    memory_tracker->UnmarkRegionAsGpuModified(device_addr, size, false);
    return DownloadResult::Sync;
}

u64 BufferCache::SubmitReadbackCopy(vk::CommandBuffer cmdbuf, const Buffer* arena,
                                    const Vulkan::StagingBufferRef& download,
                                    std::span<const vk::BufferCopy> copies, bool ticks_known,
                                    u64& max_tick) {
    // Writes still sitting in the open command buffer must be submitted first; their
    // submission signals CurrentTick(). Anything older is already in flight or done.
    if (!ticks_known || max_tick >= scheduler.CurrentTick()) {
        max_tick = scheduler.CurrentTick();
        Vulkan::SubmitInfo info{};
        scheduler.Flush(info);
    }
    const auto reset_result = cmdbuf.reset();
    ASSERT(reset_result == vk::Result::eSuccess);
    const vk::CommandBufferBeginInfo begin_info = {
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };
    const auto begin_result = cmdbuf.begin(begin_info);
    ASSERT(begin_result == vk::Result::eSuccess);
    cmdbuf.copyBuffer(arena->Handle(), download.buffer->Handle(),
                      vk::ArrayProxy<const vk::BufferCopy>(static_cast<u32>(copies.size()),
                                                           copies.data()));
    const auto end_result = cmdbuf.end();
    ASSERT(end_result == vk::Result::eSuccess);

    const u64 signal_value = transfer_semaphore.NextTick();
    const vk::Semaphore wait_sem = scheduler.GetWorkSemaphore()->Handle();
    const vk::Semaphore signal_sem = transfer_semaphore.Handle();
    const vk::PipelineStageFlags wait_stage = vk::PipelineStageFlagBits::eTransfer;
    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .waitSemaphoreValueCount = 1,
        .pWaitSemaphoreValues = &max_tick,
        .signalSemaphoreValueCount = 1,
        .pSignalSemaphoreValues = &signal_value,
    };
    const vk::SubmitInfo submit_info = {
        .pNext = &timeline_si,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &wait_sem,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmdbuf,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &signal_sem,
    };
    {
        std::scoped_lock lk{Vulkan::Scheduler::submit_mutex};
        const auto submit_result = instance.GetTransferQueue().submit(submit_info);
        ASSERT_MSG(submit_result == vk::Result::eSuccess, "Readback submit failed: {}",
                   vk::to_string(submit_result));
    }
    return signal_value;
}

namespace {
struct AsyncReadbackStats {
    std::atomic<u64> submitted{0};
    std::atomic<u64> dependency_waits{0};
    std::atomic<u64> dependency_wait_ns{0};
    std::atomic<u64> redownloads{0};
    std::atomic<u32> max_depth{0};
};
AsyncReadbackStats async_readback_stats;
std::atomic<u64> readback_slot_waits{0};
std::atomic<u64> readback_merged_attach{0};
std::atomic<u64> readback_merged_handoff{0};
} // namespace

void BufferCache::NoteReadbackMerge(bool handoff) {
    (handoff ? readback_merged_handoff : readback_merged_attach)
        .fetch_add(1, std::memory_order_relaxed);
}

BufferCache::PendingReadback* BufferCache::FindCoveringReadback(const Buffer* arena,
                                                                 VAddr device_addr, u64 size,
                                                                 const PendingReadback* exclude) {
    PendingReadback* newest{};
    for (auto& slot : readback_slots) {
        if (&slot == exclude ||
            slot.state.load(std::memory_order_acquire) == PendingReadback::State::Free ||
            slot.arena != arena || slot.start > device_addr ||
            slot.start + slot.size < device_addr + size) {
            continue;
        }
        if (!newest || slot.signal_value > newest->signal_value) {
            newest = &slot;
        }
    }
    return newest;
}

void BufferCache::SubmitAsyncReadback(const Buffer* arena, VAddr device_addr, u64 size,
                                      std::span<const vk::BufferCopy> copies,
                                      const Vulkan::StagingBufferRef& download, bool ticks_known,
                                      u64 max_tick, const ReadbackWaiter& waiter) {
    PendingReadback& slot = AcquireReadbackSlot();
    slot.signal_value =
        SubmitReadbackCopy(slot.cmdbuf, arena, download, copies, ticks_known, max_tick);
    slot.arena = arena;
    slot.start = device_addr;
    slot.size = size;
    slot.download = download;
    slot.copies.assign(copies.begin(), copies.end());
    slot.waiter = waiter;
    slot.state.store(PendingReadback::State::InFlight, std::memory_order_relaxed);
    const u32 depth = readbacks_in_flight.fetch_add(1, std::memory_order_release) + 1;
    auto& stats = async_readback_stats;
    if (depth > stats.max_depth.load(std::memory_order_relaxed)) {
        stats.max_depth.store(depth, std::memory_order_relaxed);
    }
    const u64 n = stats.submitted.fetch_add(1, std::memory_order_relaxed);
    if (n < 10 || n % 1000 == 0) {
        LOG_INFO(Render,
                 "async readback #{}: depth {} (max {}), dependency waits {} ({} ms), "
                 "re-downloads {}, slot-full waits {}, merged {} attached / {} handed on",
                 n, depth, stats.max_depth.load(std::memory_order_relaxed),
                 stats.dependency_waits.load(std::memory_order_relaxed),
                 stats.dependency_wait_ns.load(std::memory_order_relaxed) / 1000000,
                 stats.redownloads.load(std::memory_order_relaxed),
                 readback_slot_waits.load(std::memory_order_relaxed),
                 readback_merged_attach.load(std::memory_order_relaxed),
                 readback_merged_handoff.load(std::memory_order_relaxed));
    }
    {
        std::scoped_lock lk{readback_mutex};
        readback_queue.push_back(&slot);
    }
    readback_cv.notify_one();
}

BufferCache::PendingReadback& BufferCache::AcquireReadbackSlot() {
    PendingReadback* oldest{};
    for (auto& slot : readback_slots) {
        if (slot.state.load(std::memory_order_acquire) == PendingReadback::State::Free) {
            return slot;
        }
        if (!oldest || slot.signal_value < oldest->signal_value) {
            oldest = &slot;
        }
    }
    if (oldest->state.load(std::memory_order_acquire) == PendingReadback::State::InFlight) {
        readback_slot_waits.fetch_add(1, std::memory_order_relaxed);
    }
    WaitReadback(*oldest);
    FinalizeReadback(*oldest);
    return *oldest;
}

void BufferCache::WaitReadback(PendingReadback& slot) {
    using State = PendingReadback::State;
    if (slot.state.load(std::memory_order_acquire) != State::InFlight) {
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    while (slot.state.load(std::memory_order_acquire) == State::InFlight) {
        slot.state.wait(State::InFlight, std::memory_order_acquire);
    }
    const u64 waited_ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                               std::chrono::steady_clock::now() - start)
                                               .count());
    async_readback_stats.dependency_waits.fetch_add(1, std::memory_order_relaxed);
    async_readback_stats.dependency_wait_ns.fetch_add(waited_ns, std::memory_order_relaxed);
    Diag::C::readback_wait_ns.fetch_add(waited_ns, std::memory_order_relaxed);
}

void BufferCache::ResolvePendingReadbacks(VAddr device_addr, u64 size, bool data_only) {
    if (readbacks_in_flight.load(std::memory_order_acquire) == 0) {
        return;
    }
    const VAddr end = device_addr + size;
    for (auto& slot : readback_slots) {
        if (slot.state.load(std::memory_order_acquire) == PendingReadback::State::Free ||
            slot.start >= end || slot.start + slot.size <= device_addr) {
            continue;
        }
        if (data_only && std::ranges::none_of(slot.copies, [&](const vk::BufferCopy& copy) {
                const VAddr copy_start = slot.arena->cpu_addr + copy.srcOffset;
                return copy_start < end && copy_start + copy.size > device_addr;
            })) {
            continue;
        }
        WaitReadback(slot);
        FinalizeReadback(slot);
    }
}

void BufferCache::FinalizeReadyReadbacks() {
    for (auto& slot : readback_slots) {
        if (slot.state.load(std::memory_order_acquire) == PendingReadback::State::Ready) {
            FinalizeReadback(slot);
        }
    }
}

void BufferCache::FinalizeReadback(PendingReadback& slot) {
    staging_pool.FreeDeferred(slot.download);
    const ReadbackWaiter waiter = slot.waiter;
    const auto extra_waiters = std::move(slot.extra_waiters);
    slot.extra_waiters.clear();
    const Buffer* arena = slot.arena;
    const VAddr start = slot.start;
    const u64 size = slot.size;
    slot.copies.clear();
    BumpObtainMemoGeneration(start, start + size);
    slot.state.store(PendingReadback::State::Free, std::memory_order_relaxed);
    readbacks_ready.fetch_sub(1, std::memory_order_relaxed);
    readbacks_in_flight.fetch_sub(1, std::memory_order_release);
    // nhlport (NHLPORT_READBACK_MERGE): this readback's data is in guest memory. If a newer one
    // covers the window, it does the re-download and the unprotect, and releases these waiters.
    if (merge_readbacks) {
        if (PendingReadback* next = FindCoveringReadback(arena, start, size, &slot)) {
            next->extra_waiters.push_back(waiter);
            next->extra_waiters.insert(next->extra_waiters.end(), extra_waiters.begin(),
                                       extra_waiters.end());
            NoteReadbackMerge(true);
            return;
        }
    }
    // GPU writes recorded into the window after the copy was submitted are newer than the data
    // just written back; the pages are still GPU-modified, so download those ranges as well.
    if (DownloadMemory(arena, start, size) == DownloadResult::None) {
        memory_tracker->UnmarkRegionAsGpuModified(start, size, false);
    } else {
        async_readback_stats.redownloads.fetch_add(1, std::memory_order_relaxed);
    }
    const auto release = [this](const ReadbackWaiter& w) {
        if (w.is_write) {
            memory_tracker->MarkRegionAsCpuModified(w.fault_addr, w.fault_size);
        }
        w.done->release();
    };
    release(waiter);
    for (const auto& w : extra_waiters) {
        release(w);
    }
}

void BufferCache::ReadbackThread(std::stop_token stoken) {
    Common::SetCurrentThreadName("shadPS4:GpuReadbackCompletion");
    while (true) {
        PendingReadback* slot{};
        {
            std::unique_lock lk{readback_mutex};
            readback_cv.wait(lk, stoken, [this] { return !readback_queue.empty(); });
            if (readback_queue.empty()) {
                return;
            }
            slot = readback_queue.front();
            readback_queue.pop_front();
        }
        transfer_semaphore.Wait(slot->signal_value);
        slot->download.Invalidate();
        const VAddr arena_base = slot->arena->cpu_addr;
        for (const auto& copy : slot->copies) {
            auto* dst_addr = std::bit_cast<u8*>(arena_base + copy.srcOffset);
            memory->TryWriteBacking(dst_addr,
                                    slot->download.mapped + (copy.dstOffset - slot->download.offset),
                                    copy.size);
            Core::NativeRc2::NoteSharedVectorGpuWrite(arena_base + copy.srcOffset, copy.size);
        }
        readbacks_ready.fetch_add(1, std::memory_order_release);
        slot->state.store(PendingReadback::State::Ready, std::memory_order_release);
        slot->state.notify_all();
        if (!stoken.stop_requested()) {
            liverpool->SendCommand<false>([this] { FinalizeReadyReadbacks(); });
        }
    }
}

std::pair<const Buffer*, u64> BufferCache::ObtainBuffer(VAddr device_addr, u32 size,
                                                        bool is_written, bool is_texel_buffer) {
    return ObtainBuffer(device_addr, size, is_written, is_texel_buffer, nullptr);
}

std::pair<const Buffer*, u64> BufferCache::ObtainBuffer(VAddr device_addr, u32 size, bool is_written,
                                                        bool is_texel_buffer,
                                                        ImageBufferTiming* timing) {
    Diag::NoteOwnedAccess();
    if (InSharedVectors(device_addr, size)) {
        return {shared_vector_arena, shared_vector_arena->Offset(device_addr)};
    }
    // For read-only buffers use device local stream buffer to reduce renderpass breaks.
    if (!is_written && size <= STREAM_THRESHOLD && !IsRegionGpuModified(device_addr, size)) {
        if (stream_reuse) [[unlikely]] {
            return ObtainStreamReuse(device_addr, size);
        }
        if (stream_copy_stats) [[unlikely]] {
            return ObtainStreamCopy(device_addr, size);
        }
        if (copy_worker) [[unlikely]] {
            const u64 offset = *stream_buffer.Reserve(size, instance.UniformMinAlignment());
            copy_worker->Enqueue(device_addr, stream_buffer.mapped_data.data() + offset, size);
            Diag::CountProfile(Diag::C::draw_profile.stream_copy_bytes, size);
            return {&stream_buffer, offset};
        }
        const auto [data, offset] = stream_buffer.Map(size, instance.UniformMinAlignment());
        memory->CopySparseMemory(device_addr, data, size);
        stream_buffer.Commit();
        Diag::CountProfile(Diag::C::draw_profile.stream_copy_bytes, size);
        return {&stream_buffer, offset};
    }
    if (obtain_memo && !timing && (is_written || !is_texel_buffer) &&
        (!obtain_memo_ab || Diag::AbArmOn())) [[unlikely]] {
        return ObtainBufferMemo(device_addr, size, is_written);
    }
    return ObtainBufferFull(device_addr, size, is_written, is_texel_buffer, timing);
}

std::pair<const Buffer*, u64> BufferCache::ObtainBufferFull(VAddr device_addr, u32 size,
                                                            bool is_written, bool is_texel_buffer,
                                                            ImageBufferTiming* timing) {
    const u64 first_block = device_addr >> block_shift;
    const u64 last_block = (device_addr + size - 1) >> block_shift;
    const auto* arena = GetArena(first_block, last_block);
    EnsureResident(arena, first_block, last_block);
    using Clock = std::chrono::steady_clock;
    const auto sync_start = timing ? Clock::now() : Clock::time_point{};
    SynchronizeMemory(arena, device_addr, size, is_written, is_texel_buffer);
    if (timing) {
        timing->sync_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - sync_start).count();
    }
    if (is_written) {
        gpu_modified_ranges.Add(device_addr, size);
        if (shared_vector_arena) {
            gpu_modified_ranges.Subtract(Core::NativeRc2::SharedVectorMappingBase,
                                         Core::NativeRc2::SharedVectorMappingSize);
        }
        NoteGpuWrite(device_addr, size);
    }
    return {arena, arena->Offset(device_addr)};
}

// nhlport (CP60-09a): the cached branch of ObtainBuffer, skipped for a repeat of an earlier call
// with the same range and access while no generation moved: no page of the range changed CPU or
// GPU state, and no download, arena or residency change happened. A write through the backing
// view leaves the CPU-modified state alone, so the full path ignores it too. It would upload
// nothing then and return the same arena and offset;
// a written repeat in a new tick still records the GPU write tick.
std::pair<const Buffer*, u64> BufferCache::ObtainBufferMemo(VAddr device_addr, u32 size,
                                                            bool is_written) {
    auto& stats = obtain_memo_stats;
    ++stats.lookups;
    if (stats.lookups >= obtain_memo_next_log) {
        obtain_memo_next_log = stats.lookups + OBTAIN_MEMO_LOG_INTERVAL;
        LOG_INFO(Render,
                 "CP60-09a obtain memo: {} lookups, {} hits ({:.1f}%); repeats lost to region "
                 "{} / cache {}; verified {} mismatches {} raced {}",
                 stats.lookups, stats.hits,
                 100.0 * static_cast<double>(stats.hits + stats.verified) /
                     static_cast<double>(stats.lookups),
                 stats.miss_region, stats.miss_cache, stats.verified,
                 stats.mismatches, stats.raced);
    }
    const u64 tick = scheduler.CurrentTick();
    auto& entry = obtain_memo_entries[((device_addr >> 6) ^ (device_addr >> 18) ^ size ^
                                       (u64{is_written} << 11)) &
                                      (OBTAIN_MEMO_ENTRIES - 1)];
    bool hit = false;
    if (entry.arena && entry.addr == device_addr && entry.size == size &&
        entry.is_written == is_written) {
        const u64 cache_generation = obtain_memo_generation.load(std::memory_order_acquire);
        if (entry.region_generation != memory_tracker->Generation(device_addr, size)) {
            ++stats.miss_region;
        } else if (entry.cache_generation != cache_generation &&
                   !ObtainMemoUntouched(entry.cache_generation, cache_generation, device_addr,
                                        size)) {
            ++stats.miss_cache;
        } else {
            entry.cache_generation = cache_generation;
            hit = true;
        }
    }
    if (hit && !obtain_memo_verify) {
        ++stats.hits;
        if (is_written && entry.tick != tick) {
            NoteGpuWrite(device_addr, size);
            entry.tick = tick;
        }
        return {entry.arena, entry.arena->Offset(device_addr)};
    }
    const u64 uploads_before = sync_uploads;
    const u64 binds_before = resident_binds;
    const ObtainMemoEntry previous = entry;
    const bool dirty_before = hit && memory_tracker->IsRegionCpuModified(device_addr, size);
    const bool unchanged_before =
        hit && memory_tracker->Generation(device_addr, size) == previous.region_generation;
    const u64 generation_before = obtain_memo_generation.load(std::memory_order_acquire);
    const auto [arena, offset] = ObtainBufferFull(device_addr, size, is_written, false, nullptr);
    if (hit) {
        ++stats.verified;
        const bool uploaded = sync_uploads != uploads_before;
        const bool bound = resident_binds != binds_before;
        const bool differs = arena != previous.arena ||
                             offset != previous.arena->Offset(device_addr) || uploaded || bound;
        if (differs && !bound && arena == previous.arena && !(dirty_before && unchanged_before)) {
            ++stats.raced;
        } else if (differs) {
            ++stats.mismatches;
            if (stats.mismatches <= 16) {
                LOG_WARNING(Render,
                            "CP60-09a verify mismatch #{}: {:#x}+{:#x} {} arena {} offset {:#x} "
                            "(memo {:#x}), uploaded {}, bound {}, dirty {}, generation {}",
                            stats.mismatches, device_addr, size, is_written ? "w" : "r",
                            arena == previous.arena ? "same" : "changed", offset,
                            previous.arena->Offset(device_addr), uploaded, bound, dirty_before,
                            unchanged_before ? "unchanged" : "moved");
            }
        }
    }
    const u64 region_generation = memory_tracker->Generation(device_addr, size);
    if (region_generation != MemoryTracker::NO_GENERATION &&
        !memory_tracker->IsRegionCpuModified(device_addr, size)) {
        entry = {.addr = device_addr,
                 .tick = tick,
                 .region_generation = region_generation,
                 .cache_generation = generation_before,
                 .arena = static_cast<const Buffer*>(arena),
                 .size = size,
                 .is_written = is_written};
    } else {
        entry.arena = nullptr;
    }
    return {arena, offset};
}

// nhlport (TR P1-B): the stream-copy branch of ObtainBuffer with either switch on. Same copy,
// alignment and commit as the default branch; only the target buffer may differ.
std::pair<const Buffer*, u64> BufferCache::ObtainStreamCopy(VAddr device_addr, u32 size) {
    StreamBuffer& target = host_stream_buffer ? *host_stream_buffer : stream_buffer;
    const auto [data, offset] = target.Map(size, instance.UniformMinAlignment());
    memory->CopySparseMemory(device_addr, data, size);
    target.Commit();
    Diag::CountProfile(Diag::C::draw_profile.stream_copy_bytes, size);
    CountStreamCopy(device_addr, size);
    return {&target, offset};
}

// nhlport (CP60-04): changes whenever guest memory may have changed without the CPU-modified state
// showing it: an upload clearing CPU-modified pages, or a write through the backing view.
u64 BufferCache::StreamReuseGeneration() const {
    return stream_sync_generation.load(std::memory_order_acquire) +
           memory->BackingWriteGeneration();
}

// nhlport (CP60-04): the stream-copy branch of ObtainBuffer, returning an earlier copy of the same
// range made in the current tick when the range was CPU-clean then and now and no clean transition
// or backing write happened in between. Clean pages are write-protected, so a guest write would
// have marked them CPU-modified. Within a tick the earlier stream range is not recycled.
std::pair<const Buffer*, u64> BufferCache::ObtainStreamReuse(VAddr device_addr, u32 size) {
    const u64 tick = scheduler.CurrentTick();
    const u64 generation = StreamReuseGeneration();
    const bool clean = !IsRegionCpuModified(device_addr, size);
    ++stream_reuse_lookups;
    auto& entry = stream_reuse_entries[((device_addr >> 6) ^ (device_addr >> 18) ^ size) &
                                       (STREAM_REUSE_ENTRIES - 1)];
    const bool same_range = entry.tick == tick && entry.addr == device_addr && entry.size == size;
    const bool reusable = clean && same_range && entry.generation == generation;
    if (same_range && !reusable) {
        ++(clean ? stream_reuse_miss_generation : stream_reuse_miss_dirty);
    }
    u64 hash{};
    if (reusable || (clean && stream_reuse_verify)) {
        hash = stream_reuse_verify ? memory->HashSparseMemory(device_addr, size) : 0;
    }
    if (reusable) {
        if (!stream_reuse_verify) {
            ++stream_reuse_hits;
            stream_reuse_hit_bytes += size;
            return {entry.buffer, entry.offset};
        }
        ++stream_reuse_verified;
        if (hash != entry.hash) {
            ++stream_reuse_mismatches;
            if (stream_reuse_mismatches <= 16) {
                LOG_WARNING(Render, "CP60-04 verify mismatch #{}: {:#x}+{:#x} changed in tick {}",
                            stream_reuse_mismatches, device_addr, size, tick);
            }
        }
    }
    const auto [buffer, offset] = [&] -> std::pair<const Buffer*, u64> {
        if (stream_copy_stats) {
            return ObtainStreamCopy(device_addr, size);
        }
        const auto [data, copy_offset] = stream_buffer.Map(size, instance.UniformMinAlignment());
        memory->CopySparseMemory(device_addr, data, size);
        stream_buffer.Commit();
        Diag::CountProfile(Diag::C::draw_profile.stream_copy_bytes, size);
        return {&stream_buffer, copy_offset};
    }();
    if (clean) {
        entry = {.addr = device_addr,
                 .tick = tick,
                 .generation = generation,
                 .hash = hash,
                 .buffer = buffer,
                 .offset = offset,
                 .size = size};
    }
    if (stream_reuse_lookups >= stream_reuse_next_log) {
        stream_reuse_next_log = stream_reuse_lookups + STREAM_REUSE_LOG_INTERVAL;
        LOG_INFO(Render,
                 "CP60-04 stream reuse: {} lookups, {} reused ({:.1f} MiB); same-tick repeats "
                 "lost to generation {} / CPU-modified {}; verified {} mismatches {}",
                 stream_reuse_lookups, stream_reuse_hits,
                 stream_reuse_hit_bytes / (1024.0 * 1024.0), stream_reuse_miss_generation,
                 stream_reuse_miss_dirty, stream_reuse_verified, stream_reuse_mismatches);
    }
    return {buffer, offset};
}

// nhlport (TR P1-B): command-thread only, like the stream buffers themselves. A repeat is a bind
// of an (address, size) already copied in the current tick; "changed" counts repeats whose
// guest bytes differ from the earlier copy, i.e. binds a same-tick reuse would have served stale.
void BufferCache::CountStreamCopy(VAddr device_addr, u32 size) {
    const auto bump = [](std::atomic<u64>& counter, u64 n) {
        counter.store(counter.load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
    };
    bump(stream_copy.copies, 1);
    bump(stream_copy.bytes, size);
    if (stream_copy_probe) {
        const u64 tick = scheduler.CurrentTick();
        const u64 hash = memory->HashSparseMemory(device_addr, size);
        const u64 slot = ((device_addr >> 6) ^ (device_addr >> 18) ^ size) &
                         (STREAM_COPY_PROBE_ENTRIES - 1);
        auto& entry = stream_copy_probes[slot];
        if (entry.tick == tick && entry.addr == device_addr && entry.size == size) {
            bump(stream_copy.repeats, 1);
            bump(stream_copy.repeat_bytes, size);
            if (!IsRegionCpuModified(device_addr, size)) {
                bump(stream_copy.repeat_cpu_clean, 1);
            }
            if (entry.hash != hash) {
                bump(stream_copy.changed, 1);
            }
        }
        entry = {.addr = device_addr, .tick = tick, .hash = hash, .size = size};
    }
    const u64 copies = stream_copy.copies.load(std::memory_order_relaxed);
    if (copies < stream_copy_next_log) {
        return;
    }
    stream_copy_next_log = copies + STREAM_COPY_LOG_INTERVAL;
    const auto load = [](const std::atomic<u64>& counter) {
        return counter.load(std::memory_order_relaxed);
    };
    constexpr double MiB = 1024.0 * 1024.0;
    if (!stream_copy_probe) {
        LOG_INFO(Render, "P1-B stream copy ({}): {} copies, {:.1f} MiB copied",
                 host_stream_buffer ? "host" : "stream", copies,
                 load(stream_copy.bytes) / MiB);
        return;
    }
    LOG_INFO(Render,
             "P1-B stream copy ({}): {} copies, {:.1f} MiB copied; same-tick repeats {} "
             "({:.1f} MiB), tracker-clean {}, changed {}",
             host_stream_buffer ? "host" : "stream", copies, load(stream_copy.bytes) / MiB,
             load(stream_copy.repeats), load(stream_copy.repeat_bytes) / MiB,
             load(stream_copy.repeat_cpu_clean), load(stream_copy.changed));
}

std::pair<const Buffer*, u64> BufferCache::ObtainBufferForImage(VAddr device_addr, u32 size,
                                                               ImageBufferTiming* timing,
                                                               u32 copy_offset, u32 copy_size) {
    if (IsRegionGpuModified(device_addr, size)) {
        return ObtainBuffer(device_addr, size, false, false, timing);
    }
    using Clock = std::chrono::steady_clock;
    const auto staging_start = timing ? Clock::now() : Clock::time_point{};
    const auto staging = staging_pool.Request(size, VideoCore::MemoryType::HostUncached,
                                              instance.StorageMinAlignment());
    const auto copy_start = timing ? Clock::now() : Clock::time_point{};
    if (copy_size == 0) {
        copy_offset = 0;
        copy_size = size;
    }
    parallel_copy.Copy(device_addr + copy_offset, staging.mapped + copy_offset, copy_size);
    const auto flush_start = timing ? Clock::now() : Clock::time_point{};
    staging.Flush();
    if (timing) {
        using Nanoseconds = std::chrono::nanoseconds;
        timing->staging_ns = std::chrono::duration_cast<Nanoseconds>(copy_start - staging_start).count();
        timing->guest_copy_ns =
            std::chrono::duration_cast<Nanoseconds>(flush_start - copy_start).count();
        timing->flush_ns = std::chrono::duration_cast<Nanoseconds>(Clock::now() - flush_start).count();
    }
    return {staging.buffer, staging.offset};
}

bool BufferCache::IsRegionCpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionCpuModified(addr, size);
}

bool BufferCache::IsRegionGpuModified(VAddr addr, size_t size) {
    return OverlapsSharedVectors(addr, size) || memory_tracker->IsRegionGpuModified(addr, size);
}

void BufferCache::SynchronizeDmaBuffers() {
    fault_process_pending = true;
    for (const auto& range : resident_ranges) {
        const u64 page = range.start >> (ARENA_PAGE_BITS - block_shift);
        const VAddr device_addr = range.start << block_shift;
        const u64 size = (range.end - range.start) << block_shift;
        SynchronizeMemory(address_space[page], device_addr, size, false, false);
    }
}

const Buffer* BufferCache::GetArena(u64 first_block, u64 last_block) {
    const u64 first_page = first_block >> blocks_per_arena_page_shift;
    const u64 last_page = last_block >> blocks_per_arena_page_shift;
    ASSERT_MSG(last_page - first_page <= 1,
               "Buffer request cannot span more than two VA arena pages");

    const auto* first_arena = address_space[first_page];
    const auto* last_arena = address_space[last_page];
    if (first_arena == last_arena) {
        if (!first_arena) {
            const u64 base_block = Common::AlignDownPow2<u64>(first_block, blocks_per_arena_page);
            const u64 num_pages = last_page - first_page + 1;
            const auto* new_arena =
                &arenas.emplace_back(instance, base_block << block_shift,
                                     num_pages << ARENA_PAGE_BITS, MemoryType::Sparse);
            address_space[first_page] = new_arena;
            address_space[last_page] = new_arena;
            BumpObtainMemoGeneration();
        }
        return address_space[first_page];
    }

    LOG_WARNING(Render, "Migrating arena");
    BumpObtainMemoGeneration();

    const u64 first_addr = first_arena ? first_arena->cpu_addr : (first_page << ARENA_PAGE_BITS);
    const u64 first_size = first_arena ? first_arena->size_bytes : ARENA_PAGE_SIZE;
    const u64 last_size = last_arena ? last_arena->size_bytes : ARENA_PAGE_SIZE;

    const u64 base_block = first_addr >> block_shift;
    const u64 total_size = first_size + last_size;
    const u64 end_block = (first_addr + total_size) >> block_shift;
    auto* new_arena = &arenas.emplace_back(instance, first_addr, total_size, MemoryType::Sparse);
    auto* bind = BindsForArena(new_arena);
    resident_ranges.ForEachInRange(base_block, end_block, [&](const Backing& backing) {
        const u64 start = std::max(base_block, backing.start);
        const u64 end = std::min(end_block, backing.end);
        bind->binds.push_back(vk::SparseMemoryBind{
            .resourceOffset = (start - base_block) << block_shift,
            .size = (end - start) << block_shift,
            .memory = backing.memory,
            .memoryOffset = (backing.offset + start - backing.start) << block_shift,
        });
    });

    u64 base_page = first_addr >> ARENA_PAGE_BITS;
    for (u32 page = 0; page < (first_size >> ARENA_PAGE_BITS); ++page) {
        address_space[base_page + page] = new_arena;
    }
    base_page = last_page;
    for (u32 page = 0; page < (last_size >> ARENA_PAGE_BITS); ++page) {
        address_space[base_page + page] = new_arena;
    }
    return new_arena;
}

// Arena memory is never released, so it is taken from large blocks: one allocation per block
// keeps the process far below the driver's allocation count limit.
void BufferCache::AllocateArenaChunk(u64 size, u64 min_size) {
    const vk::MemoryAllocateFlagsInfo alloc_flags = {
        .flags = vk::MemoryAllocateFlagBits::eDeviceAddress,
    };
    vk::MemoryAllocateInfo alloc_info = {
        .pNext = &alloc_flags,
        .allocationSize = size,
        .memoryTypeIndex = arena_memory_type_index,
    };
    const auto device = instance.GetDevice();
    auto result = device.allocateMemory(&alloc_info, nullptr, &arena_chunk);
    if (result == vk::Result::eErrorOutOfDeviceMemory && size > min_size) {
        alloc_info.allocationSize = size = min_size;
        result = device.allocateMemory(&alloc_info, nullptr, &arena_chunk);
    }
    if (result == vk::Result::eErrorOutOfDeviceMemory) {
        UniqueImage::TrimRecycled();
        result = device.allocateMemory(&alloc_info, nullptr, &arena_chunk);
    }
    if (result == vk::Result::eErrorOutOfDeviceMemory && arena_fallback_memory_type_index) {
        LOG_WARNING(Render_Vulkan,
                    "Video memory is full: placing {} MB of GPU buffer memory in system memory",
                    size >> 20);
        alloc_info.memoryTypeIndex = *arena_fallback_memory_type_index;
        result = device.allocateMemory(&alloc_info, nullptr, &arena_chunk);
    }
    ASSERT_MSG(result == vk::Result::eSuccess,
               "Failed to allocate {} KB of arena memory ({} MB in {} blocks so far): {}",
               size >> 10, arena_resident_bytes >> 20, arena_chunks, vk::to_string(result));
    arena_chunk_size = size;
    arena_chunk_used = 0;
    ++arena_chunks;
    LOG_INFO(Render_Vulkan, "GPU buffer arena: block {} ({} MB), {} MB resident", arena_chunks,
             size >> 20, arena_resident_bytes >> 20);
}

void BufferCache::EnsureResident(const Buffer* arena, u64 first_block, u64 last_block) {
    u32 resident_blocks{};
    IntervalList bind_ranges;
    resident_ranges.ForEachGap(first_block, last_block + 1, [&](u64 start, u64 end) {
        resident_blocks += end - start;
        bind_ranges.Add({start, end});
    });

    if (bind_ranges.Empty()) {
        return;
    }
    ++resident_binds;
    BumpObtainMemoGeneration();

    const u64 resident_bytes = u64{resident_blocks} << block_shift;
    if (!arena_chunk || arena_chunk_used + resident_bytes > arena_chunk_size) {
        u64 chunk_size = ARENA_CHUNK_SIZE;
        if (!arena_chunk) {
            const u64 reserve = std::clamp<u64>(instance.GetTotalMemoryBudget() / 5,
                                                ARENA_CHUNK_SIZE, ARENA_INITIAL_RESERVE);
            chunk_size = Common::AlignDown(reserve, ARENA_CHUNK_SIZE);
        }
        AllocateArenaChunk(std::max(resident_bytes, chunk_size),
                           std::max(resident_bytes, ARENA_CHUNK_SIZE));
    }
    const vk::DeviceMemory device_memory = arena_chunk;
    arena_resident_bytes += resident_bytes;

    boost::container::small_vector<vk::BufferCopy, 8> copies;
    const auto staging =
        staging_pool.Request(resident_blocks * sizeof(vk::DeviceAddress), MemoryType::HostUncached);

    u64 memory_offset = arena_chunk_used;
    arena_chunk_used += resident_bytes;
    ArenaBinds* binds = BindsForArena(arena);
    auto* bda_addrs = reinterpret_cast<vk::DeviceAddress*>(staging.mapped);
    u64 offset = staging.offset;
    for (const auto& range : bind_ranges) {
        Backing backing;
        backing.start = range.start;
        backing.end = range.end;
        backing.memory = device_memory;
        backing.offset = memory_offset >> block_shift;
        resident_ranges.Add(backing);

        LOG_DEBUG(Render, "Making range start={}, end={} resident", backing.start, backing.end);

        const auto& bind = binds->binds.emplace_back(vk::SparseMemoryBind{
            .resourceOffset = (range.start << block_shift) - arena->cpu_addr,
            .size = (range.end - range.start) << block_shift,
            .memory = device_memory,
            .memoryOffset = memory_offset,
        });
        memory_offset += bind.size;

        for (u32 block = 0; block < bind.size; block += block_size) {
            *(bda_addrs++) = arena->BufferDeviceAddress() + bind.resourceOffset + block;
        }
        const u64 copy_size = (backing.end - backing.start) * sizeof(vk::DeviceAddress);
        copies.emplace_back(offset, backing.start * sizeof(vk::DeviceAddress), copy_size);
        offset += copy_size;
    }

    staging.Flush();
    runtime.CopyBuffer(staging.buffer, bda_pagetable_buffer.get(), copies);
}

bool BufferCache::SynchronizeMemory(const Buffer* arena, VAddr device_addr, u32 size,
                                    bool is_written, bool is_texel_buffer) {
    if (OverlapsSharedVectors(device_addr, size)) {
        // The mapping is never uploaded from guest memory: only the parts outside it are.
        constexpr VAddr begin = Core::NativeRc2::SharedVectorMappingBase;
        constexpr VAddr end = begin + Core::NativeRc2::SharedVectorMappingSize;
        bool from_image = false;
        if (device_addr < begin) {
            from_image |=
                SynchronizeMemory(arena, device_addr, static_cast<u32>(begin - device_addr),
                                  is_written, is_texel_buffer);
        }
        if (device_addr + size > end) {
            from_image |= SynchronizeMemory(arena, end, static_cast<u32>(device_addr + size - end),
                                            is_written, is_texel_buffer);
        }
        return from_image;
    }
    boost::container::small_vector<vk::BufferCopy, 4> copies;
    size_t total_size_bytes{};
    memory_tracker->ForEachUploadRange(device_addr, size, is_written, [&](u64 addr, u64 size) {
        copies.emplace_back(total_size_bytes, addr, size);
        total_size_bytes += size;
        if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
            // nhlport trace: a host page copied over ranges the GPU wrote ("clobber")
            gpu_modified_ranges.ForEachInRange(addr, size, [&](VAddr start, VAddr end) {
                VideoCore::Perf::DrawLog(fmt::format(
                    "clobber f{} req {:#x}+{:#x} {} upload {:#x}+{:#x} over gpu {:#x}+{:#x} thread {}",
                    VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), device_addr, size,
                    is_written ? "w" : "r", addr, size, start, end - start,
                    Common::GetCurrentThreadName()));
            });
        }
    });
    if (!copies.empty()) {
        // nhlport (CP60-04): CPU-modified pages became clean; earlier stream copies are stale.
        stream_sync_generation.fetch_add(1, std::memory_order_release);
        ++sync_uploads;
        const auto staging = staging_pool.Request(total_size_bytes, MemoryType::HostUncached);
        const bool async = copy_worker_uploads && staging.mapped && staging.buffer->is_coherent;
        for (auto& copy : copies) {
            if (async) [[unlikely]] {
                copy_worker->Enqueue(copy.dstOffset, staging.mapped + copy.srcOffset, copy.size);
            } else {
                memory->CopySparseMemory(copy.dstOffset, staging.mapped + copy.srcOffset,
                                         copy.size);
            }
            copy.srcOffset += staging.offset;
            copy.dstOffset -= arena->cpu_addr;
        }
        staging.Flush();
        runtime.CopyBuffer(staging.buffer, arena, copies);
    }
    if (is_texel_buffer && !is_written) {
        return SynchronizeMemoryFromImage(arena, device_addr, size);
    }
    return false;
}

void BufferCache::MoveInSharedVectors() {
    constexpr VAddr base = Core::NativeRc2::SharedVectorMappingBase;
    constexpr u64 size = Core::NativeRc2::SharedVectorMappingSize;
    const u64 first_block = base >> block_shift;
    const u64 last_block = (base + size - 1) >> block_shift;
    const Buffer* arena = GetArena(first_block, last_block);
    EnsureResident(arena, first_block, last_block);
    // GPU-written bytes go to guest memory first, so the one full upload carries all of them.
    ResolvePendingReadbacks(base, size);
    DownloadMemory(arena, base, size);
    constexpr u64 Chunk = 1_MB;
    for (u64 offset = 0; offset < size; offset += Chunk) {
        const u64 bytes = std::min(Chunk, size - offset);
        const auto staging = staging_pool.Request(bytes, MemoryType::HostUncached);
        memory->CopySparseMemory(base + offset, staging.mapped, bytes);
        staging.Flush();
        const vk::BufferCopy copy{staging.offset, arena->Offset(base + offset), bytes};
        runtime.CopyBuffer(staging.buffer, arena, std::span{&copy, 1});
    }
    // CPU-modified and not GPU-modified pages carry no watchers: nothing faults here any more.
    memory_tracker->UnmarkRegionAsGpuModified(base, size, true);
    gpu_modified_ranges.Subtract(base, size);
    BumpObtainMemoGeneration();
    shared_vector_arena = arena;
    LOG_INFO(Render, "SharedVectorBuffer native: {:#x}+{:#x} moved into the buffer cache", base,
             size);
}

void BufferCache::ApplySharedVectorBatches(
    std::span<const Core::NativeRc2::SharedVectorBatch> batches) {
    if (!shared_vector_arena) {
        // Guest memory already holds these batches' bytes (or newer ones).
        MoveInSharedVectors();
        return;
    }
    u64 total = 0;
    for (const auto& batch : batches) {
        total += batch.bytes.size();
    }
    if (total == 0) {
        return;
    }
    const auto staging = staging_pool.Request(total, MemoryType::HostUncached);
    boost::container::small_vector<vk::BufferCopy, 64> copies;
    u64 out = 0;
    for (const auto& batch : batches) {
        std::memcpy(staging.mapped + out, batch.bytes.data(), batch.bytes.size());
        u64 in = out;
        for (const auto [offset, bytes] : batch.ranges) {
            copies.push_back(
                {staging.offset + in,
                 shared_vector_arena->Offset(Core::NativeRc2::SharedVectorMappingBase + offset),
                 bytes});
            in += bytes;
        }
        out += batch.bytes.size();
    }
    staging.Flush();
    runtime.CopyBuffer(staging.buffer, shared_vector_arena, copies);
    shared_vector_upload_bytes += total;
    if (++shared_vector_uploads % 3600 == 0) {
        LOG_INFO(Render, "SharedVectorBuffer native: {} uploads, {} bytes", shared_vector_uploads,
                 shared_vector_upload_bytes);
    }
}

bool BufferCache::SynchronizeMemoryFromImage(const Buffer* arena, VAddr device_addr, u32 size) {
    ResolvePendingReadbacks(device_addr, size, true);
    if (auto type = texture_cache.IsMeta(device_addr)) {
        if (*type == TextureCache::MetaType::HTile) {
            static constexpr u32 ZmaskUncompressed = 0xf;
            runtime.FillBuffer(arena, arena->Offset(device_addr), size, ZmaskUncompressed);
            return true;
        } else if (*type == TextureCache::MetaType::CMask) {
            // nhlport: NHL 24 (Frostbite) reads colour-buffer CMASK surfaces from compute
            // shaders. The emulator applies fast clears to the image itself, so the metadata it
            // hands out mirrors the tracked state: while the surface is fast-cleared every 4-bit
            // tile entry reads 0x0 ("cleared"), otherwise 0xF ("fully expanded"), the counterpart
            // of the HTile case above.
            const bool cleared = texture_cache.IsMetaCleared(device_addr, 0);
            const u32 cmask_fill = cleared ? 0u : 0xffffffffu;
            runtime.FillBuffer(arena, arena->Offset(device_addr), size, cmask_fill);
            // The game then treats every 4x4 block of the target as drawn (NHL 24 UI coverage
            // mask); remembered for the diagnostic log.
            if (!texture_cache.IsMetaShaderRead(device_addr)) {
                texture_cache.MarkMetaShaderRead(device_addr);
                LOG_INFO(Render_Vulkan, "CMASK {:#x} ({}) is read by a shader", device_addr,
                         texture_cache.DescribeMeta(device_addr));
            }
            return true;
        } else {
            LOG_WARNING(Render_Vulkan, "Unhandled metadata type {}", magic_enum::enum_name(*type));
        }
    }
    const ImageId image_id = texture_cache.FindImageFromRange(device_addr, size);
    if (!image_id) {
        return false;
    }
    Image& image = texture_cache.GetImage(image_id);
    // nhlport: NHL 24 sometimes reads a GPU-written surface as a texel buffer that starts a few
    // bytes inside it (seen: image + 0x10 and + 0x20, when a match loads). Upstream asserted here
    // and the game crashed. The arena maps guest memory 1:1, so write the whole image back at its
    // own address; the buffer view then reads the right bytes at its offset.
    // (Same fix as NHL24PC V3.2 by LEVASTAK, GPL-2.0.)
    if (device_addr != image.info.guest_address) {
        static std::atomic<u32> logged{0};
        const bool in_arena = arena->IsInBounds(image.info.guest_address, image.info.guest_size);
        if (logged.fetch_add(1, std::memory_order_relaxed) < 20) {
            LOG_WARNING(Render_Vulkan,
                        "Texel buffer {:#x} starts inside image {:#x} ({}x{} {}): {}", device_addr,
                        image.info.guest_address, image.info.size.width, image.info.size.height,
                        vk::to_string(image.info.pixel_format),
                        in_arena ? "syncing the whole image" : "image outside the arena, skipped");
        }
        if (!in_arena) {
            return false;
        }
    }
    const u64 arena_offset = arena->Offset(image.info.guest_address);
    boost::container::small_vector<vk::BufferImageCopy, 8> buffer_copies;
    for (u32 mip = 0; mip < image.info.resources.levels; mip++) {
        const auto& mip_info = image.info.mips_layout[mip];
        const u32 width = std::max(image.info.size.width >> mip, 1u);
        const u32 height = std::max(image.info.size.height >> mip, 1u);
        const u32 depth = std::max(image.info.size.depth >> mip, 1u);
        if (arena_offset + mip_info.offset + mip_info.size > arena->size_bytes) {
            break;
        }
        buffer_copies.push_back(vk::BufferImageCopy{
            .bufferOffset = mip_info.offset,
            .bufferRowLength = mip_info.pitch,
            .bufferImageHeight = mip_info.height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, depth},
        });
    }
    if (buffer_copies.empty()) {
        return false;
    }
    auto& tile_manager = texture_cache.GetTileManager();
    tile_manager.TileImage(image, buffer_copies, arena, arena_offset);
    return true;
}

void BufferCache::SubmitPendingArenaBinds(Vulkan::SubmitInfo& info) {
    if (pending_binds.empty()) {
        return;
    }

    std::vector<vk::SparseBufferMemoryBindInfo> buffer_binds;
    buffer_binds.reserve(pending_binds.size());

    for (const auto& binds : pending_binds) {
        buffer_binds.emplace_back(vk::SparseBufferMemoryBindInfo{
            .buffer = binds.arena->Handle(),
            .bindCount = static_cast<u32>(binds.binds.size()),
            .pBinds = binds.binds.data(),
        });
    }

    const u64 signal_tick = memory_semaphore.NextTick();
    const auto signal_sema = memory_semaphore.Handle();

    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .signalSemaphoreValueCount = 1u,
        .pSignalSemaphoreValues = &signal_tick,
    };

    const vk::BindSparseInfo sparse_info = {
        .pNext = &timeline_si,
        .bufferBindCount = static_cast<u32>(buffer_binds.size()),
        .pBufferBinds = buffer_binds.data(),
        .signalSemaphoreCount = 1u,
        .pSignalSemaphores = &signal_sema,
    };

    info.AddWait(signal_sema, signal_tick);
    auto submit_result = instance.GetGraphicsQueue().bindSparse(sparse_info);
    ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit");

    pending_binds.clear();
}

} // namespace VideoCore

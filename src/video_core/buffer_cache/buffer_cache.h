// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <semaphore>
#include <span>
#include <thread>
#include <boost/container/small_vector.hpp>

#include <absl/container/flat_hash_map.h>
#include "common/interval_set.h"
#include "common/types.h"
#include "core/native_rc2.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/fault_manager.h"
#include "video_core/buffer_cache/guest_copy_worker.h"
#include "video_core/buffer_cache/range_set.h"
#include "video_core/renderer_vulkan/vk_semaphore.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"

namespace AmdGpu {
struct Liverpool;
}

namespace Core {
class MemoryManager;
}

namespace Vulkan {
class GraphicsPipeline;
struct SubmitInfo;
class Runtime;
class StagingBufferPool;
} // namespace Vulkan

namespace VideoCore {

class TextureCache;
class MemoryTracker;
class PageManager;

struct ImageBufferTiming {
    u64 staging_ns{};
    u64 guest_copy_ns{};
    u64 flush_ns{};
    u64 sync_ns{};
};

class BufferCache {
    static constexpr u64 ADDRESS_SPACE_BITS = 40;
    static constexpr u64 ARENA_PAGE_BITS = 32;
    static constexpr u64 ARENA_PAGE_SIZE = u64{1} << ARENA_PAGE_BITS;
    static constexpr u64 NUM_ARENA_PAGES = u64{1} << (ADDRESS_SPACE_BITS - ARENA_PAGE_BITS);
    static constexpr u64 MIN_BLOCK_SIZE = 16_KB;
    static constexpr u64 ARENA_CHUNK_SIZE = 64_MB;
    static constexpr u64 ARENA_INITIAL_RESERVE = 1536_MB;
    static constexpr u64 STREAM_THRESHOLD = 16_KB;

public:
    explicit BufferCache(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                         Vulkan::Runtime& runtime, AmdGpu::Liverpool* liverpool,
                         TextureCache& texture_cache, PageManager& tracker);
    ~BufferCache();

    /// Returns a pointer to GDS device local buffer.
    [[nodiscard]] const Buffer* GetGdsBuffer() const noexcept {
        return &gds_buffer;
    }

    /// Retrieves the device local DBA page table buffer.
    [[nodiscard]] Buffer* GetBdaPageTableBuffer() noexcept {
        return bda_pagetable_buffer.get();
    }

    /// Retrieves the fault buffer.
    [[nodiscard]] Buffer* GetFaultBuffer() noexcept {
        return fault_manager->GetFaultBuffer();
    }

    /// Retrieves the stream buffer.
    [[nodiscard]] StreamBuffer& GetStreamBuffer() noexcept {
        return stream_buffer;
    }

    /// Returns minimum granularity of a sparse memory bind.
    u32 GetSparsePageShift() const noexcept {
        return block_shift;
    }

    void TickFrame();

    /// Invalidates any buffer in the logical page range.
    void InvalidateMemory(VAddr device_addr, u64 size, bool assume_locks = false);

    /// Flushes any GPU modified buffer in the logical page range back to CPU memory.
    void ReadMemory(VAddr device_addr, u64 size, bool is_write = false, bool assume_locks = false);

    /// nhlport: write guest memory from the GPU thread without touching page protection;
    /// patches the GPU copy when the range is GPU-modified. Returns false if not backed.
    bool InlineData(VAddr address, const void* data, u32 num_bytes);

    /// nhlport (async readback, on unless NHLPORT_ASYNC_READBACK=0): completes the asynchronous readbacks overlapping a range.
    /// With data_only, only readbacks whose downloaded ranges overlap count (for writes that bypass
    /// page protection); otherwise any overlap with the readback window counts. GPU thread only.
    void ResolvePendingReadbacks(VAddr device_addr, u64 size, bool data_only = false);

    /// nhlport: completes the asynchronous readbacks whose data has arrived. GPU thread only.
    void FinalizeReadbacks() {
        if (readbacks_ready.load(std::memory_order_acquire) != 0) {
            FinalizeReadyReadbacks();
        }
    }

    /// Finds a buffer for the specified region.
    [[nodiscard]] std::pair<const Buffer*, u64> ObtainBuffer(VAddr device_addr, u32 size,
                                                             bool is_written,
                                                             bool is_texel_buffer = false);

    /// Attempts to obtain a buffer without modifying the cache contents.
    [[nodiscard]] std::pair<const Buffer*, u64> ObtainBufferForImage(VAddr device_addr, u32 size,
                                                                     ImageBufferTiming* timing,
                                                                     u32 copy_offset = 0,
                                                                     u32 copy_size = 0);

    /// Return true when a region is modified from the CPU
    [[nodiscard]] bool IsRegionCpuModified(VAddr addr, size_t size);

    /// Return true when a region is modified from the GPU
    [[nodiscard]] bool IsRegionGpuModified(VAddr addr, size_t size);

    /// nhlport: SharedVectorBuffer lives only here. The first call
    /// moves the mapping in and drops its page tracking; later calls upload the CPU ranges the
    /// GNM submits published. GPU thread, in command order.
    void ApplySharedVectorBatches(std::span<const Core::NativeRc2::SharedVectorBatch> batches);

    /// Synchronizes all buffers needed for DMA.
    void SynchronizeDmaBuffers();

    /// Commits pending sparse buffer memory binds. Must be called before every scheduler submit.
    void SubmitPendingArenaBinds(Vulkan::SubmitInfo& info);

    /// Waits for the guest copy worker (CP60-07). Must be called before every scheduler submit.
    void DrainGuestCopies() {
        if (copy_worker) [[unlikely]] {
            copy_worker->Drain();
        }
    }

    /// nhlport (CP60-09b): stream copies of one draw's resource binding are published together.
    void BeginStreamBatch() {
        if (copy_worker) [[unlikely]] {
            copy_worker->BeginBatch();
        }
    }

    void EndStreamBatch() {
        if (copy_worker) [[unlikely]] {
            copy_worker->EndBatch();
        }
    }

private:
    [[nodiscard]] std::pair<const Buffer*, u64> ObtainBuffer(VAddr device_addr, u32 size,
                                                             bool is_written, bool is_texel_buffer,
                                                             ImageBufferTiming* timing);

    struct ArenaBinds {
        const Buffer* arena;
        boost::container::small_vector<vk::SparseMemoryBind, 32> binds;
    };

    ArenaBinds* BindsForArena(const Buffer* arena) {
        auto it = std::ranges::find(pending_binds, arena, &ArenaBinds::arena);
        if (it != pending_binds.end()) {
            return std::addressof(*it);
        }
        return &pending_binds.emplace_back(arena);
    }

    const Buffer* GetArena(u64 first_block, u64 last_block);

    void AllocateArenaChunk(u64 size, u64 min_size);
    void EnsureResident(const Buffer* arena, u64 first_block, u64 last_block);

    struct ReadbackWaiter {
        std::binary_semaphore* done{};
        VAddr fault_addr{};
        u64 fault_size{};
        bool is_write{};
    };

    enum class DownloadResult { None, Sync, Async };

    DownloadResult DownloadMemory(const Buffer* arena, VAddr device_addr, u64 size,
                                  ReadbackWaiter* waiter = nullptr);

    u64 SubmitReadbackCopy(vk::CommandBuffer cmdbuf, const Buffer* arena,
                           const Vulkan::StagingBufferRef& download,
                           std::span<const vk::BufferCopy> copies, bool ticks_known,
                           u64& max_tick);

    /// nhlport: a readback copy in flight on the transfer queue. The GPU thread owns every field
    /// except state; the completion thread only reads the fields and moves InFlight to Ready.
    struct PendingReadback {
        enum class State : u32 { Free, InFlight, Ready };
        std::atomic<State> state{State::Free};
        vk::CommandBuffer cmdbuf{};
        u64 signal_value{};
        const Buffer* arena{};
        VAddr start{};
        u64 size{};
        Vulkan::StagingBufferRef download{};
        boost::container::small_vector<vk::BufferCopy, 8> copies;
        ReadbackWaiter waiter{};
        /// NHLPORT_READBACK_MERGE: faulting threads handed on from other readbacks of the window.
        boost::container::small_vector<ReadbackWaiter, 4> extra_waiters;
    };

    void SubmitAsyncReadback(const Buffer* arena, VAddr device_addr, u64 size,
                             std::span<const vk::BufferCopy> copies,
                             const Vulkan::StagingBufferRef& download, bool ticks_known,
                             u64 max_tick, const ReadbackWaiter& waiter);
    PendingReadback& AcquireReadbackSlot();
    void WaitReadback(PendingReadback& slot);
    void FinalizeReadback(PendingReadback& slot);
    void FinalizeReadyReadbacks();
    /// NHLPORT_READBACK_MERGE: another pending readback whose window covers the range, or null.
    void NoteReadbackMerge(bool handoff);
    PendingReadback* FindCoveringReadback(const Buffer* arena, VAddr device_addr, u64 size,
                                          const PendingReadback* exclude);
    void ReadbackThread(std::stop_token stoken);

    bool SynchronizeMemory(const Buffer* arena, VAddr device_addr, u32 size, bool is_written,
                           bool is_texel_buffer);

    [[nodiscard]] bool InSharedVectors(VAddr addr, u64 size) const noexcept {
        return shared_vector_arena && addr >= Core::NativeRc2::SharedVectorMappingBase &&
               addr + size <= Core::NativeRc2::SharedVectorMappingBase +
                                  Core::NativeRc2::SharedVectorMappingSize;
    }
    [[nodiscard]] bool OverlapsSharedVectors(VAddr addr, u64 size) const noexcept {
        return shared_vector_arena &&
               addr < Core::NativeRc2::SharedVectorMappingBase +
                          Core::NativeRc2::SharedVectorMappingSize &&
               addr + size > Core::NativeRc2::SharedVectorMappingBase;
    }
    void MoveInSharedVectors();

    bool SynchronizeMemoryFromImage(const Buffer* arena, VAddr device_addr, u32 size);

    const Vulkan::Instance& instance;
    Vulkan::Scheduler& scheduler;
    Vulkan::Runtime& runtime;
    Vulkan::StagingBufferPool& staging_pool;
    AmdGpu::Liverpool* liverpool;
    Core::MemoryManager* memory;
    ParallelGuestCopy parallel_copy;
    TextureCache& texture_cache;
    std::unique_ptr<MemoryTracker> memory_tracker;

    StreamBuffer stream_buffer;
    Buffer gds_buffer;
    RangeSet gpu_modified_ranges;
    /// nhlport: scheduler tick of the newest GPU write per 512 KB window (the readback window
    /// size), so a readback waits for exactly that submission on the transfer queue.
    static constexpr u64 WRITE_TICK_WINDOW_BITS = 19;
    absl::flat_hash_map<u64, u64> gpu_write_ticks;
    void NoteGpuWrite(VAddr device_addr, u64 size);
    Vulkan::Semaphore transfer_semaphore;
    vk::UniqueCommandPool transfer_pool;
    vk::CommandBuffer transfer_cmdbuf;
    bool transfer_readbacks{};
    static constexpr size_t MAX_PENDING_READBACKS = 4;
    bool async_readbacks{};
    bool merge_readbacks{};
    std::array<PendingReadback, MAX_PENDING_READBACKS> readback_slots{};
    std::atomic<u32> readbacks_in_flight{0};
    std::atomic<u32> readbacks_ready{0};
    std::mutex readback_mutex;
    std::condition_variable_any readback_cv;
    std::deque<PendingReadback*> readback_queue;
    std::jthread readback_thread;
    std::unique_ptr<GuestCopyWorker> copy_worker;
    bool copy_worker_uploads{};

    const Buffer* shared_vector_arena{};
    u64 shared_vector_uploads{};
    u64 shared_vector_upload_bytes{};

    std::unique_ptr<FaultManager> fault_manager;
    std::unique_ptr<Buffer> bda_pagetable_buffer;
    bool fault_process_pending{};

    std::array<const Buffer*, NUM_ARENA_PAGES> address_space{};
    std::deque<Buffer> arenas;
    std::vector<ArenaBinds> pending_binds;
    Vulkan::Semaphore memory_semaphore;

    struct Backing : public Interval {
        vk::DeviceMemory memory;
        u64 offset;
        constexpr bool CanMergeWith(const Backing& other) const noexcept {
            return memory == other.memory && offset + (end - start) == other.offset;
        }
        constexpr Backing SubRange(u64 a, u64 b) const noexcept {
            return {{a, b}, memory, offset + (a - start)};
        }
    };
    IntervalList<Backing> resident_ranges;

    u32 arena_memory_type_index{};
    std::optional<u32> arena_fallback_memory_type_index;
    vk::DeviceMemory arena_chunk{};
    u64 arena_chunk_size{};
    u64 arena_chunk_used{};
    u64 arena_chunks{};
    u64 arena_resident_bytes{};
    u32 block_size{};
    u32 block_shift{};
    u32 blocks_per_arena_page{};
    u32 blocks_per_arena_page_shift{};

    // nhlport (TR P1-B): NHLPORT_OPT_STREAM_COPY / NHLPORT_OPT_STREAM_COPY_VERIFY state.
    struct StreamCopyProbe {
        VAddr addr{};
        u64 tick{};
        u64 hash{};
        u32 size{};
    };
    struct StreamCopyStats {
        std::atomic<u64> copies{0};
        std::atomic<u64> bytes{0};
        std::atomic<u64> repeats{0};
        std::atomic<u64> repeat_bytes{0};
        std::atomic<u64> repeat_cpu_clean{0};
        std::atomic<u64> changed{0};
    };
    static constexpr u64 STREAM_COPY_LOG_INTERVAL = 3'000'000;
    static constexpr u64 STREAM_COPY_PROBE_ENTRIES = 4096;
    std::pair<const Buffer*, u64> ObtainStreamCopy(VAddr device_addr, u32 size);
    void CountStreamCopy(VAddr device_addr, u32 size);
    std::unique_ptr<StreamBuffer> host_stream_buffer;
    bool stream_copy_stats{};
    bool stream_copy_probe{};
    u64 stream_copy_next_log{STREAM_COPY_LOG_INTERVAL};
    StreamCopyStats stream_copy;
    std::vector<StreamCopyProbe> stream_copy_probes;

    // nhlport (CP60-04): NHLPORT_OPT_STREAM_REUSE / NHLPORT_OPT_STREAM_REUSE_VERIFY state.
    struct StreamReuseEntry {
        VAddr addr{};
        u64 tick{};
        u64 generation{};
        u64 hash{};
        const Buffer* buffer{};
        u64 offset{};
        u32 size{};
    };
    static constexpr u64 STREAM_REUSE_ENTRIES = 4096;
    static constexpr u64 STREAM_REUSE_LOG_INTERVAL = 1'000'000;
    std::pair<const Buffer*, u64> ObtainStreamReuse(VAddr device_addr, u32 size);
    u64 StreamReuseGeneration() const;
    bool stream_reuse{};
    bool stream_reuse_verify{};
    std::atomic<u64> stream_sync_generation{0};
    std::vector<StreamReuseEntry> stream_reuse_entries;
    u64 stream_reuse_lookups{};
    u64 stream_reuse_hits{};
    u64 stream_reuse_hit_bytes{};
    u64 stream_reuse_miss_generation{};
    u64 stream_reuse_miss_dirty{};
    u64 stream_reuse_verified{};
    u64 stream_reuse_mismatches{};
    u64 stream_reuse_next_log{STREAM_REUSE_LOG_INTERVAL};

    // nhlport (CP60-09a): NHLPORT_OPT_OBTAIN_MEMO / NHLPORT_OPT_OBTAIN_MEMO_VERIFY state.
    struct ObtainMemoEntry {
        VAddr addr{};
        u64 tick{};
        u64 region_generation{};
        u64 cache_generation{};
        const Buffer* arena{};
        u32 size{};
        bool is_written{};
    };
    struct ObtainMemoStats {
        u64 lookups{};
        u64 hits{};
        u64 miss_region{};
        u64 miss_cache{};
        u64 verified{};
        u64 mismatches{};
        u64 raced{};
    };
    static constexpr u64 OBTAIN_MEMO_ENTRIES = 4096;
    static constexpr u64 OBTAIN_MEMO_LOG_INTERVAL = 2'000'000;
    std::pair<const Buffer*, u64> ObtainBufferMemo(VAddr device_addr, u32 size, bool is_written);
    std::pair<const Buffer*, u64> ObtainBufferFull(VAddr device_addr, u32 size, bool is_written,
                                                   bool is_texel_buffer, ImageBufferTiming* timing);
    /// Invalidates obtain memo entries overlapping [begin, end); the default covers everything.
    /// Safe from any thread: each bump publishes its range in a ring, seqlock style.
    void BumpObtainMemoGeneration(VAddr begin = 0, VAddr end = ~VAddr{0}) {
        const u64 generation = obtain_memo_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
        auto& slot = obtain_memo_bumps[generation % OBTAIN_MEMO_BUMPS];
        slot.generation.store(0, std::memory_order_release);
        slot.begin.store(begin, std::memory_order_relaxed);
        slot.end.store(end, std::memory_order_relaxed);
        slot.generation.store(generation, std::memory_order_release);
    }
    /// Whether no bump after `from` up to `to` overlaps [addr, addr + size).
    bool ObtainMemoUntouched(u64 from, u64 to, VAddr addr, u64 size) const {
        if (to - from > OBTAIN_MEMO_BUMPS) {
            return false;
        }
        for (u64 generation = from + 1; generation <= to; ++generation) {
            const auto& slot = obtain_memo_bumps[generation % OBTAIN_MEMO_BUMPS];
            if (slot.generation.load(std::memory_order_acquire) != generation) {
                return false;
            }
            const VAddr begin = slot.begin.load(std::memory_order_relaxed);
            const VAddr end = slot.end.load(std::memory_order_relaxed);
            if (slot.generation.load(std::memory_order_acquire) != generation ||
                (begin < addr + size && addr < end)) {
                return false;
            }
        }
        return true;
    }
    struct ObtainMemoBump {
        std::atomic<u64> generation{};
        std::atomic<VAddr> begin{};
        std::atomic<VAddr> end{};
    };
    static constexpr u64 OBTAIN_MEMO_BUMPS = 64;
    std::array<ObtainMemoBump, OBTAIN_MEMO_BUMPS> obtain_memo_bumps{};
    bool obtain_memo{};
    bool obtain_memo_ab{};
    bool obtain_memo_verify{};
    std::atomic<u64> obtain_memo_generation{0};
    u64 sync_uploads{};
    u64 resident_binds{};
    std::vector<ObtainMemoEntry> obtain_memo_entries;
    ObtainMemoStats obtain_memo_stats;
    u64 obtain_memo_next_log{OBTAIN_MEMO_LOG_INTERVAL};
};

} // namespace VideoCore

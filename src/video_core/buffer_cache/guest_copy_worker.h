// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include "common/types.h"

namespace Core {
class MemoryManager;
}

namespace VideoCore {

// nhlport (CP60-07): copies guest memory into host-visible GPU memory on its own thread. The
// command thread decides what to copy and where, enqueues the job and records its use; the
// worker only reads guest backing and writes the reserved destination. Every submit drains the
// worker, and every emulator write into guest memory waits for pending copies it overlaps
// (BeforeGuestWrite). With verify on, the command thread snapshots the source at enqueue and the
// worker counts copies whose source changed in between.
class GuestCopyWorker {
public:
    explicit GuestCopyWorker(Core::MemoryManager* memory, bool verify, bool batch);
    ~GuestCopyWorker();

    GuestCopyWorker(const GuestCopyWorker&) = delete;
    GuestCopyWorker& operator=(const GuestCopyWorker&) = delete;

    /// Command thread only.
    void Enqueue(VAddr addr, u8* dest, u64 size);

    /// nhlport (CP60-09b): with batching on, copies enqueued between BeginBatch and EndBatch are
    /// published together at EndBatch, or earlier when the same thread drains or writes guest
    /// memory, or the ring fills. Command thread only.
    void BeginBatch();
    void EndBatch();

    /// Waits until every enqueued copy has landed. Any thread.
    void Drain();

    /// Waits for pending copies overlapping [addr, addr + size). Any thread.
    void BeforeGuestWrite(VAddr addr, u64 size);

    static void GuestWriteHook(void* ctx, VAddr addr, u64 size) {
        static_cast<GuestCopyWorker*>(ctx)->BeforeGuestWrite(addr, size);
    }

private:
    static constexpr u64 Capacity = 4096;
    static constexpr u64 ReportInterval = 1'000'000;
    // nhlport: with lazy wake, a publish leaves a sleeping worker asleep until this much work has
    // gathered; anything that waits for copies (Drain, a guest write, backpressure) wakes it.
    static constexpr u64 LazyWakeJobs = 32;
    static constexpr u64 LazyWakeBytes = 64 * 1024;

    void Run(std::stop_token stop);
    void Process(u64 begin, u64 end);
    void WaitConsumed(u64 target);
    void Publish(u64 end);
    void Wake();
    void Report();

    Core::MemoryManager* memory;
    const bool verify;
    const bool batch;
    bool long_idle_spin{};
    bool long_idle_spin_ab{};
    bool lazy_wake{};
    bool lazy_wake_ab{};
    u64 unwoken_jobs{};  ///< command thread: jobs published since the worker was last woken
    u64 unwoken_bytes{}; ///< command thread: their bytes
    u64 pending_end{};
    u64 cached_consumed{};

    std::array<std::atomic<VAddr>, Capacity> job_addr{};
    std::array<std::atomic<u64>, Capacity> job_size{};
    std::array<u8*, Capacity> job_dest{};
    std::vector<std::vector<u8>> snapshots;
    std::vector<u8> scratch;
    std::thread::id producer{};

    std::atomic<u64> published{};
    std::atomic<u64> consumed{};
    std::atomic<bool> worker_sleeping{};
    std::atomic<u32> waiters{};
    // nhlport: the sleeping worker waits on this word, and a publish or the destructor bumps it.
    // Waits use the atomics' own wait/notify (futex / WaitOnAddress), so neither side takes a
    // mutex; the command thread used to lock one on every publish that found the worker asleep.
    std::atomic<u32> wake_seq{};

    std::atomic<u64> bytes{};
    std::atomic<u64> busy_ns{};
    std::atomic<u64> mismatches{};
    std::atomic<u64> drains{};
    std::atomic<u64> drain_wait_ns{};
    std::atomic<u64> range_checks{};
    std::atomic<u64> range_waits{};
    std::atomic<u64> range_wait_ns{};
    std::atomic<u64> backpressure_waits{};
    std::atomic<u64> wakes{};
    std::atomic<u64> lazy_skips{};
    u64 next_report = ReportInterval;
    u64 report_start_ns{};

    std::jthread thread;
};

// Splits one large guest-to-host copy across helper threads; Copy returns once all of it landed.
class ParallelGuestCopy {
public:
    explicit ParallelGuestCopy(Core::MemoryManager* memory);

    ParallelGuestCopy(const ParallelGuestCopy&) = delete;
    ParallelGuestCopy& operator=(const ParallelGuestCopy&) = delete;

    void Copy(VAddr addr, u8* dest, u64 size);

private:
    static constexpr u64 PartSize = 1ULL << 20;
    static constexpr u32 NumHelpers = 3;

    void Run(std::stop_token stop);
    void Work(std::unique_lock<std::mutex>& lk);

    Core::MemoryManager* memory;
    std::mutex caller_mutex;
    std::mutex mutex;
    std::condition_variable_any work_cv;
    std::condition_variable done_cv;
    VAddr job_addr{};
    u8* job_dest{};
    u64 job_size{};
    u64 num_parts{};
    u64 next_part{};
    u64 done_parts{};
    u64 generation{};
    std::array<std::jthread, NumHelpers> helpers;
};

} // namespace VideoCore

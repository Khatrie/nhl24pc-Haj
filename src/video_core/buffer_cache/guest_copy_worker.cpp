// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <cstring>

#include "common/assert.h"
#include "common/diag_log.h"
#include "common/logging/log.h"
#include "common/thread.h"
#include "core/memory.h"
#include "video_core/buffer_cache/guest_copy_worker.h"

#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#endif

namespace VideoCore {

namespace {

u64 NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void CpuRelax() {
#if defined(_M_X64) || defined(__x86_64__)
    _mm_pause();
#else
    std::this_thread::yield();
#endif
}

constexpr u32 SpinIterations = 4096;
constexpr u32 IdleSpinIterations = 256;
constexpr u32 LongIdleSpinIterations = 8192;

thread_local GuestCopyWorker* batching_worker{};

} // namespace

GuestCopyWorker::GuestCopyWorker(Core::MemoryManager* memory_, bool verify_, bool batch_)
    : memory{memory_}, verify{verify_}, batch{batch_}, report_start_ns{NowNs()} {
    // nhlport (CP60-15): NHLPORT_COPY_IDLE_SPIN=1 keeps the idle worker spinning about 32 times
    // longer before it sleeps, so a stream of draws does not pay a wake-up per copy ("ab" follows
    // the A/B arm).
    const auto spin_mode = Diag::ReadSwitch("NHLPORT_COPY_IDLE_SPIN", Diag::SwitchMode::Off);
    long_idle_spin = spin_mode == Diag::SwitchMode::On;
    long_idle_spin_ab = spin_mode == Diag::SwitchMode::Ab;
    // nhlport: a publish wakes a sleeping worker only once LazyWakeJobs copies or LazyWakeBytes
    // have gathered, instead of on every draw; a wait for copies always wakes it. On unless
    // NHLPORT_COPY_LAZY_WAKE=0, "ab" follows the A/B arm (for measuring only).
    const auto lazy_mode = Diag::ReadSwitch("NHLPORT_COPY_LAZY_WAKE", Diag::SwitchMode::On);
    lazy_wake = lazy_mode == Diag::SwitchMode::On;
    lazy_wake_ab = lazy_mode == Diag::SwitchMode::Ab;
    if (verify) {
        snapshots.resize(Capacity);
    }
    thread = std::jthread([this](std::stop_token stop) { Run(stop); });
}

GuestCopyWorker::~GuestCopyWorker() {
    Drain();
    thread.request_stop();
    wake_seq.fetch_add(1, std::memory_order_seq_cst);
    wake_seq.notify_all();
    thread.join();
}

void GuestCopyWorker::Enqueue(VAddr addr, u8* dest, u64 size) {
    const u64 index = batch ? pending_end : published.load(std::memory_order_relaxed);
    if (batch) {
        if (index - cached_consumed >= Capacity) {
            cached_consumed = consumed.load(std::memory_order_acquire);
            if (index - cached_consumed >= Capacity) {
                backpressure_waits.fetch_add(1, std::memory_order_relaxed);
                Publish(index);
                WaitConsumed(index - Capacity + 1);
                cached_consumed = consumed.load(std::memory_order_acquire);
            }
        }
    } else if (index - consumed.load(std::memory_order_acquire) >= Capacity) {
        backpressure_waits.fetch_add(1, std::memory_order_relaxed);
        WaitConsumed(index - Capacity + 1);
    }
    const u64 slot = index % Capacity;
    job_addr[slot].store(addr, std::memory_order_relaxed);
    job_size[slot].store(size, std::memory_order_relaxed);
    job_dest[slot] = dest;
    ++unwoken_jobs;
    unwoken_bytes += size;
    if (verify) {
        const auto self = std::this_thread::get_id();
        if (producer == std::thread::id{}) {
            producer = self;
        }
        ASSERT_MSG(producer == self, "CP60-07 copy worker: enqueue from a second thread");
        auto& snapshot = snapshots[slot];
        snapshot.resize(size);
        memory->CopySparseMemory(addr, snapshot.data(), size);
    }
    if (batch) {
        pending_end = index + 1;
        if (batching_worker != this) {
            Publish(pending_end);
        }
        return;
    }
    Publish(index + 1);
}

void GuestCopyWorker::Publish(u64 end) {
    if (batch && published.load(std::memory_order_relaxed) == end) {
        return;
    }
    published.store(end, std::memory_order_seq_cst);
    // A worker that set worker_sleeping before this store reads wake_seq before it checks
    // published, so either it sees the new end or the bump in Wake ends its wait. A worker that
    // had not set it yet sees the new end before it sleeps.
    if (worker_sleeping.load(std::memory_order_seq_cst)) {
        const bool lazy = lazy_wake_ab ? Diag::AbArmOn() : lazy_wake;
        if (lazy && unwoken_jobs < LazyWakeJobs && unwoken_bytes < LazyWakeBytes) {
            lazy_skips.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        Wake();
    }
    unwoken_jobs = 0;
    unwoken_bytes = 0;
}

void GuestCopyWorker::Wake() {
    wakes.fetch_add(1, std::memory_order_relaxed);
    wake_seq.fetch_add(1, std::memory_order_seq_cst);
    wake_seq.notify_one();
}

void GuestCopyWorker::BeginBatch() {
    if (batch) {
        batching_worker = this;
    }
}

void GuestCopyWorker::EndBatch() {
    if (batch) {
        batching_worker = nullptr;
        Publish(pending_end);
    }
}

void GuestCopyWorker::Drain() {
    if (batching_worker == this) {
        Publish(pending_end);
    }
    const u64 target = published.load(std::memory_order_acquire);
    if (consumed.load(std::memory_order_acquire) >= target) {
        return;
    }
    drains.fetch_add(1, std::memory_order_relaxed);
    const u64 start = NowNs();
    WaitConsumed(target);
    drain_wait_ns.fetch_add(NowNs() - start, std::memory_order_relaxed);
}

void GuestCopyWorker::BeforeGuestWrite(VAddr addr, u64 size) {
    Diag::NoteGuestWrite();
    if (batching_worker == this) {
        Publish(pending_end);
    }
    const u64 end = published.load(std::memory_order_acquire);
    u64 index = consumed.load(std::memory_order_acquire);
    if (index >= end) {
        return;
    }
    range_checks.fetch_add(1, std::memory_order_relaxed);
    u64 last_overlap = 0;
    bool overlaps = false;
    for (; index < end; ++index) {
        const u64 slot = index % Capacity;
        const VAddr job_start = job_addr[slot].load(std::memory_order_relaxed);
        const u64 job_end = job_start + job_size[slot].load(std::memory_order_relaxed);
        if (job_start < addr + size && addr < job_end) {
            overlaps = true;
            last_overlap = index;
        }
    }
    if (!overlaps) {
        return;
    }
    range_waits.fetch_add(1, std::memory_order_relaxed);
    const u64 start = NowNs();
    WaitConsumed(last_overlap + 1);
    range_wait_ns.fetch_add(NowNs() - start, std::memory_order_relaxed);
}

void GuestCopyWorker::WaitConsumed(u64 target) {
    // Lazy wake can leave published copies with a sleeping worker. The copies up to target were
    // published before this call read them, so a worker that is not asleep now sees them before
    // it sleeps.
    if (consumed.load(std::memory_order_seq_cst) < target &&
        worker_sleeping.load(std::memory_order_seq_cst)) {
        Wake();
    }
    for (u32 i = 0; i < SpinIterations; ++i) {
        if (consumed.load(std::memory_order_acquire) >= target) {
            return;
        }
        CpuRelax();
    }
    // The worker stores consumed before it reads waiters, so either the load below sees its
    // store or the worker sees this waiter and notifies.
    waiters.fetch_add(1, std::memory_order_seq_cst);
    while (true) {
        const u64 current = consumed.load(std::memory_order_seq_cst);
        if (current >= target) {
            break;
        }
        consumed.wait(current, std::memory_order_seq_cst);
    }
    waiters.fetch_sub(1, std::memory_order_relaxed);
}

void GuestCopyWorker::Run(std::stop_token stop) {
    Common::SetCurrentThreadName("shadPS4:GpuCopy");
    Common::PinCurrentThreadToCore(2);
    while (true) {
        const u64 begin = consumed.load(std::memory_order_relaxed);
        u64 end = published.load(std::memory_order_acquire);
        const u32 idle_spin = (long_idle_spin_ab ? Diag::AbArmOn() : long_idle_spin)
                                  ? LongIdleSpinIterations
                                  : IdleSpinIterations;
        for (u32 i = 0; end == begin && i < idle_spin; ++i) {
            CpuRelax();
            end = published.load(std::memory_order_acquire);
        }
        if (end == begin) {
            worker_sleeping.store(true, std::memory_order_seq_cst);
            while (true) {
                const u32 seq = wake_seq.load(std::memory_order_seq_cst);
                end = published.load(std::memory_order_seq_cst);
                if (end != begin || stop.stop_requested()) {
                    break;
                }
                wake_seq.wait(seq, std::memory_order_seq_cst);
            }
            worker_sleeping.store(false, std::memory_order_relaxed);
            if (end == begin) {
                return;
            }
        }
        const u64 start = NowNs();
        Process(begin, end);
        busy_ns.fetch_add(NowNs() - start, std::memory_order_relaxed);
        consumed.store(end, std::memory_order_seq_cst);
        if (waiters.load(std::memory_order_seq_cst) != 0) {
            consumed.notify_all();
        }
        if (end >= next_report) {
            Report();
            next_report = end + ReportInterval;
        }
    }
}

void GuestCopyWorker::Process(u64 begin, u64 end) {
    u64 copied = 0;
    for (u64 index = begin; index < end; ++index) {
        const u64 slot = index % Capacity;
        const VAddr addr = job_addr[slot].load(std::memory_order_relaxed);
        const u64 size = job_size[slot].load(std::memory_order_relaxed);
        u8* dest = job_dest[slot];
        copied += size;
        if (!verify) {
            memory->CopySparseMemory(addr, dest, size);
            continue;
        }
        scratch.resize(size);
        memory->CopySparseMemory(addr, scratch.data(), size);
        const auto& snapshot = snapshots[slot];
        if (std::memcmp(scratch.data(), snapshot.data(), size) != 0) {
            const u64 count = mismatches.fetch_add(1, std::memory_order_relaxed) + 1;
            if (count <= 32) {
                u64 offset = 0;
                while (offset < size && scratch[offset] == snapshot[offset]) {
                    ++offset;
                }
                LOG_WARNING(Render, "CP60-07 verify: copy {:#x}+{:#x} changed after enqueue at +{:#x}",
                            addr, size, offset);
            }
        }
        std::memcpy(dest, snapshot.data(), size);
    }
    bytes.fetch_add(copied, std::memory_order_relaxed);
}

void GuestCopyWorker::Report() {
    const u64 now = NowNs();
    const double seconds = static_cast<double>(now - report_start_ns) / 1e9;
    const u64 jobs = consumed.load(std::memory_order_relaxed);
    LOG_INFO(Render,
             "CP60-07 copy worker: {} copies, {:.1f} MiB; interval {:.1f} s, busy {:.1f}%; drains {} "
             "wait {:.1f} ms; range checks {} waits {} wait {:.1f} ms; backpressure {}; wakes {} "
             "lazy skips {}; verify mismatches {}",
             jobs, static_cast<double>(bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
             seconds,
             seconds > 0 ? 100.0 * static_cast<double>(busy_ns.exchange(0)) / (seconds * 1e9) : 0.0,
             drains.load(std::memory_order_relaxed),
             static_cast<double>(drain_wait_ns.load(std::memory_order_relaxed)) / 1e6,
             range_checks.load(std::memory_order_relaxed), range_waits.load(std::memory_order_relaxed),
             static_cast<double>(range_wait_ns.load(std::memory_order_relaxed)) / 1e6,
             backpressure_waits.load(std::memory_order_relaxed),
             wakes.load(std::memory_order_relaxed), lazy_skips.load(std::memory_order_relaxed),
             mismatches.load(std::memory_order_relaxed));
    report_start_ns = now;
}

ParallelGuestCopy::ParallelGuestCopy(Core::MemoryManager* memory_) : memory{memory_} {
    for (auto& helper : helpers) {
        helper = std::jthread([this](std::stop_token stop) { Run(stop); });
    }
}

void ParallelGuestCopy::Copy(VAddr addr, u8* dest, u64 size) {
    if (size < 2 * PartSize) {
        memory->CopySparseMemory(addr, dest, size);
        return;
    }
    std::scoped_lock caller{caller_mutex};
    std::unique_lock lk{mutex};
    job_addr = addr;
    job_dest = dest;
    job_size = size;
    num_parts = (size + PartSize - 1) / PartSize;
    next_part = 0;
    done_parts = 0;
    ++generation;
    work_cv.notify_all();
    Work(lk);
    done_cv.wait(lk, [this] { return done_parts == num_parts; });
}

void ParallelGuestCopy::Work(std::unique_lock<std::mutex>& lk) {
    while (next_part < num_parts) {
        const u64 offset = next_part++ * PartSize;
        const VAddr addr = job_addr + offset;
        u8* const dest = job_dest + offset;
        const u64 size = std::min(PartSize, job_size - offset);
        lk.unlock();
        memory->CopySparseMemory(addr, dest, size);
        lk.lock();
        if (++done_parts == num_parts) {
            done_cv.notify_all();
        }
    }
}

void ParallelGuestCopy::Run(std::stop_token stop) {
    Common::SetCurrentThreadName("shadPS4:GpuCopyHelper");
    u64 seen = 0;
    std::unique_lock lk{mutex};
    while (work_cv.wait(lk, stop, [&] { return generation != seen; })) {
        seen = generation;
        Work(lk);
    }
}

} // namespace VideoCore

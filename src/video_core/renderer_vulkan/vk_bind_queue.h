// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (CP60-10 step 4, RENDERER_PARALLEL_PREPARE.md): bounded single-producer,
// single-consumer ring of in-place items between the command thread (prepare) and the bind
// thread. The producer fills a slot it acquired and publishes it; the consumer executes slots in
// order and releases them. Both sides spin briefly, then sleep on a condition variable.

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <fmt/format.h>

#include "common/types.h"

namespace Vulkan {

template <typename Item, size_t N>
class BindQueue {
    static_assert((N & (N - 1)) == 0);

public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto Spin = std::chrono::microseconds(30);
    static constexpr auto WakeCheck = std::chrono::milliseconds(2);

    Item& Acquire() {
        if (head - tail.load(std::memory_order_acquire) >= N) {
            WaitFor([&] { return head - tail.load(std::memory_order_acquire) < N; },
                    full_wait_ns);
        }
        return items[head & (N - 1)];
    }

    void Publish() {
        published.store(++head, std::memory_order_seq_cst);
        if (consumer_sleeping.load(std::memory_order_seq_cst)) {
            std::scoped_lock lk{mutex};
            consumer_cv.notify_one();
        }
    }

    bool Empty() const {
        return tail.load(std::memory_order_acquire) == head;
    }

    u64 Pending() const {
        return head - tail.load(std::memory_order_acquire);
    }

    void Drain() {
        if (!Empty()) {
            WaitFor([&] { return tail.load(std::memory_order_acquire) == head; }, drain_wait_ns);
        }
    }

    Item* Front(std::stop_token stop) {
        const u64 t = tail.load(std::memory_order_relaxed);
        if (published.load(std::memory_order_acquire) == t) {
            const auto spin_end = Clock::now() + Spin;
            while (published.load(std::memory_order_acquire) == t && !stop.stop_requested() &&
                   Clock::now() < spin_end) {
                std::this_thread::yield();
            }
            if (published.load(std::memory_order_acquire) == t) {
                std::unique_lock lk{mutex};
                consumer_sleeping.store(true, std::memory_order_seq_cst);
                while (!consumer_cv.wait_for(lk, stop, WakeCheck, [&] {
                    return published.load(std::memory_order_seq_cst) != t;
                }) && !stop.stop_requested()) {
                }
                consumer_sleeping.store(false, std::memory_order_relaxed);
                if (published.load(std::memory_order_acquire) == t) {
                    return nullptr;
                }
            }
        }
        return &items[t & (N - 1)];
    }

    void Pop() {
        tail.store(tail.load(std::memory_order_relaxed) + 1, std::memory_order_seq_cst);
        if (producer_sleeping.load(std::memory_order_seq_cst)) {
            std::scoped_lock lk{mutex};
            producer_cv.notify_one();
        }
    }

    std::string StallReport() const {
        return fmt::format("bind queue: published {} popped {} consumer sleeping {} producer "
                           "sleeping {}",
                           published.load(std::memory_order_relaxed),
                           tail.load(std::memory_order_relaxed),
                           consumer_sleeping.load(std::memory_order_relaxed),
                           producer_sleeping.load(std::memory_order_relaxed));
    }

    u64 TakeFullWaitNs() {
        return std::exchange(full_wait_ns, 0);
    }

    u64 TakeDrainWaitNs() {
        return std::exchange(drain_wait_ns, 0);
    }

private:
    template <typename Pred>
    void WaitFor(Pred&& ready, u64& wait_ns) {
        const auto start = Clock::now();
        const auto spin_end = start + Spin;
        while (!ready() && Clock::now() < spin_end) {
            std::this_thread::yield();
        }
        if (!ready()) {
            std::unique_lock lk{mutex};
            producer_sleeping.store(true, std::memory_order_seq_cst);
            while (!producer_cv.wait_for(lk, WakeCheck, ready)) {
            }
            producer_sleeping.store(false, std::memory_order_relaxed);
        }
        wait_ns += static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
    }

    std::array<Item, N> items{};
    u64 head = 0;
    u64 full_wait_ns = 0;
    u64 drain_wait_ns = 0;
    alignas(64) std::atomic<u64> published{0};
    alignas(64) std::atomic<u64> tail{0};
    alignas(64) std::atomic<bool> consumer_sleeping{false};
    std::atomic<bool> producer_sleeping{false};
    std::mutex mutex;
    std::condition_variable_any consumer_cv;
    std::condition_variable producer_cv;
};

} // namespace Vulkan

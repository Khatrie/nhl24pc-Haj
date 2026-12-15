// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <thread>
#include <type_traits>
#include <utility>
#include "common/adaptive_mutex.h"
#include "common/assert.h"
#include "common/debug.h"
#include "common/diag_log.h"
#include "common/div_ceil.h"
#include "common/error.h"
#include "common/multi_level_page_table.h"
#include "common/signal_context.h"
#include "common/thread.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "core/native_rc2.h"
#include "core/signals.h"
#include "video_core/page_manager.h"
#include "video_core/perf_counters.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"

#ifndef _WIN64
#include <sys/mman.h>
#include "common/adaptive_mutex.h"
#else
#include <windows.h>
#endif

#ifdef __linux__
#include <thread>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#else
#include "common/spin_lock.h"
#endif

namespace VideoCore {

struct PageManager::Impl {
    struct PageState {
        // nhlport (NHLPORT_DEFER_PROTECT): signed so that a change landing before an earlier
        // one (see RegionManager::PendingWatchers) passes through -1 and back. A page is
        // protected while its count is above zero.
        s16 num_write_watchers;
        s16 num_read_watchers;

        Core::MemoryPermission WritePerm() const noexcept {
            return num_write_watchers <= 0 ? Core::MemoryPermission::Write
                                           : Core::MemoryPermission::None;
        }

        Core::MemoryPermission ReadPerm() const noexcept {
            return num_read_watchers <= 0 ? Core::MemoryPermission::Read
                                          : Core::MemoryPermission::None;
        }

        Core::MemoryPermission Perms() const noexcept {
            return ReadPerm() | WritePerm();
        }

        template <bool is_read>
        s16 GetPage() const {
            if constexpr (is_read) {
                return num_read_watchers;
            } else {
                return num_write_watchers;
            }
        }

        Core::MemoryPermission Update(PageOp write_op, bool update_write = true,
                                      PageOp read_op = PageOp::None, bool update_read = false) {
            // Out-of-order landing can only ever be off by the changes in flight, a handful of
            // threads; anything beyond that is a real imbalance.
            constexpr s16 InFlightSlack = 64;
            const bool relaxed = PageManager::DeferProtectPossible();
            if (update_read) {
                if (read_op == PageOp::Track) {
                    ASSERT_MSG(relaxed ? num_read_watchers < InFlightSlack : num_read_watchers == 0,
                               "Too many watchers");
                } else if (read_op == PageOp::Untrack) {
                    ASSERT_MSG(relaxed ? num_read_watchers > -InFlightSlack : num_read_watchers > 0,
                               "Not enough watchers");
                }
                num_read_watchers += std::to_underlying(read_op);
            }
            if (update_write) {
                if (write_op == PageOp::Track) {
                    ASSERT_MSG(num_write_watchers < 255 + (relaxed ? InFlightSlack : 0),
                               "Too many watchers");
                } else if (write_op == PageOp::Untrack) {
                    ASSERT_MSG(relaxed ? num_write_watchers > -InFlightSlack
                                       : num_write_watchers > 0,
                               "Not enough watchers");
                }
                num_write_watchers += std::to_underlying(write_op);
            }
            return Perms();
        }
    };

    static constexpr size_t ADDRESS_BITS = 40;
    static constexpr size_t NUM_ADDRESS_PAGES = 1ULL << (40 - PM_PAGE_BITS);
    static constexpr size_t NUM_ADDRESS_LOCKS = NUM_ADDRESS_PAGES / NUM_REGION_PAGES;
    inline static Vulkan::Rasterizer* rasterizer;
    // nhlport (TR P1-C): NHLPORT_OPT_PROTECT_STATS=1 counts protection changes.
    inline static bool protect_stats = false;
    // nhlport (CP60-15): NHLPORT_PROTECT_GAP_CAP=1 ends a protection range at a run of more than
    // MaxProtectGapPages pages whose protection does not change ("ab" follows the A/B arm).
    static constexpr u64 MaxProtectGapPages = 16;
    inline static bool protect_gap_cap = false;
    inline static bool protect_gap_cap_ab = false;
    static bool CapProtectGaps() {
        return protect_gap_cap_ab ? Diag::AbArmOn() : protect_gap_cap;
    }

    enum class ProtectSource : u32 { Region = 0, Watchers = 1 };
    void ProtectCounted(ProtectSource source, VAddr address, size_t size,
                        Core::MemoryPermission perms);

    Impl() = default;
    virtual ~Impl() = default;

    virtual void OnMap(VAddr address, size_t size) {
        // No-op
        EnsurePages(address, address + size);
    }

    virtual void OnUnmap(VAddr address, size_t size) {
        // No-op
    }

    virtual void Protect(VAddr address, size_t size, Core::MemoryPermission perms) = 0;

    void EnsurePages(VAddr begin, VAddr end) {
        end = std::min(end, VAddr{1} << ADDRESS_BITS) - 1;
        const size_t start_page = begin >> PM_PAGE_BITS;
        const size_t end_page = end >> PM_PAGE_BITS;
        cached_pages.reserve(start_page, end_page);
        locks.reserve(start_page, end_page);
    }

    void UpdatePageWatchers(VAddr addr, u64 size, PageOp write_op) {
        const u64 page_start = addr >> PM_PAGE_BITS;
        const u64 page_end = Common::DivCeil(addr + size, PM_PAGE_SIZE);

        Core::MemoryPermission perms{};
        u64 range_begin = page_start;
        u64 range_pages = 0;
        u64 potential_pages = 0;

        const auto release_pending = [&] {
            if (range_pages > 0) {
                if (protect_stats) [[unlikely]] {
                    ProtectCounted(ProtectSource::Watchers, range_begin << PM_PAGE_BITS,
                                   range_pages << PM_PAGE_BITS, perms);
                } else {
                    Protect(range_begin << PM_PAGE_BITS, range_pages << PM_PAGE_BITS,
                            perms);
                }
                range_pages = 0;
                potential_pages = 0;
            }
        };

        // Iterate requested pages
        const u64 aligned_addr = page_start << PM_PAGE_BITS;
        const u64 aligned_end = page_end << PM_PAGE_BITS;
        if (!rasterizer->IsMapped(aligned_addr, aligned_end - aligned_addr)) {
            LOG_WARNING(Render,
                        "Tracking memory region {:#x} - {:#x} which is not fully GPU mapped.",
                        aligned_addr, aligned_end);
            EnsurePages(aligned_addr, aligned_end);
        }

        for (u64 page = page_start; page != page_end; ++page) {
            PageState* state = cached_pages.find(page);
            if (!state) {
                continue;
            }

            locks[page].lock();

            const auto old_perms = state->Perms();
            if (page == page_start) {
                perms = old_perms;
            }

            // Apply the change to the page state
            const auto new_perms = state->Update(write_op);
            if (new_perms != perms) [[unlikely]] {
                // If the protection changed add pending (un)protect action
                release_pending();
                perms = new_perms;
            } else if (range_pages != 0) {
                ++potential_pages;
            }

            // If the page must be (un)protected
            if (new_perms != old_perms) {
                if (range_pages == 0) {
                    // Start a new potential range
                    range_begin = page;
                    potential_pages = 1;
                }
                // Extend current range up to potential range
                range_pages = potential_pages;
            }
        }

        // Add pending (un)protect action
        release_pending();

        for (u64 page = page_start; page != page_end; ++page) {
            if (auto* lock = locks.find(page)) {
                lock->unlock();
            }
        }
    }

    void UpdatePageWatchersForRegion(VAddr base_addr, const Bounds& bounds,
                                     const RegionBits& write_mask, const RegionBits& read_mask,
                                     PageOp write_op, PageOp read_op) {
        const u64 base_page = base_addr >> PM_PAGE_BITS;
        const u64 page_start = bounds.start_word * PAGES_PER_WORD + bounds.start_page;
        const u64 page_end = bounds.end_word * PAGES_PER_WORD + bounds.end_page + 1;

        Core::MemoryPermission perms{};
        u64 range_begin = base_page + page_start;
        u64 range_pages = 0;
        u64 potential_pages = 0;
        const bool cap_gaps = CapProtectGaps();

        const auto release_pending = [&] {
            if (range_pages > 0) {
                if (protect_stats) [[unlikely]] {
                    ProtectCounted(ProtectSource::Region, range_begin << PM_PAGE_BITS,
                                   range_pages << PM_PAGE_BITS, perms);
                } else {
                    Protect(range_begin << PM_PAGE_BITS, range_pages << PM_PAGE_BITS,
                            perms);
                }
                range_pages = 0;
                potential_pages = 0;
            }
        };

        for (u64 page = page_start; page != page_end; ++page) {
            PageState* state = cached_pages.find(base_page + page);
            if (!state) {
                continue;
            }

            locks[base_page + page].lock();

            const auto old_perms = state->Perms();
            if (page == page_start) {
                perms = old_perms;
            }

            // Apply the change to the page state
            const bool update_write = write_op != PageOp::None && write_mask.GetPage(page);
            const bool update_read = read_op != PageOp::None && read_mask.GetPage(page);
            const auto new_perms = state->Update(write_op, update_write, read_op, update_read);

            if (new_perms != perms) [[unlikely]] {
                // If the protection changed add pending (un)protect action
                release_pending();
                perms = new_perms;
            } else if (range_pages != 0) {
                // If the protection did not change, extend the potential range
                ++potential_pages;
                if (cap_gaps && potential_pages - range_pages > MaxProtectGapPages) {
                    release_pending();
                }
            }

            // If the page must be (un)protected
            if (new_perms != old_perms) {
                if (range_pages == 0) {
                    // Start a new potential range
                    range_begin = base_page + page;
                    potential_pages = 1;
                }
                // Extend current rango up to potential range
                range_pages = potential_pages;
            }
        }

        // Add pending (un)protect action
        release_pending();

        for (u64 page = page_start; page != page_end; ++page) {
            if (auto* lock = locks.find(base_page + page)) {
                lock->unlock();
            }
        }
    }

    struct PageTraits {
        using Entry = PageState;
        static constexpr size_t ADDRESS_SPACE_BITS = ADDRESS_BITS;
        static constexpr size_t L1_BITS = 16;
        static constexpr size_t PAGE_BITS = PM_PAGE_BITS;
        static constexpr bool NULL_CHECK = false;
    };
    Common::MultiLevelPageTable<PageTraits> cached_pages;
    struct MutexTraits {
#ifdef PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP
        using Entry = Common::AdaptiveMutex;
#else
        using Entry = std::mutex;
#endif
        static constexpr size_t ADDRESS_SPACE_BITS = ADDRESS_BITS;
        static constexpr size_t L1_BITS = 16;
        static constexpr size_t PAGE_BITS = PM_PAGE_BITS;
        static constexpr bool NULL_CHECK = false;
    };
    Common::MultiLevelPageTable<MutexTraits> locks;
};

// nhlport (TR P1-C): protection-change statistics, only touched when protect_stats is on.
// ProtectCounted can run inside the guest fault handler with page locks held: it only
// bumps lock-free counters; the log line is written by LogProtectStatsIfDue.
// "cmd" = GPU command thread, "other" = guest threads (write/read faults, readback waits).
// Protect = access reduced (track), unprotect = back to read-write (untrack).
namespace {
struct ProtectClassStats {
    std::atomic<u64> calls{0};
    std::atomic<u64> pages{0};
    std::atomic<u64> ns{0};
    std::atomic<u64> max_ns{0};
};
struct ProtectStats {
    std::array<ProtectClassStats, 4> cls{}; // [cmd prot, cmd unprot, other prot, other unprot]
    std::array<std::atomic<u64>, 2> cmd_by_source{}; // Region, Watchers
    std::array<std::atomic<u64>, 4> cmd_pages_hist{}; // 1, 2-16, 17-256, >256 pages
    std::atomic<u64> cmd_draws_with_calls{0};
    std::atomic<u64> cmd_same_draw_followups{0};
    std::atomic<u64> cmd_same_draw_adjacent{0};
    std::atomic<u64> cmd_hot_reprotect{0};
    std::array<std::atomic<u64>, 4096> last_protect{}; // page << 16 | frame (direct-mapped)
    std::atomic<u64> last_log_ns{0};
    std::array<u64, 4> logged_calls{};
    std::array<u64, 4> logged_pages{};
    std::array<u64, 4> logged_ns{};
    std::array<u64, 2> logged_source{};
    std::array<u64, 4> logged_hist{};
    u64 logged_draws_with_calls{};
    u64 logged_followups{};
    u64 logged_adjacent{};
    u64 logged_hot{};
    u64 logged_draws{};
    u64 logged_frames{};
};
ProtectStats protect_stats_data;

struct ProtectDrawState {
    u64 draw_tag; // draw id + 1, 0 = none
    VAddr begin;
    VAddr end;
    Core::MemoryPermission perms;
};
static_assert(std::is_trivially_default_constructible_v<ProtectDrawState>);
thread_local ProtectDrawState protect_draw_state;

constexpr u64 ProtectStatsLogIntervalNs = 10ULL * 1000 * 1000 * 1000;

u64 TakeDelta(u64 now, u64& logged) {
    const u64 delta = now - logged;
    logged = now;
    return delta;
}

void LogProtectStats() {
    const u64 now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now().time_since_epoch())
                           .count();
    auto& s = protect_stats_data;
    u64 last = s.last_log_ns.load(std::memory_order_relaxed);
    if (last == 0) {
        s.last_log_ns.compare_exchange_strong(last, now_ns, std::memory_order_relaxed);
        return;
    }
    if (now_ns - last < ProtectStatsLogIntervalNs ||
        !s.last_log_ns.compare_exchange_strong(last, now_ns, std::memory_order_relaxed)) {
        return;
    }
    std::array<u64, 4> calls{};
    std::array<u64, 4> pages{};
    std::array<u64, 4> us{};
    std::array<u64, 4> max_us{};
    for (size_t i = 0; i < 4; ++i) {
        calls[i] = TakeDelta(s.cls[i].calls.load(std::memory_order_relaxed), s.logged_calls[i]);
        pages[i] = TakeDelta(s.cls[i].pages.load(std::memory_order_relaxed), s.logged_pages[i]);
        us[i] = TakeDelta(s.cls[i].ns.load(std::memory_order_relaxed), s.logged_ns[i]) / 1000;
        max_us[i] = s.cls[i].max_ns.exchange(0, std::memory_order_relaxed) / 1000;
    }
    std::array<u64, 2> source{};
    for (size_t i = 0; i < 2; ++i) {
        source[i] = TakeDelta(s.cmd_by_source[i].load(std::memory_order_relaxed),
                              s.logged_source[i]);
    }
    std::array<u64, 4> hist{};
    for (size_t i = 0; i < 4; ++i) {
        hist[i] = TakeDelta(s.cmd_pages_hist[i].load(std::memory_order_relaxed), s.logged_hist[i]);
    }
    const u64 draws_with_calls = TakeDelta(
        s.cmd_draws_with_calls.load(std::memory_order_relaxed), s.logged_draws_with_calls);
    const u64 followups = TakeDelta(s.cmd_same_draw_followups.load(std::memory_order_relaxed),
                                    s.logged_followups);
    const u64 adjacent =
        TakeDelta(s.cmd_same_draw_adjacent.load(std::memory_order_relaxed), s.logged_adjacent);
    const u64 hot = TakeDelta(s.cmd_hot_reprotect.load(std::memory_order_relaxed), s.logged_hot);
    const u64 draws = TakeDelta(VideoCore::Perf::draws.load(std::memory_order_relaxed) +
                                    VideoCore::Perf::dispatches.load(std::memory_order_relaxed),
                                s.logged_draws);
    const u64 frames =
        TakeDelta(VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), s.logged_frames);
    const u64 cmd_calls = calls[0] + calls[1];
    const double secs = double(now_ns - last) / 1e9;
    LOG_INFO(Render,
             "Protect stats ({:.1f}s, {} draws+dispatches, {} frames): "
             "cmd prot {} calls {} pages {} us (max {} us), cmd unprot {} calls {} pages {} us "
             "(max {} us), other prot {} calls {} pages {} us, other unprot {} calls {} pages "
             "{} us (max {} us); cmd calls/draw {:.3f}, cmd us/draw {:.3f}, draws with calls "
             "{}, same-draw followups {} (adjacent {}), hot reprotect {}; cmd source region "
             "{} watchers {}; cmd pages/call hist 1:{} 2-16:{} 17-256:{} >256:{}",
             secs, draws, frames, calls[0], pages[0], us[0], max_us[0], calls[1], pages[1],
             us[1], max_us[1], calls[2], pages[2], us[2], calls[3], pages[3], us[3],
             max_us[3], draws ? double(cmd_calls) / double(draws) : 0.0,
             draws ? double(us[0] + us[1]) / double(draws) : 0.0, draws_with_calls,
             followups, adjacent, hot, source[0], source[1], hist[0], hist[1], hist[2],
             hist[3]);
}
} // namespace

void PageManager::Impl::ProtectCounted(ProtectSource source, VAddr address, size_t size,
                                       Core::MemoryPermission perms) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    Protect(address, size, perms);
    const auto end = Clock::now();
    const u64 ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count();
    const u64 pages = size >> PM_PAGE_BITS;
    const bool is_cmd = std::this_thread::get_id() == rasterizer->GetGpuCommandProcessorThread();
    const bool is_unprotect = perms == Core::MemoryPermission::ReadWrite;
    auto& s = protect_stats_data;
    auto& cls = s.cls[(is_cmd ? 0 : 2) + (is_unprotect ? 1 : 0)];
    cls.calls.fetch_add(1, std::memory_order_relaxed);
    cls.pages.fetch_add(pages, std::memory_order_relaxed);
    cls.ns.fetch_add(ns, std::memory_order_relaxed);
    u64 prev_max = cls.max_ns.load(std::memory_order_relaxed);
    while (ns > prev_max &&
           !cls.max_ns.compare_exchange_weak(prev_max, ns, std::memory_order_relaxed)) {
    }
    if (!is_cmd) {
        return;
    }
    s.cmd_by_source[std::to_underlying(source)].fetch_add(1, std::memory_order_relaxed);
    const size_t bucket = pages <= 1 ? 0 : pages <= 16 ? 1 : pages <= 256 ? 2 : 3;
    s.cmd_pages_hist[bucket].fetch_add(1, std::memory_order_relaxed);

    const u64 draw_id = VideoCore::Perf::draws.load(std::memory_order_relaxed) +
                        VideoCore::Perf::dispatches.load(std::memory_order_relaxed);
    auto& d = protect_draw_state;
    if (d.draw_tag != draw_id + 1) {
        s.cmd_draws_with_calls.fetch_add(1, std::memory_order_relaxed);
    } else {
        s.cmd_same_draw_followups.fetch_add(1, std::memory_order_relaxed);
        if (d.perms == perms && (address == d.end || address + size == d.begin)) {
            s.cmd_same_draw_adjacent.fetch_add(1, std::memory_order_relaxed);
        }
    }
    d.draw_tag = draw_id + 1;
    d.begin = address;
    d.end = address + size;
    d.perms = perms;

    if (!is_unprotect) {
        const u64 page = address >> PM_PAGE_BITS;
        const u64 frame = VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed) & 0xffff;
        auto& slot = s.last_protect[(page * 0x9E3779B97F4A7C15ULL) >> 52];
        const u64 old = slot.exchange((page << 16) | frame, std::memory_order_relaxed);
        if ((old >> 16) == page && ((frame - (old & 0xffff)) & 0xffff) <= 1) {
            s.cmd_hot_reprotect.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

#ifdef __linux__
struct UffdImpl : public PageManager::Impl {
private:
    std::jthread ufd_thread;
    int uffd;

public:
    UffdImpl(Vulkan::Rasterizer* rasterizer_) : Impl() {
        rasterizer = rasterizer_;
        uffd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
        if (uffd == -1) {
            LOG_ERROR(Common_Memory,
                      "userfaultfd syscall failed: {}, falling back to signal implementation",
                      Common::GetLastErrorMsg());
            throw std::runtime_error("userfaultfd");
        }

        // Request uffdio features from kernel.
        uffdio_api api;
        api.api = UFFD_API;
        api.features = UFFD_FEATURE_THREAD_ID;
        const int ret = ioctl(uffd, UFFDIO_API, &api);
        if (ret != 0) {
            LOG_ERROR(Common_Memory,
                      "uffdio_api call failed: {}, falling back to signal implementation",
                      Common::GetLastErrorMsg());
            throw std::runtime_error("uffdio_api");
        }

        // Create uffd handler thread
        ufd_thread = std::jthread([&](std::stop_token token) { UffdHandler(token); });
    }

    ~UffdImpl() = default;

    void OnMap(VAddr address, size_t size) override {
        PageManager::Impl::OnMap(address, size);
        uffdio_register reg;
        reg.range.start = address;
        reg.range.len = size;
        reg.mode = UFFDIO_REGISTER_MODE_WP;
        const int ret = ioctl(uffd, UFFDIO_REGISTER, &reg);
        ASSERT_MSG(ret != -1, "Uffdio register failed with error: {}", Common::GetLastErrorMsg());
    }

    void OnUnmap(VAddr address, size_t size) override {
        uffdio_range range;
        range.start = address;
        range.len = size;
        const int ret = ioctl(uffd, UFFDIO_UNREGISTER, &range);
        ASSERT_MSG(ret != -1, "Uffdio unregister failed with error: {}", Common::GetLastErrorMsg());
    }

    void Protect(VAddr address, size_t size, Core::MemoryPermission perms) override {
        bool allow_write = True(perms & Core::MemoryPermission::Write);
        uffdio_writeprotect wp;
        wp.range.start = address;
        wp.range.len = size;
        wp.mode = allow_write ? UFFDIO_WRITEPROTECT_MODE_DONTWAKE : UFFDIO_WRITEPROTECT_MODE_WP;
        const int ret = ioctl(uffd, UFFDIO_WRITEPROTECT, &wp);
        ASSERT_MSG(ret != -1, "Uffdio writeprotect failed with error: {}",
                   Common::GetLastErrorMsg());
    }

    void UffdHandler(std::stop_token token) {
        Common::SetCurrentThreadName("shadPS4:Uffd");

        auto regions = Core::Memory::Instance()->GetAddressSpace().GetUsableRegions();
        for (auto& region : regions) {
            OnMap(region.lower(), region.upper());
        }
        LOG_INFO(Common_Memory, "registered reserved memory with userfaultfd");

        while (!token.stop_requested()) {
            pollfd pollfd;
            pollfd.fd = uffd;
            pollfd.events = POLLIN;

            // Block until the descriptor is ready for data reads.
            const int pollres = poll(&pollfd, 1, -1);
            switch (pollres) {
            case -1:
                perror("Poll userfaultfd");
                continue;
                break;
            case 0:
                continue;
            case 1:
                break;
            default:
                UNREACHABLE_MSG("Unexpected number of descriptors {} out of poll", pollres);
            }

            // We don't want an error condition to have occured.
            ASSERT_MSG(!(pollfd.revents & POLLERR), "POLLERR on userfaultfd");

            // We waited until there is data to read, we don't care about anything else.
            if (!(pollfd.revents & POLLIN)) {
                continue;
            }

            // Read message from kernel.
            uffd_msg msg;
            const int readret = read(uffd, &msg, sizeof(msg));
            if (readret == -1) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    continue;
                }
                LOG_ERROR(Common_Memory, "Unexpected result of uffd read: {}",
                          Common::GetLastErrorMsg());
                break;
            }
            ASSERT_MSG(readret == sizeof(msg), "Unexpected short read, exiting");
            ASSERT(msg.arg.pagefault.flags & UFFD_PAGEFAULT_FLAG_WP);

            // Notify rasterizer about the fault.
            const VAddr addr = msg.arg.pagefault.address;
            const auto ptid = msg.arg.pagefault.feat.ptid;
            Core::Memory::Instance()->BeforeGuestWrite(PageManager::GetPageAddr(addr),
                                                       PageManager::PM_PAGE_SIZE);
            rasterizer->InvalidateMemory(addr, 1,
                                         ptid == rasterizer->GetGpuCommandProcessorThreadId());

            // Some calls to InvalidateMemory never reach the UFFDIO_WRITEPROTECT ioctl in
            // ::Protect, therefore we use MODE_DONTWAKE and wake the thread with UFFDIO_WAKE here
            uffdio_range wake;
            wake.start = msg.arg.pagefault.address;
            wake.len = PageManager::PM_PAGE_SIZE;
            const int ret = ioctl(uffd, UFFDIO_WAKE, &wake);
            ASSERT_MSG(ret != -1, "Waking thread {} failed with: {}", ptid,
                       Common::GetLastErrorMsg());
        }
    }
};
#endif // __linux__

struct SignalImpl : public PageManager::Impl {
    SignalImpl(Vulkan::Rasterizer* rasterizer_) : Impl() {
        rasterizer = rasterizer_;

        // Should be called first.
        constexpr auto priority = std::numeric_limits<u32>::min();
        Core::Signals::Instance()->RegisterAccessViolationHandler(GuestFaultSignalHandler,
                                                                  priority);
    }

    void Protect(VAddr address, size_t size, Core::MemoryPermission perms) override {
        RENDERER_TRACE;
        auto* memory = Core::Memory::Instance();
        auto& impl = memory->GetAddressSpace();
        ASSERT_MSG(perms != Core::MemoryPermission::Write,
                   "Attempted to protect region as write-only which is not a valid permission");
        impl.Protect(address, size, perms);
    }

    static bool GuestFaultSignalHandler(void* context, void* fault_address) {
        const auto addr = reinterpret_cast<VAddr>(fault_address);
        const auto size = std::min<u64>(8, PageManager::GetNextPageAddr(addr) - addr);
        const auto is_gpu_thread = rasterizer->ClaimFaultOwnership();
        const Diag::BindScope scope;
        if (Common::IsWriteError(context)) {
            Core::Memory::Instance()->BeforeGuestWrite(PageManager::GetPageAddr(addr),
                                                       PageManager::PM_PAGE_SIZE);
            const bool handled = rasterizer->InvalidateMemory(addr, size, is_gpu_thread);
#ifdef _WIN32
            if (handled) {
                Core::NativeRc2::ObserveSharedVectorWriteFault(
                    addr, reinterpret_cast<u64>(Common::GetRip(context)));
            }
#endif
            // A thread writing through consecutive pages faults on each one: after two in a row
            // its next pages are released from buffer tracking with this fault
            // (NHLPORT_FAULT_AHEAD pages, default 16, 0 off). Texture watchers and GPU-modified
            // ranges are left alone.
            static const u64 ahead_pages = [] {
                const char* v = std::getenv("NHLPORT_FAULT_AHEAD");
                return v && *v ? std::strtoull(v, nullptr, 10) : 16ull;
            }();
            thread_local VAddr last_fault_page = 0;
            const VAddr page = PageManager::GetPageAddr(addr);
            if (handled && ahead_pages != 0 && page == last_fault_page + PageManager::PM_PAGE_SIZE) {
                rasterizer->InvalidateBuffersAhead(page + PageManager::PM_PAGE_SIZE,
                                                   ahead_pages * PageManager::PM_PAGE_SIZE,
                                                   is_gpu_thread);
            }
            last_fault_page = page;
            return handled;
        } else {
#ifdef _WIN32
            Core::NativeRc2::ObserveSharedVectorReadFault(addr);
#endif
            return rasterizer->ReadMemory(addr, size, is_gpu_thread);
        }
        return false;
    }
};

PageManager::PageManager(Vulkan::Rasterizer* rasterizer_) {
    // nhlport (TR P1-C): opt-in protection statistics, off by default.
    if (const char* v = std::getenv("NHLPORT_OPT_PROTECT_STATS"); v && v[0] == '1') {
        Impl::protect_stats = true;
        LOG_INFO(Render, "Page protection statistics on (NHLPORT_OPT_PROTECT_STATS=1)");
    }
    // nhlport (NHLPORT_DEFER_PROTECT): set before any page is tracked; never changes after.
    switch (Diag::ReadSwitch("NHLPORT_DEFER_PROTECT", Diag::SwitchMode::On)) {
    case Diag::SwitchMode::On:
        defer_protect_mode = 1;
        LOG_INFO(Render, "Deferred page protection on (NHLPORT_DEFER_PROTECT=1)");
        break;
    case Diag::SwitchMode::Ab:
        defer_protect_mode = 2;
        LOG_INFO(Render, "Deferred page protection follows the A/B arm (NHLPORT_DEFER_PROTECT=ab)");
        break;
    default:
        break;
    }
    const auto gap_mode = Diag::ReadSwitch("NHLPORT_PROTECT_GAP_CAP", Diag::SwitchMode::Off);
    Impl::protect_gap_cap = gap_mode == Diag::SwitchMode::On;
    Impl::protect_gap_cap_ab = gap_mode == Diag::SwitchMode::Ab;
#ifdef __linux__
    if (EmulatorSettings.IsUserfaultfdTracking()) {
        try {
            impl = std::make_unique<UffdImpl>(rasterizer_);
            LOG_INFO(Config, "Memory tracking method: userfaultfd");
            return;
        } catch (const std::runtime_error& e) {
            // if uffd is unsupported, falls back to SignalImpl
        }
    }
    LOG_INFO(Config, "Memory tracking method: signals");
#endif
    impl = std::make_unique<SignalImpl>(rasterizer_);
}

PageManager::~PageManager() = default;

bool PageManager::DeferProtect() noexcept {
    return defer_protect_mode == 2 ? Diag::AbArmOn() : defer_protect_mode == 1;
}

void PageManager::OnGpuMap(VAddr address, size_t size) {
    impl->OnMap(address, size);
}

void PageManager::OnGpuUnmap(VAddr address, size_t size) {
    impl->OnUnmap(address, size);
}

void PageManager::UpdatePageWatchers(VAddr addr, u64 size, PageOp write_op) const {
    impl->UpdatePageWatchers(addr, size, write_op);
}

void PageManager::UpdatePageWatchersForRegion(VAddr base_addr, const Bounds& bounds,
                                              const RegionBits& write_mask,
                                              const RegionBits& read_mask, PageOp write_op,
                                              PageOp read_op) const {
    impl->UpdatePageWatchersForRegion(base_addr, bounds, write_mask, read_mask, write_op, read_op);
}

// nhlport (TR P1-C): call from an ordinary command-thread point, never from a fault handler.
void PageManager::LogProtectStatsIfDue() const {
    if (Impl::protect_stats) [[unlikely]] {
        LogProtectStats();
    }
}

} // namespace VideoCore

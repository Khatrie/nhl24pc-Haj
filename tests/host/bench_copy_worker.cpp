// Host test: see tests/host/README.md for the build command.
#include <chrono>
#include <cstdio>
#include <vector>
#include "video_core/buffer_cache/guest_copy_worker.h"
#include "core/memory.h"
using namespace VideoCore;
using Clock = std::chrono::steady_clock;
int main() {
    Core::MemoryManager mm;
    std::vector<u8> src(1 << 16, 3), dst(1 << 16);
    GuestCopyWorker w(&mm, false, true);
    const int draws = 200000;
    double publish_ns = 0, drain_ns = 0;
    for (int d = 0; d < draws; ++d) {
        w.BeginBatch();
        for (int i = 0; i < 4; ++i) {
            const u32 off = ((d * 4 + i) % 1024) * 64;
            w.Enqueue(reinterpret_cast<VAddr>(src.data() + off), dst.data() + off, 64);
        }
        const auto t0 = Clock::now();
        w.EndBatch();
        publish_ns += std::chrono::duration<double, std::nano>(Clock::now() - t0).count();
        // The rest of the draw: long enough for the idle worker to go to sleep.
        const auto until = Clock::now() + std::chrono::microseconds(20);
        while (Clock::now() < until) {}
        if (d % 100 == 99) { // a submit drains the worker
            const auto t1 = Clock::now();
            w.Drain();
            drain_ns += std::chrono::duration<double, std::nano>(Clock::now() - t1).count();
        }
    }
    w.Drain();
    std::printf("publish %.0f ns + drain %.0f ns = %.0f ns per draw", publish_ns / draws,
                drain_ns / draws, (publish_ns + drain_ns) / draws);
}

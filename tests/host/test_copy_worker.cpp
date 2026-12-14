// Stress test of GuestCopyWorker's signalling: every enqueued copy lands, Drain and
// BeforeGuestWrite never return early, and the destructor never hangs. Uses the real
// guest_copy_worker.cpp with stub core/common headers.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <random>
#include <thread>
#include <vector>
#include "video_core/buffer_cache/guest_copy_worker.h"
#include "core/memory.h"

using namespace VideoCore;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static void Run(bool batch, int rounds) {
    Core::MemoryManager mm;
    std::vector<u8> src(1 << 16), dst(1 << 16);
    std::mt19937 rng(batch ? 7 : 11);
    for (int r = 0; r < rounds; ++r) {
        GuestCopyWorker w(&mm, false, batch);
        for (int burst = 0; burst < 200; ++burst) {
            const int n = 1 + rng() % 40;
            if (batch) w.BeginBatch();
            for (int i = 0; i < n; ++i) {
                const u32 off = (rng() % 1024) * 64;
                const u32 size = 64;
                // The emulator calls this before every guest write (memory write hook).
                w.BeforeGuestWrite(reinterpret_cast<VAddr>(src.data() + off), size);
                for (u32 b = 0; b < size; ++b) src[off + b] = static_cast<u8>(rng());
                w.Enqueue(reinterpret_cast<VAddr>(src.data() + off), dst.data() + off, size);
                if (rng() % 7 == 0) {
                    // A guest write over a pending copy must wait for it.
                    w.BeforeGuestWrite(reinterpret_cast<VAddr>(src.data() + off), size);
                    CHECK(std::memcmp(src.data() + off, dst.data() + off, size) == 0);
                }
            }
            if (batch) w.EndBatch();
            if (rng() % 3 == 0) {
                // Let the worker fall asleep so the next publish has to wake it.
                std::this_thread::sleep_for(std::chrono::microseconds(rng() % 200));
            }
            w.Drain();
            CHECK(std::memcmp(src.data(), dst.data(), src.size()) == 0);
        }
    }
}

// Drain from a second thread while the command thread keeps publishing.
static void RunConcurrentDrain() {
    Core::MemoryManager mm;
    std::vector<u8> src(1 << 16, 1), dst(1 << 16);
    GuestCopyWorker w(&mm, false, false);
    std::atomic<bool> done{false};
    std::thread other([&] {
        while (!done.load()) {
            w.Drain();
        }
    });
    for (int i = 0; i < 200000; ++i) {
        const u32 off = (i % 1024) * 64;
        w.Enqueue(reinterpret_cast<VAddr>(src.data() + off), dst.data() + off, 64);
        if (i % 5000 == 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }
    w.Drain();
    done = true;
    other.join();
    CHECK(std::memcmp(src.data(), dst.data(), src.size()) == 0);
}

int main() {
    const auto start = std::chrono::steady_clock::now();
    Run(false, 30);
    Run(true, 30);
    RunConcurrentDrain();
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("copy worker: %s (%d failures) in %.2f s\n", failures ? "FAILED" : "all passed",
                failures, s);
    return failures != 0;
}

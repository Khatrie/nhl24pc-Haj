// SPDX-FileCopyrightText: Copyright 2026 nhlport
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// nhlport diagnostic log ("diag"): a second, structured log next to shad_log.txt that records as
// much as possible about one game session so that glitches, resolution problems and stutters can
// be correlated after the fact:
//
//   <user>/log/nhl24_diag.log     timestamped events + periodic summaries + final summary
//   <user>/log/nhl24_frames.csv   one row per presented frame (counters, resolution, CPU/GPU time)
//   <user>/log/nhl24_threads.csv  per-second CPU usage of every thread of the process
//
// Disabled by default; NHLPORT_DIAG=1 enables it, NHLPORT_DIAG_FRAMES=0 skips the
// per-frame CSV, NHLPORT_DIAG_INTERVAL=<seconds> changes the summary period (default 10).
// A user marker ("I saw a glitch now") comes from the hotkey (hotkey_diag_mark, F1 by default)
// or from writing a note into <user>/captures/diagmark.

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <source_location>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <fmt/format.h>
#include "common/types.h"

namespace Diag {

enum class DrawPhase : u32 {
    Filter,
    Pipeline,
    Targets,
    Resources,
    RenderState,
    VertexIndex,
    Barriers,
    Descriptors,
    DynamicState,
    Record,
    Reset,
    Dispatch,
    Count,
};

enum class BufferStep : u32 {
    Special,
    Sharp,
    ObtainStream,
    ObtainCached,
    GpuInvalidate,
    AccessCheck,
    Count,
};

enum class BindPhase : u32 {
    Buffers,
    TextureLookup,
    TextureViews,
    Samplers,
    Count,
};

/// Cheap global counters incremented by the emulator subsystems; the present thread turns them
/// into per-frame deltas. All are cumulative since process start.
namespace C {
inline std::atomic<bool> enabled{false};
inline std::atomic<u32> ab_arm{0}; ///< CP60-10 M1: in-run A/B arm, see NHLPORT_AB_PERIOD
inline std::atomic<u64> watch_addr{0}; ///< NHLPORT_DIAG_SETTINGS_WATCH: guest byte to trace
inline std::atomic<u64> packet_resolve_tsc{0}; ///< CP60-10 step 1: TSC ticks resolving draw packets
inline std::atomic<u64> packet_draw_tsc{0};    ///< CP60-10 step 1: TSC ticks in packet-mode draws
inline std::atomic<bool> bind_ops_check{false}; ///< CP60-10 step 3: NHLPORT_BIND_OPS=1
inline std::atomic<u64> bind_ops{0};         ///< owned-state operations outside draws/dispatches
inline std::atomic<u64> bind_drains{0};      ///< points where a bind thread would be drained
inline std::atomic<u64> bind_drains_blocked{0}; ///< of those, waits not already satisfied
inline std::atomic<u64> bind_outside{0};     ///< owned-state accesses outside any bind scope
inline std::atomic<u64> bind_guest_writes{0}; ///< guest memory writes by the command processor
inline std::atomic<u64> bt_items{0};    ///< CP60-10 step 4: items queued to the bind thread
inline std::atomic<u64> bt_busy_tsc{0}; ///< TSC ticks the bind thread spent executing items
inline std::atomic<u64> bt_drains{0};   ///< drains of a non-empty bind queue
inline std::atomic<u64> bt_drain_ns{0}; ///< command-thread time waiting in those drains
inline std::atomic<u64> bt_full_ns{0};  ///< command-thread time waiting for a free slot
inline std::atomic<u64> bt_hazards{0};  ///< verify: guest data read early that changed by bind
inline std::atomic<u64> bt_drain_wait{0};   ///< of bt_drains: wait points
inline std::atomic<u64> bt_drain_submit{0}; ///< of bt_drains: submits going idle, finish
inline std::atomic<u64> bt_drain_read{0};   ///< of bt_drains: prepare reads over pending writes
inline std::atomic<u64> bt_fwd{0};          ///< waits decided on P without a drain
inline std::atomic<u64> bt_fwd_pending{0};  ///< of those, decided by a forwarded pending value
inline std::atomic<u64> bt_fwd_bad{0};      ///< verify: forwarded wait the drained memory disagrees with
inline std::atomic<u64> bt_ib_bad{0};       ///< verify: IB changed between the P read and bind
inline std::atomic<u64> guest_gfx_submits{0};   ///< Liverpool::SubmitGfx (game command buffers)
inline std::atomic<u64> guest_asc_submits{0};   ///< Liverpool::SubmitAsc (compute queues)
inline std::atomic<u64> render_passes{0};       ///< Rasterizer::BeginRendering calls
inline std::atomic<u64> pipeline_compiles{0};   ///< graphics + compute pipelines created
inline std::atomic<u64> pipeline_compile_ns{0}; ///< time spent creating them (GPU thread)
inline std::atomic<u64> shader_compiles{0};     ///< shader modules translated (recompiler + SPIR-V)
inline std::atomic<u64> shader_compile_ns{0};
inline std::atomic<u64> readback_wait_ns{0};    ///< time the GPU thread waited for readback copies
inline std::atomic<u64> readback_cpu_write{0};  ///< readbacks caused by a CPU write fault
inline std::atomic<u64> readback_cpu_read{0};   ///< readbacks caused by a CPU read fault
inline std::atomic<u64> tc_cpu_inval{0};        ///< texture cache: images hit by CPU page faults
inline std::atomic<u64> tc_cp_inval{0};         ///< texture cache: images hit by inline PM4 writes
inline std::atomic<u64> tc_gpu_inval{0};        ///< texture cache: images marked GpuDirty
inline std::atomic<u64> tc_refresh{0};          ///< images (re)uploaded from guest memory
inline std::atomic<u64> tc_refresh_bytes{0};
inline std::atomic<u64> tc_expand_alloc_ns{0};
inline std::atomic<u64> tc_expand_buffer_ns{0};
inline std::atomic<u64> tc_expand_detile_ns{0};
inline std::atomic<u64> tc_expand_upload_ns{0};
inline std::atomic<u64> tc_expand_copy_ns{0};
inline std::atomic<u64> tc_image_alloc_ns{0};
inline std::atomic<u64> tc_image_construct_ns{0};
inline std::atomic<u64> tc_expand_construct_ns{0};
inline std::atomic<u64> vma_image_create_ns{0};
inline std::atomic<u64> staging_new_bytes{0};
inline std::atomic<u64> staging_reused_bytes{0};
inline std::atomic<u64> staging_retained_bytes{0};
inline std::atomic<u64> tc_refresh_buffer_ns{0};
inline std::atomic<u64> tc_refresh_detile_ns{0};
inline std::atomic<u64> tc_refresh_upload_ns{0};
inline std::atomic<u64> refresh_image_ns{0}; ///< time in TextureCache::RefreshImage
struct ImageBufferCounters {
    std::atomic<u64> staging_ns{0};
    std::atomic<u64> guest_copy_ns{0};
    std::atomic<u64> flush_ns{0};
    std::atomic<u64> sync_ns{0};
};
inline ImageBufferCounters tc_expand_source;
inline ImageBufferCounters tc_refresh_source;
inline std::atomic<u64> tc_snapshots{0};        ///< streamed-image snapshots taken
inline std::atomic<u64> file_opens{0};          ///< guest file opens
inline std::atomic<u64> file_reads{0};          ///< guest read calls (read/pread/readv/aio)
inline std::atomic<u64> file_read_bytes{0};
inline std::atomic<u64> audio_outputs{0};       ///< sceAudioOutOutput calls with data
inline std::atomic<u64> audio_samples{0};
inline std::atomic<u64> audio_wait_ns{0};       ///< time guest threads blocked waiting for the mixer
inline std::atomic<u64> guest_threads_created{0};
inline std::atomic<u64> guest_threads_live{0};
inline std::atomic<u64> dmem_allocated{0};      ///< direct memory allocated by the game (bytes)
inline std::atomic<u64> flip_queue_full{0};     ///< sceVideoOutSubmitFlip rejected (queue full)
inline std::atomic<u64> gpu_lat_ns{0};          ///< submit -> completion latency sum (draw queue)
inline std::atomic<u64> gpu_lat_count{0};
inline std::atomic<u64> gpu_lat_max_ns{0};      ///< max latency since the last frame (reset per frame)
inline std::atomic<u64> gpu_busy_ns{0};         ///< estimated GPU busy time (draw queue)
/// nhlport (TR P2-H): GPU execution time from timestamp queries (draw queue, union of submits,
/// NHLPORT_DIAG_GPU_TIMESTAMPS=1).
inline std::atomic<u64> gpu_exec_ns{0};
inline std::atomic<u64> gpu_exec_submits{0}; ///< submits measured
inline std::atomic<u64> gpu_exec_missed{0};  ///< submits whose timestamps could not be used
inline std::atomic<bool> gpu_exec_active{false};
inline std::atomic<u64> vk_submits{0};          ///< queue submits of the draw scheduler
inline std::atomic<u64> swapchain_recreates{0};
inline std::atomic<u64> cs_meta_clear{0};  ///< dispatches replaced by a metadata clear
inline std::atomic<u64> cs_image_copy{0};  ///< dispatches replaced by an image copy
inline std::atomic<u64> cs_image_clear{0}; ///< dispatches replaced by an image clear
inline std::atomic<u64> cs_hle{0};         ///< dispatches executed by a HLE shader implementation
inline std::atomic<u64> vk_rendering_begins{0}; ///< dynamic rendering scopes actually begun
/// Profiling counters of the GPU command thread (NHLPORT_DIAG_DRAW_PHASES=1). The block has
/// cache lines of its own and is only written while profiling, so a normal session never touches
/// it and the counters never share a line with ones other threads update.
struct alignas(64) DrawProfile {
    std::atomic<bool> enabled{false};
    alignas(64) std::array<std::atomic<u64>, static_cast<size_t>(DrawPhase::Count)> draw_phase_ns{};
    std::atomic<u64> draw_phase_total_ns{0};
    std::array<std::atomic<u64>, static_cast<size_t>(BindPhase::Count)> bind_phase_ns{};
    std::atomic<u64> bound_buffers{0};     ///< guest buffers bound to draws and dispatches
    std::atomic<u64> bound_textures{0};    ///< image descriptors bound to draws and dispatches
    std::atomic<u64> stream_copy_bytes{0}; ///< small read-only buffers copied per bind
    std::array<std::atomic<u64>, static_cast<size_t>(BufferStep::Count)> buffer_step_ns{};
    std::atomic<u64> stream_buffers{0}; ///< buffers served by a stream buffer copy
    std::atomic<u64> cached_buffers{0}; ///< buffers served from the buffer cache arenas
    std::atomic<u64> written_buffers{0}; ///< bound buffers the shader writes
};
inline DrawProfile draw_profile{};
} // namespace C

[[nodiscard]] inline bool DrawProfiling() {
    return C::draw_profile.enabled.load(std::memory_order_relaxed);
}

/// Adds to a profiling counter only while NHLPORT_DIAG_DRAW_PHASES=1.
inline void CountProfile(std::atomic<u64>& counter, u64 value) {
    if (DrawProfiling()) {
        counter.fetch_add(value, std::memory_order_relaxed);
    }
}

/// Sequential timer for the steps of binding one buffer; Lap() charges the time since the
/// previous lap to a step. Does nothing unless profiling.
class BufferStepTimer {
    using Clock = std::chrono::steady_clock;

public:
    BufferStepTimer() : enabled{DrawProfiling()} {
        if (enabled) {
            last = Clock::now();
        }
    }
    void Lap(BufferStep step) {
        if (!enabled) {
            return;
        }
        const auto now = Clock::now();
        C::draw_profile.buffer_step_ns[static_cast<size_t>(step)].fetch_add(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now - last).count(),
            std::memory_order_relaxed);
        last = now;
    }

private:
    bool enabled;
    Clock::time_point last{};
};

/// Charges the lifetime of the scope to one resource-binding sub-phase while draw phases are on.
class BindPhaseTimer {
    using Clock = std::chrono::steady_clock;

public:
    explicit BindPhaseTimer(BindPhase phase_) : phase{phase_}, enabled{DrawProfiling()} {
        if (enabled) {
            start = Clock::now();
        }
    }
    ~BindPhaseTimer() {
        if (enabled) {
            C::draw_profile.bind_phase_ns[static_cast<size_t>(phase)].fetch_add(
                std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count(),
                std::memory_order_relaxed);
        }
    }
    BindPhaseTimer(const BindPhaseTimer&) = delete;
    BindPhaseTimer& operator=(const BindPhaseTimer&) = delete;

private:
    BindPhase phase;
    bool enabled;
    Clock::time_point start{};
};

/// Sequential phase timer for one draw or dispatch: Mark() charges the time since the previous
/// mark to a phase; the destructor charges the whole call to the total.
class DrawPhaseTimer {
    using Clock = std::chrono::steady_clock;

public:
    DrawPhaseTimer() : enabled{DrawProfiling()} {
        if (enabled) {
            start = last = Clock::now();
        }
    }
    ~DrawPhaseTimer() {
        if (enabled) {
            C::draw_profile.draw_phase_total_ns.fetch_add(Nanoseconds(start, Clock::now()),
                                                          std::memory_order_relaxed);
        }
    }
    DrawPhaseTimer(const DrawPhaseTimer&) = delete;
    DrawPhaseTimer& operator=(const DrawPhaseTimer&) = delete;

    void Mark(DrawPhase phase) {
        if (!enabled) {
            return;
        }
        const auto now = Clock::now();
        C::draw_profile.draw_phase_ns[static_cast<size_t>(phase)].fetch_add(
            Nanoseconds(last, now), std::memory_order_relaxed);
        last = now;
    }

private:
    static u64 Nanoseconds(Clock::time_point from, Clock::time_point to) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count();
    }

    bool enabled;
    Clock::time_point start{};
    Clock::time_point last{};
};

/// Whether the diagnostic log is active (cheap check for callers that build strings).
inline bool Enabled() {
    return C::enabled.load(std::memory_order_relaxed);
}

/// nhlport (CP60-10 M1): with NHLPORT_AB_PERIOD=<frames> the present thread flips the A/B arm every
/// that many frames and the frames CSV records it. A switch set to "ab" follows the arm: off in
/// arm 0, on in arm 1. Each switch reads the arm at a point where flipping is safe.
enum class SwitchMode : u8 { Off, On, Ab };

inline SwitchMode ReadSwitch(const char* env, SwitchMode unset = SwitchMode::Off) {
    const char* v = std::getenv(env);
    if (!v || !*v) {
        return unset;
    }
    if ((v[0] == 'a' || v[0] == 'A') && (v[1] == 'b' || v[1] == 'B')) {
        return SwitchMode::Ab;
    }
    return v[0] == '1' ? SwitchMode::On : SwitchMode::Off;
}

inline bool AbArmOn() {
    return C::ab_arm.load(std::memory_order_relaxed) != 0;
}

/// CP60-10 step 3: code on the GPU command thread that touches
/// state a bind thread would own (caches, tracker, barriers, recording) runs inside a BindScope.
/// With NHLPORT_BIND_OPS=1, an owned access outside every scope is counted and its first
/// location per call site is logged.
inline thread_local u32 bind_scope_depth = 0;
inline thread_local bool bind_check_thread = false;
/// nhlport: set while the diag thread unwinds another thread's stack; a fault there is caught by
/// the unwinder, so the vectored exception handler passes it on.
inline thread_local bool stack_probe = false;

enum class BindKind : u8 { Bind, Op };

class BindScope {
public:
    explicit BindScope(BindKind kind = BindKind::Op) {
        if (bind_scope_depth++ == 0 && kind == BindKind::Op && bind_check_thread &&
            C::bind_ops_check.load(std::memory_order_relaxed)) [[unlikely]] {
            C::bind_ops.fetch_add(1, std::memory_order_relaxed);
        }
    }
    ~BindScope() {
        --bind_scope_depth;
    }
    BindScope(const BindScope&) = delete;
    BindScope& operator=(const BindScope&) = delete;
};

/// Marks work that a prepare thread would do: owned accesses inside it count as outside.
class PrepareScope {
public:
    PrepareScope() : saved{bind_scope_depth} {
        bind_scope_depth = 0;
    }
    ~PrepareScope() {
        bind_scope_depth = saved;
    }
    PrepareScope(const PrepareScope&) = delete;
    PrepareScope& operator=(const PrepareScope&) = delete;

private:
    u32 saved;
};

void RecordOwnedOutside(const std::source_location& loc);

inline void NoteOwnedAccess(
    const std::source_location& loc = std::source_location::current()) {
    if (bind_scope_depth == 0 && bind_check_thread &&
        C::bind_ops_check.load(std::memory_order_relaxed)) [[unlikely]] {
        RecordOwnedOutside(loc);
    }
}

template <typename Blocked>
inline void NoteBindDrain(Blocked&& blocked) {
    if (bind_check_thread && C::bind_ops_check.load(std::memory_order_relaxed)) [[unlikely]] {
        C::bind_drains.fetch_add(1, std::memory_order_relaxed);
        if (blocked()) {
            C::bind_drains_blocked.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

inline void NoteBindDrain() {
    NoteBindDrain([] { return false; });
}

inline void NoteGuestWrite() {
    if (bind_check_thread && C::bind_ops_check.load(std::memory_order_relaxed)) [[unlikely]] {
        C::bind_guest_writes.fetch_add(1, std::memory_order_relaxed);
    }
}

/// Opens the files and starts the sampler thread. Needs the user directory (log path).
void Init();

/// Called on the GPU command processor thread: the target of the sampling profiler
/// (NHLPORT_CP_SAMPLE=1, Windows).
void RegisterGpuCommandThread();
/// nhlport: with NHLPORT_CP_SAMPLE_THREAD=bind the sampler profiles the calling bind thread
/// (shadPS4:GpuBind) instead of the command thread.
void RegisterBindThread();
/// With NHLPORT_CP_SAMPLE_THREAD=rec the sampler follows the Vulkan recorder thread instead.
void RegisterRecorderThread();

/// Writes the final summary and closes the files. Safe to call several times / from any thread.
void Shutdown(const char* reason);

/// Flushes the files (crash paths).
void Flush();

/// Records a key/value line in the session header (GPU model, config, ...). Can be called
/// before Init (buffered) or after (written as an "info" event).
void SetSessionInfo(std::string key, std::string value);

/// Timestamped free-form event, e.g. Event("videoout", "flip rate 1").
void Event(const char* category, std::string message);

template <typename... Args>
void Eventf(const char* category, fmt::format_string<Args...> format, Args&&... args) {
    if (Enabled()) {
        Event(category, fmt::format(format, std::forward<Args>(args)...));
    }
}

/// User marker: the user saw something (glitch, flicker, stutter). The next frame row is flagged.
void Marker(std::string note);

/// The working-set watch (NHLPORT_WS_WATCH) also counts the faults this returns true for.
void SetFaultClassifier(const char* name, bool (*classify)(u64 va));
/// Marker + screenshot + draw log of the next 3 frames + raw dump of the images bound to the UI
/// composite dispatch (NHLPORT_DIAG_F1_CS = hex shader hash, default 0x2c569595, 0 = no dump).
/// Raised by the F1 hotkey and by the file <user>/captures/capture (content = note).
void ArmCapture(std::string note);
/// True while a capture is pending and the compute shader is one of the composite shaders whose
/// bound images the capture dumps (NHLPORT_DIAG_F1_CS = comma separated hex hashes; default: the
/// NHL 24 UI composites 2c569595 and 5bb1bf02).
bool CaptureMatchesDispatch(u64 pgm_hash);

/// True once per marker: the present thread then requests a game screenshot for correlation.
bool ConsumeMarkerScreenshot();

/// Present thread, diagnostics off: applies NHLPORT_GRAPHICS_HIGH and NHLPORT_GAME_SETTINGS_FIXED.
void ApplyGameSettingsOverrides();

/// Present thread: one presented frame. dt_ms < 0 for the first frame.
void OnFramePresented(double dt_ms, u32 vo_width, u32 vo_height, u32 flip_pending,
                      u64 flip_count);

/// GPU thread: a flip packet was processed = the game finished one GPU frame.
void OnGpuFrameBoundary();

/// GPU thread: a render pass begins with this framebuffer size (depth target bound or not).
void NoteRenderPass(u32 width, u32 height, bool has_depth);

/// GPU thread: a compute dispatch was replaced by an emulator fast path (kind = "meta-clear",
/// "image-copy", "image-clear"); logged once per (shader, target address), counted for the
/// final summary.
void NoteComputeShortcut(const char* kind, u64 shader_hash, u64 target, std::string details);

/// GPU thread: a pipeline / shader module was compiled.
void NotePipelineCompile(bool compute, u64 hash, double ms);
void NoteShaderCompile(std::string_view stage, u64 hash, double ms, bool permutation);

/// Logging backend: every log message above Debug passes through here (counted per call site).
void NoteLog(std::string_view log_class, int level, const char* file, int line, const char* func,
             std::string_view message);

/// Submit -> completion timeline of the draw scheduler (GPU latency / busy estimate).
void OnGpuSubmit(u64 tick);
void OnGpuComplete(u64 from_tick, u64 to_tick);

/// nhlport (TR P2-H): called from OnGpuComplete with the highest completed draw-queue tick, one
/// call at a time. nullptr unregisters and waits for a call in progress. Kept in constant-initialised,
/// trivially destructible storage, so unregistering is safe after Shutdown and during static
/// destruction. Returns false (not registered) once Shutdown has run.
using GpuTimestampReader = void (*)(void* ctx, u64 completed_tick);
bool SetGpuTimestampReader(GpuTimestampReader reader, void* ctx);

/// Probes polled by the sampler thread / the present thread.
/// nhlport (stall watchdog, NHLPORT_STALL_WATCHDOG, on with diagnostics; =0 disables): when
/// no frame is presented for 1.5 s (and again at 8 s), the diag thread writes the call stack of
/// every named thread and the lines of every reporter to log/nhl24_stall-<session>.txt.
/// Reporters run on the diag thread and must not block.
u32 AddStallReporter(std::function<std::string()> reporter);
void RemoveStallReporter(u32 id);

using VramProbe = std::function<std::pair<u64, u64>()>; ///< (used bytes, budget bytes)
using GuestMemProbe = std::function<std::tuple<u64, u64, u64>()>; ///< (direct total, flexible total, flexible free)
using WindowProbe = std::function<std::pair<u32, u32>()>;         ///< window size in pixels
using HostCacheProbe = std::function<std::pair<u64, u64>()>;      ///< (texture cache bytes, live images)
using GpuRefreshProbe = std::function<void()>; ///< refreshes the draw queue's timeline semaphore
void SetVramProbe(VramProbe probe);
void SetGuestMemProbe(GuestMemProbe probe);
void SetWindowProbe(WindowProbe probe);
void SetHostCacheProbe(HostCacheProbe probe);
/// Polled every 2 ms by a diag thread so GPU completions are observed promptly (busy estimate).
void SetGpuRefreshProbe(GpuRefreshProbe probe);

} // namespace Diag

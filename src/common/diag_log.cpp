// SPDX-FileCopyrightText: Copyright 2026 nhlport
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef _WIN32
#define PSAPI_VERSION 2
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/diag_log.h"
#include "common/logging/log.h"
#include "common/memory_patcher.h"
#include "common/path_util.h"
#include "common/thread.h"
#include "video_core/perf_counters.h"

namespace Diag {

namespace {

using Clock = std::chrono::steady_clock;

constexpr u32 TimelineRing = 4096;
constexpr u32 RecentFrames = 120;
constexpr size_t WorstFrames = 24;

/// One logging call site (file:line) with its message count.
struct LogSite {
    std::string cls;
    int level;
    std::string file;
    int line;
    std::string func;
    u64 count = 0;
    u64 reported = 0; ///< count at the last summary (to list "new" messages)
    std::string first;
    std::string last;
};

/// Compact per-frame record kept for the "worst frames" list of the final summary.
struct FrameRec {
    u64 frame = 0;
    double t_s = 0;
    double dt_ms = 0;
    double pipe_ms = 0;
    double stall_ms = 0;
    double rb_wait_ms = 0;
    double gpu_busy_ms = 0;
    double gpu_thr_ms = 0;
    double jobs_ms = 0;
    u32 pipes = 0;
    u32 readbacks = 0;
    u32 img_new = 0;
    u32 inval = 0;
    u32 file_kb = 0;
    u32 scene_w = 0;
    u32 scene_h = 0;
    char flags[16]{};
};

struct MarkerRec {
    double t_s;
    u64 frame;
    u64 gpu_frame;
    std::string note;
};

/// A thread of the process as seen by the sampler.
struct ThreadSample {
    u32 tid = 0;
    std::string name;
    void* handle = nullptr;
    u64 cpu_100ns = 0; ///< cumulative kernel+user time at the last sample
    double pct = 0;    ///< CPU use over the last sampling interval (100 = one core)
    bool alive = true;
    bool generic_name = true;
};

/// Threads whose CPU time is tracked per frame (present thread), by role.
enum KeySlot : u8 {
    SlotGpu,
    SlotPresent,
    SlotSim,
    SlotRender,
    SlotJobs,
    SlotRecorder,
    SlotCopy,
    SlotBind,
    SlotCount
};

/// nhlport (CP60-10 M2/M3): key threads with a cycle column and an optional fixed CPU.
constexpr std::array<KeySlot, 4> CycleSlots{SlotGpu, SlotRecorder, SlotCopy, SlotBind};

struct KeyThread {
    void* handle = nullptr;
    u32 tid = 0;
    u8 slot = 0;
    u64 last_100ns = 0;
    u64 last_cycles = 0;
};

struct ImageBufferSample {
    u64 staging_ns, guest_copy_ns, flush_ns, sync_ns;
};

/// Snapshot of every counter the per-frame row and the summaries are derived from.
struct Counters {
    u64 gpu_frame, gfx_submits, asc_submits, draws, dispatches, skip_nopipe, skip_bind, pipes,
        pipe_ns, shaders, shader_ns, gpu_waits, stall_ns, readbacks, rb_bytes, rb_wait_ns, rb_cpu_w,
        rb_cpu_r, vk_submits, lat_ns, lat_count, busy_ns, img_new, img_freed, tc_expand, tc_depth,
        tc_overlap, tc_incompat, cpu_inval, cp_inval, gpu_inval, refresh, refresh_bytes, streamed,
        snapshots, render_passes, file_opens, file_reads, file_bytes, audio_out, audio_wait_ns,
        threads_created, flip_full, swap_recreates, cs_meta_clear, cs_image_copy, cs_image_clear,
        cs_hle, expand_alloc_ns, expand_buffer_ns, expand_detile_ns, expand_upload_ns, expand_copy_ns;
    u64 image_alloc_ns, refresh_buffer_ns, refresh_detile_ns, refresh_upload_ns;
    ImageBufferSample expand_source, refresh_source;
    u64 image_construct_ns, expand_construct_ns;
    u64 vma_image_create_ns, staging_new_bytes, staging_reused_bytes;
    u64 vk_rendering_begins, draw_phase_total_ns;
    std::array<u64, static_cast<size_t>(DrawPhase::Count)> draw_phase_ns;
    std::array<u64, static_cast<size_t>(BindPhase::Count)> bind_phase_ns;
    u64 bound_buffers, bound_textures, stream_copy_bytes;
    std::array<u64, static_cast<size_t>(BufferStep::Count)> buffer_step_ns;
    u64 stream_buffers, cached_buffers, written_buffers;
    u64 gpu_exec_ns, gpu_exec_submits, gpu_exec_missed;
};

/// A compute dispatch kind replaced by an emulator fast path (one entry per kind + shader).
struct ShortcutRec {
    std::string kind;
    u64 hash = 0;
    u64 count = 0;
    std::string details; ///< of the first occurrence
};

Counters Snapshot() {
    namespace P = VideoCore::Perf;
    const auto ld = [](const std::atomic<u64>& a) { return a.load(std::memory_order_relaxed); };
    const auto load_source = [&](const C::ImageBufferCounters& source) {
        return ImageBufferSample{ld(source.staging_ns), ld(source.guest_copy_ns),
                                 ld(source.flush_ns), ld(source.sync_ns)};
    };
    u64 freed = 0;
    for (const auto& f : P::tc_free) {
        freed += ld(f);
    }
    std::array<u64, static_cast<size_t>(DrawPhase::Count)> draw_phase_ns{};
    for (size_t i = 0; i < draw_phase_ns.size(); ++i) {
        draw_phase_ns[i] = ld(C::draw_profile.draw_phase_ns[i]);
    }
    std::array<u64, static_cast<size_t>(BufferStep::Count)> buffer_step_ns{};
    for (size_t i = 0; i < buffer_step_ns.size(); ++i) {
        buffer_step_ns[i] = ld(C::draw_profile.buffer_step_ns[i]);
    }
    std::array<u64, static_cast<size_t>(BindPhase::Count)> bind_phase_ns{};
    for (size_t i = 0; i < bind_phase_ns.size(); ++i) {
        bind_phase_ns[i] = ld(C::draw_profile.bind_phase_ns[i]);
    }
    return Counters{
        .gpu_frame = ld(P::gpu_frame),
        .gfx_submits = ld(C::guest_gfx_submits),
        .asc_submits = ld(C::guest_asc_submits),
        .draws = ld(P::draws),
        .dispatches = ld(P::dispatches),
        .skip_nopipe = ld(P::draw_skip_pipeline),
        .skip_bind = ld(P::draw_skip_bind),
        .pipes = ld(C::pipeline_compiles),
        .pipe_ns = ld(C::pipeline_compile_ns),
        .shaders = ld(C::shader_compiles),
        .shader_ns = ld(C::shader_compile_ns),
        .gpu_waits = ld(P::gpu_waits),
        .stall_ns = ld(P::gpu_stall_ns),
        .readbacks = ld(P::readback_calls),
        .rb_bytes = ld(P::readback_bytes),
        .rb_wait_ns = ld(C::readback_wait_ns),
        .rb_cpu_w = ld(C::readback_cpu_write),
        .rb_cpu_r = ld(C::readback_cpu_read),
        .vk_submits = ld(C::vk_submits),
        .lat_ns = ld(C::gpu_lat_ns),
        .lat_count = ld(C::gpu_lat_count),
        .busy_ns = ld(C::gpu_busy_ns),
        .img_new = ld(P::tc_created),
        .img_freed = freed,
        .tc_expand = ld(P::tc_expand),
        .tc_depth = ld(P::tc_depth_recreate),
        .tc_overlap = ld(P::tc_overlap),
        .tc_incompat = ld(P::tc_incompatible),
        .cpu_inval = ld(C::tc_cpu_inval),
        .cp_inval = ld(C::tc_cp_inval),
        .gpu_inval = ld(C::tc_gpu_inval),
        .refresh = ld(C::tc_refresh),
        .refresh_bytes = ld(C::tc_refresh_bytes),
        .streamed = ld(P::streamed_images),
        .snapshots = ld(C::tc_snapshots),
        .render_passes = ld(C::render_passes),
        .file_opens = ld(C::file_opens),
        .file_reads = ld(C::file_reads),
        .file_bytes = ld(C::file_read_bytes),
        .audio_out = ld(C::audio_outputs),
        .audio_wait_ns = ld(C::audio_wait_ns),
        .threads_created = ld(C::guest_threads_created),
        .flip_full = ld(C::flip_queue_full),
        .swap_recreates = ld(C::swapchain_recreates),
        .cs_meta_clear = ld(C::cs_meta_clear),
        .cs_image_copy = ld(C::cs_image_copy),
        .cs_image_clear = ld(C::cs_image_clear),
        .cs_hle = ld(C::cs_hle),
        .expand_alloc_ns = ld(C::tc_expand_alloc_ns),
        .expand_buffer_ns = ld(C::tc_expand_buffer_ns),
        .expand_detile_ns = ld(C::tc_expand_detile_ns),
        .expand_upload_ns = ld(C::tc_expand_upload_ns),
        .expand_copy_ns = ld(C::tc_expand_copy_ns),
        .image_alloc_ns = ld(C::tc_image_alloc_ns),
        .refresh_buffer_ns = ld(C::tc_refresh_buffer_ns),
        .refresh_detile_ns = ld(C::tc_refresh_detile_ns),
        .refresh_upload_ns = ld(C::tc_refresh_upload_ns),
        .expand_source = load_source(C::tc_expand_source),
        .refresh_source = load_source(C::tc_refresh_source),
        .image_construct_ns = ld(C::tc_image_construct_ns),
        .expand_construct_ns = ld(C::tc_expand_construct_ns),
        .vma_image_create_ns = ld(C::vma_image_create_ns),
        .staging_new_bytes = ld(C::staging_new_bytes),
        .staging_reused_bytes = ld(C::staging_reused_bytes),
        .vk_rendering_begins = ld(C::vk_rendering_begins),
        .draw_phase_total_ns = ld(C::draw_profile.draw_phase_total_ns),
        .draw_phase_ns = draw_phase_ns,
        .bind_phase_ns = bind_phase_ns,
        .bound_buffers = ld(C::draw_profile.bound_buffers),
        .bound_textures = ld(C::draw_profile.bound_textures),
        .stream_copy_bytes = ld(C::draw_profile.stream_copy_bytes),
        .buffer_step_ns = buffer_step_ns,
        .stream_buffers = ld(C::draw_profile.stream_buffers),
        .cached_buffers = ld(C::draw_profile.cached_buffers),
        .written_buffers = ld(C::draw_profile.written_buffers),
        .gpu_exec_ns = ld(C::gpu_exec_ns),
        .gpu_exec_submits = ld(C::gpu_exec_submits),
        .gpu_exec_missed = ld(C::gpu_exec_missed),
    };
}

struct State {
    std::atomic<bool> initialized{false};
    std::atomic<bool> shutdown_done{false};
    bool frames_csv = true;
    u32 ab_period = 0;              ///< CP60-10 M1: frames per A/B arm, 0 = off
    double cycles_per_ms = 0;       ///< CP60-10 M2: QueryThreadCycleTime units per ms
    std::array<s32, SlotCount> pin_cpu{}; ///< CP60-10 M3: logical CPU per key slot, -1 = none
    std::string session_id; ///< first column of every CSV row; separates stacked runs
    double interval_s = 10.0;
    Clock::time_point t0{};

    std::FILE* log = nullptr;
    std::FILE* frames = nullptr;
    std::FILE* threads = nullptr;
    std::timed_mutex log_mutex;

    std::mutex info_mutex;
    std::vector<std::pair<std::string, std::string>> pending_info;

    std::mutex sites_mutex;
    std::unordered_map<u64, LogSite> sites;

    // Frame statistics (present thread writes, sampler reads under frame_mutex).
    std::mutex frame_mutex;
    std::string frames_buf;
    std::vector<float> dts;
    u64 frame_no = 0;
    size_t window_begin = 0; ///< index into dts where the current summary window starts
    std::array<float, RecentFrames> recent{};
    u32 recent_pos = 0;
    float median_ms = 16.7f;
    std::vector<FrameRec> worst;
    std::vector<MarkerRec> markers;
    u32 stutters_in_window = 0;
    u32 stutter_events_in_window = 0;
    Clock::time_point last_drop_event{};
    Counters prev_frame{};
    Counters prev_summary{};
    bool have_prev_frame = false;
    u64 last_scene = 0;
    u64 last_window = 0;
    u64 prev_proc_100ns = 0;
    u64 prev_page_faults = 0;

    // GPU-thread render pass tracking of the current GPU frame.
    std::array<u64, 32> rp_sizes{};
    u32 rp_count = 0;
    u32 rp_in_frame = 0;
    u64 largest_depth = 0;
    u64 largest_any = 0;
    std::atomic<u64> scene_packed{0};
    std::atomic<u32> rt_sizes{0};
    std::atomic<u32> rp_last_frame{0};
    std::mutex res_mutex;
    std::map<u64, u64> res_hist; ///< packed size -> GPU frames
    std::map<u64, u64> res_hist_reported;

    // Compute dispatches replaced by fast paths.
    std::mutex shortcut_mutex;
    std::map<std::string, ShortcutRec> shortcuts;

    // Markers.
    std::atomic<u32> marker_flag{0};
    std::atomic<u32> marker_shots{0};
    u32 marker_count = 0;

    // Probes.
    std::mutex probe_mutex;
    VramProbe vram_probe;
    GuestMemProbe guest_probe;
    WindowProbe window_probe;
    HostCacheProbe host_cache_probe;
    GpuRefreshProbe gpu_refresh_probe;
    std::thread gpu_poll;
    std::atomic<bool> gpu_poll_stop{false};
    bool gpu_exec_column = false;

    // Audio starvation detection (present thread only).
    double last_audio_t = -1.0;
    bool audio_started = false;

    // Threads.
    std::mutex kt_mutex;
    std::vector<KeyThread> key_threads;
    std::vector<ThreadSample> thread_samples; ///< sampler-owned
    Clock::time_point last_thread_sample{};

    // GPU timeline.
    std::array<std::atomic<s64>, TimelineRing> submit_ns{};
    std::mutex tl_mutex;
    s64 last_complete_ns = 0;

    // Stall watchdog (sampler thread).
    bool stall_watchdog = false;
    std::atomic<s64> last_present_ns{0};
    s64 stall_seen_present_ns = 0;
    u32 stall_stage = 0;
    u32 stall_dumps = 0;
    std::mutex stall_mutex;
    std::vector<std::pair<u32, std::function<std::string()>>> stall_reporters;
    u32 next_stall_reporter = 0;

    // Sampler thread.
    std::thread sampler;
    std::mutex sampler_mutex;
    std::condition_variable sampler_cv;
    bool sampler_stop = false;
    bool sampler_exited = false;
};

State& S() {
    static State state;
    return state;
}

s64 NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
        .count();
}

double Seconds(const State& s) {
    return std::chrono::duration<double>(Clock::now() - s.t0).count();
}

std::FILE* OpenFile(const std::filesystem::path& path) {
#ifdef _WIN32
    return _wfopen(path.c_str(), L"wb");
#else
    return std::fopen(path.c_str(), "wb");
#endif
}

std::FILE* OpenAppend(const std::filesystem::path& path) {
#ifdef _WIN32
    return _wfopen(path.c_str(), L"ab");
#else
    return std::fopen(path.c_str(), "ab");
#endif
}

/// Local start time of this run, e.g. 20261127-153100. Sorts in run order.
std::string SessionId() {
    const std::time_t t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm);
    return buf;
}

/// nhlport: path an old stacked log is moved to (nhl24_frames.csv ->
/// nhl24_frames.until-<session>.csv). Nothing is ever deleted.
std::filesystem::path AsidePath(const std::filesystem::path& path, const std::string& session_id) {
    std::error_code ec;
    for (int i = 0; i < 1000; ++i) {
        std::string name = path.stem().string() + ".until-" + session_id;
        if (i) {
            name += fmt::format("-{}", i);
        }
        auto target = path.parent_path() / (name + path.extension().string());
        if (!std::filesystem::exists(target, ec)) {
            return target;
        }
    }
    return {};
}

/// nhlport: opens a log that accumulates across runs so gameplay can be tracked over many
/// sessions. An existing file is appended to when it starts with the same header (CSV) and is
/// below the size cap; otherwise it is moved aside and a new file is started. A changed header
/// (a build that adds columns) therefore never mixes two layouts in one file.
std::FILE* OpenStacked(std::filesystem::path path, std::string_view header, bool append,
                       u64 max_bytes, const std::string& session_id,
                       std::string_view first_line_prefix = {}) {
    std::error_code ec;
    if (append && std::filesystem::exists(path, ec)) {
        const u64 size = std::filesystem::file_size(path, ec);
        bool compatible = !ec && size > 0 && size < max_bytes;
        char last = '\n';
        if (compatible) {
            std::ifstream in{path, std::ios::binary};
            if (!header.empty() || !first_line_prefix.empty()) {
                std::string first;
                std::getline(in, first);
                if (!first.empty() && first.back() == '\r') {
                    first.pop_back();
                }
                compatible = header.empty() ? first.starts_with(first_line_prefix) : first == header;
            }
            in.clear();
            in.seekg(-1, std::ios::end);
            in.get(last);
        }
        if (compatible) {
            if (auto* f = OpenAppend(path)) {
                // A run that crashed mid-row leaves no newline; keep the next row on its own line.
                if (last != '\n') {
                    std::fputc('\n', f);
                }
                return f;
            }
        } else if (!ec && size > 0) {
            const auto aside = AsidePath(path, session_id);
            if (aside.empty()) {
                path = path.parent_path() /
                       (path.stem().string() + "." + session_id + path.extension().string());
            } else {
                std::filesystem::rename(path, aside, ec);
                if (ec) {
                    // Could not move it (open elsewhere?): leave it and write beside it.
                    path = aside;
                }
            }
        }
    }
    auto* f = OpenFile(path);
    if (f && !header.empty()) {
        std::fwrite(header.data(), 1, header.size(), f);
        std::fputc('\n', f);
    }
    return f;
}

/// Writes a line to the diag log (already formatted, without the timestamp).
void WriteLine(State& s, std::string_view line) {
    if (!s.log) {
        return;
    }
    std::unique_lock lk{s.log_mutex, std::defer_lock};
    if (!lk.try_lock_for(std::chrono::seconds(2))) {
        return;
    }
    std::fwrite(line.data(), 1, line.size(), s.log);
    std::fputc('\n', s.log);
}

void WriteStamped(State& s, const char* category, std::string_view message) {
    WriteLine(s, fmt::format("[{:9.3f}] {}: {}", Seconds(s), category, message));
}

std::string TimeString() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[64];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}

constexpr const char* FramesHeader =
    "frame,t_s,dt_ms,gpu_frame,gfx_submits,asc_submits,draws,dispatches,skip_nopipe,skip_bind,"
    "pipes,pipe_ms,shaders,shader_ms,gpu_waits,stall_ms,readbacks,rb_kb,rb_wait_ms,rb_cpu_w,"
    "rb_cpu_r,vk_submits,gpu_lat_ms,gpu_lat_max_ms,gpu_busy_ms,img_new,img_freed,img_live,"
    "tc_expand,tc_depth_rec,tc_overlap,tc_incompat,cpu_inval,cp_inval,gpu_inval,refresh,"
    "refresh_kb,streamed,snapshots,scene_w,scene_h,rt_sizes,render_passes,vo_w,vo_h,win_w,win_h,"
    "flip_pending,file_reads,file_kb,audio_out,audio_wait_ms,cpu_ms,gpu_thr_ms,present_ms,sim_ms,"
    "render_ms,jobs_ms,page_faults,cs_meta_clear,cs_image_copy,cs_image_clear,cs_hle,flags,"
    "expand_alloc_cpu_ms,expand_buffer_cpu_ms,expand_detile_cpu_ms,expand_upload_cpu_ms,"
    "expand_copy_cpu_ms,image_alloc_cpu_ms,refresh_buffer_cpu_ms,refresh_detile_cpu_ms,"
    "refresh_upload_cpu_ms,expand_staging_cpu_ms,expand_guest_copy_cpu_ms,expand_flush_cpu_ms,"
    "expand_sync_cpu_ms,refresh_staging_cpu_ms,refresh_guest_copy_cpu_ms,refresh_flush_cpu_ms,"
    "refresh_sync_cpu_ms,image_construct_cpu_ms,expand_construct_cpu_ms,"
    "vma_image_create_cpu_ms,upload_staging_new_bytes,upload_staging_reused_bytes,"
    "upload_staging_retained_bytes,vk_rendering_begins,draw_total_cpu_ms,draw_filter_cpu_ms,"
    "draw_pipeline_cpu_ms,draw_targets_cpu_ms,draw_resources_cpu_ms,draw_render_state_cpu_ms,"
    "draw_vertex_index_cpu_ms,draw_barriers_cpu_ms,draw_descriptors_cpu_ms,"
    "draw_dynamic_state_cpu_ms,draw_record_cpu_ms,draw_reset_cpu_ms,dispatch_cpu_ms,"
    "bind_buffers_cpu_ms,bind_texture_lookup_cpu_ms,bind_texture_views_cpu_ms,"
    "bind_samplers_cpu_ms,bound_buffers,bound_textures,stream_copy_kb,buf_special_cpu_ms,"
    "buf_sharp_cpu_ms,buf_obtain_stream_cpu_ms,buf_obtain_cached_cpu_ms,buf_gpu_inval_cpu_ms,"
    "buf_access_check_cpu_ms,buf_stream_count,buf_cached_count,buf_written_count,arm,cp_cyc_ms,rec_"
    "cyc_ms,"
    "copy_cyc_ms,bind_cyc_ms,pkt_resolve_ms,pkt_draw_ms,bind_ops,bind_drains,bind_drains_blocked,"
    "bind_outside,bind_guest_writes,bt_items,bt_busy_ms,bt_drains,bt_drain_ms,bt_full_ms,"
    "bt_hazards,bt_drain_wait,bt_drain_submit,bt_drain_read,bt_fwd,bt_fwd_pending,bt_fwd_bad,"
    "bt_ib_bad,refresh_image_ms";

#ifdef _WIN32
u64 FileTimeTo100ns(const FILETIME& ft) {
    return (u64(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

u64 ThreadCpu100ns(HANDLE h) {
    FILETIME c, e, k, u;
    if (!GetThreadTimes(h, &c, &e, &k, &u)) {
        return 0;
    }
    return FileTimeTo100ns(k) + FileTimeTo100ns(u);
}

u64 ThreadCycles(HANDLE h) {
    ULONG64 cycles = 0;
    return QueryThreadCycleTime(h, &cycles) ? cycles : 0;
}

u64 ProcessCpu100ns() {
    FILETIME c, e, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) {
        return 0;
    }
    return FileTimeTo100ns(k) + FileTimeTo100ns(u);
}

std::string ThreadDescription(HANDLE h) {
    PWSTR desc = nullptr;
    std::string name;
    if (SUCCEEDED(GetThreadDescription(h, &desc)) && desc) {
        const int len = WideCharToMultiByte(CP_UTF8, 0, desc, -1, nullptr, 0, nullptr, nullptr);
        if (len > 1) {
            name.resize(size_t(len) - 1);
            WideCharToMultiByte(CP_UTF8, 0, desc, -1, name.data(), len, nullptr, nullptr);
        }
        LocalFree(desc);
    }
    return name;
}

u8 SlotFor(std::string_view name, bool& is_key) {
    is_key = true;
    if (name == "shadPS4:GpuCommandProcessor") {
        return SlotGpu;
    }
    if (name == "shadPS4:PresentThread") {
        return SlotPresent;
    }
    if (name == "GameSimulationLoop") {
        return SlotSim;
    }
    if (name == "RenderLoop") {
        return SlotRender;
    }
    if (name.starts_with("Job") && name.size() <= 5) {
        return SlotJobs;
    }
    if (name == "shadPS4:GpuRecorder") {
        return SlotRecorder;
    }
    if (name == "shadPS4:GpuCopy") {
        return SlotCopy;
    }
    if (name == "shadPS4:GpuBind") {
        return SlotBind;
    }
    is_key = false;
    return 0;
}

/// nhlport (CP60-10 M3): fixes a key thread to its logical CPU (NHLPORT_PIN_THREADS).
void PinKeyThread(State& s, u32 tid, const std::string& name) {
    bool is_key = false;
    const u8 slot = SlotFor(name, is_key);
    if (!is_key || s.pin_cpu[slot] < 0) {
        return;
    }
    const HANDLE h = OpenThread(THREAD_SET_LIMITED_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION,
                                FALSE, tid);
    if (!h) {
        return;
    }
    const DWORD_PTR mask = DWORD_PTR{1} << s.pin_cpu[slot];
    const bool ok = SetThreadAffinityMask(h, mask) != 0;
    CloseHandle(h);
    WriteStamped(s, "pin", fmt::format("{} (tid {}) -> cpu {}{}", name, tid, s.pin_cpu[slot],
                                       ok ? "" : " failed"));
}

/// Refreshes the thread list and the per-thread CPU percentages (sampler thread).
void SampleThreads(State& s) {
    const auto now = Clock::now();
    const double interval =
        s.last_thread_sample == Clock::time_point{}
            ? 0.0
            : std::chrono::duration<double>(now - s.last_thread_sample).count();
    s.last_thread_sample = now;

    // A system-wide thread snapshot costs ~7k page faults in this process (1.7M of 4.1M in a
    // match, ws-watch2), so new threads are looked for every second only while the game boots.
    static u32 calls = 0;
    const bool scan = calls < 30 || calls % 10 == 0;
    ++calls;
    const DWORD pid = GetCurrentProcessId();
    const HANDLE snap =
        scan ? CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0) : INVALID_HANDLE_VALUE;
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        if (Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID != pid) {
                    continue;
                }
                const auto it = std::find_if(s.thread_samples.begin(), s.thread_samples.end(),
                                             [&](const ThreadSample& t) {
                                                 return t.tid == te.th32ThreadID;
                                             });
                if (it != s.thread_samples.end()) {
                    continue;
                }
                const HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
                if (!h) {
                    continue;
                }
                ThreadSample ts{};
                ts.tid = te.th32ThreadID;
                ts.handle = h;
                ts.name = ThreadDescription(h);
                ts.generic_name = ts.name.empty();
                if (ts.generic_name) {
                    ts.name = fmt::format("tid {}", ts.tid);
                }
                ts.cpu_100ns = ThreadCpu100ns(h);
                if (!ts.generic_name) {
                    PinKeyThread(s, ts.tid, ts.name);
                }
                s.thread_samples.push_back(std::move(ts));
            } while (Thread32Next(snap, &te));
        }
        CloseHandle(snap);
    }

    for (auto& t : s.thread_samples) {
        if (!t.alive) {
            continue;
        }
        DWORD code = 0;
        if (GetExitCodeThread(t.handle, &code) && code != STILL_ACTIVE) {
            t.alive = false;
            t.pct = 0;
            continue;
        }
        if (t.generic_name) {
            // Guest threads are named shortly after creation.
            auto name = ThreadDescription(t.handle);
            if (!name.empty()) {
                t.name = std::move(name);
                t.generic_name = false;
                PinKeyThread(s, t.tid, t.name);
            }
        }
        const u64 cpu = ThreadCpu100ns(t.handle);
        t.pct = interval > 0 ? double(cpu - t.cpu_100ns) / (interval * 1e7) * 100.0 : 0.0;
        t.cpu_100ns = cpu;
    }

    // Key threads for the per-frame columns.
    std::vector<KeyThread> keys;
    for (const auto& t : s.thread_samples) {
        if (!t.alive) {
            continue;
        }
        bool is_key = false;
        const u8 slot = SlotFor(t.name, is_key);
        if (!is_key) {
            continue;
        }
        KeyThread kt{};
        kt.handle = t.handle;
        kt.tid = t.tid;
        kt.slot = slot;
        kt.last_100ns = 0;
        keys.push_back(kt);
    }
    {
        std::scoped_lock lk{s.kt_mutex};
        // Keep the per-thread baselines of threads that are already tracked.
        for (auto& k : keys) {
            const auto it = std::find_if(s.key_threads.begin(), s.key_threads.end(),
                                         [&](const KeyThread& o) { return o.tid == k.tid; });
            k.last_100ns = it != s.key_threads.end() ? it->last_100ns : ThreadCpu100ns(k.handle);
            k.last_cycles = it != s.key_threads.end() ? it->last_cycles : ThreadCycles(k.handle);
        }
        s.key_threads = std::move(keys);
    }
}

/// Present thread: CPU time (ms) consumed by each key role since the previous frame.
void SampleKeyThreads(State& s, double out_ms[SlotCount], double out_cycle_ms[SlotCount]) {
    for (u32 i = 0; i < SlotCount; ++i) {
        out_ms[i] = 0;
        out_cycle_ms[i] = 0;
    }
    std::scoped_lock lk{s.kt_mutex};
    for (auto& k : s.key_threads) {
        const u64 cpu = ThreadCpu100ns(k.handle);
        if (cpu > k.last_100ns) {
            out_ms[k.slot] += double(cpu - k.last_100ns) / 1e4;
        }
        k.last_100ns = cpu;
        const u64 cycles = ThreadCycles(k.handle);
        if (cycles > k.last_cycles && s.cycles_per_ms > 0) {
            out_cycle_ms[k.slot] += double(cycles - k.last_cycles) / s.cycles_per_ms;
        }
        k.last_cycles = cycles;
    }
}

/// nhlport (CP60-10 M2): QueryThreadCycleTime counts time-stamp-counter ticks; calibrate them
/// against the steady clock on a busy loop of this thread.
double CalibrateCyclesPerMs() {
    const HANDLE self = GetCurrentThread();
    const u64 c0 = ThreadCycles(self);
    const auto t0 = Clock::now();
    while (Clock::now() - t0 < std::chrono::milliseconds(20)) {
    }
    const u64 c1 = ThreadCycles(self);
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    return ms > 0 ? double(c1 - c0) / ms : 0.0;
}

struct ProcMem {
    u64 working_set = 0;
    u64 private_bytes = 0;
    u64 page_faults = 0;
};

ProcMem ProcessMemory() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    ProcMem m{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                             sizeof(pmc))) {
        m.working_set = pmc.WorkingSetSize;
        m.private_bytes = pmc.PrivateUsage;
        m.page_faults = pmc.PageFaultCount;
    }
    return m;
}

std::string SystemSummary() {
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatusEx(&ms);
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    return fmt::format("logical cpus {}, physical RAM {} MB ({} MB free at start)",
                       si.dwNumberOfProcessors, ms.ullTotalPhys >> 20, ms.ullAvailPhys >> 20);
}
#else
void SampleThreads(State&) {}
void SampleKeyThreads(State&, double out_ms[SlotCount], double out_cycle_ms[SlotCount]) {
    for (u32 i = 0; i < SlotCount; ++i) {
        out_ms[i] = 0;
        out_cycle_ms[i] = 0;
    }
}
double CalibrateCyclesPerMs() {
    return 0.0;
}
u64 ProcessCpu100ns() {
    return 0;
}
struct ProcMem {
    u64 working_set = 0;
    u64 private_bytes = 0;
    u64 page_faults = 0;
};
ProcMem ProcessMemory() {
    return {};
}
std::string SystemSummary() {
    return "n/a";
}
#endif

std::string Dim(u64 packed) {
    return fmt::format("{}x{}", u32(packed >> 32), u32(packed & 0xffffffffu));
}

/// Percentile of a sorted vector (p in 0..100).
float Pct(const std::vector<float>& sorted, double p) {
    if (sorted.empty()) {
        return 0.f;
    }
    const size_t idx = std::min(sorted.size() - 1, size_t(p / 100.0 * double(sorted.size())));
    return sorted[idx];
}

std::string ThreadTable(State& s, size_t max_rows) {
    std::vector<const ThreadSample*> rows;
    for (const auto& t : s.thread_samples) {
        if (t.alive && t.pct >= 0.5) {
            rows.push_back(&t);
        }
    }
    std::sort(rows.begin(), rows.end(),
              [](const ThreadSample* a, const ThreadSample* b) { return a->pct > b->pct; });
    double total = 0;
    for (const auto& t : s.thread_samples) {
        total += t.alive ? t.pct : 0;
    }
    std::string out = fmt::format("threads (total {:.0f}%):", total);
    for (size_t i = 0; i < rows.size() && i < max_rows; ++i) {
        out += fmt::format(" {} {:.0f}%", rows[i]->name, rows[i]->pct);
    }
    return out;
}

std::string MemoryLine(State& s, const ProcMem& pm, u64 pf_delta, double interval) {
    std::string out = fmt::format("memory: working set {} MB, private {} MB, page faults +{} ({:.0f}/s)",
                                  pm.working_set >> 20, pm.private_bytes >> 20, pf_delta,
                                  interval > 0 ? double(pf_delta) / interval : 0.0);
    VramProbe vram;
    GuestMemProbe guest;
    HostCacheProbe host;
    {
        std::scoped_lock lk{s.probe_mutex};
        vram = s.vram_probe;
        guest = s.guest_probe;
        host = s.host_cache_probe;
    }
    if (vram) {
        const auto [used, budget] = vram();
        out += fmt::format(" | vram {} / {} MB", used >> 20, budget >> 20);
    }
    if (guest) {
        const auto [direct, flex_total, flex_free] = guest();
        out += fmt::format(" | guest direct {} / {} MB, flexible {} / {} MB",
                           C::dmem_allocated.load(std::memory_order_relaxed) >> 20, direct >> 20,
                           (flex_total - flex_free) >> 20, flex_total >> 20);
    }
    if (host) {
        const auto [bytes, images] = host();
        out += fmt::format(" | texture cache {} MB in {} images", bytes >> 20, images);
    }
    return out;
}

/// Messages whose count grew since the last summary, most frequent first.
std::string NewWarnings(State& s, size_t max_rows, bool final) {
    std::vector<LogSite*> rows;
    {
        std::scoped_lock lk{s.sites_mutex};
        for (auto& [key, site] : s.sites) {
            if (final ? site.count > 0 : site.count > site.reported) {
                rows.push_back(&site);
            }
        }
        std::sort(rows.begin(), rows.end(), [final](const LogSite* a, const LogSite* b) {
            return final ? a->count > b->count
                         : (a->count - a->reported) > (b->count - b->reported);
        });
        std::string out;
        for (size_t i = 0; i < rows.size() && i < max_rows; ++i) {
            const auto& r = *rows[i];
            const u64 n = final ? r.count : r.count - r.reported;
            const char* lvl = r.level >= 5 ? "CRIT" : r.level == 4 ? "ERR" : r.level == 3 ? "WARN" : "info";
            out += fmt::format("\n    {:>7}x {} [{}] {}:{} {}: {}", n, lvl, r.cls, r.file, r.line,
                               r.func, final && r.last != r.first ? r.first + "  ...  " + r.last : r.last);
        }
        for (auto* r : rows) {
            r->reported = r->count;
        }
        if (out.empty()) {
            return final ? "no warnings" : "no new warnings";
        }
        return fmt::format("{} message sites:{}", rows.size(), out);
    }
}

std::string ResolutionHistogram(State& s, bool delta) {
    std::scoped_lock lk{s.res_mutex};
    std::vector<std::pair<u64, u64>> rows;
    u64 total = 0;
    for (const auto& [size, frames] : s.res_hist) {
        const u64 n = delta ? frames - s.res_hist_reported[size] : frames;
        if (n > 0) {
            rows.emplace_back(size, n);
            total += n;
        }
        if (delta) {
            s.res_hist_reported[size] = frames;
        }
    }
    std::sort(rows.begin(), rows.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });
    std::string out;
    for (size_t i = 0; i < rows.size() && i < 8; ++i) {
        out += fmt::format("{}{} {:.0f}%", i ? ", " : "", Dim(rows[i].first),
                           total ? 100.0 * double(rows[i].second) / double(total) : 0.0);
    }
    if (rows.size() > 8) {
        out += fmt::format(" (+{} more)", rows.size() - 8);
    }
    return out.empty() ? "none" : out;
}

void FlushFrames(State& s) {
    std::string buf;
    {
        std::scoped_lock lk{s.frame_mutex};
        buf.swap(s.frames_buf);
    }
    if (!buf.empty() && s.frames) {
        std::fwrite(buf.data(), 1, buf.size(), s.frames);
        std::fflush(s.frames);
    }
}

void WriteSummary(State& s, double interval) {
    const Counters cur = Snapshot();
    std::string frames_part;
    size_t window_frames = 0;
    {
        std::scoped_lock lk{s.frame_mutex};
        const size_t n = s.dts.size() - s.window_begin;
        window_frames = n;
        if (n > 0) {
            std::vector<float> win(s.dts.begin() + s.window_begin, s.dts.end());
            std::sort(win.begin(), win.end());
            double sum = 0;
            u32 slow33 = 0, slow100 = 0;
            for (const float d : win) {
                sum += d;
                slow33 += d > 33.4f;
                slow100 += d > 100.f;
            }
            const float p99 = Pct(win, 99.0);
            frames_part = fmt::format(
                "{} frames, {:.1f} fps (avg {:.1f} ms, median {:.1f}, 99% {:.1f}, max {:.1f}; "
                "1% low {:.1f} fps), >33 ms {}, >100 ms {}, stutters {}",
                n, n / sum * 1000.0, sum / n, Pct(win, 50.0), p99, win.back(),
                1000.0 / std::max(0.001f, p99), slow33, slow100, s.stutters_in_window);
        } else {
            frames_part = "no frames presented";
        }
        s.stutters_in_window = 0;
        s.stutter_events_in_window = 0;
        s.window_begin = s.dts.size();
    }
    const Counters& p = s.prev_summary;
    const auto d = [&](u64 Counters::*m) { return cur.*m - p.*m; };
    const double frames = std::max<double>(1.0, double(d(&Counters::gpu_frame)));
    const double lat_avg = d(&Counters::lat_count)
                               ? double(d(&Counters::lat_ns)) / double(d(&Counters::lat_count)) / 1e6
                               : 0.0;
    std::string line = fmt::format(
        "summary {:.0f} s: {} | gpu frames {} ({:.0f} draws + {:.0f} dispatches, {:.1f} render passes, "
        "{:.1f} gfx + {:.1f} asc submits per frame) | gpu busy {:.0f}% latency {:.1f} ms | "
        "compiles {} pipelines ({:.0f} ms) {} shaders ({:.0f} ms) | gpu waits {} stall {:.0f} ms | "
        "readbacks {} ({} KB, wait {:.0f} ms; cpu-write {} cpu-read {}) | texcache +{} -{} live {} "
        "expand {} depth-recreate {} overlap {} incompatible {} | inval cpu {} cp {} gpu {} uploads {} "
        "({} KB) streamed {} snapshots {} | dropped draws: no-pipeline {} bind-fail {} | compute "
        "fast paths: meta-clear {} image-copy {} image-clear {} hle {} | "
        "files: opens {} reads {} ({} KB) | audio: outputs {} (thread blocked {:.0f} ms) | threads +{} | "
        "flip queue full {} swapchain recreated {} | scene {}",
        interval, frames_part, d(&Counters::gpu_frame), double(d(&Counters::draws)) / frames,
        double(d(&Counters::dispatches)) / frames, double(d(&Counters::render_passes)) / frames,
        double(d(&Counters::gfx_submits)) / frames, double(d(&Counters::asc_submits)) / frames,
        interval > 0 ? 100.0 * double(d(&Counters::busy_ns)) / (interval * 1e9) : 0.0, lat_avg,
        d(&Counters::pipes), double(d(&Counters::pipe_ns)) / 1e6, d(&Counters::shaders),
        double(d(&Counters::shader_ns)) / 1e6, d(&Counters::gpu_waits),
        double(d(&Counters::stall_ns)) / 1e6, d(&Counters::readbacks), d(&Counters::rb_bytes) >> 10,
        double(d(&Counters::rb_wait_ns)) / 1e6, d(&Counters::rb_cpu_w), d(&Counters::rb_cpu_r),
        d(&Counters::img_new), d(&Counters::img_freed),
        VideoCore::Perf::tc_images.load(std::memory_order_relaxed), d(&Counters::tc_expand),
        d(&Counters::tc_depth), d(&Counters::tc_overlap), d(&Counters::tc_incompat),
        d(&Counters::cpu_inval), d(&Counters::cp_inval), d(&Counters::gpu_inval),
        d(&Counters::refresh), d(&Counters::refresh_bytes) >> 10, d(&Counters::streamed),
        d(&Counters::snapshots), d(&Counters::skip_nopipe), d(&Counters::skip_bind),
        d(&Counters::cs_meta_clear), d(&Counters::cs_image_copy), d(&Counters::cs_image_clear),
        d(&Counters::cs_hle), d(&Counters::file_opens), d(&Counters::file_reads),
        d(&Counters::file_bytes) >> 10,
        d(&Counters::audio_out), double(d(&Counters::audio_wait_ns)) / 1e6,
        d(&Counters::threads_created), d(&Counters::flip_full), d(&Counters::swap_recreates),
        ResolutionHistogram(s, true));
    std::string gpu_exec_line;
    if (C::gpu_exec_active.load(std::memory_order_relaxed)) {
        const double exec_ms = double(d(&Counters::gpu_exec_ns)) / 1e6;
        gpu_exec_line = fmt::format(
            "gpu timestamps {:.0f} s: draw queue executing {:.0f}% ({:.1f} ms; {:.2f} ms per "
            "presented frame, {:.2f} ms per gpu frame) over {} submits ({} not measured); "
            "submit-to-completion estimate {:.0f}%",
            interval, interval > 0 ? exec_ms / (interval * 10.0) : 0.0, exec_ms,
            window_frames ? exec_ms / double(window_frames) : 0.0, exec_ms / frames,
            d(&Counters::gpu_exec_submits), d(&Counters::gpu_exec_missed),
            interval > 0 ? 100.0 * double(d(&Counters::busy_ns)) / (interval * 1e9) : 0.0);
    }
    s.prev_summary = cur;
    WriteStamped(s, "summary", line);
    if (!gpu_exec_line.empty()) {
        WriteStamped(s, "summary", gpu_exec_line);
    }
}

void CheckStall(State& s);

#ifdef _WIN32
namespace CpSampler {
void RetargetHot(State& s);
}

// nhlport: NHLPORT_DIAG_GAME_SETTINGS=1 logs the live Frostbite WorldRenderSettings of the
// NHL 24 v1.00 eboot whenever they change. Read-only: nothing in guest memory is written.
namespace GameSettings {

constexpr u64 SnapshotFnLoad = 0x704C5D0;   // mov rbx, [rip + manager]
constexpr u64 SnapshotFnKey = 0x704C5F2;    // lea rcx, [rip + WorldRenderSettings type]
constexpr u64 ManagerPtr = 0xBBDB0D0;
constexpr u64 WorldRenderType = 0xA9A11A8;

enum class Kind : u8 { Bool, U32, F32 };
struct Field {
    const char* name;
    u32 offset;
    Kind kind;
};

constexpr std::array Fields{
    Field{"Enable", 0x226, Kind::Bool},
    Field{"ZPassEnable", 0x268, Kind::Bool},
    Field{"MainOpaqueZPassEnable", 0x68D, Kind::Bool},
    Field{"ForegroundZPassEnable", 0x25B, Kind::Bool},
    Field{"OccluderMeshZPrepassEnable", 0x220, Kind::Bool},
    Field{"OccluderMeshZPrepassDrawEnable", 0x237, Kind::Bool},
    Field{"OcclusionCullingEnable", 0x634, Kind::Bool},
    Field{"OcclusionCullingWidth", 0x44C, Kind::U32},
    Field{"OcclusionCullingHeight", 0x56C, Kind::U32},
    Field{"OcclusionTriangleCount", 0x394, Kind::U32},
    Field{"ShadowOcclusionCullingEnable", 0x69F, Kind::Bool},
    Field{"ShadowOcclusionCullingWidth", 0x43C, Kind::U32},
    Field{"ShadowOcclusionCullingHeight", 0x568, Kind::U32},
    Field{"ShadowOcclusionTriangleCount", 0x3B4, Kind::U32},
    Field{"FrustumSilhouetteCullingEnable", 0x657, Kind::Bool},
    Field{"MeshCullTreeEnabled", 0x6AB, Kind::Bool},
    Field{"MeshCullGPUEnabled", 0x5FF, Kind::Bool},
    Field{"LightCullEnable", 0x682, Kind::Bool},
    Field{"LocalLightShadowEnable", 0x630, Kind::Bool},
    Field{"LocalLightShadow16BitEnable", 0x67F, Kind::Bool},
    Field{"LocalLightShadowCacheEnable", 0x609, Kind::Bool},
    Field{"LocalLightSmartShadowCache", 0x645, Kind::Bool},
    Field{"LocalLightShadowAtlasSlotCount", 0x504, Kind::U32},
    Field{"LocalLightShadowResolutionLow", 0x460, Kind::U32},
    Field{"LocalLightShadowResolutionMedium", 0x420, Kind::U32},
    Field{"LocalLightShadowResolutionHigh", 0x414, Kind::U32},
    Field{"LocalLightShadowResolutionUltra", 0x364, Kind::U32},
    Field{"MaxShadowCount", 0x374, Kind::U32},
    Field{"PunctualLightShadowEnable", 0x6B4, Kind::Bool},
    Field{"SpotLightsEnable", 0x6C4, Kind::Bool},
    Field{"PlanarShadowsEnable", 0x60D, Kind::Bool},
    Field{"LocalPlanarReflectionEnable", 0x69E, Kind::Bool},
    Field{"LocalPlanarReflectionViewScale", 0x5A0, Kind::F32},
    Field{"LocalPlanarReflectionLodScale", 0x58C, Kind::F32},
    Field{"RinkGlassReflectionsViewScale", 0x454, Kind::F32},
    Field{"MaxLocalPlanarReflectionCount", 0x440, Kind::U32},
    Field{"MaxContinuousLocalReflectionUpdate", 0x514, Kind::U32},
    Field{"LocalPlanarReflectionSupersampleEnable", 0x61F, Kind::Bool},
    Field{"LocalReflectionEnable", 0x695, Kind::Bool},
    Field{"PlanarShadowmapResolutionX", 0x544, Kind::U32},
    Field{"PlanarShadowmapResolutionY", 0x3BC, Kind::U32},
    Field{"DynamicEnvmapEnable", 0x235, Kind::Bool},
    Field{"SetupJobEnable", 0x200, Kind::Bool},
    Field{"PrepareDispatchListJobEnable", 0x264, Kind::Bool},
    Field{"ShadowmapResolution", 0x144, Kind::U32},
    Field{"ShadowmapQuality", 0x50, Kind::U32},
    Field{"ShadowmapSliceCount", 0xC4, Kind::U32},
    Field{"ShadowmapViewDistance", 0x194, Kind::F32},
    Field{"ShadowmapPoissonFilterScale", 0x134, Kind::F32},
    Field{"DistantShadowCacheEnable", 0x260, Kind::Bool},
    Field{"LocalLightShadowAtlasSlotResolution", 0x47C, Kind::U32},
    Field{"LocalLightShadowFilterQuality", 0x45C, Kind::U32},
    Field{"ScreenSpaceContactShadowsEnable", 0x602, Kind::Bool},
    Field{"SubSurfaceScatteringEnable", 0x650, Kind::Bool},
    Field{"SubSurfaceScatteringSampleCount", 0x3C8, Kind::U32},
    Field{"PostProcessAntialiasingMode", 0x480, Kind::U32},
    Field{"TemporalAAQuality", 0x428, Kind::U32},
    Field{"TemporalAAJitterCount", 0x554, Kind::U32},
    Field{"TemporalAAPostSharpeningAmount", 0x3E8, Kind::F32},
    Field{"MotionBlurQuality", 0x1C4, Kind::U32},
    Field{"HalfResEnable", 0x22B, Kind::Bool},
    Field{"TransparencyShadowmapsEnable", 0x1EA, Kind::Bool},
    Field{"TransparencyShadowmapsHalfRes", 0x250, Kind::Bool},
    Field{"DistortionHalfResEnable", 0x207, Kind::Bool},
    Field{"HalfResLensFlaresEnable", 0x23D, Kind::Bool},
    Field{"PlanarShadowmapResolutionScale", 0x410, Kind::F32},
    Field{"PlanarShadowmapBlurResolutionX", 0x5D4, Kind::U32},
    Field{"PlanarShadowmapBlurResolutionY", 0x4A8, Kind::U32},
    Field{"LocalIBLResolution", 0x430, Kind::U32},
    Field{"SkyEnvmapResolution", 0x1A8, Kind::U32},
    Field{"DynamicEnvmapShadowmapResolution", 0xF4, Kind::U32},
    Field{"DistantShadowCacheResolution", 0x1CC, Kind::U32},
    Field{"ExponentialShadowMapEnable", 0x254, Kind::Bool},
    Field{"DxShadowmap16BitEnable", 0x259, Kind::Bool},
    Field{"CascadedShadowmapViewsScale", 0x8C, Kind::F32},
    Field{"MultisampleQuality", 0x78, Kind::U32},
};

bool Readable(u64 addr, u64 size) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (addr == 0 || VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) == 0) {
        return false;
    }
    constexpr DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                               PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    const u64 region_end = reinterpret_cast<u64>(mbi.BaseAddress) + mbi.RegionSize;
    return mbi.State == MEM_COMMIT && (mbi.Protect & readable) && !(mbi.Protect & PAGE_GUARD) &&
           addr + size <= region_end;
}

template <typename T>
bool Read(u64 addr, T& out) {
    if (!Readable(addr, sizeof(T))) {
        return false;
    }
    std::memcpy(&out, reinterpret_cast<const void*>(addr), sizeof(T));
    return true;
}

bool RipTargetIs(u64 base, u64 insn, const u8 (&opcode)[3], u64 target) {
    u8 bytes[7];
    if (!Read(base + insn, bytes) || std::memcmp(bytes, opcode, 3) != 0) {
        return false;
    }
    s32 disp;
    std::memcpy(&disp, bytes + 3, 4);
    return insn + 7 + disp == target;
}

u64 FindSettings(u64 manager, u64 type_key) {
    u64 buckets = 0;
    u32 count = 0;
    if (!Read(manager + 0xC8, buckets) || !Read(manager + 0xD0, count) || count == 0) {
        return 0;
    }
    u64 end_node = 0;
    Read(buckets + u64{count} * 8, end_node);
    u64 node = 0;
    if (!Read(buckets + (type_key % count) * 8, node)) {
        return 0;
    }
    for (u32 guard = 0; node != 0 && guard < 1024; ++guard) {
        u64 key = 0;
        if (!Read(node, key)) {
            return 0;
        }
        if (key == type_key) {
            u64 object = 0;
            return node != end_node && Read(node + 8, object) ? object : 0;
        }
        if (!Read(node + 0x10, node)) {
            return 0;
        }
    }
    return 0;
}

std::string Describe(u64 object) {
    std::string out;
    for (const Field& f : Fields) {
        const u64 addr = object + f.offset;
        std::string value = "?";
        if (f.kind == Kind::Bool) {
            u8 v;
            if (Read(addr, v)) {
                value = fmt::format("{}", v);
            }
        } else if (f.kind == Kind::U32) {
            u32 v;
            if (Read(addr, v)) {
                value = fmt::format("{}", v);
            }
        } else {
            float v;
            if (Read(addr, v)) {
                value = fmt::format("{:.3f}", v);
            }
        }
        out += fmt::format("{}{}={}", out.empty() ? "" : " ", f.name, value);
    }
    return out;
}

std::atomic<u64> g_object{0};

struct Override {
    const Field* field;
    u32 bits;
    bool fixed = false;
    u32 game_bits = 0;
    u32 written_bits = 0;
    bool known = false;
};

u32 Size(Kind k) {
    return k == Kind::Bool ? 1 : 4;
}

bool Writable(u64 addr, u64 size) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!Readable(addr, size) ||
        VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) == 0) {
        return false;
    }
    constexpr DWORD writable = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE |
                               PAGE_EXECUTE_WRITECOPY;
    return (mbi.Protect & writable) != 0;
}

struct Overrides {
    std::vector<Override> list;
    u32 period = 0;
    u32 rotating = 0;
};

constexpr const char* HighPreset =
    "LocalLightShadowAtlasSlotResolution=512,"
    "ScreenSpaceContactShadowsEnable=1,SubSurfaceScatteringSampleCount=16,"
    "RinkGlassReflectionsViewScale=1.0,HalfResEnable=0,LocalPlanarReflectionViewScale=0.4,"
    "PlanarShadowmapResolutionX=1600,PlanarShadowmapResolutionY=900,"
    "PlanarShadowmapBlurResolutionX=1600,PlanarShadowmapBlurResolutionY=900,"
    "SkyEnvmapResolution=512,LocalIBLResolution=256,DynamicEnvmapShadowmapResolution=512";

void ParseList(State& s, const char* spec, bool fixed, Overrides& r) {
    if (!spec || !*spec) {
        return;
    }
    std::string all{spec};
    size_t pos = 0;
    while (pos < all.size()) {
        const size_t comma = std::min(all.find(',', pos), all.size());
        const std::string item = all.substr(pos, comma - pos);
        pos = comma + 1;
        const size_t eq = item.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string name = item.substr(0, eq);
        const auto it = std::find_if(Fields.begin(), Fields.end(),
                                     [&](const Field& f) { return name == f.name; });
        if (it == Fields.end()) {
            WriteStamped(s, "game-settings", fmt::format("unknown setting {}", name));
            continue;
        }
        const char* value = item.c_str() + eq + 1;
        u32 bits = 0;
        if (it->kind == Kind::F32) {
            const float f = float(std::atof(value));
            std::memcpy(&bits, &f, 4);
        } else {
            bits = u32(std::strtoul(value, nullptr, 10));
        }
        r.list.push_back(Override{&*it, bits, fixed});
        r.rotating += fixed ? 0 : 1;
    }
}

Overrides& Parsed(State& s) {
    static Overrides o = [&] {
        Overrides r;
        if (const char* v = std::getenv("NHLPORT_GAME_SETTINGS_AB"); v && *v) {
            r.period = u32(std::clamp<u64>(std::strtoull(v, nullptr, 10), 0, 100000));
        }
        if (const char* v = std::getenv("NHLPORT_GRAPHICS_HIGH"); v && v[0] == '1') {
            ParseList(s, HighPreset, true, r);
        }
        if (const char* v = std::getenv("NHLPORT_SHADOWS_ULTRA"); v && v[0] == '1') {
            ParseList(s, "ShadowmapResolution=2048", true, r);
        }
        ParseList(s, std::getenv("NHLPORT_GAME_SETTINGS_FIXED"), true, r);
        ParseList(s, std::getenv("NHLPORT_GAME_SETTINGS_SET"), false, r);
        if (r.list.empty()) {
            return r;
        }
        WriteStamped(s, "game-settings",
                     fmt::format("{} fixed and {} rotating override(s), phase period {} frames: "
                                 "phase 0 = game values, phase i = rotating override i alone, "
                                 "phase {} = all",
                                 r.list.size() - r.rotating, r.rotating, r.period,
                                 r.rotating + 1));
        return r;
    }();
    return o;
}

void Apply(State& s, u64 frame_no) {
    Overrides& o = Parsed(s);
    const u64 object = g_object.load(std::memory_order_acquire);
    if (o.list.empty() || object == 0) {
        return;
    }
    const u64 phases = o.rotating + 2;
    const u64 phase = o.period == 0 ? phases - 1 : (frame_no / o.period) % phases;
    u64 rotating_index = 0;
    for (Override& ov : o.list) {
        const u64 i = ov.fixed ? 0 : rotating_index++;
        const u64 addr = object + ov.field->offset;
        const u32 size = Size(ov.field->kind);
        if (!Writable(addr, size)) {
            static u32 skipped = 0;
            if (skipped++ % 600 == 0) {
                MEMORY_BASIC_INFORMATION mbi{};
                VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi));
                WriteStamped(s, "game-settings",
                             fmt::format("override {} skipped {} times: page protect {:#x}",
                                         ov.field->name, skipped, mbi.Protect));
            }
            continue;
        }
        u32 current = 0;
        std::memcpy(&current, reinterpret_cast<const void*>(addr), size);
        if (!ov.known || current != ov.written_bits) {
            ov.game_bits = current;
            ov.known = true;
        }
        const bool on = ov.fixed || phase == i + 1 || phase == phases - 1;
        const u32 target = on ? ov.bits : ov.game_bits;
        if (current != target) {
            std::memcpy(reinterpret_cast<void*>(addr), &target, size);
            static u32 rewrites = 0;
            if (ov.known && rewrites++ < 32) {
                WriteStamped(s, "game-settings",
                             fmt::format("override {} found {:#x}, wrote {:#x} (frame {})",
                                         ov.field->name, current, target, frame_no));
            }
        }
        ov.written_bits = target;
    }
}

std::array<std::atomic<u64>, 32> g_writer_rip{};
std::array<std::atomic<u32>, 32> g_writer_hits{};
std::array<u32, 32> g_writer_logged{};

LONG CALLBACK WatchHandler(PEXCEPTION_POINTERS info) {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP ||
        (info->ContextRecord->Dr6 & 3) == 0) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const u64 rip = (info->ContextRecord->Dr6 & 2 ? 1ull << 63 : 0) | info->ContextRecord->Rip;
    for (size_t i = 0; i < g_writer_rip.size(); ++i) {
        u64 expected = 0;
        if (g_writer_rip[i].load(std::memory_order_relaxed) == rip ||
            g_writer_rip[i].compare_exchange_strong(expected, rip)) {
            g_writer_hits[i].fetch_add(1, std::memory_order_relaxed);
            break;
        }
    }
    info->ContextRecord->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}

void ArmWatch(u64 first, u64 second, bool reads) {
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return;
    }
    THREADENTRY32 te{.dwSize = sizeof(te)};
    const DWORD pid = GetCurrentProcessId();
    const DWORD self = GetCurrentThreadId();
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) {
            continue;
        }
        const HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT |
                                         THREAD_SUSPEND_RESUME,
                                     FALSE, te.th32ThreadID);
        if (!th) {
            continue;
        }
        if (SuspendThread(th) != DWORD(-1)) {
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(th, &ctx)) {
                ctx.Dr0 = first;
                ctx.Dr1 = second;
                const u64 rw = reads ? 3 : 1;
                ctx.Dr7 = (1ull << 0) | (1ull << 2) | (rw << 16) | (rw << 20);
                SetThreadContext(th, &ctx);
            }
            ResumeThread(th);
        }
        CloseHandle(th);
    }
    CloseHandle(snap);
}

void LogWriters(State& s, u64 base) {
    std::string line;
    for (size_t i = 0; i < g_writer_rip.size(); ++i) {
        const u64 tagged = g_writer_rip[i].load(std::memory_order_relaxed);
        const u32 hits = g_writer_hits[i].load(std::memory_order_relaxed);
        if (tagged == 0 || hits == g_writer_logged[i]) {
            continue;
        }
        const u64 rip = tagged & ~(1ull << 63);
        const char* field = tagged >> 63 ? "LocalLightShadowCacheEnable" : "ZPassEnable";
        const bool in_eboot = rip >= base && rip < base + 0x10000000;
        line += fmt::format(" {} by {}{:#x} +{}", field, in_eboot ? "eboot+" : "host ",
                            in_eboot ? rip - base : rip, hits - g_writer_logged[i]);
        g_writer_logged[i] = hits;
    }
    if (!line.empty()) {
        WriteStamped(s, "game-settings", "accesses (rip after access):" + line);
    }
}

u64 Locate(State& s) {
    static bool verified = false;
    static bool rejected = false;
    const u64 base = MemoryPatcher::g_eboot_address;
    if (rejected || base == 0) {
        return 0;
    }
    if (!verified) {
        constexpr u8 mov_rbx[3] = {0x48, 0x8B, 0x1D};
        constexpr u8 lea_rcx[3] = {0x48, 0x8D, 0x0D};
        if (!RipTargetIs(base, SnapshotFnLoad, mov_rbx, ManagerPtr) ||
            !RipTargetIs(base, SnapshotFnKey, lea_rcx, WorldRenderType)) {
            rejected = true;
            WriteStamped(s, "game-settings", "eboot does not match NHL 24 v1.00 layout; probe off");
            return 0;
        }
        verified = true;
    }
    u64 manager = 0;
    if (!Read(base + ManagerPtr, manager) || manager == 0) {
        return 0;
    }
    const u64 object = FindSettings(manager, base + WorldRenderType);
    if (object != 0) {
        g_object.store(object, std::memory_order_release);
    }
    return object;
}

void Poll(State& s) {
    static const bool enabled = [] {
        const char* v = std::getenv("NHLPORT_DIAG_GAME_SETTINGS");
        return v && v[0] == '1';
    }();
    static std::string last;
    if (!enabled && Parsed(s).list.empty()) {
        return;
    }
    const u64 object = Locate(s);
    if (object == 0 || !enabled) {
        return;
    }
    const u64 base = MemoryPatcher::g_eboot_address;
    static const bool watch_byte = [&] {
        const char* v = std::getenv("NHLPORT_DIAG_SETTINGS_WATCH");
        if (v && (v[0] == '1' || v[0] == '2')) {
            C::watch_addr.store(object + 0x268, std::memory_order_relaxed);
        }
        return true;
    }();
    static const char watch_mode = [] {
        const char* v = std::getenv("NHLPORT_DIAG_SETTINGS_WATCH");
        return v ? v[0] : '0';
    }();
    const bool watch = watch_mode == '1' || watch_mode == '2';
    if (watch) {
        static u32 polls = 0;
        if (polls++ % 5 == 0) {
            static const bool installed = AddVectoredExceptionHandler(1, WatchHandler) != nullptr;
            if (installed) {
                ArmWatch(object + 0x268, object + 0x609, watch_mode == '2');
            }
        }
        LogWriters(s, base);
    }
    std::string line = Describe(object);
    if (line != last) {
        last = line;
        WriteStamped(s, "game-settings",
                     fmt::format("WorldRenderSettings @ {:#x}: {}", object, line));
    }
}

void ApplyWithoutDiag(State& s, u64 frame_no) {
    if (Parsed(s).list.empty()) {
        return;
    }
    if (frame_no % 60 == 0) {
        Locate(s);
    }
    Apply(s, frame_no);
}

} // namespace GameSettings
#endif

void SamplerThread() {
    Common::SetCurrentThreadName("nhlport:Diag");
    State& s = S();
    Clock::time_point last_summary = Clock::now();
    u64 prev_pf = ProcessMemory().page_faults;
    Clock::time_point last_mem = Clock::now();
    const std::filesystem::path mark_trigger =
        Common::FS::GetUserPath(Common::FS::PathType::CapturesDir) / "diagmark";
    u32 tick = 0;
    while (true) {
        {
            std::unique_lock lk{s.sampler_mutex};
            if (s.sampler_cv.wait_for(lk, std::chrono::seconds(1), [&] { return s.sampler_stop; })) {
                break;
            }
        }
        ++tick;
        FlushFrames(s);
        SampleThreads(s);
#ifdef _WIN32
        CpSampler::RetargetHot(s);
        GameSettings::Poll(s);
#endif
        CheckStall(s);
        if (s.threads) {
            const double t = Seconds(s);
            std::string rows;
            for (const auto& th : s.thread_samples) {
                if (th.alive && th.pct >= 0.5) {
                    rows += fmt::format("{},{:.1f},{},\"{}\",{:.1f}\n", s.session_id, t, th.tid,
                                       th.name, th.pct);
                }
            }
            if (!rows.empty()) {
                std::fwrite(rows.data(), 1, rows.size(), s.threads);
            }
            if (tick % 5 == 0) {
                std::fflush(s.threads);
            }
        }
        // User marker through a file: the content becomes the note.
        {
            std::error_code ec;
            if (std::filesystem::exists(mark_trigger, ec)) {
                std::string note;
                if (std::ifstream in{mark_trigger}; in) {
                    std::getline(in, note);
                }
                std::filesystem::remove(mark_trigger, ec);
                Marker(note.empty() ? "file trigger" : note);
            }
        }
        const auto now = Clock::now();
        const double since = std::chrono::duration<double>(now - last_summary).count();
        if (since >= s.interval_s) {
            last_summary = now;
            WriteSummary(s, since);
            WriteStamped(s, "summary", ThreadTable(s, 12));
            const ProcMem pm = ProcessMemory();
            const double mem_interval = std::chrono::duration<double>(now - last_mem).count();
            WriteStamped(s, "summary", MemoryLine(s, pm, pm.page_faults - prev_pf, mem_interval));
            prev_pf = pm.page_faults;
            last_mem = now;
            WriteStamped(s, "summary", NewWarnings(s, 10, false));
        }
        if (s.log && tick % 2 == 0) {
            std::unique_lock lk{s.log_mutex, std::defer_lock};
            if (lk.try_lock_for(std::chrono::milliseconds(200))) {
                std::fflush(s.log);
            }
        }
    }
    {
        std::scoped_lock lk{s.sampler_mutex};
        s.sampler_exited = true;
    }
    s.sampler_cv.notify_all();
}

/// Observes GPU completions between draws: without it a completion is only noticed when the GPU
/// thread next refreshes the timeline, which inflates the latency / busy estimate while it idles.
void GpuPollThread() {
    Common::SetCurrentThreadName("nhlport:DiagGpu");
    State& s = S();
    while (!s.gpu_poll_stop.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        GpuRefreshProbe probe;
        {
            std::scoped_lock lk{s.probe_mutex};
            probe = s.gpu_refresh_probe;
        }
        if (probe) {
            probe();
        }
    }
}

void WriteFinalSummary(State& s, const char* reason) {
    const double session_s = Seconds(s);
    WriteLine(s, "");
    WriteStamped(s, "final", fmt::format("session ended ({}), {:.1f} s", reason, session_s));
    {
        std::scoped_lock lk{s.frame_mutex};
        std::vector<float> all = s.dts;
        if (!all.empty()) {
            std::sort(all.begin(), all.end());
            double sum = 0;
            u32 slow33 = 0, slow50 = 0, slow100 = 0;
            for (const float d : all) {
                sum += d;
                slow33 += d > 33.4f;
                slow50 += d > 50.f;
                slow100 += d > 100.f;
            }
            const float p99 = Pct(all, 99.0), p999 = Pct(all, 99.9);
            WriteStamped(
                s, "final",
                fmt::format("frames {}: {:.1f} fps average (avg {:.2f} ms), median {:.2f} ms, 90% {:.2f}, "
                            "99% {:.2f}, 99.9% {:.2f}, max {:.1f} ms; 1% low {:.1f} fps, 0.1% low {:.1f} "
                            "fps; >33 ms {} ({:.1f}%), >50 ms {}, >100 ms {}",
                            all.size(), all.size() / sum * 1000.0, sum / all.size(), Pct(all, 50.0),
                            Pct(all, 90.0), p99, p999, all.back(), 1000.0 / std::max(0.001f, p99),
                            1000.0 / std::max(0.001f, p999), slow33,
                            100.0 * slow33 / all.size(), slow50, slow100));
            constexpr float edges[] = {8.4f, 12.6f, 16.8f, 20.f, 25.f, 33.4f, 50.f, 100.f, 250.f};
            std::string hist = "frame time histogram:";
            size_t pos = 0;
            float lo = 0.f;
            for (const float hi : edges) {
                size_t n = 0;
                while (pos < all.size() && all[pos] <= hi) {
                    ++pos;
                    ++n;
                }
                hist += fmt::format(" {:.0f}-{:.0f}ms {:.1f}%", lo, hi, 100.0 * n / all.size());
                lo = hi;
            }
            hist += fmt::format(" >250ms {:.1f}%", 100.0 * (all.size() - pos) / all.size());
            WriteStamped(s, "final", hist);
        }
        if (!s.worst.empty()) {
            std::vector<FrameRec> worst = s.worst;
            std::sort(worst.begin(), worst.end(),
                      [](const FrameRec& a, const FrameRec& b) { return a.dt_ms > b.dt_ms; });
            std::string out = "longest frames (frame @t: dt | compiles | gpu stall | readbacks | "
                              "images | invalidations | file | gpu busy / gpu thread / jobs | flags):";
            for (const auto& w : worst) {
                out += fmt::format(
                    "\n    #{} @{:.1f}s: {:.1f} ms | {} ({:.1f} ms) | {:.1f} ms | {} ({:.1f} ms) | +{} | "
                    "{} | {} KB | {:.1f} / {:.1f} / {:.1f} ms | {} {}",
                    w.frame, w.t_s, w.dt_ms, w.pipes, w.pipe_ms, w.stall_ms, w.readbacks,
                    w.rb_wait_ms, w.img_new, w.inval, w.file_kb, w.gpu_busy_ms, w.gpu_thr_ms,
                    w.jobs_ms, w.flags, Dim((u64(w.scene_w) << 32) | w.scene_h));
            }
            WriteStamped(s, "final", out);
        }
        if (!s.markers.empty()) {
            std::string out = fmt::format("{} user markers:", s.markers.size());
            for (const auto& m : s.markers) {
                out += fmt::format("\n    @{:.1f}s frame #{} (gpu frame {}): {}", m.t_s, m.frame,
                                   m.gpu_frame, m.note);
            }
            WriteStamped(s, "final", out);
        }
    }
    const Counters c = Snapshot();
    WriteStamped(
        s, "final",
        fmt::format("totals: gpu frames {} | compiles {} pipelines ({:.0f} ms) {} shaders ({:.0f} ms) | "
                    "gpu waits {} stall {:.0f} ms | readbacks {} ({} MB, wait {:.0f} ms; cpu-write {} "
                    "cpu-read {}) | texcache images +{} -{} live {} expand {} depth-recreate {} "
                    "overlap {} incompatible {} | inval cpu {} cp {} gpu {} uploads {} ({} MB) "
                    "streamed {} snapshots {} | dropped draws no-pipeline {} bind-fail {} | compute "
                    "fast paths: meta-clear {} image-copy {} image-clear {} hle {} | files: "
                    "opens {} reads {} ({} MB) | audio outputs {} (thread blocked {:.0f} ms) | guest threads {} | "
                    "flip queue full {} swapchain recreated {} | gpu busy {:.0f}% of session, "
                    "avg submit latency {:.1f} ms",
                    c.gpu_frame, c.pipes, double(c.pipe_ns) / 1e6, c.shaders,
                    double(c.shader_ns) / 1e6, c.gpu_waits, double(c.stall_ns) / 1e6, c.readbacks,
                    c.rb_bytes >> 20, double(c.rb_wait_ns) / 1e6, c.rb_cpu_w, c.rb_cpu_r, c.img_new,
                    c.img_freed, VideoCore::Perf::tc_images.load(std::memory_order_relaxed),
                    c.tc_expand, c.tc_depth, c.tc_overlap, c.tc_incompat, c.cpu_inval, c.cp_inval,
                    c.gpu_inval, c.refresh, c.refresh_bytes >> 20, c.streamed, c.snapshots,
                    c.skip_nopipe, c.skip_bind, c.cs_meta_clear, c.cs_image_copy,
                    c.cs_image_clear, c.cs_hle, c.file_opens, c.file_reads, c.file_bytes >> 20,
                    c.audio_out, double(c.audio_wait_ns) / 1e6, c.threads_created, c.flip_full,
                    c.swap_recreates, session_s > 0 ? 100.0 * double(c.busy_ns) / (session_s * 1e9) : 0.0,
                    c.lat_count ? double(c.lat_ns) / double(c.lat_count) / 1e6 : 0.0));
    {
        namespace P = VideoCore::Perf;
        const char* names[] = {"pool-alias", "depth-recreate", "expand", "left-target", "left-copy",
                               "right-chance", "resolve-failed", "gc", "unmap", "tile-mode",
                               "release"};
        std::string out = "texture cache frees by reason:";
        for (u32 i = 0; i < P::FreeReasonCount; ++i) {
            out += fmt::format(" {} {}", names[i], P::tc_free[i].load(std::memory_order_relaxed));
        }
        WriteStamped(s, "final", out);
    }
    {
        std::scoped_lock lk{s.shortcut_mutex};
        if (!s.shortcuts.empty()) {
            std::vector<const ShortcutRec*> recs;
            for (const auto& [key, rec] : s.shortcuts) {
                recs.push_back(&rec);
            }
            std::sort(recs.begin(), recs.end(), [](const ShortcutRec* a, const ShortcutRec* b) {
                return a->count > b->count;
            });
            std::string out = fmt::format(
                "compute dispatches replaced by emulator fast paths ({} shader/target pairs; "
                "these are intentional, not bind failures):",
                recs.size());
            for (const ShortcutRec* rec : recs) {
                out += fmt::format("\n    {:>8}x {} cs {:#x}: {}", rec->count, rec->kind,
                                   rec->hash, rec->details);
            }
            WriteStamped(s, "final", out);
        }
    }
    WriteStamped(s, "final", fmt::format("scene resolutions (share of gpu frames): {}",
                                         ResolutionHistogram(s, false)));
    {
        // Session-wide CPU per thread from the cumulative thread times.
        std::vector<std::pair<std::string, double>> rows;
        double total = 0;
        for (const auto& t : s.thread_samples) {
            const double pct = session_s > 0 ? double(t.cpu_100ns) / (session_s * 1e7) * 100.0 : 0.0;
            total += pct;
            if (pct >= 1.0) {
                rows.emplace_back(t.name, pct);
            }
        }
        std::sort(rows.begin(), rows.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        std::string out = fmt::format("cpu per thread over the session (total {:.0f}%):", total);
        for (size_t i = 0; i < rows.size() && i < 20; ++i) {
            out += fmt::format(" {} {:.0f}%", rows[i].first, rows[i].second);
        }
        WriteStamped(s, "final", out);
    }
    const ProcMem pm = ProcessMemory();
    WriteStamped(s, "final", MemoryLine(s, pm, pm.page_faults, session_s));
    WriteStamped(s, "final", NewWarnings(s, 40, true));
}


#ifdef _WIN32
// nhlport: sampling profiler of the GPU command processor thread (NHLPORT_CP_SAMPLE=1).
//
// A thread suspends the command thread NHLPORT_CP_SAMPLE_HZ times a second (default 500), reads
// its context, unwinds up to MaxFrames frames and resumes it. Unwinding uses RUNTIME_FUNCTION
// tables cached per module plus RtlVirtualUnwind, which reads only unwind data and the target's
// stack: no loader or heap lock is taken while the thread is suspended, so the sampler cannot
// deadlock against it. Samples are counted per (second of the session, call stack) and written at
// shutdown to log/nhl24_cp_samples-<session>.txt; tools/cp_profile.py turns them into reports with
// the linker map (build/nhl24.map).
namespace CpSampler {

constexpr u32 MaxFrames = 32;

struct ModuleInfo {
    u64 base{};
    u64 end{};
    const RUNTIME_FUNCTION* pdata{};
    u32 pdata_count{};
    std::string path;
};

std::atomic<HANDLE> target{nullptr};
std::atomic<u64> target_stack_low{0};
std::atomic<u64> target_stack_high{0};
std::atomic<bool> stop{false};
std::thread thread;
std::vector<ModuleInfo> modules; // sorted by base; written only by the sampler thread

void RefreshModules() {
    std::vector<ModuleInfo> found;
    HMODULE handles[1024];
    DWORD needed = 0;
    const HANDLE process = GetCurrentProcess();
    if (!EnumProcessModules(process, handles, sizeof(handles), &needed)) {
        return;
    }
    const DWORD count = std::min<DWORD>(needed / sizeof(HMODULE), 1024);
    for (DWORD i = 0; i < count; ++i) {
        MODULEINFO mi{};
        if (!GetModuleInformation(process, handles[i], &mi, sizeof(mi))) {
            continue;
        }
        ModuleInfo m;
        m.base = reinterpret_cast<u64>(mi.lpBaseOfDll);
        m.end = m.base + mi.SizeOfImage;
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(m.base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(m.base + dos->e_lfanew);
        const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        if (dir.VirtualAddress && dir.Size) {
            m.pdata = reinterpret_cast<const RUNTIME_FUNCTION*>(m.base + dir.VirtualAddress);
            m.pdata_count = dir.Size / sizeof(RUNTIME_FUNCTION);
        }
        wchar_t wpath[MAX_PATH];
        const DWORD len = GetModuleFileNameW(handles[i], wpath, MAX_PATH);
        if (len > 0) {
            const int n = WideCharToMultiByte(CP_UTF8, 0, wpath, int(len), nullptr, 0, nullptr,
                                              nullptr);
            m.path.resize(size_t(n));
            WideCharToMultiByte(CP_UTF8, 0, wpath, int(len), m.path.data(), n, nullptr, nullptr);
        }
        found.push_back(std::move(m));
    }
    std::sort(found.begin(), found.end(),
              [](const ModuleInfo& a, const ModuleInfo& b) { return a.base < b.base; });
    modules = std::move(found);
}

const ModuleInfo* FindModule(u64 pc) {
    auto it = std::upper_bound(modules.begin(), modules.end(), pc,
                               [](u64 v, const ModuleInfo& m) { return v < m.base; });
    if (it == modules.begin()) {
        return nullptr;
    }
    --it;
    return pc < it->end ? &*it : nullptr;
}

const RUNTIME_FUNCTION* FindFunction(const ModuleInfo& m, u64 pc) {
    if (!m.pdata) {
        return nullptr;
    }
    const u32 rva = static_cast<u32>(pc - m.base);
    u32 lo = 0, hi = m.pdata_count;
    while (lo < hi) {
        const u32 mid = (lo + hi) / 2;
        const auto& f = m.pdata[mid];
        if (rva < f.BeginAddress) {
            hi = mid;
        } else if (rva >= f.EndAddress) {
            lo = mid + 1;
        } else {
            return &f;
        }
    }
    return nullptr;
}

/// Unwinds a suspended thread's context. Lock-free: only module tables and the stack are read.
u32 UnwindFrames(CONTEXT& ctx, u64* pcs, bool& unknown_module, u64 stack_low,
                 u64 stack_high) {
    u32 n = 0;
    unknown_module = false;
    while (n < MaxFrames) {
        const u64 pc = ctx.Rip;
        if (pc == 0) {
            break;
        }
        if (stack_high != 0 &&
            (ctx.Rsp < stack_low || ctx.Rsp >= stack_high || (ctx.Rsp & 7) != 0)) {
            break;
        }
        pcs[n++] = pc;
        const ModuleInfo* m = FindModule(pc);
        if (!m) {
            unknown_module = true;
            break; // guest or generated code: no unwind data
        }
        // Above the leaf, pc is a return address: look up the call instruction (pc - 1), which
        // can be the last instruction of the caller's function.
        const RUNTIME_FUNCTION* f = FindFunction(*m, n > 1 ? pc - 1 : pc);
        if (!f) {
            // Only the interrupted frame can be a leaf function without unwind data; its return
            // address is at [rsp].
            if (n > 1 || ctx.Rsp == 0 || (ctx.Rsp & 7) != 0) {
                break;
            }
            ctx.Rip = *reinterpret_cast<const u64*>(ctx.Rsp);
            ctx.Rsp += 8;
            continue;
        }
        void* handler_data = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, m->base, pc, const_cast<RUNTIME_FUNCTION*>(f), &ctx,
                         &handler_data, &establisher, nullptr);
    }
    return n;
}

u32 Unwind(CONTEXT ctx, std::array<u64, MaxFrames>& pcs, bool& unknown_module,
           u64 stack_low = 0, u64 stack_high = 0) {
    u32 n = 0;
    stack_probe = true;
    __try {
        n = UnwindFrames(ctx, pcs.data(), unknown_module, stack_low, stack_high);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                   : EXCEPTION_CONTINUE_SEARCH) {
        n = 0;
    }
    stack_probe = false;
    return n;
}

void Run(u32 hz, std::filesystem::path out_path, std::string session_id, Clock::time_point t0) {
    Common::SetCurrentThreadName("nhlport:CpSampler");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    RefreshModules();
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
    const LONGLONG period_100ns = std::max<LONGLONG>(1, 10'000'000LL / hz);

    std::unordered_map<std::string, u32> stack_ids;
    std::vector<std::string> stacks;
    std::unordered_map<u64, u32> counts; // (second << 24) | stack id
    u64 samples = 0, failed = 0, unknown = 0;
    double suspended_us = 0.0;
    auto last_refresh = Clock::now();
    std::array<u64, MaxFrames> pcs{};

    while (!stop.load(std::memory_order_relaxed)) {
        if (timer) {
            LARGE_INTEGER due;
            due.QuadPart = -period_100ns;
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, 1000);
        } else {
            Sleep(std::max<DWORD>(1, 1000 / hz));
        }
        const HANDLE h = target.load(std::memory_order_acquire);
        if (!h) {
            continue;
        }
        const auto now = Clock::now();
        if (now - last_refresh > std::chrono::seconds(10)) {
            RefreshModules(); // late-loaded driver modules
            last_refresh = now;
        }
        const auto before = Clock::now();
        if (SuspendThread(h) == static_cast<DWORD>(-1)) {
            ++failed;
            continue;
        }
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        u32 n = 0;
        bool unknown_module = false;
        if (GetThreadContext(h, &ctx)) {
            n = Unwind(ctx, pcs, unknown_module, target_stack_low.load(std::memory_order_relaxed),
                       target_stack_high.load(std::memory_order_relaxed));
        }
        ResumeThread(h);
        suspended_us +=
            std::chrono::duration<double, std::micro>(Clock::now() - before).count();
        if (n == 0) {
            ++failed;
            continue;
        }
        ++samples;
        unknown += unknown_module ? 1 : 0;
        std::string key(reinterpret_cast<const char*>(pcs.data()), n * sizeof(u64));
        auto [it, is_new] = stack_ids.try_emplace(std::move(key), u32(stacks.size()));
        if (is_new) {
            stacks.push_back(it->first);
        }
        const u64 second = static_cast<u64>(std::chrono::duration<double>(before - t0).count());
        ++counts[(second << 24) | it->second];
    }
    if (timer) {
        CloseHandle(timer);
    }
    RefreshModules();

    std::FILE* f = OpenFile(out_path);
    if (!f) {
        return;
    }
    std::fprintf(f,
                 "# nhl24 cp samples v1 session %s hz %u samples %llu failed %llu "
                 "unknown_module %llu suspended_us %.0f\n",
                 session_id.c_str(), hz, static_cast<unsigned long long>(samples),
                 static_cast<unsigned long long>(failed), static_cast<unsigned long long>(unknown),
                 suspended_us);
    for (const auto& m : modules) {
        std::fprintf(f, "module %llx %llx %s\n", static_cast<unsigned long long>(m.base),
                     static_cast<unsigned long long>(m.end - m.base), m.path.c_str());
    }
    for (size_t id = 0; id < stacks.size(); ++id) {
        std::fprintf(f, "stack %zu", id);
        const auto* p = reinterpret_cast<const u64*>(stacks[id].data());
        for (size_t i = 0; i < stacks[id].size() / sizeof(u64); ++i) {
            std::fprintf(f, " %llx", static_cast<unsigned long long>(p[i]));
        }
        std::fputc('\n', f);
    }
    for (const auto& [k, c] : counts) {
        std::fprintf(f, "count %llu %llu %u\n", static_cast<unsigned long long>(k >> 24),
                     static_cast<unsigned long long>(k & 0xffffff), c);
    }
    std::fclose(f);
}

/// NHLPORT_CP_SAMPLE_THREAD=hot: every second, point the sampler at the busiest thread that is
/// not an emulator service thread and log its CPU and kernel time.
void RetargetHot(State& s) {
    static const bool hot = [] {
        const char* v = std::getenv("NHLPORT_CP_SAMPLE_THREAD");
        return v && std::string_view{v} == "hot";
    }();
    static u32 current_tid = 0;
    static u64 last_kernel = 0;
    static double last_t = 0;
    if (!hot || !thread.joinable()) {
        return;
    }
    const ThreadSample* best = nullptr;
    for (const auto& t : s.thread_samples) {
        if (!t.alive || t.name.starts_with("shadPS4:") || t.name.starts_with("nhlport:") ||
            t.name.starts_with("SDL")) {
            continue;
        }
        if (!best || t.pct > best->pct) {
            best = &t;
        }
    }
    if (!best || best->pct < 50.0) {
        return;
    }
    const double now = Seconds(s);
    FILETIME created, exited, kernel, user;
    u64 kernel_100ns = 0;
    if (GetThreadTimes(best->handle, &created, &exited, &kernel, &user)) {
        kernel_100ns = (u64(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
    }
    if (best->tid != current_tid) {
        const HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                        THREAD_QUERY_INFORMATION,
                                    FALSE, best->tid);
        if (!h) {
            return;
        }
        target_stack_low.store(0, std::memory_order_relaxed);
        target_stack_high.store(0, std::memory_order_relaxed);
        target.store(h, std::memory_order_release);
        current_tid = best->tid;
        last_kernel = kernel_100ns;
        last_t = now;
        WriteStamped(s, "cp-sampler",
                     fmt::format("hot thread tid {} {} ({:.0f}% cpu)", best->tid, best->name,
                                 best->pct));
        return;
    }
    const double kernel_pct =
        now > last_t ? double(kernel_100ns - last_kernel) * 1e-5 / (now - last_t) : 0.0;
    WriteStamped(s, "cp-sampler",
                 fmt::format("hot thread tid {} {} {:.0f}% cpu, kernel {:.0f}%", best->tid,
                             best->name, best->pct, kernel_pct));
    last_kernel = kernel_100ns;
    last_t = now;
}

} // namespace CpSampler

// nhlport (NHLPORT_WS_WATCH=1): every page fault that adds a page to the working set (Windows
// working-set watch), bucketed by the eboot's GPU heaps (cloud Q12) and by who faulted.
namespace WsWatch {

struct Range {
    u64 base;
    u64 size;
    const char* name;
};
constexpr std::array Ranges{
    Range{0x10cf800000, 0xc00000, "SystemShared"},
    Range{0x10d2000000, 0x2000000, "VideoPrivate"},
    Range{0x10d4000000, 0x4800000, "VideoShared"},
    Range{0x10de000000, 0xae0000, "SharedVectorBuffer"},
    Range{0x10e0000000, 0x10000000, "Heap10e0"},
    Range{0x10f0000000, 0x10000000, "Rc2Heap"},
    Range{0x1100000000, 0x40000000, "TransientTexturePool"},
};
constexpr u64 GuestLimit = 0x10000000000;
constexpr size_t GuestOther = Ranges.size();
constexpr size_t Host = Ranges.size() + 1;
constexpr std::array<const char*, 3> PcKinds{"emulator", "guest", "other module"};

std::atomic<bool> stop{false};
std::thread thread;
std::atomic<bool (*)(u64)> classifier{nullptr};
std::atomic<const char*> classifier_name{""};

std::string RangeName(size_t index) {
    return index < Ranges.size() ? Ranges[index].name
                                 : (index == GuestOther ? "guest other" : "host");
}

void Run() {
    Common::SetCurrentThreadName("nhlport:WsWatch");
    const HANDLE process = GetCurrentProcess();
    if (!InitializeProcessForWsWatch(process)) {
        WriteLine(S(), fmt::format("# ws watch: InitializeProcessForWsWatch failed ({})",
                                   GetLastError()));
        return;
    }
    MODULEINFO exe{};
    GetModuleInformation(process, GetModuleHandleW(nullptr), &exe, sizeof(exe));
    const u64 exe_base = reinterpret_cast<u64>(exe.lpBaseOfDll);
    const u64 exe_end = exe_base + exe.SizeOfImage;

    std::vector<PSAPI_WS_WATCH_INFORMATION_EX> buffer(1 << 16);
    std::array<std::array<u64, PcKinds.size()>, Ranges.size() + 2> counts{};
    std::unordered_map<u64, u64> by_thread;
    std::unordered_map<HMODULE, u64> by_module;
    std::unordered_map<u64, u64> by_pc;
    std::unordered_map<u64, u64> by_va_bucket;
    std::unordered_map<u64, u64> video_shared_pcs;
    u64 lost = 0;
    u64 total = 0;
    u64 classified = 0;
    auto last_report = Clock::now();

    const auto report = [&](const char* when) {
        std::string line = fmt::format("# ws watch {}: {} faults, {} lost; {} {};", when, total,
                                       lost, classifier_name.load(), classified);
        for (size_t r = 0; r < counts.size(); ++r) {
            const u64 sum = counts[r][0] + counts[r][1] + counts[r][2];
            if (sum != 0) {
                line += fmt::format(" {} {} (emu {} guest {} mod {});", RangeName(r), sum,
                                    counts[r][0], counts[r][1], counts[r][2]);
            }
        }
        std::vector<std::pair<u64, u64>> threads{by_thread.begin(), by_thread.end()};
        std::ranges::sort(threads, std::greater{}, &std::pair<u64, u64>::second);
        line += " threads:";
        for (size_t i = 0; i < std::min<size_t>(threads.size(), 8); ++i) {
            std::string name = fmt::format("{}", threads[i].first);
            if (const HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE,
                                            static_cast<DWORD>(threads[i].first))) {
                PWSTR desc = nullptr;
                if (SUCCEEDED(GetThreadDescription(h, &desc)) && desc && *desc) {
                    name.clear();
                    for (const wchar_t* c = desc; *c; ++c) {
                        name.push_back(*c < 0x80 ? static_cast<char>(*c) : '?');
                    }
                }
                LocalFree(desc);
                CloseHandle(h);
            }
            line += fmt::format(" {} {};", name, threads[i].second);
        }
        std::vector<std::pair<HMODULE, u64>> modules{by_module.begin(), by_module.end()};
        std::ranges::sort(modules, std::greater{}, &std::pair<HMODULE, u64>::second);
        line += " modules:";
        for (size_t i = 0; i < std::min<size_t>(modules.size(), 6); ++i) {
            char path[MAX_PATH]{};
            GetModuleFileNameA(modules[i].first, path, MAX_PATH);
            line += fmt::format(" {} {};", std::filesystem::path{path}.filename().string(),
                                modules[i].second);
        }
        const auto top = [](const std::unordered_map<u64, u64>& map, size_t n) {
            std::vector<std::pair<u64, u64>> v{map.begin(), map.end()};
            std::ranges::sort(v, std::greater{}, &std::pair<u64, u64>::second);
            v.resize(std::min(v.size(), n));
            return v;
        };
        line += " pcs:";
        for (const auto [pc, n] : top(by_pc, 10)) {
            HMODULE module{};
            char path[MAX_PATH]{};
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCWSTR>(pc), &module)) {
                GetModuleFileNameA(module, path, MAX_PATH);
            }
            line += fmt::format(" {}+{:#x} {};", std::filesystem::path{path}.filename().string(),
                                pc - reinterpret_cast<u64>(module), n);
        }
        line += " VideoShared PCs outside the classifier:";
        for (const auto [pc, n] : top(video_shared_pcs, 16)) {
            line += fmt::format(" {:#x} {};", pc, n);
        }
        line += " va 16MB buckets:";
        for (const auto [bucket, n] : top(by_va_bucket, 12)) {
            line += fmt::format(" {:#x} {};", bucket << 24, n);
        }
        const HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        line += fmt::format(" (kernel32 Thread32Next +{:#x} CreateToolhelp32Snapshot +{:#x})",
                            reinterpret_cast<u64>(GetProcAddress(k32, "Thread32Next")) -
                                reinterpret_cast<u64>(k32),
                            reinterpret_cast<u64>(GetProcAddress(k32, "CreateToolhelp32Snapshot")) -
                                reinterpret_cast<u64>(k32));
        WriteLine(S(), line);
    };

    while (!stop.load(std::memory_order_relaxed)) {
        DWORD bytes = static_cast<DWORD>(buffer.size() * sizeof(buffer[0]));
        if (GetWsChangesEx(process, buffer.data(), &bytes)) {
            for (const auto& entry : buffer) {
                const u64 pc = reinterpret_cast<u64>(entry.BasicInfo.FaultingPc);
                if (pc == 0) {
                    break;
                }
                if (pc == 1) {
                    ++lost;
                    continue;
                }
                const u64 va = reinterpret_cast<u64>(entry.BasicInfo.FaultingVa);
                size_t range = va < GuestLimit ? GuestOther : Host;
                for (size_t r = 0; r < Ranges.size(); ++r) {
                    if (va - Ranges[r].base < Ranges[r].size) {
                        range = r;
                        break;
                    }
                }
                size_t kind = 1;
                if (pc >= exe_base && pc < exe_end) {
                    kind = 0;
                } else if (pc >= GuestLimit) {
                    kind = 2;
                    HMODULE module{};
                    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                           reinterpret_cast<LPCWSTR>(pc), &module)) {
                        ++by_module[module];
                    }
                }
                ++counts[range][kind];
                const auto classify = classifier.load(std::memory_order_relaxed);
                if (classify && classify(va)) {
                    ++classified;
                } else if (range == 2) {
                    ++video_shared_pcs[pc];
                }
                ++by_pc[pc];
                if (range == 2 || range >= GuestOther) {
                    ++by_va_bucket[va >> 24];
                }
                ++by_thread[entry.FaultingThreadId];
                ++total;
            }
        }
        if (Clock::now() - last_report >= std::chrono::seconds(10)) {
            last_report = Clock::now();
            report("running");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    report("final");
}

} // namespace WsWatch

void DumpStall(State& s, double stalled_s) {
    const auto path = Common::FS::GetUserPath(Common::FS::PathType::LogDir) /
                      "nhl24_stall.txt";
    std::FILE* f = _wfopen(path.c_str(), s.stall_dumps == 1 ? L"wb" : L"ab");
    if (!f) {
        return;
    }
    const bool cp_sampler = CpSampler::thread.joinable();
    if (!cp_sampler) {
        CpSampler::RefreshModules();
    }
    std::fprintf(f, "# stall %u at %.3f s: no frame presented for %.1f s\n", s.stall_dumps,
                 Seconds(s), stalled_s);
    {
        std::scoped_lock lk{s.stall_mutex};
        for (const auto& [id, reporter] : s.stall_reporters) {
            std::fprintf(f, "report %s\n", reporter().c_str());
        }
    }
    if (cp_sampler) {
        std::fprintf(f, "# no stacks: the command-thread sampler owns the module table\n");
        std::fclose(f);
        return;
    }
    for (const auto& m : CpSampler::modules) {
        std::fprintf(f, "module %llx %llx %s\n", static_cast<unsigned long long>(m.base),
                     static_cast<unsigned long long>(m.end - m.base), m.path.c_str());
    }
    const DWORD self = GetCurrentThreadId();
    std::array<u64, CpSampler::MaxFrames> pcs{};
    for (const auto& th : s.thread_samples) {
        if (!th.alive || th.generic_name || th.tid == self ||
            th.name.starts_with("nhlport:")) {
            continue;
        }
        const HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                        THREAD_QUERY_INFORMATION,
                                    FALSE, th.tid);
        if (!h) {
            continue;
        }
        u32 n = 0;
        bool unknown_module = false;
        if (SuspendThread(h) != static_cast<DWORD>(-1)) {
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (GetThreadContext(h, &ctx)) {
                n = CpSampler::Unwind(ctx, pcs, unknown_module);
            }
            ResumeThread(h);
        }
        CloseHandle(h);
        std::fprintf(f, "thread %u %s\nstack", th.tid, th.name.c_str());
        for (u32 i = 0; i < n; ++i) {
            std::fprintf(f, " %llx", static_cast<unsigned long long>(pcs[i]));
        }
        std::fputc('\n', f);
    }
    std::fclose(f);
    WriteStamped(s, "stall",
                 fmt::format("no frame presented for {:.1f} s; stacks in {}", stalled_s,
                             path.filename().string()));
}
#endif

void CheckStall(State& s) {
    if (!s.stall_watchdog) {
        return;
    }
    const s64 last = s.last_present_ns.load(std::memory_order_relaxed);
    if (last == 0) {
        return;
    }
    if (last != s.stall_seen_present_ns) {
        s.stall_seen_present_ns = last;
        s.stall_stage = 0;
        return;
    }
    const double stalled_s = double(NowNs() - last) * 1e-9;
    constexpr std::array<double, 2> Stages{1.5, 8.0};
    if (s.stall_stage >= Stages.size() || stalled_s < Stages[s.stall_stage] ||
        s.stall_dumps >= 16) {
        return;
    }
    ++s.stall_stage;
    ++s.stall_dumps;
#ifdef _WIN32
    DumpStall(s, stalled_s);
#else
    WriteStamped(s, "stall", fmt::format("no frame presented for {:.1f} s", stalled_s));
#endif
}

} // namespace

u32 AddStallReporter(std::function<std::string()> reporter) {
    State& s = S();
    std::scoped_lock lk{s.stall_mutex};
    const u32 id = ++s.next_stall_reporter;
    s.stall_reporters.emplace_back(id, std::move(reporter));
    return id;
}

void RemoveStallReporter(u32 id) {
    State& s = S();
    std::scoped_lock lk{s.stall_mutex};
    std::erase_if(s.stall_reporters, [id](const auto& r) { return r.first == id; });
}

namespace {
bool SampleThread(std::string_view name) {
    const char* v = std::getenv("NHLPORT_CP_SAMPLE_THREAD");
    return v && std::string_view{v} == name;
}

bool SampleBindThread() {
    return SampleThread("bind");
}

void SetSamplerTarget() {
#ifdef _WIN32
    ULONG_PTR low = 0;
    ULONG_PTR high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                          FALSE, GetCurrentThreadId());
    if (h) {
        CpSampler::target_stack_low.store(low, std::memory_order_relaxed);
        CpSampler::target_stack_high.store(high, std::memory_order_relaxed);
        if (HANDLE old = CpSampler::target.exchange(h, std::memory_order_acq_rel)) {
            CloseHandle(old);
        }
    }
#endif
}
} // namespace

void RegisterGpuCommandThread() {
    bind_check_thread = true;
    if (!SampleBindThread() && !SampleThread("rec")) {
        SetSamplerTarget();
    }
}

void RegisterBindThread() {
    if (SampleBindThread()) {
        SetSamplerTarget();
    }
}

void RegisterRecorderThread() {
    if (SampleThread("rec")) {
        SetSamplerTarget();
    }
}

void SetSessionInfo(std::string key, std::string value) {
    State& s = S();
    if (s.initialized.load(std::memory_order_acquire)) {
        WriteStamped(s, "info", fmt::format("{}: {}", key, value));
        return;
    }
    std::scoped_lock lk{s.info_mutex};
    s.pending_info.emplace_back(std::move(key), std::move(value));
}

void Init() {
    State& s = S();
    if (s.initialized.load(std::memory_order_acquire)) {
        return;
    }
    const auto env_on = [](const char* name, bool def) {
        const char* v = std::getenv(name);
        if (!v || !*v) {
            return def;
        }
        return !(v[0] == '0' || v[0] == 'n' || v[0] == 'N' || v[0] == 'f' || v[0] == 'F');
    };
    // Release builds run without the diagnostic log and the capture triggers; NHLPORT_DIAG=1
    // turns them on (nhl24_diag.log, frames CSV, captures/* triggers, F1 marker).
    if (!env_on("NHLPORT_DIAG", false)) {
        LOG_INFO(Config, "nhlport diagnostics off (set NHLPORT_DIAG=1 to enable)");
        return;
    }
    s.frames_csv = env_on("NHLPORT_DIAG_FRAMES", true);
    C::bind_ops_check.store(env_on("NHLPORT_BIND_OPS", false), std::memory_order_relaxed);
    C::draw_profile.enabled.store(env_on("NHLPORT_DIAG_DRAW_PHASES", false),
                                  std::memory_order_relaxed);
    if (const char* v = std::getenv("NHLPORT_DIAG_INTERVAL"); v && *v) {
        s.interval_s = std::clamp(std::atof(v), 1.0, 600.0);
    }
    const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir);
    // nhlport: every run starts fresh files. NHLPORT_DIAG_APPEND=1 stacks runs instead (every CSV
    // row starts with this run's session id, and the diag log gets a "# ===== session <id> ====="
    // line); NHLPORT_DIAG_STACK_MB caps each file before it is moved aside.
    const bool append = env_on("NHLPORT_DIAG_APPEND", false);
    u64 stack_mb = 1024;
    if (const char* v = std::getenv("NHLPORT_DIAG_STACK_MB"); v && *v) {
        stack_mb = std::clamp<u64>(std::strtoull(v, nullptr, 10), 16, 16384);
    }
    const u64 max_bytes = stack_mb << 20;
    s.session_id = SessionId();
    // A diag log from a build before stacking has no session marker and is moved aside.
    s.log = OpenStacked(dir / "nhl24_diag.log", {}, append, max_bytes, s.session_id,
                        "# ===== session ");
    if (!s.log) {
        LOG_ERROR(Config, "nhlport diag log: cannot open {}", (dir / "nhl24_diag.log").string());
        return;
    }
    // nhlport (TR P2-H): the gpu_exec_ms column exists only with NHLPORT_DIAG_GPU_TIMESTAMPS=1, so
    // the default CSV layout is unchanged.
    if (const char* v = std::getenv("NHLPORT_DIAG_GPU_TIMESTAMPS"); v && v[0] == '1') {
        s.gpu_exec_column = true;
    }
    // nhlport (CP60-10): in-run A/B arm period, cycle calibration and key-thread pinning
    // (NHLPORT_PIN_THREADS=1 uses cpu 2/4/6/8 for command, recorder, copy and bind threads;
    // NHLPORT_PIN_THREADS=c,r,w,b gives other logical CPUs, -1 leaves one unpinned).
    if (const char* v = std::getenv("NHLPORT_AB_PERIOD"); v && *v) {
        s.ab_period = u32(std::clamp<u64>(std::strtoull(v, nullptr, 10), 0, 100000));
    }
    s.cycles_per_ms = CalibrateCyclesPerMs();
    s.pin_cpu.fill(-1);
    if (const char* v = std::getenv("NHLPORT_PIN_THREADS"); v && *v && v[0] != '0') {
        std::array<s32, CycleSlots.size()> cpus{2, 4, 6, 8};
        if (std::string_view{v} != "1") {
            const char* p = v;
            for (auto& cpu : cpus) {
                char* end = nullptr;
                cpu = s32(std::strtol(p, &end, 10));
                if (end == p || *end != ',') {
                    break;
                }
                p = end + 1;
            }
        }
        for (size_t i = 0; i < CycleSlots.size(); ++i) {
            s.pin_cpu[CycleSlots[i]] = cpus[i] >= 0 && cpus[i] < 64 ? cpus[i] : -1;
        }
    }
    if (s.frames_csv) {
        const std::string header =
            std::string{"session,"} + FramesHeader + (s.gpu_exec_column ? ",gpu_exec_ms" : "");
        s.frames = OpenStacked(dir / "nhl24_frames.csv", header, append, max_bytes, s.session_id);
    }
    s.threads = OpenStacked(dir / "nhl24_threads.csv", "session,t_s,tid,name,cpu_pct", append,
                            max_bytes, s.session_id);
    s.t0 = Clock::now();
    s.worst.reserve(WorstFrames + 1);
    s.dts.reserve(1 << 16);
    s.prev_proc_100ns = ProcessCpu100ns();
    s.prev_page_faults = ProcessMemory().page_faults;

    {
        std::error_code size_ec;
        if (std::filesystem::file_size(dir / "nhl24_diag.log", size_ec) > 0 && !size_ec) {
            WriteLine(s, ""); // blank line between stacked sessions
        }
    }
    WriteLine(s, fmt::format("# ===== session {} =====", s.session_id));
    WriteLine(s, "# NHL24 PC diagnostic log");
    WriteLine(s, fmt::format("# session: {} (logs {}; analyse with tools/perf_report.py "
                             "--list-sessions / --session / --trend)",
                             s.session_id, append ? "stack across runs" : "fresh this run"));
    WriteLine(s, fmt::format("# started {} (t = 0.000 s); summaries every {:.0f} s; per-frame rows in "
                             "nhl24_frames.csv ({}); thread CPU in nhl24_threads.csv",
                             TimeString(), s.interval_s, s.frames_csv ? "on" : "off"));
    WriteLine(s, fmt::format("# host: {}", SystemSummary()));
    WriteLine(s, fmt::format("# thread cycles: {:.0f} per ms; A/B arm period {} frames; pinned cpus "
                             "command {} recorder {} copy {} bind {}",
                             s.cycles_per_ms, s.ab_period, s.pin_cpu[SlotGpu], s.pin_cpu[SlotRecorder],
                             s.pin_cpu[SlotCopy], s.pin_cpu[SlotBind]));
    {
        std::scoped_lock lk{s.info_mutex};
        for (const auto& [k, v] : s.pending_info) {
            WriteLine(s, fmt::format("# {}: {}", k, v));
        }
        s.pending_info.clear();
    }
    static const char* const env_names[] = {
        "NHLPORT_GPU_CLOCK",   "NHLPORT_READBACK_DRAIN", "NHLPORT_STREAMED",
        "NHLPORT_MIP_MEMO",    "NHLPORT_GPU_INVAL_SMALL", "NHLPORT_META_ERASE",
        "NHLPORT_WRITEDATA_FAULT", "NHLPORT_VTX_KILL",   "NHLPORT_DIAG_FRAMES",
        "NHLPORT_DIAG_INTERVAL", "NHLPORT_WARM_UPLOAD_STAGING", "NHLPORT_DIAG_DRAW_PHASES",
        "NHLPORT_DIAG_APPEND", "NHLPORT_DIAG_STACK_MB", "NHLPORT_CP_SAMPLE",
        "NHLPORT_CP_SAMPLE_HZ", "NHLPORT_CP_SAMPLE_THREAD", "NHLPORT_OPT_STREAM_UNTRACKED", "NHLPORT_OPT_TEX_INFO_MEMO", "NHLPORT_ASYNC_READBACK",
        "NHLPORT_READBACK_MERGE", "NHLPORT_OPT_SPEC_REUSE", "NHLPORT_OPT_PUSH_SKIP",
        "NHLPORT_T1_DRAIN_STATS", "NHLPORT_T1_TAIL_BINDS", "NHLPORT_T1_RECORDER",
        "NHLPORT_REDZONE_PARALLEL", "NHLPORT_REDZONE_DIGEST", "NHLPORT_REDZONE_CACHE", "NHLPORT_REDZONE_PATCH_CACHE", "NHLPORT_FAST_GUEST_MUTEX", "NHLPORT_PIPELINE_PER_KEY_WAIT", "NHLPORT_PIPELINE_WARMUP_THROTTLE_MS", "NHLPORT_PIPELINE_WARMUP_THREADS", "NHLPORT_PIPELINE_CACHE_PREFETCH", "NHLPORT_LOADING_INDICATOR",
        "NHLPORT_OPT_TEX_MEMO", "NHLPORT_OPT_TEX_MEMO_VERIFY", "NHLPORT_OPT_STREAM_COPY",
        "NHLPORT_OPT_STREAM_COPY_VERIFY", "NHLPORT_OPT_PROTECT_STATS",
        "NHLPORT_DIAG_GPU_TIMESTAMPS", "NHLPORT_OPT_REFRESH_SKIP", "NHLPORT_OPT_REFRESH_STATS",
        "NHLPORT_OPT_BARRIER_FAST", "NHLPORT_OPT_BARRIER_FAST_VERIFY", "NHLPORT_OPT_PIPE_REUSE",
        "NHLPORT_OPT_PIPE_REUSE_VERIFY", "NHLPORT_FLIP_ON_ARRIVAL", "NHLPORT_GUEST_COPY_WORKER",
        "NHLPORT_GUEST_COPY_WORKER_VERIFY", "NHLPORT_GUEST_COPY_UPLOADS",
        "NHLPORT_OPT_OBTAIN_MEMO", "NHLPORT_OPT_OBTAIN_MEMO_VERIFY", "NHLPORT_OPT_COPY_BATCH",
        "NHLPORT_AB_PERIOD", "NHLPORT_PIN_THREADS", "NHLPORT_DRAW_PACKET",
        "NHLPORT_DRAW_PACKET_VERIFY", "NHLPORT_BIND_OPS", "NHLPORT_BIND_THREAD",
        "NHLPORT_BIND_THREAD_VERIFY", "NHLPORT_BIND_THREAD_WAITS", "NHLPORT_BIND_THREAD_READS",
        "NHLPORT_T1_STREAM_OPS", "NHLPORT_STALL_WATCHDOG", "NHLPORT_T1_STREAM_COPIES", "NHLPORT_PROTECT_GAP_CAP", "NHLPORT_COPY_IDLE_SPIN",
        "NHLPORT_BIND_DEFER_FAST_PATHS", "NHLPORT_ASYNC_PIPELINE_WARMUP",
        "NHLPORT_DIAG_GAME_SETTINGS", "NHLPORT_GAME_SETTINGS_SET", "NHLPORT_GAME_SETTINGS_AB",
        "NHLPORT_GRAPHICS_HIGH",
        "NHLPORT_GAME_SETTINGS_FIXED", "NHLPORT_SHADOWS_ULTRA", "NHLPORT_DIAG_SETTINGS_WATCH",
    };
    std::string env_line;
    for (const char* name : env_names) {
        if (const char* v = std::getenv(name); v && *v) {
            env_line += fmt::format(" {}={}", name, v);
        }
    }
    WriteLine(s, fmt::format("# environment overrides:{}", env_line.empty() ? " none" : env_line));
    WriteLine(s, "# frame flags: S stutter (dt > 2.5x median or > 100 ms), C pipeline/shader compile, "
                 "W gpu stall > 2 ms, R scene resolution changed, X >= 20 images created, "
                 "I >= 50 invalidations, F >= 512 KB file reads, G gpu busy >= 90% of frame, "
                 "T gpu thread CPU >= 90% of frame (work or spinning), D draws dropped, P >= 200 page faults, "
                 "A no audio output for > 100 ms, Q flip backlog >= 3, M user marker");
    WriteLine(s, "");
    if (s.log) {
        std::fflush(s.log);
    }
    if (s.frames) {
        std::fflush(s.frames);
    }
    if (s.threads) {
        std::fflush(s.threads);
    }
    s.stall_watchdog = env_on("NHLPORT_STALL_WATCHDOG", true);
    s.initialized.store(true, std::memory_order_release);
    C::enabled.store(true, std::memory_order_release);
    s.sampler = std::thread(SamplerThread);
    s.gpu_poll = std::thread(GpuPollThread);
#ifdef _WIN32
    if (env_on("NHLPORT_CP_SAMPLE", false)) {
        u32 hz = 500;
        if (const char* v = std::getenv("NHLPORT_CP_SAMPLE_HZ"); v && *v) {
            hz = std::clamp<u32>(static_cast<u32>(std::strtoul(v, nullptr, 10)), 10, 2000);
        }
        const auto out = dir / fmt::format("nhl24_cp_samples-{}.txt", s.session_id);
        CpSampler::stop.store(false, std::memory_order_relaxed);
        CpSampler::thread = std::thread(CpSampler::Run, hz, out, s.session_id, s.t0);
        WriteLine(s, fmt::format("# cp sampler: {} Hz -> {}", hz, out.filename().string()));
    }
    if (env_on("NHLPORT_WS_WATCH", false)) {
        WsWatch::stop.store(false, std::memory_order_relaxed);
        WsWatch::thread = std::thread(WsWatch::Run);
    }
#endif
    LOG_INFO(Config, "nhlport diag log: {}", (dir / "nhl24_diag.log").string());
}

void Flush() {
    State& s = S();
    if (!s.initialized.load(std::memory_order_acquire)) {
        return;
    }
    FlushFrames(s);
    std::unique_lock lk{s.log_mutex, std::defer_lock};
    if (lk.try_lock_for(std::chrono::seconds(1))) {
        if (s.log) {
            std::fflush(s.log);
        }
    }
    if (s.threads) {
        std::fflush(s.threads);
    }
}

namespace {
// nhlport (TR P2-H): the timestamp reader slot lives outside State (a function-local static that
// is destroyed at exit before the presenter's schedulers): constinit atomics with trivial
// destructors, guarded by a spin flag, so ~Scheduler can unregister at any time.
constinit std::atomic<GpuTimestampReader> gpu_ts_fn{nullptr};
constinit std::atomic<void*> gpu_ts_ctx{nullptr};
constinit std::atomic<bool> gpu_ts_busy{false};
constinit std::atomic<bool> gpu_ts_closed{false};

/// Bounded: gives up after 200 ms (Shutdown on a crash path).
bool LockGpuTimestampSlot(bool bounded) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
    while (gpu_ts_busy.exchange(true, std::memory_order_acquire)) {
        if (bounded && std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

void UnlockGpuTimestampSlot() {
    gpu_ts_busy.store(false, std::memory_order_release);
}
} // namespace

bool SetGpuTimestampReader(GpuTimestampReader reader, void* ctx) {
    LockGpuTimestampSlot(false);
    const bool accepted = !reader || !gpu_ts_closed.load(std::memory_order_relaxed);
    if (accepted) {
        gpu_ts_fn.store(reader, std::memory_order_relaxed);
        gpu_ts_ctx.store(reader ? ctx : nullptr, std::memory_order_relaxed);
        C::gpu_exec_active.store(reader != nullptr, std::memory_order_release);
    }
    UnlockGpuTimestampSlot();
    return accepted;
}

void Shutdown(const char* reason) {
    State& s = S();
    if (!s.initialized.load(std::memory_order_acquire) || s.shutdown_done.exchange(true)) {
        return;
    }
    C::enabled.store(false, std::memory_order_release);
    // nhlport (TR P2-H): stop timestamp reads; bounded wait for a read in progress (crash paths).
    gpu_ts_closed.store(true, std::memory_order_relaxed);
    C::gpu_exec_active.store(false, std::memory_order_release);
    if (LockGpuTimestampSlot(true)) {
        gpu_ts_fn.store(nullptr, std::memory_order_relaxed);
        gpu_ts_ctx.store(nullptr, std::memory_order_relaxed);
        UnlockGpuTimestampSlot();
    }
#ifdef _WIN32
    if (CpSampler::thread.joinable()) {
        CpSampler::stop.store(true, std::memory_order_relaxed);
        CpSampler::thread.join();
    }
    if (WsWatch::thread.joinable()) {
        WsWatch::stop.store(true, std::memory_order_relaxed);
        WsWatch::thread.join();
    }
#endif
    s.gpu_poll_stop.store(true, std::memory_order_relaxed);
    if (s.gpu_poll.joinable()) {
        s.gpu_poll.join();
    }
    {
        std::unique_lock lk{s.sampler_mutex};
        s.sampler_stop = true;
        s.sampler_cv.notify_all();
        // Wait briefly for the sampler; on a crash path it may be stuck, so do not block forever.
        s.sampler_cv.wait_for(lk, std::chrono::seconds(3), [&] { return s.sampler_exited; });
    }
    if (s.sampler.joinable()) {
        if (s.sampler_exited) {
            s.sampler.join();
        } else {
            s.sampler.detach();
        }
    }
    FlushFrames(s);
    WriteFinalSummary(s, reason);
    std::unique_lock lk{s.log_mutex, std::defer_lock};
    const bool locked = lk.try_lock_for(std::chrono::seconds(2));
    if (s.log) {
        std::fflush(s.log);
        if (locked) {
            std::fclose(s.log);
            s.log = nullptr;
        }
    }
    if (s.frames) {
        std::fclose(s.frames);
        s.frames = nullptr;
    }
    if (s.threads) {
        std::fclose(s.threads);
        s.threads = nullptr;
    }
}

void RecordOwnedOutside(const std::source_location& loc) {
    C::bind_outside.fetch_add(1, std::memory_order_relaxed);
    static std::mutex mutex;
    static std::unordered_set<std::string> seen;
    std::string site = fmt::format("{}:{} {}", loc.file_name(), loc.line(), loc.function_name());
    {
        std::scoped_lock lk{mutex};
        if (!seen.insert(site).second) {
            return;
        }
    }
    Event("bind-ops", fmt::format("owned access outside a bind scope: {}", site));
}

void Event(const char* category, std::string message) {
    State& s = S();
    if (!C::enabled.load(std::memory_order_relaxed)) {
        return;
    }
    WriteStamped(s, category, message);
}

static void MarkFrame(std::string note, bool screenshot) {
    State& s = S();
    if (!C::enabled.load(std::memory_order_relaxed)) {
        return;
    }
    u64 frame = 0;
    {
        std::scoped_lock lk{s.frame_mutex};
        frame = s.frame_no;
        s.markers.push_back(MarkerRec{Seconds(s), frame,
                                   VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), note});
        ++s.marker_count;
    }
    s.marker_flag.store(1, std::memory_order_relaxed);
    if (screenshot) {
        s.marker_shots.fetch_add(1, std::memory_order_relaxed);
    }
    WriteStamped(s, "marker",
                 fmt::format("#{} at frame {} (gpu frame {}): {}", s.marker_count, frame,
                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), note));
}

void SetFaultClassifier(const char* name, bool (*classify)(u64 va)) {
#ifdef _WIN32
    WsWatch::classifier_name.store(name, std::memory_order_relaxed);
    WsWatch::classifier.store(classify, std::memory_order_relaxed);
#endif
}

void Marker(std::string note) {
    MarkFrame(std::move(note), true);
}

static const std::vector<u64>& CaptureDispatchHashes() {
    static const std::vector<u64> hashes = [] {
        std::vector<u64> v;
        if (const char* e = std::getenv("NHLPORT_DIAG_F1_CS"); e && *e) {
            std::string list{e};
            size_t pos = 0;
            while (pos <= list.size()) {
                const size_t comma = list.find(',', pos);
                const std::string item = list.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
                if (!item.empty()) {
                    v.push_back(std::strtoull(item.c_str(), nullptr, 16));
                }
                if (comma == std::string::npos) {
                    break;
                }
                pos = comma + 1;
            }
        } else {
            v = {0x2c569595ull, 0x5bb1bf02ull};
        }
        return v;
    }();
    return hashes;
}

bool CaptureMatchesDispatch(u64 pgm_hash) {
    if (VideoCore::Perf::dump_cs_pending.load(std::memory_order_relaxed) == 0) {
        return false;
    }
    const auto& hashes = CaptureDispatchHashes();
    return std::find(hashes.begin(), hashes.end(), pgm_hash) != hashes.end();
}

void ArmCapture(std::string note) {
    State& s = S();
    if (!C::enabled.load(std::memory_order_relaxed)) {
        return;
    }
    if (const char* mode = std::getenv("NHLPORT_DIAG_MARKER_ONLY");
        mode && std::string_view(mode) == "1") {
        MarkFrame(std::move(note), false);
        return;
    }
    Marker(std::move(note));
    VideoCore::Perf::trace_request.store(3, std::memory_order_relaxed);
    if (!CaptureDispatchHashes().empty()) {
        VideoCore::Perf::dump_cs_pending.store(1, std::memory_order_relaxed);
    }
    std::string list;
    for (const u64 h : CaptureDispatchHashes()) {
        list += fmt::format("{}{:#x}", list.empty() ? "" : ",", h);
    }
    WriteStamped(s, "capture",
                 fmt::format("draw log 3 frames + images of cs [{}] (gpu frame {})", list,
                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed)));
}

bool ConsumeMarkerScreenshot() {
    State& s = S();
    u32 n = s.marker_shots.load(std::memory_order_relaxed);
    while (n > 0) {
        if (s.marker_shots.compare_exchange_weak(n, n - 1, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

void OnGpuFrameBoundary() {
    State& s = S();
    if (!C::enabled.load(std::memory_order_relaxed)) {
        return;
    }
    const u64 scene = s.largest_depth ? s.largest_depth : s.largest_any;
    s.scene_packed.store(scene, std::memory_order_relaxed);
    s.rt_sizes.store(s.rp_count, std::memory_order_relaxed);
    s.rp_last_frame.store(s.rp_in_frame, std::memory_order_relaxed);
    if (scene != 0) {
        std::scoped_lock lk{s.res_mutex};
        ++s.res_hist[scene];
    }
    s.rp_count = 0;
    s.rp_in_frame = 0;
    s.largest_depth = 0;
    s.largest_any = 0;
}

void NoteRenderPass(u32 width, u32 height, bool has_depth) {
    if (!C::enabled.load(std::memory_order_relaxed)) {
        return;
    }
    State& s = S();
    C::render_passes.fetch_add(1, std::memory_order_relaxed);
    ++s.rp_in_frame;
    const u64 packed = (u64(width) << 32) | height;
    const u64 area = u64(width) * height;
    if (has_depth && area > (u64(s.largest_depth >> 32) * u32(s.largest_depth))) {
        s.largest_depth = packed;
    }
    if (area > (u64(s.largest_any >> 32) * u32(s.largest_any))) {
        s.largest_any = packed;
    }
    for (u32 i = 0; i < s.rp_count; ++i) {
        if (s.rp_sizes[i] == packed) {
            return;
        }
    }
    if (s.rp_count < s.rp_sizes.size()) {
        s.rp_sizes[s.rp_count++] = packed;
    }
}

void NoteComputeShortcut(const char* kind, u64 shader_hash, u64 target, std::string details) {
    State& s = S();
    if (!C::enabled.load(std::memory_order_relaxed)) {
        return;
    }
    bool first = false;
    u64 count = 0;
    {
        std::scoped_lock lk{s.shortcut_mutex};
        auto [it, is_new] =
            s.shortcuts.try_emplace(fmt::format("{} {:#x} {:#x}", kind, shader_hash, target));
        ShortcutRec& rec = it->second;
        if (is_new) {
            rec.kind = kind;
            rec.hash = shader_hash;
            rec.details = details;
            first = true;
        }
        count = ++rec.count;
    }
    if (first) {
        WriteStamped(s, "compute-shortcut",
                     fmt::format("{} cs {:#x} (gpu frame {}): {}", kind, shader_hash,
                                 VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                 details));
    }
    (void)count;
}

void NotePipelineCompile(bool compute, u64 hash, double ms) {
    C::pipeline_compiles.fetch_add(1, std::memory_order_relaxed);
    C::pipeline_compile_ns.fetch_add(u64(ms * 1e6), std::memory_order_relaxed);
    State& s = S();
    if (!C::enabled.load(std::memory_order_relaxed)) {
        return;
    }
    WriteStamped(s, "compile",
                 fmt::format("{} pipeline {:#x} {:.1f} ms (gpu frame {})",
                             compute ? "compute" : "graphics", hash, ms,
                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed)));
}

void NoteShaderCompile(std::string_view stage, u64 hash, double ms, bool permutation) {
    C::shader_compiles.fetch_add(1, std::memory_order_relaxed);
    C::shader_compile_ns.fetch_add(u64(ms * 1e6), std::memory_order_relaxed);
    State& s = S();
    if (!C::enabled.load(std::memory_order_relaxed)) {
        return;
    }
    WriteStamped(s, "compile",
                 fmt::format("{} shader {:#x}{} {:.1f} ms", stage, hash,
                             permutation ? " (permutation)" : "", ms));
}

void NoteLog(std::string_view log_class, int level, const char* file, int line, const char* func,
             std::string_view message) {
    State& s = S();
    if (!C::enabled.load(std::memory_order_relaxed)) {
        return;
    }
    // Warnings and errors from everywhere; renderer info lines too (they describe cache events).
    if (level < 3 && !(level == 2 && log_class.starts_with("Render"))) {
        return;
    }
    const u64 key = reinterpret_cast<u64>(file) ^ (u64(u32(line)) << 40);
    std::scoped_lock lk{s.sites_mutex};
    auto [it, is_new] = s.sites.try_emplace(key);
    LogSite& site = it->second;
    if (is_new) {
        site.cls = std::string(log_class);
        site.level = level;
        const std::string_view path{file};
        const auto slash = path.find_last_of("/\\");
        site.file = std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
        site.line = line;
        site.func = func ? func : "";
        site.first = std::string(message.substr(0, 200));
    }
    ++site.count;
    if (site.count <= 1 || (site.count & 15) == 0) {
        site.last = std::string(message.substr(0, 200));
    }
}

void OnGpuSubmit(u64 tick) {
    C::vk_submits.fetch_add(1, std::memory_order_relaxed);
    State& s = S();
    if (!C::enabled.load(std::memory_order_relaxed)) {
        return;
    }
    s.submit_ns[tick % TimelineRing].store(NowNs(), std::memory_order_relaxed);
}

void OnGpuComplete(u64 from_tick, u64 to_tick) {
    State& s = S();
    if (!C::enabled.load(std::memory_order_relaxed) || to_tick <= from_tick) {
        return;
    }
    if (to_tick - from_tick > TimelineRing) {
        from_tick = to_tick - TimelineRing;
    }
    const s64 now = NowNs();
    std::unique_lock lk{s.tl_mutex};
    for (u64 t = from_tick + 1; t <= to_tick; ++t) {
        const s64 submit = s.submit_ns[t % TimelineRing].exchange(0, std::memory_order_relaxed);
        if (submit == 0 || submit > now) {
            continue;
        }
        const u64 lat = u64(now - submit);
        C::gpu_lat_ns.fetch_add(lat, std::memory_order_relaxed);
        C::gpu_lat_count.fetch_add(1, std::memory_order_relaxed);
        u64 cur_max = C::gpu_lat_max_ns.load(std::memory_order_relaxed);
        while (lat > cur_max &&
               !C::gpu_lat_max_ns.compare_exchange_weak(cur_max, lat, std::memory_order_relaxed)) {
        }
        const s64 busy_from = std::max(submit, s.last_complete_ns);
        if (now > busy_from) {
            C::gpu_busy_ns.fetch_add(u64(now - busy_from), std::memory_order_relaxed);
        }
        s.last_complete_ns = now;
    }
    lk.unlock();
    // nhlport (TR P2-H): read the GPU timestamps of the completed ticks (no wait).
    if (C::gpu_exec_active.load(std::memory_order_acquire) &&
        LockGpuTimestampSlot(false)) {
        if (const auto fn = gpu_ts_fn.load(std::memory_order_relaxed)) {
            fn(gpu_ts_ctx.load(std::memory_order_relaxed), to_tick);
        }
        UnlockGpuTimestampSlot();
    }
}

void SetVramProbe(VramProbe probe) {
    State& s = S();
    std::scoped_lock lk{s.probe_mutex};
    s.vram_probe = std::move(probe);
}

void SetGuestMemProbe(GuestMemProbe probe) {
    State& s = S();
    std::scoped_lock lk{s.probe_mutex};
    s.guest_probe = std::move(probe);
}

void SetWindowProbe(WindowProbe probe) {
    State& s = S();
    std::scoped_lock lk{s.probe_mutex};
    s.window_probe = std::move(probe);
}

void SetHostCacheProbe(HostCacheProbe probe) {
    State& s = S();
    std::scoped_lock lk{s.probe_mutex};
    s.host_cache_probe = std::move(probe);
}

void SetGpuRefreshProbe(GpuRefreshProbe probe) {
    State& s = S();
    std::scoped_lock lk{s.probe_mutex};
    s.gpu_refresh_probe = std::move(probe);
}

void ApplyGameSettingsOverrides() {
#ifdef _WIN32
    static u64 frame_no = 0;
    GameSettings::ApplyWithoutDiag(S(), frame_no++);
#endif
}

void OnFramePresented(double dt_ms, u32 vo_width, u32 vo_height, u32 flip_pending,
                      u64 flip_count) {
    State& s = S();
    if (!C::enabled.load(std::memory_order_relaxed)) {
        return;
    }
    s.last_present_ns.store(NowNs(), std::memory_order_relaxed);
    const Counters cur = Snapshot();
    const u64 proc_100ns = ProcessCpu100ns();
    const ProcMem pm = ProcessMemory();
    double key_ms[SlotCount];
    double key_cycle_ms[SlotCount];
    SampleKeyThreads(s, key_ms, key_cycle_ms);
    const u32 arm = C::ab_arm.load(std::memory_order_relaxed);
    if (!s.have_prev_frame || dt_ms < 0) {
        s.prev_frame = cur;
        s.prev_summary = cur;
        s.have_prev_frame = true;
        s.prev_proc_100ns = proc_100ns;
        s.prev_page_faults = pm.page_faults;
        return;
    }
    const Counters p = s.prev_frame; // copy: prev_frame is overwritten below
    const auto d = [&](u64 Counters::*m) { return cur.*m - p.*m; };

    const double t_s = Seconds(s);
    const double pipe_ms = double(d(&Counters::pipe_ns)) / 1e6;
    const double shader_ms = double(d(&Counters::shader_ns)) / 1e6;
    const double stall_ms = double(d(&Counters::stall_ns)) / 1e6;
    const double rb_wait_ms = double(d(&Counters::rb_wait_ns)) / 1e6;
    const u64 lat_count = d(&Counters::lat_count);
    const double lat_ms = lat_count ? double(d(&Counters::lat_ns)) / double(lat_count) / 1e6 : 0.0;
    const double lat_max_ms =
        double(C::gpu_lat_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6;
    const double busy_ms = double(d(&Counters::busy_ns)) / 1e6;
    const u64 inval = d(&Counters::cpu_inval) + d(&Counters::cp_inval) + d(&Counters::gpu_inval);
    const u64 file_kb = d(&Counters::file_bytes) >> 10;
    const double audio_wait_ms = double(d(&Counters::audio_wait_ns)) / 1e6;
    const double cpu_ms = proc_100ns > s.prev_proc_100ns ? double(proc_100ns - s.prev_proc_100ns) / 1e4 : 0.0;
    const u64 pf_delta = pm.page_faults > s.prev_page_faults ? pm.page_faults - s.prev_page_faults : 0;
    const u64 scene = s.scene_packed.load(std::memory_order_relaxed);
    const u32 scene_w = u32(scene >> 32), scene_h = u32(scene & 0xffffffffu);
    const u32 rt_sizes = s.rt_sizes.load(std::memory_order_relaxed);
    const u32 rp = s.rp_last_frame.load(std::memory_order_relaxed);
    const u64 skipped = d(&Counters::skip_nopipe) + d(&Counters::skip_bind);
    u32 win_w = 0, win_h = 0;
    {
        WindowProbe probe;
        {
            std::scoped_lock lk{s.probe_mutex};
            probe = s.window_probe;
        }
        if (probe) {
            std::tie(win_w, win_h) = probe();
        }
    }
    const bool marker = s.marker_flag.exchange(0, std::memory_order_relaxed) != 0;

    s.prev_frame = cur;
    s.prev_proc_100ns = proc_100ns;
    s.prev_page_faults = pm.page_faults;

    u64 frame_no;
    bool scene_changed = false;
    bool stutter = false;
    bool report_stutter = false;
    bool report_drop = false;
    float median;
    {
        std::scoped_lock lk{s.frame_mutex};
        frame_no = ++s.frame_no;
        s.dts.push_back(float(dt_ms));
        s.recent[s.recent_pos++ % RecentFrames] = float(dt_ms);
        if (s.recent_pos % 30 == 0) {
            std::array<float, RecentFrames> tmp = s.recent;
            const size_t n = std::min<size_t>(s.recent_pos, RecentFrames);
            std::nth_element(tmp.begin(), tmp.begin() + n / 2, tmp.begin() + n);
            s.median_ms = tmp[n / 2];
        }
        median = s.median_ms;
        stutter = dt_ms > 100.0 || (dt_ms > 25.0 && dt_ms > 2.5 * median);
        if (stutter) {
            ++s.stutters_in_window;
            report_stutter = s.stutter_events_in_window++ < 40;
        }
        scene_changed = scene != s.last_scene;
        if (scene_changed) {
            const u64 old = s.last_scene;
            s.last_scene = scene;
            WriteStamped(s, "resolution",
                         fmt::format("scene {} -> {} (frame {}, gpu frame {}, {} render target sizes)",
                                     old ? Dim(old) : "none", scene ? Dim(scene) : "none", frame_no,
                                     cur.gpu_frame, rt_sizes));
        }
        const u64 window = (u64(win_w) << 32) | win_h;
        if (window != s.last_window) {
            s.last_window = window;
            WriteStamped(s, "window", fmt::format("window {}x{}, video out {}x{}", win_w, win_h,
                                                  vo_width, vo_height));
        }
        if (skipped) {
            const auto now = Clock::now();
            if (now - s.last_drop_event > std::chrono::seconds(5)) {
                s.last_drop_event = now;
                report_drop = true;
            }
        }
    }

    char flags[16];
    u32 nf = 0;
    const auto flag = [&](char c) {
        if (nf < sizeof(flags) - 1) {
            flags[nf++] = c;
        }
    };
    if (stutter) flag('S');
    if (d(&Counters::pipes) || d(&Counters::shaders)) flag('C');
    if (stall_ms > 2.0) flag('W');
    if (scene_changed) flag('R');
    if (d(&Counters::img_new) >= 20) flag('X');
    if (inval >= 50) flag('I');
    if (file_kb >= 512) flag('F');
    if (busy_ms >= 0.9 * dt_ms) flag('G');
    if (key_ms[SlotGpu] >= 0.9 * dt_ms) flag('T');
    if (skipped) flag('D');
    if (pf_delta >= 200) flag('P');
    if (d(&Counters::audio_out) > 0) {
        s.last_audio_t = t_s;
        s.audio_started = true;
    }
    if (s.audio_started && t_s - s.last_audio_t > 0.1) flag('A');
    if (flip_pending >= 3) flag('Q');
    if (marker) flag('M');
    flags[nf] = '\0';

    if (s.frames_csv) {
        std::string row;
        row.reserve(420);
        row += s.session_id;
        row += ',';
        fmt::format_to(std::back_inserter(row),
                       "{},{:.3f},{:.2f},{},{},{},{},{},{},{},{},{:.2f},{},{:.2f},{},{:.2f},{},{},{:.2f},{},"
                       "{},{},{:.2f},{:.2f},{:.2f},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},"
                       "{},{},{},{},{},{},{},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{},{},{},"
                       "{},{},{},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f}",
                       frame_no, t_s, dt_ms, cur.gpu_frame, d(&Counters::gfx_submits),
                       d(&Counters::asc_submits), d(&Counters::draws), d(&Counters::dispatches),
                       d(&Counters::skip_nopipe), d(&Counters::skip_bind), d(&Counters::pipes), pipe_ms,
                       d(&Counters::shaders), shader_ms, d(&Counters::gpu_waits), stall_ms,
                       d(&Counters::readbacks), d(&Counters::rb_bytes) >> 10, rb_wait_ms,
                       d(&Counters::rb_cpu_w), d(&Counters::rb_cpu_r), d(&Counters::vk_submits), lat_ms,
                       lat_max_ms, busy_ms, d(&Counters::img_new), d(&Counters::img_freed),
                       VideoCore::Perf::tc_images.load(std::memory_order_relaxed), d(&Counters::tc_expand),
                       d(&Counters::tc_depth), d(&Counters::tc_overlap), d(&Counters::tc_incompat),
                       d(&Counters::cpu_inval), d(&Counters::cp_inval), d(&Counters::gpu_inval),
                       d(&Counters::refresh), d(&Counters::refresh_bytes) >> 10, d(&Counters::streamed),
                       d(&Counters::snapshots), scene_w, scene_h, rt_sizes, rp, vo_width, vo_height,
                       win_w, win_h, flip_pending, d(&Counters::file_reads), file_kb,
                       d(&Counters::audio_out), audio_wait_ms, cpu_ms, key_ms[SlotGpu],
                       key_ms[SlotPresent], key_ms[SlotSim], key_ms[SlotRender], key_ms[SlotJobs],
                       pf_delta, d(&Counters::cs_meta_clear), d(&Counters::cs_image_copy),
                       d(&Counters::cs_image_clear), d(&Counters::cs_hle), flags,
                       double(d(&Counters::expand_alloc_ns)) / 1e6,
                       double(d(&Counters::expand_buffer_ns)) / 1e6,
                       double(d(&Counters::expand_detile_ns)) / 1e6,
                       double(d(&Counters::expand_upload_ns)) / 1e6,
                       double(d(&Counters::expand_copy_ns)) / 1e6);
        fmt::format_to(std::back_inserter(row), ",{:.3f},{:.3f},{:.3f},{:.3f}",
                       double(d(&Counters::image_alloc_ns)) / 1e6,
                       double(d(&Counters::refresh_buffer_ns)) / 1e6,
                       double(d(&Counters::refresh_detile_ns)) / 1e6,
                       double(d(&Counters::refresh_upload_ns)) / 1e6);
        const auto append_source = [&](const ImageBufferSample Counters::* source) {
            const auto& before = p.*source;
            const auto& after = cur.*source;
            fmt::format_to(std::back_inserter(row), ",{:.3f},{:.3f},{:.3f},{:.3f}",
                           double(after.staging_ns - before.staging_ns) / 1e6,
                           double(after.guest_copy_ns - before.guest_copy_ns) / 1e6,
                           double(after.flush_ns - before.flush_ns) / 1e6,
                           double(after.sync_ns - before.sync_ns) / 1e6);
        };
        append_source(&Counters::expand_source);
        append_source(&Counters::refresh_source);
        fmt::format_to(std::back_inserter(row), ",{:.3f},{:.3f},{:.3f},{},{},{},{},{:.3f}",
                       double(d(&Counters::image_construct_ns)) / 1e6,
                       double(d(&Counters::expand_construct_ns)) / 1e6,
                       double(d(&Counters::vma_image_create_ns)) / 1e6,
                       d(&Counters::staging_new_bytes), d(&Counters::staging_reused_bytes),
                       C::staging_retained_bytes.load(std::memory_order_relaxed),
                       d(&Counters::vk_rendering_begins),
                       double(d(&Counters::draw_phase_total_ns)) / 1e6);
        for (size_t i = 0; i < cur.draw_phase_ns.size(); ++i) {
            fmt::format_to(std::back_inserter(row), ",{:.3f}",
                           double(cur.draw_phase_ns[i] - p.draw_phase_ns[i]) / 1e6);
        }
        for (size_t i = 0; i < cur.bind_phase_ns.size(); ++i) {
            fmt::format_to(std::back_inserter(row), ",{:.3f}",
                           double(cur.bind_phase_ns[i] - p.bind_phase_ns[i]) / 1e6);
        }
        fmt::format_to(std::back_inserter(row), ",{},{},{}", d(&Counters::bound_buffers),
                       d(&Counters::bound_textures), d(&Counters::stream_copy_bytes) >> 10);
        for (size_t i = 0; i < cur.buffer_step_ns.size(); ++i) {
            fmt::format_to(std::back_inserter(row), ",{:.3f}",
                           double(cur.buffer_step_ns[i] - p.buffer_step_ns[i]) / 1e6);
        }
        fmt::format_to(std::back_inserter(row), ",{},{},{}", d(&Counters::stream_buffers),
                       d(&Counters::cached_buffers), d(&Counters::written_buffers));
        fmt::format_to(std::back_inserter(row), ",{}", arm);
        for (const KeySlot slot : CycleSlots) {
            fmt::format_to(std::back_inserter(row), ",{:.3f}", key_cycle_ms[slot]);
        }
        const double tsc_ms = s.cycles_per_ms > 0 ? s.cycles_per_ms : 1.0;
        fmt::format_to(
            std::back_inserter(row), ",{:.3f},{:.3f}",
            double(C::packet_resolve_tsc.exchange(0, std::memory_order_relaxed)) / tsc_ms,
            double(C::packet_draw_tsc.exchange(0, std::memory_order_relaxed)) / tsc_ms);
        fmt::format_to(std::back_inserter(row), ",{},{},{},{},{}",
                       C::bind_ops.exchange(0, std::memory_order_relaxed),
                       C::bind_drains.exchange(0, std::memory_order_relaxed),
                       C::bind_drains_blocked.exchange(0, std::memory_order_relaxed),
                       C::bind_outside.exchange(0, std::memory_order_relaxed),
                       C::bind_guest_writes.exchange(0, std::memory_order_relaxed));
        fmt::format_to(std::back_inserter(row), ",{},{:.3f},{},{:.3f},{:.3f},{}",
                       C::bt_items.exchange(0, std::memory_order_relaxed),
                       double(C::bt_busy_tsc.exchange(0, std::memory_order_relaxed)) / tsc_ms,
                       C::bt_drains.exchange(0, std::memory_order_relaxed),
                       double(C::bt_drain_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
                       double(C::bt_full_ns.exchange(0, std::memory_order_relaxed)) / 1e6,
                       C::bt_hazards.exchange(0, std::memory_order_relaxed));
        fmt::format_to(std::back_inserter(row), ",{},{},{},{},{},{},{}",
                       C::bt_drain_wait.exchange(0, std::memory_order_relaxed),
                       C::bt_drain_submit.exchange(0, std::memory_order_relaxed),
                       C::bt_drain_read.exchange(0, std::memory_order_relaxed),
                       C::bt_fwd.exchange(0, std::memory_order_relaxed),
                       C::bt_fwd_pending.exchange(0, std::memory_order_relaxed),
                       C::bt_fwd_bad.exchange(0, std::memory_order_relaxed),
                       C::bt_ib_bad.exchange(0, std::memory_order_relaxed));
        fmt::format_to(std::back_inserter(row), ",{:.3f}",
                       double(C::refresh_image_ns.exchange(0, std::memory_order_relaxed)) / 1e6);
        if (s.gpu_exec_column) {
            fmt::format_to(std::back_inserter(row), ",{:.3f}",
                           double(d(&Counters::gpu_exec_ns)) / 1e6);
        }
        row += '\n';
        std::scoped_lock lk{s.frame_mutex};
        s.frames_buf += row;
    }

    if (s.ab_period != 0 && frame_no % s.ab_period == 0) {
        C::ab_arm.store(arm ^ 1u, std::memory_order_relaxed);
    }
#ifdef _WIN32
    GameSettings::Apply(s, frame_no);
#endif

    // Worst-frame list and stutter events.
    FrameRec rec{};
    rec.frame = frame_no;
    rec.t_s = t_s;
    rec.dt_ms = dt_ms;
    rec.pipe_ms = pipe_ms + shader_ms;
    rec.stall_ms = stall_ms;
    rec.rb_wait_ms = rb_wait_ms;
    rec.gpu_busy_ms = busy_ms;
    rec.gpu_thr_ms = key_ms[SlotGpu];
    rec.jobs_ms = key_ms[SlotJobs];
    rec.pipes = u32(d(&Counters::pipes) + d(&Counters::shaders));
    rec.readbacks = u32(d(&Counters::readbacks));
    rec.img_new = u32(d(&Counters::img_new));
    rec.inval = u32(inval);
    rec.file_kb = u32(file_kb);
    rec.scene_w = scene_w;
    rec.scene_h = scene_h;
    std::memcpy(rec.flags, flags, sizeof(rec.flags));
    {
        std::scoped_lock lk{s.frame_mutex};
        if (s.worst.size() < WorstFrames) {
            s.worst.push_back(rec);
        } else {
            auto min_it = std::min_element(s.worst.begin(), s.worst.end(),
                                           [](const FrameRec& a, const FrameRec& b) {
                                               return a.dt_ms < b.dt_ms;
                                           });
            if (min_it->dt_ms < dt_ms) {
                *min_it = rec;
            }
        }
    }
    if (report_stutter) {
        WriteStamped(s, "stutter",
                     fmt::format("frame {} {:.1f} ms (median {:.1f}): compiles {} ({:.1f} ms), gpu stall "
                                 "{:.1f} ms ({} waits), readbacks {} ({} KB, wait {:.1f} ms), images +{} "
                                 "-{}, inval cpu {} cp {} gpu {}, uploads {} ({} KB), file {} KB, audio "
                                 "wait {:.1f} ms, gpu busy {:.1f} ms lat {:.1f}/{:.1f} ms, cpu {:.1f} ms "
                                 "(gpu thread {:.1f}, present {:.1f}, sim {:.1f}, render {:.1f}, jobs "
                                 "{:.1f}), page faults {}, flip pending {}, scene {}, flags {}",
                                 frame_no, dt_ms, median, rec.pipes, rec.pipe_ms, stall_ms,
                                 d(&Counters::gpu_waits), rec.readbacks, d(&Counters::rb_bytes) >> 10,
                                 rb_wait_ms, rec.img_new, d(&Counters::img_freed),
                                 d(&Counters::cpu_inval), d(&Counters::cp_inval),
                                 d(&Counters::gpu_inval), d(&Counters::refresh),
                                 d(&Counters::refresh_bytes) >> 10, file_kb, audio_wait_ms, busy_ms,
                                 lat_ms, lat_max_ms, cpu_ms, key_ms[SlotGpu], key_ms[SlotPresent],
                                 key_ms[SlotSim], key_ms[SlotRender], key_ms[SlotJobs], pf_delta,
                                 flip_pending, Dim(scene), flags));
    }
    if (report_drop) {
        WriteStamped(s, "glitch",
                     fmt::format("draws dropped in frame {}: no-pipeline {} bind-fail {} (of {} draws + "
                                 "{} dispatches); such frames are missing geometry or effects",
                                 frame_no, d(&Counters::skip_nopipe), d(&Counters::skip_bind),
                                 d(&Counters::draws), d(&Counters::dispatches)));
    }
    if (marker) {
        WriteStamped(s, "marker",
                     fmt::format("frame {} after marker: {:.1f} ms, scene {}, flags {}", frame_no,
                                 dt_ms, Dim(scene), flags));
    }
    (void)flip_count;
}

} // namespace Diag

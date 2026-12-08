// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <vector>
#include <unordered_map>
#include <string>
#include <array>
#include <atomic>
#include "common/assert.h"
#include "common/debug.h"
#include "common/thread.h"
#include "imgui/renderer/texture_manager.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <thread>
#include "common/diag_log.h"
#include "video_core/perf_counters.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "common/logging/log.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

std::mutex Scheduler::submit_mutex;

// nhlport (TR P2-H): two timestamp queries per tick (top of the first command buffer, bottom of
// the last one), in a ring indexed by tick. The recording side runs on the thread that owns the
// command buffer; the reading side runs under Diag's reader mutex.
struct Scheduler::GpuTimestamps {
    static constexpr u64 Ring = 1024;
    static constexpr u64 RetryTicks = 8;

    vk::Device device;
    vk::QueryPool pool;
    double period_ns = 1.0;
    u64 mask = ~0ULL;
    u64 open_tick = 0;
    std::array<std::atomic<u64>, Ring> tags{};

    u64 read_tick = 0;
    bool have_prev = false;
    u64 prev_raw = 0;
    u64 prev_ext = 0;
    u64 last_end = 0;
    double frac_ns = 0.0;

    u64 Extend(u64 raw) {
        raw &= mask;
        if (!have_prev) {
            have_prev = true;
            prev_raw = raw;
            prev_ext = raw;
            return raw;
        }
        const u64 forward = (raw - prev_raw) & mask;
        if (forward <= (mask >> 1)) {
            prev_ext += forward;
        } else {
            prev_ext -= (prev_raw - raw) & mask;
        }
        prev_raw = raw;
        return prev_ext;
    }

    void Accumulate(u64 begin_raw, u64 end_raw) {
        const u64 begin = Extend(begin_raw);
        const u64 end = Extend(end_raw);
        const u64 from = std::max(begin, last_end);
        if (end > from) {
            frac_ns += double(end - from) * period_ns;
            const u64 whole = static_cast<u64>(frac_ns);
            frac_ns -= double(whole);
            Diag::C::gpu_exec_ns.fetch_add(whole, std::memory_order_relaxed);
        }
        last_end = std::max(last_end, end);
        Diag::C::gpu_exec_submits.fetch_add(1, std::memory_order_relaxed);
    }
};

Scheduler::Scheduler(const Instance& instance)
    : instance{instance}, work_semaphore{instance}, command_pool{instance, &work_semaphore} {
    if (const char* v = std::getenv("NHLPORT_T1_DRAIN_STATS"); v && v[0] == '1') {
        drain_stats_enabled = true;
        command_buffer_hook = true;
        LOG_INFO(Render_Vulkan, "T1 drain statistics on (NHLPORT_T1_DRAIN_STATS=1)");
    }
#if TRACY_GPU_ENABLED
    profiler_scope = reinterpret_cast<tracy::VkCtxScope*>(std::malloc(sizeof(tracy::VkCtxScope)));
#endif
    BeginSession();
    priority_pending_ops_thread =
        std::jthread(std::bind_front(&Scheduler::PriorityPendingOpsThread, this));
}

Scheduler::~Scheduler() {
    if (gpu_ts) {
        Diag::SetGpuTimestampReader(nullptr, nullptr);
    }
    // nhlport (T1-03): ~CommandStream drains, stops and joins the recorder.
    stream.reset();
    if (gpu_ts) {
        gpu_ts->device.destroyQueryPool(gpu_ts->pool);
        gpu_ts.reset();
    }
#if TRACY_GPU_ENABLED
    std::free(profiler_scope);
#endif
}

void Scheduler::EnableCommandStream(std::string_view reason) {
    ASSERT(!stream);
    stream = std::make_unique<CommandStream>();
    stream->SetTarget(sessions.back().primary);
    command_buffer_hook = true;
    const auto ops_mode = Diag::ReadSwitch("NHLPORT_T1_STREAM_OPS", Diag::SwitchMode::On);
    stream_ops = ops_mode == Diag::SwitchMode::On;
    stream_ops_ab = ops_mode == Diag::SwitchMode::Ab;
    const auto copies_mode = Diag::ReadSwitch("NHLPORT_T1_STREAM_COPIES", Diag::SwitchMode::On);
    stream_copies = copies_mode == Diag::SwitchMode::On;
    stream_copies_ab = copies_mode == Diag::SwitchMode::Ab;
    // nhlport (CP60-01): on by default, NHLPORT_T1_RECORDER=0 disables.
    LOG_INFO(Render_Vulkan, "T1 recorder on ({}), streamed ops {}, streamed copies {}", reason,
             stream_ops ? "on" : stream_ops_ab ? "A/B" : "off",
             stream_copies ? "on" : stream_copies_ab ? "A/B" : "off");
}

void Scheduler::EnableGpuTimestamps() {
    static const bool requested = [] {
        const char* v = std::getenv("NHLPORT_DIAG_GPU_TIMESTAMPS");
        return v && v[0] == '1';
    }();
    if (!requested || gpu_ts) {
        return;
    }
    if (!Diag::Enabled()) {
        LOG_WARNING(Render_Vulkan,
                    "NHLPORT_DIAG_GPU_TIMESTAMPS=1 ignored: diagnostics are off (NHLPORT_DIAG=1)");
        return;
    }
    const auto families = instance.GetPhysicalDevice().getQueueFamilyProperties();
    const u32 family = instance.GetGraphicsQueueFamilyIndex();
    const u32 valid_bits = family < families.size() ? families[family].timestampValidBits : 0;
    const float period = instance.GetTimestampPeriod();
    if (valid_bits == 0 || !(period > 0.f)) {
        LOG_WARNING(Render_Vulkan, "GPU timestamps unsupported on queue family {} ({} bits, {} ns)",
                    family, valid_bits, period);
        Diag::Eventf("gpu", "GPU timestamps unsupported ({} valid bits, period {} ns)", valid_bits,
                     period);
        return;
    }
    const vk::QueryPoolCreateInfo pool_ci = {
        .queryType = vk::QueryType::eTimestamp,
        .queryCount = static_cast<u32>(GpuTimestamps::Ring * 2),
    };
    auto [pool_result, pool] = instance.GetDevice().createQueryPool(pool_ci);
    if (pool_result != vk::Result::eSuccess) {
        LOG_WARNING(Render_Vulkan, "GPU timestamp query pool: {}", vk::to_string(pool_result));
        return;
    }
    auto ts = std::make_unique<GpuTimestamps>();
    ts->device = instance.GetDevice();
    ts->pool = pool;
    ts->period_ns = double(period);
    ts->mask = valid_bits >= 64 ? ~0ULL : (1ULL << valid_bits) - 1;
    ts->read_tick = CurrentTick();
    gpu_ts = std::move(ts);
    const bool registered = Diag::SetGpuTimestampReader(
        [](void* ctx, u64 completed_tick) {
            static_cast<Scheduler*>(ctx)->ReadGpuTimestamps(completed_tick);
        },
        this);
    if (!registered) {
        gpu_ts->device.destroyQueryPool(gpu_ts->pool);
        gpu_ts.reset();
        return;
    }
    LOG_INFO(Render_Vulkan, "GPU timestamps on (NHLPORT_DIAG_GPU_TIMESTAMPS=1): {} bits, {} ns",
             valid_bits, period);
    Diag::Eventf("gpu",
                 "GPU timestamps on (draw scheduler, graphics queue): {} valid bits, {:.3f} ns per "
                 "tick, ring of {} submits",
                 valid_bits, period, GpuTimestamps::Ring);
}

void Scheduler::OpenGpuTimestamp(vk::CommandBuffer cmdbuf) {
    auto& ts = *gpu_ts;
    const u64 tick = CurrentTick();
    const u32 query = static_cast<u32>(tick % GpuTimestamps::Ring) * 2;
    ts.tags[tick % GpuTimestamps::Ring].store(0, std::memory_order_release);
    cmdbuf.resetQueryPool(ts.pool, query, 2);
    cmdbuf.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe, ts.pool, query);
    ts.open_tick = tick;
}

void Scheduler::CloseGpuTimestamp(vk::CommandBuffer cmdbuf) {
    auto& ts = *gpu_ts;
    const u64 tick = ts.open_tick;
    ts.open_tick = 0;
    if (tick == 0) {
        return;
    }
    const u32 query = static_cast<u32>(tick % GpuTimestamps::Ring) * 2;
    cmdbuf.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, ts.pool, query + 1);
    if (tick + 1 != CurrentTick()) {
        Diag::C::gpu_exec_missed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    ts.tags[tick % GpuTimestamps::Ring].store(tick, std::memory_order_release);
}

void Scheduler::ReadGpuTimestamps(u64 completed_tick) {
    auto& ts = *gpu_ts;
    constexpr u64 Ring = GpuTimestamps::Ring;
    const u64 oldest = completed_tick >= Ring ? completed_tick - Ring + 1 : 1;
    if (ts.read_tick + 1 < oldest) {
        Diag::C::gpu_exec_missed.fetch_add(oldest - (ts.read_tick + 1), std::memory_order_relaxed);
    }
    u64 t = std::max(ts.read_tick + 1, oldest);
    for (; t <= completed_tick; ++t) {
        auto& tag = ts.tags[t % Ring];
        if (tag.load(std::memory_order_acquire) != t) {
            continue;
        }
        std::array<u64, 4> data{};
        const vk::Result result = ts.device.getQueryPoolResults(
            ts.pool, static_cast<u32>(t % Ring) * 2, 2, sizeof(data),
            static_cast<void*>(data.data()), vk::DeviceSize{2 * sizeof(u64)},
            vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
        if (tag.load(std::memory_order_acquire) != t) {
            continue;
        }
        if ((result != vk::Result::eSuccess && result != vk::Result::eNotReady) ||
            ((data[1] == 0 || data[3] == 0) && completed_tick - t >= GpuTimestamps::RetryTicks)) {
            Diag::C::gpu_exec_missed.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (data[1] == 0 || data[3] == 0) {
            break;
        }
        ts.Accumulate(data[0], data[2]);
    }
    ts.read_tick = t - 1;
}

void Scheduler::CommandBufferHook(const std::source_location& loc) const {
    Diag::NoteOwnedAccess(loc);
    if (drain_stats_enabled) {
        NoteCommandBufferUse(loc, stream && stream->NeedsDrain());
    }
    if (stream) {
        stream->Drain(DrainReason::CommandBuffer);
    }
}

void Scheduler::BeginRendering(const RenderState& new_state) {
    if (is_rendering && render_state == new_state) {
        return;
    }
    auto cmdbuf = CommandBuffer();
    BeginRendering(cmdbuf, new_state);
}

template <typename Cmd>
void Scheduler::BeginRendering(Cmd& cmdbuf, const RenderState& new_state) {
    if (is_rendering && render_state == new_state) {
        return;
    }
    EndRendering(cmdbuf);
    is_rendering = true;
    render_state = new_state;
    if (Diag::Enabled()) {
        Diag::C::vk_rendering_begins.fetch_add(1, std::memory_order_relaxed);
    }

    std::array<vk::RenderingAttachmentInfo, 8> color_attachments;
    for (u32 i = 0; i < render_state.num_color_attachments; ++i) {
        const auto& cb = render_state.color_attachments[i];
        color_attachments[i] = vk::RenderingAttachmentInfo{
            .imageView = cb.image_view,
            .imageLayout = cb.image_layout,
            .loadOp = cb.is_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
            .storeOp = vk::AttachmentStoreOp::eStore,
            .clearValue = vk::ClearValue{.color = vk::ClearColorValue{.uint32 = cb.clear_value}},
        };
    }

    const auto& db = render_state.depth_stencil_attachment;
    const vk::RenderingAttachmentInfo depth_attachment = {
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.depth_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .clearValue =
            vk::ClearValue{.depthStencil = vk::ClearDepthStencilValue{.depth = std::bit_cast<float>(
                                                                          db.clear_value[0])}},
    };
    const vk::RenderingAttachmentInfo stencil_attachment = {
        .imageView = db.image_view,
        .imageLayout = db.image_layout,
        .loadOp = db.stencil_clear ? vk::AttachmentLoadOp::eClear : vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .clearValue = vk::ClearValue{.depthStencil =
                                         vk::ClearDepthStencilValue{.stencil = db.clear_value[1]}},
    };

    const vk::RenderingInfo rendering_info = {
        .renderArea =
            {
                .offset = {0, 0},
                .extent = {render_state.width, render_state.height},
            },
        .layerCount = render_state.num_layers,
        .colorAttachmentCount = render_state.num_color_attachments,
        .pColorAttachments = color_attachments.data(),
        .pDepthAttachment = db.has_depth ? &depth_attachment : nullptr,
        .pStencilAttachment = db.has_stencil ? &stencil_attachment : nullptr,
    };

    cmdbuf.beginRendering(rendering_info);
}

void Scheduler::EndRendering(std::source_location loc) {
    if (!is_rendering) {
        return;
    }
    auto cmdbuf = CommandBuffer(loc);
    EndRendering(cmdbuf);
}

template <typename Cmd>
void Scheduler::EndRendering(Cmd& cmdbuf) {
    if (!is_rendering) {
        return;
    }
    is_rendering = false;
    cmdbuf.endRendering();
}

vk::CommandBuffer Scheduler::UploadCommandBuffer() {
    auto& upload_cmdbuf = sessions.back().upload;
    if (upload_cmdbuf) {
        return upload_cmdbuf;
    }
    const vk::CommandBufferBeginInfo begin_info = {
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };
    upload_cmdbuf = command_pool.Commit();
    Check(upload_cmdbuf.begin(begin_info));
    return upload_cmdbuf;
}

void Scheduler::Flush(SubmitInfo& info) {
    // When flushing, we only send data to the driver; no waiting is necessary.
    SubmitExecution(info);
}

void Scheduler::Flush() {
    SubmitInfo info{};
    Flush(info);
}

void Scheduler::Finish() {
    VideoCore::Perf::gpu_waits.fetch_add(1, std::memory_order_relaxed);
    // When finishing, we need to wait for the submission to have executed on the device.
    const u64 presubmit_tick = CurrentTick();
    SubmitInfo info{};
    SubmitExecution(info);
    Wait(presubmit_tick);
}

void Scheduler::Wait(u64 tick) {
    // nhlport (T1-03): no drain here: queued packets belong to the current tick, which is only
    // waited on after the Flush below, and SubmitExecution drains.
    if (tick >= work_semaphore.CurrentTick()) {
        // Make sure we are not waiting for the current tick without signalling
        SubmitInfo info{};
        Flush(info);
    }
    const auto start = std::chrono::steady_clock::now();
    work_semaphore.Wait(tick);
    VideoCore::Perf::gpu_stall_ns.fetch_add(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start)
            .count(),
        std::memory_order_relaxed);
}

void Scheduler::PopPendingOperations() {
    std::unique_lock lk(pending_ops_mutex);
    if (pending_ops.empty()) {
        return;
    }
    // nhlport: this runs before every draw; only query the timeline semaphore when the oldest
    // pending operation is not already known to be free.
    if (!work_semaphore.IsFree(pending_ops.front().gpu_tick)) {
        work_semaphore.Refresh();
    }
    while (!pending_ops.empty() && work_semaphore.IsFree(pending_ops.front().gpu_tick)) {
        pending_ops.front().callback();
        pending_ops.pop();
    }
}

void Scheduler::BindPipeline(vk::PipelineBindPoint bind_point, vk::Pipeline pipeline) {
    const auto& session = sessions.back();
    const auto& bound_pipeline = bind_point == vk::PipelineBindPoint::eGraphics
                                     ? session.graphics_pipeline
                                     : session.compute_pipeline;
    if (bound_pipeline == pipeline) {
        return;
    }
    // nhlport (T1-03): record through CommandBuffer() so a streamed tail is drained first.
    auto cmdbuf = CommandBuffer();
    BindPipeline(cmdbuf, bind_point, pipeline);
}

template <typename Cmd>
void Scheduler::BindPipeline(Cmd& cmdbuf, vk::PipelineBindPoint bind_point,
                             vk::Pipeline pipeline) {
    auto& session = sessions.back();
    auto& bound_pipeline = bind_point == vk::PipelineBindPoint::eGraphics
                               ? session.graphics_pipeline
                               : session.compute_pipeline;
    if (bound_pipeline != pipeline) {
        cmdbuf.bindPipeline(bind_point, pipeline);
        bound_pipeline = pipeline;
    }
}

template void Scheduler::BeginRendering(vk::CommandBuffer&, const RenderState&);
template void Scheduler::BeginRendering(CommandStream::Writer&, const RenderState&);
template void Scheduler::EndRendering(vk::CommandBuffer&);
template void Scheduler::EndRendering(CommandStream::Writer&);
template void Scheduler::BindPipeline(vk::CommandBuffer&, vk::PipelineBindPoint, vk::Pipeline);
template void Scheduler::BindPipeline(CommandStream::Writer&, vk::PipelineBindPoint,
                                      vk::Pipeline);

void Scheduler::InvalidateBoundPipelines() {
    auto& session = sessions.back();
    session.graphics_pipeline = nullptr;
    session.compute_pipeline = nullptr;
}

void Scheduler::BeginSession() {
    EndSession();

    auto& session = sessions.emplace_back();

    const vk::CommandBufferBeginInfo begin_info = {
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };
    session.primary = command_pool.Commit();
    Check(session.primary.begin(begin_info));
    // nhlport (TR P2-H): first command of the tick's first primary; the recorder is idle (drained
    // by EndSession) and does not target this buffer yet.
    if (gpu_ts && sessions.size() == 1) [[unlikely]] {
        OpenGpuTimestamp(session.primary);
    }
    if (stream) {
        stream->Drain(DrainReason::BeginSession);
        stream->SetTarget(session.primary);
    }

    // Invalidate dynamic state so it gets applied to the new command buffer.
    dynamic_state.Invalidate();

#if TRACY_GPU_ENABLED
    auto* profiler_ctx = instance.GetProfilerContext();
    if (profiler_ctx) {
        static const auto scope_loc =
            GPU_SCOPE_LOCATION("Guest Frame", MarkersPalette::GpuMarkerColor);
        new (profiler_scope) tracy::VkCtxScope{profiler_ctx, &scope_loc, current_cmdbuf, true};
    }
#endif
}

void Scheduler::EndSession(bool for_submit) {
    if (sessions.empty()) {
        return;
    }
    if (stream) {
        stream->Drain(DrainReason::EndSession);
    }

    if (on_session) {
        on_session();
    }

    const auto& session = sessions.back();
    if (session.upload) {
        Check(session.upload.end());
    }

    EndRendering();
    if (stream) {
        stream->Drain(DrainReason::EndSession);
    }
    // nhlport (TR P2-H): last command of the submitted primary, after the final drain.
    if (gpu_ts && for_submit) [[unlikely]] {
        CloseGpuTimestamp(session.primary);
    }
    Check(session.primary.end());
}

void Scheduler::SubmitExecution(SubmitInfo& info) {
    if (stream) {
        stream->Drain(DrainReason::Submit);
    }
    VideoCore::Perf::sched_submits.fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lk{submit_mutex};
    const u64 signal_value = work_semaphore.NextTick();

#if TRACY_GPU_ENABLED
    auto* profiler_ctx = instance.GetProfilerContext();
    if (profiler_ctx) {
        profiler_scope->~VkCtxScope();
        TracyVkCollect(profiler_ctx, current_cmdbuf);
    }
#endif

    if (on_submit) {
        on_submit(info);
    }

    EndSession(true);

    std::vector<vk::CommandBuffer> cmd_buffers;
    cmd_buffers.reserve(sessions.size() * 2);

    for (const auto& session : sessions) {
        if (session.upload) {
            cmd_buffers.push_back(session.upload);
        }
        cmd_buffers.push_back(session.primary);
    }
    sessions.clear();

    const vk::Semaphore timeline = work_semaphore.Handle();
    info.AddSignal(timeline, signal_value);

    std::array<vk::PipelineStageFlags, std::tuple_size_v<decltype(info.wait_semas)>>
        wait_stage_masks;
    wait_stage_masks.fill(vk::PipelineStageFlagBits::eAllCommands);

    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .waitSemaphoreValueCount = info.num_wait_semas,
        .pWaitSemaphoreValues = info.wait_ticks.data(),
        .signalSemaphoreValueCount = info.num_signal_semas,
        .pSignalSemaphoreValues = info.signal_ticks.data(),
    };

    const vk::SubmitInfo submit_info = {
        .pNext = &timeline_si,
        .waitSemaphoreCount = info.num_wait_semas,
        .pWaitSemaphores = info.wait_semas.data(),
        .pWaitDstStageMask = wait_stage_masks.data(),
        .commandBufferCount = static_cast<u32>(cmd_buffers.size()),
        .pCommandBuffers = cmd_buffers.data(),
        .signalSemaphoreCount = info.num_signal_semas,
        .pSignalSemaphores = info.signal_semas.data(),
    };

    ImGui::Core::TextureManager::Submit();
    auto submit_result = instance.GetGraphicsQueue().submit(submit_info, info.fence);
    ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit");
    if (diag_timeline) {
        Diag::OnGpuSubmit(signal_value);
    }

    work_semaphore.Refresh();
    BeginSession();

    // Apply pending operations
    PopPendingOperations();
}

void Scheduler::PriorityPendingOpsThread(std::stop_token stoken) {
    Common::SetCurrentThreadName("shadPS4:GpuSchedPriorityPendingOpsRunner");

    while (!stoken.stop_requested()) {
        PendingOp op;
        {
            std::unique_lock lk(priority_pending_ops_mutex);
            priority_pending_ops_cv.wait(lk, stoken,
                                         [this] { return !priority_pending_ops.empty(); });
            if (stoken.stop_requested()) {
                break;
            }

            op = std::move(priority_pending_ops.front());
            priority_pending_ops.pop();
        }

        // nhlport: the driver's semaphore wait spins on the CPU; these operations (readback copies,
        // screenshots) are not latency critical, so poll the GPU tick with short sleeps instead.
        // NHLPORT_PENDING_POLL_US=0 restores the plain wait.
        static const u32 poll_us = [] {
            if (const char* v = std::getenv("NHLPORT_PENDING_POLL_US"); v && *v) {
                return static_cast<u32>(std::clamp(std::atoi(v), 0, 20000));
            }
            return 500u;
        }();
        if (poll_us == 0) {
            work_semaphore.Wait(op.gpu_tick);
        } else {
            while (!stoken.stop_requested() && !work_semaphore.IsFree(op.gpu_tick)) {
                work_semaphore.Refresh();
                if (work_semaphore.IsFree(op.gpu_tick)) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(poll_us));
            }
        }
        if (stoken.stop_requested()) {
            break;
        }

        op.callback();
    }
}

void DynamicState::Commit(const Instance& instance, const vk::CommandBuffer& cmdbuf) {
    auto sink = cmdbuf;
    Commit<vk::CommandBuffer>(instance, sink);
}

template <typename Cmd>
void DynamicState::Commit(const Instance& instance, Cmd& cmdbuf) {
    if (dirty_state.viewports) {
        dirty_state.viewports = false;
        cmdbuf.setViewportWithCount(viewports);
    }
    if (dirty_state.scissors) {
        dirty_state.scissors = false;
        cmdbuf.setScissorWithCount(scissors);
    }
    if (dirty_state.depth_test_enabled) {
        dirty_state.depth_test_enabled = false;
        cmdbuf.setDepthTestEnable(depth_test_enabled);
    }
    if (dirty_state.depth_write_enabled) {
        dirty_state.depth_write_enabled = false;
        // Note that this must be set in a command buffer even if depth test is disabled.
        cmdbuf.setDepthWriteEnable(depth_write_enabled);
    }
    if (depth_test_enabled && dirty_state.depth_compare_op) {
        dirty_state.depth_compare_op = false;
        cmdbuf.setDepthCompareOp(depth_compare_op);
    }
    if (dirty_state.depth_bounds_test_enabled) {
        dirty_state.depth_bounds_test_enabled = false;
        if (instance.IsDepthBoundsSupported()) {
            cmdbuf.setDepthBoundsTestEnable(depth_bounds_test_enabled);
        }
    }
    if (depth_bounds_test_enabled && dirty_state.depth_bounds) {
        dirty_state.depth_bounds = false;
        if (instance.IsDepthBoundsSupported()) {
            cmdbuf.setDepthBounds(depth_bounds_min, depth_bounds_max);
        }
    }
    if (dirty_state.depth_bias_enabled) {
        dirty_state.depth_bias_enabled = false;
        cmdbuf.setDepthBiasEnable(depth_bias_enabled);
    }
    if (depth_bias_enabled && dirty_state.depth_bias) {
        dirty_state.depth_bias = false;
        cmdbuf.setDepthBias(depth_bias_constant, depth_bias_clamp, depth_bias_slope);
    }
    if (dirty_state.stencil_test_enabled) {
        dirty_state.stencil_test_enabled = false;
        cmdbuf.setStencilTestEnable(stencil_test_enabled);
    }
    if (stencil_test_enabled) {
        if (dirty_state.stencil_front_ops && dirty_state.stencil_back_ops &&
            stencil_front_ops == stencil_back_ops) {
            dirty_state.stencil_front_ops = false;
            dirty_state.stencil_back_ops = false;
            cmdbuf.setStencilOp(vk::StencilFaceFlagBits::eFrontAndBack, stencil_front_ops.fail_op,
                                stencil_front_ops.pass_op, stencil_front_ops.depth_fail_op,
                                stencil_front_ops.compare_op);
        } else {
            if (dirty_state.stencil_front_ops) {
                dirty_state.stencil_front_ops = false;
                cmdbuf.setStencilOp(vk::StencilFaceFlagBits::eFront, stencil_front_ops.fail_op,
                                    stencil_front_ops.pass_op, stencil_front_ops.depth_fail_op,
                                    stencil_front_ops.compare_op);
            }
            if (dirty_state.stencil_back_ops) {
                dirty_state.stencil_back_ops = false;
                cmdbuf.setStencilOp(vk::StencilFaceFlagBits::eBack, stencil_back_ops.fail_op,
                                    stencil_back_ops.pass_op, stencil_back_ops.depth_fail_op,
                                    stencil_back_ops.compare_op);
            }
        }
        if (dirty_state.stencil_front_reference && dirty_state.stencil_back_reference &&
            stencil_front_reference == stencil_back_reference) {
            dirty_state.stencil_front_reference = false;
            dirty_state.stencil_back_reference = false;
            cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack,
                                       stencil_front_reference);
        } else {
            if (dirty_state.stencil_front_reference) {
                dirty_state.stencil_front_reference = false;
                cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eFront,
                                           stencil_front_reference);
            }
            if (dirty_state.stencil_back_reference) {
                dirty_state.stencil_back_reference = false;
                cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eBack, stencil_back_reference);
            }
        }
        if (dirty_state.stencil_front_write_mask && dirty_state.stencil_back_write_mask &&
            stencil_front_write_mask == stencil_back_write_mask) {
            dirty_state.stencil_front_write_mask = false;
            dirty_state.stencil_back_write_mask = false;
            cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eFrontAndBack,
                                       stencil_front_write_mask);
        } else {
            if (dirty_state.stencil_front_write_mask) {
                dirty_state.stencil_front_write_mask = false;
                cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eFront,
                                           stencil_front_write_mask);
            }
            if (dirty_state.stencil_back_write_mask) {
                dirty_state.stencil_back_write_mask = false;
                cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eBack, stencil_back_write_mask);
            }
        }
        if (dirty_state.stencil_front_compare_mask && dirty_state.stencil_back_compare_mask &&
            stencil_front_compare_mask == stencil_back_compare_mask) {
            dirty_state.stencil_front_compare_mask = false;
            dirty_state.stencil_back_compare_mask = false;
            cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eFrontAndBack,
                                         stencil_front_compare_mask);
        } else {
            if (dirty_state.stencil_front_compare_mask) {
                dirty_state.stencil_front_compare_mask = false;
                cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eFront,
                                             stencil_front_compare_mask);
            }
            if (dirty_state.stencil_back_compare_mask) {
                dirty_state.stencil_back_compare_mask = false;
                cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eBack,
                                             stencil_back_compare_mask);
            }
        }
    }
    if (dirty_state.primitive_restart_enable) {
        dirty_state.primitive_restart_enable = false;
        cmdbuf.setPrimitiveRestartEnable(primitive_restart_enable);
    }
    if (dirty_state.rasterizer_discard_enable) {
        dirty_state.rasterizer_discard_enable = false;
        cmdbuf.setRasterizerDiscardEnable(rasterizer_discard_enable);
    }
    if (dirty_state.cull_mode) {
        dirty_state.cull_mode = false;
        cmdbuf.setCullMode(cull_mode);
    }
    if (dirty_state.front_face) {
        dirty_state.front_face = false;
        cmdbuf.setFrontFace(front_face);
    }
    if (dirty_state.blend_constants) {
        dirty_state.blend_constants = false;
        cmdbuf.setBlendConstants(blend_constants.data());
    }
    if (dirty_state.color_write_masks) {
        dirty_state.color_write_masks = false;
        if (instance.IsDynamicColorWriteMaskSupported()) {
            cmdbuf.setColorWriteMaskEXT(0, color_write_masks);
        }
    }
    if (dirty_state.line_width) {
        dirty_state.line_width = false;
        cmdbuf.setLineWidth(line_width);
    }
    if (dirty_state.feedback_loop_enabled && instance.IsAttachmentFeedbackLoopLayoutSupported()) {
        dirty_state.feedback_loop_enabled = false;
        cmdbuf.setAttachmentFeedbackLoopEnableEXT(feedback_loop_enabled
                                                      ? vk::ImageAspectFlagBits::eColor
                                                      : vk::ImageAspectFlagBits::eNone);
    }
}

template void DynamicState::Commit(const Instance&, vk::CommandBuffer&);
template void DynamicState::Commit(const Instance&, CommandStream::Writer&);


namespace {
// nhlport (T1-02): drain statistics. Only the thread that marks draw tails (the GPU command
// thread) is counted; command-buffer requests from other threads are ignored.
struct DrainStats {
    std::thread::id owner{};
    bool in_tail = false;
    bool pending_drain = false;
    u64 draws = 0;
    u64 draws_with_drain = 0;
    u64 prepare_uses = 0;
    u64 tail_uses = 0;
    u64 drains = 0;
    std::unordered_map<std::string, u64> sites;
    std::unordered_map<std::string, u64> drain_sites;
};
DrainStats drain_stats;

void ReportDrainStats() {
    auto& s = drain_stats;
    const auto format_top = [&](const std::unordered_map<std::string, u64>& counts) {
        std::vector<std::pair<std::string, u64>> top(counts.begin(), counts.end());
        std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second > b.second; });
        std::string out;
        for (size_t i = 0; i < top.size() && i < 15; ++i) {
            out += fmt::format("\n    {:>6.3f}/draw  {}", double(top[i].second) / double(s.draws),
                               top[i].first);
        }
        return out;
    };
    LOG_INFO(Render_Vulkan,
             "T1 drains: {} draws, {} ({:.1f}%) preceded by a prepare-side command-buffer use, "
             "{:.2f} prepare-side uses/draw, {:.2f} tail uses/draw; prepare-side sites:{}",
             s.draws, s.draws_with_drain, 100.0 * double(s.draws_with_drain) / double(s.draws),
             double(s.prepare_uses) / double(s.draws), double(s.tail_uses) / double(s.draws),
             format_top(s.sites));
    LOG_INFO(Render_Vulkan, "T1 drains: {:.3f} recorder drains/draw; draining sites:{}",
             double(s.drains) / double(s.draws), format_top(s.drain_sites));
}
} // namespace

void Scheduler::NoteCommandBufferUse(const std::source_location& loc, bool drains) {
    auto& s = drain_stats;
    if (s.owner != std::this_thread::get_id()) {
        return;
    }
    if (s.in_tail) {
        ++s.tail_uses;
        return;
    }
    ++s.prepare_uses;
    s.pending_drain = true;
    std::string_view file = loc.file_name();
    if (const auto pos = file.find("src"); pos != std::string_view::npos) {
        file.remove_prefix(pos + 4);
    }
    auto site = fmt::format("{}:{} ({})", file, loc.line(), loc.function_name());
    if (drains) {
        ++s.drains;
        ++s.drain_sites[site];
    }
    ++s.sites[std::move(site)];
}

void Scheduler::NoteRecordTail(bool in_tail) {
    auto& s = drain_stats;
    if (s.owner == std::thread::id{}) {
        s.owner = std::this_thread::get_id();
    }
    if (s.owner != std::this_thread::get_id()) {
        return;
    }
    s.in_tail = in_tail;
    if (!in_tail) {
        return;
    }
    ++s.draws;
    if (s.pending_drain) {
        ++s.draws_with_drain;
        s.pending_drain = false;
    }
    if (s.draws % 500000 == 0) {
        ReportDrainStats();
    }
}

} // namespace Vulkan

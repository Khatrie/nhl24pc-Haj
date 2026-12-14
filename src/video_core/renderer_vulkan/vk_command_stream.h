// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (T1-03): recorder thread for the draw tail (RENDERER_ARCHITECTURE.md, "T1-03").
// The command thread writes the tail's Vulkan calls as packets into a byte ring; the recorder
// thread replays them on the target command buffer. Ownership of the command buffer is handed
// over through the mutex (Publish / Drain), never through bare atomics.

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <span>
#include <thread>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

enum class DrainReason : u8 {
    CommandBuffer,
    Submit,
    EndSession,
    BeginSession,
    Wait,
    Shutdown,
    Count,
};

class CommandStream {
public:
    using RecordFn = void (*)(vk::CommandBuffer, const std::byte*);

    static constexpr size_t RingSize = 4_MB;
    static constexpr size_t MaxPacketSize = RingSize / 4;
    static constexpr size_t PacketAlign = 16;

    enum class PacketType : u16 {
        Wrap,
        PushConstants,
        PushDescriptorSet,
        PushDescriptorSetWithTemplate,
        BindDescriptorSets,
        SetVertexInput,
        BindVertexBuffers,
        BindVertexBuffers2,
        BindIndexBuffer,
        SetViewportWithCount,
        SetScissorWithCount,
        SetDepthTestEnable,
        SetDepthWriteEnable,
        SetDepthCompareOp,
        SetDepthBoundsTestEnable,
        SetDepthBounds,
        SetDepthBiasEnable,
        SetDepthBias,
        SetStencilTestEnable,
        SetStencilOp,
        SetStencilReference,
        SetStencilWriteMask,
        SetStencilCompareMask,
        SetPrimitiveRestartEnable,
        SetRasterizerDiscardEnable,
        SetCullMode,
        SetFrontFace,
        SetBlendConstants,
        SetColorWriteMask,
        SetLineWidth,
        SetAttachmentFeedbackLoopEnable,
        SetPolygonMode,
        SetDepthClampEnable,
        SetColorBlendEnable,
        SetColorBlendEquation,
        SetPrimitiveTopology,
        BeginRendering,
        EndRendering,
        BindPipeline,
        Draw,
        DrawIndexed,
        DrawIndirect,
        DrawIndexedIndirect,
        DrawIndirectCount,
        DrawIndexedIndirectCount,
        PipelineBarrier2,
        Dispatch,
        DispatchIndirect,
        CopyBuffer,
        UpdateBuffer,
        FillBuffer,
        Count,
    };

    struct alignas(PacketAlign) PacketHeader {
        RecordFn fn;
        u32 size; ///< Whole packet including this header, multiple of PacketAlign.
        u16 type;
    };
    static_assert(sizeof(PacketHeader) == PacketAlign);

    /// Command sink with the same member names and argument types as the vk::CommandBuffer
    /// calls of the draw tail. Every call copies its arguments into the ring.
    class Writer {
    public:
        explicit Writer(CommandStream& stream_) : stream{stream_} {}

        void pushConstants(vk::PipelineLayout layout, vk::ShaderStageFlags stage_flags, u32 offset,
                           u32 size, const void* values);
        void pushDescriptorSetKHR(vk::PipelineBindPoint bind_point, vk::PipelineLayout layout,
                                  u32 set, vk::ArrayProxy<const vk::WriteDescriptorSet> const& writes);
        void pushDescriptorSetWithTemplateKHR(vk::DescriptorUpdateTemplate update_template,
                                              vk::PipelineLayout layout, u32 set, const void* data,
                                              size_t size);
        void bindDescriptorSets(vk::PipelineBindPoint bind_point, vk::PipelineLayout layout,
                                u32 first_set, vk::ArrayProxy<const vk::DescriptorSet> const& sets,
                                vk::ArrayProxy<const u32> const& dynamic_offsets);
        void setVertexInputEXT(
            vk::ArrayProxy<const vk::VertexInputBindingDescription2EXT> const& bindings,
            vk::ArrayProxy<const vk::VertexInputAttributeDescription2EXT> const& attributes);
        void bindVertexBuffers(u32 first_binding, u32 binding_count, const vk::Buffer* buffers,
                               const vk::DeviceSize* offsets);
        void bindVertexBuffers2(u32 first_binding, u32 binding_count, const vk::Buffer* buffers,
                                const vk::DeviceSize* offsets, const vk::DeviceSize* sizes,
                                const vk::DeviceSize* strides);
        void bindIndexBuffer(vk::Buffer buffer, vk::DeviceSize offset, vk::IndexType index_type);

        void setViewportWithCount(vk::ArrayProxy<const vk::Viewport> const& viewports);
        void setScissorWithCount(vk::ArrayProxy<const vk::Rect2D> const& scissors);
        void setDepthTestEnable(vk::Bool32 enable);
        void setDepthWriteEnable(vk::Bool32 enable);
        void setDepthCompareOp(vk::CompareOp compare_op);
        void setDepthBoundsTestEnable(vk::Bool32 enable);
        void setDepthBounds(float min_depth_bounds, float max_depth_bounds);
        void setDepthBiasEnable(vk::Bool32 enable);
        void setDepthBias(float constant_factor, float clamp, float slope_factor);
        void setStencilTestEnable(vk::Bool32 enable);
        void setStencilOp(vk::StencilFaceFlags face_mask, vk::StencilOp fail_op,
                          vk::StencilOp pass_op, vk::StencilOp depth_fail_op,
                          vk::CompareOp compare_op);
        void setStencilReference(vk::StencilFaceFlags face_mask, u32 reference);
        void setStencilWriteMask(vk::StencilFaceFlags face_mask, u32 write_mask);
        void setStencilCompareMask(vk::StencilFaceFlags face_mask, u32 compare_mask);
        void setPrimitiveRestartEnable(vk::Bool32 enable);
        void setRasterizerDiscardEnable(vk::Bool32 enable);
        void setCullMode(vk::CullModeFlags cull_mode);
        void setFrontFace(vk::FrontFace front_face);
        void setBlendConstants(const float blend_constants[4]);
        void setColorWriteMaskEXT(u32 first_attachment,
                                  vk::ArrayProxy<const vk::ColorComponentFlags> const& masks);
        void setLineWidth(float line_width);
        void setAttachmentFeedbackLoopEnableEXT(vk::ImageAspectFlags aspect_mask);
        void setPolygonModeEXT(vk::PolygonMode polygon_mode);
        void setDepthClampEnableEXT(vk::Bool32 enable);
        void setColorBlendEnableEXT(u32 first_attachment,
                                    vk::ArrayProxy<const vk::Bool32> const& enables);
        void setColorBlendEquationEXT(
            u32 first_attachment, vk::ArrayProxy<const vk::ColorBlendEquationEXT> const& equations);
        void setPrimitiveTopology(vk::PrimitiveTopology topology);

        void beginRendering(const vk::RenderingInfo& rendering_info);
        void endRendering();
        void bindPipeline(vk::PipelineBindPoint bind_point, vk::Pipeline pipeline);

        void draw(u32 vertex_count, u32 instance_count, u32 first_vertex, u32 first_instance);
        void drawIndexed(u32 index_count, u32 instance_count, u32 first_index, s32 vertex_offset,
                         u32 first_instance);
        void drawIndirect(vk::Buffer buffer, vk::DeviceSize offset, u32 draw_count, u32 stride);
        void drawIndexedIndirect(vk::Buffer buffer, vk::DeviceSize offset, u32 draw_count,
                                 u32 stride);
        void drawIndirectCount(vk::Buffer buffer, vk::DeviceSize offset, vk::Buffer count_buffer,
                               vk::DeviceSize count_offset, u32 max_draw_count, u32 stride);
        void drawIndexedIndirectCount(vk::Buffer buffer, vk::DeviceSize offset,
                                      vk::Buffer count_buffer, vk::DeviceSize count_offset,
                                      u32 max_draw_count, u32 stride);

        void pipelineBarrier2(const vk::DependencyInfo& dependency_info);
        void dispatch(u32 group_count_x, u32 group_count_y, u32 group_count_z);
        void dispatchIndirect(vk::Buffer buffer, vk::DeviceSize offset);
        void copyBuffer(vk::Buffer src, vk::Buffer dst, std::span<const vk::BufferCopy> regions);
        void updateBuffer(vk::Buffer dst, vk::DeviceSize offset, vk::DeviceSize size,
                          const void* data);
        void fillBuffer(vk::Buffer dst, vk::DeviceSize offset, vk::DeviceSize size, u32 data);

    private:
        template <typename F, typename... Args>
        void Call(PacketType type, Args... args);

        CommandStream& stream;
    };

    CommandStream();
    ~CommandStream();

    CommandStream(const CommandStream&) = delete;
    CommandStream& operator=(const CommandStream&) = delete;

    Writer& GetWriter() noexcept {
        return writer;
    }

    /// Sets the command buffer packets are recorded into. The stream must be idle.
    void SetTarget(vk::CommandBuffer cmdbuf);

    /// Hands every packet written so far to the recorder.
    void Publish();

    /// Ends a streamed draw tail: publishes it and updates the metrics.
    void EndTail();

    /// Waits until the recorder has recorded everything written so far. Afterwards the caller
    /// owns the target command buffer until it writes the next packet.
    void Drain(DrainReason reason) {
        if (!NeedsDrain()) [[likely]] {
            return;
        }
        DrainSlow(reason);
    }

    /// True when Drain would wait for the recorder (producer thread only).
    bool NeedsDrain() const {
        return published_since_drain || write_pos != published_local;
    }

    /// The next EndTail's thread becomes the producer (CP60-10 bind thread handover).
    void ResetProducer() {
        producer_thread = {};
    }

    /// True on the thread that streams draw tails, once it has streamed one.
    bool IsProducer() const {
        return producer_thread == std::this_thread::get_id();
    }

private:
    std::byte* Reserve(PacketType type, RecordFn fn, size_t payload_size);
    void WaitForSpace(u64 required);
    void DrainSlow(DrainReason reason);
    void RecorderThread(std::stop_token stoken);
    u64 RecordBatch(vk::CommandBuffer cmdbuf, u64 begin, u64 end);
    void ReportMetrics();

    struct alignas(PacketAlign) RingChunk {
        std::byte bytes[PacketAlign];
    };
    std::unique_ptr<RingChunk[]> ring_storage;
    std::byte* ring{};
    Writer writer{*this};

    // Producer-local state.
    std::thread::id producer_thread{};
    u64 write_pos = 0;
    u64 published_local = 0;
    u64 consumed_cache = 0;
    u64 packets_written = 0;
    bool published_since_drain = false;

    // Shared state, guarded by mutex.
    std::mutex mutex;
    std::condition_variable_any work_cv;
    std::condition_variable done_cv;
    u64 published = 0;
    u64 consumed = 0;
    u64 recorder_busy_ns = 0;
    u64 packets_consumed = 0;
    vk::CommandBuffer target{};
    bool recorder_sleeping = false;
    bool producer_waiting = false;

    // Wake-up hint for the recorder's spin; not a handover.
    std::atomic<u64> published_hint{0};

    // Metrics, producer side.
    struct Metrics {
        std::chrono::steady_clock::time_point start{};
        u64 draws = 0;
        u64 peak_bytes = 0;
        u64 peak_packets = 0;
        std::array<u64, static_cast<size_t>(DrainReason::Count)> drains{};
        u64 drain_wait_ns = 0;
        u64 backpressure_waits = 0;
        u64 backpressure_wait_ns = 0;
        u64 push_descriptor_copies = 0;
        u64 busy_ns_start = 0;
        u64 bytes_start = 0;
        u64 packets_start = 0;
    } metrics;
    u64 total_draws = 0;

    // nhlport (T1-03 diagnostics): NHLPORT_T1_RECORDER_INLINE=1 replays packets on the producer
    // thread (no recorder thread); NHLPORT_T1_RECORDER_SYNC=1 waits for the recorder after each tail.
    bool inline_mode = false;
    bool sync_mode = false;
    u32 stall_reporter = 0;

    std::jthread recorder_thread;
};

} // namespace Vulkan

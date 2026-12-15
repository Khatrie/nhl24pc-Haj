// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <new>
#include <string>
#include <tuple>
#include <type_traits>
#include <fmt/format.h>

#include "common/alignment.h"
#include "common/assert.h"
#include "common/diag_log.h"
#include "common/logging/log.h"
#include "common/thread.h"
#include "video_core/renderer_vulkan/vk_command_stream.h"

namespace Vulkan {

namespace {

using Clock = std::chrono::steady_clock;

constexpr auto RecorderSpin = std::chrono::microseconds(30);
constexpr u64 MetricsInterval = 500000;
constexpr u64 RingMask = CommandStream::RingSize - 1;
static_assert((CommandStream::RingSize & RingMask) == 0);

constexpr std::array<const char*, static_cast<size_t>(DrainReason::Count)> DrainReasonNames = {
    "cmdbuf", "submit", "end_session", "begin_session", "wait", "shutdown",
};

u64 ElapsedNs(Clock::time_point start) {
    return static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
}

template <typename T>
T* PayloadAt(std::byte* base, size_t offset) {
    return std::launder(reinterpret_cast<T*>(base + offset));
}

template <typename T>
const T* PayloadAt(const std::byte* base, size_t offset) {
    return std::launder(reinterpret_cast<const T*>(base + offset));
}

template <typename T>
T* CopyArray(std::byte* base, size_t& offset, const T* src, size_t count) {
    static_assert(std::is_trivially_copyable_v<T> && alignof(T) <= 8);
    T* dst = PayloadAt<T>(base, offset);
    if (count != 0) {
        std::memcpy(dst, src, count * sizeof(T));
    }
    offset += Common::AlignUp(count * sizeof(T), 8);
    return dst;
}

constexpr size_t ArrayBytes(size_t count, size_t elem_size) {
    return Common::AlignUp(count * elem_size, 8);
}

enum class DescriptorKind { Image, Buffer, TexelBuffer };

DescriptorKind GetDescriptorKind(vk::DescriptorType type) {
    switch (type) {
    case vk::DescriptorType::eSampler:
    case vk::DescriptorType::eCombinedImageSampler:
    case vk::DescriptorType::eSampledImage:
    case vk::DescriptorType::eStorageImage:
    case vk::DescriptorType::eInputAttachment:
        return DescriptorKind::Image;
    case vk::DescriptorType::eUniformBuffer:
    case vk::DescriptorType::eStorageBuffer:
    case vk::DescriptorType::eUniformBufferDynamic:
    case vk::DescriptorType::eStorageBufferDynamic:
        return DescriptorKind::Buffer;
    case vk::DescriptorType::eUniformTexelBuffer:
    case vk::DescriptorType::eStorageTexelBuffer:
        return DescriptorKind::TexelBuffer;
    default:
        UNREACHABLE_MSG("T1 recorder: unsupported push descriptor type {}",
                        vk::to_string(type));
    }
}

size_t DescriptorElemSize(DescriptorKind kind) {
    switch (kind) {
    case DescriptorKind::Image:
        return sizeof(vk::DescriptorImageInfo);
    case DescriptorKind::Buffer:
        return sizeof(vk::DescriptorBufferInfo);
    case DescriptorKind::TexelBuffer:
        return sizeof(vk::BufferView);
    }
    return 0;
}

} // namespace

CommandStream::CommandStream()
    : ring_storage{std::make_unique<RingChunk[]>(RingSize / PacketAlign)},
      ring{ring_storage[0].bytes} {
    metrics.start = Clock::now();
    const auto env_on = [](const char* name) {
        const char* v = std::getenv(name);
        return v && v[0] == '1';
    };
    inline_mode = env_on("NHLPORT_T1_RECORDER_INLINE");
    sync_mode = env_on("NHLPORT_T1_RECORDER_SYNC");
    if (inline_mode || sync_mode) {
        LOG_INFO(Render_Vulkan, "T1 recorder diagnostic mode: {}",
                 inline_mode ? "inline (no recorder thread)" : "sync (wait after each tail)");
    }
    if (!inline_mode) {
        recorder_thread = std::jthread(std::bind_front(&CommandStream::RecorderThread, this));
    }
    stall_reporter = Diag::AddStallReporter([this] {
        std::unique_lock lk{mutex, std::try_to_lock};
        if (!lk.owns_lock()) {
            return std::string{"T1 recorder: stream mutex held"};
        }
        return fmt::format("T1 recorder: published {:#x} consumed {:#x} hint {:#x} recorder "
                           "sleeping {} producer waiting {}",
                           published, consumed, published_hint.load(std::memory_order_relaxed),
                           recorder_sleeping, producer_waiting);
    });
}

CommandStream::~CommandStream() {
    Diag::RemoveStallReporter(stall_reporter);
    Drain(DrainReason::Shutdown);
    if (recorder_thread.joinable()) {
        recorder_thread.request_stop();
        work_cv.notify_all();
        recorder_thread.join();
    }
}

void CommandStream::SetTarget(vk::CommandBuffer cmdbuf) {
    std::scoped_lock lk{mutex};
    ASSERT_MSG(write_pos == published && published == consumed,
               "T1 recorder: SetTarget while busy (written {:#x}, published {:#x}, consumed {:#x})",
               write_pos, published, consumed);
    target = cmdbuf;
}

std::byte* CommandStream::Reserve(PacketType type, RecordFn fn, size_t payload_size) {
    const u64 size = Common::AlignUp(sizeof(PacketHeader) + payload_size, PacketAlign);
    ASSERT_MSG(size <= MaxPacketSize,
               "T1 recorder: packet type {} of {} bytes exceeds the {} byte limit",
               static_cast<u16>(type), size, MaxPacketSize);
    u64 offset = write_pos & RingMask;
    const u64 pad = offset + size > RingSize ? RingSize - offset : 0;
    if (RingSize - (write_pos - consumed_cache) < pad + size) [[unlikely]] {
        WaitForSpace(pad + size);
    }
    if (pad != 0) {
        new (ring + offset) PacketHeader{
            .fn = nullptr,
            .size = static_cast<u32>(pad),
            .type = static_cast<u16>(PacketType::Wrap),
        };
        write_pos += pad;
        ++packets_written;
        offset = 0;
    }
    new (ring + offset) PacketHeader{
        .fn = fn,
        .size = static_cast<u32>(size),
        .type = static_cast<u16>(type),
    };
    write_pos += size;
    ++packets_written;
    return ring + offset + sizeof(PacketHeader);
}

void CommandStream::WaitForSpace(u64 required) {
    {
        std::scoped_lock lk{mutex};
        consumed_cache = consumed;
    }
    if (RingSize - (write_pos - consumed_cache) >= required) {
        return;
    }
    // The recorder can only free space it has been handed.
    Publish();
    const auto start = Clock::now();
    {
        std::unique_lock lk{mutex};
        producer_waiting = true;
        done_cv.wait(lk, [&] { return RingSize - (write_pos - consumed) >= required; });
        producer_waiting = false;
        consumed_cache = consumed;
    }
    ++metrics.backpressure_waits;
    metrics.backpressure_wait_ns += ElapsedNs(start);
}

void CommandStream::Publish() {
    if (write_pos == published_local) {
        return;
    }
    if (inline_mode) [[unlikely]] {
        std::scoped_lock lk{mutex};
        packets_consumed += RecordBatch(target, consumed, write_pos);
        published = consumed = write_pos;
        published_local = consumed_cache = write_pos;
        return;
    }
    bool wake;
    {
        std::scoped_lock lk{mutex};
        published = write_pos;
        wake = recorder_sleeping;
        metrics.peak_bytes = std::max(metrics.peak_bytes, write_pos - consumed);
        metrics.peak_packets = std::max(metrics.peak_packets, packets_written - packets_consumed);
    }
    published_hint.store(write_pos, std::memory_order_relaxed);
    if (wake) {
        work_cv.notify_one();
    }
    published_local = write_pos;
    published_since_drain = true;
}

void CommandStream::EndTail() {
    if (producer_thread == std::thread::id{}) [[unlikely]] {
        producer_thread = std::this_thread::get_id();
    }
    ASSERT_MSG(producer_thread == std::this_thread::get_id(),
               "T1 recorder: draw tail streamed from a second thread");
    Publish();
    if (sync_mode) [[unlikely]] {
        DrainSlow(DrainReason::CommandBuffer);
    }
    ++metrics.draws;
    if (++total_draws % MetricsInterval == 0) {
        ReportMetrics();
    }
}

void CommandStream::DrainSlow(DrainReason reason) {
    Publish();
    const auto start = Clock::now();
    {
        std::unique_lock lk{mutex};
        if (consumed != published) {
            producer_waiting = true;
            done_cv.wait(lk, [&] { return consumed == published; });
            producer_waiting = false;
        }
        consumed_cache = consumed;
    }
    published_since_drain = false;
    ++metrics.drains[static_cast<size_t>(reason)];
    metrics.drain_wait_ns += ElapsedNs(start);
}

void CommandStream::RecorderThread(std::stop_token stoken) {
    Common::SetCurrentThreadName("shadPS4:GpuRecorder");
    Common::PinCurrentThreadToCore(1);
    Diag::RegisterRecorderThread();

    u64 pos = 0;
    std::unique_lock lk{mutex};
    while (true) {
        if (published == pos) {
            lk.unlock();
            const auto spin_end = Clock::now() + RecorderSpin;
            while (published_hint.load(std::memory_order_relaxed) == pos &&
                   !stoken.stop_requested() && Clock::now() < spin_end) {
                std::this_thread::yield();
            }
            lk.lock();
        }
        if (published == pos) {
            recorder_sleeping = true;
            const bool has_work = work_cv.wait(lk, stoken, [&] { return published != pos; });
            recorder_sleeping = false;
            if (!has_work) {
                break;
            }
        }
        const u64 end = published;
        const vk::CommandBuffer cmdbuf = target;
        lk.unlock();
        const auto start = Clock::now();
        const u64 num_packets = RecordBatch(cmdbuf, pos, end);
        const u64 busy_ns = ElapsedNs(start);
        lk.lock();
        recorder_busy_ns += busy_ns;
        consumed = end;
        packets_consumed += num_packets;
        if (producer_waiting) {
            done_cv.notify_one();
        }
        pos = end;
    }
}

u64 CommandStream::RecordBatch(vk::CommandBuffer cmdbuf, u64 begin, u64 end) {
    u64 pos = begin;
    u64 num_packets = 0;
    u16 type = 0;
    try {
        while (pos != end) {
            const u64 offset = pos & RingMask;
            const auto* header = PayloadAt<PacketHeader>(ring, offset);
            const bool valid = header->type < static_cast<u16>(PacketType::Count) &&
                               header->size >= sizeof(PacketHeader) &&
                               header->size % PacketAlign == 0 &&
                               offset + header->size <= RingSize && header->size <= end - pos &&
                               (header->fn != nullptr ||
                                header->type == static_cast<u16>(PacketType::Wrap));
            ASSERT_MSG(valid,
                       "T1 recorder: bad packet type {} size {} at offset {:#x} (published {:#x}, "
                       "consumed {:#x})",
                       header->type, header->size, offset, end, begin);
            if (!valid) {
                break;
            }
            type = header->type;
            if (header->type != static_cast<u16>(PacketType::Wrap)) {
                header->fn(cmdbuf, ring + offset + sizeof(PacketHeader));
            }
            pos += header->size;
            ++num_packets;
        }
    } catch (...) {
        LOG_CRITICAL(Render_Vulkan,
                     "T1 recorder: exception while recording packet type {} at offset {:#x} "
                     "(published {:#x}, consumed {:#x})",
                     type, pos & RingMask, end, begin);
        throw;
    }
    return num_packets;
}

void CommandStream::ReportMetrics() {
    const auto now = Clock::now();
    const double secs = std::max(std::chrono::duration<double>(now - metrics.start).count(), 1e-9);
    const u64 busy_ns = [&] {
        std::scoped_lock lk{mutex};
        return recorder_busy_ns;
    }();
    const u64 bytes = write_pos - metrics.bytes_start;
    const u64 packets = packets_written - metrics.packets_start;
    std::string drains;
    for (size_t i = 0; i < metrics.drains.size(); ++i) {
        drains += fmt::format(" {}={:.0f}", DrainReasonNames[i], double(metrics.drains[i]) / secs);
    }
    LOG_INFO(Render_Vulkan,
             "T1 recorder: {:.2f} s, {:.0f} draws/s, {:.0f} packets/s, {:.1f} MiB/s, peak queue {} "
             "bytes / {} packets, drains/s:{}, drain wait {:.2f} ms/s, backpressure {:.1f} waits/s "
             "{:.2f} ms/s, recorder busy {:.1f}%, {:.3f} push-descriptor copies/draw",
             secs, double(metrics.draws) / secs, double(packets) / secs,
             double(bytes) / (1024.0 * 1024.0) / secs, metrics.peak_bytes, metrics.peak_packets,
             drains, double(metrics.drain_wait_ns) / 1e6 / secs,
             double(metrics.backpressure_waits) / secs,
             double(metrics.backpressure_wait_ns) / 1e6 / secs,
             100.0 * double(busy_ns - metrics.busy_ns_start) / (secs * 1e9),
             double(metrics.push_descriptor_copies) / double(std::max<u64>(metrics.draws, 1)));
    metrics = Metrics{};
    metrics.start = now;
    metrics.busy_ns_start = busy_ns;
    metrics.bytes_start = write_pos;
    metrics.packets_start = packets_written;
}

// Writer

template <typename F, typename... Args>
void CommandStream::Writer::Call(PacketType type, Args... args) {
    using Payload = std::tuple<Args...>;
    static_assert(std::is_trivially_destructible_v<Payload> && alignof(Payload) <= PacketAlign);
    const RecordFn fn = [](vk::CommandBuffer cmdbuf, const std::byte* data) {
        std::apply([cmdbuf](const Args&... a) { F{}(cmdbuf, a...); },
                   *PayloadAt<Payload>(data, 0));
    };
    new (stream.Reserve(type, fn, sizeof(Payload))) Payload{args...};
}

void CommandStream::Writer::pushConstants(vk::PipelineLayout layout,
                                          vk::ShaderStageFlags stage_flags, u32 offset, u32 size,
                                          const void* values) {
    struct alignas(8) Payload {
        vk::PipelineLayout layout;
        vk::ShaderStageFlags stage_flags;
        u32 offset;
        u32 size;
    };
    const RecordFn fn = [](vk::CommandBuffer cmdbuf, const std::byte* data) {
        const auto& p = *PayloadAt<Payload>(data, 0);
        cmdbuf.pushConstants(p.layout, p.stage_flags, p.offset, p.size, data + sizeof(Payload));
    };
    std::byte* data = stream.Reserve(PacketType::PushConstants, fn, sizeof(Payload) + size);
    new (data) Payload{layout, stage_flags, offset, size};
    std::memcpy(data + sizeof(Payload), values, size);
}

void CommandStream::Writer::pushDescriptorSetKHR(
    vk::PipelineBindPoint bind_point, vk::PipelineLayout layout, u32 set,
    vk::ArrayProxy<const vk::WriteDescriptorSet> const& writes) {
    struct alignas(8) Payload {
        vk::PipelineBindPoint bind_point;
        vk::PipelineLayout layout;
        u32 set;
        u32 num_writes;
    };
    size_t payload_size = sizeof(Payload) + ArrayBytes(writes.size(), sizeof(vk::WriteDescriptorSet));
    for (const auto& write : writes) {
        ASSERT_MSG(write.pNext == nullptr, "T1 recorder: push descriptor write with pNext");
        payload_size += ArrayBytes(write.descriptorCount,
                                   DescriptorElemSize(GetDescriptorKind(write.descriptorType)));
    }
    const RecordFn fn = [](vk::CommandBuffer cmdbuf, const std::byte* data) {
        const auto& p = *PayloadAt<Payload>(data, 0);
        cmdbuf.pushDescriptorSetKHR(p.bind_point, p.layout, p.set, p.num_writes,
                                    PayloadAt<vk::WriteDescriptorSet>(data, sizeof(Payload)));
    };
    std::byte* data = stream.Reserve(PacketType::PushDescriptorSet, fn, payload_size);
    new (data) Payload{bind_point, layout, set, writes.size()};
    size_t offset = sizeof(Payload);
    auto* dst_writes = CopyArray(data, offset, writes.data(), writes.size());
    for (u32 i = 0; i < writes.size(); ++i) {
        auto& write = dst_writes[i];
        const auto kind = GetDescriptorKind(write.descriptorType);
        const auto* src_images = write.pImageInfo;
        const auto* src_buffers = write.pBufferInfo;
        const auto* src_texels = write.pTexelBufferView;
        write.pImageInfo = nullptr;
        write.pBufferInfo = nullptr;
        write.pTexelBufferView = nullptr;
        switch (kind) {
        case DescriptorKind::Image:
            write.pImageInfo = CopyArray(data, offset, src_images, write.descriptorCount);
            break;
        case DescriptorKind::Buffer:
            write.pBufferInfo = CopyArray(data, offset, src_buffers, write.descriptorCount);
            break;
        case DescriptorKind::TexelBuffer:
            write.pTexelBufferView = CopyArray(data, offset, src_texels, write.descriptorCount);
            break;
        }
    }
    ++stream.metrics.push_descriptor_copies;
}

void CommandStream::Writer::pushDescriptorSetWithTemplateKHR(
    vk::DescriptorUpdateTemplate update_template, vk::PipelineLayout layout, u32 set,
    const void* data, size_t size) {
    struct alignas(8) Payload {
        vk::DescriptorUpdateTemplate update_template;
        vk::PipelineLayout layout;
        u32 set;
    };
    const RecordFn fn = [](vk::CommandBuffer cmdbuf, const std::byte* payload) {
        const auto& p = *PayloadAt<Payload>(payload, 0);
        // The cast selects the pData overload; a std::byte* would bind vulkan-hpp's
        // `DataType const&` template, which passes the address of the pointer instead.
        cmdbuf.pushDescriptorSetWithTemplateKHR(
            p.update_template, p.layout, p.set,
            static_cast<const void*>(payload + sizeof(Payload)));
    };
    std::byte* dst =
        stream.Reserve(PacketType::PushDescriptorSetWithTemplate, fn, sizeof(Payload) + size);
    new (dst) Payload{update_template, layout, set};
    std::memcpy(dst + sizeof(Payload), data, size);
}

void CommandStream::Writer::bindDescriptorSets(
    vk::PipelineBindPoint bind_point, vk::PipelineLayout layout, u32 first_set,
    vk::ArrayProxy<const vk::DescriptorSet> const& sets,
    vk::ArrayProxy<const u32> const& dynamic_offsets) {
    struct alignas(8) Payload {
        vk::PipelineBindPoint bind_point;
        vk::PipelineLayout layout;
        u32 first_set;
        u32 num_sets;
        u32 num_offsets;
    };
    const RecordFn fn = [](vk::CommandBuffer cmdbuf, const std::byte* data) {
        const auto& p = *PayloadAt<Payload>(data, 0);
        const size_t offsets_at = sizeof(Payload) + ArrayBytes(p.num_sets, sizeof(vk::DescriptorSet));
        cmdbuf.bindDescriptorSets(p.bind_point, p.layout, p.first_set, p.num_sets,
                                  PayloadAt<vk::DescriptorSet>(data, sizeof(Payload)),
                                  p.num_offsets,
                                  p.num_offsets ? PayloadAt<u32>(data, offsets_at) : nullptr);
    };
    std::byte* data = stream.Reserve(PacketType::BindDescriptorSets, fn,
                                     sizeof(Payload) +
                                         ArrayBytes(sets.size(), sizeof(vk::DescriptorSet)) +
                                         ArrayBytes(dynamic_offsets.size(), sizeof(u32)));
    new (data) Payload{bind_point, layout, first_set, sets.size(), dynamic_offsets.size()};
    size_t offset = sizeof(Payload);
    CopyArray(data, offset, sets.data(), sets.size());
    CopyArray(data, offset, dynamic_offsets.data(), dynamic_offsets.size());
}

void CommandStream::Writer::setVertexInputEXT(
    vk::ArrayProxy<const vk::VertexInputBindingDescription2EXT> const& bindings,
    vk::ArrayProxy<const vk::VertexInputAttributeDescription2EXT> const& attributes) {
    struct alignas(8) Payload {
        u32 num_bindings;
        u32 num_attributes;
    };
    for (const auto& binding : bindings) {
        ASSERT_MSG(binding.pNext == nullptr, "T1 recorder: vertex binding with pNext");
    }
    for (const auto& attribute : attributes) {
        ASSERT_MSG(attribute.pNext == nullptr, "T1 recorder: vertex attribute with pNext");
    }
    const RecordFn fn = [](vk::CommandBuffer cmdbuf, const std::byte* data) {
        const auto& p = *PayloadAt<Payload>(data, 0);
        const size_t attributes_at =
            sizeof(Payload) +
            ArrayBytes(p.num_bindings, sizeof(vk::VertexInputBindingDescription2EXT));
        cmdbuf.setVertexInputEXT(
            p.num_bindings, PayloadAt<vk::VertexInputBindingDescription2EXT>(data, sizeof(Payload)),
            p.num_attributes,
            PayloadAt<vk::VertexInputAttributeDescription2EXT>(data, attributes_at));
    };
    std::byte* data = stream.Reserve(
        PacketType::SetVertexInput, fn,
        sizeof(Payload) +
            ArrayBytes(bindings.size(), sizeof(vk::VertexInputBindingDescription2EXT)) +
            ArrayBytes(attributes.size(), sizeof(vk::VertexInputAttributeDescription2EXT)));
    new (data) Payload{bindings.size(), attributes.size()};
    size_t offset = sizeof(Payload);
    CopyArray(data, offset, bindings.data(), bindings.size());
    CopyArray(data, offset, attributes.data(), attributes.size());
}

void CommandStream::Writer::bindVertexBuffers(u32 first_binding, u32 binding_count,
                                              const vk::Buffer* buffers,
                                              const vk::DeviceSize* offsets) {
    struct alignas(8) Payload {
        u32 first_binding;
        u32 binding_count;
    };
    const RecordFn fn = [](vk::CommandBuffer cmdbuf, const std::byte* data) {
        const auto& p = *PayloadAt<Payload>(data, 0);
        const size_t array_bytes = ArrayBytes(p.binding_count, 8);
        cmdbuf.bindVertexBuffers(p.first_binding, p.binding_count,
                                 PayloadAt<vk::Buffer>(data, sizeof(Payload)),
                                 PayloadAt<vk::DeviceSize>(data, sizeof(Payload) + array_bytes));
    };
    std::byte* data = stream.Reserve(PacketType::BindVertexBuffers, fn,
                                     sizeof(Payload) + 2 * ArrayBytes(binding_count, 8));
    new (data) Payload{first_binding, binding_count};
    size_t offset = sizeof(Payload);
    CopyArray(data, offset, buffers, binding_count);
    CopyArray(data, offset, offsets, binding_count);
}

void CommandStream::Writer::bindVertexBuffers2(u32 first_binding, u32 binding_count,
                                               const vk::Buffer* buffers,
                                               const vk::DeviceSize* offsets,
                                               const vk::DeviceSize* sizes,
                                               const vk::DeviceSize* strides) {
    struct alignas(8) Payload {
        u32 first_binding;
        u32 binding_count;
        bool has_sizes;
        bool has_strides;
    };
    const RecordFn fn = [](vk::CommandBuffer cmdbuf, const std::byte* data) {
        const auto& p = *PayloadAt<Payload>(data, 0);
        const size_t array_bytes = ArrayBytes(p.binding_count, 8);
        size_t offset = sizeof(Payload);
        const auto* buffers = PayloadAt<vk::Buffer>(data, offset);
        offset += array_bytes;
        const auto* offsets = PayloadAt<vk::DeviceSize>(data, offset);
        offset += array_bytes;
        const vk::DeviceSize* sizes = nullptr;
        if (p.has_sizes) {
            sizes = PayloadAt<vk::DeviceSize>(data, offset);
            offset += array_bytes;
        }
        const vk::DeviceSize* strides =
            p.has_strides ? PayloadAt<vk::DeviceSize>(data, offset) : nullptr;
        cmdbuf.bindVertexBuffers2(p.first_binding, p.binding_count, buffers, offsets, sizes,
                                  strides);
    };
    const size_t num_arrays = 2 + (sizes ? 1 : 0) + (strides ? 1 : 0);
    std::byte* data = stream.Reserve(PacketType::BindVertexBuffers2, fn,
                                     sizeof(Payload) + num_arrays * ArrayBytes(binding_count, 8));
    new (data) Payload{first_binding, binding_count, sizes != nullptr, strides != nullptr};
    size_t offset = sizeof(Payload);
    CopyArray(data, offset, buffers, binding_count);
    CopyArray(data, offset, offsets, binding_count);
    if (sizes) {
        CopyArray(data, offset, sizes, binding_count);
    }
    if (strides) {
        CopyArray(data, offset, strides, binding_count);
    }
}

void CommandStream::Writer::bindIndexBuffer(vk::Buffer buffer, vk::DeviceSize offset,
                                            vk::IndexType index_type) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::Buffer b, vk::DeviceSize o, vk::IndexType t) {
            c.bindIndexBuffer(b, o, t);
        }
    };
    Call<F>(PacketType::BindIndexBuffer, buffer, offset, index_type);
}

void CommandStream::Writer::setViewportWithCount(
    vk::ArrayProxy<const vk::Viewport> const& viewports) {
    struct alignas(8) Payload {
        u32 count;
    };
    const RecordFn fn = [](vk::CommandBuffer cmdbuf, const std::byte* data) {
        const auto& p = *PayloadAt<Payload>(data, 0);
        cmdbuf.setViewportWithCount(p.count, PayloadAt<vk::Viewport>(data, sizeof(Payload)));
    };
    std::byte* data = stream.Reserve(PacketType::SetViewportWithCount, fn,
                                     sizeof(Payload) +
                                         ArrayBytes(viewports.size(), sizeof(vk::Viewport)));
    new (data) Payload{viewports.size()};
    size_t offset = sizeof(Payload);
    CopyArray(data, offset, viewports.data(), viewports.size());
}

void CommandStream::Writer::setScissorWithCount(vk::ArrayProxy<const vk::Rect2D> const& scissors) {
    struct alignas(8) Payload {
        u32 count;
    };
    const RecordFn fn = [](vk::CommandBuffer cmdbuf, const std::byte* data) {
        const auto& p = *PayloadAt<Payload>(data, 0);
        cmdbuf.setScissorWithCount(p.count, PayloadAt<vk::Rect2D>(data, sizeof(Payload)));
    };
    std::byte* data =
        stream.Reserve(PacketType::SetScissorWithCount, fn,
                       sizeof(Payload) + ArrayBytes(scissors.size(), sizeof(vk::Rect2D)));
    new (data) Payload{scissors.size()};
    size_t offset = sizeof(Payload);
    CopyArray(data, offset, scissors.data(), scissors.size());
}

void CommandStream::Writer::setDepthTestEnable(vk::Bool32 enable) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::Bool32 e) {
            c.setDepthTestEnable(e);
        }
    };
    Call<F>(PacketType::SetDepthTestEnable, enable);
}

void CommandStream::Writer::setDepthWriteEnable(vk::Bool32 enable) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::Bool32 e) {
            c.setDepthWriteEnable(e);
        }
    };
    Call<F>(PacketType::SetDepthWriteEnable, enable);
}

void CommandStream::Writer::setDepthCompareOp(vk::CompareOp compare_op) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::CompareOp op) {
            c.setDepthCompareOp(op);
        }
    };
    Call<F>(PacketType::SetDepthCompareOp, compare_op);
}

void CommandStream::Writer::setDepthBoundsTestEnable(vk::Bool32 enable) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::Bool32 e) {
            c.setDepthBoundsTestEnable(e);
        }
    };
    Call<F>(PacketType::SetDepthBoundsTestEnable, enable);
}

void CommandStream::Writer::setDepthBounds(float min_depth_bounds, float max_depth_bounds) {
    struct F {
        void operator()(vk::CommandBuffer c, float min, float max) {
            c.setDepthBounds(min, max);
        }
    };
    Call<F>(PacketType::SetDepthBounds, min_depth_bounds, max_depth_bounds);
}

void CommandStream::Writer::setDepthBiasEnable(vk::Bool32 enable) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::Bool32 e) {
            c.setDepthBiasEnable(e);
        }
    };
    Call<F>(PacketType::SetDepthBiasEnable, enable);
}

void CommandStream::Writer::setDepthBias(float constant_factor, float clamp, float slope_factor) {
    struct F {
        void operator()(vk::CommandBuffer c, float constant, float clamp_, float slope) {
            c.setDepthBias(constant, clamp_, slope);
        }
    };
    Call<F>(PacketType::SetDepthBias, constant_factor, clamp, slope_factor);
}

void CommandStream::Writer::setStencilTestEnable(vk::Bool32 enable) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::Bool32 e) {
            c.setStencilTestEnable(e);
        }
    };
    Call<F>(PacketType::SetStencilTestEnable, enable);
}

void CommandStream::Writer::setStencilOp(vk::StencilFaceFlags face_mask, vk::StencilOp fail_op,
                                         vk::StencilOp pass_op, vk::StencilOp depth_fail_op,
                                         vk::CompareOp compare_op) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::StencilFaceFlags face, vk::StencilOp fail,
                        vk::StencilOp pass, vk::StencilOp depth_fail, vk::CompareOp op) {
            c.setStencilOp(face, fail, pass, depth_fail, op);
        }
    };
    Call<F>(PacketType::SetStencilOp, face_mask, fail_op, pass_op, depth_fail_op, compare_op);
}

void CommandStream::Writer::setStencilReference(vk::StencilFaceFlags face_mask, u32 reference) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::StencilFaceFlags face, u32 value) {
            c.setStencilReference(face, value);
        }
    };
    Call<F>(PacketType::SetStencilReference, face_mask, reference);
}

void CommandStream::Writer::setStencilWriteMask(vk::StencilFaceFlags face_mask, u32 write_mask) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::StencilFaceFlags face, u32 value) {
            c.setStencilWriteMask(face, value);
        }
    };
    Call<F>(PacketType::SetStencilWriteMask, face_mask, write_mask);
}

void CommandStream::Writer::setStencilCompareMask(vk::StencilFaceFlags face_mask,
                                                  u32 compare_mask) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::StencilFaceFlags face, u32 value) {
            c.setStencilCompareMask(face, value);
        }
    };
    Call<F>(PacketType::SetStencilCompareMask, face_mask, compare_mask);
}

void CommandStream::Writer::setPrimitiveRestartEnable(vk::Bool32 enable) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::Bool32 e) {
            c.setPrimitiveRestartEnable(e);
        }
    };
    Call<F>(PacketType::SetPrimitiveRestartEnable, enable);
}

void CommandStream::Writer::setRasterizerDiscardEnable(vk::Bool32 enable) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::Bool32 e) {
            c.setRasterizerDiscardEnable(e);
        }
    };
    Call<F>(PacketType::SetRasterizerDiscardEnable, enable);
}

void CommandStream::Writer::setCullMode(vk::CullModeFlags cull_mode) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::CullModeFlags mode) {
            c.setCullMode(mode);
        }
    };
    Call<F>(PacketType::SetCullMode, cull_mode);
}

void CommandStream::Writer::setFrontFace(vk::FrontFace front_face) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::FrontFace face) {
            c.setFrontFace(face);
        }
    };
    Call<F>(PacketType::SetFrontFace, front_face);
}

void CommandStream::Writer::setBlendConstants(const float blend_constants[4]) {
    struct F {
        void operator()(vk::CommandBuffer c, const std::array<float, 4>& constants) {
            c.setBlendConstants(constants.data());
        }
    };
    Call<F>(PacketType::SetBlendConstants,
            std::array<float, 4>{blend_constants[0], blend_constants[1], blend_constants[2],
                                 blend_constants[3]});
}

void CommandStream::Writer::setColorWriteMaskEXT(
    u32 first_attachment, vk::ArrayProxy<const vk::ColorComponentFlags> const& masks) {
    struct alignas(8) Payload {
        u32 first_attachment;
        u32 count;
    };
    const RecordFn fn = [](vk::CommandBuffer cmdbuf, const std::byte* data) {
        const auto& p = *PayloadAt<Payload>(data, 0);
        cmdbuf.setColorWriteMaskEXT(p.first_attachment, p.count,
                                    PayloadAt<vk::ColorComponentFlags>(data, sizeof(Payload)));
    };
    std::byte* data =
        stream.Reserve(PacketType::SetColorWriteMask, fn,
                       sizeof(Payload) + ArrayBytes(masks.size(), sizeof(vk::ColorComponentFlags)));
    new (data) Payload{first_attachment, masks.size()};
    size_t offset = sizeof(Payload);
    CopyArray(data, offset, masks.data(), masks.size());
}

void CommandStream::Writer::setLineWidth(float line_width) {
    struct F {
        void operator()(vk::CommandBuffer c, float width) {
            c.setLineWidth(width);
        }
    };
    Call<F>(PacketType::SetLineWidth, line_width);
}

void CommandStream::Writer::setAttachmentFeedbackLoopEnableEXT(vk::ImageAspectFlags aspect_mask) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::ImageAspectFlags mask) {
            c.setAttachmentFeedbackLoopEnableEXT(mask);
        }
    };
    Call<F>(PacketType::SetAttachmentFeedbackLoopEnable, aspect_mask);
}

void CommandStream::Writer::setPolygonModeEXT(vk::PolygonMode polygon_mode) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::PolygonMode mode) {
            c.setPolygonModeEXT(mode);
        }
    };
    Call<F>(PacketType::SetPolygonMode, polygon_mode);
}

void CommandStream::Writer::setDepthClampEnableEXT(vk::Bool32 enable) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::Bool32 e) {
            c.setDepthClampEnableEXT(e);
        }
    };
    Call<F>(PacketType::SetDepthClampEnable, enable);
}

void CommandStream::Writer::setColorBlendEnableEXT(
    u32 first_attachment, vk::ArrayProxy<const vk::Bool32> const& enables) {
    struct alignas(8) Payload {
        u32 first_attachment;
        u32 count;
    };
    const RecordFn fn = [](vk::CommandBuffer cmdbuf, const std::byte* data) {
        const auto& p = *PayloadAt<Payload>(data, 0);
        cmdbuf.setColorBlendEnableEXT(p.first_attachment, p.count,
                                      PayloadAt<vk::Bool32>(data, sizeof(Payload)));
    };
    std::byte* data =
        stream.Reserve(PacketType::SetColorBlendEnable, fn,
                       sizeof(Payload) + ArrayBytes(enables.size(), sizeof(vk::Bool32)));
    new (data) Payload{first_attachment, enables.size()};
    size_t offset = sizeof(Payload);
    CopyArray(data, offset, enables.data(), enables.size());
}

void CommandStream::Writer::setColorBlendEquationEXT(
    u32 first_attachment, vk::ArrayProxy<const vk::ColorBlendEquationEXT> const& equations) {
    struct alignas(8) Payload {
        u32 first_attachment;
        u32 count;
    };
    const RecordFn fn = [](vk::CommandBuffer cmdbuf, const std::byte* data) {
        const auto& p = *PayloadAt<Payload>(data, 0);
        cmdbuf.setColorBlendEquationEXT(
            p.first_attachment, p.count,
            PayloadAt<vk::ColorBlendEquationEXT>(data, sizeof(Payload)));
    };
    std::byte* data = stream.Reserve(
        PacketType::SetColorBlendEquation, fn,
        sizeof(Payload) + ArrayBytes(equations.size(), sizeof(vk::ColorBlendEquationEXT)));
    new (data) Payload{first_attachment, equations.size()};
    size_t offset = sizeof(Payload);
    CopyArray(data, offset, equations.data(), equations.size());
}

void CommandStream::Writer::setPrimitiveTopology(vk::PrimitiveTopology topology) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::PrimitiveTopology t) {
            c.setPrimitiveTopology(t);
        }
    };
    Call<F>(PacketType::SetPrimitiveTopology, topology);
}

void CommandStream::Writer::beginRendering(const vk::RenderingInfo& rendering_info) {
    ASSERT_MSG(rendering_info.pNext == nullptr, "T1 recorder: RenderingInfo with pNext");
    const u32 num_colors = rendering_info.colorAttachmentCount;
    const bool has_depth = rendering_info.pDepthAttachment != nullptr;
    const bool has_stencil = rendering_info.pStencilAttachment != nullptr;
    const auto check = [](const vk::RenderingAttachmentInfo& attachment) {
        ASSERT_MSG(attachment.pNext == nullptr, "T1 recorder: rendering attachment with pNext");
    };
    for (u32 i = 0; i < num_colors; ++i) {
        check(rendering_info.pColorAttachments[i]);
    }
    if (has_depth) {
        check(*rendering_info.pDepthAttachment);
    }
    if (has_stencil) {
        check(*rendering_info.pStencilAttachment);
    }
    const RecordFn fn = [](vk::CommandBuffer cmdbuf, const std::byte* data) {
        cmdbuf.beginRendering(*PayloadAt<vk::RenderingInfo>(data, 0));
    };
    const size_t attachment_bytes =
        ArrayBytes(num_colors + (has_depth ? 1 : 0) + (has_stencil ? 1 : 0),
                   sizeof(vk::RenderingAttachmentInfo));
    std::byte* data = stream.Reserve(PacketType::BeginRendering, fn,
                                     ArrayBytes(1, sizeof(vk::RenderingInfo)) + attachment_bytes);
    size_t offset = 0;
    auto* info = CopyArray(data, offset, &rendering_info, 1);
    info->pColorAttachments =
        num_colors ? CopyArray(data, offset, rendering_info.pColorAttachments, num_colors)
                   : nullptr;
    if (has_depth) {
        info->pDepthAttachment = CopyArray(data, offset, rendering_info.pDepthAttachment, 1);
    }
    if (has_stencil) {
        info->pStencilAttachment = CopyArray(data, offset, rendering_info.pStencilAttachment, 1);
    }
}

void CommandStream::Writer::endRendering() {
    struct F {
        void operator()(vk::CommandBuffer c) {
            c.endRendering();
        }
    };
    Call<F>(PacketType::EndRendering);
}

void CommandStream::Writer::bindPipeline(vk::PipelineBindPoint bind_point,
                                         vk::Pipeline pipeline) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::PipelineBindPoint point, vk::Pipeline p) {
            c.bindPipeline(point, p);
        }
    };
    Call<F>(PacketType::BindPipeline, bind_point, pipeline);
}

void CommandStream::Writer::draw(u32 vertex_count, u32 instance_count, u32 first_vertex,
                                 u32 first_instance) {
    struct F {
        void operator()(vk::CommandBuffer c, u32 vertices, u32 instances, u32 first_v,
                        u32 first_i) {
            c.draw(vertices, instances, first_v, first_i);
        }
    };
    Call<F>(PacketType::Draw, vertex_count, instance_count, first_vertex, first_instance);
}

void CommandStream::Writer::drawIndexed(u32 index_count, u32 instance_count, u32 first_index,
                                        s32 vertex_offset, u32 first_instance) {
    struct F {
        void operator()(vk::CommandBuffer c, u32 indices, u32 instances, u32 first, s32 offset,
                        u32 first_i) {
            c.drawIndexed(indices, instances, first, offset, first_i);
        }
    };
    Call<F>(PacketType::DrawIndexed, index_count, instance_count, first_index, vertex_offset,
            first_instance);
}

void CommandStream::Writer::drawIndirect(vk::Buffer buffer, vk::DeviceSize offset, u32 draw_count,
                                         u32 stride) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::Buffer b, vk::DeviceSize o, u32 count,
                        u32 stride_) {
            c.drawIndirect(b, o, count, stride_);
        }
    };
    Call<F>(PacketType::DrawIndirect, buffer, offset, draw_count, stride);
}

void CommandStream::Writer::drawIndexedIndirect(vk::Buffer buffer, vk::DeviceSize offset,
                                                u32 draw_count, u32 stride) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::Buffer b, vk::DeviceSize o, u32 count,
                        u32 stride_) {
            c.drawIndexedIndirect(b, o, count, stride_);
        }
    };
    Call<F>(PacketType::DrawIndexedIndirect, buffer, offset, draw_count, stride);
}

void CommandStream::Writer::drawIndirectCount(vk::Buffer buffer, vk::DeviceSize offset,
                                              vk::Buffer count_buffer, vk::DeviceSize count_offset,
                                              u32 max_draw_count, u32 stride) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::Buffer b, vk::DeviceSize o, vk::Buffer cb,
                        vk::DeviceSize co, u32 max_count, u32 stride_) {
            c.drawIndirectCount(b, o, cb, co, max_count, stride_);
        }
    };
    Call<F>(PacketType::DrawIndirectCount, buffer, offset, count_buffer, count_offset,
            max_draw_count, stride);
}

void CommandStream::Writer::drawIndexedIndirectCount(vk::Buffer buffer, vk::DeviceSize offset,
                                                     vk::Buffer count_buffer,
                                                     vk::DeviceSize count_offset,
                                                     u32 max_draw_count, u32 stride) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::Buffer b, vk::DeviceSize o, vk::Buffer cb,
                        vk::DeviceSize co, u32 max_count, u32 stride_) {
            c.drawIndexedIndirectCount(b, o, cb, co, max_count, stride_);
        }
    };
    Call<F>(PacketType::DrawIndexedIndirectCount, buffer, offset, count_buffer, count_offset,
            max_draw_count, stride);
}

void CommandStream::Writer::pipelineBarrier2(const vk::DependencyInfo& dependency_info) {
    ASSERT_MSG(dependency_info.pNext == nullptr, "T1 recorder: DependencyInfo with pNext");
    const u32 num_memory = dependency_info.memoryBarrierCount;
    const u32 num_buffers = dependency_info.bufferMemoryBarrierCount;
    const u32 num_images = dependency_info.imageMemoryBarrierCount;
    for (u32 i = 0; i < num_memory; ++i) {
        ASSERT_MSG(dependency_info.pMemoryBarriers[i].pNext == nullptr,
                   "T1 recorder: memory barrier with pNext");
    }
    for (u32 i = 0; i < num_buffers; ++i) {
        ASSERT_MSG(dependency_info.pBufferMemoryBarriers[i].pNext == nullptr,
                   "T1 recorder: buffer barrier with pNext");
    }
    for (u32 i = 0; i < num_images; ++i) {
        ASSERT_MSG(dependency_info.pImageMemoryBarriers[i].pNext == nullptr,
                   "T1 recorder: image barrier with pNext");
    }
    const RecordFn fn = [](vk::CommandBuffer cmdbuf, const std::byte* data) {
        cmdbuf.pipelineBarrier2(*PayloadAt<vk::DependencyInfo>(data, 0));
    };
    std::byte* data = stream.Reserve(
        PacketType::PipelineBarrier2, fn,
        ArrayBytes(1, sizeof(vk::DependencyInfo)) +
            ArrayBytes(num_memory, sizeof(vk::MemoryBarrier2)) +
            ArrayBytes(num_buffers, sizeof(vk::BufferMemoryBarrier2)) +
            ArrayBytes(num_images, sizeof(vk::ImageMemoryBarrier2)));
    size_t offset = 0;
    auto* info = CopyArray(data, offset, &dependency_info, 1);
    info->pMemoryBarriers =
        num_memory ? CopyArray(data, offset, dependency_info.pMemoryBarriers, num_memory) : nullptr;
    info->pBufferMemoryBarriers =
        num_buffers ? CopyArray(data, offset, dependency_info.pBufferMemoryBarriers, num_buffers)
                    : nullptr;
    info->pImageMemoryBarriers =
        num_images ? CopyArray(data, offset, dependency_info.pImageMemoryBarriers, num_images)
                   : nullptr;
}

void CommandStream::Writer::dispatch(u32 group_count_x, u32 group_count_y, u32 group_count_z) {
    struct F {
        void operator()(vk::CommandBuffer c, u32 x, u32 y, u32 z) {
            c.dispatch(x, y, z);
        }
    };
    Call<F>(PacketType::Dispatch, group_count_x, group_count_y, group_count_z);
}

void CommandStream::Writer::dispatchIndirect(vk::Buffer buffer, vk::DeviceSize offset) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::Buffer b, vk::DeviceSize o) {
            c.dispatchIndirect(b, o);
        }
    };
    Call<F>(PacketType::DispatchIndirect, buffer, offset);
}

void CommandStream::Writer::copyBuffer(vk::Buffer src, vk::Buffer dst,
                                       std::span<const vk::BufferCopy> regions) {
    struct alignas(8) Payload {
        vk::Buffer src;
        vk::Buffer dst;
        u32 num_regions;
    };
    const RecordFn fn = [](vk::CommandBuffer cmdbuf, const std::byte* data) {
        const auto& p = *PayloadAt<Payload>(data, 0);
        cmdbuf.copyBuffer(p.src, p.dst, p.num_regions,
                          PayloadAt<vk::BufferCopy>(data, ArrayBytes(1, sizeof(Payload))));
    };
    std::byte* data =
        stream.Reserve(PacketType::CopyBuffer, fn,
                       ArrayBytes(1, sizeof(Payload)) +
                           ArrayBytes(regions.size(), sizeof(vk::BufferCopy)));
    size_t offset = 0;
    const Payload payload{src, dst, static_cast<u32>(regions.size())};
    CopyArray(data, offset, &payload, 1);
    CopyArray(data, offset, regions.data(), regions.size());
}

void CommandStream::Writer::updateBuffer(vk::Buffer dst, vk::DeviceSize offset,
                                         vk::DeviceSize size, const void* data) {
    struct alignas(8) Payload {
        vk::Buffer dst;
        vk::DeviceSize offset;
        vk::DeviceSize size;
    };
    const RecordFn fn = [](vk::CommandBuffer cmdbuf, const std::byte* packet) {
        const auto& p = *PayloadAt<Payload>(packet, 0);
        cmdbuf.updateBuffer(p.dst, p.offset, p.size, packet + sizeof(Payload));
    };
    std::byte* packet = stream.Reserve(PacketType::UpdateBuffer, fn, sizeof(Payload) + size);
    new (packet) Payload{dst, offset, size};
    std::memcpy(packet + sizeof(Payload), data, size);
}

void CommandStream::Writer::fillBuffer(vk::Buffer dst, vk::DeviceSize offset, vk::DeviceSize size,
                                       u32 data) {
    struct F {
        void operator()(vk::CommandBuffer c, vk::Buffer b, vk::DeviceSize o, vk::DeviceSize s,
                        u32 v) {
            c.fillBuffer(b, o, s, v);
        }
    };
    Call<F>(PacketType::FillBuffer, dst, offset, size, data);
}

} // namespace Vulkan

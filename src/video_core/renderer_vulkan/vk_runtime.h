// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <source_location>

#include "common/interval_set.h"
#include "common/types.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/vk_command_stream.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/types.h"

namespace VideoCore {
class BlitHelper;
} // namespace VideoCore

namespace Vulkan {

class Instance;
class Scheduler;

class Runtime {
public:
    explicit Runtime(const Instance& instance, Scheduler& scheduler);
    ~Runtime() = default;

    const Instance& GetInstance() const {
        return instance;
    }

    StagingBufferPool& GetStagingPool() {
        return staging_pool;
    }

    void TickFrame();

    void CopyBuffer(const VideoCore::Buffer* src, const VideoCore::Buffer* dst,
                    std::span<const vk::BufferCopy> copies);

    void FillBuffer(const VideoCore::Buffer* dst, u64 offset, u64 size, u32 value);

    void InlineData(VideoCore::Buffer* dst, u64 offset, u32 value);
    void InlineData(const VideoCore::Buffer* dst, u64 offset, const void* data, u32 size);

    bool Transit(VideoCore::Image* image, vk::ImageLayout dst_layout,
                 vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access,
                 std::optional<VideoCore::SubresourceRange> subres_range = {});

    void UploadImage(VideoCore::Image* dst, const VideoCore::Buffer* src,
                     std::span<const vk::BufferImageCopy> upload_copies);
    void DownloadImage(VideoCore::Image* src, const VideoCore::Buffer* dst,
                       std::span<const vk::BufferImageCopy> download_copies);

    void CopyImage(VideoCore::Image* src, VideoCore::Image* dst);
    void CopyImageWithBuffer(VideoCore::Image* src, VideoCore::Image* dst,
                             const VideoCore::Buffer* buffer, u64 offset);
    void CopyMip(VideoCore::Image* src, VideoCore::Image* dst, u32 mip, u32 slice);

    void CopyColorAndDepth(VideoCore::Image* src, VideoCore::Image* dst);

    void CopyDepthStencil(VideoCore::Image* src, VideoCore::Image* dst,
                          const VideoCore::SubresourceRange& sub_range);

    void ResolveImage(VideoCore::Image* src, VideoCore::Image* dst,
                      const VideoCore::SubresourceRange& src_range,
                      const VideoCore::SubresourceRange& dst_range);
    void ClearImage(VideoCore::Image* dst, const VideoCore::SubresourceRange& range,
                    const vk::ClearValue& clear_value);

    void SetBackingSamples(VideoCore::Image* image, u32 num_samples, bool copy_backing = true);

    /// Zeroes the current backing of a pooled image in the upload command buffer, which is
    /// submitted ahead of everything recorded in this tick.
    void InitBacking(VideoCore::Image* image);

    void AccessBuffer(const VideoCore::Buffer* handle, u64 offset, u64 size,
                      vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access);

    bool IsBufferAccessed(const VideoCore::Buffer* handle, u64 offset, u64 size,
                          bool check_read_access = false);

    /// nhlport (CP60-12): a non-null writer records the rendering end and the barrier into the
    /// recorder stream; only for callers that hold no command buffer of their own.
    void FlushBarriers(CommandStream::Writer* writer = nullptr,
                       std::source_location loc = std::source_location::current());

    /// nhlport (NHLPORT_OPT_STREAM_UNTRACKED): read-only accesses to this buffer are not tracked.
    /// Only valid for a buffer the GPU never writes where it is read (the stream buffer: draws read
    /// regions the CPU filled; the only GPU writes are compute LDS regions, which are not tracked
    /// either and are never read by other work in the same tick).
    void SetUntrackedReadBuffer(const VideoCore::Buffer* buffer) {
        untracked_read_buffer = buffer;
    }

    /// nhlport (TR P1-B): the NHLPORT_OPT_STREAM_COPY host stream buffer, which the GPU never
    /// writes; its reads are untracked like the stream buffer's. Null when the switch is off.
    void SetUntrackedHostReadBuffer(const VideoCore::Buffer* buffer) {
        untracked_host_read_buffer = buffer;
    }

private:
    void MakeCurrent(const VideoCore::Buffer* handle);

    const VideoCore::Buffer* untracked_read_buffer{};
    const VideoCore::Buffer* untracked_host_read_buffer{};

private:
    const Instance& instance;
    Scheduler& scheduler;
    std::unique_ptr<VideoCore::BlitHelper> blit_helper;
    StagingBufferPool staging_pool;
    std::unique_ptr<VideoCore::Buffer> zero_buffer; ///< source for block-compressed InitBacking
    struct BufferBarriers {
        const VideoCore::Buffer* handle;
        using AccessList = IntervalList<Interval>;
        AccessList read_ranges;
        AccessList write_ranges;
    };
    BufferBarriers* resource{};
    std::vector<BufferBarriers> resources;
    VideoCore::Image::Barriers image_barriers;
    vk::MemoryBarrier2 memory_barrier{};

    // nhlport (TR P2-F): NHLPORT_OPT_BARRIER_FAST. Same sets of tracked ranges as `resources`
    // (so the same IsBufferAccessed answers, the same flushes and the same barriers), but:
    // entries and their interval storage are kept across FlushBarriers (only [0, fast_active)
    // are live), handles are scanned in a dense array, ranges are merged in place (AddMerge),
    // and an access inside the last range added to that list skips the list. Only the command
    // thread touches this; nothing outside Runtime holds pointers into it, and no recorder
    // packet refers to it (FlushBarriers records through CommandBuffer(), which drains, or copies
    // the barriers into a recorder packet).
    static constexpr u8 BARRIER_FAST_OFF = 0;
    static constexpr u8 BARRIER_FAST_ON = 1;
    static constexpr u8 BARRIER_FAST_VERIFY = 2; ///< both trackers; the old one decides.
    struct FastBarriers {
        const VideoCore::Buffer* handle{};
        BufferBarriers::AccessList read_ranges;
        BufferBarriers::AccessList write_ranges;
        Interval last_read{};  ///< subset of read_ranges (sets only grow until the flush)
        Interval last_write{}; ///< subset of write_ranges
    };
    FastBarriers& MakeCurrentFast(const VideoCore::Buffer* handle);
    bool IsBufferAccessedFast(const VideoCore::Buffer* handle, u64 offset, u64 size,
                              bool check_read_access);
    void AccessBufferFast(const VideoCore::Buffer* handle, const Interval& range, bool is_write,
                          bool is_read);
    void VerifyBarrierFast(bool decision_mismatch);

    u8 barrier_fast_mode{BARRIER_FAST_OFF};
    FastBarriers* fast_resource{};
    std::vector<FastBarriers> fast_resources;
    std::vector<const VideoCore::Buffer*> fast_handles; ///< same index as fast_resources
    std::size_t fast_active{};
    struct {
        u64 accesses{};
        u64 skipped{};   ///< list updates skipped by the last-range check
        u64 checks{};    ///< verify: comparisons made
        u64 decision_mismatches{};
        u64 range_mismatches{};
        u64 flush_mismatches{};
        u64 next_log{1ULL << 20};
    } barrier_fast_stats;
};

} // namespace Vulkan

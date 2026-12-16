// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <tuple>
#include <vector>
#include "common/assert.h"
#include "common/diag_log.h"
#include "common/thread.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/blit_helper.h"
#include "video_core/texture_cache/image.h"

#include <vk_mem_alloc.h>

namespace VideoCore {

using namespace Vulkan;

Common::IncrementalIdProvider<u64> Image::global_image_uid{};

static vk::ImageUsageFlags ImageUsageFlags(const Vulkan::Instance& instance,
                                           const ImageInfo& info) {
    vk::ImageUsageFlags usage = vk::ImageUsageFlagBits::eTransferSrc |
                                vk::ImageUsageFlagBits::eTransferDst |
                                vk::ImageUsageFlagBits::eSampled;
    if (!info.props.is_block) {
        if (info.props.is_depth) {
            usage |= vk::ImageUsageFlagBits::eDepthStencilAttachment;
        } else {
            usage |= vk::ImageUsageFlagBits::eColorAttachment;
            if (instance.IsAttachmentFeedbackLoopLayoutSupported()) {
                usage |= vk::ImageUsageFlagBits::eAttachmentFeedbackLoopEXT;
            }
            // Always create images with storage flag to avoid needing re-creation in case of e.g
            // compute clears This sacrifices a bit of performance but is less work. ExtendedUsage
            // flag is also used. The exception here is for multisample images when storage is not
            // supported, where even with ExtendedUsage we may get only one supported sample back.
            if (info.num_samples == 1 || instance.IsMultisampleStorageImageSupported())
                usage |= vk::ImageUsageFlagBits::eStorage;
        }
    } else {
        // Similarly to above, we specify storage usage. This is typically not supported by
        // compressed formats, but may be used for uncompressed views. In order to satisfy this,
        // we will also specify the extended usage bit.
        usage |= vk::ImageUsageFlagBits::eStorage;
    }

    return usage;
}

static vk::ImageType ConvertImageType(AmdGpu::ImageType type) noexcept {
    switch (type) {
    case AmdGpu::ImageType::Color1D:
    case AmdGpu::ImageType::Color1DArray:
    case AmdGpu::ImageType::Color2D:
    case AmdGpu::ImageType::Color2DMsaa:
    case AmdGpu::ImageType::Color2DArray:
    case AmdGpu::ImageType::Cube:
        return vk::ImageType::e2D;
    case AmdGpu::ImageType::Color3D:
        return vk::ImageType::e3D;
    default:
        UNREACHABLE();
    }
}

static vk::FormatFeatureFlags2 FormatFeatureFlags(const vk::ImageUsageFlags usage_flags) {
    vk::FormatFeatureFlags2 feature_flags{};
    if (usage_flags & vk::ImageUsageFlagBits::eTransferSrc) {
        feature_flags |= vk::FormatFeatureFlagBits2::eTransferSrc;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eTransferDst) {
        feature_flags |= vk::FormatFeatureFlagBits2::eTransferDst;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eSampled) {
        feature_flags |= vk::FormatFeatureFlagBits2::eSampledImage;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eColorAttachment) {
        feature_flags |= vk::FormatFeatureFlagBits2::eColorAttachment;
    }
    if (usage_flags & vk::ImageUsageFlagBits::eDepthStencilAttachment) {
        feature_flags |= vk::FormatFeatureFlagBits2::eDepthStencilAttachment;
    }
    // Note: StorageImage is intentionally ignored for now since it is always set, and can mess up
    // compatibility checks.
    return feature_flags;
}

UniqueImage::~UniqueImage() {
    if (image) {
        vmaDestroyImage(allocator, image, allocation);
    }
}

void UniqueImage::Destroy() {
    if (image) {
        vmaDestroyImage(allocator, image, allocation);
        image = vk::Image{};
        allocation = {};
    }
}

namespace {

struct RecycledImage {
    VmaAllocator allocator;
    VmaAllocation allocation;
    vk::Image image;
    vk::ImageCreateInfo image_ci;
    vk::DeviceSize size_bytes;
    std::chrono::steady_clock::time_point parked;
    bool pooled;
};

std::atomic<u64> dedicated_allocations{};
std::atomic<u64> slow_image_allocations{};

/// Every block is its own single-block VMA pool: VMA holds a pool's lock across vkAllocateMemory,
/// so growing a shared pool on a thread would still stall an allocation on the bind thread. The
/// thread creates whole pools, which nothing else can see until they are ready, and keeps one
/// empty one per (class, memory type). Allocations here never create memory; without room the
/// caller takes the default path.
class ImagePools {
public:
    static ImagePools& Get() {
        // Not destroyed at exit; DestroyPools stops the thread.
        static ImagePools* const pools = new ImagePools;
        return *pools;
    }

    bool Allocate(vk::Device device_, VmaAllocator allocator_, const vk::ImageCreateInfo& image_ci,
                  VkImage& out_image, VmaAllocation& out_allocation, VmaAllocationInfo& out_info) {
        const auto requirements =
            device_.getImageMemoryRequirements<vk::MemoryRequirements2,
                                               vk::MemoryDedicatedRequirements>(
                vk::DeviceImageMemoryRequirements{.pCreateInfo = &image_ci});
        if (requirements.get<vk::MemoryDedicatedRequirements>().requiresDedicatedAllocation) {
            return false;
        }
        const bool is_target =
            static_cast<bool>(image_ci.usage & (vk::ImageUsageFlagBits::eColorAttachment |
                                                vk::ImageUsageFlagBits::eDepthStencilAttachment));
        const u64 block_size = is_target ? TargetBlockSize : UniqueImage::TexturePoolBlockSize;
        const u64 size = requirements.get<vk::MemoryRequirements2>().memoryRequirements.size;
        if (size > block_size / 4) {
            return false;
        }

        std::scoped_lock lk{mutex};
        device = device_;
        allocator = allocator_;
        const u32 memory_type = MemoryType(image_ci);
        if (memory_type == VK_MAX_MEMORY_TYPES) {
            return false;
        }
        auto bucket = std::ranges::find_if(buckets, [&](const Bucket& b) {
            return b.block_size == block_size && b.memory_type == memory_type;
        });
        if (bucket == buckets.end()) {
            buckets.push_back({.block_size = block_size, .memory_type = memory_type});
            bucket = std::prev(buckets.end());
        }
        if (!thread.joinable()) {
            thread = std::jthread([this](std::stop_token stop) { Run(stop); });
        }
        signalled = true;
        cv.notify_one();
        if (bucket->blocks.empty()) {
            ++misses;
            return false;
        }

        const auto [image_result, image] = device.createImage(image_ci);
        if (image_result != vk::Result::eSuccess) {
            return false;
        }
        // Fullest block first, so lightly used blocks drain and the thread can retire them.
        by_use.clear();
        for (const VmaPool pool : bucket->blocks) {
            VmaStatistics stats{};
            vmaGetPoolStatistics(allocator, pool, &stats);
            by_use.emplace_back(stats.blockBytes - stats.allocationBytes, pool);
        }
        std::ranges::sort(by_use);
        for (const auto& [free_bytes, pool] : by_use) {
            if (free_bytes < size) {
                continue;
            }
            const VmaAllocationCreateInfo alloc_ci = {
                .flags = VMA_ALLOCATION_CREATE_NEVER_ALLOCATE_BIT,
                .pool = pool,
            };
            if (vmaAllocateMemoryForImage(allocator, image, &alloc_ci, &out_allocation,
                                          &out_info) != VK_SUCCESS) {
                continue;
            }
            if (vmaBindImageMemory(allocator, out_allocation, image) != VK_SUCCESS) {
                vmaFreeMemory(allocator, out_allocation);
                out_allocation = VK_NULL_HANDLE;
                break;
            }
            out_image = image;
            return true;
        }
        device.destroyImage(image);
        ++misses;
        return false;
    }

    u64 FreeBytes() {
        std::scoped_lock lk{mutex};
        u64 free_bytes = 0;
        for (const auto& [pool, block_size, since] : retired) {
            free_bytes += block_size;
        }
        for (const Bucket& bucket : buckets) {
            for (const VmaPool pool : bucket.blocks) {
                VmaStatistics stats{};
                vmaGetPoolStatistics(allocator, pool, &stats);
                free_bytes += stats.blockBytes - stats.allocationBytes;
            }
        }
        return free_bytes;
    }

    void Destroy() {
        thread = {};
        std::scoped_lock lk{mutex};
        for (const Bucket& bucket : buckets) {
            for (const VmaPool pool : bucket.blocks) {
                VmaStatistics stats{};
                vmaGetPoolStatistics(allocator, pool, &stats);
                if (stats.allocationCount == 0) {
                    vmaDestroyPool(allocator, pool);
                }
            }
        }
        for (const auto& entry : retired) {
            vmaDestroyPool(allocator, entry.pool);
        }
        retired.clear();
        buckets.clear();
        memory_types.clear();
    }

private:
    using Clock = std::chrono::steady_clock;
    static constexpr u64 TargetBlockSize = 128ULL << 20;

    struct Bucket {
        u64 block_size{};
        u32 memory_type{};
        std::vector<VmaPool> blocks;
        Clock::time_point retry_after{};
    };

    struct RetiredPool {
        VmaPool pool;
        u64 block_size;
        Clock::time_point since;
    };

    u32 MemoryType(const vk::ImageCreateInfo& image_ci) {
        const std::tuple key{
            static_cast<u32>(image_ci.flags), image_ci.imageType, image_ci.format, image_ci.tiling,
            static_cast<u32>(image_ci.usage), image_ci.samples};
        const auto it = memory_types.find(key);
        if (it != memory_types.end()) {
            return it->second;
        }
        const VmaAllocationCreateInfo alloc_ci = {
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        };
        const VkImageCreateInfo image_ci_unsafe = static_cast<VkImageCreateInfo>(image_ci);
        u32 index = VK_MAX_MEMORY_TYPES;
        if (vmaFindMemoryTypeIndexForImageInfo(allocator, &image_ci_unsafe, &alloc_ci, &index) !=
            VK_SUCCESS) {
            index = VK_MAX_MEMORY_TYPES;
        }
        memory_types.emplace(key, index);
        return index;
    }

    std::pair<u64, u64> HeapUsageAndBudget(u32 memory_type) const {
        const VkPhysicalDeviceMemoryProperties* properties{};
        vmaGetMemoryProperties(allocator, &properties);
        std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> budgets{};
        vmaGetHeapBudgets(allocator, budgets.data());
        const u32 heap = properties->memoryTypes[memory_type].heapIndex;
        return {budgets[heap].usage, budgets[heap].budget};
    }

    void Run(std::stop_token stop) {
        Common::SetCurrentThreadName("shadPS4:GpuImagePools");
        auto next_report = Clock::now() + std::chrono::seconds{10};
        std::unique_lock lk{mutex};
        while (!stop.stop_requested()) {
            cv.wait_for(lk, stop, std::chrono::milliseconds{200}, [this] { return signalled; });
            signalled = false;
            for (size_t i = 0; i < buckets.size() && !stop.stop_requested(); ++i) {
                Balance(lk, i);
            }
            // Delayed: the free that emptied a pool may still be running inside VMA.
            std::erase_if(retired, [&](const RetiredPool& entry) {
                if (Clock::now() - entry.since < std::chrono::seconds{1}) {
                    return false;
                }
                vmaDestroyPool(allocator, entry.pool);
                return true;
            });
            if (Clock::now() >= next_report) {
                next_report += std::chrono::seconds{10};
                Report();
            }
        }
    }

    /// Keeps one empty block in the bucket, none when the heap is over budget. Unlocks around
    /// the slow calls, during which Allocate may add buckets.
    void Balance(std::unique_lock<std::mutex>& lk, size_t index) {
        const u64 block_size = buckets[index].block_size;
        const u32 memory_type = buckets[index].memory_type;
        const auto [usage, budget] = HeapUsageAndBudget(memory_type);
        const u32 wanted = usage > budget ? 0 : 1;
        u32 empty = 0;
        std::erase_if(buckets[index].blocks, [&](VmaPool pool) {
            VmaStatistics stats{};
            vmaGetPoolStatistics(allocator, pool, &stats);
            if (stats.allocationCount != 0 || ++empty <= wanted) {
                return false;
            }
            retired.push_back({pool, block_size, Clock::now()});
            return true;
        });
        if (empty >= wanted || Clock::now() < buckets[index].retry_after) {
            return;
        }
        if (usage + block_size > budget) {
            ++over_budget;
            return;
        }
        lk.unlock();
        const VmaPoolCreateInfo pool_ci = {
            .memoryTypeIndex = memory_type,
            .blockSize = block_size,
            .minBlockCount = 1,
            .maxBlockCount = 1,
        };
        VmaPool pool{};
        const VkResult result = vmaCreatePool(allocator, &pool_ci, &pool);
        lk.lock();
        const char* name = block_size == TargetBlockSize ? "target" : "texture";
        if (result != VK_SUCCESS) {
            buckets[index].retry_after = Clock::now() + std::chrono::seconds{1};
            LOG_WARNING(Render, "Image pool: class {}, memory type {}, {} MiB block failed: {}",
                        name, memory_type, block_size >> 20, vk::to_string(vk::Result{result}));
            return;
        }
        buckets[index].blocks.push_back(pool);
        LOG_INFO(Render, "Image pool created: class {}, memory type {}, block {} MiB", name,
                 memory_type, block_size >> 20);
    }

    void Report() {
        u64 images = 0;
        u64 blocks = 0;
        u64 block_bytes = 0;
        u64 used_bytes = 0;
        for (const Bucket& bucket : buckets) {
            for (const VmaPool pool : bucket.blocks) {
                VmaStatistics stats{};
                vmaGetPoolStatistics(allocator, pool, &stats);
                images += stats.allocationCount;
                blocks += stats.blockCount;
                block_bytes += stats.blockBytes;
                used_bytes += stats.allocationBytes;
            }
        }
        LOG_INFO(Render,
                 "Image pools: {} pooled images, {} blocks, {} MiB in blocks, {} MiB used, {} "
                 "dedicated allocations, {} allocations over 4 ms, {} without room, {} growths "
                 "over budget",
                 images, blocks, block_bytes >> 20, used_bytes >> 20,
                 dedicated_allocations.load(std::memory_order_relaxed),
                 slow_image_allocations.load(std::memory_order_relaxed), misses, over_budget);
    }

    std::mutex mutex;
    std::condition_variable_any cv;
    bool signalled{};
    vk::Device device{};
    VmaAllocator allocator{};
    std::vector<Bucket> buckets;
    std::vector<RetiredPool> retired;
    std::map<
        std::tuple<u32, vk::ImageType, vk::Format, vk::ImageTiling, u32, vk::SampleCountFlagBits>,
        u32>
        memory_types;
    u64 misses{};
    u64 over_budget{};
    std::vector<std::pair<u64, VmaPool>> by_use;
    std::jthread thread;
};

constexpr vk::DeviceSize RecycleBudget = 128ULL << 20;

std::mutex recycle_mutex;
std::vector<RecycledImage> recycled_images;
vk::DeviceSize recycled_bytes{};

bool SameImageCreateInfo(const vk::ImageCreateInfo& a, const vk::ImageCreateInfo& b) {
    return a.flags == b.flags && a.imageType == b.imageType && a.format == b.format &&
           a.extent == b.extent && a.mipLevels == b.mipLevels && a.arrayLayers == b.arrayLayers &&
           a.samples == b.samples && a.tiling == b.tiling && a.usage == b.usage &&
           a.sharingMode == b.sharingMode && a.pNext == nullptr && b.pNext == nullptr;
}

void DestroyRecycled(std::vector<RecycledImage>& images) {
    for (const auto& entry : images) {
        vmaDestroyImage(entry.allocator, entry.image, entry.allocation);
    }
    images.clear();
}

} // Anonymous namespace

void UniqueImage::Recycle(UniqueImage&& image) {
    if (!image.image) {
        return;
    }
    static const vk::DeviceSize budget =
        Diag::ReadSwitch("NHLPORT_IMAGE_RECYCLE_EXTEND") == Diag::SwitchMode::On ? 2 * RecycleBudget
                                                                                 : RecycleBudget;
    std::vector<RecycledImage> evicted;
    RecycledImage entry{image.allocator,
                        std::exchange(image.allocation, VK_NULL_HANDLE),
                        std::exchange(image.image, VK_NULL_HANDLE),
                        image.image_ci,
                        image.size_bytes,
                        std::chrono::steady_clock::now(),
                        std::exchange(image.pooled, false)};
    if (entry.size_bytes == 0 || entry.size_bytes > RecycleBudget / 2) {
        evicted.push_back(entry);
    } else {
        std::scoped_lock lk{recycle_mutex};
        recycled_images.push_back(entry);
        recycled_bytes += entry.size_bytes;
        while (recycled_bytes > budget) {
            recycled_bytes -= recycled_images.front().size_bytes;
            evicted.push_back(recycled_images.front());
            recycled_images.erase(recycled_images.begin());
        }
    }
    DestroyRecycled(evicted);
}

void UniqueImage::TrimRecycled(std::chrono::milliseconds max_age) {
    std::vector<RecycledImage> evicted;
    {
        std::scoped_lock lk{recycle_mutex};
        const auto now = std::chrono::steady_clock::now();
        std::erase_if(recycled_images, [&](const RecycledImage& entry) {
            if (now - entry.parked < max_age) {
                return false;
            }
            recycled_bytes -= entry.size_bytes;
            evicted.push_back(entry);
            return true;
        });
    }
    DestroyRecycled(evicted);
}

u64 UniqueImage::PoolFreeBytes() {
    return ImagePools::Get().FreeBytes();
}

void UniqueImage::DestroyPools() {
    TrimRecycled();
    ImagePools::Get().Destroy();
}

void UniqueImage::Create(const vk::ImageCreateInfo& image_ci, bool allow_pool) {
    this->image_ci = image_ci;
    ASSERT(!image);
    static const bool allocation_stats =
        Diag::ReadSwitch("NHLPORT_IMAGE_ALLOCATION_STATS") == Diag::SwitchMode::On;
    {
        std::scoped_lock lk{recycle_mutex};
        const auto it = std::ranges::find_if(recycled_images, [&](const RecycledImage& entry) {
            return entry.allocator == allocator && SameImageCreateInfo(entry.image_ci, image_ci);
        });
        if (allocation_stats) {
            static u64 lookups = 0;
            static u64 hits = 0;
            hits += it != recycled_images.end();
            if (++lookups % 2048 == 0) {
                LOG_INFO(Render,
                         "Vulkan image recycle had {} hits in {} lookups, {} entries using {} MiB",
                         hits, lookups, recycled_images.size(), recycled_bytes >> 20);
            }
        }
        if (it != recycled_images.end()) {
            image = it->image;
            allocation = it->allocation;
            size_bytes = it->size_bytes;
            pooled = it->pooled;
            recycled_bytes -= it->size_bytes;
            recycled_images.erase(it);
            return;
        }
    }
    const VmaAllocationCreateInfo alloc_ci = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .requiredFlags = 0,
        .preferredFlags = 0,
        .pool = VK_NULL_HANDLE,
        .pUserData = nullptr,
    };

    const VkImageCreateInfo image_ci_unsafe = static_cast<VkImageCreateInfo>(image_ci);
    VkImage unsafe_image{};
    VmaAllocationInfo alloc_info{};
    using Clock = std::chrono::steady_clock;
    const bool use_pools = allow_pool;
    const bool measure = Diag::Enabled() || allocation_stats || use_pools;
    const auto start = measure ? Clock::now() : Clock::time_point{};
    pooled = use_pools && ImagePools::Get().Allocate(device, allocator, image_ci, unsafe_image,
                                                     allocation, alloc_info);
    bool retried = false;
    if (!pooled) {
        VkResult result = vmaCreateImage(allocator, &image_ci_unsafe, &alloc_ci, &unsafe_image,
                                         &allocation, &alloc_info);
        retried = result != VK_SUCCESS;
        if (retried) {
            TrimRecycled();
            result = vmaCreateImage(allocator, &image_ci_unsafe, &alloc_ci, &unsafe_image,
                                    &allocation, &alloc_info);
        }
        ASSERT_MSG(result == VK_SUCCESS, "Failed allocating image with error {}",
                   vk::to_string(vk::Result{result}));
        if (use_pools) {
            VmaAllocationInfo2 detail{};
            vmaGetAllocationInfo2(allocator, allocation, &detail);
            dedicated_allocations.fetch_add(detail.dedicatedMemory != VK_FALSE,
                                            std::memory_order_relaxed);
        }
    }
    if (measure) {
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start);
        Diag::C::vma_image_create_ns.fetch_add(elapsed.count(), std::memory_order_relaxed);
        if (elapsed >= std::chrono::milliseconds{4}) {
            slow_image_allocations.fetch_add(1, std::memory_order_relaxed);
        }
        if (allocation_stats && (retried || elapsed >= std::chrono::milliseconds{4})) {
            static std::atomic<u32> slow_allocations{};
            const u32 count = slow_allocations.fetch_add(1, std::memory_order_relaxed) + 1;
            if (count <= 48 || count % 128 == 0) {
                VmaAllocationInfo2 detail{};
                vmaGetAllocationInfo2(allocator, allocation, &detail);
                const auto elapsed_ms = std::chrono::duration<double, std::milli>(elapsed).count();
                LOG_INFO(
                    Render,
                    "Vulkan image allocation #{} took {:.2f} ms, {}x{}x{} {}, {} layers, "
                    "{} mips, {} bytes in {}-byte block, memory type {}, dedicated {}, retry {}",
                    count, elapsed_ms, image_ci.extent.width, image_ci.extent.height,
                    image_ci.extent.depth, vk::to_string(image_ci.format), image_ci.arrayLayers,
                    image_ci.mipLevels, alloc_info.size, detail.blockSize, alloc_info.memoryType,
                    detail.dedicatedMemory != VK_FALSE, retried);
            }
        }
    }
    image = vk::Image{unsafe_image};
    size_bytes = alloc_info.size;
}

Image::Image(const Vulkan::Instance& instance, Vulkan::Runtime& runtime_,
             Common::SlotVector<ImageView>& slot_image_views_, const ImageInfo& info_)
    : runtime{&runtime_}, slot_image_views{&slot_image_views_}, info{info_} {
    if (info.pixel_format == vk::Format::eUndefined) {
        return;
    }

    image_uid = global_image_uid.Next();
    vk::ImageCreateFlags flags{vk::ImageCreateFlagBits::eMutableFormat |
                               vk::ImageCreateFlagBits::eExtendedUsage};
    if (info.props.is_volume) {
        flags |= vk::ImageCreateFlagBits::e2DArrayCompatible;
        if (instance.Is2dViewOf3dSupported()) {
            flags |= vk::ImageCreateFlagBits::e2DViewCompatibleEXT;
        }
    }
    if (info.props.is_block && instance.IsBlockTexelViewSupported()) {
        flags |= vk::ImageCreateFlagBits::eBlockTexelViewCompatible;
    }

    usage_flags = ImageUsageFlags(instance, info);
    format_features = FormatFeatureFlags(usage_flags);
    if (info.props.is_depth) {
        aspect_mask = vk::ImageAspectFlagBits::eDepth;
        if (info.props.has_stencil) {
            aspect_mask |= vk::ImageAspectFlagBits::eStencil;
        }
    }

    constexpr auto tiling = vk::ImageTiling::eOptimal;
    const auto supported_format = instance.GetSupportedFormat(info.pixel_format, format_features);
    const auto image_type = ConvertImageType(info.type);
    const auto [result, sample_counts] =
        instance.GetImageSampleCounts(supported_format, image_type, tiling, usage_flags, flags);
    if (result == vk::Result::eErrorFormatNotSupported) {
        LOG_ERROR(Render_Vulkan, "image format {} type {} is not supported (flags {}, usage {})",
                  vk::to_string(supported_format), vk::to_string(image_type),
                  vk::to_string(flags), vk::to_string(usage_flags));
    }
    supported_samples = result == vk::Result::eSuccess ? sample_counts : vk::SampleCountFlagBits::e1;

    const vk::ImageCreateInfo image_ci = {
        .flags = flags,
        .imageType = image_type,
        .format = supported_format,
        .extent{
            .width = info.size.width,
            .height = info.size.height,
            .depth = info.size.depth,
        },
        .mipLevels = static_cast<u32>(info.resources.levels),
        .arrayLayers = static_cast<u32>(info.resources.layers),
        .samples = LiverpoolToVK::NumSamples(info.num_samples, supported_samples),
        .tiling = tiling,
        .usage = usage_flags,
        .initialLayout = vk::ImageLayout::eUndefined,
    };

    backing = &backing_images.emplace_back();
    backing->num_samples = info.num_samples;
    backing->image = UniqueImage{instance.GetDevice(), instance.GetAllocator()};
    backing->image.Create(image_ci, true);
    backing->needs_init = backing->image.pooled;

    Vulkan::SetObjectName(instance.GetDevice(), GetImage(),
                          "Image {}x{}x{} {} {} {:#x}:{:#x} L:{} M:{} S:{}", info.size.width,
                          info.size.height, info.size.depth, AmdGpu::NameOf(info.tile_mode),
                          vk::to_string(info.pixel_format), info.guest_address, info.guest_size,
                          info.resources.layers, info.resources.levels, info.num_samples);
}

Image::~Image() = default;

ImageView& Image::FindView(const ImageViewInfo& view_info, bool ensure_guest_samples) {
    if (ensure_guest_samples && backing->num_samples > 1 != info.num_samples > 1) {
        runtime->SetBackingSamples(this, info.num_samples);
    }
    const auto& view_infos = backing->image_view_infos;
    const auto it = std::ranges::find(view_infos, view_info);
    if (it != view_infos.end()) {
        const auto view_id = backing->image_view_ids[std::distance(view_infos.begin(), it)];
        return (*slot_image_views)[view_id];
    }
    const auto view_id = slot_image_views->Insert(runtime->GetInstance(), view_info, *this);
    backing->image_view_infos.emplace_back(view_info);
    backing->image_view_ids.emplace_back(view_id);
    return (*slot_image_views)[view_id];
}

// nhlport (Vulkan validation, SYNC-HAZARD-WRITE-AFTER-WRITE): a fresh image starts with no
// tracked access, but the memory may still have a copy write from its previous owner in flight.
// Make the first transition wait for any prior write.
static vk::AccessFlags2 SrcAccessOrAny(vk::AccessFlags2 access) {
    return access ? access : vk::AccessFlags2{vk::AccessFlagBits2::eMemoryWrite};
}

void Image::GetBarriers(Barriers& barriers, vk::ImageLayout dst_layout, vk::AccessFlags2 dst_mask,
                        vk::PipelineStageFlags2 dst_stage,
                        std::optional<SubresourceRange> subres_range) {
    // Every use goes through here on the recording thread; images are also created elsewhere.
    if (backing->needs_init) [[unlikely]] {
        runtime->InitBacking(this);
    }

    auto& last_state = backing->state;
    auto& subresource_states = backing->subresource_states;

    // nhlport: the image may have fewer mips than a T# view asks for (ImageInfo::UpdateSize
    // drops mips past the full chain), so keep the requested range inside the image.
    if (subres_range) {
        auto& r = *subres_range;
        const u32 levels = std::max<u32>(info.resources.levels, 1u);
        const u32 layers = std::max<u32>(info.resources.layers, 1u);
        r.base.level = static_cast<u16>(std::min<u32>(r.base.level, levels - 1));
        r.extent.levels =
            static_cast<u16>(std::clamp<u32>(r.extent.levels, 1u, levels - r.base.level));
        r.base.layer = static_cast<u16>(std::min<u32>(r.base.layer, layers - 1));
        r.extent.layers =
            static_cast<u16>(std::clamp<u32>(r.extent.layers, 1u, layers - r.base.layer));
    }

    const bool needs_partial_transition =
        subres_range &&
        (subres_range->base != SubresourceBase{} || subres_range->extent != info.resources);
    const bool partially_transited = !subresource_states.empty();

    if (needs_partial_transition || partially_transited) {
        if (!partially_transited) {
            subresource_states.resize(info.resources.levels * info.resources.layers);
            std::fill(subresource_states.begin(), subresource_states.end(), last_state);
        }

        // In case of partial transition, we need to change the specified subresources only.
        // Otherwise all subresources need to be set to the same state so we can use a full
        // resource transition for the next time.
        const u32 start_mip = needs_partial_transition ? subres_range->base.level : u16{0};
        const u32 end_mip = needs_partial_transition
                                ? subres_range->base.level + subres_range->extent.levels
                                : info.resources.levels;
        const u32 start_layer = needs_partial_transition ? subres_range->base.layer : u16{0};
        const u32 end_layer = needs_partial_transition
                                  ? subres_range->base.layer + subres_range->extent.layers
                                  : info.resources.layers;
        for (u32 mip = start_mip; mip < end_mip; ++mip) {
            for (u32 layer = start_layer; layer < end_layer; ++layer) {
                // NOTE: these loops may produce a lot of small barriers.
                // If this becomes a problem, we can optimize it by merging adjacent barriers.
                const auto subres_idx = mip * info.resources.layers + layer;
                ASSERT(subres_idx < subresource_states.size());
                auto& state = subresource_states[subres_idx];

                constexpr auto write_flags = vk::AccessFlagBits2::eTransferWrite |
                                             vk::AccessFlagBits2::eShaderWrite |
                                             vk::AccessFlagBits2::eMemoryWrite;
                const bool is_write = static_cast<bool>(state.access_mask & write_flags);
                if (state.layout != dst_layout || state.access_mask != dst_mask || is_write) {
                    barriers.emplace_back(vk::ImageMemoryBarrier2{
                        .srcStageMask = state.pl_stage,
                        .srcAccessMask = SrcAccessOrAny(state.access_mask),
                        .dstStageMask = dst_stage,
                        .dstAccessMask = dst_mask,
                        .oldLayout = state.layout,
                        .newLayout = dst_layout,
                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .image = GetImage(),
                        .subresourceRange{
                            .aspectMask = aspect_mask,
                            .baseMipLevel = mip,
                            .levelCount = 1,
                            .baseArrayLayer = layer,
                            .layerCount = 1,
                        },
                    });
                    state.layout = dst_layout;
                    state.access_mask = dst_mask;
                    state.pl_stage = dst_stage;
                }
            }
        }

        if (!needs_partial_transition) {
            subresource_states.clear();
        }
    } else { // Full resource transition
        constexpr auto write_flags = vk::AccessFlagBits2::eTransferWrite |
                                     vk::AccessFlagBits2::eShaderWrite |
                                     vk::AccessFlagBits2::eMemoryWrite;
        const bool is_write = static_cast<bool>(last_state.access_mask & write_flags);
        if (last_state.layout == dst_layout && last_state.access_mask == dst_mask && !is_write) {
            return;
        }
        barriers.emplace_back(vk::ImageMemoryBarrier2{
            .srcStageMask = last_state.pl_stage,
            .srcAccessMask = SrcAccessOrAny(last_state.access_mask),
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_mask,
            .oldLayout = last_state.layout,
            .newLayout = dst_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = GetImage(),
            .subresourceRange{
                .aspectMask = aspect_mask,
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        });
    }

    last_state.layout = dst_layout;
    last_state.access_mask = dst_mask;
    last_state.pl_stage = dst_stage;
}

} // namespace VideoCore

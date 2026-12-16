// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>
#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include "common/lru_cache.h"
#include "common/multi_level_page_table.h"
#include "common/slot_vector.h"
#include "shader_recompiler/resource.h"
#include "video_core/texture_cache/blit_helper.h"
#include "video_core/perf_counters.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/sampler.h"
#include "video_core/texture_cache/tile_manager.h"

namespace AmdGpu {
struct Liverpool;
}

namespace Vulkan {
class Runtime;
}

namespace VideoCore {

class BufferCache;
class PageManager;

class TextureCache {
    static constexpr s64 DEFAULT_PRESSURE_GC_MEMORY = 1_GB + 512_MB;
    static constexpr u64 NUM_FRAMES_BEFORE_REMOVAL = 32;
    static constexpr s64 DEFAULT_CRITICAL_GC_MEMORY = 3_GB;
    static constexpr s64 TARGET_GC_THRESHOLD = 8_GB;

    struct BucketEntry {
        u32 key;
        u32 size;
        ImageId id;

        bool Overlaps(VAddr addr, size_t size) const noexcept {
            const VAddr base = Address();
            return base < (addr + size) && addr < (base + this->size);
        }

        VAddr Address() const noexcept {
            return VAddr(key) << 8;
        }
    };

    struct alignas(64) Bucket {
        SmallVector<BucketEntry, 4, u32> entries;
    };
    static_assert(sizeof(Bucket) == 64);

    struct Traits {
        using Entry = Bucket;
        static constexpr size_t ADDRESS_SPACE_BITS = 40;
        static constexpr size_t L1_BITS = 10;
        static constexpr size_t PAGE_BITS = 18;
        static constexpr bool NULL_CHECK = true;
    };
    using PageTable = Common::MultiLevelPageTable<Traits>;

public:
    /// nhlport debug: hash/dump/override an image that was never refreshed through the normal upload path.
    void DebugHashAndDump(Image& image) {
        ApplyTextureOverride(image);
        DumpImageToDisk(image);
        DebugDumpLayers(image);
    }
    void DebugDumpLayers(Image& image);

    enum class BindingType : u32 {
        Texture,
        Storage,
        RenderTarget,
        DepthTarget,
        VideoOut,
    };

    struct ImageDesc {
        ImageInfo info;
        ImageViewInfo view_info;
        BindingType type{BindingType::Texture};
        u64 info_serial{};

        ImageDesc() = default;
        ImageDesc(const AmdGpu::Image& image, const Shader::ImageResource& desc)
            : info{image, desc}, view_info{image, desc},
              type{desc.is_written ? BindingType::Storage : BindingType::Texture} {}
        ImageDesc(const AmdGpu::ColorBuffer& buffer, AmdGpu::CbDbExtent hint)
            : info{buffer, hint}, view_info{buffer}, type{BindingType::RenderTarget} {}
        ImageDesc(const AmdGpu::DepthBuffer& buffer, AmdGpu::DepthView view,
                  AmdGpu::DepthControl ctl, VAddr htile_address, AmdGpu::CbDbExtent hint,
                  bool write_buffer = false)
            : info{buffer, view.NumSlices(), htile_address, hint, write_buffer},
              view_info{buffer, view, ctl}, type{BindingType::DepthTarget} {}
        ImageDesc(const Libraries::VideoOut::BufferAttributeGroup& group, VAddr cpu_address)
            : info{group, cpu_address}, type{BindingType::VideoOut} {}
    };
    static_assert(std::is_trivially_destructible_v<ImageDesc>);

public:
    TextureCache(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                 Vulkan::Runtime& runtime, AmdGpu::Liverpool* liverpool, BufferCache& buffer_cache,
                 PageManager& tracker);
    ~TextureCache();

    TileManager& GetTileManager() noexcept {
        return tile_manager;
    }

    /// Invalidates any image in the logical page range.
    /// from_cp: the write comes from the command processor (WRITE_DATA executed by the GPU
    /// thread between draws, e.g. glyph cache pages); such images are re-uploaded at their
    /// next use like any CPU write, but are never promoted to the per-frame streamed upload.
    void InvalidateMemory(VAddr addr, size_t size, bool from_cp = false);

    /// nhlport: (host bytes held by images, live image count) for the diagnostic log.
    std::pair<u64, u64> GetDiagUsage() const {
        return {total_used_memory, VideoCore::Perf::tc_images.load(std::memory_order_relaxed)};
    }

    /// Marks an image as dirty if it exists at the provided address.
    void InvalidateMemoryFromGPU(VAddr address, size_t max_size);

    /// Evicts any images that overlap the unmapped range.
    void UnmapMemory(VAddr cpu_addr, size_t size);

    /// Frees the images lying entirely inside a range the game released.
    void ReleaseMemory(VAddr cpu_addr, size_t size);

    /// Schedules a copy of pending images for download back to CPU memory.
    void ProcessDownloadImages();

    /// Retrieves the image handle of the image with the provided attributes.
    [[nodiscard]] ImageId FindImage(ImageDesc& desc, bool exact_fmt = false);

    /// Retrieves image whose address matches provided
    [[nodiscard]] ImageId FindImageFromRange(VAddr address, size_t size, bool ensure_valid = true);

    /// Retrieves an image view with the properties of the specified image id.
    [[nodiscard]] ImageView& FindTexture(ImageId image_id, const ImageDesc& desc);

    /// Retrieves the render target with specified properties
    [[nodiscard]] ImageView& FindRenderTarget(ImageId image_id, const ImageDesc& desc);

    /// Retrieves the depth target with specified properties
    [[nodiscard]] ImageView& FindDepthTarget(ImageId image_id, const ImageDesc& desc);

    /// nhlport (Stage 2): bumped whenever an image is registered or unregistered.
    [[nodiscard]] u64 ImageSetGeneration() const noexcept {
        return image_set_generation;
    }

    /// Whether no image overlapping [begin, end) was registered or unregistered after the image
    /// set generation `since`, compared at page granularity. False when the changes since then
    /// are no longer all recorded.
    [[nodiscard]] bool ImageSetUntouched(u64 since, VAddr begin, VAddr end) const noexcept {
        if (since == image_set_generation) {
            return true;
        }
        if (image_set_generation - since > IMAGE_SET_CHANGES) {
            return false;
        }
        constexpr VAddr page_mask = (VAddr{1} << Traits::PAGE_BITS) - 1;
        const VAddr first = begin & ~page_mask;
        const VAddr last = (end + page_mask) & ~page_mask;
        for (u64 generation = since + 1; generation <= image_set_generation; ++generation) {
            const auto& change = image_set_changes[generation % IMAGE_SET_CHANGES];
            if (change.generation != generation ||
                ((change.begin & ~page_mask) < last &&
                 first < ((change.end + page_mask) & ~page_mask))) {
                return false;
            }
        }
        return true;
    }

    /// nhlport (native bind cache): whether FindImage results may be kept, and how many of its
    /// lookups so far were not, so a caller can tell whether a run of lookups was cacheable.
    [[nodiscard]] bool TexMemoEnabled() const noexcept {
        return tex_memo_enabled && !tex_memo_verify;
    }
    [[nodiscard]] u64 UncacheableLookups() const noexcept {
        return tex_memo_uncacheable.load(std::memory_order_relaxed);
    }

    /// nhlport (native bind cache): what binding `image_id` as a sampled texture does besides
    /// the lookups, for a caller that kept the image and view from an earlier bind.
    void RebindTexture(ImageId image_id);

    /// nhlport (Stage 2): true while `image_id` names a registered image.
    [[nodiscard]] bool IsImageRegistered(ImageId image_id) const noexcept {
        return image_id && slot_images.IsAllocated(image_id) &&
               True(slot_images[image_id].flags & ImageFlagBits::Registered);
    }

    /// nhlport (Stage 2): what FindRenderTarget/FindDepthTarget do to the image, for a caller that
    /// kept the view from an earlier call with the same descriptor while ImageSetGeneration() was
    /// unchanged (meta links and stencil links were made then and still stand).
    void ReplayTarget(ImageId image_id, bool depth);

    /// Updates image contents if it was modified by CPU.
    /// nhlport: write mip 0 / layer 0 of a colour image to captures/img_<addr>_<w>x<h>_<fmt>_f<frame>.raw
    void DumpImage(ImageId image_id);

    void UpdateImage(ImageId image_id) {
        Image& image = slot_images[image_id];
        TouchImage(image);
        if (image.streamed) {
            // nhlport: CPU-streamed texture (e.g. a software-decoded 960x540 R8 plane written by
            // several Job threads every frame): re-protecting it after every write fault cost
            // ~40 page faults per frame. Upload it once per frame unconditionally instead.
            const u64 frame = VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed);
            if (image.streamed_refresh_frame != frame) {
                image.streamed_refresh_frame = frame;
                image.flags |= ImageFlagBits::CpuDirty;
            }
        } else {
            TrackImage(image_id);
        }
        RefreshImage(image);
    }

    /// Resolves overlap between existing cache image and pending merged image
    [[nodiscard]] std::tuple<ImageId, int, int> ResolveOverlap(const ImageInfo& info,
                                                               BindingType binding,
                                                               ImageId cache_img_id,
                                                               ImageId merged_image_id);

    /// Resolves depth overlap and either re-creates the image or returns existing one
    /// nhlport: recreate depth images sampled with a colour format (see texture_cache.cpp).
    [[nodiscard]] bool DepthAsColorFix() const;

    [[nodiscard]] ImageId ResolveDepthOverlap(const ImageInfo& requested_info, BindingType binding,
                                              ImageId cache_img_id);

    /// Creates a new image with provided image info and copies subresources from image_id
    [[nodiscard]] ImageId ExpandImage(const ImageInfo& info, ImageId image_id);

    /// Reuploads image contents.
    void RefreshImage(Image& image);

    /// Retrieves the sampler that matches the provided S# descriptor.
    [[nodiscard]] vk::Sampler GetSampler(const AmdGpu::Sampler& sampler,
                                         AmdGpu::BorderColorBuffer border_color_base,
                                         bool is_depth);

    /// Retrieves the image with the specified id.
    [[nodiscard]] Image& GetImage(ImageId id) {
        auto& image = slot_images[id];
        TouchImage(image);
        return image;
    }

    /// Retrieves the image view with the specified id.
    [[nodiscard]] ImageView& GetImageView(ImageId id) {
        return slot_image_views[id];
    }

    /// Get the associated depth stencil image if it is still valid.
    ImageId GetAssociatedDepth(Image& image) {
        if (!image.depth_id) {
            return {};
        }
        if (slot_images.IsAllocated(image.depth_id)) {
            auto& depth_image = slot_images[image.depth_id];
            if (depth_image.image_uid == image.depth_uid &&
                depth_image.flags & ImageFlagBits::Registered) {
                return image.depth_id;
            }
        }
        // The linked depth image is no longer valid, disassociate it.
        image.DisassociateDepth();
        return {};
    }

    enum class MetaType {
        CMask,
        FMask,
        HTile,
    };

    /// Returns meta type if the specified address is a metadata surface.
    std::optional<MetaType> IsMeta(VAddr address) const {
        auto it = surface_metas.find(address);
        if (it != surface_metas.end()) {
            return it->second.type;
        }
        return std::nullopt;
    }

    /// nhlport: human-readable description of a metadata surface for the diagnostic log.
    std::string DescribeMeta(VAddr address) const {
        const auto it = surface_metas.find(address);
        if (it == surface_metas.end()) {
            return "unknown metadata";
        }
        const auto& m = it->second;
        return fmt::format("{} of {} (refs {}, clear mask {:#x}, read by shaders {})",
                           m.type == MetaType::CMask   ? "CMASK"
                           : m.type == MetaType::HTile ? "HTILE"
                                                       : "FMASK",
                           m.owner.empty() ? "unknown image" : m.owner, m.refs,
                           static_cast<u32>(m.clear_mask), m.shader_read);
    }

    /// nhlport: a shader read this metadata surface as a buffer (NHL 24 derives its UI coverage
    /// mask from the CMASK of the UI target; the emulator hands out "fully expanded" instead of
    /// the per-tile "written since the fast clear" state). Kept for the diagnostic log and
    /// Rasterizer::ColorClearValue; the address is remembered outside the entry so it survives
    /// the entry being erased with its last owner and recreated later.
    void MarkMetaShaderRead(VAddr address) {
        meta_shader_read.insert(address);
        if (auto it = surface_metas.find(address); it != surface_metas.end()) {
            it->second.shader_read = true;
        }
    }
    bool IsMetaShaderRead(VAddr address) const {
        return address != 0 && meta_shader_read.contains(address);
    }

    /// Returns true if a slice of the specified metadata surface has been cleared.
    bool IsMetaCleared(VAddr address, u32 slice) const {
        const auto& it = surface_metas.find(address);
        if (it != surface_metas.end()) {
            return it->second.clear_mask & (1u << slice);
        }
        return false;
    }

    /// Clears all slices of the specified metadata surface.
    bool ClearMeta(VAddr address) {
        auto it = surface_metas.find(address);
        if (it != surface_metas.end()) {
            it->second.clear_mask = u32(-1);
            return true;
        }
        return false;
    }

    /// Updates the state of a slice of the specified metadata surface.
    bool TouchMeta(VAddr address, u32 slice, bool is_clear) {
        auto it = surface_metas.find(address);
        if (it != surface_metas.end()) {
            if (is_clear) {
                it->second.clear_mask |= 1u << slice;
            } else {
                it->second.clear_mask &= ~(1u << slice);
            }
            return true;
        }
        return false;
    }

    /// Runs the garbage collector.
    void RunGarbageCollector();

    template <typename Func>
    void ForEachImageInRegion(VAddr cpu_addr, size_t size, Func&& func) {
        using FuncReturn = typename std::invoke_result<Func, ImageId, Image&>::type;
        static constexpr bool BOOL_BREAK = std::is_same_v<FuncReturn, bool>;
        const u64 first_page = cpu_addr >> Traits::PAGE_BITS;
        ForEachPage(cpu_addr, size, [this, first_page, cpu_addr, size, func](u64 page) {
            const auto it = page_table.find(page);
            if (it == nullptr) {
                if constexpr (BOOL_BREAK) {
                    return false;
                } else {
                    return;
                }
            }
            for (const auto& entry : it->entries) {
                const u64 base_page = entry.Address() >> Traits::PAGE_BITS;
                if (page != std::max(first_page, base_page)) {
                    continue;
                }
                if (!entry.Overlaps(cpu_addr, size)) {
                    continue;
                }
                Image& image = slot_images[entry.id];
                if constexpr (BOOL_BREAK) {
                    if (func(entry.id, image)) {
                        return true;
                    }
                } else {
                    func(entry.id, image);
                }
            }
            if constexpr (BOOL_BREAK) {
                return false;
            }
        });
    }

    template <typename Func>
    void ForEachImageWithAddress(VAddr cpu_addr, Func&& func) {
        const auto it = page_table.find(cpu_addr >> Traits::PAGE_BITS);
        if (it == nullptr) {
            return;
        }
        const u32 key = u32(cpu_addr >> 8);
        for (const auto& entry : it->entries) {
            if (entry.key == key) {
                func(entry.id, slot_images[entry.id]);
            }
        }
    }

private:
    [[nodiscard]] ImageId CreateImage(const ImageInfo& info);
    void RefreshImage(Image& image, bool expanding, u32 first_level = 0);

    /// Iterate over all page indices in a range
    template <typename Func>
    static void ForEachPage(PAddr addr, size_t size, Func&& func) {
        static constexpr bool RETURNS_BOOL = std::is_same_v<std::invoke_result<Func, u64>, bool>;
        const u64 page_end = (addr + size - 1) >> Traits::PAGE_BITS;
        for (u64 page = addr >> Traits::PAGE_BITS; page <= page_end; ++page) {
            if constexpr (RETURNS_BOOL) {
                if (func(page)) {
                    break;
                }
            } else {
                func(page);
            }
        }
    }

    /// Copies image memory back to CPU.
    void DownloadImageMemory(ImageId image_id, bool sync = false);
    void DumpImageToDisk(Image& image);
    void ApplyPortraitOverride(Image& image);
    void ApplyTextureOverride(Image& image, u64 guest_hash_before_upload = 0);
    void InstallPortrait(Image& image, u32 player_id);
    void RefreshPortraitOnBind(Image& image);

    /// Register image in the page table
    void RegisterImage(ImageId image);

    /// Unregister image from the page table
    void UnregisterImage(ImageId image);

    /// Track CPU reads and writes for image
    void TrackImage(ImageId image_id);

    /// Stop tracking CPU reads and writes for image
    void UntrackImage(ImageId image_id);
    void UntrackImageHead(ImageId image_id);
    void UntrackImageTail(ImageId image_id);

    void MarkAsMaybeDirty(ImageId image_id, Image& image);

    /// Removes the image and any views/surface metas that reference it.
    void DeleteImage(ImageId image_id);

    /// Touch the image in the LRU cache.
    void TouchImage(Image& image) {
        image_lru_cache.Touch(image, gc_tick);
    }

    /// Removes image from the cache and schedules it for deletion.
    void FreeImage(ImageId image_id) {
        {
            std::scoped_lock lk{slot_images[image_id].mutex};
            UntrackImage(image_id);
        }
        UnregisterImage(image_id);
        DeleteImage(image_id);
    }

    void GarbageCollectImages();
    void GarbageCollectSamplers();

    /// Remembers an image left alive beside a newer image at the same address.
    void NoteStaleAlias(ImageId image_id);

    /// Frees remembered aliases that went idle after a newer image took over their address.
    void CollectStaleAliases();

private:
    const Vulkan::Instance& instance;
    Vulkan::Scheduler& scheduler;
    Vulkan::Runtime& runtime;
    AmdGpu::Liverpool* liverpool;
    BufferCache& buffer_cache;
    PageManager& tracker;
    PageTable page_table;
    Common::SlotVector<Image> slot_images;
    Common::SlotVector<ImageView> slot_image_views;
    Common::SlotVector<Sampler> slot_samplers;
    BlitHelper blit_helper;
    TileManager tile_manager;
    absl::flat_hash_map<u64, SamplerId> samplers;
    absl::flat_hash_set<ImageId> download_images;
    std::mutex stale_aliases_mutex;
    absl::flat_hash_set<ImageId> stale_aliases;
    static constexpr size_t MaxArrayLayerHashes = 4096;
    std::mutex array_hash_mutex;
    std::unordered_map<u64, std::array<u64, 4>> array_layer_hashes;
    u64 total_used_memory = 0;
    u64 trigger_gc_memory = 0;
    u64 pressure_gc_memory = 0;
    u64 critical_gc_memory = 0;
    u64 total_used_samplers = 0;
    u64 trigger_gc_samplers = 0;
    u64 pressure_gc_samplers = 0;
    u64 critical_gc_samplers = 0;
    u64 gc_tick = 0;
    Common::LRUCache<Image> image_lru_cache;
    Common::LRUCache<Sampler> sampler_lru_cache;
    const bool readback_linear_images;
    std::mutex download_images_mutex;
    struct MetaDataInfo {
        MetaType type;
        s32 clear_mask = -1;
        u32 refs = 0; ///< nhlport: images linked to this metadata surface
        bool shader_read = false; ///< nhlport: a shader reads this surface (coverage masks)
        std::string owner;        ///< nhlport: last image linked (diagnostics)
    };

    /// nhlport: link an image to a metadata surface. The entry is created on first use (all
    /// slices cleared, like upstream) and shared by every image that names the same address;
    /// its clear state survives the deletion of any one of them. Every image counts once per
    /// metadata type (image.meta_links), so refs == number of live images linked to the entry
    /// and the entry goes away with the last of them (NHLPORT_META_ERASE=1: with the first).
    void LinkMeta(Image& image, MetaType type, VAddr address, s32 initial_clear_mask = -1);
    void UnlinkMeta(Image& image, MetaType type);
    void UnlinkMeta(VAddr address);
    static VAddr& MetaLink(Image& image, MetaType type);
    absl::flat_hash_map<VAddr, MetaDataInfo> surface_metas;
    absl::flat_hash_set<VAddr> meta_shader_read; ///< nhlport: see MarkMetaShaderRead

    /// nhlport: NHL 24 builds its mip chains level by level (each downsample pass binds the
    /// texture with one more mip), which upstream handles by re-creating the image for every
    /// level. Remember the deepest chain seen per (address, mip-0 size, format) and create the
    /// image with that depth straight away.
    struct MipMemoKey {
        VAddr address;
        u32 width;
        u32 height;
        vk::Format format;
        bool operator==(const MipMemoKey&) const = default;
        template <typename H>
        friend H AbslHashValue(H h, const MipMemoKey& k) {
            return H::combine(std::move(h), k.address, k.width, k.height, static_cast<u32>(k.format));
        }
    };
    absl::flat_hash_map<MipMemoKey, u32> mip_memo;

    void RememberMips(const ImageInfo& info);
    void ApplyRememberedMips(ImageInfo& info) const;

    // nhlport (TR P1-A): FindImage memo for texture and storage bindings
    // (NHLPORT_OPT_TEX_MEMO=1). An entry is valid while image_set_generation is unchanged;
    // RegisterImage and UnregisterImage bump it.
    struct TexMemoEntry {
        u64 generation{};
        u64 info_serial{};
        SubresourceRange view_range{};
        ImageId image_id{};
        s32 view_mip{-1};
        s32 view_slice{-1};
        BindingType type{};
        bool exact_fmt{};
        bool valid{};
        ImageInfo info{};
    };
    static constexpr size_t TEX_MEMO_ENTRIES = 8192;
    static constexpr u64 TEX_MEMO_REPORT_INTERVAL = 500'000;
    bool tex_memo_enabled{};
    bool tex_memo_verify{};
    bool overlap_pure{};
    u64 image_set_generation{};
    struct ImageSetChange {
        u64 generation{};
        VAddr begin{};
        VAddr end{};
    };
    static constexpr u64 IMAGE_SET_CHANGES = 256;
    std::array<ImageSetChange, IMAGE_SET_CHANGES> image_set_changes{};
    void NoteImageSetChange(const ImageInfo& info) {
        ++image_set_generation;
        image_set_changes[image_set_generation % IMAGE_SET_CHANGES] = {
            image_set_generation, info.guest_address, info.guest_address + info.guest_size};
    }
    u64 tex_memo_reported_generation{};
    u64 tex_memo_reported_lookups{};
    u64 tex_memo_reported_hits{};
    std::vector<TexMemoEntry> tex_memo;
    std::atomic<u64> tex_memo_lookups{};
    std::atomic<u64> tex_memo_hits{};
    std::atomic<u64> tex_memo_stores{};
    std::atomic<u64> tex_memo_uncacheable{};
    std::atomic<u64> tex_memo_mismatches{};
    std::atomic<u64> tex_memo_stale{};
    std::atomic<u64> tex_memo_impure{};

    size_t TexMemoSlot(const ImageDesc& desc, bool exact_fmt) const;
    bool TexMemoMatches(const TexMemoEntry& entry, const ImageDesc& desc,
                        bool exact_fmt) const;
    ImageId TexMemoReplay(const TexMemoEntry& entry, ImageDesc& desc);
    void TexMemoReport();

    ImageId ReviveParkedAlias(const ImageInfo& info);
    void ParkAlias(ImageId image_id);
    void ExpireParkedAliases(u64 max_idle_ticks);
    struct ParkedAlias {
        ImageId image_id;
        u64 tick;
    };
    std::vector<ParkedAlias> parked_aliases;

    void ReapImages(std::stop_token stop);
    std::mutex reap_mutex;
    std::condition_variable_any reap_cv;
    std::vector<UniqueImage> reap_queue;
    std::jthread reap_thread;
};

} // namespace VideoCore

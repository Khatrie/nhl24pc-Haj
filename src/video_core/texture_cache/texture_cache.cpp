// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <chrono>
#include <cstring>
#include <string_view>
#include <array>
#include <bit>
#include <span>
#include "common/diag_log.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include <tuple>
#include <limits>
#include <xxhash.h>

#include "common/assert.h"
#include "common/thread.h"
#include "video_core/perf_counters.h"
#include "common/debug.h"
#include "common/div_ceil.h"
#include "common/hash.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/host_compatibility.h"
#include "video_core/texture_cache/texture_cache.h"
#include <vulkan/vulkan_format_traits.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>
#include "video_core/texture_cache/tile_manager.h"

namespace VideoCore {

static constexpr u32 MAX_IMAGES = std::numeric_limits<u16>::max();
static constexpr u32 MAX_IMAGE_VIEWS = std::numeric_limits<u16>::max();
static constexpr u32 MAX_SAMPLERS = std::numeric_limits<u16>::max();

TextureCache::TextureCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                           Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                           BufferCache& buffer_cache_, PageManager& tracker_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, liverpool{liverpool_},
      buffer_cache{buffer_cache_}, tracker{tracker_}, slot_images{MAX_IMAGES},
      slot_image_views{MAX_IMAGE_VIEWS}, slot_samplers{MAX_SAMPLERS},
      blit_helper{instance, scheduler},
      tile_manager{instance, scheduler, runtime, buffer_cache.GetStreamBuffer()},
      readback_linear_images{EmulatorSettings.IsReadbackLinearImagesEnabled()} {

    reap_thread = std::jthread([this](std::stop_token stop) { ReapImages(stop); });

    u32 max_samplers = instance.GetMaxSamplerAllocationCount();
    trigger_gc_samplers = max_samplers * 3 / 4;
    pressure_gc_samplers = max_samplers * 7 / 8;
    critical_gc_samplers = max_samplers * 15 / 16;

    // nhlport (TR P1-A): texture lookup memo.
    // nhlport (TR-09): on by default after checkpoint 2 (0 verify mismatches in 80M lookups);
    // NHLPORT_OPT_TEX_MEMO=0 restores the unmemoized lookup.
    if (const char* v = std::getenv("NHLPORT_OPT_TEX_MEMO"); !(v && v[0] == '0')) {
        tex_memo_enabled = true;
        tex_memo.resize(TEX_MEMO_ENTRIES);
        const char* verify = std::getenv("NHLPORT_OPT_TEX_MEMO_VERIFY");
        tex_memo_verify = verify && verify[0] == '1';
        LOG_INFO(Render, "texture lookup memo enabled ({} entries, verify {})",
                 TEX_MEMO_ENTRIES, tex_memo_verify ? "on" : "off");
    }
    // Set up garbage collection parameters.
    if (!instance.CanReportMemoryUsage()) {
        trigger_gc_memory = 0;
        pressure_gc_memory = DEFAULT_PRESSURE_GC_MEMORY;
        critical_gc_memory = DEFAULT_CRITICAL_GC_MEMORY;
        return;
    }

    const s64 device_local_memory = static_cast<s64>(instance.GetTotalMemoryBudget());
    const s64 min_spacing_expected = device_local_memory - 1_GB;
    const s64 min_spacing_critical = device_local_memory - 512_MB;
    const s64 mem_threshold = std::min<s64>(device_local_memory, TARGET_GC_THRESHOLD);
    const s64 min_vacancy_expected = (6 * mem_threshold) / 10;
    const s64 min_vacancy_critical = (2 * mem_threshold) / 10;
    const s64 min_pressure_floor =
        std::clamp<s64>(device_local_memory / 4, 256_MB, DEFAULT_PRESSURE_GC_MEMORY);
    const s64 min_critical_floor =
        std::clamp<s64>(device_local_memory / 2, 512_MB, DEFAULT_CRITICAL_GC_MEMORY);
    pressure_gc_memory = static_cast<u64>(
        std::max<s64>(std::min(device_local_memory - min_vacancy_expected, min_spacing_expected),
                      min_pressure_floor));
    critical_gc_memory = static_cast<u64>(
        std::max<s64>(std::min(device_local_memory - min_vacancy_critical, min_spacing_critical),
                      min_critical_floor));
    trigger_gc_memory = static_cast<u64>((device_local_memory - mem_threshold) / 2);
}

TextureCache::~TextureCache() {
    reap_thread = {};
    reap_queue.clear();
    UniqueImage::TrimRecycled();
}

void TextureCache::ReapImages(std::stop_token stop) {
    Common::SetCurrentThreadName("shadPS4:GpuImageReaper");
    while (!stop.stop_requested()) {
        std::vector<UniqueImage> dead;
        {
            std::unique_lock lk{reap_mutex};
            reap_cv.wait_for(lk, stop, std::chrono::milliseconds{500},
                             [this] { return !reap_queue.empty(); });
            dead.swap(reap_queue);
        }
        for (auto& image : dead) {
            UniqueImage::Recycle(std::move(image));
        }
        UniqueImage::TrimRecycled(std::chrono::seconds{2});
    }
}

void TextureCache::ProcessDownloadImages() {
    std::unique_lock lk{download_images_mutex};
    for (const ImageId image_id : download_images) {
        DownloadImageMemory(image_id, true);
    }
    download_images.clear();
}

void TextureCache::DownloadImageMemory(ImageId image_id, bool sync) {
    Image& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::GpuModified)) {
        return;
    }
    const u32 download_size = image.info.pitch * image.info.size.height * image.info.size.depth *
                              image.info.resources.layers * (image.info.num_bits / 8);
    ASSERT(download_size <= image.info.guest_size);
    buffer_cache.ResolvePendingReadbacks(image.info.guest_address, download_size, true);
    const auto download =
        runtime.GetStagingPool().Request(download_size, MemoryType::HostCached, 16, !sync);
    const vk::BufferImageCopy image_download = {
        .bufferOffset = download.offset,
        .bufferRowLength = image.info.pitch,
        .bufferImageHeight = image.info.size.height,
        .imageSubresource =
            {
                .aspectMask = image.info.props.is_depth ? vk::ImageAspectFlagBits::eDepth
                                                        : vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
        .imageOffset = {0, 0, 0},
        .imageExtent = {image.info.size.width, image.info.size.height, image.info.size.depth},
    };
    runtime.DownloadImage(&image, download.buffer, std::span{&image_download, 1});
    if (sync) {
        scheduler.Finish();
        download.Invalidate();
        Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(image.info.guest_address),
                                                  download.mapped, download_size);
    } else {
        scheduler.DeferPriorityOperation(
            [this, device_addr = image.info.guest_address, download, download_size] {
                download.Invalidate();
                Core::Memory::Instance()->TryWriteBacking(std::bit_cast<u8*>(device_addr),
                                                          download.mapped, download_size);
                runtime.GetStagingPool().FreeDeferred(download);
            });
    }
}

namespace {
// Controller prompt packs: <user>/prompt_packs/<NHLPORT_PROMPT_LAYOUT>/<hash>.dds replaces the
// uploaded texture whose mip 0 has that XXH3 hash.
struct TextureOverrideEntry {
    u32 width{};
    u32 height{};
    u32 mips{};
    u32 dxgi{};
    std::vector<u8> data;
};

struct TextureOverrideCfg {
    bool enabled{false};
    std::unordered_map<u64, TextureOverrideEntry> overrides;
    std::unordered_set<u32> target_dims;
    std::unordered_set<u32> target_formats;
};

const TextureOverrideCfg& GetTextureOverrideCfg() {
    static const TextureOverrideCfg cfg = [] {
        TextureOverrideCfg c;
        const auto user_dir = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
        std::error_code ec;
        std::vector<std::filesystem::path> directories;
        if (const char* pack = std::getenv("NHLPORT_PROMPT_LAYOUT"); pack &&
            (std::strcmp(pack, "xbox") == 0 || std::strcmp(pack, "nintendo") == 0)) {
            directories.push_back(user_dir / "prompt_packs" / pack);
        }
        for (const auto& directory : directories) {
            ec.clear();
            if (!std::filesystem::is_directory(directory, ec)) {
                continue;
            }
            for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
                if (!entry.is_regular_file(ec) || entry.path().extension() != ".dds") {
                    continue;
                }
                const std::string stem = entry.path().stem().string();
                u64 hash = 0;
                size_t last_underscore = stem.rfind('_');
                std::string hash_str =
                    (last_underscore != std::string::npos) ? stem.substr(last_underscore + 1) : stem;
                if (hash_str.size() == 16 &&
                    hash_str.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos) {
                    hash = std::strtoull(hash_str.c_str(), nullptr, 16);
                }
                if (hash == 0) {
                    continue;
                }
                std::ifstream in(entry.path(), std::ios::binary);
                if (!in) {
                    continue;
                }
                std::vector<u8> file((std::istreambuf_iterator<char>(in)),
                                     std::istreambuf_iterator<char>());
                if (file.size() < 128 || std::memcmp(file.data(), "DDS ", 4) != 0) {
                    continue;
                }
                u32 h = 0, w = 0, mips = 0;
                std::memcpy(&h, file.data() + 12, 4);
                std::memcpy(&w, file.data() + 16, 4);
                std::memcpy(&mips, file.data() + 28, 4);
                if (w == 0 || h == 0) {
                    continue;
                }
                if (mips == 0) {
                    mips = 1;
                }

                TextureOverrideEntry oe;
                oe.width = w;
                oe.height = h;
                oe.mips = mips;

                size_t data_offset = 128;
                if (std::memcmp(file.data() + 84, "DX10", 4) == 0 && file.size() >= 148) {
                    data_offset = 148;
                    std::memcpy(&oe.dxgi, file.data() + 128, 4);
                } else if (std::memcmp(file.data() + 84, "DXT1", 4) == 0) {
                    oe.dxgi = 71;
                } else if (std::memcmp(file.data() + 84, "DXT5", 4) == 0) {
                    oe.dxgi = 77;
                } else if (std::memcmp(file.data() + 84, "BC7", 3) == 0 ||
                           std::memcmp(file.data() + 84, "BC7U", 4) == 0) {
                    oe.dxgi = 98;
                }

                if (file.size() <= data_offset) {
                    continue;
                }
                oe.data.assign(file.begin() + data_offset, file.end());
                c.target_dims.insert((w << 16) | h);
                c.target_formats.insert(oe.dxgi);
                c.overrides[hash] = std::move(oe);
                LOG_INFO(Render,
                         "texture override loaded: hash {:016x} ({}x{}, mips {}, dxgi {}) from {}",
                         hash, w, h, mips, oe.dxgi, entry.path().filename().string());
            }
        }
        c.enabled = !c.overrides.empty();
        return c;
    }();
    return cfg;
}

u32 DxgiFormatFor(vk::Format f) {
    switch (f) {
    case vk::Format::eR8G8B8A8Unorm: return 28;
    case vk::Format::eR8G8B8A8Srgb: return 29;
    case vk::Format::eB8G8R8A8Unorm: return 87;
    case vk::Format::eB8G8R8A8Srgb: return 91;
    case vk::Format::eR8Unorm: return 61;
    case vk::Format::eBc1RgbaUnormBlock: return 71;
    case vk::Format::eBc1RgbUnormBlock: return 71;
    case vk::Format::eBc1RgbaSrgbBlock: return 72;
    case vk::Format::eBc1RgbSrgbBlock: return 72;
    case vk::Format::eBc2UnormBlock: return 74;
    case vk::Format::eBc2SrgbBlock: return 75;
    case vk::Format::eBc3UnormBlock: return 77;
    case vk::Format::eBc3SrgbBlock: return 78;
    case vk::Format::eBc4UnormBlock: return 80;
    case vk::Format::eBc5UnormBlock: return 83;
    case vk::Format::eBc7UnormBlock: return 98;
    case vk::Format::eBc7SrgbBlock: return 99;
    default: return 0;
    }
}

} // namespace

void TextureCache::ApplyTextureOverride(Image& image) {
    const auto& info = image.info;
    if (info.props.is_depth || info.num_samples > 1 || info.resources.layers != 1 ||
        info.props.is_volume || image.usage.render_target) {
        return;
    }
    const auto& cfg = GetTextureOverrideCfg();
    if (!cfg.enabled || cfg.overrides.empty()) {
        return;
    }
    const u32 w = info.size.width;
    const u32 h = info.size.height;
    const u32 dxgi = DxgiFormatFor(info.pixel_format);
    if (dxgi == 0 || cfg.target_dims.count((w << 16) | h) == 0 ||
        cfg.target_formats.count(dxgi) == 0) {
        return;
    }

    const auto bx = vk::blockExtent(info.pixel_format)[0];
    const auto by = vk::blockExtent(info.pixel_format)[1];
    const u32 blocks_w = Common::DivCeil(w, u32(bx));
    const u32 blocks_h = Common::DivCeil(h, u32(by));
    const u32 bsize = vk::blockSize(info.pixel_format);
    const u32 mip0_size = blocks_w * blocks_h * bsize;

    const auto download =
        runtime.GetStagingPool().Request(mip0_size, MemoryType::HostCached, 16, true);
    const vk::BufferImageCopy dl = {
        .bufferOffset = download.offset,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor,
                             .mipLevel = 0,
                             .baseArrayLayer = 0,
                             .layerCount = 1},
        .imageOffset = {0, 0, 0},
        .imageExtent = {w, h, 1},
    };
    scheduler.EndRendering();
    runtime.DownloadImage(&image, download.buffer, std::span{&dl, 1});
    // Hash once the GPU has run the download instead of waiting for it here; a matching prompt
    // is replaced a frame or two later.
    const ImageId image_id = slot_images.GetSlotId(image);
    scheduler.DeferOperation([this, image_id, uid = image.image_uid, download, mip0_size] {
        download.Invalidate();
        const u64 hash = XXH3_64bits(download.mapped, mip0_size);
        runtime.GetStagingPool().FreeDeferred(download);
        if (!IsImageRegistered(image_id) || slot_images[image_id].image_uid != uid) {
            return;
        }
        Image& target = slot_images[image_id];
        target.content_hash = hash ? hash : 1ULL;
        const auto& overrides = GetTextureOverrideCfg().overrides;
        if (const auto it = overrides.find(hash); it != overrides.end()) {
            UploadTextureOverride(target, it->second.mips, it->second.data);
        }
    });
}

void TextureCache::UploadTextureOverride(Image& image, u32 mips, std::span<const u8> data) {
    const auto& info = image.info;
    const u32 w = info.size.width;
    const u32 h = info.size.height;
    const u64 hash = image.content_hash;
    const auto bx = vk::blockExtent(info.pixel_format)[0];
    const auto by = vk::blockExtent(info.pixel_format)[1];
    const u32 bsize = vk::blockSize(info.pixel_format);
    LOG_INFO(Render, "Applying texture override for hash {:016x} ({}x{})", hash, w, h);

    const u32 levels = std::min<u32>(mips, info.resources.levels);
    SmallVector<vk::BufferImageCopy, 12> copies;
    u64 total = 0;
    for (u32 m = 0; m < levels; ++m) {
        const u32 mw = std::max(w >> m, 1u);
        const u32 mh = std::max(h >> m, 1u);
        const u32 mbw = Common::DivCeil(mw, u32(bx));
        const u32 mbh = Common::DivCeil(mh, u32(by));
        const u64 msize = u64(mbw) * mbh * bsize;
        if (total + msize > data.size()) {
            break;
        }
        copies.push_back({
            .bufferOffset = total,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor,
                                 .mipLevel = m,
                                 .baseArrayLayer = 0,
                                 .layerCount = 1},
            .imageOffset = {0, 0, 0},
            .imageExtent = {mw, mh, 1},
        });
        total += msize;
    }
    if (copies.empty()) {
        return;
    }
    const auto staging =
        runtime.GetStagingPool().Request(total, MemoryType::HostUncached, 16, false);
    std::memcpy(staging.mapped, data.data(), total);
    staging.buffer->Flush(staging.offset, total);
    for (auto& c : copies) {
        c.bufferOffset += staging.offset;
    }
    scheduler.EndRendering();
    runtime.UploadImage(&image, staging.buffer, copies);
    LOG_INFO(Render, "Successfully replaced texture {:016x} ({} mips uploaded)", hash, copies.size());
}

void TextureCache::MarkAsMaybeDirty(ImageId image_id, Image& image) {
    if (image.hash == 0) {
        // Initialize hash
        const u8* addr = std::bit_cast<u8*>(image.info.guest_address);
        image.hash = XXH3_64bits(addr, image.info.guest_size);
    }
    image.flags |= ImageFlagBits::MaybeCpuDirty;
    UntrackImage(image_id);
}

static bool StreamedTexturesEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("NHLPORT_STREAMED");
        return !(env && env[0] == '0');
    }();
    return enabled;
}

static bool SkipSmallGpuInvalidations() {
    static const bool enabled = [] {
        const char* env = std::getenv("NHLPORT_GPU_INVAL_SMALL");
        return !(env && env[0] == '1');
    }();
    return enabled;
}

void TextureCache::InvalidateMemory(VAddr addr, size_t size, bool from_cp) {
    const auto pages_start = PageManager::GetPageAddr(addr);
    const auto pages_end = PageManager::GetNextPageAddr(addr + size - 1);

    SmallVector<ImageId, 8> image_ids;
    ForEachImageInRegion(pages_start, pages_end - pages_start,
                         [&](ImageId image_id, Image&) { image_ids.push_back(image_id); });

    for (const auto image_id : image_ids) {
        Image& image = slot_images[image_id];
        std::scoped_lock lk{image.mutex};

        const auto image_begin = image.info.guest_address;
        const auto image_end = image.info.guest_address + image.info.guest_size;
        if (image.Overlaps(addr, size)) {
            // Modified region overlaps image, so the image was definitely accessed by this fault.
            // Untrack the image, so that the range is unprotected and the guest can write freely.
            if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
                VideoCore::Perf::DrawLog(fmt::format(
                    "cpu-inval f{} d{} addr {:#x} size {} -> id {} {}x{} {} @ {:#x} rt {} gpumod {} thread {}",
                    VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                    VideoCore::Perf::draw_index.load(std::memory_order_relaxed), addr, size, image_id.index,
                    image.info.size.width, image.info.size.height, vk::to_string(image.info.pixel_format),
                    image.info.guest_address, u32(image.usage.render_target),
                    u32(True(image.flags & ImageFlagBits::GpuModified)), Common::GetCurrentThreadName()));
            }
            (from_cp ? Diag::C::tc_cp_inval : Diag::C::tc_cpu_inval)
                .fetch_add(1, std::memory_order_relaxed);
            if (from_cp) {
                // Render targets and GPU-written images keep their GPU copy; the inline write
                // is patched into the buffer cache. Sampled textures (glyph pages) re-upload.
                if (image.usage.render_target || image.usage.depth_target ||
                    True(image.flags & ImageFlagBits::GpuModified)) {
                    continue;
                }
                image.cp_written = true;
                image.streamed = false;
                image.flags |= ImageFlagBits::CpuDirty;
                continue;
            }
            image.flags |= ImageFlagBits::CpuDirty;
            UntrackImage(image_id);
            ++image.cpu_fault_count;
            {
                const u64 frame = VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed);
                if (image.last_fault_frame != frame) {
                    image.last_fault_frame = frame;
                    ++image.fault_frames;
                }
            }
            if (image.fault_frames >= 8 && !image.streamed && !image.cp_written && StreamedTexturesEnabled() &&
                !image.info.props.is_block && image.info.guest_size <= (8u << 20) &&
                image.info.guest_size >= (256u << 10)) {
                image.streamed = true;
                VideoCore::Perf::streamed_images.fetch_add(1, std::memory_order_relaxed);
                LOG_INFO(Render, "streamed texture: id {} {}x{} {} @ {:#x} (uploaded once per frame)",
                         image_id.index, image.info.size.width, image.info.size.height,
                         vk::to_string(image.info.pixel_format), image.info.guest_address);
            }
        } else if (pages_end < image_end) {
            // This page access may or may not modify the image.
            // We should not mark it as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            // Remove tracking from this page only.
            UntrackImageHead(image_id);
        } else if (image_begin < pages_start) {
            // This page access does not modify the image but the page should be untracked.
            // We should not mark this image as dirty now. If it really was modified
            // it will receive more invalidations on its other pages.
            UntrackImageTail(image_id);
        } else {
            // Image begins and ends on this page so it can not receive any more invalidations.
            // We will check it's hash later to see if it really was modified.
            MarkAsMaybeDirty(image_id, image);
        }
    }
}

void TextureCache::InvalidateMemoryFromGPU(VAddr address, size_t max_size) {
    ForEachImageInRegion(address, max_size, [&](ImageId image_id, Image& image) {
        // Only consider images that match base address.
        // TODO: Maybe also consider subresources
        if (image.info.guest_address != address) {
            return;
        }
        // nhlport: NHL 24's compute metadata clears (16 KB CMASK-sized writes) land on the base
        // address of live 1080p render / depth targets every frame; reloading the whole 8 MB
        // target from the buffer cache for that is wasted work (the target is cleared or fully
        // redrawn before use anyway). Writes smaller than 1/8 of a GPU-rendered target are ignored
        // (NHLPORT_GPU_INVAL_SMALL=1 restores the upstream behaviour).
        if (SkipSmallGpuInvalidations() && (image.usage.render_target || image.usage.depth_target) &&
            True(image.flags & ImageFlagBits::GpuModified) && max_size * 8 < image.info.guest_size) {
            VideoCore::Perf::gpu_inval_skipped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // Ensure image is reuploaded when accessed again.
        if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
            VideoCore::Perf::DrawLog(fmt::format(
                "gpu-inval f{} d{} src {} addr {:#x} size {:#x} -> id {} {}x{} {} @ {:#x} rt {} gpumod {}",
                VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                VideoCore::Perf::draw_index.load(std::memory_order_relaxed), VideoCore::Perf::inval_source,
                address, max_size, image_id.index, image.info.size.width, image.info.size.height,
                vk::to_string(image.info.pixel_format), image.info.guest_address,
                u32(image.usage.render_target), u32(True(image.flags & ImageFlagBits::GpuModified))));
        }
        Diag::C::tc_gpu_inval.fetch_add(1, std::memory_order_relaxed);
        image.flags |= ImageFlagBits::GpuDirty;
    });
}

void TextureCache::UnmapMemory(VAddr cpu_addr, size_t size) {
    SmallVector<ImageId, 16> deleted_images;
    ForEachImageInRegion(cpu_addr, size, [&](ImageId id, Image&) { deleted_images.push_back(id); });
    for (const ImageId id : deleted_images) {
        // TODO: Download image data back to host.
        VideoCore::Perf::NoteFree(VideoCore::Perf::FreeUnmap);
        FreeImage(id);
    }
}

void TextureCache::ReleaseMemory(VAddr cpu_addr, size_t size) {
    SmallVector<ImageId, 16> released_images;
    ForEachImageInRegion(cpu_addr, size, [&](ImageId id, Image& image) {
        if (image.info.guest_address >= cpu_addr &&
            image.info.guest_address + image.info.guest_size <= cpu_addr + size) {
            released_images.push_back(id);
        }
    });
    for (const ImageId id : released_images) {
        VideoCore::Perf::NoteFree(VideoCore::Perf::FreeRelease);
        FreeImage(id);
    }
}

// nhlport: NHLPORT_DEPTH_COLOR_FIX=1 / 0 forces the depth-as-colour fix on / off; by default it is
// on for PS4 Pro mode and NVIDIA Pascal (GTX 10xx, GT 10xx, MX 1xx, TITAN X/Xp, Quadro P), where
// depth-as-colour aliasing invalidates image views and produces black frames / GPU faults.
bool TextureCache::DepthAsColorFix() const {
    static const bool enabled = [this] {
        if (const char* env = std::getenv("NHLPORT_DEPTH_COLOR_FIX"); env && env[0]) {
            return env[0] != '0';
        }
        if (EmulatorSettings.IsNeo()) {
            return true;
        }
        if (instance.GetVendorID() == 0x10DE) {
            const std::string_view name = instance.GetModelName();
            for (const std::string_view key : {"GTX 10", "GT 10", "MX1", "MX 1", "MX2", "MX 2",
                                               "TITAN X", "TITAN Xp", "Quadro P", "Tesla P"}) {
                if (name.find(key) != std::string_view::npos) {
                    return true;
                }
            }
        }
        return false;
    }();
    static std::once_flag logged;
    std::call_once(logged, [&] {
        LOG_INFO(Render, "depth-as-colour fix: {}", enabled ? "on" : "off");
    });
    return enabled;
}

ImageId TextureCache::ResolveDepthOverlap(const ImageInfo& requested_info, BindingType binding,
                                          ImageId cache_image_id) {
    auto& cache_image = slot_images[cache_image_id];

    if (!cache_image.info.props.is_depth && !requested_info.props.is_depth) {
        return {};
    }

    const bool stencil_match =
        requested_info.props.has_stencil == cache_image.info.props.has_stencil;
    const bool bpp_match = requested_info.num_bits == cache_image.info.num_bits;

    // If an image in the cache has less slices we need to expand it
    bool recreate = !cache_image.info.resources.Contains(requested_info.resources);

    switch (binding) {
    case BindingType::Texture:
        // The guest requires a depth sampled texture, but cache can offer only Rxf. Need to
        // recreate the image.
        recreate |= requested_info.props.is_depth && !cache_image.info.props.is_depth;
        // nhlport: the guest samples a depth image with a colour format that has no depth
        // equivalent (NHL 24 aliases its depth buffer with B10G11R11 / A2B10G10R10 targets).
        // A colour view of a depth image is invalid Vulkan: newer GPUs tolerate it, GTX 10xx
        // (Pascal) raises "TEX FORMAT" and the device is lost. Recreate it as a colour image.
        if (DepthAsColorFix() && cache_image.info.props.is_depth && !requested_info.props.is_depth &&
            !Vulkan::LiverpoolToVK::IsFormatDepthCompatible(requested_info.pixel_format)) {
            recreate = true;
            static std::atomic<u64> n_fix{0};
            const u64 k = n_fix.fetch_add(1, std::memory_order_relaxed);
            if (k < 20 || k % 1000 == 0) {
                LOG_INFO(Render, "depth-as-colour fix #{}: {} sampled as {} @ {:#x}", k,
                         vk::to_string(cache_image.info.pixel_format),
                         vk::to_string(requested_info.pixel_format), requested_info.guest_address);
            }
        }
        break;
    case BindingType::Storage:
        // If the guest is going to use previously created depth as storage, the image needs to be
        // recreated. (TODO: Probably a case with linear rgba8 aliasing is legit)
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::RenderTarget:
        // Render target can have only Rxf format. If the cache contains only Dx[S8] we need to
        // re-create the image.
        ASSERT(!requested_info.props.is_depth);
        recreate |= cache_image.info.props.is_depth;
        break;
    case BindingType::DepthTarget:
        // The guest has requested previously allocated texture to be bound as a depth target.
        // In this case we need to convert Rx float to a Dx[S8] as requested
        recreate |= !cache_image.info.props.is_depth;

        // The guest is trying to bind a depth target and cache has it. Need to be sure that aspects
        // and bpp match
        recreate |= cache_image.info.props.is_depth && !(stencil_match && bpp_match);
        break;
    default:
        break;
    }

    if (recreate) {
        VideoCore::Perf::tc_depth_recreate.fetch_add(1, std::memory_order_relaxed);
        {
            static std::atomic<u64> n{0};
            const u64 k = n.fetch_add(1, std::memory_order_relaxed);
            if (k < 60 || k % 2000 == 0) {
                LOG_INFO(Render, "depth-recreate #{} binding {}: cache {}x{} {} mips {} layers {} depth {} -> req {}x{} {} mips {} layers {} depth {} @ {:#x}",
                         k, static_cast<u32>(binding), cache_image.info.size.width, cache_image.info.size.height,
                         vk::to_string(cache_image.info.pixel_format), cache_image.info.resources.levels,
                         cache_image.info.resources.layers, u32(cache_image.info.props.is_depth),
                         requested_info.size.width, requested_info.size.height,
                         vk::to_string(requested_info.pixel_format), requested_info.resources.levels,
                         requested_info.resources.layers, u32(requested_info.props.is_depth),
                         requested_info.guest_address);
            }
        }
        auto new_info = requested_info;
        new_info.resources = std::max(requested_info.resources, cache_image.info.resources);
        new_info.UpdateSize();
        auto new_image_id = ReviveParkedAlias(new_info);
        if (!new_image_id) {
            new_image_id = CreateImage(new_info);
        }

        // Inherit image usage
        auto& new_image = slot_images[new_image_id];
        new_image.usage = cache_image.usage;
        if (new_info.num_samples == 1 &&
            (new_info.resources.layers > cache_image.info.resources.layers ||
             new_info.resources.levels > cache_image.info.resources.levels)) {
            RefreshImage(new_image);
        }
        new_image.flags &= ~ImageFlagBits::Dirty;
        // When creating a depth buffer through overlap resolution don't clear it on first use.
        new_image.info.meta_info.htile_clear_mask = 0;
        // nhlport: NHL 24 aliases its depth buffer memory with a colour render target of the same
        // size and switches between the two every frame. Reinterpreting the old bits is only
        // meaningful when the new image is going to be *read* (texture / storage); for a render or
        // depth target the game overwrites the surface and the copied bits (depth shown as colour)
        // only cost a full-size copy per frame and leak garbage into untouched regions.
        const bool contents_matter =
            binding == BindingType::Texture || binding == BindingType::Storage;
        if (contents_matter) {
            runtime.CopyColorAndDepth(&cache_image, &new_image);
        } else {
            VideoCore::Perf::tc_depth_skip.fetch_add(1, std::memory_order_relaxed);
        }

        if (new_image.info.guest_address == cache_image.info.guest_address &&
            new_image.info.guest_size == cache_image.info.guest_size) {
            std::scoped_lock lk{new_image.mutex, cache_image.mutex};
            if (new_image.IsUntracked()) {
                new_image.track_addr = std::exchange(cache_image.track_addr, 0);
                new_image.track_addr_end = std::exchange(cache_image.track_addr_end, 0);
            }
        }
        VideoCore::Perf::NoteFree(VideoCore::Perf::FreeDepthRecreate);
        ParkAlias(cache_image_id);
        return new_image_id;
    }

    // Will be handled by view
    return cache_image_id;
}

static bool SameImageLayout(const ImageInfo& a, const ImageInfo& b) {
    return a.guest_address == b.guest_address && a.pixel_format == b.pixel_format &&
           a.type == b.type && a.resources == b.resources && a.size == b.size && a.num_bits == b.num_bits && a.num_samples == b.num_samples &&
           a.pitch == b.pitch && a.tile_mode == b.tile_mode && a.array_mode == b.array_mode &&
           a.alt_tile == b.alt_tile && a.props.is_depth == b.props.is_depth &&
           a.props.has_stencil == b.props.has_stencil && a.props.is_block == b.props.is_block &&
           a.props.is_volume == b.props.is_volume && a.stencil_addr == b.stencil_addr &&
           a.stencil_size == b.stencil_size;
}

// NHL 24 switches the same memory between a depth target and a colour target every frame. The
// image of the other kind is kept unregistered and brought back instead of creating a new one.
ImageId TextureCache::ReviveParkedAlias(const ImageInfo& info) {
    const auto it = std::ranges::find_if(parked_aliases, [&](const ParkedAlias& parked) {
        return SameImageLayout(slot_images[parked.image_id].info, info);
    });
    if (it == parked_aliases.end()) {
        return {};
    }
    const ImageId image_id = it->image_id;
    parked_aliases.erase(it);
    Image& image = slot_images[image_id];
    image.info = info;
    image.flags = ImageFlagBits::Dirty;
    image.binding = {};
    image.usage = {};
    image.hash = 0;
    image.cpu_fault_count = 0;
    image.fault_frames = 0;
    image.last_fault_frame = ~u64{0};
    image.cp_written = false;
    image.streamed = false;
    image.streamed_refresh_frame = ~u64{0};
    image.DisassociateDepth();
    RegisterImage(image_id);
    return image_id;
}

void TextureCache::ParkAlias(ImageId image_id) {
    static constexpr size_t MaxParkedAliases = 8;
    Image& image = slot_images[image_id];
    {
        std::scoped_lock lk{image.mutex};
        UntrackImage(image_id);
    }
    UnregisterImage(image_id);
    UnlinkMeta(image, MetaType::CMask);
    UnlinkMeta(image, MetaType::FMask);
    UnlinkMeta(image, MetaType::HTile);
    {
        std::unique_lock lk{download_images_mutex};
        download_images.erase(image_id);
    }
    parked_aliases.push_back({image_id, gc_tick});
    if (parked_aliases.size() > MaxParkedAliases) {
        DeleteImage(parked_aliases.front().image_id);
        parked_aliases.erase(parked_aliases.begin());
    }
}

void TextureCache::ExpireParkedAliases(u64 max_idle_ticks) {
    std::erase_if(parked_aliases, [&](const ParkedAlias& parked) {
        if (gc_tick - parked.tick < max_idle_ticks) {
            return false;
        }
        DeleteImage(parked.image_id);
        return true;
    });
}

std::tuple<ImageId, int, int> TextureCache::ResolveOverlap(const ImageInfo& image_info,
                                                           BindingType binding,
                                                           ImageId cache_image_id,
                                                           ImageId merged_image_id) {
    VideoCore::Perf::tc_overlap.fetch_add(1, std::memory_order_relaxed);
    VideoCore::Perf::current_request = &image_info;
    VideoCore::Perf::current_binding = static_cast<u32>(binding);
    overlap_pure = false; // nhlport (TR P1-A): set only by info-only results below

    auto& cache_image = slot_images[cache_image_id];
    const bool safe_to_delete =
        scheduler.CurrentTick() - cache_image.tick_accessed_last > NUM_FRAMES_BEFORE_REMOVAL;

    // Equal address
    if (image_info.guest_address == cache_image.info.guest_address) {
        const u32 lhs_block_size = image_info.num_bits * image_info.num_samples;
        const u32 rhs_block_size = cache_image.info.num_bits * cache_image.info.num_samples;
        if (image_info.BlockDim() != cache_image.info.BlockDim() ||
            lhs_block_size != rhs_block_size) {
            // Very likely this kind of overlap is caused by allocation from a pool.
            if (safe_to_delete) {
                VideoCore::Perf::NoteFree(VideoCore::Perf::FreePoolAlias);
                FreeImage(cache_image_id);
            } else {
                NoteStaleAlias(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        if (const auto depth_image_id = ResolveDepthOverlap(image_info, binding, cache_image_id)) {
            overlap_pure = depth_image_id == cache_image_id; // nhlport (TR P1-A): no recreate
            return {depth_image_id, -1, -1};
        }

        const auto& cached_info = cache_image.info;
        if (binding == BindingType::RenderTarget && image_info.size != cached_info.size &&
            image_info.type == AmdGpu::ImageType::Color2D && image_info.type == cached_info.type &&
            image_info.pixel_format == cached_info.pixel_format &&
            image_info.num_samples == cached_info.num_samples &&
            image_info.tile_mode == cached_info.tile_mode && image_info.alt_tile == cached_info.alt_tile &&
            image_info.resources.levels == 1 && cached_info.resources.levels == 1 &&
            image_info.resources.layers == 1 && cached_info.resources.layers == 1 &&
            !image_info.props.is_block && !cached_info.props.is_block &&
            !image_info.props.is_depth && !cached_info.props.is_depth) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        // Compressed view of uncompressed image with same block size.
        if (image_info.props.is_block && !cache_image.info.props.is_block) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        if (image_info.guest_size == cache_image.info.guest_size &&
            (image_info.type == AmdGpu::ImageType::Color3D ||
             cache_image.info.type == AmdGpu::ImageType::Color3D)) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        const bool pow2_padding_only =
            image_info.props.is_pow2 != cache_image.info.props.is_pow2 &&
            image_info.tile_mode == cache_image.info.tile_mode &&
            image_info.alt_tile == cache_image.info.alt_tile &&
            image_info.size == cache_image.info.size &&
            image_info.pitch == cache_image.info.pitch && image_info.resources.levels == 1 &&
            cache_image.info.resources.levels == 1 && image_info.resources.layers == 1 &&
            cache_image.info.resources.layers == 1;

        // Size and resources are less than or equal, use image view.
        if (image_info.pixel_format != cache_image.info.pixel_format ||
            image_info.guest_size <= cache_image.info.guest_size || pow2_padding_only) {
            auto result_id = merged_image_id ? merged_image_id : cache_image_id;
            const auto& result_image = slot_images[result_id];
            const bool is_compatible =
                IsVulkanFormatCompatible(result_image.info.pixel_format, image_info.pixel_format);
            if (!is_compatible) {
                static std::atomic<u64> n{0};
                const u64 k = n.fetch_add(1, std::memory_order_relaxed);
                if (k < 60 || k % 2000 == 0) {
                    LOG_INFO(Render, "incompatible view #{}: binding {} wants {}x{} {} but cache has {}x{} {} mips {} depth {} @ {:#x}",
                             k, static_cast<u32>(binding), image_info.size.width, image_info.size.height,
                             vk::to_string(image_info.pixel_format), result_image.info.size.width,
                             result_image.info.size.height, vk::to_string(result_image.info.pixel_format),
                             result_image.info.resources.levels, u32(result_image.info.props.is_depth),
                             image_info.guest_address);
                }
                VideoCore::Perf::tc_incompatible.fetch_add(1, std::memory_order_relaxed);
                NoteStaleAlias(cache_image_id);
            }
            overlap_pure = is_compatible; // nhlport (TR P1-A)
            return {is_compatible ? result_id : ImageId{}, -1, -1};
        }

        // Size and resources are greater, expand the image.
        if (image_info.type == cache_image.info.type &&
            !cache_image.info.resources.Contains(image_info.resources)) {
            return {ExpandImage(image_info, cache_image_id), -1, -1};
        }

        // Size is greater but resources are not, because the tiling mode is different.
        // Likely the address is reused for a image with a different tiling mode.
        if (image_info.tile_mode != cache_image.info.tile_mode ||
            image_info.alt_tile != cache_image.info.alt_tile) {
            if (safe_to_delete) {
                VideoCore::Perf::NoteFree(VideoCore::Perf::FreeTileMode);
                FreeImage(cache_image_id);
            } else {
                NoteStaleAlias(cache_image_id);
            }
            return {merged_image_id, -1, -1};
        }

        // Same format and tiling, larger guest size but fewer resources: the address was reused
        // for a different image. Log the first few and recover instead of aborting.
        static std::atomic<u64> unresolved_overlaps{0};
        if (unresolved_overlaps.fetch_add(1, std::memory_order_relaxed) < 3) {
            // Enhanced debug logging for unreachable case
            // Calculate expected size based on format and dimensions
            u64 expected_size =
                (static_cast<u64>(image_info.size.width) * static_cast<u64>(image_info.size.height) *
                 static_cast<u64>(image_info.size.depth) * static_cast<u64>(image_info.num_bits) / 8);
            LOG_ERROR(Render_Vulkan,
                      "Unresolvable image overlap with equal memory address:\n"
                      "=== OLD IMAGE (cached) ===\n"
                      "  Address:        {:#x}\n"
                      "  Size:           {:#x} bytes\n"
                      "  Format:         {}\n"
                      "  Type:           {}\n"
                      "  Width:          {}\n"
                      "  Height:         {}\n"
                      "  Depth:          {}\n"
                      "  Pitch:          {}\n"
                      "  Mip levels:     {}\n"
                      "  Array layers:   {}\n"
                      "  Samples:        {}\n"
                      "  Tile mode:      {:#x}\n"
                      "  Block size:     {} bits\n"
                      "  Is block-comp:  {}\n"
                      "  Guest size:     {:#x}\n"
                      "  Last accessed:  tick {}\n"
                      "  Safe to delete: {}\n"
                      "  isPow2:         {}\n"
                      "  Alt tile:       {}\n"
                      "\n"
                      "=== NEW IMAGE (requested) ===\n"
                      "  Address:        {:#x}\n"
                      "  Size:           {:#x} bytes\n"
                      "  Format:         {}\n"
                      "  Type:           {}\n"
                      "  Width:          {}\n"
                      "  Height:         {}\n"
                      "  Depth:          {}\n"
                      "  Pitch:          {}\n"
                      "  Mip levels:     {}\n"
                      "  Array layers:   {}\n"
                      "  Samples:        {}\n"
                      "  Tile mode:      {:#x}\n"
                      "  Block size:     {} bits\n"
                      "  Is block-comp:  {}\n"
                      "  Guest size:     {:#x}\n"
                      "  isPow2:         {}\n"
                      "  Alt tile:       {}\n"
                      "\n"
                      "=== COMPARISON ===\n"
                      "  Same format:           {}\n"
                      "  Same type:             {}\n"
                      "  Same tile mode:        {}\n"
                      "  Same block size:       {}\n"
                      "  Same BlockDim:         {}\n"
                      "  Same pitch:            {}\n"
                      "  Same pow2:             {}\n"
                      "  Same alt tile:         {}\n"
                      "  Old resources <= new:  {} (old: {}, new: {})\n"
                      "  Old size <= new size:  {}\n"
                      "  Expected size (calc):  {} bytes\n"
                      "  Size ratio (new/expected): {:.2f}x\n"
                      "  Size ratio (new/old):  {:.2f}x\n"
                      "  Old vs expected diff:  {} bytes ({:+.2f}%)\n"
                      "  New vs expected diff:  {} bytes ({:+.2f}%)\n"
                      "  Merged image ID:       {}\n"
                      "  Binding type:          {}\n"
                      "  Current tick:          {}\n"
                      "  Age (ticks since last access): {}",

                      // Old image details
                      cache_image.info.guest_address, cache_image.info.guest_size,
                      vk::to_string(cache_image.info.pixel_format),
                      static_cast<int>(cache_image.info.type), cache_image.info.size.width,
                      cache_image.info.size.height, cache_image.info.size.depth, cache_image.info.pitch,
                      cache_image.info.resources.levels, cache_image.info.resources.layers,
                      cache_image.info.num_samples, static_cast<u32>(cache_image.info.tile_mode),
                      cache_image.info.num_bits, +cache_image.info.props.is_block,
                      cache_image.info.guest_size, cache_image.tick_accessed_last, safe_to_delete,
                      bool(cache_image.info.props.is_pow2), cache_image.info.alt_tile,

                      // New image details
                      image_info.guest_address, image_info.guest_size,
                      vk::to_string(image_info.pixel_format), static_cast<int>(image_info.type),
                      image_info.size.width, image_info.size.height, image_info.size.depth,
                      image_info.pitch, image_info.resources.levels, image_info.resources.layers,
                      image_info.num_samples, static_cast<u32>(image_info.tile_mode),
                      image_info.num_bits, image_info.props.is_block, image_info.guest_size,
                      bool(image_info.props.is_pow2), image_info.alt_tile,

                      // Comparison
                      (image_info.pixel_format == cache_image.info.pixel_format),
                      (image_info.type == cache_image.info.type),
                      (image_info.tile_mode == cache_image.info.tile_mode),
                      (image_info.num_bits == cache_image.info.num_bits),
                      (image_info.BlockDim() == cache_image.info.BlockDim()),
                      (image_info.pitch == cache_image.info.pitch),
                      (image_info.props.is_pow2 == cache_image.info.props.is_pow2),
                      (image_info.alt_tile == cache_image.info.alt_tile),
                      image_info.resources.Contains(cache_image.info.resources),
                      cache_image.info.resources.levels, image_info.resources.levels,
                      (cache_image.info.guest_size <= image_info.guest_size), expected_size,

                      // Size ratios
                      static_cast<double>(image_info.guest_size) / expected_size,
                      static_cast<double>(image_info.guest_size) / cache_image.info.guest_size,

                      // Difference between actual and expected sizes with percentages
                      static_cast<s64>(cache_image.info.guest_size) - static_cast<s64>(expected_size),
                      (static_cast<double>(cache_image.info.guest_size) / expected_size - 1.0) * 100.0,

                      static_cast<s64>(image_info.guest_size) - static_cast<s64>(expected_size),
                      (static_cast<double>(image_info.guest_size) / expected_size - 1.0) * 100.0,

                      merged_image_id.index, static_cast<int>(binding), scheduler.CurrentTick(),
                      scheduler.CurrentTick() - cache_image.tick_accessed_last);
        }

        if (safe_to_delete) {
            VideoCore::Perf::NoteFree(VideoCore::Perf::FreePoolAlias);
            FreeImage(cache_image_id);
        } else {
            NoteStaleAlias(cache_image_id);
        }
        return {merged_image_id, -1, -1};
    }

    // Right overlap, the image requested is a possible subresource of the image from cache.
    if (image_info.guest_address > cache_image.info.guest_address) {
        if (auto mip = image_info.MipOf(cache_image.info); mip >= 0) {
            if (auto slice = image_info.SliceOf(cache_image.info, mip); slice >= 0) {
                {
                    static std::atomic<u64> n{0};
                    const u64 k = n.fetch_add(1, std::memory_order_relaxed);
                    if (k < 60 || k % 5000 == 0) {
                        LOG_INFO(Render, "right-overlap view #{}: binding {} {}x{} {} @ {:#x} = mip {} slice {} of {}x{} {} mips {} layers {} @ {:#x} (idle {} ticks)",
                                 k, static_cast<u32>(binding), image_info.size.width, image_info.size.height,
                                 vk::to_string(image_info.pixel_format), image_info.guest_address, mip, slice,
                                 cache_image.info.size.width, cache_image.info.size.height,
                                 vk::to_string(cache_image.info.pixel_format), cache_image.info.resources.levels,
                                 cache_image.info.resources.layers, cache_image.info.guest_address,
                                 scheduler.CurrentTick() - cache_image.tick_accessed_last);
                    }
                }
                VideoCore::Perf::tc_right_view.fetch_add(1, std::memory_order_relaxed);
                overlap_pure = true; // nhlport (TR P1-A)
                return {cache_image_id, mip, slice};
            }
        }

        // Image isn't a subresource but a chance overlap.
        if (safe_to_delete) {
            VideoCore::Perf::NoteFree(VideoCore::Perf::FreeRightChance);
            FreeImage(cache_image_id);
        }

        return {{}, -1, -1};
    } else {
        // Left overlap, the image from cache is a possible subresource of the image requested
        if (auto mip = cache_image.info.MipOf(image_info); mip >= 0) {
            if (auto slice = cache_image.info.SliceOf(image_info, mip); slice >= 0) {
                const bool is_target = cache_image.binding.is_target;
                const bool copy_gpu_data = cache_image.SafeToDownload();
                if (is_target) {
                    cache_image.binding.needs_rebind = 1u;
                }

                if (!merged_image_id && copy_gpu_data) {
                    merged_image_id = CreateImage(image_info);
                    RefreshImage(slot_images[merged_image_id]);
                    TrackImage(merged_image_id);
                }

                if (merged_image_id) {
                    auto& merged_image = slot_images[merged_image_id];
                    if (is_target) {
                        merged_image.binding.is_target = 1u;
                    }
                    if (copy_gpu_data) {
                        static std::atomic<u64> n{0};
                        const u64 k = n.fetch_add(1, std::memory_order_relaxed);
                        if (k < 60 || k % 2000 == 0) {
                            LOG_INFO(Render, "left-overlap copy #{}: binding {} {}x{} {} @ {:#x} (idle {} ticks) -> mip {} slice {} of {}x{} {} @ {:#x}",
                                     k, static_cast<u32>(binding), cache_image.info.size.width,
                                     cache_image.info.size.height, vk::to_string(cache_image.info.pixel_format),
                                     cache_image.info.guest_address,
                                     scheduler.CurrentTick() - cache_image.tick_accessed_last, mip, slice,
                                     merged_image.info.size.width, merged_image.info.size.height,
                                     vk::to_string(merged_image.info.pixel_format), merged_image.info.guest_address);
                        }
                        auto& copy_count = is_target ? VideoCore::Perf::tc_target_copy
                                                     : VideoCore::Perf::tc_left_copy;
                        copy_count.fetch_add(1, std::memory_order_relaxed);
                        runtime.CopyMip(&cache_image, &merged_image, mip, slice);
                        merged_image.flags |= ImageFlagBits::GpuModified;
                    }
                }
                if (merged_image_id || is_target) {
                    VideoCore::Perf::NoteFree(is_target ? VideoCore::Perf::FreeLeftTarget
                                                       : VideoCore::Perf::FreeLeftCopy);
                    FreeImage(cache_image_id);
                }
                return {merged_image_id, -1, -1};
            }
        }
    }

    return {merged_image_id, -1, -1};
}

static bool MipMemoEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("NHLPORT_MIP_MEMO");
        return !(env && env[0] == '0');
    }();
    return enabled;
}

void TextureCache::RememberMips(const ImageInfo& info) {
    if (!MipMemoEnabled() || info.resources.levels <= 1 || info.resources.layers != 1 ||
        info.type != AmdGpu::ImageType::Color2D) {
        return;
    }
    auto& levels = mip_memo[MipMemoKey{info.guest_address, info.size.width, info.size.height,
                                       info.pixel_format}];
    levels = std::max(levels, static_cast<u32>(info.resources.levels));
}

void TextureCache::ApplyRememberedMips(ImageInfo& info) const {
    if (!MipMemoEnabled() || info.resources.layers != 1 || info.type != AmdGpu::ImageType::Color2D) {
        return;
    }
    const auto it = mip_memo.find(
        MipMemoKey{info.guest_address, info.size.width, info.size.height, info.pixel_format});
    if (it == mip_memo.end() || it->second <= info.resources.levels) {
        return;
    }
    info.resources.levels = it->second;
    info.UpdateSize();
}

static u64 ElapsedNanoseconds(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now() - start)
        .count();
}

// nhlport (TR P2-D): NHLPORT_OPT_REFRESH_STATS=1 logs refresh count, bytes and command-thread time
// by size class, per heavy frame and every 600 frames.
static bool RefreshStatsEnabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("NHLPORT_OPT_REFRESH_STATS");
        return v && v[0] == '1';
    }();
    return enabled;
}

// nhlport (TR P2-D): NHLPORT_OPT_REFRESH_SKIP=1 skips the refresh of an expanded image when the
// image copy that follows overwrites all of it.
static bool RefreshSkipEnabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("NHLPORT_OPT_REFRESH_SKIP");
        const bool on = v && v[0] == '1';
        if (on) {
            LOG_INFO(Render, "TR refresh skip enabled (expand refresh fully covered by the copy)");
        }
        return on;
    }();
    return enabled;
}

// nhlport (TR P2-D): true when Runtime::CopyImage(src, dst) writes every texel of every
// subresource of dst: same format and type, no 3D/depth/block special cases, and src at least as
// large as dst in size, mips and layers.
static bool ImageCopyCoversImage(const ImageInfo& src, const ImageInfo& dst) {
    return src.pixel_format == dst.pixel_format && src.type == dst.type &&
           dst.type != AmdGpu::ImageType::Color3D && !dst.props.is_block && !dst.props.is_depth &&
           !src.props.is_depth && src.num_samples == dst.num_samples &&
           src.resources.levels >= dst.resources.levels &&
           src.resources.layers >= dst.resources.layers && src.size.width >= dst.size.width &&
           src.size.height >= dst.size.height;
}

// Leading levels of a single-layer dst that Runtime::CopyImage(src, dst) overwrites in full.
static u32 ImageCopyCoveredLevels(const ImageInfo& src, const ImageInfo& dst) {
    if (src.pixel_format != dst.pixel_format || src.type != AmdGpu::ImageType::Color2D ||
        dst.type != AmdGpu::ImageType::Color2D || dst.props.is_block || src.props.is_block ||
        dst.props.is_depth || src.props.is_depth || src.num_samples != 1 ||
        dst.num_samples != 1 || src.resources.layers != 1 || dst.resources.layers != 1 ||
        src.size != dst.size || src.resources.levels >= dst.resources.levels) {
        return 0;
    }
    return src.resources.levels;
}

namespace {

struct RefreshClassCounters {
    std::atomic<u64> count{};
    std::atomic<u64> bytes{};
    std::atomic<u64> ns{};
};

struct RefreshStats {
    static constexpr u64 SUMMARY_INTERVAL_FRAMES = 600;
    static constexpr u64 HEAVY_FRAME_NS = 1'000'000;
    std::array<RefreshClassCounters, 3> total;
    std::array<RefreshClassCounters, 3> frame;
    std::atomic<u64> expand_count{};
    std::atomic<u64> expand_ns{};
    std::atomic<u64> streamed_count{};
    std::atomic<u64> streamed_bytes{};
    std::atomic<u64> buffer_source_count{};
    std::atomic<u64> buffer_source_bytes{};
    std::atomic<u64> skipped_count{};
    std::atomic<u64> skipped_bytes{};
    std::atomic<u64> current_frame{};
    std::atomic<u64> last_summary_frame{};
    std::atomic<u64> heavy_frames{};
};

RefreshStats refresh_stats;

u32 RefreshSizeClass(u64 bytes) {
    return bytes < 64_KB ? 0 : bytes < 1_MB ? 1 : 2;
}

double NsToMs(u64 ns) {
    return static_cast<double>(ns) / 1e6;
}

void RefreshStatsSummary() {
    auto& s = refresh_stats;
    constexpr auto r = std::memory_order_relaxed;
    LOG_INFO(Render,
             "TR refresh stats: <64K {} / {} KiB / {:.1f} ms, <1M {} / {} KiB / {:.1f} ms, >=1M {} / "
             "{} KiB / {:.1f} ms; expand {} / {:.1f} ms; streamed {} / {} KiB; from GPU buffer {} / "
             "{} KiB; skipped {} / {} KiB",
             s.total[0].count.load(r), s.total[0].bytes.load(r) >> 10, NsToMs(s.total[0].ns.load(r)),
             s.total[1].count.load(r), s.total[1].bytes.load(r) >> 10, NsToMs(s.total[1].ns.load(r)),
             s.total[2].count.load(r), s.total[2].bytes.load(r) >> 10, NsToMs(s.total[2].ns.load(r)),
             s.expand_count.load(r), NsToMs(s.expand_ns.load(r)), s.streamed_count.load(r),
             s.streamed_bytes.load(r) >> 10, s.buffer_source_count.load(r),
             s.buffer_source_bytes.load(r) >> 10, s.skipped_count.load(r),
             s.skipped_bytes.load(r) >> 10);
}

void RefreshStatsAdvanceFrame(u64 frame) {
    auto& s = refresh_stats;
    constexpr auto r = std::memory_order_relaxed;
    u64 prev = s.current_frame.load(r);
    if (prev == frame || !s.current_frame.compare_exchange_strong(prev, frame, r)) {
        return;
    }
    std::array<u64, 3> count{};
    std::array<u64, 3> bytes{};
    std::array<u64, 3> ns{};
    u64 frame_ns = 0;
    for (size_t i = 0; i < 3; ++i) {
        count[i] = s.frame[i].count.exchange(0, r);
        bytes[i] = s.frame[i].bytes.exchange(0, r);
        ns[i] = s.frame[i].ns.exchange(0, r);
        frame_ns += ns[i];
    }
    if (frame_ns >= RefreshStats::HEAVY_FRAME_NS) {
        const u64 k = s.heavy_frames.fetch_add(1, r);
        if (k < 300 || k % 50 == 0) {
            LOG_INFO(Render,
                     "TR refresh frame f{}: {:.2f} ms; <64K {} / {} KiB / {:.2f} ms, <1M {} / {} KiB "
                     "/ {:.2f} ms, >=1M {} / {} KiB / {:.2f} ms (heavy #{})",
                     prev, NsToMs(frame_ns), count[0], bytes[0] >> 10, NsToMs(ns[0]), count[1],
                     bytes[1] >> 10, NsToMs(ns[1]), count[2], bytes[2] >> 10, NsToMs(ns[2]), k);
        }
    }
    if (frame - s.last_summary_frame.load(r) >= RefreshStats::SUMMARY_INTERVAL_FRAMES) {
        s.last_summary_frame.store(frame, r);
        RefreshStatsSummary();
    }
}

void NoteRefreshStats(u64 bytes, u64 ns, bool expanding, bool streamed, bool from_buffer) {
    auto& s = refresh_stats;
    constexpr auto r = std::memory_order_relaxed;
    RefreshStatsAdvanceFrame(VideoCore::Perf::gpu_frame.load(r));
    const u32 size_class = RefreshSizeClass(bytes);
    for (auto* counters : {&s.total[size_class], &s.frame[size_class]}) {
        counters->count.fetch_add(1, r);
        counters->bytes.fetch_add(bytes, r);
        counters->ns.fetch_add(ns, r);
    }
    if (expanding) {
        s.expand_count.fetch_add(1, r);
        s.expand_ns.fetch_add(ns, r);
    }
    if (streamed) {
        s.streamed_count.fetch_add(1, r);
        s.streamed_bytes.fetch_add(bytes, r);
    }
    if (from_buffer) {
        s.buffer_source_count.fetch_add(1, r);
        s.buffer_source_bytes.fetch_add(bytes, r);
    }
}

void NoteRefreshSkip(const ImageInfo& src, const ImageInfo& dst) {
    auto& s = refresh_stats;
    constexpr auto r = std::memory_order_relaxed;
    const u64 k = s.skipped_count.fetch_add(1, r);
    const u64 total = s.skipped_bytes.fetch_add(dst.guest_size, r) + dst.guest_size;
    if (k < 20 || k % 1000 == 0) {
        LOG_INFO(Render,
                 "TR refresh skip #{}: expand {}x{} -> {}x{} {} @ {:#x}, {} KiB skipped ({} MiB total)",
                 k, src.size.width, src.size.height, dst.size.width, dst.size.height,
                 vk::to_string(dst.pixel_format), dst.guest_address, dst.guest_size >> 10,
                 total >> 20);
    }
}

} // Anonymous namespace

ImageId TextureCache::CreateImage(const ImageInfo& info) {
    using Clock = std::chrono::steady_clock;
    const bool measure = Diag::Enabled();
    const auto start = measure ? Clock::now() : Clock::time_point{};
    const auto image_id = slot_images.Insert(instance, runtime, slot_image_views, info);
    const u64 construct_ns = measure ? ElapsedNanoseconds(start) : 0;
    RegisterImage(image_id);
    if (measure) {
        Diag::C::tc_image_alloc_ns.fetch_add(ElapsedNanoseconds(start), std::memory_order_relaxed);
        Diag::C::tc_image_construct_ns.fetch_add(construct_ns, std::memory_order_relaxed);
    }
    return image_id;
}

ImageId TextureCache::ExpandImage(const ImageInfo& info, ImageId image_id) {
    VideoCore::Perf::tc_expand.fetch_add(1, std::memory_order_relaxed);
    {
        static std::atomic<u64> n{0};
        const u64 k = n.fetch_add(1, std::memory_order_relaxed);
        const auto& old = slot_images[image_id].info;
        if (k < 60 || k % 5000 == 0) {
            LOG_INFO(Render, "expand #{}: {}x{} {} mips {} layers {} -> {}x{} {} mips {} layers {} @ {:#x}", k,
                     old.size.width, old.size.height, vk::to_string(old.pixel_format), old.resources.levels,
                     old.resources.layers, info.size.width, info.size.height, vk::to_string(info.pixel_format),
                     info.resources.levels, info.resources.layers, info.guest_address);
        }
    }
    RememberMips(info);
    ImageInfo expanded_info = info;
    if (slot_images[image_id].info.resources.levels < info.resources.levels &&
        slot_images[image_id].info.resources.layers == info.resources.layers) {
        ApplyRememberedMips(expanded_info);
    }
    using Clock = std::chrono::steady_clock;
    const bool measure = Diag::Enabled();
    const auto allocation_start = measure ? Clock::now() : Clock::time_point{};
    const auto new_image_id = slot_images.Insert(instance, runtime, slot_image_views, expanded_info);
    const u64 construct_ns = measure ? ElapsedNanoseconds(allocation_start) : 0;
    RegisterImage(new_image_id);
    const u64 allocation_ns = measure ? ElapsedNanoseconds(allocation_start) : 0;

    auto& src_image = slot_images[image_id];
    auto& new_image = slot_images[new_image_id];
    const bool copy_gpu_data = src_image.SafeToDownload();
    // nhlport (TR P2-D): with copy_gpu_data the copy below overwrites every texel the refresh would
    // upload, so the guest read, detile and upload are dead work.
    if (copy_gpu_data && new_image.info.num_samples == 1 && RefreshSkipEnabled() &&
        ImageCopyCoversImage(src_image.info, new_image.info)) {
        NoteRefreshSkip(src_image.info, new_image.info);
    } else {
        RefreshImage(new_image, true,
                     copy_gpu_data ? ImageCopyCoveredLevels(src_image.info, new_image.info) : 0);
    }
    u64 copy_ns = 0;
    if (copy_gpu_data) {
        const auto copy_start = measure ? Clock::now() : Clock::time_point{};
        runtime.CopyImage(&src_image, &new_image);
        if (measure) {
            copy_ns = ElapsedNanoseconds(copy_start);
        }
        new_image.flags &= ~ImageFlagBits::Dirty;
        new_image.flags |= ImageFlagBits::GpuModified;
    }

    if (src_image.binding.is_bound || src_image.binding.is_target) {
        src_image.binding.needs_rebind = 1u;
    }

    VideoCore::Perf::NoteFree(VideoCore::Perf::FreeExpand);
    FreeImage(image_id);
    TrackImage(new_image_id);
    if (measure) {
        Diag::C::tc_expand_alloc_ns.fetch_add(allocation_ns, std::memory_order_relaxed);
        Diag::C::tc_expand_construct_ns.fetch_add(construct_ns, std::memory_order_relaxed);
        Diag::C::tc_expand_copy_ns.fetch_add(copy_ns, std::memory_order_relaxed);
    }
    return new_image_id;
}

static bool HasSameColorBaseMipLayout(const ImageInfo& requested, const ImageInfo& cached) {
    using AmdGpu::ArrayMode;
    using AmdGpu::ImageType;
    using AmdGpu::TileMode;

    if (requested.type != ImageType::Color2D || cached.type != requested.type ||
        requested.pixel_format != cached.pixel_format || requested.size != cached.size ||
        requested.size.depth != 1 || requested.resources.levels != 1 ||
        requested.resources.layers != 1 || cached.resources.levels == 0 ||
        cached.resources.layers != 1 || requested.num_samples != 1 || cached.num_samples != 1 ||
        requested.props.is_depth || cached.props.is_depth || requested.props.is_block ||
        cached.props.is_block || requested.num_bits != cached.num_bits ||
        requested.pitch != cached.pitch || requested.tile_mode != cached.tile_mode ||
        requested.alt_tile != cached.alt_tile || requested.bank_swizzle != cached.bank_swizzle ||
        requested.array_mode != ArrayMode::Array2DTiledThin1 ||
        cached.array_mode != requested.array_mode || requested.micro_tiled_mips != 0 ||
        (cached.micro_tiled_mips & 1) != 0) {
        return false;
    }
    if ((requested.tile_mode != TileMode::Thin2DThin &&
         requested.tile_mode != TileMode::Display2DThin) ||
        requested.num_bits < 8 || requested.num_bits > 128 ||
        !std::has_single_bit(requested.num_bits)) {
        return false;
    }

    const auto valid_mip = [](const ImageInfo& info) {
        const auto& mip = info.mips_layout[0];
        const auto [tile_width, tile_height] =
            GetMacroTileExtents(info.tile_mode, info.num_bits, 1, info.alt_tile);
        const auto [base_tile_width, base_tile_height] =
            GetMacroTileExtents(info.tile_mode, info.num_bits, 1, false);
        return mip.offset == 0 && mip.pitch == info.pitch && mip.pitch >= info.size.width &&
               mip.height >= info.size.height &&
               mip.pitch % std::max(tile_width, base_tile_width) == 0 &&
               mip.height % std::max(tile_height, base_tile_height) == 0 &&
               mip.size <= info.guest_size &&
               mip.size == u64{mip.pitch} * mip.height * info.num_bits / 8;
    };
    // These color modes fit one sample's microtile in a single split. At slice zero,
    // the padded height changes the footprint but not the addresses of visible texels.
    return requested.mips_layout[0].size == requested.guest_size && valid_mip(requested) &&
           valid_mip(cached);
}

// nhlport (TR P1-A): every request field that FindImage, ResolveOverlap and
// HasSameColorBaseMipLayout can read; mips past the requested level count are never read.
static bool SameImageRequest(const ImageInfo& a, const ImageInfo& b) {
    if (a.guest_address != b.guest_address || a.guest_size != b.guest_size ||
        a.pixel_format != b.pixel_format || a.type != b.type || a.resources != b.resources ||
        a.size != b.size || a.num_bits != b.num_bits || a.num_samples != b.num_samples ||
        a.pitch != b.pitch || a.tile_mode != b.tile_mode || a.array_mode != b.array_mode ||
        a.micro_tiled_mips != b.micro_tiled_mips || a.bank_swizzle != b.bank_swizzle ||
        a.alt_tile != b.alt_tile || a.stencil_addr != b.stencil_addr ||
        a.stencil_size != b.stencil_size || a.meta_info.cmask_addr != b.meta_info.cmask_addr ||
        a.meta_info.fmask_addr != b.meta_info.fmask_addr ||
        a.meta_info.htile_addr != b.meta_info.htile_addr ||
        a.meta_info.htile_clear_mask != b.meta_info.htile_clear_mask) {
        return false;
    }
    if (a.props.is_volume != b.props.is_volume || a.props.is_tiled != b.props.is_tiled ||
        a.props.is_pow2 != b.props.is_pow2 || a.props.is_block != b.props.is_block ||
        a.props.is_depth != b.props.is_depth || a.props.has_stencil != b.props.has_stencil) {
        return false;
    }
    const u32 levels =
        std::clamp<u32>(a.resources.levels, 1u, static_cast<u32>(MAX_MIPS));
    for (u32 m = 0; m < levels; ++m) {
        const auto& lhs = a.mips_layout[m];
        const auto& rhs = b.mips_layout[m];
        if (lhs.size != rhs.size || lhs.pitch != rhs.pitch || lhs.height != rhs.height ||
            lhs.offset != rhs.offset) {
            return false;
        }
    }
    return true;
}

size_t TextureCache::TexMemoSlot(const ImageDesc& desc, bool exact_fmt) const {
    const auto& info = desc.info;
    const auto& range = desc.view_info.range;
    u64 h = info.guest_address ^ (u64{info.guest_size} << 40);
    h ^= (u64{static_cast<u32>(info.pixel_format)} << 32 | u64{info.size.width} << 16 |
          u64{info.size.height}) *
         0x9E3779B97F4A7C15ULL;
    h ^= (u64{info.resources.levels} | u64{info.resources.layers} << 16 |
          u64{range.base.level} << 32 | u64{range.base.layer} << 48) *
         0xC2B2AE3D27D4EB4FULL;
    h ^= u64{range.extent.levels} << 3 ^ u64{range.extent.layers} << 19 ^
         u64{static_cast<u32>(desc.type)} << 35 ^ u64{exact_fmt} << 38;
    h ^= h >> 31;
    h *= 0x165667B19E3779F9ULL;
    h ^= h >> 29;
    return static_cast<size_t>(h & (TEX_MEMO_ENTRIES - 1));
}

bool TextureCache::TexMemoMatches(const TexMemoEntry& entry, const ImageDesc& desc,
                                  bool exact_fmt) const {
    return entry.valid &&
           ImageSetUntouched(entry.generation, entry.info.guest_address,
                             entry.info.guest_address + entry.info.guest_size) &&
           entry.type == desc.type && entry.exact_fmt == exact_fmt &&
           entry.view_range == desc.view_info.range &&
           ((desc.info_serial != 0 && entry.info_serial == desc.info_serial) ||
            SameImageRequest(entry.info, desc.info));
}

ImageId TextureCache::TexMemoReplay(const TexMemoEntry& entry, ImageDesc& desc) {
    VideoCore::Perf::current_request = nullptr;
    Image& image = slot_images[entry.image_id];
    image.tick_accessed_last = scheduler.CurrentTick();
    TouchImage(image);
    if (entry.view_mip > 0) {
        desc.view_info.range.base.level = entry.view_mip;
    }
    if (entry.view_slice > 0) {
        desc.view_info.range.base.layer = entry.view_slice;
    }
    return entry.image_id;
}

void TextureCache::TexMemoReport() {
    const u64 lookups = tex_memo_lookups.load(std::memory_order_relaxed);
    const u64 hits = tex_memo_hits.load(std::memory_order_relaxed);
    const u64 interval_lookups = lookups - tex_memo_reported_lookups;
    const u64 interval_hits = hits - tex_memo_reported_hits;
    LOG_INFO(Render,
             "TR tex memo: {} lookups, {} hits ({:.1f}% this interval), {} stored, {} "
             "uncacheable, {} image-set changes this interval, {} verify mismatches, {} "
             "verify impure, {} stale",
             lookups, hits,
             interval_lookups ? 100.0 * static_cast<double>(interval_hits) /
                                    static_cast<double>(interval_lookups)
                              : 0.0,
             tex_memo_stores.load(std::memory_order_relaxed),
             tex_memo_uncacheable.load(std::memory_order_relaxed),
             image_set_generation - tex_memo_reported_generation,
             tex_memo_mismatches.load(std::memory_order_relaxed),
             tex_memo_impure.load(std::memory_order_relaxed),
             tex_memo_stale.load(std::memory_order_relaxed));
    tex_memo_reported_generation = image_set_generation;
    tex_memo_reported_lookups = lookups;
    tex_memo_reported_hits = hits;
}

ImageId TextureCache::FindImage(ImageDesc& desc, bool exact_fmt) {
    Diag::NoteOwnedAccess();
    const auto& info = desc.info;
    ASSERT(info.guest_address != 0);

    ImageId image_id{};

    // nhlport (TR P1-A): results that depend only on the request and the registered image
    // set are memoized until the next RegisterImage / UnregisterImage.
    TexMemoEntry* memo_entry = nullptr;
    ImageId memo_hit_id{};
    s32 memo_hit_mip = -1;
    s32 memo_hit_slice = -1;
    SubresourceBase requested_base{};
    u64 memo_generation = 0;
    bool memo_uncacheable = false;
    if (tex_memo_enabled &&
        (desc.type == BindingType::Texture || desc.type == BindingType::Storage)) {
        memo_entry = &tex_memo[TexMemoSlot(desc, exact_fmt)];
        requested_base = desc.view_info.range.base;
        memo_generation = image_set_generation;
        if (tex_memo_lookups.fetch_add(1, std::memory_order_relaxed) %
                TEX_MEMO_REPORT_INTERVAL ==
            TEX_MEMO_REPORT_INTERVAL - 1) {
            TexMemoReport();
        }
        if (TexMemoMatches(*memo_entry, desc, exact_fmt)) {
            const ImageId cached_id = memo_entry->image_id;
            if (slot_images.IsAllocated(cached_id) &&
                True(slot_images[cached_id].flags & ImageFlagBits::Registered)) {
                tex_memo_hits.fetch_add(1, std::memory_order_relaxed);
                memo_entry->generation = image_set_generation;
                if (!tex_memo_verify) {
                    return TexMemoReplay(*memo_entry, desc);
                }
                memo_hit_id = cached_id;
                memo_hit_mip = memo_entry->view_mip;
                memo_hit_slice = memo_entry->view_slice;
            } else {
                tex_memo_stale.fetch_add(1, std::memory_order_relaxed);
                memo_entry->valid = false;
            }
        }
    }

    // Check for a perfect match first
    ForEachImageWithAddress(info.guest_address, [&](ImageId cache_id, Image& cache_image) {
        if (cache_image.info.guest_address != info.guest_address) {
            return;
        }
        if (cache_image.info.guest_size != info.guest_size) {
            return;
        }
        if (cache_image.info.size != info.size) {
            return;
        }
        if (!IsVulkanFormatCompatible(cache_image.info.pixel_format, info.pixel_format) ||
            (cache_image.info.type != info.type && info.size != Extent3D{1, 1, 1})) {
            return;
        }
        if (exact_fmt && info.pixel_format != cache_image.info.pixel_format) {
            return;
        }
        if (image_id) {
            memo_uncacheable = true; // nhlport (TR P1-A): NoteStaleAlias below
            // nhlport: two cached images match the same address and size (aliases that were
            // never freed); the last one wins. Count and sample these ambiguous picks.
            VideoCore::Perf::tc_alias_pick.fetch_add(1, std::memory_order_relaxed);
            static std::atomic<u64> n{0};
            const u64 k = n.fetch_add(1, std::memory_order_relaxed);
            if (k < 60 || k % 2000 == 0) {
                const auto& a = slot_images[image_id].info;
                LOG_INFO(Render,
                         "alias pick #{}: binding {} {}x{} {} @ {:#x}: candidates {} (mips {} idle {}) and {} "
                         "(mips {} idle {}), using the latter",
                         k, static_cast<u32>(desc.type), info.size.width, info.size.height,
                         vk::to_string(info.pixel_format), info.guest_address,
                         vk::to_string(a.pixel_format), a.resources.levels,
                         scheduler.CurrentTick() - slot_images[image_id].tick_accessed_last,
                         vk::to_string(cache_image.info.pixel_format), cache_image.info.resources.levels,
                         scheduler.CurrentTick() - cache_image.tick_accessed_last);
            }
            NoteStaleAlias(image_id);
        }
        image_id = cache_id;
    });

    // Try to resolve overlaps (if any)
    int view_mip{-1};
    int view_slice{-1};
    if (!image_id) {
        SmallVector<ImageId, 8> image_ids;
        ForEachImageInRegion(info.guest_address, info.guest_size,
                             [&](ImageId id, Image&) { image_ids.push_back(id); });
        const auto& view = desc.view_info.range;
        if (view.base.level == 0 && view.base.layer == 0 && view.extent.levels == 1 &&
            view.extent.layers == 1 && info.resources.levels == 1 && info.resources.layers == 1) {
            ImageId padding_alias_id{};
            ImageId gpu_padding_alias_id{};
            u32 padding_alias_count = 0;
            for (const auto cache_id : image_ids) {
                const auto& cached = slot_images[cache_id];
                if (cached.info.guest_address == info.guest_address &&
                    cached.info.guest_size < info.guest_size &&
                    (cached.info.resources.levels == 1 ||
                     False(cached.flags & ImageFlagBits::Dirty)) &&
                    HasSameColorBaseMipLayout(info, cached.info)) {
                    memo_uncacheable = true; // nhlport (TR P1-A): reads image flags
                    ++padding_alias_count;
                    padding_alias_id = cache_id;
                    if (cached.SafeToDownload()) {
                        gpu_padding_alias_id = cache_id;
                    }
                } else if (memo_entry && cached.info.guest_address == info.guest_address &&
                           cached.info.guest_size < info.guest_size &&
                           HasSameColorBaseMipLayout(info, cached.info)) {
                    // nhlport (TR P1-A): rejected only by the Dirty flag, which is not keyed.
                    memo_uncacheable = true;
                }
            }
            if (gpu_padding_alias_id || padding_alias_count == 1) {
                const auto alias_id =
                    gpu_padding_alias_id ? gpu_padding_alias_id : padding_alias_id;
                const auto base_mip_size = slot_images[alias_id].info.mips_layout[0].size;
                const bool competing_gpu_image = std::ranges::any_of(image_ids, [&](ImageId id) {
                    const auto& image = slot_images[id];
                    return id != alias_id && True(image.flags & ImageFlagBits::GpuModified) &&
                           image.Overlaps(info.guest_address, base_mip_size);
                });
                if (!competing_gpu_image) {
                    image_id = alias_id;
                    if (Diag::Enabled()) {
                        static std::atomic<u32> reports{0};
                        if (reports.load(std::memory_order_relaxed) < 3 &&
                            reports.fetch_add(1, std::memory_order_relaxed) < 3) {
                            const auto& alias = slot_images[alias_id];
                            LOG_INFO(Render_Vulkan,
                                     "Reusing image {} base mip at {:#x}: cached mip size {:#x}, "
                                     "requested size {:#x}, cached levels {}, binding {}, "
                                     "GPU data {}, candidates {}, tick {}",
                                     alias_id.index, info.guest_address, base_mip_size,
                                     info.guest_size, alias.info.resources.levels, u32(desc.type),
                                     alias.SafeToDownload(), image_ids.size(),
                                     scheduler.CurrentTick());
                        }
                    }
                }
            }
        }
        if (!image_id) {
            for (const auto& cache_id : image_ids) {
                view_mip = -1;
                view_slice = -1;

                const auto& merged_info = image_id ? slot_images[image_id].info : info;
                auto [overlap_image_id, overlap_view_mip, overlap_view_slice] =
                    ResolveOverlap(merged_info, desc.type, cache_id, image_id);
                memo_uncacheable |= !overlap_pure; // nhlport (TR P1-A)
                if (overlap_image_id) {
                    image_id = overlap_image_id;
                    view_mip = overlap_view_mip;
                    view_slice = overlap_view_slice;
                }
            }
        }
    }

    if (image_id) {
        Image& image_resolved = slot_images[image_id];
        if (exact_fmt && info.pixel_format != image_resolved.info.pixel_format) {
            // Cannot reuse this image as we need the exact requested format.
            image_id = {};
        } else if (!image_resolved.info.resources.Contains(info.resources)) {
            // The image was clearly picked up wrong.
            VideoCore::Perf::NoteFree(VideoCore::Perf::FreeResolveFailed);
            FreeImage(image_id);
            image_id = {};
            LOG_WARNING(Render_Vulkan, "Image overlap resolve failed");
        }
    }
    // Create and register a new image
    if (!image_id) {
        RememberMips(info);
        ImageInfo new_info = info;
        if (desc.type == BindingType::Texture || desc.type == BindingType::Storage) {
            ApplyRememberedMips(new_info);
        }
        image_id = CreateImage(new_info);
    }

    VideoCore::Perf::current_request = nullptr;
    Image& image = slot_images[image_id];
    image.tick_accessed_last = scheduler.CurrentTick();
    TouchImage(image);

    // If the image requested is a subresource of the image from cache record its location.
    if (view_mip > 0) {
        desc.view_info.range.base.level = view_mip;
    }
    if (view_slice > 0) {
        desc.view_info.range.base.layer = view_slice;
    }

    // nhlport (TR P1-A): a memo store needs an unchanged image set and info-only decisions.
    if (memo_entry) {
        if (memo_hit_id) {
            SubresourceBase memo_base = requested_base;
            if (memo_hit_mip > 0) {
                memo_base.level = memo_hit_mip;
            }
            if (memo_hit_slice > 0) {
                memo_base.layer = memo_hit_slice;
            }
            // A re-run that was not info-only means a dependency the key misses.
            const bool impure =
                memo_uncacheable || image_set_generation != memo_generation;
            if (impure || memo_hit_id != image_id ||
                memo_base != desc.view_info.range.base) {
                auto& counter = impure ? tex_memo_impure : tex_memo_mismatches;
                const u64 k = counter.fetch_add(1, std::memory_order_relaxed);
                if (k < 20 || k % 1000 == 0) {
                    LOG_WARNING(Render_Vulkan,
                                "TR tex memo {} #{}: binding {} {}x{} {} @ {:#x}: memo id {} "
                                "level {} layer {}, lookup id {} level {} layer {}",
                                impure ? "impure" : "mismatch", k,
                                static_cast<u32>(desc.type), info.size.width,
                                info.size.height, vk::to_string(info.pixel_format),
                                info.guest_address, memo_hit_id.index, memo_base.level,
                                memo_base.layer, image_id.index,
                                desc.view_info.range.base.level,
                                desc.view_info.range.base.layer);
                }
                memo_entry->valid = false;
            }
        } else if (!memo_uncacheable && image_set_generation == memo_generation) {
            memo_entry->info = info;
            memo_entry->info_serial = desc.info_serial;
            memo_entry->view_range = desc.view_info.range;
            memo_entry->view_range.base = requested_base;
            memo_entry->generation = memo_generation;
            memo_entry->image_id = image_id;
            memo_entry->view_mip = view_mip;
            memo_entry->view_slice = view_slice;
            memo_entry->type = desc.type;
            memo_entry->exact_fmt = exact_fmt;
            memo_entry->valid = true;
            tex_memo_stores.fetch_add(1, std::memory_order_relaxed);
        } else {
            tex_memo_uncacheable.fetch_add(1, std::memory_order_relaxed);
        }
    }

    return image_id;
}

ImageId TextureCache::FindImageFromRange(VAddr address, size_t size, bool ensure_valid) {
    SmallVector<ImageId, 4> image_ids;
    ForEachImageWithAddress(address, [&](ImageId image_id, Image& image) {
        if (ensure_valid && !image.SafeToDownload()) {
            return;
        }
        image_ids.push_back(image_id);
    });
    if (image_ids.size() == 1) {
        // Sometimes image size might not exactly match with requested buffer size
        // If we only found 1 candidate image use it without too many questions.
        return image_ids.back();
    }
    if (!image_ids.empty()) {
        for (s32 i = 0; i < image_ids.size(); ++i) {
            Image& image = slot_images[image_ids[i]];
            if (image.info.guest_size == size) {
                return image_ids[i];
            }
        }
        LOG_WARNING(Render_Vulkan,
                    "Failed to find exact image match for copy addr={:#x}, size={:#x}", address,
                    size);
    }
    return {};
}

void TextureCache::RebindTexture(ImageId image_id) {
    Image& image = slot_images[image_id];
    image.tick_accessed_last = scheduler.CurrentTick();
    UpdateImage(image_id);
}

ImageView& TextureCache::FindTexture(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    if (desc.type == BindingType::Storage) {
        image.flags |= ImageFlagBits::GpuModified;
        if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8) &&
            image.info.guest_address != 0) {
            std::unique_lock lk{download_images_mutex};
            download_images.emplace(image_id);
        }
    }
    UpdateImage(image_id);
    return image.FindView(desc.view_info);
}

ImageView& TextureCache::FindRenderTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8)) {
        std::unique_lock lk{download_images_mutex};
        download_images.emplace(image_id);
    }
    image.usage.render_target = 1u;
    UpdateImage(image_id);

    // Register meta data for this color buffer
    if (desc.info.meta_info.cmask_addr) {
        LinkMeta(image, MetaType::CMask, desc.info.meta_info.cmask_addr);
    }

    if (desc.info.meta_info.fmask_addr) {
        LinkMeta(image, MetaType::FMask, desc.info.meta_info.fmask_addr);
    }

    return image.FindView(desc.view_info, false);
}

ImageView& TextureCache::FindDepthTarget(ImageId image_id, const ImageDesc& desc) {
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    image.usage.depth_target = 1u;
    UpdateImage(image_id);

    // Register meta data for this depth buffer
    if (desc.info.meta_info.htile_addr) {
        LinkMeta(image, MetaType::HTile, desc.info.meta_info.htile_addr,
                 image.info.meta_info.htile_clear_mask);
    }

    // If there is a stencil attachment, link depth and stencil.
    if (desc.info.stencil_addr != 0) {
        ImageId stencil_id{};
        ForEachImageInRegion(
            desc.info.stencil_addr, desc.info.stencil_size, [&](ImageId image_id, Image& image) {
                if (image.info.guest_address != desc.info.stencil_addr) {
                    return;
                }
                if (image.info.pixel_format == vk::Format::eUndefined ||
                    Vulkan::LiverpoolToVK::IsFormatStencilCompatible(image.info.pixel_format)) {
                    stencil_id = image_id;
                }
            });
        if (!stencil_id) {
            ImageInfo info{};
            info.guest_address = desc.info.stencil_addr;
            info.guest_size = desc.info.stencil_size;
            info.size = desc.info.size;
            stencil_id = CreateImage(info);
        }
        Image& stencil_image = slot_images[stencil_id];
        TouchImage(stencil_image);
        stencil_image.AssociateDepth(image_id, image.image_uid);
    }

    return image.FindView(desc.view_info, false);
}

void TextureCache::ReplayTarget(ImageId image_id, bool depth) {
    Image& image = slot_images[image_id];
    image.flags |= ImageFlagBits::GpuModified;
    if (depth) {
        image.usage.depth_target = 1u;
    } else {
        if (readback_linear_images && (!image.info.props.is_tiled || image.info.size.width <= 8)) {
            std::unique_lock lk{download_images_mutex};
            download_images.emplace(image_id);
        }
        image.usage.render_target = 1u;
    }
    UpdateImage(image_id);
}

void TextureCache::DumpImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto& info = image.info;
    const bool is_depth = !(image.aspect_mask & vk::ImageAspectFlagBits::eColor);
    const u32 width = info.size.width;
    const u32 height = info.size.height;
    const auto block = vk::blockExtent(info.pixel_format);
    const u32 bytes = is_depth ? width * height * 4
                               : (width / block[0]) * (height / block[1]) *
                                     vk::blockSize(info.pixel_format);
    auto& staging_pool = runtime.GetStagingPool();
    const auto staging =
        staging_pool.Request(bytes, VideoCore::MemoryType::HostCached, instance.StorageMinAlignment());
    const vk::BufferImageCopy copy = {
        .bufferOffset = staging.offset,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource =
            {
                .aspectMask = is_depth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        .imageOffset = {0, 0, 0},
        .imageExtent = {width, height, 1},
    };
    const std::array copies{copy};
    runtime.DownloadImage(&image, staging.buffer, copies);
    scheduler.Finish();
    staging.buffer->Invalidate(staging.offset, bytes);
    const auto path = Common::FS::GetUserPath(Common::FS::PathType::CapturesDir) /
                      fmt::format("img_{:#x}_{}x{}_{}_f{}.raw", info.guest_address, width, height,
                                  is_depth ? std::string("Depth32") : vk::to_string(info.pixel_format),
                                  VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed));
    Common::FS::IOFile file{path, Common::FS::FileAccessMode::Create};
    file.WriteSpan(std::span<const u8>{staging.mapped, bytes});
    LOG_WARNING(Render, "image dump: id {} {}x{} {} @ {:#x} -> {} ({} bytes)", image_id.index, width,
                height, vk::to_string(info.pixel_format), info.guest_address,
                path.string(), bytes);
}

void TextureCache::RefreshImage(Image& image) {
    RefreshImage(image, false);
}

void TextureCache::RefreshImage(Image& image, bool expanding, u32 first_level) {
    if (False(image.flags & ImageFlagBits::Dirty) || image.info.num_samples > 1) {
        return;
    }

    RENDERER_TRACE;
    TRACE_HINT(fmt::format("{:x}:{:x}", image.info.guest_address, image.info.guest_size));

    struct RefreshTimer {
        std::chrono::steady_clock::time_point start{};
        ~RefreshTimer() {
            if (start != std::chrono::steady_clock::time_point{}) {
                Diag::C::refresh_image_ns.fetch_add(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count(),
                    std::memory_order_relaxed);
            }
        }
    } const refresh_timer{Diag::Enabled() ? std::chrono::steady_clock::now()
                                          : std::chrono::steady_clock::time_point{}};

    if (True(image.flags & ImageFlagBits::MaybeCpuDirty) &&
        False(image.flags & ImageFlagBits::CpuDirty)) {
        // The image size should be less than page size to be considered MaybeCpuDirty
        // So this calculation should be very uncommon and reasonably fast
        // For now we'll just check up to 64 first pixels
        const auto addr = std::bit_cast<u8*>(image.info.guest_address);
        const u32 w = std::min(image.info.size.width, u32(8));
        const u32 h = std::min(image.info.size.height, u32(8));

        const u32 s_w = image.info.props.is_block ? Common::DivCeil(w, 4u) : w;
        const u32 s_h = image.info.props.is_block ? Common::DivCeil(h, 4u) : h;
        const u32 size = s_w * s_h * (image.info.num_bits / 8);
        const u64 hash = XXH3_64bits(addr, size);
        if (image.hash == hash) {
            image.flags &= ~ImageFlagBits::MaybeCpuDirty;
            return;
        }
        image.hash = hash;
    }

    const u32 num_layers = image.info.resources.layers;
    const u32 num_mips = image.info.resources.levels;
    const bool is_gpu_modified = True(image.flags & ImageFlagBits::GpuModified);
    const bool is_gpu_dirty = True(image.flags & ImageFlagBits::GpuDirty);
    if ((is_gpu_modified || image.usage.render_target) &&
        VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        VideoCore::Perf::DrawLog(fmt::format(
            "refresh f{} d{} id {} {}x{} {} @ {:#x} rt {} gpumod {} gpudirty {} cpudirty {} maybe {} src {}",
            VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
            VideoCore::Perf::draw_index.load(std::memory_order_relaxed), slot_images.GetSlotId(image).index,
            image.info.size.width, image.info.size.height, vk::to_string(image.info.pixel_format),
            image.info.guest_address, u32(image.usage.render_target), u32(is_gpu_modified), u32(is_gpu_dirty),
            u32(True(image.flags & ImageFlagBits::CpuDirty)),
            u32(True(image.flags & ImageFlagBits::MaybeCpuDirty)),
            buffer_cache.IsRegionGpuModified(image.info.guest_address, image.info.guest_size) ? "gpu-buffer"
                                                                                              : "guest-mem"));
    }

    SmallVector<vk::BufferImageCopy, 14> image_copies;
    u32 copy_begin = image.info.guest_size;
    u32 copy_end = 0;
    for (u32 m = first_level; m < num_mips; m++) {
        const u32 width = std::max(image.info.size.width >> m, 1u);
        const u32 height = std::max(image.info.size.height >> m, 1u);
        const u32 depth =
            image.info.props.is_volume ? std::max(image.info.size.depth >> m, 1u) : 1u;
        const auto [mip_size, mip_pitch, mip_height, mip_offset] = image.info.mips_layout[m];
        copy_begin = std::min<u32>(copy_begin, mip_offset);
        copy_end = std::max<u32>(copy_end, mip_offset + mip_size);
        const u32 extent_width = mip_pitch ? std::min<u32>(mip_pitch, width) : width;
        const u32 extent_height = mip_height ? std::min<u32>(mip_height, height) : height;
        image_copies.push_back({
            .bufferOffset = mip_offset,
            .bufferRowLength = mip_pitch,
            .bufferImageHeight = mip_height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = m,
                .baseArrayLayer = 0,
                .layerCount = num_layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {extent_width, extent_height, depth},
        });
    }

    if (image_copies.empty()) {
        image.flags &= ~ImageFlagBits::Dirty;
        return;
    }

    // nhlport (TR P2-D)
    const bool refresh_stats_on = RefreshStatsEnabled();
    const auto refresh_stats_start =
        refresh_stats_on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const bool refresh_from_buffer =
        refresh_stats_on &&
        buffer_cache.IsRegionGpuModified(image.info.guest_address, image.info.guest_size);

    scheduler.EndRendering();

    using Clock = std::chrono::steady_clock;
    const bool measure = Diag::Enabled();
    ImageBufferTiming source_timing;
    const auto buffer_start = measure ? Clock::now() : Clock::time_point{};
    const bool partial = first_level > 0 && copy_begin < copy_end && copy_end <= image.info.guest_size;
    const u32 upload_bytes = partial ? copy_end - copy_begin : image.info.guest_size;
    const auto [in_buffer, in_offset] = buffer_cache.ObtainBufferForImage(
        image.info.guest_address, image.info.guest_size, measure ? &source_timing : nullptr,
        partial ? copy_begin : 0, partial ? upload_bytes : 0);
    const auto detile_start = measure ? Clock::now() : Clock::time_point{};
    const auto [buffer, offset] = tile_manager.DetileImage(in_buffer, in_offset, image.info);
    const u64 detile_ns = measure ? ElapsedNanoseconds(detile_start) : 0;
    for (auto& copy : image_copies) {
        copy.bufferOffset += offset;
    }

    Diag::C::tc_refresh.fetch_add(1, std::memory_order_relaxed);
    Diag::C::tc_refresh_bytes.fetch_add(upload_bytes, std::memory_order_relaxed);
    const auto upload_start = measure ? Clock::now() : Clock::time_point{};
    runtime.UploadImage(&image, buffer, image_copies);
    if (measure) {
        namespace C = Diag::C;
        const u64 upload_ns = ElapsedNanoseconds(upload_start);
        const u64 buffer_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(detile_start - buffer_start).count();
        auto& buffer_total = expanding ? C::tc_expand_buffer_ns : C::tc_refresh_buffer_ns;
        auto& detile_total = expanding ? C::tc_expand_detile_ns : C::tc_refresh_detile_ns;
        auto& upload_total = expanding ? C::tc_expand_upload_ns : C::tc_refresh_upload_ns;
        auto& source_total = expanding ? C::tc_expand_source : C::tc_refresh_source;
        buffer_total.fetch_add(buffer_ns, std::memory_order_relaxed);
        detile_total.fetch_add(detile_ns, std::memory_order_relaxed);
        upload_total.fetch_add(upload_ns, std::memory_order_relaxed);
        source_total.staging_ns.fetch_add(source_timing.staging_ns, std::memory_order_relaxed);
        source_total.guest_copy_ns.fetch_add(source_timing.guest_copy_ns, std::memory_order_relaxed);
        source_total.flush_ns.fetch_add(source_timing.flush_ns, std::memory_order_relaxed);
        source_total.sync_ns.fetch_add(source_timing.sync_ns, std::memory_order_relaxed);
    }
    ApplyTextureOverride(image);
    if (refresh_stats_on) {
        NoteRefreshStats(image.info.guest_size, ElapsedNanoseconds(refresh_stats_start), expanding,
                         image.streamed, refresh_from_buffer);
    }
}

vk::Sampler TextureCache::GetSampler(const AmdGpu::Sampler& sharp,
                                     AmdGpu::BorderColorBuffer border_color_base,
                                     const bool is_depth) {
    // Compare and plain uses of one S# need separate samplers.
    const u64 hash = HashCombine(XXH3_64bits(&sharp, sizeof(sharp)), is_depth);
    const auto [it, new_sampler] = samplers.try_emplace(hash);
    if (new_sampler) {
        it->second = slot_samplers.Insert(instance, sharp, border_color_base, is_depth);
        Sampler& sampler = slot_samplers[it->second];
        sampler.hash = hash;
        sampler_lru_cache.Insert(sampler, gc_tick);
    }

    Sampler& sampler = slot_samplers[it->second];
    sampler_lru_cache.Touch(sampler, gc_tick);
    return sampler.Handle();
}

void TextureCache::RegisterImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered),
               "Trying to register an already registered image");
    image.flags |= ImageFlagBits::Registered;
    NoteImageSetChange(image.info); // nhlport (TR P1-A)
    VideoCore::Perf::tc_images.fetch_add(1, std::memory_order_relaxed);
    VideoCore::Perf::tc_created.fetch_add(1, std::memory_order_relaxed);
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        const auto& i = image.info;
        VideoCore::Perf::DrawLog(fmt::format("tc+ f{} id {} {}x{}x{} {} mips {} layers {} depth {} @ {:#x} size {:#x} tile {:#x}",
                 VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), image_id.index,
                 i.size.width, i.size.height, i.size.depth, vk::to_string(i.pixel_format),
                 i.resources.levels, i.resources.layers, u32(i.props.is_depth), i.guest_address,
                 i.guest_size, static_cast<u32>(i.tile_mode)));
    }
    total_used_memory += Common::AlignUp(image.info.guest_size, 1024);
    image_lru_cache.Insert(image, gc_tick);
    const auto& info = image.info;
    ASSERT_MSG((info.guest_address & 0xff) == 0, "Trying to register an unaligned image");
    ForEachPage(info.guest_address, info.guest_size, [this, image_id, info](u64 page) {
        page_table[page].entries.emplace_back(BucketEntry{
            .key = u32(info.guest_address >> 8),
            .size = info.guest_size,
            .id = image_id,
        });
    });
}

void TextureCache::UnregisterImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(True(image.flags & ImageFlagBits::Registered),
               "Trying to unregister an already unregistered image");
    image.flags &= ~ImageFlagBits::Registered;
    NoteImageSetChange(image.info); // nhlport (TR P1-A)
    VideoCore::Perf::tc_images.fetch_sub(1, std::memory_order_relaxed);
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        const auto& i = image.info;
        const auto* req = static_cast<const ImageInfo*>(VideoCore::Perf::current_request);
        const std::string req_str =
            req ? fmt::format(" req {}x{} {} mips {} @ {:#x} size {:#x} tile {:#x} bind {}", req->size.width,
                              req->size.height, vk::to_string(req->pixel_format),
                              req->resources.levels, req->guest_address, req->guest_size,
                              static_cast<u32>(req->tile_mode), VideoCore::Perf::current_binding)
                : std::string{};
        VideoCore::Perf::DrawLog(fmt::format("tc- f{} id {} reason {} {}x{} {} mips {} layers {} depth {} @ {:#x} size {:#x} tile {:#x} gpumod {} idle {}{}",
                 VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), image_id.index,
                 VideoCore::Perf::last_free_reason, i.size.width, i.size.height,
                 vk::to_string(i.pixel_format), i.resources.levels, i.resources.layers,
                 u32(i.props.is_depth), i.guest_address, i.guest_size, static_cast<u32>(i.tile_mode),
                 u32(True(image.flags & ImageFlagBits::GpuModified)),
                 scheduler.CurrentTick() - image.tick_accessed_last, req_str));
        VideoCore::Perf::last_free_reason = 0xffffffffu;
    }
    {
        std::scoped_lock lk{stale_aliases_mutex};
        stale_aliases.erase(image_id);
    }
    image_lru_cache.Free(image);
    total_used_memory -= Common::AlignUp(image.info.guest_size, 1024);
    ForEachPage(image.info.guest_address, image.info.guest_size, [this, image_id](u64 page) {
        const auto page_it = page_table.find(page);
        ASSERT_MSG(page_it, "Unregistering unregistered page={:#x}", page << Traits::PAGE_BITS);
        auto& entries = page_it->entries;
        const auto vector_it = std::ranges::find(entries, image_id, &BucketEntry::id);
        ASSERT_MSG(vector_it != entries.end(), "Unregistering unregistered image in page={:#x}",
                   page << Traits::PAGE_BITS);
        entries.erase(vector_it);
    });
}

void TextureCache::TrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::Registered) || image.streamed) {
        return;
    }
    const auto image_begin = image.info.guest_address;
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image_begin == image.track_addr && image_end == image.track_addr_end) {
        return;
    }

    std::scoped_lock lk{image.mutex};
    if (image.IsUntracked()) {
        tracker.UpdatePageWatchers(image_begin, image.info.guest_size, PageOp::Track);
    } else {
        if (image_begin < image.track_addr) {
            tracker.UpdatePageWatchers(image_begin, image.track_addr - image_begin, PageOp::Track);
        }
        if (image.track_addr_end < image_end) {
            tracker.UpdatePageWatchers(image.track_addr_end, image_end - image.track_addr_end,
                                       PageOp::Track);
        }
    }
    image.track_addr = image_begin;
    image.track_addr_end = image_end;
}

void TextureCache::UntrackImage(ImageId image_id) {
    auto& image = slot_images[image_id];
    if (image.IsUntracked()) {
        return;
    }
    const auto addr = image.track_addr;
    const auto size = image.track_addr_end - image.track_addr;
    if (size != 0) {
        tracker.UpdatePageWatchers(addr, size, PageOp::Untrack);
    }
    image.track_addr = 0;
    image.track_addr_end = 0;
}

void TextureCache::UntrackImageHead(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_begin = image.info.guest_address;
    if (image.IsUntracked() || image_begin < image.track_addr) {
        return;
    }
    const auto addr = tracker.GetNextPageAddr(image_begin);
    const auto size = addr - image_begin;
    tracker.UpdatePageWatchers(image_begin, size, PageOp::Untrack);

    image.track_addr = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
}

void TextureCache::UntrackImageTail(ImageId image_id) {
    auto& image = slot_images[image_id];
    const auto image_end = image.info.guest_address + image.info.guest_size;
    if (image.IsUntracked() || image.track_addr_end < image_end) {
        return;
    }
    ASSERT(image.track_addr_end != 0);
    const auto addr = tracker.GetPageAddr(image_end);
    const auto size = image_end - addr;
    image.track_addr_end = addr;
    if (image.track_addr == image.track_addr_end) {
        // This image spans only 2 pages and both are modified,
        // but the image itself was not directly affected.
        // Cehck its hash later.
        MarkAsMaybeDirty(image_id, image);
    }
    tracker.UpdatePageWatchers(addr, size, PageOp::Untrack);
}

void TextureCache::GarbageCollectImages() {
    if (instance.CanReportMemoryUsage()) {
        total_used_memory = instance.GetDeviceMemoryUsage();
        // Heap usage counts whole image pool blocks, including their free space.
        total_used_memory -= std::min(total_used_memory, UniqueImage::PoolFreeBytes());
    }
    if (total_used_memory < trigger_gc_memory) {
        return;
    }
    if (total_used_memory >= critical_gc_memory) {
        UniqueImage::TrimRecycled(std::chrono::milliseconds{250});
        ExpireParkedAliases(NUM_FRAMES_BEFORE_REMOVAL);
    }
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_memory >= pressure_gc_memory;
        aggresive = allow_aggressive && total_used_memory >= critical_gc_memory;
        ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
    };
    const auto clean_up = [&](Image& image) {
        if (num_deletions == 0) {
            return true;
        }
        const bool download = image.SafeToDownload();
        const bool tiled = image.info.IsTiled();
        if (tiled && download) {
            // This is a workaround for now. We can't handle non-linear image downloads.
            return false;
        }
        if (download && !pressured) {
            return false;
        }
        // nhlport (HajDEO/nhl24pc): only actual deletions count, so images the GC skips at the
        // head of the LRU no longer use up the budget and stall it.
        --num_deletions;
        const auto image_id = slot_images.GetSlotId(image);
        if (download) {
            // Synchronous: a lookup right after the free would otherwise re-create the image
            // from guest memory the asynchronous download has not reached yet.
            DownloadImageMemory(image_id, true);
        }
        VideoCore::Perf::NoteFree(VideoCore::Perf::FreeGc);
        FreeImage(image_id);
        if (total_used_memory < critical_gc_memory) {
            if (aggresive) {
                num_deletions >>= 2;
                aggresive = false;
                return false;
            }
            if (pressured && total_used_memory < pressure_gc_memory) {
                num_deletions >>= 1;
                pressured = false;
            }
        }
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    image_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_memory >= critical_gc_memory) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        image_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }
}

void TextureCache::GarbageCollectSamplers() {
    total_used_samplers = samplers.size();
    if (total_used_samplers < trigger_gc_samplers) {
        return;
    }
    bool pressured = false;
    bool aggresive = false;
    u64 ticks_to_destroy = 0;
    size_t num_deletions = 0;

    const auto configure = [&](bool allow_aggressive) {
        pressured = total_used_samplers >= pressure_gc_samplers;
        aggresive = allow_aggressive && total_used_samplers >= critical_gc_samplers;
        ticks_to_destroy = aggresive ? 160 : pressured ? 80 : 16;
        ticks_to_destroy = std::min(ticks_to_destroy, gc_tick);
        num_deletions = aggresive ? 40 : pressured ? 20 : 10;
    };
    const auto clean_up = [&](Sampler& sampler) {
        if (num_deletions == 0) {
            return true;
        }
        --num_deletions;
        sampler_lru_cache.Free(sampler);
        samplers.erase(sampler.hash);
        const auto sampler_id = slot_samplers.GetSlotId(sampler);
        slot_samplers.Erase(sampler_id);
        return false;
    };

    // Try to remove anything old enough and not high priority.
    configure(false);
    sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);

    if (total_used_samplers >= critical_gc_samplers) {
        // If we are still over the critical limit, run an aggressive GC
        configure(true);
        sampler_lru_cache.ForEachItemBelow(gc_tick - ticks_to_destroy, clean_up);
    }
}

void TextureCache::NoteStaleAlias(ImageId image_id) {
    std::scoped_lock lk{stale_aliases_mutex};
    stale_aliases.insert(image_id);
}

void TextureCache::CollectStaleAliases() {
    // nhlport (HajDEO/nhl24pc v0.9.1): images left alive beside a newer image at the same
    // address (aliases that were not yet safe to delete) are released once idle, instead of
    // accumulating until the device runs out of video memory.
    SmallVector<ImageId, 16> superseded;
    {
        std::scoped_lock lk{stale_aliases_mutex};
        const u64 tick = scheduler.CurrentTick();
        for (const ImageId image_id : stale_aliases) {
            const Image& image = slot_images[image_id];
            if (tick - image.tick_accessed_last <= NUM_FRAMES_BEFORE_REMOVAL) {
                continue;
            }
            bool newer = false;
            ForEachImageWithAddress(image.info.guest_address, [&](ImageId other_id, Image& other) {
                newer |= other_id != image_id &&
                         other.info.guest_address == image.info.guest_address &&
                         other.tick_accessed_last > image.tick_accessed_last;
            });
            if (newer) {
                superseded.push_back(image_id);
            }
        }
    }
    for (const ImageId image_id : superseded) {
        VideoCore::Perf::NoteFree(VideoCore::Perf::FreePoolAlias);
        FreeImage(image_id);
    }
}

void TextureCache::RunGarbageCollector() {
    CollectStaleAliases();
    ExpireParkedAliases(4 * NUM_FRAMES_BEFORE_REMOVAL);
    GarbageCollectImages();
    GarbageCollectSamplers();
    ++gc_tick;
}

// nhlport: NHL 24 (Frostbite) hands the same CMASK / HTILE memory to several render targets
// that alias each other in its transient pool (e.g. the 1080p UI target and a scene-sized
// GBuffer target at one base address). Upstream erased the metadata entry whenever ANY image
// naming it was deleted and re-created it as "all slices cleared" on the next bind, so the
// surviving target was wiped by a spurious loadOp CLEAR in the middle of its pass (team-select
// menu: the UI backdrop vanished for one frame and the blurred arena showed through).
// NHLPORT_META_ERASE=1 restores the upstream behaviour for comparison.
static bool MetaEraseLegacy() {
    static const bool legacy = [] {
        const char* env = std::getenv("NHLPORT_META_ERASE");
        return env && env[0] == '1';
    }();
    return legacy;
}

VAddr& TextureCache::MetaLink(Image& image, MetaType type) {
    switch (type) {
    case MetaType::CMask:
        return image.meta_links.cmask;
    case MetaType::FMask:
        return image.meta_links.fmask;
    case MetaType::HTile:
    default:
        return image.meta_links.htile;
    }
}

void TextureCache::LinkMeta(Image& image, MetaType type, VAddr address, s32 initial_clear_mask) {
    VAddr& link = MetaLink(image, type);
    const bool new_link = link != address;
    if (new_link && link != 0) {
        // The image moved to another metadata surface: give the old reference back first.
        UnlinkMeta(image, type);
    }
    auto [it, inserted] =
        surface_metas.try_emplace(address, MetaDataInfo{.type = type, .clear_mask = initial_clear_mask});
    if (new_link) {
        // Counted through image.meta_links rather than info.meta_info: the latter already holds
        // the address for images created from the colour / depth buffer registers, which left
        // their first link uncounted (refs 0) and let the deletion of any one owner erase the
        // entry, exactly the upstream behaviour the refcount was meant to replace.
        link = address;
        ++it->second.refs;
    }
    if (inserted || new_link) {
        const auto& i = image.info;
        it->second.owner = fmt::format("{}x{} {} mips {} layers {} @ {:#x}{}", i.size.width,
                                       i.size.height, vk::to_string(i.pixel_format),
                                       i.resources.levels, i.resources.layers, i.guest_address,
                                       image.usage.depth_target ? " (depth)" : "");
    }
    // Mirror the address into the image info like upstream did (diagnostics only).
    switch (type) {
    case MetaType::CMask:
        image.info.meta_info.cmask_addr = address;
        break;
    case MetaType::FMask:
        image.info.meta_info.fmask_addr = address;
        break;
    case MetaType::HTile:
        image.info.meta_info.htile_addr = address;
        break;
    }
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        const u64 frame = VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed);
        if (inserted) {
            VideoCore::Perf::DrawLog(fmt::format("meta-new f{} @ {:#x} type {} clear_mask {:#x}",
                                                 frame, address, static_cast<u32>(type),
                                                 static_cast<u32>(initial_clear_mask)));
        }
        if (new_link) {
            VideoCore::Perf::DrawLog(fmt::format("meta-link f{} @ {:#x} type {} refs {} image @ {:#x}",
                                                 frame, address, static_cast<u32>(type),
                                                 it->second.refs, image.info.guest_address));
        }
    }
}

void TextureCache::UnlinkMeta(Image& image, MetaType type) {
    VAddr& link = MetaLink(image, type);
    if (link == 0) {
        return;
    }
    const VAddr address = link;
    link = 0;
    UnlinkMeta(address);
}

void TextureCache::UnlinkMeta(VAddr address) {
    auto it = surface_metas.find(address);
    if (it == surface_metas.end()) {
        return;
    }
    if (it->second.refs > 0) {
        --it->second.refs;
    }
    const bool erase = MetaEraseLegacy() || it->second.refs == 0;
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        VideoCore::Perf::DrawLog(fmt::format("meta-unlink f{} @ {:#x} refs {} clear_mask {:#x} erase {}",
                                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                             address, it->second.refs,
                                             static_cast<u32>(it->second.clear_mask), u32(erase)));
    }
    if (erase) {
        surface_metas.erase(it);
    }
}

void TextureCache::DeleteImage(ImageId image_id) {
    Image& image = slot_images[image_id];
    ASSERT_MSG(image.IsUntracked(), "Image was not untracked");
    ASSERT_MSG(False(image.flags & ImageFlagBits::Registered), "Image was not unregistered");

    // Give back the references this image holds on its metadata surfaces; the entry is erased
    // with the last owner (see LinkMeta). Images that name a metadata address in info.meta_info
    // but were never bound as a target hold no reference and must not touch the entry.
    UnlinkMeta(image, MetaType::CMask);
    UnlinkMeta(image, MetaType::FMask);
    UnlinkMeta(image, MetaType::HTile);

    {
        std::unique_lock lk{download_images_mutex};
        if (download_images.contains(image_id)) {
            download_images.erase(image_id);
        }
    }

    // Reclaim image and any image views it references.
    scheduler.DeferOperation([this, image_id] {
        Image& image = slot_images[image_id];
        for (auto& backing : image.backing_images) {
            for (const ImageViewId image_view_id : backing.image_view_ids) {
                slot_image_views.Erase(image_view_id);
            }
        }
        {
            std::scoped_lock lk{reap_mutex};
            for (auto& backing : image.backing_images) {
                reap_queue.push_back(std::move(backing.image));
            }
        }
        reap_cv.notify_one();
        slot_images.Erase(image_id);
    });
}

} // namespace VideoCore

// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <variant>
#include <vector>
#include <tsl/robin_map.h>
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/specialization.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"
#include "vulkan/vulkan.hpp"

template <>
struct std::hash<vk::ShaderModule> {
    std::size_t operator()(const vk::ShaderModule& module) const noexcept {
        return std::hash<size_t>{}(reinterpret_cast<size_t>((VkShaderModule)module));
    }
};

namespace AmdGpu {
class Liverpool;
union Regs;
} // namespace AmdGpu

namespace Serialization {
struct Archive;
}

namespace Shader {
struct Info;
}

namespace Vulkan {

// nhlport perf statistics: pipelines/shaders compiled so far (read by the flip statistics log).
u64 NumPipelinesCompiled();
u64 NumShadersCompiled();

class Instance;
class Scheduler;
class ShaderCache;

struct Program {
    struct Module {
        vk::ShaderModule module;
        Shader::StageSpecialization spec;
        std::shared_ptr<Shader::Info> own_info{};
    };
    static constexpr size_t MaxPermutations = 8;
    using ModuleList = boost::container::small_vector<Module, MaxPermutations>;

    Shader::Info info;
    ModuleList modules{};

    Program() = default;
    Program(Shader::HwStage stage, Shader::SwStage l_stage, Shader::ShaderParams params)
        : info{stage, l_stage, params} {}

    void AddPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec,
                   std::shared_ptr<Shader::Info> own_info = {}) {
        modules.emplace_back(module, std::move(spec), std::move(own_info));
    }

    void InsertPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec,
                      size_t perm_idx, std::shared_ptr<Shader::Info> own_info = {}) {
        modules.resize(std::max(modules.size(), perm_idx + 1)); // <-- beware of realloc
        auto& slot = modules[perm_idx];
        if (slot.module) {
            own_info = slot.own_info;
        }
        slot = {module, std::move(spec), std::move(own_info)};
    }

    Shader::Info& InfoFor(size_t perm_idx) {
        auto& own = modules[perm_idx].own_info;
        return own ? *own : info;
    }
};

struct DrawIndirectParams {
    u16 vertex_sgpr_offset;
    u32 instance_sgpr_offset;
};

/// Stops a background pipeline warm-up and waits for it (emulator shutdown).
void StopPipelineWarmUp();

class PipelineCache {
public:
    explicit PipelineCache(const Instance& instance, Scheduler& scheduler,
                           AmdGpu::Liverpool* liverpool, u32 sparse_page_shift);
    ~PipelineCache();

    void WarmUp();
    void Sync();

    bool LoadComputePipeline(Serialization::Archive& ar);
    bool LoadGraphicsPipeline(Serialization::Archive& ar, bool native);
    bool LoadPipelineStage(Serialization::Archive& ar, size_t stage);
    void ResetPreloadState();

    const GraphicsPipeline* GetGraphicsPipeline(const DrawIndirectParams params = {});

    /// Looks up a graphics pipeline from a register state the caller filled, without PM4.
    const GraphicsPipeline* GetGraphicsPipeline(const AmdGpu::Regs& regs,
                                                const DrawIndirectParams params = {});
    /// The same lookup for registers whose `digest` (NativeIr::NativeRegs::Digest) the caller
    /// keeps: a digest seen before names its reuse entry without reading the registers.
    const GraphicsPipeline* GetGraphicsPipeline(const AmdGpu::Regs& regs, u64 digest);

    const ComputePipeline* GetComputePipeline();

    using Result = std::tuple<const Shader::Info*, vk::ShaderModule, u64>;
    Result GetProgram(Shader::HwStage hw_stage, Shader::SwStage sw_stage,
                      const Shader::ShaderParams& params, Shader::Backend::Bindings& binding);

    std::optional<vk::ShaderModule> ReplaceShader(vk::ShaderModule module,
                                                  std::span<const u32> spv_code);

    static std::string GetShaderName(Shader::HwStage stage, u64 hash,
                                     std::optional<size_t> perm = {});

    auto& GetProfile() const {
        return profile;
    }

    /// Saves the driver pipeline cache on a worker once pipelines compiled during play have been
    /// quiet for a while (NHLPORT_DRIVER_CACHE_AUTOSAVE=0 disables it).
    void TickDriverCacheSave();

    void StopWarmUp();

private:
    void RunWarmUp();
    void WaitWarmUp() {
        if (!warmup_done.load(std::memory_order_acquire)) [[unlikely]] {
            WaitWarmUpSlow();
        }
    }
    void WaitWarmUpSlow();

    // nhlport (CP60-19): with a background warm-up, lookups wait for the preload (keys, shader
    // modules) only; each cached pipeline is then created once, by a warm-up worker or by the
    // first lookup that needs it, and other users of that key wait for it alone.
    struct PendingGraphics {
        GraphicsPipelineKey key;
        std::array<const Shader::Info*, MaxShaderStages> infos{};
        std::array<const Shader::Info*, MaxShaderStages> build_infos{};
        std::array<Shader::RuntimeInfo, MaxShaderStages> runtime_infos{};
        std::optional<Shader::Gcn::FetchShaderData> fetch_shader;
        std::array<vk::ShaderModule, MaxShaderStages> modules{};
        GraphicsPipeline::SerializationSupport sdata;
        std::unique_ptr<GraphicsPipeline> pipeline;
        bool native{};
        std::atomic<u8> state{};
    };
    struct PendingCompute {
        ComputePipelineKey key;
        const Shader::Info* info{};
        const Shader::Info* build_info{};
        vk::ShaderModule module{};
        ComputePipeline::SerializationSupport sdata;
        std::unique_ptr<ComputePipeline> pipeline;
        std::atomic<u8> state{};
    };
    void WaitPipelines() {
        if (!pending_merged) [[unlikely]] {
            WaitPipelinesSlow();
        }
    }
    void WaitPipelinesSlow();
    const Shader::Info* SnapshotInfo(const Shader::Info* info);
    bool ClaimAndBuild(PendingGraphics& pending, bool on_demand);
    bool ClaimAndBuild(PendingCompute& pending, bool on_demand);
    template <typename Pending>
    bool TakePending(Pending& pending);
    void BuildPendingPipelines();
    void MergePendingPipelines();

    const AmdGpu::Regs& Regs() const;

    bool RefreshGraphicsKey();
    bool RefreshGraphicsStages();
    bool RefreshComputeKey();

    // nhlport (TR P2-G): the unmodified lookup, and the consecutive-draw reuse around it.
    struct ReuseMemo;
    const GraphicsPipeline* GetGraphicsPipelineFull(const DrawIndirectParams params);
    const GraphicsPipeline* GetNativeGraphicsPipelineFull(const DrawIndirectParams params);
    const GraphicsPipeline* TryReuseGraphicsPipeline(ReuseMemo& memo,
                                                     const DrawIndirectParams params);
    void InitGraphicsReuse();
    void GatherReuseRegs(const DrawIndirectParams params);
    ReuseMemo* FindGraphicsReuse(const DrawIndirectParams params);
    void InvalidateGraphicsReuse();
    ReuseMemo* CaptureGraphicsReuse(const GraphicsPipeline* pipeline, ReuseMemo* matched);
    void ReportGraphicsReuse();

    void DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage, size_t perm_idx,
                    std::string_view ext);
    std::optional<std::vector<u32>> GetShaderPatch(u64 hash, Shader::HwStage stage, size_t perm_idx,
                                                   std::string_view ext);
    vk::ShaderModule CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                   const std::span<const u32>& code, size_t perm_idx,
                                   Shader::Backend::Bindings& binding);
    const Shader::RuntimeInfo& BuildRuntimeInfo(Shader::HwStage stage, Shader::SwStage l_stage);

    [[nodiscard]] bool IsPipelineCacheDirty() const {
        return num_new_pipelines > 0;
    }

    // The driver's own compiled-pipeline cache, kept in <cache dir>/<serial>.vkcache between runs so the
    // start-up warm-up does not have to recompile every saved pipeline in the driver.
    std::vector<u8> LoadDriverCacheFile() const;
    void SaveDriverCacheFile();

private:
    size_t driver_cache_loaded_size{};
    bool driver_cache_autosave{true};
    u32 driver_cache_saved_pipelines{};
    u32 driver_cache_seen_pipelines{};
    std::chrono::steady_clock::time_point driver_cache_last_compile{};
    std::atomic<bool> driver_cache_saving{false};
    std::jthread driver_cache_saver;
    std::atomic<bool> warmup_done{true};
    std::atomic<bool> warmup_stop{false};
    std::jthread warmup_thread;
    bool defer_creates{};
    bool preload_native_pipelines{};
    bool pending_merged{true};
    std::atomic<bool> preload_done{true};
    tsl::robin_map<GraphicsPipelineKey, std::unique_ptr<PendingGraphics>> pending_graphics;
    tsl::robin_map<GraphicsPipelineKey, std::unique_ptr<PendingGraphics>> pending_native_graphics;
    tsl::robin_map<ComputePipelineKey, std::unique_ptr<PendingCompute>> pending_compute;
    std::vector<PendingGraphics*> pending_graphics_order;
    std::vector<PendingCompute*> pending_compute_order;
    tsl::robin_map<const Shader::Info*, std::unique_ptr<Shader::Info>> info_snapshots;
    std::atomic<u32> pending_built_by_warmup{};
    std::atomic<u32> pending_built_on_demand{};
    std::atomic<u32> pending_waits{};
    std::atomic<u64> pending_wait_ns{};
    const Instance& instance;
    Scheduler& scheduler;
    AmdGpu::Liverpool* liverpool;
    const AmdGpu::Regs* regs_source{};
    DescriptorHeap desc_heap;
    vk::UniquePipelineCache pipeline_cache;
    vk::UniquePipelineLayout pipeline_layout;
    Shader::Profile profile{};
    Shader::Pools pools;
    DrawIndirectParams draw_indirect_params{};
    tsl::robin_map<size_t, std::unique_ptr<Program>> program_cache;
    tsl::robin_map<ComputePipelineKey, std::unique_ptr<ComputePipeline>> compute_pipelines;
    tsl::robin_map<GraphicsPipelineKey, std::unique_ptr<GraphicsPipeline>> graphics_pipelines;
    tsl::robin_map<GraphicsPipelineKey, std::unique_ptr<GraphicsPipeline>> native_pipelines;
    std::array<Shader::RuntimeInfo, MaxShaderStages> runtime_infos{};
    std::array<const Shader::Info*, MaxShaderStages> infos{};
    std::array<vk::ShaderModule, MaxShaderStages> modules{};
    Shader::Gcn::FetchShaderData* fetch_shader{};
    std::array<Shader::Backend::Bindings, MaxShaderStages> preload_starts{};
    std::array<Shader::RuntimeInfo, MaxShaderStages> preload_runtime{};
    u32 preload_binding_mismatches{};
    GraphicsPipelineKey graphics_key{};
    ComputePipelineKey compute_key{};
    u32 num_new_pipelines{}; // new pipelines added to the cache since the game start

    // nhlport (TR P2-G): memo of the last successful full graphics lookup (VS+PS stage
    // configuration only). GPU command thread only; ReplaceShader only raises p2g_flush.
    struct ReuseRegSpan {
        u32 offset;
        u32 size;
    };
    struct ReuseStage {
        bool active{};
        bool flatbuf_ok{};   // flatbuf (plus the fetch inputs below) gives an identical spec
        u64 hash{};
        Program* program{};
        Shader::Info* perm_info{}; // permutation info the pipeline was built with
        std::vector<u32> flatbuf{};
        Shader::Backend::Bindings start{}; // binding the stage's specialization started at
        // nhlport (CP60-03): the guest inputs of the spec outside the flattened user data: the
        // fetch shader code and the vertex V#s it loads through a user data pointer.
        const u32* fetch_code{};
        std::vector<u32> fetch_words{};
        std::vector<std::array<u32, 4>> fetch_vsharps{};
        Shader::StageSpecialization spec{}; // specialization of the capturing full lookup
        // nhlport (P2-G signature): the sharp bits that specialization was computed from
        // (StageSpecialization::WalkSignature). Draws that only move addresses or sizes match
        // it without recomputing the specialization.
        std::vector<u32> spec_sig{};
    };
    struct ReuseMemo {
        bool valid{};
        u64 last_use{}; // nhlport (CP60-03): replacement order among the entries
        u64 regs_hash{};
        const GraphicsPipeline* pipeline{};
        DrawIndirectParams params{};
        std::vector<u8> regs{};
        std::array<ReuseStage, 2> stages{}; // 0 = Fragment, 1 = Vertex
        std::array<const Shader::Info*, MaxShaderStages> infos{};
        std::array<vk::ShaderModule, MaxShaderStages> modules{};
        Shader::Gcn::FetchShaderData* fetch_shader{};
        std::array<size_t, MaxShaderStages> stage_hashes{};
        const void* scratch_owner{}; // thread whose specialization scratch matches
        u64 version{};
    };
    struct ReuseStats {
        u64 lookups{};
        u64 reuses{};
        u64 reuse_flatbuf{};
        u64 reuse_spec{};
        u64 reuse_sig{}; // nhlport (P2-G signature): stages matched by their sharp bits
        u64 reuse_fetch{}; // nhlport (CP60-03): flatbuf reuses of a stage with a fetch shader
        u64 miss_invalid{};
        u64 miss_state{};
        u64 miss_program{};
        u64 miss_spec{};
        u64 miss_vfmt{};
        u64 miss_bind{};
        u64 no_capture{};
        u64 verified{};
        u64 mismatches{};
        u64 replay_mismatches{};
        u64 reported{};
    };
    bool p2g_enabled{};
    bool p2g_verify{};
    bool p2g_capture_ok{};
    std::atomic<bool> p2g_flush{false};
    std::vector<ReuseRegSpan> p2g_spans;
    // nhlport (CP60-03): several memos, so draws alternating between states keep their entries.
    static constexpr size_t ReuseMemoEntries = 8;
    std::array<ReuseMemo, ReuseMemoEntries> p2g_memos{};
    /// Entries of the native IR's lookups, which alternate with the command stream's, in sets of
    /// ReuseMemoEntries picked by the register hash.
    static constexpr size_t NativeReuseSets = 256;
    struct DigestEntry {
        u64 digest{};
        ReuseMemo* memo{};
        u64 version{};
    };
    static constexpr size_t DigestEntries = 4096;
    std::vector<DigestEntry> p2g_digests = std::vector<DigestEntry>(DigestEntries);
    u64 p2g_digest_hits{};
    u64 p2g_memo_version{};
    std::vector<ReuseMemo> p2g_native_memos =
        std::vector<ReuseMemo>(NativeReuseSets * ReuseMemoEntries);
    std::span<ReuseMemo> Memos() {
        if (!regs_source) {
            return p2g_memos;
        }
        return std::span{p2g_native_memos}.subspan(
            (p2g_regs_hash % NativeReuseSets) * ReuseMemoEntries, ReuseMemoEntries);
    }
    std::vector<u8> p2g_regs_scratch;
    u64 p2g_regs_hash{};
    u64 p2g_use_clock{};
    size_t p2g_regs_size{};
    ReuseStats p2g_stats{};
    std::array<Program*, MaxShaderStages> p2g_stage_program{};
    std::array<Shader::Info*, MaxShaderStages> p2g_stage_perm_info{};
    std::array<u64, MaxShaderStages> p2g_stage_hash{};
    std::array<Shader::StageSpecialization, 2> p2g_probe{};

    // Only if Config::collectShadersForDebug()
    tsl::robin_map<vk::ShaderModule,
                   std::vector<std::variant<GraphicsPipelineKey, ComputePipelineKey>>>
        module_related_pipelines;
};

} // namespace Vulkan

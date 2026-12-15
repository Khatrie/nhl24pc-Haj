// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include "common/diag_log.h"
#include "common/elf_info.h"
#include <ranges>

#include "common/hash.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

#include "video_core/perf_counters.h"

namespace Vulkan {

static std::atomic<u64> g_pipelines_compiled{0};
static std::atomic<PipelineCache*> active_warmup{nullptr};
static std::atomic<u64> g_shaders_compiled{0};

u64 NumPipelinesCompiled() {
    return g_pipelines_compiled.load(std::memory_order_relaxed);
}

u64 NumShadersCompiled() {
    return g_shaders_compiled.load(std::memory_order_relaxed);
}

using Shader::HwStage;
using Shader::Output;
using Shader::SwStage;

constexpr static auto SpirvVersion1_6 = 0x00010600U;

// nhlport (M01 scratch, moved here by TR P2-G): GetProgram refills a per-stage specialization in
// this thread_local scratch. It is the same lazily created object as before; P2-G compares a fresh
// specialization against the one the last full lookup left here.
static std::array<Shader::StageSpecialization, Shader::MaxStageTypes>& SpecScratch() {
    thread_local std::array<Shader::StageSpecialization, Shader::MaxStageTypes> spec_scratch{};
    return spec_scratch;
}

// nhlport (M01, on unless NHLPORT_OPT_SPEC_REUSE=0).
static bool SpecReuseEnabled() {
    static const bool spec_reuse = [] {
        const char* v = std::getenv("NHLPORT_OPT_SPEC_REUSE");
        return !(v && v[0] == '0');
    }();
    return spec_reuse;
}

// nhlport (TR P2-G): two specializations that agree on every member the permutation search
// (stored_spec == candidate) reads. Each member comparison is an equivalence, so the search over an
// unchanged permutation list returns the same entry for both.
static bool SpecIdentical(const Shader::StageSpecialization& a,
                          const Shader::StageSpecialization& b) {
    return a.info == b.info && a.runtime_info == b.runtime_info && a.bitset == b.bitset &&
           a.start == b.start && a.fetch_shader_data == b.fetch_shader_data &&
           a.fetch_shader_data.size == b.fetch_shader_data.size && a.vs_attribs == b.vs_attribs &&
           a.buffers == b.buffers && a.images == b.images && a.fmasks == b.fmasks &&
           a.samplers == b.samplers;
}

static bool EnvFlagOn(const char* name) {
    const char* v = std::getenv(name);
    return v && v[0] == '1';
}

constexpr static std::array DescriptorHeapSizes = {
    vk::DescriptorPoolSize{vk::DescriptorType::eUniformBuffer, 512},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageBuffer, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampledImage, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageImage, 1024},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampler, 1024},
};

static u32 MapOutputs(std::span<Shader::OutputMap, 3> outputs, const AmdGpu::VsOutputControl& ctl) {
    u32 num_outputs = 0;

    if (ctl.vs_out_misc_enable) {
        auto& misc_vec = outputs[num_outputs++];
        misc_vec[0] = ctl.use_vtx_point_size ? Output::PointSize : Output::None;
        misc_vec[1] = ctl.use_vtx_edge_flag
                          ? Output::EdgeFlag
                          : (ctl.use_vtx_gs_cut_flag ? Output::GsCutFlag : Output::None);
        misc_vec[2] =
            ctl.use_vtx_kill_flag
                ? Output::KillFlag
                : (ctl.use_vtx_render_target_idx ? Output::RenderTargetIndex : Output::None);
        misc_vec[3] = ctl.use_vtx_viewport_idx ? Output::ViewportIndex : Output::None;
    }

    if (ctl.vs_out_ccdist0_enable) {
        auto& ccdist0 = outputs[num_outputs++];
        ccdist0[0] = ctl.IsClipDistEnabled(0)
                         ? Output::ClipDist0
                         : (ctl.IsCullDistEnabled(0) ? Output::CullDist0 : Output::None);
        ccdist0[1] = ctl.IsClipDistEnabled(1)
                         ? Output::ClipDist1
                         : (ctl.IsCullDistEnabled(1) ? Output::CullDist1 : Output::None);
        ccdist0[2] = ctl.IsClipDistEnabled(2)
                         ? Output::ClipDist2
                         : (ctl.IsCullDistEnabled(2) ? Output::CullDist2 : Output::None);
        ccdist0[3] = ctl.IsClipDistEnabled(3)
                         ? Output::ClipDist3
                         : (ctl.IsCullDistEnabled(3) ? Output::CullDist3 : Output::None);
    }

    if (ctl.vs_out_ccdist1_enable) {
        auto& ccdist1 = outputs[num_outputs++];
        ccdist1[0] = ctl.IsClipDistEnabled(4)
                         ? Output::ClipDist4
                         : (ctl.IsCullDistEnabled(4) ? Output::CullDist4 : Output::None);
        ccdist1[1] = ctl.IsClipDistEnabled(5)
                         ? Output::ClipDist5
                         : (ctl.IsCullDistEnabled(5) ? Output::CullDist5 : Output::None);
        ccdist1[2] = ctl.IsClipDistEnabled(6)
                         ? Output::ClipDist6
                         : (ctl.IsCullDistEnabled(6) ? Output::CullDist6 : Output::None);
        ccdist1[3] = ctl.IsClipDistEnabled(7)
                         ? Output::ClipDist7
                         : (ctl.IsCullDistEnabled(7) ? Output::CullDist7 : Output::None);
    }

    return num_outputs;
}

const Shader::RuntimeInfo& PipelineCache::BuildRuntimeInfo(HwStage stage, SwStage l_stage) {
    auto& info = runtime_infos[u32(l_stage)];
    const auto& regs = Regs();
    const auto BuildCommon = [&](const auto& program) {
        info.props.fp_denorm_mode32 = program.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = program.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = program.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = program.settings.fp_round_mode64;
        info.props.num_allocated_vgprs = program.NumVgprs();
        info.props.num_user_data = program.settings.num_user_regs;
        info.props.num_input_vgprs = program.settings.vgpr_comp_cnt;
        info.props.dx10_clamp = program.settings.dx10_clamp;
    };
    info.Initialize(stage, l_stage);
    switch (stage) {
    case HwStage::Local: {
        BuildCommon(regs.ls_program);
        Shader::TessellationDataConstantBuffer tess_constants{};
        const auto* hull_info = infos[u32(SwStage::TessellationControl)];
        hull_info->ReadTessConstantBuffer(tess_constants);
        info.hw.ls.ls_stride = tess_constants.ls_stride;
        break;
    }
    case HwStage::Hull:
        BuildCommon(regs.hs_program);
        break;
    case HwStage::Export:
        BuildCommon(regs.es_program);
        info.hw.es.vertex_data_size = regs.vgt_esgs_ring_itemsize;
        break;
    case HwStage::Geometry: {
        BuildCommon(regs.gs_program);
        info.hw.gs.num_outputs = MapOutputs(info.hw.gs.outputs, regs.vs_output_control);
        info.hw.gs.output_vertices = regs.vgt_gs_max_vert_out;
        info.hw.gs.num_invocations =
            regs.vgt_gs_instance_cnt.IsEnabled() ? regs.vgt_gs_instance_cnt.count : 1;
        if (regs.stage_enable.raw == AmdGpu::ShaderStageEnable::LsHsEsGs) {
            info.hw.gs.in_primitive = [&]() {
                switch (regs.tess_config.topology) {
                case AmdGpu::TessellationTopology::Point:
                    return AmdGpu::PrimitiveType::PointList;
                case AmdGpu::TessellationTopology::Line:
                    return AmdGpu::PrimitiveType::LineList;
                case AmdGpu::TessellationTopology::TriangleCw:
                case AmdGpu::TessellationTopology::TriangleCcw:
                    return AmdGpu::PrimitiveType::TriangleList;
                default:
                    UNREACHABLE();
                }
            }();
        } else {
            info.hw.gs.in_primitive = regs.primitive_type;
        }
        for (u32 stream_id = 0; stream_id < Shader::GsMaxOutputStreams; ++stream_id) {
            info.hw.gs.out_primitive[stream_id] =
                regs.vgt_gs_out_prim_type.GetPrimitiveType(stream_id);
        }
        info.hw.gs.in_vertex_data_size = regs.vgt_esgs_ring_itemsize;
        info.hw.gs.out_vertex_data_size = regs.vgt_gs_vert_itemsize[0];
        info.hw.gs.mode = regs.vgt_gs_mode.mode;
        const auto params_vc = AmdGpu::GetParams(regs.vs_program);
        info.hw.gs.vs_copy = params_vc.code;
        info.hw.gs.vs_copy_hash = params_vc.hash;
        DumpShader(info.hw.gs.vs_copy, info.hw.gs.vs_copy_hash, Shader::HwStage::Vertex, 0,
                   "copy.bin");
        break;
    }
    case HwStage::Vertex: {
        BuildCommon(regs.vs_program);
        info.hw.vs.user_clip_plane_mask = regs.clipper_control.user_clip_plane_enable;
        info.hw.vs.num_outputs = MapOutputs(info.hw.vs.outputs, regs.vs_output_control);
        info.hw.vs.emulate_depth_negative_one_to_one =
            !instance.IsDepthClipControlSupported() &&
            regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW;
        info.hw.vs.clip_disable = regs.IsClipDisabled();
        break;
    }
    case HwStage::Fragment: {
        BuildCommon(regs.ps_program);
        info.hw.fs.en_flags = regs.ps_input_ena;
        info.hw.fs.addr_flags = regs.ps_input_addr;
        info.hw.fs.num_inputs = regs.num_interp;
        info.hw.fs.front_face_all_bits = regs.barycentric_control.front_face_all_bits;
        info.hw.fs.depth_before_shader = regs.depth_shader_control.depth_before_shader;
        info.hw.fs.num_samples =
            regs.ps_input_addr.sample_coverage_ena && regs.ps_input_ena.sample_coverage_ena
                ? regs.aa_config.NumSamples()
                : 1;
        info.hw.fs.z_export_format = regs.z_export_format;
        u8 stencil_ref_export_enable = regs.depth_shader_control.stencil_op_val_export_enable |
                                       regs.depth_shader_control.stencil_test_val_export_enable;
        info.hw.fs.mrtz_mask = regs.depth_shader_control.z_export_enable |
                               (stencil_ref_export_enable << 1) |
                               (regs.depth_shader_control.mask_export_enable << 2) |
                               (regs.depth_shader_control.coverage_to_mask_enable << 3);
        const auto& cb0_blend = regs.blend_control[0];
        if (cb0_blend.enable) {
            info.hw.fs.dual_source_blending =
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_dst_factor) ||
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_src_factor);
            if (cb0_blend.separate_alpha_blend) {
                info.hw.fs.dual_source_blending |=
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_dst_factor) ||
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_src_factor);
            }
        } else {
            info.hw.fs.dual_source_blending = false;
        }
        const auto& ps_inputs = regs.ps_inputs;
        for (u32 i = 0; i < regs.num_interp; i++) {
            info.hw.fs.inputs[i] = {
                .param_index = u16(ps_inputs[i].input_offset),
                .is_default = u16(ps_inputs[i].use_default),
                .is_flat = u16(ps_inputs[i].flat_shade),
                .default_value = u16(ps_inputs[i].default_value),
            };
        }
        for (u32 i = 0; i < Shader::MaxColorBuffers; i++) {
            info.hw.fs.color_buffers[i] = graphics_key.color_buffers[i];
        }
        // Lowered user clip planes ride the same emulation path as guest-exported distances, so
        // the fragment side arms whenever the hardware vertex stage lowers them, keeping its input
        // locations in sync with the shifted vertex outputs.
        const bool lowers_user_clip_planes =
            regs.clipper_control.user_clip_plane_enable &&
            !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Geometry));
        info.hw.fs.clip_distance_emulation =
            ((regs.vs_output_control.clip_distance_enable &&
              !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Local))) ||
             lowers_user_clip_planes) &&
            profile.needs_clip_distance_emulation;
        break;
    }
    case HwStage::Compute: {
        const auto& cs_pgm = liverpool->GetCsRegs();
        info.props.num_user_data = cs_pgm.settings.num_user_regs;
        info.props.num_allocated_vgprs = cs_pgm.settings.num_vgprs * 4;
        info.props.fp_denorm_mode32 = cs_pgm.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = cs_pgm.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = cs_pgm.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = cs_pgm.settings.fp_round_mode64;
        info.props.dx10_clamp = cs_pgm.settings.dx10_clamp;
        info.hw.cs.workgroup_size = {cs_pgm.num_thread_x.full, cs_pgm.num_thread_y.full,
                                     cs_pgm.num_thread_z.full};
        info.hw.cs.tgid_enable = {cs_pgm.IsTgidEnabled(0), cs_pgm.IsTgidEnabled(1),
                                  cs_pgm.IsTgidEnabled(2)};
        info.hw.cs.shared_memory_size = cs_pgm.SharedMemSize();
        break;
    }
    default:
        break;
    }
    switch (l_stage) {
    case SwStage::Vertex:
        info.sw.vs.step_rate_0 = regs.vgt_instance_step_rate_0;
        info.sw.vs.step_rate_1 = regs.vgt_instance_step_rate_1;
        info.sw.vs.vertex_sgpr_offset = draw_indirect_params.vertex_sgpr_offset;
        info.sw.vs.instance_sgpr_offset = draw_indirect_params.instance_sgpr_offset;
        info.sw.vs.tess_emulated_primitive =
            regs.primitive_type == AmdGpu::PrimitiveType::RectList ||
            regs.primitive_type == AmdGpu::PrimitiveType::QuadList;
        break;
    case SwStage::TessellationControl: {
        info.sw.tcs.num_input_control_points = regs.ls_hs_config.hs_input_control_points;
        info.sw.tcs.num_threads = regs.ls_hs_config.hs_output_control_points;
        info.sw.tcs.tess_type = regs.tess_config.type;
        info.sw.tcs.offchip_lds_enable = regs.hs_program.settings.oc_lds_en;
        break;
    }
    case SwStage::TessellationEval: {
        info.sw.tes.tess_type = regs.tess_config.type;
        info.sw.tes.tess_topology = regs.tess_config.topology;
        info.sw.tes.tess_partitioning = regs.tess_config.partitioning;
        break;
    }
    default:
        break;
    }
    return info;
}

PipelineCache::PipelineCache(const Instance& instance_, Scheduler& scheduler_,
                             AmdGpu::Liverpool* liverpool_, u32 sparse_page_shift)
    : instance{instance_}, scheduler{scheduler_}, liverpool{liverpool_},
      desc_heap{instance, scheduler.GetWorkSemaphore(), DescriptorHeapSizes} {
    const auto& vk12_props = instance.GetVk12Properties();
    profile = Shader::Profile{
        .max_viewport_width = instance.GetMaxViewportWidth(),
        .max_viewport_height = instance.GetMaxViewportHeight(),
        .max_shared_memory_size = instance.MaxComputeSharedMemorySize(),
        .supported_spirv = SpirvVersion1_6,
        .subgroup_size = instance.SubgroupSize(),
        .sparse_page_shift = sparse_page_shift,
        .support_int8 = instance.IsShaderInt8Supported(),
        .support_int16 = instance.IsShaderInt16Supported(),
        .support_int64 = instance.IsShaderInt64Supported(),
        .support_float16 = instance.IsShaderFloat16Supported(),
        .support_float64 = instance.IsShaderFloat64Supported(),
        .supports_denorm_behavior_independence =
            vk12_props.denormBehaviorIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .supports_rounding_mode_independence =
            vk12_props.roundingModeIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .support_fp16_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat16),
        .support_fp16_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat16),
        .support_fp16_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat16),
        .support_fp32_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat32),
        .support_fp32_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat32),
        .support_fp32_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat32),
        .support_fp64_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat64),
        .support_fp64_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat64),
        .support_fp64_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat64),
        .support_fp16_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat16),
        .support_fp32_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat32),
        .support_fp64_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat64),
        .supports_image_load_store_lod = instance_.IsImageLoadStoreLodSupported(),
        .supports_native_cube_calc = instance_.IsAmdGcnShaderSupported(),
        .supports_trinary_minmax = instance_.IsAmdShaderTrinaryMinMaxSupported(),
        .supports_buffer_fp32_atomic_min_max =
            instance_.IsShaderAtomicFloatBuffer32MinMaxSupported(),
        .supports_image_fp32_atomic_min_max = instance_.IsShaderAtomicFloatImage32MinMaxSupported(),
        .supports_buffer_int64_atomics = instance_.IsBufferInt64AtomicsSupported(),
        .supports_shared_int64_atomics = instance_.IsSharedInt64AtomicsSupported(),
        .supports_workgroup_explicit_memory_layout =
            instance_.IsWorkgroupMemoryExplicitLayoutSupported(),
        .supports_amd_shader_explicit_vertex_parameter =
            instance_.IsAmdShaderExplicitVertexParameterSupported(),
        .supports_fragment_shader_barycentric = instance_.IsFragmentShaderBarycentricSupported(),
        .supports_shader_subgroup_clock = instance_.IsShaderSubgroupClockSupported(),
        .needs_manual_interpolation = instance.IsFragmentShaderBarycentricSupported() &&
                                      instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        .needs_lds_barriers = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary ||
                              instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp,
        .needs_buffer_offsets = instance.StorageMinAlignment() > 4,
        .needs_unorm_fixup = instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp,
        .needs_clip_distance_emulation = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        .supports_shader_stencil_export = instance_.IsShaderStencilExportSupported(),
    };
    const std::vector<u8> driver_cache = LoadDriverCacheFile();
    vk::PipelineCacheCreateInfo cache_info{};
    if (!driver_cache.empty()) {
        cache_info.initialDataSize = driver_cache.size();
        cache_info.pInitialData = driver_cache.data();
    }
    auto created = instance.GetDevice().createPipelineCacheUnique(cache_info);
    if (created.result != vk::Result::eSuccess && !driver_cache.empty()) {
        LOG_WARNING(Render_Vulkan, "The saved driver pipeline cache was rejected ({}), starting empty",
                    vk::to_string(created.result));
        created = instance.GetDevice().createPipelineCacheUnique({});
    } else {
        driver_cache_loaded_size = driver_cache.size();
    }
    ASSERT_MSG(created.result == vk::Result::eSuccess, "Failed to create pipeline cache: {}",
               vk::to_string(created.result));
    pipeline_cache = std::move(created.value);
    preload_native_pipelines = Diag::ReadSwitch("NHLPORT_NATIVE_PIPELINE_WARMUP",
                                                Diag::SwitchMode::On) == Diag::SwitchMode::On;

    // nhlport (CP60-18): unless NHLPORT_ASYNC_PIPELINE_WARMUP=0, load the saved pipelines on a worker
    // while the game boots; every lookup waits until it is done.
    if (Diag::ReadSwitch("NHLPORT_ASYNC_PIPELINE_WARMUP", Diag::SwitchMode::On) !=
        Diag::SwitchMode::Off) {
        defer_creates = Diag::ReadSwitch("NHLPORT_PIPELINE_PER_KEY_WAIT", Diag::SwitchMode::On) !=
                        Diag::SwitchMode::Off;
        pending_merged = false;
        preload_done.store(false, std::memory_order_relaxed);
        warmup_done.store(false, std::memory_order_relaxed);
        active_warmup.store(this, std::memory_order_release);
        warmup_thread = std::jthread{[this] {
            Common::SetCurrentThreadName("shadPS4:PipelineWarmUp");
            RunWarmUp();
            warmup_done.store(true, std::memory_order_release);
            warmup_done.notify_all();
        }};
        LOG_INFO(Render_Vulkan, "CP60-18 pipeline warm-up runs in the background{}",
                 defer_creates ? " (CP60-19: lookups wait per pipeline)" : "");
    } else {
        RunWarmUp();
    }
    if (const char* v = std::getenv("NHLPORT_DRIVER_CACHE_AUTOSAVE"); v && v[0] == '0') {
        driver_cache_autosave = false;
    }
    // nhlport (TR P2-G): consecutive-draw pipeline reuse, on unless NHLPORT_OPT_PIPE_REUSE=0.
    const char* pipe_reuse_env = std::getenv("NHLPORT_OPT_PIPE_REUSE");
    p2g_enabled = !(pipe_reuse_env && pipe_reuse_env[0] == '0');
    p2g_verify = p2g_enabled && EnvFlagOn("NHLPORT_OPT_PIPE_REUSE_VERIFY");
    if (p2g_enabled) {
        InitGraphicsReuse();
        LOG_INFO(Render_Vulkan,
                 "P2-G graphics pipeline reuse enabled ({} register bytes compared per draw{})",
                 p2g_regs_size, p2g_verify ? ", verify: full lookup on every reuse" : "");
    }
}

void PipelineCache::RunWarmUp() {
    const auto warmup_start = std::chrono::steady_clock::now();
    WarmUp();
    if (defer_creates) {
        LOG_INFO(Render_Vulkan,
                 "CP60-19 pipeline preload took {} ms: {} graphics and {} compute pipelines to "
                 "create, {} stage infos copied",
                 std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - warmup_start)
                     .count(),
                 pending_graphics_order.size(), pending_compute_order.size(),
                 info_snapshots.size());
    }
    preload_done.store(true, std::memory_order_release);
    preload_done.notify_all();
    if (defer_creates) {
        BuildPendingPipelines();
    }
    LOG_INFO(Render_Vulkan, "Pipeline warm-up took {} ms (saved driver cache: {} KB)",
             std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                   warmup_start)
                 .count(),
             driver_cache_loaded_size / 1024);
    // Everything the warm-up compiled is in the driver cache now: keep it for the next start.
    SaveDriverCacheFile();
}

void PipelineCache::WaitWarmUpSlow() {
    const auto start = std::chrono::steady_clock::now();
    warmup_done.wait(false, std::memory_order_acquire);
    LOG_INFO(Render_Vulkan, "CP60-18 waited {} ms for the background pipeline warm-up",
             std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::steady_clock::now() - start)
                 .count());
}

void PipelineCache::WaitPipelinesSlow() {
    if (!defer_creates) {
        WaitWarmUp();
        pending_merged = true;
        return;
    }
    if (!preload_done.load(std::memory_order_acquire)) {
        const auto start = std::chrono::steady_clock::now();
        preload_done.wait(false, std::memory_order_acquire);
        LOG_INFO(Render_Vulkan, "CP60-19 waited {} ms for the pipeline preload",
                 std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - start)
                     .count());
    }
    if (warmup_done.load(std::memory_order_acquire)) {
        MergePendingPipelines();
    }
}

const Shader::Info* PipelineCache::SnapshotInfo(const Shader::Info* info) {
    // Building a pipeline reads image sharps from the stage info, which the GPU thread rewrites on
    // every lookup of that program: deferred builds read a copy taken during the preload.
    if (!info || info->images.empty()) {
        return info;
    }
    const auto [it, is_new] = info_snapshots.try_emplace(info);
    if (is_new) {
        it.value() = std::make_unique<Shader::Info>(*info);
    }
    return it->second.get();
}

bool PipelineCache::ClaimAndBuild(PendingGraphics& pending, bool on_demand) {
    u8 expected = 0;
    if (!pending.state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel,
                                               std::memory_order_acquire)) {
        return false;
    }
    pending.pipeline = std::make_unique<GraphicsPipeline>(
        instance, scheduler, desc_heap, profile, pending.key, *pipeline_cache, pending.build_infos,
        pending.runtime_infos, pending.fetch_shader ? &*pending.fetch_shader : nullptr,
        pending.modules, pending.sdata, true, pending.native);
    for (u32 stage = 0; stage < MaxShaderStages; ++stage) {
        pending.pipeline->SetStageInfo(stage, pending.infos[stage]);
    }
    (on_demand ? pending_built_on_demand : pending_built_by_warmup)
        .fetch_add(1, std::memory_order_relaxed);
    pending.state.store(2, std::memory_order_release);
    pending.state.notify_all();
    return true;
}

bool PipelineCache::ClaimAndBuild(PendingCompute& pending, bool on_demand) {
    u8 expected = 0;
    if (!pending.state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel,
                                               std::memory_order_acquire)) {
        return false;
    }
    pending.pipeline = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                         *pipeline_cache, pending.key,
                                                         *pending.build_info, pending.module,
                                                         pending.sdata, true);
    pending.pipeline->SetStageInfo(static_cast<u32>(Shader::SwStage::Compute), pending.info);
    (on_demand ? pending_built_on_demand : pending_built_by_warmup)
        .fetch_add(1, std::memory_order_relaxed);
    pending.state.store(2, std::memory_order_release);
    pending.state.notify_all();
    return true;
}

template <typename Pending>
bool PipelineCache::TakePending(Pending& pending) {
    if (!ClaimAndBuild(pending, true) && pending.state.load(std::memory_order_acquire) != 2) {
        const auto start = std::chrono::steady_clock::now();
        for (u8 state = pending.state.load(std::memory_order_acquire); state != 2;
             state = pending.state.load(std::memory_order_acquire)) {
            pending.state.wait(state, std::memory_order_acquire);
        }
        pending_waits.fetch_add(1, std::memory_order_relaxed);
        pending_wait_ns.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now() - start)
                                      .count(),
                                  std::memory_order_relaxed);
    }
    return pending.pipeline != nullptr;
}

void PipelineCache::BuildPendingPipelines() {
    const size_t num_graphics = pending_graphics_order.size();
    const size_t total = num_graphics + pending_compute_order.size();
    if (total == 0) {
        return;
    }
    const auto env_u32 = [](const char* name, u32 fallback) {
        const char* v = std::getenv(name);
        return v && *v ? static_cast<u32>(std::strtoul(v, nullptr, 10)) : fallback;
    };
    const u32 throttle_ms = env_u32("NHLPORT_PIPELINE_WARMUP_THROTTLE_MS", 0);
    const u32 threads =
        throttle_ms != 0
            ? 1
            : std::clamp(env_u32("NHLPORT_PIPELINE_WARMUP_THREADS",
                                 std::thread::hardware_concurrency() / 4),
                         1u, 8u);
    const auto start = std::chrono::steady_clock::now();
    std::atomic<size_t> next{0};
    const auto work = [&] {
        while (!warmup_stop.load(std::memory_order_relaxed)) {
            const size_t index = next.fetch_add(1, std::memory_order_relaxed);
            if (index >= total) {
                return;
            }
            const bool built =
                index < num_graphics
                    ? ClaimAndBuild(*pending_graphics_order[index], false)
                    : ClaimAndBuild(*pending_compute_order[index - num_graphics], false);
            if (built && throttle_ms != 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(throttle_ms));
            }
        }
    };
    {
        std::vector<std::jthread> helpers;
        for (u32 i = 1; i < threads; ++i) {
            helpers.emplace_back([&work] {
                Common::SetCurrentThreadName("shadPS4:PipelineWarmUp");
                work();
            });
        }
        work();
    }
    u32 not_built = 0;
    const auto settle = [&not_built](auto& pending) {
        for (u8 state = pending.state.load(std::memory_order_acquire); state == 1;
             state = pending.state.load(std::memory_order_acquire)) {
            pending.state.wait(state, std::memory_order_acquire);
        }
        not_built += pending.state.load(std::memory_order_acquire) == 0;
    };
    for (auto* pending : pending_graphics_order) {
        settle(*pending);
    }
    for (auto* pending : pending_compute_order) {
        settle(*pending);
    }
    const u32 by_warmup = pending_built_by_warmup.load(std::memory_order_relaxed);
    const u32 on_demand = pending_built_on_demand.load(std::memory_order_relaxed);
    LOG_INFO(Render_Vulkan,
             "CP60-19 per-pipeline warm-up: {} pipelines in {} ms, {} created by {} warm-up "
             "threads, {} by lookups, {} not created; lookups waited {} times ({:.1f} ms); "
             "creates {} keys",
             total,
             std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::steady_clock::now() - start)
                 .count(),
             by_warmup, threads, on_demand, not_built,
             pending_waits.load(std::memory_order_relaxed),
             pending_wait_ns.load(std::memory_order_relaxed) / 1e6,
             by_warmup + on_demand + not_built == total ? "match" : "DO NOT MATCH");
}

void PipelineCache::MergePendingPipelines() {
    for (const auto& [key, pending] : pending_graphics) {
        if (pending->pipeline) {
            graphics_pipelines.try_emplace(key, std::move(pending->pipeline));
        }
    }
    for (const auto& [key, pending] : pending_native_graphics) {
        if (pending->pipeline) {
            native_pipelines.try_emplace(key, std::move(pending->pipeline));
        }
    }
    for (const auto& [key, pending] : pending_compute) {
        if (pending->pipeline) {
            compute_pipelines.try_emplace(key, std::move(pending->pipeline));
        }
    }
    pending_graphics_order.clear();
    pending_compute_order.clear();
    pending_graphics.clear();
    pending_native_graphics.clear();
    pending_compute.clear();
    info_snapshots.clear();
    pending_merged = true;
}

void PipelineCache::StopWarmUp() {
    warmup_stop.store(true, std::memory_order_relaxed);
    if (warmup_thread.joinable()) {
        warmup_thread.join();
    }
}

void StopPipelineWarmUp() {
    if (auto* cache = active_warmup.exchange(nullptr, std::memory_order_acq_rel)) {
        cache->StopWarmUp();
    }
}

PipelineCache::~PipelineCache() {
    PipelineCache* self = this;
    active_warmup.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel);
    StopWarmUp();
    if (driver_cache_saver.joinable()) {
        driver_cache_saver.join();
    }
    if (driver_cache_autosave && num_new_pipelines != driver_cache_saved_pipelines) {
        SaveDriverCacheFile();
    }
}

void PipelineCache::TickDriverCacheSave() {
    constexpr auto QuietPeriod = std::chrono::seconds{10};
    if (!warmup_done.load(std::memory_order_acquire)) {
        return;
    }
    if (!driver_cache_autosave || num_new_pipelines == driver_cache_saved_pipelines) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (num_new_pipelines != driver_cache_seen_pipelines) {
        driver_cache_seen_pipelines = num_new_pipelines;
        driver_cache_last_compile = now;
        return;
    }
    if (now - driver_cache_last_compile < QuietPeriod ||
        driver_cache_saving.load(std::memory_order_acquire)) {
        return;
    }
    if (driver_cache_saver.joinable()) {
        driver_cache_saver.join();
    }
    driver_cache_saved_pipelines = num_new_pipelines;
    driver_cache_saving.store(true, std::memory_order_release);
    driver_cache_saver = std::jthread{[this] {
        Common::SetCurrentThreadName("shadPS4:DriverCacheSave");
        SaveDriverCacheFile();
        driver_cache_saving.store(false, std::memory_order_release);
    }};
}

static std::filesystem::path DriverCacheFilePath() {
    return Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
           (std::string{Common::ElfInfo::Instance().GameSerial()} + ".vkcache");
}

std::vector<u8> PipelineCache::LoadDriverCacheFile() const {
    if (!EmulatorSettings.IsPipelineCacheEnabled()) {
        return {};
    }
    std::error_code ec;
    const auto path = DriverCacheFilePath();
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size == 0 || size > (1ull << 31)) {
        return {};
    }
    std::vector<u8> data(static_cast<size_t>(size));
    std::ifstream file{path, std::ios::binary};
    if (!file || !file.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(size))) {
        LOG_WARNING(Render_Vulkan, "Could not read the driver pipeline cache {}", path.string());
        return {};
    }
    return data;
}

void PipelineCache::SaveDriverCacheFile() {
    if (!EmulatorSettings.IsPipelineCacheEnabled()) {
        return;
    }
    const auto save_start = std::chrono::steady_clock::now();
    auto [result, data] = instance.GetDevice().getPipelineCacheData(*pipeline_cache);
    if (result != vk::Result::eSuccess || data.empty() || data.size() == driver_cache_loaded_size) {
        return; // nothing new compiled since the file was loaded
    }
    // Write a temporary file and rename it, so a crash or power loss never leaves a half-written cache.
    const auto path = DriverCacheFilePath();
    auto tmp = path;
    tmp += ".tmp";
    std::error_code ec;
    {
        std::ofstream file{tmp, std::ios::binary | std::ios::trunc};
        if (!file || !file.write(reinterpret_cast<const char*>(data.data()),
                                 static_cast<std::streamsize>(data.size()))) {
            LOG_WARNING(Render_Vulkan, "Could not write the driver pipeline cache {}", tmp.string());
            return;
        }
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        LOG_WARNING(Render_Vulkan, "Could not replace the driver pipeline cache: {}", ec.message());
        std::filesystem::remove(tmp, ec);
        return;
    }
    driver_cache_loaded_size = data.size();
    LOG_INFO(Render_Vulkan, "Saved the driver pipeline cache ({} KB, {} ms)", data.size() / 1024,
             std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::steady_clock::now() - save_start)
                 .count());
}

// nhlport (TR P2-G): every register span the full lookup reads for the VS+PS configuration:
// RefreshGraphicsKey, RefreshGraphicsStages (Vs case), BuildRuntimeInfo (Vertex/Fragment). User data
// is left out on purpose: its effect reaches the result only through the flattened user data and
// the specialization, which TryReuseGraphicsPipeline checks per stage.
void PipelineCache::InitGraphicsReuse() {
    const auto& r = Regs();
    const auto* base = reinterpret_cast<const u8*>(&r);
    const auto add = [&](const void* first, const void* last, size_t last_size) {
        const auto* b = static_cast<const u8*>(first);
        const auto* e = static_cast<const u8*>(last) + last_size;
        ASSERT(e > b);
        p2g_spans.push_back({static_cast<u32>(b - base), static_cast<u32>(e - b)});
    };
    // Program address and RSRC words (everything before the user data).
    add(&r.ps_program, &r.ps_program.user_data, 0);
    add(&r.vs_program, &r.vs_program.user_data, 0);
    add(&r.depth_render_override, &r.depth_render_override, sizeof(r.depth_render_override));
    add(&r.depth_buffer, &r.depth_buffer, sizeof(r.depth_buffer));
    add(&r.color_target_mask, &r.color_shader_mask, sizeof(r.color_shader_mask));
    // ps_inputs .. barycentric_control (vs_output_config, ps_input_ena/addr, num_interp inside).
    add(&r.ps_inputs, &r.barycentric_control, sizeof(r.barycentric_control));
    add(&r.z_export_format, &r.color_export_format, sizeof(r.color_export_format));
    add(&r.blend_control, &r.blend_control, sizeof(r.blend_control));
    // color_control, depth_shader_control, clipper_control, polygon_control, viewport_control,
    // vs_output_control.
    add(&r.color_control, &r.vs_output_control, sizeof(r.vs_output_control));
    add(&r.vgt_instance_step_rate_0, &r.vgt_instance_step_rate_1, sizeof(u32));
    add(&r.stage_enable, &r.ls_hs_config, sizeof(r.ls_hs_config));
    add(&r.aa_config, &r.aa_config, sizeof(r.aa_config));
    add(&r.color_buffers, &r.color_buffers, sizeof(r.color_buffers));
    add(&r.primitive_type, &r.primitive_type, sizeof(r.primitive_type));
    size_t total = 0;
    for (const auto& span : p2g_spans) {
        total += span.size;
    }
    p2g_regs_size = total;
    p2g_regs_scratch.resize(total);
    for (auto& memo : p2g_memos) {
        memo.regs.resize(total);
    }
    for (auto& memo : p2g_native_memos) {
        memo.regs.resize(total);
    }
}

void PipelineCache::GatherReuseRegs(const DrawIndirectParams params) {
    const auto* base = reinterpret_cast<const u8*>(&Regs());
    u8* out = p2g_regs_scratch.data();
    for (const auto& span : p2g_spans) {
        std::memcpy(out, base + span.offset, span.size);
        out += span.size;
    }
    const u64 seed = params.vertex_sgpr_offset | u64{params.instance_sgpr_offset} << 16;
    p2g_regs_hash = XXH3_64bits_withSeed(p2g_regs_scratch.data(), p2g_regs_size, seed);
}

// nhlport (CP60-03): the entry whose registers and draw parameters match the current draw. Reads
// only, so the verify path can snapshot the entry's infos before the reuse attempt mutates them.
PipelineCache::ReuseMemo* PipelineCache::FindGraphicsReuse(const DrawIndirectParams params) {
    const auto& regs = Regs();
    GatherReuseRegs(params);
    bool any_valid = false;
    if (regs.stage_enable.raw == AmdGpu::ShaderStageEnable::VgtStages::Vs) {
        for (auto& memo : Memos()) {
            if (!memo.valid) {
                continue;
            }
            any_valid = true;
            if (memo.regs_hash == p2g_regs_hash &&
                params.vertex_sgpr_offset == memo.params.vertex_sgpr_offset &&
                params.instance_sgpr_offset == memo.params.instance_sgpr_offset &&
                std::memcmp(memo.regs.data(), p2g_regs_scratch.data(), p2g_regs_size) == 0) {
                return &memo;
            }
        }
    } else {
        any_valid = std::ranges::any_of(Memos(), &ReuseMemo::valid);
    }
    ++(any_valid ? p2g_stats.miss_state : p2g_stats.miss_invalid);
    return nullptr;
}

void PipelineCache::InvalidateGraphicsReuse() {
    for (auto& memo : p2g_memos) {
        memo.valid = false;
    }
    for (auto& memo : p2g_native_memos) {
        memo.valid = false;
    }
}

// nhlport (CP60-03): the guest words a stage's specialization reads outside the flattened user
// data: the fetch shader code (up to its s_setpc) and the vertex V#s it loads.
static bool SameFetchCode(const Shader::Info& info, const u32* code,
                          std::span<const u32> words) {
    return Shader::Gcn::GetFetchShaderCode(info, info.fetch_shader_sgpr_base) == code &&
           std::memcmp(code, words.data(), words.size_bytes()) == 0;
}

static bool SameFetchInputs(const Shader::Info& info, const u32* code,
                            std::span<const u32> words,
                            std::span<const std::array<u32, 4>> vsharps,
                            const Shader::Gcn::FetchShaderData& fetch) {
    if (!SameFetchCode(info, code, words)) {
        return false;
    }
    for (size_t i = 0; i < fetch.attributes.size(); ++i) {
        const auto& attrib = fetch.attributes[i];
        const auto sharp = info.ReadUdReg<std::array<u32, 4>>(attrib.sgpr_base, attrib.dword_offset);
        if (sharp != vsharps[i]) {
            return false;
        }
    }
    return true;
}

static void RecordFetchInputs(const Shader::Info& info, const Shader::Gcn::FetchShaderData& fetch,
                              const u32*& code, std::vector<u32>& words,
                              std::vector<std::array<u32, 4>>& vsharps) {
    code = Shader::Gcn::GetFetchShaderCode(info, info.fetch_shader_sgpr_base);
    words.assign(code, code + fetch.size / sizeof(u32));
    vsharps.clear();
    for (const auto& attrib : fetch.attributes) {
        vsharps.push_back(info.ReadUdReg<std::array<u32, 4>>(attrib.sgpr_base, attrib.dword_offset));
    }
}

// nhlport (P2-G signature): whether the stage's sharps give the bits its stored specialization was
// computed from. Compares as it walks and stops at the first difference.
static bool SameSpecSignature(const Shader::Info& info, const Shader::Gcn::FetchShaderData& fetch,
                              std::span<const u32> stored) {
    const u32* next = stored.data();
    const u32* const end = next + stored.size();
    return Shader::StageSpecialization::WalkSignature(
               info, fetch, [&](u32 value) { return next != end && *next++ == value; }) &&
           next == end;
}

// nhlport (TR P2-G): returns the memo's pipeline when the full lookup would return it too, else
// nullptr. Replays the per-draw side effects the full lookup performs on cached programs (program
// base, user data span, flattened user data of the base and permutation infos).
const GraphicsPipeline* PipelineCache::TryReuseGraphicsPipeline(ReuseMemo& memo,
                                                                const DrawIndirectParams params) {
    const auto& regs = Regs();
    auto& scratch = SpecScratch();
    if (memo.scratch_owner != static_cast<const void*>(&scratch)) {
        ++p2g_stats.miss_program;
        return nullptr;
    }
    bool used_spec = false;
    bool used_sig = false;
    bool used_fetch = false;
    Shader::Backend::Bindings binding{}; // replays the full lookup's running binding counter
    for (u32 k = 0; k < memo.stages.size(); ++k) {
        auto& st = memo.stages[k];
        if (!st.active) {
            continue; // stage disabled or without a program, decided by registers compared above
        }
        const auto hw_stage = k == 0 ? HwStage::Fragment : HwStage::Vertex;
        const auto sw_stage = k == 0 ? SwStage::Fragment : SwStage::Vertex;
        // Same address (compared above); the binary header in guest memory is re-read like the
        // full lookup does, and the program cache is keyed by that hash.
        const auto stage_params =
            AmdGpu::GetParams(*regs.ProgramForStage(static_cast<u32>(hw_stage)));
        if (stage_params.hash != st.hash) {
            ++p2g_stats.miss_program;
            return nullptr;
        }
        auto& info = st.program->info;
        info.pgm_base = stage_params.Base();
        info.user_data = stage_params.user_data;
        info.RefreshFlatBuf();
        if (st.perm_info != &info) {
            st.perm_info->pgm_base = stage_params.Base();
            st.perm_info->user_data = stage_params.user_data;
            // The permutation walks the same user data as the program it was compiled from.
            if (st.perm_info->srt_info.flattened_bufsize_dw ==
                info.srt_info.flattened_bufsize_dw) {
                st.perm_info->flattened_ud_buf = info.flattened_ud_buf;
            } else {
                st.perm_info->RefreshFlatBuf();
            }
        }
        // The stage's start binding comes from the earlier stages' permutation infos (AddBindings
        // reads image mip counts from their flattened user data), so it is checked, not assumed.
        if (binding != st.start) {
            ++p2g_stats.miss_bind;
            return nullptr;
        }
        st.perm_info->AddBindings(binding);
        // Every buffer/image/sampler/fmask sharp is read from the flattened user data (plus the
        // program base, unchanged). Identical words give an identical specialization.
        // nhlport (CP60-03): with a fetch shader, also its code and vertex V#s.
        const auto& fetch = st.spec.fetch_shader_data;
        const bool has_fetch = !fetch.Empty();
        if (st.flatbuf_ok && st.flatbuf == info.flattened_ud_buf &&
            (!has_fetch ||
             SameFetchInputs(info, st.fetch_code, st.fetch_words, st.fetch_vsharps, fetch))) {
            used_fetch |= has_fetch;
            continue;
        }
        // nhlport (P2-G signature): the flattened user data usually differs only in buffer and
        // texture addresses, which the specialization never reads. With the same fetch shader
        // code, the same sharp bits give the same specialization, so the bits are compared
        // instead of computing it again.
        if (!st.spec_sig.empty() &&
            (!has_fetch || SameFetchCode(info, st.fetch_code, st.fetch_words)) &&
            SameSpecSignature(info, fetch, st.spec_sig)) {
            used_sig = true;
            continue;
        }
        // Otherwise compute the specialization exactly as GetProgram does (fetch shader parse and
        // V# reads included) and compare it with the one the capturing full lookup produced.
        auto& probe = p2g_probe[k];
        probe.Assign(info, st.spec.runtime_info, profile, st.start);
        if (!SpecIdentical(probe, st.spec)) {
            ++p2g_stats.miss_spec;
            return nullptr;
        }
        used_spec = true;
    }
    if (memo.fetch_shader && !instance.IsVertexInputDynamicState()) {
        // The key specializes on vertex formats read from the V#s (not part of the spec).
        // nhlport (CP60-03): the entry's own key; graphics_key belongs to the last full lookup.
        const auto& entry_key = memo.pipeline->GetGraphicsKey();
        const auto* vs_info = memo.infos[static_cast<u32>(SwStage::Vertex)];
        if (vs_info) {
            u32 vertex_binding = 0;
            for (const auto& attrib : memo.fetch_shader->attributes) {
                const auto& buffer = attrib.GetSharp(*vs_info);
                if (vertex_binding >= MaxVertexBufferCount ||
                    entry_key.vertex_buffer_formats[vertex_binding++] !=
                        LiverpoolToVK::SurfaceFormat(buffer.GetDataFmt(), buffer.GetNumberFmt())) {
                    ++p2g_stats.miss_vfmt;
                    return nullptr;
                }
            }
        }
    }
    ++(used_spec ? p2g_stats.reuse_spec
                 : (used_sig ? p2g_stats.reuse_sig : p2g_stats.reuse_flatbuf));
    p2g_stats.reuse_fetch += !used_spec && !used_sig && used_fetch;
    memo.last_use = ++p2g_use_clock;
    draw_indirect_params = params;
    infos = memo.infos;
    modules = memo.modules;
    fetch_shader = memo.fetch_shader;
    return memo.pipeline;
}

// nhlport (CP60-03): stores into the entry that matched the draw's registers, else into the least
// recently used one.
PipelineCache::ReuseMemo* PipelineCache::CaptureGraphicsReuse(const GraphicsPipeline* pipeline,
                                                              ReuseMemo* matched) {
    const auto& regs = Regs();
    if (regs.stage_enable.raw != AmdGpu::ShaderStageEnable::VgtStages::Vs || !SpecReuseEnabled()) {
        ++p2g_stats.no_capture;
        return nullptr;
    }
    for (u32 k = 0; k < 2; ++k) {
        const auto idx = static_cast<u32>(k == 0 ? SwStage::Fragment : SwStage::Vertex);
        if (infos[idx] && (!p2g_stage_program[idx] || p2g_stage_perm_info[idx] != infos[idx])) {
            ++p2g_stats.no_capture;
            return nullptr;
        }
    }
    auto& memo = matched ? *matched
                         : *std::ranges::min_element(Memos(), [](const auto& a, const auto& b) {
                               return (a.valid ? a.last_use : 0) < (b.valid ? b.last_use : 0);
                           });
    for (u32 k = 0; k < memo.stages.size(); ++k) {
        const auto idx = static_cast<u32>(k == 0 ? SwStage::Fragment : SwStage::Vertex);
        auto& st = memo.stages[k];
        st.active = infos[idx] != nullptr;
        if (!st.active) {
            continue;
        }
        st.program = p2g_stage_program[idx];
        st.perm_info = p2g_stage_perm_info[idx];
        st.hash = p2g_stage_hash[idx];
        st.spec = SpecScratch()[idx];
        st.start = st.spec.start;
        st.flatbuf_ok = true;
        st.flatbuf = st.program->info.flattened_ud_buf;
        if (!st.spec.fetch_shader_data.Empty()) {
            RecordFetchInputs(st.program->info, st.spec.fetch_shader_data, st.fetch_code,
                              st.fetch_words, st.fetch_vsharps);
        }
        // nhlport (P2-G signature): the program info still holds the user data the
        // specialization was just computed from. A stage without sharps keeps an empty
        // signature and is matched by the flatbuf or the specialization, as before.
        st.spec_sig.clear();
        Shader::StageSpecialization::WalkSignature(st.program->info, st.spec.fetch_shader_data,
                                                   [&](u32 value) {
                                                       st.spec_sig.push_back(value);
                                                       return true;
                                                   });
    }
    std::memcpy(memo.regs.data(), p2g_regs_scratch.data(), p2g_regs_size);
    memo.regs_hash = p2g_regs_hash;
    memo.params = draw_indirect_params;
    memo.infos = infos;
    memo.modules = modules;
    memo.fetch_shader = fetch_shader;
    memo.stage_hashes = graphics_key.stage_hashes;
    memo.pipeline = pipeline;
    memo.scratch_owner = &SpecScratch();
    memo.last_use = ++p2g_use_clock;
    memo.version = ++p2g_memo_version;
    memo.valid = true;
    return &memo;
}

void PipelineCache::ReportGraphicsReuse() {
    auto& s = p2g_stats;
    const u64 interval = p2g_verify && s.reported == 0 ? 1ull << 14 : 1ull << 20;
    if (s.lookups - s.reported < interval) {
        return;
    }
    s.reported = s.lookups;
    LOG_INFO(Render_Vulkan,
             "P2-G pipeline reuse: lookups {} reused {} (flatbuf {} of which fetch {}, sig {}, "
             "spec {}); "
             "misses invalid {} state {} program {} bind {} spec {} vfmt {}; no-capture {}; "
             "verified {} mismatches {} replay mismatches {}",
             s.lookups, s.reuses, s.reuse_flatbuf, s.reuse_fetch, s.reuse_sig, s.reuse_spec,
             s.miss_invalid,
             s.miss_state,
             s.miss_program, s.miss_bind, s.miss_spec, s.miss_vfmt, s.no_capture, s.verified,
             s.mismatches, s.replay_mismatches);
}

// nhlport (TR P2-G): with NHLPORT_OPT_PIPE_REUSE=1 a draw whose pipeline inputs match the previous
// draw's returns the previous pipeline without rebuilding the key and the stage specializations.
// NHLPORT_OPT_PIPE_REUSE_VERIFY=1 runs the full lookup on every reuse, counts differences and
// returns the full result.
const GraphicsPipeline* PipelineCache::GetGraphicsPipeline(const DrawIndirectParams params) {
    WaitPipelines();
    if (!p2g_enabled) {
        return GetGraphicsPipelineFull(params);
    }
    ++p2g_stats.lookups;
    if (p2g_flush.load(std::memory_order_relaxed) &&
        p2g_flush.exchange(false, std::memory_order_acq_rel)) {
        InvalidateGraphicsReuse();
    }
    struct ReplayedInfo {
        Shader::Info* info{};
        VAddr pgm_base{};
        std::span<const u32> user_data{};
        std::vector<u32> flatbuf{};
    };
    struct BeforeReuse {
        decltype(infos) stage_infos;
        decltype(modules) shader_modules;
        decltype(fetch_shader) fetch;
        DrawIndirectParams params;
        std::array<ReplayedInfo, 4> shaders{};
        u32 shader_count{};
    };
    const auto snapshot = [](Shader::Info& info) -> ReplayedInfo {
        return {&info, info.pgm_base, info.user_data, info.flattened_ud_buf};
    };
    ReuseMemo* matched = FindGraphicsReuse(params);
    std::optional<BeforeReuse> before;
    if (p2g_verify && matched) {
        before.emplace(BeforeReuse{infos, modules, fetch_shader, draw_indirect_params});
        for (const auto& stage : matched->stages) {
            if (stage.active) {
                before->shaders[before->shader_count++] = snapshot(stage.program->info);
                if (stage.perm_info != &stage.program->info) {
                    before->shaders[before->shader_count++] = snapshot(*stage.perm_info);
                }
            }
        }
    }
    const GraphicsPipeline* reused = matched ? TryReuseGraphicsPipeline(*matched, params) : nullptr;
    if (reused && !p2g_verify) {
        ++p2g_stats.reuses;
        ReportGraphicsReuse();
        return reused;
    }
    std::array<const Shader::Info*, MaxShaderStages> reused_infos{};
    std::array<vk::ShaderModule, MaxShaderStages> reused_modules{};
    std::array<size_t, MaxShaderStages> reused_hashes{};
    Shader::Gcn::FetchShaderData* reused_fetch{};
    DrawIndirectParams reused_params{};
    std::array<ReplayedInfo, 4> replayed{};
    if (reused) {
        ++p2g_stats.reuses;
        reused_infos = infos;
        reused_modules = modules;
        reused_hashes = matched->stage_hashes;
        reused_fetch = fetch_shader;
        reused_params = draw_indirect_params;
        for (u32 i = 0; i < before->shader_count; ++i) {
            replayed[i] = snapshot(*before->shaders[i].info);
        }
    }
    // A failed reuse can still have refreshed one or more shaders before falling back.
    if (before) {
        infos = before->stage_infos;
        modules = before->shader_modules;
        fetch_shader = before->fetch;
        draw_indirect_params = before->params;
        for (u32 i = 0; i < before->shader_count; ++i) {
            const auto& saved = before->shaders[i];
            saved.info->pgm_base = saved.pgm_base;
            saved.info->user_data = saved.user_data;
            saved.info->flattened_ud_buf.resize(saved.flatbuf.size());
            std::ranges::copy(saved.flatbuf, saved.info->flattened_ud_buf.begin());
        }
    }
    if (matched) {
        matched->valid = false;
    }
    p2g_capture_ok = true;
    p2g_stage_program.fill(nullptr);
    p2g_stage_perm_info.fill(nullptr);
    const GraphicsPipeline* pipeline =
        regs_source ? GetNativeGraphicsPipelineFull(params) : GetGraphicsPipelineFull(params);
    if (reused) {
        ++p2g_stats.verified;
        bool replay_ok = infos == reused_infos && modules == reused_modules &&
                         fetch_shader == reused_fetch &&
                         draw_indirect_params.vertex_sgpr_offset ==
                             reused_params.vertex_sgpr_offset &&
                         draw_indirect_params.instance_sgpr_offset ==
                             reused_params.instance_sgpr_offset;
        for (u32 i = 0; i < before->shader_count && replay_ok; ++i) {
            const auto& r = replayed[i];
            replay_ok = r.info->pgm_base == r.pgm_base &&
                        r.info->user_data.data() == r.user_data.data() &&
                        r.info->user_data.size() == r.user_data.size() &&
                        r.info->flattened_ud_buf == r.flatbuf;
        }
        if (!replay_ok) {
            ++p2g_stats.replay_mismatches;
            if (p2g_stats.replay_mismatches <= 16) {
                LOG_WARNING(Render_Vulkan, "P2-G verify replay mismatch #{} (infos/modules/fetch "
                                           "shader/draw params/user data differ after reuse)",
                            p2g_stats.replay_mismatches);
            }
        }
        if (pipeline != reused || graphics_key.stage_hashes != reused_hashes) {
            ++p2g_stats.mismatches;
            if (p2g_stats.mismatches <= 16) {
                LOG_WARNING(Render_Vulkan,
                            "P2-G verify mismatch #{}: pipeline {} vs reused {}, vs {:#x}/{:#x}, "
                            "fs {:#x}/{:#x}",
                            p2g_stats.mismatches, fmt::ptr(pipeline), fmt::ptr(reused),
                            graphics_key.stage_hashes[static_cast<u32>(SwStage::Vertex)],
                            reused_hashes[static_cast<u32>(SwStage::Vertex)],
                            graphics_key.stage_hashes[static_cast<u32>(SwStage::Fragment)],
                            reused_hashes[static_cast<u32>(SwStage::Fragment)]);
            }
        }
    }
    if (pipeline && p2g_capture_ok) {
        CaptureGraphicsReuse(pipeline, matched);
    } else {
        ++p2g_stats.no_capture;
    }
    ReportGraphicsReuse();
    return pipeline;
}

const AmdGpu::Regs& PipelineCache::Regs() const {
    return regs_source ? *regs_source : liverpool->regs;
}

const GraphicsPipeline* PipelineCache::GetGraphicsPipeline(const AmdGpu::Regs& regs,
                                                           const DrawIndirectParams params) {
    WaitPipelines();
    regs_source = &regs;
    if (p2g_verify) {
        const auto* verified = GetGraphicsPipeline(params);
        regs_source = nullptr;
        return verified;
    }
    const GraphicsPipeline* pipeline = nullptr;
    if (p2g_enabled) {
        ++p2g_stats.lookups;
        if (p2g_flush.load(std::memory_order_relaxed) &&
            p2g_flush.exchange(false, std::memory_order_acq_rel)) {
            InvalidateGraphicsReuse();
        }
        ReuseMemo* matched = FindGraphicsReuse(params);
        pipeline = matched ? TryReuseGraphicsPipeline(*matched, params) : nullptr;
        if (pipeline) {
            ++p2g_stats.reuses;
        } else {
            if (matched) {
                matched->valid = false;
            }
            p2g_capture_ok = true;
            p2g_stage_program.fill(nullptr);
            p2g_stage_perm_info.fill(nullptr);
            pipeline = GetNativeGraphicsPipelineFull(params);
            if (pipeline && p2g_capture_ok) {
                CaptureGraphicsReuse(pipeline, matched);
            }
        }
    } else {
        pipeline = GetNativeGraphicsPipelineFull(params);
    }
    regs_source = nullptr;
    return pipeline;
}

const GraphicsPipeline* PipelineCache::GetGraphicsPipeline(const AmdGpu::Regs& regs, u64 digest) {
    if (!p2g_enabled || p2g_verify) {
        return GetGraphicsPipeline(regs);
    }
    WaitPipelines();
    regs_source = &regs;
    ++p2g_stats.lookups;
    if (p2g_flush.load(std::memory_order_relaxed) &&
        p2g_flush.exchange(false, std::memory_order_acq_rel)) {
        InvalidateGraphicsReuse();
    }
    const DrawIndirectParams params{};
    auto& entry = p2g_digests[(digest ^ (digest >> 32)) & (DigestEntries - 1)];
    ReuseMemo* matched = nullptr;
    bool gathered = false;
    if (entry.digest == digest && entry.memo && entry.memo->valid &&
        entry.memo->version == entry.version &&
        entry.memo->params.vertex_sgpr_offset == params.vertex_sgpr_offset &&
        entry.memo->params.instance_sgpr_offset == params.instance_sgpr_offset) {
        matched = entry.memo;
        ++p2g_digest_hits;
    } else {
        matched = FindGraphicsReuse(params);
        gathered = true;
    }
    const GraphicsPipeline* pipeline = matched ? TryReuseGraphicsPipeline(*matched, params) : nullptr;
    if (pipeline) {
        ++p2g_stats.reuses;
        entry = {digest, matched, matched->version};
    } else {
        if (!gathered) {
            GatherReuseRegs(params);
        }
        if (matched) {
            matched->valid = false;
        }
        p2g_capture_ok = true;
        p2g_stage_program.fill(nullptr);
        p2g_stage_perm_info.fill(nullptr);
        pipeline = GetNativeGraphicsPipelineFull(params);
        ReuseMemo* captured =
            pipeline && p2g_capture_ok ? CaptureGraphicsReuse(pipeline, matched) : nullptr;
        entry = captured ? DigestEntry{digest, captured, captured->version} : DigestEntry{};
    }
    if ((p2g_stats.lookups & ((1u << 20) - 1)) == 0) {
        LOG_INFO(Render_Vulkan, "native pipeline digest: {} of {} lookups skipped the register read",
                 p2g_digest_hits, p2g_stats.lookups);
    }
    regs_source = nullptr;
    return pipeline;
}

const GraphicsPipeline* PipelineCache::GetNativeGraphicsPipelineFull(
    const DrawIndirectParams params) {
    draw_indirect_params = params;
    if (!RefreshGraphicsKey()) {
        return nullptr;
    }
    auto [it, is_new] = native_pipelines.try_emplace(graphics_key);
    if (is_new && !pending_merged) {
        if (const auto pending = pending_native_graphics.find(graphics_key);
            pending != pending_native_graphics.end() && TakePending(*pending->second)) {
            it.value() = std::move(pending->second->pipeline);
            return it->second.get();
        }
    }
    if (is_new) {
        const auto pipeline_hash = std::hash<GraphicsPipelineKey>{}(graphics_key);
        LOG_INFO(Render_Vulkan, "Compiling native graphics pipeline {:#x}", pipeline_hash);
        const auto compile_start = std::chrono::steady_clock::now();
        GraphicsPipeline::SerializationSupport sdata{};
        it.value() = std::make_unique<GraphicsPipeline>(
            instance, scheduler, desc_heap, profile, graphics_key, *pipeline_cache, infos,
            runtime_infos, fetch_shader, modules, sdata, false, true);
        if (preload_native_pipelines) {
            RegisterPipelineData(graphics_key, pipeline_hash, sdata, true);
        }
        Diag::NotePipelineCompile(false, pipeline_hash,
                                  std::chrono::duration<double, std::milli>(
                                      std::chrono::steady_clock::now() - compile_start)
                                      .count());
    }
    return it->second.get();
}

const GraphicsPipeline* PipelineCache::GetGraphicsPipelineFull(const DrawIndirectParams params) {
    draw_indirect_params = params;
    if (!RefreshGraphicsKey()) {
        return nullptr;
    }
    const auto [it, is_new] = graphics_pipelines.try_emplace(graphics_key);
    if (is_new && !pending_merged) {
        if (const auto pending = pending_graphics.find(graphics_key);
            pending != pending_graphics.end() && TakePending(*pending->second)) {
            it.value() = std::move(pending->second->pipeline);
            return it->second.get();
        }
    }
    if (is_new) {
        const auto pipeline_hash = std::hash<GraphicsPipelineKey>{}(graphics_key);
        LOG_INFO(Render_Vulkan, "Compiling graphics pipeline {:#x}", pipeline_hash);
        g_pipelines_compiled.fetch_add(1, std::memory_order_relaxed);

        GraphicsPipeline::SerializationSupport sdata{};
        const auto compile_start = std::chrono::steady_clock::now();
        it.value() = std::make_unique<GraphicsPipeline>(
            instance, scheduler, desc_heap, profile, graphics_key, *pipeline_cache, infos,
            runtime_infos, fetch_shader, modules, sdata, false);
        VideoCore::Perf::gpu_stall_ns.fetch_add(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
                                                                 compile_start)
                .count(),
            std::memory_order_relaxed);
        Diag::NotePipelineCompile(false, pipeline_hash,
                                  std::chrono::duration<double, std::milli>(
                                      std::chrono::steady_clock::now() - compile_start)
                                      .count());

        RegisterPipelineData(graphics_key, pipeline_hash, sdata);
        ++num_new_pipelines;

        if (EmulatorSettings.IsShaderCollect()) {
            for (auto stage = 0; stage < MaxShaderStages; ++stage) {
                if (infos[stage]) {
                    auto& m = modules[stage];
                    module_related_pipelines[m].emplace_back(graphics_key);
                }
            }
        }
    }
    return it->second.get();
}

const ComputePipeline* PipelineCache::GetComputePipeline() {
    WaitPipelines();
    if (!RefreshComputeKey()) {
        return nullptr;
    }
    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    if (is_new && !pending_merged) {
        if (const auto pending = pending_compute.find(compute_key);
            pending != pending_compute.end() && TakePending(*pending->second)) {
            it.value() = std::move(pending->second->pipeline);
            return it->second.get();
        }
    }
    if (is_new) {
        const auto pipeline_hash = std::hash<ComputePipelineKey>{}(compute_key);
        LOG_INFO(Render_Vulkan, "Compiling compute pipeline {:#x}", pipeline_hash);
        g_pipelines_compiled.fetch_add(1, std::memory_order_relaxed);

        ComputePipeline::SerializationSupport sdata{};
        const auto compile_start = std::chrono::steady_clock::now();
        it.value() = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                       *pipeline_cache, compute_key, *infos[0],
                                                       modules[0], sdata, false);
        VideoCore::Perf::gpu_stall_ns.fetch_add(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
                                                                 compile_start)
                .count(),
            std::memory_order_relaxed);
        Diag::NotePipelineCompile(true, pipeline_hash,
                                  std::chrono::duration<double, std::milli>(
                                      std::chrono::steady_clock::now() - compile_start)
                                      .count());
        RegisterPipelineData(compute_key, sdata);
        ++num_new_pipelines;

        if (EmulatorSettings.IsShaderCollect()) {
            auto& m = modules[0];
            module_related_pipelines[m].emplace_back(compute_key);
        }
    }
    return it->second.get();
}

bool PipelineCache::RefreshGraphicsKey() {
    std::memset(&graphics_key, 0, sizeof(GraphicsPipelineKey));
    const auto& regs = Regs();
    auto& key = graphics_key;

    const bool db_enabled = regs.depth_buffer.DepthValid() || regs.depth_buffer.StencilValid();

    key.z_format = regs.depth_buffer.DepthValid() ? regs.depth_buffer.z_info.format
                                                  : AmdGpu::DepthBuffer::ZFormat::Invalid;
    key.stencil_format = regs.depth_buffer.StencilValid()
                             ? regs.depth_buffer.stencil_info.format
                             : AmdGpu::DepthBuffer::StencilFormat::Invalid;
    key.depth_clamp_enable = !regs.depth_render_override.disable_viewport_clamp;
    key.depth_clip_enable = regs.clipper_control.ZclipEnable();
    key.clip_space = regs.clipper_control.clip_space;
    key.provoking_vtx_last = regs.polygon_control.provoking_vtx_last;
    key.prim_type = regs.primitive_type;
    key.polygon_mode = regs.polygon_control.PolyMode();
    key.patch_control_points =
        regs.stage_enable.hs_en ? regs.ls_hs_config.hs_input_control_points : 0;
    key.logic_op = regs.color_control.rop3;
    key.depth_samples = db_enabled ? regs.depth_buffer.NumSamples() : 1;
    key.num_samples = key.depth_samples;
    key.cb_shader_mask = regs.color_shader_mask;

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;

    // First pass to fill render target information needed by shader recompiler
    for (s32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        if (!col_buf || !regs.color_target_mask.GetMask(cb)) {
            // No attachment bound or writing to it is disabled.
            continue;
        }

        // Fill color target information
        auto& color_buffer = key.color_buffers[cb];
        color_buffer.data_format = col_buf.GetDataFmt();
        color_buffer.num_format = col_buf.GetNumberFmt();
        color_buffer.num_conversion = col_buf.GetNumberConversion();
        color_buffer.export_format = regs.color_export_format.GetFormat(cb);
        color_buffer.swizzle = col_buf.Swizzle();

        const auto& bc = regs.blend_control[cb];
        color_buffer.blend_self_scale =
            bc.enable && !col_buf.info.blend_bypass &&
            (bc.color_func == AmdGpu::BlendControl::BlendFunc::Min ||
             bc.color_func == AmdGpu::BlendControl::BlendFunc::Max) &&
            bc.color_src_factor == AmdGpu::BlendControl::BlendFactor::SrcColor &&
            bc.color_dst_factor == AmdGpu::BlendControl::BlendFactor::DstColor;
    }

    // Compile and bind shader stages
    if (!RefreshGraphicsStages()) {
        return false;
    }

    // Second pass to mask out render targets not written by shader and fill remaining info
    u8 color_samples = 0;
    bool all_color_samples_same = true;
    for (s32 cb = 0; cb < key.num_color_attachments && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (!col_buf || !target_mask) {
            continue;
        }
        if ((key.mrt_mask & (1u << cb)) == 0) {
            std::memset(&key.color_buffers[cb], 0, sizeof(Shader::PsColorBuffer));
            continue;
        }

        // Fill color blending information
        if (regs.blend_control[cb].enable && !col_buf.info.blend_bypass) {
            key.blend_controls[cb] = regs.blend_control[cb];
        }

        // Apply swizzle to target mask
        key.write_masks[cb] =
            vk::ColorComponentFlags{key.color_buffers[cb].swizzle.ApplyMask(target_mask)};

        // Fill color samples
        const u8 prev_color_samples = std::exchange(color_samples, col_buf.NumSamples());
        all_color_samples_same &= color_samples == prev_color_samples || prev_color_samples == 0;
        key.color_samples[cb] = color_samples;
        key.num_samples = std::max(key.num_samples, color_samples);
    }

    // Force all color samples to match depth samples to avoid unsupported MSAA configuration
    if (color_samples != 0) {
        const bool depth_mismatch = db_enabled && color_samples != key.depth_samples;
        if (!all_color_samples_same && !instance.IsMixedAnySamplesSupported() ||
            all_color_samples_same && depth_mismatch && !instance.IsMixedDepthSamplesSupported()) {
            key.color_samples.fill(key.depth_samples);
            key.num_samples = key.depth_samples;
        }
    }

    return true;
}

bool PipelineCache::RefreshGraphicsStages() {
    const auto& regs = Regs();
    auto& key = graphics_key;
    fetch_shader = nullptr;

    Shader::Backend::Bindings binding{};
    const auto bind_stage = [&](HwStage stage_in, SwStage stage_out) -> bool {
        const auto stage_in_idx = static_cast<u32>(stage_in);
        const auto stage_out_idx = static_cast<u32>(stage_out);
        if (!regs.stage_enable.IsStageEnabled(stage_in_idx)) {
            key.stage_hashes[stage_out_idx] = 0;
            infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto* pgm = regs.ProgramForStage(stage_in_idx);
        if (!pgm || !pgm->Address<u32*>()) {
            key.stage_hashes[stage_out_idx] = 0;
            infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto params = AmdGpu::GetParams(*pgm);
        std::tie(infos[stage_out_idx], modules[stage_out_idx], key.stage_hashes[stage_out_idx]) =
            GetProgram(stage_in, stage_out, params, binding);
        return true;
    };

    infos.fill(nullptr);
    modules.fill(nullptr);

    bind_stage(HwStage::Fragment, SwStage::Fragment);

    const auto* fs_info = infos[static_cast<u32>(SwStage::Fragment)];
    key.mrt_mask = fs_info ? fs_info->mrt_mask : 0u;
    key.num_color_attachments = std::bit_width(key.mrt_mask);

    switch (regs.stage_enable.raw) {
    case AmdGpu::ShaderStageEnable::VgtStages::EsGs:
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Vertex, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHsEsGs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::Vs:
        bind_stage(HwStage::Vertex, SwStage::Vertex);
        break;
    default:
        LOG_WARNING(Render_Vulkan, "unimplemented shader stage {}", (u32)regs.stage_enable.raw);
        return false;
    }

    const auto* vs_info = infos[static_cast<u32>(SwStage::Vertex)];
    if (vs_info && fetch_shader && !instance.IsVertexInputDynamicState()) {
        // Without vertex input dynamic state, the pipeline needs to specialize on format.
        // Stride will still be handled outside the pipeline using dynamic state.
        u32 vertex_binding = 0;
        for (const auto& attrib : fetch_shader->attributes) {
            const auto& buffer = attrib.GetSharp(*vs_info);
            ASSERT_MSG(vertex_binding < MaxVertexBufferCount,
                       "Vertex attribute binding count exceeded limit: {} >= {}", vertex_binding,
                       MaxVertexBufferCount);
            key.vertex_buffer_formats[vertex_binding++] =
                Vulkan::LiverpoolToVK::SurfaceFormat(buffer.GetDataFmt(), buffer.GetNumberFmt());
        }
    }

    return true;
}

bool PipelineCache::RefreshComputeKey() {
    Shader::Backend::Bindings binding{};
    const auto& cs_pgm = liverpool->GetCsRegs();
    const auto cs_params = AmdGpu::GetParams(cs_pgm);
    std::tie(infos[0], modules[0], compute_key.value) =
        GetProgram(HwStage::Compute, SwStage::Compute, cs_params, binding);
    return true;
}

vk::ShaderModule PipelineCache::CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                              const std::span<const u32>& code, size_t perm_idx,
                                              Shader::Backend::Bindings& binding) {
    g_shaders_compiled.fetch_add(1, std::memory_order_relaxed);
    LOG_INFO(Render_Vulkan, "Compiling {} shader {:#x} {}", info.hw_stage, info.pgm_hash,
             perm_idx != 0 ? "(permutation)" : "");
    const auto shader_compile_start = std::chrono::steady_clock::now();
    DumpShader(code, info.pgm_hash, info.hw_stage, perm_idx, "bin");

    const auto ir_program = Shader::TranslateProgram(code, pools, info, runtime_info, profile);
    auto spv = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, ir_program, binding);
    DumpShader(spv, info.pgm_hash, info.hw_stage, perm_idx, "spv");

    vk::ShaderModule module;

    auto patch = GetShaderPatch(info.pgm_hash, info.hw_stage, perm_idx, "spv");
    const bool is_patched = patch && EmulatorSettings.IsPatchShaders();
    if (is_patched) {
        LOG_INFO(Loader, "Loaded patch for {} shader {:#x}", info.hw_stage, info.pgm_hash);
        module = CompileSPV(*patch, instance.GetDevice());
    } else {
        module = CompileSPV(spv, instance.GetDevice());
    }
    Diag::NoteShaderCompile(fmt::format("{}", info.hw_stage), info.pgm_hash,
                            std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - shader_compile_start)
                                .count(),
                            perm_idx != 0);

    RegisterShaderBinary(std::move(spv), info.pgm_hash, perm_idx);

    const auto name = GetShaderName(info.hw_stage, info.pgm_hash, perm_idx);
    Vulkan::SetObjectName(instance.GetDevice(), module, name);
    if (EmulatorSettings.IsShaderCollect()) {
        DebugState.CollectShader(name, info.sw_stage, module, spv, code,
                                 patch ? *patch : std::span<const u32>{}, is_patched);
    }
    return module;
}

PipelineCache::Result PipelineCache::GetProgram(HwStage hw_stage, SwStage sw_stage,
                                                const Shader::ShaderParams& params,
                                                Shader::Backend::Bindings& binding) {
    auto runtime_info = BuildRuntimeInfo(hw_stage, sw_stage);
    auto [it_pgm, new_program] = program_cache.try_emplace(params.hash);
    if (new_program) {
        // nhlport (TR P2-G): a compile changes the program/permutation lists; drop the memo.
        p2g_capture_ok = false;
        InvalidateGraphicsReuse();
        it_pgm.value() = std::make_unique<Program>(hw_stage, sw_stage, params);
        auto& program = it_pgm.value();
        auto start = binding;
        const auto module = CompileModule(program->info, runtime_info, params.code, 0, binding);
        auto spec = Shader::StageSpecialization(program->info, runtime_info, profile, start);
        const auto perm_hash = HashCombine(params.hash, 0);

        RegisterShaderMeta(program->info, spec.fetch_shader_data, spec, perm_hash, 0);
        program->AddPermut(module, std::move(spec));
        if (auto& fetch = program->modules[0].spec.fetch_shader_data; !fetch.Empty()) {
            fetch_shader = &fetch;
        }
        return std::make_tuple(&program->info, module, perm_hash);
    }

    auto& program = it_pgm.value();
    auto& info = program->info;
    info.pgm_base = params.Base(); // Needs to be actualized for inline cbuffer address fixup
    info.user_data = params.user_data;
    info.RefreshFlatBuf();
    // nhlport (M01, on unless NHLPORT_OPT_SPEC_REUSE=0): the specialization is refilled in a
    // per-stage scratch object instead of being constructed and destroyed on every draw.
    Shader::StageSpecialization local_spec{};
    Shader::StageSpecialization& spec =
        SpecReuseEnabled() ? SpecScratch()[static_cast<u32>(sw_stage)] : local_spec;
    spec.Assign(info, runtime_info, profile, binding);

    size_t perm_idx = program->modules.size();
    u64 perm_hash = HashCombine(params.hash, perm_idx);

    vk::ShaderModule module{};

    const Shader::Info* perm_info = &info;
    const auto it = std::ranges::find(program->modules, spec, &Program::Module::spec);
    if (it == program->modules.end()) {
        // nhlport (TR P2-G): new permutation; drop the memo.
        p2g_capture_ok = false;
        InvalidateGraphicsReuse();
        auto new_info = std::make_shared<Shader::Info>(hw_stage, sw_stage, params);
        module = CompileModule(*new_info, runtime_info, params.code, perm_idx, binding);
        new_info->RefreshFlatBuf();
        if (new_info->buffers.size() != info.buffers.size() ||
            new_info->images.size() != info.images.size() ||
            new_info->samplers.size() != info.samplers.size()) {
            LOG_WARNING(Render_Vulkan,
                        "{} shader {:#x} permutation {} has its own resources (buffers {}/{}, "
                        "images {}/{}, samplers {}/{})",
                        hw_stage, params.hash, perm_idx, new_info->buffers.size(),
                        info.buffers.size(), new_info->images.size(), info.images.size(),
                        new_info->samplers.size(), info.samplers.size());
        }

        RegisterShaderMeta(*new_info, spec.fetch_shader_data, spec, perm_hash, perm_idx);
        perm_info = new_info.get();
        program->AddPermut(module, std::move(spec), std::move(new_info));
    } else {
        perm_idx = std::distance(program->modules.begin(), it);
        perm_hash = HashCombine(params.hash, perm_idx);
        auto& own = program->InfoFor(perm_idx);
        if (&own != &info) {
            own.pgm_base = params.Base();
            own.user_data = params.user_data;
            // The permutation walks the same user data as the program, which was just walked
            // above; take its buffer as TryReuseGraphicsPipeline does.
            if (own.srt_info.flattened_bufsize_dw == info.srt_info.flattened_bufsize_dw) {
                own.flattened_ud_buf = info.flattened_ud_buf;
            } else {
                own.RefreshFlatBuf();
            }
        }
        own.AddBindings(binding);
        perm_info = &own;
        module = it->module;
        // nhlport (TR P2-G): what the memo needs to replay this stage on a reuse.
        if (p2g_enabled) {
            const auto idx = static_cast<u32>(sw_stage);
            p2g_stage_program[idx] = program.get();
            p2g_stage_perm_info[idx] = &own;
            p2g_stage_hash[idx] = params.hash;
        }
    }
    if (auto& fetch = program->modules[perm_idx].spec.fetch_shader_data; !fetch.Empty()) {
        fetch_shader = &fetch;
    }
    return std::make_tuple(perm_info, module, perm_hash);
}

std::optional<vk::ShaderModule> PipelineCache::ReplaceShader(vk::ShaderModule module,
                                                             std::span<const u32> spv_code) {
    WaitWarmUp();
    std::optional<vk::ShaderModule> new_module{};
    // nhlport (TR P2-G): pipelines are erased below; the GPU thread drops its memo.
    p2g_flush.store(true, std::memory_order_release);
    for (const auto& [_, program] : program_cache) {
        for (auto& m : program->modules) {
            if (m.module == module) {
                const auto& d = instance.GetDevice();
                d.destroyShaderModule(m.module);
                m.module = CompileSPV(spv_code, d);
                new_module = m.module;
            }
        }
    }
    if (module_related_pipelines.contains(module)) {
        auto& pipeline_keys = module_related_pipelines[module];
        for (auto& key : pipeline_keys) {
            if (std::holds_alternative<GraphicsPipelineKey>(key)) {
                auto& graphics_key = std::get<GraphicsPipelineKey>(key);
                graphics_pipelines.erase(graphics_key);
            } else if (std::holds_alternative<ComputePipelineKey>(key)) {
                auto& compute_key = std::get<ComputePipelineKey>(key);
                compute_pipelines.erase(compute_key);
            }
        }
    }
    // nhlport (TR P2-G): raise it again after the erase, so a memo captured while the loop ran
    // (pointing at an erased pipeline) is dropped too.
    p2g_flush.store(true, std::memory_order_release);
    return new_module;
}

std::string PipelineCache::GetShaderName(Shader::HwStage stage, u64 hash,
                                         std::optional<size_t> perm) {
    if (perm) {
        return fmt::format("{}_{:#018x}_{}", stage, hash, *perm);
    }
    return fmt::format("{}_{:#018x}", stage, hash);
}

void PipelineCache::DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage,
                               size_t perm_idx, std::string_view ext) {
    if (!EmulatorSettings.IsDumpShaders()) {
        return;
    }

    using namespace Common::FS;
    const auto dump_dir = GetUserPath(PathType::ShaderDir) / "dumps";
    if (!std::filesystem::exists(dump_dir)) {
        std::filesystem::create_directories(dump_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto file = IOFile{dump_dir / filename, FileAccessMode::Create};
    file.WriteSpan(code);
}

std::optional<std::vector<u32>> PipelineCache::GetShaderPatch(u64 hash, Shader::HwStage stage,
                                                              size_t perm_idx,
                                                              std::string_view ext) {

    using namespace Common::FS;
    const auto patch_dir = GetUserPath(PathType::ShaderDir) / "patch";
    if (!std::filesystem::exists(patch_dir)) {
        std::filesystem::create_directories(patch_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto filepath = patch_dir / filename;
    if (!std::filesystem::exists(filepath)) {
        return {};
    }
    const auto file = IOFile{patch_dir / filename, FileAccessMode::Read};
    std::vector<u32> code(file.GetSize() / sizeof(u32));
    file.Read(code);
    return code;
}
} // namespace Vulkan

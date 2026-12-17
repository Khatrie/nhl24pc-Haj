// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <source_location>
#include <thread>
#include <vector>
#include <boost/container/small_vector.hpp>
#include <tsl/robin_map.h>

#include "common/diag_log.h"
#include "common/recursive_lock.h"
#include "common/shared_first_mutex.h"
#include "common/unique_function.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/vk_bind_queue.h"
#include "video_core/renderer_vulkan/vk_native_table.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

namespace AmdGpu {
struct Liverpool;
union Regs;
}

namespace Core {
class MemoryManager;
}

namespace Diag {
class DrawPhaseTimer;
}

namespace Vulkan {

class GraphicsPipeline;
class Runtime;
namespace HostPasses {
class DlssPass;
}
namespace NativeIr {
struct ListSnapshot;
class NativeIrRunner;
class PassTrace;
struct PassTraceWrite;
} // namespace NativeIr

class Rasterizer {
public:
    explicit Rasterizer(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                        AmdGpu::Liverpool* liverpool);
    ~Rasterizer();

    [[nodiscard]] Scheduler& GetScheduler() noexcept {
        return scheduler;
    }

    [[nodiscard]] Runtime& GetRuntime() noexcept {
        return runtime;
    }

    [[nodiscard]] VideoCore::BufferCache& GetBufferCache() noexcept {
        return buffer_cache;
    }

    [[nodiscard]] VideoCore::TextureCache& GetTextureCache() noexcept {
        return texture_cache;
    }

    void Draw(bool is_indexed, u32 index_offset = 0);
    void DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 size, u32 max_count,
                      VAddr count_address, u16 vertex_sgpr_offset, u16 instance_sgpr_offset);

    void DispatchDirect();
    void DispatchIndirect(VAddr address, u32 offset, u32 size);

    void ScopeMarker(fmt::string_view fmt, fmt::format_args args, auto&& func) {
        if (host_markers_enabled) {
            ScopeMarkerBegin(fmt::vformat(fmt, args));
            func();
            ScopeMarkerEnd();
        } else {
            func();
        }
    }

    void ScopeMarkerBegin(const std::string_view& str, bool from_guest = false);
    void ScopeMarkerEnd(bool from_guest = false);
    void ScopedMarkerInsert(const std::string_view& str, bool from_guest = false);
    void ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                 bool from_guest = false);

    void FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds);
    void CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds);
    /// nhlport: PM4 WRITE_DATA into guest memory without faulting on GPU-tracked pages.
    void InlineData(VAddr address, const void* data, u32 num_bytes);
    u32 ReadDataFromGds(u32 gsd_offset);
    bool InvalidateMemory(VAddr addr, u64 size, bool assume_locks = false);
    void InvalidateBuffersAhead(VAddr addr, u64 size, bool assume_locks);
    bool ReadMemory(VAddr addr, u64 size, bool assume_locks = false);
    void ResolvePendingReadbacks(VAddr addr, u64 size);
    bool IsMapped(VAddr addr, u64 size);
    void MapMemory(VAddr addr, u64 size);
    void RegisterMemory(VAddr addr, u64 size);
    void UnmapMemory(VAddr addr, u64 size);
    void ReleaseMemory(VAddr addr, u64 size);

    u64 Flush();
    void FlushPeriodically();
    void Finish();
    void OnSubmit();
    void EndNativePassCensusFrame(u64 flip);
    bool BeginNativePassTrace(u32 width, u32 height);
    void EndNativePassTrace();
    void NoteNativePassTraceWrite(const NativeIr::PassTraceWrite& write);
    /// nhlport: hands the SharedVectorBuffer CPU ranges published by GNM submits to the buffer
    /// cache, in command order. Command thread, before a task's first packet.
    void PublishSharedVectors();
    void OnFence();
    PipelineCache& GetPipelineCache() {
        return pipeline_cache;
    }

    /// nhlport (native IR, Stage 3): resolves a draw's resources from a register state the
    /// translator filled, with no PM4. Under LockPipelineLookup, with the lookup that gave
    /// `pipeline`.
    void ResolveNativeDraw(const GraphicsPipeline* pipeline, const AmdGpu::Regs& regs);
    /// Binds what ResolveNativeDraw resolved and the vertex inputs, and queues the buffer and
    /// texture uploads. Records nothing. False when the draw must be skipped.
    bool BindNativeDraw();
    bool BindPlannedNativeDraw(u32 packet);
    /// Records the vertex inputs and descriptors BindNativeDraw bound.
    void RecordNativeBinds(const GraphicsPipeline* pipeline);
    /// Bind stats only: hashes of the sharps the last native draw bound: all of them, T# and
    /// S#, T#.
    const std::array<u64, 3>& NativeSharpHashes() const {
        return native_sharp_hashes;
    }
    /// Bind stats only: one content hash per T# and per S# the last native draw read.
    const std::vector<u64>& NativeImageSlots() const {
        return native_image_slots;
    }
    const std::vector<u64>& NativeSamplerSlots() const {
        return native_sampler_slots;
    }
    /// Tracks a buffer the native draw reads or writes outside its descriptors.
    void NoteNativeBuffer(const VideoCore::Buffer* buffer, u64 offset, u64 size, bool is_written);
    /// Records the queued barriers when a bound resource needs one.
    void FlushNativeBarriers(CommandStream::Writer* writer);
    /// Marks the native draw's resources as accessed and clears its bindings.
    void EndNativeDraw();
    /// Runs a command list snapshot through the native IR translator, in order with the draws
    /// queued before it: on the bind thread when it runs.
    void ExecuteNativeIr(std::unique_ptr<NativeIr::ListSnapshot> snapshot);
    /// Pipeline lookups and the resource resolves that read the shader infos a lookup writes
    /// run under this, as the command thread and native lists on the bind thread both look up.
    std::unique_lock<std::mutex> LockPipelineLookup();

    template <typename Func>
    void ForEachMappedRangeInRange(VAddr addr, u64 size, Func&& func) {
        const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
        Common::RecursiveSharedLock lock{mapped_ranges_mutex};
        for (const auto& mapped_range : (mapped_ranges & range)) {
            func(mapped_range);
        }
    }

    std::thread::id GetGpuCommandProcessorThread();

    /// nhlport (CP60-10 step 4, NHLPORT_BIND_THREAD): on the command thread with the bind thread
    /// on, queues f to run on the bind thread in stream order; otherwise runs it now. A guest
    /// memory range f writes is a pending write until it ran. When the written bytes are known
    /// now, value repeats with a period of value_size over the range.
    template <typename F>
    void RunOrdered(F&& f, VAddr write_addr = 0, u64 write_size = 0, const void* value = nullptr,
                    u32 value_size = 0,
                    std::source_location site = std::source_location::current()) {
        if (OnBindPrepare()) {
            DeferOp(Common::UniqueFunction<void>{std::decay_t<F>(std::forward<F>(f))}, write_addr,
                    write_size, value, value_size, site);
        } else {
            f();
        }
    }
    /// A command-thread read of [addr, addr + size) that must see every queued write.
    void BeforePrepareRead(VAddr addr, u64 size);
    /// A wait that cannot be decided ahead (semaphores, Rewind): drains when blocked or when a
    /// queued write overlaps it.
    void BindWaitPoint(VAddr addr, u64 size, bool blocked);
    /// A wait on a guest dword (WaitRegMem, CondExec). With the bind thread on, test sees the
    /// dword as it is once every queued write ran, when all of those writing it are known here.
    /// Returns true when that value passed without a drain; otherwise drains and returns false,
    /// and the caller reads memory.
    template <typename Test>
    bool BindWaitForward(VAddr addr, Test&& test) {
        if (!OnBindPrepare()) {
            return false;
        }
        u32 value{};
        bool from_pending = false;
        if (!bind_wait_all && ForwardDword(addr, value, from_pending) && test(value)) {
            NoteForwarded(from_pending);
            if (bind_thread_check) {
                DrainBind(BindDrain::Verify);
                const u32 real = *std::bit_cast<const u32*>(addr);
                if (!test(real)) {
                    NoteForwardMismatch(addr, value, real);
                }
            }
            return true;
        }
        DrainBind(BindDrain::Wait);
        return false;
    }
    /// Lets the bind thread finish everything queued (submit end, idle, shutdown).
    void DrainBindForSubmit();
    /// The thread that owns the caches: the bind thread when it is on, else the command thread.
    bool IsOwnerThread() const;
    /// A page fault on the command thread with the bind thread on: drains it so that the fault
    /// can be handled inline. Returns whether this thread may handle the fault as the owner.
    bool ClaimFaultOwnership();

    /// nhlport: NHLPORT_DLAA=1 replaces the NHL 24 temporal AA resolve with DLAA through pass.
    void SetDlaaPass(HostPasses::DlssPass* pass) {
        dlaa_pass = pass;
    }
    [[nodiscard]] bool IsDlaaActive() const noexcept {
        return dlaa_pass != nullptr;
    }
#ifdef __linux__
    u32 GetGpuCommandProcessorThreadId();
#endif

private:
    /// nhlport (CP60-10 step 1): dynamic-state setter calls decoded
    /// from the registers, applied to the scheduler's DynamicState at bind time.
    struct DynamicStateWrites {
        std::optional<Viewports> viewports;
        std::optional<Scissors> scissors;
        std::optional<bool> depth_test_enabled;
        std::optional<bool> depth_write_enabled;
        std::optional<vk::CompareOp> depth_compare_op;
        std::optional<bool> depth_bounds_test_enabled;
        std::optional<std::array<float, 2>> depth_bounds;
        std::optional<bool> depth_bias_enabled;
        std::optional<std::array<float, 3>> depth_bias;
        std::optional<bool> stencil_test_enabled;
        std::optional<std::array<StencilOps, 2>> stencil_ops;
        std::optional<std::array<u32, 2>> stencil_references;
        std::optional<std::array<u32, 2>> stencil_write_masks;
        std::optional<std::array<u32, 2>> stencil_compare_masks;
        std::optional<bool> primitive_restart_enabled;
        std::optional<bool> rasterizer_discard_enabled;
        std::optional<vk::CullModeFlags> cull_mode;
        std::optional<vk::FrontFace> front_face;
        std::optional<std::array<float, 4>> blend_constants;
        std::optional<ColorWriteMasks> color_write_masks;
        std::optional<float> line_width;

        void SetViewports(const Viewports& value) {
            viewports = value;
        }
        void SetScissors(const Scissors& value) {
            scissors = value;
        }
        void SetDepthTestEnabled(bool value) {
            depth_test_enabled = value;
        }
        void SetDepthWriteEnabled(bool value) {
            depth_write_enabled = value;
        }
        void SetDepthCompareOp(vk::CompareOp value) {
            depth_compare_op = value;
        }
        void SetDepthBoundsTestEnabled(bool value) {
            depth_bounds_test_enabled = value;
        }
        void SetDepthBounds(float min, float max) {
            depth_bounds = {min, max};
        }
        void SetDepthBiasEnabled(bool value) {
            depth_bias_enabled = value;
        }
        void SetDepthBias(float constant, float clamp, float slope) {
            depth_bias = {constant, clamp, slope};
        }
        void SetStencilTestEnabled(bool value) {
            stencil_test_enabled = value;
        }
        void SetStencilOps(const StencilOps& front, const StencilOps& back) {
            stencil_ops = {front, back};
        }
        void SetStencilReferences(u32 front, u32 back) {
            stencil_references = {front, back};
        }
        void SetStencilWriteMasks(u32 front, u32 back) {
            stencil_write_masks = {front, back};
        }
        void SetStencilCompareMasks(u32 front, u32 back) {
            stencil_compare_masks = {front, back};
        }
        void SetPrimitiveRestartEnabled(bool value) {
            primitive_restart_enabled = value;
        }
        void SetRasterizerDiscardEnabled(bool value) {
            rasterizer_discard_enabled = value;
        }
        void SetCullMode(vk::CullModeFlags value) {
            cull_mode = value;
        }
        void SetFrontFace(vk::FrontFace value) {
            front_face = value;
        }
        void SetBlendConstants(const std::array<float, 4>& value) {
            blend_constants = value;
        }
        void SetColorWriteMasks(const ColorWriteMasks& value) {
            color_write_masks = value;
        }
        void SetLineWidth(float value) {
            line_width = value;
        }

        void Apply(DynamicState& state) const;
        bool operator==(const DynamicStateWrites&) const = default;
    };

    /// nhlport (CP60-10 step 1): what the bind side of a graphics draw takes from the registers.
    /// With NHLPORT_DRAW_PACKET the whole packet is resolved before any bind step runs.
    struct VertexPacket {
        VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
        VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
        VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
        VertexInputs<AmdGpu::Buffer> guest_buffers;
    };

    struct DrawPacket : VertexPacket {
        const GraphicsPipeline* pipeline{};
        bool is_indexed{};
        u32 num_indices{};
        u32 num_instances{};
        u32 vertex_offset{};
        u32 instance_offset{};

        vk::IndexType index_type{};
        VAddr index_address{};
        u32 index_buffer_size{};

        struct ColorTarget {
            bool bind{};
            AmdGpu::ColorBuffer col_buf{};
            VideoCore::TextureCache::ImageDesc desc{};
        };
        u32 num_color_targets{};
        std::array<ColorTarget, AmdGpu::NUM_COLOR_BUFFERS> color;

        struct DepthTarget {
            bool bind{};
            VideoCore::TextureCache::ImageDesc desc{};
            VAddr htile_address{};
            bool depth_clear{};
            bool stencil_clear{};
            bool stencil_enable{};
            bool depth_valid{};
            bool stencil_valid{};
            u32 depth_clear_value{};
            u32 stencil_clear_value{};
        } depth;

        DynamicStateWrites dynamic;
    };
    /// nhlport (CP60-10 step 2): sharps and per-draw user data of the bound stages, decoded
    /// before the bind steps so that they do not read the per-draw fields of Shader::Info.
    struct TexBindEntry;
    struct StageResources {
        boost::container::static_vector<AmdGpu::Buffer, Shader::NUM_BUFFERS> buffers;
        boost::container::static_vector<AmdGpu::Image, Shader::NUM_IMAGES> images;
        /// Bindings per image: 0 for an invalid T#, else one ImageDesc each in image_descs.
        boost::container::static_vector<u8, Shader::NUM_IMAGES> image_bindings;
        boost::container::small_vector<VideoCore::TextureCache::ImageDesc, 8> image_descs;
        boost::container::static_vector<AmdGpu::Sampler, Shader::NUM_SAMPLERS> samplers;
        std::vector<u32> flatbuf;
        /// nhlport (native bind cache): the entry these images were bound with before; when set,
        /// image_bindings come from it and image_descs are left empty.
        const TexBindEntry* tex_bind{};
        /// nhlport (native table): the T#s are bound through native_table, so image_bindings
        /// and image_descs are left empty.
        bool native_table{};
    };
    struct ResourcePacket {
        std::array<StageResources, Shader::MaxStageTypes> stages;
        Shader::PushData push_data{};
        bool clip_planes_enabled{};
        std::array<float, AmdGpu::NUM_CLIP_PLANES * 4> clip_planes{};
        AmdGpu::BorderColorBuffer ta_bc_base{};
    };
    /// nhlport (CP60-10 step 4): one unit of bind-thread work, filled in place on the command
    /// thread and executed in order on shadPS4:GpuBind.
    struct BindItem {
        enum class Kind : u8 { Draw, DrawIndirect, Dispatch, DispatchIndirect, Op };
        Kind kind{};
        DrawPacket draw;
        ResourcePacket res;
        const ComputePipeline* compute{};
        AmdGpu::ComputeProgram cs{};
        u32 index_offset{};
        VAddr address{};
        u32 offset{};
        u32 stride{};
        u32 max_count{};
        u32 size{};
        VAddr count_address{};
        Common::UniqueFunction<void> op;
        std::source_location site{};
        u64 write_seq{};
        bool check_guest{};
        std::array<std::array<u32, Shader::NUM_USER_DATA_REGS>, Shader::MaxStageTypes> user_data{};
        std::array<std::vector<u32>, Shader::MaxStageTypes> walker_out;
    };
    enum class BindDrain : u8 {
        Wait,
        Write,
        Read,
        FastPath,
        Submit,
        Handover,
        Fault,
        Verify,
        Count
    };

    bool OnBindPrepare() const {
        return bind_live && std::this_thread::get_id() == prepare_thread;
    }
    void DeferOp(Common::UniqueFunction<void>&& op, VAddr write_addr, u64 write_size,
                 const void* value = nullptr, u32 value_size = 0,
                 std::source_location site = std::source_location::current());
    bool ForwardDword(VAddr addr, u32& value, bool& from_pending);
    void NoteForwarded(bool from_pending);
    void NoteForwardMismatch(VAddr addr, u32 forwarded, u32 real);
    void UpdateBindMode();
    BindItem& AcquireBindItem(BindItem::Kind kind);
    void PublishBindItem();
    /// Publishes an acquired item that turned out to have nothing to do.
    void DiscardBindItem(BindItem& item,
                         std::source_location site = std::source_location::current());
    void DrainBind(BindDrain reason);
    template <typename F>
    void RunDrained(F&& f) {
        if (OnBindPrepare() && DeferFastPaths()) {
            DeferOp(std::forward<F>(f), 0, 0);
        } else if (OnBindPrepare()) {
            DrainBind(BindDrain::FastPath);
            const Diag::BindScope scope;
            f();
        } else {
            f();
        }
    }
    bool PendingWriteOverlaps(VAddr addr, u64 size);
    void BindThreadMain(std::stop_token stop);
    void ExecuteBindItem(BindItem& item);
    void CheckGuestReads(const BindItem& item);
    void SaveGuestReads(const Pipeline* pipeline, BindItem& item);
    void ReportBindThread();

    void BindDraw(const GraphicsPipeline* pipeline, DrawPacket& packet, bool resolve_ahead,
                  u32 index_offset, Diag::DrawPhaseTimer& phases);
    void BindDrawIndirect(const GraphicsPipeline* pipeline, DrawPacket& packet, bool resolve_ahead,
                          VAddr arg_address, u32 offset, u32 stride, u32 max_count,
                          VAddr count_address, Diag::DrawPhaseTimer& phases);
    void BindDispatchDirect(const ComputePipeline* pipeline, const AmdGpu::ComputeProgram& cs_program);
    void BindDispatchIndirect(const ComputePipeline* pipeline, VAddr address, u32 offset, u32 size);

    enum DrawPacketField : u32 {
        PacketDraw,
        PacketIndex,
        PacketVertex,
        PacketColor,
        PacketDepth,
        PacketDynamic,
        PacketResources,
        PacketFieldCount,
    };

    void ResolveResources(const Pipeline* pipeline, ResourcePacket& packet);
    void ResolveResources(const Pipeline* pipeline, ResourcePacket& packet,
                          const AmdGpu::Regs& regs, bool native = false, bool table = false);
    void ResolveImageDescs(const AmdGpu::Image& tsharp, const Shader::ImageResource& image_desc,
                           StageResources& out);
    bool SameResources(const Pipeline* pipeline, const ResourcePacket& a,
                       const ResourcePacket& b) const;

    bool DrawPacketActive() const;
    void ResolveDrawArgs(const AmdGpu::Regs& regs, DrawPacket& packet) const;
    void ResolveRenderTargets(const AmdGpu::Regs& regs, DrawPacket& packet) const;
    void ResolveVertexInputs(const GraphicsPipeline* pipeline, const AmdGpu::Regs& regs,
                             VertexPacket& packet) const;
    void BeginNativeResourceBind();
    bool BindNativeDraw(const GraphicsPipeline* pipeline, const VertexPacket& vertex);
    void HashNativeSharps(const GraphicsPipeline* pipeline);
    std::array<u64, 3> native_sharp_hashes{};
    std::vector<u64> native_image_slots;
    std::vector<u64> native_sampler_slots;
    void ResolveIndexBuffer(const AmdGpu::Regs& regs, u32 index_offset, DrawPacket& packet) const;
    void ResolveDrawPacket(const AmdGpu::Regs& regs, u32 index_offset, DrawPacket& packet) const;
    u32 DiffDrawPacket(const DrawPacket& a, const DrawPacket& b) const;
    void VerifyDrawPacket(u32 index_offset);
    const AmdGpu::ComputeProgram& ResolveDispatch(const ComputePipeline* pipeline);
    void VerifyDispatchPacket(const ComputePipeline* pipeline);

    void PrepareRenderState(const DrawPacket& packet);
    RenderState BeginRendering(const DrawPacket& packet);
    void Resolve(const AmdGpu::ColorBuffer& mrt0, const AmdGpu::ColorBuffer& mrt1,
                 AmdGpu::CbDbExtent mrt0_hint, AmdGpu::CbDbExtent mrt1_hint);
    void DepthStencilCopy(const AmdGpu::DepthBuffer& depth_buffer, AmdGpu::DepthView depth_view,
                          AmdGpu::DepthControl depth_control, VAddr htile_address,
                          AmdGpu::CbDbExtent hint);
    void DepthToColorCopy(const AmdGpu::DepthBuffer& depth_buffer, AmdGpu::DepthView depth_view,
                          AmdGpu::DepthControl depth_control, VAddr htile_address,
                          AmdGpu::CbDbExtent db_hint, const AmdGpu::ColorBuffer& col_buf,
                          AmdGpu::CbDbExtent cb_hint);
    void EliminateFastClear(const AmdGpu::ColorBuffer& col_buf, AmdGpu::CbDbExtent hint);
    /// nhlport: fast-clear value of a colour buffer, with diagnostics for targets whose CMASK a
    /// shader reads (see TextureCache::MarkMetaShaderRead).
    vk::ClearValue ColorClearValue(const AmdGpu::ColorBuffer& col_buf) const;

    void ResolveDynamicState(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline,
                             bool is_indexed, DynamicStateWrites& dynamic_state) const;
    void UpdateViewportScissorState(const AmdGpu::Regs& regs,
                                    DynamicStateWrites& dynamic_state) const;
    void UpdateDepthStencilState(const AmdGpu::Regs& regs,
                                 DynamicStateWrites& dynamic_state) const;
    void UpdatePrimitiveState(const AmdGpu::Regs& regs, bool is_indexed,
                              DynamicStateWrites& dynamic_state) const;
    void UpdateRasterizationState(const AmdGpu::Regs& regs,
                                  DynamicStateWrites& dynamic_state) const;
    void UpdateColorBlendingState(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline,
                                  DynamicStateWrites& dynamic_state) const;

    bool FilterDraw();

    void BindBuffers(const Shader::Info& stage, const StageResources& sharps,
                     Shader::Backend::Bindings& binding, Shader::PushData& push_data);
    void BindTextures(const Shader::Info& stage, const StageResources& sharps,
                      Shader::Backend::Bindings& binding);
    void BindSamplers(const Shader::Info& stage, const StageResources& sharps,
                      Shader::Backend::Bindings& binding);
    /// The layout a bound texture needs for this draw; true when it queued a barrier.
    bool TransitTexture(VideoCore::Image& image, const VideoCore::SubresourceRange& range,
                        bool is_storage);

    // nhlport (native table, 0b phase 1; NHLPORT_NATIVE_TABLE_VERIFY=1 checks it): native
    // IR draws bind their T#s and S#s from native_table. Translate* is the list step, the only
    // part that looks up the texture cache; BindNativeTextures is the draw step.
    void BindNativeTextures(const Shader::Info& stage, const StageResources& sharps,
                            Shader::Backend::Bindings& binding);
    const NativeImageSlot& TranslateNativeImage(const AmdGpu::Image& tsharp,
                                                const Shader::ImageResource& image_desc);
    bool RevalidateNativeImage(NativeImageSlot& slot);
    vk::Sampler TranslateNativeSampler(const AmdGpu::Sampler& ssharp, bool is_depth);
    VideoCore::TextureCache::ImageDesc DecodeNativeSlot(const AmdGpu::Image& tsharp,
                                                        const Shader::ImageResource& image_desc,
                                                        u32 index, u32& count);
    void VerifyNativeImage(const AmdGpu::Image& tsharp, const Shader::ImageResource& image_desc,
                           u32 index, u32 count, VideoCore::ImageId id, vk::ImageView view,
                           const VideoCore::SubresourceRange& range);
    void NoteNativeVerify(bool same, const char* what, u64 address);
    bool native_table_enabled{};
    bool native_table_verify{};
    bool native_table_active{}; ///< while a list bound through the table executes
    u64 native_table_verified{};
    u64 native_table_mismatches{};
    NativeTable native_table;
    StageResources native_scratch;

    bool BindResources(const Pipeline* pipeline, bool native_ir_draw = false);
    void TraceImageBind(const VideoCore::Image& image, vk::ImageView view, VAddr raw,
                        const Shader::Info& stage, u32 slot, u32 element, bool storage);

    void BindVertexBuffers(const VertexPacket& packet);
    void BindIndexBuffer(const DrawPacket& packet);
    /// nhlport (T1-03a): records the vertex-input state and vertex/index binds prepared by the
    /// two functions above. Called at the start of the draw tail (after the last FlushBarriers).
    void RecordPendingBinds();
    template <typename Cmd>
    void RecordPendingBinds(Cmd& cmdbuf);
    /// nhlport (T1-03): binds, descriptors, dynamic state, rendering scope, pipeline and the draw
    /// call, recorded into a vk::CommandBuffer or a CommandStream::Writer.
    template <typename Cmd, typename DrawFn>
    void RecordDrawTail(Cmd& cmd, Diag::DrawPhaseTimer& phases, const GraphicsPipeline* pipeline,
                        const RenderState& state, const DynamicStateWrites& dynamic,
                        DrawFn&& draw);

    void LogDrawTrace(const char* kind, const void* pipeline, const Shader::Info* cs_info = nullptr);
    void DumpBoundImages();
    void DumpAllBoundImages();
    void TraceGdsAfter(u64 pgm_hash);
    void DumpBuffers();
    u32 trace_clear_mask{}; ///< bit cb = colour attachment cleared, bit 8 depth, bit 9 stencil (trace)
    u32 trace_mrt_mask{};   ///< colour slots written by the current graphics pipeline (trace)
    void ResetBindings(bool is_compute);
    u64 last_dispatch_hash{}; ///< nhlport: shader hash of the dispatch being bound
    void RunDlaa(const Shader::Info& cs);
    HostPasses::DlssPass* dlaa_pass{};

    bool IsComputeMetaClear(const Pipeline* pipeline);
    bool IsComputeImageCopy(const Pipeline* pipeline);
    bool IsComputeImageClear(const Pipeline* pipeline);

private:
    friend class VideoCore::BufferCache;

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    VideoCore::PageManager page_manager;
    VideoCore::BufferCache buffer_cache;
    VideoCore::TextureCache texture_cache;
    AmdGpu::Liverpool* liverpool;
    Core::MemoryManager* memory;
    boost::icl::interval_set<VAddr> mapped_ranges;
    Common::SharedFirstMutex mapped_ranges_mutex;
    PipelineCache pipeline_cache;
    const bool host_markers_enabled;
    const bool guest_markers_enabled;
    u32 draws_since_flush{};

    struct ImageBinding {
        VideoCore::ImageId image_id;
        VideoCore::TextureCache::ImageDesc desc;
    };
    std::array<ImageBinding, Shader::NUM_IMAGES> image_bindings;

    /// nhlport (NHLPORT_OPT_TEX_INFO_MEMO): ImageInfo of recently bound T#s. ImageInfo is a pure
    /// function of the 32-byte T#, desc.is_depth and the console mode, so a byte-equal key gives
    /// the same result; no invalidation is needed.
    struct TexInfoMemo {
        std::array<u64, 4> tsharp{};
        u32 is_depth{};
        bool valid{};
        u64 info_serial{};
        VideoCore::ImageInfo info{};
    };
    static constexpr size_t TEX_INFO_MEMO_ENTRIES = 512;

    /// nhlport (native bind cache): the images and views one stage of a native draw bound for its
    /// T# and S# words. A game object draws with the same words frame after frame, so a later
    /// draw with the same words takes them from here instead of looking each image and view up.
    /// Valid while no image over a slot's requested range was registered or unregistered and
    /// each image keeps its backing.
    struct TexBindSlot {
        VideoCore::ImageId requested;
        VideoCore::ImageId image_id;
        VAddr guest_begin{};
        VAddr guest_end{};
        u64 image_uid{};
        const void* backing{};
        vk::ImageView view;
        VideoCore::SubresourceRange range;
        u8 desc_index{};
    };
    struct TexBindEntry {
        std::vector<u8> key;
        u64 generation{};
        std::vector<TexBindSlot> slots;
        boost::container::static_vector<u8, Shader::NUM_IMAGES> image_bindings;
    };
    enum class NativeBindCache : u8 { Off, On, Ab };
    NativeBindCache native_bind_cache{};
    bool native_bind_verify{};
    u64 native_bind_verified{};
    u64 native_bind_mismatches{};
    bool binding_native{};
    std::unordered_map<u64, TexBindEntry> tex_bind_entries;
    std::vector<u8> tex_bind_key;
    struct TexBindStats {
        u64 lookups{};
        u64 hits{};
        u64 stale{};
        u64 stored{};
    } tex_bind_stats;
    const TexBindEntry* FindTexBind(const Shader::Info& stage, const StageResources& sharps);
    void StoreTexBind(const Shader::Info& stage, u64 generation, u32 num_images,
                      const StageResources& sharps);
    u64 BuildTexBindKey(const Shader::Info& stage, const StageResources& sharps);
    void ResolveStageImageDescs(const Shader::Info& stage, StageResources& out);
    std::array<VideoCore::ImageId, Shader::NUM_IMAGES> tex_bind_requested;
    std::array<vk::ImageView, Shader::NUM_IMAGES> tex_bind_views;
    bool tex_info_memo_enabled{};
    std::atomic<u64> tex_info_serial{};
    std::array<ImageBinding, AmdGpu::NUM_COLOR_BUFFERS> cb_descs;
    ImageBinding db_desc;

    boost::container::static_vector<vk::DescriptorImageInfo, Shader::NUM_IMAGES> image_infos;
    boost::container::static_vector<vk::DescriptorBufferInfo, Shader::NUM_BUFFERS> buffer_infos;

    struct BoundBuffer {
        const VideoCore::Buffer* buffer;
        u64 offset;
        u32 size;
        vk::AccessFlags2 src_access;
    };
    std::vector<BoundBuffer> bound_buffers;
    std::vector<VideoCore::ImageId> bound_images;

    u32 set_write_index{};
    Pipeline::DescriptorWrites set_writes;
    Shader::PushData push_data;

    bool attachment_feedback_loop{};
    bool needs_barrier{};

    /// nhlport (T1-03a, on unless NHLPORT_T1_TAIL_BINDS=0): binds prepared before the barrier
    /// flush and recorded in the draw tail, so they can later move to a recorder thread.
    struct PendingBinds {
        bool vertex_input{};
        VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
        VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
        bool vertex_buffers{};
        bool vertex_buffers2{};
        VertexInputs<vk::Buffer> buffers;
        VertexInputs<vk::DeviceSize> offsets;
        VertexInputs<vk::DeviceSize> sizes;
        VertexInputs<vk::DeviceSize> strides;
        bool index{};
        vk::Buffer index_buffer{};
        vk::DeviceSize index_offset{};
        vk::IndexType index_type{};
    } pending_binds;
    bool defer_binds{true};

    DrawPacket draw_packet;
    DrawPacket native_packet;
    std::unique_ptr<NativeIr::NativeIrRunner> native_ir;
    std::unique_ptr<NativeIr::PassTrace> pass_trace;
    struct NativeDrawPlan;
    class NativePlanner;
    std::unique_ptr<NativePlanner> native_planner;
    NativeDrawPlan* native_draw_plan = nullptr;

    /// nhlport: the command thread copies the RC2 LocalConstants ranges of a native IR list into
    /// its own ring before queuing the list, so binding them copies nothing
    /// (NHLPORT_CONST_PRECOPY=1; off by default, building block for native table binding).
    struct ConstRange {
        u64 begin;
        u64 end;
        u64 offset; ///< of `begin` in const_ring
    };
    struct ConstTable {
        std::vector<ConstRange> ranges; ///< sorted by begin, not overlapping
        u64 ring_end{};                 ///< ring position after this list's block
        u64 bytes{};
        u64 copy_ns{};
        bool ring_full{};
    };
    std::unique_ptr<ConstTable> PrecopyConstants(const NativeIr::ListSnapshot& list);
    void RetireConstants(const ConstTable* table);
    const ConstRange* FindConstRange(u64 addr, u64 size) const;
    void NoteConstLookup(bool hit, u64 size);
    Diag::SwitchMode const_precopy_mode{};
    std::unique_ptr<VideoCore::Buffer> const_ring;
    u64 const_ring_head{};                        ///< command thread
    std::vector<std::pair<u64, u32>> const_scan;  ///< command thread
    std::atomic<u64> const_ring_tail{0};          ///< bind thread writes, command thread reads
    std::deque<std::pair<u64, u64>> const_retire; ///< bind thread: {tick, ring_end}
    const ConstTable* const_table{};              ///< bind thread, while its list executes
    struct ConstStats {
        u64 lists, ranges, bytes, copy_ns, ring_full, hits, hit_bytes, misses, miss_bytes;
    } const_stats{};
    std::atomic_bool native_plan_valid{true};
    std::mutex pipeline_lookup_mutex;
    bool draw_packet_enabled{};
    bool draw_packet_ab{};
    bool draw_packet_verify{};
    u64 draw_packet_verified{};
    std::array<u64, PacketFieldCount> draw_packet_mismatches{};
    ResourcePacket resource_packet;
    ResourcePacket resource_check;
    AmdGpu::ComputeProgram dispatch_cs{};
    const AmdGpu::ComputeProgram* bind_cs{};
    const ResourcePacket* bind_res{&resource_packet};
    u64 dispatches_verified{};
    u64 dispatch_mismatches{};

    bool bind_thread_enabled{};
    bool bind_thread_ab{};
    bool bind_thread_check{};
    bool bind_wait_all{true};
    bool bind_read_strict{true};
    bool defer_fast_paths{};
    bool defer_fast_paths_ab{};
    bool DeferFastPaths() const {
        return defer_fast_paths && (!defer_fast_paths_ab || Diag::AbArmOn());
    }
    std::atomic<bool> bind_live{false};
    std::thread::id prepare_thread{};
    std::atomic<std::thread::id> bind_thread_id{};
    struct PendingWrite {
        VAddr begin;
        VAddr end;
        u64 seq;
        u32 period;
        std::array<u8, 32> pattern;
    };
    u64 plan_lists{};
    u64 plan_list_drains{};
    u64 plan_table_drains{};
    std::vector<PendingWrite> pending_writes;
    bool PendingUploadPageWrites();
    u64 write_seq_issued{};
    std::atomic<u64> write_seq_done{0};
    std::array<u64, static_cast<size_t>(BindDrain::Count)> bind_drains{};
    u64 bind_items{};
    std::atomic<u64> bind_hazards{0};
    std::atomic<u64> bind_checked{0};
    u64 bind_forwarded{};
    u64 bind_forwarded_pending{};
    u64 bind_forward_bad{};
    std::atomic<u64> bind_ib_checked{0};
    std::atomic<u64> bind_ib_bad{0};
    u32 bind_slow_items{};
    u32 bind_stall_reporter{};
    std::atomic<s64> bind_item_start_ns{0};
    std::atomic<const char*> bind_item_file{nullptr};
    std::atomic<u32> bind_item_line{0};
    std::atomic<u8> bind_item_kind{0};
    std::unique_ptr<BindQueue<BindItem, 64>> bind_queue;
    std::jthread bind_thread;
};

} // namespace Vulkan

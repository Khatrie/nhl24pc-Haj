// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>
#include <xxhash.h>
#include "common/debug.h"
#include "common/diag_log.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "common/rdtsc.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "core/native_rc2.h"
#include "core/native_rc2_resources.h"
#include "shader_recompiler/resource.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/perf_counters.h"
#include "video_core/renderer_vulkan/host_passes/dlss_pass.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/native_ir/bridge/fork_backend.h"
#include "video_core/renderer_vulkan/native_ir/bridge/pass_trace.h"
#include "video_core/renderer_vulkan/vk_command_stream.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_hle.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

namespace {

void NoteRingCopy(u64 size) {
    auto& res = Core::NativeRc2::Resources();
    const u64 copies = res.ring_copies.fetch_add(1, std::memory_order_relaxed) + 1;
    const u64 bytes = res.ring_bytes.fetch_add(size, std::memory_order_relaxed) + size;
    if ((copies & 0xFFFFF) == 0) { // about every million binds
        LOG_INFO(Render_Vulkan,
                 "Stage 2: {} ring copies, {} MB; {} upload pages, {} resources, {} creates, {} "
                 "destroys",
                 copies, bytes >> 20, res.pages.Count(), res.table.Size(),
                 res.creates.load(std::memory_order_relaxed),
                 res.destroys.load(std::memory_order_relaxed));
    }
}

/// Stage 2: names the creator of a read-only bind of 8 MB or more (the hot buffer in
/// native/NATIVE_DRAW_PATH_PLAN.md, Q11), once per resource, at most 64 lines.
void TraceLargeBind(VAddr addr, u64 size, bool is_written) {
    constexpr u64 HotMin = 8_MB;
    if (size < HotMin || !Core::NativeRc2::Stage2Enabled()) {
        return;
    }
    static std::mutex trace_mutex;
    static std::unordered_set<u64> seen;
    const auto info = Core::NativeRc2::Resources().NamedBufferAt(addr);
    const u64 key = info ? info->object : addr;
    std::scoped_lock lock{trace_mutex};
    if (seen.size() >= 64 || !seen.insert(key).second) {
        return;
    }
    if (info) {
        LOG_INFO(Render_Vulkan,
                 "Stage 2: {} MB {} bind at {:#x} is in \"{}\" (RC2 {:#x}: gpu {:#x}, {} MB, bind "
                 "{:#x}, heap {})",
                 size >> 20, is_written ? "written" : "read-only", addr, info->name, info->object,
                 info->gpu_address, info->size >> 20, info->bind_flags, info->heap_kind);
    } else {
        LOG_INFO(Render_Vulkan,
                 "Stage 2: {} MB {} bind at {:#x} is in no RC2 buffer of 1 MB or more", size >> 20,
                 is_written ? "written" : "read-only", addr);
    }
}

} // Anonymous namespace

constexpr u64 NhlTaaResolveHash = 0xdd42a1cc;

static Shader::PushData MakeUserData(const AmdGpu::Regs& regs) {
    // TODO(roamic): Add support for multiple viewports and geometry shaders when ViewportIndex
    // is encountered and implemented in the recompiler.
    Shader::PushData push_data{};
    push_data.xoffset = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
    push_data.xscale = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
    push_data.yoffset = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
    push_data.yscale = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
    return push_data;
}

struct Rasterizer::NativeDrawPlan {
    struct Packet {
        const GraphicsPipeline* pipeline;
        ResourcePacket resources;
        VertexPacket vertex;
    };

    NativeIr::DrawPlan entries;
    std::deque<Packet> packets;
};

class Rasterizer::NativePlanner final : private NativeIr::ResourceResolver,
                                        private NativeIr::DrawPlanner {
public:
    explicit NativePlanner(Rasterizer& rasterizer_)
        : rasterizer{rasterizer_}, translator{*this, *this} {}

    std::unique_ptr<NativeDrawPlan> Plan(const NativeIr::ListSnapshot& snapshot,
                                         std::span<const u32> seed) {
        auto output = std::make_unique<NativeDrawPlan>();
        plan = output.get();
        encoder = snapshot.encoder;
        translator.SeedRegs(seed);
        translator.PlanSnapshot(snapshot, plan->entries);
        plan = nullptr;
        return output;
    }

private:
    bool ResolveColorTarget(u64 block, NativeIr::AttachmentRef& out) override {
        return NativeIr::PredictColorTarget(block, out);
    }

    bool ResolveDepthTarget(u64 block, NativeIr::AttachmentRef& out) override {
        return NativeIr::PredictDepthTarget(block, out);
    }

    bool ResolveBuffer(u64, u64, bool, NativeIr::BufferRef&) override {
        UNREACHABLE();
        return false;
    }

    NativeIr::ResourceRef ResolveResource(u64, bool) override {
        UNREACHABLE();
        return {};
    }

    u64 DescriptorPageAddress(u32 heap, u32 page) override {
        return NativeIr::ResolveDescriptorPage(encoder, heap, page);
    }

    void NoteTableRead(u64 address) override {
        // A descriptor table holds at most a few hundred 16-32 byte sharps.
        constexpr u64 TableWindow = 16_KB;
        if (rasterizer.PendingWriteOverlaps(address, TableWindow)) {
            ++rasterizer.plan_table_drains;
            rasterizer.DrainBind(BindDrain::Read);
        }
    }

    void ResolveDraw(NativeIr::DrawPlanEntry& entry, const AmdGpu::Regs& regs) override {
        const auto lock = rasterizer.LockPipelineLookup();
        const auto* pipeline = NativeIr::LookupGraphics(rasterizer, entry.key, regs);
        if (!pipeline || !pipeline->Handle()) {
            return;
        }
        entry.packet = static_cast<u32>(plan->packets.size());
        auto& packet = plan->packets.emplace_back();
        packet.pipeline = pipeline;
        rasterizer.ResolveResources(pipeline, packet.resources, regs, false);
        rasterizer.ResolveVertexInputs(pipeline, regs, packet.vertex);
        entry.info = {pipeline->Handle(), pipeline->GetLayout(), pipeline};
    }

    Rasterizer& rasterizer;
    NativeIr::IrTranslator translator;
    NativeDrawPlan* plan = nullptr;
    u64 encoder = 0;
};

Rasterizer::Rasterizer(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                       AmdGpu::Liverpool* liverpool_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, page_manager{this},
      buffer_cache{instance, scheduler, runtime, liverpool_, texture_cache, page_manager},
      texture_cache{instance, scheduler, runtime, liverpool_, buffer_cache, page_manager},
      liverpool{liverpool_}, memory{Core::Memory::Instance()},
      pipeline_cache{instance, scheduler, liverpool, buffer_cache.GetSparsePageShift()},
      host_markers_enabled{EmulatorSettings.IsVkHostMarkersEnabled()},
      guest_markers_enabled{EmulatorSettings.IsVkGuestMarkersEnabled()},
      defer_binds{[] {
          const char* v = std::getenv("NHLPORT_T1_TAIL_BINDS");
          return !(v && v[0] == '0');
      }()} {
    if (!EmulatorSettings.IsNullGPU()) {
        liverpool->BindRasterizer(this);
    }
    memory->SetRasterizer(this);

    scheduler.SetSubmitCallback([this](Vulkan::SubmitInfo& info) {
        buffer_cache.DrainGuestCopies();
        runtime.FlushBarriers();
        buffer_cache.SubmitPendingArenaBinds(info);
    });

    const_precopy_mode = Diag::ReadSwitch("NHLPORT_CONST_PRECOPY", Diag::SwitchMode::Off);
    if (const_precopy_mode != Diag::SwitchMode::Off && !EmulatorSettings.IsNullGPU()) {
        constexpr u64 ConstRingSize = 64_MB;
        const_ring = std::make_unique<VideoCore::Buffer>(
            instance, 0, ConstRingSize, VideoCore::MemoryType::Stream, "Constant pre-copy ring");
        if (const_ring->mapped_data.empty() || !const_ring->is_coherent) {
            LOG_WARNING(Render_Vulkan, "Constant pre-copy needs a coherent mapped buffer, off");
            const_ring.reset();
        } else {
            LOG_INFO(Render_Vulkan, "Constant pre-copy enabled (NHLPORT_CONST_PRECOPY=1)");
        }
    }

    // The draw log needs the full bind path.
    const char* log_bind = std::getenv("NHLPORT_LOG_BIND");
    native_table_enabled = !(log_bind && *log_bind && *log_bind != '0');
    native_table_verify = Diag::ReadSwitch("NHLPORT_NATIVE_TABLE_VERIFY") == Diag::SwitchMode::On;

    // nhlport: exact command-thread optimizations, on by default; =0 restores the old path.
    const auto opt_on = [](const char* name) {
        const char* v = std::getenv(name);
        return !(v && v[0] == '0');
    };
    if (opt_on("NHLPORT_OPT_STREAM_UNTRACKED")) {
        runtime.SetUntrackedReadBuffer(&buffer_cache.GetStreamBuffer());
        LOG_INFO(Render_Vulkan, "Stream buffer reads are not barrier-tracked "
                                "(NHLPORT_OPT_STREAM_UNTRACKED=0 disables)");
    }
    if (opt_on("NHLPORT_OPT_TEX_INFO_MEMO")) {
        tex_info_memo_enabled = true;
        LOG_INFO(Render_Vulkan, "T# image info cache enabled (NHLPORT_OPT_TEX_INFO_MEMO=0 disables)");
    }
    switch (Diag::ReadSwitch("NHLPORT_NATIVE_BIND_CACHE", Diag::SwitchMode::On)) {
    case Diag::SwitchMode::On:
        native_bind_cache = NativeBindCache::On;
        break;
    case Diag::SwitchMode::Ab:
        native_bind_cache = NativeBindCache::Ab;
        break;
    default:
        native_bind_cache = NativeBindCache::Off;
        break;
    }
    native_bind_verify = Diag::ReadSwitch("NHLPORT_NATIVE_BIND_VERIFY", Diag::SwitchMode::Off) ==
                         Diag::SwitchMode::On;
    // nhlport (CP60-10 step 1): resolve each graphics draw into a DrawPacket before binding,
    // off unless NHLPORT_DRAW_PACKET=1 (or "ab" to follow the in-run A/B arm).
    {
        const auto mode = Diag::ReadSwitch("NHLPORT_DRAW_PACKET");
        draw_packet_enabled = mode != Diag::SwitchMode::Off;
        draw_packet_ab = mode == Diag::SwitchMode::Ab;
        const char* verify_env = std::getenv("NHLPORT_DRAW_PACKET_VERIFY");
        draw_packet_verify = draw_packet_enabled && verify_env && verify_env[0] == '1';
        if (draw_packet_enabled) {
            LOG_INFO(Render_Vulkan, "CP60-10 draw packet on (verify {}, A/B arm {})",
                     draw_packet_verify ? "on" : "off", draw_packet_ab ? "on" : "off");
        }
    }
    // nhlport (CP60-11): bind work on shadPS4:GpuBind unless NHLPORT_BIND_THREAD=0 ("ab" follows
    // the in-run A/B arm). It needs the draw packet, which it turns on.
    {
        const auto mode = Diag::ReadSwitch("NHLPORT_BIND_THREAD", Diag::SwitchMode::On);
        bind_thread_enabled = mode != Diag::SwitchMode::Off;
        bind_thread_ab = mode == Diag::SwitchMode::Ab;
        if (bind_thread_enabled) {
            const auto env_is = [](const char* name, std::string_view value) {
                const char* v = std::getenv(name);
                return v && value == v;
            };
            bind_thread_check = env_is("NHLPORT_BIND_THREAD_VERIFY", "1");
            bind_wait_all = env_is("NHLPORT_BIND_THREAD_WAITS", "all");
            bind_read_strict = env_is("NHLPORT_BIND_THREAD_READS", "strict");
            const auto defer_mode = Diag::ReadSwitch("NHLPORT_BIND_DEFER_FAST_PATHS");
            defer_fast_paths = defer_mode != Diag::SwitchMode::Off;
            defer_fast_paths_ab = defer_mode == Diag::SwitchMode::Ab;
            if (defer_fast_paths) {
                LOG_INFO(Render_Vulkan, "CP60-16 fast-clear/resolve/depth copies deferred to the "
                                        "bind thread (A/B arm {})",
                         defer_fast_paths_ab ? "on" : "off");
            }
            draw_packet_enabled = true;
            draw_packet_ab = false;
            draw_packet_verify = false;
            bind_queue = std::make_unique<BindQueue<BindItem, 64>>();
            bind_thread = std::jthread([this](std::stop_token stop) { BindThreadMain(stop); });
            bind_stall_reporter = Diag::AddStallReporter([this] {
                const s64 start = bind_item_start_ns.load(std::memory_order_relaxed);
                std::string item = "none";
                if (start != 0) {
                    const s64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count();
                    const char* file = bind_item_file.load(std::memory_order_relaxed);
                    item = fmt::format("kind {} for {} ms ({}:{})",
                                       bind_item_kind.load(std::memory_order_relaxed),
                                       (now - start) / 1'000'000, file ? file : "-",
                                       bind_item_line.load(std::memory_order_relaxed));
                }
                return fmt::format("CP60-10 bind thread: live {} item {}; {}",
                                   bind_live.load(std::memory_order_relaxed), item,
                                   bind_queue->StallReport());
            });
            LOG_INFO(Render_Vulkan,
                     "CP60-10 bind thread on (A/B arm {}, verify {}, waits {}, reads {})",
                     bind_thread_ab ? "on" : "off", bind_thread_check ? "on" : "off",
                     bind_wait_all ? "all" : "forward", bind_read_strict ? "strict" : "relaxed");
        }
    }
    // nhlport (CP60-01): stream the draw tail to a recorder thread unless NHLPORT_T1_RECORDER=0.
    const char* recorder_env = std::getenv("NHLPORT_T1_RECORDER");
    const bool recorder_on = !(recorder_env && recorder_env[0] == '0');
    const char* recorder_reason =
        recorder_env && *recorder_env ? (recorder_on ? "NHLPORT_T1_RECORDER=1" : "NHLPORT_T1_RECORDER=0")
                                      : "default";
    if (recorder_on) {
        scheduler.EnableCommandStream(recorder_reason);
    } else {
        LOG_INFO(Render_Vulkan, "T1 recorder off ({})", recorder_reason);
    }
    Diag::SetSessionInfo("t1 recorder", fmt::format("{} ({})", recorder_on ? "on" : "off",
                                                    recorder_reason));
}

Rasterizer::~Rasterizer() {
    Diag::RemoveStallReporter(bind_stall_reporter);
    if (bind_thread.joinable()) {
        bind_thread.request_stop();
        bind_thread.join();
    }
}

void Rasterizer::UpdateBindMode() {
    if (!bind_thread_enabled) {
        return;
    }
    if (prepare_thread == std::thread::id{}) {
        prepare_thread = std::this_thread::get_id();
    }
    const bool live = !bind_thread_ab || Diag::AbArmOn();
    if (live == bind_live.load(std::memory_order_relaxed)) {
        return;
    }
    if (!live) {
        DrainBind(BindDrain::Handover);
    }
    scheduler.ResetStreamProducer();
    bind_live.store(live, std::memory_order_seq_cst);
}

Rasterizer::BindItem& Rasterizer::AcquireBindItem(BindItem::Kind kind) {
    auto& item = bind_queue->Acquire();
    item.kind = kind;
    item.write_seq = 0;
    item.check_guest = false;
    return item;
}

void Rasterizer::PublishBindItem() {
    bind_queue->Publish();
    ++bind_items;
    if (Diag::Enabled()) {
        Diag::C::bt_items.fetch_add(1, std::memory_order_relaxed);
        if (const u64 ns = bind_queue->TakeFullWaitNs()) {
            Diag::C::bt_full_ns.fetch_add(ns, std::memory_order_relaxed);
        }
    }
    if (bind_items % 1'000'000 == 0) {
        ReportBindThread();
    }
}

void Rasterizer::DeferOp(Common::UniqueFunction<void>&& op, VAddr write_addr, u64 write_size,
                         const void* value, u32 value_size, std::source_location site) {
    auto& item = AcquireBindItem(BindItem::Kind::Op);
    item.op = std::move(op);
    item.site = site;
    if (write_size != 0) {
        item.write_seq = ++write_seq_issued;
        const VAddr end = write_size > ~0ULL - write_addr ? ~0ULL : write_addr + write_size;
        auto& write =
            pending_writes.emplace_back(PendingWrite{write_addr, end, item.write_seq, 0, {}});
        if (value && value_size != 0 && value_size <= write.pattern.size() &&
            write_size % value_size == 0) {
            write.period = value_size;
            std::memcpy(write.pattern.data(), value, value_size);
        }
    }
    PublishBindItem();
}

void Rasterizer::DiscardBindItem(BindItem& item, std::source_location site) {
    item.kind = BindItem::Kind::Op;
    item.op = Common::UniqueFunction<void>{[] {}};
    item.site = site;
    PublishBindItem();
}

bool Rasterizer::ForwardDword(VAddr addr, u32& value, bool& from_pending) {
    std::array<u8, sizeof(u32)> bytes;
    std::memcpy(bytes.data(), std::bit_cast<const void*>(addr), bytes.size());
    if (PendingWriteOverlaps(addr, bytes.size())) {
        const VAddr end = addr + bytes.size();
        for (const auto& write : pending_writes) {
            if (write.end <= addr || end <= write.begin) {
                continue;
            }
            if (write.period == 0) {
                return false;
            }
            for (VAddr a = std::max(addr, write.begin); a < std::min(end, write.end); ++a) {
                bytes[a - addr] = write.pattern[(a - write.begin) % write.period];
            }
            from_pending = true;
        }
    }
    std::memcpy(&value, bytes.data(), bytes.size());
    return true;
}

void Rasterizer::NoteForwarded(bool from_pending) {
    ++bind_forwarded;
    bind_forwarded_pending += from_pending;
    if (Diag::Enabled()) {
        Diag::C::bt_fwd.fetch_add(1, std::memory_order_relaxed);
        if (from_pending) {
            Diag::C::bt_fwd_pending.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void Rasterizer::NoteForwardMismatch(VAddr addr, u32 forwarded, u32 real) {
    Diag::C::bt_fwd_bad.fetch_add(1, std::memory_order_relaxed);
    if (bind_forward_bad++ < 8) {
        LOG_WARNING(Render_Vulkan,
                    "CP60-10 bind thread: forwarded wait at {:#x} passed with {:#x}, memory after "
                    "the drain holds {:#x}",
                    addr, forwarded, real);
    }
}

void Rasterizer::DrainBind(BindDrain reason) {
    if (!bind_live.load(std::memory_order_relaxed) || bind_queue->Empty()) {
        pending_writes.clear();
        return;
    }
    ++bind_drains[static_cast<size_t>(reason)];
    bind_queue->Drain();
    pending_writes.clear();
    if (Diag::Enabled()) {
        Diag::C::bt_drains.fetch_add(1, std::memory_order_relaxed);
        switch (reason) {
        case BindDrain::Wait:
            Diag::C::bt_drain_wait.fetch_add(1, std::memory_order_relaxed);
            break;
        case BindDrain::Submit:
            Diag::C::bt_drain_submit.fetch_add(1, std::memory_order_relaxed);
            break;
        case BindDrain::Read:
            Diag::C::bt_drain_read.fetch_add(1, std::memory_order_relaxed);
            break;
        default:
            break;
        }
        Diag::C::bt_drain_ns.fetch_add(bind_queue->TakeDrainWaitNs(), std::memory_order_relaxed);
    }
}

bool Rasterizer::PendingUploadPageWrites() {
    if (++plan_lists % 20000 == 0) {
        LOG_INFO(Render_Vulkan, "native IR plan: {} lists, {} upload page drains, {} table drains",
                 plan_lists, plan_list_drains, plan_table_drains);
    }
    if (pending_writes.empty()) {
        return false;
    }
    const u64 done = write_seq_done.load(std::memory_order_acquire);
    const auto retired =
        std::ranges::find_if(pending_writes, [done](const auto& w) { return w.seq > done; });
    pending_writes.erase(pending_writes.begin(), retired);
    // RC2 GPU and DMA writers never touch upload pages, descriptor heap pages or shader code
    // (Q25); constants on upload pages are checked here, tables as the planner reaches them.
    const bool overlaps = std::ranges::any_of(pending_writes, [](const auto& w) {
        return Core::NativeRc2::RingBacked(w.begin, w.end - w.begin);
    });
    plan_list_drains += overlaps;
    return overlaps;
}

bool Rasterizer::PendingWriteOverlaps(VAddr addr, u64 size) {
    if (pending_writes.empty()) {
        return false;
    }
    const u64 done = write_seq_done.load(std::memory_order_acquire);
    const auto retired = std::ranges::find_if(pending_writes,
                                              [done](const auto& w) { return w.seq > done; });
    pending_writes.erase(pending_writes.begin(), retired);
    const VAddr end = size > ~0ULL - addr ? ~0ULL : addr + size;
    return std::ranges::any_of(pending_writes,
                               [&](const auto& w) { return w.begin < end && addr < w.end; });
}

void Rasterizer::BeforePrepareRead(VAddr addr, u64 size) {
    if (!OnBindPrepare()) {
        return;
    }
    if (PendingWriteOverlaps(addr, size)) {
        DrainBind(BindDrain::Read);
    }
    if (bind_thread_check) {
        const u64 hash = XXH3_64bits(std::bit_cast<const void*>(addr), size);
        DeferOp(
            [this, addr, size, hash] {
                bind_ib_checked.fetch_add(1, std::memory_order_relaxed);
                if (XXH3_64bits(std::bit_cast<const void*>(addr), size) == hash) {
                    return;
                }
                Diag::C::bt_ib_bad.fetch_add(1, std::memory_order_relaxed);
                if (bind_ib_bad.fetch_add(1, std::memory_order_relaxed) < 8) {
                    LOG_WARNING(Render_Vulkan,
                                "CP60-10 bind thread: command buffer {:#x} ({} bytes) changed "
                                "after the command thread read it",
                                addr, size);
                }
            },
            0, 0);
    }
}

void Rasterizer::BindWaitPoint(VAddr addr, u64 size, bool blocked) {
    if (!OnBindPrepare()) {
        return;
    }
    if (bind_wait_all || blocked || PendingWriteOverlaps(addr, size)) {
        DrainBind(BindDrain::Wait);
    }
}

void Rasterizer::DrainBindForSubmit() {
    if (!OnBindPrepare()) {
        return;
    }
    DrainBind(BindDrain::Submit);
    pipeline_cache.TickDriverCacheSave();
}

bool Rasterizer::IsOwnerThread() const {
    const auto self = std::this_thread::get_id();
    if (bind_live.load(std::memory_order_acquire)) {
        return self == bind_thread_id.load(std::memory_order_relaxed);
    }
    return self == liverpool->GetGpuCommandProcessorThread();
}

bool Rasterizer::ClaimFaultOwnership() {
    if (OnBindPrepare()) {
        DrainBind(BindDrain::Fault);
        return true;
    }
    return IsOwnerThread();
}

void Rasterizer::BindThreadMain(std::stop_token stop) {
    Common::SetCurrentThreadName("shadPS4:GpuBind");
    Common::PinCurrentThreadToCore(3);
    Diag::RegisterBindThread();
    bind_thread_id.store(std::this_thread::get_id(), std::memory_order_relaxed);
    Diag::bind_scope_depth = 1;
    while (BindItem* item = bind_queue->Front(stop)) {
        const bool timing = Diag::Enabled();
        const u64 begin = timing ? Common::FencedRDTSC() : 0;
        const auto start = timing ? std::chrono::steady_clock::now()
                                  : std::chrono::steady_clock::time_point{};
        const auto kind = item->kind;
        const auto site = item->site;
        if (timing) {
            const bool op = kind == BindItem::Kind::Op;
            bind_item_kind.store(static_cast<u8>(kind), std::memory_order_relaxed);
            bind_item_file.store(op ? site.file_name() : nullptr, std::memory_order_relaxed);
            bind_item_line.store(op ? site.line() : 0, std::memory_order_relaxed);
            bind_item_start_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         start.time_since_epoch())
                                         .count(),
                                     std::memory_order_relaxed);
        }
        ExecuteBindItem(*item);
        if (timing) {
            bind_item_start_ns.store(0, std::memory_order_relaxed);
            Diag::C::bt_busy_tsc.fetch_add(Common::FencedRDTSC() - begin,
                                           std::memory_order_relaxed);
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count();
            if (ms >= 250 && bind_slow_items++ < 64) {
                const bool op = kind == BindItem::Kind::Op;
                LOG_WARNING(Render_Vulkan, "CP60-10 bind thread: item kind {} took {} ms ({}:{})",
                            static_cast<int>(kind), ms, op ? site.file_name() : "-",
                            op ? site.line() : 0);
            }
        }
        bind_queue->Pop();
    }
}

void Rasterizer::ExecuteBindItem(BindItem& item) {
    using Kind = BindItem::Kind;
    if (item.kind == Kind::Op) {
        item.op();
        item.op = {};
        if (item.write_seq != 0) {
            write_seq_done.store(item.write_seq, std::memory_order_release);
        }
        return;
    }
    if (item.check_guest) {
        CheckGuestReads(item);
    }
    scheduler.PopPendingOperations();
    buffer_cache.FinalizeReadbacks();
    bind_res = &item.res;
    bind_cs = &item.cs;
    switch (item.kind) {
    case Kind::Draw: {
        Diag::DrawPhaseTimer phases;
        const bool timing = Diag::Enabled();
        const u64 begin = timing ? Common::FencedRDTSC() : 0;
        BindDraw(item.draw.pipeline, item.draw, true, item.index_offset, phases);
        if (timing) {
            Diag::C::packet_draw_tsc.fetch_add(Common::FencedRDTSC() - begin,
                                               std::memory_order_relaxed);
        }
        break;
    }
    case Kind::DrawIndirect: {
        Diag::DrawPhaseTimer phases;
        const bool timing = Diag::Enabled();
        const u64 begin = timing ? Common::FencedRDTSC() : 0;
        BindDrawIndirect(item.draw.pipeline, item.draw, true, item.address, item.offset,
                         item.stride, item.max_count, item.count_address, phases);
        if (timing) {
            Diag::C::packet_draw_tsc.fetch_add(Common::FencedRDTSC() - begin,
                                               std::memory_order_relaxed);
        }
        break;
    }
    case Kind::Dispatch:
        BindDispatchDirect(item.compute, item.cs);
        break;
    case Kind::DispatchIndirect:
        BindDispatchIndirect(item.compute, item.address, item.offset, item.size);
        break;
    case Kind::Op:
        break;
    }
    bind_res = &resource_packet;
}

void Rasterizer::SaveGuestReads(const Pipeline* pipeline, BindItem& item) {
    if (!bind_thread_check) {
        return;
    }
    u32 index = 0;
    for (const auto* stage : pipeline->GetStages()) {
        auto& out = item.walker_out[index];
        if (stage && stage->srt_info.walker_func) {
            std::ranges::copy(stage->user_data, item.user_data[index].begin());
            out.assign(stage->flattened_ud_buf.begin(), stage->flattened_ud_buf.end());
            item.check_guest = true;
        } else {
            out.clear();
        }
        ++index;
    }
}

void Rasterizer::CheckGuestReads(const BindItem& item) {
    static thread_local std::vector<u32> flat;
    const Pipeline* pipeline = item.kind == BindItem::Kind::Dispatch ||
                                       item.kind == BindItem::Kind::DispatchIndirect
                                   ? static_cast<const Pipeline*>(item.compute)
                                   : item.draw.pipeline;
    u32 index = 0;
    for (const auto* stage : pipeline->GetStages()) {
        const auto& expected = item.walker_out[index];
        const auto& user_data = item.user_data[index++];
        if (!stage || expected.empty()) {
            continue;
        }
        flat.assign(expected.size(), 0);
        stage->srt_info.walker_func(user_data.data(), flat.data());
        bind_checked.fetch_add(1, std::memory_order_relaxed);
        if (!std::equal(flat.begin() + Shader::NUM_USER_DATA_REGS, flat.end(),
                        expected.begin() + Shader::NUM_USER_DATA_REGS)) {
            Diag::C::bt_hazards.fetch_add(1, std::memory_order_relaxed);
            if (bind_hazards.fetch_add(1, std::memory_order_relaxed) < 8) {
                LOG_WARNING(Render_Vulkan,
                            "CP60-10 bind thread: guest data read by the prepare side changed "
                            "before bind (shader {:#x})",
                            stage->pgm_hash);
            }
        }
    }
}

void Rasterizer::ReportBindThread() {
    LOG_INFO(
        Render_Vulkan,
        "CP60-10 bind thread: {} items; drains wait {} write {} read {} fast path {} submit {} "
        "handover {} fault {} verify {}; waits forwarded {} (from pending writes {}, mismatches "
        "{}); guest re-reads {} changed {}; command buffer re-reads {} changed {}",
        bind_items, bind_drains[0], bind_drains[1], bind_drains[2], bind_drains[3], bind_drains[4],
        bind_drains[5], bind_drains[6], bind_drains[7], bind_forwarded, bind_forwarded_pending,
        bind_forward_bad, bind_checked.load(std::memory_order_relaxed),
        bind_hazards.load(std::memory_order_relaxed),
        bind_ib_checked.load(std::memory_order_relaxed),
        bind_ib_bad.load(std::memory_order_relaxed));
}

bool Rasterizer::FilterDraw() {
    const auto& regs = liverpool->regs;
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::EliminateFastClear) {
        // Clears the render target if FCE is launched before any draws
        RunDrained([this, col_buf = regs.color_buffers[0], hint = liverpool->last_cb_extent[0]] {
            EliminateFastClear(col_buf, hint);
        });
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::FmaskDecompress) {
        // TODO: check for a valid MRT1 to promote the draw to the resolve pass.
        LOG_TRACE(Render_Vulkan, "FMask decompression pass skipped");
        ScopedMarkerInsert("FmaskDecompress");
        RunDrained([this, col_buf = regs.color_buffers[0], hint = liverpool->last_cb_extent[0]] {
            EliminateFastClear(col_buf, hint);
        });
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Resolve) {
        LOG_TRACE(Render_Vulkan, "Resolve pass");
        RunDrained([this, mrt0 = regs.color_buffers[0], mrt1 = regs.color_buffers[1],
                    mrt0_hint = liverpool->last_cb_extent[0],
                    mrt1_hint = liverpool->last_cb_extent[1]] {
            Resolve(mrt0, mrt1, mrt0_hint, mrt1_hint);
        });
        return false;
    }
    if (regs.primitive_type == AmdGpu::PrimitiveType::None) {
        LOG_TRACE(Render_Vulkan, "Primitive type 'None' skipped");
        ScopedMarkerInsert("PrimitiveTypeNone");
        return false;
    }

    const bool cb_disabled =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    const auto depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const auto stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    if (cb_disabled && (depth_copy || stencil_copy)) {
        // Games may disable color buffer and enable force depth/stencil dirty and valid to
        // do a copy from one depth-stencil surface to another, without a pixel shader.
        // We need to detect this case and perform the copy, otherwise it will have no effect.
        LOG_TRACE(Render_Vulkan, "Performing depth-stencil override copy");
        RunDrained([this, depth_buffer = regs.depth_buffer, depth_view = regs.depth_view,
                    depth_control = regs.depth_control,
                    htile_address = regs.depth_htile_data_base.GetAddress(),
                    hint = liverpool->last_db_extent] {
            DepthStencilCopy(depth_buffer, depth_view, depth_control, htile_address, hint);
        });
        return false;
    }
    if (!cb_disabled && regs.depth_render_control.depth_copy && regs.depth_buffer.DepthValid() &&
        regs.color_buffers[0]) {
        LOG_TRACE(Render_Vulkan, "Performing depth to color copy");
        RunDrained([this, depth_buffer = regs.depth_buffer, depth_view = regs.depth_view,
                    depth_control = regs.depth_control,
                    htile_address = regs.depth_htile_data_base.GetAddress(),
                    db_hint = liverpool->last_db_extent, col_buf = regs.color_buffers[0],
                    cb_hint = liverpool->last_cb_extent[0]] {
            DepthToColorCopy(depth_buffer, depth_view, depth_control, htile_address, db_hint,
                             col_buf, cb_hint);
        });
        return false;
    }

    return true;
}

static std::pair<u32, u32> GetDrawOffsets(const AmdGpu::Regs& regs, const Shader::Info& info,
                                          const Shader::Gcn::FetchShaderData& fetch_shader) {
    u32 vertex_offset = regs.index_offset;
    u32 instance_offset = 0;
    if (!fetch_shader.Empty()) {
        if (vertex_offset == 0 && fetch_shader.vertex_offset_sgpr != -1) {
            vertex_offset = info.user_data[fetch_shader.vertex_offset_sgpr];
        }
        if (fetch_shader.instance_offset_sgpr != -1) {
            instance_offset = info.user_data[fetch_shader.instance_offset_sgpr];
        }
    }
    return {vertex_offset, instance_offset};
}

bool Rasterizer::DrawPacketActive() const {
    return draw_packet_enabled && (!draw_packet_ab || Diag::AbArmOn());
}

void Rasterizer::ResolveDrawArgs(const AmdGpu::Regs& regs, DrawPacket& packet) const {
    const auto& vs_info = packet.pipeline->GetStage(Shader::SwStage::Vertex);
    const auto& fetch_shader = packet.pipeline->GetFetchShader();
    std::tie(packet.vertex_offset, packet.instance_offset) =
        GetDrawOffsets(regs, vs_info, fetch_shader);
    packet.num_indices = regs.num_indices;
    packet.num_instances = regs.num_instances.NumInstances();
}

void Rasterizer::ResolveRenderTargets(const AmdGpu::Regs& regs, DrawPacket& packet) const {
    const auto& key = packet.pipeline->GetGraphicsKey();
    if (regs.color_control.degamma_enable) {
        LOG_WARNING(Render_Vulkan, "Color buffers require gamma correction");
    }

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    packet.num_color_targets = std::bit_width(key.mrt_mask);
    for (u32 cb = 0; cb < packet.num_color_targets; ++cb) {
        auto& target = packet.color[cb];
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        target.bind =
            !skip_cb_binding && col_buf && target_mask && (key.mrt_mask & (1 << cb)) != 0;
        if (!target.bind) {
            continue;
        }
        target.col_buf = col_buf;
        std::construct_at(&target.desc, col_buf, liverpool->last_cb_extent[cb]);
    }

    auto& depth = packet.depth;
    depth.bind = (regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
                 (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid());
    if (!depth.bind) {
        return;
    }
    depth.htile_address = regs.depth_htile_data_base.GetAddress();
    std::construct_at(&depth.desc, regs.depth_buffer, regs.depth_view, regs.depth_control,
                      depth.htile_address, liverpool->last_db_extent);
    depth.depth_clear = regs.depth_render_control.depth_clear_enable &&
                        regs.depth_control.depth_enable && regs.depth_control.depth_write_enable;
    depth.stencil_clear = regs.depth_render_control.stencil_clear_enable;
    depth.stencil_enable = regs.depth_control.stencil_enable;
    depth.depth_valid = regs.depth_buffer.DepthValid();
    depth.stencil_valid = regs.depth_buffer.StencilValid();
    depth.depth_clear_value = std::bit_cast<u32>(regs.depth_clear);
    depth.stencil_clear_value = regs.stencil_clear;
}

void Rasterizer::ResolveVertexInputs(const GraphicsPipeline* pipeline, const AmdGpu::Regs& regs,
                                     VertexPacket& packet) const {
    packet.attributes.clear();
    packet.bindings.clear();
    packet.divisors.clear();
    packet.guest_buffers.clear();
    pipeline->GetVertexInputs(packet.attributes, packet.bindings, packet.divisors,
                              packet.guest_buffers, regs.vgt_instance_step_rate_0,
                              regs.vgt_instance_step_rate_1);
}

void Rasterizer::ResolveIndexBuffer(const AmdGpu::Regs& regs, u32 index_offset,
                                    DrawPacket& packet) const {
    const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
    packet.index_type = is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    packet.index_address = regs.index_base_address.Address<VAddr>() + index_offset * index_size;
    packet.index_buffer_size = regs.num_indices * index_size;
}

void Rasterizer::ResolveDrawPacket(const AmdGpu::Regs& regs, u32 index_offset,
                                   DrawPacket& packet) const {
    ResolveRenderTargets(regs, packet);
    ResolveVertexInputs(packet.pipeline, regs, packet);
    if (packet.is_indexed) {
        ResolveIndexBuffer(regs, index_offset, packet);
    }
    packet.dynamic = {};
    ResolveDynamicState(regs, packet.pipeline, packet.is_indexed, packet.dynamic);
    ResolveDrawArgs(regs, packet);
}

static bool SameImageDesc(const VideoCore::TextureCache::ImageDesc& a,
                          const VideoCore::TextureCache::ImageDesc& b) {
    const auto& x = a.info;
    const auto& y = b.info;
    return a.type == b.type && a.view_info == b.view_info && x.guest_address == y.guest_address &&
           x.guest_size == y.guest_size && x.pixel_format == y.pixel_format && x.type == y.type &&
           x.resources == y.resources && x.size == y.size && x.num_samples == y.num_samples &&
           x.pitch == y.pitch && x.tile_mode == y.tile_mode &&
           x.meta_info.cmask_addr == y.meta_info.cmask_addr &&
           x.meta_info.fmask_addr == y.meta_info.fmask_addr &&
           x.meta_info.htile_addr == y.meta_info.htile_addr && x.stencil_addr == y.stencil_addr;
}

u32 Rasterizer::DiffDrawPacket(const DrawPacket& a, const DrawPacket& b) const {
    u32 diff = 0;
    const auto mark = [&](DrawPacketField field, bool same) {
        diff |= same ? 0u : 1u << field;
    };
    mark(PacketDraw, a.num_indices == b.num_indices && a.num_instances == b.num_instances &&
                         a.vertex_offset == b.vertex_offset &&
                         a.instance_offset == b.instance_offset);
    mark(PacketIndex, !a.is_indexed ||
                          (a.index_type == b.index_type && a.index_address == b.index_address &&
                           a.index_buffer_size == b.index_buffer_size));
    mark(PacketVertex, a.attributes == b.attributes && a.bindings == b.bindings &&
                           a.divisors == b.divisors && a.guest_buffers == b.guest_buffers);
    bool same_color = a.num_color_targets == b.num_color_targets;
    for (u32 cb = 0; same_color && cb < a.num_color_targets; ++cb) {
        const auto& x = a.color[cb];
        const auto& y = b.color[cb];
        same_color = x.bind == y.bind &&
                     (!x.bind || (std::memcmp(&x.col_buf, &y.col_buf, sizeof(x.col_buf)) == 0 &&
                                  SameImageDesc(x.desc, y.desc)));
    }
    mark(PacketColor, same_color);
    const auto& x = a.depth;
    const auto& y = b.depth;
    mark(PacketDepth,
         x.bind == y.bind &&
             (!x.bind ||
              (SameImageDesc(x.desc, y.desc) && x.htile_address == y.htile_address &&
               x.depth_clear == y.depth_clear && x.stencil_clear == y.stencil_clear &&
               x.stencil_enable == y.stencil_enable && x.depth_valid == y.depth_valid &&
               x.stencil_valid == y.stencil_valid && x.depth_clear_value == y.depth_clear_value &&
               x.stencil_clear_value == y.stencil_clear_value)));
    mark(PacketDynamic, a.dynamic == b.dynamic);
    return diff;
}

// nhlport (CP60-10 step 1): NHLPORT_DRAW_PACKET_VERIFY=1 resolves the packet again from the
// registers after the bind steps and compares it with the one the bind steps used.
void Rasterizer::VerifyDrawPacket(u32 index_offset) {
    static constexpr std::array<const char*, PacketFieldCount> FieldNames = {
        "draw", "index", "vertex", "color", "depth", "dynamic", "resources",
    };
    DrawPacket check;
    check.pipeline = draw_packet.pipeline;
    check.is_indexed = draw_packet.is_indexed;
    ResolveDrawPacket(liverpool->regs, index_offset, check);
    auto& resources = resource_check;
    ResolveResources(draw_packet.pipeline, resources);
    const u32 diff = DiffDrawPacket(draw_packet, check) |
                     (SameResources(draw_packet.pipeline, resource_packet, resources)
                          ? 0u
                          : 1u << PacketResources);
    for (u32 field = 0; field < PacketFieldCount; ++field) {
        if (diff & (1u << field)) {
            if (draw_packet_mismatches[field]++ == 0) {
                LOG_WARNING(Render_Vulkan, "CP60-10 draw packet verify: first {} mismatch",
                            FieldNames[field]);
            }
        }
    }
    if (++draw_packet_verified % 1'000'000 == 0) {
        std::string fields;
        for (u32 field = 0; field < PacketFieldCount; ++field) {
            fields += fmt::format(" {} {}", FieldNames[field], draw_packet_mismatches[field]);
        }
        LOG_INFO(Render_Vulkan, "CP60-10 draw packet verify: {} draws, mismatches:{}",
                 draw_packet_verified, fields);
    }
}

void Rasterizer::ResolveImageDescs(const AmdGpu::Image& tsharp,
                                   const Shader::ImageResource& image_desc, StageResources& out) {
    const auto data_fmt = tsharp.GetDataFmt();
    const auto num_fmt = tsharp.GetNumberFmt();
    if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid) {
        out.image_bindings.push_back(0);
        return;
    }
    if (!memory->IsValidGpuMapping(tsharp.Address(), 0) || !magic_enum::enum_contains(data_fmt) ||
        !magic_enum::enum_contains(num_fmt)) {
        LOG_WARNING(Render_Vulkan,
                    "Rejecting invalid T# address={:#x}, pitch={}, width={}, "
                    "data_format={}, num_format={}",
                    tsharp.Address(), tsharp.pitch, tsharp.width, static_cast<u32>(data_fmt),
                    static_cast<u32>(num_fmt));
        out.image_bindings.push_back(0);
        return;
    }

    const Shader::MipStorageFallbackMode mip_fallback_mode = image_desc.mip_fallback_mode;
    const u32 num_bindings = image_desc.NumBindings(tsharp);
    out.image_bindings.push_back(static_cast<u8>(num_bindings));
    for (u32 i = 0; i < num_bindings; i++) {
        auto& desc = out.image_descs.emplace_back();
        if (tex_info_memo_enabled) {
            std::array<u64, 4> key;
            static_assert(sizeof(key) == sizeof(tsharp));
            std::memcpy(key.data(), &tsharp, sizeof(key));
            const u32 is_depth = image_desc.is_depth ? 1u : 0u;
            u64 h = key[0] * 0x9E3779B97F4A7C15ULL ^ key[1] ^ (key[2] << 1) ^ (key[3] << 2) ^
                    is_depth;
            h ^= h >> 29;
            thread_local std::vector<TexInfoMemo> tex_info_memo(TEX_INFO_MEMO_ENTRIES);
            auto& memo = tex_info_memo[h & (TEX_INFO_MEMO_ENTRIES - 1)];
            if (!memo.valid || memo.is_depth != is_depth || memo.tsharp != key) {
                memo.tsharp = key;
                memo.is_depth = is_depth;
                memo.info = VideoCore::ImageInfo{tsharp, image_desc};
                memo.info_serial = tex_info_serial.fetch_add(1, std::memory_order_relaxed) + 1;
                memo.valid = true;
            }
            desc.info = memo.info;
            desc.info_serial = memo.info_serial;
            desc.view_info = VideoCore::ImageViewInfo{tsharp, image_desc};
            desc.type = image_desc.is_written ? VideoCore::TextureCache::BindingType::Storage
                                              : VideoCore::TextureCache::BindingType::Texture;
        } else {
            std::construct_at(&desc, tsharp, image_desc);
        }

        if (mip_fallback_mode == Shader::MipStorageFallbackMode::ConstantIndex) {
            ASSERT(num_bindings == 1);
            desc.view_info.range.base.level += image_desc.constant_mip_index;
            desc.view_info.range.extent.levels = 1;
        } else if (mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex) {
            desc.view_info.range.base.level += i;
            desc.view_info.range.extent.levels = 1;
        }
    }
}

void Rasterizer::ResolveResources(const Pipeline* pipeline, ResourcePacket& packet) {
    ResolveResources(pipeline, packet, liverpool->regs);
}

void Rasterizer::BeginNativeResourceBind() {
    binding_native = native_bind_cache != NativeBindCache::Off &&
                     (native_bind_cache == NativeBindCache::On || Diag::AbArmOn()) &&
                     texture_cache.TexMemoEnabled();
    if (binding_native && tex_bind_entries.size() >= (1u << 15)) {
        tex_bind_entries.clear();
    }
}

void Rasterizer::ResolveNativeDraw(const GraphicsPipeline* pipeline, const AmdGpu::Regs& regs) {
    bind_res = &resource_packet;
    BeginNativeResourceBind();
    const bool table = native_table_active;
    ResolveResources(pipeline, resource_packet, regs, binding_native && !table, table);
    native_packet.pipeline = pipeline;
    native_packet.is_indexed = false;
    ResolveVertexInputs(pipeline, regs, native_packet);
}

bool Rasterizer::BindNativeDraw() {
    return BindNativeDraw(native_packet.pipeline, native_packet);
}

bool Rasterizer::BindNativeDraw(const GraphicsPipeline* pipeline, const VertexPacket& vertex) {
    const bool bound = BindResources(pipeline, true);
    binding_native = false;
    if (!bound) {
        return false;
    }
    if (NativeIr::Rc2BindStatsEnabled()) [[unlikely]] {
        HashNativeSharps(pipeline);
    }
    const bool defer = std::exchange(defer_binds, true);
    BindVertexBuffers(vertex);
    defer_binds = defer;
    return true;
}

void Rasterizer::HashNativeSharps(const GraphicsPipeline* pipeline) {
    const auto chain = [](const auto& sharps, u64 seed) {
        return XXH3_64bits_withSeed(sharps.data(), sharps.size() * sizeof(*sharps.data()), seed);
    };
    u64 images = 0;
    u64 textures = 0;
    u64 buffers = 0;
    u32 index = 0;
    native_image_slots.clear();
    native_sampler_slots.clear();
    for (const auto* stage : pipeline->GetStages()) {
        const auto& sharps = bind_res->stages[index++];
        if (!stage) {
            continue;
        }
        for (const auto& image : sharps.images) {
            native_image_slots.push_back(XXH3_64bits(&image, sizeof(image)));
        }
        for (const auto& sampler : sharps.samplers) {
            native_sampler_slots.push_back(XXH3_64bits(&sampler, sizeof(sampler)));
        }
        images = chain(sharps.images, images);
        textures = chain(sharps.samplers, chain(sharps.images, textures));
        buffers = chain(sharps.buffers, buffers);
    }
    native_sharp_hashes = {XXH3_64bits_withSeed(&buffers, sizeof(buffers), textures), textures,
                           images};
}

bool Rasterizer::BindPlannedNativeDraw(u32 index) {
    if (!native_draw_plan || index >= native_draw_plan->packets.size()) {
        return false;
    }
    auto& packet = native_draw_plan->packets[index];
    BeginNativeResourceBind();
    if (binding_native) {
        u32 stage_index = 0;
        for (const auto* stage : packet.pipeline->GetStages()) {
            auto& resources = packet.resources.stages[stage_index++];
            if (stage) {
                resources.tex_bind = FindTexBind(*stage, resources);
            }
        }
    }
    bind_res = &packet.resources;
    const bool bound = BindNativeDraw(packet.pipeline, packet.vertex);
    bind_res = &resource_packet;
    return bound;
}

void Rasterizer::ExecuteNativeIr(std::unique_ptr<NativeIr::ListSnapshot> snapshot) {
    static const auto mode = Diag::ReadSwitch("NHLPORT_NATIVE_IR_PLAN", Diag::SwitchMode::Off);
    const bool deferred = OnBindPrepare();
    const bool plan_enabled = deferred && mode == Diag::SwitchMode::On;
    auto seed = NativeIr::CaptureSeed(liverpool->regs);
    std::unique_ptr<NativeDrawPlan> plan;
    if (plan_enabled && native_plan_valid.load(std::memory_order_acquire) &&
        NativeIr::ForkBackend::DeviceSupported(instance)) {
        // The generated SRT walker follows nested pointers, so unlike an indirect PM4
        // buffer there is no single known read range. Drain outstanding guest writes
        // before touching any descriptor, shader or state object.
        if (PendingUploadPageWrites()) {
            DrainBind(BindDrain::Read);
        }
        if (!native_planner) {
            native_planner = std::make_unique<NativePlanner>(*this);
        }
        plan = native_planner->Plan(*snapshot, seed);
    }
    std::unique_ptr<ConstTable> constants;
    if (deferred && const_ring && (const_precopy_mode == Diag::SwitchMode::On || Diag::AbArmOn())) {
        constants = PrecopyConstants(*snapshot);
    }
    auto execute = [this, list = std::move(snapshot), seed = std::move(seed),
                    plan = std::move(plan), plan_enabled, constants = std::move(constants)] {
        if (!native_ir) {
            if (!NativeIr::ForkBackend::DeviceSupported(instance)) {
                LOG_CRITICAL(Render_Vulkan, "native IR: device lacks the dynamic state it needs");
                return;
            }
            native_ir = std::make_unique<NativeIr::NativeIrRunner>(instance, *this);
        }
        native_draw_plan = plan.get();
        const_table = constants.get();
        // Without the texture cache's lookup memo, a lookup that must not be skipped is not
        // reported, so nothing may be kept.
        native_table_active = native_table_enabled && texture_cache.TexMemoEnabled();
        if (native_table_active) {
            native_table.BeginList();
        }
        if (!native_ir->Execute(*list, seed, plan ? &plan->entries : nullptr, plan_enabled)) {
            native_plan_valid.store(false, std::memory_order_release);
        }
        native_table_active = false;
        const_table = nullptr;
        native_draw_plan = nullptr;
        if (const_ring) {
            RetireConstants(constants.get());
        }
    };
    // The list runs with the caches, in order with the draws queued before it.
    if (deferred) {
        DeferOp(std::move(execute), 0, 0);
    } else {
        execute();
    }
}

std::unique_ptr<Rasterizer::ConstTable> Rasterizer::PrecopyConstants(
    const NativeIr::ListSnapshot& list) {
    const_scan.clear();
    NativeIr::CollectConstantRanges(list, const_scan);
    if (const_scan.empty()) {
        return nullptr;
    }
    const auto start = std::chrono::steady_clock::now();
    std::ranges::sort(const_scan);
    auto table = std::make_unique<ConstTable>();
    auto& ranges = table->ranges;
    ranges.reserve(const_scan.size());
    for (const auto& [addr, size] : const_scan) {
        const u64 end = addr + size;
        if (!ranges.empty() && end <= ranges.back().end) {
            continue; // contained in a range already taken
        }
        if (!Core::NativeRc2::RingBacked(addr, size) || PendingWriteOverlaps(addr, size)) {
            continue;
        }
        if (!ranges.empty() && addr < ranges.back().end) {
            ranges.back().end = end;
        } else {
            ranges.push_back({addr, end, 0});
        }
    }
    if (ranges.empty()) {
        return nullptr;
    }

    // Each range keeps its guest address modulo the binding alignment.
    const u64 alignment = std::max<u64>(instance.StorageMinAlignment(), 16);
    u64 total = 0;
    for (auto& range : ranges) {
        range.offset = Common::AlignUp(total, alignment) + (range.begin & (alignment - 1));
        total = range.offset + (range.end - range.begin);
    }
    total = Common::AlignUp(total, alignment);

    const u64 capacity = const_ring->SizeBytes();
    u64 head = const_ring_head;
    if (head % capacity + total > capacity) {
        head += capacity - head % capacity;
    }
    // Never waits: without room the list binds its constants the usual way.
    if (head + total - const_ring_tail.load(std::memory_order_acquire) > capacity) {
        ranges.clear();
        table->ring_full = true;
        return table;
    }
    const u64 base = head % capacity;
    for (auto& range : ranges) {
        range.offset += base;
        const u64 size = range.end - range.begin;
        memory->CopySparseMemory(range.begin, const_ring->mapped_data.data() + range.offset, size);
        table->bytes += size;
    }
    // Drains write-combining buffers before the list is handed to the thread that submits it.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    const_ring_head = head + total;
    table->ring_end = const_ring_head;
    table->copy_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::steady_clock::now() - start)
                         .count();
    return table;
}

void Rasterizer::RetireConstants(const ConstTable* table) {
    if (table) {
        ++const_stats.lists;
        const_stats.ranges += table->ranges.size();
        const_stats.bytes += table->bytes;
        const_stats.copy_ns += table->copy_ns;
        const_stats.ring_full += table->ring_full;
        // Every use of the block is recorded by now, so the current tick is its last one.
        if (table->ring_end != 0) {
            const_retire.emplace_back(scheduler.CurrentTick(), table->ring_end);
        }
    }
    while (!const_retire.empty() && scheduler.IsFree(const_retire.front().first)) {
        const_ring_tail.store(const_retire.front().second, std::memory_order_release);
        const_retire.pop_front();
    }
}

const Rasterizer::ConstRange* Rasterizer::FindConstRange(u64 addr, u64 size) const {
    const auto& ranges = const_table->ranges;
    auto it = std::ranges::upper_bound(ranges, addr, {}, &ConstRange::begin);
    if (it == ranges.begin()) {
        return nullptr;
    }
    --it;
    return addr + size <= it->end ? &*it : nullptr;
}

void Rasterizer::NoteConstLookup(bool hit, u64 size) {
    auto& s = const_stats;
    if (hit) {
        ++s.hits;
        s.hit_bytes += size;
    } else {
        ++s.misses;
        s.miss_bytes += size;
    }
    if (((s.hits + s.misses) & 0xFFFFF) == 0) {
        LOG_INFO(Render_Vulkan,
                 "Constant pre-copy: {} hits ({} MB), {} misses ({} MB); {} lists, {} ranges, "
                 "{} MB copied in {} ms, {} lists without ring room",
                 s.hits, s.hit_bytes >> 20, s.misses, s.miss_bytes >> 20, s.lists, s.ranges,
                 s.bytes >> 20, s.copy_ns / 1000000, s.ring_full);
    }
}

std::unique_lock<std::mutex> Rasterizer::LockPipelineLookup() {
    return std::unique_lock{pipeline_lookup_mutex};
}

void Rasterizer::RecordNativeBinds(const GraphicsPipeline* pipeline) {
    if (auto* writer = scheduler.TailWriter()) {
        RecordPendingBinds(*writer);
        pipeline->BindResources(*writer, set_writes, push_data);
        return;
    }
    auto cmdbuf = scheduler.CommandBuffer();
    RecordPendingBinds(cmdbuf);
    pipeline->BindResources(cmdbuf, set_writes, push_data);
}

void Rasterizer::NoteNativeBuffer(const VideoCore::Buffer* buffer, u64 offset, u64 size,
                                  bool is_written) {
    needs_barrier |= runtime.IsBufferAccessed(buffer, offset, size, is_written);
    bound_buffers.emplace_back(buffer, offset, size,
                               is_written ? vk::AccessFlagBits2::eShaderWrite
                                          : vk::AccessFlagBits2::eShaderRead |
                                                vk::AccessFlagBits2::eIndexRead);
}

void Rasterizer::FlushNativeBarriers(CommandStream::Writer* writer) {
    if (needs_barrier) {
        runtime.FlushBarriers(writer);
    }
}

void Rasterizer::EndNativeDraw() {
    if (pass_trace) [[unlikely]] {
        pass_trace->CommitBinds();
    }
    ResetBindings(false);
}

void Rasterizer::ResolveResources(const Pipeline* pipeline, ResourcePacket& packet,
                                  const AmdGpu::Regs& regs, bool native, bool table) {
    packet.push_data = MakeUserData(regs);
    packet.clip_planes_enabled = regs.clipper_control.user_clip_plane_enable != 0;
    if (packet.clip_planes_enabled) {
        for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
            const auto& plane = regs.clip_user_data[i];
            packet.clip_planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
            packet.clip_planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
            packet.clip_planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
            packet.clip_planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
        }
    }
    packet.ta_bc_base = regs.ta_bc_base;
    u32 index = 0;
    for (const auto* stage : pipeline->GetStages()) {
        auto& out = packet.stages[index++];
        out.buffers.clear();
        out.images.clear();
        out.image_bindings.clear();
        out.image_descs.clear();
        out.samplers.clear();
        if (!stage) {
            continue;
        }
        for (const auto& desc : stage->buffers) {
            out.buffers.push_back(desc.IsSpecial() ? AmdGpu::Buffer::Null()
                                                   : desc.GetSharp(*stage));
            if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                out.flatbuf.assign(stage->flattened_ud_buf.begin(),
                                   stage->flattened_ud_buf.end());
            }
        }
        out.tex_bind = nullptr;
        out.native_table = table;
        for (const auto& desc : stage->images) {
            out.images.push_back(desc.GetSharp(*stage));
        }
        if (native) {
            out.tex_bind = FindTexBind(*stage, out);
        }
        if (out.tex_bind) {
            out.image_bindings = out.tex_bind->image_bindings;
        } else if (!table) {
            ResolveStageImageDescs(*stage, out);
        }
        for (const auto& desc : stage->samplers) {
            out.samplers.push_back(desc.GetSharp(*stage));
        }
    }
}

bool Rasterizer::SameResources(const Pipeline* pipeline, const ResourcePacket& a,
                               const ResourcePacket& b) const {
    if (std::memcmp(&a.push_data, &b.push_data, sizeof(a.push_data)) != 0 ||
        a.clip_planes_enabled != b.clip_planes_enabled ||
        (a.clip_planes_enabled && a.clip_planes != b.clip_planes) ||
        std::memcmp(&a.ta_bc_base, &b.ta_bc_base, sizeof(a.ta_bc_base)) != 0) {
        return false;
    }
    u32 index = 0;
    for (const auto* stage : pipeline->GetStages()) {
        const auto& x = a.stages[index];
        const auto& y = b.stages[index++];
        if (!stage) {
            continue;
        }
        if (x.buffers != y.buffers || x.samplers != y.samplers ||
            x.image_bindings != y.image_bindings || x.image_descs.size() != y.image_descs.size() ||
            !std::ranges::equal(x.image_descs, y.image_descs, SameImageDesc) ||
            x.images.size() != y.images.size() ||
            std::memcmp(x.images.data(), y.images.data(),
                        x.images.size() * sizeof(AmdGpu::Image)) != 0) {
            return false;
        }
        const bool has_flatbuf = std::ranges::any_of(stage->buffers, [](const auto& desc) {
            return desc.buffer_type == Shader::BufferType::Flatbuf;
        });
        if (has_flatbuf && x.flatbuf != y.flatbuf) {
            return false;
        }
    }
    return true;
}

const AmdGpu::ComputeProgram& Rasterizer::ResolveDispatch(const ComputePipeline* pipeline) {
    {
        const Diag::PrepareScope prepare;
        ResolveResources(pipeline, resource_packet);
    }
    const auto& live = liverpool->GetCsRegs();
    if (!DrawPacketActive()) {
        bind_cs = &live;
        return live;
    }
    dispatch_cs = live;
    bind_cs = &dispatch_cs;
    return dispatch_cs;
}

void Rasterizer::VerifyDispatchPacket(const ComputePipeline* pipeline) {
    if (!draw_packet_verify || bind_cs != &dispatch_cs) {
        return;
    }
    auto& check = resource_check;
    ResolveResources(pipeline, check);
    if ((std::memcmp(&dispatch_cs, &liverpool->GetCsRegs(), sizeof(dispatch_cs)) != 0 ||
         !SameResources(pipeline, resource_packet, check)) &&
        dispatch_mismatches++ == 0) {
        LOG_WARNING(Render_Vulkan, "CP60-10 dispatch packet verify: first mismatch");
    }
    if (++dispatches_verified % 100'000 == 0) {
        LOG_INFO(Render_Vulkan, "CP60-10 dispatch packet verify: {} dispatches, {} mismatches",
                 dispatches_verified, dispatch_mismatches);
    }
}

void Rasterizer::PrepareRenderState(const DrawPacket& packet) {
    // Prefetch render targets to handle overlaps with bound textures (e.g. mipgen)
    for (u32 cb = 0; cb < packet.num_color_targets; ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        const auto& target = packet.color[cb];
        if (!target.bind) {
            image_id = {};
            continue;
        }
        desc = target.desc;
        image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    }

    if (packet.depth.bind) {
        auto& [image_id, desc] = db_desc;
        desc = packet.depth.desc;
        image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
        auto& image = texture_cache.GetImage(image_id);
        image.binding.is_target = 1u;
    } else {
        db_desc.image_id = {};
    }
}

void Rasterizer::EliminateFastClear(const AmdGpu::ColorBuffer& col_buf, AmdGpu::CbDbExtent hint) {
    if (!col_buf || !col_buf.info.fast_clear) {
        return;
    }
    VideoCore::TextureCache::ImageDesc desc(col_buf, hint);
    const auto image_id = texture_cache.FindImage(desc);
    const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
    if (!texture_cache.IsMetaCleared(col_buf.CmaskAddress(), col_buf.view.slice_start)) {
        return;
    }
    for (u32 slice = col_buf.view.slice_start; slice <= col_buf.view.slice_max; ++slice) {
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);
    }
    auto& image = texture_cache.GetImage(image_id);
    const auto clear_value = ColorClearValue(col_buf);

    ScopeMarkerBegin(fmt::format("EliminateFastClear:MRT={:#x}:M={:#x}", col_buf.Address(),
                                 col_buf.CmaskAddress()));
    runtime.ClearImage(&image, desc.view_info.range, clear_value);
    ScopeMarkerEnd();
}

vk::ClearValue Rasterizer::ColorClearValue(const AmdGpu::ColorBuffer& col_buf) const {
    auto clear_value = LiverpoolToVK::ColorBufferClearValue(col_buf);
    const VAddr cmask = col_buf.CmaskAddress();
    if (texture_cache.IsMetaShaderRead(cmask)) {
        // NHL 24 derives its UI coverage mask from the CMASK of the UI target (see
        // TextureCache::MarkMetaShaderRead). Its fast clear is transparent black already, the
        // black band under the HUD is drawn by the game itself (2026-10-12), so the clear value
        // is left as the registers say. NHLPORT_CLEAR_DEBUG=1 paints such clears red so the
        // never-drawn area of the target is visible in image dumps and screenshots.
        static const bool clear_debug = [] {
            const char* v = std::getenv("NHLPORT_CLEAR_DEBUG");
            return v && v[0] == '1';
        }();
        if (clear_debug) {
            clear_value.color.float32[0] = 1.0f;
            clear_value.color.float32[3] = 0.0f;
        }
        if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
            VideoCore::Perf::DrawLog(fmt::format(
                "meta-clear-shader-read f{} @ {:#x} target {:#x} clear {:#x}", VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                cmask, col_buf.Address(), col_buf.clear_word0));
        }
    }
    return clear_value;
}

// nhlport (T1-03): the draw tail, recorded into a vk::CommandBuffer (switch off) or a
// CommandStream::Writer (NHLPORT_T1_RECORDER=1). No vk::CommandBuffer copy may be used in here.
template <typename Cmd, typename DrawFn>
void Rasterizer::RecordDrawTail(Cmd& cmd, Diag::DrawPhaseTimer& phases,
                                const GraphicsPipeline* pipeline, const RenderState& state,
                                const DynamicStateWrites& dynamic, DrawFn&& draw) {
    RecordPendingBinds(cmd);

    pipeline->BindResources(cmd, set_writes, push_data);
    phases.Mark(Diag::DrawPhase::Descriptors);
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic.Apply(dynamic_state);
    dynamic_state.SetAttachmentFeedbackLoopEnabled(attachment_feedback_loop);
    dynamic_state.Commit(instance, cmd);
    phases.Mark(Diag::DrawPhase::DynamicState);
    scheduler.BeginRendering(cmd, state);
    scheduler.BindPipeline(cmd, vk::PipelineBindPoint::eGraphics, pipeline->Handle());
    draw(cmd);
}

void Rasterizer::FlushPeriodically() {
    static const u32 interval = [] {
        const char* v = std::getenv("NHLPORT_SUBMIT_DRAW_INTERVAL");
        return v && *v ? static_cast<u32>(std::strtoul(v, nullptr, 10)) : 200u;
    }();
    if (interval != 0 && ++draws_since_flush >= interval) {
        draws_since_flush = 0;
        Flush();
    }
}

void Rasterizer::Draw(bool is_indexed, u32 index_offset) {
    RENDERER_TRACE;
    UpdateBindMode();
    FlushPeriodically();
    if (bind_live) {
        const bool timing = Diag::Enabled();
        const u64 tsc_begin = timing ? Common::FencedRDTSC() : 0;
        if (timing) {
            VideoCore::Perf::draws.fetch_add(1, std::memory_order_relaxed);
        }
        if (!FilterDraw()) {
            return;
        }
        if (bind_read_strict && PendingWriteOverlaps(0, ~0ULL)) {
            DrainBind(BindDrain::Read);
        }
        // Acquired before the lookup lock: a full queue waits for the bind thread, which may
        // need the lock to finish a native list.
        auto& item = AcquireBindItem(BindItem::Kind::Draw);
        auto lookup_lock = LockPipelineLookup();
        const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline();
        if (!pipeline) {
            lookup_lock.unlock();
            DiscardBindItem(item);
            if (timing) {
                VideoCore::Perf::draw_skip_pipeline.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
        item.draw.pipeline = pipeline;
        item.draw.is_indexed = is_indexed;
        item.index_offset = index_offset;
        item.cs = liverpool->GetCsRegs();
        ResolveDrawPacket(liverpool->regs, index_offset, item.draw);
        ResolveResources(pipeline, item.res);
        lookup_lock.unlock();
        SaveGuestReads(pipeline, item);
        PublishBindItem();
        if (timing) {
            Diag::C::packet_resolve_tsc.fetch_add(Common::FencedRDTSC() - tsc_begin,
                                                  std::memory_order_relaxed);
        }
        return;
    }
    const Diag::BindScope bind_scope{Diag::BindKind::Bind};
    Diag::DrawPhaseTimer phases;
    const bool resolve_ahead = DrawPacketActive();
    const bool split_timing = resolve_ahead && Diag::Enabled();
    const u64 tsc_begin = split_timing ? Common::FencedRDTSC() : 0;

    scheduler.PopPendingOperations();
    buffer_cache.FinalizeReadbacks();

    if (Diag::Enabled()) {
        VideoCore::Perf::draws.fetch_add(1, std::memory_order_relaxed);
    }
    const u64 tsc_resolve = split_timing ? Common::FencedRDTSC() : 0;
    if (!FilterDraw()) {
        phases.Mark(Diag::DrawPhase::Filter);
        return;
    }
    phases.Mark(Diag::DrawPhase::Filter);

    const auto& regs = liverpool->regs;
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline();
    phases.Mark(Diag::DrawPhase::Pipeline);
    if (!pipeline) {
        if (Diag::Enabled()) {
            VideoCore::Perf::draw_skip_pipeline.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }

    bind_cs = &liverpool->GetCsRegs();
    auto& packet = draw_packet;
    packet.pipeline = pipeline;
    packet.is_indexed = is_indexed;
    if (resolve_ahead) {
        const Diag::PrepareScope prepare;
        ResolveDrawPacket(regs, index_offset, packet);
        ResolveResources(pipeline, resource_packet);
        if (split_timing) {
            Diag::C::packet_resolve_tsc.fetch_add(Common::FencedRDTSC() - tsc_resolve,
                                                  std::memory_order_relaxed);
        }
    } else {
        ResolveRenderTargets(regs, packet);
    }
    BindDraw(pipeline, packet, resolve_ahead, index_offset, phases);
    if (split_timing) {
        Diag::C::packet_draw_tsc.fetch_add(Common::FencedRDTSC() - tsc_begin,
                                           std::memory_order_relaxed);
    }
}

void Rasterizer::DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 stride,
                              u32 max_count, VAddr count_address, u16 vertex_sgpr_offset,
                              u16 instance_sgpr_offset) {
    RENDERER_TRACE;
    UpdateBindMode();
    FlushPeriodically();
    if (bind_live) {
        const bool timing = Diag::Enabled();
        const u64 tsc_begin = timing ? Common::FencedRDTSC() : 0;
        if (timing) {
            VideoCore::Perf::draws.fetch_add(1, std::memory_order_relaxed);
        }
        if (!FilterDraw()) {
            return;
        }
        if (bind_read_strict && PendingWriteOverlaps(0, ~0ULL)) {
            DrainBind(BindDrain::Read);
        }
        const DrawIndirectParams params = {
            .vertex_sgpr_offset = vertex_sgpr_offset,
            .instance_sgpr_offset = instance_sgpr_offset,
        };
        auto& item = AcquireBindItem(BindItem::Kind::DrawIndirect);
        auto lookup_lock = LockPipelineLookup();
        const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline(params);
        if (!pipeline) {
            lookup_lock.unlock();
            DiscardBindItem(item);
            if (timing) {
                VideoCore::Perf::draw_skip_pipeline.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
        item.draw.pipeline = pipeline;
        item.draw.is_indexed = is_indexed;
        item.address = arg_address;
        item.offset = offset;
        item.stride = stride;
        item.max_count = max_count;
        item.count_address = count_address;
        item.cs = liverpool->GetCsRegs();
        ResolveDrawPacket(liverpool->regs, 0, item.draw);
        ResolveResources(pipeline, item.res);
        lookup_lock.unlock();
        SaveGuestReads(pipeline, item);
        PublishBindItem();
        if (timing) {
            Diag::C::packet_resolve_tsc.fetch_add(Common::FencedRDTSC() - tsc_begin,
                                                  std::memory_order_relaxed);
        }
        return;
    }
    const Diag::BindScope bind_scope{Diag::BindKind::Bind};
    Diag::DrawPhaseTimer phases;
    const bool resolve_ahead = DrawPacketActive();
    const bool split_timing = resolve_ahead && Diag::Enabled();
    const u64 tsc_begin = split_timing ? Common::FencedRDTSC() : 0;

    scheduler.PopPendingOperations();
    buffer_cache.FinalizeReadbacks();

    if (Diag::Enabled()) {
        VideoCore::Perf::draws.fetch_add(1, std::memory_order_relaxed);
    }
    const u64 tsc_resolve = split_timing ? Common::FencedRDTSC() : 0;
    if (!FilterDraw()) {
        phases.Mark(Diag::DrawPhase::Filter);
        return;
    }
    phases.Mark(Diag::DrawPhase::Filter);

    const DrawIndirectParams params = {
        .vertex_sgpr_offset = vertex_sgpr_offset,
        .instance_sgpr_offset = instance_sgpr_offset,
    };
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline(params);
    phases.Mark(Diag::DrawPhase::Pipeline);
    if (!pipeline) {
        if (Diag::Enabled()) {
            VideoCore::Perf::draw_skip_pipeline.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }

    const auto& regs = liverpool->regs;
    bind_cs = &liverpool->GetCsRegs();
    auto& packet = draw_packet;
    packet.pipeline = pipeline;
    packet.is_indexed = is_indexed;
    if (resolve_ahead) {
        const Diag::PrepareScope prepare;
        ResolveDrawPacket(regs, 0, packet);
        ResolveResources(pipeline, resource_packet);
        if (split_timing) {
            Diag::C::packet_resolve_tsc.fetch_add(Common::FencedRDTSC() - tsc_resolve,
                                                  std::memory_order_relaxed);
        }
    } else {
        ResolveRenderTargets(regs, packet);
    }
    BindDrawIndirect(pipeline, packet, resolve_ahead, arg_address, offset, stride, max_count,
                     count_address, phases);
    if (split_timing) {
        Diag::C::packet_draw_tsc.fetch_add(Common::FencedRDTSC() - tsc_begin,
                                           std::memory_order_relaxed);
    }
}

void Rasterizer::DispatchDirect() {
    if (Diag::Enabled()) {
        VideoCore::Perf::dispatches.fetch_add(1, std::memory_order_relaxed);
    }
    RENDERER_TRACE;
    UpdateBindMode();
    if (bind_live) {
        if (bind_read_strict && PendingWriteOverlaps(0, ~0ULL)) {
            DrainBind(BindDrain::Read);
        }
        auto& item = AcquireBindItem(BindItem::Kind::Dispatch);
        auto lookup_lock = LockPipelineLookup();
        const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
        if (!pipeline) {
            lookup_lock.unlock();
            DiscardBindItem(item);
            if (Diag::Enabled()) {
                VideoCore::Perf::draw_skip_pipeline.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
        item.compute = pipeline;
        item.cs = liverpool->GetCsRegs();
        ResolveResources(pipeline, item.res);
        lookup_lock.unlock();
        SaveGuestReads(pipeline, item);
        PublishBindItem();
        return;
    }
    const Diag::BindScope bind_scope{Diag::BindKind::Bind};
    Diag::DrawPhaseTimer phases;
    struct MarkOnExit {
        Diag::DrawPhaseTimer& timer;
        ~MarkOnExit() {
            timer.Mark(Diag::DrawPhase::Dispatch);
        }
    } mark_dispatch{phases};

    scheduler.PopPendingOperations();
    buffer_cache.FinalizeReadbacks();

    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        if (Diag::Enabled()) {
            VideoCore::Perf::draw_skip_pipeline.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    const auto& cs_program = ResolveDispatch(pipeline);
    BindDispatchDirect(pipeline, cs_program);
}

void Rasterizer::DispatchIndirect(VAddr address, u32 offset, u32 size) {
    if (Diag::Enabled()) {
        VideoCore::Perf::dispatches.fetch_add(1, std::memory_order_relaxed);
    }
    RENDERER_TRACE;
    UpdateBindMode();
    if (bind_live) {
        if (bind_read_strict && PendingWriteOverlaps(0, ~0ULL)) {
            DrainBind(BindDrain::Read);
        }
        auto& item = AcquireBindItem(BindItem::Kind::DispatchIndirect);
        auto lookup_lock = LockPipelineLookup();
        const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
        if (!pipeline) {
            lookup_lock.unlock();
            DiscardBindItem(item);
            if (Diag::Enabled()) {
                VideoCore::Perf::draw_skip_pipeline.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
        item.compute = pipeline;
        item.address = address;
        item.offset = offset;
        item.size = size;
        item.cs = liverpool->GetCsRegs();
        ResolveResources(pipeline, item.res);
        lookup_lock.unlock();
        SaveGuestReads(pipeline, item);
        PublishBindItem();
        return;
    }
    const Diag::BindScope bind_scope{Diag::BindKind::Bind};
    Diag::DrawPhaseTimer phases;
    struct MarkOnExit {
        Diag::DrawPhaseTimer& timer;
        ~MarkOnExit() {
            timer.Mark(Diag::DrawPhase::Dispatch);
        }
    } mark_dispatch{phases};

    scheduler.PopPendingOperations();
    buffer_cache.FinalizeReadbacks();

    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (!pipeline) {
        if (Diag::Enabled()) {
            VideoCore::Perf::draw_skip_pipeline.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    const auto& cs_program = ResolveDispatch(pipeline);
    BindDispatchIndirect(pipeline, address, offset, size);
}

void Rasterizer::BindDraw(const GraphicsPipeline* pipeline, DrawPacket& packet, bool resolve_ahead,
                          u32 index_offset, Diag::DrawPhaseTimer& phases) {
    const auto& regs = liverpool->regs;
    const bool is_indexed = packet.is_indexed;
    PrepareRenderState(packet);
    phases.Mark(Diag::DrawPhase::Targets);
    if (!resolve_ahead) {
        ResolveResources(pipeline, resource_packet);
    }
    const bool resources_bound = BindResources(pipeline);
    phases.Mark(Diag::DrawPhase::Resources);
    if (!resources_bound) {
        if (Diag::Enabled()) {
            VideoCore::Perf::draw_skip_bind.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    const auto state = BeginRendering(packet);
    phases.Mark(Diag::DrawPhase::RenderState);

    if (!resolve_ahead) {
        ResolveVertexInputs(pipeline, regs, packet);
    }
    BindVertexBuffers(packet);
    if (is_indexed) {
        if (!resolve_ahead) {
            ResolveIndexBuffer(regs, index_offset, packet);
        }
        BindIndexBuffer(packet);
    }
    phases.Mark(Diag::DrawPhase::VertexIndex);

    if (needs_barrier) {
        runtime.FlushBarriers(scheduler.OpWriter());
    }
    phases.Mark(Diag::DrawPhase::Barriers);
    if (!resolve_ahead) {
        packet.dynamic = {};
        ResolveDynamicState(regs, pipeline, is_indexed, packet.dynamic);
        ResolveDrawArgs(regs, packet);
    } else if (draw_packet_verify) {
        VerifyDrawPacket(index_offset);
    }
    scheduler.SetRecordTail(true);

    const auto record_draw = [&packet](auto& cmd) {
        if (packet.is_indexed) {
            cmd.drawIndexed(packet.num_indices, packet.num_instances, 0,
                            s32(packet.vertex_offset), packet.instance_offset);
        } else {
            cmd.draw(packet.num_indices, packet.num_instances, packet.vertex_offset,
                     packet.instance_offset);
        }
    };
    // nhlport (T1-03): with NHLPORT_T1_RECORDER=1 the tail is streamed to the recorder thread.
    if (auto* writer = scheduler.TailWriter()) [[unlikely]] {
        RecordDrawTail(*writer, phases, pipeline, state, packet.dynamic, record_draw);
        scheduler.EndTail();
    } else {
        auto cmdbuf = scheduler.CommandBuffer();
        RecordDrawTail(cmdbuf, phases, pipeline, state, packet.dynamic, record_draw);
    }
    DebugState.IncDrawCall();

    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        LogDrawTrace(is_indexed ? "drawi" : "draw", pipeline,
                     &pipeline->GetStage(Shader::SwStage::Fragment));
    }
    phases.Mark(Diag::DrawPhase::Record);
    scheduler.SetRecordTail(false);
    if (pass_trace) [[unlikely]] {
        pass_trace->CommitBinds();
    }
    ResetBindings(false);
    phases.Mark(Diag::DrawPhase::Reset);
}

void Rasterizer::BindDrawIndirect(const GraphicsPipeline* pipeline, DrawPacket& packet,
                                  bool resolve_ahead, VAddr arg_address, u32 offset, u32 stride,
                                  u32 max_count, VAddr count_address,
                                  Diag::DrawPhaseTimer& phases) {
    const auto& regs = liverpool->regs;
    const bool is_indexed = packet.is_indexed;
    PrepareRenderState(packet);
    phases.Mark(Diag::DrawPhase::Targets);
    if (!resolve_ahead) {
        ResolveResources(pipeline, resource_packet);
    }
    const bool resources_bound = BindResources(pipeline);
    phases.Mark(Diag::DrawPhase::Resources);
    if (!resources_bound) {
        if (Diag::Enabled()) {
            VideoCore::Perf::draw_skip_bind.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    const auto state = BeginRendering(packet);
    phases.Mark(Diag::DrawPhase::RenderState);

    if (!resolve_ahead) {
        ResolveVertexInputs(pipeline, regs, packet);
    }
    BindVertexBuffers(packet);
    if (is_indexed) {
        if (!resolve_ahead) {
            ResolveIndexBuffer(regs, 0, packet);
        }
        BindIndexBuffer(packet);
    }

    const auto size = stride * max_count;
    const auto [buffer, base] = buffer_cache.ObtainBuffer(arg_address + offset, size, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, base, size);
    bound_buffers.emplace_back(buffer, base, size, vk::AccessFlagBits2::eIndirectCommandRead);

    const VideoCore::Buffer* count_buffer;
    u64 count_offset;
    if (count_address != 0) {
        std::tie(count_buffer, count_offset) = buffer_cache.ObtainBuffer(count_address, 4, false);
        needs_barrier |= runtime.IsBufferAccessed(count_buffer, count_offset, 4);
        bound_buffers.emplace_back(count_buffer, count_offset, 4,
                                   vk::AccessFlagBits2::eIndirectCommandRead);
    }
    phases.Mark(Diag::DrawPhase::VertexIndex);

    if (needs_barrier) {
        runtime.FlushBarriers(scheduler.OpWriter());
    }
    phases.Mark(Diag::DrawPhase::Barriers);
    if (!resolve_ahead) {
        packet.dynamic = {};
        ResolveDynamicState(regs, pipeline, is_indexed, packet.dynamic);
    } else if (draw_packet_verify) {
        VerifyDrawPacket(0);
    }
    scheduler.SetRecordTail(true);

    const auto record_draw = [&, arg_buffer = buffer, arg_base = base](auto& cmd) {
        if (is_indexed) {
            ASSERT(sizeof(VkDrawIndexedIndirectCommand) == stride);

            if (count_address != 0) {
                cmd.drawIndexedIndirectCount(arg_buffer->Handle(), arg_base,
                                             count_buffer->Handle(), count_offset, max_count,
                                             stride);
            } else {
                cmd.drawIndexedIndirect(arg_buffer->Handle(), arg_base, max_count, stride);
            }
        } else {
            ASSERT(sizeof(VkDrawIndirectCommand) == stride);

            if (count_address != 0) {
                cmd.drawIndirectCount(arg_buffer->Handle(), arg_base, count_buffer->Handle(),
                                      count_offset, max_count, stride);
            } else {
                cmd.drawIndirect(arg_buffer->Handle(), arg_base, max_count, stride);
            }
        }
    };
    // nhlport (T1-03): with NHLPORT_T1_RECORDER=1 the tail is streamed to the recorder thread.
    if (auto* writer = scheduler.TailWriter()) [[unlikely]] {
        RecordDrawTail(*writer, phases, pipeline, state, packet.dynamic, record_draw);
        scheduler.EndTail();
    } else {
        auto cmdbuf = scheduler.CommandBuffer();
        RecordDrawTail(cmdbuf, phases, pipeline, state, packet.dynamic, record_draw);
    }
    DebugState.IncDrawCall();

    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        LogDrawTrace("drawind", pipeline, &pipeline->GetStage(Shader::SwStage::Fragment));
    }
    phases.Mark(Diag::DrawPhase::Record);
    scheduler.SetRecordTail(false);
    if (pass_trace) [[unlikely]] {
        pass_trace->CommitBinds();
    }
    ResetBindings(false);
    phases.Mark(Diag::DrawPhase::Reset);
}

void Rasterizer::BindDispatchDirect(const ComputePipeline* pipeline,
                                    const AmdGpu::ComputeProgram& cs_program) {

    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    last_dispatch_hash = cs.pgm_hash;
    if (ExecuteShaderHLE(cs, bind_res->stages[0].buffers, liverpool->regs, cs_program,
                         *this)) {
        Diag::C::cs_hle.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    // A false result for a compute pipeline means an emulator fast path replaced the dispatch
    // (counted per kind in BindResources), so it is not a bind failure.
    if (!BindResources(pipeline)) {
        return;
    }

    auto* writer = scheduler.OpWriter();
    if (needs_barrier) {
        runtime.FlushBarriers(writer);
    }

    if (writer) {
        scheduler.EndRendering(*writer);
        pipeline->BindResources(*writer, set_writes, push_data);
        scheduler.BindPipeline(*writer, vk::PipelineBindPoint::eCompute, pipeline->Handle());
        writer->dispatch(cs_program.dim_x, cs_program.dim_y, cs_program.dim_z);
        scheduler.PublishStream();
    } else {
        scheduler.EndRendering();
        pipeline->BindResources(set_writes, push_data);
        const auto cmdbuf = scheduler.CommandBuffer();
        scheduler.BindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
        cmdbuf.dispatch(cs_program.dim_x, cs_program.dim_y, cs_program.dim_z);
    }
    DebugState.IncDispatch();
    if (pass_trace) [[unlikely]] {
        pass_trace->CommitBinds();
    }
    VerifyDispatchPacket(pipeline);
    if (dlaa_pass && cs.pgm_hash == NhlTaaResolveHash) {
        RunDlaa(cs);
    }

    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        LogDrawTrace("disp", pipeline, &pipeline->GetStage(Shader::SwStage::Compute));
        TraceGdsAfter(pipeline->GetStage(Shader::SwStage::Compute).pgm_hash);
    }
    ResetBindings(true);
}

namespace {

float Mitchell(float x) {
    x = std::abs(x);
    if (x < 1.0f) {
        return (7.0f * x * x * x - 12.0f * x * x + 16.0f / 3.0f) / 6.0f;
    }
    if (x < 2.0f) {
        return (-7.0f / 3.0f * x * x * x + 12.0f * x * x - 20.0f * x + 32.0f / 3.0f) / 6.0f;
    }
    return 0.0f;
}

float WeightError(const std::array<float, 9>& weights, float px, float py) {
    std::array<float, 9> k;
    float sum = 0.0f;
    for (u32 i = 0; i < 9; ++i) {
        k[i] = Mitchell(std::hypot(float(i % 3) - 1.0f - px, float(i / 3) - 1.0f - py));
        sum += k[i];
    }
    float error = 0.0f;
    for (u32 i = 0; i < 9; ++i) {
        const float d = k[i] / sum - weights[i];
        error += d * d;
    }
    return error;
}

/// The NHL 24 resolve weights its 3x3 neighbourhood with a normalised radial Mitchell filter
/// centred on the frame's sample offset; fitting that centre recovers the jitter.
std::optional<std::pair<float, float>> FitResolveCentre(const std::array<float, 9>& weights) {
    float sum = 0.0f;
    for (const float w : weights) {
        sum += w;
    }
    if (!(std::abs(sum - 1.0f) <= 0.01f)) {
        return std::nullopt;
    }
    float best_x = 0.0f, best_y = 0.0f, best = WeightError(weights, 0.0f, 0.0f);
    for (float step : {0.05f, 0.005f, 0.0005f}) {
        const float cx = best_x, cy = best_y;
        for (int iy = -10; iy <= 10; ++iy) {
            for (int ix = -10; ix <= 10; ++ix) {
                const float px = std::clamp(cx + float(ix) * step, -0.5f, 0.5f);
                const float py = std::clamp(cy + float(iy) * step, -0.5f, 0.5f);
                const float e = WeightError(weights, px, py);
                if (e < best) {
                    best = e;
                    best_x = px;
                    best_y = py;
                }
            }
        }
    }
    if (!(best <= 1e-4f)) {
        return std::nullopt;
    }
    return std::pair{best_x, best_y};
}

float EnvFloat(const char* name, float fallback) {
    const char* v = std::getenv(name);
    return v && *v ? float(std::atof(v)) : fallback;
}

} // namespace

void Rasterizer::RunDlaa(const Shader::Info& cs) {
    static std::array<u32, 4> outcomes{};
    static u32 calls = 0;
    if (++calls % 600 == 0) {
        LOG_INFO(Render_Vulkan, "DLAA calls {}: applied {} no-weights {} no-images {} size {}",
                 calls, outcomes[0], outcomes[1], outcomes[2], outcomes[3]);
    }
    static float jitter_sign = EnvFloat("NHLPORT_DLAA_JITTER", 1.0f);
    static bool bypass = false;
    static bool reset_history = true;
    if (Diag::Enabled() && calls % 30 == 0) {
        static const auto trigger =
            Common::FS::GetUserPath(Common::FS::PathType::CapturesDir) / "dlaa";
        std::error_code ec;
        if (std::filesystem::exists(trigger, ec)) {
            int mode = 1;
            if (std::ifstream in{trigger}; in) {
                in >> mode;
            }
            std::filesystem::remove(trigger, ec);
            reset_history |= bypass != (mode == 0);
            bypass = mode == 0;
            jitter_sign = mode == 1 ? -1.0f : 1.0f;
            LOG_WARNING(Render_Vulkan, "DLAA trigger: mode {}", mode);
        }
    }
    if (bypass) {
        return;
    }
    std::array<float, 96> constants{};
    bool have_weights = false;
    for (const auto& desc : cs.buffers) {
        const auto sharp = desc.GetSharp(cs);
        const VAddr addr = sharp.base_address;
        if (desc.is_written || addr == 0 || sharp.GetSize() != sizeof(constants) ||
            !memory->IsValidMapping(addr, sizeof(constants))) {
            continue;
        }
        std::memcpy(constants.data(), std::bit_cast<const void*>(addr), sizeof(constants));
        have_weights = true;
        break;
    }
    std::array<float, 9> weights{};
    std::copy_n(constants.begin() + 68, weights.size(), weights.begin());
    const auto centre = have_weights ? FitResolveCentre(weights) : std::nullopt;
    if (!centre) {
        if (outcomes[1]++ < 4) {
            LOG_WARNING(Render_Vulkan, "DLAA: resolve weights not recognised ({} {} {} {}), "
                                       "game TAA kept",
                        weights[0], weights[1], weights[4], have_weights);
        }
        return;
    }

    VideoCore::Image* color{};
    VideoCore::Image* output{};
    VideoCore::Image* depth{};
    VideoCore::Image* motion{};
    for (const auto& desc : cs.images) {
        const auto sharp = desc.GetSharp(cs);
        const VAddr addr = sharp.Address();
        const auto data_format = sharp.GetDataFmt();
        for (const auto id : bound_images) {
            auto& image = texture_cache.GetImage(id);
            if (image.info.guest_address != addr) {
                continue;
            }
            if (image.aspect_mask & vk::ImageAspectFlagBits::eDepth) {
                depth = depth ? depth : &image;
            } else if (data_format == AmdGpu::DataFormat::Format16_16 &&
                       sharp.GetNumberFmt() == AmdGpu::NumberFormat::Float && !desc.is_written) {
                motion = motion ? motion : &image;
            } else if (data_format == AmdGpu::DataFormat::Format10_11_11) {
                (desc.is_written ? output : color) = &image;
            }
            break;
        }
    }
    if (!color || !output || !depth || !motion || color == output) {
        if (outcomes[2]++ < 8) {
            LOG_WARNING(Render_Vulkan,
                        "DLAA: resolve images not found (c{} o{} d{} m{} bound {}), game TAA kept",
                        color != nullptr, output != nullptr, depth != nullptr, motion != nullptr,
                        bound_images.size());
        }
        return;
    }
    const vk::Extent2D size{output->info.size.width, output->info.size.height};
    const auto same_size = [&](const VideoCore::Image* image) {
        return image->info.size.width == size.width && image->info.size.height == size.height;
    };
    if (!same_size(color) || !same_size(depth) || !same_size(motion)) {
        ++outcomes[3];
        return;
    }

    const auto view = [](VideoCore::Image& image, vk::Format format, bool storage) {
        VideoCore::ImageViewInfo info{};
        info.format = format;
        info.is_storage = storage;
        return *image.FindView(info).image_view;
    };
    constexpr auto hdr_format = vk::Format::eB10G11R11UfloatPack32;
    const HostPasses::DlssPass::Target color_target{color->GetImage(),
                                                    view(*color, hdr_format, false), hdr_format};
    const HostPasses::DlssPass::Target depth_target{depth->GetImage(),
                                                    view(*depth, vk::Format::eR32Sfloat, false),
                                                    depth->info.pixel_format};
    constexpr auto motion_format = vk::Format::eR16G16Sfloat;
    const HostPasses::DlssPass::Target motion_target{
        motion->GetImage(), view(*motion, motion_format, false), motion_format};
    const HostPasses::DlssPass::Target output_target{
        output->GetImage(), view(*output, hdr_format, true), hdr_format};

    constexpr auto read_stage = vk::PipelineStageFlagBits2::eComputeShader;
    for (auto* image : {color, depth, motion}) {
        runtime.Transit(image, vk::ImageLayout::eGeneral, read_stage,
                        vk::AccessFlagBits2::eShaderRead);
    }
    runtime.Transit(output, vk::ImageLayout::eGeneral, read_stage,
                    vk::AccessFlagBits2::eShaderStorageWrite | vk::AccessFlagBits2::eShaderRead);
    scheduler.EndRendering();
    runtime.FlushBarriers();

    static const float cut_threshold = EnvFloat("NHLPORT_DLAA_CUT", 2.0f);
    float reprojection_change = 0.0f;
    for (u32 i = 0; i < 16; ++i) {
        const float identity = i % 5 == 0 ? 1.0f : 0.0f;
        reprojection_change = std::max(reprojection_change, std::abs(constants[20 + i] - identity));
    }
    const bool camera_cut = !(reprojection_change <= cut_threshold);
    if (Diag::Enabled()) {
        static u32 logged = 0;
        static std::array<float, 2> last_flags{};
        const std::array flags{constants[6], constants[11]};
        if ((camera_cut || flags != last_flags) && logged++ < 400) {
            LOG_INFO(Render_Vulkan,
                     "DLAA frame {} {}x{}: reprojection change {:.4f}{}, dw6 {} dw11 {}",
                     VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), size.width,
                     size.height, reprojection_change, camera_cut ? " (cut, history reset)" : "",
                     flags[0], flags[1]);
        }
        last_flags = flags;
    }

    static const float mv_sign_x = EnvFloat("NHLPORT_DLAA_MV_X", -0.5f);
    static const float mv_sign_y = EnvFloat("NHLPORT_DLAA_MV_Y", 0.5f);
    const bool applied = dlaa_pass->EvaluateDlaa(
        scheduler, size, color_target, depth_target, motion_target, output_target,
        jitter_sign * centre->first, jitter_sign * centre->second,
        mv_sign_x * float(size.width), mv_sign_y * float(size.height),
        reset_history || camera_cut, VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed));
    reset_history = false;
    if (applied && outcomes[0]++ % 3600 == 0) {
        LOG_INFO(Render_Vulkan, "DLAA jitter {:+.3f} {:+.3f}", centre->first, centre->second);
    }
    scheduler.InvalidateBoundPipelines();
}

void Rasterizer::BindDispatchIndirect(const ComputePipeline* pipeline, VAddr address, u32 offset,
                                      u32 size) {

    if (!BindResources(pipeline)) {
        return;
    }

    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        // nhlport trace: where the indirect arguments come from (host copy = stream path)
        const bool gpu = buffer_cache.IsRegionGpuModified(address + offset, size);
        std::string vals;
        if (!gpu) {
            u32 v[3] = {0, 0, 0};
            std::memcpy(v, std::bit_cast<const void*>(address + offset), std::min<u32>(size, 12));
            vals = fmt::format(" host-vals {} {} {}", v[0], v[1], v[2]);
        }
        VideoCore::Perf::DrawLog(fmt::format("dispi-args f{} addr {:#x} size {} {}{}",
                                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                             address + offset, size, gpu ? "gpu" : "host", vals));
    }
    const auto [buffer, base] = buffer_cache.ObtainBuffer(address + offset, size, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, base, size);
    bound_buffers.emplace_back(buffer, base, size, vk::AccessFlagBits2::eIndirectCommandRead);

    auto* writer = scheduler.OpWriter();
    if (needs_barrier) {
        runtime.FlushBarriers(writer);
    }

    if (writer) {
        scheduler.EndRendering(*writer);
        pipeline->BindResources(*writer, set_writes, push_data);
        scheduler.BindPipeline(*writer, vk::PipelineBindPoint::eCompute, pipeline->Handle());
        writer->dispatchIndirect(buffer->Handle(), base);
        scheduler.PublishStream();
    } else {
        scheduler.EndRendering();
        pipeline->BindResources(set_writes, push_data);
        const auto cmdbuf = scheduler.CommandBuffer();
        scheduler.BindPipeline(vk::PipelineBindPoint::eCompute, pipeline->Handle());
        cmdbuf.dispatchIndirect(buffer->Handle(), base);
    }
    DebugState.IncDispatch();
    if (pass_trace) [[unlikely]] {
        pass_trace->CommitBinds();
    }
    VerifyDispatchPacket(pipeline);

    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        LogDrawTrace("disp", pipeline, &pipeline->GetStage(Shader::SwStage::Compute));
        TraceGdsAfter(pipeline->GetStage(Shader::SwStage::Compute).pgm_hash);
    }
    ResetBindings(true);
}

u64 Rasterizer::Flush() {
    if (OnBindPrepare()) {
        DeferOp([this] { Flush(); }, 0, 0);
        return 0;
    }
    const Diag::BindScope scope;
    const u64 current_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    return current_tick;
}

void Rasterizer::Finish() {
    if (OnBindPrepare()) {
        DeferOp([this] { Finish(); }, 0, 0);
        DrainBind(BindDrain::Submit);
        return;
    }
    const Diag::BindScope scope;
    Diag::NoteBindDrain([] { return true; });
    scheduler.Finish();
}

void Rasterizer::OnSubmit() {
    if (OnBindPrepare()) {
        DeferOp([this] { OnSubmit(); }, 0, 0);
        return;
    }
    const Diag::BindScope scope;
    if (NativeIr::Rc2BindStatsEnabled() && native_ir) [[unlikely]] {
        native_ir->EndFrame(DebugState.GetFrameNum());
    }
    // nhlport (T1-03): sampler GC below destroys samplers immediately; queued packets may use them.
    scheduler.DrainCommandStream();
    if (std::this_thread::get_id() != bind_thread_id.load(std::memory_order_relaxed)) {
        pipeline_cache.TickDriverCacheSave();
    }
    buffer_cache.TickFrame();
    texture_cache.ProcessDownloadImages();
    texture_cache.RunGarbageCollector();
    runtime.TickFrame();
    // nhlport (TR P1-C): NHLPORT_OPT_PROTECT_STATS log, outside fault handlers and page locks.
    page_manager.LogProtectStatsIfDue();
}

void Rasterizer::PublishSharedVectors() {
    if (!Core::NativeRc2::SharedVectorNativeEnabled()) {
        return;
    }
    auto batches = Core::NativeRc2::TakeSharedVectorBatches();
    if (batches.empty()) {
        return;
    }
    RunOrdered([this, batches = std::move(batches)] {
        const Diag::BindScope scope;
        buffer_cache.ApplySharedVectorBatches(batches);
    });
}

void Rasterizer::ResolvePendingReadbacks(VAddr addr, u64 size) {
    if (OnBindPrepare()) {
        DeferOp([this, addr, size] { ResolvePendingReadbacks(addr, size); }, addr, size);
        return;
    }
    const Diag::BindScope scope;
    buffer_cache.ResolvePendingReadbacks(addr, size, true);
}

void Rasterizer::OnFence() {
    if (OnBindPrepare()) {
        DeferOp([this] { OnFence(); }, 0, 0);
        return;
    }
    const Diag::BindScope scope;
    texture_cache.ProcessDownloadImages();
}

void Rasterizer::EndNativePassCensusFrame(u64 flip) {
    if (native_ir) {
        native_ir->EndCensusFrame(flip);
    }
    if (NativeIr::PassTraceEnabled()) {
        if (!pass_trace) {
            pass_trace = std::make_unique<NativeIr::PassTrace>();
        }
        pass_trace->EndFlip(flip);
    }
}

bool Rasterizer::BeginNativePassTrace(u32 width, u32 height) {
    return pass_trace && pass_trace->BeginPass(width, height);
}

void Rasterizer::EndNativePassTrace() {
    if (pass_trace) {
        pass_trace->EndPass();
    }
}

void Rasterizer::NoteNativePassTraceWrite(const NativeIr::PassTraceWrite& write) {
    if (!pass_trace || !pass_trace->Active()) {
        return;
    }
    const auto& attachment = write.attachment;
    const auto id = VideoCore::ImageId{static_cast<u32>(attachment.image.handle - 1)};
    if (!texture_cache.IsImageRegistered(id)) {
        return;
    }
    const auto& image = texture_cache.PeekImage(id);
    if (image.image_uid != attachment.trace_image_uid ||
        image.GetImage() != attachment.image.image) {
        // Do not attribute a stale or replaced attachment using the slot's current uid.
        return;
    }
    u64 vs = 0;
    u64 ps = 0;
    if (write.graphics && write.graphics->backend) {
        const auto* pipeline = static_cast<const GraphicsPipeline*>(write.graphics->backend);
        const auto stages = pipeline->GetStages();
        if (const auto* info = stages[static_cast<u32>(Shader::SwStage::Vertex)]) {
            vs = info->pgm_hash;
        }
        if (const auto* info = stages[static_cast<u32>(Shader::SwStage::Fragment)]) {
            ps = info->pgm_hash;
        }
    }
    pass_trace->Write(write, image.image_uid,
                      reinterpret_cast<u64>(static_cast<VkImage>(attachment.image.image)),
                      image.info.guest_address, image.info.guest_size, vs, ps);
}

bool Rasterizer::BindResources(const Pipeline* pipeline, bool native_ir_draw) {
    if (pass_trace) [[unlikely]] {
        pass_trace->BeginBinds(native_ir_draw, pipeline->IsCompute());
    }
    if (pipeline->IsCompute()) {
        // nhlport: dispatches replaced by emulator fast paths are counted per kind for the
        // diagnostic log; they are intentional, not failures.
        if (IsComputeImageCopy(pipeline)) {
            Diag::C::cs_image_copy.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (IsComputeMetaClear(pipeline)) {
            Diag::C::cs_meta_clear.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (IsComputeImageClear(pipeline)) {
            Diag::C::cs_image_clear.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }

    set_write_index = 0;
    set_writes.clear();
    buffer_infos.clear();
    image_infos.clear();

    bool uses_dma = false;

    // Bind resource buffers and textures.
    Shader::Backend::Bindings binding{};
    push_data = bind_res->push_data;
    buffer_cache.BeginStreamBatch();
    u32 stage_index = 0;
    for (const auto* stage : pipeline->GetStages()) {
        const auto& sharps = bind_res->stages[stage_index++];
        if (!stage) {
            continue;
        }
        set_writes.resize(set_writes.size() + stage->buffers.size() + stage->images.size() +
                          stage->samplers.size());
        BindBuffers(*stage, sharps, binding, push_data);
        BindTextures(*stage, sharps, binding);
        uses_dma |= stage->uses_dma;
    }
    buffer_cache.EndStreamBatch();

    if (uses_dma) {
        buffer_cache.SynchronizeDmaBuffers();
    }

    return true;
}

void Rasterizer::BindVertexBuffers(const VertexPacket& packet) {
    const auto& attributes = packet.attributes;
    const auto& bindings = packet.bindings;
    const auto& guest_buffers = packet.guest_buffers;

    if (instance.IsVertexInputDynamicState()) {
        // Update current vertex inputs (recorded in the draw tail).
        pending_binds.vertex_input = true;
        pending_binds.bindings = bindings;
        pending_binds.attributes = attributes;
        if (!defer_binds) {
            RecordPendingBinds();
        }
    }

    if (bindings.empty()) {
        // If there are no bindings, there is nothing further to do.
        return;
    }

    struct BufferRange {
        VAddr base_address;
        VAddr end_address;
        const VideoCore::Buffer* buffer;
        u64 offset;

        [[nodiscard]] size_t GetSize() const {
            return end_address - base_address;
        }
    };

    // Build list of ranges covering the requested buffers
    VertexInputs<BufferRange> ranges{};
    for (const auto& buffer : guest_buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            ranges.emplace_back(buffer.base_address, buffer.base_address + buffer.GetSize());
        }
    }

    // Merge connecting ranges together
    VertexInputs<BufferRange> ranges_merged{};
    if (!ranges.empty()) {
        std::ranges::sort(ranges, [](const BufferRange& lhv, const BufferRange& rhv) {
            return lhv.base_address < rhv.base_address;
        });
        ranges_merged.emplace_back(ranges[0]);
        for (auto range : ranges) {
            auto& prev_range = ranges_merged.back();
            if (prev_range.end_address < range.base_address) {
                ranges_merged.emplace_back(range);
            } else {
                prev_range.end_address = std::max(prev_range.end_address, range.end_address);
            }
        }
    }

    // Map buffers for merged ranges
    for (auto& range : ranges_merged) {
        const u64 size = memory->ClampRangeSize(range.base_address, range.GetSize());
        std::tie(range.buffer, range.offset) =
            buffer_cache.ObtainBuffer(range.base_address, size, false);
        needs_barrier |= runtime.IsBufferAccessed(range.buffer, range.offset, size);
        bound_buffers.emplace_back(range.buffer, range.offset, size,
                                   vk::AccessFlagBits2::eVertexAttributeRead);
    }

    // Bind vertex buffers
    VertexInputs<vk::Buffer> host_buffers;
    VertexInputs<vk::DeviceSize> host_offsets;
    VertexInputs<vk::DeviceSize> host_sizes;
    VertexInputs<vk::DeviceSize> host_strides;
    for (const auto& buffer : guest_buffers) {
        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            const auto host_buffer_info =
                std::ranges::find_if(ranges_merged, [&](const BufferRange& range) {
                    return buffer.base_address >= range.base_address &&
                           buffer.base_address < range.end_address;
                });
            ASSERT(host_buffer_info != ranges_merged.cend());
            host_buffers.emplace_back(host_buffer_info->buffer->Handle());
            host_offsets.push_back(host_buffer_info->offset + buffer.base_address -
                                   host_buffer_info->base_address);
        } else {
            host_buffers.emplace_back(VK_NULL_HANDLE);
            host_offsets.push_back(0);
        }
        host_sizes.push_back(buffer.GetSize());
        host_strides.push_back(buffer.GetStride());
    }

    pending_binds.vertex_buffers = true;
    pending_binds.vertex_buffers2 = !instance.IsVertexInputDynamicState();
    pending_binds.buffers = host_buffers;
    pending_binds.offsets = host_offsets;
    pending_binds.sizes = host_sizes;
    pending_binds.strides = host_strides;
    if (!defer_binds) {
        RecordPendingBinds();
    }
}

void Rasterizer::RecordPendingBinds() {
    auto& p = pending_binds;
    if (!p.vertex_input && !p.vertex_buffers && !p.index) {
        return;
    }
    auto cmdbuf = scheduler.CommandBuffer();
    RecordPendingBinds(cmdbuf);
}

template <typename Cmd>
void Rasterizer::RecordPendingBinds(Cmd& cmdbuf) {
    auto& p = pending_binds;
    if (p.vertex_input) {
        cmdbuf.setVertexInputEXT(p.bindings, p.attributes);
        p.vertex_input = false;
    }
    if (p.vertex_buffers) {
        const auto num_buffers = static_cast<u32>(p.buffers.size());
        if (p.vertex_buffers2) {
            cmdbuf.bindVertexBuffers2(0, num_buffers, p.buffers.data(), p.offsets.data(),
                                      p.sizes.data(), p.strides.data());
        } else {
            cmdbuf.bindVertexBuffers(0, num_buffers, p.buffers.data(), p.offsets.data());
        }
        p.vertex_buffers = false;
    }
    if (p.index) {
        cmdbuf.bindIndexBuffer(p.index_buffer, p.index_offset, p.index_type);
        p.index = false;
    }
}

void Rasterizer::BindIndexBuffer(const DrawPacket& packet) {
    const u32 index_buffer_size = packet.index_buffer_size;
    const auto [buffer, offset] =
        buffer_cache.ObtainBuffer(packet.index_address, index_buffer_size, false);
    needs_barrier |= runtime.IsBufferAccessed(buffer, offset, index_buffer_size);
    bound_buffers.emplace_back(buffer, offset, index_buffer_size, vk::AccessFlagBits2::eIndexRead);

    pending_binds.index = true;
    pending_binds.index_buffer = buffer->Handle();
    pending_binds.index_offset = offset;
    pending_binds.index_type = packet.index_type;
    if (!defer_binds) {
        RecordPendingBinds();
    }
}

// nhlport: one line per draw / dispatch while the frame trace's draw window is active: GPU frame
// index, pipeline identity, colour/depth targets and every image bound to the shaders.
// nhlport: write the GPU copy of the requested buffer ranges (captures/dumpbuffer) as raw files.
void Rasterizer::DumpBuffers() {
    std::vector<std::pair<u64, u32>> reqs;
    {
        std::scoped_lock lk{VideoCore::Perf::dump_mutex};
        reqs.swap(VideoCore::Perf::dump_buffer_reqs);
    }
    VideoCore::Perf::dump_buffer_pending.store(0, std::memory_order_relaxed);
    for (const auto& [addr, size] : reqs) {
        if (addr == 0 || size == 0 || !memory->IsValidMapping(addr, size)) {
            LOG_WARNING(Render, "buffer dump: {:#x}+{} is not mapped", addr, size);
            continue;
        }
        const bool gpu_modified = buffer_cache.IsRegionGpuModified(addr, size);
        const auto [buffer, offset] = buffer_cache.ObtainBuffer(addr, size, false);
        auto& staging_pool = runtime.GetStagingPool();
        const auto staging = staging_pool.Request(size, VideoCore::MemoryType::HostCached, 4);
        const vk::BufferCopy copy = {
            .srcOffset = offset,
            .dstOffset = staging.offset,
            .size = size,
        };
        const std::array copies{copy};
        runtime.CopyBuffer(buffer, staging.buffer, copies);
        scheduler.Finish();
        staging.buffer->Invalidate(staging.offset, size);
        const auto path = Common::FS::GetUserPath(Common::FS::PathType::CapturesDir) /
                          fmt::format("buf_{:#x}_{}_f{}.raw", addr, size,
                                      VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed));
        Common::FS::IOFile file{path, Common::FS::FileAccessMode::Create};
        file.WriteSpan(std::span<const u8>{staging.mapped, size});
        LOG_WARNING(Render, "buffer dump: {:#x}+{} gpu_modified {} -> {}", addr, size, gpu_modified,
                    path.string());
    }
}

// nhlport: write the bound images listed in captures/dumpimage as raw files (once each).
void Rasterizer::DumpBoundImages() {
    std::vector<u64> addrs;
    std::vector<u32> draws;
    std::vector<u32> widths;
    {
        std::scoped_lock lk{VideoCore::Perf::dump_mutex};
        addrs = VideoCore::Perf::dump_image_addrs;
        draws = VideoCore::Perf::dump_image_draws;
        widths = VideoCore::Perf::dump_image_widths;
    }
    for (const auto image_id : bound_images) {
        auto& image = texture_cache.GetImage(image_id);
        const u64 address = image.info.guest_address;
        const auto it = std::find(addrs.begin(), addrs.end(), address);
        if (it == addrs.end()) {
            continue;
        }
        const size_t index = size_t(it - addrs.begin());
        const u32 wanted = index < draws.size() ? draws[index] : 0u;
        if (index < widths.size() && widths[index] != 0 && widths[index] != image.info.size.width) {
            continue;
        }
        if (wanted != 0) {
            // count draws that render into the image; dump after the N-th one of a frame
            if (!image.binding.is_target ||
                VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed) <
                    VideoCore::Perf::dump_start_frame.load(std::memory_order_relaxed)) {
                continue;
            }
            std::scoped_lock lk{VideoCore::Perf::dump_mutex};
            if (index < VideoCore::Perf::dump_image_draws.size() &&
                --VideoCore::Perf::dump_image_draws[index] != 0) {
                continue;
            }
        }
        texture_cache.DumpImage(image_id);
        std::scoped_lock lk{VideoCore::Perf::dump_mutex};
        const auto pos = std::find(VideoCore::Perf::dump_image_addrs.begin(),
                                   VideoCore::Perf::dump_image_addrs.end(), address);
        if (pos != VideoCore::Perf::dump_image_addrs.end()) {
            const size_t i = size_t(pos - VideoCore::Perf::dump_image_addrs.begin());
            VideoCore::Perf::dump_image_addrs.erase(pos);
            if (i < VideoCore::Perf::dump_image_draws.size()) {
                VideoCore::Perf::dump_image_draws.erase(VideoCore::Perf::dump_image_draws.begin() + i);
            }
            if (i < VideoCore::Perf::dump_image_widths.size()) {
                VideoCore::Perf::dump_image_widths.erase(VideoCore::Perf::dump_image_widths.begin() +
                                                         i);
            }
        }
        VideoCore::Perf::dump_pending.store(u32(VideoCore::Perf::dump_image_addrs.size()),
                                            std::memory_order_relaxed);
    }
}

void Rasterizer::LogDrawTrace(const char* kind, const void* pipeline, const Shader::Info* cs_info) {
    std::string line = fmt::format("dl f{} {} p={:#x} clr={:#x}", VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                   kind, reinterpret_cast<uintptr_t>(pipeline), trace_clear_mask);
    {
        const auto& regs = liverpool->regs;
        if (kind[0] == 'd' && kind[1] == 'i') { // disp
            const auto& cs = liverpool->GetCsRegs();
            line += fmt::format(" dim=[{} {} {}] tg=[{} {} {}] ud=[", cs.dim_x, cs.dim_y, cs.dim_z,
                                +cs.num_thread_x.full, +cs.num_thread_y.full, +cs.num_thread_z.full);
            for (u32 i = 0; i < 16; ++i) {
                line += fmt::format("{}{:x}", i ? " " : "", cs.user_data[i]);
            }
            line += "]";
            // constant / storage buffers of the compute shader with the first dwords of the small
            // read-only ones (constant blocks: output sizes, scales, ...)
            if (cs_info) {
                line += fmt::format(" hash={:#x}", cs_info->pgm_hash);
                for (const auto& desc : cs_info->buffers) {
                    const auto sharp = desc.GetSharp(*cs_info);
                    const VAddr addr = sharp.base_address;
                    const u32 size = sharp.GetSize();
                    line += fmt::format(" cb=[{:#x} {} {}", addr, size, desc.is_written ? "w" : "r");
                    if (!desc.is_written && size <= 1024 && addr != 0 &&
                        memory->IsValidMapping(addr, size)) {
                        const u32 n = std::min<u32>(size / 4, 96);
                        const u32* dw = std::bit_cast<const u32*>(addr);
                        line += ":";
                        for (u32 i = 0; i < n; ++i) {
                            line += fmt::format(" {:x}", dw[i]);
                        }
                    }
                    line += "]";
                }
                // nhlport trace: the flattened shader resource table as the shader reads it
                if (cs_info->flattened_ud_buf.size() > 16) {
                    line += " srt=[";
                    const u32 n = std::min<u32>(u32(cs_info->flattened_ud_buf.size()), 80);
                    for (u32 i = 16; i < n; ++i) {
                        line += fmt::format("{}{:x}", i > 16 ? " " : "", cs_info->flattened_ud_buf[i]);
                    }
                    line += "]";
                }
            }
        } else {
            const auto& vp = regs.viewports[0];
            const auto& vc = regs.viewport_control;
            const float xs = vc.xscale_enable ? vp.xscale : 1.f;
            const float ys = vc.yscale_enable ? vp.yscale : 1.f;
            const float xo = vc.xoffset_enable ? vp.xoffset : 0.f;
            const float yo = vc.yoffset_enable ? vp.yoffset : 0.f;
            line += fmt::format(" vp=[{:.0f} {:.0f} {:.0f} {:.0f}] sc=[{} {} {} {}] n={} i={}", xo - xs, yo - ys,
                                xs * 2.f, ys * 2.f, regs.screen_scissor.top_left_x,
                                regs.screen_scissor.top_left_y, regs.screen_scissor.bottom_right_x,
                                regs.screen_scissor.bottom_right_y, regs.num_indices,
                                regs.num_instances.NumInstances());
            const auto& vsc = regs.viewport_scissors[0];
            const auto& gsc = regs.generic_scissor;
            const auto& wsc = regs.window_scissor;
            line += fmt::format(" vsc=[{} {} {} {}] gsc=[{} {} {} {}] wsc=[{} {} {} {}]", +vsc.top_left_x,
                                +vsc.top_left_y, +vsc.bottom_right_x, +vsc.bottom_right_y, +gsc.top_left_x,
                                +gsc.top_left_y, +gsc.bottom_right_x, +gsc.bottom_right_y, +wsc.top_left_x,
                                +wsc.top_left_y, +wsc.bottom_right_x, +wsc.bottom_right_y);
        }
    }
    for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        const auto& [image_id, desc] = cb_descs[cb];
        if (!image_id || !(trace_mrt_mask & (1u << cb))) {
            continue;
        }
        const auto& i = texture_cache.GetImage(image_id).info;
        const VAddr cmask = liverpool->regs.color_buffers[cb].CmaskAddress();
        line += fmt::format(" rt{}=[id {} {:#x} {} {}x{} m{} l{} cm={:#x}:{}]", cb, image_id.index,
                            desc.info.guest_address, vk::to_string(desc.info.pixel_format),
                            desc.info.size.width, desc.info.size.height, i.resources.levels,
                            i.resources.layers, cmask, texture_cache.IsMeta(cmask) ? "m" : "-");
    }
    if (db_desc.image_id) {
        line += fmt::format(" db=[id {} {:#x} {} {}x{}]", db_desc.image_id.index, db_desc.desc.info.guest_address,
                            vk::to_string(db_desc.desc.info.pixel_format), db_desc.desc.info.size.width,
                            db_desc.desc.info.size.height);
    }
    {
        const auto& db = liverpool->regs.depth_buffer;
        if (db.DepthValid() || db.DepthWriteValid()) {
            line += fmt::format(" zrw=[{:#x} {:#x} s {:#x} {:#x} rc {:#x} ro {:#x} cc {}]",
                                db.DepthAddress(), db.DepthWriteAddress(), db.StencilAddress(),
                                db.StencilWriteAddress(),
                                std::bit_cast<u32>(liverpool->regs.depth_render_control),
                                std::bit_cast<u32>(liverpool->regs.depth_render_override),
                                u32(liverpool->regs.color_control.mode));
        }
        static const u32 find_value = [] {
            const char* e = std::getenv("NHLPORT_FIND_REG");
            return e ? u32(std::strtoul(e, nullptr, 16)) : 0u;
        }();
        if (find_value != 0) {
            for (u32 r = 0; r < AmdGpu::Regs::NumRegs; ++r) {
                if (liverpool->regs.reg_array[r] == find_value) {
                    line += fmt::format(" reg[{:#x}]", r);
                }
            }
        }
    }
    if (kind[0] == 'd' && kind[1] == 'r') {
        const auto* gp = static_cast<const GraphicsPipeline*>(pipeline);
        line += fmt::format(" vs={:#x}", gp->GetStage(Shader::SwStage::Vertex).pgm_hash);
        VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
        VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
        VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
        VertexInputs<AmdGpu::Buffer> guest_buffers;
        gp->GetVertexInputs(attributes, bindings, divisors, guest_buffers,
                            liverpool->regs.vgt_instance_step_rate_0,
                            liverpool->regs.vgt_instance_step_rate_1);
        for (const auto& a : attributes) {
            line += fmt::format(" va=[l{} b{} {} +{}]", a.location, a.binding, vk::to_string(a.format),
                                a.offset);
        }
        for (size_t i = 0; i < guest_buffers.size(); ++i) {
            const auto& vb = guest_buffers[i];
            const VAddr addr = vb.base_address;
            const u32 size = vb.GetSize();
            const u32 stride = i < bindings.size() ? bindings[i].stride : 0;
            line += fmt::format(" vb=[{:#x} s{} {}", addr, stride, size);
            if (addr != 0 && size != 0 && memory->IsValidMapping(addr, std::min<u32>(size, 256))) {
                const u32 n = std::min<u32>(size / 4, 64);
                const u32* dw = std::bit_cast<const u32*>(addr);
                line += ":";
                for (u32 k = 0; k < n; ++k) {
                    line += fmt::format(" {:x}", dw[k]);
                }
            }
            line += "]";
        }
        {
            const auto& vs_info = gp->GetStage(Shader::SwStage::Vertex);
            for (const auto& desc : vs_info.buffers) {
                const auto sharp = desc.GetSharp(vs_info);
                line += fmt::format(" vsb=[{:#x} st{} {} df{} nf{}{}", sharp.base_address,
                                    sharp.GetStride(), sharp.GetSize(), u32(sharp.GetDataFmt()),
                                    u32(sharp.GetNumberFmt()), desc.is_written ? " w" : "");
                // first 128 bytes (the vertices of small UI quads start at index 0)
                const VAddr vaddr = sharp.base_address;
                const u32 vbytes = std::min<u32>(sharp.GetSize(), 128);
                if (vaddr != 0 && vbytes >= 4 && memory->IsValidMapping(vaddr, vbytes)) {
                    const u32* dw = std::bit_cast<const u32*>(vaddr);
                    line += ":";
                    for (u32 k = 0; k < vbytes / 4; ++k) {
                        line += fmt::format(" {:x}", dw[k]);
                    }
                }
                line += "]";
            }
            const auto& ir = liverpool->regs;
            const VAddr ib = ir.index_base_address.Address<VAddr>();
            const u32 ni = ir.num_indices;
            line += fmt::format(" ib=[{:#x} n{} {}", ib, ni,
                                ir.index_buffer_type.index_type == AmdGpu::IndexType::Index16 ? "u16" : "u32");
            if (ib != 0 && ni != 0 && memory->IsValidMapping(ib, 64)) {
                line += ":";
                if (ir.index_buffer_type.index_type == AmdGpu::IndexType::Index16) {
                    const u16* ix = std::bit_cast<const u16*>(ib);
                    for (u32 k = 0; k < std::min<u32>(ni, 12); ++k) {
                        line += fmt::format(" {}", ix[k]);
                    }
                } else {
                    const u32* ix = std::bit_cast<const u32*>(ib);
                    for (u32 k = 0; k < std::min<u32>(ni, 12); ++k) {
                        line += fmt::format(" {}", ix[k]);
                    }
                }
            }
            line += "]";
        }
        const auto& r = liverpool->regs;
        const auto& vp0 = r.viewports[0];
        line += fmt::format(" vz=[{:.6g} {:.6g} {}{}] dc=[{}{} f{} cs{}]", vp0.zscale, vp0.zoffset,
                            u32(r.viewport_control.zscale_enable),
                            u32(r.viewport_control.zoffset_enable), u32(r.depth_control.depth_enable),
                            u32(r.depth_control.depth_write_enable), u32(r.depth_control.depth_func),
                            u32(r.clipper_control.clip_space));
    }
    if (kind[0] == 'd' && kind[1] == 'r' && cs_info) {
        const auto& bc = liverpool->regs.blend_control[0];
        line += fmt::format(" ps={:#x} bl=[{} s{} d{} f{} as{} ad{} af{} sep{}]", cs_info->pgm_hash,
                            u32(bc.enable), u32(bc.color_src_factor), u32(bc.color_dst_factor),
                            u32(bc.color_func), u32(bc.alpha_src_factor), u32(bc.alpha_dst_factor),
                            u32(bc.alpha_func), u32(bc.separate_alpha_blend));
        for (const auto& desc : cs_info->buffers) {
            const auto sharp = desc.GetSharp(*cs_info);
            const VAddr addr = sharp.base_address;
            const u32 size = sharp.GetSize();
            if (desc.is_written || size == 0 || size > 256 || addr == 0 ||
                !memory->IsValidMapping(addr, size)) {
                continue;
            }
            line += fmt::format(" cb=[{:#x} {} r:", addr, size);
            const u32 n = std::min<u32>(size / 4, 32);
            const u32* dw = std::bit_cast<const u32*>(addr);
            for (u32 i = 0; i < n; ++i) {
                line += fmt::format(" {:x}", dw[i]);
            }
            line += "]";
        }
    }
    if (cs_info) {
        for (const auto& desc : cs_info->images) {
            const auto sharp = desc.GetSharp(*cs_info);
            line += fmt::format(" t=[{:#x} {}x{} p{} f{} n{} t{}{}]", sharp.Address(),
                                +sharp.width + 1, +sharp.height + 1, +sharp.pitch + 1,
                                u32(sharp.GetDataFmt()), u32(sharp.GetNumberFmt()),
                                u32(sharp.GetType()), desc.is_written ? " w" : "");
        }
    }
    for (const auto image_id : bound_images) {
        const auto& i = texture_cache.GetImage(image_id).info;
        line += fmt::format(" b=[id {} {:#x} {} {}x{} m{} l{} d{}]", image_id.index, i.guest_address,
                            vk::to_string(i.pixel_format), i.size.width, i.size.height, i.resources.levels,
                            i.resources.layers, u32(i.props.is_depth));
    }
    VideoCore::Perf::draw_index.fetch_add(1, std::memory_order_relaxed);
    VideoCore::Perf::DrawLog(std::move(line));
}

// nhlport: hotkey capture: raw dump of every image bound to the current dispatch (UI composite).
// nhlport trace: GDS counters once the GPU has executed everything recorded so far
void Rasterizer::TraceGdsAfter(u64 pgm_hash) {
    static constexpr u64 watched[] = {0x172839d0ull, 0x55714361ull, 0xe7e4752cull, 0xccd3f3b4ull,
                                      0xa5821966ull, 0xeab78653ull, 0xf85763dcull, 0x5fddf9ecull};
    if (std::find(std::begin(watched), std::end(watched), pgm_hash) == std::end(watched)) {
        return;
    }
    scheduler.Finish();
    const auto* gds = buffer_cache.GetGdsBuffer();
    const u32* dw = std::bit_cast<const u32*>(gds->mapped_data.data());
    std::string dws;
    for (u32 i = 0; i < 16; ++i) {
        dws += fmt::format("{}{}", i ? " " : "", dw[i]);
    }
    VideoCore::Perf::DrawLog(fmt::format("gds-after f{} hash={:#x} dw0-15 [{}]",
                                         VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                         pgm_hash, dws));
}

void Rasterizer::DumpAllBoundImages() {
    u32 count = 0;
    for (const auto image_id : bound_images) {
        texture_cache.DumpImage(image_id);
        ++count;
    }
    {
        // nhlport trace: the GDS contents (tile list counters) once the GPU is idle
        scheduler.Finish();
        const auto* gds = buffer_cache.GetGdsBuffer();
        const auto path = Common::FS::GetUserPath(Common::FS::PathType::CapturesDir) /
                          fmt::format("gds_f{}.bin", VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed));
        Common::FS::IOFile file{path, Common::FS::FileAccessMode::Create};
        file.WriteSpan(std::span<const u8>{gds->mapped_data.data(), gds->mapped_data.size()});
        std::string dws;
        const u32* dw = std::bit_cast<const u32*>(gds->mapped_data.data());
        for (u32 i = 0; i < 24; ++i) {
            dws += fmt::format("{}{}", i ? " " : "", dw[i]);
        }
        VideoCore::Perf::DrawLog(fmt::format("gds f{} dw0-23 [{}]",
                                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed), dws));
    }
    std::string line = fmt::format("dump-cs f{} hash={:#x} images={}",
                                   VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                   last_dispatch_hash, count);
    LOG_WARNING(Render, "{}", line);
    if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        VideoCore::Perf::DrawLog(std::move(line));
    }
}

void Rasterizer::ResetBindings(bool is_compute) {
    if (VideoCore::Perf::dump_pending.load(std::memory_order_relaxed) != 0) {
        DumpBoundImages();
    }
    // The dump waits for the draw log to be active so the dumped frame is the logged one.
    if (is_compute && last_dispatch_hash != 0 &&
        VideoCore::Perf::draw_trace.load(std::memory_order_relaxed) != 0 &&
        Diag::CaptureMatchesDispatch(last_dispatch_hash)) {
        DumpAllBoundImages();
        VideoCore::Perf::dump_cs_pending.store(0, std::memory_order_relaxed);
    }
    last_dispatch_hash = 0;
    if (VideoCore::Perf::dump_buffer_pending.load(std::memory_order_relaxed) != 0) {
        DumpBuffers();
    }
    for (auto& image_id : bound_images) {
        texture_cache.GetImage(image_id).binding = {};
    }
    for (const auto [buffer, offset, size, src_access] : bound_buffers) {
        const auto dst_stage = is_compute ? vk::PipelineStageFlagBits2::eComputeShader
                                          : vk::PipelineStageFlagBits2::eAllGraphics;
        runtime.AccessBuffer(buffer, offset, size, dst_stage, src_access);
    }
    bound_images.clear();
    bound_buffers.clear();
    needs_barrier = false;
}

bool Rasterizer::IsComputeMetaClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Most of the time when a metadata is updated with a shader it gets cleared. It means
    // we can skip the whole dispatch and update the tracked state instead. Also, it is not
    // intended to be consumed and in such rare cases (e.g. HTile introspection, CRAA) we
    // will need its full emulation anyways.
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);

    // Assume if a shader reads metadata, it is a copy shader.
    for (const auto& desc : info.buffers) {
        const VAddr address = bind_res->stages[0].buffers[&desc - info.buffers.data()].base_address;
        if (!desc.IsSpecial() && !desc.is_written && texture_cache.IsMeta(address)) {
            return false;
        }
    }

    // Metadata surfaces are tiled and thus need address calculation to be written properly.
    // If a shader wants to encode HTILE, for example, from a depth image it will have to compute
    // proper tile address from dispatch invocation id. This address calculation contains an xor
    // operation so use it as a heuristic for metadata writes that are probably not clears.
    if (!info.has_bitwise_xor) {
        // Assume if a shader writes metadata without address calculation, it is a clear shader.
        for (const auto& desc : info.buffers) {
            const VAddr address = bind_res->stages[0].buffers[&desc - info.buffers.data()].base_address;
            if (!desc.IsSpecial() && desc.is_written && texture_cache.ClearMeta(address)) {
                // Assume all slices were updates
                LOG_TRACE(Render_Vulkan, "Metadata update skipped");
                if (VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
                    VideoCore::Perf::DrawLog(fmt::format("meta-cs-clear f{} @ {:#x} p={:#x}",
                                                         VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                                         address, reinterpret_cast<uintptr_t>(pipeline)));
                }
                if (Diag::Enabled()) {
                    const auto& cs_pgm = *bind_cs;
                    Diag::NoteComputeShortcut(
                        "meta-clear", info.pgm_hash, address,
                        fmt::format("{} @ {:#x} marked cleared instead of running the shader; "
                                    "dispatch [{}x{}x{}] threads [{}x{}x{}], {} buffers",
                                    texture_cache.DescribeMeta(address), address, cs_pgm.dim_x,
                                    cs_pgm.dim_y, cs_pgm.dim_z, cs_pgm.num_thread_x.full,
                                    cs_pgm.num_thread_y.full, cs_pgm.num_thread_z.full,
                                    info.buffers.size()));
                }
                return true;
            }
        }
    }
    return false;
}

bool Rasterizer::IsComputeImageCopy(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = *bind_cs;
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() < 2 || info.buffers.size() > 3 ||
        !info.images.empty()) {
        return false;
    }

    // Those 2 buffers must both be formatted. One must be source and another destination.
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (!desc0.is_formatted || !desc1.is_formatted || desc0.is_written == desc1.is_written) {
        return false;
    }
    if (info.buffers.size() == 3 && info.buffers[2].buffer_type != Shader::BufferType::Flatbuf) {
        return false;
    }

    // Buffers must have the same size and each thread of the dispatch must copy 1 dword of data
    const AmdGpu::Buffer buf0 = bind_res->stages[0].buffers[0];
    const AmdGpu::Buffer buf1 = bind_res->stages[0].buffers[1];
    if (buf0.GetSize() != buf1.GetSize() || cs_pgm.dim_x != (buf0.GetSize() / 256)) {
        return false;
    }

    // Find images the buffer alias
    const auto image0_id = texture_cache.FindImageFromRange(buf0.base_address, buf0.GetSize());
    if (!image0_id) {
        return false;
    }
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image copy must be valid
    VideoCore::Image& image0 = texture_cache.GetImage(image0_id);
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image0.info.guest_size != image1.info.guest_size ||
        image0.info.pitch != image1.info.pitch || image0.info.guest_size != buf0.GetSize() ||
        image0.info.num_bits != image1.info.num_bits) {
        return false;
    }

    // Perform image copy
    VideoCore::Image& src_image = desc0.is_written ? image1 : image0;
    VideoCore::Image& dst_image = desc0.is_written ? image0 : image1;
    if (Diag::Enabled()) {
        Diag::NoteComputeShortcut(
            "image-copy", info.pgm_hash, dst_image.info.guest_address,
            fmt::format("{}x{} {} @ {:#x} -> {}x{} {} @ {:#x} ({} KB) done as a Vulkan image copy",
                        src_image.info.size.width, src_image.info.size.height,
                        vk::to_string(src_image.info.pixel_format), src_image.info.guest_address,
                        dst_image.info.size.width, dst_image.info.size.height,
                        vk::to_string(dst_image.info.pixel_format), dst_image.info.guest_address,
                        src_image.info.guest_size >> 10));
    }
    runtime.CopyColorAndDepth(&src_image, &dst_image);
    return true;
}

bool Rasterizer::IsComputeImageClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = *bind_cs;
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() < 2 || info.buffers.size() > 3 ||
        !info.images.empty()) {
        return false;
    }

    // From those 2 buffers, first must hold the clear vector and second the image being cleared
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (desc0.is_formatted || !desc1.is_formatted || desc0.is_written || !desc1.is_written) {
        return false;
    }
    if (info.buffers.size() == 3 && info.buffers[2].buffer_type != Shader::BufferType::Flatbuf) {
        return false;
    }

    // First buffer must have size of vec4 and second the size of a single layer
    const AmdGpu::Buffer buf0 = bind_res->stages[0].buffers[0];
    const AmdGpu::Buffer buf1 = bind_res->stages[0].buffers[1];
    const u32 buf1_bpp = AmdGpu::NumBitsPerBlock(buf1.GetDataFmt());
    if (buf0.GetSize() != 16 || (cs_pgm.dim_x * 128ULL * (buf1_bpp / 8)) != buf1.GetSize()) {
        return false;
    }

    // Find image the buffer alias
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image clear must be valid
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image1.info.guest_size != buf1.GetSize() || image1.info.num_bits != buf1_bpp ||
        image1.info.props.is_depth) {
        return false;
    }

    // Perform image clear
    const float* values = reinterpret_cast<float*>(buf0.base_address);
    const vk::ClearValue clear = {
        .color = {.float32 = std::array<float, 4>{values[0], values[1], values[2], values[3]}},
    };
    const VideoCore::SubresourceRange range = {
        .base =
            {
                .level = 0,
                .layer = 0,
            },
        .extent = image1.info.resources,
    };
    if (Diag::Enabled()) {
        Diag::NoteComputeShortcut(
            "image-clear", info.pgm_hash, image1.info.guest_address,
            fmt::format("{}x{} {} mips {} layers {} @ {:#x} cleared to ({:.3f}, {:.3f}, {:.3f}, "
                        "{:.3f}) with vkCmdClearColorImage",
                        image1.info.size.width, image1.info.size.height,
                        vk::to_string(image1.info.pixel_format), image1.info.resources.levels,
                        image1.info.resources.layers, image1.info.guest_address, values[0],
                        values[1], values[2], values[3]));
    }
    runtime.ClearImage(&image1, range, clear);
    return true;
}

void Rasterizer::BindBuffers(const Shader::Info& stage, const StageResources& sharps,
                             Shader::Backend::Bindings& binding, Shader::PushData& push_data) {
    const Diag::BindPhaseTimer timer{Diag::BindPhase::Buffers};
    Diag::CountProfile(Diag::C::draw_profile.bound_buffers, stage.buffers.size());
    const u64 alignment = instance.StorageMinAlignment();
    for (const auto& desc : stage.buffers) {
        Diag::BufferStepTimer steps;
        const auto src_access =
            vk::AccessFlagBits2::eShaderRead |
            (desc.is_written ? vk::AccessFlagBits2::eShaderWrite : vk::AccessFlagBits2::eNone);
        if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::GdsBuffer) {
                const auto* gds_buf = buffer_cache.GetGdsBuffer();
                buffer_infos.emplace_back(gds_buf->Handle(), 0, gds_buf->SizeBytes());
                needs_barrier |=
                    runtime.IsBufferAccessed(gds_buf, 0, gds_buf->SizeBytes(), desc.is_written);
                bound_buffers.emplace_back(gds_buf, 0, gds_buf->SizeBytes(), src_access);
            } else if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                auto& vk_buffer = buffer_cache.GetStreamBuffer();
                const u32 ubo_size = sharps.flatbuf.size() * sizeof(u32);
                const u64 offset =
                    vk_buffer.Copy(sharps.flatbuf.data(), ubo_size, alignment);
                buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
            } else if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                // Permutations compiled without enabled planes never read the buffer, so the
                // declared binding is satisfied with a null descriptor instead of a copy.
                if (!bind_res->clip_planes_enabled) {
                    buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
                } else {
                    auto& vk_buffer = buffer_cache.GetStreamBuffer();
                    const auto& planes = bind_res->clip_planes;
                    const u32 ubo_size = static_cast<u32>(sizeof(planes));
                    const u64 offset = vk_buffer.Copy(planes.data(), ubo_size, alignment);
                    buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
                }
            } else if (desc.buffer_type == Shader::BufferType::BdaPagetable) {
                const auto* bda_buffer = buffer_cache.GetBdaPageTableBuffer();
                buffer_infos.emplace_back(bda_buffer->Handle(), 0, bda_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::FaultBuffer) {
                const auto* fault_buffer = buffer_cache.GetFaultBuffer();
                buffer_infos.emplace_back(fault_buffer->Handle(), 0, fault_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::SharedMemory) {
                auto& lds_buffer = buffer_cache.GetStreamBuffer();
                const auto lds_size = bind_cs->SharedMemSize() * bind_cs->NumWorkgroups();
                const auto [data, offset] = lds_buffer.Map(lds_size, alignment);
                std::memset(data, 0, lds_size);
                lds_buffer.Commit();
                buffer_infos.emplace_back(lds_buffer.Handle(), offset, lds_size);
            } else {
                UNREACHABLE_MSG("Unexpected buffer type {}", u32(desc.buffer_type));
            }
            steps.Lap(Diag::BufferStep::Special);
        } else {
            const auto vsharp = sharps.buffers[&desc - stage.buffers.data()];
            if (vsharp.base_address == 0 || vsharp.GetSize() == 0) {
                buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
            } else {
                const u64 size = memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize());
                if (size != vsharp.GetSize()) {
                    LOG_ERROR(Render, "Clamped size from {} to {} for stage {:#x}",
                              vsharp.GetSize(), size, stage.pgm_hash);
                }
                steps.Lap(Diag::BufferStep::Sharp);
                TraceLargeBind(vsharp.base_address, size, desc.is_written);
                const ConstRange* copied = nullptr;
                if (const_table && !desc.is_written) {
                    copied = FindConstRange(vsharp.base_address, size);
                }
                u64 copied_offset = 0;
                if (copied) {
                    copied_offset = copied->offset + (vsharp.base_address - copied->begin);
                    if (copied_offset % alignment % 4 != 0) {
                        copied = nullptr;
                    }
                }
                if (copied) {
                    const u64 offset_aligned = Common::AlignDown(copied_offset, alignment);
                    const u64 adjust = copied_offset - offset_aligned;
                    push_data.AddOffset(binding.buffer, adjust);
                    buffer_infos.emplace_back(const_ring->Handle(), offset_aligned, size + adjust);
                    NoteConstLookup(true, size);
                    steps.Lap(Diag::BufferStep::ObtainStream);
                    Diag::CountProfile(Diag::C::draw_profile.stream_buffers, 1);
                } else if (!desc.is_written &&
                           Core::NativeRc2::RingBacked(vsharp.base_address, size)) {
                    if (const_table) {
                        NoteConstLookup(false, size);
                    }
                    // Stage 2: RC2 constants live in upload pages the CPU fills before the list
                    // runs and reuses only 3 frames later. Copy the bound range into the stream
                    // ring so the page is never tracked, protected or cached.
                    auto& vk_buffer = buffer_cache.GetStreamBuffer();
                    const u64 offset = vk_buffer.Copy(vsharp.base_address, size, alignment);
                    push_data.AddOffset(binding.buffer, 0);
                    buffer_infos.emplace_back(vk_buffer.Handle(), offset, size);
                    NoteRingCopy(size);
                    steps.Lap(Diag::BufferStep::ObtainStream);
                    Diag::CountProfile(Diag::C::draw_profile.stream_buffers, 1);
                } else {
                    const auto [buffer, offset] = buffer_cache.ObtainBuffer(
                        vsharp.base_address, size, desc.is_written, desc.is_formatted);
                    if (buffer == &buffer_cache.GetStreamBuffer()) {
                        steps.Lap(Diag::BufferStep::ObtainStream);
                        Diag::CountProfile(Diag::C::draw_profile.stream_buffers, 1);
                    } else {
                        steps.Lap(Diag::BufferStep::ObtainCached);
                        Diag::CountProfile(Diag::C::draw_profile.cached_buffers, 1);
                    }
                    const u64 offset_aligned = Common::AlignDown(offset, alignment);
                    const u64 adjust = offset - offset_aligned;
                    if (adjust % 4 != 0) {
                        LOG_WARNING(Render_Vulkan,
                                    "Buffer binding in shader {:#x} isn't dword aligned",
                                    stage.pgm_hash);
                    }
                    push_data.AddOffset(binding.buffer, adjust);
                    buffer_infos.emplace_back(buffer->Handle(), offset_aligned, size + adjust);
                    bound_buffers.emplace_back(buffer, offset, size, src_access);
                    if (desc.is_written) {
                        Diag::CountProfile(Diag::C::draw_profile.written_buffers, 1);
                        // Raw storage-buffer writes can also make an aliased cached image stale.
                        VideoCore::Perf::inval_source = "shader-buffer";
                        texture_cache.InvalidateMemoryFromGPU(vsharp.base_address, size);
                    }
                    steps.Lap(Diag::BufferStep::GpuInvalidate);
                    needs_barrier |=
                        runtime.IsBufferAccessed(buffer, offset, size, desc.is_written);
                    steps.Lap(Diag::BufferStep::AccessCheck);
                }
            }
        }

        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eStorageBuffer;
        set_write.pBufferInfo = &buffer_infos.back();
        ++binding.buffer;
    }
}

u64 Rasterizer::BuildTexBindKey(const Shader::Info& stage, const StageResources& sharps) {
    auto& key = tex_bind_key;
    key.clear();
    const auto put = [&key](const void* data, size_t size) {
        const auto* bytes = static_cast<const u8*>(data);
        key.insert(key.end(), bytes, bytes + size);
    };
    const Shader::Info* stage_ptr = &stage;
    put(&stage_ptr, sizeof(stage_ptr));
    put(sharps.images.data(), sharps.images.size() * sizeof(AmdGpu::Image));
    return XXH3_64bits(key.data(), key.size());
}

const Rasterizer::TexBindEntry* Rasterizer::FindTexBind(const Shader::Info& stage,
                                                        const StageResources& sharps) {
    if (stage.images.empty()) {
        return nullptr;
    }
    const u64 hash = BuildTexBindKey(stage, sharps);
    auto& stats = tex_bind_stats;
    if (++stats.lookups % (1u << 20) == 0) {
        LOG_INFO(Render_Vulkan, "native bind cache: {} lookups, {} hits, {} stale, {} stored",
                 stats.lookups, stats.hits, stats.stale, stats.stored);
    }
    const auto it = tex_bind_entries.find(hash);
    if (it == tex_bind_entries.end() || it->second.key != tex_bind_key) {
        return nullptr;
    }
    TexBindEntry& entry = it->second;
    for (const auto& slot : entry.slots) {
        if (!slot.image_id) {
            continue;
        }
        if (!texture_cache.IsImageRegistered(slot.image_id) ||
            !texture_cache.ImageSetUntouched(entry.generation, slot.guest_begin, slot.guest_end)) {
            ++stats.stale;
            return nullptr;
        }
        auto& image = texture_cache.GetImage(slot.image_id);
        const auto depth_id = texture_cache.GetAssociatedDepth(
            slot.requested == slot.image_id ? image : texture_cache.GetImage(slot.requested));
        if (image.image_uid != slot.image_uid || image.backing != slot.backing ||
            (image.backing->num_samples > 1) != (image.info.num_samples > 1) ||
            (slot.requested == slot.image_id ? bool(depth_id) : depth_id != slot.image_id)) {
            ++stats.stale;
            return nullptr;
        }
    }
    entry.generation = texture_cache.ImageSetGeneration();
    ++stats.hits;
    return &entry;
}

void Rasterizer::ResolveStageImageDescs(const Shader::Info& stage, StageResources& out) {
    out.image_bindings.clear();
    out.image_descs.clear();
    for (const auto& desc : stage.images) {
        ResolveImageDescs(out.images[&desc - stage.images.data()], desc, out);
    }
}

void Rasterizer::StoreTexBind(const Shader::Info& stage, u64 generation, u32 num_images,
                              const StageResources& sharps) {
    auto& entry = tex_bind_entries[BuildTexBindKey(stage, sharps)];
    entry.key = tex_bind_key;
    entry.generation = generation;
    entry.slots.resize(num_images);
    entry.image_bindings = sharps.image_bindings;
    u32 slot_index = 0;
    u8 desc_index = 0;
    for (const u8 count : sharps.image_bindings) {
        if (count == 0) {
            entry.slots[slot_index++].desc_index = 0;
        }
        for (u32 k = 0; k < count; ++k) {
            entry.slots[slot_index++].desc_index = desc_index++;
        }
    }
    for (u32 i = 0; i < num_images; ++i) {
        auto& slot = entry.slots[i];
        const auto& [image_id, desc] = image_bindings[i];
        slot.requested = tex_bind_requested[i];
        slot.image_id = image_id;
        slot.guest_begin = desc.info.guest_address;
        slot.guest_end = desc.info.guest_address + desc.info.guest_size;
        slot.range = desc.view_info.range;
        if (image_id) {
            const auto& image = texture_cache.GetImage(image_id);
            slot.image_uid = image.image_uid;
            slot.backing = image.backing;
            slot.view = tex_bind_views[i];
        }
    }
    ++tex_bind_stats.stored;
}

void Rasterizer::BindTextures(const Shader::Info& stage, const StageResources& sharps,
                              Shader::Backend::Bindings& binding) {
    if (sharps.native_table) {
        BindNativeTextures(stage, sharps, binding);
        return;
    }
    static const bool log_bind = [] {
        const char* v = std::getenv("NHLPORT_LOG_BIND");
        return v && *v && *v != '0';
    }();
    const TexBindEntry* cached = nullptr;
    bool cacheable = false;
    u64 generation_before = 0;
    u64 uncacheable_before = 0;
    StageResources resolved;
    const auto resolve_descs = [&]() -> const StageResources& {
        if (resolved.image_descs.empty() && !stage.images.empty()) {
            resolved.images = sharps.images;
            ResolveStageImageDescs(stage, resolved);
        }
        return resolved;
    };
    const StageResources* res = &sharps;
    if (binding_native && !log_bind) {
        generation_before = texture_cache.ImageSetGeneration();
        uncacheable_before = texture_cache.UncacheableLookups();
        cached = sharps.tex_bind;
        if (cached && std::ranges::any_of(cached->slots, [&](const TexBindSlot& slot) {
                return slot.image_id && (!texture_cache.IsImageRegistered(slot.image_id) ||
                                         !texture_cache.ImageSetUntouched(
                                             cached->generation, slot.guest_begin, slot.guest_end));
            })) {
            cached = nullptr;
            res = &resolve_descs();
        }
        cacheable = !cached;
    } else if (sharps.tex_bind) {
        res = &resolve_descs();
    }
    const u32 first_image_idx = image_infos.size();
    // To emulate storing to explicit mip levels, build a descriptor array with each mip level.
    boost::container::small_vector<u32, 8> image_descriptor_array_sizes;

    u32 num_images{};
    std::optional<Diag::BindPhaseTimer> lookup_timer{std::in_place, Diag::BindPhase::TextureLookup};
    u32 desc_index = 0;
    for (const auto& image_desc : stage.images) {
        const u32 num_bindings = res->image_bindings[&image_desc - stage.images.data()];
        if (num_bindings == 0) {
            tex_bind_requested[num_images] = {};
            image_bindings[num_images++].image_id = {};
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        for (u32 i = 0; i < num_bindings; i++) {
            const u32 slot = num_images;
            auto& [image_id, desc] = image_bindings[num_images++];
            if (cached) {
                image_id = cached->slots[slot].requested;
                desc.type = VideoCore::TextureCache::BindingType::Texture;
                desc.view_info.range = cached->slots[slot].range;
                ++desc_index;
                if (native_bind_verify) {
                    auto full = resolve_descs().image_descs[cached->slots[slot].desc_index];
                    const auto found = texture_cache.FindImage(full);
                    ++native_bind_verified;
                    if (found != image_id || full.view_info.range != desc.view_info.range) {
                        if (++native_bind_mismatches <= 16) {
                            LOG_WARNING(Render_Vulkan,
                                        "native bind cache mismatch #{}: shader {:#x} slot {} "
                                        "cached image {} full lookup {} at {:#x}",
                                        native_bind_mismatches, stage.pgm_hash, slot,
                                        image_id.index, found.index, full.info.guest_address);
                        }
                    }
                    if ((native_bind_verified & 0xFFFFF) == 0) {
                        LOG_INFO(Render_Vulkan, "native bind cache verify: {} hits, {} mismatches",
                                 native_bind_verified, native_bind_mismatches);
                    }
                }
            } else {
                desc = res->image_descs[desc_index++];
                image_id = texture_cache.FindImage(desc);
                tex_bind_requested[slot] = image_id;
            }
            auto* image = &texture_cache.GetImage(image_id);
            if (auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
                // If this image has an associated depth image, it's a stencil attachment.
                // Redirect the access to the actual depth-stencil buffer.
                image_id = depth_image_id;
                image = &texture_cache.GetImage(image_id);
            }
            if (image->binding.is_bound) {
                // The image is already bound. In case if it is about to be used as storage we
                // need to force general layout on it.
                image->binding.force_general |= image_desc.is_written;
            }
            image->binding.is_bound = 1u;
        }

        image_descriptor_array_sizes.push_back(num_bindings);
    }

    lookup_timer.reset();
    Diag::CountProfile(Diag::C::draw_profile.bound_textures, num_images);
    std::optional<Diag::BindPhaseTimer> view_timer{std::in_place, Diag::BindPhase::TextureViews};
    std::string bind_desc;
    u64 bind_key = 0;
    // Second pass to re-bind images that were updated after binding
    for (u32 i = 0; i < num_images; ++i) {
        auto& [image_id, desc] = image_bindings[i];
        bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        if (!image_id) {
            image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        } else {
            bool use_cached = cached != nullptr;
            if (auto& old_image = texture_cache.GetImage(image_id);
                old_image.binding.needs_rebind) {
                old_image.binding = {};
                if (use_cached) {
                    desc = resolve_descs().image_descs[cached->slots[i].desc_index];
                }
                image_id = texture_cache.FindImage(desc);
                use_cached = false;
                cacheable = false;
            }
            cacheable &= !is_storage;

            bound_images.emplace_back(image_id);
            if (log_bind) {
                auto& li = texture_cache.GetImage(image_id);
                static std::unordered_set<const void*> tried_hash;
                if (li.content_hash == 0 && !li.info.props.is_depth && !is_storage &&
                    !li.usage.render_target && !li.binding.is_target && tried_hash.insert(&li).second) {
                    texture_cache.DebugHashAndDump(li);
                    if (li.content_hash == 0) {
                        LOG_INFO(Render, "ZEROHASH {}x{} {} layers {} levels {} volume {} samples {} rt {}",
                                 li.info.size.width, li.info.size.height, vk::to_string(li.info.pixel_format),
                                 li.info.resources.layers, li.info.resources.levels,
                                 u32(li.info.props.is_volume), u32(li.info.num_samples),
                                 u32(li.usage.render_target));
                    }
                }
                bind_desc += fmt::format(" [{:016x} {}x{} {}{}]", li.content_hash, li.info.size.width,
                                         li.info.size.height, vk::to_string(li.info.pixel_format),
                                         is_storage ? " ST" : "");
                bind_key = bind_key * 1099511628211ULL ^ li.content_hash ^ (u64(li.info.size.width) << 20);
            }

            auto& image = texture_cache.GetImage(image_id);
            vk::ImageView view;
            if (use_cached) {
                texture_cache.RebindTexture(image_id);
                view = cached->slots[i].view;
            } else {
                view = *texture_cache.FindTexture(image_id, desc).image_view;
                tex_bind_views[i] = view;
            }
            needs_barrier |= TransitTexture(image, desc.view_info.range, is_storage);
            image.usage.storage |= is_storage;
            image.usage.texture |= !is_storage;

            image_infos.emplace_back(VK_NULL_HANDLE, view, image.backing->state.layout);
            if (pass_trace && pass_trace->Watches(image.image_uid)) [[unlikely]] {
                u32 slot = 0;
                u32 element = i;
                while (element >= image_descriptor_array_sizes[slot]) {
                    element -= image_descriptor_array_sizes[slot++];
                }
                TraceImageBind(image, view, sharps.images[slot].Address(), stage, slot, element,
                               is_storage);
            }
        }
    }
    if (cacheable && num_images != 0 && texture_cache.ImageSetGeneration() == generation_before &&
        texture_cache.UncacheableLookups() == uncacheable_before) {
        StoreTexBind(stage, generation_before, num_images, *res);
    }

    if (log_bind && num_images > 0) {
        static std::unordered_set<u64> logged_binds;
        const u64 key = bind_key ^ (u64(stage.pgm_hash) * 0x9E3779B97F4A7C15ULL);
        if (logged_binds.insert(key).second) {
            LOG_INFO(Render, "DRAWBIND stage {} pgm {:016x}:{}", static_cast<int>(stage.hw_stage),
                     u64(stage.pgm_hash), bind_desc);
        }
    }

    view_timer.reset();
    const Diag::BindPhaseTimer sampler_timer{Diag::BindPhase::Samplers};
    u32 image_info_idx = first_image_idx;
    u32 image_binding_idx = 0;
    for (u32 array_size : image_descriptor_array_sizes) {
        const auto& [_, desc] = image_bindings[image_binding_idx];
        const bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = array_size;
        set_write.descriptorType =
            is_storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage;
        set_write.pImageInfo = &image_infos[image_info_idx];

        image_info_idx += array_size;
        image_binding_idx += array_size;
        binding.unified += array_size;
    }

    BindSamplers(stage, sharps, binding);
}

bool Rasterizer::TransitTexture(VideoCore::Image& image, const VideoCore::SubresourceRange& range,
                                bool is_storage) {
    const auto binding = image.binding;

    // The image is either bound as storage in a separate descriptor or bound as render
    // target in feedback loop. Depth images are excluded because they can't be bound as
    // storage and feedback loop doesn't make sense for them
    if ((binding.force_general || binding.is_target) && !image.info.props.is_depth) {
        if (instance.IsAttachmentFeedbackLoopLayoutSupported() && image.binding.is_target) {
            return runtime.Transit(&image, vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT,
                                   vk::PipelineStageFlagBits2::eAllGraphics,
                                   vk::AccessFlagBits2::eShaderRead);
        }
        return runtime.Transit(
            &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
            vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite, range);
    }
    if (is_storage) {
        return runtime.Transit(
            &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
            vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite, range);
    }
    const auto new_layout = image.info.props.is_depth
                                ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                : vk::ImageLayout::eShaderReadOnlyOptimal;
    return runtime.Transit(&image, new_layout, vk::PipelineStageFlagBits2::eAllCommands,
                           vk::AccessFlagBits2::eShaderRead, range);
}

void Rasterizer::BindSamplers(const Shader::Info& stage, const StageResources& sharps,
                              Shader::Backend::Bindings& binding) {
    for (const auto& sampler : stage.samplers) {
        auto ssharp = sharps.samplers[&sampler - stage.samplers.data()];
        if (!ssharp.Valid() || (ssharp.border_color_type.Value() == AmdGpu::BorderColor::Custom &&
                                bind_res->ta_bc_base.Address() == 0)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid S# max_aniso={}, filter_mode={}, mip_filter={}, "
                        "border_color_type={}, border_color_base={:#x}",
                        static_cast<u32>(ssharp.max_aniso.Value()),
                        static_cast<u32>(ssharp.filter_mode.Value()),
                        static_cast<u32>(ssharp.mip_filter.Value()),
                        static_cast<u32>(ssharp.border_color_type.Value()),
                        bind_res->ta_bc_base.Address());
            ssharp = AmdGpu::Sampler{};
        }
        const auto vk_sampler =
            sharps.native_table
                ? TranslateNativeSampler(ssharp, sampler.is_depth)
                : texture_cache.GetSampler(ssharp, bind_res->ta_bc_base, sampler.is_depth);
        image_infos.emplace_back(vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eSampler;
        set_write.pImageInfo = &image_infos.back();
    }
}

VideoCore::TextureCache::ImageDesc Rasterizer::DecodeNativeSlot(
    const AmdGpu::Image& tsharp, const Shader::ImageResource& image_desc, u32 index, u32& count) {
    native_scratch.image_bindings.clear();
    native_scratch.image_descs.clear();
    ResolveImageDescs(tsharp, image_desc, native_scratch);
    count = static_cast<u32>(native_scratch.image_descs.size());
    return index < count ? native_scratch.image_descs[index] : VideoCore::TextureCache::ImageDesc{};
}

bool Rasterizer::RevalidateNativeImage(NativeImageSlot& slot) {
    for (const auto& entry : slot.images) {
        if (!texture_cache.IsImageRegistered(entry.id) ||
            !texture_cache.IsImageRegistered(entry.requested) ||
            !texture_cache.ImageSetUntouched(slot.generation, entry.guest_begin, entry.guest_end)) {
            return false;
        }
        auto& image = texture_cache.GetImage(entry.id);
        const auto depth_id = texture_cache.GetAssociatedDepth(
            entry.requested == entry.id ? image : texture_cache.GetImage(entry.requested));
        if (image.image_uid != entry.uid || image.backing != entry.backing ||
            (image.backing->num_samples > 1) != (image.info.num_samples > 1) ||
            (entry.requested == entry.id ? bool(depth_id) : depth_id != entry.id)) {
            return false;
        }
    }
    slot.generation = texture_cache.ImageSetGeneration();
    for (const auto& entry : slot.images) {
        texture_cache.RebindTexture(entry.id);
    }
    return true;
}

const NativeImageSlot& Rasterizer::TranslateNativeImage(const AmdGpu::Image& tsharp,
                                                        const Shader::ImageResource& image_desc) {
    NativeImageKey key;
    static_assert(sizeof(key.tsharp) == sizeof(tsharp));
    std::memcpy(key.tsharp.data(), &tsharp, sizeof(tsharp));
    key.declaration = u64{image_desc.is_depth} | u64{image_desc.is_atomic} << 1 |
                      u64{image_desc.is_array} << 2 | u64{image_desc.is_written} << 3 |
                      u64{image_desc.is_r128} << 4 |
                      static_cast<u64>(image_desc.mip_fallback_mode) << 8 |
                      u64{image_desc.constant_mip_index} << 32;

    auto& stats = native_table.stats;
    if ((++stats.lookups & 0xFFFFF) == 0) {
        LOG_INFO(Render_Vulkan,
                 "native table: {} image lookups, {} hits, {} revalidated, {} translated; {} "
                 "sampler lookups, {} translated",
                 stats.lookups, stats.hits, stats.revalidated, stats.misses, stats.sampler_lookups,
                 stats.sampler_misses);
    }
    auto& slot = native_table.Image(key);
    const u64 epoch =
        native_table.Epoch(scheduler.CurrentTick(), texture_cache.ImageSetGeneration());
    if (slot.epoch == epoch) {
        // A depth link or an MSAA backing can change without the image set changing.
        const bool unchanged = std::ranges::all_of(slot.images, [&](const NativeImage& entry) {
            return texture_cache.PeekImage(entry.requested).depth_id == entry.depth_link &&
                   texture_cache.PeekImage(entry.id).backing == entry.backing;
        });
        if (unchanged) {
            ++stats.hits;
            return slot;
        }
    }
    if (slot.reusable && RevalidateNativeImage(slot)) {
        ++stats.revalidated;
        slot.epoch = epoch;
        return slot;
    }

    ++stats.misses;
    native_scratch.image_bindings.clear();
    native_scratch.image_descs.clear();
    ResolveImageDescs(tsharp, image_desc, native_scratch);
    const u64 generation = texture_cache.ImageSetGeneration();
    const u64 uncacheable = texture_cache.UncacheableLookups();
    slot.images.clear();
    for (auto& desc : native_scratch.image_descs) {
        NativeImage entry;
        entry.requested = texture_cache.FindImage(desc);
        auto& requested = texture_cache.GetImage(entry.requested);
        const auto depth_id = texture_cache.GetAssociatedDepth(requested);
        entry.depth_link = requested.depth_id;
        entry.id = depth_id ? depth_id : entry.requested;
        entry.guest_begin = desc.info.guest_address;
        entry.guest_end = desc.info.guest_address + desc.info.guest_size;
        entry.range = desc.view_info.range;
        entry.view = *texture_cache.FindTexture(entry.id, desc).image_view;
        const auto& image = texture_cache.GetImage(entry.id);
        entry.uid = image.image_uid;
        entry.backing = image.backing;
        slot.images.push_back(entry);
    }
    // Storage binds mark the image written each time, and a lookup that changed the image set or
    // could not be memoized has to run again.
    const bool stable = !image_desc.is_written &&
                        texture_cache.ImageSetGeneration() == generation &&
                        texture_cache.UncacheableLookups() == uncacheable;
    slot.generation = generation;
    slot.reusable = stable && !slot.images.empty();
    slot.epoch =
        stable ? native_table.Epoch(scheduler.CurrentTick(), texture_cache.ImageSetGeneration())
               : 0;
    return slot;
}

vk::Sampler Rasterizer::TranslateNativeSampler(const AmdGpu::Sampler& ssharp, bool is_depth) {
    NativeSamplerKey key;
    static_assert(sizeof(key.ssharp) == sizeof(ssharp));
    std::memcpy(key.ssharp.data(), &ssharp, sizeof(ssharp));
    key.declaration = u64{is_depth} | bind_res->ta_bc_base.Address() << 1;
    ++native_table.stats.sampler_lookups;
    auto& slot = native_table.Sampler(key);
    const u64 epoch =
        native_table.Epoch(scheduler.CurrentTick(), texture_cache.ImageSetGeneration());
    if (slot.epoch != epoch) {
        // Once per epoch keeps the sampler's place in the cache's LRU.
        ++native_table.stats.sampler_misses;
        slot.sampler = texture_cache.GetSampler(ssharp, bind_res->ta_bc_base, is_depth);
        slot.epoch = epoch;
    } else if (native_table_verify) {
        NoteNativeVerify(slot.sampler ==
                             texture_cache.GetSampler(ssharp, bind_res->ta_bc_base, is_depth),
                         "sampler", 0);
    }
    return slot.sampler;
}

void Rasterizer::NoteNativeVerify(bool same, const char* what, u64 address) {
    ++native_table_verified;
    if (!same && ++native_table_mismatches <= 16) {
        LOG_WARNING(Render_Vulkan, "native table mismatch #{}: {} (T# address {:#x})",
                    native_table_mismatches, what, address);
    }
    if ((native_table_verified & 0xFFFFF) == 0) {
        LOG_INFO(Render_Vulkan, "native table verify: {} checks, {} mismatches",
                 native_table_verified, native_table_mismatches);
    }
}

void Rasterizer::VerifyNativeImage(const AmdGpu::Image& tsharp,
                                   const Shader::ImageResource& image_desc, u32 index, u32 count,
                                   VideoCore::ImageId id, vk::ImageView view,
                                   const VideoCore::SubresourceRange& range) {
    u32 full_count{};
    auto desc = DecodeNativeSlot(tsharp, image_desc, index, full_count);
    const u64 address = tsharp.Address();
    if (full_count != count) {
        NoteNativeVerify(false, "binding count", address);
        return;
    }
    auto found = texture_cache.FindImage(desc);
    if (const auto depth_id = texture_cache.GetAssociatedDepth(texture_cache.GetImage(found))) {
        found = depth_id;
    }
    const auto full_view = *texture_cache.FindTexture(found, desc).image_view;
    const char* what = found != id                     ? "image id"
                       : full_view != view             ? "view"
                       : desc.view_info.range != range ? "range"
                                                       : nullptr;
    // The layout the full path asks for must already be in place.
    const bool barrier =
        TransitTexture(texture_cache.GetImage(found), desc.view_info.range, image_desc.is_written);
    needs_barrier |= barrier;
    if (!what && barrier && !image_desc.is_written) {
        what = "layout";
    }
    NoteNativeVerify(!what, what ? what : "", address);
}

void Rasterizer::BindNativeTextures(const Shader::Info& stage, const StageResources& sharps,
                                    Shader::Backend::Bindings& binding) {
    const u32 first_image_idx = image_infos.size();
    boost::container::static_vector<NativeImage, Shader::NUM_IMAGES> images;
    boost::container::small_vector<u32, 8> array_sizes;

    std::optional<Diag::BindPhaseTimer> lookup_timer{std::in_place, Diag::BindPhase::TextureLookup};
    for (const auto& image_desc : stage.images) {
        const auto& slot =
            TranslateNativeImage(sharps.images[&image_desc - stage.images.data()], image_desc);
        if (slot.images.empty()) {
            images.emplace_back();
            array_sizes.push_back(1);
            continue;
        }
        for (const auto& entry : slot.images) {
            images.push_back(entry);
            auto& image = texture_cache.PeekImage(entry.id);
            if (image.binding.is_bound) {
                image.binding.force_general |= image_desc.is_written;
            }
            image.binding.is_bound = 1u;
        }
        array_sizes.push_back(static_cast<u32>(slot.images.size()));
    }
    lookup_timer.reset();
    Diag::CountProfile(Diag::C::draw_profile.bound_textures, images.size());

    std::optional<Diag::BindPhaseTimer> view_timer{std::in_place, Diag::BindPhase::TextureViews};
    u32 image_index = 0;
    for (u32 slot = 0; slot < array_sizes.size(); ++slot) {
        const auto& image_desc = stage.images[slot];
        const bool is_storage = image_desc.is_written;
        for (u32 index = 0; index < array_sizes[slot]; ++index) {
            const auto& entry = images[image_index++];
            if (!entry.id) {
                image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
                continue;
            }
            auto id = entry.id;
            auto view = entry.view;
            auto range = entry.range;
            bool rebound = false;
            if (auto& old_image = texture_cache.PeekImage(id); old_image.binding.needs_rebind) {
                old_image.binding = {};
                u32 count{};
                auto desc = DecodeNativeSlot(sharps.images[slot], image_desc, index, count);
                id = texture_cache.FindImage(desc);
                view = *texture_cache.FindTexture(id, desc).image_view;
                range = desc.view_info.range;
                rebound = true;
            }
            bound_images.emplace_back(id);
            auto& image = texture_cache.PeekImage(id);
            if (True(image.flags & VideoCore::ImageFlagBits::Dirty) || image.streamed) {
                texture_cache.UpdateImage(id);
            }
            // A sampled image already in its read layout needs no transition.
            const auto& backing = *image.backing;
            const bool ready =
                !is_storage && !image.binding.force_general && !image.binding.is_target &&
                !backing.needs_init && backing.subresource_states.empty() &&
                backing.state.access_mask == vk::AccessFlagBits2::eShaderRead &&
                backing.state.layout == (image.info.props.is_depth
                                             ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                             : vk::ImageLayout::eShaderReadOnlyOptimal);
            if (!ready) {
                needs_barrier |= TransitTexture(image, range, is_storage);
            }
            image.usage.storage |= is_storage;
            image.usage.texture |= !is_storage;
            image_infos.emplace_back(VK_NULL_HANDLE, view, image.backing->state.layout);
            if (pass_trace && pass_trace->Watches(image.image_uid)) [[unlikely]] {
                TraceImageBind(image, view, sharps.images[slot].Address(), stage, slot, index,
                               is_storage);
            }
            if (native_table_verify && !rebound) {
                VerifyNativeImage(sharps.images[slot], image_desc, index, array_sizes[slot], id,
                                  view, range);
            }
        }
    }
    view_timer.reset();

    const Diag::BindPhaseTimer sampler_timer{Diag::BindPhase::Samplers};
    u32 image_info_idx = first_image_idx;
    for (u32 slot = 0; slot < array_sizes.size(); ++slot) {
        const u32 array_size = array_sizes[slot];
        auto& set_write = set_writes[set_write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = array_size;
        set_write.descriptorType = stage.images[slot].is_written
                                       ? vk::DescriptorType::eStorageImage
                                       : vk::DescriptorType::eSampledImage;
        set_write.pImageInfo = &image_infos[image_info_idx];
        image_info_idx += array_size;
        binding.unified += array_size;
    }
    BindSamplers(stage, sharps, binding);
}

void Rasterizer::TraceImageBind(const VideoCore::Image& image, vk::ImageView view, VAddr raw,
                               const Shader::Info& stage, u32 slot, u32 element, bool storage) {
    if (!view) {
        return;
    }
    // Only for watched image lifetimes. Recover the backing that owns the descriptor's actual
    // view; the current backing may differ after a sample-count change or cached bind.
    for (const auto& backing : image.backing_images) {
        for (const auto view_id : backing.image_view_ids) {
            const auto& actual = texture_cache.GetImageView(view_id);
            if (*actual.image_view != view) {
                continue;
            }
            // Mirror ImageView's format-to-aspect selection and mip clamping. A stencil alias
            // of a depth image must not count as reading the produced depth aspect.
            const auto format = actual.info.format;
            auto aspect = image.aspect_mask;
            if ((aspect & vk::ImageAspectFlagBits::eStencil) &&
                LiverpoolToVK::IsFormatStencilCompatible(format)) {
                aspect = vk::ImageAspectFlagBits::eStencil;
            } else if ((aspect & vk::ImageAspectFlagBits::eDepth) &&
                       (LiverpoolToVK::IsFormatDepthCompatible(format) ||
                        format != image.info.pixel_format)) {
                aspect = vk::ImageAspectFlagBits::eDepth;
            }
            const auto& range = actual.info.range;
            const u32 levels = std::max<u32>(image.info.resources.levels, 1);
            const u32 base = std::min<u32>(range.base.level, levels - 1);
            const NativeIr::SubRange subresources{
                base, std::clamp<u32>(range.extent.levels, 1, levels - base),
                range.base.layer, range.extent.layers};
            pass_trace->Bind(image.image_uid,
                             reinterpret_cast<u64>(static_cast<VkImage>(backing.image.image)),
                             aspect, subresources, raw, stage.pgm_hash,
                             static_cast<u32>(stage.hw_stage), slot, element, storage);
            return;
        }
    }
}

RenderState Rasterizer::BeginRendering(const DrawPacket& packet) {
    attachment_feedback_loop = false;
    const auto& key = packet.pipeline->GetGraphicsKey();
    RenderState state;
    trace_clear_mask = 0;
    trace_mrt_mask = key.mrt_mask;
    state.width = instance.GetMaxFramebufferWidth();
    state.height = instance.GetMaxFramebufferHeight();
    state.num_layers = std::numeric_limits<u16>::max();
    state.num_color_attachments = std::bit_width(key.mrt_mask);
    for (auto cb = 0u; cb < state.num_color_attachments; ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        if (!image_id) {
            state.color_attachments[cb] = {};
            continue;
        }
        auto* image = &texture_cache.GetImage(image_id);
        if (image->binding.needs_rebind) {
            image_id = bound_images.emplace_back(texture_cache.FindImage(desc));
            image = &texture_cache.GetImage(image_id);
        }
        texture_cache.UpdateImage(image_id);
        runtime.SetBackingSamples(image, key.color_samples[cb]);
        const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
        const auto slice = image_view.info.range.base.layer;
        const auto mip = image_view.info.range.base.level;

        const auto& col_buf = packet.color[cb].col_buf;
        const bool is_clear = texture_cache.IsMetaCleared(col_buf.CmaskAddress(), slice);
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);

        if (image->binding.is_bound) {
            ASSERT_MSG(!image->binding.force_general,
                       "Having image both as storage and render target is unsupported");
            runtime.FlushBarriers();
            needs_barrier |=
                runtime.Transit(image,
                                instance.IsAttachmentFeedbackLoopLayoutSupported()
                                    ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
                                    : vk::ImageLayout::eGeneral,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentWrite |
                                    vk::AccessFlagBits2::eColorAttachmentRead);
            attachment_feedback_loop = true;
        } else {
            needs_barrier |= runtime.Transit(image, vk::ImageLayout::eColorAttachmentOptimal,
                                             vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                             vk::AccessFlagBits2::eColorAttachmentWrite |
                                                 vk::AccessFlagBits2::eColorAttachmentRead,
                                             desc.view_info.range);
        }

        state.width = std::min<u32>(state.width, std::max(image->info.size.width >> mip, 1u));
        state.height = std::min<u32>(state.height, std::max(image->info.size.height >> mip, 1u));
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        const auto clear_value = is_clear ? ColorClearValue(col_buf) : vk::ClearValue{};
        auto& attachment = state.color_attachments[cb];
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image->backing->state.layout;
        attachment.clear_value = clear_value.color.uint32;
        attachment.is_clear = is_clear;
        trace_clear_mask |= u32(is_clear) << cb;

        image->usage.render_target = 1u;
    }
    for (u32 cb = state.num_color_attachments; cb < state.color_attachments.size(); ++cb) {
        state.color_attachments[cb] = {};
    }

    if (auto image_id = db_desc.image_id; image_id) {
        auto& desc = db_desc.desc;
        const auto& depth = packet.depth;
        const auto htile_address = depth.htile_address;
        const auto& image_view = texture_cache.FindDepthTarget(image_id, desc);
        auto& image = texture_cache.GetImage(image_id);

        const auto slice = image_view.info.range.base.layer;
        const bool is_depth_clear =
            depth.depth_clear || texture_cache.IsMetaCleared(htile_address, slice);
        const bool is_stencil_clear = depth.stencil_clear;
        texture_cache.TouchMeta(htile_address, slice, false);
        ASSERT(desc.view_info.range.extent.levels == 1 && !image.binding.needs_rebind);

        const bool has_stencil = image.info.props.has_stencil;
        // Stencil writes can be enabled while depth writes are off.
        const bool stencil_write =
            has_stencil && depth.stencil_enable && !desc.view_info.is_storage;
        const auto new_layout = desc.view_info.is_storage
                                    ? has_stencil ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                                  : vk::ImageLayout::eDepthAttachmentOptimal
                                : stencil_write
                                    ? vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal
                                : has_stencil ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                              : vk::ImageLayout::eDepthReadOnlyOptimal;
        needs_barrier |= runtime.Transit(&image, new_layout,
                                         vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                             vk::PipelineStageFlagBits2::eLateFragmentTests,
                                         vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                                             vk::AccessFlagBits2::eDepthStencilAttachmentRead,
                                         desc.view_info.range);

        state.width = std::min<u32>(state.width, image.info.size.width);
        state.height = std::min<u32>(state.height, image.info.size.height);
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);

        auto& attachment = state.depth_stencil_attachment;
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image.backing->state.layout;
        attachment.clear_value = {};
        attachment.is_clear = 0;

        trace_clear_mask |= (u32(is_depth_clear) << 8) | (u32(is_stencil_clear) << 9);
        if (depth.depth_valid) {
            attachment.clear_value[0] = is_depth_clear ? depth.depth_clear_value : 0u;
            attachment.has_depth = true;
            attachment.depth_clear = is_depth_clear;
        }
        if (depth.stencil_valid) {
            attachment.clear_value[1] = is_stencil_clear ? depth.stencil_clear_value : 0u;
            attachment.has_stencil = true;
            attachment.stencil_clear = is_stencil_clear;
        }

        image.usage.depth_target = true;
    } else {
        state.depth_stencil_attachment = {};
    }

    if (state.num_layers == std::numeric_limits<u16>::max()) {
        state.num_layers = 1;
    }

    Diag::NoteRenderPass(state.width, state.height, static_cast<bool>(db_desc.image_id));
    return state;
}

void Rasterizer::Resolve(const AmdGpu::ColorBuffer& mrt0, const AmdGpu::ColorBuffer& mrt1,
                         AmdGpu::CbDbExtent mrt0_hint, AmdGpu::CbDbExtent mrt1_hint) {
    VideoCore::TextureCache::ImageDesc mrt0_desc{mrt0, mrt0_hint};
    VideoCore::TextureCache::ImageDesc mrt1_desc{mrt1, mrt1_hint};
    auto& mrt0_image = texture_cache.GetImage(texture_cache.FindImage(mrt0_desc, true));
    auto& mrt1_image = texture_cache.GetImage(texture_cache.FindImage(mrt1_desc, true));

    ScopeMarkerBegin(fmt::format("Resolve:MRT0={:#x}:MRT1={:#x}", mrt0.Address(), mrt1.Address()));
    runtime.ResolveImage(&mrt0_image, &mrt1_image, mrt0_desc.view_info.range,
                         mrt1_desc.view_info.range);
    ScopeMarkerEnd();
}

void Rasterizer::DepthStencilCopy(const AmdGpu::DepthBuffer& depth_buffer,
                                  AmdGpu::DepthView depth_view, AmdGpu::DepthControl depth_control,
                                  VAddr htile_address, AmdGpu::CbDbExtent hint) {
    auto read_desc = VideoCore::TextureCache::ImageDesc(depth_buffer, depth_view, depth_control,
                                                        htile_address, hint, false);
    auto write_desc = VideoCore::TextureCache::ImageDesc(depth_buffer, depth_view, depth_control,
                                                         htile_address, hint, true);

    auto& read_image = texture_cache.GetImage(texture_cache.FindImage(read_desc));
    auto& write_image = texture_cache.GetImage(texture_cache.FindImage(write_desc));

    VideoCore::SubresourceRange sub_range;
    sub_range.base.layer = depth_view.slice_start;
    sub_range.extent.layers = depth_view.NumSlices() - sub_range.base.layer;

    ScopeMarkerBegin(fmt::format(
        "DepthStencilCopy:DR={:#x}:SR={:#x}:DW={:#x}:SW={:#x}", depth_buffer.DepthAddress(),
        depth_buffer.StencilAddress(), depth_buffer.DepthWriteAddress(),
        depth_buffer.StencilWriteAddress()));

    runtime.CopyDepthStencil(&read_image, &write_image, sub_range);

    ScopeMarkerEnd();
}

void Rasterizer::DepthToColorCopy(const AmdGpu::DepthBuffer& depth_buffer,
                                  AmdGpu::DepthView depth_view, AmdGpu::DepthControl depth_control,
                                  VAddr htile_address, AmdGpu::CbDbExtent db_hint,
                                  const AmdGpu::ColorBuffer& col_buf, AmdGpu::CbDbExtent cb_hint) {
    VideoCore::TextureCache::ImageDesc depth_desc(depth_buffer, depth_view, depth_control,
                                                  htile_address, db_hint, false);
    VideoCore::TextureCache::ImageDesc color_desc(col_buf, cb_hint);
    const auto depth_id = texture_cache.FindImage(depth_desc);
    const auto color_id = texture_cache.FindImage(color_desc);
    texture_cache.FindRenderTarget(color_id, color_desc);
    auto& depth_image = texture_cache.GetImage(depth_id);
    auto& color_image = texture_cache.GetImage(color_id);

    ScopeMarkerBegin(fmt::format("DepthToColorCopy:DR={:#x}:MRT={:#x}", depth_buffer.DepthAddress(),
                                 col_buf.Address()));
    runtime.CopyColorAndDepth(&depth_image, &color_image);
    ScopeMarkerEnd();
}

void Rasterizer::FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds) {
    if (OnBindPrepare()) {
        DeferOp([=, this] { FillBuffer(address, num_bytes, value, is_gds); }, is_gds ? 0 : address,
                is_gds ? 0 : num_bytes, &value, sizeof(value));
        return;
    }
    const Diag::BindScope scope;
    ASSERT_MSG(address % 4 == 0 && num_bytes % 4 == 0,
               "FillBuffer address and size must be a multiple of 4 bytes");
    if (!is_gds) {
        const bool meta_hit = texture_cache.ClearMeta(address);
        if (meta_hit && VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
            VideoCore::Perf::DrawLog(fmt::format("meta-fill f{} @ {:#x} size {:#x} value {:#x}",
                                                 VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                                 address, num_bytes, value));
        }
        if (!buffer_cache.IsRegionGpuModified(address, num_bytes)) {
            memory->BeforeGuestWrite(address, num_bytes);
            u32* buffer = std::bit_cast<u32*>(address);
            std::fill(buffer, buffer + (num_bytes / sizeof(u32)), value);
            return;
        }
    }
    if (is_gds && VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        VideoCore::Perf::DrawLog(fmt::format("gds-fill f{} off {:#x} size {} value {:#x}",
                                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                             address, num_bytes, value));
    }
    const auto [buffer, offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (is_gds) {
            return {buffer_cache.GetGdsBuffer(), address};
        }
        return buffer_cache.ObtainBuffer(address, num_bytes, true);
    }();
    runtime.FillBuffer(buffer, offset, num_bytes, value);
}

void Rasterizer::InlineData(VAddr address, const void* data, u32 num_bytes) {
    if (OnBindPrepare()) {
        const auto* bytes = static_cast<const u8*>(data);
        DeferOp(
            [this, address, copy = std::vector<u8>(bytes, bytes + num_bytes)] {
                InlineData(address, copy.data(), static_cast<u32>(copy.size()));
            },
            address, num_bytes, data, num_bytes);
        return;
    }
    const Diag::BindScope scope;
    // nhlport: WRITE_DATA (fences, counters) used to be a plain store through the protected
    // guest view. NHL 24 keeps those labels in pages that also hold GPU-written buffers, so each
    // store faulted and forced a full GPU drain to read the page back (1.7-3 per frame). Write
    // through the backing view and keep the buffer cache coherent explicitly instead. Set
    // NHLPORT_WRITEDATA_FAULT=1 to restore the old behaviour.
    static const bool use_backing = [] {
        const char* env = std::getenv("NHLPORT_WRITEDATA_FAULT");
        return !(env && env[0] == '1');
    }();
    if (use_backing && buffer_cache.InlineData(address, data, num_bytes)) {
        // The backing write never faults, so images covering the range would keep their old
        // contents (NHL 24 fills its 256x256 R8 glyph pages with WRITE_DATA: garbled text).
        // Mark them CPU-dirty exactly like the page-fault path does.
        texture_cache.InvalidateMemory(address, num_bytes, true);
        return;
    }
    memory->BeforeGuestWrite(address, num_bytes);
    std::memcpy(std::bit_cast<void*>(address), data, num_bytes);
}

void Rasterizer::CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds) {
    if (OnBindPrepare()) {
        DeferOp([=, this] { CopyBuffer(dst, src, num_bytes, dst_gds, src_gds); },
                dst_gds ? 0 : dst, dst_gds ? 0 : num_bytes);
        return;
    }
    const Diag::BindScope scope;
    if ((dst_gds || src_gds) && VideoCore::Perf::draw_trace.load(std::memory_order_relaxed)) {
        VideoCore::Perf::DrawLog(fmt::format("gds-copy f{} {} {:#x} -> {} {:#x} size {}",
                                             VideoCore::Perf::gpu_frame.load(std::memory_order_relaxed),
                                             src_gds ? "gds" : "mem", src, dst_gds ? "gds" : "mem", dst,
                                             num_bytes));
    }
    if (!dst_gds && !buffer_cache.IsRegionGpuModified(dst, num_bytes)) {
        if (!src_gds && !buffer_cache.IsRegionGpuModified(src, num_bytes) &&
            !texture_cache.FindImageFromRange(src, num_bytes)) {
            // Both buffers were not transferred to GPU yet. Can safely copy in host memory.
            memory->BeforeGuestWrite(dst, num_bytes);
            std::memcpy(std::bit_cast<void*>(dst), std::bit_cast<void*>(src), num_bytes);
            return;
        }
    }
    VideoCore::Perf::inval_source = "copy-buffer";
    texture_cache.InvalidateMemoryFromGPU(dst, num_bytes);
    const auto* gds_buffer = buffer_cache.GetGdsBuffer();
    const auto [src_buffer, src_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (src_gds) {
            return {gds_buffer, src};
        }
        return buffer_cache.ObtainBuffer(src, num_bytes, false, true);
    }();
    const auto [dst_buffer, dst_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (dst_gds) {
            return {gds_buffer, dst};
        }
        return buffer_cache.ObtainBuffer(dst, num_bytes, true, true);
    }();
    const vk::BufferCopy copy = {
        .srcOffset = src_offset,
        .dstOffset = dst_offset,
        .size = num_bytes,
    };
    runtime.CopyBuffer(src_buffer, dst_buffer, std::span{&copy, 1});
}

u32 Rasterizer::ReadDataFromGds(u32 gds_offset) {
    if (OnBindPrepare()) {
        DrainBind(BindDrain::Read);
    }
    const Diag::BindScope scope;
    auto* gds_buf = buffer_cache.GetGdsBuffer();
    u32 value;
    std::memcpy(&value, gds_buf->mapped_data.data() + gds_offset, sizeof(u32));
    return value;
}

bool Rasterizer::InvalidateMemory(VAddr addr, u64 size, bool assume_locks) {
    Diag::NoteOwnedAccess();
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.InvalidateMemory(addr, size, assume_locks);
    texture_cache.InvalidateMemory(addr, size);
    return true;
}

void Rasterizer::InvalidateBuffersAhead(VAddr addr, u64 size, bool assume_locks) {
    if (!IsMapped(addr, size) || buffer_cache.IsRegionGpuModified(addr, size)) {
        return;
    }
    buffer_cache.InvalidateMemory(addr, size, assume_locks);
}

bool Rasterizer::ReadMemory(VAddr addr, u64 size, bool assume_locks) {
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.ReadMemory(addr, size, false, assume_locks);
    return true;
}

bool Rasterizer::IsMapped(VAddr addr, u64 size) {
    if (size == 0) {
        // There is no memory, so not mapped.
        return false;
    }
    if (static_cast<u64>(addr) > std::numeric_limits<u64>::max() - size) {
        // Memory range wrapped the address space, cannot be mapped.
        return false;
    }
    const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);

    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    return boost::icl::contains(mapped_ranges, range);
}

void Rasterizer::MapMemory(VAddr addr, u64 size) {
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges += decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::RegisterMemory(VAddr addr, u64 size) {
    page_manager.OnGpuMap(addr, size);
}

void Rasterizer::UnmapMemory(VAddr addr, u64 size) {
    buffer_cache.InvalidateMemory(addr, size);
    if (IsOwnerThread()) {
        texture_cache.UnmapMemory(addr, size);
    } else if (OnBindPrepare()) {
        DeferOp([this, addr, size] { texture_cache.UnmapMemory(addr, size); }, 0, 0);
        DrainBind(BindDrain::Submit);
    } else {
        // Freeing images mutates texture cache state owned by the GPU thread.
        liverpool->SendCommand<true>([this, addr, size] { texture_cache.UnmapMemory(addr, size); });
    }
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges -= decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

void Rasterizer::ReleaseMemory(VAddr addr, u64 size) {
    if (IsOwnerThread()) {
        texture_cache.ReleaseMemory(addr, size);
    } else if (OnBindPrepare()) {
        DeferOp([this, addr, size] { texture_cache.ReleaseMemory(addr, size); }, 0, 0);
        DrainBind(BindDrain::Submit);
    } else {
        liverpool->SendCommand([this, addr, size] { texture_cache.ReleaseMemory(addr, size); });
    }
}

// nhlport (T1-03): register decoding only; the commit is recorded in RecordDrawTail.
void Rasterizer::ResolveDynamicState(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline,
                                     const bool is_indexed,
                                     DynamicStateWrites& dynamic_state) const {
    UpdateViewportScissorState(regs, dynamic_state);
    UpdateDepthStencilState(regs, dynamic_state);
    UpdatePrimitiveState(regs, is_indexed, dynamic_state);
    UpdateRasterizationState(regs, dynamic_state);
    UpdateColorBlendingState(regs, pipeline, dynamic_state);
}

void Rasterizer::DynamicStateWrites::Apply(DynamicState& state) const {
    if (viewports) {
        state.SetViewports(*viewports);
    }
    if (scissors) {
        state.SetScissors(*scissors);
    }
    if (depth_test_enabled) {
        state.SetDepthTestEnabled(*depth_test_enabled);
    }
    if (depth_write_enabled) {
        state.SetDepthWriteEnabled(*depth_write_enabled);
    }
    if (depth_compare_op) {
        state.SetDepthCompareOp(*depth_compare_op);
    }
    if (depth_bounds_test_enabled) {
        state.SetDepthBoundsTestEnabled(*depth_bounds_test_enabled);
    }
    if (depth_bounds) {
        state.SetDepthBounds((*depth_bounds)[0], (*depth_bounds)[1]);
    }
    if (depth_bias_enabled) {
        state.SetDepthBiasEnabled(*depth_bias_enabled);
    }
    if (depth_bias) {
        state.SetDepthBias((*depth_bias)[0], (*depth_bias)[1], (*depth_bias)[2]);
    }
    if (stencil_test_enabled) {
        state.SetStencilTestEnabled(*stencil_test_enabled);
    }
    if (stencil_ops) {
        state.SetStencilOps((*stencil_ops)[0], (*stencil_ops)[1]);
    }
    if (stencil_references) {
        state.SetStencilReferences((*stencil_references)[0], (*stencil_references)[1]);
    }
    if (stencil_write_masks) {
        state.SetStencilWriteMasks((*stencil_write_masks)[0], (*stencil_write_masks)[1]);
    }
    if (stencil_compare_masks) {
        state.SetStencilCompareMasks((*stencil_compare_masks)[0], (*stencil_compare_masks)[1]);
    }
    if (primitive_restart_enabled) {
        state.SetPrimitiveRestartEnabled(*primitive_restart_enabled);
    }
    if (rasterizer_discard_enabled) {
        state.SetRasterizerDiscardEnabled(*rasterizer_discard_enabled);
    }
    if (cull_mode) {
        state.SetCullMode(*cull_mode);
    }
    if (front_face) {
        state.SetFrontFace(*front_face);
    }
    if (blend_constants) {
        state.SetBlendConstants(*blend_constants);
    }
    if (color_write_masks) {
        state.SetColorWriteMasks(*color_write_masks);
    }
    if (line_width) {
        state.SetLineWidth(*line_width);
    }
}

void Rasterizer::UpdateViewportScissorState(const AmdGpu::Regs& regs,
                                            DynamicStateWrites& dynamic_state) const {

    const auto combined_scissor_value_tl = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::max({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const auto combined_scissor_value_br = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::min({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const bool enable_offset = !regs.window_scissor.window_offset_disable;

    AmdGpu::Scissor scsr{};
    scsr.top_left_x = combined_scissor_value_tl(
        regs.screen_scissor.top_left_x, s16(regs.window_scissor.top_left_x),
        s16(regs.generic_scissor.top_left_x),
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.top_left_y = combined_scissor_value_tl(
        regs.screen_scissor.top_left_y, s16(regs.window_scissor.top_left_y),
        s16(regs.generic_scissor.top_left_y),
        enable_offset ? regs.window_offset.window_y_offset : 0);
    scsr.bottom_right_x = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_x, regs.window_scissor.bottom_right_x,
        regs.generic_scissor.bottom_right_x,
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.bottom_right_y = combined_scissor_value_br(
        regs.screen_scissor.bottom_right_y, regs.window_scissor.bottom_right_y,
        regs.generic_scissor.bottom_right_y,
        enable_offset ? regs.window_offset.window_y_offset : 0);

    boost::container::static_vector<vk::Viewport, AmdGpu::NUM_VIEWPORTS> viewports;
    boost::container::static_vector<vk::Rect2D, AmdGpu::NUM_VIEWPORTS> scissors;

    if (regs.polygon_control.enable_window_offset &&
        (regs.window_offset.window_x_offset != 0 || regs.window_offset.window_y_offset != 0)) {
        LOG_ERROR(Render_Vulkan,
                  "PA_SU_SC_MODE_CNTL.VTX_WINDOW_OFFSET_ENABLE support is not yet implemented.");
    }

    const auto& vp_ctl = regs.viewport_control;
    for (u32 i = 0; i < AmdGpu::NUM_VIEWPORTS; i++) {
        const auto& vp = regs.viewports[i];
        const auto& vp_d = regs.viewport_depths[i];
        if (vp.xscale == 0) {
            continue;
        }

        const auto zoffset = vp_ctl.zoffset_enable ? vp.zoffset : 0.f;
        const auto zscale = vp_ctl.zscale_enable ? vp.zscale : 1.f;

        vk::Viewport viewport{};

        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_pipeline_graphics.c#L688-689
        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_cmd_buffer.c#L3103-3109
        // When the clip space is ranged [-1...1], the zoffset is centered.
        // By reversing the above viewport calculations, we get the following:
        if (regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW) {
            viewport.minDepth = zoffset - zscale;
            viewport.maxDepth = zoffset + zscale;
        } else {
            viewport.minDepth = zoffset;
            viewport.maxDepth = zoffset + zscale;
        }

        if (!instance.IsDepthRangeUnrestrictedSupported()) {
            // Unrestricted depth range not supported by device. Restrict to valid range.
            viewport.minDepth = std::max(viewport.minDepth, 0.f);
            viewport.maxDepth = std::min(viewport.maxDepth, 1.f);
        }

        if (regs.IsClipDisabled()) {
            // In case if clipping is disabled we patch the shader to convert vertex position
            // from screen space coordinates to NDC by defining a render space as full hardware
            // window range [0..16383, 0..16383] and setting the viewport to its size.
            viewport.x = 0.f;
            viewport.y = 0.f;
            viewport.width = float(std::min<u32>(instance.GetMaxViewportWidth(), 16_KB));
            viewport.height = float(std::min<u32>(instance.GetMaxViewportHeight(), 16_KB));
        } else {
            const auto xoffset = vp_ctl.xoffset_enable ? vp.xoffset : 0.f;
            const auto xscale = vp_ctl.xscale_enable ? vp.xscale : 1.f;
            const auto yoffset = vp_ctl.yoffset_enable ? vp.yoffset : 0.f;
            const auto yscale = vp_ctl.yscale_enable ? vp.yscale : 1.f;

            viewport.x = xoffset - xscale;
            viewport.y = yoffset - yscale;
            viewport.width = xscale * 2.0f;
            viewport.height = yscale * 2.0f;
        }

        viewports.push_back(viewport);

        auto vp_scsr = scsr;
        if (regs.mode_control.vport_scissor_enable) {
            vp_scsr.top_left_x =
                std::max(vp_scsr.top_left_x, s16(regs.viewport_scissors[i].top_left_x));
            vp_scsr.top_left_y =
                std::max(vp_scsr.top_left_y, s16(regs.viewport_scissors[i].top_left_y));
            vp_scsr.bottom_right_x = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_x),
                                              regs.viewport_scissors[i].bottom_right_x);
            vp_scsr.bottom_right_y = std::min(AmdGpu::Scissor::Clamp(vp_scsr.bottom_right_y),
                                              regs.viewport_scissors[i].bottom_right_y);
        }
        scissors.push_back({
            .offset = {vp_scsr.top_left_x, vp_scsr.top_left_y},
            .extent = {vp_scsr.GetWidth(), vp_scsr.GetHeight()},
        });
    }

    if (viewports.empty()) {
        // Vulkan requires providing at least one viewport.
        constexpr vk::Viewport empty_viewport = {
            .x = -1.0f,
            .y = -1.0f,
            .width = 1.0f,
            .height = 1.0f,
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        constexpr vk::Rect2D empty_scissor = {
            .offset = {0, 0},
            .extent = {1, 1},
        };
        viewports.push_back(empty_viewport);
        scissors.push_back(empty_scissor);
    }

    dynamic_state.SetViewports(viewports);
    dynamic_state.SetScissors(scissors);
}

void Rasterizer::UpdateDepthStencilState(const AmdGpu::Regs& regs,
                                         DynamicStateWrites& dynamic_state) const {

    const auto depth_test_enabled =
        regs.depth_control.depth_enable && regs.depth_buffer.DepthValid();
    dynamic_state.SetDepthTestEnabled(depth_test_enabled);
    if (depth_test_enabled) {
        dynamic_state.SetDepthWriteEnabled(regs.depth_control.depth_write_enable &&
                                           !regs.depth_render_control.depth_clear_enable);
        dynamic_state.SetDepthCompareOp(LiverpoolToVK::CompareOp(regs.depth_control.depth_func));
    }

    const auto depth_bounds_test_enabled = regs.depth_control.depth_bounds_enable;
    dynamic_state.SetDepthBoundsTestEnabled(depth_bounds_test_enabled);
    if (depth_bounds_test_enabled) {
        dynamic_state.SetDepthBounds(regs.depth_bounds_min, regs.depth_bounds_max);
    }

    const auto depth_bias_enabled = regs.polygon_control.NeedsBias();
    dynamic_state.SetDepthBiasEnabled(depth_bias_enabled);
    if (depth_bias_enabled) {
        const bool front = regs.polygon_control.enable_polygon_offset_front;
        dynamic_state.SetDepthBias(
            front ? regs.poly_offset.front_offset : regs.poly_offset.back_offset,
            regs.poly_offset.depth_bias,
            (front ? regs.poly_offset.front_scale : regs.poly_offset.back_scale) / 16.f);
    }

    const auto stencil_test_enabled =
        regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid();
    dynamic_state.SetStencilTestEnabled(stencil_test_enabled);
    if (stencil_test_enabled) {
        const StencilOps front_ops{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_front),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_front),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_front),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_ref_func),
        };
        const StencilOps back_ops = regs.depth_control.backface_enable ? StencilOps{
            .fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_fail_back),
            .pass_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zpass_back),
            .depth_fail_op = LiverpoolToVK::StencilOp(regs.stencil_control.stencil_zfail_back),
            .compare_op = LiverpoolToVK::CompareOp(regs.depth_control.stencil_bf_func),
        } : front_ops;
        dynamic_state.SetStencilOps(front_ops, back_ops);

        const bool stencil_clear = regs.depth_render_control.stencil_clear_enable;
        const auto front = regs.stencil_ref_front;
        const auto back =
            regs.depth_control.backface_enable ? regs.stencil_ref_back : regs.stencil_ref_front;
        // GCN REPLACE_OP writes DB_STENCILREFMASK.STENCILOPVAL, so a face whose stencil ops
        // include ReplaceOp takes its Vulkan reference from op_val.
        const auto& sc = regs.stencil_control;
        const auto uses_op_val = [](AmdGpu::StencilFunc fail, AmdGpu::StencilFunc zpass,
                                    AmdGpu::StencilFunc zfail) {
            return fail == AmdGpu::StencilFunc::ReplaceOp ||
                   zpass == AmdGpu::StencilFunc::ReplaceOp ||
                   zfail == AmdGpu::StencilFunc::ReplaceOp;
        };
        const bool front_op =
            uses_op_val(sc.stencil_fail_front, sc.stencil_zpass_front, sc.stencil_zfail_front);
        const bool back_op =
            regs.depth_control.backface_enable
                ? uses_op_val(sc.stencil_fail_back, sc.stencil_zpass_back, sc.stencil_zfail_back)
                : front_op;
        const auto ref_conflict = [](AmdGpu::CompareFunc func, const AmdGpu::StencilRefMask& ref) {
            return func != AmdGpu::CompareFunc::Always && func != AmdGpu::CompareFunc::Never &&
                   ref.stencil_test_val != ref.stencil_op_val;
        };
        if ((front_op && ref_conflict(regs.depth_control.stencil_ref_func, front)) ||
            (back_op && regs.depth_control.backface_enable &&
             ref_conflict(regs.depth_control.stencil_bf_func, back))) {
            LOG_WARNING(Render_Vulkan, "Stencil test requires test_val while ReplaceOp requires "
                                       "op_val; the stencil test will use op_val");
        }
        dynamic_state.SetStencilReferences(front_op ? front.stencil_op_val : front.stencil_test_val,
                                           back_op ? back.stencil_op_val : back.stencil_test_val);
        dynamic_state.SetStencilWriteMasks(!stencil_clear ? front.stencil_write_mask : 0U,
                                           !stencil_clear ? back.stencil_write_mask : 0U);
        dynamic_state.SetStencilCompareMasks(front.stencil_mask, back.stencil_mask);
    }
}

void Rasterizer::UpdatePrimitiveState(const AmdGpu::Regs& regs, const bool is_indexed,
                                      DynamicStateWrites& dynamic_state) const {

    const auto is_list_topology = [](const AmdGpu::PrimitiveType type) {
        const auto topology = LiverpoolToVK::PrimitiveType(type);
        return topology == vk::PrimitiveTopology::ePointList ||
               topology == vk::PrimitiveTopology::eLineList ||
               topology == vk::PrimitiveTopology::eTriangleList ||
               topology == vk::PrimitiveTopology::eLineListWithAdjacency ||
               topology == vk::PrimitiveTopology::eTriangleListWithAdjacency;
    };
    const auto is_patch_list_topology = [](const AmdGpu::PrimitiveType type) {
        // Quad and rect lists are emulated using tessellation.
        return type == AmdGpu::PrimitiveType::PatchPrimitive ||
               type == AmdGpu::PrimitiveType::QuadList || type == AmdGpu::PrimitiveType::RectList;
    };

    const auto prim_restart =
        (regs.enable_primitive_restart & 1) != 0 &&
        (instance.IsListRestartSupported() || !is_list_topology(regs.primitive_type)) &&
        (instance.IsPatchListRestartSupported() || !is_patch_list_topology(regs.primitive_type));
    ASSERT_MSG(!is_indexed || !prim_restart || regs.primitive_restart_index == 0xFFFF ||
                   regs.primitive_restart_index == 0xFFFFFFFF,
               "Primitive restart index other than -1 is not supported yet");

    const auto cull_mode = LiverpoolToVK::IsPrimitiveCulled(regs.primitive_type)
                               ? LiverpoolToVK::CullMode(regs.polygon_control.CullingMode())
                               : vk::CullModeFlagBits::eNone;
    const auto front_face = LiverpoolToVK::FrontFace(regs.polygon_control.front_face);

    dynamic_state.SetPrimitiveRestartEnabled(prim_restart);
    dynamic_state.SetRasterizerDiscardEnabled(regs.clipper_control.dx_rasterization_kill);
    dynamic_state.SetCullMode(cull_mode);
    dynamic_state.SetFrontFace(front_face);
}

void Rasterizer::UpdateRasterizationState(const AmdGpu::Regs& regs,
                                          DynamicStateWrites& dynamic_state) const {
    dynamic_state.SetLineWidth(regs.line_control.Width());
}

void Rasterizer::UpdateColorBlendingState(const AmdGpu::Regs& regs,
                                          const GraphicsPipeline* pipeline,
                                          DynamicStateWrites& dynamic_state) const {
    dynamic_state.SetBlendConstants(regs.blend_constants);
    dynamic_state.SetColorWriteMasks(pipeline->GetGraphicsKey().write_masks);
}

void Rasterizer::ScopeMarkerBegin(const std::string_view& str, bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    if (OnBindPrepare()) {
        DeferOp([this, label = std::string(str), from_guest] { ScopeMarkerBegin(label, from_guest); },
                0, 0);
        return;
    }
    const Diag::BindScope scope;
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopeMarkerEnd(bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    if (OnBindPrepare()) {
        DeferOp([this, from_guest] { ScopeMarkerEnd(from_guest); },
                0, 0);
        return;
    }
    const Diag::BindScope scope;
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.endDebugUtilsLabelEXT();
}

void Rasterizer::ScopedMarkerInsert(const std::string_view& str, bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    if (OnBindPrepare()) {
        DeferOp([this, label = std::string(str), from_guest] { ScopedMarkerInsert(label, from_guest); },
                0, 0);
        return;
    }
    const Diag::BindScope scope;
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                         bool from_guest) {
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    if (OnBindPrepare()) {
        DeferOp([this, label = std::string(str), color, from_guest] { ScopedMarkerInsertColor(label, color, from_guest); },
                0, 0);
        return;
    }
    const Diag::BindScope scope;
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
        .color = std::array<f32, 4>(
            {(f32)((color >> 16) & 0xff) / 255.0f, (f32)((color >> 8) & 0xff) / 255.0f,
             (f32)(color & 0xff) / 255.0f, (f32)((color >> 24) & 0xff) / 255.0f})});
}

std::thread::id Rasterizer::GetGpuCommandProcessorThread() {
    return liverpool->GetGpuCommandProcessorThread();
}

#ifdef __linux__
u32 Rasterizer::GetGpuCommandProcessorThreadId() {
    return liverpool->GetGpuCommandProcessorThreadId();
}
#endif

} // namespace Vulkan

// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>

#include "core/memory.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/native_g4/bridge/fork_g4_device.h"
#include "video_core/renderer_vulkan/native_g4/g4_trace.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"

namespace Vulkan::NativeG4 {

namespace {
void Fill(AmdGpu::ComputeProgram& regs, const ComputeState& cs) {
    regs.dispatch_initiator = cs.dispatch_initiator;
    regs.start_x = regs.start_y = regs.start_z = 0;
    std::memcpy(&regs.num_thread_x, &cs.num_threads[0], 4);
    std::memcpy(&regs.num_thread_y, &cs.num_threads[1], 4);
    std::memcpy(&regs.num_thread_z, &cs.num_threads[2], 4);
    regs.address = cs.code_address >> 8;
    // settings spans COMPUTE_PGM_RSRC1 then COMPUTE_PGM_RSRC2.
    static_assert(sizeof(regs.settings) == 8);
    const u32 rsrc[2] = {cs.rsrc1, cs.rsrc2};
    std::memcpy(&regs.settings, rsrc, sizeof(rsrc));
    for (u32 i = 0; i < NumUserSgprs; ++i) {
        regs.user_data[i] = cs.user_data[i];
    }
}
} // namespace

// The Rasterizer reads the queue's current ComputeProgram when it records a dispatch (it copies
// it into the bind item), so the recorded state is swapped in for the call and the queue's own
// registers are put back afterwards for any packet dispatch that follows.
template <typename F>
void ForkDevice::WithComputeState(const ComputeState& cs, F&& f) {
    AmdGpu::ComputeProgram& regs = liverpool.GetCsRegs();
    const AmdGpu::ComputeProgram saved = regs;
    Fill(regs, cs);
    f(regs);
    regs = saved;
}

void ForkDevice::Dispatch(const ComputeState& cs, const std::array<u32, 3>& groups) {
    WithComputeState(cs, [&](AmdGpu::ComputeProgram& regs) {
        regs.dim_x = groups[0];
        regs.dim_y = groups[1];
        regs.dim_z = groups[2];
        rasterizer.DispatchDirect();
    });
}

void ForkDevice::DispatchIndirect(const ComputeState& cs, u64 args_address, u32 args_offset) {
    Trace::NoteIndirect(args_address, args_offset);
    WithComputeState(cs, [&](AmdGpu::ComputeProgram&) {
        rasterizer.DispatchIndirect(args_address, args_offset, 12);
    });
}

bool ForkDevice::EliminateColorClear(const OpEliminateColorClear& op) {
    AmdGpu::ColorBuffer target{};
    static_assert(sizeof(target) == 15 * sizeof(u32));
    std::memcpy(&target, op.target.data(), sizeof(target));
    AmdGpu::CbDbExtent extent{};
    extent.raw = op.target.back();
    rasterizer.QueueColorFastClear(target, extent);
    return true;
}

bool ForkDevice::SetContextRegs(const OpSetContextRegs& op) {
    auto& regs = liverpool.regs.reg_array;
    for (const auto& write : op.writes) {
        regs[AmdGpu::Regs::ContextRegWordOffset + write.offset] = write.value;
    }
    for (const auto& extent : op.extents) {
        if (extent.target == OpSetContextRegs::DepthTarget) {
            liverpool.last_db_extent.raw = extent.raw;
        } else {
            liverpool.last_cb_extent[extent.target].raw = extent.raw;
        }
    }
    return true;
}

void ForkDevice::Barrier(const OpBarrier&) {
    // The fork orders GPU work by resource tracking: every buffer/image use records the access
    // and the scheduler inserts the Vulkan barrier at the next use. The PS4 cache operations
    // (L1/L2 write-back, CB/DB metadata flush) and the EOP + WAIT_REG_MEM drain have nothing
    // left to do, and a drain here would only stall the queue. (I: README T5 watches for a
    // hazard the tracker misses: a compute write read as indirect args.)
}

void ForkDevice::WriteLabel(const OpWriteLabel& op) {
    const u64 value = op.value;
    const u32 bytes = op.bytes;
    const VAddr address = op.address;
    rasterizer.RunOrdered(
        [address, value, bytes] {
            Core::Memory::Instance()->BeforeGuestWrite(address, bytes);
            std::memcpy(reinterpret_cast<void*>(address), &value, bytes);
        },
        address, bytes, &value, bytes);
}

bool ForkDevice::LabelReady(const OpWaitLabel& op) {
    const auto test = [&](u32 v) {
        v &= op.mask;
        return op.compare == OpWaitLabel::Compare::Equal ? v == op.reference : v >= op.reference;
    };
    if (rasterizer.BindWaitForward(op.address, test)) {
        return true;
    }
    return test(*reinterpret_cast<const volatile u32*>(op.address));
}

void ForkDevice::GdsCounters(const OpGdsCounters& op) {
    for (const auto& c : op.counters) {
        const u32 gds = c.gds_dword * 4;
        if (op.load) {
            if (c.from_memory) {
                rasterizer.CopyBuffer(gds, c.buffer_address, 4, true, false);
            } else {
                rasterizer.FillBuffer(gds, 4, c.initial, true);
            }
        } else {
            rasterizer.CopyBuffer(c.buffer_address, gds, 4, false, true);
        }
    }
}

void ForkDevice::CopyBuffer(const OpCopyBuffer& op) {
    rasterizer.CopyBuffer(op.dst, op.src, static_cast<u32>(op.bytes), false, false);
}

} // namespace Vulkan::NativeG4

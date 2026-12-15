// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native G4GPU): runs op batches on the GPU thread.
//
// The command processor calls RunNativeBatch() when it reaches one of our NOPs. The Device
// interface is the only thing that touches Vulkan; the fork implements it in
// bridge/fork_g4_device.cpp on top of its Rasterizer and scheduler. Keeping it abstract lets
// the batch logic be tested on a machine without a GPU (tests/).

#pragma once

#include <span>

#include "g4_ops.h"

namespace Vulkan::NativeG4 {

class Device {
public:
    virtual ~Device() = default;

    virtual void Dispatch(const ComputeState& cs, const std::array<u32, 3>& groups) = 0;
    virtual void DispatchIndirect(const ComputeState& cs, u64 args_address, u32 args_offset) = 0;
    /// Pending cache bits or a full drain. Ordering only: never a CPU wait.
    virtual void Barrier(const OpBarrier& op) = 0;
    virtual bool EliminateColorClear(const OpEliminateColorClear&) {
        return false;
    }
    virtual bool SetContextRegs(const OpSetContextRegs&) {
        return false;
    }
    virtual void WriteLabel(const OpWriteLabel& op) = 0;
    /// True once the label condition holds. The executor stops and resumes later otherwise.
    virtual bool LabelReady(const OpWaitLabel& op) = 0;
    virtual void GdsCounters(const OpGdsCounters& op) = 0;
    virtual void CopyBuffer(const OpCopyBuffer& op) = 0;
    /// Ops whose device path is still a draft return false; the executor counts them.
    virtual bool Clear(const OpClear& op) {
        (void)op;
        return false;
    }
    virtual bool CopyImage(const OpCopyImage& op) {
        (void)op;
        return false;
    }
    virtual bool Draw(const OpDraw& op) {
        (void)op;
        return false;
    }
};

enum class RunResult {
    Done,     // every op ran; the batch was released
    Blocked,  // stopped at a label wait; call again with the same NOP
    Unknown,  // no such batch (stale NOP: command buffer replayed or batch reclaimed)
};

/// Parses our NOP body (the dwords after the PM4 header). False when it is not ours.
bool ParseBatchNop(std::span<const u32> body, u64& id, u32& generation);

/// Runs (or resumes) the batch named by a NOP.
RunResult RunNativeBatch(u64 id, u32 generation, Device& device);

struct ExecStats {
    u64 ops_run{};
    u64 ops_unsupported{};
    u64 blocked{};
    u64 unknown{};
};
ExecStats GetExecStats();

} // namespace Vulkan::NativeG4

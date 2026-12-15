// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native G4GPU): the fork's implementation of NativeG4::Device.
//
// Runs on the GPU command thread, inside the NOP handler of the queue that reached the batch.
// Dispatches go straight to the Rasterizer with a ComputeProgram built from the recorded state
// (the same struct the PM4 path fills register by register), so pipeline lookup, resource
// binding and the bind thread work exactly as they do for packet dispatches.

#pragma once

#include "video_core/renderer_vulkan/native_g4/g4_exec.h"

namespace AmdGpu {
class Liverpool;
}

namespace Vulkan {
class Rasterizer;

namespace NativeG4 {

class ForkDevice final : public Device {
public:
    ForkDevice(AmdGpu::Liverpool& liverpool, Rasterizer& rasterizer)
        : liverpool{liverpool}, rasterizer{rasterizer} {}

    void Dispatch(const ComputeState& cs, const std::array<u32, 3>& groups) override;
    void DispatchIndirect(const ComputeState& cs, u64 args_address, u32 args_offset) override;
    void Barrier(const OpBarrier& op) override;
    bool EliminateColorClear(const OpEliminateColorClear& op) override;
    bool SetContextRegs(const OpSetContextRegs& op) override;
    void WriteLabel(const OpWriteLabel& op) override;
    bool LabelReady(const OpWaitLabel& op) override;
    void GdsCounters(const OpGdsCounters& op) override;
    void CopyBuffer(const OpCopyBuffer& op) override;

private:
    template <typename F>
    void WithComputeState(const ComputeState& cs, F&& f);

    AmdGpu::Liverpool& liverpool;
    Rasterizer& rasterizer;
};

} // namespace NativeG4
} // namespace Vulkan

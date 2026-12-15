// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>

#include "g4_exec.h"
#include "g4_recorder.h"

namespace Vulkan::NativeG4 {

namespace {
struct {
    std::atomic<u64> ops_run{}, ops_unsupported{}, blocked{}, unknown{};
} g_stats;

template <class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};
template <class... Ts>
Overloaded(Ts...) -> Overloaded<Ts...>;
} // namespace

bool ParseBatchNop(std::span<const u32> body, u64& id, u32& generation) {
    if (body.size() < NativeBatchNopDwords - 1 || body[0] != NativeBatchPayload) {
        return false;
    }
    id = static_cast<u64>(body[1]) | (static_cast<u64>(body[2]) << 32);
    generation = body[3];
    return true;
}

RunResult RunNativeBatch(u64 id, u32 generation, Device& device) {
    BatchPool& pool = BatchPool::Instance();
    OpBatch* batch = pool.Find(id, generation);
    if (!batch) {
        pool.NoteStaleNop();
        ++g_stats.unknown;
        return RunResult::Unknown;
    }
    while (batch->next < batch->ops.size()) {
        const Op& op = batch->ops[batch->next];
        bool supported = true;
        bool blocked = false;
        std::visit(Overloaded{
                       [&](const OpDispatch& o) { device.Dispatch(o.cs, o.groups); },
                       [&](const OpDispatchIndirect& o) {
                           device.DispatchIndirect(o.cs, o.args_address, o.args_offset);
                       },
                       [&](const OpBarrier& o) { device.Barrier(o); },
                       [&](const OpWriteLabel& o) { device.WriteLabel(o); },
                       [&](const OpWaitLabel& o) { blocked = !device.LabelReady(o); },
                       [&](const OpGdsCounters& o) { device.GdsCounters(o); },
                       [&](const OpCopyBuffer& o) { device.CopyBuffer(o); },
                       [&](const OpClear& o) { supported = device.Clear(o); },
                       [&](const OpEliminateColorClear& o) {
                           supported = device.EliminateColorClear(o);
                       },
                       [&](const OpCopyImage& o) { supported = device.CopyImage(o); },
                       [&](const OpDraw& o) { supported = device.Draw(o); },
                   },
                   op);
        if (blocked) {
            ++g_stats.blocked;
            return RunResult::Blocked;
        }
        ++(supported ? g_stats.ops_run : g_stats.ops_unsupported);
        ++batch->next;
    }
    pool.Release(id);
    return RunResult::Done;
}

ExecStats GetExecStats() {
    return {g_stats.ops_run, g_stats.ops_unsupported, g_stats.blocked, g_stats.unknown};
}

} // namespace Vulkan::NativeG4

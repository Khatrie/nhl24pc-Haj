// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// nhlport (native G4GPU): op batches and their place in the command stream.
//
// A G4GPU context still owns a Gnmx command buffer: the frame owner submits it, and slots that
// are not native yet still write packets into it. To keep native work in exactly the order the
// packets would have run, each run of native ops gets one NOP in that command buffer carrying the
// batch id. The fork's command processor hands the id to Execute() (g4_exec.h) when it reaches
// the NOP. Consecutive native ops share one batch as long as nothing else was written to the
// command buffer in between.

#pragma once

#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "g4_ops.h"

namespace Vulkan::NativeG4 {

class BatchPool {
public:
    static BatchPool& Instance();

    /// Appends an op for the command buffer `cb` (dcb or ccb address). Opens a batch and writes
    /// its NOP when the previous batch of this command buffer is no longer at the end of it.
    /// Returns false when the command buffer has no room and its reserve callback failed (the
    /// guest would have dropped the packet too).
    bool Append(u64 cb, Op op, u64 frame);

    /// GPU thread: the batch a NOP names, or nullptr if it was already run or reclaimed (a
    /// command buffer submitted twice; logged by the caller).
    OpBatch* Find(u64 id, u32 generation);
    /// GPU thread: the batch has run to the end.
    void Release(u64 id);

    /// Drops batches whose NOP was never executed (command buffer discarded) once they are
    /// `max_age` frames old. Called from the frame owner.
    void Reclaim(u64 current_frame, u64 max_age = 8);

    struct Stats {
        u64 batches_opened{};
        u64 ops{};
        u64 reclaimed{};
        u64 stale_nops{};
    };
    Stats GetStats() const;
    void NoteStaleNop();

private:
    struct Open {
        u64 batch_id{};
        u64 cmd_ptr_after_nop{}; // the command buffer's write pointer right after our NOP
    };
    static bool WriteNop(u64 cb, u64 id, u32 generation, u64& cmd_ptr_after);

    mutable std::mutex mutex;
    std::unordered_map<u64, std::unique_ptr<OpBatch>> batches;
    std::unordered_map<u64, Open> open; // per command buffer
    u64 next_id{1};
    u32 generation{1};
    Stats stats{};
};

} // namespace Vulkan::NativeG4

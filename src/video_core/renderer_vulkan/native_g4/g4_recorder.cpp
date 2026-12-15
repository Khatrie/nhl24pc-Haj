// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "g4_layout.h"
#include "g4_recorder.h"

namespace Vulkan::NativeG4 {

using namespace Layout;

BatchPool& BatchPool::Instance() {
    static BatchPool pool;
    return pool;
}

// PM4 type-3 NOP: header 0xC0001000 | (count << 16), count = body dwords - 1.
bool BatchPool::WriteNop(u64 cb, u64 id, u32 gen, u64& cmd_ptr_after) {
    constexpr u32 Body = NativeBatchNopDwords - 1;
    u64 ptr = Rd<u64>(cb + Cb::CmdPtr);
    if ((Rd<u64>(cb + Cb::End) - ptr) / 4 < NativeBatchNopDwords) {
        // Same reserve call the Gnm wrappers make: bool (*)(cb, dwords, user).
        using ReserveFn = bool(PS4_SYSV_ABI*)(u64, u32, u64);
        const auto reserve = reinterpret_cast<ReserveFn>(Rd<u64>(cb + Cb::ReserveFn));
        if (!reserve || !reserve(cb, NativeBatchNopDwords, Rd<u64>(cb + Cb::ReserveUser))) {
            return false;
        }
        ptr = Rd<u64>(cb + Cb::CmdPtr);
    }
    const u32 words[NativeBatchNopDwords] = {
        0xC0001000u | ((Body - 1) << 16),
        NativeBatchPayload,
        static_cast<u32>(id),
        static_cast<u32>(id >> 32),
        gen,
    };
    Copy(ptr, reinterpret_cast<u64>(words), sizeof(words));
    cmd_ptr_after = ptr + sizeof(words);
    Wr<u64>(cb + Cb::CmdPtr, cmd_ptr_after);
    return true;
}

bool BatchPool::Append(u64 cb, Op op, u64 frame) {
    std::scoped_lock lk{mutex};
    auto it = open.find(cb);
    const u64 cmd_ptr = Rd<u64>(cb + Cb::CmdPtr);
    OpBatch* batch = nullptr;
    if (it != open.end() && it->second.cmd_ptr_after_nop == cmd_ptr) {
        if (const auto b = batches.find(it->second.batch_id); b != batches.end()) {
            batch = b->second.get();
        }
    }
    if (!batch) {
        const u64 id = next_id++;
        u64 after = 0;
        if (!WriteNop(cb, id, generation, after)) {
            return false;
        }
        auto fresh = std::make_unique<OpBatch>();
        fresh->id = id;
        fresh->generation = generation;
        fresh->command_buffer = cb;
        fresh->frame = frame;
        batch = fresh.get();
        batches.emplace(id, std::move(fresh));
        open[cb] = Open{id, after};
        ++stats.batches_opened;
    }
    batch->ops.push_back(std::move(op));
    ++stats.ops;
    return true;
}

OpBatch* BatchPool::Find(u64 id, u32 gen) {
    std::scoped_lock lk{mutex};
    const auto it = batches.find(id);
    if (it == batches.end() || it->second->generation != gen) {
        return nullptr;
    }
    // A batch can still grow while its command buffer is open; the GPU thread only reaches the
    // NOP after the command buffer was submitted, and the engine appends nothing after submit.
    if (const auto pending = open.find(it->second->command_buffer);
        pending != open.end() && pending->second.batch_id == id) {
        open.erase(pending);
    }
    return it->second.get();
}

void BatchPool::Release(u64 id) {
    std::scoped_lock lk{mutex};
    batches.erase(id);
}

void BatchPool::Reclaim(u64 current_frame, u64 max_age) {
    std::scoped_lock lk{mutex};
    for (auto it = batches.begin(); it != batches.end();) {
        if (current_frame > it->second->frame + max_age && it->second->next == 0) {
            for (auto o = open.begin(); o != open.end(); ++o) {
                if (o->second.batch_id == it->first) {
                    open.erase(o);
                    break;
                }
            }
            it = batches.erase(it);
            ++stats.reclaimed;
        } else {
            ++it;
        }
    }
}

BatchPool::Stats BatchPool::GetStats() const {
    std::scoped_lock lk{mutex};
    return stats;
}

void BatchPool::NoteStaleNop() {
    std::scoped_lock lk{mutex};
    ++stats.stale_nops;
}

} // namespace Vulkan::NativeG4

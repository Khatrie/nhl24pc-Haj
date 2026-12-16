# Renderer threading contracts

Ownership, queue boundaries and lifetime rules for the multi-threaded renderer work (T0–T2), plus the game-side renderer settings and UI hooks (last section). The current findings are in `native/NATIVE_DRAW_PATH_PLAN.md` and the work queue is `native/TASK_QUEUE.md`.

## Threads today

| Thread | Owns |
|---|---|
| `GpuCommandProcessor` (Liverpool::Process) | PM4, registers, texture/buffer/memory-tracker state, the draw scheduler's command pool and command buffers, `SendCommand` callbacks |
| Guest threads | Fault into `BufferCache::ReadMemory` / `InvalidateMemory`; block in `SendCommand<true>` |
| `GpuSchedPriorityPendingOpsRunner` | Runs `DeferPriorityOperation` callbacks after a graphics tick (image downloads, screenshots); records nothing |
| Present thread | `present_scheduler` / `flip_scheduler` |
| `GpuReadbackCompletion` (T0; on by default since T0-07, off with `NHLPORT_ASYNC_READBACK=0`) | Waits on the transfer semaphore and copies readback data into guest backing |

Queue submission on every queue is serialized by the static `Vulkan::Scheduler::submit_mutex`.

## T0: asynchronous readback completion (`NHLPORT_ASYNC_READBACK=1`)

Requires the transfer-queue readback path (default; `NHLPORT_READBACK_DRAIN=1` disables both).

### Flow

1. A guest thread faults on a GPU-modified page. `ReadMemory` posts a command (`SendCommand<false>`) and waits on its own `binary_semaphore`.
2. The GPU thread computes the 512 KB window, subtracts the downloaded ranges from `gpu_modified_ranges`, takes a **held** staging allocation (`Request(..., deferred=true)`), records the copy into a **per-slot** transfer command buffer, submits it, and returns. At most 4 readbacks are in flight; a fifth waits for and finalizes the oldest (back-pressure).
3. `GpuReadbackCompletion` waits on the transfer semaphore, invalidates the staging range, writes the data into guest backing (`TryWriteBacking`), marks the slot Ready, and posts `FinalizeReadyReadbacks` to the GPU thread.
4. **Finalization runs on the GPU thread only**, either from that command or before the next draw or dispatch (`BufferCache::FinalizeReadbacks`):
   - frees the staging allocation;
   - runs a synchronous `DownloadMemory` of the window, which downloads only GPU writes recorded after the copy was submitted; if there were none, it unmarks the window (this unprotects the pages);
   - applies the CPU-write mark for write faults;
   - releases the guest thread.

### Invariants

- **Until finalization the window stays GPU-modified in the memory tracker,** so its pages stay protected.
  - GPU-thread reads of guest memory (stream copies, `SynchronizeMemory` uploads, `ObtainBufferForImage`) check `IsRegionGpuModified` and use the GPU copy instead.
  - Other guest threads touching the window fault and queue behind it.
  - Direct GPU-thread pointer accesses fault into `DownloadMemory`.
- **Every `DownloadMemory` first calls `ResolvePendingReadbacks`** for its range: it waits for overlapping slots to become Ready and finalizes them. Pending windows are therefore disjoint.
- **Writes that bypass page protection call `ResolvePendingReadbacks(..., data_only = true)` first,** so the copy-back cannot overwrite a newer value: `BufferCache::InlineData` and the EOP/EOS fence writes in `liverpool.cpp`.
  - `data_only` (T0-06) waits only for readbacks whose downloaded ranges overlap the write, because the copy-back writes nothing else.
  - New readbacks and faults still resolve against the whole window, because they change protection state.
- **Ownership:**
  - The GPU thread owns all slot fields and the Free↔InFlight transitions, and does all memory-tracker, range-set and staging-pool mutation.
  - The completion thread only reads slot fields published under `readback_mutex` and moves InFlight→Ready.
  - Command buffers are recorded only on the GPU thread. A slot's command buffer is reused only after the slot is Free, which implies its transfer completed.
- **Locks:**
  - The GPU thread never holds a lock while waiting for a slot.
  - The completion thread takes `readback_mutex`, `MemoryManager::mutex` (shared, inside `TryWriteBacking`, exactly as the synchronous path does on the GPU thread) and briefly `Liverpool::submit_mutex`.
- **Shutdown:** `~BufferCache` stops and joins the completion thread, which drains its queue first, then releases any guest thread still waiting.
- **Measurements:**
  - `readback_wait_ns` keeps meaning "GPU command thread blocked on readbacks"; in async mode it counts dependency waits only.
  - `async readback #N` log lines report depth, dependency waits, re-downloads, slot-full waits and merges.
- **T0-08 readback merge (on by default; `NHLPORT_READBACK_MERGE=0` off):** a fault-driven readback skips the up-front `ResolvePendingReadbacks` of its window. In-flight readbacks of the window have already left `gpu_modified_ranges`, so the new copy only takes newer ranges; transfer-queue order plus the FIFO completion thread keep guest writes in order. A fault with nothing new to download attaches its waiter to the newest pending readback that covers the window. When a readback finalizes while a newer pending one covers its window, it hands its waiters on and skips the re-download and unprotect; only the last one re-downloads, unprotects and releases everyone. Partial window overlaps, non-fault downloads and the `data_only` resolves (InlineData, image write-back, image-to-buffer) keep the old waits. All of it runs on the GPU thread.

- **Two more resolve points,** added after the independent review (T0-04):
  - `TextureCache::DownloadImageMemory` resolves overlapping readbacks before it writes back or schedules a deferred image write-back. Its callers all run on the GPU thread.
  - `SynchronizeMemoryFromImage` resolves first. It writes the arena without adding to `gpu_modified_ranges`, so finalization would not repair a transfer copy torn by it.
- **Writes recorded on the graphics queue after submission:**
  - Writes through `ObtainBuffer(is_written)` may race the transfer read. They are repaired, because finalization re-downloads `gpu_modified_ranges` before unprotecting.
  - `BufferCache::InlineData` resolves before its `runtime.InlineData`.

### Known residual risks (from review)

- **Deferred image write-backs** run on the priority-ops thread. A readback submitted after one is scheduled is unordered against it; that is the same as the sync path, where the GPU thread wrote concurrently.
- **Ungated `CopySparseMemory` reads** of a window can see a mix of old and new bytes while the completion thread writes, instead of consistent stale bytes. Gated paths are unaffected.
- **Any GPU write into a pending window** turns finalization into a synchronous download. That is correct, but it costs a `Flush` and a wait. Watch the `re-downloads` count in the log.
- **Shutdown:**
  - The destructor releases only guests whose readback is in a slot, not commands still queued in Liverpool.
  - Liverpool's thread must stop before `~BufferCache`.
  - `join` can hang on device loss.
- **Guest wake-up latency** now depends on the GPU thread reaching a draw, dispatch or command boundary, instead of happening right after the wait.

## T1: prepare/record split (design input from T1-01)

**Inventory summary:**
- About 45 direct `CommandBuffer()` call sites in 10 files.
- Recording is interleaved with preparation inside a draw: uploads, tiling dispatches, backing-sample blits and `FlushBarriers` in `BindResources` and `BeginRendering`.
- `UploadCommandBuffer()` is unused.
- `SubmitExecution` records `FlushBarriers` through `on_submit` while holding `submit_mutex`.
- Payloads live in reused members or on the stack and must be copied into packets:
  - descriptor writes in `Rasterizer::buffer_infos` / `image_infos` / `set_writes`;
  - the template payload in a stack array;
  - `push_data`;
  - runtime barrier vectors;
  - stack vertex-input arrays;
  - debug label strings from `fmt::format` temporaries.

**First slice (T1-02 contract):**
- **Stream only the tail of `Draw` / `DrawIndirect`,** after their last `FlushBarriers`:
  - push constants,
  - push descriptors (payload copied),
  - `DynamicState::Commit` output,
  - `beginRendering`,
  - `bindPipeline`,
  - vertex-input / vertex / index binds,
  - the draw.
- **`Scheduler::CommandBuffer()` becomes a drain point:** wait until the recorder is idle, then record inline. A mutex/condition-variable handover gives the happens-before edge that Vulkan's external synchronization needs.
- **`Flush` / `Finish` / `Wait` / `SubmitExecution` drain first.**
- **Decision caches stay on the prepare side:** pipeline binds, dynamic-state dirty bits, `render_state`, barrier accumulation.
- **First measure drains per draw.** A mid-draw drain removes the overlap.

**T1-02 drain measurement (`NHLPORT_T1_DRAIN_STATS=1`, `tools\run_t1_drain_stats.cmd`):**
- `Scheduler::CommandBuffer()` takes a defaulted `std::source_location`. With the switch on, each request on the GPU command thread is counted, by call site, as either *tail* (inside the streamable tail) or *prepare-side* (anywhere else).
- `Rasterizer::Draw` / `DrawIndirect` call `scheduler.SetRecordTail(true)` after the `Barriers` phase mark and `SetRecordTail(false)` after the `Record` mark. That is exactly the slice above (push constants, push descriptors, dynamic state, `BeginRendering`, `BindPipeline`, the draw).
- A draw counts as **drained** if any prepare-side request happened since the previous draw's tail. With an asynchronous recorder, that request would have to wait for the previous tail to finish, so the share of drained draws bounds the overlap T1 can get.
- Every 500,000 draws `shad_log.txt` gets a `T1 drains:` line: drained share, prepare-side and tail uses per draw, and the top 15 prepare-side sites.
- Limits: recording through a `vk::CommandBuffer` copy obtained earlier is attributed to the site that obtained it. Vertex/index binds currently sit before `FlushBarriers`, so they show up as prepare-side sites even though the contract streams them; read them out of the site list before deciding.
- **Decision rule for T1-03:** if most draws are drained by sites that cannot move into the tail (uploads, detiling, barriers), T1 needs those moved to a pre-pass first (or T2); if the drains come from the vertex/index binds and `FlushBarriers` alone, reorder those into the tail and go ahead with the recorder.

## T1-03: recorder thread (spec from T1-03.1, binding on W2/W3)

Switch: `NHLPORT_T1_RECORDER=1` (default off). Only the rasterizer's scheduler (`Presenter::draw_scheduler`) gets a stream; `Rasterizer::Rasterizer` calls `scheduler.EnableCommandStream()` when the variable is `1`. The present and flip schedulers never stream.

### Shape: one tail, two sinks

The draw tail is written once as templates over a *command sink* `Cmd`, instantiated twice:
- `vk::CommandBuffer`: switch off. The same Vulkan calls in the same order as HEAD. The only extra per-draw cost is the `TailWriter()` null check.
- `CommandStream::Writer`: switch on. Each call copies its arguments into the ring as a packet; the recorder thread replays it on the target command buffer.

Templated functions (explicitly instantiated for both sinks in their `.cpp`; each non-template original stays and forwards with `CommandBuffer()`, so prepare-side callers drain):

| Function | File (owner) | Prepare side (stays on command thread) | Packets |
|---|---|---|---|
| `Rasterizer::RecordPendingBinds<Cmd>` | `vk_rasterizer.cpp` (W3) | clears `pending_binds` flags | `setVertexInputEXT`, `bindVertexBuffers[2]`, `bindIndexBuffer` |
| `Pipeline::BindResources<Cmd>` | `vk_pipeline_common.cpp/.h` (W3) | template-payload build, `desc_heap.Commit`, `updateDescriptorSet*` | `pushConstants`, `pushDescriptorSetWithTemplateKHR` (used bytes only), `pushDescriptorSetKHR` (deep copy), `bindDescriptorSets` |
| `DynamicState::Commit<Cmd>` | `vk_scheduler.cpp` (W2) | dirty bits | the `set*` calls |
| `Scheduler::BeginRendering<Cmd>` / `EndRendering<Cmd>` | `vk_scheduler.cpp` (W2) | `render_state`, `is_rendering` | `endRendering`, `beginRendering` (deep copy of `RenderingInfo`) |
| `Scheduler::BindPipeline<Cmd>` | `vk_scheduler.cpp` (W2) | `session.graphics/compute_pipeline` | `bindPipeline` |
| `Rasterizer::RecordDrawTail<Cmd>` (new, from the `Draw`/`DrawIndirect` tails) | `vk_rasterizer.cpp` (W3) | `UpdateDynamicState` register decoding, phase marks, `DebugState`, draw trace | `draw*` |

`Draw` / `DrawIndirect` after `SetRecordTail(true)`:
```cpp
if (auto* writer = scheduler.TailWriter()) [[unlikely]] {
    RecordDrawTail(*writer, ...);
    scheduler.EndTail();   // publish + per-draw metrics
} else {
    auto cmdbuf = scheduler.CommandBuffer();
    RecordDrawTail(cmdbuf, ...);
}
```
`UpdateDynamicState` is split: `PrepareDynamicState(pipeline, is_indexed)` (register decoding into `DynamicState`) runs first, then `dynamic_state.Commit(instance, cmd)` inside the tail.

The non-template `Scheduler::BindPipeline` must record through `CommandBuffer()` (today it uses `session.primary` directly, which would bypass the drain).

### Writer interface (`vk_command_stream.h`, W2)

Member functions with the same names and argument types as the `vk::CommandBuffer` calls the tail makes today (vulkan-hpp `ArrayProxy` or pointer overloads as used), so templated bodies compile unchanged:
`pushConstants(layout, stages, offset, size, const void*)`; `pushDescriptorSetKHR(bind_point, layout, set, ArrayProxy<const vk::WriteDescriptorSet>)`; `pushDescriptorSetWithTemplateKHR(tmpl, layout, set, const void* data, size_t size)` (**extra size argument**; the template body uses `if constexpr` for the sink type); `bindDescriptorSets(bind_point, layout, first, ArrayProxy<const vk::DescriptorSet>, ArrayProxy<const u32>)`; `setVertexInputEXT(ArrayProxy<bindings2>, ArrayProxy<attributes2>)`; `bindVertexBuffers(first, count, const vk::Buffer*, const vk::DeviceSize*)`; `bindVertexBuffers2(first, count, buffers*, offsets*, sizes*, strides*)`; `bindIndexBuffer`; every `set*` used by `DynamicState::Commit`; `beginRendering(const vk::RenderingInfo&)`; `endRendering()`; `bindPipeline`; `draw`, `drawIndexed`, `drawIndirect`, `drawIndexedIndirect`, `drawIndirectCount`, `drawIndexedIndirectCount`.

Deep copies: `WriteDescriptorSet` arrays copy `pBufferInfo` / `pImageInfo` / `pTexelBufferView` by `descriptorCount` and assert `pNext == nullptr`; `RenderingInfo` copies its color attachments, depth and stencil attachments and asserts `pNext == nullptr`. Pointers are fixed up to the copies in ring memory at write time. Non-template push-descriptor deep copies are counted.

### Ring

- One byte ring, 4 MiB, allocated once by `CommandStream`. Variable-size packets (`{RecordFn fn; u32 size; u16 type;}` header, 16-byte aligned) instead of fixed slots plus a slab: same properties (bounded, no per-packet allocation) and no slot-size waste. A packet that does not fit before the end writes a wrap marker and starts at offset 0. A packet larger than a quarter of the ring is an `ASSERT`.
- `RecordFn = void (*)(vk::CommandBuffer, const std::byte*)`; the recorder calls `fn(target, payload)`.
- Backpressure: when the free space is too small, the producer waits on the condition variable; waits and their time are counted.

### Handover and drains (mutex + condition variable)

- The producer appends packets into unpublished space. `Publish()` (end of each tail, and the first step of every drain) sets `published` **under the mutex** and notifies only if the recorder is sleeping. The recorder takes `published` under the mutex, records the batch without the lock, then sets `consumed` under the mutex and notifies a waiting drain or backpressured producer. Every hand-over of the command buffer, both ways, therefore goes through the mutex (happens-before), never through bare atomics.
- `Drain(reason)`: returns immediately if nothing has been published since the last drain (producer-local flag, no shared state touched). Otherwise publish, wait until `consumed == published`, count the reason and the wait time.
- The recorder idles with a bounded spin (pause/yield, about 20–50 µs, on a relaxed hint copy of `published`) and then sleeps on the condition variable; this is only a wake-up heuristic, not a handover.
- Drain points (W2): `Scheduler::CommandBuffer()` (one combined flag check with the T1-02 drain stats, so no extra branch when off); `SubmitExecution` (start, before `on_submit`); `EndSession` (before `primary.end()`); `BeginSession` (then `SetTarget(new primary)`, asserted idle); `Wait`; the non-template `BeginRendering` / `EndRendering` / `BindPipeline` through `CommandBuffer()`; `~Scheduler` / `~CommandStream`. `Flush` and `Finish` reach `SubmitExecution`. Presenter, ImGui, host passes, the blit helper and tile manager get `draw_scheduler.CommandBuffer()` and drain there. Readback paths use their own command buffers and are untouched.
- A `CommandBuffer()` call *inside* a streamed tail is still correct: the drain publishes the tail's packets first, then records inline.

### Shutdown and errors

- `~CommandStream`: `Drain(Shutdown)`, request stop, notify, join. The stream is declared after `command_pool` in `Scheduler`, so it is destroyed first. The producer never blocks during destruction (it is the destroying thread or already stopped); the recorder keeps consuming until stop, so a backpressured producer is always released.
- Recorder thread: unknown packet type → `ASSERT_MSG` with type, offset, `published` and `consumed`. Any exception is logged with the same context, then rethrown (terminates, as on the command thread).

### Metrics (`T1 recorder:` line every 500,000 streamed draws, W2)

Interval seconds; draws/s; packets/s; MiB/s; peak queue depth (bytes and packets); drains/s by reason; drain wait ms/s; backpressure waits/s and ms/s; recorder busy % (time inside batches / wall time); non-template push-descriptor deep copies per draw. Thread name `shadPS4:GpuRecorder`.

### Lifetime rule

The recorder lags the producer by at most one drain interval. Any Vulkan object referenced by a packet must survive until the next drain. Objects freed through `DeferOperation` or tick-based recycling are safe, because submit drains first. Any **immediate** destroy on the command thread of a buffer, image, view, pipeline, layout, template or sampler must drain first (`scheduler.CommandBuffer()` or an explicit drain). The W5 audit lists these sites.

### As built (`4f103d54`, staged `e925001e…`)

- Files: `vk_command_stream.h/.cpp` (new); `vk_scheduler.h/.cpp`; `vk_rasterizer.h/.cpp`; `vk_pipeline_common.h/.cpp`; `CMakeLists.txt`; `diag_log.cpp` (env list).
- Differences from the spec above:
  - `Scheduler::Wait` does **not** drain. Queued packets belong to the current tick, which is only waited on after its `Flush`, and `SubmitExecution` drains (QA S3).
  - `EndSession` drains at its top, before `on_session` and `upload.end()`.
  - `Rasterizer::OnSubmit` drains (`Scheduler::DrainCommandStream()`, counted as *submit*) before sampler GC, which destroys samplers immediately (W5 A3).
  - `CommandStream::EndTail` asserts a single producer thread. Drains may come from any thread; they are mutex-protected. `~Presenter` finishes from the main thread after the GPU thread has been joined.
- Known limitation: the devtools shader editor (`PipelineCache::ReplaceShader`, ImGui thread) destroys pipelines immediately. That is already a race in HEAD, and it is not made safe by T1 (W5 A5). Do not use the shader editor with the recorder on.
- With `NHLPORT_T1_DRAIN_STATS=1`, the per-site counts are not comparable with T1-02 runs: the tail takes one `CommandBuffer()`, and the non-template `BindPipeline` is now a prepare-side site.

## T1-04: guest copy worker (CP60-07, `NHLPORT_GUEST_COPY_WORKER=1`, default off)

Read-only stream copies of guest memory (`ObtainBuffer`, `!is_written && size <= 16 KiB && !GpuModified`) run on a worker thread (`shadPS4:GpuCopy`) instead of the command thread. Files: `buffer_cache/guest_copy_worker.h/.cpp`; hooks in `core/memory.h/.cpp`, `amdgpu/liverpool.cpp`, `renderer_vulkan/vk_rasterizer.cpp`, `page_manager.cpp`.

### Ownership

- The command thread is the only producer. It decides what to copy and where, reserves the destination with `StreamBuffer::Reserve` (no flush; the worker is enabled only when the stream buffer is mapped and host-coherent), enqueues `(addr, dest, size)` and records the GPU use as before.
- The worker only reads guest backing (`CopySparseMemory`) and writes the reserved destination. It touches no cache, tracker or Vulkan state.
- Ring: 4096 slots, `published` / `consumed` counters. A full ring blocks the producer (backpressure, counted). The idle worker spins about 4096 pauses, then sleeps on a condition variable.

### Drains and waits

- **Submit:** the rasterizer submit callback calls `BufferCache::DrainGuestCopies()` first, so the GPU never reads an unwritten range. Stream and staging ranges are reused only after their tick is free on the GPU, which implies that tick was submitted and drained.
- **Emulator writes:** `MemoryManager::BeforeGuestWrite(addr, size)` scans the pending jobs and waits until the last overlapping one has landed. It is a single atomic hook, null when the worker is off. Called from:
  - `TryWriteBacking`, which covers EOP/EOS fences, `BufferCache::InlineData`, `DownloadMemory`, the readback thread and texture-cache backing writes;
  - Liverpool DumpConstRam;
  - ZpassDone occlusion results;
  - EOS GdsStore;
  - the WriteData and ReleaseMem fallback memcpys;
  - MemSemaphore Signal and Decrement;
  - `Rasterizer::FillBuffer` CPU fill, `InlineData` fallback and `CopyBuffer` CPU memcpy;
  - guest write faults (signal and userfaultfd handlers, whole faulting page; 07f).
- **Not covered:**
  - guest writes that do not fault (unprotected or CPU-dirty pages, other VA aliases of the same memory);
  - HLE writes through the backing view on guest threads;
  - the memset of released flexible memory.
- **Shutdown:** `~BufferCache` clears the hook, then destroys the worker, which drains, stops and joins.

### Verify mode (`NHLPORT_GUEST_COPY_WORKER_VERIFY=1`)

- The producer snapshots the source at enqueue. The worker compares its own copy with the snapshot, counts mismatches, logs the first 32 (`CP60-07 verify:`) and writes the snapshot, so behaviour stays identical to the synchronous path.
- It also asserts a single producer thread.
- Counters go into a `CP60-07 copy worker:` line every 1M copies: copies, MiB, busy %, drains and wait, range checks, waits and wait, backpressure, mismatches.

### Stage 2: uploads (`NHLPORT_GUEST_COPY_UPLOADS=1`, rejected, keep off)

- The guest→staging copies of `SynchronizeMemory` go through the same worker.
- Verify found 1102 mismatches in 79M copies in one VA region. These are guest-thread writes to pages that had just been uploaded and re-protected.
- 07f (wait on write faults) reduced that to 690. The remainder comes from a writer that does not fault: likely an aliased mapping of the same direct memory, or an HLE backing write. It is not identified.
- The gain was 0.2–0.5 µs/draw, below the 0.5 bar. Do not enable it until that writer is found.
## S: shader/pipeline cache fixes (design input from S01/S02 audit)

- **S01.** Port the two hunks of HajDEO `6b08321a` in `shader_recompiler/ir/passes/shared_memory_barrier_pass.cpp`:
  - wider `IsDivergent`;
  - a `splits_waves` condition.
  
  It changes NVIDIA SPIR-V → `ShaderBinaryVersion` 9→10. The `resource_patching_pass.cpp` depth split is already present.
- **S02a.** The permutation id is "Nth variant seen" (`vk_pipeline_cache.cpp` ~833/850):
  - Replace it with `HashCombine(params.hash, spec.Hash())`, where `Hash` covers exactly the fields `StageSpecialization::operator==` compares.
  - Bounded probing on collision.
  - `ShaderMetaVersion` 8→9.
- **S02b.** Preload drops the clip-distance discard fragment shader:
  - it is not serialized (`vk_pipeline_serialization.cpp` ~186-207);
  - the constructor checks the live `runtime_infos` while preloading.
  
  Fix: serialize `fragment`, use `!sdata.fragment.empty()` when preloading, and bump `PipelineKeyVersion` 3→4.
- **Open question:** `runtime_infos[Fragment].hw.fs.clip_distance_emulation` is stale when no fragment shader is bound, and it is not in the pipeline key.
- **One combined bump** costs one cold-cache session. The profile does not change, so the `.old` backup is not triggered.

## Game side (eboot v1.00): renderer settings and UI hooks

Moved here on 2026-12-16 from docs/GAME_RENDERER_DEEP_DIVE.md (static analysis, December 10) and
docs/SCALEFORM_UI_HOOKS.md. Offsets are relative to the eboot load base (`MemoryPatcher::g_eboot_address`)
of base game v1.00 and are not valid for 1.60. The full original text, with the December 3 and 5 thread
tables, the loading and Oodle estimate and the testing notes, is
`git show 13e45b96:docs/GAME_RENDERER_DEEP_DIVE.md` and `git show 13e45b96:docs/SCALEFORM_UI_HOOKS.md`.

### What the December 10 analysis settled

- The game's own threads are not the limit (Frostbite `Job0`-`Job5` at about 40% each, about 3.5 cores of
  slack). Frame rate in heavy scenes is draw count times the emulator's per-draw cost.
- There is no game-side cinematic frame cap. The only frame knobs in the settings are `MaxSimFps`
  (settings object +0x30, simulation rate) and `ForceVSyncEnable` (+0x14C). The 30 Hz `sceVideoOutSetFlipRate`
  calls are ignored by config (`ignore_flip_rate`).
- Storing the archives decompressed is not worth it: at most about 0.1-0.2 s per match load.
- Heavy-frame passes (draw-log classification): G-buffer 5 MRT 1080p + D32 (29-39% of draws), 1080p depth
  prepass (9-20%), local-light shadows R16F 512x256 x2 layers + D16 (9-20%, filtered in place by a compute pass;
  hypothesis: filtered 16-bit local-light shadows), sun cascades D16 2048x1024 (9-12%), velocity R16G16F + R8
  (8%), forward/HDR R11G11B10 (7-11%), and in some frames a 768x432 view (6%, planar reflection candidate).
  The G-buffer tests and writes depth with GEQUAL itself, so the prepass is not needed for correctness.

### Result (shipped): depth prepass off, spotlight shadow cache on

- In-run A/B (`NHLPORT_GAME_SETTINGS_SET/_FIXED/_AB`): shadow cache cut about 12% of draws in heavy scenes;
  prepass off on top cut heavy scenes from 2,571 to 1,917 draws (median 18.8 -> 16.95 ms, p90 24.7 -> 20.1 ms,
  frames over 17.5 ms 66% -> 40%). Shadow-occlusion and silhouette culling gave 0-5%, not shipped.
- Flipping a setting mid-run costs about a 10-frame hitch, so it ships as a fixed patch:
  `game_patches/nhl24.xml` "Depth prepass off, spotlight shadow cache on" (01.00 only; a 01.60 entry needs the
  1.60 eboot). It turns two loads into constants: `ZPassEnable` read at `eboot+0x72f99f4`
  (`mov al,[rsi+268h]`) and the shadow cache flag at `eboot+0x72f87dc` (`mov al,[r14+609h]`). The render loop
  copies the live settings every frame; no game code writes either value after start-up.
- Diagnostics: `NHLPORT_DIAG_GAME_SETTINGS=1` (live values), `NHLPORT_DIAG_SETTINGS_WATCH=2` (hardware read-watch).
  A draw-log capture with the bind thread on crashed in `GpuBind`; capture with `NHLPORT_BIND_THREAD=0`.
- Not done: the occluder-mesh prepass (0x220) and duplicated caster work across passes. Lower-quality settings
  (crowd LOD, shadow resolution, reflections) are Khat's choice, since they change the image.

### Settings manager

- Global pointer at `eboot+0xBBDB0D0`; lock at +0x70 (lock `0xDF5C40`, unlock `0x8D90830`). Hash map keyed by the
  settings class TypeInfo address: buckets +0xC8, count +0xD0, node `{key, object, next}` at +0x00/+0x08/+0x10,
  bucket = `key % count`. Found from `0x704C5B0`, which formats `"WorldRender.Enable %d"`.
- TypeInfo keys: WorldRenderSettings `eboot+0xA9A11A8`, ShaderSystemSettings `eboot+0xA9A0478`. Field offsets come
  from descriptors built as `lea name; mov r64, packed` with `packed = offset << 48 | flags << 32 | name hash`
  (`tools/hms-investigation/tools/typeinfo`, `--fields Class`).
- WorldRenderSettings: `Enable` 0x226, `ZPassEnable` 0x268, `FullZPassEnable` 0x1DD, `PartialZPassEnable` 0x203,
  `ForegroundZPassEnable` 0x25B, `OccluderMeshZPrepassEnable` / `...DrawEnable` 0x220 / 0x237,
  `DynamicEnvmapEnable` 0x235, `MotionBlurEnable` 0x202 (flag 0x2000), `ShadowmapResolution` 0x144,
  `ShadowmapQuality` 0x50 (other class).
- `/data/commandline.txt`, then `/app0/commandline.txt`, is read at boot (`0x5EF5EBE`) into argv
  (`0xBA24970`/`0xBA24978`). Whether settings are accepted from it is unconfirmed.

### Scaleform / Zinc UI hook points

From the discarded menu-mouse experiment (branch `claude/project-thread-mskkrw`, December 10). Useful for UI
diagnostics and per-movie UI timing.

| What | Offset / slot | Notes |
|---|---|---|
| `MovieImpl` vtable | `0xA50CA50` | Shared by every UI movie. Check two known slots before patching. |
| `Advance` | vtable +0xD8 | Once per movie per UI frame. A naked trampoline saving rdi..r9 and xmm0-2, then `jmp` to the original, works. |
| `HandleEvent` | +0x130 / `0x62121B0` | `HandleEvent(movie, GfxEvent*)`; mouse event `{u32 type; u32 modifiers; float x, y, scroll; u32 button; u32 mouse_index}`, type 1 move, 2 down, 3 up, 4 wheel, 1920x1080 guest space. |
| `SetMouseCount` | +0x170 / `0x6213A60` | Count at movie +0x2400; must be 1 before mouse events are accepted. |
| Log-state vtable | `0xA50C350` | `movie+0x10` state bag, vtable +0x20 `GetState(bag, 2)`; log object at log state +0x18, vtable +0x10 `LogMessage(self, const u32* id, const char* fmt, va_list*)`. Chaining it routes Scaleform/ActionScript warnings to shad_log. |
| UX logging flags | `0xBB09C08`, `0xBB09C98` | Set byte +0x29 to 1 once populated (poll until non-null). |

- Guest varargs are SysV `va_list`; copy it before formatting so the chained original sees it intact.
- Globals used only from inline asm need `__attribute__((used))` or the LTO link fails.
- Patch vtable slots with `VirtualProtect`; the vtable fills a few seconds after boot (600 x 20 ms retries was enough).
- Menus are Zinc/UX AS3 in `zinc.swf` / `uxzinc.swf` inside
  `Data/Gen4b/superbundlelayout/nhl_installpackage_00/cas_01.cas`, indexed by `Data/Gen4b/globals.toc`
  (Oodle-compressed; patch by appending to the cas and updating the four toc fields, as the controls-font patch
  does). A running game locks `cas_01.cas`.

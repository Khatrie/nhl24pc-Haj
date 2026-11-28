# Renderer threading contracts

Ownership, queue boundaries and lifetime rules for the multi-threaded renderer work (T0–T2). The plan and expected gains are in `PERFORMANCE_ROADMAP.md`; the task list is `PERFORMANCE_TASKS.md`.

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

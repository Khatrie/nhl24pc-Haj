# Parallel draw preparation: design

Goal: cut about 30% of GPU command thread (`GpuCommandProcessor`) time on frames with 2,500 to 3,000 draws by preparing draws in parallel.

Status: option 3 approved. Step 0 (measurement, §5 M1–M3) is built in CP60-10; steps 1–6 are not built yet.

The design is based on the source at `db5c821b` and on the draw-phase profile from run `phase-p08-1` (exe `cp60-08`, `NHLPORT_DIAG_DRAW_PHASES=1`). §1.1 and §3.1 add the timer-free numbers from the CP60-10 runs.

## 1. Budget

Command-thread time per draw or dispatch, frames with ≥ 2,500 draws (114 frames, about 2,850 draws each, frame time 30.4 ms, instrumented):

| Phase | µs/draw | Share |
|---|---|---|
| Command thread total | 10.52 | 100% |
| Outside draws: PM4 decode, register writes, events, labels, DMA | ~0.71 | 7% |
| `Filter` | 0.07 | 1% |
| `Pipeline` (`GetGraphicsPipeline`) | 1.46 | 14% |
| `Targets` (`PrepareRenderState`) | 0.27 | 3% |
| `Resources`: buffers | 3.98 | 38% |
| … of which cached obtain | 1.59 | |
| … stream obtain | 0.83 | |
| … sharp | 0.28 | |
| … access check | 0.28 | |
| … GPU-written image invalidate | 0.27 | |
| … special (flatbuf, LDS) | 0.10 | |
| `Resources`: texture lookup | 1.01 | 10% |
| `Resources`: views | 0.52 | 5% |
| `Resources`: samplers | 0.10 | 1% |
| `RenderState` (`BeginRendering`) | 0.28 | 3% |
| `VertexIndex` | 0.19 | 2% |
| `Barriers` | 0.12 | 1% |
| `Descriptors` | 0.48 | 5% |
| `DynamicState` | 0.14 | 1% |
| `Record` | 0.20 | 2% |
| `Reset` | 0.36 | 3% |
| `Dispatch` (compute path, all phases) | 0.64 | 6% |

- The timers add an estimated 2.2 to 2.7 µs per draw. Uninstrumented, the command thread is about 8 µs per draw, or about 23 ms per 2,850-draw frame.
- The shares are assumed to carry over to uninstrumented runs. The target of −30% is about −2.4 µs per draw, or about −7 ms per heavy frame.
- Per draw: 11.5 bound buffers (5.4 stream copies, 4.3 cached obtains), 4.4 textures, 0.07 render-pass begins.
- The T1 recorder already moves the Vulkan recording of the draw tail off this thread. The guest copy worker already moves the stream `memcpy`s off. What is left on the command thread is decision and bookkeeping work.

### 1.1 Timer-free budget (CP60-10, M2 cycles, timers off)

Frames with ≥ 2,500 draws after a 60 s warm-up, CPU-vs-CPU match, threads pinned (`NHLPORT_PIN_THREADS=1`), exe `cp60-10m`:

| Run | Frames | Draws + dispatches | Frame time | Command thread | µs/draw | GPU busy |
|---|---|---|---|---|---|---|
| `aa-pin-1` | 153 | 2,863 | 22.8 ms | 20.1 ms | 7.02 | 10.9 ms |
| `memo-pin-1` | 148 | 2,888 | 22.2 ms | 19.9 ms | 6.89 | 10.5 ms |
| `aa-nopin-1` (unpinned) | 225 | 2,814 | 23.0 ms | 22.0 ms | 7.83 | 11.3 ms |

- Uninstrumented, the command thread costs **about 7.0 µs per draw** pinned, not the 8 µs estimated above. The phase timers add about 3.5 µs per draw.
- These frames run at about 44 FPS. The command thread is busy 88% of the frame and the GPU 48%, so they are command-thread bound.
- **60 FPS budget:** 16.67 ms / 2,863 = **5.82 µs per draw** on the slowest stage, handoff included. At 2,750 draws it is 6.06 µs.
- **Bind stage (B) estimate.** The timers cannot be split by stage without timers, so the share of owned work is a range:
  - If the timer cost is spread in proportion to phase time, owned work keeps its 71% share: 0.71 × 7.0 = 5.0 µs.
  - If it falls mostly on the owned phases (they have most of the timers), the share drops to 57%: 4.0 µs.
  - Adding a 0.25 µs handoff gives **B = 4.25 to 5.25 µs per draw**, which is under 5.82 with 0.6 to 1.6 µs of margin. P is 2.0 to 3.0 µs plus about 0.2 µs to write the packet.
- Step 1 measures the real split. It adds one cycle-counter pair around `Resolve` per draw (about 0.05 µs), which gives P and B in cycles with the other timers off. If B is then above about 5.6 µs per draw, these move to the P side before step 4.

**Measured in step 1** (`pkt-verify-1`, `pkt-ab-1` and `pkt-ab-2`, packet arm only; columns `pkt_resolve_ms` and `pkt_draw_ms`):

| Draws per frame | Frames | Command thread | Resolve (P, in draw) | Bind (B, in draw) | Outside draws (PM4, dispatches) |
|---|---|---|---|---|---|
| ≥ 2,500 | 627 | 6.89–6.97 µs | 1.37–1.44 µs | 5.35–5.51 µs | 0.42–0.64 µs |
| 1,000–1,500 | 10,276 | 8.94–9.19 µs | 1.84–1.98 µs | 6.70–6.79 µs | 1.35–1.44 µs |

- Bind is 79% of the in-draw time, more than the 71% estimated.
- At ≥ 2,500 draws, B is 5.35–5.51 µs per draw. Step 4 also moves the dispatches and the owned PM4 operations to B (part of the 0.4–0.6 µs outside draws) and adds a 0.25 µs handoff. That makes B about 5.8–6.1 µs against the 5.82 µs budget. **This is above the 5.6 µs threshold, so before step 4 these move to the P side:**
  - sharp and T#/S# decode, including `ImageInfo`/`ImageViewInfo` construction (about 0.3 µs);
  - descriptor write building for push layouts;
  - barrier-range computation for the bound buffers (the address arithmetic only, not `Runtime` state);
  - the dynamic-state diff against the previous packet.
- The dynamic-state decode already moved to P in step 1. The rest is about 0.4–0.6 µs uninstrumented, which brings B to about 5.3–5.6 µs including the handoff. Step 2 moves the decode of sharps, T#s and S#s with the user data. Step 3 adds descriptor-write and barrier-range preparation.

## 2. What the bind path reads and mutates

"Pure" means the result depends only on the registers, the user data and guest memory: it can be computed anywhere if those inputs are captured. "Owned" means the step mutates shared state that today only the command thread touches.

| Step | Reads | Mutates | Class |
|---|---|---|---|
| `FilterDraw` | regs | — | pure |
| `GetGraphicsPipeline` / `RefreshGraphicsKey` / `RefreshGraphicsStages` | context and SH regs; shader code in guest memory (first sight of a program); P2-G reuse memo | `graphics_key`, `infos[]`, `modules[]`, `fetch_shader`, `draw_indirect_params`. Per program `Shader::Info`: `pgm_base`, `user_data` (a **span into `liverpool->regs`**), `flattened_ud_buf` (**read from guest memory per draw**). `graphics_pipelines` / program cache inserts. Compile on miss | key and user data: pure. Map inserts and compile: owned (pipeline cache) |
| `PrepareRenderState` | CB/DB regs | `FindImage` for color and depth targets; `image.binding` flags | owned (texture cache) |
| `BindBuffers`: sharp | `Shader::Info` buffer list, user data, flatbuf | — | pure |
| `ClampRangeSize` | VMA map (shared lock, only for ≥ 1 GiB) | — | pure |
| `ObtainBuffer` stream branch | memory tracker GPU bits | `stream_buffer` offset and watches; copy-worker ring | owned (buffer cache) |
| `ObtainBuffer` cached branch | `address_space`, tracker | `arenas` (create/migrate), `resident_ranges` + VMA allocation + BDA page table copy (recorded); tracker state + page protections (`PageManager`); `staging_pool`; recorded upload `CopyBuffer`; `gpu_modified_ranges`; `gpu_write_ticks` | owned (buffer cache, tracker, scheduler) |
| Written buffer | — | `TextureCache::InvalidateMemoryFromGPU` (image flags) | owned (texture cache) |
| `IsBufferAccessed` | per-buffer access ranges in `Runtime` | barrier accumulation | owned (runtime) |
| `BindTextures` pass 1 | T#, `tex_info_memo` (rasterizer) | `tex_info_memo`; `FindImage`: tex memo, page table walk, image create/register/merge/free, `image_set_generation`, `TouchImage` LRU, alias bookkeeping; `image.binding`; `GetAssociatedDepth` | ImageInfo/ViewInfo build: pure. The rest: owned |
| `BindTextures` pass 2 | — | `FindTexture`: storage flags, `download_images` (mutex), `UpdateImage` (`TouchImage`, `TrackImage` → `PageManager` watchers, `RefreshImage` → guest read, detile dispatch recorded, `ObtainBufferForImage`); `RefreshPortraitOnBind` (mutex); `FindView` (view creation on miss); `Runtime::Transit` (layout/access state) | owned |
| `BindSamplers` | S#, `ta_bc_base` | `GetSampler` map, sampler creation on miss | key: pure. Lookup: owned |
| `BeginRendering` | regs | `FindRenderTarget` / `FindDepthTarget` (`UpdateImage`, `LinkMeta`), `Transit`, `render_state` | owned |
| `BindVertexBuffers` / `BindIndexBuffer` | fetch shader, V#s, regs | `ObtainBuffer` (as above), `pending_binds` | sharp/range merge: pure. Obtain: owned |
| `FlushBarriers` | — | records barriers | owned (scheduler) |
| Tail (`Descriptors`, `DynamicState`, `Record`) | regs (dynamic state decode), `set_writes` | `desc_heap.Commit` (non-push layouts), dynamic-state dirty bits, T1 ring | decode: pure. Rest: owned (scheduler) |
| `ResetBindings` | — | `image.binding` cleared; `Runtime::AccessBuffer` per bound buffer | owned |

Other writers of the same state, all on the command thread today:
- **PM4 handlers in `liverpool.cpp`:** 53 `rasterizer->` calls. Among them `CopyBuffer` ×7, `FillBuffer` ×4, `InlineData` ×3, `ResolvePendingReadbacks` ×2, `OnFence` ×5, `ReadDataFromGds`, `Flush`, `Finish`, `OnSubmit`. There are also direct guest-memory writes (labels, EOP/EOS, `WriteData`, semaphores) behind `BeforeGuestWrite`.
- **`SendCommand` callbacks** from guest threads: readbacks and texture-cache unmaps.
- **`FinalizeReadbacks` / `PopPendingOperations`** at the top of every draw.

Fault handlers on guest threads call `InvalidateMemory`, which touches the tracker under its region locks, and `ReadMemory`, which posts to the command thread.

**Summary.** The pure work is about 3.0 µs/draw (29%):
- PM4 decode 0.7;
- pipeline key and user data, most of 1.46;
- sharps 0.28;
- ImageInfo/ViewInfo build, an estimated 0.3 of the 1.01 lookup;
- sampler keys, dynamic-state decode, filter, about 0.3.

The owned work (≈ 7.5 µs) mutates five structures that interlock: buffer cache, texture cache, memory tracker/`PageManager`, `Runtime` barrier state, and scheduler recording. Uploads, detiles and residency binds record commands in draw order.

## 3. Options

### Option 1: N resolve workers on frozen snapshots, misses deferred

The command thread forks the pure part of the current draw (sharps, image infos, sampler keys, pipeline key hash) to N workers. It probes caches read-only while nothing mutates them, then joins and does the owned work.

- **Expected saving:** only the pure work of one draw can run in parallel, about 1.0 to 1.3 µs. Fork/join per draw costs 0.3 to 0.6 µs with spinning workers, or more with condition variables. **Net 0.5 to 1.0 µs (5–10%).**
- Read-only cache probes such as the tex memo and the CP60-09a obtain memo need the caches frozen during the probe. The command thread therefore waits, which removes the overlap.
- CP60-09a shows the limit of this kind of probe: it skipped 71% of cached obtains and the gain was not measurable.
- **Risk:** low to moderate. The probes need generation validation, which is already built: CP60-09a page generations and `image_set_generation`.
- **Verdict:** does not reach the goal on its own. It is useful later, inside option 3's bind stage.

### Option 2: shard the caches by address

Shard threads own disjoint address ranges: tracker regions, arenas, the images they contain. A draw's bindings are dispatched to the shards and joined.

- **Expected saving:** in theory up to half of `Resources`, about 2.5 µs. In practice, fork/join on every draw plus cross-shard traffic takes most of it.
- **Risks (high):**
  - Images alias buffers: `InvalidateMemoryFromGPU`, `ObtainBufferForImage`, texel buffers backed by images.
  - `PageManager` protections are process-wide.
  - `stream_buffer`, `staging_pool` and the readback slots are single objects.
  - All upload, detile and BDA copies must be recorded in draw order into one command buffer.
  - Barrier tracking in `Runtime` is global.
  - Every one of these becomes a lock or a cross-shard message. Ordering bugs would show up as rare corruption.
- **Verdict:** not recommended.

### Option 3: two-stage pipeline (recommended)

The two stages split the work as follows:
- **Stage P (prepare), the current command thread:** PM4 decode, register writes, and the pure resolve. For each draw or dispatch it emits a `DrawPacket` holding everything the bind side needs:
  - the resolved pipeline pointer;
  - the per-stage user data copied out of `regs`;
  - flatbuf contents;
  - buffer V#s with clamped ranges;
  - T#s with built `ImageInfo`/`ImageViewInfo`;
  - S# keys;
  - decoded render-target descriptors;
  - dynamic state;
  - vertex and index sharps;
  - draw parameters.
- **Stage B (bind), a new thread `shadPS4:GpuBind`:** runs every owned step in packet order. That covers the caches, tracker, `Runtime`, barriers and descriptors. B feeds the existing T1 recorder. Every other operation that touches owned state becomes an ordered packet on the same ring and executes on B:
  - PM4 `CopyBuffer`/`FillBuffer`/`InlineData`/`OnFence`/`ReadDataFromGds`;
  - guest-memory label writes;
  - `SendCommand` callbacks;
  - readback finalization.

**Expected saving:**
- Throughput is max(P, B) plus handoff: P ≈ 3.0 µs, B ≈ 7.5 µs, handoff about 0.2–0.3 µs per packet (one ring write and one publish, as in the T1 recorder).
- Result: 7.7–7.8 µs against 10.5 instrumented, **−26 to −29%**. Most heavy frames are command-thread bound (GPU busy 11–15 ms against 28–30 ms of command thread), so the frame time follows.
- Timer-free (§1.1): B 4.25–5.25 µs against 7.0 µs today, **−25 to −39%**. That puts heavy frames at 12.2–15.0 ms of B time, under the 16.67 ms budget for 60 FPS.
- A later step can split B again, with option-1 style resolve helpers inside B validated by generations. That could add 1–1.5 µs.

#### 3.1 The recorder after step 4

Once B is faster, the T1 recorder (`shadPS4:GpuRecorder`) is the next stage in line. Two measurements of it disagree, and only one is real work:

| Measure | µs/draw, ≥ 2,500 draws | Core share at 44 FPS | At 60 FPS, 2,863 draws |
|---|---|---|---|
| Thread cycles (`rec_cyc_ms`, M2) | 5.6–5.7 | 71–74% | 96–112% |
| Recording time (`recorder busy`, `CommandStream::RecorderThread` around `RecordBatch`) | 1.6–1.9 | 10–16% | 28–33% |

- The difference is the recorder's idle spin: after each empty ring it yields for up to 30 µs (`RecorderSpin`) before it sleeps. The command thread publishes a packet every 7 µs, so the recorder almost never sleeps, and the spin shows up as CPU time. The "77% at 45 FPS" figure counts that spin.
- The real recording cost is about 1.7 µs per draw, about 3× below the 5.82 µs budget. The recorder does not limit step 4.
- The spin still occupies a core. With B there are four spinning or busy threads: P, B, recorder and copy worker. On the 8-core test machine that fits. On a 4-core machine the spins must yield to work, so step 5 adds a spin budget per thread.

**Plan if the recorder does saturate** (recording time above about 70% of the frame budget, that is above about 4 µs per draw at 2,863 draws):
1. **Cut redundant calls at the writer.** Skip a dynamic-state or bind packet that repeats the previous value. This is cheap, because the writer already holds the state.
2. **Batch per draw.** Write one packet per draw holding all its calls, so the recorder makes one indirect call per draw instead of about 7.5 (today 52k packets/s against 7k draws/s).
3. **Per-pass secondary command buffers.** Each rendering pass (`BeginRendering` … `EndRendering`) is recorded into its own secondary command buffer by one of two recorder threads, and the primary only executes them in order. This doubles recording throughput. It needs `VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT`, inheritance of the dynamic state, and the barriers kept outside the passes as today.
4. **Descriptor buffers** (`VK_EXT_descriptor_buffer`) in place of push descriptors. B writes the descriptors into mapped memory, and the recorder only binds an offset.

Step 4 checks the recorder before it counts a gain: its exit criterion requires recorder busy below 50% of the frame on heavy frames. Otherwise options 1–2 come first, so that step 4 does not just move the wall.

**Correctness risks and the rule for each:**

1. **Guest memory read early.** P reads flatbuf data, sharps held in memory and shader code ahead of B.
   - If a PM4 write queued before the draw (label, `WriteData`, DMA) has not run on B yet, P reads stale data.
   - Rule: P keeps a small list of pending emulator write ranges, published by P and retired by B. Before P reads guest memory for a draw, it drains B if an overlapping write is still pending. There are tens of such writes per frame, so drains are rare.
2. **Guest memory read late.** Stream copies happen on B, which runs behind P. Today P would already have executed later PM4 writes, so B's copy could see a newer value.
   - Rule: P never writes guest memory. All emulator writes become B packets, which keeps them in stream order relative to the stream copies.
3. **Shared mutable `Shader::Info`.** `user_data` is a span into `liverpool->regs`, and `flattened_ud_buf` is rewritten per draw.
   - Rule: per-draw values move into the packet. `Info` stays immutable after compilation, and every reader on B takes the packet copy.
   - This is the largest code change. It touches `GetSharp`, the fetch shader, push data and `MakeUserData`.
4. **Waits on memory** (`WaitRegMem`, `CondExec`, label polls) and register reads.
   - Rule: P drains B before it evaluates them, because B may hold the pending write.
   - Same for flips, `Finish`, submits requested by P, and shutdown.
5. **Command-thread-only callers.** `SendCommand`, `FinalizeReadbacks`, `PopPendingOperations`, `GetGpuCommandProcessorThread()` checks (`UnmapMemory`) and `ASSERT`s that name the command thread all become B.
   - The readback design (T0) says "GPU thread only". Under this design that means B.
6. **Pipeline compile on P.** A compile stalls P only, and B keeps draining queued packets, which is better than today.
   - `PipelineCache` becomes P-owned. B only reads the pipeline object and its immutable `Info` through the packet.
   - Pipeline destruction (shader editor, cache eviction) must drain B and the recorder.
7. **Compute queues.** `ProcessCompute` interleaves with graphics on the same thread. Its dispatches become packets in the same ring, so their order is kept.
8. **Packet size.** Estimated 2–4 KB per draw. An 8 MiB ring holds about 2,000 draws, about one heavy frame.
   - Back-pressure: P waits.
   - Copy cost: about 3 KB × 2,850 draws × 60 fps ≈ 0.5 GB/s, which is acceptable.

## 4. Incremental plan

Every step is behind its own switch, default `=0`, and has a verify mode. Steps 1–3 are expected to be neutral, at most +2% command-thread time. The gain appears at step 4.

| Step | Switch | What | Verify mode | Exit criterion |
|---|---|---|---|---|
| 0 | — | Measurement fixes from §5 (in-run A/B, cycle metric, pinning). **Built, CP60-10** | — | Two same-exe arms differ by < 2%. **Met:** −0.1% [−2.3, +2.0] |
| 1 | `NHLPORT_DRAW_PACKET=1` | **Built for graphics draws (CP60-10 step 1). Results: 0 mismatches in 9M verified draws; cost +0.1–0.2% at 1,000–1,500 draws; split measured (§1.1). **Step 1b (dispatches): the compute registers are copied at resolve, and the bind side, the HLE copy shader and the compute fast paths read the copy. 0 mismatches in 1.5M verified dispatches; cost −0.2% [−1.4, +1.1].** Single thread. `Draw`/`DrawIndirect`/`Dispatch*` split into `Resolve(regs) → DrawPacket` and `Bind(packet)`; `Bind` reads only the packet. A cycle-counter pair around `Resolve` gives the real P/B split (§1.1) | `_VERIFY=1`: at bind time, recompute every packet field from `regs` (still current, single thread) and compare; count mismatches by field | 0 mismatches over a full match; cost ≤ +2%; B ≤ 5.6 µs/draw at ≥ 2,500 draws, or move work to P first (§1.1) |
| 2 | (same switch) | **Built (CP60-10 step 2), in a different form: the resolve decodes every buffer V#, T# and S#, copies the flatbuf, and moves the push data, clip planes and border colour base into a `ResourcePacket`. The bind steps, the HLE copy shader and the compute fast paths read only that, so they no longer read `user_data`, `flattened_ud_buf` or `pgm_base` of `Shader::Info`. The pipeline cache still writes those fields on the P side, which step 4 allows. Verify: 0 mismatches in 13M draws and 1.5M dispatches. Cost +0.7% [−1.5, +3.0] and +0.2% [−2.3, +2.7]. Resolve grew by about 0.3 µs per draw, but B did not shrink measurably (5.37 µs at ≥ 2,500 draws), so the decode was cheap on B. Step 2b (built) moves the `ImageInfo`/`ImageViewInfo` construction to the resolve: per binding, `StageResources` carries the `ImageDesc`s, and `BindTextures` only looks them up. Verify: 0 mismatches in 11M draws and 1.4M dispatches. Cost −0.9% [−2.4, +0.5] and 0.0% [−1.5, +1.5] at 1,000–1,500 draws. At ≥ 2,500 draws, resolve grew to 1.94–2.05 µs (from 1.71–1.73), and B fell to 5.07–5.25 µs (from 5.36–5.39), so B moved by about 0.2 µs.** Planned: per-draw user data and flatbuf move out of `Shader::Info` into the packet; `Info` is immutable after compile | Assert that `Info` is unchanged across a draw; compare packet user data with `regs` | 0 mismatches, 0 asserts |
| 3 | `NHLPORT_BIND_OPS=1` | **Built (CP60-10 step 3) as a check, not yet as `Op` objects: draws and dispatches run in a bind scope; the owned rasterizer operations (DMA fill/copy, inline writes, fences, readbacks, GDS reads, flush/finish/submit, markers), the queued command callbacks and the EOP flip run in op scopes; the packet resolve runs in a prepare scope. Hooks in `Scheduler::CommandBuffer`, `BufferCache::ObtainBuffer`, `TextureCache::FindImage` and `Rasterizer::InvalidateMemory` count owned accesses on the command thread outside every bind scope and log the first per call site. Frame columns `bind_ops`, `bind_drains`, `bind_drains_blocked`, `bind_outside`, `bind_guest_writes`. First run: the resolve was clean; one site was outside: the EOP flip (`VideoOutDriver::SubmitFlipInternal` → `Presenter::PrepareFrame`, about 3 accesses a frame), now scoped. Second run (13.7k frames): 0 outside accesses. Per frame, mean (at ≥ 2,500 draws): 728 ops (1,041), 190 wait points (273), of which 4.3 (4.0) found the condition unmet, and 370 guest writes (543). So a bind thread has to be drained about 4 times a frame. The other waits pass on the first test, as they do today, because the CP does not submit GPU work between the test and the wait. Cost with the check off, pinned A/B at 1,000–1,500 draws: +1.4% [−1.1, +4.0] and −1.2% [−3.6, +1.2]. Verify: 0 mismatches in 12M draws and 1.5M dispatches. B at ≥ 2,500 draws: 5.01–5.20 µs.** Planned: every owned-state operation (§2 "other writers") goes through an `Op` executed inline in stream order; the would-drain points (§3 risks 1, 4) are marked and counted | Ownership asserts at the cache entry points (in bind context); pending-write overlap counter | Drain points per frame known; 0 asserts |
| 4 | `NHLPORT_BIND_THREAD=1` (`ab`; `_VERIFY=1`; `_WAITS=overlap`; `_READS=relaxed`) | **Built (CP60-10 step 4). P resolves draws and dispatches into `BindItem`s in a bounded 64-slot ring (`vk_bind_queue.h`: spin 30 µs, then a condition variable; backpressure on a full ring). B (`shadPS4:GpuBind`) runs the old bind half (`BindDraw`, `BindDrawIndirect`, `BindDispatchDirect`, `BindDispatchIndirect`). The owned rasterizer operations, the queued command callbacks, the readback finalize, the EOS/EOP/release-mem/semaphore/zpass guest writes, the const-RAM dump and the flip NOP signals run on B in stream order, as `Op` items (`RunOrdered`). An op with a guest write records its range. P drains B: before an IB read or a strict resolve when a write is pending, at every wait point (semaphore, both WaitRegMem, CondExec, Rewind), after every submit/flush/finish, for GDS reads, page faults, unmaps and the FilterDraw fast paths, and on an A/B arm handover. Shutdown: stop, B drains the ring, join, before the recorder and copy worker stop. First verify run: the flip NOP raised `GfxFlip` on P while the buffer-label write was still queued on B (`Out of order flip IRQ`). The flip signals are now ops. Verify run (12.0k frames, 20M items): 0 ownership violations, 23M walker re-reads on B with 0 changed. Pinned in-run A/B, literal rule (3 runs, pooled), ≥ 2,500 draws: arm off 23.98 ms (41.7 FPS, 383 frames), arm on 22.02 ms (45.4 FPS, 590 frames). Paired difference −5.3% [−15.2, +4.6], 9 pairs; 2,000–2,500: +5.0% [−7.4, +17.5]; 1,000–1,500: 0.0% [−0.4, +0.4]. On heavy frames P drains 546 times a frame and waits 13.8 ms; P busy 15.3 ms, B busy 18.4 ms (old P 21.9 ms), recorder 14.3 ms. Most drains are wait points (1.23M per 10M items) and submits (0.72M): with B behind, a wait condition is almost always unmet on P, because its label write is still queued. `_WAITS=overlap` + `_READS=relaxed` (2 runs, outside the literal rule, not verified): wait drains unchanged, read drains 110k → 70 per 10M items, ≥ 2,500 draws −11.9% [−18.6, −5.3] (6 pairs), 2,000–2,500 −10.2% [−17.7, −2.7] (10 pairs). Not a clear win under the literal rule; no candidate staged.** **Step 4b (built): (1) Wait forwarding. An op that writes guest memory records its range and, when the packet carries it, its bytes: EOP/RELEASE_MEM Data32/Data64, EOS fence data, WRITE_DATA up to 32 bytes, DMA fills (a repeating dword). GPU clock, perf counter, GDS and copy writes stay unknown. WaitRegMem (GFX and ASC) and CondExec evaluate the polled dword on P as current memory overlaid with every pending write to it, oldest first. If any of those writes is unknown, or the value fails the test, P drains and waits on memory as before. A passing value continues without a drain; B performs the write before anything P queues later. Register-space waits read P registers and never drain. Semaphore waits and Rewind still drain when blocked or overlapped, because P decrements the semaphore in place. `NHLPORT_BIND_THREAD_WAITS=all` restores the literal rule. (2) Submits: a finished submit drains only when it is the last one outstanding (`num_submits` goes to 0, which `WaitGpuIdle`/`IsGpuIdle` observe); the end-of-batch `OnSubmit`/`Flush` are ordered ops and the batch end still drains before the GpuIdle interrupt. Finish and GDS reads still drain (they return a value to P). (3) `NHLPORT_BIND_THREAD_READS=relaxed`: the resolve no longer drains on any pending write; IB reads drain only on an actual overlap. P reads no indirect-args memory (B fetches them through the buffer cache), so there is nothing to re-hash there. Verify (`_VERIFY=1`, relaxed reads, 12k frames, 21M items): 2.42M forwarded waits (2.37M through a pending value), 0 mismatches after the verify drain; 47k IBs re-hashed on B, 0 changed; 24M walker re-reads, 0 changed; 0 ownership violations. Pinned in-run A/B, 6 runs, `NHLPORT_AB_PERIOD=60`, relaxed reads: ≥ 2,500 draws 23.47 → 18.30 ms (42.6 → 54.6 FPS), paired −21.6% [−24.1, −19.0], 50 pairs; 2,000–2,500 −10.3% [−13.9, −6.6], 82 pairs; 1,500–2,000 +1.3% [−3.6, +6.1]; 1,000–1,500 +0.6% [+0.2, +1.0]. Heavy frames, thread on: P busy 13.5 ms (off 21.4), B busy 17.3 ms, recorder 12.9 ms (off 18.0). Per frame: 13 drains (7.5 wait, 0.0 submit, 0.1 read, 5.6 other: fast paths, faults), 3.6 ms drain wait, 6.7 ms ring-full wait, 276 forwarded waits. B is now the limit. Candidate: `toolsun_cp60_bindthread.cmd`.** Design: B runs on `shadPS4:GpuBind`; ring and drains as in the T1 recorder (mutex/cv handover, bounded spin) | (a) ownership asserts now check the thread; (b) P hashes every guest range it read for a packet, B re-hashes before use, and a difference is a reorder hazard; (c) P copies the register subset into the packet and B recomputes the pure fields | 0 hazards and 0 mismatches over verify runs of all scenes; then an in-run A/B; recorder busy < 50% of the frame on heavy frames (§3.1) |
| 4c | default (`NHLPORT_BIND_THREAD=0` off; `_READS=strict` restores strict reads) | **CP60-11: bind thread with relaxed reads on by default.** Soaks: two full CPU-vs-CPU games, about 25 min each, unpinned, crossing every period break, with goals, replays and overtime. Verify soak (`_VERIFY=1`, `NHLPORT_BIND_OPS=1`, 84k frames, 145M items): 0 hazards, 0 forwarded-wait mismatches in 16.3M, 0 changed command buffers, 0 ownership violations, no criticals. Non-verify soak (84k frames): mean 16.99 ms, p50 16.67, p99 23.2, 6 frames > 100 ms (match and scene loads, P waiting on B during image creation); 1,000–2,500 draws 59.6–59.9 FPS; ≥ 2,500 draws 19.1 ms (52.3 FPS), P 15.5 ms, B 18.0 ms, ring-full wait 6.3 ms. Staged exe `6F026B30`, backup `release\backup\nhl24_374c8014.exe` | — | — |
| 4d | `NHLPORT_T1_STREAM_OPS=1` (`ab`; default off) | **CP60-12: streamed recorder ops.** Profile (`phase-b-1`, pinned, phase timers): at ≥ 2,500 draws B spent 6.87 µs/draw in the draw phases, 3.9 of it in buffers (cached obtain 1.75); the "sharp" and sampler shares are mostly timer cost, so moving pure work to P was dropped. B's wall time exceeded its CPU time by 1.9 ms/frame: every direct `CommandBuffer()` use drains the T1 recorder (4,000+ drains/s, 30–73 ms/s of drain wait). The switch writes the barrier before each draw tail, and the whole compute dispatch (barrier, rendering end, descriptors, pipeline bind, dispatch, indirect dispatch), into the recorder stream instead. Only at those explicit points: a first version that streamed every `FlushBarriers`/`EndRendering`/`BindPipeline` crashed in verify (B and the recorder recording into one command buffer, because callers held a direct command buffer across the streamed call). Verify (`sops-verify-2`, 38M items): 0 hazards, 0 forwarded-wait mismatches, 0 ownership violations. Pinned in-run A/B, period 60, 6 runs pooled: ≥ 2,500 draws frame 19.05 → 18.11 ms, paired −5.4% [−8.6, −2.1] (104 pairs); B busy −6.3% [−9.1, −3.4]; P −4.7%; recorder +4.4%; 2,000–2,500 −1.4% [−4.0, +1.1]; 1,500–2,000 −1.4% [−2.5, −0.2]; 1,000–1,500 +0.2% [−0.1, +0.6] (at the 16.7 ms cap) | Thread verify (`_VERIFY=1`) with the switch on | No crash, 0 hazards; frame time better at ≥ 2,500 draws |
| 4e | default (`NHLPORT_T1_STREAM_OPS=0` off) | **CP60-13: streamed recorder ops on by default.** Soaks, unpinned, full CPU-vs-CPU games with every period break: verify soak 1 (`soak-s1`, `_VERIFY=1`, `NHLPORT_BIND_OPS=1`, 82.7k frames, 155M items): 0 hazards, 0 forwarded-wait mismatches in 16.5M, 0 changed command buffers, 0 ownership violations, no criticals; but two freezes mid-game (6.0 s, then 19.1 s; flip pending, the bind thread inside one item with 0% CPU, every GPU thread idle, the first with 6 s of GPU latency) and one 1.0 s frame. Not seen in any earlier run. A slow-item warning (`CP60-10 bind thread: item kind K took N ms (site)`, items of 250 ms and more, with diagnostics on) was added to find the op. Non-verify soak (`soak-s2`, 84.3k frames): mean 17.02 ms, p50 16.67, p99 23.3, max 380 ms (match load), no slow items; 1,000–2,500 draws 59.6–59.9 FPS; ≥ 2,500 draws 19.05 ms (52.5 FPS), P 15.5 ms, B 17.5 ms, ring-full 6.1 ms. Verify soak 2 (`soak-s3`, 84.0k frames, 171M items): all zeros, max 394 ms (match load), no slow items, so the freeze did not recur in two more games; cause still unknown. Also: `NHLPORT_T1_DRAIN_STATS=1` now lists the sites whose command-buffer use actually drained the recorder. Staged exe `F01B70D5`, backup `release\backup\nhl24_6f026b30.exe` | — | — |
| 4f | default (`NHLPORT_T1_STREAM_COPIES=0` off; `ab`) | **CP60-14: streamed buffer copies, updates and fills on by default.** Drain attribution (2c977b07, `drain-2`): 0.057 recorder drains/draw, 0.045 from `Runtime::CopyBuffer` (its `EndRendering`, `FlushBarriers` and `CommandBuffer`), 0.007 `InlineData`, 0.003 `FillBuffer`. `CommandStream::Writer` gained `copyBuffer`, `updateBuffer` and `fillBuffer` packets; the three `Runtime` calls record through `Scheduler::CopyWriter()` on the tail producer and fall back to `CommandBuffer()` elsewhere. Audit: none of the 33 `CommandBuffer()` holders calls them while holding (`Presenter::PrepareFrame` holds across `DownloadImage`/`Transit`/`FlushBarriers` only, which drain); staging blocks are reused only after their tick completes and every submit drains; readback callers `Finish()`. Verify (`copies-v1`, 470 s, 46M items): 0 hazards, 0 forwarding errors. Pinned in-run A/B, runs 2-5 pooled (run 1 discarded, operator interference): at ≥ 2,500 draws, 156 pairs: frame -1.3% [-2.8, +0.3] (not significant), B busy -2.4% [-3.7, -1.0], recorder -1.1%, ring full -5.0%; B busy -3.1 to -5.5% in the 1,000-2,500 bands; P flat. Full-game watchdog soak (`soak-c1`, unpinned, no screenshots): 119k frames, 219M items, 0 hazards, no stalls, p99 21.2 ms. Default build (`drain-3`): 0.003 drains/draw. Removes B work; no measured FPS gain. Staged exe `FD3E14F2`, backup `release\backup\nhl24_f01b70d5.exe` | — | — |
| 5 | — | Tuning: thread placement, drain dedup, packet compaction | — | — |
| 6 | `NHLPORT_BIND_RESOLVE=1` | Optional: option-1 helpers inside B for tex memo / obtain memo probes, validated by generations | Full path on every hit, compare (as in CP60-09a) | Only if B is still the bottleneck |

Rough size:
- Steps 1–2 are the bulk of the code: packet layout, `Info` decoupling, about 1,500 lines in `vk_rasterizer`, `vk_pipeline_cache`, the shader `Info`/sharp helpers and `liverpool`.
- Step 3 touches about 60 call sites.
- Step 4 reuses the `CommandStream` ring pattern.

## 5. Measurement noise

**Observed** (CP60-09, same exe, frames with 1000–1500 draws):
- Switch-off runs ranged from 11.34 to 12.44 µs/draw.
- The third run of each 4-run series was 13.6–14.2 in both series.
- That is a spread of about 20%, and the levers being tested were 3–8%.

**Causes, likely and not separated:**
- laptop boost and thermal state (Ryzen 7 7435HS);
- run order;
- CPU-vs-CPU matches that differ in content;
- Windows thread placement;
- background load.

The proposals, cheapest first:

### M1. In-run interleaved A/B (recommended first)

- Switches become flippable at frame boundaries: an atomic arm flag toggled every K frames (for example 120, about 2 s). Each switch defines its flip point:
  - memo: flush entries on flip;
  - batch: publish on flip;
  - worker: drain on flip.
- `nhl24_frames.csv` gets an `arm` column.
- Analysis compares the arms within draw-count buckets and within neighbouring windows (ABAB). Thermal, run-order and scene drift then hit both arms equally.
- With about 7,000 frames per arm in a 170 s run, the per-bucket standard error should reach about 1–2%, so 5% changes become resolvable.
- Cost: a small runtime flag per switch, plus an extension to `perf_report.py`/`cpbucket.py`.
- Limit: a switch whose effect persists (cache warm-up, page protection state) carries over across flips. Discard the first 10 frames after each flip.

### M2. Cycle-based metric

- Record `QueryThreadCycleTime` for the command thread per frame (cycles/draw) next to wall time. It is insensitive to clock changes and preemption.
- Also record the processor number at frame start (`GetCurrentProcessorNumber`), to spot migrations.

### M3. Run hygiene

- Command thread on a fixed core (ideal processor), with the recorder, copy worker and the future bind thread on other physical cores. No SMT sibling sharing.
- High-performance power plan, AC power, a fixed fan profile.
- 60 s warm-up discarded. A fixed idle gap between runs, or wait for the CPU temperature to settle if it can be read.
- ABBA ×3 with paired differences, reported with a confidence interval.

### M4. Deterministic replay (later, only if M1–M3 are not enough)

- **Capture**, for a ~10 s faceoff window:
  - every submitted DCB/CCB with its submit timing;
  - a snapshot of GPU-visible memory at the window start;
  - per-submit deltas of the CPU-dirty pages, which the memory tracker already knows;
  - CPU-side label/semaphore writes with their order relative to submits.
- **Replay** through `Liverpool` and the real renderer, without the guest.
- This removes content variation entirely.
- **Costs:**
  - several GB per capture;
  - the guest↔GPU handshakes (`WaitRegMem` on CPU-written values, readbacks) have to be replayed;
  - about 2–3 weeks of work.
- Until M1 shows it is needed, the cost outweighs the gain.

Recommendation: do M1 + M2 + M3 before step 1. Without them, the neutral steps cannot be shown neutral, and step 4 cannot be measured.

### 5.1 As built (CP60-10)

- **M1.** `NHLPORT_AB_PERIOD=<frames>` flips a global arm (`Diag::C::ab_arm`) after the frame row is written, every that many frames.
  - A switch read with `Diag::ReadSwitch` accepts `ab` and is then on only in arm 1 (`Diag::AbArmOn()`). The first such switch is `NHLPORT_OPT_OBTAIN_MEMO=ab`.
  - `nhl24_frames.csv` gets an `arm` column.
  - `tools/ab_report.py` compares the arms:
    - per draw-count bucket, on `cp_cyc_ms` per draw;
    - first 10 frames after each flip dropped;
    - paired differences of adjacent windows, with a 95% CI;
    - a recorder section.
- **M2.** `QueryThreadCycleTime` per frame for the command thread, recorder, copy worker and the future bind thread: columns `cp_cyc_ms`, `rec_cyc_ms`, `copy_cyc_ms`, `bind_cyc_ms`. They are converted to ms with a 20 ms TSC calibration at start-up.
  - On the A/A run, `cp_cyc_ms` agrees with `gpu_thr_ms` within 0.2% over the run.
  - The processor-number column was not added: with pinning it is constant.
- **M3.** `NHLPORT_PIN_THREADS=1` pins the command thread, recorder, copy worker and bind thread to logical CPUs 2, 4, 6 and 8, which are separate physical cores. `c,r,w,b` gives other CPUs. Each pin is logged in `nhl24_diag.log`. The power plan and warm-up are run settings, not code.

**Results** (170 s CPU-vs-CPU matches, period 120 frames, 60 s warm-up dropped, 1,000–1,500 draws bucket):

| Run | arm 0 µs/draw | arm 1 µs/draw | Paired difference [95% CI] |
|---|---|---|---|
| `aa-pin-1`: A/A, pinned | 9.17 | 9.05 | −0.1% [−2.3, +2.0] |
| `memo-pin-1`: obtain memo off/on, pinned | 8.87 | 8.90 | +0.4% [−0.8, +1.6] |
| `aa-nopin-1`: A/A, unpinned | 10.19 | 10.22 | −0.6% [−3.3, +2.0] |

- The A/A exit criterion holds, and a ±1.5–2% difference is now resolvable within one run. CP60-09 needed four runs and still had a 20% spread.
- The obtain memo is confirmed neutral (+0.4%), as CP60-09 concluded.
- The unpinned run is 11–15% slower per draw than the pinned ones. It was also the third run of the series, the position that was slow before, so pinning and run order are not separated. Pin in every measurement run.
- Heavy buckets (≥ 1,500 draws) have only 2–8 pairs per run in a CPU match. Comparisons there need several runs pooled, or a faceoff/replay-heavy scenario.

## 6. Open questions

- Are the shares in §1 the same without timers? Partly answered in §1.1: the total is 7.0 µs. The P/B split comes from step 1's resolve counter.
- Packet size: measure the real distribution of buffer and texture counts per draw at 2,500+ draws (currently 11.5 and 4.4).
- Is any game path a drain on every draw? For example, labels read back through `WaitRegMem` between dependent passes. Step 3's counters answer this before the thread exists.

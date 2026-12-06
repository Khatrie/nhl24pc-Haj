# NHL24 PC performance findings

Branch `performance/cinematic-renderer-overhaul`, based on `d2d799b7`. Analysis tool: `tools/perf_report.py`.

## R-STARTUP: red-zone startup regression

Always-on red-zone protection (`adb7ff53`) moved first frame from 8–10 s to typically 24–27 s. Static executable analysis and patching on the main thread dominates startup. Parallel analysis with serial patching is under evaluation; digest identity, matching counts, startup speed and a clean full match are required before enabling it by default. An on-disk analysis cache (R-08) is deferred.

| Mode | Static patching | First frame | Digest | Decision |
|---|---:|---:|---|---|
| Serial | 18,805 ms | 41.433 s | `a9b6177463170c12` | Automated startup, session `20261129-030139` |
| Parallel | 12,405 ms | 58.834 s | `a9b6177463170c12` | Automated startup, session `20261129-030238`; misses speed gate |

Session `20261128-173645` used 12 workers, decoded 308,875 functions / 33,661,620 instructions, and reported 549 red-zone functions. The owner observed a long startup and played part of a match; a full-match stability gate is still open. The file named `shad_log_serial.txt` predates this build, so no valid serial digest or patch counts exist for comparison. Pipeline warm-up took 8,473 ms (versus approximately 2,300 ms in the previous reference), and guest thread creation occurred at 24.833 s. The 14.525 s patch phase misses the 2–4 s target; phase timing and serial re-decode counts are needed before selecting an optimization.

Paired automated runs on November 29 used the same staged binary and produced identical digest and all 16 patch counts. Parallel is 66.0% of serial time, not the required 25%. Batch timing: 5,888 ms decode, 6,506 ms serial apply, 3,219 batches, zero serial re-decodes. Pipeline warm-up varied from 4,535 ms (serial) to 27,342 ms (parallel); the 41.433 s / 58.834 s first frames were also affected by the automated hidden launches and are not comparable gameplay startup benchmarks. A first detached attempt blocked on inherited console output; redirecting output fixed it. Default stays serial; full-match verification and memory measurement remain open.

Three additional parallel startup runs (`20261129-031216`, `031249`, `031317`) measured patching at 13,775 / 14,182 / 14,200 ms; decode 6,423 / 6,634 / 6,593 ms; apply 7,337 / 7,521 / 7,602 ms. All three had 3,219 batches, zero re-decodes, identical counts and digest `a9b6177463170c12`. Pipeline warm-up was 6,075 / 2,583 / 2,459 ms. The first two were stopped after patching before a first-frame CSV record; the third first frame was 26.008 s. These are hidden automated launches, not gameplay validation.

Byte-validated skip of redundant `TryPatch` decoding: paired run `20261129-031933` / `032006` measured serial 17,248 ms and parallel 10,113 ms (decode 6,607 ms, apply 3,498 ms). All counts and digest `a9b6177463170c12` match. Previous parallel apply was 7,337–7,602 ms; total remains above the 25% speed gate. This is a single paired run, and gameplay and memory gates remain open.

Parallel-only visited tracking experiment reuses the decoded-instruction map for successful addresses and retains the visited set for failed decodes. One run measured 9,118 ms total: 5,744 ms decode, 3,364 ms apply; digest and counts match serial baseline. This is one measurement; the 25% speed gate and full-match/memory gates remain open.

Direct construction of parallel decode records was independently reviewed and measured once at 8,898 ms total (5,568 ms decode, 3,280 ms apply), with matching digest and counts. This 220 ms difference against the prior single run is within unmeasured noise; benefit is not established.

Follow-up experiments (Nov 29): doubling batch limits gave 9,288 ms (4,902 decode / 4,379 apply), deferred parallel record cleanup 9,330 ms (5,619 / 3,655), and map insertion hints 8,844 / 9,081 ms. All checked digests and counts matched; none showed a reliable total improvement over the 8,898 ms result, so all were dropped. One-second private-memory samples through the digest were 1,588 MiB serial and 1,558 MiB larger-batch parallel; these whole-process samples are not a bound on extra memory or transient peaks.

Compact no-effect functions: workers retain full records through control-flow analysis, then retain instruction count, jump-table read bounds and an exact function-byte snapshot only when no red-zone or possible CPU patch applies. Changed code or earlier table dependencies trigger serial re-decode. On the same build serial patching was 17,741 ms; three parallel runs were 6,781 / 6,526 / 6,501 ms (last decode 5,830 ms, apply 664 ms), all with digest `a9b6177463170c12` and identical counts; 303,853 functions compacted. Independent source review found no blocker. One-second sampled whole-process private peak through patching was 1,588.5 MiB, not an extra-memory bound. Speed, full-match and memory gates remain open.

With compact results and 256 KiB / 512-function batches, three parallel runs measured 4,084 / 4,149 / 4,113 ms, 763 batches and zero serial re-decodes, with all patch counts and digest `a9b6177463170c12` matching the serial result. This is 23.0–23.4% of the recent 17,755 ms serial run (from the 192 KiB build, whose serial path is the same). The preceding 192 KiB paired run reached first frame in 10.917 s parallel / 23.497 s serial, with patching 4,507 / 17,755 ms. The 256 KiB build needs its own paired serial and first-frame verification, full-match gameplay and a defensible peak extra-memory measurement. One-second whole-process private samples during the three 256 KiB runs peaked at 1,429 / 1,605 / 1,605 MiB; they are not a transient allocation bound. Default remains serial.

Final 256 KiB same-binary paired startup sessions `20261129-035528` / `035601`: serial patching 17,457 ms, parallel 4,211 ms (24.1%); first frame 23.168 / 10.691 s; warm-up 2,398 / 2,547 ms. Digest `a9b6177463170c12` and all patch counts match. Automated launches reached first frame and exited, not a match. Full-match gameplay and a defensible peak extra-memory measurement remain open before default-on.

Owner completed the CPU match in session `20261129-045451`. The process exited after cache dump and play-time update, with no fatal exception in the log. Parallel patching took 4.523 s and first frame was 11.607 s. Digest `a9b6177463170c12` and all patch counts match the serial baseline. The only additional error site versus the two saved comparison logs was one renderer image-overlap error, also present in older diagnostic sessions. Visual status was not reported. Peak extra memory remains unverified and parallel remains opt-in.

The owner authorized enabling the tested path by default after gameplay. Default smoke test `20261129-115841` matched digest `a9b6177463170c12` with 4.107 s patching. The extra peak-memory gate remains unverified.

## Baseline

Source: the 82-minute Be a Pro session from November 26, 2026 (`release/user/log`, build `d6fdc8bf-dirty`). That build differs from `d2d799b7` only in `texture_cache.cpp`, because of the controller prompt-pack commit. Its environment had `NHLPORT_DIAG_FRAMES=1`, FIFO at 60 Hz, a 1920×1080 internal resolution, Relaxed readbacks, and pipeline caching enabled.

| Metric | Value |
|---|---:|
| Frames / duration | 285,238 / 81.9 min |
| Average FPS | 58.0 |
| P50 / P95 / P99 / P99.9 frame time | 16.67 / 17.10 / 33.41 / 66.46 ms |
| 1% / 0.1% low | 22.4 / 8.3 FPS |
| Frames > 50 ms / > 100 ms | 499 / 46 |
| Sustained < 55 FPS (≥ 3 s clusters) | 69 clusters, 378 s |
| Sustained < 45 FPS | 33 clusters, 156 s |
| Sustained < 30 FPS | 1 cluster, 3 s |
| Total pipeline + shader compile | 1.75 s |
| Total buffer readback wait (GPU command thread) | 161 s |

Only one one-second window looked like an intentional guest 30 FPS cadence. The slow intervals are genuine slowdowns.

## Confirmed by measurement

1. **Draw-call throughput on the GPU command thread limits cinematic FPS.**

   | Draws/s | Windows | Mean FPS | GPU command processor CPU |
   |---|---:|---:|---:|
   | 0–40k | 730 | 59.5 | 31% |
   | 40–60k | 2,373 | 59.6 | 66% |
   | 60–80k | 1,278 | 58.5 | 82% |
   | 80–100k | 392 | 51.2 | 89% |
   | 100–120k | 123 | 42.4 | 92% |

   - Draws correlate with window FPS at r = −0.49, the strongest workload correlation.
   - GPU busy time stays at 40–50%.
   - At about 90% of one core and about 90k draws/s, the whole thread costs about 10 µs per draw, PM4 processing included.
   - Slow windows also average 5.4× the texture refresh volume (237 vs 44 MiB/s), 4.2× image creation, and 9.8× expansions.

2. **Buffer readbacks block the command thread for 161 s per 82 minutes.**
   - That is 0.56 ms per frame on average, with a p99 of 5.5 ms and a maximum of 56 ms.
   - Readbacks are the leading timed component in 105 of the 499 frames over 50 ms.

3. **Frames over 50 ms, by heuristic cause:**

   | Cause | Frames |
   |---|---:|
   | Texture streaming | 262 |
   | Readback | 105 |
   | Unattributed | 100 |
   | Compilation | 15 |
   | Not rendering | 14 |
   | File reads | 3 |

   Compilation dominates the very largest spikes (374 ms, 178 ms), but they are rare.

4. **The 10.57 s pause at t = 2191.6 s is not a rendering stall.**
   - That frame has zero draws.
   - The key guest simulation thread recorded about 10,047 ms of CPU time in the frame.
   - The guest was busy, or spinning, on its simulation thread.
   - Capture wait and CPU stacks if it recurs.

## Diagnostic caveats found

- `audio_wait_ms` tracks frame time (r = 0.996). It is a symptom, not a cause.
- Per-frame thread columns (`gpu_thr_ms`, `cpu_ms`, `sim_ms`, …) are quantized to 15.625 ms. Use `nhl24_threads.csv` or windowed sums.
- The `render_passes` column counts `Rasterizer::BeginRendering` calls, which means one per draw. It does not count real Vulkan render passes. The new `vk_rendering_begins` column counts real begins.

## Code findings (source review of d2d799b7; costs are estimates until profiled)

### Command processor (per draw)

- **No register dirty tracking.** Every draw rebuilds:
  - the pipeline key,
  - per-stage specialization (`RefreshGraphicsStages` → `GetProgram`), estimated 1.5–4 µs per draw,
  - every texture lookup (`BindTextures`: `ImageInfo` construction, `FindImage`, `FindTexture`, sampler hash), about 0.5–1 µs per texture,
  - render-target and depth lookups and `LinkMeta`.
- **Render-pass churn (likely).**
  - `AccessBuffer` adds read-only stages to the pending barrier mask, so the early return in `FlushBarriers` effectively never fires.
  - Every flush ends dynamic rendering.
  - Feedback-loop targets alternate ShaderRead and attachment access, which adds a barrier on every such draw.
  - Verify with `vk_rendering_begins` before changing anything.
- **Vertex input, vertex/index buffer binds, push constants and push descriptors** are re-emitted on every draw.
- **Small fixed costs:**
  - `DebugState.DumpingCurrentReg()` takes a shared_mutex per draw.
  - `PopPendingOperations` takes a mutex per draw.

### Texture cache

- **Fixed in this branch: a default-on full GPU drain.**
  - `ApplyTextureOverride`'s array-blank path defaults to `512x512:Bc3Srgb:0f:H`. It hides the leftover Coyotes crest by content hash.
  - With no pack or environment variable, it downloaded mip 2 of up to 4 layers and called `scheduler.Finish()` on **every** refresh and expansion of a 512×512 BC3-sRGB texture array.
  - It now caches layer hashes by guest content plus layout. See the roadmap.
- **Expansion re-uploads every mip from guest memory, then copies old mips over them.**
  - Mip memoization does not help the first 1→N growth chain.
  - Render-target size changes at one address expand in both directions.
- **No image or memory reuse.** Freed images are destroyed by `vmaDestroyImage`.
- **`ApplyPortraitOverride` and the main override** download and `Finish()` on every matching refresh, with no positive or negative cache. They only run when their files are present.

### Readbacks (Relaxed mode)

- A guest CPU write to a GPU-modified page blocks the faulting thread until the GPU thread reads the data back.
- If the write is still in the open command buffer, that submission is flushed and waited on.
- Emulator-internal writers take the same path: `ReadFile` into GPU-modified pages, avplayer output, and `sceKernelMprotect`. These could skip downloads for pages that will be overwritten entirely.

### Pipelines

- `WarmUp()` builds every saved key synchronously at startup. Runtime compiles mean the key was never saved, was skipped at preload, or no longer matches.
- **Permutation identity depends on visit order.** It is `perm_idx` (`modules.size()`), so keys can churn between sessions and overwrite `.spv`/`.meta` files. Not changed yet, because it needs a cache version bump.
- **Preload drops the clip-distance discard fragment shader.** `SerializationSupport` never serializes `fragment`, and preload passes the stale `runtime_infos`. NVIDIA needs clip-distance emulation. Not changed yet, because it needs a cache version bump.
- **The driver `.vkcache` was saved only after startup warm-up.** Fixed in this branch.
- **The pipeline cache IO thread dropped queued writes at shutdown, and its request counter was a data race.** A lost decrement left the thread spinning on an empty queue. Fixed in this branch.

## Measured GPU command thread cost per draw (November 27 runs, `NHLPORT_DIAG_DRAW_PHASES=1`)

Run `phases2 11-27-26` (build `3113db94`, FIFO, 1080p windowed, RCAS on), slow windows. Totals include timer overhead and the counter regression described below:

| Phase | µs/draw |
|---|---:|
| Resource binding | 7.7 |
| — buffers (about 12 per draw, 0.42 µs each) | 5.5 |
| — texture lookup (about 6.4 per draw, 0.19 µs each) | 1.3 |
| — texture views and layout transitions | 0.8 |
| — samplers | 0.1 |
| Pipeline lookup | 1.6 |
| Descriptor push | 1.2 |
| Command recording | 0.9 |
| Per-draw cleanup (`ResetBindings`) | 0.6 |
| Vertex/index binding | 0.6 |
| Everything else | 0.9 |
| **All draw work** | **14.8** |

- **Render passes are not churning.** Real dynamic-rendering begins run at about 0.09 per draw.
- **Small read-only buffers are copied into the stream buffer on every draw.** That is about 15 KiB per draw, roughly 1 GiB/s in cinematics.
- **Bytes are not the cost; per-buffer handling is.**

### Regression from always-on profiling counters (fixed)

The sub-phase commit (`7944dcfe`) updated shared atomic counters about 15 times per draw even with profiling off. Median command-thread cost per draw in windows with at least 40k draws/s:

| Build | µs/draw |
|---|---:|
| Baseline / checkpoint 1 | 11.5 / 11.4 |
| Checkpoint 1 with profiling | 12.2 |
| `7944dcfe`, profiling off | 13.6 |
| `3113db94`, profiling on | 15.0 |

The likely cause is cache-line sharing with counters written by other threads. The counters now live in a separate cache-aligned block and are updated only while profiling. This fix still needs a gameplay check.

## Buffer binding steps (run `20261127-155502`, build `fca8b5eb`, profiling on)

| Step | µs/draw | µs per buffer |
|---|---:|---:|
| `obtain_stream` | 4.06 | 0.62 |
| `obtain_cached` | 1.68 | 0.36 |
| sharp | 0.31 | 0.03 |
| GPU invalidate | 0.35 | 0.03 |
| access check | 0.31 | 0.03 |

- **Per draw:** 6.0 stream-copied and 4.2 cached buffers per draw/dispatch, about 1 GiB/s copied into the stream buffer.
- **Cost model:** a least-squares fit over 164 one-second windows gives `obtain_stream` = 0.393 µs per buffer + 0.071 µs per KiB (R² 0.981; average buffer 3.2 KiB).
  - The fixed part is about 63% of the stream-binding cost.
  - The copy itself runs near memory speed (about 14 GiB/s).
  - The fixed cost matches several cache misses per buffer: tracker bits, page table, the first source line and the ring.
- **Profiling overhead:** 15.87 vs 11.54 µs/draw with profiling off (run `20261127-154844`). Mid-ice drops to about 47 FPS with the timers on.

## Run-to-run noise (profiling off, same draw path)

Two baseline runs differ by 0.14 µs/draw: `20261127-154844` measured 11.54 and `20261127-171410` measured 11.40. Average FPS (57.6 against 54.7) and sustained-slow seconds (30 against 66) vary much more, because they depend on how many cinematics a run contains.

Compare builds by CP µs/draw. Treat differences under about 0.3 µs as noise until more repeats exist.

## Command-thread sampling profile (run `20261127-172849`, `NHLPORT_CP_SAMPLE=1`)

**Setup:** 500 Hz, 98,668 samples, 0 failed. The command thread was suspended 1.66% of the time, and the run measured 12.22 µs/draw, so the sampler costs about 0.8 µs/draw.

The table covers slow seconds (below 55 FPS, not a steady 30), 23,615 samples. Time in external modules is attributed to the nearest nhl24.exe frame.

| Cost | Share | Detail |
|---|---:|---|
| `Rasterizer::Draw` (inclusive) | 69% | of which `BindResources` 35%, `GetGraphicsPipeline` 9%, `BeginRendering` 4.5%, `ResetBindings` 4.3% |
| NVIDIA driver (`nvoglv64.dll`, self) | 16% | From `Pipeline::BindResources` (push descriptors) 5.4%, `Draw` (bind, draw, dynamic state) 4.6%, `BeginRendering` 1.1%, `DescriptorHeap::Commit` 0.8%, `FlushBarriers` 0.8% |
| `memcpy` (`VCRUNTIME140`) | 12.4% | `CopySparseMemory` from the `ObtainBuffer` stream path 6.5%, `ObtainBufferForImage` 2.3%, `SynchronizeMemory` 0.9% |
| `ntdll` (self) | 20.9% | Readback `Semaphore::Wait` in `ReadMemory` 5.8%; idle wait for commands (`_Cnd_timedwait` in `Process`) 3.6%; `VirtualProtect` through `SignalImpl::Protect` 2.9% |
| `SynchronizeMemory` (inclusive) | 7.1% | Page-watch updates 3.5%, protection changes 3.0% |
| `GetProgram` (inclusive) | 7.1% | `StageSpecialization` constructor 2.8% and destructor 1.7% |
| `FindImage` (inclusive) | 6.5% | Plus `Image::FindView` 1.8% |
| `AccessBuffer` / `IntervalList::Add` | 3.8% / 3.5% | Barrier bookkeeping |
| `ImageInfo` constructor | 2.5% | Includes `UpdateSize` |
| VMA dedicated allocate and free | about 1.4% | Image creation and deletion |

**Conclusions:**
- Per-draw work is spread over many moderate costs. No single exact fix is worth more than about 3%.
- About a quarter of the thread's time is inside the driver recording commands. That work can move to another thread, which is the basis of the threading proposal in the roadmap.

## Exact optimizations A and B (`d2ca6b51`)

| Run | Switches | CP µs/draw |
|---|---|---:|
| `20261127-174246` | A: `NHLPORT_OPT_STREAM_UNTRACKED=1` (stream-buffer reads not barrier-tracked) | 11.65 |
| `20261127-174648` | A + B: `NHLPORT_OPT_TEX_INFO_MEMO=1` (ImageInfo cached by T#) | 11.24 |

- **A alone:** no gain.
- **A+B:** about 2% below the mean of the two baselines, which is at the noise limit.
- The profile overstated the removable part: much of the barrier bookkeeping is for non-stream buffers.
- Both changes are exact, so making them default on is harmless.

## Rejected or deprioritized hypotheses

- **Reusing stream-buffer copies inside a submission, without hashing (`NHLPORT_STREAM_REUSE`, `30fd8026`, reverted).**
  - Run `20261127-161744`: only 8–11% of small read-only binds were reused.
  - Most repeats are separated by a packet that ends the window (any non-register, non-draw packet, or a CP coroutine switch). The earlier 70% figure counted repeats anywhere in a tick.
  - CP cost was 14.19 µs/draw against 11.54 (run `20261127-154844`). Average FPS fell from 57.6 to 53.0.
  - The likely overhead is the always-on epoch increment on every packet and guest-memory write, plus the 48 KB lookup table. A single run cannot rule out noise, but the ceiling at a 10% hit rate is about 0.3 µs/draw.
  - **Unsound as designed.** Guest CPU threads write memory directly, with no hook, so the epoch cannot prove that memory was unchanged between two draws.
  - Do not retry reuse keyed on command-stream position. It needs write tracking on guest pages, and per-bind lookups then cost as much as the copy.

- **Reusing identical stream-buffer copies within a submission (`NHLPORT_STREAM_DEDUP`, removed).**
  - 70% of the bytes were reusable.
  - Binding cost was unchanged: 7.3 µs per draw with reuse, 7.7 µs without.
  - Hashing each buffer costs as much as the copy it saves.

- **Disk streaming as the main cause.** 327 of 527 frames over 50 ms read no files, and correlation with FPS is −0.05.
- **Shader compilation as the cause of recurring cinematic slowdowns.** Slow windows average 2.5 ms of compilation per second, and 455 of 477 frames over 50 ms compiled nothing.

## Checkpoint 1 gameplay result (run `checkpoint1 11-27-26`)

Compared with the first five minutes of the baseline, which cover similar content:

| Metric | Baseline | Checkpoint 1 |
|---|---:|---:|
| FPS | 56.7 | 55.2 |
| Draws/s | 41k | 46k |
| GPU stall ms/s | 28.6 | 38.0 |
| Readback wait ms/s | 26.8 | 35.8 |
| Frames > 50 ms per minute | 11.4 | 9.7 |

- The result is neutral within scene variance.
- GPU stalls are almost entirely buffer readbacks, not the array-blank path.
- The owner confirmed the Utah crest, controller prompts and texture replacements are unaffected.
- The driver cache autosave logged 45.9 MB in 46 ms on its worker.

## Other observations

- **One crash to desktop.** Build `091a7bfb` crashed straight to desktop at 106 s, just after a scene switch into a 2112×2112 render target.
  - There was no crash dump, no log error, and no memory pressure (working set 7.5 GB, VRAM 3.8/7.2 GB).
  - The driver-cache worker was not running.
  - It has not recurred in four later runs.
- **Slow startup warm-up once.** Warm-up took 34.7 s once, against the usual 4.7 s, with the same cache. This is probably the NVIDIA driver cache.
- **Settings drift (cause fixed).** Run settings drifted (FIFO to Mailbox) because `make_release.ps1` rewrote `config.json`. The script now keeps existing user files.
- **Comparing runs.** The robust cross-run metric is the median command-thread µs per draw over one-second windows with at least 40k draws. Raw session totals are misleading.

## Remaining uncertainty

- Which per-buffer step owns the 5.5 µs of buffer binding. Run 2 (profiling on, build with `84f38682`) answers this.
- Whether `c6e0fe98` fully removes the counter regression. Run 1 (profiling off) answers this.
- The cause of the single crash to desktop.

## Checkpoint 1: T0 asynchronous readback (November 27, 2026)

Build `64dfde29c-dirty` (staged SHA-256 `f982164d…`; A+B on by default in both runs). Owner sessions, Be a Pro:

| Session | Switches | Min | Avg FPS | P99 ms | >50 ms | >100 ms | s < 45 | CP µs/draw | Readback wait (GPU thread) |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `20261127-184747` | none (control) | 3.7 | 55.2 | 33.6 | 50 | 8 | 20 | 11.72 | 10,233 ms (≈46 ms/s) |
| `20261127-185226` | `NHLPORT_ASYNC_READBACK=1` | 4.5 | 55.5 | 33.6 | 44 | 12 | 33 | 11.80 | 5,731 ms (≈21 ms/s) |

**Findings:**
- **Function:** about 20,000 async readbacks (≈68/s); up to 4 in flight; 132 re-downloads (0.7%); no errors, hangs or crash on exit.
- **The GPU thread's readback waiting fell by about 54% per second of play.** In async mode the remaining wait is dependency waits.
- **46% of async readbacks (9,239) still forced a dependency wait,** 5.6 s in total. Cause: the fence-write, `InlineData`, image write-back and image-to-buffer hooks resolved against the whole 512 KB window instead of the downloaded ranges.
- **No measurable change in CP µs/draw, FPS or P99.** The differences are within run-to-run and scene-mix variation, and both runs were short (4–5 min).
  - CP µs/draw is CPU time. A sleeping semaphore wait barely shows in it, so T0's effect has to show in throughput and readback-wait time instead.
- **The control with A+B by default measured 11.72 µs/draw,** against 11.24 in the earlier A+B run and 11.40–11.54 at baseline. So A+B's earlier 2% was within noise; they stay on because they are exact.

**Follow-up (T0-06):**
- Writes that bypass page protection now resolve only against the downloaded ranges (`ResolvePendingReadbacks(..., data_only = true)`). New readbacks and faults still use the whole window.
- Built and staged (`9204b220…`). Measure it together with the next renderer checkpoint, so the owner does not need an extra session.

## Long-run control (run `20261128-090847`, November 28, 2026)

A Play Now / CPU-vs-CPU session of 16.5 minutes, the first run that covers far more than one 5-minute sample. Build `f8200f93-dirty` (T0-06 staged build). Only `NHLPORT_DIAG_FRAMES=1` was set, so async readback was **off**: this is a long control run. The config line is `same`. 0 markers. The game shut down cleanly (driver pipeline cache saved).

| Min | Avg FPS | P50 / P99 / P99.9 ms | 1% low | > 50 ms | s < 55 | s < 45 | CP µs/draw | Readback wait |
|---:|---:|---|---:|---:|---:|---:|---:|---|
| 16.5 | 57.1 | 16.68 / 33.51 / 66.75 | 21.7 | 121 (7.3/min) | 122 (7.4/min) | 60 | 11.36 | 42,179 ms (≈43 ms/s) |

**Findings:**
- **Steady play holds 60.** 842 of 992 one-second windows are ok; P95 frame time is 17.15 ms.
- **The sustained slowdowns are draw-bound, as earlier runs found.** 18 clusters below 55 FPS (122 s). Windows with 80k–100k draws/s average 48.8 FPS, and windows with 100k–120k average 38.6 FPS, with the command thread at 88–91%. Draws have the strongest correlation with FPS (r = −0.44). CP µs/draw (11.36) is inside the known 11.2–11.8 band. This supports T1 (cut command-thread cost per draw) as the main lever.
- **The worst single spikes are texture streaming at arena load (88–102 s):** 450 ms and 417 ms frames dominated by `vmaCreateImage`, expand guest copy and refresh guest copy. Across the frames over 50 ms, texture streaming is the leading heuristic cause (60 of 121).
- **The shader and pipeline cache is warm.** Total compile time is 536 ms. One 300 ms hitch at 1013.6 s is a first-use pipeline compile near the end of the game.
- **Readback wait per second matches the short control** (≈43 against ≈46 ms/s), so the earlier 4-minute numbers were representative.
- **Per-minute rates match the short runs** (> 50 ms frames 7.3/min against roughly 10–13/min; seconds below 55 FPS 7.4/min against 5–9/min). Short runs over-weight the arena load, so long runs are the better baseline from now on.
- `SDL_joystick` sits near 100% CPU in the seconds it is sampled (17 s in this run; also seen in `20261127-185226`). It is 2% over the whole session, so it is not a cause of the slowdowns. Worth checking later as idle-spin waste.

### Long A/B: async readback (run `20261128-093115`, `NHLPORT_ASYNC_READBACK=1`)

Same build and config as the long control above; 19.5 min, clean exit, no errors in the readback log.

| Run | Min | Avg FPS | P99.9 ms | 1% low | > 50 ms /min | s < 55 /min | CP µs/draw | Readback wait |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| `20261128-090847` control | 16.5 | 57.1 | 66.75 | 21.7 | 7.3 | 7.4 | 11.36 | ≈43 ms/s |
| `20261128-093115` async | 19.5 | 57.3 | 50.42 | 24.1 | 5.4 | 7.7 | 10.72 | ≈19 ms/s |

FPS at matched draw load (mean FPS of one-second windows):

| Draws/s | Control | Async |
|---|---:|---:|
| 60k–80k | 58.7 | 59.3 |
| 80k–100k | 48.8 (77 s) | 53.8 (128 s) |
| 100k–120k | 38.6 (40 s) | 48.1 (136 s) |

**Findings:**
- **Readback waiting fell by about 55% per second,** the same reduction as the short checkpoint 1 A/B. So the result holds over 20 minutes.
- **At the same draw load, async is faster in the heavy buckets:** +5 FPS at 80k–100k draws/s and +9.5 FPS at 100k–120k. This is the first throughput gain T0 has shown. Its scene mix was heavier: 272 s at ≥ 80k draws/s against 117 s. That explains why seconds below 55 FPS did not fall and average FPS barely moved.
- **Tail latency improved:** P99.9 went from 66.75 to 50.42 ms, 1% low from 21.7 to 24.1 FPS, and frames over 50 ms from 7.3 to 5.4 per minute. Readback-attributed frames over 50 ms went from 17 to 9.
- **CP µs/draw 10.72 is the lowest measured,** just under the 11.2–11.8 noise band. Treat it as likely but not proven; the heavier scene mix may also play a part.
- **T0-06 did not reduce dependency waits:** 44,969 of 99,000 async readbacks (45%) still forced one, 20.8 s in total, which is almost all of the remaining readback wait. Before T0-06 the figure was 46%. The remaining cause is that new readbacks and page faults still resolve against the whole 512 KB window.
- No crash, hang or visual problem in 20 minutes.

**Conclusion:** async readback is ready to be on by default. The next readback target is narrowing the dependency check for new readbacks and faults to the downloaded ranges.

## T0-07 default and T0-08 merge A/B (November 28, 2026, build `e4705c32`, `# port:` line `805c140c-dirty`)

Two long Play Now / CPU games, same config (`same`). No crashes, no `waited Ns for its data` warnings, clean exits.

| Run | Switches | Min | Avg FPS | P99.9 ms | 1% / 0.1% low | > 50 ms /min | s < 55 /min | CP µs/draw | GPU-thread readback wait |
|---|---|---:|---:|---:|---|---:|---:|---:|---|
| `20261128-131719` | default (async on) | 19.0 | 57.7 | 66.37 | 23.6 / 10.0 | 5.6 | 5.8 | 11.26 | 20,383 ms (≈17.9 ms/s) |
| `20261128-133720` | `NHLPORT_READBACK_MERGE=1` | 22.3 | 57.9 | 50.24 | 24.9 / 12.2 | 4.8 | 6.6 | 10.93 | 2,218 ms (≈1.7 ms/s) |

FPS by draw load (mean FPS of one-second windows; window counts in brackets):

| Draws/s | Default | Merge |
|---|---:|---:|
| 60k–80k | 59.0 (381) | 59.4 (514) |
| 80k–100k | 55.1 (115) | 55.4 (97) |
| 100k–120k | 51.0 (109) | 43.8 (98) |
| ≥ 120k | 36.8 (13) | 42.6 (12) |

**Findings:**
- **T0-07 default works.** The default run matches the earlier env-switch async run (≈19 ms/s readback wait, 100–120k bucket 48–51 FPS across the two runs). T0-07 is verified.
- **Merge nearly removes GPU-thread readback waiting:** −89% per second. Dependency waits fell from about 45% of readbacks (≈45k, 20.8 s) to 389 (0.66 s); slot-full waits were 42. Merge counters: 121,140 attached faults, 211 hand-ons; re-downloads 1,662. Readback-attributed frames over 50 ms went from 8 to 3. The tail improved (P99.9 66.4 → 50.2 ms, 0.1% low 10.0 → 12.2 FPS).
- **But heavy scenes got slower:** at 100k–120k draws/s merge averages 43.8 FPS against 48–51 in both async-default runs, and seconds below 55 FPS rose from 5.8 to 6.6 per minute.
- **Likely cause (not yet proven):** almost every fault with nothing new to download now attaches to a pending readback. Its guest thread is released only when the GPU thread reaches the posted `FinalizeReadyReadbacks` command. In heavy scenes that command queues behind a long backlog (command thread at 96%), so game threads wait longer than before. Before, the GPU thread waited inline while handling the fault and released the thread at once. The GPU wait has moved to the game threads, and in heavy scenes that costs more than it saves.

**Superseded — see the correction below.** ~~Decision: T0-08 stays off by default. Next experiment (T0-09): attach only to a slot that is still in flight, and finalize Ready slots at the start of each command (or have the completion thread wake the GPU thread at higher priority), so attached waiters are released without waiting behind the command backlog.~~

## Correction: compare runs by draws per frame, not draws per second (November 28, 2026)

Near the command-thread limit, draws per second level off (about 100k–120k/s), so FPS in the high draws/s buckets depends on scene weight (draws per frame), not on the build. The merge run's 100–120k draws/s windows averaged 2,563 draws per frame, against 2,182 in the default run, so the "heavy scenes got slower" finding above is a scene-mix artifact. The suspected cause was also wrong: `ProcessCommands()` runs before every PM4 packet and `FinalizeReadbacks()` on every draw, so finished readbacks never wait behind a command backlog.

FPS at equal draws per frame (one-second windows; windows in brackets):

| Draws/frame | `090847` blocking | `093115` async | `131719` async default | `133720` async + merge |
|---|---:|---:|---:|---:|
| 1,500–2,000 | 50.4 (44) | 55.1 (122) | 56.1 (135) | 54.8 (96) |
| 2,000–2,500 | 41.9 (28) | 47.9 (73) | 47.4 (45) | 46.8 (27) |
| 2,500–3,000 | 35.5 (27) | 38.6 (29) | 39.3 (24) | 40.0 (35) |
| ≥ 3,000 | 32.7 (17) | 35.0 (25) | 35.5 (19) | 34.9 (31) |

- **Async readback (T0) gains about 3–6 FPS in heavy scenes** over the blocking path. That holds under this comparison too.
- **Merge (T0-08) is FPS-neutral** (within about 1 FPS, inside run-to-run noise). It cuts GPU-thread readback wait by 89% and improves the tail (P99.9 66.4 → 50.2 ms, readback spikes 8 → 3), with no visual problems reported. **So it is now on by default**; `NHLPORT_READBACK_MERGE=0` turns it off. T0-09 is dropped.
- `perf_report.py --session` now prints an "FPS by scene weight (draws per frame)" table. Use it for cross-run comparisons.

## M01/M02 (build `ceb4eef8`, not yet measured)

- **M01:** `GetProgram` refills a per-stage `StageSpecialization` (new `Assign()`, same result as the constructor) instead of constructing and destroying one per draw. In the profile the constructor and destructor were 2.8% + 1.7% of slow-second samples, so expect at most about 4% CP µs/draw.
- **M02:** a templated push-descriptor write is skipped when the command buffer, submission tick, pipeline layout, external-write epoch and payload bytes all equal the last push on that bind point. Every helper that writes set 0 or push constants bumps the epoch: blit, detile/tile, FSR, post-processing, fault buffer, ImGui. The log line `push descriptors: N of M skipped as identical` gives the hit rate. The gain depends on that rate (the driver's push cost was 5.4%).
- **Measure:** CP µs/draw and the draws-per-frame FPS table against `20261128-131719` / `133720` (11.26 / 10.93 µs/draw).

## M01/M02 and T1-02 results (November 28, 2026)

**M01/M02 run `20261128-142716` (build `ceb4eef8`, 19.4 min, defaults):** 57.5 FPS, 11.15 µs/draw (the readback-default runs measured 10.93–11.26). GPU-thread readback wait was 2.55 s, which confirms merge-by-default. FPS at equal draws per frame: 54.0 / 45.5 / 38.1 / 33.4 for 1.5–2k / 2–2.5k / 2.5–3k / ≥ 3k, within about 1–2 FPS of the earlier runs. No visual problems reported.
- **M02 is rejected and reverted.** Only 30,563 of 16,000,000 template pushes (0.19%) were identical to the previous one: the payload changes on nearly every draw. Its per-draw compare and copy cost more than that saves.
- **M01 is kept** (exact, on by default). Its gain is not measurable at this noise level.

**T1-02 drain run `20261128-144731` (`NHLPORT_T1_DRAIN_STATS=1`, 6.6 min, 20M draws):** 100% of draws were preceded by a prepare-side command-buffer use, with 2.59 prepare-side and 3.13 tail uses per draw. Prepare-side sites per draw:

| Site | Uses/draw | Movable into the tail? |
|---|---:|---|
| `BindVertexBuffers` (bind, `vk_rasterizer.cpp:610`) | 1.000 | Yes: binding only, recorded before `FlushBarriers` |
| `BindIndexBuffer` (`:716`) | 0.967 | Yes |
| `Runtime::FlushBarriers` | 0.190 | Barriers can be a stream packet (accumulation stays on the prepare side) |
| Dispatches (`DispatchDirect` + its `BindResources`) | about 0.23 | Later: give dispatches their own tail |
| `Scheduler::EndRendering` | 0.070 | Packet |
| `Runtime::CopyBuffer` / `FillBuffer` / `InlineData` (uploads) | 0.093 | Real drains (preparation work) |
| `BindVertexBuffers` (`:689`) | 0.037 | Check |
| Detile, image upload/copy, present | < 0.01 | Real drains |

**Conclusion:** by the T1-02 decision rule, the drains are dominated by the vertex/index binds, which the contract already places in the tail. Next is T1-03a: split those two functions into prepare and record, record in the tail, then re-measure. The remaining drain sources add up to about 0.6 uses per draw before clustering, so a recorder looks viable once barriers and `EndRendering` also become packets.

## T1-03a result: drains after moving the binds (run `20261128-150402`, build `5292578b`)

7.1 min with `NHLPORT_T1_DRAIN_STATS=1`, 23.5M draws, no visual problems reported, clean exit. One `ResolveOverlap: Unresolvable image overlap` error in the log (texture cache, not touched by this change).

- **Drained draws fell from 100% to 6.7%** (1,563,775 of 23.5M). Prepare-side uses fell from 2.59 to 0.56 per draw; tail uses rose to 4.12.
- Remaining prepare-side sites per draw: `FlushBarriers` 0.180, dispatches (`DispatchDirect` 0.104 plus their `BindResources` 0.111, `DispatchIndirect` 0.007), `CopyBuffer` 0.067, `EndRendering` 0.067, `FillBuffer` 0.020, `InlineData`/image uploads/detile under 0.005 each. They cluster: 0.56 uses per draw drain only 6.7% of draws.
- 11.34 µs/draw with the counters on (they add overhead), 57.0 FPS.

**Conclusion:** the T1-02 decision rule is met. With the binds in the tail, a recorder thread would run without draining on about 93% of draws. T1-03 (bounded command stream and recorder lifecycle) is unblocked. Barrier flushes and `EndRendering` are the next sites to turn into packets, and dispatches can get their own tail later.

## T1-A audits and T1-03 lifetime audit (Nov 28, W5, read-only)

Full notes: `build/t1_work/W5_findings.md` (untracked).

- **T1 lifetimes:**
  - Image/view deletion, blit views, descriptor pool resets, command-buffer recycling and staging trims are all deferred to a completed tick, so they are safe, because every submit drains first.
  - Arenas, the stream buffer and pipelines are never destroyed, except by the debug shader editor.
  - Two exceptions:
    - Sampler GC (`texture_cache.cpp:2858`) runs in `OnSubmit` before `Flush`. It now drains first.
    - `ReplaceShader` (debug only) is unsafe already in HEAD.
  - CPU-rewritten stream and staging memory is not a T1 issue: packets hold handles and offsets, and the GPU reads the data after the drain-first submit.
- **M03 (`FindImage` memo):**
  - Bump a GPU-thread generation counter in `RegisterImage` (`texture_cache.cpp:2619`) and `UnregisterImage` (`:2647`); that covers create, expand and all `FreeImage` callers.
  - Dirty flags, refresh, view and format changes need no bump, but `FindTexture` / `UpdateImage` / `FindView` must still run.
  - A hit must replay `tick_accessed_last`, `TouchImage` and the view mip/slice write.
  - Memoize only exact matches, plus overlap results that neither freed nor created an image. Add a verify mode.
- **M04 (protect batching):**
  - Deferring a protect past the guest-memory copy loses guest writes, and deferring an unprotect makes the faulting instruction fault forever.
  - The only safe shape is per draw: clear the bits and queue protects for all buffers, flush the protects, then do all the copies.
  - The gain is uncertain because `VirtualProtect` takes one range per call. Measure calls per draw first.

## TR-08 checkpoint 2: P1 switches (Nov 29, build `b5ceb019` from `0c84536a`)

Three runs, recorder on, diagnostics on; owner saw no visual problems. Logs and reports in `build/tr_work/cp2-160901_161528_162420/`.
- **Verify run `20261129-160901`** (`run_transition_p1_verify.cmd`, memo + host stream copies + verify + protect stats):
  - Texture memo: 80M lookups, 95% hit rate in play (63% during loading), **0 verify mismatches, 0 impure re-runs, 0 stale**.
  - Stream copies (host buffer): 48M copies, 111.6 GiB; same-tick repeats 21.4M copies / 75.6 GiB (68% of bytes), of which the tracker calls 9.5M clean; **0 repeats with changed bytes**. A same-tick reuse would remove most copy bytes, but there is still no mechanism that proves guest memory unchanged (W3: `TryWriteBacking` bypasses tracking; stream-only memory is untracked). Recorded as evidence only.
  - Protect stats: ~35,700 protect calls per 1.15M draws+dispatches (**0.03 calls/draw**, gate 0.5) and ~0.45 s per 11.4 s (≈3.9% of the command thread), mostly re-protects of many pages per call. **M04 batching REJECTED** (calls are already coalesced; per-draw batching cannot reduce them).
- **A/B, standard run:** P1 on `20261129-161528` (`run_transition_p1.cmd`, 8.3 min) vs P1 off `20261129-162420` (`run_transition.cmd`, ~7 min), played back to back.

| Metric | P1 off | P1 on |
|---|---:|---:|
| CP µs/draw, transition windows | 8.47 | 8.14 (−3.9%) |
| CP µs/draw, whole-run busy median | 10.53 | 10.06 (−4.5%) |
| Frames ≥ 25 ms in windows | 23.5% | 20.1% |
| Seconds sustained < 55 FPS | 41 | 34 |
| P99.9 | 66.9 ms | 66.4 ms |
| GPU busy per frame (1,000–1,500 / ≥ 2,500 draws) | 6.55 / 17.48 ms | 7.14 / 18.32 ms |

GPU busy rose 6–10% in every draw bucket with P1 on: the host-memory stream buffer makes the GPU read constants/vertices over PCIe. Heavy frames are already near the 16.7 ms GPU budget, so P1-B would move the limit to the GPU as the command thread speeds up.

**Decision (TR-09):** texture memo on by default (`782c8915`; `NHLPORT_OPT_TEX_MEMO=0` disables). `NHLPORT_OPT_STREAM_COPY` stays opt-in (not accepted). Protect batching rejected; `NHLPORT_OPT_PROTECT_STATS` stays as an opt-in diagnostic. The P99.9 of both runs (≈66 ms) is above checkpoint 1's 50.3 ms with the same settings, so P99.9 run-to-run noise is large; use µs/draw and window shares.

**Remaining gap:** 8.14 → ≤ 7.5 µs/draw in windows (≈8%). P2-D (refresh, 4.6%) and P2-F (barrier tracking, ~2–4%) are running; pipeline lookup (`GetGraphicsPipeline` 10.2%) is the escalation item and needs owner approval.

## TR-05 checkpoint 1: camera transitions with the recorder (Nov 29, build `cd8f0ffd` from `6f8eb0ed`)

Standard run `20261129-152925` (`tools\run_transition.cmd`: recorder on, diagnostics on, 10.1 min) against baseline `20261129-132854` (build `2c32a69d`, recorder off). Profile run `20261129-154033` (`run_transition_profile.cmd`, 4 min, 97,623 samples at 500 Hz). Owner: no flicker, no crash. Reports in `build/tr_work/cp1-20261129-152925_154033/` (`compare_152925_vs_132854.txt`, `transitions_152925.txt`, `profile_154033.md`).

| Metric | Baseline 132854 | Recorder 152925 |
|---|---:|---:|
| P99.9 frame time | 66.8 ms | 50.3 ms (gate ≤ 50) |
| Frames > 50 ms | 63 | 47 |
| Seconds sustained < 45 FPS | 37 | 19 |
| Transition windows (`--transitions`) | 14, 105 s, mean 47.9 FPS | 14, 98 s, mean 50.1 FPS |
| Frames ≥ 25 ms inside windows | 22.7% | 18.1% (gate < 2%) |
| CP µs/draw in windows | 9.84 | 8.64 (gate ≤ 7.5) |
| CP µs/draw, whole-run median busy second | 11.62 | 10.69 |
| CP % of a core in windows / normal | 91.4 / 80.5 | 89.4 / 73.6 |
| GpuRecorder % of a core in windows | — | 74.2 |

The scene mixes differ (heavy frames ~3,600 → ~4,000 draws), so treat window means as indicative. The µs/draw gap to the gate is about 13%.

**Profile, slow seconds (< 55 FPS), command thread, recorder on (13,547 samples), inclusive:**
- `ObtainBuffer` 21.5%, of which `CopySparseMemory` 12.9% (memcpy is 78% of VCRUNTIME self time).
- `BindTextures` 16.2%: `FindImage` 6.5%, `FindTexture` 4.3%, `RefreshImage` 4.6%, `ResolveOverlap` 2.3%, `FindView` 2.0%.
- `GetGraphicsPipeline` 10.2%: `RefreshGraphicsStages` 8.7%, `GetProgram` 8.4%, `StageSpecialization::Assign` 3.2%.
- `SynchronizeMemory` 8.7%; `UpdatePageWatchersForRegion` 3.8%; `Protect` 3.5%.
- Recorder hand-off: `CommandStream::Writer` 5.7%, `DrainSlow` 1.3%, `Publish` 1.2%.
- `_Cnd_timedwait_for` under `Liverpool::Process` 6.9%: idle waiting for guest submissions, not work.
- VMA allocate/free ~2.1%.

**TR-06 decision (P1 order):** P1-B stream copy (largest, 12.9%), P1-A texture-binding memo (~10% addressable), P1-C protect stats then batching only if justified. Pipeline lookup (10.2%) is the next lever after P1 but is the escalation item "register dirty tracking for the pipeline key and `RefreshGraphicsStages`"; it needs the owner's approval before it starts.

## T1-03.7 checkpoint: recorder thread (Nov 28, session `20261128-162921`, build `4984c364`)

One long Play Now / CPU game with `NHLPORT_T1_RECORDER=1` (`tools\run_t1_recorder.cmd`), compared with `20261128-142716` (same defaults and counters, recorder off). The owner saw no flicker and no crash; cutscenes look faster; the remaining slowdowns are at faceoffs; startup feels slower.

| Metric | Baseline `142716` | Recorder `162921` | Change |
|---|---:|---:|---:|
| Command thread µs per draw/dispatch | 11.15 | 9.80 | −12.1% |
| FPS, 1.5–2k draws/frame | 54.0 | 58.7 | +4.7 |
| FPS, 2–2.5k | 45.5 | 55.1 | +9.6 |
| FPS, 2.5–3k | 38.1 | 43.8 | +5.7 |
| FPS, ≥3k | 33.4 | 39.2 | +5.8 |
| P99.9 frame time | 66.5 ms | 50.0 ms | −16.5 ms |
| Seconds below 45 FPS (≥3 s clusters) | 64 s in 19.4 min | 41 s in 25.8 min | |
| Frames over 50 ms per minute | 6.1 | 3.4 | |
| Max frame time | 483 ms | 19,566 ms (see below) | |

- **Recorder counters** (`T1 recorder:` lines) at about 100k draws/s:
  - drains on 5.5–11% of draws, costing 9–11 ms/s of command-thread wait (about 1%);
  - no backpressure; peak queue under 100 KiB;
  - recorder busy (inside batches) 14–16%.
- **Thread CSV:** `GpuRecorder` averages 58% CPU. Most of that is the 30 µs yield spin, not recording.
- **Errors:** no new error lines; only the existing stub messages.
- **Hitch categories:** a subset of the baseline's (texture streaming, unattributed, readback, no rendering).
- **Reading:**
  - The streamed tail was about 1.4 µs per draw, not the larger share the mandate estimated, which is why µs/draw fell 12%, short of the 15% gate.
  - Overlapping that tail with the next draw's preparation still lifted FPS by 5–10 in every bucket of 1,500+ draws per frame, well outside the ±1.5 noise.
  - Faceoff slowdowns remain command-thread bound (CP 96–98%, GPU 43–55%). That is the prepare side: about 9.8 µs per draw.
- **Open item:**
  - At t ≈ 227 s a single 19.6 s frame occurred (719 draws, 219k page faults, unattributed), followed by a 5.1 s frame spent in `vmaCreateImage`. This is probably the load into the match, matching the owner's "slower startup". The baseline's worst frame was 483 ms.
  - Not yet attributed to the recorder; it needs a recorder-off control load, or the same load with `NHLPORT_T1_RECORDER_SYNC=1`.
  - **Follow-up analysis:**
    - During the freeze, `GpuCommandProcessor` and `GpuRecorder` used 0% CPU (the diag summary at 222 s shows no frames, 65% process CPU, all in guest jobs).
    - `shad_log` shows `GetRenderFrame: waited 8s … 18s for the present fence` on the command thread, plus `GfxEopQueue waited 10s` and `SendCommand … waited 15s for the GPU thread`.
    - The present fence belongs to the presentation path (present/flip scheduler), which the recorder does not touch.
    - Most likely cause: presentation blocked (FIFO present while the window was minimized or switched away), followed by a driver memory restore (5.1 s `vmaCreateImage`). This is not a recorder deadlock: a recorder deadlock would show the recorder spinning at 100%.
    - Pending the owner's confirmation that the window was switched away during the load.
- **Decision:**
  - Keep the recorder (behind its switch) on `performance/t1-recorder`.
  - By the letter, T1-03.7 is not VERIFIED (µs/draw −12.1% < 15%), though the FPS, P99.9 and stability gates all pass.
  - Before default-on or a merge back: explain the 19.6 s load stall.
  - **Spin decision:** keep the 30 µs spin.
    - It is what keeps drains (about 7% of draws) cheap: drain wait is about 1% of the command thread.
    - Sleeping sooner would add a condition-variable wake (≥1 µs) on most of about 100k publishes/s, and turn each drain into wake-plus-backlog.
    - Cutting the recorder's CPU needs fewer drains first (T1-03.8), then lazy wakes. T1-03.8 is therefore worth more than its drain-wait share alone suggests.

## CP60 checkpoint (Dec 5, builds `EAEA73A4` = `f4638173`, `DAC3E9B2` = CP60-03b)

- **CP60-02b flip on arrival.** The first CP60-02 build presented on a ~17 ms cadence (median 17.1 ms, 0 flips on vblank): spacing was measured from after `Flip()` returned. Fixed in `32f8a77b`: stamp before `Flip()`, 2 ms spacing tolerance, wake exactly for the deadline/earliest flip. Short CPU match, same exe: `FLIP_ON_ARRIVAL=1` median 16.670 ms, `=0` 16.680 ms. Staged in `release\` (old exe in `release\backup\nhl24_e746db36.exe`).
- **`NHLPORT_OPT_STREAM_COPY` rejected for this hardware** (owner run `20261205-060915`): no FPS gain, readback wait 694 ms vs 229 ms without it, GPU busy up. Keep it off.
- **No per-draw regression since TR-05.** `6f8eb0ed` rebuilt in a worktree vs HEAD, alternating short matches, recorder on: 1000-1500 draws 12.32/12.30 (old) vs 12.38/12.47 µs/draw (new); 1500-2000 9.92/9.81 vs 9.58/10.13. TR-05's 11.51 came from its run conditions (full match), not the code.
- **CP60-03 flatbuf fast path does not apply.** The specialization ignores sharp base addresses and sizes, but the flattened user data holds them and they change per draw, so the equality path hits ~0.05% of reuses. CP60-03b stops re-recording the flatbuf on every spec-compare reuse. Verify run: 5.48M reuses, 0 mismatches.
- **CP60-04 stream reuse.** Verify run: 9.64M same-tick repeats hash-identical, 0 mismatches, 2.86M lost to generation bumps.
- **Timing (short matches, single runs, µs/draw, 500-1000 / 1000-1500 / 2000-2500 draws):** base 13.07 / 12.10 / 9.46; PIPE_REUSE 12.96 / 12.59 / 9.37; STREAM_REUSE 14.52 / 13.49 / 11.03; FETCH_MEMO 13.16 / 12.34 / 9.55. None is a gain beyond run spread (~0.1-0.6); STREAM_REUSE costs ~1.4 µs/draw (lookup on every stream obtain). All three stay off; not staged.
- **Test-machine limit:** after 08:19 most automated runs died at match load with `ErrorOutOfDeviceMemory` (baseline too) while DWM held ~2.3 GB of the 8 GB VRAM. Free VRAM before further automated runs.

## CP60-07 copy worker (Dec 5, exes `083C3840` = `84d8565f`, `B1E7493A` = `967eeff2`)

- **Stage 1 (stream copies on `shadPS4:GpuCopy`)**
  - **Verify run:** 39M copies (96 GB), 0 mismatches. Reached on-ice play and shut down cleanly; no new errors.
  - **Timing:** short matches with the same exe, run order off/on/on/off. µs/draw, off average → on average:

    | draws | off avg | on avg | change |
    |---|---|---|---|
    | 500-1000 | 14.55 | 12.11 | −2.4 |
    | 1000-1500 | 13.70 | 11.29 | −2.4 |
    | 2000-2500 | 10.46 | 8.55 | −1.9 |
    | 2500-3000 | 9.95 | 8.38 | −1.6 |

  - The saving is about 3× the profile estimate of 0.7-0.9. A likely cause, not proven: write-combined stores into the ReBAR stream buffer stall the command thread more than samples show.
  - **Worker:** about 88M copies per match, 18-40% busy, drains 5-9 ms in total, 0 backpressure.
  - **Frame delivery:** frames over 20 ms 11.8/7.2% (off) vs 5.9/7.5% (on); within noise over 4 runs.
- **07f (wait on guest write faults):** costs about 1M range checks per match from faults, 126-184 waits, 3-20 ms in total. Kept.
- **Stage 2 (`SynchronizeMemory` uploads, `NHLPORT_GUEST_COPY_UPLOADS`): rejected.**
  - Gain is −0.23 µs/draw (1000-1500 draws) and −0.36 (2000-2500).
  - 690 verify mismatches remain from a writer that does not fault (see RENDERER_ARCHITECTURE §T1-04). Off.
- **Staged:** `B1E7493A` in `release\` with the worker off by default. The old exe is in `release\backup\nhl24_eaea73a4.exe`.
- **Pending:** owner runs with `tools\run_cp60_worker_verify.cmd`, then `tools\run_cp60_worker.cmd`, through intro, anthem, ice entry, faceoffs, goal + replay and menus, before default-on.

## CP60-09 lever 3: command-thread trims (Dec 5-6, exes `cp60-09a` = `f781cb19`, `cp60-09b` = `b3326a61`)

All three switches stay off. None was a win beyond run spread.

- **Owner cache check (read-only):** the 170 ms burst of 3 first-use pipeline compiles at the faceoff cut appears only in the frozen test-root cache. The owner sessions show single compiles at other times: 060417 at 192.6 s (88 ms), 152410 at 125.6 s (11 ms) and 307.2 s (0.9 ms).
- **A, cached-obtain memo (`NHLPORT_OPT_OBTAIN_MEMO`, `_VERIFY`):**
  - Per-word generations in `RegionManager` are bumped before and after every CPU/GPU state change and on every `InvalidateRegion`. A buffer-cache generation covers downloads, readback finalization, arena creation/migration and residency binds. The memory backing-write generation covers `TryWriteBacking`.
  - **Hit rate:** 70-72%. Misses come from the backing generation (~8%), the cache generation (~11%) and region generations (~1%).
  - **Verify:** 14.4M hits verified, 0 stale. 30 hits raced a fault: the page turned CPU-modified after the hit decision, before the comparison ran.
  - **Timing:** µs/draw in the 1000-1500 draws bucket. off 11.69 / 11.36 / 12.44, on 11.29 / 13.57 / 12.33. No gain.
- **B, batched copy publication (`NHLPORT_OPT_COPY_BATCH`):**
  - One publish per `BindResources` instead of one seq_cst store per copy. The producer also caches the consumed counter.
  - **Verify:** copy-worker verify with batching on, 76M copies, 0 mismatches.
  - **Timing:** same bucket. off 11.48 / 11.34, on 11.88 / 14.24. No gain.
- **Run position:** the third run of a 4-run series was slow (14+ µs/draw) in both series. Order effects are larger than these levers.
- **C, image-view caching: not built.** `Image::FindView` already searches a `SmallVector<ImageViewInfo, 2>`: 1-2 compares. The rest of the "views" phase is `UpdateImage`, `RefreshPortraitOnBind` and `Transit`. Those have side effects a memo cannot skip.
- **Staging:** none. `release\` stays at `F03803D1` (CP60-08).

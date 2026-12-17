# Native draw path: findings

This is the one findings file for the native work: what was measured, what was tried and
rejected, what the cloud read in the eboot and the RC2 PRX, and the Stage 2 reference. Update a
section here rather than starting a new report; the newest decision wins.

## Where things are

| What | File |
|---|---|
| Working rules | AGENTS.md (and CLAUDE.md once it is pushed from the laptop) |
| What to do next, in order | native/TASK_QUEUE.md (the one queue) |
| Open questions for the cloud / their answers | native/QUESTIONS_FOR_CLOUD.md / native/CLOUD_ANSWERS.md |
| Findings, rejected experiments, game-side facts, RC2 reference | this file |
| Emulated-path threading and the game's own renderer | RENDERER_ARCHITECTURE.md |
| NHLPORT switches | docs/SWITCHES.md |

Older detail that was condensed on 2026-12-16 is still in git. Commit 13e45b96 holds every file
whole as it was before the condense:

| Need | Command |
|---|---|
| Full cloud answers Q1-Q26 (eboot addresses, tests, "could not confirm" lists) | `git show 13e45b96:native/CLOUD_ANSWERS.md` |
| The laptop's original question texts, with the laptop results between them | `git show 13e45b96:native/QUESTIONS_FOR_CLOUD.md` |
| Stage 2 reference exactly as first written | `git show 13e45b96:native/STAGE2_RESOURCES.md` |
| Flash capture notes as written on the laptop | `git show 13e45b96:native/FLASH_INVESTIGATION.md` |
| Codex's full Dec 14-15 run log | `git show 13e45b96:native/CODEX_HANDOFF_LOG.md` |
| G4GPU session state and slot RVA tables | `git show 4869e11f:native/G4GPU_NEXT_STEPS.md` (branch claude/g4gpu-combined) |
| Notes removed in the 2026-12-16 cleanup (PERFORMANCE_FINDINGS.md, AGENT_HANDOFF.md, docs/BIND_THREAD_PLAN.md and 13 others) | `git show be77fbad:<path>` |

## Cloud review of the approach (2026-12-16)

Khat asked for a critical review of how the native work is being run. Read against e79b2275. Each
point says what the files already cover; the actions are in native/TASK_QUEUE.md (measurement
rules under "Rules", A1, A7, B0, B2, B3 and new B4).

1. **Decide on CPU time, not on capped FPS.** At the 60 Hz game vblank, the after-20 s rows sit
   at 59.3-59.8 FPS and the all-frames rows at 57.6-59.0, so a real gain there shows as well under
   1 FPS, inside leg-to-leg noise (only the first-20 s and 2000+ rows have room to move). The uncapped counters already exist and the 2000+ draw rows use them: bind-thread busy
   ms per frame (`bt_busy_ms`: time inside bind items, idle waits for work excluded), `bt_full_ms`, us/draw,
   command-thread ms, GPU busy. Make those, with slow-frame counts and p99, the deciding numbers
   of every A/B, per draw bucket (< 1500, 1500-2000, 2000+, cinematic 3000+). Capped FPS stays
   the result Khat sees, not the decision metric. A measure-only leg at a higher game vblank
   would show headroom directly, but only if the game's timing does not follow the vblank (check
   first; AGENTS.md rules out changing simulation speed).
2. **More legs per side.** Recent decisions rested on 2-3 legs per side with gaps near 1 FPS
   (exe-pools1 2+2, exe-pools2 3 on / 2 off with 57.92 vs 57.01 FPS in the first 20 s, ranged
   ABBA 2+2). Ranged invalidation is clear on any metric (230 vs 639 slow frames). Pools stand,
   because their p99 and allocation counts agree with the FPS gap. Rule from now on: at least 3
   legs per side; when the gap is under ~2% of the metric, add legs until the spread between legs
   of the same side is smaller than the gap, or record the result as inconclusive. For an in-run
   A/B, a leg is one on or off period of the run, counted the same way.
3. **Native table binding before more per-draw tuning (already queued as B0b).** Texture reuse
   and the pipeline digest together gave -15% bind at best (1000-1500 draws) and -5% at 1500-2000;
   the whole-draw cache (64% hits) was slower and was rejected. Each worked on one part of the same
   translate-resolve-bind chain. bind-prof1 has no
   stage above ~7%, so only removing the chain pays. Already handled: 0b is queued and the planner
   split (B1) is parked. Change: let the precopy ABBA (B0, in progress) finish, then B4's
   measurement (point 4), then 0b; B2's profile becomes B4's measurement and B3 folds into 0b.
   B3's key, "RC2 view pointers", is wrong per Q27: key on the pointer value `obj+0x148` (the
   wrapper descriptor) plus the 32 bytes it points at.
4. **One bind thread is a hard ceiling; decide on parallel recording before committing to the
   ~5 us/draw single-thread target.** Checked in the code at e79b2275: one command thread fills a 64-item BindQueue; one
   `shadPS4:GpuBind` thread (vk_rasterizer.cpp, BindThreadMain) binds every draw in order; one
   `shadPS4:GpuRecorder` replays the packets, and `CommandStream::EndTail` asserts a single
   producer (vk_command_stream.cpp). With the `shadPS4:GpuCopy` worker, these four are pinned to
   physical cores 1-4 (Windows, 6+ cores, one processor group; `NHLPORT_PIN_THREADS=0` turns it
   off). Command buffers are primary only. The buffer cache is GPU-thread only by its comments
   (buffer_cache.h), and texture-cache unmap/release and fault ownership are gated on
   `Rasterizer::IsOwnerThread`. So recording is single-threaded end to end, while the game
   itself encodes its lists in parallel on its job threads (Q1-Q8, slot 91). At 3,150-3,340
   cinematic draws, 16.7 ms needs <= ~5 us/draw on one thread with nothing left for streaming
   frames. Proposal: build 0b so the per-list step (translate table slots, all cache and page
   work) is separate from a per-draw step that reads only that list's translated slots and writes
   its own command buffer. Lists or render passes can then be recorded on 2-3 workers into
   separate command buffers and submitted in order. First measure how much of today's bind time
   is shared-cache work and how much is per-draw work that could move.
5. **Positive control before any probe result counts.** stream-probe2 ran a full match with 0
   calls on slots 12/14 and no proof that the hook could fire, and A6 was parked on that result.
   Rule: every probe first catches a call known to happen in the same run (a forced texture
   stream-in, a known caller); a zero without one counts as no result. Already stated for 0b's
   `+0x148` watch; A7's slot 12/14 logging needs it too.
6. **Image pool headroom soon.** ~0.8-1 GiB is free inside 2.4 GiB of blocks, and one leg in five
   hit the 8 GiB card's heap budget (1,639 refused growths, 68 fallbacks to dedicated). A1 already
   names the fix (smaller blocks, or retiring sparse blocks); do it right after A7, with VRAM
   peak, refused growths and dedicated fallbacks as pass criteria.

### Assumptions to check

- Point 1: whether a higher game vblank leaves the game's simulation timing alone is not known;
  NHL 24 may tie timing to flips.
- Point 2: leg counts come from the queue text; the laptop may hold more legs than were written.
- Point 3: assumes 0b's verify mode passes. Q27 checks 2 and 3 (exact key, `+0x148` rewrites
  mid-frame) are still open; if the key is not exact, B2/B3 come back.
- Point 4: that the per-list and per-draw steps can be split without rewriting the texture and
  buffer caches is not shown; their thread safety is the real cost. Recording lists on separate
  workers also assumes the state that carries across lists can be ordered at submit: layout
  transitions and barriers, guest writes and page watches between lists, render passes that span
  lists. Not checked. The pinned threads may also
  share cores with the game's job threads, which keep the guest's affinity (pthread.cpp); not
  measured. The ~5 us/draw figure assumes cinematic draw counts and other costs stay as measured.
- Point 6: the effect of the budget hits on frame time or stability was not measured; the queue
  records fallbacks, not failures.
- OpenCode's own plan was not visible from the cloud; it may already cover point 4.

## Where the time goes (2026-12-15 baseline)

Measured on the laptop, 2026-12-15, with the native default configuration (mode 2, Stage 2,
warm-up, stripes). Branch `claude/project-thread-2isqiy` @ 3a2b30da.

- **The bind thread (shadPS4:GpuBind) is the only per-draw limit.** It costs 9.4-11.7 µs per draw.
  At 16.7 ms per frame that holds 60 fps up to about 1,500 draws. Heavy frames (crowd shots,
  close-ups, around goals) have 2,000-2,500 draws and take 20-26 ms.
- The CP thread uses about 2.5 ms per frame.
- The recorder thread is about 80% idle (sample profile with `NHLPORT_CP_SAMPLE_THREAD=rec`).
  Its `rec_cyc_ms` counter includes waits.
- GPU busy time is 7-8 ms per frame.

Bind-thread profile (busy samples, `profDefault`):

| Part | Share of bind |
|---|---|
| ForkPipelines::Prepare → Rasterizer::BindResources | 44% |
|   BindTextures (FindImage 7.6, FindTexture 5.1, RefreshImage, FindView) | 18% |
|   BufferCache::ObtainBuffer (memo 7.9, SynchronizeMemory 10.7) | 16% |
|   page protection (UpdatePageWatchersForRegion 6.4, VirtualProtect 4.3) | ~11% (inside the above) |
| ForkPipelines::GetGraphics (TryReuse 8.0, FindGraphicsReuse 3.2) | 13.5% |
| CommandStream writer, EndDraw, ResetBindings, BindDispatchDirect | ~19% |
| GuestCopyWorker Drain / BeforeGuestWrite waits | ~6% |

## Tried and rejected

All runs below are in-run A/Bs unless marked otherwise.

- **Copy-worker lazy wake:** +7.5% slower, removed.
- **Obtain memo off:** inconclusive.
- **Protect gap cap with unchanged words skipped:** no gain.
- **Fault-ahead 256 pages:** more faults.
- **Hot pages:** fewer faults, but the whole hot set is re-uploaded each time, so slower.
- **Importing guest memory as Vulkan host memory:** NVIDIA refuses file-mapping views.
- **CP/planner split of lookup and resolve:** no bind gain.
- **Spinning copy worker:** 5% faster, but exposes a latent PM4 type-0 race.
- **VMA image pool (4 x 256 MiB device-local blocks made at the first image):** the match
  never loaded (black screen, game responsive, no Vulkan error; pool-abba-p1). Not pursued:
  in the slow 2000+ draw frames VMA image creation is only 0.03-0.06 ms (median); the
  20-31 ms dedicated allocations are an opening-frames cost.
- **Plain VMA suballocation (no pool, `vmaAllocateMemory` + bind, dedicated only when required,
  2026-12-16):** slow allocations 48 -> 2 per match and no black screen in 4 matches, but no FPS
  or first-20 s gain in the stall ABBA (pooled with the drain skip below). Removed; the image memory
  plan (pools by class with defined initial contents, task queue A) replaces it.
- **Obtain memo for read-only formatted (texel) buffers (NHLPORT_OBTAIN_MEMO_TEXEL,
  2026-12-17):** texel reads were excluded because SynchronizeMemoryFromImage can do image-derived
  work (readback waits, HTile/CMask fills, detile into the arena) the memo cannot see; the change
  memoizes only when no image starts at the address and no meta surface is there, with an
  image-set generation check on hits. Verify: 82.8M hits verified, 0 mismatches, 0 raced; memo hits
  rose from ~18M to ~62M per match. Uncapped 3/3 ABBA (exe-memotexel1 2187CBC60382): no metric
  clear for on; off clear on bt_full (<1500 and 2000-3000), cp ms and p99 (<1500), bind busy and FPS
  (1500-2000). The extra image/meta checks cost what the hit saves. Not kept. Stream-copy repeats
  measured in the same build: 52-54% of bind-site stream copies repeat (address, size) within a
  scheduler tick (71-77% of bytes), but only ~40% of the repeats are tracker-clean, so a provably
  safe dedupe would remove ~21% of stream copies at most.
- **Async first uploads (A7, NHLPORT_ASYNC_FIRST_UPLOAD, 2026-12-16, patch
  native/ASYNC_FIRST_UPLOAD.patch):** guest->staging copies of first uploads >= 64 KiB on the
  ParallelGuestCopy helpers, one wait at submit. Burst-frame guest copy 2.18 -> 0.16 ms, but
  burst frames still bound ~38 ms (RefreshImage only 4.5 ms of it). Uncapped 6-leg ABBA
  (exe-combined1 C000F4C99CF7, 3/3): 2000-3000 draws, every leg worse with it on: p99 31.6 vs
  27.1 ms, >20 ms 66.8 vs 44.7 per 1k, bt_full 3.90 vs 3.61, GPU 9.57 vs 9.24; bind busy
  inconclusive. Reverted.
- **Per-list precopy of RC2 op 35/38 constants on the command thread (NHLPORT_CONST_PRECOPY,
  2026-12-16):** 99.6% of ring-backed constant binds hit (5.2-6.3M per match), 1.3-1.6 GB copied in
  0.46-0.53 s per match on the command thread. Clean ABBA exe-precopy1 D60E3A84072A (BUF at ARI,
  off2/on2/on3/off3): 2000+ draws 55.96 vs 57.31 FPS, bind 15.17 vs 14.38 ms, no gain (pc-on1/off1
  ran during a worker's compile and are excluded). Profile pcprof1: Enqueue gone, but
  GuestCopyWorker::EndBatch 3.4% + atomic wait 2.1% remain: they are Wake() notify syscalls for
  ObtainBuffer -> SynchronizeMemory guest syncs of non-upload-page buffers, not constant copies
  (the earlier 9% attribution was wrong). Kept off by default as the op 35 ring for native table
  binding (dynamic offsets); lazy wake and a spinning worker stay rejected (see below).
- **Skip the bind drain on an unforwardable guest wait when no queued write touches the dword
  (2026-12-16):** wait drains 7.4 -> 3.6 per frame, bind-thread busy time unchanged (17.06 vs
  17.03 ms in 2000+ frames), FPS no better. The drains are a symptom of a busy bind thread.

### Rejected earlier, on the emulated path (Nov 27 to Dec 11)

Carried over from PERFORMANCE_FINDINGS.md, AGENT_HANDOFF.md and docs/BIND_THREAD_PLAN.md
(removed 2026-12-16; full runs in git history). Don't retry without new evidence.

- **Stream-copy reuse keyed on stream position (`NHLPORT_STREAM_REUSE`, 30fd8026, reverted):** 8-11%
  hit rate, 14.19 vs 11.54 µs/draw, and unsound because guest CPU writes are not hooked.
- **Stream-copy dedup by hash (`NHLPORT_STREAM_DEDUP`, removed):** hashing costs as much as the copy.
- **Host-memory stream copies (`NHLPORT_OPT_STREAM_COPY`):** GPU busy +6-10%, readback wait up, no fps gain.
- **Page-protection batching (P1-C, M04):** 0.03 protect calls per draw; nothing to batch.
- **Protect gap cap:** bind +1 to +7% per draw on Dec 10 with pinning, frame time flat.
- **Skip identical push descriptors (M02, reverted):** only 0.19% of pushes repeat.
- **Obtain memo, copy batching (CP60-09a/b), pipeline/stream/fetch reuse:** no gain.
- **Guest-copy uploads (`NHLPORT_GUEST_COPY_UPLOADS`):** -0.2 to -0.4 µs/draw, 690 verify mismatches.
- **Skipping re-protect of hot pages:** only ~40 of ~400 uploaded pages are hot; uploading or
  hashing them costs more than the re-protect.
- **Fast path for repeated texture views:** at most ~3% of bind time on top of the texture memo.
- **Texture-lookup prefetch thread (`NHLPORT_BIND_PREFETCH`, reverted):** -17.6% then +0.5% bind
  per draw in two A/Bs, frame time flat.
- **`MeshCullTreeEnabled=1`:** 14% fewer heavy-frame draws but worse p90/p99.
- **`MaxContinuousLocalReflectionUpdate=1` from boot:** loading never finishes.
- **720p scene patch:** scene targets stayed 1920x1080, results varied.
- **Parallel pipeline warm-up (Dec 2):** no reproducible gain then (later native warm-up is separate).
- **Not the cause of cinematic slowdowns:** disk streaming (correlation -0.05) and shader compiles
  (455 of 477 frames over 50 ms compiled nothing).

### Rejected or archived by Codex (codex/native-dec14, Dec 14-15)

From native/CODEX_HANDOFF_LOG.md (condensed 2026-12-16; full runs:
`git show 13e45b96:native/CODEX_HANDOFF_LOG.md`). Patches named here are in the laptop's build/.

- **Patch-fast lock, parked-alias extend (`NHLPORT_PARKED_ALIAS_EXTEND`), Utah monitor off:**
  archived after their comparisons. The monitor costs 29% of one core but gave no frame-pacing
  gain (codex-utah-monitor-disable.patch).
- **G4 batch reuse (`NHLPORT_G4_BATCH_REUSE`):** 86.6% reuse, no frame-time gain, p99 27.85 ->
  32.02 ms (codex-g4-batch-reuse.patch).
- **Serial guest copy (`NHLPORT_PARALLEL_GUEST_COPY=0`):** openings 544/601 ms vs 477/448 ms
  parallel, p99 worse. Keep the parallel helpers (codex-serial-guest-copy.patch).
- **Refresh skip (`NHLPORT_OPT_REFRESH_SKIP`):** avoided only 2 refreshes.
- **Rewind mode 1:** stalls in the arena intro (label storage overwritten during the rewind).
  Mode 2 is the validated path; mode 3 (2f336fee4) is experimental.
- **Clear experiments:** applying every pending clear with the record's depth value, or forcing
  implicit depth clears to 1.0, gives black scenes. Only the seeded depth-clear register works
  (now in 381604bc).

## What a native draw path replaces

Halving bind needs to remove whole stages per draw, not trim them.

1. **Pipelines.** Key the Vulkan pipeline by the RC2 pipeline object (`Rc2Pipeline`), plus the
   raster/blend/depth records and attachment formats the translator already decodes. Cache that
   per object. This skips the register gather, hash and specialization replay of
   `FindGraphicsReuse`/`TryReuseGraphicsPipeline`. The specialization only depends on sharp
   formats, which come from RC2 resource objects (Stage 2 observer) instead of per-draw user data.
   Target: the 13.5% of GetGraphics.
2. **Textures.** Resolve each RC2 texture resource (observer onCreate) to its image and view once,
   and invalidate on CPU write or destroy. Per draw it is then a table lookup instead of
   FindTexture/FindImage/RefreshImage. Needs the texture layout of the resource object, which is
   cloud RE: format, tiling, dimensions, and how T#s in descriptor pages map back to their
   resource. Target: most of the 18%.
3. **Buffers.**
   - Constant buffers in upload pages are already copied at slot 8 (Stage 2) and skip protection.
   - The hot read-only buffer at 0x10de000000 (+0xadd400, stride 16) draws ~70% of all CPU write
     faults and most of SynchronizeMemory. Its owner turned out to be Frostbite's
     SharedVectorBuffer; it is now native (section "SharedVectorBuffer" below).
4. **Descriptors.** With 1-3 in place, write descriptor sets per RC2 object once and bind them per
   draw, instead of building push descriptors from fork state. Target: part of the ~19%.

Order: 3 (needs only the owner of one buffer), then 1 (no RE needed), then 2 and 4 (need texture RE).
Each step is A/B'd in-run (`NHLPORT_AB_PERIOD=300`, switch `=ab`, `tools/ab_report.py --metric
bind_cyc_ms`). Each step's switch and the fork path it replaces are deleted once the A/B and a
visual check pass.

## Progress (2026-12-15)

The owner asked for the native draw path to replace the per-draw lookups now, not more trims.

- **Textures per game object** (`NHLPORT_NATIVE_BIND_CACHE`, default on).
  - Measured first: 99.5% of native draws bind the same T#/S# words as a draw in the previous frame.
  - Each stage's T# words map to the images, uids, backings and views they bound. A hit skips
    FindImage, FindView and building ImageInfo/ImageViewInfo for every binding.
  - Uploads of dirty images, layout transitions and samplers still run on every draw.
  - Entries are dropped when the image set changes or an image's backing changes.
  - 95.5% hits.
- **Pipeline state digest** (`NHLPORT_NATIVE_PIPELINE_DIGEST`, default on).
  - NativeRegs keeps a hash of all registers outside the user data, updated on every write
    and seed copy.
  - A digest seen before maps straight to its reuse entry, which skips the register gather,
    hash and set scan.
  - 92% of native lookups hit.
- **Both together:** in-run A/B gives -15.3% bind us/draw at 1000-1500 draws (CI -19.2..-11.3),
  -8.3% at 500-1000 and -4.8% at 1500-2000.
- **Rejected: descriptor sets on the recorder.** Pipelines with 32+ bindings get no push
  descriptors. Their sets were allocated, written and bound on the recorder thread from its own
  heap, to take the driver calls (~4% of bind) off the bind thread. In-run A/B: no bind gain
  (+3..7%, CIs span zero) and +7% frame time at 2000-2500 draws (CI +1..+13), so it was reverted.

## Bind profile after texture and pipeline reuse (2026-12-15)

`Claude outputs/native-runs/prof2`, session `20261215-070607`, reached a CPU-vs-CPU match with a
60 Hz game vblank and exited 0. The `qfix` executable used by that capture matches the executable
staged for `5d1ecc865` byte for byte (SHA-256 `1073b5f01289a61956be44396bb9aa63c466355d4545c15196b1e6675288652e`).
Its embedded revision says `92bee2484-dirty` because it was linked before the changes were
committed. Use the saved map for that executable, not the map from a subsequent build.

At 40k+ draws/s, the bind profile has 44,869 samples: `BindResources` 27.5% inclusive,
`ObtainBuffer` 10.6% (including `SynchronizeMemory` 6.8%), `BindTextures` 8.0% and
`GetGraphics` 7.8%. These shares include waits and overlap; don't sum the nested rows.
On-ice frames with 1,000–1,499 draws had median 9.10 µs/draw and 16.67 ms/frame (4,086 frames).
At 2,000–2,499 draws the medians were 7.96 µs/draw and 19.87 ms/frame (308 frames), with a
64.14 ms frame P99. The 5,944 frames after the on-ice marker averaged 58.25 FPS (28.26 ms
P99); the worst frames had 70–87 ms of bind time, 14.7k–25.7k page faults and 113–154
new images, with no pipeline or shader compiles. The counters show co-occurrence, not how
much of a hitch the mirror would remove. This is a sampled baseline, not an A/B comparison.

## SharedVectorBuffer

The local eboot's `+0x5a16f10` has a relocatable 17-byte prologue and returns the CPU
destination of one of four rotating blocks per object. It does not write the vectors:
for example, the call at `+0x6d532fe` is followed by vector stores through the returned
pointer. `manager+0x150` points to a per-id array of current float4 offsets, not a single
write cursor. The buffer at `0x10de000000` covers 712,000 float4 values (`0xadd400` bytes).

`NHLPORT_SHARED_VECTOR_PROBE=1` records allocations and compares handled write-fault
addresses to the latest range returned to the faulting thread. This is a coverage diagnostic:
the same-thread heuristic can miss deferred writes, and a write to an already-writable page
won't fault. It does not establish full write coverage or change how the buffer is bound.
`codex-main-shared-vector-v2` reached a 60 Hz CPU-vs-CPU match and exited 0. With fault-ahead
disabled for coverage, the last report counted **180,224 allocations and 926,738 tracked write
faults in the latest same-thread range, zero outside it**. The allocator requested 3.15 GB
in total across those calls; this is cumulative range size, not uploaded bytes.

For the Vulkan mirror, capture completed writes at the producer-to-renderer handoff, not
inside the allocator hook. Verify dirty-range replay against the original bytes at that
handoff before changing protection. Update the mirror in Vulkan submission order so a later
CPU update cannot overwrite data in use by an earlier draw. Shader SRVs in
`Rasterizer::BindBuffers` must use the same mirror as `ForkBackend::ResolveBuffer`; changing
the latter alone won't remove the hot `ObtainBuffer` path. Keep protection until both paths
have passed verification and remaining reads/writes of the mirrored range are accounted for.
The baseline log shows a dedicated `0xae0000` mapping for this buffer; check ownership of
the padding and aliases before changing permissions on the rounded boundary pages.

### Publication verifier (`NHLPORT_SHARED_VECTOR_VERIFY=1`)

At every GNM graphics submit (`PerformSubmit`) and async compute doorbell (`sceGnmDingDong`),
under the submit lock, the verifier reads the whole mapping, copies the ranges reserved since
the previous submit from it into a shadow and compares shadow and mapping. A difference means
bytes changed outside every range reserved since the previous submit. Protection and bindings
are unchanged.

`codex-main-shared-vector-publish2` (60 Hz CPU-vs-CPU, exit 0): 0 mismatches through boot and
menus (first 11,000 submits); in the match **1,626 of 26,400 submits mismatched**, all first
differences at async compute submits and none inside a still-pending reservation. Reserved
ranges averaged ~136 KB per submit (3.58 GB over 26,400). So a snapshot of the reserved ranges
at the previous submit is not enough. Candidates: CPU writes that land after a later submit
into a range reserved earlier (late writes), or GPU readbacks into guest memory (the probe run
logged `DownloadMemory` ranges inside the buffer). The next run adds a histogram of changed
16-byte vectors by submits since their last reservation, which separates the two.

Follow-ups, each a 60 Hz CPU-vs-CPU match that exited 0:

- `publish3` (age histogram): of the changed 16-byte vectors outside current reservations,
  **none** were reserved 1-4 submits earlier; 1.74M were 5-8, 2.43M 9-64, 0.88M older, 478
  never reserved. Not late CPU writes.
- `publish4` (the buffer cache's readback write-backs into the mapping also fed to the
  shadow): **0 mismatches over 26,400 submits**; 77.7 MB of GPU write-back. Every CPU change
  is inside an allocator reservation made since the previous GNM submit; every other change is
  GPU output copied back by the emulator.
- `publish5` (fault counters for the range): **0 read faults, 383,522 write faults**. The CPU
  never reads GPU-written bytes here. Readbacks happen only because CPU writes land in pages
  that also hold GPU-written bytes, and page-granular upload would otherwise clobber them.

Native design that follows: the device buffer is the only copy of GPU-written bytes; the CPU
side is published byte-exact from the allocator reservations at each GNM submit (copied out at
the submit, so later reuse can't race), and the range is never protected, tracked, uploaded
page-wise or read back.


### Native path (default)

The allocator hook queues every reservation; `PublishSharedVectors` copies the queued ranges out
of guest memory at each GNM submit and doorbell under the submit lock, exactly once, and the GPU
thread uploads them into the buffer cache's arena in command order before that task's first
packet. The first batch moves the whole mapping in once (with pending readbacks resolved) and
drops its page tracking. `ObtainBuffer` returns the arena for every bind in the range, read or
written, so the strand-hair attachment dispatch (the one GPU writer, cloud answer 10:25) writes
the same copy draws read. `IsRegionGpuModified` reports the range as GPU-resident and
`SynchronizeMemory` never uploads it. `NHLPORT_SHARED_VECTOR_PROBE/VERIFY` turn it off.

`sv-native-smoke1`: exit 0, 0 write faults in the range (was 383,522 per match), 1.77 GB
published per 3,600 submits, no skipped draws, correct skinning and hair.

ABBA (native/base/base/native, same exe, 85 s from on-ice, 60 Hz CPU-vs-CPU):

| side   | FPS   | p99 ms | >50 ms /1000 | bind us/draw | 1000-1999 FPS / p99 | 2000+ FPS |
|--------|-------|--------|--------------|--------------|---------------------|-----------|
| native | 55.80 | 34.48  | 5.17         | 9.24         | 58.09 / 18.72       | 39.73     |
| base   | 56.14 | 31.20  | 4.61         | 9.68         | 57.89 / 19.82       | 38.82     |

Within run-to-run noise overall, bind 4.5% lower. Process-wide page faults stay ~320/frame, so
the remaining faults belong to other ranges.

### What limits the 2000+ draw frames (sv-abba-n1/n2, native SharedVectorBuffer)

Heavy frames after the first minute, median of slow (>25 ms) vs on-time (<=17.5 ms) frames
(n2: 183 vs 227 frames):

| | slow | on time |
|---|---|---|
| frame ms | 28.46 | 16.62 |
| draws | 2783 | 2115 |
| bind thread ms | 25.65 (9.2 us/draw) | 16.24 (7.7 us/draw) |
| GPU busy ms | 12.59 | 8.89 |
| process page faults | 758 | 0 |
| texture refresh KB / new images | 3902 / 6 | 256 / 0 |
| tracker write faults (cpu_inval) | 2 | 2 |
| game job-thread ms | 93.75 | 15.62 |

Frame time is the bind thread's time; the GPU has headroom. The page faults come with texture
streaming (refresh KB and new images, r = 0.66 each over all frames), not buffer protection,
and the refresh work itself is only ~1-2 ms. Streaming frames also run the game's job threads
6x longer, which competes with the bind thread for cores. Holding 16.7 ms at ~2800 draws needs
bind at or under ~6 us/draw: the per-draw bind stage is the main target, then the streaming
frames' extra cost.

A native-on/native-off screenshot comparison (sv-vis2-*, 240 s each, a shot every 3 s, 73
shots per run including close-ups, replays, intermission and a goal) showed no corruption in
either run; the one band seen in sv-default-smoke shot 3 has not reproduced (open, cloud Q13).

## Bind-thread profile on the native SharedVectorBuffer build (bind-prof1, 2026-12-15)

`NHLPORT_CP_SAMPLE=1 NHLPORT_CP_SAMPLE_THREAD=bind`, 150 s 60 Hz CPU-vs-CPU match, 91,706
samples. In slow frames the command thread waits for free bind-queue slots (`bt_full_ms` 7.5-8.5
vs 3.6-4.8 ms on time), so the bind thread is the limit. Seconds with >= 40k draws/s (58,763
samples; ~40% of them are the thread idle in on-time frames), inclusive share of all samples:

| stage | % |
|---|---|
| IrTranslator::Draw | 42.2 |
| ForkPipelines::Prepare (ResolveNativeDraw + BindResources) | 24.1 |
| BindResources | 22.5 |
| ForkPipelines::GetGraphics (pipeline lookup) | 8.7 |
| BindTextures | 7.0 |
| BufferCache::ObtainBuffer | 6.5 |
| ResolveNativeDraw | 5.4 |
| TryReuseGraphicsPipeline | 5.0 |
| draw command writing (VWriter) | 4.0 |
| BufferCache::SynchronizeMemory (page watchers + protect ~3.0 of it) | 3.2 |
| BindDispatchDirect | 3.4 |
| ResetBindings | 2.3 |
| ForkBackend::EndDraw | 2.1 |
| GuestCopyWorker::EndBatch (self) | 1.6 |
| DescriptorHeap::Commit | 1.5 |

Pipeline reuse: 94% of lookups reuse (75% by signature walk, 23% by recomputing the
specialization, 0.06% by identical flattened user data); 3.4% state and 2.7% specialization
misses run the full lookup. The digest skipped the register read on 94%.

No single stage is above ~7%: the 35% cut that 2800 draws at 16.7 ms needs is the whole
translate-resolve-bind chain per draw. The plan is to build each RC2 draw's bind state once per
game object (pipeline object + its view pointers, cloud Stage 2 answer) and per draw only patch
what changes (push constants, per-frame upload-page addresses), instead of flattening user data,
walking sharps, looking up images and buffers and recomputing the pipeline every draw.

## Slow heavy frames are fault bursts as much as bind cost (bind-prof2, 2026-12-15)

Clean main 18c1b65e9, warm cache, `NHLPORT_CP_SAMPLE=1 NHLPORT_CP_SAMPLE_THREAD=bind`, 150 s
60 Hz match, 91,826 samples. Frames after 80 s:

| | slow (> 20 ms) | on time, 2,000+ draws | all on time |
|---|---:|---:|---:|
| frames | 410 | 624 | 7,998 |
| draws | 2,511 | 2,393 | 1,021 |
| bind_cyc_ms | 24.32 | 15.38 | 8.98 |
| bt_full_ms (command thread waiting for bind slots) | 7.19 | 3.65 | 1.12 |
| jobs_ms (guest job threads, summed) | 76.5 | 46.4 | 32.1 |
| gpu_busy_ms | 10.53 | 8.94 | 6.02 |
| process page faults | **2,059** | 146 | 138 |

Slow frames have about 5% more draws than on-time heavy frames but 58% more bind time and 14x the
page faults. By fault band: 0-200 faults 1.4% slow; 4,000+ faults 52% slow, mean 42.1 ms, bind
28.2 ms. 109 of the 410 slow frames have >= 1,000 faults; the rest are heavy-draw frames.

In slow seconds the bind thread is still idle-waiting for work 18.5% of samples, and a memcpy in
`MemoryManager::CopySparseMemory` is 4.3% inclusive. Self time is spread thin: BindResources 3.8,
TryReuseGraphicsPipeline 3.2, ResolveResources 3.1, BindTextures 3.0, GuestCopyWorker::EndBatch
1.9, FindImage 1.2%.

When the slow frames happen (frames over 20 ms, by 10 s after the faceoff):

| run | slow | first 20 s on ice | rest |
|---|---:|---:|---:|
| bind-prof2 | 390 | 183 | 31 at +30 s, 36 at +80 s, 138 at +130 s |
| fault-burst1 (WS watch) | 125 | 106 | 19 |
| ice-visual-clean2 | 141 | 81 | 60 spread |

The first 20 s on ice is texture streaming: per frame 3.5 MB of image refresh (0.46 MB mid-match),
1.8 new images (0.20), 142 KB file reads (16), 448 page faults (129), bind 15.3 ms (9.1). No new
staging memory is allocated. fault-burst1's match-start 10 s window has 161k faults in a
VCRUNTIME memcpy on shadPS4:GpuBind and 115k in guest code at 0x809acb5e (guest memcpy/memset);
steady play is ~95k VideoShared faults per 10 s from the crowd-pose loop (eboot+0x65d91db, Q19).

Bind-thread time in slow seconds outside the idle wait (9,242 samples): CopySparseMemory memcpy
~400 (buffer sync 153, ParallelGuestCopy 142, texture refresh 102), VMA dedicated allocations for
new images 248, page-watcher Protect 176, DrainSlow from detile/refresh 108, driver pipeline
builds 110. Targets, in order: image creation without a dedicated vkAllocateMemory per image (the
earlier VMA pool attempt hung with a black screen, so it needs its own failure analysis first),
texture refresh copies off the bind thread, then the crowd-pose publication (Q19) for the
steady-state VideoShared faults.

## Range-scoped cache invalidation (2026-12-16)

Every image register/unregister bumped one global generation that invalidated the texture lookup
memo, the native bind cache and the native IR target memo; every readback bumped the global
buffer obtain-memo generation twice. During the first 20 s on ice (1.8 new images per frame) the
bind cache was stale for every draw. Now each change records its guest range in a ring (256 image
changes, 64 buffer bumps, seqlock for readbacks finishing on other threads) and an entry stays
valid unless a change since its generation overlaps its own range (image side at 256 KiB page
granularity; bind cache slots also check that the image is still registered). Entries record the
generation from before the full lookup, closing an earlier race.

Verify runs: texture memo 73.5M lookups 0 mismatches; obtain memo 10.6M re-verified hits 0
mismatches, hit rate 80.9% -> 88.4% (repeats lost to global bumps 2.0M -> 89k); native bind cache
(`NHLPORT_NATIVE_BIND_VERIFY=1`, new) 49.3M slot hits 0 mismatches, stale 6.3% -> 0.8%.

Same binary (exe-ranged C619D23C20B7), same arena (BUF at ARI), ABBA on1/off1/off2/on2, 100 s
from the faceoff:

| | on | off |
|---|---:|---:|
| all frames | 59.00 FPS, p99 22.1, 230 over 20 ms | 57.60 FPS, p99 30.4, 639 over 20 ms |
| first 20 s | 55.73 FPS, p99 35.9 | 50.94 FPS, p99 46.0 |
| after 20 s | 59.82 FPS, p99 17.5 | 59.29 FPS, p99 24.4 |
| 2000+ draws | 55.70 FPS, p99 34.4, bind 15.42 ms | 48.47 FPS, p99 46.0, bind 18.18 ms |

GPU busy unchanged (9.45 vs 9.74 ms in 2000+ frames). Default, no switch.

## What is left after pools and ranged invalidation (bindprof3, pools3-default1, 2026-12-16)

Defaults build F105D7420770, BUF at ARI, 100 s from the faceoff: 61 frames over 20 ms, 47 of them
8-18 s after the faceoff. Means per frame:

| | slow (> 20 ms) | on time, 2000+ draws | on time, < 1500 draws |
|---|---:|---:|---:|
| frames | 61 | 893 | 4,615 |
| draws | 2,101 | 2,345 | 888 |
| bind_cyc / bt_busy ms | 26.2 / 30.3 | 14.3 / 14.4 | 7.7 / 7.6 |
| refresh count / KB | 27 / 58,308 | 5.8 / 1,666 | 0.5 / 213 |
| new images | 26.4 | 0.25 | 0.14 |
| page faults | 2,154 | 189 | 77 |
| file KB read | 986 | 20 | 32 |
| gpu_busy ms | 14.3 | 9.2 | 5.8 |
| jobs_ms (guest jobs, summed) | 79.7 | 43.4 | 31.6 |

Slow frames are streaming bursts: about one refresh per new image, ~2.2 MB each, i.e. first
uploads of newly streamed textures. Measured refresh CPU per slow frame: buffer 3.4 ms (guest copy
2.5), detile 0.9, sync 0.8, image alloc 0.6; the rest of the +12 ms bind is faults and protection.
On-time heavy frames bind at ~6.1 us/draw. Bind-thread profile, seconds at >= 40k draws/s, 41.6% of
samples idle-waiting; of the rest IrTranslator::Draw 41.1 points, BindResources 23.9 (ObtainBuffer
7.1, BindTextures 6.8), GetGraphics 7.3, record lambda 4.2, VWriter 4.0, SynchronizeMemory 3.7,
page watcher update + Protect 3.4. Order: streaming bursts first (A6/A7), then per-draw bind (0b; B3 folded into it, cloud review 2026-12-16).

Call tree under IrTranslator::Draw (bindprof3 folded, heavy seconds, % of 21,502 busy samples):
Prepare 42.1 = BindResources 33.2 (BindTextures 9.4: UpdateImage 1.4, GetBarriers 1.3, FindTexture
0.8, RefreshImage 0.5, GetSampler 0.4; ObtainBuffer 7.0, of which ObtainBufferFull 4.6;
GuestCopyWorker EndBatch 4.0 + Enqueue 1.0 + atomic wait 2.1 = per-draw RC2 constant copies with a
wait per draw; UploadPageSet::Contains 1.8; RingBacked 0.5; self ~6.8) + ResolveNativeDraw 8.6
(FindTexBind 6.0). GetGraphics 12.5 (TryReuseGraphicsPipeline 7.5, full lookups 1.5,
RefreshGraphicsKey 1.1). Record lambda 7.3 (VWriter 6.0, DescriptorHeap::Commit 2.4). EndDraw
ResetBindings 3.0 (AccessBuffer UInterval::Add 2.1). PrepareUserData 2.3, PrepareIndexBuffer 1.7.
Outside Draw 29.6: TranslateSnapshot self 3.4, compute BindDispatchDirect ~5, flip/IRQ 1.7,
DownloadMemory 1.2, TryWriteBacking ~1.5, remaining emulated BindDraw ~2.
Cinematics are worse (stream-probe2, user saw ~33 FPS near the end): 159-162 s ran 41/39/38/33 FPS
at 3,150-3,340 draws and ~63 render passes (gameplay ~1,000 and ~20), bind 22-24 ms (~7.4 us/draw),
GPU ~11 ms, guest jobs 73-79 ms/frame; 135-138 s the same at 2,670-3,160 draws. Each window opens
with a streaming burst (13-16 MB refresh, 7-8 new images). Bind-limited, not a 30 FPS cadence.
60 FPS there needs bind <= ~5 us/draw, i.e. >= 30% off, so the native object work (0b, which B3 folded into) is required.
Engine model that the native bind should follow (Q27 answer 7ebedbfe4 + runtime, 2026-12-16):
the RC2 pipeline's ApplyResourceMeta program (pipeline+0x60, built once in createPipeline 0x15f60,
never rewritten, C) makes each draw's flat table from a template plus records A (pointer
`shadow[range] + offset` into a bound op 36/37 table), B (table self-pointer), C (V# from an op 35
value), D (per-draw copy of 16/32 bytes from a bound table) and E (per-pipeline fixed V#).
Runtime: NativeRegs::SetUserData stubs any pipeline with D or E records, and defaults runs report
stubs=0 skipped=0 over 8.03M native draws, so in NHL 24 every executed pipeline uses only A/B/C:
no descriptor is copied per draw; shaders read T#/S#/V# through pointers into the list's heap
pages. Those pages are filled once per list at execute (0x39d10) from the chain at list+0x98,
whose pointers are eboot wrapper descriptors `obj+0x148` (not RC2 view objects); writers of
+0x148: view build 0x5c1c340, slot 12 swap-in 0x5c1d440, vf34 alias 0x5c1d7a0, 0x5c1e360 and four
unclassified (Q27 table). Op 36 handles are per-list running offsets (`k<<41|count<<25|page|heap`),
not identities; the shadow persists across pipeline changes. The PRX replays lists in order and
does not batch draws (C). So: exact key = pipeline + the 32-byte slot contents each read range
points at; op 35 goes in dynamic offsets. Native design: translate each list's table slots once
(32-byte content -> image view / sampler / buffer, cached across lists by content), map each
shader binding statically to (range, byte offset) per pipeline, and per draw only compute slot
addresses and index the translated slots. Correction: an earlier note here said desc_copies = 0
"in every program seen" from the 64/64 parse; the runtime stub count is the actual evidence.
B4 measurement (bindprof3 folded, heavy seconds, 21,502 busy samples, innermost matching frame):
per-draw translate/bind 38.9%, descriptor/command writes 12.4% (together ~51%, movable to parallel
recorders once inputs are precomputed); copy worker/guest memory 14.4%, texture cache 6.8%,
buffer cache 6.5%, page watches 3.3%, RC2 resource tables 3.3%, layout/barrier tracking 4.1%
(~38%, shared state that 0b's per-list step must concentrate and mostly remove); pipeline cache
10.3% (shared, read-mostly). Script: claude scratchpad b4.py. Conclusion: build 0b with a per-list
step (all cache work) separate from a per-draw step that reads only translated slots and writes its
own command buffer, so 2-3 recorders can share the ~51%.
RC2 bind stats (c2-stats1, exe-combined2 78EDB9F2996D, uncapped, 240 s; rows are submit windows
of ~450 flips): per window ~392k draws, pipeline changes 62%, content-set changes 70%, ~21k
distinct (pipeline + table contents) keys with ambiguous_ts = 0 (the content key fixes the T#/S#
set exactly), keys including op 35 values ~= draws (constants make each draw unique: dynamic
offsets), distinct T# contents read 580-890 per window of which 99-100% were also read in the
previous window, 19 distinct samplers, bad_tables = 0, a_offset_outside_table = 0. ApplyResourceMeta
headers of all 981 pipelines: D = E = 0 everywhere; 17 have no A records (B + C only). So a
content-keyed translation cache needs ~1k entries and hits ~100% across frames. (The per-pass log
line "N draws in N passes" is a counter bug in the diagnostic; the passes column is plausible.)
0b design (claude analyst, 2026-12-16, against the code):
- Sharps today: the generated SRT walker (flatten_extended_userdata_pass.cpp PushPtr 569,
  VisitPointer 588, GenerateSrtProgram 636) runs per draw through Info::RefreshFlatBuf
  (info.h:174) from vk_pipeline_cache.cpp:952 (reuse) / :1764 (full); bindings read flat indices
  (resource_patching_pass.cpp:166-205). A binding's source is static (user SGPR k + immediate
  offset chain) unless the walker uses ComputeOffset; the paths are not recorded today (needs a
  PersistentSrtInfo serialization change + ShaderBinaryVersion bump, vk_pipeline_serialization.cpp).
- Translated slot key: image = 32-byte T# + binding is_depth/is_written/is_array/is_r128/mip mode;
  sampler = S# after post-op + is_depth + border base. Value: ImageId, uid, backing, view, depth
  redirect, generation, guest range, spec word. Validation as FindTexBind, once per epoch (list,
  scheduler tick, image-set generation; the tick keeps tick_accessed_last current).
- Per draw still: UpdateImage if dirty/streamed, feedback-loop flags, Transit unless layout+access
  match, bound_images, descriptor write (identical-push skip stays rejected, M02).
- Pipeline key without the walk: (RC2 pipeline, state digest, attachment formats, fetch V# bits,
  ordered slot spec words; specialization.h:192), plus mip counts for dynamic-mip images; exclude
  tessellated pipelines; needs the static map first.
- Two steps: a list step (one thread, all shared caches: slot translation incl. UpdateImage /
  uploads / ObtainBuffer and stream copies / page watches / vertex+index ranges, and a segment plan
  that cuts at pass changes, transitions, copies and storage-writing draws with each segment's
  barriers and layouts) and a draw step that reads only records, a per-chunk state snapshot,
  translated slots and the pipeline map, and writes descriptors and commands. Ordered state:
  layouts and buffer access (list step, per segment), render passes spanning lists (serial owner),
  guest writes and page watches between lists (list step, current pending_writes rules),
  DescriptorHeap (one per worker), stream buffer (list step or per-worker ring), CommandStream
  (single producer; workers record their own command buffers), command pools (per worker),
  pipeline cache (concurrent read on the phase 2 key, misses go serial).
- Parallel form: secondary command buffers with dynamic-rendering inheritance per chunk; primary
  records barriers, BeginRendering(secondary contents), ExecuteCommands in order.
- Bound: ~24 ms of cinematic work at 3,300 draws -> serial ~9-12 ms + two workers ~6 ms each,
  if they overlap (estimate, not measured).
Parallel recording feasibility (claude analyst, 2026-12-17, read-only): GpuRecorder only replays
packets (one vkCmd per packet, vk_command_stream.cpp:305-332) and is ~80% idle; GpuBind alone is
the bottleneck. Of B4's "movable" 51%, the part a second recorder could take today is the
descriptor/command write slice (~12%, ~2 ms of a heavy frame); the rest (BindResources,
BeginRendering: texture/buffer lookups, UpdateImage, layout Transit, ObtainBuffer, StreamBuffer
offsets, DynamicState diffing, pending_binds/bound_images) is serial shared state. Heavy frames:
~16 passes, ~8 with >= 100 draws (largest G-buffer 841), but 144 rendering begins vs 58 passes
(~17 draws per begin) because uploads, copies and barriers end rendering, so chunks would be short;
secondary command buffers need full dynamic state per chunk and no VK_EXT_nested_command_buffer
(not enabled). Descriptor sets on the recorder were already rejected (+7% frame time). Decision:
before any parallel recording, remove the serial per-draw cache work itself (bind by native
identity: buffers, attachments, pipeline spec), which also shrinks the serial part a later
parallel design would carry. Fresh profile on HEAD with the shipped patch: bindprof4
(D5F2C8E6CC55, uncapped, bind thread 95% busy, 48,175 busy samples): IrTranslator::Draw 62.8%;
BindResources 32.7 = BindTextures 12.6 (15.2 inclusive incl. dispatches, mostly self: per-slot
transit / image_infos / bound_images bookkeeping) + buffers 13.9 (ObtainBuffer 6.1, EndBatch 2.7,
atomic wait 2.5, UploadPageSet::Contains 1.5, NamedBufferAt 0.6, RingBacked 0.5); ObtainBuffer
10.8 inclusive (ObtainBufferFull 5.6 of which SynchronizeMemory 4.4; memo 2.5; Enqueue 1.3);
GetGraphics 12.1 (TryReuse 7.4); record 7.1 (VWriter 6.0, DescriptorHeap::Commit 2.5);
ResetBindings 3.1 (AccessBuffer 2.7); ResolveResources 1.6 (was 8.1 before phase 1). Category
split: per-draw 41.3, copy worker/guest memory 13.3, descriptor/command 12.4, pipeline cache 10.0,
buffer cache 9.6, layout 4.2, texture cache 3.3, RC2 tables 3.1, page watches 2.8. First target:
native buffer binding (no per-draw SynchronizeMemory / stream copy for GPU-only or clean ranges).
Parallel list translation design (claude analyst, 2026-12-17, read-only; Khat chose this
direction): Stage T already exists as the planner (NHLPORT_NATIVE_IR_PLAN: IrTranslator planner
mode, NativePlanner::ResolveDraw under pipeline_lookup_mutex, NativeDrawPlan::Packet consumed by
BindPlannedNativeDraw); it planned 100% of 7.1M draws with 0 key mismatches and cut bind CPU per
draw 20-35%, but ran on the command thread in series with binding. One persistent translator carries
state across lists (rc2_pipeline, ranges, vertex_rec, index, ds, open pass, NativeRegs owned
registers), so lists are not seed-independent; a single T worker keeps carry free, N workers need a
carry-in sweep (step 0 counts first). Shared state in T: only the pipeline cache (lookup lock,
~1 us/draw serialized). Ordering: T reads between submit and today's execute; the only hazard is
deferred GPU/DMA writes in pending_writes (Q25: never upload pages, heap pages or shader code):
copy unretired entries into the job and wait on write_seq_done for overlapping reads. Split
estimate: T 14-27% of busy bind, R 73-80%; a 3,300-draw cinematic leaves R ~18-19 ms vs the 12 ms
gate, so R-side cuts (buffers, a second recorder, texture trims) are still needed afterwards.
Plan: step 2 first (the existing planner on one worker thread ahead of the bind thread), then
step 0 carry counts, then N workers.
For gameplay alone, at ~6.1 us/draw, 2800 draws in 16.7 ms needs ~10% off: first the per-list constant precopy on the
command thread (S6.3, ~9%), then the texture bind (15.4) and pipeline reuse (12.5) through native
objects.

## Pipeline warm-up was preloading nothing (2026-12-15)

Every run logged `Preloaded 0 pipelines ... 2928 stale pipelines`. The test roots' frozen user
snapshot (taken 2026-12-02) and release\user (last written 2026-12-11) hold only shader binary
version 9 metas and version 3 (non-native) graphics keys; the build is at binary version 10 and
gameplay uses native-pipeline keys (version 4). So nothing preloaded, every run translated and
built ~950 pipelines while loading and ~350-500 during the match (frames up to 879 ms), and
because each test root starts from the snapshot, what a run saved was thrown away.

With the snapshot's cache replaced by one this build saved (old one kept as
`_frozen_user\cache.v9-bak`): `Preloaded 2358 pipelines`, warm-up 10.1 s in the background.

| first 85 s on ice | compiles before ice | compiles on ice | compile ms | FPS | p99 | max | >100 ms |
|---|---|---|---|---|---|---|---|
| sv-abba-n2 (cold) | 937 | 374 | 2459 | 55.87 | 35.5 | 879 | 10 |
| warm-cache1 | 7 | 105 | 283 | 56.83 | 31.0 | 141 | 2 |

All 103 native pipelines compiled on ice in warm-cache1 were new keys (scenes the seeding run
had not reached); the snapshot now also holds those, so coverage grows with every seeding run.
Results measured on the cold snapshot (everything before this section) include those compiles.
release\user\cache is still the stale version-9 cache: the first session on the current build
compiles everything once and saves it.

## Page-fault owners (NHLPORT_WS_WATCH=1, 2026-12-15)

`NHLPORT_WS_WATCH=1` records every page fault through the Windows working-set watch
(`GetWsChangesEx`, faulting address, PC and thread) and writes per-range totals to
nhl24_diag.log every 10 s. 60 Hz CPU-vs-CPU, warm clean cache, 105 s on ice:

| range | ws-watch2 (native SVB) | ws-watch3-probe (SVB protected) |
|---|---|---|
| VideoShared 0x10d4000000 +72 MB (guest writes) | 659,879 | 640,119 |
| SharedVectorBuffer | 1,332 | 1,260,447 |
| other guest memory, guest PC | 991,084 | 971,412 |
| other guest memory, emulator memcpy (VCRUNTIME) | ~370,000 | ~436,000 |
| Rc2Heap 0x10f0000000 | 23,445 | 19,764 |
| SystemShared / VideoPrivate / 0x10e0000000 | 391 / 400 / 543 | 425 / 1,347 / 598 |
| diag sampler (Thread32Next) | 1,683,200 | 422,676 (fixed) |

With the buffer protected again, its working-set faults (1,260,447) equal the tracker's own
write-fault count (1,247,154): every protect/fault/unprotect cycle of the buffer and texture
caches is an OS page fault. So the remaining guest faults are emulation (page tracking) and each
range moved to publish-at-submit loses them, as SharedVectorBuffer did. Next by size: VideoShared
(G4GPU instance and inline-vertex rings, cloud Q12), then the hot guest buckets 0x2a11000000
(398k), 0x5000000 (207k), 0x10c7000000-0x10c8000000 (227k, RC2 upload pages) and 0x1219000000
(132k).

The diag sampler's per-second system-wide thread snapshot cost ~7k faults each (1.68M per
match, the largest single owner, in every diagnosed run). It now scans every second for the
first 30 s and every 10 s after.

## Per-draw bind cache: rejected (2026-12-15)

Built from the cloud's Q16 design (patch kept as native/NATIVE_DRAW_CACHE_REJECTED.patch):
whole-draw entries keyed by GraphicsKey, viewport push values, vertex V# words and the sharp
words the shader's user-data walker reads; ring-backed buffers masked and re-copied per hit,
flatbuf rebuilt per hit, other guest buffers re-resolved, images validated like the texture memo.
- First version: players' geometry stretched to the screen edges (seen live). Cause: entries took
  each stage's user-data span from the shared Shader::Info, which a legacy lookup could rewrite
  between the lookup-lock release and the store, so hits walked the wrong user data. Fixed (span
  from the draw's own native registers); verify mode (every hit compared with the slow path) then
  showed 0 mismatches in 278,528 hits.
- 64% hit rate, but a hit cost ~17k bind-thread cycles, the same as the slow path (it still walks
  the user data, copies the flatbuf and re-resolves every guest buffer).
- ABBA (60 Hz CPU-vs-CPU, warm clean cache): on 54.57 FPS, p99 49.6 ms, 9.92 >50 ms/1000, bind
  10.15 us/draw, 2000+ draws 37.97 FPS; off 57.87 FPS, p99 25.9 ms, 1.83/1000, 8.37 us/draw,
  2000+ draws 48.15 FPS. Not kept.

The baseline (off) legs are the current reference: with the warm cache and the diag fix, 2000+
draw frames run 48.15 FPS at 6.60 us/draw bind, p99 41 ms; 1000-1999 draw frames 59.71 FPS,
p99 17.26 ms.

## VideoShared writers (ws-watch4, eboot base 0x54e0000)

G4 ring pages 166,577 of 638,114 VideoShared faults. Outside the rings, three PCs at eboot RVA
0x65d91db / 0x65d91e1 / 0x65d91e8 take 413,195 (one store loop), then RVA 0x5bf9abe 6,911,
0x5bf9cc2 3,479, 0x5c070f2 3,344, 0x5c0ec82 2,116, and PCs at 0x809aca6c-0x809aca97 (a module
outside the eboot) ~30k.

## Laptop results, 2026-12-14 to 12-16 (moved from QUESTIONS_FOR_CLOUD.md)

These were posted between the questions; the original wording is in
`git show 13e45b96:native/QUESTIONS_FOR_CLOUD.md`.

- **Op 36 shadow (run 17, 5,370 checks, 0 mismatches):** the range shadow at encoder+0xa28+8*i
  for op 36 is `[[encoder+0x958+8*heap] + 8*page] + offset` (page = raw bits 13-24, offset =
  `(raw>>36)&0xfffffe0` for heap 0, `(raw>>37)&0x7fffff0` for heap 1). Op 35 stores the raw value,
  op 37 stores `[raw+0x48]`.
- **Slot 91 threads (run 18):** confirmed on Job0..Job5 (70 sampled calls). The native switch
  starts a new list snapshot whenever the encoder's DCB cursor moved between two handlers, so the
  NOP lands in stream order inside the context DCB. fn_2f640 dispatches only the first record;
  every handler tail-jumps to the next (runtime Zydis dump), so the PM4 of record n is complete
  when handler n+1 is entered.
- **What the native side reads (live-verified, native_ir/ir_format.h):** Rc2Resource +0x20 kind,
  +0xc size, +0x108 GPU address (ops 30/33 fold it into the view offset), +0xf8 counter base.
  Rc2Pipeline +0xd type (1/2 graphics, 3 compute), +0x90 vertex table SGPR, +0x91 tessellation
  (0xff none), +0x126 GDS slot (0xff none), +0xa8 VS register block, +0xe0 PS register block,
  +0x110/+0x120 PS input list/count, +0xc4/+0xc8 fetch shader SGPR/pointer. BeginRenderPass
  attachments are decoded from its CB blocks (15 dwords, CB_COLOR0 layout) and DB block.
- **Observer install at PRX load crashed (2026-12-14)** in a Job0 thread at eboot 0x64ed23f
  before the main menu. Cause and fix in "Upload pages and the resource observer" below.
- **Dominant upload (whole session, 160k CPU-dirty uploads):** a read-only, non-texel
  ObtainBuffer of 8-16 MB (15,493 uploads, 4.1 GB, ~265 KB dirty each); texel reads of
  64 KB-1 MB add ~2.9 GB. This was the SharedVectorBuffer.
- **Slot 8 probe (2026-12-14/15):** upload pages are 3 MB (queue+0x148 = 0x300000), 2-5 live at
  0x10c1e00000-0x121e800000; shaderVisibleBindings at 0x10d9000000 (cursor up to ~0xc6000).
- **Codex branch validation (codex/native-dec14 @ a75acd82, 180 s):** exit 0, 9.6M native draws,
  skipped=0 stubs=0; menus with text, arena intro and all gameplay shots draw correctly.
- **Clean timing rerun (120 s):** heavy frames 55.6 fps (p50 16.68 ms, bind 11.19 us/draw).
  0-20 s mean 24.7 ms (16 compiles, arena load), then 16.66-16.98 ms with zero compiles.
- **Defaults flipped (2026-12-15):** with no NHLPORT_* set, RC2 lists run native mode 2 with
  Stage 2, pipeline warm-up and encoder stripes (each =0 turns it off). Two 240 s runs: 15.9M and
  15.4M native draws, skipped=0, heavy-frame 54.9 / 53.8 fps. A goal, its replay transition and the
  next faceoff drew correctly. Some 30 s windows ran 17.2-21.4 ms, so 60 fps is not yet sure in
  every scene.
- **A/B noise:** separate identical default runs differ by ~12% in bind us/draw (10.70 vs 11.93),
  so only in-run A/Bs (`NHLPORT_AB_PERIOD=300`) are trusted for small changes.
- **Descriptor pool (measured, not kept):** the 1024-set pool rotated 6,336 times in a 90 s match;
  an 8x pool rotated 128 times. Set aside for the native draw path.
- **G4 ring probe (Q17 layout, dc-smoke1):** 7.0 contexts, 60 ring pages (10.6 MB), ~84 KB
  current-page + ~5 KB full-page bytes per submit, 3 unreadable reads in 43,200 walks. Rings take
  332k of VideoShared's 1.15M faults (29%). Page CPU bases are only 32-byte aligned, so ring pages
  share 4 KB protection pages with other VideoShared buffers: exempt only whole pages.
- **Range-scoped invalidation (2026-12-16, in):** image register/unregister and buffer readbacks
  invalidate cached lookups only over their own 256 KiB ranges instead of a global generation.
  Same binary and arena: 2,000+ draw frames 53.24 vs 43.98 FPS, bind 16.60 vs 21.14 ms/frame,
  p99 35.2 vs 50.0; all three verifiers 0 mismatches.
- **Plain VMA suballocation (2026-12-16, reverted):** non-dedicated, no pool: no FPS win and it did
  NOT go black in 4 matches. Reverted in favour of the image memory plan below.
- **Native IR planner split (2026-12-16):** the command thread plans each draw (pipeline lookup,
  resource resolve, attachment formats predicted from the CB/DB blocks) and the bind thread only
  binds and records. 100% of 7.1M draws planned, 0 key mismatches, bind CPU per draw -20..35%, but
  2x slower overall: the planner drains the bind queue before each list while any queued write of
  unknown content is outstanding (~16 drains per frame). Cloud rule for when a drain is needed:
  "Native IR planner drains" below.

## Game-side heavy-frame audit (Q28, 2026-12-16/17)

- **Test baseline drift:** `_frozen_user/patches/nhl24.xml` (`0CFA4D05015A`) differs from the
  repo and release XML (`22A1B6D50168`) only by the missing v01.00 Z-prepass/spotlight-cache
  block. Loader logs for `ua7-off1`, `nt-default1`, `map-why1` and `wk-off3` show other patches
  loading, but not this block. Static disassembly of the local eboot confirms both original
  setting loads at `0x72f99f4` and `0x72f87dc` and the stores to the per-frame settings copy.
  This does not invalidate same-binary comparisons on the old test configuration, but their
  absolute cost and pass mixes do not describe the shipped patch configuration.
- **Data route:** the HMS tooling can replace existing known-format, same-size assets and
  repoint TOCs; no renderer-settings asset or serializer has been identified. `initfs_Gen4b`
  is a signed DbObject with an opaque `encrypted` payload; `MemoryInit.ini` is not plaintext.
  Local eboot disassembly confirms `/app0/commandline.txt` feeds `0x11d73a0` at `0x5ef5f03`,
  but does not establish a setting consumer. Do not guess a boot syntax or change the archive.
- **Corrected timing baseline:** `q28-patch-{on,off}{1,2,3}`, frozen v11 binary
  `FCB8A2E458C6`, 240 Hz/Mailbox, six on-ice CPU matches (BUF at ARI confirmed in screenshots),
  census and bind stats disabled. The loader applied 13 patch writes in each on leg and none in
  each off leg. In 2,000–2,999-draw frames, on vs off: bind busy 14.87 vs 16.60 ms, p99
  25.03 vs 36.53 ms, 37.59 vs 133.00 frames >20 ms/1k, 63.02 vs 55.63 FPS (all separated by
  leg); per-draw cost 6.91 vs 7.03 us is inconclusive. Across the first 100 s on ice, 1,064 vs
  2,624 frames reached 2,000 draws; pooled p99 19.69 vs 21.87 ms and >20 ms 9.0 vs 15.0/1k.
  Interpret as less work and better heavy-frame pacing, not a per-draw speedup. No 3,000+ bucket
  with sufficient coverage; no cinematic verdict. New test roots now stage the shipped XML.
- **Residual work:** `q28-census2` (diagnostic-only, patched, 1,316 frames at 2,000–2,723 native
  draws): 1080p G-buffer 705 draws/frame; 512x256 R16F+D16 415; 768x432 RGBA16F+D32 344;
  2048x1024 D16 289; 1080p forward/HDR 277; 1080p RG16F+R8 186. The two shadow candidates
  account for ~704 draws/frame. Confirm producer names and consumers before attempting an
  optimization. Repeated geometry is a lead, not proof of equivalent work: visibility,
  alpha-test/material state, transform, view and temporal history can differ.
- **Reflection attribution positive control:** patched `q28-reflect-scale1`, same census build
  as `q28-census2`. The only forced render setting was `LocalPlanarReflectionViewScale=0.5`.
  Live settings showed 0.200 before the override and 0.500 after, with supersampling enabled.
  The first RGBA16F+D32 pass was 768×432 in 1,316/1,316 heavy baseline frames and 1920×1080
  in 344/344 probe frames; mean draw count stayed ~344. This identifies the local planar
  reflection producer (consistent with a 2× supersampling factor). Resolution is not a
  draw-count fix. The setting was not retained; consumer and safe reuse are still open.
- **Observed consumers:** `q28-lineage1` (`5B3D0012EEFF`, patched, diagnostic only), flips
  8526–8529, 634–652 total draws/frame. 35 write epochs and 29 unique binds, no truncation.
  Reflection color is bound to PM4 compute `0xf9b016cb`, depth to PM4 graphics `0x3244a24`.
  The 512×256 R16F layer 1 is bound to PM4 graphics `0x93620308` and as storage to PM4
  compute `0x09aee2d2` on the following flip. The 2048×1024 depth layer 1 feeds four RC2
  pixel shaders in a 1080p pass (`0xf17c832a`, `0xc82ef0cd`, `0x91ba9f8c`, `0x99f7f027`).
  These are same-backing, overlapping-subresource joins. They prove descriptors are supplied,
  not pixel usage, shadow semantics, or safe removal. Copies/HLE/attachment loads are not
  traced. Light sample only; the extra heavy-frame views need separate attribution.
- **Heavier capture:** `q28-lineage2` (`0CB31E402537`, trigger on the second 512×256 pass of a
  flip), flips 8997–9000 at 1,559–1,693 draws, 48 write epochs, 209 unique binds, no truncation.
  2048×1024 D16 writes **layers 0 and 1** (the census's two passes are two cascades), both sampled
  by the same 8 RC2 pixel shaders in a 1080p pass (`0x7f54a7df`, `0x97cf72e3`, `0x5e3eb9aa`,
  `0xc6ca52f8`, `0x4154e41e`, `0x99124835`, `0xf7feb2dd`, `0x23ffdb3c`). 512×256 R16F writes
  colour layers 0 and 1 (+ D16 layer 0), each sampled by PM4 graphics `0x93620308` and written as
  storage by PM4 compute `0x09aee2d2` (in-place filter). 768×432 reflection colour from four
  producer PS feeds PM4 compute `0xf9b016cb`; its depth feeds PM4 graphics `0x3244a24`.
  Conclusion: every heavy candidate view has a live consumer in the same frame; the repeated
  geometry is multi-view rendering (two cascades, two local lights, a reflection, the G-buffer),
  not dead work. Removing a view changes the image. Remaining game-side lever: engine caches that
  skip static casters with identical output by design (the shipped spotlight cache is one).
  Live settings: `DistantShadowCacheEnable=1` (already on), `LocalLightSmartShadowCache=0`,
  `ShadowOcclusionCullingEnable=0`, `FrustumSilhouetteCullingEnable=0` (0–5% on Dec 10).
- **Smart cache gate (static, local eboot):** byte reads of `+0x645` are the per-frame copy
  (`0x72f87ea`/`0x72f87f0`) and consumers at `0x6e7671a`, `0x6e768e8`, `0x6e76a4a`, `0x6e76c18`,
  `0x6ff7a7f`, `0x6d1e64a` (scan: claude scratchpad dispscan.py). At `0x6e76710`:
  `smart = copy[+0x609] ? copy[+0x645] : 0` (copy at `[r14+0x1b50]`), stored to
  `[0xbbe9ce8]+1` and `[0xbbe9cf0]+0x8660`. So the smart cache needs the plain spotlight cache
  (forced on by the shipped patch). Readers of those two fields, i.e. what it changes, still open.
- **Smart cache measured, rejected:** `q28-smartcache1` (census build, patched, only
  `LocalLightSmartShadowCache=1` forced; live value 1, 13 patch writes, 0 criticals): 512×256 pass
  399.2 draws per 2000+ frame vs 415 (`q28-census2`) / 405.9 (`q28-reflect-scale1`); the G-buffer
  in the same frames differed by 15% (601 vs 705), so ~4% is scene variance. No saving worth a
  visual-equivalence proof; semantics trace stopped.
- **Q28 conclusion so far:** the heavy views are all consumed, the shipped patch already takes the
  measured game-side saving, and the remaining engine caches/culling give <= ~5%. The game-side
  draw count is close to its floor without changing the image; the cinematic gap has to come from
  the emulator side (0b: per-list translation + parallel recording, findings "0b design").
- **Extraction-time candidate, not the heavy-draw fix:** `TileManager::DetileImage` ends rendering
  and dispatches compute for a tiled upload. A PC sidecar with losslessly linearized immutable
  texture mips could bypass that work if keyed by original asset identity, format, mip layout and
  source fingerprint, validated byte-for-byte against the current detiler. Do not rewrite guest
  texture bytes in place: render targets, aliases, CPU-visible resources and streaming updates
  still depend on guest layout. This targets upload bursts, not steady cinematic draw count.

## Game-side facts (cloud answers Q1-Q26, corrected)

Static reads of eboot 1.00 (RVAs from image base 0) and Engine.Render.Core2.PlatformPs4.prx
(offsets from base 0). C = read in code, I = inferred. Where an answer was corrected later, only
the corrected fact is kept here, newest first. Each answer's full text, tests and "could not
confirm" list: `git show 13e45b96:native/CLOUD_ANSWERS.md`, search for the question number.

### RC2 submit and encoding (Q1-Q8)

- In the shipped config (Ps4DisplaySettings.Core2FrameSubmit = 0, dev+0x7d) slot 8 encodes
  nothing. Queue slot 91 (PRX 0x394b0, `encodeListInline(queue, threadIndex, dcb, list)`) encodes
  one list at a time on the job thread that records the G4GPU context, with its own encoder
  `[queue+0x10418][threadIndex]`. Parallel across job threads, no shared DCB, no lock. Eboot
  callers 0x5a53995, 0x5acee50, 0x5ae6755 (C).
- The DCB is the eboot's own G4GPU context DCB, inline: `dcb = [ctx+0x60070] + 0xe8`, stored at PRX
  0x394fd `mov [r13+0x900], rbx`. No INDIRECT_BUFFER or CALL (C).
- Skip point (Q3): inside slot 91. Keep `slot95(queue, list, 0, 0)` (0x119b0: op 41 before-states,
  op 2 fast-clear bits, op 43 fence counters, op 12 stats) and `fn_39d10(queue, list, &ctx)`
  (descriptor blocks into FrameData+0xf30/+0xf48). Skip fn_33000, the chunk loop
  `fn_2f640(enc+8, chunk)` and fn_3a290. The native side must make the GPU side effects itself:
  op 43 fence = EOP write of `fence->vtbl[0x28]()` to `[fence+0x58]`, op 53/54 query results.
  Finish reading the list before slot 91 returns (C).
- Op 31: one SET_SH_REG of `[[rec+3]+0x48]` into SGPR `[pipe+0x90]` (LS if `pipe+0x91 != 0xff`,
  else VS); the table is final in memory (C for op 29, I for op 31).
- After slot 91 the eboot reads no encoder state back: it calls render-context vslot 40 (state
  reset into the same DCB) and releases the list (C).
- No handler back-patches an earlier record. Every handler tail-jumps to the next (only End
  0x64060 returns), so "call original, then After" wrappers run in reverse order. fn_53830 reserves
  data blocks inside the DCB that later packets point at, and the encoder caches (+0x861,
  +0x988..+0x9b0, +0xa1c, +0xb28, +0xa28) skip packets they think were sent: don't mix native and
  PS4 per record inside one list. Ops 0/1 write no PM4. G4GPU's overflow callback 0x5bf8700 closes
  the 8 KB chunk and starts a new one with no chain packet; rewind only if `[dcb+0]` and `[dcb+8]`
  are unchanged since Before (C).

### Upload pages and the resource observer (Q11)

- PRX createDevice 0x45970 copies DeviceDesc+0xa8..+0xe7 over PRX globals 0x400108..0x400147, so
  an observer pointer written at load is lost. Install after createDevice (first queue slot 6, or
  the return of createProcessQueue 0x2b030), chain to the saved object (eboot default 0xa874e00,
  vtable 0xa664dc8), vtable of at least 4 slots (0 onCreate, 1 onDestroy, 2 return 0, 3 no-op).
  Or patch DeviceDesc+0xe0 before the eboot's store at 0x5a38281 (C).
- The crash at eboot 0x64ed23f is replay/state-stream job code reading a null list head; no link
  to RC2 found (I).
- Reaching the pages from slot 8's `this`: details in S5 below. Op 35/38 V#s cover one range of at
  most 0xfffc bytes, never a whole page (C).

### SharedVectorBuffer (Q11 follow-up, the 10:25 AM correction, Q13)

- Frostbite's SharedVectorBuffer, manager `[eboot+0xbbdac10]`: 712,000 float4 (count mgr+0xf0, base
  mgr+0x100, whole-buffer SRV view mgr+0xf8). Every CPU write goes through 0x5a16f10(mgr, id,
  nVec), which rotates each id over 4 pool blocks; `mgr+0x150` holds the per-id current offsets
  (C).
- One GPU writer: `hairUpdateHairAttachmentsGPU` in the strand-hair pass 0x21d6f20
  (0x21da5c8..0x21da70a), setUAV of mgr+0xf8 at 0x21da6b4, shader 0xb2efd530, writes each id's
  current block. Every other bind of mgr+0xf8 is an SRV (cloth 0x112d8d0, ComputeSkinning
  0x6d49230, hair 0x21dcbd0, G4 graphics 0x5acf940 / 0x5ad6bd0) (C). Likely async compute (I).
  So publish each reservation exactly once, at the first submit or doorbell after it, and route
  written binds in the range to the same device buffer (done in the native default path).
- Every mesh draw reads the id's previous block as well as the current one (offsets from
  0x5be7260 for G4, 0x5bc5820 for RC2); decals 0x12f1140 also read the previous block (C).

### GPU heaps and their CPU writers (Q12, Q17, Q19, Q20, review)

- Renderer init 0x72af9e0 builds three heaps (ctor 0x5bf2e70) in `[eboot+0xbbdaf08]`:
  +0x10 SystemShared 12 MB onion (khat2 0x10cf800000), +0x18 VideoShared 72 MB garlic
  (0x10d4000000), +0x20 VideoPrivate 32 MB garlic (0x10d2000000). Read the bases from the heap
  objects, not the khat2 addresses. 0x10f0000000 (256 MB) is the RC2 heap; 0x10e0000000 (256 MB)
  owner not traced (C).
- G4 draw contexts: owner `[eboot+0xbbea7f8]` (stored at 0x5a3b307), contexts
  `std::vector<ctx*>` at owner+0x800/+0x808, N+1 contexts of 0x730 bytes built by vf29 0x5acba30,
  the last also at `[eboot+0xb95ddc0]`. The vector is rebuilt when render settings change, so read
  it at every submit. Frame index `[ctx+0x230]` = frame % 3 (ctx vf5 0x5ace940, which also resets
  ring f) (C).
- Rings, stride 0x98 per frame in flight: InstanceBuffer ctx+0x2d0 + f*0x98 (0x40000-byte pages),
  InlineVertexBuffer ctx+0x498 + f*0x98 (0x8000-byte pages). Ring +0x00 current page resource,
  +0x08 u32 cursor, +0x0c u32 page capacity, +0x18 CPU base of the current page, +0x20 page index,
  +0x28 page vector (0x58-byte entries: +0 resource, +8 CPU ptr). Overflow 0x5ace000 moves to the
  next page and does not save the old page's final cursor (C).
- Rings are graphics-only: async compute never reads them, they are never GPU-written, the CPU
  only writes them. On a vf29 rebuild the old rings are released at once with no fence in this
  layer, so keep each snapshot and its host buffer until that graphics submit retires (Q20, C).
- vf43 0x5c01070 (corrected by the review): desc+0x1c picks the heap. Bit 2 set = per-thread RC2
  upload page (`[dev+0x3b70]` records); bits 0-1 set = the lock-free linear allocator 0x642ff70
  on `[[eboot+0xbbea800]+0x38]`, in VideoShared. Slot 64 (drawUP, writer PC 0x5c070f2) passes 1,
  so every post-FX full-screen quad through 0x5a950d0 -> slot 64 (CrossFadeDraw grab, ConvertTo/
  FromPq, post-FX grabs, FXAA, OffscreenFinal) reads CPU-written VideoShared bytes that the ring
  publish does not cover (C).
- Crowd pose loop 0x65d8930 (store PCs 0x65d91db/e1/e8, the 413k-fault writer): 3x4 bone
  matrices into one of 4 rotating CPU-mapped G4 buffers ("poseBuffer", VideoShared, bind 8).
  Map = G4 device vf50 0x5c01790, unmap = vf51 0x5c017a0 (clean prologue; device
  `[eboot+0xbcb6a70]`, vtable 0xa4b0b38); map records in dev+0x3f78 (+8 CPU ptr, +0x10 size,
  +0x30 buffer). Bytes per frame = `u16[obj+0xd1f8] * u32[obj+0xd1e8] * 48`. The render side
  copies the newest copy into the GPU-only `[obj+0xd0d8]` (VideoPrivate) with context slot 33
  0x5c03ec0. GPU never writes the pose buffers. Publish at vf51 (C, I for the publish).
- The pose data has three blocks (Q24): pooled history (obj+0xcf28, filled every call), static
  anims (obj+0xd048, only while d204 != d205, PCs 0x65d9e4e..0x65d9ef6) and transitions
  (obj+0xcfb8, every call while d1fa != 0, PCs 0x65da79d..0x65da851), all copied into
  `[obj+0xd0d8]` (C).
- Smaller VideoShared writers: 0x5bf9abe / 0x5bf9cc2 are completion labels (CPU writes 0, then the
  GPU writes 0xcafebabe; never publish the CPU copy over them; the native backend has to do the
  label write); 0x5c0ec82 is updateSubBuffer staging (slot 37); PCs 0x809ac9d1-0x809aca97 are
  libc.prx memcpy at base 0x80990000 (Fios2 loads first) (C). Labels and staging come from the same
  0xbbea800 linear allocator.
- Persistent CPU-written buffers in place, not in rings (I where not traced): crowd transform /
  animation / variation buffers (crowd setup 0x6671c10; GPU writes the indirection buffer and
  indirect args), Scaleform MeshCache VB / VertBuffer / UniformBuffer, the decal ring, GPU
  particles (GPU-simulated). Static after init: shader microcode, TextureStreamingPool,
  MeshStreamingPool, SwarmTextureArrayPool.
- Bucket 0x1219000000: OpenCode's 0x300000 mappings at 0x1219800000 / 0x1219c00000 look like upload
  pages; the 0x1fc000 chunks are something else (not identified). Bucket 0x5000000 is likely eboot
  code first-touch faults (I); 0x2a11000000 is unresolved (review).

### Transient textures and image memory (Q14, image memory plan, Q26)

- Ps4TransientTexturePool: renderer init reserves 1 GB at 0x72b23c3 (base in pool+0xa8, khat2
  0x1100000000). Allocation G4GPU vf37 0x5c2a440 / vf38 0x5c2abf0 -> best fit 0x5c298f0, growing by
  MapDirectMemory2. The pool is reset and regrown on scene changes, so the same target moves.
  Setting Ps4TransientTexturePoolEnable (0x935543e). Common sizes 0x870000 (1080p 32 bpp, 47x),
  0x10e0000 (1080p 64 bpp), 0xb70000, 0x240000 (half-res) (C for the code and log, I for formats).
- A transient may survive frames: the crossfade grab is held for 3 frames (CrossFadeDraw counter
  `[r13+0x248] = 3` at 0x170972e, C). This corrects Q14's "transients never survive a frame".
- Why every new image is a dedicated allocation today: `UniqueImage::Create` uses vmaCreateImage
  with no pool; VMA follows the driver's prefersDedicatedAllocation unless the pool has an explicit
  block size (vk_mem_alloc.h:13545); every non-block image gets attachment usage (image.cpp:27) (C).
- Black screen with the VMA pool, most likely cause (H1, I, strong): pooled memory is not zeroed and
  some paths read new images before writing them: RefreshImage returns for MSAA
  (texture_cache.cpp:3106), the upload drops stencil (:3169), missed CMASK/HTILE clears
  (vk_rasterizer.cpp:3371/3422), SetBackingSamples with copy_backing = false. Dedicated memory comes
  back zeroed on Windows. Other causes ranked lower: H2 GC counting empty pool blocks as used
  (texture_cache.cpp:3414), H3 a fixed 1 GiB pool chosen from the first image, H4 a pooled range
  reused before the GPU is done with it.
- The plan that follows from this is kept whole at the end of this subsection.
- TextureStreamingPool (Q26): `mgr = [eboot+0xbbdaed8]`, settings `[mgr+0xfcf68]` (+0x48 PoolSize
  KiB, +0xb0 UseSweepablePool, +0xb2 SweepableUseVirtualPool). Pool entries are 0x50-byte entries in
  [mgr+0xfcf78, mgr+0xfcf80) keyed by the u32 at eboot+0xb932668; entry+8 = pool object. Contiguous
  backing at pool+0x10888: range `[*(obj+0x48), +*(obj+0x10))`. Sweepable backing at pool+0x10870:
  pages [obj+0xb8, obj+0xc0) of 0x48 bytes, GPU address at entry+0x20, allocate hook 0x5bf45d0.
  Which backing is used comes from data (C).
- Completion point (I, ~60%): Rc2Ps4Texture (vtable 0xa4b11e8) slot 12 0x5c1d440 = swap-in (contents
  final on return, upload `[rdi+0x1c0]` once); slot 14 0x5c1d5a0 = relocate (a move, not a new
  upload). The RC2 create is not a safe upload point for streamed textures.

#### Image pools as built (4.1, 4.2, 4.5; 2026-12-16, default)

- One-block VMA pools per (class, memory type): attachment 128 MiB, other 64 MiB, images up to a
  quarter block; VMA locks a pool while it grows, so a thread creates whole one-block pools and
  keeps one empty per bucket (none over the heap budget). Fullest block first. Larger images and
  requiresDedicatedAllocation images keep vmaCreateImage.
- Pooled images and SetBackingSamples backings are zeroed at their first GetBarriers in the upload
  command buffer (submitted ahead of the main buffers); block-compressed ones by copy from a zero
  buffer; full-image colour uploads skip it. No black screen in 9 matches.
- GC subtracts free pool bytes from heap usage.
- Results: image allocations over 4 ms 3-8 -> 0 per match; first 20 s p99 30.0 -> 26.1, 2000+
  draw p99 27.0 -> 23.4 (TASK_QUEUE A1). Half-block cap with first-fit left 243-661 images per
  match without room and went over budget sooner; do not return to it.

#### Image memory plan (cloud, 2026-12-16 2:45 AM, current; numbering kept: 4.x, 5)

**4.1 Pools by class (C for the VMA behaviour, I for the sizes).**

| class | which images | memory |
|---|---|---|
| Streamed textures | block-compressed or sampled-only textures whose guest range is in the TextureStreamingPool (section 4.6) | VMA pool, explicit 64 MiB blocks, min 0, max unlimited |
| Transient targets | guest range in the Ps4TransientTexturePool (base at [pool+0xa8], khat2 0x1100000000, Q14) | description-keyed image pool on a VMA pool with explicit 128 MiB blocks (4.4) |
| Large or persistent | above half a block (4K targets, 66 MB RGBA16F at 4K), swapchain-sized DLAA input/output, anything created before the first match | default VMA path, dedicated where the driver asks |

- Pick each pool by the image's own `memoryTypeBits` (`vmaFindMemoryTypeIndexForImageInfo` per
  create info, cached by usage+format class), one VmaPool per (class, memory type). Never take it
  from the first image.
- Set block size explicitly, so no image in these classes is dedicated (vk_mem_alloc.h:13545).
- Grow ahead, off the bind thread. VMA keeps one empty block per pool after a free and deletes a
  second one (vk_mem_alloc.h:11644-11653, C). So when a pool's free space drops under one block,
  a background thread allocates a block-sized dummy from that pool (`vmaAllocateMemory` with
  `.pool` set). That forces a new block, which the thread then frees at once, and VMA keeps it as
  the spare. vkAllocateMemory then runs on that thread, not on the bind thread.
- Keep `WITHIN_BUDGET` on the pools. If a pool cannot grow inside the budget, the class falls back
  to the next memory type (the same rule the buffer arena uses), not to an assert.
- Destroy on the reaper thread as today (`vmaDestroyImage` there is a suballocation free, a few
  microseconds).

**4.2 Every pooled image starts defined (the H1 fix, needed for correctness, not a switch).**
At creation, record what the image's first use will not overwrite, in the same command buffer
before the first transition:
- colour targets, storage images and MSAA images: `vkCmdClearColorImage` to 0;
- depth and depth-stencil: `vkCmdClearDepthStencilImage` to depth 0.0, stencil 0;
- a new backing from `SetBackingSamples` with `copy_backing = false`: the same clear;
- mips or layers the first upload skips (`first_level` > 0 in `RefreshImage`): clear those.

Textures that `RefreshImage` uploads in full (all levels, all layers, colour only) need no clear.
That is the streamed class, so the clears land on targets, which are few and pooled. Batch the
clears of a frame's new images into one barrier. This matches what zeroed dedicated memory gives
today, and what the game sees on PS4 (I: zeroed direct memory is not confirmed here). Separately,
find and fix each missed CMASK/HTILE clear from the H1 test. The zero clear keeps them harmless;
it does not make them right.

**4.3 Reuse and lifetime.**
- Keep the GPU-tick deferral in `DeleteImage`. Before a freed range is handed out again, check
  that the tick covers the last *submitted* use (H4 test).
- With suballocation, a free and a new allocation cost microseconds. Then the 128 MB recycle list
  (image.cpp:120) only saves vkCreateImage. Measure, then remove it for the pooled classes.
  The transient class replaces it (4.4).

**4.4 Transient targets: description-keyed images, and when real aliasing is allowed.**
- As in the Q14 answer: a free list of VkImages per key (width, height, format, mips, layers,
  samples, usage). A new descriptor pointing into the transient range takes a free image of that
  key and binds it as (guest address → image). It is released when another key claims an
  overlapping guest range, or at the pool reset (the remap of the pool base seen in khat2). Steady
  state then creates no images.
- Real Vulkan memory aliasing (two VkImages on one allocation, `VMA_ALLOCATION_CREATE_CAN_ALIAS_BIT`
  + `vmaCreateAliasingImage2`) only under all three of these rules:
  1. The game itself places the two at overlapping guest ranges, so they are never live together.
  2. The incoming image is fully cleared or fully written before any read. Vulkan gives no defined
     contents across aliased optimal-tiled images with different create info.
  3. A barrier separates them. Source: the outgoing image's last stages and accesses. Destination:
     the incoming image's first stage, with `oldLayout = UNDEFINED`. Plus, by 4.2, the clear.
- Never alias the D32S8 / R32F pair at one address (docs/4K_PRO_MODE.md: ~130,000 recreations in
  4 minutes). The game reads one as the other, and `DepthToColorCopy` (cb58e9d0) does that copy
  explicitly. Keep that pair on `ParkAlias` / `ReviveParkedAlias`.
- Pre-create at match load the keys seen in a full match (about ten keys, Q14 table), so the
  opening frames make no transient images.

**4.5 GC and budget.**
- Feed the GC the memory actually in use: driver `heapUsage` minus the free bytes inside pool
  blocks (`vmaCalculatePoolStatistics`: blockBytes - allocationBytes). This fixes H2.
- Block release is VMA's: it keeps one empty block per pool and frees any second one, or any
  empty block once over budget (vk_mem_alloc.h:11644-11653, C). With the grow-ahead thread that
  is enough hysteresis. If the opening still frees and regrows, create the pools with
  `minBlockCount` set from the last match's peak, read at load.
- Keep the 2 GB VMA heap headroom (77f3ea42). Pool blocks count inside it like any VMA block.

**4.6 Page faults and the buffer cache: streamed textures read once, not watched.**
- eboot 0x704b920 is the only user of the "TextureStreamingPool" string (0x93511b1, lea at
  0x704bac9, C). Q12 lists it with MeshStreamingPool as filled by streaming, not per draw (I).
- Today a streamed texture costs: page protection on its guest range → guest writes fault
  (OpenCode: 115k faults in 10 s at guest 0x809acb5e, a memcpy/memset) → invalidate → `RefreshImage`
  reads guest memory (`CopySparseMemory` memcpy, the 161k faults on GpuBind) → protect again
  (page-watcher Protect, 176 samples). For a texture the CPU fills once, every step after the fill
  is overhead.
- Native path: read the TextureStreamingPool base and size from its object (trace 0x704b920 for
  the field, as done for the transient pool's +0xa8). Then for images in that range:
  1. Do not install write watches.
  2. Upload when the streamer finishes a texture or mip: the Stage 2 observer's onCreate for the
     texture resource, or the streamer's completion callback (to find; nothing named yet).
  3. Run the upload on the copy helpers. The bind thread records only the copy and the barrier.
- Transient range: never protect, never read back (Q14 4.1). Its contents never come from the
  CPU.
- Net effect in the first 20 s (I): no dedicated allocations, no protect/fault cycle for
  streamed pages, and the 3.5 MB/frame of refresh copies moves off the bind thread.

**5. Order and tests**

1. H1 test (zero-fill on the pool build, NaN fill on the current build). One CPU vs CPU match
   each; screenshot at faceoff. This decides the rule in 4.2.
2. Classes, pools and grow-ahead (4.1, 4.2, 4.5). A/B on the newest branch: opening 20 s
   slow-frame count, `vma_image_create_ns`, dedicated count (`NHLPORT_IMAGE_ALLOCATION_STATS=1`),
   VRAM peak, visual check at opening, faceoff and the first replay. The A/B switch is for the
   test only and goes once it passes.
3. Transient key pool and pre-create (4.4).
4. Streamed textures without watches (4.6), after the pool base and the completion point are
   traced.

**Assumptions to check (image memory plan)**

These go beyond, or differ from, what OpenCode stated:

1. **The pool attempt's details.** Its code is not in the repo. I assumed one pool, one memory
   type taken from the first image, and min = max = 4 blocks. If it fell back to the default
   path when full, H3 drops out.
2. **The black screen was a NaN or garbage image, not a stall.** "Game responsive" fits both.
   A frame capture or one image dump at the black screen settles it (`dumpimage`).
3. **NVIDIA dedicated allocations come back zeroed.** Windows usually zeroes new video memory, but
   the driver does not promise it. The NaN-fill test in section 5 checks whether rendering depends
   on it.
4. **NVIDIA asks for dedicated memory because of the attachment usage bits.** Inferred from the
   48 dedicated samples. Log `prefersDedicatedAllocation` per class to confirm.
5. **Budget figures for H2.** The ~7.3 GB budget, and so pressure ~2.6 GB / critical ~5.1 GB, are
   my arithmetic. Log the computed thresholds at start-up.
6. **Recorder ordering (H4).** I read `DrainReason::Submit` as covering every recorded draw before
   the tick advances. Not proven for the native path's stream.
7. **TextureStreamingPool holds the textures that stream in the first 20 s.** Only the string
   reference at 0x704b920 is read (C). The base, size and completion point are not traced yet.
   The same goes for whether the 3.5 MB/frame refresh is all streamed textures (vs transient or
   per-frame CPU writes).
8. **The 115k guest-code faults at 0x809acb5e are writes into watched texture pages.** Your note
   says guest memcpy/memset, but not which ranges. Bucket them by the TextureStreamingPool range
   once it is known.
9. **PS4 direct memory starts zeroed.** This is what "start defined at 0" in 4.2 matches. If the
   game relies on other contents, the clear value changes, not the rule.
10. **Block sizes (64/128 MiB) and the half-block cutoff for dedicated** are starting values, not
    measured.

### G4 draw slots 64-66 (Q15)

- No slot writes INDEX_BASE or INDEX_BUFFER_SIZE (slot 71 does); slot 66 uses DRAW_INDEX_2.
  Shared writers: setPrimitiveType 0x74d4cf0 (3 dw), INDEX_TYPE 0x74d5590 (2), NUM_INSTANCES
  0x74d56b0 (2), DrawIndexAuto 0x74d4da0 (7), DrawIndex 0x74d4e80 (10). Fixed dwords: 64 and 65 =
  10 (14 instanced), 66 = 15 (19), plus the draw flush 0x5c0bd50 and LCUE commit 0x7c89f00 (C).
- Slot 64 0x5c06f90: desc +0x10 prim, +0x14 vertexCount, +0x18 instances, +0x20 CPU vertices
  (copied into vf43 memory, see above). Slot 65 0x5c07510: VB at `[vb+0xb0]` + offset, no copy.
  Slot 66 0x5c078f0: indexCount from primType (jump table 0x8f7be44; point lists give 0), index
  type 16-bit when `ib->vf 0x78() == 0x21`, address `[ib+0xb0] + startIndex * size` (C).
- All three stamp the bound RT/depth (0x5c0c1e0) and VB/IB objects with the frame counter
  `[[0xbb001a8]+0x70c]` afterwards (C).

### Per-object bind state (Q16, rejected build, follow-ups)

- Fixed per object across frames: the RC2 pipeline object, raster/depth/blend state, attachment
  formats, and the 32-byte words that op 36 handles point at (the view objects' own T#/V# bytes).
  Changing every frame: op 36 handles themselves and op 35 upload-page addresses (C, I for sizes).
- The whole-draw cache built from this design was rejected (section "Per-draw bind cache" above).
  Follow-ups from the cloud (Q19 part 6), in order: profile the slow path into user-data walk,
  flatbuf build and guest buffer resolve; if resolve dominates, memoize guest address to host
  buffer per frame; if the walk dominates, cache the walk per shader; go back to whole-draw caching
  only if a hit can skip all three (for example using the frame stamp `[res+0xa8]`).

### Post-FX, colour grading and UI passes (Q18, Q21-Q23, review)

- Marker names never reach the command stream: G4 slots 45 (beginEvent 0x5c05290) and 48
  (beginDrawEvent 0x5c052c0) are `ret`. Log the name (`rsi`) at a native G4 slot, or the game's
  shader id at setCS vf 0x380 (`esi`) next to your own hash (C).
- colorCorrection (UpdateColorGrading 0x702d950, once per view with post FX from 0x70005fb,
  execute 0x702e620): ColorCubeInterpolateCS 0xbeb86cdc writes a 33^3 frame-graph transient as
  UAV u0 (dispatch (n/33, n/3, n), (1,11,33) for n = 33), then ColorCubeResample 0x90f1329a (our
  hash 0x97428c32) samples it (t0, sampler from 0xb9325b8) and writes the persistent 32^3 cube
  (dispatch (1,16,32)). No branch between the two. It runs when a hash of the grading inputs
  changes (weights move during blends) or ColorGradingForceUpdateAlways (+0x255) is set (C).
  Needs a UAV -> SRV barrier on the 33^3 between the dispatches, and a cross-queue wait for the
  cube's readers when ColorGradingUseAsyncCompute (GlobalPostProcessSettings+0x259, object at
  eboot+0xba09358) is on. The reader of the 32^3 cube was not traced.
- The 33^3 is written by image stores, so a log of guest-memory writes never shows it; the
  0x3f48-byte storage-buffer write by 0x2c569595 is a later transient at the same address (I).
  The 0x38400 size matches a 4-byte 33^3 in 1D-thick tiling (40 x 40 x 36 x 4).
- HdrToSdr (setup 0x171ebc0, execute 0x171f740, shader 0x58538187): PS t0 = scene colour, t1 =
  a separate persistent 32^3 LUT at `[state+0x50]` (created by device vf26, format 0x1a),
  written by GenerateMergePlanesLut 0xb034f3bc (one UAV, no SRV, also dispatch (1,16,32)) only
  when DisplayMappingSdrPeakLuma changes. `[dev+0x71c]` is 0 (device ctor), so that LUT is
  regenerated almost never (C). Two Resample outputs (0x10d2f5ac00, 0x10d2eb0000) fit two views
  with post FX (I).
- CrossFadeDraw: grab size from `[r13+0x240]/[r13+0x244]`, alpha forced to 1.0 for 3 frames (C).
  Goal transitions in the eboot are a 3D wipe of model pieces (NhlWipe,
  TransitionWipeColors_Full_Black), a logo fly-in, the crossfade and a fade to colour; there is no
  pixelate, mosaic or noise-band effect anywhere in the strings (C).
- Sprite DOF chain (SpriteDofDetect -> ComputeEnergy -> SortForegroungBokehs -> SpriteDofSplat by
  drawIndirect -> SpriteDofCombine) runs in DOF close-ups and may run on async compute
  (SpriteDofUseAsyncCompute +0x263). Sprite DOF, colorCorrection, HdrToSdr, GenerateHdrToSdrLut and
  CrossFadeDraw are not in PASSES.md, so the native G4 path was never checked against their
  bindings (C).
- Scaleform goal UI draws on RC2 upload pages for its direct calls (C); whether its buffers are
  VideoShared G4 buffers is not settled.

### Crowd props (Q24)

- Crowd props are crowd parts posed from the same pose data: Thunderstick part type (per-arena
  Arena_ThunderstickColor / Arena_ThunderstickEnabled), towels, phones, signs, foam fingers;
  created arenas have ArenaEffectsCrowdWandColor and intro light/prop options. Intro events
  StartCrowdIntro / EndCrowdIntro. The Vegas intro sticks are designed glow sticks (Khat,
  2026-12-15), not a bug.

### Native IR planner drains (Q25)

- CE DumpConstRam / WriteConstRam cannot happen: every submit wrapper passes NULL ccb pointers
  (eboot 0x74db720, 0x74db730; RC2 0x59880, 0x59890) and the RC2 code has no CE packets (C).
- RC2 GPU and DMA writers (copies, ClearUav, ClearCounter, UAV counters, queries, fences) only write
  game resources, GDS or the query heap, never an upload page, a descriptor heap page or shader
  code (C). The IR has no predication op, so query results never change a planned draw.
- Descriptor tables (op 36 heap pages, encoder+0x958) and op 35 constants are CPU-written at encode
  time; resource objects live in CPU heap memory (C).
- The one mid-frame CPU rewrite of descriptor words is texture move: RC2 resource vtable slot 21
  (texture 0x3e920, buffer 0x44ae0), called from Rc2Ps4Texture slot 14 0x5c1d5a0. It does not call
  the Stage 2 observer. Hook it if the planner caches resolved descriptors across lists (C/I).
- Rule: drain before planning a list only when a queued write overlaps RC2 upload pages, descriptor
  heap pages or shader code ranges; count the overlap hits per frame (I: expected ~0 drains).

### Contradictions still open (from the 6:20 PM review)

| Topic | Where it stands |
|---|---|
| Goal black strips | Q18 said corruption (tile shapes), Q22 said a designed wipe (growth pattern). Decide with a native-off A/B of the same goal. |
| Close-up band | Q13 (skinned crowd reads an unpublished SVB block) and Q18 (sprite DOF chain) both open; it has not reproduced since sv-default-smoke shot 3. |
| Scaleform buffers | Upload pages (Q21) vs VideoShared G4 buffers (Q17); not traced. |
| Crossfade opaque frames | Both exist: 4 = presentation tuning gCrossFadeOpaqueFrames, 3 = the CrossFadeDraw counter. |

## False-colour flash (was native/FLASH_INVESTIGATION.md, 2026-12-15)

Symptom: for 2-5 frames the whole 3D frame turns cyan/magenta with alternating horizontal lines;
skaters stay recognisable, the score HUD is normal (HUD is drawn after HdrToSdr).

Captures (60 Hz CPU-vs-CPU, consecutive-frame window capture, scan-ice.py noise score):

| Run | Build | Tracing | Minutes on ice | Flashes |
|---|---|---|---|---|
| ice-visual-base1 | clean main 4630822a0 | none | 3 | 1 (capture 3862-3865) |
| ice-visual-tracked1 | same, SharedVectorBuffer legacy path | none | 3 | 1 (5933-5934) |
| ice-visual-life3 | pass/lifetime trace | light | 5 | 2 (4400, 4812) |
| ice-visual-life4 | + LUT wall clock, flags | light | 5 | 1 (4765-4769) |
| ice-visual-life5 | + W/V/D/X/R hooks | heavy | 7 | 0 |
| ice-visual-life6 | + volume bind log | heavy | 7 | 0 |
| ice-visual-life7/8 | volume/R only | medium | 10 | 0 |
| ice-visual-off1/2 | same binary, tracing off | none | 10 | 0 |
| ice-visual-clean1/2 | clean main rebuilt | none | 10 | 0 |

Five flashes in all. It stopped reproducing from about 17:40 on every build, including clean main.
Config, frozen user snapshot and pipeline cache were the same, no pipeline compiled near a flash,
and image churn was similar. No flash frame was ever traced at the detailed (W/V/D/X/R, volume
bind) level, so "the trigger is outside the code" is not established: a cross-queue race that only
shows under some GPU load fits the same table. Capture itself adds no waits (the trace patch only
writes CPU-side log lines). Unconfirmed trigger candidates: VRAM budget at startup (GC thresholds
are computed once from it), other GPU load, GPU clocks and power state, the driver's own shader
cache.

What the traces established:
- The colorCorrection pair (Interpolate (1,11,33) then Resample (1,16,32), "Post-FX" facts above)
  runs on async compute queue 1, ~3,600 times in 5 minutes. Interpolate reads 1..16 grading LUTs
  (persistent, e.g. 0x10d4670000 / 0x10d4707800) and writes the transient 33^3 A2B10G10R10 at
  0x1100000000 (tile 19, 0x38400 bytes) as a storage image; Resample writes the 32^3.
- 0x1100000000 also holds a 1920x1080 D32S8, R8, B10G11R11 mips and the 0x3f48-byte storage buffer
  of 0x2c569595 in the same frame.
- Normal cycle in every one of ~7,000 traced builds: `Bt src 0x40 -> Bs dst 0x4c -> R (refresh
  from buffer, overwritten by the dispatch) -> Bt dst 0x48 -> L`. Nothing ran between the two
  dispatches.
- In life4 the flash lines up with the LUT build pair at GPU frames 9593/9594 and the next pair
  (9602/9603) ends it: consistent with a bad build, not proof.
- Ruled out: eviction or re-registration of the cube, LUT or 33^3 images in the windows around
  the life3/life4 flashes (GPU frames 9560-9610, 10170-10225, 10690-10745), and camera cuts (the 70
  captures before each flash are continuous broadcast play).
- Ways the volume can be wrong in the emulated path (code audit, not observed): a buffer
  descriptor at the volume base marks it GpuDirty and the next sampled bind re-detiles 0x38400
  bytes from a buffer that never held its data; an alias free/recreate between the two dispatches;
  GC eviction of a GpuModified image that is also Dirty; the R refresh copy landing after
  Interpolate if it is recorded in another command buffer or queue.

Still open, in the order to check (cloud 7:30 PM note):
1. Whether HdrToSdr's t1 is the Resample output at all: the 'L'/'Q' tags key on group counts
   (1,16,32) only, which GenerateMergePlanesLut shares. Next trace adds the shader hash to every
   (1,16,32) line and HdrToSdr's PS t0/t1 bases. If t1 is the Resample address, two guest 32^3
   images may resolve to one host image.
2. Cross-queue sync for the cube: log a sequence number for Resample on queue 1 and for the first
   graphics draw that binds the cube; A/B a full wait after Resample; or write 0 to
   GlobalPostProcessSettings+0x259 at run time so grading runs on graphics.
3. Which command buffer and queue the R refresh copy goes into; try skipping the refresh for a
   storage-bound image with no CPU write since its last GPU write.
4. Life3 boot also creates a 32x32 B10G11R11 image at 0x10d2ed0000 next to the 32^3 at 0x10d2eb0000;
   one of them may be HdrToSdr's LUT.

Reapplying the trace: `git apply native/FLASH_TRACE_DIAG.patch`, run with
`NHLPORT_IMAGE_LIFETIME=1`; scripts scan-ice.py / flash-ice.py / pq-gap.py are scratch on the
laptop. Log: user/log/scene_passes.log.

Not a bug (closed): the pregame crowd's dots of light and ~2 s of white/blue sticks (life7 captures
55-176) are the intro's designed party glow sticks, as Khat confirmed. The Q24 transition-pose lead
is dropped.

## Stage 2 reference: RC2 resource objects, views, constants and the bind plan

Was native/STAGE2_RESOURCES.md (moved here unchanged except for numbering, 2026-12-16).
Later facts that update it: the Q16 and Q25 answers above, and the rejected per-draw cache.

Static analysis of Engine.Render.Core2.PlatformPs4.prx (offsets from base 0) and the NHL 24 1.00
eboot. **C** = read in code, **I** = inferred. Cross-references (DRAW_COMMANDS.md, STAGE3_LAYOUTS.md,
SLOT_NAMES.md, NATIVE_MODULE_DESIGN.md, HOOK_PLAN.md) are cloud analysis files in the project
folder nhl24-zero-emu, not in this repo. Fork state checked when written: branch
claude/project-thread-2isqiy at 98ad464. Sections are numbered S0-S8; code comments cite them.

### S0. The result in five lines

1. Every view the game binds (RTV, DSV, T# SRV/UAV, V# CBV/SRV/UAV, VBV) is a **small heap object
   owned by its resource**, and the PRX already keeps a **view pointer → resource map** ("SHM",
   queue+0x10390). The eboot reads that same map (queue slot 78). So every pointer in a draw
   record can be turned into its RC2 resource without any guest-address lookup. (C)
2. The PRX has a **global resource observer** pointer at PRX data **+0x400140**: slot 0
   `onCreate(resource, name)` runs on every committed/mapped/placed resource creation (upload pages
   included), slot 1 `onDestroy(resource)` on every release. **It is DeviceDesc+0xe0**, copied in by
   createDevice 0x45970, and the eboot defaults it to a no-op object (eboot 0xa874e00). So it must be
   installed **after** createDevice and chain to the saved object (S6.1; Q11 in the game-side facts above).
   (C; updated 2026-12-14 after the live test.)
3. Textures keep their 32-byte T# at **res+0xf8** and GPU address at **+0x120**; buffers keep
   CPU = GPU pointer at **+0xf8**, GPU address **+0x108**, size **+0x0c**; depth targets keep their
   0x34-byte DB register block at **+0xf8**. Dimension byte **+0x20** (1 = buffer). (C)
4. Op 35/38 constants live in "Rc2::UploadBufferPage" buffers that the CPU writes before execute and
   that are recycled 3 frames later. A memcpy into a native ring at queue slot 8 is always safe, and
   those pages never need memory protection. (C)
5. Bind plan: a native resource table filled by the observer, a per-view-pointer cache of
   VkImageView / buffer ranges, op 36 tables resolved through the list's own chunk chain of view
   pointers, and the ring for op 35. That removes texture lookup (18%), ObtainBuffer (17%) and
   SynchronizeMemory re-protect (11%) from the gameplay bind path. (I for the savings.)

---

### S1. Resource objects

All four resource kinds are built by ResourceBuilder slot 5 `createResource` 0x3b120 from a
0x48-byte ResourceDesc that is copied into the object at +8 (C).

| Kind | vtable | init | release (slot 38) | dtors (24/25) |
|---|---|---|---|---|
| Buffer | 0x201860 | 0x438c0 (slot 37) | 0x3ef10 | 0x44e30 / 0x44ee0 |
| Texture | 0x201a10 | 0x3d080 | 0x3ef10 (shared) | |
| DepthTarget | 0x201bc0 | (0x40570 DSV) | | |
| RenderTarget | 0x201d70 | (0x3d4e0 RTV) | | |

#### S1.1 ResourceDesc (0x48 bytes, at desc+0 = object+8)

| desc | obj | Field | Conf |
|---|---|---|---|
| +0 | +0x08 | u32 0x48 (struct size) | C |
| +4 | +0x0c | u32 width, or byte size for buffers | C |
| +8 | +0x10 | u32 height | C |
| +0xc | +0x14 | u16 depth or array size | C |
| +0xe | +0x16 | u16 mip count (view mip ranges are checked against it) | C |
| +0x10 | +0x18 | u16 stride / element size | C |
| +0x14 | +0x1c | u16 bind flags (below) | C |
| +0x16 | +0x1e | u8 DXGI-style format (0x39 R16_UINT, 0x2a R32_UINT seen) | C |
| +0x17 | +0x1f | u8 heap / CPU-access kind (1 = upload pages) | C/I |
| +0x18 | +0x20 | u8 dimension: 1 buffer, 2..5 texture kinds (3/5 = 3D or cube, I) | C |
| +0x1a / +0x1c | | flags: 0x8000 local CB/VB/IB; 0x80000000 at +0x1a on upload pages | C |
| +0x28 | +0x30 | 16-byte optimized clear value (BeginRenderPass compares clears to it) | C |
| +0x38 | +0x40 | float 1.0 | C |
| +0x3c | +0x44 | alignment (0x100 for upload pages) | C |
| +0x40 | +0x48 | `const char*` name | C |

Bind flags (from the init code, which wins over SLOT_NAMES.md's guess): 1 VBV, 2 CBV, 4 IBV,
8 SRV, 0x10 RTV, 0x20 DSV, 0x40 indirect args / raw (I), 0x80 UAV; 0x300 forces SRV.

#### S1.2 Common header

| Offset | Field | Conf |
|---|---|---|
| +0x24 | u16 allowed view mask | C |
| +0x26 | u16 views-created mask | C |
| +0x29 | u8 array size | C |
| +0x88 | refcount | C |
| +0xa0 / +0xa8 | per-resource view hash table: buckets, bucket count. Lookup 0x3da20 (hash 0x3dd70, compare 0x3e350, insert 0x3de80). Entry +0x20 = view object | C |
| +0xd0 | ResourceBuilder / device (its +0x2f0 is the allocator for view objects) | C |
| +0xd8 | owning process queue (its +0x10390 is the SHM view registry) | C |

#### S1.3 Buffer (vtable 0x201860)

| Offset | Field | Conf |
|---|---|---|
| +0x50 | 16-byte CBV V# (built by 0x50500) | C |
| +0x70 | default VBV V# (16 bytes, +0x7c zeroed) or packed IBV | C |
| +0xc8 | default UAV view pointer | C |
| +0xf8 | CPU pointer = GPU pointer (guest VA) | C |
| +0x108 | GPU address | C |
| +0x110 / +0x114 / +0x118 | Gnm resource-register handles | C |

Vtable slots that touch memory (C): 39/41 `getAllocationInfo` 0x45080 returns
{gpu +0x108, size, size × mips}; 42 0x450b0 is the array form; **44 `write` 0x45100 = memcpy into
[+0xf8], clamped to the size**; **45 `map` 0x45120 returns [+0xf8] and the size**; 21 0x44ae0 =
rebind (re-registers views through 0x27db0).

#### S1.4 Texture (vtable 0x201a10) and render target (0x201d70)

| Offset | Field | Conf |
|---|---|---|
| +0x70 | default RTV view pointer (when bind flag 0x10) | C |
| +0xc8 | default UAV view pointer (flag 0x80) | C |
| +0xf8 | **32-byte T#** (dword3 at +0x104 holds the type; RTV code tests it against 0xe0000000) | C |
| +0x118 | allocation | C |
| +0x120 | GPU address (what fork_backend.cpp reads today) | C (fork) |
| +0x128 / +0x12c / +0x130 | Gnm register handles | C |
| +0x134..+0x148 | u32 dimension and format fields read by slots 26–33 | C |

Texture move 0x3e920 changes the backing and re-registers every view (it calls 0x27db0). The
observer is **not** called on a move (C: no 0x400140 load in 0x3e920).

#### S1.5 Depth target (vtable 0x201bc0)

| Offset | Field | Conf |
|---|---|---|
| +0xf8 | 0x34-byte DB register block (DSV creation copies +0xf8..+0x12c verbatim) | C |
| +0x140 / +0x144 / +0x148 | Gnm register handles | C |

#### S1.6 Heaps and placed resources

createHeap (queue slot 20, 0xbd30) builds a 0x60-byte heap: vtables 0x201800/0x201838, +0x18 size
(default 0x10000), +0x20 type (1/2/3 → allocators builder+0x300/+0x2f8/+0x2f0), +0x28 name,
+0x40 device, +0x48 queue, +0x50 allocator, **+0x58 GPU base** (C). Placed variants (queue slots
22–28) put the resource at heap+0x58 + offset. ResourceBuilder slot 4 0x3ad40 makes local
CB/VB/IB/buffer views over a heap range (heap vtbl+0xb0 = GPU base) (C).

---

### S2. Views

Every view is allocated from `[res+0xd0]+0x2f0` (C), cached in the resource's own hash table
(S1.2), and registered in the queue-wide SHM registry with `0x27db0(queue+0x10390, viewKey,
resource, viewDesc)` (C).

| View | Creator | Object | Contents | Conf |
|---|---|---|---|---|
| RTV | 0x3d4e0 | 0x40 bytes | CB register block built from the T# at res+0xf8 by 0x56190 (+0 base, +0x10 CB_COLOR_INFO, +0x3c w \| h<<16, slice range patched into +0xc) | C |
| DSV | 0x40570 | 0x34 bytes | copy of the depth object's DB block (+0x30 dims) | C |
| SRV (texture) | 0x3d380 / 0x3e4e0 "T#:SRV" | 0x20 bytes | T# | C |
| UAV | 0x3d6c0 / 0x3e4e0 "T#:UAV", "V#:UAV" | 0x20 bytes | T# or V# | C |
| Buffer CBV/SRV/VB | 0x43bb0 | object | V# from [res+0xf8] + viewDesc+8, size viewDesc+0x10, stride viewDesc+0x14 (0x50500 CB, 0x50530 typed/structured, 0x50370 VB) | C |
| IBV | 0x43bb0 | none: the key is the packed value `addr \| (stride!=2) \| count<<40` (same as op 32) | | C |
| Eboot-made entries | queue slot 30 0xc0f0 | | SHM insert plus a 16-byte label from slot 92 | C |

ViewDesc is 32 bytes and starts with a u16 view type (0x100/0x200 UAV kinds, 0x308 SRV family,
1 = raw buffer for map) (C).

#### S2.1 The SHM registry (queue+0x10390)

Open-addressed hash map, linear probing `(key + i) % capacity` (C):

| SHM offset | Queue offset | Field |
|---|---|---|
| +0x08 | +0x10398 | values: 0x38-byte entries {+0 key, +8 **resource**, +0x10 32-byte ViewDesc, +0x30 u8 flag} |
| +0x10 | +0x103a0 | keys: u64 array |
| +0x18 | +0x103a8 | capacity (grows from table 0x6f620, "SHM::Keys"/"SHM::Values") |
| +0x20 | +0x103b0 | count |
| +0x2c | +0x103bc | max probe length |
| +0x48.. | +0x103d8.. | reader count, mutex +0x60, condvars +0x70/+0x78 (reader/writer lock) |

- Insert 0x27db0, remove 0x3fd30 (called by 0x3f610, which walks a resource's views on release;
  callers include the dtors 0x44e30/0x44ee0) (C).
- Readers: BeginRenderPass 0x33720 (RTV pointer → resource, to compare the clear color with
  res+0x30), queue slots 76/77/95 (0x14040, 0x10db0, 0x119b0) (C).
- Queue slot 78 0x11020 returns pointers to values, keys, capacity and max probe. The eboot's
  DeviceObserver caches them at eboot global 0xbcc18c0 (C, SLOT_NAMES.md). SLOT_NAMES.md calls these
  "submit counters"; they are the SHM table (C, this pass).

A view object lives until its resource is released (C). Its address is therefore a stable key for
the resource's lifetime.

---

### S3. Create, update, destroy

| Event | Where | Hook | Conf |
|---|---|---|---|
| Create (committed) | queue slots 11/12 → 0x13a30 | observer slot 0 at 0x13bb6 | C |
| Create (with data) | slots 14/16 → 0x282d0 / 0x13a30, then resource slot 44 write or 42+43 | observer slot 0 | C |
| Create (mapped, placed) | slots 18, 22–28 → 0xbce0 / 0xc0e0 → 0x28120 | observer slot 0 at 0x28291 (`onCreate(res, desc+0x40 name)`) | C |
| Upload page | 0x13750 → 0x13a30, name "Rc2::UploadBufferPage" | observer slot 0 | C |
| CPU write | resource slot 44 0x45100 (memcpy) | hook slot 44, or watch | C |
| Map / unmap | resource slot 45 0x45120; queue slots 19/29 0xbd10 → resource slot 43 | hook | C/I |
| Texture move | 0x3e920 | not observed: hook it or re-read +0x120 | C |
| Buffer rebind | resource slot 21 0x44ae0 | not observed: hook it or re-read +0x108 | C/I |
| Release | slot 38 0x3ef10, and 0x2a1a0, 0x2a4e0, 0x3f5c0 | observer slot 1 (`onDestroy(res)`) **before** the dtor (vtbl+0xc0) and free | C |

Release is immediate in the PRX (C). Any delay until the GPU is done must come from the eboot (I),
so the native side must keep its VkImage/VkBuffer alive for 3 frames after onDestroy.

The observer is the pointer at PRX data +0x400140, called as `[[obj]+0](obj, res, name)` and
`[[obj]+8](obj, res)`; return values are ignored (C). **createDevice 0x45970 overwrites it**: it
copies DeviceDesc+0xa8..+0xe7 into PRX globals 0x400108..0x400147, so 0x400140 = DeviceDesc+0xe0
(C). The eboot builds DeviceDesc in 0x5a36f10 and, when eboot byte 0xbcc1b00 is set, fills null hook
pointers with defaults; the observer default is eboot 0xa874e00, vtable 0xa664dc8 =
{ret, ret, xor eax,eax/ret, ret, ...}, a no-op (C). Only the PRX calls it (6 sites, slots 0 and 1).
A write at PRX load is therefore lost before the first resource exists. The same copy fills
0x400110/0x400118/0x400120/0x400130 from DeviceDesc+0xb0/+0xb8/+0xc0/+0xd0, and createDevice sets
0x400100 = its second argument+8 (the frame-data provider) and 0x400160 = DeviceDesc+0x80.

---

### S4. How records reference these objects

| Op | Record field | Points at | To resource |
|---|---|---|---|
| 2 BeginRenderPass | +0x13: 8 × u64 RTV pointers; +0x53 DSV pointer; +0x5b per-target flags (bit0 clear); +0x67 clear colors | 0x40-byte CB block / 0x34-byte DB block | SHM[ptr].resource (C) |
| 29 VertexBufferViews | +4.. u64 pointers to prebuilt V# pairs | buffer view objects | SHM (I) |
| 31 VertexBufferTable | +3 table object; [obj+0x48] table address | binding table | object (C) |
| 32 / 33 IndexBufferView(Desc) | +3 packed `addr\|(stride!=2)\|count<<40` | | SHM key = packed value (C for IBV insert) |
| 35 / 38 local constants | +3 value: bits 0–3 frame tag, 4–45 address, 48–63 dword count | upload page | address range (S5) |
| 36 descriptor tables | handle = (heap, page = list id, offset) | shaderVisibleBindings copy of the list's chunk chain | chunk chain entry = view pointer → SHM (C) |
| 37 permanent tables | BindingTable object (queue slot 9 0x38bb0), address at +0x48 | long-lived table | open |
| 17 / 18 / 19 copies | +3 dst, +0xb src resource pointers | resources | direct (C) |
| 41 ResourceTransition | resource pointers | resources | direct (C/I) |

**Op 36 detail (C).** At execute, 0x39d10 takes `[list+0x44] × 32` bytes from
FrameData.shaderVisibleBindings (+0xf30, 16 MB, `lock xadd` on +0xf38), stores the base in
heapState+0x30[list id = list+0x3a], and copies each 32-byte descriptor from
`*ptr` for every ptr in the chunk chain at list+0x98 (node {+0 ptrs, +8 count, +0x10 next}).
Samplers: `[list+0x4c] × 16` bytes from +0xf48, chain list+0xa0. So **table slot k of list L is
view pointer k of L's chain**, and a handle's offset / 32 is k (I for the handle encoding; see
STAGE3_LAYOUTS.md 4).

Draws then copy descriptors out of the bound tables into a per-draw flat table (ApplyResourceMeta
list D, STAGE3_LAYOUTS.md 3). The fork today sees only those copied T#/V# bytes and resolves them
through BindResources → texture cache.

---

### S5. Per-frame constant data (op 35/38)

- **Producer (eboot, C):** 0x8d06eb0, about 8 inlined sites in 0x5acf940 (0x5ad06f3–0x5ad076a),
  G4GPU::vf43 0x5c01070. Per request: `bytes = (size+63)&~63`; if
  `used + bytes + 0x40 > cap` refill (0x5a339e0: release the page, acquire a new one); value =
  `(gpu + off) | (list[+0x30] & 0xf) | ((size << 46) & 0x3fff000000000000)`. CPU writes the data
  at once. A range never straddles pages and is at most 0xfffc bytes.
- **Pages (PRX, C):** manager at queue+0x1a0 (vtable 0x2021f0; slot 0 acquire 0x13e10, slot 1
  release 0x13f10, partial list queue+0x1a8, threshold 0x100), pool at queue+0x138 (vtable
  0x200e00). allocPage 0x13750 makes a committed buffer "Rc2::UploadBufferPage" (bind 0x14f, heap
  kind 1, align 0x100) and maps it. Page record 0x38 bytes: +0 cpu, +8 gpu (equal), +0x10 resource,
  +0x18 base, +0x20 link, +0x28 used, +0x2c cap, +0x30 oversized.
- **Page size:** device+0x40 = DeviceDesc+0x38 = BaseDisplaySettings+0x68
  RenderCore2UploadPageSize. Runtime value not in the static image (open; read it with the tracer).
- **Lifetime (C):** 3 frames in flight (eboot writes 3 at 0x5a385a8). beginFrame (queue slot 6,
  0xb480) picks FrameData = counter % 3 and calls retireFrame 0x39790 → 0x12530, which sets used = 0
  and returns that frame's pages to the pool. The PRX does no GPU wait first (device+0x7c = 1);
  pacing comes from G4GPU (I). G4GPU::vf11 releases the per-thread pages right before queue slot 8.
- **Consequence:** data for frame C is final at slot 8 of frame C and is reused only after
  beginFrame of C+3. Copy at slot 8; never watch those pages.
- **Reaching the pages at slot 8 (C):** from the queue (`this` of slot 8): manager mutex
  queue+0x1c8; this frame's pages = list *(queue+0x1b0) (full pages, = FrameData+0x1d0) plus list
  queue+0x1a8 (partly used pages), linked by page+0x20; pool free list queue+0x140; page size
  queue+0x148; current FrameData queue+0x228. Copy `[cpu+base, cpu+base+used)` per page.
- An op 35 V# covers only its range (at most 0xfffc bytes), never a whole page (C). An 8–16 MB
  buffer seen in ObtainBuffer is the fork's cache merging ranges, or the 16 MB shaderVisibleBindings
  heap (I; Q11 answer).
- LocalAllocatorPs4 (FrameData+0x1c0) and manager 0x2021b8 are not on the op 35 path (C for
  structure, I for unused).

---

### S6. Hook and bind plan

#### S6.1 Native resource table (replaces guest-address lookups)

1. **After createDevice** (at the first queue slot 6 call, or when createProcessQueue 0x2b030
   returns; never at PRX load), read PRX+0x400140 (module base + 0x400140 = data segment base +
   0x140, in BSS), keep it, and write a pointer to a native observer. Its vtable needs at least 4
   entries to match the eboot's: 0 `onCreate(this, res, name)`, 1 `onDestroy(this, res)`, 2 return
   0, 3 no-op, all `PS4_SYSV_ABI`. Forward each call to the saved object. Calls come from any thread
   that creates or releases resources, so keep them short and lock-light and queue the Vulkan work
   for slot 8. Seed resources created before the install from the upload-page lists (S5) and by
   reading `res+0x20/+0x108/+0x120` on first bind.
   Alternatives: patch DeviceDesc+0xe0 before the eboot calls createDevice (eboot 0x5a38281 stores
   it), or hook the tails of 0x13a30 and 0x28120 and the head of 0x3ef10 (and 0x2a1a0, 0x2a4e0,
   0x3f5c0).
2. `onCreate(res, name)`: read `res+0x20`.
   - Buffer: {gpu +0x108, size +0x0c, stride +0x18, bind +0x1c, kind +0x1f}. If the name is
     "Rc2::UploadBufferPage", mark it **ring-backed** (never protect, never ObtainBuffer).
   - Texture / RT: T# at +0xf8, gpu +0x120, mips +0x16, array +0x29, format +0x1e.
   - Depth: DB block at +0xf8.
   - Insert `NativeResource` into a map keyed by the RC2 pointer, and for buffers into an interval
     map keyed by GPU range (only needed for op 35 and raw addresses).
3. `onDestroy(res)`: drop its views from the view cache (S6.2), move its VkImage/VkBuffer onto the
   retire list of the current native frame (freed 3 frames later), remove it from both maps.
4. Hook 0x3e920 (texture move) and 0x44ae0 (buffer rebind), or compare `res+0x120` / `res+0x108`
   with the cached value on first use each frame, and rebuild if they differ.

#### S6.2 Per-view cache (the 9 µs/draw target)

Key: the view pointer (or the packed IB value). Value: {NativeResource*, VkImageView or
{VkBuffer, offset, range}, layout/state}. Filled on first use from `SHM[ptr]` (read the 0x38-byte
entry: resource +8, ViewDesc +0x10) or, cheaper, by hooking 0x27db0 to insert into a native
`std::unordered_map` at the same time. Cleared per resource in onDestroy, or by hooking 0x3fd30.

- **Op 2:** RTV/DSV pointers → cache → color/depth attachment views. No CB/DB register decode,
  no FindImage. The 0x40/0x34 register blocks stay useful only for format/size checks.
- **Op 36:** at slot 8, for each list walk `list+0x98` once and build `viewPtr[k]` for its page.
  A handle (page, offset) then gives `viewPtr[offset/32]` → cache. ApplyResourceMeta list D
  (STAGE3_LAYOUTS.md) says which slots each draw copies, so the per-draw work becomes "look up k,
  write one descriptor".
  Simpler alternative if the chain walk is awkward: key a cache on the 32-byte T#/V# bytes
  themselves. They are deterministic per view, so hits need no FindImage; evict on onDestroy by the
  view bytes recorded at insert.
- **Op 37:** long-lived BindingTable objects: cache one descriptor set per table object and
  invalidate when the table's contents change (writer not mapped yet: open).
- **Op 29 / 32 / 33:** view pointer or packed IB key → cache → `{VkBuffer, offset}`.
- **Ops 17–19, 41:** resource pointer → NativeResource directly (what `ResolveResource` in
  fork_backend.cpp already does by kind, minus FindImageFromRange).
- Cache Vulkan descriptor sets per (pipeline, bound table set), as STAGE3_LAYOUTS.md 4 suggests.

#### S6.3 Constants and CPU-written buffers (removes SynchronizeMemory re-protect)

- **Op 35/38:** at slot 8, for each record decode `addr = v & 0xfffffffffff0`,
  `bytes = (v >> 48) * 4`, check the tag against list+0x30, memcpy into a 3-deep native upload ring,
  dedupe by value within the list. Bind ring offsets. Size the ring from the tracer's per-frame sum
  of `used` over the pages on FrameData+0x1d0.
- **Buffers written through resource slot 44:** hook 0x45100 and mark the written range dirty;
  upload at the next slot 8.
- **Mapped buffers (slot 45) with CPU-visible kind:** either import the guest pages as a host-visible
  VkBuffer (VK_EXT_external_memory_host; GPU reads guest memory directly, no copy and no
  protection), or copy the dirty range at unmap (slot 43) and at slot 8. Pick by what the tracer
  shows these buffers are.
- Everything else (GPU-only textures and buffers) needs no CPU tracking at all once it is created
  from the resource table: initial data arrives through createResourceWithData / slot 44 / copies.

#### S6.4 What fork_backend.cpp changes (no code written here)

| Interface | Today | Stage 2 |
|---|---|---|
| ResolveColorTarget(cb_block) | CB block → ImageDesc → tc.FindImage | RTV pointer from op 2 → view cache |
| ResolveDepthTarget(db_block) | DB block → FindImage | DSV pointer → view cache |
| ResolveBuffer(gpu, size, written) | BufferCache::ObtainBuffer | ring offset (op 35) or resource interval map |
| ResolveResource(rc2, written) | +0x20 kind, then FindImageFromRange(+0x120) | NativeResource map by pointer |
| Draw T#/V# binds | rasterizer.BindNativeDraw → BindResources | view-pointer cache (6.2), no texture-cache lookup |

---

### S7. Tracer checks before building

1. Value of PRX+0x400140 after createDevice (expected eboot 0xa874e00, the no-op observer), and the
   absolute address the install writes.
2. Runtime RenderCore2UploadPageSize and the per-frame sum of upload-page `used`.
3. Count of SHM entries over a match, and how many distinct view pointers a gameplay frame uses.
4. For a few op 36 handles, check `handle offset / 32 == k` against the chain at list+0x98.
5. How often 0x3e920 (texture move) and 0x44ae0 (buffer rebind) run in gameplay.
6. Which buffers are mapped through slot 45 and written while the GPU may read them.

### S8. Open

- Op 37 table writer and invalidation.
- Whether op 29 pointers are always SHM keys (only shown for op 2 and IBV so far).
- Whether G4GPU temp buffers on upload pages are ever GPU-written (bind mask 0x14f allows UAV).
- Desc template 0x66b80 fields not decoded (page alignment).
- The cause of the live crash at eboot 0x64ed23f (replay/state-stream job code, null list head);
  no link to RC2 found (Q11).

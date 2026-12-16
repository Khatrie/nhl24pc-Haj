# Native draw path: what has to go for 60 fps in heavy scenes

Measured on the laptop, 2026-12-15, with the native default configuration (mode 2, Stage 2,
warm-up, stripes). Branch `claude/project-thread-2isqiy` @ 3a2b30da.

## Where the time goes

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
     faults and most of SynchronizeMemory. If the cloud finds its owner and per-frame write
     cursor (asked in QUESTIONS_FOR_CLOUD.md), copy only the written slice once per frame and
     never protect it. Target: most of the 10.7% plus 11%.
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

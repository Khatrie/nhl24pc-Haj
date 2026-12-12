# 4K (PS4 Pro / neo_mode) investigation

Test root: `C:\github\nhl24pc-test-roots\q4k` (`neo_mode true`, `internal_screen 3840x2160`).

## Frame structure (Pro path)

- G-buffer MRT at 1600x1800 (checkerboard; depth is multisampled): normals A2B10G10R10, albedo RGBA8 sRGB,
  RGBA8, B10G11R11, R8. Main depth at `0x1102b60000`.
- CB7 is bound to the **ID buffer** (R32Uint, 1600x1800, `CB_COLOR7_INFO = 0x80050410`, bit 31 set) during
  G-buffer draws. `CB_TARGET_MASK` enables MRT7 (`0xf00fffff`) but `CB_SHADER_MASK` does not (`0xfffff`):
  the Pro hardware writes it, no shader exports it. Context reg `0xa381` = `CB_COLOR7_BASE`.
- Depth-to-colour copy: draw with `DB_RENDER_CONTROL = 0x84` (DEPTH_COPY + COPY_CENTROID), PS `0xa13761f5`,
  MRT0 = R32Sfloat alias at a second address. Feeds tile classification `0x5fddf9ec` (tile min/max depth).
- Tile classification (same shaders as 1080p) -> indirect tiled lighting (Pro-only variants
  `4a466be8 4377a39e c0f0ff55 53dab8b9 88e2c40 4367d8b2 b20f59d9`) -> lit colour 1600x1800 B10G11R11.
- Checkerboard resolve compute `0x54d0feeb` (200x225 groups) -> 3200x1800, then post PS `0x3bc1cdb4`,
  UI at 3840x2160.

## Fixed

- `cb58e9d0`: DB depth-to-colour copy emulated (`Rasterizer::DepthToColorCopy`, MSAA source via
  `BlitHelper::CopyBetweenMsImages`, sample 0). Before: tile depth all zero, every light tile culled,
  lit colour black (mean 0.010). After: lit colour mean 1.5-1.9, correct image.
  1080p unaffected (path never taken; median 16.67 ms, p99 17.25 ms, no criticals).

- `a35ab4d6`: MIMG D16 (packed 16-bit image load/sample/store) and SDWA operand/destination selection.
- `616da3b7`: 16-bit VALU results clear the upper half unless op_sel/SDWA says otherwise; SDWA VOPC
  writes the SGPR pair in `sdst` (GFX9 form, bit 15) instead of VCC; packed (VOP3P) inline constants
  apply to both halves.
- Fix 7: VOP3-only F16 ops (`V_MAD_F16`, `V_MIN3/MAX3/MED3_F16`) keep the upper half (GFX9 behaviour);
  `V_MAD_MIXLO/HI_F16` honour clamp. `ShaderBinaryVersion` 10 so cached Pro shaders are retranslated.
  Before: the reconstructed checkerboard parity of the resolve output had luma ~0 (magenta, dot pattern);
  after: both parities match (R 1.94/1.95, G 1.71/1.72), image correct.
- Resolve shader `0x54d0feeb` relies on Pro ISA: VOP3P mix/pk ops, neo VOP3 ops (opcode + bit16*512),
  SDWA, MIMG D16, DS 16-bit LDS, and reconstructs missing pixels in BT.709 YCbCr.
- ID buffer (MRT7, hardware-written) is still not emulated; the resolve only compares IDs for equality and
  the image is correct without it.

## Results (CPU-vs-CPU, 150 s)

| Run | median | p95 | p99 | criticals |
|---|---|---|---|---|
| 1080p, all shaders retranslated | 16.67 | 16.96 | 17.19 | 0 |
| 4K, cold cache (compiling) | 19.22 | 72.17 | 180.13 | 0 |
| 4K, warm cache | 16.67 | 20.84 | 37.51 | 0 |

## Spike reduction (replays, stoppages, scene changes)

Slow 4K frames were bursts on the GpuBind thread, not GPU load (median GPU execution about 9 ms).
Profiled causes and changes:

- Mip-chain expansion: `ExpandImage` grows a 4K target one level at a time and re-uploaded the
  whole image (up to 87 MB) at every step. When the GPU copy already fills the leading levels,
  `RefreshImage` now uploads only the remaining levels (`ImageCopyCoveredLevels`).
- Image deletes: `vmaDestroyImage` / dedicated frees ran on the bind thread (13% of slow seconds).
  `DeleteImage` hands the `UniqueImage` to the `GpuImageReaper` thread. Image views stay on the
  bind thread; destroying them elsewhere slowed the bind thread (driver lock contention).
- Recreation: the game recreates the same render targets every frame (depth/colour alias at one
  address). Freed images go to a pool (128 MB, 2 s) and an identical create reuses one. The pool
  is emptied when VRAM use reaches the critical GC level, and on allocation failure.
- Large texture uploads: `ObtainBufferForImage` splits guest copies of 2 MB or more across three
  `GpuCopyHelper` threads in 1 MB parts.

- Depth/colour aliases: the game binds the same memory as D32S8 depth and as an R32F render
  target several times a frame (about 130,000 recreations in a 4-minute match, mostly 1600x1800
  and 1920x2160). The replaced image is parked unregistered (`ParkAlias`, up to 8) and brought
  back when the other kind is requested again (`ReviveParkedAlias`), so no Vulkan image is
  created. Parked images expire after 128 GC ticks idle, or 32 at the critical VRAM level.
  Image-creation CPU time per match: about 17 s before, 1 to 4 s after.
- 4K crash: `EnsureResident` made one `vkAllocateMemory` per newly resident range (often 64 KB)
  and never frees arena memory, so a match reached thousands of allocations and the driver
  returned `ErrorOutOfDeviceMemory` (seen with 1 GB resident). Arena memory now comes from 64 MB
  blocks (about 20 per match). If a block cannot be allocated, the reuse pool is emptied and it
  retries, then falls back to a memory type on another heap when the device offers one.

200 s CPU-vs-CPU, 130 s window from puck drop, 4K:

| Build | p99 ms | frames > 30 ms | > 100 ms | crashes |
|---|---|---|---|---|
| v2026.12.11b | 45.6 to 357 | 297 (one completed run) | 19 | 2 of 3 |
| final | 33.6 to 76.7 (median of runs 46) | 107 to 382 | 14 to 41 | 0 of 6 |

Run-to-run spread at 4K is large (the match content differs between runs). 1080p is unchanged.

## Diagnostics

- `user\captures\capture` + `NHLPORT_DIAG_F1_CS=<hash,...>` dumps every image bound to those dispatches.
- `dumpimage` lines `addr[:N][/width]`.
- `NHLPORT_FIND_REG=<hex>` adds `reg[...]` for context registers holding that value to draw traces;
  traces also log `zrw=[zread zwrite s sread swrite rc <DB_RENDER_CONTROL> ro <override> cc <CB mode>]`.
- `NHLPORT_TRACE_ISA=<hash>` (local patch, not committed) logged per-instruction opcodes and operand
  modifiers; useful for finding mistranslated ops.
- Shader dump: move `user\cache\CUSA37934\0x..<hash>_0.spv` and `CUSA37934.vkcache` aside, set
  `"dump_shaders": true`.

## Handoff (paused 2026-12-11)

- Uncommitted, untested: `BufferCache::EnsureResident` reserves the first arena block up front
  (budget / 5, at most 1.5 GB) so GPU buffer memory is not starved once textures fill VRAM; falls
  back to the minimum size. Needs 4+ 4K matches comparing crash rate (current: about 1 in 5 OOM;
  v2026.12.11b: 2 in 3).
- The texture GC only runs on `sceGnmSubmitDone`, which NHL 24 calls about every 3 s (about 80 GC
  ticks per match). Running it per flip evicted GPU-generated images (colour grading LUT) and the
  frame turned red: do not evict GPU-written images.
- Remaining slow-frame costs (4K bind thread, slow seconds): render targets created at scene
  changes (`FindImage` from `PrepareRenderState`), readback waits (`FinalizeReadback`), and
  `SynchronizeMemory` page protection.

## Per-frame texture GC (2026-12-11, not merged)

- Red-screen cause: the GC queued an asynchronous download of a GPU-written image (colour grading
  LUT), freed it, and the next lookup re-created it from guest memory the download had not yet
  written.
- Safe variant tried: age images per presented frame, collect only when VRAM is within 768 MB of the
  budget, and never evict GPU-modified, render-target, depth or storage images. Colours correct in
  5 4K matches, no crashes, but peak VRAM unchanged (7.43-7.63 GB vs 7.45-7.51 GB base): the
  memory sits in GPU-written images, which cannot be dropped without a synchronous readback.
  Patch kept out of the tree.
- Since 2026-12-11 17:50 every build (including the Dec 10 build) shows 1.5-3 s freezes with the
  guest blocked in audio output; host audio issue, frame-time comparisons are invalid until it clears.

## Combined branch and profile (2026-12-12)

- Branch now holds the 4K fixes, the DLAA work (ABI 3 features, camera-cut history reset) and the
  arena reservation (first block = budget / 5, 1216 MB here). Reservation: 3 of 3 4K matches clean,
  frames over 30 ms 71 / 190 / 74 vs 345 on one main run; 1080p unchanged (p99 22.8 ms).
- DLAA match on the combined build: no errors, p99 21.2 ms, 228 camera-cut resets. 164 of them are
  consecutive frames (change 0.26-1.0, median 0.70), probably a fast camera move rather than a cut;
  the 0.25 threshold may be too low there.
- Profile (built-in sampler, hot-thread mode, 4K): samples, per-second frame times and eboot load
  address 0x54d0000 in `Claude outputs/profile-20261212/`. The hottest non-emulator thread is the
  Utah uniform monitor (`ScanAndPatchUtahUniforms`), 60-99% of a core for its first ~10 minutes,
  patching nothing when Utah is not playing. A/B with it disabled: no frame-time gain (p99 62.5 off
  vs 53.8 / 35.0 on), so it is not the hitch source.
- WPR CPU sampling needs an elevated prompt, and the WPT export tools are not installed.

## Hitch levers measured 2026-12-12 (4K, CPU vs CPU)

| Change | Result | Kept |
|---|---|---|
| Submit every 200 draws (`NHLPORT_SUBMIT_DRAW_INTERVAL`, 0 off) | heavy-frame GPU latency 16 ms → 5-6 ms, heavy p90 27-30 → 20-25 ms | yes, default 200 |
| Page protection after the region lock (`NHLPORT_DEFER_PROTECT`, 0 off) | frames > 30 ms 53 / 22 vs 70 / 138, no watcher asserts | yes, default on |
| VMA `EXT_MEMORY_BUDGET` | smoother, but 1 of 2 runs device-lost after OOM | no |
| Fault-ahead for sequential buffer writes (16 pages) | guest unprotect calls 3.9 M → 1.6 M per match, frame times unchanged | no |
| Utah monitor off | no change | n/a |

Tracy capture (profiles/20261212-tracy): 4.2 M VirtualProtect calls in 252 s (35.6 s). Protect stats: about
23,000 guest write faults per second, each an unprotect (other unprot ≈ 2.2 s per 12 s).
Game's sceVideoOutSetFlipRate(1) requests are ignored (`ignore_flip_rate` true); the release config has
vblank_frequency 90 (test roots 60), not changed here.

### Update 2026-12-12 (later)

Owner rule: keep any change that measurably reduces runtime work and is verify-clean, even with no frame-time gain.

| Change | Work measured | Verify | Kept |
|---|---|---|---|
| Fault-ahead, 16 pages (`NHLPORT_FAULT_AHEAD`) | guest unprotect calls 3.8-4.0 M → 1.6-1.7 M per match | no errors | yes, default on |
| Pipeline reuse (`NHLPORT_OPT_PIPE_REUSE`) | 6.3-6.5 M of 11.5 M lookups reused | 5.76 M verified, 0 mismatches | yes, default on |
| Obtain memo (`NHLPORT_OPT_OBTAIN_MEMO`) | 70% of cached obtains skip the full path | 13.9 M verified, 0 mismatches | yes, default on |
| Fetch-shader memo (`NHLPORT_OPT_FETCH_MEMO`) | parse skipped when code words match | memcmp of the parsed words | yes, default on |
| Copy batch (`NHLPORT_OPT_COPY_BATCH`) | one publish per bind instead of per copy | copy-worker verify, 0 mismatches | yes, default on |
| Stream reuse | costs ~1.4 µs/draw | — | no (slower) |
| MeshCullTree | heavy-frame p99 27 → 63 ms | — | no (slower) |
| VMA memory budget + 2 GB heap headroom (`NHLPORT_VMA_BUDGET`, `NHLPORT_VMA_HEADROOM_MB`) | peak VRAM 5.6-6.2 GB | 3 runs clean | yes, default on |

VMA budget history: flag alone lost the device in 2 of 4 runs (7.3 / 7.8 GB; the arena is outside VMA's heap limit), 1 GB headroom lost it once (7.76 GB). Forced 3 GB headroom put 34 images (4K RTs, depth) in system memory with no fault, so spilling is safe; overcommitting video memory is not.
An intermittent boot crash (4 access violations in Job threads at ~4,600 log lines) appeared once on this build and once on 13b97d16; not yet investigated.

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

200 s CPU-vs-CPU, 130 s window from puck drop, 4K:

| Build | p99 ms | frames > 30 ms | > 100 ms | crashes (VRAM) |
|---|---|---|---|---|
| v2026.12.11b | 45.6 to 357 | 297 (completed run) | 19 | 2 of 3 |
| this change | 43.6 to 70.5 | 221 to 312 | 26 to 40 | 0 of 3 |

Run-to-run spread at 4K is large; the 8 GB RTX 4060 runs near its VRAM limit, and the released
build ran out of device memory in two of three matches. 1080p is unchanged (median 16.67 ms).

## Diagnostics

- `user\captures\capture` + `NHLPORT_DIAG_F1_CS=<hash,...>` dumps every image bound to those dispatches.
- `dumpimage` lines `addr[:N][/width]`.
- `NHLPORT_FIND_REG=<hex>` adds `reg[...]` for context registers holding that value to draw traces;
  traces also log `zrw=[zread zwrite s sread swrite rc <DB_RENDER_CONTROL> ro <override> cc <CB mode>]`.
- `NHLPORT_TRACE_ISA=<hash>` (local patch, not committed) logged per-instruction opcodes and operand
  modifiers; useful for finding mistranslated ops.
- Shader dump: move `user\cache\CUSA37934\0x..<hash>_0.spv` and `CUSA37934.vkcache` aside, set
  `"dump_shaders": true`.

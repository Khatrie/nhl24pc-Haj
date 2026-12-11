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

## Open: resolve outputs black

- Resolve inputs look right: lit colour, multisampled depth, velocity. Output 3200x1800 is ~97% zero with
  some NaN; its non-zero share (3%) matches the non-zero share of the R8 mask `0x1100970000`.
- ID buffer is never written (all zero). The resolve reads it per sample (`ImageRead #6` with a sample
  index) and only compares IDs for equality (`IEqual32`), so any per-triangle-unique value works,
  e.g. a per-draw counter combined with `gl_PrimitiveID`.
- Next: confirm whether all-zero IDs alone explain the black output (equal IDs should take the
  interpolation path), check the multisampled reads (`#1` depth, `#6` ID) bind MS views, then emulate the
  ID buffer as an extra colour attachment on draws where MRT7 is target-enabled but not shader-exported.

## Diagnostics

- `user\captures\capture` + `NHLPORT_DIAG_F1_CS=<hash,...>` dumps every image bound to those dispatches.
- `dumpimage` lines `addr[:N][/width]`.
- `NHLPORT_FIND_REG=<hex>` adds `reg[...]` for context registers holding that value to draw traces;
  traces also log `zrw=[zread zwrite s sread swrite rc <DB_RENDER_CONTROL> ro <override> cc <CB mode>]`.
- Shader dump: move `user\cache\CUSA37934\0x..<hash>_0.spv` and `CUSA37934.vkcache` aside, set
  `"dump_shaders": true`.

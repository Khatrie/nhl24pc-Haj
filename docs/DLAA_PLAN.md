# DLAA plan

Goal: replace the game's own TAA with NVIDIA DLAA (DLSS at 1:1), for a sharper, more stable image on RTX GPUs.

## Implemented (2026-12-11)
- `Rasterizer::RunDlaa` (vk_rasterizer.cpp) runs after the TAA resolve dispatch `0xdd42a1cc`. It finds the resolve's images by guest data format (Format10_11_11 colour read and written, reverse-Z depth, Format16_16 float velocity), fits the jitter from CB dwords 68-76 (CB must be 384 bytes), and records a DLSS evaluate into the resolve output. The game's resolve still runs, so its histories stay valid.
- The texture cache may back the output with an A2B10G10R10 image; views are created as B10G11R11, so match on the T# data format, never on `image.info.pixel_format`.
- Jitter passed to DLSS is `+p` (the fitted Mitchell centre). Verified by alternating signs every 2 s in one match: `+p` scored about 40% sharper (Laplacian) over 46 captures. MV scale: `(-0.5 W, +0.5 H)`.
- DLAA vs stock TAA, alternating in one match: DLAA about 50% sharper, cleaner glass edges, no ghosting seen. Cost about 1-2 ms GPU; gameplay holds 60 FPS.
- Enabled by `NHLPORT_DLAA=1`, or by the launcher's "DLSS (DLAA native)" upscaler choice (dlss_enabled with dlss_quality 0). The presenter's DLSS is then skipped.
- Diagnostics: with `NHLPORT_DIAG` on, writing `0` / `1` / `2` to `user\captures\dlaa` switches stock TAA / DLAA with `-p` / DLAA with `+p`.
- Bridge ABI 2 adds `mv_scale_x/y`. NVIDIA's `nvngx_dlss.dll` is not redistributed; `make_release.ps1` ships `bbport_dlss.dll` and the readme tells users to copy `nvngx_dlss.dll` in.
- Bridge ABI 3 adds caller-owned features. DLAA keeps one per resolve size (at most two); the least recently used is released only once the GPU has finished with it, and until then that resolve keeps the game's TAA.
- History resets: on a new feature, when that size's resolve skipped more than 4 frames, and on camera cuts. A cut is a reprojection matrix (TAA constants dw20-35) more than 2.0 from identity (0.25 also fired on every frame of fast pans, up to 1.0) in any entry (`NHLPORT_DLAA_CUT` overrides); gameplay stays within about 0.013.
- With `NHLPORT_DIAG` on, each cut and each change of dw6 / dw11 is logged (`DLAA frame ...`), to check whether one of those dwords is the game's own history-reset flag. Neither is: in a 1080p CPU-vs-CPU match at threshold 2.0 (test root `dlaa2`, 2026-12-12), dw11 stayed 0 and dw6 varied smoothly (0.01-1.0). That match applied DLAA to 16,199 of 16,200 resolves and reset history 71 times, in runs of 2-3 frames at each cut (changes 2-40), with a clean exit; on-ice median 16.67 ms, p90 16.95 ms.

## State before this work
- `dlss_bridge/` (bbport_dlss.dll) already accepts depth, motion vectors and jitter.
- `vk_presenter.cpp` calls `dlss_pass.Render` with no depth, no motion vectors and zero jitter.
- It runs on the final presented frame, which already has the HUD composited in and has already been through the game's TAA.
- As a result, DLSS only works as a spatial upscaler and sharpener here.

## What the game provides (RENDERER_ARCHITECTURE.md, "Game side")
- A velocity pass writes R16G16F motion vectors at scene resolution (1080p).
- Depth uses reverse Z (GEQUAL), so the bridge needs `depth_inverted = 1`.
- TAA is PostProcessAntialiasingMode 7 at TemporalAAQuality 1. The jitter sequence comes from TemporalAAJitterCount, which reads 389 in gameplay.

## Findings (2026-12-11, frame f10524 of release/user/captures/drawlog_1518.txt and a shader dump)
- **TAA resolve:** compute shader `0xdd42a1cc`, a 240x135 dispatch of 8x8 groups (1080p). It runs right after the velocity and forward passes.
  - It reads velocity R16G16F (`0x1105c80000`), depth D32 (`0x11006e8000`), an R8 1080p mask, the current HDR colour R11G11B10 (`0x1107a50000`) and three ping-pong history pairs that swap every frame (f1, f2 and f9).
  - It writes four storage images. The resolved colour `0x1101a98000` (R11G11B10) is read next by the motion-blur pixel shader `0xf1ed2f46`.
- **Velocity dilation:** pixel shader `0x83657666` writes a dilated R16G16F copy (`0x1102290000`), which motion blur uses.
- **Motion-vector convention:** the resolve takes the velocity at the nearest-depth texel in a 3x3 neighbourhood. It then computes `prevUV = uv - (0.5*mv.x, -0.5*mv.y)`, so velocity is the current-minus-previous offset in NDC units.
  - The bridge expects render-resolution pixels pointing from current to previous. The conversion is `(-0.5*W*mv.x, +0.5*H*mv.y)`, done in a small compute pass or as a DLSS motion-vector scale.
- **Constant buffer:** the resolve reads dwords 0-6, 11, 13, 15-19, 68-76, 80/81, 83-86, 88 and 90-92. The jitter offset is still to be identified among them, most likely the pairs 0/1 or 90/91 used in the final resolve. Next step: dump that buffer for a few frames and look for a pair that changes every frame within ±0.5 px.
- **Constant buffer layout so far:** 384 bytes. The draw log prints the first 50 dwords.
  - dw0/1 hold the size (1920, 1080), dw2/3 its reciprocal, and dw4/5 the size minus 1 (1919, 1079).
  - dw20-35 hold a near-identity 4x4 matrix that changes every frame, which fits a current-to-previous reprojection.
  - Its small entries (for example dw22) change sign from frame to frame at about 1/1920. That fits jitter folded into the matrix, but this is not confirmed.
  - The draw log cuts off before dw50, so a full 96-dword dump is still needed.

- **Jitter, found:** captured from 4 gameplay frames, with the full 96 dwords logged and `NHLPORT_BIND_THREAD=0`. The draw trace crashes with the bind thread on.
  - TAA constants dw68-76 are the per-frame 3x3 reconstruction weights, row-major from dy=-1 and dx=-1, and they sum to 1.
  - They match a radial Mitchell-Netravali filter (B = C = 1/3) evaluated at `|neighbour - p|`, within 0.004. Fitted `p` per frame: (+0.36,-0.28), (-0.14,+0.05), (+0.11,+0.38), (-0.39,-0.17) px.
  - Jitter can therefore be recovered exactly each frame by fitting `p` to those nine weights, with no projection-matrix access needed. The sign for DLSS (jitter = p or -p) still has to be confirmed with an A/B on a moving scene.
- **dw83-92 are constant tuning values:** 2.5, 1, 50, 0.5, 0, 0, 0, 0.01, 1, 100.

## Required work
1. Find the TAA resolve pass in the post chain. It reads scene-resolution HDR color, history, velocity and depth, and writes the resolved color.
2. At that pass, run DLSS evaluate on the same inputs and write into the pass's output image. Then skip the game's resolve, or let it run and overwrite its result.
3. Pass the game's per-frame jitter offset to DLSS. Either read it from the view constant buffer the resolve shader binds, or reproduce the game's jitter sequence.
4. Convert motion-vector scale and sign to DLSS conventions, and reset DLSS history on camera cuts. Cutscenes cut constantly.
5. Leave the presenter's DLSS path off when DLAA is active.

## Decision
The owner removed the AGENTS.md no-game-hacks rule on 2026-12-11. Hooking the game's TAA pass is approved.

## Risks
- Wrong jitter or motion-vector scale produces ghosting and smearing.
- The game's history buffer becomes stale when its resolve is skipped. That is harmless if DLSS owns the output.
- RTX only. Other GPUs keep the game's TAA.

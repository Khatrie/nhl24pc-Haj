# DLAA plan

Goal: replace the game's own TAA with NVIDIA DLAA (DLSS at 1:1), for a sharper, more stable image on RTX GPUs.

## Current state
- `dlss_bridge/` (bbport_dlss.dll) already accepts depth, motion vectors and jitter.
- `vk_presenter.cpp` calls `dlss_pass.Render` with no depth, no motion vectors and zero jitter.
- It runs on the final presented frame, which already has the HUD composited in and has already been through the game's TAA.
- As a result, DLSS only works as a spatial upscaler and sharpener here.

## What the game provides (docs/GAME_RENDERER_DEEP_DIVE.md)
- A velocity pass writes R16G16F motion vectors at scene resolution (1080p).
- Depth uses reverse Z (GEQUAL), so the bridge needs `depth_inverted = 1`.
- TAA is PostProcessAntialiasingMode 7 at TemporalAAQuality 1. The jitter sequence comes from TemporalAAJitterCount, which reads 389 in gameplay.

## Required work
1. Find the TAA resolve pass in the post chain. It reads scene-resolution HDR color, history, velocity and depth, and writes the resolved color.
2. At that pass, run DLSS evaluate on the same inputs and write into the pass's output image. Then skip the game's resolve, or let it run and overwrite its result.
3. Pass the game's per-frame jitter offset to DLSS. Either read it from the view constant buffer the resolve shader binds, or reproduce the game's jitter sequence.
4. Convert motion-vector scale and sign to DLSS conventions, and reset DLSS history on camera cuts. Cutscenes cut constantly.
5. Leave the presenter's DLSS path off when DLAA is active.

## Open decision
Step 1 hooks one specific game pass. That is a game-specific emulator hook, which AGENTS.md disallows unless the owner explicitly authorizes it. There is no general emulator-level way to get pre-HUD color, motion vectors and jitter.

## Risks
- Wrong jitter or motion-vector scale produces ghosting and smearing.
- The game's history buffer becomes stale when its resolve is skipped. That is harmless if DLSS owns the output.
- RTX only. Other GPUs keep the game's TAA.

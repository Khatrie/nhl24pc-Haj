# NHL 24 game-side renderer and CPU pipeline: deep dive

December 10, 2026. Static analysis only: no code, game files or settings were changed and the game was not launched.
Sources: `release\game\eboot.bin` (the decrypted executable, base-game v1.00 as installed), the retained draw logs in
`release\user\captures`, the frame and thread CSVs in `release\user\log` (owner sessions of December 3 and 5), and
the CP60 measurements (in git history, `RENDERER_PARALLEL_PREPARE.md`). Offsets are relative to the eboot load base
(`MemoryPatcher::g_eboot_address`) and are only valid for this executable. UI-side hooks are in
`docs/SCALEFORM_UI_HOOKS.md`.

## 1. Where a heavy frame's time goes today

The latest soaks (CP60-13/14) put frames with 2,500+ draws at about 19.05 ms (52.5 FPS). Per frame the
command thread (P) is busy 15.5 ms, the bind thread (B) 17.5 ms, and P waits about 6 ms on a full ring to B.
B is the critical path. It costs about 6.9 µs per draw, 3.9 of that in buffer binding.

The game's own threads are not the limit. In heavy seconds of the December 5 owner session (29 s at a median
35 FPS, before the bind thread existed):

| Thread | CPU, heavy seconds | CPU, light seconds |
|---|---|---|
| `shadPS4:GpuCommandProcessor` | 88% | 81% |
| `shadPS4:GpuCopy` | 84% (mostly idle spin) | 78% |
| `shadPS4:GpuRecorder` | 73% | 66% |
| Game `Job0`-`Job5` (Frostbite job workers) | 38-47% each | 39-43% each |
| Game main/render thread (`tid 35996`) | 30% | 30% |

The game submits its frames well ahead of the emulator's GPU threads. In heavy frames P is held up by B (ring
full), not by a lack of guest command buffers. **Answer to "does game work stall the command thread": no.** The
frame rate in cinematics is set by how many draws the game issues and how much each one costs the emulator.

## 2. No game-side cinematic frame cap

- The game never calls `sceVideoOutSetFlipRate` in the current logs. It opens VideoOut, sets one buffer
  attribute and registers one flip event. Pacing is the emulator's flip handling (flip on arrival).
- The 33.3 ms medians of the December 3 session in 2,500+ draw frames were presentation quantization before
  flip on arrival. December 5 runs with it on show 24-30 ms at the same draw counts, which tracks emulator cost.
- The only frame-rate knob found in the settings data is `MaxSimFps` (offset 0x30 of its settings object), a
  simulation-rate limit, plus `ForceVSyncEnable` (0x14C). Neither explains the 52-57 FPS cinematics.

So there is no cap to remove. The 55-57 FPS figure is per-draw emulator cost multiplied by the game's draw count.

## 3. What the game draws in a heavy frame

Draw logs classified by colour and depth target (first frame of each capture):

| Pass (targets) | Frame f16495 (2,353 records) | Frame f10524 (2,584 records) | Likely purpose |
|---|---|---|---|
| G-buffer, 5 MRT 1080p + D32 | 915 (39%) | 748 (29%) | Deferred opaque geometry |
| Depth only, D32 1080p | 205 (9%) | 516 (20%) | Z prepass (`ZPassEnable`) |
| R16F 512x256, 2 layers + D16, instanced x2 | 473 (20%) | 234 (9%) | Local-light shadows (16-bit) |
| Depth only, D16 2048x1024 | 276 (12%) | 239 (9%) | Sun cascades (two 1024² tiles) |
| R16G16F + R8 1080p, depth test on, write off | 185 (8%) | 211 (8%) | Velocity/motion vectors |
| HDR R11G11B10 1080p | 172 (7%) | 287 (11%) | Forward/transparent |
| R16G16B16A16F 768x432 + D32 | 0 | 154 (6%) | Reduced-resolution scene view (planar reflection candidate) |

Pass order in f10524: 768x432 view → depth prepass (502) → local-light shadows → sun shadows → G-buffer (761) →
velocity (211) → forward/HDR → post.

Depth state per pass (`dc=[zEnable zWrite fFunc]`, reverse Z with GEQUAL): the prepass writes depth with
GEQUAL, and **the G-buffer pass also tests GEQUAL and writes depth**. The G-buffer does not rely on an EQUAL test
against the prepass. Without the prepass, the G-buffer still produces the same depth and colour. Only GPU overdraw
changes, and the GPU has headroom in these frames (about 10-15 ms busy against 19 ms frames).

Each draw in the 512x256 pass is instanced twice (one per array layer). A compute pass (64x32 groups of 8x8)
then filters both layers in place. One draw reads the result into an R16G16F 256x4 target. That matches a
filtered (exponential) 16-bit local-light shadow map (`LocalLightShadow16BitEnable`,
`LocalLightShadowFilterQuality`). The identification is a hypothesis. Spotlights are an anthem and intro feature,
which fits this pass reaching 20% of draws in some cinematic frames.

## 4. How the engine exposes its render settings

Frostbite keeps one live object per settings class and registers it with a settings manager:

- **Manager:** global pointer at `eboot + 0xBBDB0D0`. The lock is at `+0x70` (lock `0xDF5C40`, unlock `0x8D90830`).
  A hash map keyed by the settings class's TypeInfo address sits at `+0xC8` (buckets) and `+0xD0` (bucket
  count). Each node is `{key, object, next}` at `+0x00/+0x08/+0x10`, and the bucket index is `key % count`.
  Found in the function at `0x704C5B0`, which formats `"WorldRender.Enable %d"` and
  `"ShaderSystem.FlushEnable %d"` from the live objects.
- **TypeInfo keys:** WorldRenderSettings `eboot + 0xA9A11A8`, ShaderSystemSettings `eboot + 0xA9A0478`.
- **Field offsets** come from the TypeInfo field descriptors. They are built as `lea name; mov r64, packed`
  pairs, where `packed = offset << 48 | flags << 32 | name hash`. Read them with the scratch tool described in
  section 7.

WorldRenderSettings fields relevant to draw count (all bools unless noted):

| Field | Offset | Effect when off |
|---|---|---|
| `Enable` | 0x226 | (anchor, read by `0x704C5B0`) |
| `ZPassEnable` | 0x268 | Drops the 1080p depth prepass |
| `FullZPassEnable` | 0x1DD | Full instead of distance-limited prepass |
| `PartialZPassEnable` | 0x203 | Distance-limited prepass (`ZPassDistance`) |
| `ForegroundZPassEnable` | 0x25B | Foreground prepass |
| `OccluderMeshZPrepassEnable` / `...DrawEnable` | 0x220 / 0x237 | Occluder-mesh prepass for culling |
| `DynamicEnvmapEnable` | 0x235 | Dynamic environment map |
| `MotionBlurEnable` | 0x202 (flag 0x2000) | Motion blur (visual change) |
| `ShadowmapResolution` (int) / `ShadowmapQuality` | 0x144 / 0x50 (other class) | Sun shadow cost (visual change) |

The engine reads these settings while rendering, so a live write should apply on the next frame. That is
inferred from Frostbite's design and still needs checking in this build.

`/data/commandline.txt`, then `/app0/commandline.txt`, is read at boot (`0x5EF5EBE`). It is split on whitespace
into the game's argv vector (`0xBA24970`/`0xBA24978`). Settings may be accepted from it (`-WorldRender.ZPassEnable
false`). The argv consumer has not been traced, so this is unconfirmed.

## 5. CPU pipeline as designed

- Threads: `Game:Main` (boot, about one core for about 2 s), `GameSimulationLoop` and `RenderLoop` (named only
  while the match loads), six Frostbite job workers `Job0`-`Job5` (the PS4 exposes six to seven cores to games),
  plus `ConcurrentExecutor_global_0` for background work.
- In-match the job workers run at about 40% each. The game side has about 3.5 cores of slack on this 8-core
  machine. Changing job counts or game CPU work will not raise cinematic FPS while the emulator's GPU threads
  are the limit.

## 6. Loading: would decompressed Frostbite archives help?

Match load in session `20261205-152410` (seconds 100-104): about 380 MB read from the CAS files in about 3.5 s.
The job threads ran at 1.1-2.1 cores, and the read rate peaked at 220 MB/s. The 513 ms frame at the end of the
load is the emulator's texture upload burst (image creation, guest copies), which is a known emulator-side cost.

Oodle Kraken decodes at about 1 GB/s per core. 380 MB of compressed input is about 0.4-0.8 core-seconds, spread
over six workers: **at most about 0.1-0.2 s of wall time per match load**. Storing the archives decompressed would
roughly double the data on disk and the bytes read. It would also need rewritten CAS/TOC catalogs (the
font-patch mechanism) and risk the installation. **Not worth doing.** Measured boot and load time sits in emulator
startup (red-zone analysis, pipeline warm-up) and texture creation, both already being worked on separately.

## 7. Tooling used

- `tools/hms-investigation/tools/typeinfo` (`tidis`, Iced): disassembly around string references,
  `--range A B`, and `--fields Class` (last 90 descriptors only).
- Scratch `fieldoff` helper (same base): for each field name, every `lea` to it and the next packed descriptor
  (offset, flags, hash). Worth adding to the typeinfo tool if this line of work continues.
- Draw-log pass classifier: groups `dl` records by `rt*`/`db` targets and depth state. It is a short Python
  script and would fit under `tools/`.

## 8. Proposed next steps, in order (none started)

1. **Prepass off (`WorldRenderSettings.ZPassEnable`, `0x268`).** Removes 9-20% of draws in heavy frames. At
   about 6.9 µs per draw on B, that is about 1.4-3.6 ms per heavy frame, enough to move 19 ms frames to roughly
   16-17.5 ms. The G-buffer already writes depth with GEQUAL, so the image should be identical. Implement it as
   a small emulator-side Frostbite settings override: find the object through the manager map, verify the
   expected default, write the byte, and re-apply if the game resets it. Wire it to the in-run A/B arm so one
   CPU-vs-CPU run measures it against the same scenes. **Prediction for the one test launch:** with the arm on,
   1080p depth-only draws drop to about 0 and frames with 2,500+ draws get faster by about 1.5-3 ms. GPU busy
   rises a little. No visual difference in screenshots.
2. If 1 holds, check the occluder-mesh prepass (`0x220`) the same way. Off may increase draws if culling depends
   on it, so measure draws as well as time.
3. Confirm the local-light shadow hypothesis (pass size, layer count, settings), then look for duplicated caster
   work: the same player meshes in local-light, sun-cascade, prepass, G-buffer and velocity passes. A caster
   cache (`LocalLightShadowCacheEnable`) only helps static casters.
4. Treat lower-quality settings (crowd NIS LOD, shadow resolution, reflections) as an owner choice. They would
   cut draws but change the image.

## Result (Dec 10): depth prepass off, spotlight shadow cache on

- **Live values** (`NHLPORT_DIAG_GAME_SETTINGS=1`): `ZPassEnable=1`, `LocalLightShadowCacheEnable=0`, `ShadowOcclusionCullingEnable=0`, `FrustumSilhouetteCullingEnable=0`. Cinematic cuts turn spotlight shadows on and raise the rink-glass reflection scale from 0.5 to 1.0. That is where the 2,500-3,800-draw frames come from.
- **Per-draw emulator cost does not change between runs** (bind thread about 6.3-7.3 µs per draw, GPU about 4-5 µs per draw), so frame time follows draw count.
- **In-run A/B** (`NHLPORT_GAME_SETTINGS_SET/_FIXED/_AB`, settings rewritten live every 20 frames, steady frames only):
  - Shadow-occlusion and silhouette culling: 0-5% fewer draws. Not worth shipping.
  - Shadow cache: about 12% fewer draws in heavy scenes.
  - Prepass off, with the cache held on: heavy scenes went from 2,571 to 1,917 draws (−25%). Median frame went from 18.8 to 16.95 ms and p90 from 24.7 to 20.1 ms. The share of frames over 17.5 ms fell from 66% to 40%. Gameplay frames did not change.
  - Flipping either setting mid-run costs a hitch of about 10 frames. That is why it ships as a fixed patch.
- **Where the game reads the settings** (hardware read-watch, `NHLPORT_DIAG_SETTINGS_WATCH=2`): every frame, the render loop copies the live settings field by field into its own copy.
  - ZPassEnable is read at `eboot+0x72f99f4` (`mov al,[rsi+268h]`).
  - The shadow cache flag is read at `eboot+0x72f87dc` (`mov al,[r14+609h]`).
  - No game code writes either value after start-up.
- **Patch:** `game_patches/nhl24.xml` "Depth prepass off, spotlight shadow cache on" (01.00 only) turns those two loads into constants.
  - A draw log from a patched run shows no prepass pass (16 depth-only draws, against 200-500 before).
  - The match ended cleanly and the screenshots look normal.
  - A 01.60 entry still needs the 1.60 eboot.
- **Known diag issue:** a draw-log capture (`captures/frametrace`) with the bind thread on crashes in `GpuBind`. Capture with `NHLPORT_BIND_THREAD=0`.

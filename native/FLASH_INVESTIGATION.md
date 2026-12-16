# False-colour flash investigation (2026-12-15)

Symptom: for 2-5 frames the whole 3D frame turns cyan/magenta with alternating horizontal lines;
skaters stay recognisable, the score HUD is normal (HUD is drawn after HdrToSdr).

## Captures (60 Hz CPU-vs-CPU, consecutive-frame window capture, scan-ice.py noise score)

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

The flash stopped reproducing from about 17:40 on, on every build including clean main, so its
trigger is not in the diagnostic code. Config, frozen user snapshot and pipeline cache are the
same; no pipeline compiled near any flash frame. Image churn is similar in flashing and clean runs.
Unconfirmed candidates for the trigger: VRAM budget at startup (texture-cache GC thresholds are
computed once from it), other GPU load on the machine, match flow.

## What the traces established

- HdrToSdr samples a persistent 32^3 LUT. Async compute queue 1 rebuilds it every few frames
  (~3,600 times / 5 min) with ColorCubeInterpolateCS (dispatch 1,11,33) followed by
  ColorCubeResample (our hash 0x97428c32, dispatch 1,16,32) in the `colorCorrection` pass
  (cloud Q22, Q23).
- Interpolate reads 1..16 grading LUTs (33^3, persistent, e.g. 0x10d4670000/0x10d4707800) and
  writes a transient 33^3 A2B10G10R10 volume at 0x1100000000 (tile 19, 0x38400 bytes) as a
  storage image. Resample samples that volume and writes the 32^3 LUT.
- 0x1100000000 is the start of a frame-graph transient heap: the same frame places a 1920x1080
  D32S8, R8, B10G11R11 mips and a 0x3f48-byte compute storage buffer (shader 0x2c569595) there.
- Normal cycle, every one of ~7,000 traced builds: `Bt src 0x40 -> Bs dst 0x4c -> R (refresh
  from buffer, overwritten by the dispatch) -> Bt dst 0x48 -> L`. Nothing ran between the two
  dispatches in any traced run (none of those runs flashed).
- In life4 the flash window lines up with the LUT build pair at GPU frames 9593/9594, and the next
  pair (9602/9603) ends it. That is consistent with a bad LUT build but not proof, since builds
  happen every few frames.
- Ways the volume can be wrong in the emulated path (code audit, not yet observed): a buffer
  descriptor starting at the volume base marks the whole volume GpuDirty and the next sampled bind
  re-detiles all 0x38400 bytes from a buffer that never held its data; an alias free/recreate
  between the two dispatches; GC eviction of a GpuModified image that is also Dirty.

## Corrections and checks after the cloud's 7:30 PM note

- Five flashes, not six (base1 1, tracked1 1, life3 2, life4 1).
- "Trigger outside the code" is not established: no flash frame was ever traced at the detailed
  (W/V/D/X/R, volume bind) level, and a cross-queue race that only shows under some GPU load fits
  the same table.
- Eviction (cloud check 5): in life3/life4 no image at 0x10d2eb0000, 0x10d2f5ac00, 0x10d4670000,
  0x10d4707800 or the 33^3 at 0x1100000000 was registered or unregistered within the windows
  around the three flashes (GPU frames 9560-9610, 10170-10225, 10690-10745). Negative.
- Camera cuts (cloud check 6): the 70 captures before the base1, life3 and life4 flashes are
  continuous broadcast-camera play, no cut, replay or scene change. Negative.
- Open: the 'L'/'Q' tags key on group counts (1,16,32) only, which GenerateMergePlanesLut shares,
  and HdrToSdr's t1 address was never logged, so "HdrToSdr samples the Resample output" is
  unproven. Next trace adds the shader hash to every (1,16,32) line and HdrToSdr's PS t0/t1 bases.
- Life3 boot also creates a 32x32 B10G11R11 image at 0x10d2ed0000 next to the A2B10G10R10 32^3 at
  0x10d2eb0000; one of them may be HdrToSdr's GenerateMergePlanesLut output.

## Reapplying the trace

`git apply native/FLASH_TRACE_DIAG.patch`, run with `NHLPORT_IMAGE_LIFETIME=1`; analysis scripts
scan-ice.py / flash-ice.py / pq-gap.py (scratch). Log: user/log/scene_passes.log.

## Separate open item

Pregame crowd (life7 captures 55-176): dots of light in the dark arena, then ~2 s of randomly
oriented white/blue sticks over the whole crowd. Resolved: Khat confirmed these are the designed
party glow sticks of the intro animation, not a bug. The Q24 transition-pose lead is dropped.

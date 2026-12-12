# Bind-thread cost plan (December 10, 2026)

## Where things stand

The patch release (depth prepass off, spotlight shadow cache on) and thread pinning are on main.

In CPU-vs-CPU matches, 1–2% of all frames are over 17.5 ms. The remaining slow frames are the heaviest ones, at about 2,800 draws. There `shadPS4:GpuBind` (B) needs about 17 ms per frame, at 5.4–5.8 µs per draw, while P, the recorder and the GPU stay under 16.7 ms. To hold 60 FPS at 2,800 draws, B has to fall to about 5.0 µs per draw, which is a 10–15% cut.

## Where B's time goes

Sampled on build `42e17e5b`, session `20261210-143849`, `NHLPORT_CP_SAMPLE_THREAD=bind`. The figures cover seconds with 40k or more draws per second; B was idle 44% of that time. Shares are of B's busy time:

| Path | Share | Main parts |
|---|---|---|
| `BindBuffers` → `ObtainBuffer` | 28.7% | Page re-protection after uploads, 13.1% (`UpdatePageWatchersForRegion` 9.5%, page mutexes 3.6%). Copy-worker enqueue and wake, 5.6%. `EnsureResident`, 1.9%. Copies, 1.9%. |
| `BindTextures` | 22.7% | `FindImage` 8.1%, self 4.6%, `FindView` 2.4%, `RefreshImage`/`UpdateImage`/portrait 2.9%, `GetBarriers` 0.9% |
| Command writer | 8.7% | `DescriptorHeap::Commit` 2.5%, driver 2.1% |
| Ordered ops (labels, readbacks, inline data) | about 15% | — |
| `BeginRendering`, `ResetBindings`, `PrepareRenderState` | about 9% | — |

Per heavy frame: about 500 guest write faults, about 1,200 pages (5 MB) uploaded, about 50 protect calls covering about 7,000 pages, and about 0.7 ms inside `VirtualProtect`.

## Already measured and rejected

The cheap levers do not move frame time:

| Lever | Result |
|---|---|
| Obtain memo (CP60-09a) | No gain |
| Copy batching (CP60-09b) | No gain |
| Protect batching (M04) | No gain |
| Pipeline/stream/fetch reuse | No gain |
| Protect gap cap, re-tested Dec 10 with pinning | 2 matches, in-run A/B at period 60: bind µs per draw +1 to +7%, frame time flat. Rejected again. |

## Plan

Every step sits behind its own `NHLPORT_*` switch with `ab` support and a verify mode. Each is judged by an in-run A/B on pinned CPU-vs-CPU matches: two runs, paired windows, at 2,000 draws or more.

### Step 1: stop re-protecting hot write-every-frame pages (target: the 13% share)

Pages that fault again soon after they were uploaded stay unprotected and CPU-dirty ("sticky").

- **What it saves:** the fault, the unprotect, the re-protect and the page-lock work.
- **What it costs:** to keep today's semantics, where data is read at the time the CP processes the draw, a sticky page is re-uploaded on every obtain.
- **What has to be measured first:** obtains per sticky page per frame, and the extra upload bytes and copy commands. Extra copies can break render passes, so this decides the design.
- **Design A**, if each page is obtained only a few times per frame: always upload.
- **Design B:** hash the page and upload only when it changed.
- **Rules:**
  - Only pages without GPU-written data become sticky.
  - A GPU write ends stickiness.
  - Stickiness decays every few hundred frames.
- **Verify:** sticky uploads are compared against the protected path's result. 0 mismatches over a full match is required.

### Step 2: repeat-binding fast path in `BindTextures` (target: about 12% of the 23%)

When a slot binds the same image and view as the previous draw, and nothing invalidated it, skip `FindImage`/`FindTexture`/`FindView`. That means the same image-set generation, the image not dirty, and no rebind pending. `Transit` and the usage flags still run.

- **Measure first:** the per-slot repeat rate, using a counter added to the same build as step 1.
- **Verify:** run the full path as well and compare the image ID and view.

### Step 3: only if steps 1 and 2 fall short

Run the per-draw texture and buffer resolution in parallel on two bind threads. The texture and buffer caches interact (`ObtainBufferForImage`, texel buffers, image invalidation from buffer writes), so this carries the highest correctness risk. It is planned only with numbers from steps 1 and 2.

## Gameplay checks

None needed until a step is a candidate for default-on. After that, one full CPU-vs-CPU match per candidate checks screenshots for missing or stale geometry, which is what sticky pages would get wrong.

## Results (December 10, 2026)

Both steps were sized with diagnostic counters in one match each. Neither was built.

**Step 1 is rejected.**
- Per heavy frame, about 400 pages are uploaded, and only about 40 of them are hot, meaning uploaded again within two frames.
- Hot pages sit inside large buffers that are obtained about 80,000 page-times per frame.
- Always uploading them, or hashing them, would cost far more than the re-protection it saves.
- The re-protect time is the `VirtualProtect` syscall itself, about 78% of `UpdatePageWatchersForRegion`. It comes mostly from pages written once, which have to be re-armed to catch their next write.

**Step 2 is rejected.**
- 47% of texture bindings repeat the previous draw's image view in the same slot.
- The texture memo already serves 90% of `FindImage` lookups, though, and a repeat still has to touch the image (LRU), check its dirty state and find its view.
- What a fast path could skip is about 3% of bind-thread time. That is not worth a second cache with its own invalidation rules.

**Conclusion.** No single lever left on the bind thread is worth more than about 3–5%. The remaining options are:
- Step 3, parallel texture and buffer resolution: high risk, an estimated 10–13%.
- Fewer draws in the heaviest scenes, which changes visuals. Rink-glass reflections are about 300 of the roughly 2,800 draws in a cinematic frame (the 768x432 pass).

## Game-side passes and whole-draw caching (December 10, 2026)

**Whole-draw or command-buffer caching is ruled out.** Across consecutive captured frames, under 1% of draws reuse the same constant, vertex and index buffer addresses, because the game ring-allocates them every frame. Caching recorded draws or command buffers would almost never hit.

**Planar reflections are the largest remaining game-side cost.** Live values are `MaxLocalPlanarReflectionCount=5`, `MaxContinuousLocalReflectionUpdate=unlimited`, `LocalPlanarReflectionSupersampleEnable=1`, and `PlanarShadowmapResolution` 800x450 (the 800x450 R8G8 pass, about 45 draws). In-run rotating A/B, period 40 frames, 240 s CPU-vs-CPU match, steady frames only:

| Scenes (baseline draws) | Setting | Draws | Bind thread ms | Frames over 17.5 ms |
|---|---|---|---|---|
| 2,000 or more (11 cycles) | game values | 2,258 | 12.65 | 8.2% |
| | `MaxContinuousLocalReflectionUpdate=1` | 2,133 | 12.15 | 4.0% |
| | `LocalPlanarReflectionEnable=0` | 1,658 | 10.11 | 1.1% |
| Under 1,400 (gameplay) | game values | 877 | 6.25 | 0.7% |
| | `LocalPlanarReflectionEnable=0` | 731 | 5.46 | 0.9% |

- `PlanarShadowsEnable=0` removes only about 45 draws.
- `LocalPlanarReflectionLodScale=0.1` changes nothing.
- Turning planar reflections off removes about 600 draws (27%) in heavy scenes, which is the 960x540 and 768x432 scene views. It is a visual change.
- The open question is whether a lower `MaxLocalPlanarReflectionCount` keeps the main ice/glass reflection and drops the rest. Testing it needs screenshots.

## Rejected Dec 10 (later the same day)

- **Texture-lookup prefetch thread (`NHLPORT_BIND_PREFETCH`).** A helper thread resolved texture bindings through the lookup memo for queued draws, using a sequence lock per memo entry and the image-set generation check on use.
  - Verify: 0 mismatches. 1.6% of prefetches went stale.
  - The helper served 23M lookups, about all of the on-arm hits.
  - Two in-run A/B matches: bind µs per draw at 2,000–2,500 draws was −17.6% [−32.5, −2.8] with 7 pairs, then +0.5% [−3.0, +4.0] with 17 pairs. Frame time flat.
  - The profile's `FindImage` self time was not the memo compare. Reverted.
- **`MaxContinuousLocalReflectionUpdate=1` held from boot.** The game sits on "Setting up game" forever: twice, at 60 fps with no errors. Loading appears to wait for reflection updates. It cannot ship as a patch.

## What a restructure could realistically deliver (research, no launches)

Model built from 36,738 measured frames: three pinned CPU-vs-CPU matches with per-frame stage times for the command processor, recorder, bind thread and GPU busy. A frame counts as "slow" when any stage is 16 ms or more. The bind thread is scaled down while every other stage is left as measured:

| Draws per frame | Share of frames | Slow now | Bind −15% | Bind −30% | Bind free |
|---|---|---|---|---|---|
| under 1,500 | 87% | 0.9% | 0.8% | 0.8% | 0.7% |
| 1,500–2,000 | 6% | 4.0% | 3.3% | 2.9% | 2.5% |
| 2,000–2,500 | 5% | 7.1% | 4.3% | 3.5% | 3.4% |
| 2,500–3,000 | 1.6% | 29.4% | 9.4% | 9.4% | 9.4% |
| 3,000+ | 0.6% | 66.3% | 26.8% | 25.4% | 25.4% |

- A bind-thread cut of about 15% captures almost everything a bind-only restructure can give. Slow frames in 2,000+ draw scenes would roughly halve, from about 17% to about 7%. Going past 15% buys nothing more.
- The remainder is set by the command processor (about 14.3 ms) and recorder (about 14.6 ms) at 3,000 or more draws. Removing it means cutting per-draw cost in all three CPU stages: a renderer-wide rewrite measured in weeks, not days.
- Risk: no single bind lever measured today reached 5%. The costs are spread out and latency-bound, so a 15% bind cut is itself uncertain.

## Game-side settings still untested (no image change expected)

| Setting | Live value | Notes |
|---|---|---|
| `MeshCullTreeEnabled` (0x6AB) | 0 | Tested 2026-12-11 (in-match A/B, test root `cullab`, period 300): heavy-frame draws −14% (3,010 → 2,589), but heavy-frame p90/p99 worse (22.1/27.4 → 26.4/62.6 ms) and all on-ice frames unchanged (median 16.75 ms, 27.5% vs 28.1% over 17.5 ms). Rejected. |
| `MeshCullGPUEnabled` (0x5FF) | 0 | GPU cluster culling. Cuts GPU triangles, not draw count. Not useful here. |
| `BatchedDispatchesEnabled` | unknown | Class and offset not yet found. Batches compute dispatches (about 170 per heavy frame). |
| `ShaderInstancingMethod` | in use | Instancing is already active (G-buffer averages 11–38 instances per draw). No setting merges more. |
| `MeshDrawCountLimit` | unknown | A cap. It would drop geometry, so it's ruled out. |

# Agent handoff

Updated November 27, 2026, evening ET. **The owner has authorized the threading implementation (T0, T1, T2 and follow-up evidence-driven work); do not wait for approval to start any stage.** Read this first, then `PERFORMANCE_TASKS.md` (task registry), `RENDERER_ARCHITECTURE.md` (threading contracts), `PERFORMANCE_FINDINGS.md` (evidence) and `PERFORMANCE_ROADMAP.md` (plan, including the proposed threading work). Do not restart the investigation: the baseline, the noise level, the profiler and the bottleneck attribution are done.

## 0. Current state (December 5, 2026, CP60)

- **Branch:** `performance/transition-60`. The CP60 head is the commit that adds this section, on top of `e7bbedf8` (copy-worker launch scripts) and `967eeff2` (07f). Code at `967eeff2`.
- **Staged:** `release\nhl24.exe` SHA-256 `F03803D1E7258A3A68A925DAF11D4D714564AF1B2FFB383CD26F18F11041C06A`, built from `3d164b29` (CP60-08). Backups are in `release\backup\nhl24_b1e7493a.exe` (CP60-07, worker off by default) and `nhl24_eaea73a4.exe` (CP60-02b).
- **Defaults:**
  - Recorder on (`NHLPORT_T1_RECORDER=0` turns it off).
  - Flip on arrival on (`NHLPORT_FLIP_ON_ARRIVAL=0` turns it off).
  - Copy worker on (CP60-08; `NHLPORT_GUEST_COPY_WORKER=0` turns it off). Its idle spin is 256 pauses.
  - CP60-03/04/05 reuse switches (`NHLPORT_OPT_PIPE_REUSE`, `NHLPORT_OPT_STREAM_REUSE`, `NHLPORT_OPT_FETCH_MEMO`) off and rejected; no gain.
  - `NHLPORT_OPT_STREAM_COPY` off and rejected.
- **Copy worker (CP60-07, RENDERER_ARCHITECTURE §T1-04):**
  - The worker moves read-only stream copies to `shadPS4:GpuCopy`: −2.4 µs/draw on the command thread (1000-1500 draws). Verify gave 0 mismatches in 39M automated copies and 80M in the owner's run across all scenes.
  - `NHLPORT_GUEST_COPY_WORKER_VERIFY=1` checks every copy against an enqueue snapshot.
  - `NHLPORT_GUEST_COPY_UPLOADS=1` (stage 2) is rejected: 690 mismatches from a non-faulting writer, and only −0.23 µs/draw.
- **Launchers:**
  - `tools\run_cp60.cmd` (control);
  - `tools\run_cp60_worker_verify.cmd` (worker + verify);
  - `tools\run_cp60_worker.cmd` (worker).
  - All set `NHLPORT_DIAG=1` and `NHLPORT_DIAG_FRAMES=1`.
- **Next:**
  1. The owner plays the verify launcher, then the worker launcher, covering intro, anthem, ice entry, faceoffs, a goal with celebration and replay, and pause and menus.
  2. Analyse the verify mismatches per scene, and the transition-window frame delivery and µs/draw against run `20261205-060417`.
  3. Decide on worker default-on.
  4. Optionally, identify the stage-2 non-faulting writer: aliased direct-memory mappings or HLE backing writes in the 0x10de0xxxxx region.
- **Automated runs:** `tools\start_cpu_match.ps1 -FrameDiagnostics` with roots from `tools\make_test_root.ps1`. Check free VRAM (`nvidia-smi`) first. A log monitor must not hold the runner's log file open: Add-Content fails and stops the runner.
## 0t. Camera-transition 60 FPS mandate (TR, Nov 29) — read first

- **Mandate:** `CAMERA_TRANSITION_60FPS_PLAN.md`. Task states in `PERFORMANCE_TASKS.md` (TR block).
- **Branch:** `performance/transition-60` = `performance/redzone-startup` `a8bf2a05` + snapshot `d7fe6cbc` (the uncommitted tree behind staged build `2c32a69d`: padding-alias reuse in `FindImage`, diagnostics off by default, `Diag::Enabled()` gating) + merge of `performance/t1-recorder` `9a604fe1`. The same snapshot is also kept as `wip/release-2c32-snapshot` for the image-overlap work.
- **Known-good build kept:** `build/known_good/redzone-startup_2C32/` (`nhl24.exe` `2c32a69d…`, `launcher.exe`, `nhl24.map`). To restore, copy both exes over `release\`.
- **Diagnostics are off by default** in this tree; every perf launcher must set `NHLPORT_DIAG=1`.
- **Recorder** stays default off (`NHLPORT_T1_RECORDER=1` turns it on).
- **Staged (TR-04):** `release\nhl24.exe` = `build\nhl24.exe` SHA-256 `cd8f0ffd84279b4e65a65b2d1119d17e94ecf72321855b681c3308861f06e08a` from `6f8eb0ed` (`# port:` `6f8eb0edd-dirty`; only `perf_report.py` was uncommitted). Launcher `d057d344…`. Copy kept in `build/known_good/transition-60_cd8f/`.
- **Baseline transition report:** `build/tr_work/baseline-20261129-132854/transitions_report.txt` (logs archived there). Findings vs plan §2: 14 windows (24 only with a 55 FPS threshold and no merging); cadence mostly light/heavy alternation (gap 1: 34%, 2: 33%, 3: 16%), not a clean three-frame cycle; the 5.3 MB heavy refresh only in the ice-entry window (others ~256 KiB). CP 91.4% in windows (93.1% in seconds < 58 FPS) vs 80.5% normal; 9.84 µs/draw in windows. P99.9 66.8 ms. The "≥ 58 in every window" gate needs fixed time spans to compare builds; use the share of ≥ 25 ms frames and CP µs/draw.
- **Checkpoint-3 build staged:** `nhl24.exe` `2c2a3f9a0eb29b40b77cdf4762312fb1fc9e8eeabca358f7ba9b3a7372a4c53b` from `62a6ead3` (memo on by default; P2-D/F/G/H all default off). Copy in `build/known_good/transition-60-p2_2c2a/`. Launchers `run_transition_p2_verify.cmd`, `run_transition_p2.cmd`, `run_transition_p2off.cmd`. GPU timestamps add a `gpu_exec_ms` column, so the frames CSV is moved aside to `nhl24_frames.until-<id>.csv` once when the switch first turns on.
- **TR-07 staged (superseded):** `nhl24.exe` `b5ceb019a3776b0dbd6ef69fb21ee5c2339c4040ad449ca59053c007dfcf10c8` from `0c84536a` (P1-A/B/C, all default off). Copy in `build/known_good/transition-60-p1_b5ce/`. Launchers: `run_transition.cmd` (P1 off), `run_transition_p1.cmd` (memo + host stream copies on), `run_transition_p1_verify.cmd` (verify + protect stats; not for timing). Patches and worker notes in `build/tr_work/p1/`.
- **Done (was next):** TR-05 owner checkpoint (standard run with `tools\run_transition.cmd`, then 5-min profile with `tools\run_transition_profile.cmd`), then TR-06 from the profile.
- **Codex was running on this machine** when the snapshot was taken; the uncommitted 2C32 work is now on `wip/release-2c32-snapshot`, and the working copy is on `performance/transition-60`.

## 0s. R-STARTUP working status

- Branch `performance/redzone-startup` starts at `adbe8cd7`, the requested renderer branch tip (a handoff-only commit after `5e0eef5c`). The T1 branch remains separate.
- Staged `release\nhl24.exe` and `build\nhl24.exe` SHA-256 `8084f2beab58e4f4c8fe4e7934bd2f04d07d33d4894ef4085d47467d25604796`; generated version `4ba18bdfa-dirty`. This replaces T1 build `8854aa46…` from `4984c364`; rebuilding `performance/t1-recorder` restores it.
- Parallel checkpoint `20261128-173645`: static patching 14,525 ms; first frame 26.941 s; digest `a9b6177463170c12`. The serial log on disk is older and cannot establish identity. Owner played part of a match, not the full acceptance run. Pipeline warm-up took 8,473 ms. Phase timers and re-decode count added and staged for a new paired checkpoint; parallel log saved under `build/rz_work/`.
- Automated serial/parallel startup checks Nov 29: 18,805 / 12,405 ms patching, identical digest `a9b6177463170c12` and all counts. Parallel phases: 5,888 ms decode, 6,506 ms apply, 3,219 batches, zero serial re-decodes. First frames 41.433 / 58.834 s on hidden automated runs; pipeline warm-up 4,535 / 27,342 ms, so these are noisy startup comparisons. Speed gate missed; default stays serial. Logs in `build/rz_work/`. Use PowerShell for future launches; redirect stdout and stderr to avoid blocking on the inherited pipe.
- Three further parallel starts: patching 13.775 / 14.182 / 14.200 s, decode 6.423 / 6.634 / 6.593 s, apply 7.337 / 7.521 / 7.602 s, matching digest and counts; pipeline warm-up 6.075 / 2.583 / 2.459 s. Details in `PERFORMANCE_FINDINGS.md`; logs in `build/rz_work/repeat_*`.
- Byte-validated skip of redundant decode is implemented, reviewed, built and staged (`fe4ad87e3e48956ecee20c999fb909a900bf69bf1e5230353746776dfb6a913c`); paired serial/parallel patch times 17.248 / 10.113 s with matching digest and counts. Parallel apply fell to 3.498 s; decode is 6.607 s. Target and gameplay/memory gates remain open; default stays serial. Investigate decode allocations and traversal next.
- Visited-set optimization staged: SHA-256 `3a7f64521a87f48e600bf821419fc4f232228f53b3791dc5a4553123fac53043`. One parallel run: 9.118 s (5.744 decode / 3.364 apply), digest/counts match prior serial. Speed, memory and full-match gates remain open; parallel remains opt-in.
- Direct-map decode experiment staged SHA-256 `8f045e27de5e57de73f8274c048b0c1a257be12aaba5efa14320f2a929356195`; one parallel run 8.898 s (5.568 decode / 3.280 apply), matching digest/counts. Improvement over preceding 9.118 s run is within unknown noise. Speed goal, memory and full-match gates remain open; default serial.
- Follow-up larger batches, worker cleanup and map insertion hints did not reliably improve total time and were reverted. Restored staged build SHA-256 `2c64731b93959454b514eeafc3f2885a91eb501be3c032b1746f1e2fa8ebe762`, built from source `758dabc8`. Memory samples were whole-process only, not a bound on extra allocations.
- Compact no-effect function path staged SHA-256 `21b823901161612992a0cb828e7e45c4bccf5795d33c27a41acf0119f87f72b7`: serial 17.741 s; parallel 6.781 / 6.526 / 6.501 s, matching digest/counts. Decode ~5.83 s; apply ~0.66 s. 303,853 compact functions. Speed, memory and full-match gates remain open; default serial.
- Latest staged SHA-256 `627ac0163de1414c66ef985046215e36643fcb4a8dd8713b5b2b94b39806ec93` (256 KiB batches): three parallel patches 4.084 / 4.149 / 4.113 s, identical digest/counts vs prior serial 17.755 s. 192 KiB paired first frame 10.917 s parallel / 23.497 s serial. The latest build still needs paired serial/first-frame validation, full-match gameplay and peak extra-memory measurement. Default stays serial until all gates pass.
- Final same-binary pair `20261129-035528` / `035601`: serial 17.457 s / parallel 4.211 s static patching (24.1%); first frame 23.168 / 10.691 s; digest/counts match. Next: full match with parallel enabled and peak extra-memory measurement. Do not enable by default or merge until all gates pass.
- Owner completed the CPU match in session `20261129-045451`. The process exited after cache dump and play-time update, with no fatal exception in the log. Parallel patching took 4.523 s and first frame was 11.607 s. Digest `a9b6177463170c12` and all patch counts match the serial baseline. The only additional error site versus the two saved comparison logs was one renderer image-overlap error, also present in older diagnostic sessions. Visual status was not reported. Peak extra memory remains unverified and parallel remains opt-in.
- Owner authorized default-on after the match. Staged SHA-256 `dfbba427edbd067e8d6b09c96860dbdfa21174dcc1b2a112331de4209663a0cd`. Default startup verified at 4.107 s patching with matching digest. `NHLPORT_REDZONE_PARALLEL=0` selects serial. Peak extra memory remains unverified.
- First-frame CSV confirms 8.191–10.217 s before the red-zone change and typically 24.279–26.860 s afterward; session `20261128-162921` took 21.097 s.
- R-01 audit, R-02 instrumentation, R-03 implementation and R-04 review are complete by inspection. Jump-table reads trigger serial re-decode when they may overlap earlier functions in the batch; parallel mode is limited to the initial executable. Default remains serial pending verification. Peak memory and cross-run digest identity are unmeasured.
- R-05: incremental Windows build and staging succeeded on Nov 28 at 17:33; matching hashes and required binary strings verified, no warnings in changed source files. The configuration log contains dependency warnings and a missing VC++ redistributable packaging warning. A clean rebuild was not performed. `NHLPORT_REDZONE_PARALLEL=1` enables the experimental path for the initial executable; `=0` is default. `NHLPORT_REDZONE_DIGEST=0` skips digesting. Next: investigate serial apply and decode costs; user authorized PowerShell launches and requested no new command launchers. R-08 disk caching is deferred.
## 0r. Startup regression mandate (Nov 28, evening)

- Time to first frame rose from 8–10 s to 24–27 s at `adb7ff53` (red-zone protection always on). The main thread statically analyses and patches the whole eboot on one thread at launch.
- **Mandate:** `REDZONE_STARTUP_HANDOFF.md`. It covers the parallel decode/analysis, a serial patch phase, a digest-identity gate, workers W1–W3 plus QA, and the owner checkpoint.
- **T1 recorder work** is on `performance/t1-recorder` (not merged). Its status is in that branch's `AGENT_HANDOFF.md` §0a. The staged build `8854aa46…` comes from it.

## 0a. T1-03 session status (Nov 28, afternoon)

- **T1-03.0 re-verified:** HEAD was `5e0eef5c` (the handoff-doc commit on top of `e5d0a816`); touched files clean with `core.autocrlf=true`; `build` and `release` `nhl24.exe` both `8ed3b057…`.
- **Branch:** all T1-03 work is on `performance/t1-recorder` (from `5e0eef5c`). Do not merge back before T1-03.7 is VERIFIED.
- **T1-03.1 spec:** `RENDERER_ARCHITECTURE.md` §T1-03 (commit `7a204c7f`). Ownership change: `DynamicState::Commit` moved to W2 (it lives in `vk_scheduler.cpp`).
- **Launcher:** `tools\run_t1_recorder.cmd` sets `NHLPORT_T1_RECORDER=1`.
- **Done:** .2/.4 (W2: `vk_command_stream.*`, scheduler drains, metrics), .3 (W3: templated draw tail), .5 QA (no blockers; 3 should-fix applied in `4f103d54`), T1-A + lifetime audit (W5, `PERFORMANCE_FINDINGS.md`). Worker notes and the QA review are in `build/t1_work/` (untracked).
- **Staged build (T1-03.6):** `release\nhl24.exe` = `build\nhl24.exe` SHA-256 `e925001e…`, built 4:07 PM Nov 28 from `4f103d54` (`# port:` reads `4f103d54b-dirty`). Clean build, no compiler warnings, hashes match, `NHLPORT_T1_RECORDER` / `T1 recorder:` / `shadPS4:GpuRecorder` strings present. Recorder **off** by default; the default launcher runs the inline path.
- **T1-03.7 first attempt (4:10 PM): crashed on 3 of 3 launches.** It is an access violation in `nvoglv64.dll+0xebac11` on `shadPS4:GpuRecorder`, while replaying a `pushDescriptorSetWithTemplate` packet (dumps `crash_1795900207/239.dmp`). The packet payload in the dump is sane: 20 entries, with aligned view, sampler and buffer handles. The driver faulted inside its own memory reached through one of them, which suggests a freed or concurrently changed object. A static audit found no immediate free (images and views are deferred to a completed tick; sampler GC drains), no stray recording, and no foreign-thread `draw_scheduler` use.
- **Bisect build staged:** `e8fe311f…` from `04368561`. `tools\run_t1_recorder_inline.cmd` replays packets on the command thread; `tools\run_t1_recorder_sync.cmd` replays them on the recorder thread but waits after each tail. Inline crash → packet encode/replay bug. Only sync crashes → cross-thread recording. Neither crashes → lifetime/timing between enqueue and replay.
- **Bisect result:** INLINE crashed too, so the cause was packet replay, not threading. The `pushDescriptorSetWithTemplate` replay passed a `const std::byte*`, which binds vulkan-hpp's `DataType const&` template overload and passes the address of the pointer as `pData`. Fixed in `4984c364` (cast to `const void*`); the disassembly of the staged build confirms the pointer itself is passed. Lesson for QA: a compile probe does not show overload *binding*; check the disassembly for ambiguous vulkan-hpp calls.
- **Staged:** `8854aa46…` from `4984c364`.
- **T1-03.7 run done** (`20261128-162921`); results are in `PERFORMANCE_FINDINGS.md`. FPS +4.7/+9.6/+5.7/+5.8 in the 1.5–2k/2–2.5k/2.5–3k/≥3k buckets, P99.9 50 ms, stable. µs/draw is 9.80 (−12.1%), which misses the 15% gate.
- **Next:**
  - (1) The 19.6 s frame at t ≈ 227 s was the command thread waiting on the **present fence** (logged 8–18 s), not the recorder. It is probably presentation blocked while the window was switched away. Waiting on the owner's confirmation.
  - (2) Spin: keep 30 µs (see `PERFORMANCE_FINDINGS.md`). Do T1-03.8 (fewer drains) before any lazy-wake change.
  - (3) A `NHLPORT_CP_SAMPLE` profile of the prepare side with the recorder on: `tools\run_t1_recorder_profile.cmd`, analysed with `tools/cp_profile.py` (demangle in the cloud container with `llvm-undname`). Faceoffs are still command-thread bound.
  - T1-03.8 (barrier/EndRendering packets) is low value: drains cost only about 1% of the command thread.
- **Merge back:** do not merge into `performance/cinematic-renderer-overhaul` until the owner decides. The owner plays one long Play Now / CPU game with `tools\run_t1_recorder.cmd`. Analyse per `T1_03_HANDOFF.md` §9 (`perf_report.py --session`, draws-per-frame table vs `20261128-*`; `T1 recorder:` lines; thread CSV `GpuCommandProcessor` vs `GpuRecorder`). Acceptance: ≥15% lower command-thread µs/draw vs 11.15, FPS above ±1.5 in the ≥2k buckets, P99.9 ≤ 67 ms, no new errors or hitch categories.

## 0. November 28 update (read first)

- **Staged build:** `release\nhl24.exe` = SHA-256 `8ed3b057…` from `5292578b`. Its `# port:` line reads `a9bf6573-dirty`.
- **Defaults now on:**
  - async readback (`NHLPORT_ASYNC_READBACK=0` off);
  - readback merge (`NHLPORT_READBACK_MERGE=0` off);
  - M01 spec reuse (`NHLPORT_OPT_SPEC_REUSE=0` off);
  - T1-03a tail binds (`NHLPORT_T1_TAIL_BINDS=0` off).
- **Rejected:** M02 (reverted) and T0-09.
- **T1-02 drain stats:** `NHLPORT_T1_DRAIN_STATS=1` (`tools\run_t1_drain_stats.cmd`). After T1-03a, 6.7% of draws are drained.
- **Next: T1-03** (bounded command stream and recorder thread). **Execution mandate, task queue, agents and QA gates: `T1_03_HANDOFF.md`.** See also `PERFORMANCE_TASKS.md` and `RENDERER_ARCHITECTURE.md` §T1. M03 and M04 are READY but need their own audits.
- **Comparing runs:** use the "FPS by scene weight (draws per frame)" table in `perf_report.py --session`, not the draws/s table. The owner plays one long Play Now / CPU game per checkpoint; the long baselines are the `20261128-*` runs.
- **Builds:** double-click `tools\build_and_stage.cmd` in File Explorer only after a zoom confirms the row. Double-clicking a `.py` opens an "Open with" dialog that blocks computer use.

## 1. Where things stand

- **Working copy:** `C:\github\nhl24pc-hilals` on the owner's Windows machine. It is the source of truth.
- **Branch:** `performance/cinematic-renderer-overhaul`, from `codex/renderer-upstream-fixes` at `d2d799b7`. HEAD is `d2ca6b51` plus these doc updates.
  - **Pushed** to `origin` (Khatrie/nhl24pc-Haj) on Nov 27. The device VM blocks `git push`, so push from the cloud container: shallow-clone `codex/renderer-upstream-fixes`, `git bundle create` the new commits on the device, fetch the bundle in the clone, and push.
  - Nothing is merged into `main`.
- **Remotes:**
  - `origin`: Khatrie/nhl24pc-Haj.
  - `upstream`: hilals/nhl24pc.
  - `hajdeo`: HajDEO/nhl24pc, fetch only, used for the port comparison.
- **Owner:** plays the game and reports when a run is done. Hardware: Ryzen 7 7435HS (8C/16T), RTX 4060 Laptop with 8 GB, 16 GB RAM, Windows 11.
  - The owner cares about cinematic FPS drops. Visual glitches have not been a problem; still check them after texture or binding changes.
- **The agent builds and stages itself.** It double-clicks `tools\build_and_stage.cmd` in File Explorer through computer use, which can only click in Explorer.
  - The script builds `nhl24.exe` and `launcher.exe` and runs `make_release.ps1`, which keeps `config.json` and the input `.ini` files.
  - Progress goes to `build\build_and_stage.log`; `build\build_and_stage.done` holds the exit code.
  - **Close the launcher first**, because staging overwrites `release\launcher.exe`.
  - The owner authorized closing the game and launcher for builds.
- **Do not touch:**
  - `release/user/config.json` and `release/user/input_config/*.ini`.
  - Untracked research folders under `tools/`.
  - Game data, saves and the shader cache.

### Staged build (current)

`release\nhl24.exe` = `build\nhl24.exe` (SHA-256 `9204b220…`), built 7:00 PM Nov 27 from the T0-06 commit (narrower readback dependencies).
- Checkpoint 1 (T0) results are in `PERFORMANCE_FINDINGS.md`: stable; GPU-thread readback waiting fell by about 54% per second; no FPS change measurable.

### Staged build used for checkpoint 1

`f982164d…`, built 6:43 PM Nov 27 from `64dfde29` plus the T0 review fixes; the review fixes were committed right after the build.
- Its `# port:` line reads `64dfde29-dirty`.
- A and B are on by default.
- Async readback was off unless `NHLPORT_ASYNC_READBACK=1` in that build. **Since T0-07 (Nov 28) it is on by default**; `NHLPORT_ASYNC_READBACK=0` restores the blocking path. T0-08 readback merge is also on by default (`NHLPORT_READBACK_MERGE=0` turns it off). Compare runs with the draws-per-frame table in `perf_report.py --session`, not the draws/s table. The owner runs one long game per checkpoint against the existing long baselines (`20261128-*`).
- `build\nhl24.map` belongs to this build.
- An independent review (T0-04) found no blockers; the two should-fix items are applied.

### Previous staged build

`release\nhl24.exe` = `build\nhl24.exe` (SHA-256 `ac8bd531…`), built 5:39 PM Nov 27 from source `d2ca6b51`.
- Its `# port:` line reads `cb799cc4-dirty`, because the commit was made after the build.
- It contains the CP sampler and optimizations A and B, all off by default.
- `build\nhl24.map` belongs to this build.

### Commits since the November 27 morning checkpoint (oldest first)

| Commit | Change | State |
|---|---|---|
| `882d2252` | Stacked diagnostic logs (`session` column, session markers, `tools/diag_sessions.py`, `perf_report.py --trend / --session / --list-sessions`) | Verified in game; old loose logs were moved aside as `*.until-*` |
| `30fd8026` → `8fdf1839` | Stream-copy reuse without hashing, then its revert | Rejected (see findings) |
| `cfd2219f`, `adb7ff53` | Red-zone crash fix and save-data fix ported from HajDEO v0.9.3. Red-zone protection is **always on**; the launcher and menu toggles are removed. | Run `20261127-171410` ended cleanly, no crash |
| `cd5d203a` | Incompatible pipeline cache is rebuilt; the old one is kept as `<cache>.old` (from HajDEO `b3e1c572`) | Not triggered yet |
| `b84c7935` | Host C++ exceptions are not treated as crashes (from HajDEO `b8d98a55`) | — |
| `6180ccfc` | Texture cache frees idle superseded aliases, for VRAM on 8 GB cards; the GC counts only real deletions (from HajDEO `6b08321a`, part) | Ran cleanly; no visual problems reported |
| `93cac446` | `build_and_stage.cmd` also builds the launcher | Works |
| `cb799cc4` | **GPU command-thread sampling profiler** (`NHLPORT_CP_SAMPLE=1`, `tools/run_cp_profile.cmd`, `tools/cp_profile.py`) and the linker map `build/nhl24.map` | Verified: 98,668 samples, 1.7% suspension |
| `d2ca6b51` | Exact optimizations A (`NHLPORT_OPT_STREAM_UNTRACKED=1`) and B (`NHLPORT_OPT_TEX_INFO_MEMO=1`); launchers `tools/run_opt_a.cmd`, `tools/run_opt_ab.cmd` | Measured: within noise (see §2) |

Earlier commits (profiling timers, pipeline-cache drain, crest cache, `make_release` keeping settings) are listed in `PERFORMANCE_ROADMAP.md` under Done.

## 2. What was measured

All numbers come from real owner sessions, stacked in `release/user/log`. Get them with `python tools/perf_report.py release/user/log --trend`.

| Session | Source | Switches | Avg FPS | CP µs/draw | Notes |
|---|---|---|---:|---:|---|
| `20261127-154844` | `fca8b5eb` | none | 57.6 | 11.54 | Baseline |
| `20261127-155502` | `fca8b5eb` | `DIAG_DRAW_PHASES` | 51.3 | 15.87 | Timers add about 4 µs/draw |
| `20261127-161744` | `30fd8026` | `STREAM_REUSE` | 53.0 | 14.19 | Rejected |
| `20261127-171410` | `adb7ff53` | none | 54.7 | 11.40 | Baseline repeat; with the ports |
| `20261127-172849` | `cb799cc4` | `CP_SAMPLE` | 53.8 | 12.22 | Sampler costs about 0.8 µs/draw |
| `20261127-174246` | `d2ca6b51` | `OPT_STREAM_UNTRACKED` | 56.1 | 11.65 | A: no gain |
| `20261127-174648` | `d2ca6b51` | A + `OPT_TEX_INFO_MEMO` | 56.6 | 11.24 | A+B: about 2%, at the noise limit |

- **Noise:** two baseline runs of the same draw path differ by 0.14 µs/draw. Treat less than about 0.3 µs as noise until more repeats exist.
- **FPS and slow seconds vary much more with scene mix**, meaning how many cinematics a run contains. CP µs/draw is the comparison metric.
- **Target:** cinematics hold 60 FPS only at about 4.6 µs/draw, against 11.4 now.
- **Where the time goes:** the profile summary, with stacks, is in `PERFORMANCE_FINDINGS.md` ("Command-thread sampling profile").

## 3. Immediate next actions

**Current checkpoint (after `4ecb3fda`):**
- P01: optimizations A and B are on by default; `NHLPORT_OPT_STREAM_UNTRACKED=0` / `NHLPORT_OPT_TEX_INFO_MEMO=0` restore the old paths.
- T0: asynchronous readback completion behind `NHLPORT_ASYNC_READBACK=1`, launched with `tools\run_async_readback.cmd`. The contract is in `RENDERER_ARCHITECTURE.md`.
- T1-01 (recording inventory) and S01/S02 (shader cache audit) are done; their results are in `RENDERER_ARCHITECTURE.md`.

**Next:**
1. ~~Finish the T0 review fixes, build, run checkpoint 1.~~ Done; T0-06 refinement built.
2. T1-02: command-stream contracts and drain counters (measure drains per draw before building the recorder).
3. ~~Run checkpoint 1 with the owner: a control run with the plain launcher (`release\launcher.exe`), and an experiment with `tools\run_async_readback.cmd`.
4. In parallel: T1-02 contracts and the S01/S02 implementation, on its own cache-bump checkpoint.

### Superseded (kept for history)

1. **Decide on A+B.** Both are exact, and the best run used them. Making them default on is harmless but worth at most 1–2%. Do it together with the next build.
2. ~~Wait for the owner's go-ahead before starting T1.~~ **Superseded: the owner authorized T0, T1 and T2 on November 27.**
3. **Pending small items:**
   - Shared-memory barrier port (needs a shader cache version bump and a one-time recompile).
   - Pipeline cache identity fixes, which can share the same version bump.
   - Pushing the branch.

## 4. Testing protocol

- **Settings:** FIFO, 1920×1080 windowed, RCAS on, `ignore_flip_rate` true. Check the `# config:` line is `same` in `--trend`.
- **Launching:** use the `tools\run_*.cmd` scripts to set switches. The launcher passes its environment to the game.
  - Always check the `# environment overrides:` line.
  - The `# port:` line names the build that ran.
- **Scene:** Be a Pro, including arena load, anthem, faceoff, goals and replays. Make sure several cinematics are in each run. F1 markers are optional.
- **Quitting:** the owner quits with Alt+F4. That is a clean shutdown, so the logs and the sampler file are written.
- **One request per decision:** batch runs into one message, for example a control run and an experiment run. The owner only plays and says "done".
- **Profiling:**
  - `tools\run_cp_profile.cmd` runs the sampler.
  - Analyse with `python tools/cp_profile.py release/user/log --map build/nhl24.map`. Run it in the cloud container for `llvm-undname`, or on the device with rough demangling.
  - The map must come from the build that ran; the next build overwrites it.
- **Logs stack across runs:**
  - A CSV header change or the 1 GiB cap moves the old file aside as `*.until-<id>.*`.
  - `NHLPORT_DIAG_APPEND=0` gives fresh files per run.
  - Older per-run archive folders still work (they read as session `-`).

## 5. Environment notes for agents

- **The device shell (`device_bash`) is a Linux VM**, with the repo mounted at `$HOME/mnt/nhl24pc-hilals`. It cannot run Windows tools; builds go through `build_and_stage.cmd`, as above.
- **Git in the VM:**
  - Use `-c core.autocrlf=true` on every command.
  - Set author and committer to `Khatrie` / `Fire666dev@gmail.com`.
  - Give status and diff explicit paths, because a repo-wide scan over the mount times out.
  - Git needs delete permission in the repo folder for its lock files; request it once per session.
- **Editing CRLF files:** read the bytes, replace `\r\n` with `\n`, edit, and write back with `\r\n`.
  - Apply upstream patches with `git apply --cached`, then `git checkout -- <files>`.
  - Write patch scripts to the cloud container, `device_commit_files` them into `build\`, run them, and delete them.
- **Per-draw cost:** `perf_report.py` computes CP µs/draw: the median over seconds with at least 40k draws of `GpuCommandProcessor cpu_pct × 10000 / (draws + dispatches)`.
- **Windows Error Reporting** is not readable; ask the owner for Reliability Monitor details if a crash happens.

## 6. Open risks and unfixed issues

- **Earlier unexplained crash to desktop** (106 s, build `091a7bfb`, 2112×2112 scene): it has not recurred. The red-zone fix may cover it.
- **Pipeline cache identity issues** (each fix forces one full recompile through a version bump):
  - The permutation index depends on visit order.
  - Preload omits the clip-distance discard fragment shader.
- **Driver cache autosave** may briefly hold the driver's cache lock. Disable with `NHLPORT_DRIVER_CACHE_AUTOSAVE=0` if hitches appear around saves.
- **The sampler** suspends the command thread at 500 Hz while it is on. Unwinding is lock-free, but use it only for profiling runs.

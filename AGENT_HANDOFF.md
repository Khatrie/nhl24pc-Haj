# Agent handoff

Updated November 27, 2026, evening ET. **The owner has authorized the threading implementation (T0, T1, T2 and follow-up evidence-driven work); do not wait for approval to start any stage.** Read this first, then `PERFORMANCE_TASKS.md` (task registry), `RENDERER_ARCHITECTURE.md` (threading contracts), `PERFORMANCE_FINDINGS.md` (evidence) and `PERFORMANCE_ROADMAP.md` (plan, including the proposed threading work). Do not restart the investigation: the baseline, the noise level, the profiler and the bottleneck attribution are done.

## 0r. Startup regression mandate (Nov 28, evening)

- Time to first frame rose from 8–10 s to 24–27 s at `adb7ff53` (red-zone protection always on), not because of T1. The main thread statically analyses and patches the whole eboot on one thread at launch.
- **Mandate:** `REDZONE_STARTUP_HANDOFF.md`. Work happens on `performance/redzone-startup`, branched from `performance/cinematic-renderer-overhaul`, not from this branch.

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

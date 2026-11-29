# Agent handoff

Updated November 27, 2026, evening ET. **The owner has authorized the threading implementation (T0, T1, T2 and follow-up evidence-driven work); do not wait for approval to start any stage.** Read this first, then `PERFORMANCE_TASKS.md` (task registry), `RENDERER_ARCHITECTURE.md` (threading contracts), `PERFORMANCE_FINDINGS.md` (evidence) and `PERFORMANCE_ROADMAP.md` (plan, including the proposed threading work). Do not restart the investigation: the baseline, the noise level, the profiler and the bottleneck attribution are done.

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

# Current performance handoff

Updated December 2, 2026. This is the current performance-work handoff. Earlier plans, task tables, worker assignments, build hashes, instructions and recommendations in other documents are historical where they overlap with this file. Project-wide instructions in `AGENTS.md` remain applicable. Keep historical reports as evidence, not as automatic instructions to run old tasks or change defaults.

## Release build (December 10, 2026)

- **Branch:** `claude/project-thread-725did`. The working state is pushed as one release snapshot.
- **Staged `release\nhl24.exe`:** SHA-256 prefix `42e17e5b`, the build that was merged to main. Rollback: `release\backup\nhl24_6f1208e2.exe`.
- **Thread pinning is now on by default** (`Common::PinCurrentThreadToCore`, physical cores 1-4, only on CPUs with 6 or more cores; `NHLPORT_PIN_THREADS=0` turns it off). Same-build runs, pinned against unpinned: bind thread 8.12 to 6.83 µs per item at 1,000-1,500 items, and 7.39 to 5.81 at 2,000-2,500, where frames over 17.5 ms fell from 26.6% to 5.8%.
- **Cleanup:** the experiment launchers were removed and the old handoffs moved to `docs/history/`.
- **Launcher:** `e7ea35d2`.
- **Game patch:** `release\user\patches\nhl24.xml` adds "Depth prepass off, spotlight shadow cache on" (01.00). It removes about 25% of draws in heavy scenes. Rollback: `release\backup\nhl24_patches_0cfa4d05.xml`. Details are in `docs/GAME_RENDERER_DEEP_DIVE.md`, under "Result (Dec 10)".
- **Bind thread is the bottleneck:** the remaining heavy-scene slow frames are bind-thread bound (about 7-8 µs per draw above about 2,200 draws). The cheap per-draw memos were already measured neutral. With pinning, frames at 2,500 draws or more still reach a bind-thread time of about 17 ms at about 2,800 draws. The next step is planning a split of the bind work.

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
## Goal and present state

Improve frame pacing during arena introductions, faceoffs, camera changes, goal celebrations and replays, while preserving correct rendering and stable gameplay. A sustained 60 FPS target means approximately 16.7 ms per frame; it is a goal, not an established result.

On December 2 the working branch was `performance/transition-60` at `07bf5e13`. `release/nhl24.exe` SHA-256 was `2c2a3f9a0eb29b40b77cdf4762312fb1fc9e8eeabca358f7ba9b3a7372a4c53b`, documented as built from `62a6ead3`; `build/nhl24.exe` had a different hash. The checkout contains modified release files and untracked work. Verify the current state, executable, matching map/PDB, configuration and switches before drawing conclusions. Preserve user data, caches, logs and existing changes; use isolated test roots rather than staging over the release installation. Git status with submodule inspection encountered a permissions error, so submodule state was not established in this review.

## What the evidence says

- **Main performance lead:** December 2 match captures show high command-processor CPU cost on heavy frames: approximately 23–33 ms of CPU time per frame versus 10.6–14.7 ms measured GPU execution. GPU timings omit some work, the matches were not identical, and these ranges are not proof that every hitch has the same cause. Still, reducing CPU command-processing work is the strongest lead for cinematic frame pacing. See `build/pr50-scene-scale-evaluation-20261202.md` and `build/performance-investigation-20261202.md`.
- **Async readback:** a long A/B reported substantially lower GPU-thread readback wait, with higher FPS in some workload buckets. Earlier runs showed no measurable FPS gain. Kept on by default with fallback; compare similar draws per frame and treat effects as workload-dependent. `PERFORMANCE_FINDINGS.md`, T0 sections.
- **Recorder thread:** an earlier gameplay comparison reported about 12% lower command-thread cost per draw and roughly 5–10 more FPS in heavy draw-count buckets. Scene mixes differed; a 19.6-second load stall and recorder CPU consumption remained unresolved. It is opt-in, not a proven universal fix. The camera-transition checkpoint also showed improvement but did not meet the 60 FPS gate. `PERFORMANCE_FINDINGS.md`, T1-03.7 and TR-05.
- **Texture-binding memo:** verification reported zero mismatches across 80 million lookups and it was enabled by default. A combined comparison with host stream copies measured a 3.9% reduction in transition-window command-thread cost; that result cannot isolate the memo's individual contribution. `PERFORMANCE_FINDINGS.md`, TR-08.
- **Parallel red-zone startup:** a same-binary pair reduced static patching from 17.457 to 4.211 seconds and first frame from 23.168 to 10.691 seconds, with matching digest and counts. A full match ended cleanly, but visual confirmation and peak extra memory remained unverified. The owner authorized enabling it by default. This addresses startup, not established in-match frame pacing. `PERFORMANCE_FINDINGS.md`, R-STARTUP.

## What did not work, or is not established

- **Host-memory stream copies:** the combined P1 comparison reduced command-thread cost but increased measured GPU busy time 6–10%; host copies remain opt-in and were not accepted. Same-tick copy reuse is only a hypothesis: existing tracking cannot prove guest memory has not changed.
- **Page-protection batching:** approximately 0.03 protection calls per draw, below the investigation's threshold; the proposed per-draw batching was rejected.
- **Pipeline reuse (P2-G):** 13,631,488 lookups, 5,035,136 reported reuse hits and no reported verification mismatches in one session. Verification mutates reuse state before the full lookup, so it is not an independent correctness oracle. Separate on/off runs measured 10.66 versus 10.68 microseconds per draw/dispatch in high-draw seconds, but scene and cache differences prevent a causal conclusion. It remains opt-in and unvalidated.
- **Barrier fast path and texture refresh skip:** implemented behind switches, but the documented gameplay and correctness gates remain open. Their projected gains are estimates, not measured improvements. GPU timestamps are instrumentation, not an optimization.
- **720p scene patch:** the runtime confirmed application, but captured scene targets remained 1920x1080 and the ABBA match results varied with workload. Rejected for this setup; whether another resolution path could help remains unproven. `build/pr50-scene-scale-evaluation-20261202.md`.
- **Parallel pipeline warm-up:** no reproducible improvement in the warm-cache runs, and intended cache reseeding failed for that evaluation. The incomplete candidate was dropped; cold-cache value and gameplay were not tested. It is a startup hypothesis, not evidence of in-match improvement. `build/pr51-warmup-evaluation-20261202.md`.
- **Memory-budget/GC candidate:** not validated; deferred destruction may leave reported usage unchanged during collection and lead to excess eviction. Do not integrate as-is. There is no demonstrated connection to the transition bottleneck.
- **Command-thread sampler:** a December 2 capture crashed while unwinding a suspended thread. Keep `NHLPORT_CP_SAMPLE` disabled until the failure is addressed and reliability established. Older samples provide useful leads but do not prove current costs. A live CDB attach caused a 15.8-second pause; exclude debugger-affected timing.
- **Texture image overlap:** equal-address images with differing recorded guest sizes reached a fallback. Contents and layout correctness are unresolved; log disappearance or a clean match alone would not prove a fix. Follow `VULKAN_IMAGE_OVERLAP_HANDOFF.md` as a correctness investigation, updating its old log paths from the archive notes below.

## Next actions, in priority order

1. **Make performance comparisons reproducible.** Verify current binaries and switches. Use isolated roots and comparable visually marked arena/faceoff/goal/replay segments; record scene boundaries, build hash, settings, cache state, workload, and available system commit. Alternate control/candidate runs and compare frame-time distributions, slow-frame share, per-draw CPU cost, draw counts and visuals. Measure marker overhead; take GPU timestamp captures separately if needed. CPU-vs-CPU automation helps repeat setup but does not produce identical match scenes.
2. **Review and measure existing P2 candidates separately.** Start with correctness and an independent check for pipeline reuse; separately assess barrier tracking and refresh skip. Run one switch at a time, verify behavior and compare repeated matched scenes before enabling anything by default. If gains are inside run-to-run noise, leave it experimental or reject it.
3. **Restore trustworthy profiling.** Investigate the sampler's unwind failure or use another suitable profiling method, establish overhead and avoid live debugger attachment during timing. Use results to rank actual per-draw costs before designing additional optimization. A profiler improves measurement, not performance by itself.
4. **Trace the overlap issue and validate startup memory.** Follow layout, image contents, alias lifetimes and GPU synchronization before proposing a general fix. Separately measure peak extra memory for parallel startup and verify gameplay visuals. The overlap issue is a correctness priority; a frame-rate benefit is unproven.
5. **Only pursue new ideas when a measurable mechanism exists.** Large-copy offload or safely proven copy reuse could reduce command-thread cost but needs ownership and guest-write guarantees. A lower render resolution might reduce GPU work only if it actually changes the rendered target, and the current heavy-frame evidence favors CPU command cost. Pipeline cache identity and preload fixes need correctness review and separate cold/warm cache validation; they address compilation/startup and may not improve these transitions. Re-rank if new profiling contradicts current evidence.

## Operational notes and sources

- The December 2 match crash was attributed to exhausted system commit on the baseline executable; monitor commit and disk space and reduce competing memory use. See `build/session-20261202-cpu-match-oom.md`.
- Raw `release/user/log` run logs were deleted at the owner's request. Summaries and hashes are in `build/log-archive-20261202.md`; baseline `132854` remains in `build/tr_work/baseline-20261129-132854/`, and the sampler crash dump was retained. Reports in `build/` are local artifacts, not necessarily version-controlled.
- More detailed evidence and contracts: `PERFORMANCE_FINDINGS.md`, `RENDERER_ARCHITECTURE.md`, and `build/performance-investigation-20261202.md`. `PERFORMANCE_TASKS.md` and older plans retain historical task states and are not the active queue.
- When emulation behavior changes, follow the repository rules, including OpenOrbis hardware evidence and a successful build; do not claim validation that has not occurred.

## Marked scene captures

Set `NHLPORT_DIAG=1`, `NHLPORT_DIAG_FRAMES=1` and `NHLPORT_DIAG_MARKER_ONLY=1` in each isolated run. Use the same executable, frozen portable `user` files and settings for each run. Change only the candidate switch in an A/B comparison. Copy the portable `user` snapshot into a fresh working directory for each run. Launch with `-g` pointing to the installed `eboot.bin` if a directory junction is unavailable.

At the chosen visual boundary, write `scene opening start` to a temporary file in that run's `user/captures` directory and rename it to `capture`. Repeat with `scene opening end` at the corresponding end boundary. Wait for consumption before writing the next marker. The emulator polls this file every five flips, so record the trigger delay when validating short scenes. The `diagmark` file requests a screenshot and is unsuitable for these timing captures. Use distinct lowercase scene names for multiple intervals per run.

```powershell
python tools/perf_report.py <candidate-log-dir> --compare <control-log-dir> --scene opening --json <summary.json>
```

The report rejects missing, duplicate, reversed or incomplete marker intervals. It reports each run separately, including frame-time percentiles, slow-frame share and workload. The JSON includes session settings and boundaries. Record the executable, config and cache hashes alongside the logs. Confirm the scene and compare repeated runs before using the results to enable a candidate.

December 3 initial checkpoint: verified the release SHA-256 and checked the archived map timestamp and preferred base against the release PE. No matching PDB was verified. The marked-scene report passed interval and session checks with fixture data. The existing transition report still reads the November 29 archive. An isolated run using the documented checkpoint binary initialized Vulkan but exited before the first frame (exit `0xCFFFFFFF`), after recording 60 seconds with no presented frames. Logs are under `build/transition-captures/marker-smoke-retry/user/log`.

December 3 follow-up: the isolated run with serialized pipeline preload bypassed presented frames and recorded both smoke markers. Archiving all 8,079 saved pipeline files into the emulator's ZIP format still timed out after 85 seconds. With `pipeline_cache_enabled=true` and a fresh serialized cache, the same release executable loaded the existing 48,497 KiB Vulkan driver cache, completed pipeline warm-up in 3 ms and produced a first CSV frame row within 9.42 seconds of launch. This narrows the startup delay to the saved serialized pipeline preload exercised in these runs. Input validation of all entries and the exact expensive preload stage remain open. The driver-only run recorded both markers and the report parsed them. These smoke windows are startup/menu data. They do not measure gameplay or marker overhead.

The frozen cache contains 2,928 version-3 keys (2,725 graphics and 203 compute). Their 5,642 nonzero stage references use 2,575 distinct metadata names, all present in the archive. `LoadPipelineStage` reads SPIR-V before checking for an existing compatible shader module. Measure repeated blob reads, metadata parsing and Vulkan pipeline creation independently if revisiting startup warm-up. The 3,067 repeated references are a workload count, independent of whether each preload succeeded.

Use a fresh portable copy without `user/cache/CUSA37934` for each diagnostic run and retain the same frozen `CUSA37934.vkcache`. Do not compare dirty cache copies from previous runs. Early gameplay may still compile pipelines that the original cache would have preloaded, so record compile counts and use equivalent cache state for any performance comparison. Sources and raw logs are under `build/transition-captures/`, including `run-startup-probe.ps1`, `cache-bypass-065819`, `Archive-065948` and `DriverOnly-070135`.

P2-G verification now saves the shader program base, user-data span and flattened data, plus active pipeline binding state, before trying reuse. It restores those inputs before the reference lookup, including on a partially mutating miss. Verification mode reports once at 16,384 lookups, then returns to the regular reporting interval. Both reuse and verification still require their existing opt-in switches. Use verification runs to check correctness, then turn verification off for measurements. This check compares host paths using live guest memory and does not replace hardware or visual validation.

The Windows `nhl24.exe` target built successfully. Verifier build `b9ef533f616d70415a88d60ac4f75235f5b81951bd9426ee1893f943e10341c1` reached Nashville at Buffalo on-ice play and shut down cleanly. The last periodic report recorded 3,162,112 graphics lookups and 1,154,362 verified reuses with zero pipeline and replay mismatches. It reported 3,476 specialization misses by the first million lookups and 16,014 by the last report, so it exercised fallback as well as hits. See `DriverOnly-071156/stdout.log` and `match-late.png` under `build/transition-captures`. Only the startup smoke interval was marked. A repeated timing comparison of visually matched gameplay with verification off remains open. The staged release executable still has SHA-256 `2c2a3f9a0eb29b40b77cdf4762312fb1fc9e8eeabca358f7ba9b3a7372a4c53b`.

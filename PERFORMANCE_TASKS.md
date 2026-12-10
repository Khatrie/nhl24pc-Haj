# NHL24 PC performance task registry

> Historical task registry: task states, assignments, approvals, estimates and next steps below may be stale. For the current priorities and evidence, use `AGENT_HANDOFF.md` (updated December 2, 2026).

Persistent task list for the threading and optimization work. The owner authorized T0, T1, T2 and follow-up work on November 27, 2026 (see `AGENT_HANDOFF.md`). States: READY, RUNNING, REVIEW, BUILDING, GAMEPLAY_REQUIRED, VERIFIED, REJECTED, BLOCKED.

Contracts and ownership rules are in `RENDERER_ARCHITECTURE.md`. Evidence is in `PERFORMANCE_FINDINGS.md`.

| ID | Task | Owner | Depends on | State | Commit | Remaining |
|---|---|---|---|---|---|---|
| TR | Camera transitions at 60 FPS (`CAMERA_TRANSITION_60FPS_PLAN.md`) | Lead + workers | — | RUNNING | — | Branch `performance/transition-60` |
| TR-00 | Re-verify branches, staged hash, touched files | Lead | — | VERIFIED | `d7fe6cbc` | Staged `2c32a69d` = uncommitted tree; snapshot committed (also `wip/release-2c32-snapshot`); build backed up to `build/known_good/redzone-startup_2C32/` |
| TR-01 | Create branch, merge `performance/t1-recorder` | W1/Lead | TR-00 | VERIFIED | `84a50148` | Conflicts: diag_log env list, handoff doc; QA-0 clean (no blockers, no should-fix) |
| TR-02 | `perf_report.py --transitions` | W1 | TR-00 | VERIFIED | `2af11440` | Baseline report in `build/tr_work/baseline-20261129-132854/transitions_report.txt`; finds 14 windows (plan said 24), see findings |
| TR-03 | `tools\run_transition.cmd`, `run_transition_profile.cmd` | W1/Lead | TR-01 | VERIFIED | `6f8eb0ed` | Both set `NHLPORT_DIAG=1` (diagnostics are off by default) |
| TR-04 | Build, stage, static checks | Lead | TR-01..03, QA-0 | VERIFIED | `6f8eb0ed` | `nhl24.exe` `cd8f0ffd…` staged; hashes match; strings present; no compiler warnings |
| TR-05 | Owner checkpoint 1 (standard run + 5-min profile) | Owner + Perf | TR-04 | VERIFIED | — | Runs `20261129-152925` / `154033`; no flicker; results in `PERFORMANCE_FINDINGS.md` |
| TR-06 | Rank P1 from TR-05 profile | Lead | TR-05 | VERIFIED | — | P1-B, P1-A, P1-C; pipeline lookup 10.2% needs owner approval (escalation) |
| P1-A | Texture-binding memo (`NHLPORT_OPT_TEX_MEMO`, `_VERIFY`) | W2 | TR-06 | VERIFIED | `782c8915` | On by default; 0 mismatches in 80M lookups; with P1-B: CP −3.9% in windows |
| P1-B | Stream copies to host memory (`NHLPORT_OPT_STREAM_COPY`, `_VERIFY`) | W3 | TR-06 | REJECTED | `0c84536a` | Opt-in only: GPU busy +6–10%; 68% of copy bytes are same-tick repeats (0 changed) — evidence for a future provable reuse |
| P1-C | Page-protection batching (measure first) | W5 | TR-06 | REJECTED | `0c84536a` | 0.03 calls/draw; batching cannot help; stats kept opt-in |
| P2-F | Barrier-tracking cost (`NHLPORT_OPT_BARRIER_FAST`, `_VERIFY`) | W6 | TR-08 | GAMEPLAY_REQUIRED | `5d78c1d1` | QA-2 clean; est. 0.1–0.15 µs/draw |
| P2-G | Pipeline reuse (`NHLPORT_OPT_PIPE_REUSE`, `_VERIFY`) — escalation, owner-approved | W7 | TR-08 | GAMEPLAY_REQUIRED | `5d78c1d1` | QA-2 should-fixes applied; est. 0.35–0.7 µs/draw if reuse ≥ ~40% |
| P2-H | GPU timestamps (`NHLPORT_DIAG_GPU_TIMESTAMPS`) | W8 | — | GAMEPLAY_REQUIRED | `62a6ead3` | Measurement only; `gpu_exec_ms` column when on |
| P2-D | Refresh skip on RT shrink + refresh stats (`NHLPORT_OPT_REFRESH_SKIP`, `_STATS`); copy worker deferred | W4 | TR-08, P1-A | GAMEPLAY_REQUIRED | — | |
| P2-E | Overlap-lookup cost (measure first) | W2 | TR-08 | REJECTED | — | |
| TR-07 | Build with P1 switches, default off | Lead | QA-1 | VERIFIED | `0c84536a` | `nhl24.exe` `b5ceb019…`; copy in `build/known_good/transition-60-p1_b5ce/` |
| TR-08 | Owner checkpoint 2 (P1 on/off A/B + verify run) | Owner + Perf | TR-07 | VERIFIED | — | Sessions 160901 / 161528 / 162420 |
| TR-09..11 | Defaults, QA-F, checkpoint 3, handoff | Lead / Owner / QA | per plan §4 | READY | — | |
| R-STARTUP | Parallel red-zone startup patching | Lead + workers | — | RUNNING | — | Audit, implementation, review, build and gameplay gates below; R-08 deferred |
| R-00 | Verify branch, staged build and startup evidence | Lead | — | VERIFIED | — | Baseline `adbe8cd7`; staged T1 `8854aa46…` |
| R-01 | Audit decode dependencies | W3 | R-00 | VERIFIED | — | Cross-function jump-table reads identified |
| R-02 | Timing, digest and switches | W2 | R-00 | REVIEW | — | Default serial until verified |
| R-03 | Parallel decode and analysis | W1 | R-01 | REVIEW | — | Preserve serial patch order |
| R-04 | Independent review | QA | R-02, R-03 | VERIFIED | — | Review after implementation |
| R-05 | Build and static checks | Lead | R-04 | REVIEW | — | Incremental build passed; matching staged hashes, strings present; clean build not performed |
| R-06 | Gameplay and digest checkpoint | Lead | R-05 | GAMEPLAY_REQUIRED | — | Same-binary serial/parallel 17.457 / 4.211 s; first frame 23.168 / 10.691 s; digest/counts match. Owner full match ended cleanly; memory and visual confirmation remain |
| R-07 | Default on and results | Lead | R-06 | REVIEW | — | Owner authorized default-on; staged smoke passed; peak extra memory unverified |
| R-08 | Disk analysis cache | — | R-07 | BLOCKED | — | Deferred to separate mandate |
| P00 | Verify local source, executable, docs, branch | Lead | — | VERIFIED | `4ecb3fda` | — |
| P01 | A+B default on, `=0` fallback | Lead + QA | P00 | VERIFIED | `64dfde29` | Exact; control run clean (11.72 µs/draw, gain within noise) |
| T0-01 | Audit readback and fault dependencies | W1 | P00 | VERIFIED | — | Findings in `RENDERER_ARCHITECTURE.md` §T0 |
| T0-02 | Design async readback completion | W1 | T0-01 | VERIFIED | — | — |
| T0-03 | Implement bounded helper + sync | W1 | T0-02 | VERIFIED | `64dfde29` + review fixes | — |
| T0-04 | Independent review, build | QA + Lead | T0-03 | VERIFIED | review fixes commit | No blockers; 2 should-fix applied; built, staged `f982164d…` |
| T0-05 | Gameplay A/B (control vs `NHLPORT_ASYNC_READBACK=1`) | Perf | T0-04 | VERIFIED | — | Stable; GPU-thread readback wait −54%/s; FPS/µs-per-draw within noise (`PERFORMANCE_FINDINGS.md`, checkpoint 1) |
| T0-06 | Resolve protection-bypassing writes against downloaded ranges only | W1 | T0-05 | VERIFIED | `805c140c` | Stable over 20 min; did not reduce dependency waits (45% vs 46%) |
| T0-07 | Async readback on by default (`NHLPORT_ASYNC_READBACK=0` falls back) | Lead | T0-06 | VERIFIED | `e4705c32` | Long A/B: readback wait −55%/s, +5 to +9.5 FPS at ≥ 80k draws/s, P99.9 66.8→50.4 ms |
| T0-08 | Fault readbacks do not wait for in-flight readbacks of the same window; last to finalize unprotects (`NHLPORT_READBACK_MERGE=1`) | Lead | T0-07 | GAMEPLAY_REQUIRED (default on; `=0` off) | (this commit) | FPS-neutral at equal draws/frame; GPU readback wait −89%; one confirmation run of the default build |
| T0-09 | (dropped) Release attached waiters sooner | — | — | REJECTED | — | Premise wrong: finished readbacks are finalized before every packet and draw |
| T1-01 | Inventory Vulkan recording paths | W2/W3 | P00 | VERIFIED | — | Summary in `RENDERER_ARCHITECTURE.md` §T1 |
| T1-02 | Command-stream contracts | Lead | T1-01 | VERIFIED | `64c79548` | Contract in `RENDERER_ARCHITECTURE.md`; drain counters behind `NHLPORT_T1_DRAIN_STATS=1` (`tools\\run_t1_drain_stats.cmd`); needs one short run |
| T1-03a | Record vertex/index binds in the draw tail (split prepare/record in `BindVertexBuffers` / `BindIndexBuffer`), re-measure drains | Lead | T1-02 | VERIFIED | `5292578b` | They are 1.97 of 2.59 prepare-side uses/draw |
| T1-03 | Bounded stream + recorder lifecycle (sub-tasks .0–.9 in `T1_03_HANDOFF.md`, branch `performance/t1-recorder`) | W2/W3 | T1-03a | REVIEW (.7 run done: FPS +5 to +9.6 at ≥1.5k draws/frame, P99.9 66→50 ms, µs/draw −12.1% vs 15% gate; open: 19.6 s load stall, recorder spin CPU) | `7a204c7f`, `14a8b9bf`, `4f103d54` | Drains now 6.7% of draws; stream the tail (binds, push constants/descriptors with copied payloads, dynamic state, BeginRendering, BindPipeline, draw); CommandBuffer() outside the tail drains; Flush/Finish/Wait/SubmitExecution drain first |
| T1-04 | Migrate draw tail + scheduler drains | W2/W3 | T1-03 | BLOCKED | — | — |
| T1-05 | Review lifetime and sync | QA | T1-04 | BLOCKED | — | — |
| T1-06 | Build experimental T1 | Lead | T1-05, T0-05 | BLOCKED | — | — |
| T1-07 | Gameplay A/B | Perf | T1-06 | BLOCKED | — | — |
| T2-01 | Audit staging ownership and mapping lifetime | W4 | P00 | READY | — | — |
| T2-02 | Large-copy worker | W4 | T2-01, T1-07 | BLOCKED | — | — |
| T2-03 | Review, build, benchmark T2 | QA + Lead | T2-02 | BLOCKED | — | — |
| S01 | Shared-memory barrier port (HajDEO `6b08321a`) | W5 | P00 | READY | — | Audit done: applies cleanly to `ir/passes/shared_memory_barrier_pass.cpp`; changes SPIR-V → `ShaderBinaryVersion` 9→10 |
| S02 | Pipeline identity + discard-FS preload | W5 | P00 | READY | — | Audit done (see `RENDERER_ARCHITECTURE.md` §S); `PipelineKeyVersion` 3→4, `ShaderMetaVersion` 8→9 if stable ids |
| S03 | One combined cache version bump + build | W5 + Lead | S01, S02 | BLOCKED | — | Own checkpoint; cold- and warm-cache runs separate from renderer A/B |
| M01 | Specialization-object reuse in `GetProgram` | Lead | P00 | VERIFIED (kept; gain within noise) | `ceb4eef8` | Exact, on by default (`NHLPORT_OPT_SPEC_REUSE=0` off); 11.15 µs/draw vs 10.93–11.26 |
| M02 | Skip identical push descriptors | Lead | P00 | REJECTED | reverted | Only 0.19% of pushes were identical (30,563 of 16M) |
| M03 | Exact texture-binding memo (generation-validated) | W4 | P00 | READY | — | `FindImage` 6.5%; invalidation audit done (T1-A, `PERFORMANCE_FINDINGS.md`): bump on Register/UnregisterImage, replay touch/tick/view writes on hit |
| M04 | Batch page protection in `SynchronizeMemory` | W1 | P00 | READY | — | `VirtualProtect` 3%; audit done (T1-A): only a protect-all-then-copy two-phase shape is safe, unprotects never deferred; measure calls/draw first |
| X01 | Delta texture expansion | W4 | T2-01 | BLOCKED | — | — |
| X02 | Redundant refresh on RT resize | W4 | P00 | READY | — | — |
| X03 | Bounded image recycling | W4 | P00 | READY | — | — |
| F01 | Final integrated regression + performance | All | verified work | BLOCKED | — | — |

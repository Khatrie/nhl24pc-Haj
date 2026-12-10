# Camera-transition 60 FPS plan

> Historical plan: earlier tasks, assignments, gates and next steps may be superseded. Use `AGENT_HANDOFF.md` for current priorities and results.

Written November 29, 2026. Self-contained mandate for a lead agent (Claude Code, Codex or similar) running worker agents plus an independent QA agent. Read `AGENT_HANDOFF.md` §0, `PERFORMANCE_TASKS.md`, `RENDERER_ARCHITECTURE.md` §T1/§T1-03, `T1_03_HANDOFF.md` §3 (environment rules) and `AGENTS.md` / `CONTRIBUTING.md` before starting.

## 1. Goal

Hold 60 FPS through camera transitions: walking onto the ice, faceoff cameras, goal celebrations. Today these drop to 40–45 FPS. Normal ice-camera play already holds 60.

**Acceptance (all required):**

| Gate | Target |
|---|---|
| Transition windows (ice entry, faceoff camera, celebration), per-second FPS | ≥ 58 in every window of the standard run (§7) |
| 33 ms frames inside transition windows | < 2% of frames (today about one in three) |
| Command-thread cost (`GpuCommandProcessor`), recorder on | ≤ 7.5 µs/draw (stretch 7.0); today 9.80 with the recorder, about 11–12.7 without |
| Whole-game P99.9 | ≤ 50 ms |
| Correctness | No crash, hang, new error lines or visual differences; every new path has an `NHLPORT_*=0` fallback |

## 2. Evidence

**Run `20261129-132854`** (release build `2C32A69D…`, branch `performance/redzone-startup`, **no recorder**), 9.9 min, logs in `release/user/log`:

- 24 slow windows; the longest at t≈102–118 s (ice entry, 35–45 FPS); others at about 232, 380–392 and 569–589 s (faceoffs).
- Inside them the guest runs a **three-frame cycle**: two light frames (1,000–1,800 draws, 16.7 ms) and one heavy frame (3,300–4,000 draws, 5.3–5.6 MB texture refresh, about 3,900 texture-cache overlap lookups, 33.3 ms). Two on-time frames plus one missed vsync gives about 45 FPS.
- `GpuCommandProcessor` is at 95.6% of a core in dips versus 81.7% in normal play. Guest job threads rise only from about 38% to 43%. There were no shader or pipeline compiles, and readback wait was about 0.08 ms per frame.
- No `Unresolvable image overlap` in this run, so the padding-alias candidate was not exercised and is not related.

**T1 recorder** (`performance/t1-recorder`, run `20261128-162921`, build `8854aa46…`): +4.7 / +9.6 / +5.7 / +5.8 FPS in the 1.5–2k / 2–2.5k / 2.5–3k / ≥3k draws-per-frame buckets, P99.9 66 → 50 ms, 9.80 µs/draw (−12.1%; the 15% gate was missed). It is stable after `4984c364` but **not merged**, and it is not in the current release build. Faceoffs were still command-thread bound.

**Profile of the command thread** (`PERFORMANCE_FINDINGS.md`, no recorder): `Rasterizer::Draw` 69% inclusive (`BindResources` 35%, `GetGraphicsPipeline` 9%); NVIDIA driver 16% (the recorder moves most of this); `memcpy` 12.4% (`CopySparseMemory` in the `ObtainBuffer` stream path 6.5%); `SynchronizeMemory` 7.1%; `FindImage` 6.5% + `FindView` 1.8%; `ImageInfo` constructor 2.5%.

## 3. Budget

The transition cycle is about 6,900 draws per three frames, or 2,300 draws per 16.7 ms frame. To fit, the command thread must spend **≤ 7.2 µs per draw** including PM4 work, which is about 26% below the recorder build. No single fix gets there:

| Lever | Expected share of command-thread time | Task |
|---|---|---|
| Recorder thread (exists) | −12% measured | P0 |
| Texture-binding memo | up to −6–9% (`FindImage`, `FindView`, `ImageInfo`) | P1-A |
| Stream-buffer copy cost | up to −5% (`CopySparseMemory`) | P1-B |
| Heavy-frame texture refresh off the thread | the 5.3 MB refresh spikes on the heavy frame | P2-D |
| Page-protection batching | 0–3%, uncertain | P1-C (audit first) |

Order the work by the profile taken in P0, not by this table.

## 4. Phases and task queue

States: READY → RUNNING → REVIEW → BUILDING → GAMEPLAY_REQUIRED → VERIFIED, or REJECTED / BLOCKED. Mirror every change in `PERFORMANCE_TASKS.md` under a new **TR** (transition) block.

| ID | Task | Agent | Depends on | Deliverable |
|---|---|---|---|---|
| **P0: integrate and measure** | | | | |
| TR-00 | Re-verify branches, staged hash, touched-file status | Lead | — | Status note in `AGENT_HANDOFF.md` §0 |
| TR-01 | Create `performance/transition-60` from `performance/redzone-startup` HEAD and merge `performance/t1-recorder` (merge base `5e0eef5c`); resolve doc conflicts | W1 | TR-00, **owner authorization** | Merged branch, conflict notes, recorder still default **off** |
| TR-02 | Transition metrics in `tools/perf_report.py`: detect slow windows, three-frame cadence, draws/frame of light vs heavy frames, refresh KB, overlap lookups, and share of 33 ms frames per window | W1 | TR-00 | New `--transitions` report section; verified on session `20261129-132854` (must reproduce §2 numbers) |
| TR-03 | Launchers: `tools\run_transition.cmd` (recorder on, diagnostics on) and `tools\run_transition_profile.cmd` (adds `NHLPORT_CP_SAMPLE`) | W1 | TR-01 | Two scripts in the style of the existing run scripts |
| TR-04 | Build and stage; static checks per `T1_03_HANDOFF.md` §8 | Lead | TR-01..03, QA-0 | Matching hashes, strings present |
| TR-05 | **Owner checkpoint 1**: standard run (§7) with `run_transition.cmd`, then a 5-minute profile run | Owner + Perf | TR-04 | Transition report, recorder counters, prepare-side profile of heavy frames |
| TR-06 | Decide P1 order and targets from the TR-05 profile | Lead | TR-05 | Ranked list in `PERFORMANCE_FINDINGS.md` |
| **P1: cut prepare-side cost (parallel, each behind a switch, default off)** | | | | |
| P1-A | M03 texture-binding memo with generation counter and verify mode (`NHLPORT_OPT_TEX_MEMO`, `NHLPORT_OPT_TEX_MEMO_VERIFY`), per the W5 audit in `PERFORMANCE_FINDINGS.md` | W2 | TR-06 | Patch + hit-rate counter + verify-mode mismatch counter |
| P1-B | Stream-buffer copy cost in `ObtainBuffer` / `CopySparseMemory`: skip unchanged ranges or copy only dirty pages (`NHLPORT_OPT_STREAM_COPY`) | W3 | TR-06 | Patch + bytes-copied and bytes-skipped counters |
| P1-C | M04 page-protection batching: measure `VirtualProtect` calls per draw first; implement only the per-draw shape from the audit, if calls per draw justify it | W5 | TR-06 | Measurement, then patch or REJECTED note |
| QA-1 | Independent review of each P1 patch as it lands (§6) | QA | each P1 task | Findings per patch |
| TR-07 | Build with all P1 switches present, default off | Lead | QA-1 clean | Staged hash |
| TR-08 | **Owner checkpoint 2**: standard run twice in one sitting, once with all P1 switches on and once with them off, in alternating order | Owner + Perf | TR-07 | A/B table by draws per frame and transition windows; verify-mode run clean |
| **P2: the heavy frame** | | | | |
| P2-D | Texture refresh off the command thread: X02 (redundant refresh on RT resize) first, then T2-01/02 (staging audit, large-copy worker) for refreshes above a size threshold (`NHLPORT_T2_COPY_WORKER`) | W4 | TR-08 (P1-A merged, since both touch `texture_cache.cpp`) | Patch + refresh-ms counter on the command thread vs the worker |
| P2-E | Overlap-lookup cost: count `ForEachImageInRegion` candidates per lookup on heavy frames; cache the region query per tick if the counts justify it | W2 | TR-08 | Measurement, then patch or REJECTED note |
| QA-2 | Independent review of P2 patches | QA | P2-D, P2-E | Findings |
| TR-09 | Turn verified winners on by default (each keeps `=0`); build | Lead | QA-2, TR-08 | Staged hash |
| **P3: final verification** | | | | |
| QA-F | Final independent review of the whole branch diff against `performance/redzone-startup` | QA (fresh agent) | TR-09 | Signed-off checklist |
| TR-10 | **Owner checkpoint 3**: one full Play Now game, plus the standard run | Owner + Perf | QA-F | Acceptance table (§1) |
| TR-11 | Documentation and handoff | Lead | TR-10 | §9 |

**Escalation (only if TR-10 misses the µs/draw gate after P1/P2):** T1-03.9 (stream the compute-dispatch tail), register dirty tracking for the pipeline key and `RefreshGraphicsStages`, or splitting texture/buffer binding preparation across two threads. Each of these is a larger architectural change; **stop and ask the owner** before starting one.

## 5. Agents and file ownership

At most three workers at once, plus QA. One writer per file. Workers never build, commit or contact the owner; they deliver patch scripts (exactly one match per replacement, CRLF preserved) plus notes. The lead applies, reviews, builds and commits.

| Agent | Role | Owns | Tasks |
|---|---|---|---|
| Lead | Taskmaster, integration, builds, owner protocol, docs | Branches, `AGENT_HANDOFF.md`, `PERFORMANCE_TASKS.md`, `PERFORMANCE_FINDINGS.md`, merge conflicts | TR-00, 04, 06, 07, 09, 11 |
| W1 | Integration and tooling | `tools/perf_report.py`, new `tools\run_transition*.cmd`, merge-conflict notes | TR-01, 02, 03 |
| W2 | Texture lookup | `texture_cache.cpp` / `.h` lookup paths (`FindImage`, `FindTexture`, `FindView`, `RegisterImage` / `UnregisterImage` generation), `vk_rasterizer.cpp` `BindTextures` | P1-A, P2-E |
| W3 | Buffer streaming | `buffer_cache.cpp` / `.h` (`ObtainBuffer`, stream path), memory copy helpers it calls | P1-B |
| W4 | Texture refresh | `texture_cache.cpp` refresh/upload functions (`RefreshImage`, expand path), `tile_manager.*`, new copy-worker files | P2-D (starts after P1-A is committed, to avoid two writers in `texture_cache.cpp`) |
| W5 | Memory tracker | `memory_tracker.*`, `SynchronizeMemory`, `SignalImpl::Protect` | P1-C |
| Perf | Log analyst (lead may play it) | Read-only | TR-05, TR-08, TR-10 analysis |
| QA | Independent reviewer; has not seen worker conversations | Read-only | QA-0, QA-1, QA-2, QA-F |

Every switch and counter goes into `diag_log.cpp`'s environment-override list. New code carries `// nhlport (TR-…)` comments.

## 6. QA protocol

QA reviews each patch from the diff, this plan and `RENDERER_ARCHITECTURE.md` only. Every finding is **blocker**, **should-fix** or **note**, with file:line. QA does not fix code; the lead routes fixes to the owning worker. Nothing is built with an open blocker.

**Checklist for every patch:**

- [ ] **Switch-off identity:** with the switch off, behaviour and command sequence equal the parent commit.
- [ ] **Coherency:** no path skips a guest-memory read, upload, invalidation or protection change that the unmodified code would perform when guest memory changed (memo invalidation, dirty-page tracking, protect ordering).
- [ ] **Ordering:** guest command order, barriers and render-pass pairing unchanged; recorder drain rules from `RENDERER_ARCHITECTURE.md` §T1-03 respected (no inline recording while packets are queued).
- [ ] **Lifetime:** nothing referenced by a queued packet or worker job is freed before it is consumed; worker shutdown is stop → drain → join.
- [ ] **Threading:** shared state is owned by one thread or guarded; queues are bounded; no busy-wait without backoff.
- [ ] **Verify mode** (P1-A, P1-B): an exact-comparison mode exists, and its mismatch counter is logged.
- [ ] **vulkan-hpp overload binding:** for any new Vulkan call with a pointer payload, check the disassembly or the call signature (lesson from `4984c364`).
- [ ] **Style:** no game- or shader-specific hacks, no unrelated refactors, `AGENTS.md` / `CONTRIBUTING.md` followed.

**QA-0** (before TR-04) reviews the merge: conflicts resolved correctly, red-zone and recorder code both intact, defaults unchanged.

**QA-F** (before TR-10) is a fresh agent reviewing the full branch diff, the counters from TR-08, and the switch list. It confirms each default-on change has a working `=0` path.

## 7. Owner checkpoints

Three checkpoints in total. One message each, listing the launcher, the sequence, what to watch for, and "say done when finished".

**Standard run** (same each time, about 10 minutes): Play Now with the same two teams, from team select through the intro, ice entry, the first three faceoffs, at least one goal with celebration and replay, then quit with Alt+F4. Keep resolution, frame cap and launcher settings unchanged between checkpoints.

**Watch for:** flicker, missing or stale textures, wrong colours, missing geometry, hangs, crashes.

**Profile run** (TR-05 only): 5 minutes covering the ice entry and two faceoffs with `run_transition_profile.cmd`. Profiling adds about 4 µs/draw, so its FPS is not compared.

## 8. Measurement rules

- Compare builds by command-thread µs/draw (noise about ±0.3 µs) and by the transition-window section of `perf_report.py`, never by whole-run average FPS.
- Compare by draws-per-frame buckets, not draws/s.
- Per-frame thread columns are quantized to 15.625 ms; use `nhl24_threads.csv` for thread load.
- A change that does not beat noise is REJECTED and reverted, as with M02.
- Record every run's session id, build hash and switches in `PERFORMANCE_FINDINGS.md`.

## 9. Documentation and continuation

- After each task: update `PERFORMANCE_TASKS.md` (state, commit) and start the next READY task without asking.
- After each checkpoint: results table and decision in `PERFORMANCE_FINDINGS.md`; staged hash, defaults and next action in `AGENT_HANDOFF.md` §0.
- Near a usage or context limit: commit work in progress on `performance/transition-60`, write the exact next step in `AGENT_HANDOFF.md` §0, stop.
- **Stop and ask the owner** for: merging any branch (TR-01 included), pushing, merging into `main`, cache-version bumps that force a full shader recompile, deleting user data, or starting an escalation item.
- Git, build and line-ending rules: `T1_03_HANDOFF.md` §3.

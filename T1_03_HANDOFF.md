# T1-03 handoff: recorder thread for the GPU command processor

Written November 28, 2026, after commit `e5d0a816` on `performance/cinematic-renderer-overhaul`. This is a self-contained mandate for a lead agent (Claude Code, Codex or similar) running a small team of worker agents.

The owner has authorized the threading work (T0, T1, T2 and follow-ups). **Do not wait for approval to start any stage below.** Ask the owner only to play the game for a checkpoint, or for a decision that cannot be undone.

---

## 1. Mission

Most cinematic slowdowns are caused by the GPU command thread (`shadPS4:GpuCommandProcessor`) running out of CPU. In slow seconds it sits at 88–97% while the GPU is about 45% busy. A heavy frame has 2,000–3,000+ draws at about 11 µs each, which is too slow for 60 FPS.

About a quarter of that thread's time is spent inside the NVIDIA driver recording commands, plus the code that feeds it. T1-03 moves the **tail of each draw** (pure command recording) to a second thread, the **recorder**. The command thread then only *prepares* draws: shader and pipeline lookup, resource binding decisions, uploads and barrier bookkeeping.

**Success:**
- With `NHLPORT_T1_RECORDER=1`, the same frames are rendered and CPU cost per draw on the command thread drops.
- FPS rises in heavy scenes, compared at equal draws per frame.
- With the switch off, nothing changes.

---

## 2. Verified state (start here, then re-verify)

| Item | Value |
|---|---|
| Working copy | `C:\github\nhl24pc-hilals` (owner's Windows PC). In the Linux VM it is `$HOME/mnt/nhl24pc-hilals`. |
| Branch | `performance/cinematic-renderer-overhaul`, HEAD `e5d0a816`. Not pushed since `4ecb3fda`. Nothing merged to `main`. |
| Staged build | `release\nhl24.exe` SHA-256 `8ed3b057…` (from `5292578b`; `# port:` line reads `a9bf6573-dirty`) |
| Defaults on | async readback, readback merge, M01 spec reuse, T1-03a tail binds (each has a `=0` switch to turn it off) |
| Rejected | M02 (identical push-descriptor skip, 0.19% hit rate), T0-09 |
| Drain stats | `NHLPORT_T1_DRAIN_STATS=1` (`tools\run_t1_drain_stats.cmd`), printed as `T1 drains:` lines in `release/user/log/shad_log.txt` |

**Latest measurements:**
- **Command-thread cost per draw:** 10.93–11.26 µs over the last three long default runs, the reference noise band. Run `20261128-142716` measured 11.15.
- **Drains after T1-03a:** 6.7% of draws. Prepare-side uses per draw: `FlushBarriers` 0.180, dispatches about 0.22, `CopyBuffer` 0.067, `EndRendering` 0.067, `FillBuffer` 0.020, and under 0.005 each for the rest.
- **FPS by scene weight (1.5–2k / 2–2.5k / 2.5–3k / ≥ 3k draws per frame):** about 54–56 / 45–48 / 38–40 / 33–35.5 across the four long runs of November 28.

**Read before coding:**
- `AGENT_HANDOFF.md`, §0 first.
- `PERFORMANCE_TASKS.md`
- `RENDERER_ARCHITECTURE.md`, the §T1 contract and the T1-02 drain measurement.
- `PERFORMANCE_FINDINGS.md`: the last four sections and the draws-per-frame correction.
- `AGENTS.md`, `CONTRIBUTING.md`

---

## 3. Environment rules (all agents)

- **Two shells:**
  - `device_bash` is a Linux VM with the repo mounted. It cannot run Windows tools, and a repo-wide scan over the mount times out, so always give explicit paths.
  - The cloud container has `llvm-undname` and the usual tooling. Use it for `tools/cp_profile.py` demangling.
- **Git:**
  - Add `-c core.autocrlf=true -c user.name=Khatrie -c user.email=Fire666dev@gmail.com` to every commit.
  - Pass explicit paths to `status` and `diff`.
  - Git needs delete permission in the repo folder for its lock files; request it once per session.
  - `git push` is blocked in the VM; see the push procedure in `AGENT_HANDOFF.md` §1.
- **Line endings:** sources and docs are CRLF. Edit by reading the bytes, converting `\r\n` to `\n`, editing, then writing back with `\r\n`. Patch scripts must assert exactly one match per replacement.
- **Building (lead or build agent only):**
  1. Close the launcher and the game first.
  2. Use computer use on File Explorer at the "click" tier: double-click `tools\build_and_stage.cmd`.
  3. **Zoom first to confirm the row.** Double-clicking a `.py` opens an "Open with" dialog that blocks computer use until the owner closes it.
  4. Progress goes to `build\build_and_stage.log`; `build\build_and_stage.done` holds the exit code.
  5. Check that the log's last line has a fresh timestamp, because a stale `.done` file means the build never started.
  6. Then check that `sha256sum build/nhl24.exe release/nhl24.exe` match.
- **Do not touch:** `release/user/config.json`, `release/user/input_config/*.ini`, game data, saves, the shader cache, or the untracked research folders under `tools/`.
- **Never claim** a build, review or measurement that did not happen.

---

## 4. Taskmaster (lead agent)

The lead owns the queue, file ownership, integration, builds, the owner protocol and all doc updates. Workers never build, commit or contact the owner. They deliver a patch script (or a diff) plus notes, and the lead applies, reviews and commits.

**States:** READY → RUNNING → REVIEW → BUILDING → GAMEPLAY_REQUIRED → VERIFIED. A task can also end as REJECTED, or sit in BLOCKED with a reason. Mirror every change in `PERFORMANCE_TASKS.md`.

**Concurrency:** at most three workers at once, plus the QA agent. Assign work by file ownership (§6), never two writers on the same file. If a worker is blocked, reassign it to independent READY work (§5, row T1-A).

**Branching:** T1 is the riskiest change so far. Create `performance/t1-recorder` from the current HEAD and do all T1-03 work there. Merge back into `performance/cinematic-renderer-overhaul` only after T1-03.7 is VERIFIED. Never merge into `main`.

### Task queue

| ID | Task | Agent | Depends on | Deliverable |
|---|---|---|---|---|
| T1-03.0 | Re-verify §2: HEAD, staged hash, `git status` on the touched files, docs | Lead | — | Short status note at the top of the session's handoff section |
| T1-03.1 | Packet set and ownership spec | W2 (Recorder architect) | .0 | New `RENDERER_ARCHITECTURE.md` §T1-03: packet list with payloads, drain points, thread ownership, shutdown, error handling |
| T1-03.2 | Command stream + recorder thread + drain API | W2 | .1 | `vk_command_stream.h/.cpp` (new), `vk_scheduler.h/.cpp` changes, switch `NHLPORT_T1_RECORDER` (default **off**) |
| T1-03.3 | Move the tail onto packets | W3 (Tail engineer) | .1 (interfaces from .2) | Changes in `vk_rasterizer.cpp` tail, `vk_pipeline_common.cpp` `BindResources`, `DynamicState::Commit` call site, `Scheduler::BeginRendering` / `BindPipeline` enqueue paths |
| T1-03.4 | Recorder metrics | W2 | .2 | Counters: packets/s, peak queue depth, drains/s by reason, prepare-side drain wait (ms/s), recorder busy %. Logged every N draws; thread name `shadPS4:GpuRecorder` so the thread CSV picks it up |
| T1-03.5 | Independent review | QA | .2, .3, .4 | Filled-in §7 checklist; blockers and should-fix items with file:line |
| T1-03.6 | Build, static checks, validation smoke | Lead | .5 (no open blockers) | Clean build, matching hashes, §8 build gates passed |
| T1-03.7 | Owner checkpoint | Lead + Perf | .6 | One long game with `tools\run_t1_recorder.cmd`, analysed per §9 |
| T1-03.8 | `FlushBarriers` and `EndRendering` as packets | W4 (Prepare-side packets) | .7 VERIFIED | Drains 6.7% → about 2% (re-measure with drain stats) |
| T1-03.9 | Dispatch tail (compute) | W3 | .7 VERIFIED | Dispatch push/bind/dispatch streamed like draws |
| T1-A | Parallel audits (read-only, not in the T1 build) | W5 | — | M03 texture-binding memo invalidation audit; M04 `SynchronizeMemory` page-protection batching audit. Findings only, no code. |

---

## 5. Design contract for T1-03 (from T1-01 / T1-02, binding on W2 and W3)

**What is streamed:** the draw tail only, meaning everything between `scheduler.SetRecordTail(true)` and `SetRecordTail(false)` in `Rasterizer::Draw` and `Rasterizer::DrawIndirect`:
1. `RecordPendingBinds()`: vertex-input state, vertex buffers, index buffer.
2. `Pipeline::BindResources`: push constants and push descriptors.
   - **Template payload:** copy the bytes into the packet.
   - **Non-template `set_writes` path:** deep-copy, or drain and record inline. Count which one happens.
   - **Descriptor-heap path:** `desc_heap.Commit` plus `updateDescriptorSet*` stay on the prepare side; only `bindDescriptorSets` is a packet.
3. `UpdateDynamicState` → `DynamicState::Commit`: dirty-bit decisions stay on the prepare side; the packet carries the values to set.
4. `Scheduler::BeginRendering(state)`: render-state comparison stays on the prepare side; the packet records `endRendering` / `beginRendering`.
5. `Scheduler::BindPipeline`: the bound-pipeline cache stays on the prepare side; the packet records the bind.
6. `draw` / `drawIndexed` / `drawIndirect` / `drawIndexedIndirect` (plus the count variants), with all arguments copied.
7. Debug labels (host or guest markers): copy the strings, or drain when markers are enabled.

**Ownership:**
- While packets are queued, the recorder thread is the only thread recording into `sessions.back().primary`.
- `Scheduler::CommandBuffer()` becomes a drain point: block until the stream is empty and the recorder is idle, then return the buffer for inline recording.
- The handover uses a mutex or condition variable, which gives the happens-before edge Vulkan's external synchronization rules require. **No lock-free handover of the command buffer itself.**

**Drain before:**
- `Flush`, `Finish`, `Wait`, `SubmitExecution` (including its `on_submit` `FlushBarriers` callback), `BeginSession`, `EndSession`, `PopPendingOperations`, if it records.
- Any `CommandBuffer()` request outside the tail.
- Presenter / `PrepareFrame`, and shutdown.

**Queue:**
- Bounded single-producer / single-consumer ring of fixed-size packets.
- No per-packet heap allocation. Payloads go into a slab owned by the ring slot.
- When full, the producer blocks; count those blocks as "backpressure".
- Never unbounded.

**Lifetimes:**
- Everything a packet references (buffers, image views, pipelines, layouts, descriptor-update templates) must stay alive until the packet is recorded.
- Today these objects live for the command buffer's lifetime or are deferred-freed by tick. Confirm that no prepare-side path frees an object between enqueue and record within the same tick.
- If one does, drain before freeing.

**Errors:**
- If an `ASSERT` or exception fires on the recorder thread, log it with the packet type and drain state, then fail the same way the command thread would. Never swallow it silently.

**Switch off (`NHLPORT_T1_RECORDER` unset or `0`):**
- The existing inline path runs unchanged.
- The only allowed extra per-draw cost is one predictable branch.

**Keep these untouched:** guest command order, CPU/GPU memory coherency, fence and label semantics, readback paths (they use their own command buffers), the texture-cache and buffer-cache decisions.

---

## 6. Agents

### W2: Recorder architect / engineer
- **Owns:** `RENDERER_ARCHITECTURE.md` §T1-03, `src/video_core/renderer_vulkan/vk_command_stream.h/.cpp` (new), `vk_scheduler.h/.cpp`, the CMake source list entry.
- **Mandate:** tasks .1, .2, .4 and the switch. Show a drain call for every recorder entry point. Write the shutdown sequence (stop token, drain, join) and test it on paper against `Liverpool::Process` exit and `Presenter` teardown.
- **Deliverable:** patch script plus a short design note with the packet table, ring size and why, and the drain list with file:line.

### W3: Tail engineer
- **Owns:** `vk_rasterizer.cpp` (`Draw` / `DrawIndirect` tails, `RecordPendingBinds`), `vk_pipeline_common.cpp` (`BindResources` record part), and the `UpdateDynamicState` / `DynamicState::Commit` split.
- **Mandate:** task .3, later .9. Every Vulkan call in the tail becomes an enqueue when the switch is on; with the switch off, the code path must be byte-for-byte the current one. Copy every stack or reused buffer: `set_writes`, `buffer_infos`, `image_infos`, `push_data`, vertex arrays, label strings.
- **Deliverable:** patch script plus a list of every payload and where its copy lives.

### W4: Prepare-side packets (after .7)
- **Owns:** `vk_runtime.cpp` (`FlushBarriers`), `Scheduler::EndRendering`.
- **Mandate:** task .8. Barrier accumulation stays on the prepare side; the flush becomes a packet carrying copied barrier vectors.

### W5: Auditor (parallel, read-only)
- **Owns:** nothing.
- **Mandate:** task T1-A. Report exact invalidation events for an `FindImage` memo (texture-cache generation counter) and the CPU-write window for batched `VirtualProtect` in `SynchronizeMemory` / memory tracker. Findings go to the lead, who adds them to `PERFORMANCE_FINDINGS.md`.

### QA: Independent reviewer
- Has seen no worker conversation, only the diff, this handoff and the architecture doc.
- Runs the §7 checklist and classifies each finding as **blocker**, **should-fix** or **note**, with file:line.
- Does not fix code. The lead routes each fix to the owning worker.

### Perf: Analyst (lead may play this role)
- Runs §9 on the owner's logs and writes the results table into `PERFORMANCE_FINDINGS.md`.

---

## 7. QA checklist (T1-03.5): every item must be answered with file:line evidence

**Ordering and correctness**
- [ ] With the switch off, the produced command sequence is identical to HEAD (diff review of every changed branch).
- [ ] With the switch on, the per-command-buffer command order equals the inline order: every recording path either enqueues or drains first; no path records inline while packets are queued.
- [ ] Every `CommandBuffer()` caller outside the tail drains. List the callers checked (the T1-02 site list is the minimum).
- [ ] `Flush` / `Finish` / `Wait` / `SubmitExecution` / `on_submit` / `BeginSession` / `EndSession` / `Presenter` / shutdown drain before touching the command buffer or submitting.
- [ ] Render-pass state: `BeginRendering` / `EndRendering` packets pair correctly across drains and submits. No barrier is recorded inside an active rendering instance.
- [ ] Bound-pipeline, dynamic-state and render-state caches are read and written only on the prepare side.

**Lifetimes and memory**
- [ ] Every payload is copied into the packet or slab; no pointer to stack or reused member storage crosses threads.
- [ ] No Vulkan object referenced by a queued packet can be destroyed before it is recorded (staging-pool free, image or view deletion, pipeline eviction, `ReplaceShader`).
- [ ] The ring is bounded, with no per-packet heap allocation, and backpressure is counted.

**Synchronization and threading**
- [ ] Command-buffer ownership passes through a mutex or condition variable (happens-before); no data races on `sessions`, `render_state`, `dynamic_state` or bound-pipeline caches.
- [ ] No busy-wait without backoff, and the recorder sleeps when idle.
- [ ] Shutdown: stop, drain and join are ordered so nothing records after the session ends, and nothing deadlocks if the command thread is blocked on backpressure.
- [ ] Recorder-thread errors are logged with context and are not swallowed.

**Compatibility**
- [ ] The readback (T0) paths are untouched, since they record on their own command buffers.
- [ ] Host passes (FSR, post-processing), ImGui, presenter, tile manager and blit helper still work. Each either records on the scheduler command buffer after a drain, or on its own buffer.
- [ ] Debug labels and markers work, or are drained when enabled.
- [ ] The switch and new counters appear in `diag_log.cpp`'s environment-override list.

**Code quality**
- [ ] Follows `AGENTS.md` / `CONTRIBUTING.md`: no game- or shader-specific hacks, no unrelated refactors, matches existing style.
- [ ] All new code carries `// nhlport (T1-03…)` comments where it departs from upstream.

---

## 8. Build gates (T1-03.6, lead)

1. Clean build with no new warnings in touched files: `grep -i warning build/build_and_stage.log`.
2. `build/nhl24.exe` and `release/nhl24.exe` hashes match. `strings` shows `NHLPORT_T1_RECORDER` and the new log formats.
3. **Switch-off identity:** reread the diff with the switch off. Optionally, run a 2-minute owner smoke run if the lead is not confident.
4. **Validation smoke (owner, short, only if the lead wants it):** a separate launcher that turns on Vulkan validation through the documented config path. Do **not** edit `release/user/config.json`; ask the owner to toggle the setting, or use an environment override if one exists. Five minutes into a match, then quit. Gate: no new validation errors relative to the same run with the switch off.
5. Commit on `performance/t1-recorder` with the attribution lines, and record the staged hash in `AGENT_HANDOFF.md` §0.

---

## 9. Owner checkpoint and acceptance (T1-03.7)

**Ask the owner once, in one message:**
- Launch `tools\run_t1_recorder.cmd`, which sets `NHLPORT_T1_RECORDER=1`. Create it the same way as the other run scripts.
- Play one full Play Now / CPU game with cutscenes, goals and replays, then quit with Alt+F4.
- Watch for flicker, missing geometry or textures, wrong colours in cutscenes, hangs and crashes. Report any.

**Analyse:**
1. `python3 tools/perf_report.py release/user/log --list-sessions`, then `--session <id>`.
2. Compare against the `20261128-*` long runs, **using the "FPS by scene weight (draws per frame)" table, never the draws/s table**.
3. Recorder counters from `shad_log.txt`.
4. Thread CSV: `shadPS4:GpuCommandProcessor` against `shadPS4:GpuRecorder`.

**Acceptance (all required for VERIFIED):**
- No crash, hang or visual problem reported. Clean exit with the driver cache saved.
- No new error lines in `shad_log.txt` beyond the known `ResolveOverlap` message.
- Command-thread CPU per draw drops by **at least 15%** relative to 11.15 µs, comparing like with like (counters on in both, or off in both).
- FPS improves in the ≥ 2,000 draws-per-frame buckets, by more than the run-to-run spread (about ±1.5 FPS).
- No new hitch category in "Causes of frames over 50 ms", and P99.9 no worse than 67 ms.

**If it falls short:**
- **Drains or backpressure dominate:** go to T1-03.8 first.
- **The recorder thread itself is saturated:** profile it with `NHLPORT_CP_SAMPLE` support extended to the recorder thread.
- **Correctness issues:** turn the switch off and send the work back to W3/W2 with QA.

---

## 10. Documentation duties (lead, every checkpoint)

- **`PERFORMANCE_TASKS.md`:** state and commit for each task.
- **`PERFORMANCE_FINDINGS.md`:**
  - results table (runs, switches, µs/draw, FPS by scene weight, P99.9, recorder counters);
  - decision;
  - rejected experiments.
- **`RENDERER_ARCHITECTURE.md`:** the final T1-03 contract as built.
- **`AGENT_HANDOFF.md` §0:**
  - staged hash and its `# port:` line;
  - defaults and switches;
  - next action.
- Keep the docs concise. The conversation is not the record.

---

## 11. Continuation rules

- After each completed task, update the queue and start the next READY task without asking.
- If the usage or context limit is close, stop at a clean point. Commit the work in progress on `performance/t1-recorder`, write the exact next step in `AGENT_HANDOFF.md` §0, and end.
- If a decision cannot be undone (merging, pushing, deleting user data, changing a cache version that forces a full recompile), stop and ask the owner.
- Group owner requests: one message per checkpoint, listing the launcher, the scene, what to watch for, and "say done when finished".

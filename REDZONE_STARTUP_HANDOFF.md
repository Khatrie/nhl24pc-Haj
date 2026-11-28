# R-STARTUP handoff: parallel red-zone static patching

Written November 28, 2026, after `6c123a4b` on `performance/t1-recorder`. This is a self-contained mandate for a lead agent (Claude Code, Codex or similar) running a small team of worker agents.

The owner has authorized this work. **Do not wait for approval to start any stage below.** Ask the owner only to launch the game for a checkpoint, or for a decision that cannot be undone.

---

## 1. Mission

Startup to first frame went from **8–10 s to 24–27 s** on November 27, starting with `adb7ff53` ("Always enable red-zone protection"). Every later build shows the same, including the T1 recorder builds (about 21 s).

**Cause:** at every launch, before the game's first thread starts, `shadPS4:Main` statically analyses and patches the whole executable for red-zone protection, on one thread:
- the eboot `R_X` segment is about 161 MB;
- the path is `module.cpp:301–310` → `PatchRedZoneMemoryInstructions` (`cpu_patches.cpp:2611`) → `PatchSegmentStatically` (`cpu_patches.cpp:1990`).

Session `20261128-162921`:
- `shadPS4:Main` ran at 99% CPU for about 19.6 s, with about 574,000 page faults, before guest thread `Thread2` was created at 19.6 s;
- pipeline warm-up was only 2.3 s of that (`vk_pipeline_cache.cpp:376` log line).

**Goal:** run the per-function decode and liveness analysis in parallel, and keep the patch-writing phase serial and in address order. The patched bytes must be the same as today.

**Success:**
- With `NHLPORT_REDZONE_PARALLEL=1` (default **on** once verified; `=0` restores the serial path), the static patching phase takes about 2–4 s on the owner's 8C/16T Ryzen 7 7435HS. Time to first frame returns to about 10 s.
- **The same result:** the patch digest (§5) is identical with the switch on and off, for the same executable.
- No new crash in a full match. The red-zone crash fix must keep working; it fixes random `0xc0000005` crashes such as `eboot+0x666096a` while a match loads.

**Out of scope here (record it, don't build it):** caching the analysis on disk (R-08). It is riskier: a stale cache would patch the wrong instructions and bring the crashes back.

---

## 2. Verified state (start here, then re-verify)

| Item | Value |
|---|---|
| Working copy | `C:\github\nhl24pc-hilals` (owner's Windows PC); in the Linux VM it is `$HOME/mnt/nhl24pc-hilals` |
| Base branch | `performance/cinematic-renderer-overhaul` (HEAD `5e0eef5c`). `performance/t1-recorder` holds the unmerged T1 recorder work; do not base on it. |
| Staged build | `release\nhl24.exe` `8854aa46…` from `4984c364` (the T1 recorder branch, recorder off by default). Building this branch replaces it; record that in `AGENT_HANDOFF.md` §0. |
| Startup measurements | First-frame `t_s` per session in `release/user/log/nhl24_frames.csv`. Before `adb7ff53`: 8.2–10.2 s. After: 24.3–27.0 s typical, outliers 37.8 / 40.9 / 59.5 s. The diag log's 10-second summary shows `shadPS4:Main 99%` and the page-fault count. |
| Current patch log | The summary at the end of `module.cpp`'s static-patch block is `LOG_DEBUG`, so it is not in release logs. There is no timing log. |

**Read before coding:**
- `AGENT_HANDOFF.md`, §0 first.
- `AGENTS.md`, `CONTRIBUTING.md`.
- `src/core/cpu_patches.cpp`, lines 1125–2620:
  - `DecodeCodeInstruction`, `ResolveJumpTable`, `DecodeFunction`, `AnalyzeRedZoneLiveness`;
  - `PatchSegmentStatically`;
  - `TryPatch`, and the trampoline allocator used by the rewrite pass.
- `src/core/module.cpp`, lines 180–330.
- `git show adb7ff53` and `git show cfd2219f` (the red-zone port from HajDEO/nhl24pc v0.9.3).

---

## 3. Environment rules (all agents)

- **Two shells:**
  - `device_bash` is a Linux VM with the repo mounted. It cannot run Windows tools, and a repo-wide scan over the mount times out, so always give explicit paths.
  - The VM has g++ 11 for `-fsyntax-only` probes (`-std=c++2b -I src -I externals/...`). The real build is clang-cl/MSVC on Windows.
- **Git:**
  - Add `-c core.autocrlf=true -c user.name=Khatrie -c user.email=Fire666dev@gmail.com` to every command that shows status or diffs, and to every commit.
  - Pass explicit paths to `status` and `diff`.
  - Git needs delete permission in the repo folder for its lock files; request it once per session.
  - `git push` is blocked in the VM; see `AGENT_HANDOFF.md` §1.
- **Line endings:** sources and docs are CRLF. Edit by reading the bytes, converting `\r\n` to `\n`, editing, then writing back with `\r\n`. Patch scripts must assert exactly one match per replacement.
- **Building (lead only):**
  1. Close the launcher and the game first.
  2. Use computer use on File Explorer at the "click" tier: double-click `tools\build_and_stage.cmd`.
  3. **Zoom first to confirm the row.** Double-clicking a `.py` opens an "Open with" dialog that blocks computer use until the owner closes it.
  4. Progress goes to `build\build_and_stage.log`; `build\build_and_stage.done` holds the exit code.
  5. Check that the log's last line has a fresh timestamp, because a stale `.done` file means the build never started.
  6. Then check that `sha256sum build/nhl24.exe release/nhl24.exe` match.
- **Do not touch:** `release/user/config.json`, `release/user/input_config/*.ini`, game data, saves, the shader cache, or the untracked research folders under `tools/`.
- **Never claim** a build, review or measurement that did not happen.
- **Lesson from T1-03:** a g++ compile probe does not show which overload or template a call binds to. For any change where binding matters, check the disassembly of the staged binary (`objdump -d` on `release/nhl24.exe`, with RVAs from `build/nhl24.map`, base `0x700000000000`).

---

## 4. Taskmaster (lead agent)

The lead owns the queue, file ownership, integration, builds, the owner protocol and all doc updates. Workers never build, commit or contact the owner. They edit only the files they own, in the working tree, and write notes to `build/rz_work/` (untracked). The lead reviews the diff and commits.

**States:** READY → RUNNING → REVIEW → BUILDING → GAMEPLAY_REQUIRED → VERIFIED. A task can also end as REJECTED, or sit in BLOCKED with a reason. Mirror every change in `PERFORMANCE_TASKS.md`; add an `R-STARTUP` row.

**Concurrency:** at most three workers at once, plus QA. Never two writers on the same file.

**Branching:** create `performance/redzone-startup` from `performance/cinematic-renderer-overhaul`. Merge back only after R-06 is VERIFIED, and only with the owner's yes. Never merge into `main`.

### Task queue

| ID | Task | Agent | Depends on | Deliverable |
|---|---|---|---|---|
| R-00 | Re-verify §2: branches, staged hash, first-frame times from `nhl24_frames.csv`, `git status` on the touched files | Lead | — | Status note at the top of `AGENT_HANDOFF.md` §0 |
| R-01 | Dependency audit of the per-function loop (§6 A1–A7) | W3 (Auditor, read-only) | R-00 | `build/rz_work/W3_audit.md`: a verdict for each item with file:line, and the exact split line between parallel and serial work |
| R-02 | Timing, digest and `NHLPORT_REDZONE_*` switches in `module.cpp` (§5) | W2 (Instrumentation) | R-00 | Diff plus `build/rz_work/W2_notes.md` |
| R-03 | Parallel decode and analysis in `PatchSegmentStatically` (§5) | W1 (Patcher engineer) | R-01 (draft may start in parallel, final after the audit) | Diff plus `build/rz_work/W1_notes.md` |
| R-04 | Independent review (§7 checklist) | QA | R-02, R-03 | `build/rz_work/QA_review.md`: blockers, should-fix and notes with file:line |
| R-05 | Build, static checks, binary checks (§8) | Lead | R-04 with no open blockers | Clean build, matching hashes, gates passed |
| R-06 | Owner checkpoint (§9) | Lead | R-05 | Startup times, matching digests, one full match with no crash |
| R-07 | Default on, docs | Lead | R-06 VERIFIED | `PERFORMANCE_FINDINGS.md` results, `AGENT_HANDOFF.md` §0, task states |
| R-08 | (Later, separate mandate) Analysis cache keyed by executable hash plus patcher version | — | R-07 | Not in this mandate |

---

## 5. Design contract (binding on W1 and W2)

**Split each function into a pure phase and an effect phase:**
1. **Pure, parallel:** `DecodeFunction(function_start, function_end, segment_addr, segment_end)`, then `AnalyzeRedZoneLiveness(function)` when red-zone protection is on. These read guest code bytes and produce a `DecodedFunction`.
2. **Effects, serial, in ascending `function_start` order, exactly as today:**
   - `result.*` counters;
   - `covered_ranges` accumulation;
   - `FindMatchingPatch`;
   - `TryPatch` and its re-decode of patched instructions;
   - `rewrite_sites`;
   - the red-zone rewrite and relocation pass;
   - trampoline allocation;
   - every write to guest code or the trampoline area.

**Batching (memory bound):** do not decode all functions first. A `DecodedFunction` holds a `std::map` of full `ZydisDecodedInstruction` records, and the eboot has tens of millions of instructions. Process the functions in batches:
- decode and analyse batch *k* in parallel, then apply batch *k* serially (`apply(k)`);
- optionally overlap `decode(k+1)` with `apply(k)`, but only if R-01 proves that no decode reads bytes an earlier `apply` writes;
- choose a batch size that keeps peak extra memory under about 512 MB, and record the measured value.

**Only start the parallel decode after every write that could affect it.** If R-01 finds that `apply(j)` can change bytes that `DecodeFunction(k)` reads for some k > j, do one of these:
- re-decode that function serially in `apply`, using the existing re-decode pattern after `TryPatch`;
- or put the overlap boundary after the write.

Document which applies.

**Threads:**
- Use a local pool inside the call, joined before return; no new dependency.
- Size: `max(1, hardware_concurrency - 2)`, capped at 12. Reuse an existing parallel-for or thread-pool helper from `src/common/` if there is one.
- Each worker writes only to its own slot in a batch vector.
- `module->mutex` is held by the caller across the whole call, as today. Decode workers must not take it.
- Zydis decoder objects: one per thread, unless R-01 confirms they are immutable and safe to share.

**Switches and logs (W2, `module.cpp` + `src/common/diag_log.cpp` env list):**
- `NHLPORT_REDZONE_PARALLEL`: `1` uses the parallel path, `0` the serial path. The default stays `0` until R-06; R-07 flips it.
- **Always, `LOG_INFO`, per module:**
  - `static patching: <module> <functions> functions, <instructions> instructions, <red-zone fns> red-zone functions, <ms> ms (<mode>, <threads> threads)`, using a steady clock around the per-segment loop;
  - `patch digest: <module> <hash>`, where the hash covers every patched executable segment's bytes **and** the used part of the module's trampoline area after patching.
  - Use a fast 64-bit hash: XXH3 if it is already in `externals/` or `src/common/`, otherwise FNV-1a. Hashing 161 MB must cost under 300 ms; log its time separately.
- `NHLPORT_REDZONE_DIGEST=0` skips the digest once R-07 has verified identity.
- The trampoline area's used size must come from the patcher's own allocator state. Expose a small getter from `cpu_patches` only if needed, and coordinate with W1, who owns `cpu_patches.*`.

**Correctness invariants:**
- The digest is identical between `NHLPORT_REDZONE_PARALLEL=0` and `=1` for the same eboot. This is the gate.
- `RedZonePatchResult` counts are identical too.
- Every warning and error message from the patcher appears the same number of times, in the same order, because they are emitted in the serial phase.
- The non-red-zone static path (`PatchCpuInstructionsStatically`) and the SSE4a fallback (`PatchUncoveredSSE4aInstructions`) are unchanged.
- With the switch at `0`, the code path is byte-for-byte the current one, apart from the new timing and digest logs.

**Errors:** an exception or `ASSERT` in a decode worker is captured, the pool is joined, and it is rethrown on the calling thread with the function address. A failing launch must never hang.

---

## 6. Agents

### W1: Patcher engineer
- **Owns:** `src/core/cpu_patches.cpp`, `src/core/cpu_patches.h`.
- **Mandate:** R-03, as in §5. Keep the serial path as it is; add the parallel path behind a parameter or flag that `module.cpp` passes in. Do not reformat or refactor unrelated code.
- **Deliverable:** the diff, plus notes listing:
  - the phase split with file:line;
  - batch size and peak-memory estimate;
  - thread count;
  - how decoders are made per-thread;
  - how each R-01 finding was handled;
  - the g++ syntax-check output.

### W2: Instrumentation engineer
- **Owns:** `src/core/module.cpp`; `src/common/diag_log.cpp` (env-override list only: add `NHLPORT_REDZONE_PARALLEL` and `NHLPORT_REDZONE_DIGEST` next to the existing `NHLPORT_*` entries).
- **Mandate:** R-02, as in §5. Coordinate the trampoline-used-size getter with W1 through the lead, not by editing `cpu_patches.*`.
- **Deliverable:** the diff, plus notes with the log formats, the hash choice and its measured or estimated cost, and how the digest regions are found.

### W3: Auditor (read-only, first)
- **Owns:** nothing. Writes only `build/rz_work/W3_audit.md`.
- **Mandate:** R-01. Answer each item with file:line and SAFE / UNSAFE / UNSURE.
  - **A1.** Does `DecodeFunction(k)` read any byte outside `[function_start_k, function_end_k)`? Check jump tables (`ResolveJumpTable`), tail-call detection and relative targets. If so, can an earlier function's `apply` write those bytes? `TryPatch` writes in place; the rewrite pass writes jumps into the function and code into the trampoline area.
  - **A2.** Is any state shared or mutable across functions during decode or analysis: static caches, the global Zydis decoder/formatter, `GetContainingModule`, patch tables, allocators? Is it thread-safe for concurrent reads?
  - **A3.** Does `AnalyzeRedZoneLiveness` depend on other functions' results (interprocedural state)?
  - **A4.** Trampoline allocation: is it a bump allocator whose addresses depend on call order? If so, serial address order must be preserved for identical bytes. Confirm it is.
  - **A5.** Can patching run while guest threads exist (other modules loaded later at runtime via `sceKernelLoadStartModule`)? Must the parallel path be eboot-only, or is `module->mutex` enough? Check `module.cpp` callers and `RegisterPatchModule`.
  - **A6.** Where do the ~574k page faults come from: first touch of the mapped image, protection changes, or copy-on-write? Will parallel decode change or help them? Is any `VirtualProtect` per instruction or per page inside the loop?
  - **A7.** Exception handling and logging inside decode (`LOG_*`, `ASSERT`) that would reorder or duplicate when run in parallel.
- **Deliverable:** the audit, plus the recommended exact split line.

### QA: Independent reviewer
- Has seen no worker conversation, only the diff, this handoff and W3's audit.
- Runs the §7 checklist and classifies each finding as **blocker**, **should-fix** or **note**, with file:line.
- Does not fix code. The lead routes each fix to the owning worker.

### Perf: Analyst (the lead may play this role)
- Runs §9 on the owner's logs and writes the results table into `PERFORMANCE_FINDINGS.md`.

---

## 7. QA checklist (R-04): every item must be answered with file:line evidence

**Equivalence**
- [ ] With `NHLPORT_REDZONE_PARALLEL=0` the patcher's code path is unchanged; only logging was added.
- [ ] With `=1`, every write to guest code or the trampoline area happens in the serial phase, in ascending function order. No worker thread writes guest memory or shared state.
- [ ] Each R-01 UNSAFE item is handled as documented, with no silent assumption.
- [ ] `RedZonePatchResult` aggregation, `covered_ranges` order, and log messages are identical in both modes.
- [ ] The digest covers every patched executable segment and the used trampoline bytes, and is computed after all patching of the module.

**Threading and memory**
- [ ] No data race: per-thread decoder state, per-slot outputs, and the pool joined before return on every path, including exceptions.
- [ ] Peak extra memory is bounded by the batch size, with the estimate written down.
- [ ] Thread count is capped, and a 1-core fallback works.
- [ ] Worker threads don't hold or take `module->mutex`, and there is no deadlock with the caller holding it.

**Compatibility**
- [ ] Modules loaded later at runtime are either handled safely or forced onto the serial path (per A5).
- [ ] The non-red-zone path and the SSE4a fallback are unchanged.
- [ ] Linux and macOS builds still compile. The static-patching code is `ARCH_X86_64` and used on all OSes; check the `#if` structure.
- [ ] The switches appear in `diag_log.cpp`'s environment-override list.

**Code quality**
- [ ] Follows `AGENTS.md` / `CONTRIBUTING.md`: no game- or shader-specific hacks, no unrelated refactors, matches existing style.
- [ ] Departures from upstream carry `// nhlport (R-STARTUP): …` comments.

---

## 8. Build gates (R-05, lead)

1. Clean build with no new compiler warnings in touched files: `grep -i warning build/build_and_stage.log`.
2. `build/nhl24.exe` and `release/nhl24.exe` hashes match. `grep -a` finds `NHLPORT_REDZONE_PARALLEL`, `static patching:` and `patch digest:` in the binary.
3. Commit on `performance/redzone-startup` with the attribution lines, and record the staged hash in `AGENT_HANDOFF.md` §0.
4. Create `tools\run_redzone_serial.cmd` (`NHLPORT_REDZONE_PARALLEL=0`) and `tools\run_redzone_parallel.cmd` (`=1`), the same way as the other run scripts.

---

## 9. Owner checkpoint and acceptance (R-06)

**Ask the owner once, in one message:**
1. Launch `tools\run_redzone_serial.cmd`. When the menu appears, quit with Alt+F4.
2. Launch `tools\run_redzone_parallel.cmd`. Play one full Play Now / CPU match, then quit with Alt+F4.
3. Report any crash, hang or visual problem. Say "done" when finished.

**Analyse:**
- `patch digest:` lines in both sessions' `shad_log.txt`. The serial run's log is overwritten by the parallel run, so take it from `nhl24_diag.log`'s message summary if it is captured there. Otherwise ask the owner to copy `release\user\log\shad_log.txt` to `shad_log_serial.txt` between runs, and say so in the owner message.
- `static patching:` ms in both sessions.
- First-frame `t_s` per session from `nhl24_frames.csv`.
- `shad_log.txt` errors against the previous long run.

**Acceptance (all required for VERIFIED):**
- The digests are identical between serial and parallel, and so are the counts in the `static patching:` lines.
- Parallel static patching is ≤ 25% of the serial time.
- Time to first frame in the parallel run is ≤ 13 s, against 21–27 s now.
- A full match with no crash or hang, and no new error lines.

**If it falls short:**
- **Digests differ:** the parallel path is REJECTED until fixed; keep the default at `0`. Diff the per-function results with a debug dump (`NHLPORT_REDZONE_DUMP=1`, owned by W1) on the lead's request.
- **Speed-up too small:** check whether the serial apply phase or the page faults dominate (A6), and record the split before trying anything else.

---

## 10. Documentation duties (lead, every checkpoint)

- **`PERFORMANCE_TASKS.md`:** an `R-STARTUP` row, with state and commit for each R-task.
- **`PERFORMANCE_FINDINGS.md`:**
  - the startup regression: `adb7ff53`, 8–10 s → 24–27 s, cause;
  - the results table (serial vs parallel ms, first frame, digests);
  - the decision;
  - R-08 deferred.
- **`AGENT_HANDOFF.md` §0:**
  - staged hash and its `# port:` line;
  - switches;
  - next action;
  - that the T1 recorder build was replaced, and that rebuilding `performance/t1-recorder` restores it.
- Keep the docs concise. The conversation is not the record.

---

## 11. Continuation rules

- After each completed task, update the queue and start the next READY task without asking.
- If the usage or context limit is close, stop at a clean point. Commit the work in progress on `performance/redzone-startup`, write the exact next step in `AGENT_HANDOFF.md` §0, and end.
- If a decision cannot be undone (merging, pushing, deleting user data, changing a cache version that forces a full recompile), stop and ask the owner.
- Group owner requests: one message per checkpoint, listing the launchers, the scene, what to watch for, and "say done when finished".

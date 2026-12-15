# G4GPU native work: state and next steps

Kept current by the G4GPU session (worktree `C:\github\nhl24pc-g4gpu-claude`, build dir `build\`).
GPU runs only under `C:\github\nhl24pc-test-roots\GPU_BUSY.txt`; the runner waits for the lock,
any nhl24.exe and any ninja build.

## Branch

`claude/g4gpu-combined` (pushed to origin under the same name) on `claude/project-thread-2isqiy`
@ 00acf4bef:

- G4 native backend, hookup, tracer, 033d761f tracker fix, earlier A/B notes.
- Codex G4 commits: SRV colour/depth split, guest colour switch, native colour fast clear
  (`NHLPORT_G4_NATIVE_COLOR_CLEAR=1`), batch lookup, AutoSync elision, slot 38 word copy
  (`NHLPORT_G4_NATIVE_COPY_WORD=1`). Codex never implemented a native slot 54 clear: its notes
  keep slot 54 on guest code until the per-target tracker state is decoded.
- Native render target slots 50/51/53 (`OpSetContextRegs`), on by default;
  `NHLPORT_G4_GUEST_RENDER_TARGETS=1` keeps the guest slots, `NHLPORT_G4_VERIFY_RT=1` runs the
  guest slot and checks its packets against the native plan.
- tools: `game_key.ps1` takes the foreground (ALT tap + AttachThreadInput) and reports
  "posted ... without focus" when it cannot; `start_cpu_match.ps1` retries with focused keys
  and logs how each key was sent. Cause of the three runs stuck at the "Press A" title: keys
  fell back to background messages, which the title screen ignores.

## Built, not yet validated

- Render target slots: first verify run (2026-12-15 06:46) counted 5.2M mismatches and 0
  verified. First one: the guest wrote one more PA_SC_AA_CONFIG (0x2f8 = 0) after a null-set
  MSAA block. The current build logs the mismatch kind counts and dumps the first mismatch's
  guest packets and native writes. Do not run native render targets for timing until verify
  shows 0 mismatches.

## Queued (GPU lock)

1. `g4rt_verify` (exe `scratchpad\nhl24_rt.exe` copied after the dump build): read the
   "render target mismatch" lines in `g4rt_verify\user\log\shad_log.txt`, fix the plan, rebuild,
   repeat until mismatched = 0.
2. Combined comparison, same exe (`scratchpad\nhl24_combined.exe`, roots `g4comb_off` and
   `g4comb_on`), ABBA x2: off = Codex switches off, on = `NHLPORT_G4_NATIVE_COPY_WORD=1` +
   `NHLPORT_G4_NATIVE_COLOR_CLEAR=1`. Runner: `scratchpad\g4_comb.ps1 -Runs ...`, results in
   `C:\github\nhl24pc-test-roots\g4_comb\`. Pool with `scratchpad\pool_ab.py`; check the shots
   for the bright blocks on the ice.

## Next, in order

1. Render target verify to 0 mismatches, then an A/B of roots `g4rt_native` vs `g4rt_guestrt`
   (ABBA x2) plus a visual check. If it holds, delete the guest switch and the verifier.
2. Report the combined comparison; recommend which Codex switches become defaults.
3. Next packet writers after 50/51/53, by calls per flip from the tracer: slot 52 (~37/flip),
   55 (~37), 45/46 (~43), 104/105 (~350/90, check what they are first), then the draw slots
   64-68.

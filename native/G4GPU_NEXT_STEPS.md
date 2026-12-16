# G4GPU native work: state and next steps

> **Superseded 2026-12-16.** The one task queue is now native/TASK_QUEUE.md on branch
> claude/project-thread-2isqiy (section F holds the open G4GPU items from this file). Update that
> queue, not this file. The slot RVA tables below stay here for reference.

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
- Native render target slots 50/51/53 (`OpSetContextRegs`), always on. The guest switch
  and the packet verifier were removed after the ABBA below (last verifier build: 32f2d8a06).
- tools: `game_key.ps1` takes the foreground (ALT tap + AttachThreadInput) and reports
  "posted ... without focus" when it cannot; `start_cpu_match.ps1` retries with focused keys
  and logs how each key was sent. Cause of the three runs stuck at the "Press A" title: keys
  fell back to background messages, which the title screen ignores.

## Render-target verification

- The 06:46 run reported 5.2M mismatches and zero verified. Its length check reported the
  guest's last write (`PA_SC_AA_CONFIG = 0`), not necessarily where the sequences diverged.
- The 07:10 dump-build run (`g4_comb\1_g4rt_verify.log.txt`, identical to
  `g4rt_verify\user\log\shad_log.txt`) exited with guest access violations (`0xc0000005`
  on Job3/4/5) after 28 startup frames, before warm-up or any verifier report. The install
  message `23 slots patched, 0 mismatched` is not a render-target comparison.
- The plan now reproduces the second slot-7 write before `CB_TARGET_MASK`: guest
  `0x5c0d870` writes slot 7 at `0x5c0d984`, then writes it again with the extra block
  (`0x5c0ddba`) or null (`0x5c0d99c`). Previously the plan emitted the second write only
  when the extra block existed. Do not add a duplicate AA_CONFIG based on the length report.
- `g4rt_verify_slot7`: the rebuilt release reached a 60 Hz CPU-vs-CPU match and exited 0.
  With only `NHLPORT_G4_VERIFY_RT=1` set among the G4 switches, the last report at 9,000
  flips counted **1,677,325 verified, 0 mismatched, 15,356 skipped** (99.1% compared).
  The verifier still renders via the original slot and skips command-buffer rollover or
  undecodable sequences. This confirms the comparable writes, not native replay speed.
- The follow-up also copies the dispatch counter into its snapshot after native slot 50
  as guest slot 49 does. Slot 51 does this before applying its UAVs; slot 53 uses the same
  copy for both descriptor paths. The verifier checks the snapshot even if the packet
  comparison is skipped. `g4rt_verify_snapshot` reached a 60 Hz CPU-vs-CPU match and
  exited 0; at 6,600 flips it reported **1,185,823 verified, 0 mismatched, 11,202 skipped**.
- `g4rt_native_snapshot_a1` ran the same executable with native RT (verifier and both
  Codex switches off). It exited 0; the 4,995 frames after the on-ice marker averaged
  55.02 FPS (16.67 ms median, 34.87 ms P99) with zero draws skipped for pipeline or bind
  failures. The gameplay shots at 17:49 and 14:15 show no bright blocks on the ice.
  This is a smoke run and the first native leg, not a native-vs-guest comparison.
- **RT ABBA (same exe, 60 Hz, 85 s after the on-ice marker per leg):** native a1/a2 vs guest
  b1/b2 (`NHLPORT_G4_GUEST_RENDER_TARGETS=1`). Pooled native 55.02 FPS, 22.67/34.99 ms
  p95/p99, 4.17 frames >50 ms per 1,000, 10.12 us/draw bind (9,354 frames); guest 52.79 FPS,
  25.85/45.56 ms, 7.91 per 1,000, 11.43 us/draw (8,975 frames). Both native legs beat both
  guest legs on FPS, p99 and hitches. At 2,000+ draws the sample is small (530/631 frames)
  and guest was ahead on FPS (33.6 vs 30.2), so heavy scenes still need the draw work.
  Pool script: `%LOCALAPPDATA%\Temp\opencode\pool-nhl24-rt-abba.py`.

## Combined ABBA artifacts

`C:\github\nhl24pc-test-roots\g4_comb\` runs 2â€“5 complete the first off/on/on/off block
with `scratchpad\nhl24_combined.exe`. Both optional switches are unset for off and set to 1
for on (`NHLPORT_G4_NATIVE_COPY_WORD`, `NHLPORT_G4_NATIVE_COLOR_CLEAR`). These are not
native-vs-guest RT runs.

Using the `pool_ab.py` in-match workload proxy (`draws + dispatches >= 1000`), the complete
block gives off 55.8 FPS, 21.70/31.90 ms p95/p99, 3.46 frames >50 ms per 1,000 (13,011
frames); on 54.0 FPS, 23.42/34.98 ms, 4.76 frames >50 ms per 1,000 (11,968 frames).
Runs 7â€“8 (on) ended before a match; runs 6 and 9 (off) have gameplay but cannot complete
the second ABBA. Adding the unpaired off runs reverses the pooled mean-FPS direction, so
do not use that pool to change defaults. Existing on/off match screenshots confirm play
on ice, and the inspected on/off ice shots do not show the reported bright blocks; these
are unmatched samples, not a visual clearance. Keep both switches opt-in.

## Next, in order

1. Done: RT ABBA held; the guest switch and verifier are deleted.
2. If evaluating the Codex switches further, complete a balanced gameplay comparison and
   capture matched ice scenes. The current artifacts do not support changing defaults.
3. Skip the following for packet-writer replacement (RVAs checked against the local eboot):

   | Slot | Graphics / compute RVA | Behavior |
   |---|---|---|
   | 52 | `0x5c05630` / `0x5c116a0` | Returns `[[ctx+0x60090]+0x1880]`, the current target set. |
   | 55 | `0x5be9590` / `0x5be9590` | Bare `ret`; no assigned return value. |
   | 45 | `0x5c05290` / `0x5c11310` | Bare `ret`. |
   | 46 | `0x5c052a0` / `0x5c11320` | Copies `u32[ctx+0x6009c]` to `u32[ctx+0x600a0]`. |
   | 104 | `0x5c093b0` / `0x5c15980` | Stores an SRV resource pointer into the stage binding and ORs its dirty bit at binding `+0x18c8`. |
   | 105 | `0x5c09400` / `0x5c159d0` | Uses `0x5c0b270` to pack a 16-byte sampler into the stage binding and ORs its dirty bit at `+0x18c0`. |

   Slots 104/105 are inputs to binding translation, not PM4 writers. Convert their state
   together with its consumer rather than replacing the setters in isolation.
4. Next packet writers: draw slots 64â€“68. Graphics entry points, in order:
   `0x5c06f90`, `0x5c07510`, `0x5c078f0`, `0x5c07de0`, `0x5c07f90`. The common
   graphics state flush is `0x5c0bd50` (compute counterpart `0x5c17a20`).
   Start from the actual draw-writer calls: 64/65 use `0x74d4da0` after additional
   setup (including `0x5c0c090` and `0x74d6080`); 66 uses `0x74d4e80` after
   index setup. They are not simply wrappers around the draw packet.
   Slot 67 takes primitive enum/count/instance count in `EDX`/`ECX`/`R8D` and emits a
   non-indexed `DRAW_INDEX_AUTO` (`0x74d4da0`, seven dwords including padding). Slot 68
   takes primitive enum/argument-buffer object/byte offset in `EDX`/`RCX`/`R8D` and emits
   one non-indexed `DRAW_INDIRECT` (`0x74d4ef0`, nine dwords including padding). Its
   argument VA comes from `[object+0xb0]`; vertex/instance SGPR nibbles come from
   `[[[ctx+0x600c8]+0x480]+0x27]`. GPU-produced indirect args must stay on the GPU.
   Both flush dirty graphics/LCUE state before the draw, then update render-target
   tracking and stamp the backing objects after it. Keep those side effects in the
   parity run and replace only the draw reservation in place, not the whole range.
   `OpDraw` has no `ForkDevice` implementation yet; recording it today would drop the
   draw. Verify live Liverpool state before routing to `Rasterizer::Draw(false)` or
   `DrawIndirect(false, ...)`. Isolate with `NHLPORT_NATIVE_IR=0` during that first
   test; before combining, verify the RC2 scanner preserves the G4 record and adjacent
   guest packet offsets.
   A slot-67 verification stage written by Codex (tagged NOP rewrite of the
   `DRAW_INDEX_AUTO` reservation, `NHLPORT_G4_VERIFY_DRAW67` / `NHLPORT_G4_NATIVE_DRAW67`,
   needs `NHLPORT_NATIVE_IR=0`) is saved, unbuilt and untested, as
   `native/G4_SLOT67_WIP.patch` (made against 32f2d8a06; its
   trace hunk needs rebasing over the verifier removal). Its "native" mode still replays
   through `Rasterizer::Draw(false)`, so it is a parity stage, not the native draw path.

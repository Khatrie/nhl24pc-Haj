# Codex handoff, December 14-15, 2026 (summary)

Codex worked on the laptop during the Claude usage outage, on local branches codex/native-dec14
(main checkout, from 90e8d468) and codex/g4-tracker-dec14 (G4 checkout). This is the short form,
condensed 2026-12-16. The full run log (every run, screenshot name and timing) is
`git show 13e45b96:native/CODEX_HANDOFF_LOG.md`. Captures are under
C:/github/nhl24pc-test-roots/codex14; timing tools build/codex-compare-runs.py and
build/codex-opening-costs.py.

## What was validated and kept

- **381604bc** (G4 equivalents 33f3ae2d, c3645cf5): materializes pending attachment clears and
  uses the live seeded depth clear where the packet path does. Restored menu text, faceoffs, full
  skaters and the broadcast view.
- **6c033426d** native pipeline warm-up (runtime compiles 963 -> 56 in one warmed profile);
  **f3c98d2f1** bulk copy of native register seeds; **31069fe68** encoder lock stripes.
- **e44f0ac8** Stage 2 content memo key: 98.1% attachment memo hits vs 17.2% keyed by pointer (cache diagnostic, not a timing run).
- G4: **8e9d1009a** batch lookup by command buffer and batch ID (passed the combined match);
  **4ccd14090** native colour fast clear (`NHLPORT_G4_NATIVE_COLOR_CLEAR`, opt-in);
  **881d75232** AutoSync elision after native dispatch (`NHLPORT_G4_ELIDE_AUTOSYNC`, opt-in);
  **75eee953e** slot 38 four-byte buffer copy (`NHLPORT_G4_NATIVE_COPY_WORD`, opt-in).
- These were folded into the Claude branch later; native mode 2 with Stage 2, warm-up and stripes
  is now the default (findings file, "Laptop results").

## Rejected or archived

Listed in native/NATIVE_DRAW_PATH_PLAN.md, "Tried and rejected", "Rejected or archived by Codex".

## Findings that still matter

- Opening hitches are VMA dedicated allocations (20-31 ms per 1080p image, all 48 sampled slow
  allocations dedicated, memory type 1) and refresh guest copies (one 476 ms opening frame had
  397 ms in refresh copies). This is the target of queue section A.
- The combined soak counted 2.58M logical WaitIdle operations and 768,912 barriers in ~8.59M
  native operations; the Vulkan G4 bridge treats OpBarrier as a no-op and relies on the resource
  tracker.
- Slot 54 clear (graphics 0x5c05740, compute 0x5c117b0) walks render-target state and changes
  pending flush flags, so it stays on guest code: colour lanes read each view from target set
  +0xe8+8*i and a 0x40-byte block from view +0x190; depth reads target set +0x128 and copies
  0x34 bytes; bits 8 and 9 of the mask lead into depth and stencil (stencil not confirmed).
- The SRV counter includes slots 60 and 61; a request alone does not show a pending CMASK clear.
  Don't read GPU cache state from a recording thread.

## Still open

Moved to native/TASK_QUEUE.md: slot 60 tracker masks, slot 54 per-target state, the
`NHLPORT_IMAGE_RECYCLE_EXTEND` and `NHLPORT_FLIP_TIMING` captures, and the mode 3 + G4 soak.

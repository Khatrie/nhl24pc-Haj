# Codex handoff summary (codex/native-dec14, December 14-15)

Branch `codex/native-dec14`, 16 commits on top of `claude/project-thread-2isqiy` @ 90e8d468. Full notes:
`native/CODEX_HANDOFF_LOG.md` (authoritative). Captures: `C:/github/nhl24pc-test-roots/codex14`.
Scripts: `build/codex-*.py|ps1`.

## What Codex changed

- **bb9cbda1** brings in, as one squashed commit:
  - `claude/stage2-native-allocator` 186a168b: resource observer, upload-page ring and target
    memo, opt-in with `NHLPORT_STAGE2_ALLOC=1`.
  - `claude/pipeline-reuse-sig` f4f8bf4c: specialization-signature reuse and copy-worker lazy wake.
  - The seed-state patch (`0001-Native-IR-own-clip-raster-blend-and-tess-registers-i`).

  Host tests were dropped per AGENTS.md. Checked: every file of both branches matches HEAD, except
  for later Codex edits and the dropped tests. Only 2 of the seed patch's added lines differ, from
  later reformatting. So `git am -3` of that patch is not needed and would only conflict.
- **41e5f571**: ResolveVertexInputs runs under the lookup lock. It read mutable shader info after
  Prepare released the lock.
- **6d1fa02e**: pipeline reuse verification also covers the native full lookup.
- **e44f0ac8**: the Stage 2 target memo is keyed by block contents instead of the snapshot pointer.
  Hits went from 14.6% to 98.1%.
- **381604bc**: the native path applies pending attachment clears before drawing (CMASK/HTILE
  consumed for the bound slice, implicit depth clear from the seeded register). This, not the seed
  patch alone, restored menu text, faceoff close-ups, full skater models and the goal overlay. The
  seed patch alone still gave purple ice and textless menus.
- **6c033426**: `NHLPORT_NATIVE_PIPELINE_WARMUP=1` saves and preloads native pipeline variants.
  Runtime compiles went from 963 to 56 on the second launch.
- **f3c98d2f**: unowned seed registers are copied in contiguous spans. Bind median fell from 11.66
  to 10.97 ms in one band; frame median unchanged.
- **31069fe6**: `NHLPORT_NATIVE_ENCODER_STRIPES=1` gives 16 encoder lock stripes. Lock wait fell
  from 587 to 45 ns.
- **2f336fee**: experimental `NHLPORT_NATIVE_IR=3`, which keeps packet offsets while skipping
  graphics state. Mode 1 stalled once on overwritten inline label storage; mode 2 stays the
  validated path.
- **tools** (4962aaa1, 31ad74ff, 8092e048): start_cpu_match.ps1 survives trace-log contention,
  records the game exit after retries and closes a game that fails warm-up.
- **Uncommitted** (committed by me as Codex's work): opt-in `NHLPORT_FLIP_TIMING=1` (liverpool,
  presenter), `NHLPORT_IMAGE_ALLOCATION_STATS=1` and `NHLPORT_IMAGE_RECYCLE_EXTEND=1` (image.cpp),
  and log updates.
- G4GPU work is in the separate `nhl24pc-g4gpu` checkout on `codex/g4-tracker-dec14`. It is the peer
  session's area.

## Codex's results

- Known-good configuration: `NHLPORT_NATIVE_IR=2 NHLPORT_STAGE2_ALLOC=1
  NHLPORT_NATIVE_PIPELINE_WARMUP=1 NHLPORT_NATIVE_ENCODER_STRIPES=1`. The combined G4 run adds
  `NHLPORT_G4_NATIVE_COLOR_CLEAR=1 NHLPORT_G4TRACE=1`.
- The native-soak run (combined, 620 s) exited 0:
  - 57.9 fps mean, 16.67 ms median, 28.18 ms P99;
  - zero dropped draws;
  - intermission, replay preview and second period all rendered.
- Remaining hitches come from VMA image creation (dedicated allocations, 20-31 ms each), guest
  texture refresh copies and page faults. They do not come from pipeline compiles once warm-up is on.

## What Codex says comes next

1. Run the queued comparisons:
   - `NHLPORT_IMAGE_RECYCLE_EXTEND=1` (256 MiB recycle budget) A/B, with `NHLPORT_FLIP_TIMING=1`;
   - a 507 ms frame was a 473 ms flip/EOP bind item; investigate it.
2. Settle the mode 2 vs mode 3 comparison, with the warmed profile, before any default change.
3. Make Stage 2, warm-up and stripes the defaults once paired timing confirms them. Then remove the
   switches (A/B only while validating).
4. G4 side, for the peer: slot 60 tracker masks and compression flags, and the combined mode 3 + G4 soak.

## The seed-state patch

The file was at the repo root as `0001-Native-IR-own-clip-raster-blend-and-tess-registers-i.txt`,
not `.patch`. Its content is already in bb9cbda1 (see above), so nothing was applied on top.

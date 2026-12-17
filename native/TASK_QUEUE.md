# Task queue (the one queue)

This is the single, authoritative queue for the native work. Every agent (OpenCode, Claude, Codex)
takes the next item from here and updates it here. It replaces native/NEXT_STEPS.md (never pushed)
and the "Next, in order" list in native/G4GPU_NEXT_STEPS.md on branch claude/g4gpu-combined, whose
open items are moved in below (section F).

Rules: finish or drop an item here, with its result in native/NATIVE_DRAW_PATH_PLAN.md (the
findings file). Newest decision wins. Check "Tried and rejected" in the findings file before
starting anything; don't repeat a rejected experiment without new evidence. Tests run on the
newest branch, 60 Hz CPU vs CPU, in-run A/B or ABBA, and every A/B switch is deleted once its
test passes (Khat: plan for full native, no on/off switches except for testing).

Baseline switch (Khat, 2026-12-16): from the ua7-* runs on, A/Bs run uncapped (game vblank 240 Hz,
present Mailbox: runner -Vblank 240 -PresentMode Mailbox) and are compared only with other uncapped
legs. All earlier numbers in this queue and the findings file are capped (60 Hz vblank, Fifo) and
are history, not a reference. New reference: the off arm of the ua7 run (exe-combined1
C000F4C99CF7, BUF at ARI, 3 legs, decide.py): <1500 draws 114.5 FPS, bind busy 7.85 ms, 8.65
us/draw, p99 14.6, 3.1 frames >20 ms per 1k; 1500-2000: 72.3 FPS, 12.25 ms, 6.67 us, p99 26.3;
2000-3000: 60.4 FPS, 15.33 ms, 6.65 us, p99 27.1, 44.7/1k; 3000+: 49.3 FPS, 18.85 ms, 6.01 us, p99
34.6, 330/1k. Simulation does not follow the flips: the game clock ran 102-212 s per 32 s wall
uncapped vs ~111 s per 15 s capped (stoppages make it noisy), so uncapped legs leave the match
timing alone.
Measurement rules (cloud review 2026-12-16, findings "Cloud review of the approach"): decide A/Bs on
bind-thread busy ms per frame (`bt_busy_ms`), `bt_full_ms`, us/draw, slow-frame counts and p99 per
draw bucket (< 1500, 1500-2000, 2000+, cinematic 3000+), not on capped FPS: the after-20 s rows sit
at 59.3-59.8 and all frames at 57.6-59.0, so gains there show as well under 1 FPS. At least 3 legs
per side (in an in-run A/B, each on or off period is a leg); when the gap is under ~2% of the
metric, add legs until the spread within a side is smaller than the gap, or record it as
inconclusive. Every
probe first catches a call known to happen in the same run (positive control); a zero result
without one is no result.

Goal and current reference (findings file, "Range-scoped cache invalidation", 2026-12-16, BUF at
ARI): all frames 59.00 FPS, p99 22.1; first 20 s on ice 55.73 FPS, p99 35.9; 2000+ draw frames
55.70 FPS, p99 34.4, bind 15.42 ms/frame. 60 fps at ~2,800 draws needs bind at or under ~6 us/draw
plus no hitches in the opening 20 s. Gameplay hitches come first. The home team sets the arena:
compare only legs with the same home team.

Last updated 2026-12-16 (cloud review of the approach). Status: ✓ done, ✱ in progress, ○ not started.

## A. Opening hitches: native image memory (image memory plan in the findings file, sections 4.1-4.6)

1. ◐ Pools by class with explicit block sizes, picked per image's memoryTypeBits, grow-ahead on a
   background thread, WITHIN_BUDGET fallback to the next memory type (plan 4.1).
   Built with A2/A3 behind `NHLPORT_IMAGE_POOLS` (off by default): one-block pools (VMA locks a
   pool while it grows), 128 MiB attachment / 64 MiB block-compressed classes, one spare block per
   class and memory type, zeroed on first GetBarriers via the upload command buffer. ABBA
   (exe-pools1 4E19694EBD4B, BUF at ARI, 2 legs each): first 20 s 58.83 vs 57.50 FPS, p99 22.8 vs
   29.0; 2000+ draws 57.47 vs 57.48; allocations over 4 ms 0 vs 3-8; visuals clean (anthem,
   faceoffs, replay). Then fullest-block-first placement and a quarter-block size cap: images
   without room 243-661 -> 2, dedicated 196-459 -> 1. ABBA exe-pools2 A63BBE7D4452, BUF at ARI,
   3 on / 2 off: first 20 s 57.92 vs 57.01 FPS, p99 26.1 vs 30.0; 2000+ draws 58.00 vs 57.39, p99
   23.4 vs 27.0; after 20 s 59.81 vs 59.56; GPU busy unchanged. Default now, switch removed.
   Open: ~0.8-1 GiB free inside blocks (2.4 GiB blocks, 1.4-1.8 GiB used); one leg in five hit
   the 8 GiB card's heap budget (1639 refused growths, 68 fallbacks to dedicated). Next: smaller
   blocks or retiring sparse blocks by moving their few images (GC already frees them). Do this
   right after A7 (cloud review 2026-12-16); pass criteria: VRAM peak, refused growths, dedicated
   fallbacks, no slower first 20 s.
2. ✓ Every pooled image starts defined: clear colour/storage/MSAA to 0, depth 0.0 / stencil 0, new
   SetBackingSamples backings and skipped mips too (plan 4.2). Before building, the cheap check:
   one match with the pool build zero-filled, one with the current build NaN-filled (plan 5.1).
   Note: plain VMA suballocation without a pool did not go black in 4 matches (2026-12-16).
3. ✓ GC counts free pool bytes as free (`vmaCalculatePoolStatistics`) (plan 4.5).
4. ✓ A/B on the newest branch: opening 20 s slow-frame count, vma_image_create_ns, dedicated count
   (`NHLPORT_IMAGE_ALLOCATION_STATS=1`), VRAM peak, visual check at opening, faceoff and first replay.
5. ○ Transient key pool for Ps4TransientTexturePool images, pre-created at match load (plan 4.4).
   Never alias the D32S8 / R32F pair.
6. ◐ Streamed textures without page watches (plan 4.6). bindprof3: the remaining slow frames are
   bursts of ~26 first uploads (58 MB) per frame 8-18 s after the faceoff (findings, "What is left
   after pools"). Probe `NHLPORT_STREAM_PROBE` (src/core/native_stream_probe.*, uncommitted in
   the laptop working copy). stream-probe1: vtable 0xa4b11e8 matched eboot-relative (base 0x5600000)
   but slots 12/14 got 0 calls; a second vtable at eboot+0xa4b1478 holds the same two functions
   (probably the one used). Pool read: PoolSize 1050 MiB, sweepable on; sweepable object is a
   pointer at pool+0x10870, 537 pages of 2 MiB, ~[0x1160000000, 0x11a3200000); small pool 64 x 64 KiB
   at 0x1140000000; pool+0x10888 contiguous reading is wrong. First uploads in the burst window are
   only partly in-pool (counted pages with addresses only); large ones also near 0x1218000000, and
   steady re-uploads at 0x1100000000 ~1.7 GB / 10 s. stream-probe2 (2A090598C0FB): both vtables
   (0xa4b11e8, 0xa4b1478) hooked, slots 12/14 0 calls in a full match (no positive control). Burst
   window first uploads: 806 images / 384 MB, 94% by count and 62% by bytes in the sweepable pool,
   0% after a swap-in; R8 video planes at 0x1218xxxxxx already streamed. Steady re-uploads cost
   ~0.3 ms/frame CPU in heavy frames (mostly GPU-invalidated, not CPU). Decision: no completion
   hook; parked. Do A7 (general) instead.
7. ✱ First uploads of CPU-written images off the bind thread (general, no game hook): guest memcpy
   into staging on the copy workers, bind thread records only the copy, one wait before submit.
   Burst window refresh CPU 244 ms per 10 s plus the memcpy faults. Claude developer. First, at run time: read settings +0xb0 /
   +0xb2 for the backing, and log calls to Rc2Ps4Texture slot 12 0x5c1d440 and slot 14 0x5c1d5a0
   with return addresses during a match to confirm the completion point (Q26, ~60% sure). This
   logging needs a positive control in the same run (a forced texture stream-in), unlike
   stream-probe2.
8. ○ Codex captures still pending: `NHLPORT_IMAGE_RECYCLE_EXTEND=1` (bounded 256 MiB) and
   `NHLPORT_FLIP_TIMING`; drop them if step 1-5 make them moot.

## R. Removals approved by Khat (2026-12-16)

1. ◐ Utah branding, uniform monitor and patch hiding: memory_patcher.cpp restored to upstream
   81489374e (UI dictionary hook, 2 s full-memory uniform scan at ~50% of a core: gone; uncommitted).
   Still to remove from texture_cache.{h,cpp}: texture override system (164dba1a4, 8683121ce,
   1f4c274ad, override parts of f9bbb2101 / a3e4807c3 / df718b0b7), Coyotes crest hiding, the
   texture dumper (DumpImageToDisk, NHLPORT_DUMP_*), and the Be a Pro portrait override (2cf4f4495,
   a8373c1f8; does not work, redo after full native). Keep anisotropic/LOD bias, alt_tile, depth
   alias and barrier fixes. Done in the working copy (texture_cache.cpp 3,734 -> 2,591 lines).
   Kept: controller prompt packs (Khat's launcher prompt_layout, used by the tests); their hash
   readback no longer calls scheduler.Finish() (download, hash in a DeferOperation callback,
   override uploaded a frame or two later).
2. ○ Native prompt packs: replace prompt textures at RC2 resource creation (observer onCreate
   name/identity, S6.1) instead of hashing uploads. Needs the prompt textures' RC2 names.

## B. Bind cost per draw (2000+ draw frames; cinematics reach 3,300 draws at 33-41 FPS)

   **Baseline correction (Q28):** the frozen test snapshot lacks the shipped v01.00 depth-prepass /
   spotlight-shadow-cache patch. Do not use old uncapped runs as the patched-product reference.
   Buffer binding diagnostic (NHLPORT_OBTAIN_DIAG, obtain-diag1, 10 s mid-match, 964,875 native
   draws): per draw ~6.2 small read-only stream copies (42 ns + copy-worker hand-off, 1.6 GB/s)
   and ~3.4 full lookups of ~0.8 MB read-only formatted V#s (132-139 ns, sync needed 0.3%;
   ~4.5% of the bind thread) that skip the obtain memo (memo only for is_written ||
   !is_texel_buffer). All ranges classify `unknown` vs the RC2 resource table snapshot (to check).
   (A) texel memo: exact, no gain, not kept; (B) safe stream dedupe ceiling ~21% of stream copies
   (~1-2% of busy), not built. Both + NHLPORT_OBTAIN_DIAG saved in
   native/OBTAIN_MEMO_TEXEL_AND_DIAG.patch. Regression check (same session, FCB8A2E458C6 vs
   2187CBC60382, 3/3): no difference (old 6.98 vs new 7.12 us/draw at 2000-3000, inconclusive; new
   clear better on cp/gpu/p99/FPS below 1500); the earlier "6% slower" was across sessions.
   Measurement floor: within one arm, 2000-3000 us/draw spans 6.62-7.78, so gains under ~5% need
   more than 3 legs per side. Pre-existing, not chased: "native RC2: no room for the list end
   NOP" errors in every run (68-742 per match).
   Parallel list translation step 2 (planner on one worker thread, NHLPORT_NATIVE_IR_PLAN=thread,
   uncommitted): pt-verify1 (165169CCC827, CBJ at BUF: arenas now vary, check every leg) ran clean
   (0 criticals, 0 key mismatches, 0 fallbacks, 0 read faults, visuals correct) but verify flagged
   91% of draws "resources or vertex inputs differ" (comparator suspected), and one planner is busy
   ~10 ms/frame while the bind thread waits ~4.3 ms/frame for plans. Developer is adding per-field
   verify detail and a planner time breakdown before any ABBA.
   pt-verify2 / pt-split1 (AC915C7F5D64, fake date 2026-12-16 = BUF at ARI; both legs had verify
   on, so ~47 FPS is the verify cost, not a regression): only differing field is `flatbuf stage 3`
   (24 dwords, 91% of draws, visuals correct); planner ~10 us/draw (walk 1.4-1.6, lock wait
   0.8-1.2, pipeline lookup 2.1-2.4, ResolveResources 3.9-4.3 ms/frame); bind Execute 11-13
   ms/frame (plan apply 3.5-4.1, rest 7.4-8.9 incl. verify); bind waits 4-5 ms/frame for plans.
   PAUSED by Khat (2026-12-17). Next on resume: explain the stage 3 flatbuf dwords, make the
   planner skip what the bind thread redoes (table=true), skip R's duplicate translation, then a
   clean (no verify) same-session ABBA with NHLPORT_FAKE_DATE=2026-12-16. Planner code is
   uncommitted in the working tree (vk_rasterizer.*, native_ir/ir_translator.*, native_backend.h,
   bridge/fork_backend.*). Runner now clears NHLPORT_* between legs.
   2c (list-step flat rebuild: a stage's flattened user data rebuilt from the list's frozen op 36
   heap + live host table, skipping the SRT walk and spec-signature walk; NHLPORT_NATIVE_TABLE_FLAT)
   saved as native/LIST_STEP_2C.patch, not kept: build exe-flat1 1FC02A3AF6B3 hung at boot (16
   frames, 0 draws, black screen, no critical) with PREWALK+FLAT+VERIFY, and its own estimate was
   3-4% saved against the pre-walk's measured +0.9 us/draw (~13%). Decision: a single-thread
   list step cannot pay for itself; the list/draw split is only worth it as the base of parallel
   recording (0b phases 3-4). Do not iterate further single-thread list-step increments.
   Corrected on/off complete: FCB8A2E458C6, 240 Hz/Mailbox, BUF at ARI, 3 legs/arm,
   loader verified. 2,000–2,999 draws: 14.87 vs 16.60 ms bind busy, p99 25.03 vs 36.53;
   6.91 vs 7.03 us/draw inconclusive. Fully detailed in findings “Game-side heavy-frame audit”.
   Frozen test XML now matches the shipped patch. Next: attribute 512x256, 2048x1024 and
   768x432 passes to actual producers/consumers; keep 2b parked and don't drop passes by format.

0. ✱ Per-list precopy of RC2 op 35/38 constants on the command thread (S6.3; ~9% of busy bind
   time today goes to per-draw copies with a wait each). Claude developer, NHLPORT_CONST_PRECOPY.
   Cinematic target: <= ~5 us/draw (now ~7.4), so 0b is required after it (cloud review
   2026-12-16: after this ABBA, B4's measurement, then 0b; B3 folds into 0b).
   pc-on1: 99.6% of ring-backed constant binds hit (5.22M hits, 18,945 misses), 1,311 MB copied
   in 459 ms over the match on the command thread. Clean ABBA: no gain (55.96 vs 57.31 FPS in
   2000+ frames); the per-draw EndBatch/wake cost is ObtainBuffer guest syncs, not constants.
   Off by default; reused by 0b. (findings, "Tried and rejected")
0b. ○ Native table binding, two-step (design 2026-12-16 in findings "0b design"; phases 1-4 below
   replace the sketch that follows). Phase 1: translated T#/S# slots, single thread, behind the
   list-step / draw-step interface, NHLPORT_NATIVE_TABLE + _VERIFY (0 mismatches over a match),
   est. 7-10% of busy bind. Phase 2: static (range, offset) map, per-list pre-walk, segment plan
   (barriers/layouts per segment), buffers + vertex/index in the list step, slot-based pipeline key;
   Phase 1 done (exe-table1 3DDA3DF6B5EE): verify 141.6M checks 0 mismatches; image lookups 84.1%
   hits, 15.8% revalidated, 0.14% translated. Uncapped ABBA 3/3: 2000-3000 draws bind busy 15.10
   vs 15.75 ms and 6.41 vs 6.75 us/draw (both clear, -5%); <1500 and 1500-2000 us/draw level.
   Default, A/B switch removed (NHLPORT_NATIVE_TABLE_VERIFY stays), f7e7193fd. Phase 2a (static
   source map, ShaderBinaryVersion 11, uncommitted) built as exe-map1 A5EDDD766570; map-warm1
   coverage over 940 pipelines: range 11,580, constant 3,968, nested/literal/dynamic 0, unmapped
   4,409 (22%), so the list step waits until the unmapped bindings are explained (claude
   developer, breakdown by kind and reason). Test-root warm cache (_frozen_user\cache) re-seeded
   from map-warm1 (version 11, no v10 copy kept, per Khat): builds before 2a start cold in roots.
   2a committed 983e05e95 (unmapped were all vertex-table buffers: map is complete). 2b (list-step
   pre-walk) verify FAILED: exe-walk1 50BCF7741DB1, 268.4M checks, 2,636 mismatches: T# bytes at
   the source address changed between list start and the draw, at 0x11603fea00 (TextureStreamingPool
   sweepable region) and 0x10d30xxxxx (probably op 37 tables). Only op 36 heap pages are frozen per
   list; fix in progress: list-start reads only from the list's own op 36 heap, other sources read
   at the draw, mismatch log names the op.
   Correction: the mismatches were the pre-walk sharing sources between draws by a 64-bit hash of
   (map, range values) without comparing the values; exact comparison + a guard on the values the
   sources were built from fixed it: exe-walk6 9785FEF6FD5C verify 245.4M checks, 0 mismatches.
   Uncapped ABBA 3/3 (PREWALK on vs off, same exe): pre-walk clearly worse in every bucket
   (2000-3000 draws 8.46 vs 7.55 us/draw, bind busy 19.78 vs 17.94 ms, p99 43.5 vs 36.3; <1500
   11.29 vs 10.56 us/draw). 2b is NOT committed (uncommitted in the working tree). Open, before any
   2b work is kept: the OFF arm is itself much slower than phase 1's numbers (2000-3000 draws 7.55
   us/draw vs 6.41-6.65 on exe-table1 / exe-combined1), so the 2b build adds cost even with the
   pre-walk off (always-on list-step timers and logging, FreezeRecord saving handles always) or the
   v11 warm-cache re-seed changed conditions. Next: same-day uncapped A/B of committed HEAD
   (983e05e95) vs the 2b build with PREWALK=0 to separate the two, then decide 2b's shape.
   draw step const-only. Gate: list-step ms vs draw-step ms in cinematic frames; if the list step
   alone is > ~12 ms, workers will not help. Phase 3: secondary command buffers on one thread
   (identical output). Phase 4: 2 then 3 recording workers.
   Earlier sketch (Q27, findings "Engine model"): per list, translate each heap slot once
   (32-byte wrapper descriptor -> view/sampler/buffer, cache by content across lists); per
   pipeline, map each shader binding to (range, byte offset) from its A records and the shader's
   SRT reads; per draw, slot address = shadow[range] + offset -> translated slot, no flattened
   user data walk, T# hashing or texture-cache lookup. Verify mode against the current path.
   Cloud checks still open: +0x148 rewrites mid-frame with a positive control; op 38 = op 35.
   Pass census (`NHLPORT_PASS_CENSUS=1`, diagnostic, frames closed at the guest flip; 2026-12-16,
   q28-census2, shipped patch on, CPU match 240 s, gameplay confirmed by shots): 1316 frames of
   2000-2723 draws, median 16 passes with draws. Per frame: G-buffer 1920x1080 5 MRT 705 draws,
   512x256 R16F+D16 415, 768x432 RGBA16F+D32 344, 2048x1024 depth-only 289, 1080p R11G11B10 277,
   1080p RG16F+R8 186. 39% of draws repeat geometry already drawn in an earlier pass of the frame
   (key: index address/width, draw range, base vertex, instances, first instance, topology, hash
   of the ordered V# table; 0% unkeyed). Largest flows: 768x432 -> G-buffer 225/f, 768x432 ->
   1080p R11G11B10 179/f, 512x256 -> 512x256 154/f (several views of one size), 512x256 ->
   2048x1024 117/f. These are reuse candidates only (same draw arguments, not proven same shader
   output or visible result). No 3000+ draw frame occurred in this run or the patch-on A/B legs
   (max 2793), so the cinematic side is not classified yet: it needs a scene with an NIS.
   Summary script: %TEMP%\opencode\q28-census-summary2.py.

1. ◐ Native IR planner split (`NHLPORT_NATIVE_IR_PLAN`, off by default, b645dc945): the command
   thread plans each draw (pipeline + resources, attachment formats predicted from CB/DB), the bind
   thread binds. 100% of 7.1M draws planned, 0 key mismatches, bind CPU per draw -20..35%, but 2x
   slower overall while it drained before every list with any queued write (drain sites: InlineData
   94%, CopyBuffer 5%). Now it drains only when a queued write overlaps an RC2 upload page, or a
   16 KiB window at a descriptor table the planner reads (Q25 rule); counters log list and table
   drains. ABBA plan3 (EFB323B2F1C2, BUF at ARI): 0 list and 0 table drains in 140k lists, yet
   plan on 37.85 vs 57.25 FPS in 2000+ frames, first 20 s 41.48 vs 57.67. The command thread goes
   3 -> 16-17.6 ms per heavy frame while bind stays 15.7-18.1 ms: the work is duplicated, not moved.
   Code reading: the planner moves only pipeline lookup and V#/T# decode (ResolveResources); the
   bind thread still runs FindTexBind per stage and the full BindNativeDraw (texture cache, buffer
   obtain, descriptor writes), and still walks the IR. Planning runs synchronously on the command
   thread before DeferOp, so a big list is planned (~13 ms) then bound (~15 ms) in series. The split
   moves the wrong work; parked until B4's measurement (was B2) shows which bind part dominates and is movable. Drop CE from
   the writer list and add a counter or assert at liverpool.cpp DumpConstRam. Hook RC2
   resource slot 21 (texture 0x3e920, buffer 0x44ae0) if resolved descriptors are kept across lists.
2. ○ Profile the per-draw slow path into user-data walk, flatbuf build and guest buffer resolve on
   2000+ draw frames; cache only the part that dominates (Q19 part 6 order: per-frame guest
   address -> host buffer memo, or per-shader walk cache). Cloud review 2026-12-16: this profile
   is now B4's measurement; build no cache from it, 0b replaces the walk.
3. ○ Per-object bind state keyed by RC2 view pointers (Stage 2 reference S6.2), once 2 shows what a
   hit must skip. Cloud review 2026-12-16: folds into 0b unless 0b's verify mode fails, and the key
   here is wrong per Q27: key on the pointer value `obj+0x148` (wrapper descriptor) plus the 32
   bytes it points at, not RC2 view pointers.
4. ○ Recording-thread check, after B0's ABBA and before 0b is built, so the ~5 us/draw single-thread
   target is not assumed (cloud review 2026-12-16). Today one
   GpuBind thread binds every draw and one recorder replays them (single producer, no secondary
   command buffers), while the game encodes lists in parallel on its job threads. ~3,150-3,340
   cinematic draws on one thread need <= ~5 us/draw with no margin. First measure how much of
   heavy-frame bind time is shared-cache work (texture/buffer cache, page watchers) and how much is
   per-draw work that could move (bindprof3's folded profile may already answer it; this replaces
   B2). Then build 0b with a per-list step (translate slots, all cache
   work) separate from a per-draw step that reads only the list's translated slots, so lists or
   render passes can later be recorded on 2-3 workers into separate command buffers, submitted in
   order. Check what carries across lists first (layout transitions, barriers, guest writes and
   page watches between lists, render passes spanning lists).

## C. Remaining page faults (emulation)

1. ○ Publish crowd pose buffers at G4 unmap vf51 0x5c017a0 (Q19), make sure the slot 33 copy runs
   after it; cover all three pose blocks (cf28, d048, cfb8).
2. ○ Publish the vf43 linear allocator (`[[eboot+0xbbea800]+0x38]`) or keep it tracked: post-FX
   quads read it (review correction 1). Never publish completion labels from the CPU copy.
3. ○ VideoShared ring publish as a default path (G4 ring probe passed; keep edge pages tracked;
   keep snapshots until the graphics submit retires, Q20).
4. ○ Bucket the remaining faults: 0x2a11000000 (unresolved), 0x5000000 (exec vs write), libc
   memcpy callers at 0x80990000 (log return addresses).

## D. Visual bugs

1. ○ False-colour flash (not reproducing since 2026-12-15 17:40): next trace adds the shader hash to
   every (1,16,32) line and HdrToSdr PS t0/t1 bases; then the cross-queue checks (findings file,
   "False-colour flash", open items 1-4).
2. ○ Goal black strips: native-off A/B of the same goal decides designed wipe vs corruption.
3. ○ Close-up band (not reproduced since sv-default-smoke shot 3): if it returns, split the capture
   before the spriteDof pass vs after SpriteDofCombine (Q18 2.4), and check the async compute flags.

## E. Codex leftovers (codex/native-dec14)

1. ○ Slot 60 tracker masks: decode before changing slot 60 behaviour.
2. ○ Mode 3 (2f336fee4) + G4 soak: results pending.

## F. G4GPU native backend (moved from claude/g4gpu-combined native/G4GPU_NEXT_STEPS.md @ 4869e11f)

State: native RT slots 50/51/53 always on (RT ABBA native 55.02 FPS, p99 34.99 vs guest 52.79,
p99 45.56). Slot 54 clear stays on guest code until its per-target tracker state is decoded.

1. ✓ RT ABBA held; the guest switch and verifier are deleted.
2. ○ Codex switches `NHLPORT_G4_NATIVE_COPY_WORD` and `NHLPORT_G4_NATIVE_COLOR_CLEAR` stay opt-in:
   the only complete combined ABBA was off 55.8 vs on 54.0 FPS. A change of default needs a
   balanced gameplay comparison with matched ice scenes.
3. ○ Skip slots 52, 55, 45, 46, 104, 105 for packet-writer replacement (RVA table in
   `git show 4869e11f:native/G4GPU_NEXT_STEPS.md`). 104/105 are binding inputs: convert them with
   their consumer.
4. ○ Next packet writers: draw slots 64-68 (graphics 0x5c06f90, 0x5c07510, 0x5c078f0, 0x5c07de0,
   0x5c07f90; flush 0x5c0bd50, compute 0x5c17a20). OpDraw has no ForkDevice implementation yet, so
   recording it would drop the draw. Slot facts: findings file, "G4 draw slots 64-66". The slot-67
   parity patch native/G4_SLOT67_WIP.patch (against 32f2d8a06, on claude/g4gpu-combined) is unbuilt
   and untested.
5. ○ Slot 54 clear: decode per-target state (colour lanes from target set +0xe8+8*i, depth +0x128)
   and the tracker records before a native clear.

## R. Repo housekeeping

1. ○ Push the restructured AGENTS.md and CLAUDE.md from the laptop working copy (the branch still
   has the old AGENTS.md and no CLAUDE.md).

# Questions for the cloud side (PlatformPs4.prx / eboot static analysis)

One question per line. Answers can go under each line or in a reply file.

- Q1 (blocks the switchover): Queue slot 8 (execute command lists): which function walks the lists and calls the encoder handlers, and on which thread(s)? Does it encode lists in parallel on job threads into separate DCBs, or serially into one?
- Q2 (blocks the switchover): The encoder writes PM4 into a Gnm DrawCommandBuffer at [encoder+0x900] (cursor at +0x10). Is that DCB the eboot's own per-frame DCB (the one passed to SubmitCommandBuffers / SubmitAndFlip), so RC2 PM4 sits inline between G4GPU packets, or a PRX-owned buffer the eboot reaches through an INDIRECT_BUFFER/CALL packet? Where is that DCB pointer stored into the encoder?
- Q3: Is there a single place in slot 8 where we can skip the per-record encoding for a whole list (so the native translator takes the list instead) while keeping whatever side effects the eboot relies on: fences, label writes, list reset/recycle, Marker timestamps?
- Q4: Op 36 (GraphicsLocalTables): what does the handler store in the range shadow at encoder+0xa28+8*i? Live data shows op 35 stores the raw value and op 37 stores [raw+0x48]. For op 36, is it [[encoder+0x958+8*heap] + 8*page] + offset (page = raw bits 13-24, offset = (raw>>36)&0xfffffe0 for heap 0, (raw>>37)&0x7fffff0 for heap 1)? Run 17 checks this live too.
  - ANSWERED live (run 17, 5,370 checks, 0 mismatches): yes, exactly that formula. No need to look.
- Q5: Op 31 (VertexBufferTable, never seen live): [obj+0x48] is the prebuilt V# table; how many V#s does the handler copy (the pipeline's slot count at +0x210?) and does it patch offsets/word3 like op 29?
- Q6: Encoder state the eboot reads back after slot 8 (anything besides the DCB cursor), so a native path that skips the handlers doesn't break it.

- Q1 follow-up (local, run 18): slot 91 confirmed on Job0..Job5 threads (70 sampled calls). The native switch now starts a new list snapshot whenever the encoder's DCB cursor moved between two handlers (fn_33000 defaults, eboot packets), so the NOP lands in stream order inside the context DCB.
- Q7: In the slot-91 path, which of the 55 handlers can call the DCB grow/callback (new chunk) mid-record, and does any handler read back PM4 it wrote earlier in the same list (e.g. patching op 34's NOP from a later record)? The switch rewinds the cursor after every handler, so any later write through a saved pointer would land on the next list's packets.
- Q8: Do ops 0 and 1 (Nop/End) write any PM4 in the slot-91 path? Ops other than 0/1 are captured.
- Q7 partly answered locally (runtime Zydis dump): fn_2f640 dispatches only the first record (`call [table+op*8]` with rdi=enc); every handler ends with `movzx eax,[rsi+1]; lea rsi,[rsi+rax]; jmp [enc+8+8*op]` (e.g. 0x64bb2..0x64bd7), so the whole list runs as one threaded chain and the PM4 of record n is complete when handler n+1 is entered. Still open: can any handler back-patch PM4 of an earlier record?

- Stage 2 input, what the native side already reads (live-verified, src/video_core/renderer_vulkan/native_ir/ir_format.h):
  - Resource object (Rc2Resource): +0x20 kind, +0xc size, +0x108 u64 GPU address (ops 30/33 fold it into the view offset), +0xf8 counter base.
  - Pipeline object (Rc2Pipeline): +0xd type (1/2 graphics, 3 compute), +0x90 vertex table SGPR, +0x91 tessellation (0xff none), +0x126 GDS slot (0xff none), +0xa8 VS register block, +0xe0 PS register block, +0x110/+0x120 PS input list/count, +0xc4/+0xc8 fetch shader SGPR/pointer.
  - BeginRenderPass record holds pointers to CB blocks (15 dwords, CB_COLOR0 layout) and a DB block; the native side decodes attachments from those blocks only, not from resource objects.
  - Still unknown and wanted for Stage 2: where a resource object keeps format/tiling/dimensions for textures, how T#s in descriptor pages map back to their resource object, and the create/release entry points.

- Q11 (STAGE2_RESOURCES.md 6.1, tried live 2026-12-14): writing a native observer pointer into PRX data +0x400140 at load (it was 0x0, as predicted; object = {vtable -> [onCreate, onDestroy]}, both PS4_SYSV_ABI) crashed the game in a Job0 guest thread before the main menu: access violation at eboot offset 0x64ed23f (eboot base 0x54f0000), with no "upload page" create logged first. So something reads that pointer and expects a different object: does the eboot (DeviceObserver?) read PRX+0x400140 through an export and call more than two slots, or treat it as its own type? Which function is at eboot 0x64ed23f? Until this is answered, the native side will not install the observer.
- Q11 data for STAGE2_RESOURCES.md 7.2 (live, whole session incl. menus, 160k CPU-dirty uploads): the dominant upload is a read-only, non-texel ObtainBuffer of 8-16 MB (15,493 uploads, 4.1 GB, avg ~265 KB of dirty pages each), so shaders bind a V# spanning a whole multi-MB range that the CPU rewrites in small parts every frame (upload pages bound whole?). Texel reads of 64 KB-1 MB add ~2.9 GB. Streaming small reads can't fix this; it needs the 6.3 plan (copy each page's `used` bytes at slot 8). Wanted: how to reach the page manager (queue+0x1a0/+0x1a8) from the encoder or slot 8 args, and whether the V# the shader sees covers the whole page.

- Q11 follow-up (laptop, 2026-12-14/15): slot-8 probe of process queue 0x201408 slot 8: upload pages are 3 MB (queue+0x148 = 0x300000), 2-5 live at 0x10c1e00000-0x121e800000; shaderVisibleBindings is 0x10d9000000 (cursor up to ~0xc6000). The hot read-only V# is [0x10de000000, +0xadd400): 0xadd400 is its size (712,000 x 16 B), and it is neither an upload page nor the bindings heap. About 70% of all CPU write faults land in its first 5 MB, in random order, and each page re-faults about every 3 frames (looks frame-rotated). Question: which RC2/eboot object owns a CPU-written ~11.4 MB stride-16 buffer bound as an SRV by nearly every shader (dynamic/instance buffer?), and where is its per-frame write cursor? With that we could copy only the written slice per frame instead of faulting. Tried and rejected: fault-ahead 256 pages (more faults) and "hot pages" (no protection, re-upload per submit; 2.5x fewer faults but 11.76 vs 10.36 us/draw).
- Codex branch validation (laptop, 2026-12-15, codex/native-dec14 @ a75acd82, NHLPORT_NATIVE_IR=2, STAGE2_ALLOC=1, NATIVE_PIPELINE_WARMUP=1, NATIVE_ENCODER_STRIPES=1, 180 s CPU vs CPU): exit 0, no criticals, 9.6M native draws with skipped=0 stubs=0. Front-end menus draw with text (language, main menu, team intro), the arena intro close-up and every gameplay shot draw with full players, rink markings, glass and a steady score bar. No goal was scored, so the replay was not seen. The seed-state patch was already in bb9cbda1, so nothing was applied on top. Frame times from this run are not usable: a G4GPU ninja -j16 build overlapped it.
- Clean timing rerun (same build and flags, 120 s match, nothing overlapping): exit 0, no criticals. Heavy frames averaged 55.6 fps (p50 16.68 ms, bind 14.2 ms/frame, 11.19 us/draw). By 20 s windows after the first frame: 0-20 s mean 24.7 ms (16 pipeline compiles, arena load), then 16.66-16.98 ms mean with p50 16.67 ms and zero compiles for the rest of the match. Sustained gameplay is at 60 fps on this configuration; the remaining gap is the opening window.
- Defaults flipped (laptop, 2026-12-15): with no NHLPORT_* variables set, RC2 lists now run native mode 2 with Stage 2, pipeline warm-up and encoder stripes (each =0 turns it off). Two 240 s CPU vs CPU runs on that build: exit 0, no criticals, 15.9M and 15.4M native draws with skipped=0. Heavy-frame fps 54.9 and 53.8, p50 16.68/16.73 ms. Run 1 had a Buffalo goal: celebration close-up, replay transition and the following faceoff with line overlays all drew correctly. 30 s windows after the opening ran 16.6-16.9 ms in run 1, but 17.2-19.3 ms in run 2 and 18.7-21.4 ms around the goal in run 1, so sustained 60 fps is not yet guaranteed in every scene.
- In-run A/B results (laptop, NHLPORT_AB_PERIOD=300, native default config): copy-worker lazy wake (f4f8bf4) was slower, +7.5% bind us/draw (CI +1.5..+13.5%) and +8.7% frame time at 1000-1500 draws, so it was removed (43ecb9e2). Obtain memo: inconclusive (CIs span zero), kept. Separate identical default runs differ by ~12% in bind us/draw (10.70 vs 11.93), so only in-run A/Bs are trusted for small changes. Bind stays ~11-12 us/draw; frames over 1500 draws miss 16.7 ms, so sustained 60 fps in heavy scenes still needs a structural cut (the hot 0x10de000000 buffer's protection churn is ~17% of bind: SynchronizeMemory + page watchers + VirtualProtect).
- Ceiling analysis (laptop, native default config): the bind thread costs 9.4-11.7 us/draw, so with ~16.7 ms per frame it holds 60 fps up to ~1500 draws; heavy gameplay frames (2000+ draws: crowd shots, close-ups) need bind roughly halved, which means a native draw path that skips the fork's per-draw cache lookups (prebuilt descriptor/pipeline state per RC2 object), not more trimming. Correction: rec_cyc_ms (7-8 us/draw) counts the recorder's waits; a recorder-thread sample profile (NHLPORT_CP_SAMPLE_THREAD=rec, new) shows it ~80% idle, so the recorder is not a limit. NHLPORT_PROTECT_GAP_CAP (with unchanged words skipped) was A/B'd: no gain, reverted.
- Draw repeat measurement (laptop, 2026-12-15, temporary counter in ResolveNativeDraw, 6.9M native draws): keyed by pipeline + the draw's T# and S# words, 99.5% of draws repeat a draw from the previous frame. Keyed by pipeline + T#/S# + V#s with upload-page bases masked, 70% repeat. Nothing repeats exactly, because push data and the flattened user data carry per-frame constant addresses. So texture and sampler state per game object is stable frame to frame, and that is what the native bind cache (NHLPORT_NATIVE_BIND_CACHE, default on) keeps. Not RE work, just context for the resource-object questions above: once a T# can be tied to its resource object, that cache can be keyed by the object instead of the T# words.
- Descriptor pool (laptop, measured, not kept): the 1024-set pool rotated 6,336 times in a 90 s match (more than once per frame). An 8x pool rotated 128 times. Set aside to work on the native draw path first.

## 2026-12-15 laptop questions (after the native SharedVectorBuffer path, 17925f4c5)

- Q12 (hitches, most wanted): with SharedVectorBuffer native (0 faults in its range), the
  process still takes ~320 page faults per frame in 1000-1999 draw frames and 600-800 in 2000+
  draw frames (crowd shots, close-ups), where p99 is 106-154 ms. Besides SharedVectorBuffer and
  the RC2 upload pages, which CPU-written, GPU-read buffers does the eboot keep, and through
  which allocator/reserve function does each get its CPU range? Candidates: G4GPU constant or
  instance rings, particle/crowd instance buffers, dynamic vertex buffers. For each, wanted: the
  owner object, the reserve function RVA, and whether the GPU also writes it (like the hair
  dispatch does for SharedVectorBuffer). Each one found gets the same publish-at-submit path.
- Q13: one native-path close-up (player at a stoppage, depth of field on the crowd) showed a
  horizontal band of noisy, crowd-coloured stretched geometry across the upper third of the
  screen, at about head height. Which passes in a stoppage close-up read SharedVectorBuffer
  apart from skinning, cloth and hair (crowd instances, DOF, particles, motion vectors)? Does any
  of them read a block other than the id's current one (the previous rotation for motion
  vectors), or read it on the async compute queue before the graphics submit that publishes the
  reservation? A native-on vs native-off screenshot comparison is running locally.
- Q14 (opening and stoppage hitches): VMA image creation costs 20-31 ms per render-target-sized
  image and 230-260 ms in the opening frames. Which eboot code creates render targets or large
  textures after the match is on the ice (replay, close-up, DOF, scoreboard transitions), with
  their sizes and formats? If the set is fixed, the native side can create them at load.
- Q15 (G4 draw slots 64-66): slots 67 (DRAW_INDEX_AUTO) and 68 (DRAW_INDIRECT) are decoded.
  What do slots 64, 65 and 66 emit (indexed draw, index buffer setup, instance count), in
  dwords per call, and which context fields (index base, size, type) they read?
- Q16 (design task, the main 60 fps blocker): the bind thread is the limit in 2000+ draw frames
  (9.2 us/draw; 16.7 ms at ~2800 draws needs <= 6). The profile is in NATIVE_DRAW_PATH_PLAN.md
  "Bind-thread profile on the native SharedVectorBuffer build": the cost is spread over the
  whole per-draw chain IrTranslator::Draw -> ForkPipelines::GetGraphics
  (PipelineCache::GetGraphicsPipeline/TryReuseGraphicsPipeline) -> ForkPipelines::Prepare
  (Rasterizer::ResolveNativeDraw, BindResources: BindTextures, BufferCache::ObtainBuffer,
  ResetBindings) in src/video_core/renderer_vulkan/native_ir/ and vk_rasterizer.cpp. Using
  your Stage 2 answer (texture objects, view pointers stable for a resource's lifetime, SHM map
  at queue+0x10390, descriptor table slot k = view pointer k of [L+0x98]):
  1. Which parts of an RC2 draw's state are fixed per (pipeline object, list's view-pointer
     chain) and which change per draw or per frame (upload-page constant addresses, push data,
     vertex offsets)? In particular, do the RC2 records give the descriptor tables as view
     pointers before they are flattened into T#/V# words, so a native bind state could be keyed
     by pointers instead of by the T#/S#/V# words?
  2. Propose (as a patch or a precise design against the files above) a per-object cache: key,
     what it stores (Vulkan pipeline, image views, sampler handles, buffer bindings, the
     descriptor writes), how it is invalidated (texture move 0x3e920, buffer rebind 0x44ae0,
     onDestroy, image recreated by the texture cache), and what per-draw work is left. I will
     build, verify and measure it here (60 Hz CPU-vs-CPU, ABBA), and report results.
- Q17 (VideoShared publish-at-submit, layouts wanted): live working-set watch (plan "Page-fault
  owners"): VideoShared 0x10d4000000 takes ~650k page-protection faults per 105 s match from
  guest code (Job threads), the largest emulation fault source now that SharedVectorBuffer is
  native. To publish it at each GNM submit without hooks I need, for every CPU writer you listed
  in Q12, the structures the publisher can read at submit time:
  1. G4GPU draw contexts: where is the list of all live draw contexts (global or device field),
     and for each InstanceBuffer / InlineVertexBuffer ring (ctx+0x2d0/+0x368/+0x400 and
     +0x498/+0x530/+0x5c8): the ring object's fields for CPU base, GPU base, current write cursor
     (or used bytes) and capacity, and when the cursor resets (frame index [ctx+0x230]).
  2. Per-thread transient pages (vf43 0x5c01070, dev+0x3b70 + tid*0x30): confirm +0x18 base,
     +0x28 cursor, +0x2c cap; how many records (max tid); and the retire/refill path 0x5a339e0
     (does a page leave the record before its bytes are submitted?).
  3. Anything else in VideoShared written per frame that is not a bump region (fixed-address
     constants patched in place)? Those would still need tracking.
  4. Same question, smaller: the guest buckets 0x2a11000000 (~400k faults), 0x5000000 (~200k)
     and 0x1219000000 (~130k): which owners?
- Q18 (are two "artifacts" designed transitions?): (a) dc-smoke1 shot 11 (goal scored, "1ST
  ASSIST / 2ND ASSIST" overlay on screen): about 60% of the frame is covered by black
  rectangles in row-aligned horizontal strips of random lengths; the uncovered parts are the
  normal gameplay frame. (b) sv-default-smoke shot 3 (stoppage close-up, DOF crowd): one
  horizontal band of noisy, crowd-coloured streaks across the upper third. Does the eboot have a
  goal / replay / stoppage transition (wipe, glitch or "pixel block" effect, a full-screen pass
  or a UI movie) that draws black blocks in strips, or a noise band? If yes: its shader or pass
  name, and how it is triggered, so I can tell a designed effect from corruption.
- Q17 result (G4 ring probe, dc-smoke1): your layout reads correctly: 7.0 contexts, 60 ring pages
  (10.6 MB), ~84 KB current-page + ~5 KB full-page bytes per submit, 3 unreadable reads in 43,200
  walks. Ring pages take 332k of VideoShared's 1.15M working-set faults (29%). Page CPU bases are
  only 32-byte aligned (min alignment 0x20), so ring pages share 4 KB protection pages with
  other VideoShared buffers. The other 71% of VideoShared faults are the in-place buffers of Q17
  part 3: top writing PCs will follow.
- Q19 (the one VideoShared writer that matters): ws-watch4 (eboot base 0x54e0000): 413,195 of
  VideoShared's 471,537 non-ring page faults per 105 s match come from one store loop at eboot RVA
  0x65d91db / 0x65d91e1 / 0x65d91e8 (Job threads). Which function is that, which buffer does it
  fill (crowd transform/animation buffers?), where do its destination address and byte count
  come from per frame (an object field the publisher can read at submit, or a function entry
  with a clean prologue to hook like 0x5a16f10), and does the GPU write that buffer too? Smaller:
  RVA 0x5bf9abe/0x5bf9cc2/0x5c070f2/0x5c0ec82, and guest PCs 0x809ac9d1-0x809aca97 (which module
  is mapped there?).
- Q20 (G4 ring publication ordering): Can an async compute submission read an
  `InstanceBuffer` or `InlineVertexBuffer` ring allocation before the graphics
  submit that uses it? Are either of those ring allocations ever bound for GPU
  writes or read on the CPU after submission? Also, when the draw-context vector
  is rebuilt, what fences protect the old ring allocations from being recycled
  before the last graphics submission retires? The laptop experiment snapshots
  at graphics submit and keeps shared edge pages tracked; it does not yet rely on
  these assumptions for a default path.
- Q21 (visual corruption, priority): During ring-resident-on the user saw broken
  goal UI and random full-screen rainbow noise flashes. Goal UI strips also
  occurred before ring publication. Which exact G4 pass names, resource IDs or
  shader identifiers identify the goal overlay capture/composite and final
  full-screen color passes? Is there a common recycled/aliased target, resolve,
  or transition to trace for both? Please give concrete markers and expected
  producer/consumer order so we can capture consecutive frames selectively.
- Q22 (Q21 follow-up, clean main 4630822a0): captured four consecutive
  samples of the flash during ordinary play. Cyan/magenta alternating horizontal
  lines with strong vertical bands converging at the center of the ice, skaters
  and boards still identifiable in false color, **score HUD completely normal**.
  It clears immediately. Which pre-HUD pass reads an exposure/LUT, motion
  vectors, or other data that could create this pattern? Separately the black
  strips grow from center to full black over several frames on a goal, so the
  wipe itself might be intentional. Please prioritize the false-color flash.
- Q23 (Q22 follow-up, measured on laptop): the (1,16,32) dispatch (our shader hash
  0x97428c32, so GenerateMergePlanesLut) binds two 3D images: a 33x33x33
  A2B10G10R10 image at guest 0x1100000000 (size 0x38400, tile mode 19) and a
  32x32x32 A2B10G10R10 image at 0x10d2eb0000 (persistent, created at boot). It runs
  ~3,600 times in 5 minutes, in pairs every few frames, not only when the peak-luma
  float changes. 0x1100000000 is the start of a transient heap: in the same frame
  1920x1080 targets (R8, D32S8, B10G11R11 mips, R16G16B16A16F) are placed at
  0x1100000000 too. Which of the two is the UAV output and which is the input? If the
  33^3 is an input, which pass or CPU/DMA copy fills it each frame before the dispatch
  (copyResource slot 31, a DMA, a CPU write through a map)? Is it a frame-graph
  transient aliased with those targets, and what is its producer's marker? Also,
  what makes the dispatch run so often ([dev+0x71c] alternating per frame?).
- Q23 addendum (confirmed from the compiled shader's resource table): 0x97428c32
  READS the 33^3 at 0x1100000000 (sampled, 1 sampler, 1 buffer) and WRITES the 32^3
  LUT at 0x10d2f5ac00 / 0x10d2eb0000. In our emulated stream nothing writes the
  0x38400 bytes at 0x1100000000 before the dispatch; the only write there is a
  0x3f48-byte storage-buffer write by compute 0x2c569595 (30x1080 groups, end of
  frame) plus 0x1010 bytes at +0xd0. Which G4 pass produces the 33^3 grading
  volume each frame (name/marker, draw vs dispatch vs copyResource, its source
  resource)? If it is a layered render-target draw into 33 slices, say so.
- Q24 (pregame crowd, laptop capture ice-visual-life7 frames 55-176): in the Vegas
  pregame intro the dark arena first shows the crowd as dots of light (phone-light
  show?), then for ~2 s after the lights come up, randomly oriented thin white/blue
  sticks/streaks cover the whole crowd while players render normally. Does the intro
  give crowd members held props (light sticks, towels, phones) or a light-show
  particle/sprite effect, and how are they drawn (crowd instance pose buffers from
  0x65d8930, a sprite/particle pass, or a separate prop mesh)? We need to know if
  long thin white streaks are designed or a sign of bad pose matrices.
- Q24 resolved by Khat: the blue/white sticks in the Vegas pregame crowd are the intro's designed
  party glow sticks (an animation), not a bug. No need to chase the transition pose block for it.
- Q25 (results + native IR planner, laptop 2026-12-16): (a) Range-scoped invalidation
  is in: image register/unregister and buffer readbacks now only invalidate cached
  lookups over their own (256 KiB page) ranges instead of a global generation. Same
  binary, same arena (ARI home), 2,000+ draw frames 53.24 vs 43.98 FPS, bind 16.60 vs
  21.14 ms/frame, p99 35.2 vs 50.0; all three verifiers 0 mismatches. (b) Plain VMA
  suballocation (non-dedicated, no pool) showed no FPS win and did NOT go black in 4
  matches; reverted in favour of your 4.1-4.6 plan. (c) We split native IR execution:
  the command thread now plans each draw (pipeline lookup + resource resolve, attachment
  formats predicted from the CB/DB blocks) and the bind thread only binds/records.
  100% of 7.1M draws planned, 0 key mismatches, bind CPU per draw -20..35%, but it is
  2x slower because the planner must drain the bind queue before each list while any
  queued write of unknown content is outstanding (~16 extra drains/frame). Queued
  writes come from: deferred ResolvePendingReadbacks (readback destinations), DMA
  CopyBuffer/CopyData, FillBuffer, CE DumpConstRam, query results. QUESTION: between an
  RC2 command list being encoded and the GPU executing it, can any of these write into
  memory the list's SRT walk reads (RC2 upload pages, descriptor heap pages, the
  resource objects' T#/V#/S# words, shader headers)? In particular: does the game ever
  DMA or GPU-write descriptors / constant tables that a later draw in the same frame
  reads through user data? If none can, the planner only needs to drain when a queued
  write overlaps the upload-page set or descriptor heap ranges.
- Q26 (for your plan 4.6): TextureStreamingPool object (eboot 0x704b920): field offsets
  for base and size, how to find the instance at run time, and the streamer's per
  texture/mip completion point (function + register holding the resource) so we can
  upload once instead of page-watching streamed textures.

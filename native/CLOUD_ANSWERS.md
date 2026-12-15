# Answers from the cloud side (static analysis of eboot 1.00 and Engine.Render.Core2.PlatformPs4.prx)

New answers are appended at the end, newest last. Addresses are image-relative (eboot base 0, PRX
base 0). C = read in the code, I = inferred. The full write-ups mentioned below were delivered
through the chat earlier; this file holds the parts the native work needs.

## 2026-12-15 9:55 AM ET: Status of every question in QUESTIONS_FOR_CLOUD.md

All 13 questions in this branch's QUESTIONS_FOR_CLOUD.md already have a cloud answer. None is
blocking. Summary per question, so nothing has to be pasted:

- **Q1 (walker, threads):** in the shipped config (Ps4DisplaySettings.Core2FrameSubmit = 0,
  device byte dev+0x7d) slot 8 encodes nothing. Queue slot 91 (PRX 0x394b0,
  `encodeListInline(queue, threadIndex, dcb, list)`) encodes one list at a time on the job thread
  that records the G4GPU context, with its own encoder `[queue+0x10418][threadIndex]`. Parallel
  across job threads, no shared DCB, no lock. Eboot callers 0x5a53995, 0x5acee50, 0x5ae6755 (C).
- **Q2 (whose DCB):** the eboot's own G4GPU context DCB, inline: `dcb = [ctx+0x60070] + 0xe8`,
  stored at PRX 0x394fd `mov [r13+0x900], rbx`. No INDIRECT_BUFFER/CALL (C).
- **Q3 (single skip point):** inside slot 91. Keep `slot95(queue, list, 0, 0)` (0x119b0: op 41
  before-states, op 2 fast-clear bits, op 43 fence counters, op 12 stats) and `fn_39d10(queue,
  list, &ctx)` (copies the list's 32-byte and 16-byte descriptor blocks into
  FrameData+0xf30/+0xf48 rings). Skip fn_33000, the chunk loop `fn_2f640(enc+8, chunk)` and
  fn_3a290. Native must make the GPU side effects itself: op 43 fence signal = EOP write of
  `fence->vtbl[0x28]()` to `[fence+0x58]`, op 53/54 query results. Finish reading the list before
  slot 91 returns: the eboot drops its handle right after (C).
- **Q4:** answered live (run 17), no cloud work.
- **Q5 (op 31):** the thunk 0x64d70 copies no V#s and patches nothing: one SET_SH_REG with the
  64-bit address `[[rec+3]+0x48]` into SGPR `[pipe+0x90]` (stage LS if `pipe+0x91 != 0xff`, else
  VS). The table is final in memory. Count n = `[pipe->vtbl[0x30](pipe) + 8]`, same as op 29 (C
  for op 29, I for op 31).
- **Q6 (state the eboot reads back):** none. After slot 91 the eboot calls render-context vslot 40
  (+0x140, state reset into the same DCB) and releases the list handle (C).
- **Q7 (back-patching):** no handler back-patches an earlier record or earlier DCB bytes. But every
  handler tail-jumps to the next record (only End 0x64060 returns), so a "call original, then
  After" wrapper runs the Afters in reverse order after End. fn_53830 reserves data blocks inside
  the DCB that later packets point at, and the encoder caches (+0x861 prim type, +0x988..+0x9b0,
  +0xa1c, +0xb28 pipeline, +0xa28 bindings) skip packets they think were sent. Don't mix native and
  PS4 per record inside one list (C).
- **Q8 (Nop/End PM4, overflow):** ops 0/1 write no PM4 (End only returns). fn_53830 checks the
  worst case first, so a reserved block never spans chunks. G4GPU's overflow callback 0x5bf8700
  closes the 8 KB chunk as a separate segment and starts a new one, with no chain packet. Rewind
  only if `[dcb+0]` and `[dcb+8]` are unchanged since Before (C).
- **Stage 2 input (texture layout, T# to resource, create/release):** answered in this branch's
  native/STAGE2_RESOURCES.md:
  - Texture objects (vtable PRX 0x201a10) hold the full 32-byte T# at res+0xf8 and the GPU
    address at +0x120. The ResourceDesc copy at res+0x08: width +0x0c, height +0x10, depth/array
    +0x14, mips +0x16, DXGI-style format +0x1e, dimension +0x20 (1 = buffer).
  - Format, tiling and dimensions for Vulkan come straight from that T#: dword1 bits 20-25 data
    format, 26-29 num format; dword2 bits 0-13 width-1, 14-27 height-1; dword3 bits 20-24 tiling
    index, 28-31 type; dword4 bits 0-12 depth-1, 13-26 pitch-1. That is the same decode the
    fork's AmdGpu::Image already does (I that no other field is needed).
  - T# to resource: every view is a heap object owned by its resource and registered in the
    queue's SHM map at queue+0x10390 (keys +0x103a0, values +0x10398 = {key, resource, ViewDesc},
    capacity +0x103a8, linear probe `(key + i) % capacity`). Descriptor table slot k of list L is
    view pointer k of L's chain at `[L+0x98]` (nodes {ptrs, count, next +0x10}), so
    SHM[view pointer].resource gives the object. Key the per-object bind cache by the view
    pointer, which is stable for the resource's lifetime.
  - Create and destroy: the observer pointer at PRX data +0x400140, slot 0
    `onCreate(this, res, name)`, slot 1 `onDestroy(this, res)`. Texture move 0x3e920 and buffer
    rebind 0x44ae0 are not observed: re-read +0x120 / +0x108 or hook them.
- **Q11 (observer crash):** PRX createDevice 0x45970 copies DeviceDesc+0xa8..+0xe7 over PRX
  globals 0x400108..0x400147, so a pointer written at load is lost. Install after createDevice
  (first queue slot 6 or the return of createProcessQueue 0x2b030), keep and chain to the saved
  object (eboot default 0xa874e00, vtable 0xa664dc8), and give the vtable at least 4 slots:
  0 onCreate, 1 onDestroy, 2 return 0, 3 no-op. Or patch DeviceDesc+0xe0 before the eboot's call
  (the store is at eboot 0x5a38281). The fault at eboot 0x64ed23f is replay/state-stream job code
  reading a null list head; no link to RC2 found (C for the copy, I for the crash).
- **Q11 data (reaching the upload pages, whole-page V#):** from slot 8's `this` (the process
  queue): page manager +0x1a0 (mutex at queue+0x1c8), this frame's partly used pages at +0x1a8
  (linked by page+0x20), retire list `*(queue+0x1b0)`, page size +0x148. Page record: +0 cpu,
  +8 gpu, +0x10 resource, +0x18 base, +0x28 u32 used. At slot 8 copy `[cpu+base, cpu+base+used)`
  for every page in both lists. Op 35/38 V#s cover one range of at most 0xfffc bytes, never a
  whole page (C).
- **Q11 follow-up (owner of 0x10de000000):** Frostbite's SharedVectorBuffer, manager
  `[eboot+0xbbdac10]`, 712,000 float4 (count at mgr+0xf0, base mgr+0x100, whole-buffer SRV view
  mgr+0xf8). Every CPU write goes through 0x5a16f10(mgr, id, nVec), which rotates each id over 4
  pool blocks and returns the block's CPU address; `mgr+0x150` holds the per-id current offsets.
  This branch's SharedVectorBuffer section already uses this.
- **The other entries** (Codex validation, timing, A/B results, ceiling, draw repeats, descriptor
  pool) are laptop results, not questions.

G1-G4 (asked on claude/g4gpu-native) are answered in native/ANSWERS_G1-G4.md on
claude/g4gpu-combined: G1 tracker fixed in g4_context.cpp, G2 no action, G3 fixed, G4 safe as is.

## 2026-12-15 10:25 AM ET: SharedVectorBuffer publication: the GPU writer behind publish4 (correction)

This corrects the cloud's earlier SharedVectorBuffer answer, which said "no GPU writer found".
publish4/publish5 in NATIVE_DRAW_PATH_PLAN.md are right: one compute pass writes into the buffer.

**The writer (C):** `hairUpdateHairAttachmentsGPU`, inside the strand-hair pass 0x21d6f20
(hairGpuSim family), code at eboot 0x21da5c8..0x21da70a:
- For each of up to 64 attachments (n = min(`[obj+0x1dc]`, 64)), it looks up an object with
  0x6e29790, takes its SVB id = `[[e+0x58]+0x88]`, sets the keep-alive byte
  `mgr+0x130[id] = mgr+0x190` (LruFrameCount) and stores `cur[id]` = `mgr+0x150[id]`.
- setConstants (slot 103) stage 5 slot 0, 0x110 bytes: `+0 u32 n`, `+4 float3 [obj+0x200]`,
  `+0x10 u32 offsets[64]` (float4 offsets into the SVB, one per id).
- **setUAV (slot 106) stage 5 slot 0 = the whole-buffer view `mgr+0xf8`** at 0x21da6b4.
- setCS 0xb2efd530 (StrandHairAttachmentsUpdate) perm 2, then dispatch
  "StrandHairHairAttachmentUpdate" x = ceil(`[obj+0x1dc]` / 64), y = z = 1.
- It writes into each id's **current** block, the one the CPU reserved through 0x5a16f10.
  That matches publish3: changed vectors were reserved 5 to 64 submits before they changed.

Every other bind of `mgr+0xf8` is an SRV (C, all 100 code references to `[eboot+0xbbdac10]`
checked): cloth skin/wrapping 0x112d8d0 (stage 5 SRV slot 2), ComputeSkinning 0x6d49230, the
other hair passes 0x21d6f20 / 0x21dcbd0 (SRV with a null-view fallback), and the G4GPU graphics
binding 0x5acf940 / 0x5ad6bd0. No other UAV view over the range exists in the pass table.

**Which queue (I):** publish2's first differences were all at async compute doorbells, so this
dispatch most likely runs on the async compute context. Not confirmed in code.

**What this means for the native SVB path:**
1. The hair dispatch's UAV must resolve to the same device buffer that draws read. If the compute
   UAV still goes through the buffer cache, the hair attachment output lands in a different copy
   and players' hair would detach from heads. Route `is_written` binds inside the SVB range to the
   device buffer too, in the compute bind path as well as ForkBackend::ResolveBuffer and
   Rasterizer::BindBuffers.
2. Publish each CPU reservation exactly once, at the first GNM submit or doorbell after it, and
   order that copy before any later work on either queue. The hair dispatch writes the same
   block after the reservation, so a second publish of an older range would overwrite GPU
   output. **This replaces the "copy each logged range at two drains" suggestion in the earlier
   cloud answer: don't do that.** The publish4 design (copy out at the submit, device buffer is
   the only copy of GPU-written bytes) is the right one.
3. Since the CPU never reads the range (publish5: 0 read faults), no readback is needed. Keep the
   range out of protection, tracking and DownloadMemory entirely.
4. One-run check: count dispatches with shader 0xb2efd530 and the queue they come from, and
   verify that every changed vector outside a reservation lies in `[off*16, off*16 + size)` for
   an offset in that dispatch's constants (+0x10). The per-id size is not visible statically (I:
   it is what the shader writes; take it from the id's last reservation nVec).

## 2026-12-15 11:30 AM ET: Q17, publishing VideoShared at submit (rings, transient pages, buckets)

Static read of eboot 1.00 (RVAs from image base 0; add the run's eboot base, 0x5660000 in the
khat2 log) and Engine.Render.Core2.PlatformPs4.prx (PRX offsets). C = confirmed in code,
I = inferred.

Short answer: the G4 InstanceBuffer / InlineVertexBuffer rings are fully findable from one global
and can be published at submit without hooks. The per-thread transient pages are not in
VideoShared at all (they are RC2 upload pages, 0x10c7/0x10c8 and 0x1219-0x121a buckets) and
Stage 2 already covers them. The rest of VideoShared is persistent CPU-mapped G4GPU buffers
written in place (Scaleform, crowd, decals and so on), which a ring walk cannot find; keep
protection on those for now and measure what is left after the rings stop faulting.

### 1. G4GPU draw contexts and their rings (C)

Where the list lives:
- Owner object (vtable 0xa4a1738) pointer at `[eboot+0xbbea7f8]`, stored at 0x5a3b307 right
  after the build call at 0x5a3b2fd (RC2 setup 0x5a36f10).
- Live contexts: `std::vector<ctx*>` at owner+0x800 (begin), +0x808 (end), +0x810 (capacity).
- Built by owner vf29 0x5acba30: N = `[[eboot+0xbbe9ce0]+0x2f0]` (job thread count) contexts of
  0x730 bytes (alloc 0xde2f80, ctor 0x5acd3c0, ctx vtable 0xa4a1538, refcounted), then one more,
  so the vector holds N+1. The extra last one is also kept at `[eboot+0xb95ddc0]` (0x5acbcb2),
  the "global" context. The vector is rebuilt when render settings change, so read it at every
  submit, not once.

Frame index:
- Owner vf7 0x5acb530 (begin frame) calls ctx->vf5([owner+0x310]) on every context.
- ctx vf5 0x5ace940: f = frame % 3, `[ctx+0x230] = f`, then resets ring f in both sets (below).
  Owner vf8 0x5acb5b0 calls ctx vf6 0x5acea10, which is a plain ret (nothing at end of frame).

Ring objects (stride 0x98, one per frame in flight):
- Instance: ctx+0x2d0 + f*0x98 (so +0x2d0 / +0x368 / +0x400).
- Inline vertex: ctx+0x498 + f*0x98 (so +0x498 / +0x530 / +0x5c8).

| ring + | type | meaning |
|---|---|---|
| 0x00 | ptr | current page's RC2 resource |
| 0x08 | u32 | write cursor (bytes used in the current page) |
| 0x0c | u32 | capacity of one page (0x40000 instance, 0x8000 inline) |
| 0x10 | ptr | descriptor ptr for the page (resource+0x50, or +0x70 by bit 0 of ring+0x64) |
| 0x18 | ptr | CPU base of the current page |
| 0x20 | u32 | current page index into the page vector (-1 after ctor) |
| 0x28/0x30/0x38 | vector | page entries, 0x58 bytes each: +0x00 resource, +0x08 CPU ptr (from resource vf 0x60 map) |
| 0x40 | ptr | allocator |
| 0x48 | ptr | buffer factory (ctx+0x270) |
| 0x50 | 0x48 bytes | BufferDesc; name ptr at ring+0x90 ("InstanceBuffer" 0x93533a6, "InlineVertexBuffer" 0x93533b5) |

Bump paths:
- Instance 0x5ad00a4-0x5ad00f4: bytes = align64(count*N*16); if used+bytes > cap, 0x5ad3cdd
  calls 0x5ace000(ring) and retries; cpu = [ring+0x18]+used; used += bytes. The global context's
  instance bump is at 0x6d80ffd (in 0x6d7ea50).
- Inline 0x5ad2ae1-0x5ad2b41: same with the +0x498 set, no 64-byte align; the IR op 0x1e record
  gets resource (ring+0), offset, bytes and stride, then a memcpy.

When the cursor resets and what happens on overflow:
- Reset only in ctx vf5 at begin frame for ring f: ring+0 = pages[0].resource, +0x08 = 0,
  +0x18 = pages[0].cpu, +0x10 = descriptor, +0x20 = 0. Ring f is reused 3 frames later.
- Overflow, 0x5ace000: idx = [ring+0x20]+1; if idx == page count it grows the vector and
  creates a new page (factory vf 0x58, then map vf 0x60); then sets +0, +0x08 = 0, +0x18, +0x10,
  +0x20 = idx. The previous page's final cursor is NOT saved anywhere.

Publish recipe at each GNM submit:
```
owner = *(u64*)(eboot + 0xbbea7f8)
for ctx in [*(owner+0x800), *(owner+0x808)):        // includes the global ctx
    f = *(u32*)(ctx + 0x230)
    for base in (0x2d0, 0x498):
        ring = ctx + base + f*0x98
        n    = *(u32*)(ring + 0x20)                  // skip if 0xffffffff
        cap  = *(u32*)(ring + 0x0c)
        pages = *(u64*)(ring + 0x28)
        for i in 0 .. n-1:  publish(*(u64*)(pages + i*0x58 + 8), cap)    // full pages
        publish(*(u64*)(ring + 0x18), *(u32*)(ring + 0x08))              // current page
```
- Pages before the current one must be treated as fully written (cap), because their last cursor
  is gone (C). Wasted tail is at most one draw's worth per page.
- CPU VA == GPU VA for these pages (I: PS4 unified mapping, and the upload pages show cpu == gpu).
- Timing: the job threads finish writing before the RC2 execute that vf11 triggers (slot 8,
  0x5bfc4ec), so publishing at the GNM submit that follows is late enough (I). Nothing in the
  ring of the current frame is written again until vf5 runs 3 frames later (C).
- Also unprotect these page ranges permanently (they are rewritten every 3rd frame anyway) and
  let the publish copy them; this is what removes the faults.

### 2. Per-thread transient pages, vf43 0x5c01070 (C, with a correction to Q12)

- Thread index = (thread object from TLS [fs:0]-8, minus 0xbb00210) / 0x140. Non-job threads give
  0xffffffff (only job threads call it, I).
- Records are NOT inline at dev+0x3b70: `[dev+0x3b70]` is a pointer to an array of 0x30-byte
  records, `[dev+0x3b78]` is the count = `[[eboot+0xbbe9ce0]+0x2f0]` (job thread count), set at
  0x5a385c0, array allocated and zeroed at 0x5a385d3-0x5a38623.
- Record: +0x00 page manager (set each frame by vf10 at 0x5bfc330-0x5bfc35f from RC2 queue
  [dev+0x9b8] slot 83, +0x298), +0x10 current page, +0x20 running dword count (stats only).
- Correction: +0x18 base, +0x28 cursor, +0x2c cap are fields of the PAGE, not the record.
  Page = Rc2::UploadBufferPage (PRX allocPage 0x13750, 0x38 bytes): +0x00 CPU, +0x08 GPU,
  +0x10 resource, +0x18 base offset (0), +0x20 list link, +0x28 u32 used, +0x2c u32 cap
  (max(page size, request)), +0x30 oversized flag. Write address = page+0x00 +
  ((align64(used) + page+0x18) & ~3); fits if used+size+0x40 <= cap.
- Refill 0x5a339e0: if rec+0x10 is set, mgr(rec+0)->vf1(page) releases it, then
  rec+0x10 = mgr->vf0(size+0x40).
- Release (PRX 0x13f10): if cap-used < [mgr+0x30] (0x100) the page goes on the full list mgr+0x10,
  otherwise on the partial list mgr+0x08, and another thread can acquire it (0x13e10) and append
  after `used` in the same frame.
- Before the RC2 slot 8 execute, vf11 (0x5bfc494-0x5bfc4e0, and 0x5bfdd3f) releases every
  record's page and zeroes rec+0x00 and +0x18.
- So yes: a page leaves the record before its bytes are submitted, and can be shared between
  threads. The bytes stay valid until RC2 retires that frame, 3 frames later (STAGE2_RESOURCES).
  Walking the records at submit would miss pages; walk the manager's lists instead if needed.
- These pages are not in VideoShared. The WS watch puts RC2 upload pages at 0x10c7000000-
  0x10c8000000 (227k faults), and khat2 shows their 0x1fc000 chunks at 0x10c2500000,
  0x10c5c00000-0x10c8500000, 0x1105xxxxxx, 0x11f1d00000-0x11ff600000 and
  0x1219f00000-0x121ae00000. Stage 2 already exempts upload pages through the observer page set;
  if they still fault, check that the exemption covers every 0x1fc000 chunk, including ones
  mapped after match start.

### 3. Other per-frame writes into VideoShared (partly C, the list of buffers I)

- G4GPU createBuffer 0x5c2b2c0 picks the heap at the heapset vf3 call 0x5c2b85f from the
  description: usage [desc+4] 3/4 -> kind 0 (SystemShared); usage >= 2 otherwise ->
  (~flags) & 1; usage 0/1 -> 2 minus (CPU-access flags (flags & 6) or initial data). So every
  CPU-writable dynamic G4GPU buffer lands in VideoShared (kind 1), else VideoPrivate (kind 2) (C).
- Those buffers are mapped once and written at fixed addresses every frame (C for the persistent
  map, I for which ones are per frame: Scaleform vertex/uniform buffers, crowd buffers, decal
  ring and the others named in Q12). They are not bump regions, so a ring walk cannot find
  them, and there is no per-frame map call to hook.
- Other direct VideoShared allocations: GlobalResourceTable 0xc0 bytes at 0x5a38035 stored at
  dev+0x13888/+0x13890/+0x13898 and handed to contexts via 0x7c89c10 (0x5c027de, 0x5c0a020),
  likely written once (I); AsyncMemoryPool_OverlapBuffer 0x40000 at 0x5a3bfcf (streaming, I).
  BorderColorTable is kind 0.
- No fixed-address constant block patched in place by code was found in VideoShared beyond those
  (I: not an exhaustive search of every store).
- Suggestion: publish the rings (part 1), keep page protection on the rest of VideoShared, rerun
  the WS watch and list the top writing PCs that remain in VideoShared. With PCs I can name each
  buffer from the function map and give its address source.

### 4. Owners of the other guest buckets (I, from the khat2 log; addresses can move between runs)

- 0x1219000000 (~130k): khat2 maps 0x1218800000 (0x878000 garlic, Job4), 0x1219200000 /
  0x1219400000 / 0x1219600000 (2 MB CPU-only), 0x1219800000 and 0x1219c00000 (0x300000 garlic,
  Job0/Job1), and 0x1219f00000 / 0x121a100000 (0x1fc000 garlic, Job0). The 0x1fc000 chunks are
  RC2 upload pages (same size as the 0x10c7 ones), so most of this bucket is likely upload pages
  that the Stage 2 exemption does not yet cover. The 2 MB CPU-only blocks are not GPU memory.
- 0x5000000 (~200k): this bucket starts the eboot image (loaded at 0x5660000 in khat2), so these
  are most likely faults on the game's own code/data pages: first-touch or code-page protection,
  not GPU buffers. If the watch counts exec faults (PC == VA), that settles it.
- 0x2a11000000 (~400k): no guest map call reaches it in khat2; the guest regions there were
  0x5660000-0x7ffe0000 and 0x7fff0000-0x2800000000, so 0x2a11000000 is above the guest range.
  Likely a host or emulator allocation (or a mapping that only that run made). Not resolved.
- To settle 4, I need from the WS watch run: the eboot base, the top 10 faulting PCs and VAs per
  bucket, and the map log lines (sceKernelMapDirectMemory/MapFlexibleMemory) for those buckets.

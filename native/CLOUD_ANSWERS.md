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

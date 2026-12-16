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

## 2026-12-15 10:35 AM ET: Q15, G4 draw slots 64, 65 and 66

All three are graphics-context slots (vtable column 1; the compute vtable has its own copies at
0x5c13510 / 0x5c13a90 / 0x5c13e70). Everything below is read in the code (C) unless marked I.
None of them writes INDEX_BASE or INDEX_BUFFER_SIZE: slot 66 uses DRAW_INDEX_2, which carries the
index address and max size itself. INDEX_BASE 0x74d55f0 / INDEX_BUFFER_SIZE 0x74d5650 appear only
in slot 71.

**Shared packet writers (dcb = gfx+0xe8, cmdptr dcb+0x10):**
- setPrimitiveType 0x74d4cf0: 3 dwords, `0xc0017900, 0x242 | (bit 28 if [0xbc0f218]==1), prim & 0x3f`
  (SET_UCONFIG_REG VGT_PRIMITIVE_TYPE). Engine type -> Gnm value from 0x952c1b8 (type-1 index), default 1.
- INDEX_TYPE 0x74d5590: 2 dwords, `0xc0002a00, value & 0xfffffb3f` (0 = 16-bit, 1 = 32-bit).
- NUM_INSTANCES 0x74d56b0: 2 dwords, `0xc0002f00, n`.
- DrawIndexAuto 0x74d4da0: sceGnmDrawIndexAuto(cmd, 7, count, [dcb+0x28]&1) = 7 dwords (3 packet + 4 NOP).
- DrawIndex 0x74d4e80: sceGnmDrawIndex(cmd, 10, indexCount, indexAddr, [dcb+0x28]&1, 1) = 10 dwords:
  DRAW_INDEX_2 (6 dwords: header, max_size = indexCount, base lo, base hi, indexCount, initiator)
  + 4-dword NOP, exactly as the fork's sceGnmDrawIndex writes it.
- Vertex V# into a user SGPR (only for layout elements whose IRO_VS+0xf6 entry has bit 15 set):
  setUserData 0x74d6080(dcb, stage 2 = VS, sgpr, V#, 4) = 8 dwords (2-dword NOP tag 0x6875000d,
  then SET_SH_REG with 4 data dwords). Entries without bit 15 go into the flat VS shadow
  (gfx+0x3170) and emit nothing here; the LCUE commit 0x7c89f00 then writes them out.

**Order and dwords per call** (fixed part; the draw flush 0x5c0bd50 and the LCUE commit 0x7c89f00 are
variable and the same as for slot 67):

| | 64 drawUP | 65 drawUP, pre-allocated | 66 drawIndexed |
|---|---|---|---|
| marker vf 0x180 / vf 0x188 (slot 48/49) + draw counter snapshot +0x600a0 | yes | **no** | yes |
| draw flush 0x5c0bd50 | yes | yes | yes |
| vertex V#s (8 dwords each, bit-15 entries only) | per element | per element | per element |
| setPrimitiveType | 3 | 3 | 3 |
| INDEX_TYPE | - | - | 2 |
| LCUE commit 0x7c89f00 | yes | yes | yes |
| NUM_INSTANCES n (if n >= 2) | 2 | 2 | 2 |
| draw packet | DrawIndexAuto 7 | DrawIndexAuto 7 | DrawIndex 10 |
| NUM_INSTANCES 1 (if n >= 2) | 2 | 2 | 2 |
| total fixed | 10 (14 instanced) | 10 (14) | 15 (19) |

Afterwards all three stamp the bound RT/depth textures (0x5c0c1e0, +0x1c) and the VB (and IB in
66) objects (+0x18) with the frame counter `[[0xbb001a8]+0x70c]`.

**Descriptor fields read (rsi = desc):**
- Slot 64 0x5c06f90: +0 name (to vf 0x180), +8 VertexLayout*, +0x10 primType, +0x14 vertexCount
  (passed to DrawIndexAuto as is, no primCount conversion), +0x18 instanceCount, +0x20 CPU vertex
  data. Copies vertexCount * stride bytes (stride = byte at layout+0x40) into a transient buffer
  from `[0xbcb6a70]` vf 0x158 (desc {2, 2, size, 1, 0x33}; non-temporal copy when 16-byte
  aligned, else memcpy), vf 0x160 to finish. V# per element: base = buffer + elem.offset,
  stride, numRecords = vertexCount, format 0x957a828[fmt-2] (default 0x204704).
- Slot 65 0x5c07510: +8 VertexLayout*, +0x10 primType, +0x14 vertexCount (the draw count and
  numRecords), +0x18 vertex byte offset, +0x1c instanceCount, +0x20 VB obj*[stream]. V# base =
  `[vb+0xb0]` + elem.offset + desc+0x18, stride layout+0x40+stream*2. No copy (I: the buffer is
  already GPU-visible). Its format table 0x957a75c holds the same 51 values as 0x957a828.
- Slot 66 0x5c078f0: +0 name, +8 VertexLayout*, +0x10 primType, +0x14 primCount, +0x18 startIndex,
  +0x1c vertex byte offset, +0x20 instanceCount, +0x28 IndexBuffer obj, +0x30 VB obj*[stream].
  - indexCount from primType (jump table 0x8f7be44): 0 = primCount, 1 = x2, 2 = +1, 3 = x3,
    5 = +2, 7 = x4, 8 and 9 = x3, **4 and 6 = 0** (point lists give an empty draw), >9 = 0.
  - Index type: `ib->vf 0x78() == 0x21` -> INDEX_TYPE 0 (16-bit, 2 bytes), else 1 (32-bit, 4 bytes).
  - Index address = `[ib+0xb0] + startIndex * (2 or 4)`. The index buffer size is not read:
    DRAW_INDEX_2 max_size = indexCount.
  - V# per element: base = `[vb+0xb0]` + elem.offset + desc+0x1c, numRecords =
    `(vb->vf 0x30() - desc+0x1c) / stride` (vf 0x30 = buffer size), format as slot 64.
  - Fast path (all three slots): when the layout's element bytes and the 0x20-byte block at
    layout+0x40 match the cached copy at ctx+0x60210 / +0x60250, only V# dwords 0-2 (base lo, base
    hi & 0xfff, numRecords) of the cached V#s at ctx+0x60110 are patched; the format stays.

For a native record like slot 67's: slot 66 needs {Gnm prim type, INDEX_TYPE, index address,
indexCount, instances}; slot 64/65 need {prim type, vertexCount, instances}. The V#s already
reach the shader through the LCUE flat table, so they need no extra capture unless a bit-15 entry
sends one to an SGPR.

## 2026-12-15 10:45 AM ET: Q12, remaining CPU-written, GPU-read buffers (page-fault owners)

C = read in eboot 1.00 code or in the khat2 shad_log. I = inferred. Addresses eboot-relative.

**Short answer.** Apart from SharedVectorBuffer and the RC2 heap, every per-frame CPU-written,
GPU-read buffer I can find lives in one of three GPU heaps that the PS4 renderer creates once at
init. Making those three ranges publish-at-submit (same as the SVB path) should cover the rest.

### 1. The three GPU heaps (C)

`0x72af9e0` (PS4 renderer init, near "Ps4Renderer:TessFactorRingBuf") builds a heap set and
stores it in the global **[eboot+0xbbdaf08]** (store at 0x72b2134). Each heap is made by the heap
ctor **0x5bf2e70** (args: name, hash, size, block 0x400000, prot 0x33, memory type, min 0x100000):

| field | name (string) | size | type | khat2 address | call |
|---|---|---|---|---|---|
| +0x10 | SystemShared (0x936b9cf) | 0xc00000 (12 MB) | 0 onion | 0x10cf800000 | 0x72b2001 |
| +0x18 | VideoShared (0x936ba06) | 0x4800000 (72 MB) | 3 garlic | 0x10d4000000 | 0x72b2094 |
| +0x20 | VideoPrivate (0x936ba12) | 0x2000000 (32 MB) | 3 garlic | 0x10d2000000 | 0x72b2127 |

The CPU range comes from sceKernelReserveVirtualRange (import 0x8d8f900) + AllocateDirectMemory
+ MapDirectMemory2 prot 0x33, all on Job0 right after renderer init (shad_log lines ~3058-3082, C).
The ctor reaches the reserve through Frostbite's VM-arena code (0xde68b0 and a vtable call; the
arena functions 0xddc930 / 0xdecf70 / 0xdefd10 are the ones that call 0x8d8f900, I which one).
No sceGnmRegisterResource for the heaps themselves; only the buffers carved out of them register.

The other two big Job0 reservations near them: 0x10f0000000 (256 MB, holds NullSrv and the
Rc2Null* resources, so the RC2 heap, C) and 0x10e0000000 (256 MB, owner not traced, I).

### 2. Buffers in those heaps that the CPU writes every frame

| buffer | owner | heap | CPU writer (C) | GPU writes? |
|---|---|---|---|---|
| **InstanceBuffer** rings, 3 per draw context, 0x40000 pages | G4GPU per-thread draw context, built by 0x5acd3c0 (from 0x5acba30), rings at ctx+0x2d0/+0x368/+0x400, index = frame [ctx+0x230] | VideoShared (khat2: 21 pages 0x10d4000000..0x10d45e8000, C) | bump in 0x5acf940 at 0x5ad00a4-0x5ad00f4 (count*N*16, 64-byte aligned; same function binds SVB mgr+0xf8); and 0x6d7ea50 at 0x6d80ffd (global ctx [0xb95ddc0]) | no writer found (I) |
| **InlineVertexBuffer** rings, 3 per context, 0x8000 pages | same contexts, ctx+0x498/+0x530/+0x5c8 | VideoShared (21 pages interleaved with the above, C) | memcpy at 0x5ad2ae1-0x5ad2b41, then RC2 record op 0x1e (vertex buffer bind: +4 buffer, +0xc offset, +0x14 bytes, +0x18 stride) | no (I) |
| Ring page grow | 0x5ace000 creates a new page through [ctx+0x270] vf 0x68 named as above | VideoShared | only at load or when a ring overflows | n/a |
| **Per-thread transient pages** (draw-flush constant buffers, drawUP vertices) | G4GPU device vf43 **0x5c01070**: page record at dev+0x3b70 + tid*0x30 (+0x18 base, +0x28 cursor, +0x2c cap), 64-byte bump; refill 0x5a339e0 | page source vf0/vf1, heap not traced (I: VideoShared or SystemShared) | CB copies in 0x5c0b0d0; drawUP via [0xbcb6a70] vf 0x158 | no (I) |
| Crowd ("Swarm") buffers: transformBuffer, prevTransformBuffer, animationBuffer, prevAnimationBuffer, variation1/2Buffer, userData32Buffer | crowd renderer setup 0x6671c10 (binds them by these names) | not traced (I) | CPU fills per frame (I; prev* are last frame's copies) | **yes for indirectionBuffer and the indirect args**: compute passes crowdFillBuffers, crowdTerrainCull, crowdCullDrawVw, crowdOffsetsCS (SwarmOffsetManagerCS UAV at 0x65e5807, C) |
| Scaleform UI: MeshCache VB (0x8cfe050), VertBuffer (0x8d04550), UniformBuffer (0x8d064a0) | Scaleform render HAL | not traced (I) | CPU every UI frame (I) | no (I) |
| Decal ring (DecalLifeTime_RingBuffer, 0x1300550; RingBufferSizeInVerts) | decal system | not traced (I) | CPU appends (I) | no (I) |
| GPU particles: particleBuffer, g_particleSortedIndexBuffer, g_transformLifetimeVelBuffer (0x18f5d80) | particle system | not traced (I) | CPU writes emitter constants only (I) | **yes**, simulated and sorted on GPU (C names, I detail) |

Static, not per-frame (no fault churn expected): shader microcode and constant-layout blocks that
0x5c03000 / 0x5c030e0 / 0x5c0f2d0 / 0x5c0f3b0 / 0x5c23210 / 0x5c23490 carve from VideoShared at
init; TextureStreamingPool / MeshStreamingPool (0x704b920) and SwarmTextureArrayPool (0x6541140),
which are filled by streaming, not per draw (I).

### 3. What to do

1. Add VideoShared (0x10d4000000, 72 MB) and SystemShared (0x10cf800000, 12 MB) to the
   publish-at-submit path as whole ranges, the same way as SVB. Read the bases from the heap
   objects at [[eboot+0xbbdaf08]+0x10/+0x18/+0x20] rather than hard-coding the khat2 addresses.
2. Treat GPU-written ranges inside them (crowd indirection/indirect args, GPU particle buffers)
   as GPU-owned: publish CPU writes before the submit, never write back over them. The hair
   rule for SVB applies here too.
3. One cheap check first: bucket the remaining fault addresses by these five ranges
   (0x10cf800000+12 MB, 0x10d2000000+32 MB, 0x10d4000000+72 MB, 0x10e0000000+256 MB,
   0x10f0000000+256 MB, other). If most of the 320-800 faults per frame are in VideoShared,
   step 1 is the fix; if they are in 0x10e0000000, that heap's owner is the next thing to trace.

## 2026-12-15 10:47 AM ET: Q13, the close-up band: who else reads SharedVectorBuffer

C = read in eboot 1.00 code. I = inferred. Addresses eboot-relative. mgr = [eboot+0xbbdac10].

**Short answer.** Yes on both counts. Every mesh draw reads the id's *previous* block as well as
the current one (C), and the compute passes that read the buffer (skinning, cloth, hair) can run
before the graphics submit (I: async compute). The band is most likely skinned crowd meshes whose
compute skinning read a block that had not been published yet (I).

### 1. All readers (C, 56 functions reference mgr; the ones that bind or index it)

| reader | what it reads | stage |
|---|---|---|
| G4GPU draw bind 0x5acf940 / 0x5ad6bd0 / 0x5ad67a0 | whole-buffer SRV mgr+0xf8, plus per-draw offsets from **0x5be7260** | graphics, every G4 mesh draw |
| shader constant function **0x5bc5820** (from 0x5bb8460) | same offsets for the RC2 path | graphics |
| ComputeSkinning 0x6d49230 (+0x6d4b060, 0x6d4c5f0, 0x6d5b280, 0x6d5bc20, 0x6d66260, 0x6d6bca0 bind mgr+0xf8) | SRV, bone matrices | compute |
| cloth csClothGpuSkin / csClothGpuWrapping 0x112d8d0 | SRV slot 2 (PASSES.md 112da3d) | compute |
| hair 0x21d6f20 / 0x21dcbd0 | SRV, and the one UAV (0x21da6b4) | compute (118/119 scope markers) |
| decals 0x12e5fd0 / 0x12e83c0 / 0x12f1140 / 0x12f2950 | SRV + offsets (0x12f1140 also reads prev) | graphics |
| DynamicTextureArrayManager 0x5a35130, ReflectionDebugProbes 0x70443b0, Enlighten GI 0x6cf79f0 | SRV or offsets | graphics |

**Not readers (C):** the crowd ("Swarm") renderer 0x6671c10 and the crowd compute passes
0x65e4d00 / 0x65e5ba0 (crowdOffsetsCS, crowdRenderPostResSync), DOF, and the GPU particle code
(0x18f5d80) have no reference to mgr. They use their own buffers (Q12). So the instanced crowd
cannot pick up wrong SVB data directly; only crowd people drawn as ordinary skinned meshes can.

### 2. The previous block is read every draw (C)

0x5be7260 builds the per-draw offsets constant as an int4, at 0x5be7324-0x5be733d:
`{ cur[idA], prev[idA], cur[idB], prev[idB] }`, with cur = `[[mgr+0x150] + id*4]`,
prev = `[[mgr+0x170] + id*4]`, ids from the draw object's +0x78 / +0x80 (-1 when absent). It also
sets the keep-alive byte `[[mgr+0x130] + id] = [mgr+0x190]` for both. 0x5bc5820 writes the same
int4 for the RC2 path. The mesh draw-list builders 0x5a75440, 0x5a774e0, 0x5a796f0, 0x5a7c690,
0x5a81150...0x5a83640 test `prev[id] != 0` and set draw flag bit 42 (0x5a75acd), which picks the
permutation that also reads the previous transforms (I: motion vectors / velocity).

So for every id the shader reads two blocks: this frame's reservation and last frame's. Last
frame's block was published one submit earlier and must still hold its bytes on the device. The
4-deep rotation in 0x5a16f10 keeps it untouched for 3 more reservations, so a correct
publish-once path keeps it intact. Two ways the native path can break it (I):
- the device copy of the prev block was never written (the id's previous reservation happened
  before the native path started logging, or the log overflowed for that window and the full copy
  ran before the CPU finished writing);
- a pool block was re-handed to another id (0x5a16f10 step 3 frees and reallocates when the size
  changes; svbBegin 0x5a17a50 releases LRU-stale blocks) and an older range publish of the
  previous owner lands after the new owner's. Publish strictly in reservation order.

### 3. Reads before the graphics submit (I)

The compute readers (skinning, cloth, hair) run before the graphics draws that use their output.
If they go out on the async compute queue (publish2's first differences were all at compute
doorbells; hair uses the 118/119 compute-scope markers, C), a reservation made this frame is read
by compute **before** the graphics submit. If the native path publishes only at the graphics
submit, compute skinning reads the block as it was 4 reservations ago, or another object's data
if the pool just handed that block out. The skinned output then has wrong bone matrices, which
looks exactly like stretched geometry in the colours of whatever mesh it is. In a stoppage
close-up with DOF on the crowd, the near crowd rows at head height are full skinned meshes (I),
which fits a band across the upper third.

### 4. What to check in one run

1. Publish pending SVB ranges at every compute doorbell (sceGnmDingDong / async compute submit)
   as well as at the graphics submit, before the queue's work is sent. If the band goes away,
   that was it.
2. If not: for the close-up frame, log every dispatch or draw that binds mgr+0xf8, its queue,
   and whether any range reserved since the last publish is still pending at that moment.
3. Separately check prev blocks: when a draw's int4 has prev != cur, verify that the prev
   offset's range was published (it should be in the previous window's log).

## 2026-12-15 10:49 AM ET: Q14, render targets created after the match starts

C = read in eboot 1.00 code or the khat2 shad_log. I = inferred. Addresses eboot-relative.

**Short answer.** The mid-match render targets are Frostbite's frame-graph *transient* textures.
They live in one 1 GB virtual range, the **Ps4TransientTexturePool**, which the game backs with
physical memory on demand and re-places as the pass set changes. Their sizes and formats repeat
(a small set of full-res and half-res targets), but their addresses do not. So the native side
should pool images by description, not create them by address. A fixed set at load is possible
only per description, not per address.

### 1. Owner and code path (C)

- Range: renderer init **0x72af9e0** reserves 0x40000000 (1 GB) at 0x72b23c3
  (sceKernelReserveVirtualRange 0x8d8f900, hint 0x1000000000, align 0x200000, retry with
  0x4000), fails with the "Ps4TransientTexturePool" message, and stores the base in the pool
  object at +0xa8 (0x72b2471). In khat2 it is **0x1100000000** (shad_log, C). The heap is named
  "Heap/Ps4TransientTexturePool" (0x936bbfe, used by 0x5c27a80 / 0x5c27b00).
- Allocation: G4GPU **vf37 0x5c2a440** and **vf38 0x5c2abf0** (I: create transient texture /
  transient buffer) call **0x5c298f0(pool, size, align)**: a best-fit search over the pool's free
  ranges (24-byte entries at [pool+0xb8]+0x10..+0x18, sorted and merged when dirty, byte +0x50).
  When no range fits, it grows the committed area: rounds the size up to 16 KB and maps fresh
  memory at the end with **0xddd400 → 0xddda50 (sceKernelMapDirectMemory2), prot 0x33** at
  0x5c29cc5; committed size [pool+0xb0], high-water mark [pool+0x150].
- Setting: **Ps4TransientTexturePoolEnable** (string 0x935543e, registered in the render
  settings 0x5b745b0, C). I: with it off the frame graph falls back to ordinary per-resource
  allocations, which would make addresses stable but uses more memory. Not tested.

### 2. What the log shows (C)

khat2 shad_log has 326 MapDirectMemory2 calls into 0x1100000000..0x1108b30000, from Job3 and
Job5, spread through the whole run (232 of them in the last 15,000 lines). The base is mapped
again with new physical pages later in the run (lines 4998 and 8948), so the pool is reset and
regrown (I: on scene or level change). Most common sizes:

| size | count | likely target (I, from size) |
|---|---|---|
| 0x870000 (8.4 MB) | 47 | 1920x1152 (1080p, tile-padded), 32 bpp colour or depth |
| 0x10e0000 (16.9 MB) | 12 | 1920x1152, 64 bpp (RGBA16F HDR / motion) |
| 0xb70000 (11.4 MB) | 19 | 1080p depth + stencil, or 32 bpp plus metadata |
| 0x240000 (2.3 MB) | 26 | 1024x576, 32 bpp (half-res: DOF, bloom, SSAO) |
| 0x2ac000 / 0x1fc000 | 26 / 21 | half-res targets with other formats or padding |
| 0x20000, 0x4000 | 37 / 15 | small buffers and 1x1 or tiny targets |

Formats are not in these calls; the T#/CB descriptors that point into the range carry them.

### 3. Which scenes add targets (I)

The pool grows when a frame needs more transient memory at once than any earlier frame since the
last reset: the first close-up with depth of field, the first replay, scoreboard and goal
transitions, and the opening frames (every pass is new there, which fits 230-260 ms). After that,
frames reuse ranges, but the best-fit placement moves targets whenever the set of passes changes,
so the same 1080p target can sit at a different offset in the next stoppage.

### 4. What to do on the native side

1. Treat 0x1100000000 + 1 GB (read the base from the pool object, [pool+0xa8]) as a transient
   range: its contents never need to survive a frame, so never read back, never protect.
2. Keep a pool of VkImages keyed by (width, height, format, mips, samples, tiling). When a new
   descriptor points into the range, take a free image of that key and remember (address, key) →
   image; release it when another key claims an overlapping range or at the pool reset.
   Steady state then creates no images, only rebinds.
3. Pre-create at load the keys seen in a full match (log them once: key and count). From the
   table above that is about ten keys, a few of each.
4. Optional test: turn Ps4TransientTexturePoolEnable off and compare image creations and memory.

## 2026-12-15 10:53 AM ET: Q16, per-object bind state (design)

C = read in the PRX / eboot code or in the fork at b17dbc41. I = inferred. Files are under
src/video_core/renderer_vulkan/.

### 1. What is fixed and what changes in an RC2 draw

| input | where it comes from | across frames for one object |
|---|---|---|
| RC2 pipeline object (`rc2_pipeline`) | op 13 record, a long-lived PRX object | fixed (C: created at load, released with the material) |
| raster / depth / blend state | ops 39/40/42 → `native_regs.Digest()` | fixed per pass (I) |
| attachment formats | op 2 RTV/DSV blocks | fixed per pass |
| op 36 local tables | handle = (heap bit 0, page = list id bits 13-24, offset) into this frame's shaderVisibleBindings copy | **handle changes every frame** (list ids and offsets are per list, C); the 32-byte words it points at are the view objects' own T#/V# bytes, copied from view pointer k of the list's chain at [L+0x98] (C), so **the words are fixed** while the resource lives |
| op 37 permanent tables | BindingTable object, address [obj+0x48] | object and words fixed (C for the object; writer not mapped, so I for the words) |
| op 35 local constants | upload page address \| size, written by the CPU this frame | **address changes every draw**; size (bits 48-63) fixed per object and shader (I) |
| op 29 / 31 vertex views, op 32/33 index view | view object pointers / packed `addr\|stride\|count<<40` | fixed for static meshes (C for the encoding); the G4 InlineVertexBuffer path changes per frame (Q12) |
| draw args (count, first, base vertex, instances) | the draw record | per draw, already dynamic in Vulkan |

**Can the bind state be keyed by view pointers?** It can (C: slot k of list L = view pointer k of
[L+0x98], and the pointer is stable for the resource's lifetime), but I suggest keying by the
32-byte words instead, for three reasons:
1. The op 36 handle carries the *list id*, not the list pointer. A table built in another list
   (shared material tables, called lists) is reachable only through that list object, which the
   snapshot does not hold. The words are already readable at the page address the translator
   resolves today (`DescriptorPageAddress`, encoder+0x958).
2. View pointers are reused after a resource is released (the view allocator at
   [res+0xd0]+0x2f0 frees them, C), so a pointer key needs onDestroy, texture move (0x3e920) and
   buffer rebind (0x44ae0) invalidation to be correct. A word key does not: a moved texture or a
   rebound buffer has a new address inside its T#/V#, so it is a new key by construction, and a
   reused address with identical words binds what the slow path would bind anyway.
3. It is the same key the fork's per-stage texture memo already uses (`BuildTexBindKey`, T# bytes
   + `Shader::Info*`), with the same staleness checks (`ImageSetGeneration`, `image_uid`,
   `backing`). The whole-draw cache below extends that memo to buffers, samplers, the pipeline and
   the vertex inputs.

### 2. The design

**2.1 Shape, once per RC2 pipeline object (built on a miss).** During the slow path, record where
each sharp the fork resolved was read from: `(range index i, byte offset in range i, size 16 or
32)` for sharps read from a table range, or `(user-data dword j)` for sharps that sit directly in
user data (op 35 V#s land here: `PrepareUserData` puts `r.raw` into the shadow for
GraphicsLocalConstants). Store it as `NativeShape` keyed by `rc2_pipeline` and the fork pipeline's
`Shader::Info*` set. Where to capture: `Rasterizer::ResolveResources(..., native=true)` already
walks every buffer/image/sampler sharp for the stage; add the source tag there (the sharp's
`sharp_idx` / `ptr` resolve gives the guest address; compare it with `ranges[i].address..+size`).

**2.2 Key, per draw (fast).** XXH3 over:
`rc2_pipeline, state_digest, GraphicsKey formats, index.is_32bit`, then for each shape entry the
16/32 bytes at `ranges[i].address + offset` (op 36/37) or the op 35 *size* bits only (never the
address), then the vertex V# words (`vertex_sharps` from `BuildVertexTable`) and the IB packed
value. Store the full key bytes in the entry and compare on hit (as `tex_bind_key` does). This is
~10-30 cache lines per draw, well under a microsecond (I).

If a shape entry says a sharp was read *from* an op 35 range (a V# stored inside constant data),
hash that range's bytes too. I expect none (I); count them.

**2.3 Entry (`NativeBindState`), owned by ForkPipelines in bridge/fork_backend.cpp:**
- `vk::Pipeline`, `vk::PipelineLayout`, the `GraphicsPipeline*` (skips `GetGraphics`, the
  pipeline-lookup lock and `TryReuseGraphicsPipeline`; the key already covers what the
  specialization reads, because it covers the sharps and the register digest);
- the template payload bytes for the push-descriptor set exactly as
  `Pipeline::BindResources` builds them (vk_pipeline_common.cpp, `descriptor_entries` offsets), plus
  `push_data` as built by `MakeUserData`;
- **op 35 patch list**: `{payload offset of that binding's VkDescriptorBufferInfo, range index i,
  delta = sharp base - range.address, bytes}` for each buffer whose sharp came from an op 35 range;
- image list `{ImageId, image_uid, backing, view, subresource, layout, written}` (the memo's
  `TexBindEntry::slots` fields) and `ImageSetGeneration` at build;
- buffer list `{VideoCore::Buffer*, offset, size, written, guest address}` for non-op-35 buffers,
  plus the buffer cache's delete/merge generation at build (add a counter bumped where the cache
  frees or joins buffers);
- vertex binds: the `pending_binds` buffers/offsets/sizes/strides and the vertex input
  attributes/bindings;
- `last_sync_frame`.

**2.4 Fast path in `IrTranslator::Draw` (native_ir/ir_translator.cpp:709).** Keep topology and
`SetBindRanges` as they are. Before `PrepareUserData`, build the key; on hit:
1. Validate: `ImageSetGeneration` equal, else check each image as `FindTexBind` does; buffer
   generation equal. On any mismatch, fall back to the slow path and rebuild the entry.
2. Op 35 patches: for each patch, copy `[range.address + delta, +bytes)` into the stream ring
   (the path the upload-page set already uses, core/native_rc2_resources.h) and write the ring
   buffer + offset into the payload copy. 1-3 per draw (I).
3. Once per frame per entry (`last_sync_frame != frame`): run the buffer cache's sync for its
   non-op-35 buffers that are not in a published range (SVB, upload ring, and after Q12 the
   VideoShared/SystemShared heaps). Static mesh buffers then cost nothing after the first draw of
   the frame. If that is still too much, mark a range clean until the observer's resource slot 44
   write hook (0x45100) or a fault reports it.
4. Barriers: `NoteNativeBuffer` for each listed buffer (keeps `IsBufferAccessed` and
   `bound_buffers` right), and the image layout transitions from the stored list through
   `ForkBackend::Transition` (no `FindImage`).
5. Record: bind pipeline if changed, `pushConstants`, `pushDescriptorSetWithTemplateKHR` with the
   patched payload, vertex/index binds, draw. New sink call:
   `BindingSink::RecordCached(const NativeBindState&, std::span<const u8> payload)`, implemented
   in `ForkPipelines` → `Rasterizer::RecordCachedNativeBinds` next to `RecordNativeBinds`
   (vk_rasterizer.cpp:972).
6. `EndDraw` as now, but `ResetBindings` only needs to clear what step 4 added.

**2.5 Building an entry (slow path, unchanged plus capture).** After `BindNativeDraw()` succeeds,
copy out of the Rasterizer: `set_writes` → payload (template layout), `buffer_infos` with each
one's guest address (add a parallel vector filled in `BindBuffers` when `binding_native`),
`image_bindings`/views (as `StoreTexBind` does), `push_data`, `pending_binds`. Mark op 35
buffers by comparing guest addresses with this draw's op 35 ranges.

**2.6 Invalidation.**
- Fork image recreated, evicted or re-backed: `ImageSetGeneration` / `image_uid` / `backing` (as
  the memo). Dirty images (CPU upload or streaming pending): check the image's dirty flag in the
  validate step and take the slow path for that draw, so `RefreshImage` still runs.
- Buffer cache delete/join: the new generation counter.
- onDestroy, texture move 0x3e920, buffer rebind 0x44ae0: nothing extra for correctness (word
  key, point 1.2). Use onDestroy only to age entries out.
- Size: clear when over a cap, as `tex_bind_entries` does at 1<<15, or LRU by `last_sync_frame`.
- Pipeline cache rebuilds (shader recompiles, specialization change): drop entries whose
  `GraphicsPipeline*` the cache retires.

### 3. What is left per draw, and the estimate (I)

Key hash + compare, the validate loop, 1-3 ring copies, payload memcpy + patch, push constants,
push descriptor, vertex/index bind, draw, EndDraw. Against bind-prof1 this removes most of
`GetGraphics` 8.7, `ResolveNativeDraw` 5.4, `BindTextures` 7.0, `ObtainBuffer` 6.5,
`SynchronizeMemory` 3.2 and part of `BindResources`/`ResetBindings`: roughly 25-30 of the 42
points in the chain, so about 9.2 → 5.5-6.5 µs per draw at a high hit rate. The hit rate decides
it: static geometry, players and crowd meshes repeat their words every frame; anything that builds
tables per frame with new contents (UI, particles) stays on the slow path.

### 4. Build order and what to measure

1. Counters first: lookups, hits, misses by reason (new key, image stale, buffer generation,
   dirty image, op 35 source), entries, and per-draw time on hit vs miss.
2. Entry with pipeline + images + samplers + non-op-35 buffers, op 35 through the ring patch.
3. Vertex inputs.
4. ABBA 60 Hz CPU-vs-CPU on the cache on/off (test switch only), 2000+ draw frames: bind-thread
   µs/draw, `bt_full_ms`, p99, and a screenshot comparison of a close-up and a crowd shot (a wrong
   hit shows up as a wrong texture or stretched mesh, so compare images, not only timing).

If the hit rate is high but the time does not drop enough, the next cost is the per-draw push of
the full descriptor set. Then group draws by entry inside a pass and push only the op 35
bindings that changed (I: push-descriptor updates of a subset of bindings keep the others, check
the driver).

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


## 2026-12-15 11:55 AM ET: Q18, are the black strips and the noise band designed effects?

C = read in eboot 1.00 code or strings. I = inferred. Addresses eboot-relative. Shader ids are the
djb2-xor hash of "ShaderProgram_<Name>" (same rule as PASSES.md), checked for each id below.

**Short answer.**
- (a) The eboot has no full-screen pass, shader or effect that draws black blocks in strips (C:
  no pixelate, mosaic, glitch, scanline, blocks or noise-wipe name anywhere in the strings). The
  designed goal transitions are a 3D wipe made of model pieces, a logo fly-in, a screen-grab
  crossfade and a fade to a colour. None of them leaves gameplay showing through row-aligned
  black rectangles of random length. Treat (a) as **corruption** unless the frame-sequence test
  in 1.4 shows a moving wipe. Best lead: a full-screen texture (the crossfade's screen grab, or a
  wipe piece textured with it) with some 4 KB pages or tiles never written.
- (b) No designed noise band either (C: the only noise effect is film grain, which is
  full-screen). New lead that the Q13 answer missed: the **sprite depth-of-field** chain
  (`SpriteDofDetect` -> `ComputeEnergy` -> `SortForegroungBokehs` -> `SpriteDofSplat` drawn by
  drawIndirect -> `SpriteDofCombine`) runs exactly in DOF close-ups, takes its colours from the
  scene (so crowd-coloured), and is not in PASSES.md's 87 passes. It looks like **corruption**
  too. Q13's skinned-mesh cause still stands; 2.4 says how one run tells them apart.
- Q17 probe result: it does change A_videoshared_publish.md, see part 3.

### 1. (a) Goal-scored frame

#### 1.1 What the game has for goal and replay transitions (C)

| effect | evidence | what it draws |
|---|---|---|
| 3D wipe ("NhlWipe") | classes NhlWipeEntity (GetType 0x10b7520), NhlWipeInstanceEntity (0x10b9850), NhlWipeServiceImpl and "Wipe Queue" (set up in 0x301af00). Wipe ids `TransitionWipe_Team`, `_Player`, `_FlexCam`, mode ones (HUT, EASHL, Threes, Stanley Cup, IIHF...). States PreInit, PreAnim, AnimIn, AnimPeaked, AnimAllowAnimOut, AnimOut, AnimOutComplete. Colours `TransitionWipeColors_*`: Full_Black (first), Dark/Medium/Light_Grey, white, and per mode `_Cap`, `_Shell`, `_Bkgd`, `_Bkgd_Highlight`, `_Gradient_0/1` (CHL "Hex", EASHL "Shield", Threes "Star") | a model in front of the camera, built from pieces (a cap face and a shell edge per piece, plus a background), drawn through the normal mesh path. Not a full-screen shader (I: the code only drives entity states; meshes and materials are game data, not in the eboot) |
| Goal triggers | presentation script items `Overlays_ShowWipe`, `Overlays_ShowPlayerHighlightWipe` / `ShowTeamHighlightWipe`, `Overlays_WipeHasPeaked`, `Overlays_HideWipeComplete`. Tuning: gPostGoalFlexCamWipeStartMaxTicks 12, gPostGoalFlexCamWipeEndMaxTicks 300, gPostGoalXManWipeMaxTicks 300; sm{Player,Team,Generic,FlexCam}3DWipeStartUpTimeIn30HzFrames, sm3DWipeMinHoldTimeIn30HzFrames | the camera cuts at "peaked" (fully covered), then the wipe animates out |
| Logo fly | smLogoFly*StartupTimeIn30HzFrames, gLogoFlyCompletionForCameraCut 0.72 | a 3D logo flying at the camera |
| Crossfade with screen grab | ClientCrossFadeEntity (0x172b810), NhlCrossfadeEntity, FrameGraph pass "CrossFadeDraw" set up in 0x1709680 (CrossfadeBlackboardData), ScreenGrab component (registered in 0x16e6520 next to RuntimeTextureOverride), grab lists "noPostFxScreenGrabs" (0x171e870) and "postFxScreenGrabs" (0x171ebc0, the HDR-to-SDR pass). Tuning: gReplayCrossFadeTime 5, gCrossFadeFrameTrigger 2 ("before shot ends"), gCrossFadeOpaqueFrames 4 ("frames to hold fully opaque"), gMinCrossFadeTime 5 | copies the outgoing shot into a texture, draws it full-screen and opaque for 4 frames, then blends it out over the new shot |
| Fade | gFadeTransitionHoldFrames 10, gFadeBlackHoldStartFrames 22, ClientScreenFadeEntity, "FadeToBlack" | a uniform colour over the whole screen |
| Letterbox | Letterbox_Cinematic239, eICE_KEY_LETTERBOX | black bars top and bottom only |
| Wipe movie | tuning presentation_trigger_wipe_movie_evt_fn ("Kick off video event"), MovieTextureAsset with VP6/VP8 CPU decode jobs (vp8DecodeRowsJob) and H.264 on a compute queue (PS4H264ComputeQueueId) | a video texture |

#### 1.2 Why none of these matches the shot (I)

- The 3D wipe's pieces are shaped tiles (hex, shield, star) in team or mode colours, lit like
  any model, and they move from frame to frame. They follow the tile shapes, not pixel rows.
- A fade or the crossfade covers the whole screen evenly; letterbox only the top and bottom.
- So rectangles that sit on pixel rows, have random lengths and show the normal frame between them
  are not a designed look.

#### 1.3 What it most likely is (I)

Row-aligned rectangles of random length are the footprint of whole 4 KB pages or GPU tiles of a
surface that were never written. One 4 KB page of a 32 bpp surface is 1,024 pixels: a strip of
1,024 px in a linear surface, or a small rectangle in a tiled one. Runs of missing pages along a
tile row give exactly "rectangles in row-aligned strips of random lengths". Two surfaces fit the
moment the goal overlay is up:
1. **The crossfade's screen grab.** It is drawn opaque over the whole frame for 4 frames. Where the
   copy landed you see gameplay (the grabbed shot); where it did not, the texture's memory is
   still zero: black. With 60% black, most of the grab is missing.
2. **A wipe piece textured with the grab.** ScreenGrab is registered next to
   RuntimeTextureOverride, so a grab can be bound as a texture on a model (C for the registration,
   I that the wipe uses it). Same failure, seen on the pieces.

Both depend on how the native path creates and fills the grab target: a copy that runs before
the source is finished, a target whose fast-clear was skipped, or a target treated as
CPU-written and uploaded page by page from guest memory. Part 3 explains why pages can be missed.

#### 1.4 One run to settle it

1. Capture the 8 frames around shot 11. A designed wipe moves steadily in one direction and
   reaches full cover at "peaked"; corruption sits still or comes and goes in one or two frames.
2. Measure a strip. If lengths are multiples of 1,024 px (linear) or of one tile (tiled), it is
   page or tile loss.
3. Log the CrossFadeDraw pass and the screen-grab copy: the source, the destination, whether the
   copy ran on the GPU, and the order against the draw. If the grab target's pages are in the
   page-protection set, that is the bug.

### 2. (b) Stoppage close-up

#### 2.1 Designed noise? No (C)

The only noise effect is FilmGrainComponentData (FilmGrainEnable, FilmGrainTextureScale,
FilmGrainRandomEnable, colour scale): full-screen and faint. Nothing draws a single noise band.

#### 2.2 The sprite DOF chain (C, new)

The FrameGraph setup is 0x6d9f3f0 (markers "spriteDof", "spriteDofDetect",
"spriteDofCompEnergy", "spriteDofSortFgBokehs", "spriteDofSplat", "spriteDofCombine",
"spriteDofGatherHSimple", "spriteDofGatherVSimple"; buffers "HighQualityDof/BokehBuffer",
"HighQualityDof/SecondaryForegroundBokehBuffer", "HighQualityDof/BokehLayers"; blackboards
SpriteDofData and CocBlackboardData). The pass bodies use the G4GPU context:

| pass fn | marker | shader (id) | work |
|---|---|---|---|
| 0x6d9e3d0 | computeCoC | SpriteDofComputeCoC (0x4ba5b4b9) | dispatch (already in PASSES.md) |
| 0x5abc2c0 | bokeh detection | SpriteDofDetect (0x49f64464) | dispatch, 3 SRVs, 1 UAV, two slot-108 binds (slots 5 and 7, last arg 0) |
| 0x5abc740 | bokeh compute energy | SpriteDofComputeEnergy (0x4daec334) | dispatch |
| 0x5abaa70 | foreground bokeh sort | SpriteDofSortForegroungBokehs (0xe592a2d9) | dispatch, four slot-108 binds (slots 0-3, last arg 0) |
| 0x5abbc00 | spriteDofSplat | SpriteDofSplat (0xe43b06f9) | clear, then **drawIndirect(name, 5, argsBuffer, offset)** at 0x5abbd9a |
| 0x5abad80 | SpriteDofCombine | SpriteDofCombine (0x5a1b95a2) | full-screen draw, 13 SRVs |
| 0x5ab9c30 | spriteDofUpsamplingBest | - | upsampling |

None of these (except computeCoC) is in PASSES.md's table, so the native backend may never have
been checked against them.

#### 2.3 Why it fits the band (I)

- Detect writes one entry per bokeh into an append buffer, the sort fills the argument buffer,
  and the splat draws as many sprites as that buffer says. The slot-108 binds with a 0 argument
  look like "bind buffer and reset its counter to 0" (I: same pattern as Hair_Rasterizer_FRSTR).
- If the native path does not reset that counter each frame, does not wait for the compute
  writes before the drawIndirect reads the arguments, or reads last frame's argument buffer,
  the splat draws stale or garbage sprites. Each sprite takes its colour from the scene, so the
  garbage comes out crowd-coloured. The separable gathers (H then V) make streaks horizontal when
  only one direction gets good data.
- DOF on the crowd in a stoppage close-up is exactly when this chain runs at full strength.

#### 2.4 Reconciling with Q13

Q13 (A_closeup_band.md) said skinned crowd meshes read an unpublished SharedVectorBuffer block
(previous-block read, compute skinning before the graphics submit). That cause is still
possible, and both look crowd-coloured. They split cleanly in one capture:
1. Read the scene colour target just before the "spriteDof" marker. Band already there: geometry,
   the Q13 cause (publish SVB at compute doorbells first). Band absent there but present after
   SpriteDofCombine: the DOF chain.
2. For the DOF case, log the splat's drawIndirect argument buffer (vertex and instance counts)
   for that frame and the frame before, the detect/sort counter values, and whether a barrier
   between the sort dispatch and the drawIndirect exists in the native recording.
3. A band that holds still on screen while the camera moves points to the DOF buffers; a band
   that follows the people points to the skinned meshes.

### 3. Q17 probe result: what it changes in A_videoshared_publish.md (I)

The Q17 answer said to publish the rings at submit and "unprotect these page ranges
permanently". Ring pages are only 32-byte aligned, so the first and last 4 KB of each ring page
are shared with other VideoShared buffers. Unprotecting those boundary pages would stop tracking
the neighbours' writes, and their GPU copies would go stale. That is the same kind of
missing-pages damage as in part 1.
- Unprotect only the 4 KB pages that lie wholly inside a ring page.
- For the two boundary pages of each ring page, keep the protection, or copy them whole at every
  submit (cheap: at most 2 x 4 KB per page, 120 boundary pages for the 60 ring pages).
- Same rule for any other buffer exempted from protection: exempt whole 4 KB pages only.
- If ring pages were already unprotected whole, the remaining 71% of VideoShared faults will
  come out lower than the truth, and part 1's black pages could be such a neighbour. Check that
  first when the top writing PCs come in.

### What I could not confirm

- What the 3D wipe looks like on screen, and whether it uses the screen grab: the meshes,
  materials and timings are game data, not in the eboot.
- That the screen grab is the surface with the missing pages in (a): the CrossFadeDraw execute
  body was not located (only its FrameGraph setup at 0x1709680).
- That slot 108 resets a counter: inferred from its arguments, not from the device side.


## 2026-12-15 1:00 PM ET: Q19, the VideoShared store loop at 0x65d91db (crowd poses)

Static read of eboot 1.00 (RVAs from image base 0; add the run's eboot base, 0x54e0000 in
ws-watch4) and the game's sce_module/libc.prx. C = confirmed in code, I = inferred.

Short answer: the loop is the crowd's per-frame skinning-matrix fill. It writes 3x4 bone
matrices for every pooled crowd pose into one of 4 rotating CPU-mapped G4GPU buffers (shader
name "poseBuffer"). It gets its pointer from a G4GPU map call every frame and unmaps when done,
so there IS a per-frame map/unmap pair to hook (this corrects Q17 part 3, which said crowd buffers
had none). The GPU only reads these buffers: the render side copies the newest one into a
GPU-only buffer each frame. Best publish point: the G4GPU unmap, vf51 0x5c017a0.

### 1. The function (C)

- Store PCs 0x65d91db / 0x65d91e1 / 0x65d91e8 are three `vmovups` of 16 bytes at `r12+rbx`,
  `+0x10`, `+0x20`: one 48-byte 3x4 matrix per bone. They are in **0x65d8930** (unnamed in the
  map), the inner bone loop of a per-pose loop.
- 0x65d8930 is reached only through the adjustor thunk 0x65d5ff0 (`add rdi, 0xcf20; jmp
  0x65d8930`), which is slot 6 of vtable **0xa52b3b8**. So `rdi` inside 0x65d8930 is
  `obj + 0xcf20`.
- The object: 0xd480 bytes, built by 0x6605510 (alloc at 0x6605a38, vtable stored at 0x6605a62).
  It sits among the crowd classes (CrowdPlacement*, CrowdBlueprintSpawnerComponent, the
  "Crowd Offsets Correction" message user 0x65e4d00). Its setup looks up the shader parameters
  "poseBuffer", "crowdPooledAnimCount_float", "crowdBoneCount", "crowdStaticAnimFrames_float",
  "crowdStaticAnimCount_float" and "crowdTransitionAnimCount_float" (0x6606343-0x660642b, via
  0x568bee0). The reflected data class with the matching knobs is CrowdAnimationComponentData
  (MaxPooledAnimationCount, IsBlendingStreamOnGPU, NumAnimatablesPerJob). The C++ class name of
  the 0xd480 object itself was not found (I: crowd animation/render component).
- What the loop computes (C for the math, I for the meaning): per pose, local bone transforms
  from quaternion + translation tracks, parent chain through a parent index table (-1 = root,
  64-byte world matrices in a scratch array at `[rdi+0x1f0]`), then multiplied by the inverse
  bind pose (`[rdi+0x1c8]`) and transposed to 3x4. Poses whose slot flag `[slot+8]` is 0 get
  identity matrices with `vmovntps` at 0x65d9237-0x65d9244 (not in your PC list, so all slots were
  active in ws-watch4).

### 2. The buffer and where the address and byte count come from (C)

Buffer wrapper at `obj+0xcf28` (= `rdi+8` in 0x65d8930), one of three built the same way by
0x65dfb50 at 0x66064ea / 0x6606543 / 0x660659e (+0xcf28 pooled poses, +0xd048, +0xcfb8):

| field (obj+) | meaning |
|---|---|
| 0xcf79 u8 | copy count, set to 4 at 0x6605b6b |
| 0xcf7a u8 | current copy index |
| 0xcf98 + i*8 | G4GPU buffer object for copy i (created lazily on first map) |
| 0xd1e8 u32 | bones per pose ("crowdBoneCount", max over the skeletons, 0x66062dd) |
| 0xd1f4 u16 | pooled pose capacity (sizes the buffer) |
| 0xd1f8 u16 | poses filled per call (the loop count) |

Per call of 0x65d8930:
1. Early out if byte `[rdi+0x2f0]` != 0 (obj+0xd210), or if `[rdi+0x78+idx*8]` is null.
2. 0x65d93f0(wrapper): `idx = (idx+1) % 4` (0x65d9417-0x65d9424), then
   `G4GPU->vf50(buffer, 0, mode, &out)` through `[eboot+0xbcb6a70]` slot 0x190 (0x65d95d4).
   mode = 4, or 5 when a global's `[+0x18] > 0` (0x65d8964-0x65d8972).
3. Destination for pose n: `out + n * bones * 48` (0x65d89f4-0x65d8a09).
4. When done: `G4GPU->vf51(buffer, 0)` through slot 0x198 (0x65d926f).

So per frame:
- **dest** = the buffer's persistent CPU pointer `[buffer+0xb0]` (CPU VA == GPU VA; the map
  returns it unchanged, see 3), buffer = `[obj + 0xcf98 + [obj+0xcf7a]*8]` after the map.
- **bytes** = `u16[obj+0xd1f8] * u32[obj+0xd1e8] * 48`. Capacity is
  `u16[obj+0xd1f4] * bones * 48`, also `[buffer+0xb8]`.
- Estimate from your count (I): 413,195 faults / 105 s is ~66 4 KB pages per frame at 60 fps,
  about 270 KB, or ~5,600 bone matrices per frame. Read the two fields once to check.

Buffer description (0x660650d-0x6606528): usage 2, flags 2, size as above, bind 8, format 0x33,
stride 16. By the Q17 heap rule (usage >= 2: kind = (~flags) & 1 = 1) it is **VideoShared** (C).
Bind 8 has no 0x80 bit, so createBuffer 0x5c2b2c0 builds no writable view for it (0x5c2b44d) (C).

### 3. The G4GPU map/unmap pair: the clean hook (C)

`[eboot+0xbcb6a70]` is the G4GPU device (vtable 0xa4b0b38, built in 0x72af9e0 at 0x72b0f47,
size 0x139e0).
- **vf50 0x5c01790** = map: `mov r9, r8; mov r8d, 1; jmp 0x5c19ad0`. For a buffer with mode 4
  (0x5c19cab) it stamps `[buffer+0xa8] = [dev+0x70c]` (frame counter); for 4 and 5 it returns
  `out[0] = [buffer+0xb0]`, `out[8] = buffer->vf(0x30)()` (size). It then appends a 0x38-byte
  record to the map list `dev+0x3f78`..`+0x3f80`: +0 subresource, +4 mode, +8 CPU pointer,
  +0x10 size, +0x30 buffer.
- **vf51 0x5c017a0** = unmap(dev, buffer, sub). Clean prologue (`push rbp; mov rbp, rsp; push
  r15..rbx; sub rsp, 0x18`), takes the mutex at dev+0x30, finds the record by buffer and sub,
  and removes it. For mode 4 it may also issue a GPU-side step through 0x74d5c50 (0x5c019b6) (I:
  a cache action so the GPU sees the CPU writes).

Recommended publish (I): hook vf51 at entry, look up the matching record in `dev+0x3f78`, and
publish `[rec+8]` for `[rec+0x10]` bytes. This covers the pose buffers and every other G4GPU
buffer that is mapped per frame, with no crowd-specific code. If you want only the bytes
written, use the crowd fields from part 2 instead of the record size (that saves the unused
pooled slots). Hooking 0x65d8930 itself also works (clean prologue), but the pointer is a
local, so you would have to read it back from the object after the call.

Timing (C for the call order, I for the frame): the job fills the buffer and unmaps before the
render side's vf5 0x65d5c70 ("crowdAnimDrawUpdate" marker) records the copy (below), so
publishing at unmap is early enough. Each copy is rewritten every 4th fill.

### 4. Does the GPU write it? (C for the calls, I for the copy's internals)

No. The GPU reads it once per frame:
- vf5 0x65d5c70 (render thread, `[obj+0xd210] == 0`, the path ws-watch4 takes) calls the
  render context's slot 33 (0x108) at 0x65d5e67: copy from the current pose buffer
  `[obj+0xcf98+[obj+0xcf7a]*8]` into the GPU-only buffer `[obj+0xd0d8]`, at byte offset
  `[obj+0xd3e0] * capacity`, box width `poses * bones * 48`. The same call copies the +0xd048 and
  +0xcfb8 buffers when they changed (0x65d5f00, 0x65d5f93).
- Slot 33 is 0x5c03ec0 in the graphics context 0xa4b1a50 (copySubresourceRegion shape: dst,
  dstSub, x, y, z, src, srcSub, box). It builds V#s from `[res+0xb0]`/`[res+0xb8]` of both
  resources and dispatches through 0x5c09e10 (I: a compute copy).
- `[obj+0xd0d8]` is created at 0x66066d0 with usage 1 and flags 0, so by the Q17 rule it is
  VideoPrivate (C). Shaders read the poses from there.
- When `[obj+0xd210]` is set, the other path (0x65da890, 0x65d9610, 0x65d9f50) writes the poses
  straight into a CPU-mapped combined buffer (`[obj+0xd218]`, created with flags 6). Not taken in
  your run (PCs are in 0x65d8930, not 0x65d9610).

So for the native path: treat the pose buffers as CPU-written, GPU-read-only, published at
unmap, and make sure the slot 33 copy runs after that publish.

### 5. The smaller writers

| PC (RVA) | Function | What it writes | Conf |
|---|---|---|---|
| 0x5bf9abe (6,911) | 0x5bf9900, render context slot 130 (both 0xa4b1a50 and 0xa4b15f0) | `mov [rax], 0`: a 4-byte completion label, then 0x74d6c20 has the GPU write 0xcafebabe into it; the command buffer pointer `[ctx+0x60070]` is cleared after. Closes a context's command buffer | C (I: end-of-pipe label write) |
| 0x5bf9cc2 (3,479) | same, compute context branch (`ctx->vf(0x10)() == 2`) | 8-byte label, `mov qword [rax], 0` | C |
| 0x5c070f2 (3,344) | 0x5c06f90, graphics slot 64 (inline-vertex draw) | non-temporal copy of the caller's vertices into a transient buffer from G4GPU vf43 (as in A_g4_slots_64_66.md) | C |
| 0x5c0ec82 (2,116) | 0x5c0eb50 "updateSubBuffer", called from slot 37 (0x5c04680 graphics, 0x5c10850 compute) | non-temporal copy of CPU data into a staging block, then a GPU copy into the target | C (I: the copy) |
| 0x809ac9d1-0x809aca97 (~30k) | **libc.prx memcpy** (export NID Q3VBxCXhUHs at libc+0x1c850, size 0x6db) | 256-byte and 64-byte `vmovdqa` block stores at libc+0x1c9d1 / +0x1ca6c / +0x1ca97 | C |

- Labels and updateSubBuffer staging both come from one lock-free paged linear allocator,
  0x642ff70 on `[[eboot+0xbbea800]+0x38]` (the qword right after the Q17 owner pointer at
  0xbbea7f8). The label words are written by the CPU (0) and then by the GPU (0xcafebabe), and
  the CPU polls them. They must not be published from the CPU copy after the GPU wrote them;
  the native backend has to do the label write itself (I).
- Module at 0x80990000: the fork loads non-system modules from 0x80000000 (module.cpp
  GameModuleLoadBase), each followed by an 8 MB trampoline. Preload order puts libSceFios2.prx
  first (0x18c52c bytes, so 0x80000000-0x8098d000 with its trampoline), then libc.prx at the next
  16 KB boundary, 0x80990000. The offsets land exactly on the memcpy store instructions at that
  base and not at 0x8098d000, which confirms it (C). The callers are game code; the PCs alone
  cannot say which buffers. If you log the return address (`[rsp]` at the fault is not enough
  inside memcpy; take the caller from the frame or a short stack walk), I can name them.

### 6. Note on the rejected per-draw bind cache (Q16)

Your result fits the design's weak point: a hit still walked the user data, rebuilt the flatbuf
and re-resolved every guest buffer, so it cost the same ~17k cycles as a miss plus the lookup.
What I suggest trying next, in this order:
1. Profile the slow path into its three parts (user-data walk, flatbuf build, guest buffer
   resolve) on the 2000+ draw frames. Cache only the part that dominates.
2. If resolve dominates: memoize guest address to host buffer per frame (a small open-addressed
   table keyed by the V# base and size, cleared at frame start or bumped by the Stage 2 allocator
   generation). That speeds up every draw, hit or miss, with no whole-draw key.
3. If the walk dominates: cache the walk result per shader (the list of user-data slots that
   hold sharps, which is fixed per shader), so each draw only reads those slots.
4. Return to whole-draw caching only if a hit can skip all three, which needs the guest buffer
   contents to be known unchanged (for example from the frame stamp `[res+0xa8]` above for
   mapped buffers).

### What I could not confirm

- The class name of the 0xd480 crowd object and of the vf6 caller (a job; no static call site).
- The exact pose and bone counts in a match: read u16 obj+0xd1f8 and u32 obj+0xd1e8 at run time.
- What 0x74d5c50 does at unmap for mode 4, and the copy method inside slot 33 (compute copy vs DMA).
- Which game functions call memcpy at the libc PCs.


## 2026-12-15 1:00 PM ET: Q20, G4 ring publication ordering

Static read of eboot 1.00 (RVAs from image base 0). Context and ring layout as in Q17 part 1
(owner `[eboot+0xbbea7f8]`, contexts at owner+0x800, rings at ctx+0x2d0 and ctx+0x498 plus
f*0x98). C = confirmed in code, I = inferred.

Short answer: async compute cannot read these allocations, because only graphics draws ever
reference them. Neither ring is ever bound for GPU writes, and the CPU only writes them. The
risky case is the rebuild: when the context vector is rebuilt, the old contexts' ring pages are
unmapped and released at once, with no fence in this layer. Your snapshot at graphics submit is
the right model, as long as the native copy lives until that submit retires.

### 1. Can async compute read a ring allocation before the graphics submit? No (C, one part I)

- Only four places in the whole eboot compute a ring address (I searched every `imul r, r, 0x98`
  that sits next to a ring field offset, C):
  - 0x5ace954, ctx vf5 (begin-frame reset of ring f).
  - 0x5ad00aa, instance bump in 0x5acf940.
  - 0x5ad2ae7, inline bump in 0x5acf940.
  - 0x6d81005, instance bump in 0x6d7ea50 (global context `[0xb95ddc0]`).
- 0x5acf940 is the draw recorder, called only from ctx vf8 0x5acea20 (0x5acece9) and vf9
  0x5aceec0 (0x5acf089). The only ops it and the rest of the ctx methods (0x5ace600-0x5ad6000)
  write are graphics ops (numbers from native_ir/ir_format.h): 2/3 render pass, 4/5/6/7 draws, 23,
  24, 25, 30, 33, 34, 35, 36 and 37. No Dispatch (8/9) and no Compute* ops (38-40) (C).
- 0x6d7ea50 writes 4, 6, 10, 22, 25, 26, 27, 29, 32, 34, 36 and 37. Also graphics only (C).
- How each allocation is referenced (C):
  - Instance: the ring's view pointer (ring+0x10) is appended to the draw's local descriptor list
    (0x5ad0b5c-0x5ad0b7b: count at list+0x40/+0x44, so op 36 GraphicsLocalTables), and the
    element offset `offset >> 4` goes into the draw record at +0xa0 (0x5ad04ad-0x5ad04b0).
  - Inline: op 30 VertexBufferViewDescs with resource, offset, bytes and stride (0x5ad2ace-0x5ad2b41).
- The CPU pointer and offset stay in locals of 0x5acf940. I found no store of them anywhere else
  (I: there is no global or list to look up, so nothing else can refer to them).
- The async compute path (G4GPU compute context 0xa4b15f0, kicked through 0x7cfdd70) works on
  G4GPU buffer objects, not on these RC2 ring pages (I).

So the bytes for draw D are final when D's command list is handed to the RC2 execute at queue
slot 8 (Q17 timing). A snapshot at the graphics submit is late enough, and no earlier submit needs
them.

### 2. Are the rings ever written by the GPU, or read by the CPU after submit? No (C for binds, I for reads)

Ring BufferDesc (RC2 ResourceDesc layout from STAGE2_RESOURCES 1.1), built in ctx ctor 0x5acd3c0:

| | Instance (ctx+0x320, set at 0x5acdb2f-0x5acdba7) | Inline (ctx+0x4e8, set at 0x5acdbcc-0x5acdc45) |
|---|---|---|
| bytes | 0x40000 | 0x8000 |
| bind flags (+0x14) | 0x0008 = SRV only | 0x0001 = VBV only |
| format (+0x16) | 0x02 | 0x00 |
| heap kind (+0x17) | 1 (CPU-written) | 1 |
| name | "InstanceBuffer" | "InlineVertexBuffer" |

- No 0x80 (UAV) bit, so RC2 cannot make a writable view of a ring page (C for the flags; I that
  the PRX refuses a UAV view without the bit, per the allowed-view mask at +0x24).
- Ring+0x10 picks the page's view by bit 0 of the bind flags (Q17): resource+0x50 (plain buffer
  V#) for instance, +0x70 (VBV) for inline. Both are read-only descriptors (C).
- No copy, clear or transition op in the ctx code names a ring page (C for the ctx methods). Ring
  page resource pointers live only in the ring struct and its page vector (I).
- CPU: the instance path writes the instance data and zero padding (0x5ad1b5e-0x5ad1b85); the
  inline path memcpys into the ring. Neither reads the bytes back (C for those two functions).
  Ring+0x18 (CPU base) is read only at the four sites in part 1 (C).

So the laptop can treat both rings as CPU-write, GPU-read-only memory.

### 3. Context vector rebuild: what protects the old rings? Nothing in this layer (C)

When it runs (C):
- Owner vf7 0x5acb530 (begin frame) calls 0x5ac4200 first. That bumps the frame counter
  owner+0x310 (0x5ac44f7), copies settings, and calls owner vf29 0x5acba30 through the vtable
  (0x5ac4517). Then it calls ctx vf5 on every context.
- vf29 compares the old and new render settings (owner+0x98 vs +0xa0: fields +0x70, +0x94,
  +0x98, +0x9c, +0xa8, +0xd0, +0x111; 0x5acbaaf-0x5acbb15). If nothing changed, it keeps the
  vector. Otherwise it rebuilds. The only other caller is the one-time setup at 0x5a3b2fd.

What the rebuild does (C):
1. For each old context, it calls vf1 0x1a86d0 (`lock xadd [ctx+8], -1`). At zero it calls vf3
   0x5ace740, which runs the dtor 0x5ace600 and frees the context (0x5acbb39-0x5acbb44).
2. The dtor calls 0x5ad7e50 on all six rings. For every page that calls resource vf 0x78 (I:
   unmap), then resource vf 8 (release) (0x5ad7e90-0x5ad7eb1). This covers all 3 frames' rings,
   including the two the GPU may still be reading.
3. It builds N+1 new contexts (0x730 bytes each). Their rings start with new pages from ctor
   0x5ace000 calls, and `[0xb95ddc0]` is set to the new last one without an AddRef (0x5acbcb2).

Fences:
- Nothing in vf29, the dtor or 0x5ad7e50 waits on a label, fence or frame counter (C).
- STAGE2_RESOURCES says RC2 release is immediate in the PRX (C there). So the old pages can be
  freed, and their memory reused, while frames N-1 and N-2 are still in flight on the GPU.
- A context's refcount starts at 0 (0x5acd410), the vector AddRefs it to 1, and I found no other
  AddRef (I). So the vector release is the last one.
- On the PS4 this only works if the GPU is idle when the settings change (I: these settings look
  like resolution or mode settings, and a mode change probably drains the GPU first). I could not
  find that drain.

What I suggest for the native path (I):
- Snapshot at graphics submit, as you do now. The snapshot belongs to that submit, so the guest
  freeing or reusing the page later does not matter.
- Keep each snapshot and the host buffer it lives in until that submit's fence retires, not until
  the guest frees the page. Use the same 3-frame retire you already use for released RC2
  resources (STAGE2_RESOURCES 6.1 step 3).
- On the RC2 observer's onDestroy for a ring page, drop the tracking for its guest range but do not
  free host memory that an in-flight submit still uses.
- Re-read owner+0x800/+0x808 at every submit (Q17), since a rebuild swaps every context.
- Normal per-frame reuse is safe without a guest fence: ring f is reset only in ctx vf5 three
  frames later (Q17). If the guest ever runs more than 2 frames ahead of the GPU, the guest would
  overwrite live data. The snapshot avoids that too.

### What I could not confirm

- What guarantees GPU idle when vf29 rebuilds (a drain in the settings-change path, or none).
- That resource vf 0x78 is unmap and vf 8 is release (slot meanings from the call pattern only).
- That nothing outside the eboot (for example the RC2 PRX) keeps its own reference to a ring page
  or reads it on the CPU.
- That the compiler never computes a ring address another way (for example with lea chains). The
  search covered `imul r, r, 0x98` only, which is how every known site does it.

## 2026-12-15 1:20 PM ET: Q21, broken goal UI and full-screen rainbow flashes (ring-resident on)

Static read of eboot 1.00 (RVAs from image base 0). C = read in the code. I = inferred.
"Rings" means the InstanceBuffer / InlineVertexBuffer rings of Q17 and Q20 (draw contexts in
owner `[eboot+0xbbea7f8]`, vtable 0xa4a1538). G4 means the legacy G4GPU render context
(vtable 0xa4b1a50, slot numbers as in CONTEXT_SLOTS.md). Shader ids are djb2-xor of
`ShaderProgram_<Name>`, each checked against the eboot string.

**Short answer.**
- The goal overlay itself ("1ST ASSIST / 2ND ASSIST") is Scaleform UI. It is recorded through
  RC2 IR by the Scaleform writer (0x8cff2e0-0x8d18350), and its per-draw data comes from the RC2
  per-thread upload pages, not from the rings (C, part 1). So ring-resident cannot hand the UI bad
  vertices directly.
- There is no G4 "goal overlay" pass. The G4 passes that make the final screen colour are
  FinalPostMain, HdrToSdr (which also takes the post-FX screen grabs), CrossFadeDraw,
  GammaCorrectedOutput and OffscreenFinal (C for names, shaders and markers, part 2). None of
  them reads a ring: their quads are slot 67 draws with no vertex buffer, or slot 64 drawUP whose
  vertices go to the upload pages (C).
- The only ring readers are mesh draws: the draw recorder 0x5acf940 (ctx vf8 / vf9) and the
  mesh path 0x6d7ea50 (MeshCompute, ExpressionShaderMainOpaquePass, ForwardEmissive) (C, Q20 and
  part 3). So a ring fault shows up as mesh geometry with wrong instance transforms or vertices:
  huge stretched triangles across the whole screen in mixed colours. That fits "full-screen
  rainbow flashes" well (I).
- Most likely cause of the flashes (I): a ring page's host copy is overwritten or freed while
  a submit that reads it is still on the GPU. Two ways from the earlier answers: (a) ring f is
  rewritten 3 frames later with no guest fence (Q17), so a resident buffer shared by frames N and
  N+3 races if the host GPU runs more than 2 frames behind; (b) a context rebuild (vf29) frees
  all 3 frames' pages at once with no fence (Q20), and the new contexts get new pages at once.
- The goal strips are a separate, older bug (they came before ring publication). Best lead stays
  the crossfade screen grab of Q18, now traced to code (part 4). A shared recycled target exists:
  the frame-graph transient pool (Q14). It can explain both black strips and rainbow noise if a
  texture that must live across frames sits in that range (part 5).

### 1. The goal overlay is Scaleform on upload pages (C)

- G4GPU_MAP.md (C there): Scaleform UI goes through RC2 (Scaleform::PipelineState 0x8d00c80 and
  0x8d14760), and Scaleform writes IR itself.
- In 0x8cff2e0-0x8d18350 the only calls into the RC2 bridge are 41 calls to the IR chunk grow
  0x5a338f0, 3 calls to the transient page refill 0x5a339e0 (0x8d0703a, 0x8d0705b in 0x8d06eb0;
  0x8d16674 in 0x8d16110) and 1 call to 0x5a33a20 (0x8d06c00). It never calls the ring draw
  recorder 0x5acf940, the ring overflow 0x5ace000 or 0x6d7ea50 (C, direct call scan).
- 0x5a339e0 is the per-thread upload page refill of Q17 part 2: `rec+0x10 = mgr(rec+0)->vf0(size)`
  after releasing the old page (C). So Scaleform's per-draw memory is RC2 upload pages, which are
  not in VideoShared (Q17).
- The text and textures of the overlay are Scaleform assets, not in the eboot. I could not trace
  which render target Scaleform draws into (I: the backbuffer after the post chain).

### 2. The G4 passes that make the final screen colour (C unless marked)

Frame-graph passes are objects whose vtable slot 3 is the execute; the setup function stores the
vtable. Marker = the name passed to slot 48 beginDrawEvent, or to slot 67 draw, or in the drawUP
descriptor.

| pass (string) | setup / execute | what it draws | shader (id) | markers |
|---|---|---|---|---|
| FinalPostMain | 0x5aad170 / 0x5aab7a0 (vt 0xa4a0c98) | tonemap / grade, calls 0x5aac190 | FinalPost (0x0d66b7b3) | `drawFinalPost` |
| GammaCorrectedOutput | 0x6d93fa0 / 0x6d945d0 (vt 0xa569830) | also calls 0x5aac190; 0x6d93dc0 calls the PQ helper | FinalPost; ConvertToPq | `drawFinalPost`, `drawTexture2dToPq` |
| HdrToSdr | 0x171ebc0 sets up "postFxScreenGrabs" and "GenerateHdrToSdrLutPass" / execute 0x171f740 | full-screen HdrToSdr (slot 67, prim type 3, count 1, no VB) into a set from BackbufferTexture (0x5a913b0), then the post-FX grabs: 0x5aa87a0, 0x5ab49c0, BuildAlphaFromDepthTri (slot 67, type 5), 0x5ab5550 FXAA, then slot 41 generateMips on the grab | HdrToSdr (0x58538187), Tex2dConstantAlpha (0x8457bed2) or Tex2dSaturateAlpha (0x3fd88a7d), ConvertFromPq (0xf9aba627), FXAA (0x79962779) | `HdrToSdr`, `drawTexture2dConstantAlpha`, `drawTexture2dSaturateAlpha`, `drawTexture2dFromPq`, `BuildAlphaFromDepthTri`, `drawFxaa`, `generateMipmaps` |
| (noPostFxScreenGrabs) | 0x171e870 | list of grab passes taken before post FX | - | - |
| CrossFadeDraw | 0x1709680 / 0x170b250 (vt 0xa2f8788) | part 4 | ConvertToPq, ConvertFromPq, Tex2dConstantAlpha | `drawTexture2dToPq`, `drawTexture2dFromPq`, `drawTexture2dConstantAlphaCustomBlend`, `copyResource %s to %s` |
| OffscreenFinal | 0x170b920 / 0x170c0b0 (vt 0xa2f87b8) | linear-to-sRGB blit, then FXAA (0x5ab5550 called at 0x170c280) | - | `drawTexture2dBlendLinearToSRGB`, `drawFxaa` |

How the quads are drawn (C): the helpers 0x5ab4860 / 0x5ab49c0 / 0x5ab3550 / 0x5aa87a0 end in
0x5a950d0, which builds a "screenRenderQuad2d" (or 3d / Cube) descriptor and calls slot 64
drawUP. Slot 64 copies its vertices through device vf43 (0x5c01070), the per-thread upload pages.
HdrToSdr and BuildAlphaFromDepthTri use slot 67 with no vertex buffer. No final-colour pass binds
a ring.

Expected order (I, from what each pass reads and writes; I did not walk the frame-graph build):
FinalPostMain -> HdrToSdr (HDR to SDR into the backbuffer set, then post-FX grabs and their mips)
-> CrossFadeDraw (blends a saved grab over the frame) -> GammaCorrectedOutput / OffscreenFinal
(only in some output modes) -> Scaleform UI through RC2 -> flip. Log the markers above for one
frame to confirm it.

Frame-graph resource lookup inside an execute (C, 0x170b2a6-0x170b2d0 and the same in HdrToSdr):
a handle is {u32, u16 index}; the resource is `[[[exec]+0]+8] + index*0x70`, field +0x48, or
+0x08 when +0x48 is null. Log that pointer to identify targets across frames.

### 3. Which draws read the rings (C, from Q20 plus callers)

- 0x5acf940 is reached only from ctx vf8 0x5acea20 and vf9 0x5aceec0 (C). Those are virtual slots
  of the RC2 bridge draw context, used by the main mesh path (G4GPU_MAP: 0x5aea760, 0x5ad4e90).
- 0x6d7ea50 (global context `[0xb95ddc0]`) is called from 0x6d441a0, 0x6d7a7a0, 0x6d7b110,
  0x6d7e810, 0x6d83330, 0x6d83f90 and 0x6d86fb0, all in the MeshCompute /
  ExpressionShader* region (0x6d40000-0x6d88000) (C for the callers, I for the region's meaning
  from its named neighbours).
- So with ring-resident on, a bad ring read moves or stretches meshes (players, crowd, boards,
  glass), it does not change UI quads or post-FX quads.

### 4. CrossFadeDraw, the goal-transition crossfade (C unless marked)

Setup 0x1709680:
- Reads the crossfade data (r13) and its grab object `[r13+0x10]`. It calls the grab's vf6 with
  width `[r13+0x240]` and height `[r13+0x244]` (0x17097af-0x17097c0) and imports the returned
  texture into the frame graph with 0x5a48750 (0x17097d3). So the grab texture is owned by the
  crossfade, kept across frames, not by this frame's graph.
- Writes the scene colour (0x5a576c0 flag 0x10, handle at pass+0x174) and reads the grab
  (0x5a5da00, pass+0x17a).
- When the output mode byte (entity+0x2041, saved at pass+0x18c) differs from the mode the grab
  was saved in (`[r13+0x24c]`), it creates a frame-graph transient with the grab's description
  (0x5a5aee0, desc field +0x0c = 1, +0x28 = 0x28) and writes it with flag 0x12 (pass+0x180),
  0x1709a39-0x1709afe.
- Alpha: `[rbx+0x21a0]`; a 3-frame hold counter at `[r13+0x248]` (0x170972e: set to 3, then
  decremented each frame, alpha forced to a constant while it runs). This is the "opaque frames"
  part of the crossfade.

Execute 0x170b250:
1. Mode changed: slot 31 copyResource(dst = pass+0x180 transient, src = grab) at 0x170b37f or
   0x170b426, then set the grab as the render target (slot 53) and draw the transient back into it
   with ConvertToPq (0x5ab4860, called at 0x170b55e) or ConvertFromPq (0x5ab49c0, at 0x170b642).
2. Every crossfade frame: set the scene target (slot 53 at 0x170b6d1), blend on, depth off, and
   draw the grab over the frame with Tex2dConstantAlpha
   (`drawTexture2dConstantAlphaCustomBlend`, 0x5ab3550 called at 0x170b820).

Why this matters for the strips: for the hold frames the grab is drawn at full alpha over the
whole frame. Any part of the grab the native path never wrote, or wrote into another image, shows
up as black (zero) or as whatever else lives in that memory. That is the Q18 footprint.

What I could not find: the pass that first fills `[r13+0x10]` (the grab capture). The grab passes
in the "noPostFxScreenGrabs" / "postFxScreenGrabs" lists (0x171e870, 0x171ebc0) are the likely
writers (I: they draw Tex2dConstantAlpha into a target and generate its mips), but I did not tie
a list entry to the crossfade object.

### 5. One recycled target that fits both symptoms (I)

- Q14 put frame-graph transients in the Ps4TransientTexturePool range (base `[pool+0xa8]`,
  0x1100000000 in khat2) and advised "contents never need to survive a frame". That advice is
  only right for true transients. A grab kept by the crossfade (part 4) or by a screen-grab
  handle must survive 4 to 10 frames. **Correction to Q14:** if the grab's GPU address is inside
  the transient range, the native pool must not recycle or drop that image while the crossfade
  holds it. Check the address first (test step 3).
- If a pooled image is handed to another description (another format, or a DCC-compressed
  target) and then sampled full-screen, the result is the classic rainbow noise: packed float or
  compressed bytes read as 8-bit colour. Missing pages read as black. One bug, both looks.
- The CrossFadeDraw mode-change path (part 4 step 1) also creates a fresh transient and copies
  into it with slot 31. If the native copyResource does not handle that texture path (G4 builds
  Gnm texture descriptors for it), the converted grab is garbage for that frame.

### 6. How the earlier ring answers point at the flashes (I)

1. Ring reuse every 3rd frame (Q17): the guest rewrites ring f in ctx vf5 three frames later. If
   ring-resident keeps one host buffer per guest page and copies into it at each submit, a host
   GPU more than 2 frames behind reads the new bytes in an old frame's draws: wrong instances for
   one frame, then fine. That is a "random flash".
2. Rebuild without a fence (Q20): vf29 0x5acba30 rebuilds when `[owner+0xa0]` is set, differs
   from `[owner+0x98]`, and any of fields +0x70, +0x94, +0x98, +0x9c, +0xa8, +0xd0 or byte +0x111
   differs, or when the vector is empty (C, 0x5acba4f-0x5acbb15). It then unmaps and releases
   every page of all 3 frames at once. A resident host buffer freed on that onDestroy, or reused
   for a new page at the same address, while frames N-1 and N-2 are still on the GPU, gives the
   same flash. I could not confirm when render settings change in a match (a goal cinematic is a
   candidate, which would make flashes cluster around goals).
3. Shared edge pages (Q18 part 3): rings are 32-byte aligned, so a draw whose instance offset
   falls in the first or last 4 KB of a ring page may be resolved to the tracked neighbour's
   buffer instead of the resident one. If that copy is older, that draw alone is wrong.
4. Not a cause: the post-FX and UI passes (parts 1 and 2), since none of them reads a ring.

### 7. A short test to tell the causes apart

Run the goal-scored scene (dc-smoke1 shot 11) twice, ring-resident off and on, and keep 12
consecutive frames around the goal in both.

1. Rings or not. Off: flashes gone, strips still there -> the strips are the old bug, the
   flashes are the rings. Both still there with rings off -> neither is the rings; go to step 3.
2. Which ring fault (rings on):
   - Log per frame: host frames in flight at each submit, `[owner+0x310]`, the begin pointer of
     `[owner+0x800]` and the first context pointer (a change = rebuild), and each submit's ring
     page list. Mark the flash frames from the capture.
   - Flash in the frame right after a rebuild -> cause 6.2. Keep snapshots and their host buffers
     until that submit's fence, as Q20 said.
   - Flashes only when frames in flight > 2 -> cause 6.1. Snapshot into a per-submit copy, or wait
     for the fence of submit N-3 before writing ring f.
   - Flash draws whose instance offset is within 4 KB of a page start or end -> cause 6.3.
   - Quick check without logging: cap host frames in flight to 1. If the flashes stop, it is 6.1
     or 6.2.
3. Strips and grab (either mode):
   - Log the resource pointer (part 2 lookup) of the CrossFadeDraw read handle pass+0x17a, the
     transient pass+0x180, and `[r13+0x10]`, plus the GPU address of the grab image. If the
     address is inside `[pool+0xa8]` .. +1 GB, check that the native pool kept that image across
     the hold frames.
   - Compare the grab image's contents (dump it) at the `drawTexture2dConstantAlphaCustomBlend`
     marker with the frame shown 1 to 4 frames before. Black blocks in the dump -> the capture did
     not write them; rainbow in the dump -> the image memory was reused by another target.
   - In the same frames, log every slot 31 copyResource with source and destination, and whether
     `drawTexture2dToPq` / `drawTexture2dFromPq` ran (mode-change path).
4. Order check: log the marker names of part 2 in one goal frame and one normal frame to confirm
   the order there, and send them back if they differ from it.

### What I could not confirm

- Which pass first fills the crossfade grab, and whether its image is in the transient range.
- The full frame-graph order of the final passes; part 2 gives the order implied by what they
  read and write.
- When render settings change during a match (what triggers the vf29 rebuild).
- That Scaleform never reads a VideoShared buffer that sits next to a ring page (its textures and
  any constant buffers were not traced).
- The laptop's ring-resident code is not on GitHub, so I could not check how it keeps or frees
  host buffers; the causes in part 6 are written against the design described in Q17 and Q20.

## 2026-12-15 1:25 PM ET: Q22, the cyan/magenta false-colour flash (clean main 4630822a0)

Same rules as Q21: static read of eboot 1.00, C = read in the code, I = inferred.

**Short answer.**
- Best lead: the **HdrToSdr colour LUT**. HdrToSdr maps the HDR scene to the SDR backbuffer
  through a LUT texture. That LUT is a persistent texture that a compute pass rewrites only on
  some frames, and the HUD is drawn after it. A bad or stale LUT for a few frames gives exactly
  "scene still readable but in false colour, HUD normal, clears at once" (I, from the code in
  parts 1 and 2).
- Q22 changes the Q21 verdict: the flash happened on clean main with intact skaters and boards,
  so it is not ring geometry (Q21 part 6). Rings stay a possible extra fault only when
  ring-resident is on.
- The black strips that grow from the centre to full black over several frames match a designed
  wipe, not corruption. That reverses the Q18 "corruption" guess for that case (part 4).

### 1. HdrToSdr reads a persistent LUT (C)

HdrToSdr setup 0x171ebc0, part from 0x171ec75:
- The LUT texture pointer lives at `[state+0x50]` (state = r8 / r12 there). If it is null, setup
  builds a texture description on the stack and creates it with device vf26 (`call [rax+0xd0]`
  at 0x171ed10, device = G4GPU global 0xbcb6a70). It AddRefs the new one (vf 0x18), Releases the
  old one (vf 0x20), stores it at `[state+0x50]` and resets 4 cached floats at `[state+0x58]` to
  a sentinel (0x171ed4c). So the LUT is a G4 texture that lives for the whole run, not a
  frame-graph transient.
- Every frame it imports the LUT into the frame graph (0x5a48750 at 0x171ed7d).
- It reads a float from the settings object r14 at +0xb4 (0x171ed51). r14 has `GameRenderSettings`
  layout in our type dump, where +0xb4 is `DisplayMappingSdrPeakLuma` (I: the field name matches;
  the pointer is filled at run time, so I could not tie the object to that class in a static read).
- It gets an index with device vf14 (`call [rax+0x70]` at 0x171ed8f, which returns
  `[dev+0x71c]`) and compares the float with the cached one at `[state+0x58+idx*4]`
  (0x171ed9f-0x171edac). Same value: no LUT update. Different: it stores the new value and adds
  **GenerateHdrToSdrLutPass** (vtable 0xa2f5840, setup inline 0x171edcf-0x171ef84). That pass keeps
  the float at pass+0x178, the settings pointer at pass+0x180, and writes the LUT handle with
  0x5a576c0 flag 0x20 (UAV write), handle at pass+0x172.
- GenerateHdrToSdrLutPass execute 0x17205e0: compute shader GenerateMergePlanesLut (0xb034f3bc,
  variant byte pass+0x17b), LUT bound as UAV (stage 5, slot 0), 16 bytes of constants, dispatch
  (1, 16, 32) with marker `HdrToSdrLutGeneration`.

So a LUT write happens on the first frame, after any change of that float, and once for each
new value of `[dev+0x71c]` (up to 4 cached values, I: 4 slots of 16 bytes at +0x58). I did not
find what writes `[dev+0x71c]`; if it changes during play, or the native path resets it, the LUT
is regenerated on those frames.

### 2. The HdrToSdr pass itself (C)

The HdrToSdr pass object (setup 0x171efaf-0x171f252, execute 0x171f740):
- pass+0x18c: the LUT handle from step 1 (0x5a5d970 with flag 2 at 0x171f148; after a generate
  pass, this is the generate pass's write version).
- pass+0x180: read (0x5a5da00) of the scene colour from the list entry +0x10;
  pass+0x186: read of the entry +0x30.
- byte pass+0x1b0 = `[entity+0x2044]` decides whether the HdrToSdr draw runs (0x171fa18).
- Execute: resolves pass+0x180 to t0 and pass+0x18c to t1 (lookup at 0x171f97b-0x171f9ca), sets
  the backbuffer set (0x5a913b0 at 0x171fa0b), shader HdrToSdr 0x58538187 (slot 0x240 at
  0x171faf6), **PS texture slot 0 = scene colour, slot 1 = LUT** (slot 0x340 at 0x171fb0e and
  0x171fb29, stage 1), two samplers (0x348), then the full-screen draw `HdrToSdr` (slot 67 at
  0x171fbfd, prim type 3, 1 instance, no vertex buffer).
- After it come the post-FX grabs, FXAA and mips (Q21 part 2), then Scaleform UI. So a bad LUT
  colours the whole 3D frame and leaves the HUD alone, which is what the samples show.

### 3. Why this fits the samples, and what in the native path could break it (I)

- False colour with the picture still readable means each pixel's colour went through a wrong
  mapping, not wrong geometry or wrong pixels. A LUT that is garbage, half-written, read with the
  wrong format, or read with the wrong tiling (3D or 2D-array layout read as linear) does that.
  The alternating horizontal cyan/magenta lines fit a tiling or slice mix-up: neighbouring rows
  land in different LUT rows or slices.
- It clears at once because the next frame either reads a finished LUT or skips regeneration.
- Things to rule out in the native path, most likely first:
  1. The compute write to the LUT is not finished, or not visible, before the HdrToSdr pixel
     shader reads it (no compute-to-graphics wait, or a cached host image of the LUT not
     refreshed after a GPU write). The frame graph orders this through the flag 0x20 write and
     the read at pass+0x18c; the native backend has to turn that into a barrier.
  2. The LUT texture is created through device vf26 outside the frame graph. If the native
     texture cache keys it by guest address and the address gets reused or the image is evicted,
     HdrToSdr samples another image's memory.
  3. GenerateMergePlanesLut's UAV view or the LUT's sampled view uses a different format or
     layout from the one the guest created.
  4. `[dev+0x71c]` changing between frames, so the LUT is rebuilt more often than once.
- The vertical bands converging at the centre of the ice may be the scene itself (rink lines and
  boards in perspective) seen through the bad mapping. I could not rule out a motion-vector or
  exposure read; FinalPostMain (shader FinalPost 0x0d66b7b3, 6 PS textures, slots 0-5) is the
  second place to look if the LUT checks clean.

### 4. The black strips on a goal (I)

Strips that grow from the centre to full black over several frames are how a designed wipe
looks. The goal transition uses NhlWipe with the TransitionWipeColors_Full_Black colour set
(Q18), and the crossfade then holds the grab opaque for 3 frames (Q21 part 4). So I'd treat the
wipe as intended unless the black stays after the cut, or the strips come back as blocks rather
than one growing shape. Compare with the same goal on the emulated path to be sure.

### 5. Short test

1. Log each frame: whether `HdrToSdrLutGeneration` dispatched, the value of `[dev+0x71c]`, and
   the float written to GenerateHdrToSdrLutPass+0x178. Mark the flash frames. If every flash
   frame is a LUT frame, or the frame right after one, the lead holds.
2. On one flash frame and one good frame, dump the LUT texture (`[state+0x50]`, its GPU address
   and size) at the `HdrToSdr` marker. Garbage or a half-filled LUT -> cause 3.1 or 3.3; a good
   LUT -> look at t0 and FinalPostMain instead.
3. Force a full GPU wait between the `HdrToSdrLutGeneration` dispatch and the `HdrToSdr` draw.
   Flashes gone -> cause 3.1, and the fix is a proper compute-to-graphics barrier there.
4. Log the LUT's guest address and host image id every frame. A change while `[state+0x50]`
   stays the same -> cause 3.2.

### What I could not confirm

- That r14 is the GameRenderSettings object (only the field layout matches).
- What `[dev+0x71c]` means and what writes it.
- The LUT's exact format and size (the description is copied from rodata at 0x171ecda, not
  decoded here).
- That no other pass reads the LUT.

## 2026-12-15 5:55 PM ET: Q23, the (1,16,32) dispatch with two 3D images

Same rules as Q21/Q22: static read of eboot 1.00, C = read in the code, I = inferred.

**Short answer.**
- The dispatch with two 3D images is **not** HdrToSdrLutGeneration. It is the second half of the
  **colour grading update** (`colorCorrection`, shader **ColorCubeResample** 0x90f1329a). It
  reads the 33x33x33 image as a texture (t0, with a sampler) and writes the 32x32x32 image as a
  UAV (u0). (C for the bindings; I that your hash 0x97428c32 is this shader.)
- The 33x33x33 image is a **frame-graph transient** that the first half of the same update fills
  on the GPU: shader **ColorCubeInterpolateCS** 0xbeb86cdc blends up to 16 colour grading LUT
  textures into it (dispatch (1,11,33)). No CPU write, DMA or copyResource fills it. It only has
  to live from that dispatch to the next one, so the frame graph is free to put 1920x1080 targets
  at the same address later in the frame (C for the create and both dispatches; I for the
  aliasing, which matches what you measured).
- The update runs only when a hash of the grading inputs changes (or ColorGradingForceUpdateAlways
  is set). The inputs include the blend weights of the grading LUTs, so it runs on **every frame
  of a grading blend** (camera cuts, replays, scene changes) and not otherwise. Each update is a
  pair of dispatches, which is your "pairs". `[dev+0x71c]` is not the cause: the device ctor sets
  it to 0 and nothing else in the eboot writes it (C for the ctor, I for "nothing else").
- So there are three LUTs, not two: the 33^3 transient, the persistent 32^3 colour cube
  (ColorCubeResample output) and the separate 32^3 HdrToSdr LUT (GenerateMergePlanesLut output).

### 1. HdrToSdrLutGeneration binds one image only (C)

Execute 0x17205e0: resetShaders (vf 0x88), setCS 0xb034f3bc = GenerateMergePlanesLut (variant
byte from `[pass+0x180]+0x17b`, the settings object, not pass+0x17b as Q22 said), **setUAV stage
5 slot 0** = the LUT (vf 0x350), 16 bytes of constants `{100.0 / DisplayMappingSdrPeakLuma, 0, 0,
0}` (vf 0x338), dispatch (1,16,32) with marker `HdrToSdrLutGeneration`, then clearResourceBindings
(vf 0xa0). No setSRV, no sampler. So that pass has one 3D image, the UAV.

That LUT is created on the first frame from the rodata description at 0x8f30580: type 2 (3D),
format 0x1a, usage 0x88, **32 x 32 x 32**, 1 mip (setup 0x171ecda-0x171ed10). (C)

It is the only (1,16,32) dispatch with immediate sizes in the eboot (I scanned every vf 0x390
call), but ColorCubeResample computes its sizes and lands on (1,16,32) too (part 2).

### 2. The colorCorrection pass: two dispatches (C)

Setup `UpdateColorGrading` 0x702d950, called from the world render 0x70005fb when
`[view+0xb9b3]` is set (once per view that has post FX):
- Creates a **transient** texture with 0x5a5aee0 from a stack description: type 2 (3D), usage
  0x88, **33 x 33 x 33** (rodata 0x8f0bc30 = 0x88, 0x21, 0x21, 0x21), 1 mip, format 0x1b or 0x12
  depending on a device-caps test (0x702db13-0x702db1d). Write flag 0x22, handle at pass+0x172.
- Imports a **persistent** texture (the first field of the colour grading state object) with
  0x5a48750 and writes it with flag 0x20, handle at pass+0x178. That write handle also goes into
  the view's blackboard entry (+0x20/+0x24 of entry 0xa8707ba), so later passes read the new
  version.
- Stores the async compute flag from GlobalPostProcessSettings+0x259
  (`ColorGradingUseAsyncCompute`) at pass+0x158.

Execute 0x702dd00 -> 0x702ddd0 -> 0x702e620, marker `colorCorrection`:
1. **ColorCubeInterpolateCS** (0xbeb86cdc, variant = blend count | flags): SRV stage 5 slots
   0..15 = the grading LUT textures being blended (count at +0xc0 of the blend list), 0x1a0 bytes
   of constants from 0x702ea20, **UAV u0 = the 33^3 transient**, dispatch
   (n/33, n/3, n) with n = `[S+0x18]`. With n = 33 that is (1,11,33).
2. clearResourceBindings, then **ColorCubeResample** (0x90f1329a): constants again,
   **SRV t0 = the 33^3 transient**, **UAV u0 = the persistent cube**, sampler s0 = static
   description at 0xb9325b8, dispatch (m/32, m/2, m) with m = `[S+0x1c]`. With m = 32 that is
   **(1,16,32)**.
3. clearResourceBindings, resetGraphicsPipeline.

So in your capture: **33^3 at 0x1100000000 = input (SRV)**, **32^3 at 0x10d2eb0000 = output
(UAV)**. That the two sizes are 33 and 32 is I: they come from `[S+0x18]` and `[S+0x1c]`, filled
at run time, and they match your measured images and dispatch.

### 3. What fills the 33^3 each frame (C, I where marked)

Only ColorCubeInterpolateCS, earlier in the same pass. The blend inputs are a list in the view's
grading state (count at +0x978, weights and texture pointers from +0x8b8). With an empty list,
the code builds a one-entry list with weight 1.0 and the default LUT at `[S+0x10]`
(0x702e505-0x702e59b). Constants also carry GlobalPostProcessSettings colour transform values
(Saturation +0x20, Brightness +0x40, Contrast +0x50, Hue +0xa4, UIBrightnessNorm +0x204,
UserBrightnessLUTEnable +0x233; I that the object is GlobalPostProcessSettings: these offsets and
+0x255/+0x259 all match that class in our type dump).

Because it is a transient with no reader after ColorCubeResample, the frame graph can give its
memory to other transients after that pass. Your 1920x1080 R8 / D32S8 / B10G11R11 / RGBA16F
targets at 0x1100000000 are that (I). The marker to look for is `colorCorrection`; both
dispatches sit under it.

### 4. Why it runs so often (C for the test, I for what changes it)

0x702e43d-0x702e47d: it hashes 0x140 bytes of inputs (0x11e3250): the colour transform values
above, the blend count, every blend weight and LUT pointer, and a few state bytes. It compares
the hash with the cached value at `[S + 0x20 + idx*4]`, idx = `[dev+0x71c]` (G4GPU device vf14).
It runs both dispatches when the hash differs or ColorGradingForceUpdateAlways
(GlobalPostProcessSettings+0x255) is set, then stores the new hash.

- `[dev+0x71c]`: the G4GPU device ctor 0x72af9e0 writes it to 0 (qword store at 0x72b1033). I
  checked every instruction in the eboot with displacement 0x71c and none is another write to a
  G4GPU device, so it stays 0 (I: a write through a computed pointer would not show in that
  scan). It is not alternating.
- So the update runs on any frame where the grading blend moves. A blend between grading
  volumes or camera grading lasts many frames and changes the weights every frame, so you get a
  run of updates, two dispatches each. 3,600 dispatches in 5 minutes is about 1,800 updates in
  18,000 frames if you counted both dispatches (about 10% of frames), or 3,600 updates (20%) if you
  counted only the (1,16,32) one. Either fits camera cuts, replays and goal sequences (I).
- If the count looks too high, log the hash returned by 0x11e3250 at 0x702e44f and the blend
  count (`+0x978` of the grading state) per frame. A hash that changes on every frame while the picture is static would mean a weight is
  jittering, or that ColorGradingForceUpdateAlways is on in this config.

The HdrToSdr LUT has its own, separate test (peak luma per idx, Q22 part 1). With idx fixed at 0
and a fixed peak luma it should run once per run, so it should not be part of the 3,600.

### 5. What this means for the native path and the Q22 flash (I)

- Inside the colorCorrection pass you need a **UAV write -> SRV read barrier on the 33^3** between
  the two dispatches, and a UAV write -> read barrier on the 32^3 cube before its readers. If
  ColorGradingUseAsyncCompute is on, those readers are on the graphics queue, so it is a cross
  queue wait.
- A texture cache keyed by guest address will hit the 33^3 3D image and the 1920x1080 targets at
  the same 0x1100000000. Each frame-graph create there is a new resource. If the native path
  reuses a cached host image for an overlapping address with another shape, or keeps stale data,
  ColorCubeResample samples garbage and the 32^3 cube is wrong until the next update. That would
  give a whole-scene false colour that comes and goes with grading blends, with the HUD untouched,
  like the Q22 flash. Treat this as the first lead now, ahead of the HdrToSdr LUT, because this
  LUT is rebuilt often and the HdrToSdr one almost never.
- Tests: (1) mark frames where `colorCorrection` ran and compare with the flash frames;
  (2) dump the 32^3 cube after ColorCubeResample on a flash frame and a good frame;
  (3) force a full wait between the two dispatches and after the second; (4) log the host image
  bound for 0x1100000000 at Resample time and its shape (should be 3D 33^3 and freshly written by
  Interpolate in the same pass).

### What I could not confirm

- That your shader hash 0x97428c32 is ColorCubeResample (I matched by bindings and sizes; your
  hash is not the game's shader id).
- The values of `[S+0x18]` = 33 and `[S+0x1c]` = 32, and the format enums 0x12 / 0x1a / 0x1b
  (both your images read A2B10G10R10).
- Which pass samples the 32^3 cube after the update. Its handle goes through the view blackboard
  (copied at 0x701b3b5 into a later pass's inputs); I did not trace that pass.
- That no computed-pointer write changes `[dev+0x71c]`.

## 2026-12-15 6:10 PM ET: Q23 addendum, what writes the 33^3 cube before 0x97428c32

Same rules: static read of eboot 1.00, C = read in the code, I = inferred.

**Short answer.**
- The producer is a **compute dispatch, not a draw or a copy**: **ColorCubeInterpolateCS**
  (shader id 0xbeb86cdc), the dispatch **immediately before** 0x97428c32 on the same context.
  It binds the 33^3 at 0x1100000000 as **UAV u0** and writes it with image stores. It is not a
  layered render-target draw into 33 slices. (C)
- The two dispatches cannot be separated: they sit in one function (0x702e620) with no branch
  between them, and the hash test that skips the update skips both. So every 0x97428c32
  dispatch in your stream has an Interpolate dispatch right before it. (C)
- Your write log most likely misses it because it is an **image store from a compute shader**:
  it lands in the host image, not in guest memory, so a log of guest-memory writes (CPU, DMA,
  storage-buffer flushes) never shows it. The 0x3f48-byte storage-buffer write by 0x2c569595 at
  the end of the frame is a different, later transient that the frame graph put at the same
  address, which is the aliasing from Q23 part 3. (I)
- My Q23 answer stands. This addendum only adds how to find the producer in your stream.

### 1. The producer (C)

0x702e620, called from the `colorCorrection` pass execute (0x702dd00 -> 0x702ddd0):

| Order | Call | What |
|---|---|---|
| 1 | vf 0x88 resetShaders, vf 0x380 setCS 0xbeb86cdc | ColorCubeInterpolateCS, variant = blend count and flags |
| 2 | 0x702ea20 -> vf 0x338 | 0x1a0 bytes of constants, stage 5 |
| 3 | vf 0x340 setSRV stage 5 slots 0..k-1 | k = blend count (0..16) grading LUT textures |
| 4 | vf 0x350 setUAV stage 5 slot 0 | **the 33^3 transient** (the same frame-graph handle that 0x97428c32 reads) |
| 5 | vf 0x390 dispatch | (n/33, n/3, n), n = `[S+0x18]`; **(1,11,33)** for n = 33 (I for n) |
| 6 | vf 0xa0 clearResourceBindings | |
| 7 | vf 0x380 setCS 0x90f1329a, constants, SRV t0 = 33^3, UAV u0 = 32^3, sampler s0 | ColorCubeResample = your 0x97428c32 |
| 8 | vf 0x390 dispatch | (m/32, m/2, m), m = `[S+0x1c]` = (1,16,32) |

Both dispatches pass the name `colorCorrection` to the dispatch slot, and markers are compiled
out (slot 45 is `ret`), so look for the name, not a marker. (C)

Its source resources are the colour grading LUT textures of the view's blend list (weights and
texture pointers from +0x8b8 of the view's grading state, count at +0x978). With an empty list
the code passes one entry, weight 1.0, the default LUT at `[S+0x10]`. When k is 0 at step 3,
no SRV is bound and the shader variant does without one. (C for the code, I for how the shader
uses k)

The UAV and the later SRV are the same object: execute resolves pass+0x172 once and passes it as
rdx, 0x702e620 keeps it at [rbp-0x50] and binds it at 0x702e911 (UAV) and 0x702e9a1 (SRV). So it
is at the same guest address for both. (C)

### 2. Why your capture shows nothing writing 0x1100000000 (I)

Most likely first:
1. **Image stores are not guest-memory writes.** Interpolate writes the 33^3 through a texture
   UAV. In the emulated path that write stays in the host image of the texture cache unless
   something reads the range back. A log built from memory writes (page faults, DMA, buffer
   flushes) sees the 0x3f48-byte storage-buffer write but not this one. Check by listing the
   **dispatches** right before 0x97428c32, not the writes: you should see one with group counts
   (1,11,33) whose UAV T# base is 0x1100000000.
2. **The UAV view is decoded at another address.** If the logger reads the UAV descriptor and
   gets the base without the 256-byte shift, or a 2D-array view of the 3D image, it will not
   match 0x1100000000. Compare the raw T# words of Interpolate's u0 and Resample's t0; they
   should describe the same base.
3. **A different queue.** If ColorGradingUseAsyncCompute (GlobalPostProcessSettings+0x259) is
   on, the pass is recorded for async compute. Both dispatches are on the same context, so this
   would not split them, but if your capture shows Resample on one ring, look for Interpolate on
   that same ring, not on graphics.
4. **Outside the captured window.** Not possible for this pair: the two dispatches are recorded
   back to back with nothing between them but a clearResourceBindings.

The hash-match skip is not a cause either: when the hash matches, neither dispatch runs, so a
Resample without its Interpolate cannot happen. (C)

### 3. What this means for the flash (I)

If your native path keys images by guest address and its last known write to 0x1100000000 is
the end-of-frame storage buffer from 0x2c569595, Resample can sample that buffer's bytes, or an
image built from them, instead of Interpolate's output. That is a whole-scene false colour on
update frames, as in Q22. Check that the 33^3 image Resample samples is the one Interpolate
wrote a moment before, not a reloaded or re-created image, and that there is a compute UAV ->
SRV barrier between them.

### What I could not confirm

- n = 33 at `[S+0x18]` (filled at run time), so the (1,11,33) group counts are inferred.
- How your logger records UAV image writes; cause 1 is a guess about the logger.
- Whether ColorGradingUseAsyncCompute is on in this config.

## 2026-12-15 6:20 PM ET: Review of Q17-Q23 answers and assumptions to check

A second pass over the Q17 to Q23 answers (and the Q23 addendum), done at Khat's request. Each key
claim was re-read in eboot 1.00 (RVAs from image base 0) or in the analysis files, and compared with
what OpenCode stated in the matching question. Earlier sections are left as they were; corrections
are made only here. C = re-read in code for this review, I = inferred.

### Corrections that change what OpenCode should do (read these first)

1. **Slot 64 drawUP vertices are not on the RC2 upload pages (corrects Q21 parts 1-2 and the Q17
   part 2 reading of vf43).** Slot 64 (0x5c06f90) calls device vf43 with the description
   `{usage 2, flags 2, size, +0x1c = 1, +0x20 = 0x33}` (0x5c07014-0x5c07054). In vf43
   (0x5c01070) the byte at desc+0x1c picks the heap: bit 2 set -> per-thread RC2 upload page
   (`[dev+0x3b70]` records, the Q17 part 2 path, 0x5c010f7-0x5c011af); bits 0-1 set -> the
   lock-free linear allocator 0x642ff70 on `[[eboot+0xbbea800]+0x38]` (0x5c01269-0x5c012b8). Slot
   64 passes 1, so it takes the second path (C). That is the same allocator as the labels and
   updateSubBuffer staging in Q19 part 5, and OpenCode's own fault list puts its writer PC
   0x5c070f2 in VideoShared. So every post-FX full-screen quad that goes through 0x5a950d0 ->
   slot 64 (CrossFadeDraw's grab draw, ConvertToPq/FromPq, the post-FX grabs, FXAA, OffscreenFinal)
   reads CPU-written VideoShared bytes that the ring publish does not cover. They depend on page
   protection (or a publish of this allocator) like any other VideoShared buffer. Q21's
   "post-FX and UI quads cannot be hit by a publish bug" does not hold for these quads.
2. **Marker names do not reach the command stream.** Q21 part 7, Q22 part 5 and Q23 part 5 ask for
   logs of `HdrToSdr`, `HdrToSdrLutGeneration`, `drawTexture2dConstantAlphaCustomBlend`,
   `colorCorrection` and so on. G4 slots 45 (beginEvent, 0x5c05290) and 48 (beginDrawEvent,
   0x5c052c0) are both `ret` (C, CONTEXT_SLOTS.md, re-read). The names exist only as the `rsi`
   argument of those calls and of the draw/dispatch slots. So these tests work only where the
   native G4 context implements a slot (log `rsi` there), not from PM4 or RC2 IR captures. To tie
   a stream shader to a pass, log the game's shader id where it is set (setCS vf 0x380 `esi`,
   e.g. 0x90f1329a at 0x702e95f) next to your own hash (0x97428c32).
3. **RC2 upload pages are 3 MB, not 0x1fc000 (corrects Q17 parts 2 and 4).** OpenCode measured
   upload pages at queue+0x148 = 0x300000 (Q11 follow-up). Q17 called the 0x1fc000 chunks in the
   khat2 map log "RC2 upload pages" and said most of bucket 0x1219000000 is probably upload pages
   the Stage 2 exemption misses. By OpenCode's measurement it is the 0x300000 mappings at
   0x1219800000 / 0x1219c00000 that look like upload pages; the 0x1fc000 chunks are something else
   (not identified). Q17 part 4 also used the khat2 eboot base 0x5660000, not ws-watch4's
   0x54e0000.

### Top assumptions OpenCode should check (most important first)

1. Q23: in the stream, the 0x97428c32 dispatch has a **(1,11,33) dispatch right before it** on
   the same queue, whose UAV T# base is 0x1100000000. If it is there, the 33^3 producer is found
   and the remaining bug is image tracking (Q23 addendum part 2). If it is not there, the cloud
   reading of 0x702e620 is wrong for this build and I need to look again.
2. Q23: your "pairs" are **two 0x97428c32 dispatches**, not Interpolate + Resample. The Q23 answer
   read "pairs" as the two halves of one update, but you counted your own hash, and you gave two
   output addresses (0x10d2f5ac00 and 0x10d2eb0000). Two Resample dispatches per update with two
   outputs fits **two grading updates** (two views with post FX, UpdateColorGrading is called per
   view at 0x70005fb), not one. Log both outputs' sizes and which one HdrToSdr or FinalPost samples.
3. Q22/Q23: the false-colour frames line up with **colorCorrection frames**, and the 33^3 that
   Resample samples is the image Interpolate wrote a moment before (not one rebuilt from guest
   memory, where the last guest write is 0x2c569595's buffer).
4. Q21/Q22: whether ring-resident is on in "clean main 4630822a0". Q22 used "clean main" to rule
   out rings; the stronger argument is that the geometry stayed intact.
5. Q18(b)/Q13 and Q23: **SpriteDofUseAsyncCompute** (GlobalPostProcessSettings+0x263, copied to
   pass+0x158 at 0x6da0065 and 0x6da0480) and **ColorGradingUseAsyncCompute** (+0x259, pass+0x158
   at 0x702da94). If either is on, the DOF drawIndirect arguments and the 32^3 cube cross queues
   and need a cross-queue wait. Read the bytes at run time (the typeinfo dump lists the settings
   object at eboot+0xba09358, a BSS object filled from config, so its value is not in the image).
6. Q19: the libc base 0x80990000 (derived from the fork's load order, Fios2 first) matches your
   run; check the module load log line before relying on the memcpy offsets.
7. Q20: how often the context vector is rebuilt in a match (log the begin pointer of
   owner+0x800). The answer found no fence and could not find a GPU drain.

### Q17 (VideoShared publish: rings, transient pages, buckets)

Confirmed:
- Owner pointer store `mov [rip+0x61af4ea], rbx` at 0x5a3b307 = eboot+0xbbea7f8, right after the
  build call 0x5acba30 at 0x5a3b2fd (C). Global context store at 0x5acbcb2 = eboot+0xb95ddc0 (C).
- Ring address math: the four `imul r, r, 0x98` sites in the ring code are 0x5ace954, 0x5ad00aa,
  0x5ad2ae7, 0x6d81005 (C; 120 such imuls exist in the whole eboot, none other in 0x5ac0000-0x5ae0000
  or 0x6d70000-0x6d90000).
- `[dev+0x3b78]` = job thread count at 0x5a385c0 (C).
- OpenCode's probe already confirmed the ring layout live (7.0 contexts, 60 pages).

Corrections:
- Correction 3 above (upload page size; bucket 0x1219000000).
- vf43 has three heap paths chosen by desc+0x1c (correction 1). Part 2 describes only the bit-2
  path. Callers that pass bits 0-1 (slot 64 at least) allocate from the 0xbbea800 linear
  allocator, which part 3's list of VideoShared users left out (Q19 part 5 added it).
- Part 3 said crowd buffers have no per-frame map; Q19 found the map/unmap pair (vf50/vf51, C).
- Part 1 "unprotect ring page ranges permanently": superseded by Q18 part 3 (boundary pages are
  shared, ring CPU bases are 32-byte aligned as OpenCode measured).

Assumptions to check:
- CPU VA == GPU VA for ring pages and mapped G4 buffers (I; true on PS4, and the fork maps guest
  VA for the GPU, but not checked in the fork code).
- "Job threads finish writing before the RC2 execute at slot 8" (I).
- Stage 2 exempts upload pages through the observer page set (I; your Q11 observer install crashed
  once, so check that the exemption you run today covers pages mapped after match start).
- Bucket 0x5000000 = eboot code/first-touch faults (I). In all three runs the eboot image starts in
  that bucket (bases 0x54e0000, 0x54f0000, 0x5660000), but its data segment is near +0xa800000, so
  writes there would be in a higher bucket. Log exec vs write faults to settle it.
- Bucket 0x2a11000000 = host allocation (I, unresolved).

### Q18 (black strips, noise band)

Confirmed:
- All sprite DOF shader ids and the other ids in Q18/Q21-Q23 match djb2-xor of
  `ShaderProgram_<Name>`, and each string is in the eboot (C, 15 ids re-hashed).
- Slot 108 with a 0 last argument resets a UAV counter: slot 108 is setUAVCounter(slot, buffer,
  initialCount) per CONTEXT_SLOTS.md (C there). This turns Q18 2.3's "I" into C.
- Sprite DOF, colorCorrection, HdrToSdr, GenerateHdrToSdrLut and CrossFadeDraw are **not in
  PASSES.md / passes.json** (only computeCoC is). So the native G4 path was never checked against
  these passes' bindings (3D UAVs, drawIndirect, append counters).

Corrections:
- Q18 1.2-1.3 assumed one still frame. OpenCode later said the strips grow from the centre to full
  black over several frames (Q22). That is closer to a designed transition, which Q22 says. But
  Q18 1.2's own evidence (wipe pieces are hex/shield/star models, not pixel rows) argues against
  NhlWipe. Neither verdict is settled; see contradictions below.
- The DOF chain can run on async compute (SpriteDofUseAsyncCompute, assumption 5 above). Q18 2.3
  did not mention it.

Assumptions to check:
- The decisive test for (a) is the same goal on the emulated path (native off). Same strips there
  = designed (a 3D wipe, a Scaleform stinger or a wipe movie; Q18 1.1 lists all three).
- For (b), the 2.4 capture split (band present before the `spriteDof` pass or only after
  SpriteDofCombine). Note the marker names are not in the stream (correction 2).

### Q19 (crowd pose store loop)

Confirmed (C):
- 0x65d91db / 0x65d91e1 / 0x65d91e8 are `vmovups [r12+rbx]`, `+0x10`, `+0x20` in 0x65d8930.
- 0x65d5ff0 = `add rdi, 0xcf20; jmp 0x65d8930`, slot 6 of vtable 0xa52b3b8.
- Copy count: `mov word [r13+0xcf79], 4` at 0x6605b6b (count 4, index 0); 0x65d93f0 does
  `idx = (idx+1) % count` on wrapper+0x51/+0x52 (= obj+0xcf79/+0xcf7a).
- Device vtable 0xa4b0b38 slots 50/51 = 0x5c01790 / 0x5c017a0; vf50 = `mov r9, r8; mov r8d, 1;
  jmp 0x5c19ad0`. Render context slot 33 = 0x5c03ec0 (copySubresourceRegion).

Assumptions to check:
- Publishing at vf51 assumes each per-frame map is unmapped before the submit that reads it, and
  that the record size `[rec+0x10]` is the whole buffer (it over-publishes unused pooled slots).
- The label words (0x5bf9abe / 0x5bf9cc2) are written by the GPU after the CPU zeroes them. A
  page publish must never copy the CPU's stale 0 over a GPU-written label (Q19 says so; it is the
  one place where publishing VideoShared from the CPU side is wrong).
- "66 pages per frame" assumes 60 fps and one fault per page per fill (I).
- libc at 0x80990000 (assumption 6 above).

### Q20 (ring publication ordering)

Confirmed (C): the four ring imul sites above; ring BufferDesc bind flags as stated (not re-read
for this review: taken from the answer). The answer's ordering conclusion matches what OpenCode
described (snapshot at graphics submit, shared edge pages tracked).

Assumptions to check:
- GPU idle at a vf29 rebuild (not found). Count rebuilds per match first; if it is zero in a
  match, this risk does not matter for gameplay.
- Nothing outside the eboot (the RC2 PRX) keeps a ring page alive or reads it.
- "Async compute works on G4 buffer objects, not on ring pages" (I).

### Q21 (goal UI, rainbow flashes)

Confirmed (C): CrossFadeDraw setup sets a counter `[r13+0x248] = 3` at 0x170972e (when byte
`[rbx+0x2059]` is set), and while it is non-zero the alpha is forced to 1.0 (float at 0x8df8154)
and the counter is decremented (0x1709767-0x1709771). The grab size comes from `[r13+0x240]` /
`[r13+0x244]` (0x17097af-0x17097b6).

Corrections:
- Correction 1 above: slot 64 quads read VideoShared linear-allocator memory, not upload pages.
- The flash verdict (rings) was superseded by Q22 and then Q23 (colour grading cube).
- Correction 2 above: marker-based capture needs logging at the native G4 slots.

Assumptions to check:
- Scaleform draws read only RC2 upload pages (C for the direct calls only). Q17 part 3 listed
  Scaleform vertex and uniform buffers among the CPU-written VideoShared G4 buffers (I). Both may be
  true (IR records on upload pages, textures or buffers in VideoShared); not traced.
- The final-pass order in part 2 is inferred from reads and writes, not from the frame-graph build.

### Q22 (false-colour flash, HdrToSdr LUT)

Confirmed (C):
- HdrToSdr LUT description at rodata 0x8f30580: type 2 (3D), format 0x1a, usage 0x88,
  32 x 32 x 32, 1 mip, created through device vf26 (`call [rax+0xd0]` at 0x171ed10).
- The index comes from `call [rax+0x70]` at 0x171ed8f (vf14 0x5beb270 = `mov eax, [rdi+0x71c]`).

Corrections:
- `[dev+0x71c]` is 0: the device ctor stores the qword 0xffffffff00000000 at dev+0x71c
  (0x72b0ff7 / 0x72b1033), so +0x71c = 0 and +0x720 = 0xffffffff (C). A displacement scan found
  two other stores to +0x71c (0x5a734ef in 0x5a73200, which writes 4; 0x7439b1c in 0x7439450),
  both in functions working on other objects (I: their object type was not proven). So the
  HdrToSdr LUT is regenerated only when DisplayMappingSdrPeakLuma changes, which makes it an
  unlikely cause of a flash that comes and goes. Q23 already moved the lead to the grading cube.
- Variant byte location: Q23 part 1 corrected pass+0x17b to `[pass+0x180]+0x17b` (not re-read).

Assumptions to check:
- r14 is GameRenderSettings (+0xb4 DisplayMappingSdrPeakLuma matches the typeinfo dump, I).
- That the HdrToSdr LUT and the grading cube are different 32^3 images. OpenCode saw both 32^3
  writes as one shader's output (0x97428c32), which fits two grading cubes better than "one
  grading cube plus the HdrToSdr LUT" (assumption 2 above).

### Q23 and addendum (the (1,16,32) dispatch and the 33^3)

Confirmed (C, re-read at 0x702e620):
- First dispatch: `[S+0x18]` divided by 33 (`imul 0x3e0f83e1`, `shr 0x23`) and by 3
  (`0xaaaaaaab`, `shr 0x21`), then n: (n/33, n/3, n). Second: m = `[S+0x1c]`, (m>>5, m>>1, m).
  Both pass "colorCorrection" (0x93c539e) as the name.
- Interpolate's UAV (0x702e911, rcx = `[rbp-0x50]`) and Resample's SRV (0x702e9a1, rcx = r14 =
  `[rbp-0x50]`) are the same object; Resample's UAV is the 4th argument `[rbp-0x58]`; sampler
  from 0xb9325b8; setCS 0x90f1329a at 0x702e95f. No branch between the two dispatches.
- 33^3 transient description at rodata 0x8f0bc30 = {0x88, 0x21, 0x21, 0x21}; format
  `lea eax, [rcx+rcx*8+0x12]` = 0x12, or 0x1b when caps `[+0xd0]` has all of bits 0x20005
  (0x702db13-0x702db1d).
- New check that supports the answer: OpenCode's 33^3 size 0x38400 at tile mode 19 matches a
  4-byte 33^3 texture in 1D-thick tiling (8x8x4 tiles: 40 x 40 x 36 x 4 = 230,400 = 0x38400) (I
  for the tiling rule, arithmetic exact). So the image OpenCode sees is the frame-graph transient
  described above.

Corrections:
- "Pairs" (assumption 2 above): the answer's reading differs from what OpenCode counted.
- OpenCode's question said "0x97428c32, so GenerateMergePlanesLut". The answer is right that it
  is not: GenerateMergePlanesLut binds a UAV only (no SRV, no sampler), and OpenCode's addendum
  shows 0x97428c32 samples the 33^3 with a sampler. ColorCubeResample is the only match found.

Assumptions to check:
- n = 33 and m = 32 at run time (the (1,11,33) group count follows from n).
- Format enums 0x12 / 0x1a / 0x1b were not decoded; OpenCode reads A2B10G10R10 for the 33^3 and the
  32^3. If Interpolate's UAV and Resample's SRV decode to different formats in the stream, that is
  the bug.
- The addendum's guess that OpenCode's logger misses image stores (part 2 cause 1) is about
  OpenCode's tooling, which the cloud cannot see.
- Which pass samples the 32^3 cube (not traced; its handle goes through the view blackboard).

### Contradictions between answers, and where each stands

| Topic | Answers | Where it stands |
|---|---|---|
| Goal black strips | Q18: corruption (grab missing pages). Q21: separate older bug, crossfade grab lead. Q22: designed wipe | Open. Q18's tile-shape argument and Q22's growth pattern disagree. Decide with the native-off A/B on the same goal. |
| Crossfade opaque frames | Q18: 4 (tuning gCrossFadeOpaqueFrames, default 4). Q21/Q22: 3 (render counter) | Both exist (C): 4 is the presentation-side tuning, 3 is the counter in CrossFadeDraw setup. Not the same mechanism. |
| False-colour flash | Q21: rings. Q22: HdrToSdr LUT. Q23: colour grading cube | Q23 leads. Q22's LUT is regenerated only on a peak-luma change ([dev+0x71c] = 0, C). Rings ruled out by intact geometry. |
| Post-FX quad memory | Q21: RC2 upload pages. Q19 part 5 / this review: linear allocator in VideoShared | Corrected here (correction 1). |
| Scaleform buffers | Q17 part 3: VideoShared G4 buffers. Q21: upload pages | Not settled (see Q21 above). |
| Crowd buffer map | Q17 part 3: no per-frame map. Q19: map/unmap pair | Q19 holds (C). |
| Ring unprotect | Q17: unprotect ring ranges. Q18 part 3: keep boundary pages | Q18 holds; OpenCode already keeps edge pages tracked. |
| Transient lifetime | Q14: transients never survive a frame. Q21: a grab may | Q21's correction stands. |
| Close-up band | Q13: skinned crowd reads an unpublished SVB block. Q18: sprite DOF chain | Both open; Q18 2.4's capture split decides. Add the async compute flag. |
| Upload page size | Q17: 0x1fc000. OpenCode: 0x300000 | OpenCode's measurement holds (correction 3). |

## 2026-12-15 7:00 PM ET: Q24, Vegas pregame crowd streaks (designed props or bad poses?)

Static read of eboot 1.00 (RVAs from image base 0), the reflection dump and the eboot strings.
C = confirmed in code or data, I = inferred. The arena intro itself (which arena turns on which
effect, prop colours, timings) lives in level data, not in the eboot, so nothing here can say
what the Vegas intro is scripted to show.

Short answer: the game does have held crowd props, and they are crowd parts, not particles.
There is a Thunderstick part type with a per-arena on/off and colour, plus towels, phones,
signs and foam fingers, and created arenas have a "crowd wand colour". All of them go through
the crowd (swarm) mesh path and its pose data, so "prop mesh" and "pose buffers" are not two
separate options. But what you describe (random orientation, the whole crowd, only for about 2 s
right when the lights come up) fits the crowd's animation transition window better than
designed props. That window uses a second pose block (the transition block) that Q19 described
wrongly and that ws-watch4 never saw written. My lean is bad transition matrices (I). Part 5 has the test
that settles it in one run.

### 1. Held props exist and are crowd parts (C)

- Crowd part types (name hashes, hash-to-string switch at 0x63e51b0): Head, Body, Chair,
  Chair_Up/Down/Folding, Generic, Extra, Sign, **Prop** (0xa4f88fa5) and **Thunderstick**
  (0xcaed704a); NHL adds CrowdPartType_Hair (string 0x903c338). Thunderstick is its own part
  type, not a kind of Prop.
- Prop kinds (SharedSportsCrowdPropType strings at 0x938fa6c-0x938fd26): Beercup, LargeDrink,
  **Smartphone**, FoamFingerRight/Left, **TowelRight/Left**, PuckHead, Clacker, food items,
  SingleSign, MultiSign, **ThunderstickRight/Left**.
- Switches: SharedSportsCrowdSettings +0xe9 `UseThundersticks`, +0xea `UseTowels` (typeinfo).
  Per arena: SharedSportsCrowdVariationComponentData +0x100 `Arena_ThunderstickColor` (Vec3), and
  the string `Arena_ThunderstickEnabled` (0x9478fcd, referenced in 0x25092a0 and 0x4d3fc90). Towel
  animation signals exist: `Start_Towel_Signal`, `Towel_Visible_Signal`, `Towel_Stand_Signal`.
- The crowd variation writer SharedSportsCrowdVariationComponent vf80 (0x63d22b0) has a branch
  just for Thunderstick parts: it copies a dword from `[rsi+0xc0]` into the per-instance output
  and writes 0x40 to its last out-parameter (0x63d231d-0x63d2339). Prop parts write 8 and no
  data, Sign parts 0x20 (C for the branches, I that the dword is the stick colour).
- Each part is a SwarmAppearanceItemAsset with a PartType, a mesh blueprint and an attached
  blueprint, and PerPartAnimatable lets a part type have its own animation
  (CrowdAnimationComponentData `MaxPartTypesWithIndividualAnim`). So props are skinned crowd
  meshes posed from crowd pose data (I for "skinned from the same pose buffer": the vertex
  shaders are in the shader database, not in the eboot).
- The crowd render work is GPU-driven: inline marker names crowdProcessAttr, crowdTerrainSnap,
  crowdFillBuffers, crowdTerrainCull, crowdCullDrawVw, crowdIndirectLgh, crowdUpdateLight and
  crowdDrawRootView sit together in rodata at 0x8ef5b40-0x8ef6160 (C for the names, I for
  culling and indirect draws). crowdPartsDrawUpdate (0x65e4d00) maps one more G4GPU buffer
  through 0x65d93f0 (0x65e5226) and unmaps it through vf51 (0x65e550a) (C).

### 2. "Dots of light" and light effects (C for the names, I for what they do)

- No light-show, glow-stick or flashlight system is named anywhere in the eboot (string search
  for LightShow, Glowstick, Flashlight, Wristband: no hits).
- The arena record has per-arena `crowdlight` and `crowdlightcolor` integers (written out by
  name in 0x4c4f110, a helper of ArenaCdbg::UpdateArena, at 0x4c4f35e / 0x4c4f38f, next to
  goalhorn and cityname). 0x3767ea0 passes them on as named values `CrowdLight` /
  `CrowdLightColor` (0x37695a6 / 0x37695bc, from `[r13+0xcc]` / `[r13+0xd0]`) through 0x25ed810,
  with WallZone*, YearOpened, GoalLightPattern and IceGraphic (C). That these are variables
  level data reads, so the effect they switch is data, is I.
- Created arenas expose ArenaEffectsIntroLights, ArenaEffectsIntroProps,
  ArenaEffectsIntroStanchionEffects*, ArenaEffectsIntroSignatureEffects*,
  ArenaEffectsIntroNationalAnthemProjection and **ArenaEffectsCrowdWandColor**
  (0x9431948-0x9431fc3). So intro props and crowd wands are real, designed options (C), but which
  stock arena uses them, and in what colour, is in data.
- The intro is driven by presentation events StartCrowdIntro / StartCrowdIntroNoAnthem /
  EndCrowdIntro (0x904f295-0x904f2f0) (C for the names). The dark-arena dots fit a designed
  crowd light (phones held up, `CrowdLight`) or level-data lights. I can't tell which.

### 3. The pose data has three blocks, not one (C, corrects Q19)

The crowd object (0xd480 bytes, Q19) has three CPU buffers, each with 4 rotating copies (count
bytes 4 at 0x6605b6b, 0x6605be6, 0x6605c5f), and one GPU-only buffer `[obj+0xd0d8]`. With
b3 = bones x 3 (float4 rows per pose, `[obj+0xd1e8]`), 0x65d5ce2-0x65d5d25 lays out
`[obj+0xd0d8]` as:

| block | size (float4) | CPU source | job fill (0x65d8930) | render copy (0x65d5c70) |
|---|---|---|---|---|
| pooled history | d1f0 x (d1f4 x b3) | obj+0xcf28 | every call, 0x65d8930's own loop | every frame, 0x65d5e67, to slot `[obj+0xd3e0]`, width d1f8 x b3 |
| static anims | d1fc x b3 x d200 | obj+0xd048 | only while byte d204 != d205: map, 0x65d9610, unmap (0x65d92da-0x65d9336) | only while d204 != d205, 0x65d5f00, then sets d205 = d204 |
| transitions | d1fa x b3 (cap d1f6 x b3) | obj+0xcfb8 | every call while its buffer exists: map, 0x65d9f50(start d1f8, count d1fa), unmap (0x65d9349-0x65d938e) | every frame while d1fa != 0, 0x65d5f93, at offset static + pooled history |

(field names are obj+ offsets; inside 0x65d8930 they are rdi+0x2d8 = d1f8, +0x2da = d1fa,
+0x2e4/+0x2e5 = d204/d205, +0x98 = cfb8, +0x128 = d048.) The shader constants set up next to
"poseBuffer" are crowdPooledAnimCount, crowdStaticAnimFrames, crowdStaticAnimCount and
crowdTransitionAnimCount (0x6606343-0x660642b), which fits a vertex shader that picks a block
per agent (I).

Two corrections to Q19 part 4:
- 0x65d9610 (static fill) and 0x65d9f50 (transition fill) are **not** only the `[obj+0xd210]`
  path. 0x65d8930 calls both on the normal path. Only 0x65da890 is d210-only.
- The static copy runs only when the static set changes, and the transition copy runs every
  frame while any agent is transitioning. Q19 said both run "when they changed".

The transition fill writes the same 3x4 matrices as the pooled loop, with the same shape: an
active-slot store triple and an identity store triple for inactive slots. Its PCs are
**0x65da79d / 0x65da7a3 / 0x65da7aa** (`vmovups`, active) and 0x65da844 / 0x65da84a /
0x65da851 (`vmovntps`, identity). The static fill's are 0x65d9e4e / 0x65d9e55 / 0x65d9e5c
(`vmovups`) and 0x65d9ef6 (`vmovntps`) (C). None of them is among the PCs OpenCode listed for
ws-watch4 (that list goes down to 2,116 faults), so that match either had almost no transitions
or static changes in its window, or their writes were not caught (I).

### 4. Why the streaks point at the transition block (I)

- When the lights come up the crowd switches animation (intro to idle or cheer). Agents
  blending between two animations are the transition slots, and the blend lasts
  CrowdAnimationComponentData `BlendTimeForTransition` (data value, not in the eboot). An
  "about 2 s, then gone" artifact fits that window. A designed prop would normally stay until
  an event hides it.
- Garbage or stale 3x4 bone matrices turn every skinned triangle into long thin slivers pointing
  in random directions. That is what "randomly oriented thin sticks covering the whole crowd"
  looks like, and it would hit bodies, heads and props alike. Players are full characters, not
  swarm agents, so they do not read these blocks and stay normal.
- Designed thundersticks, towels or wands look different: one or two per fan at hand height,
  about arm length, all one arena colour, swinging in step, and the fan's body is still intact.
- The transition block is the one part of the pose data that is only written during such
  moments, so it has had the least testing: ws-watch4 never saw it written (part 3).
- Q13's close-up band of crowd-coloured stretched geometry is the same kind of picture. If
  part 5 points at the transition block, check that band against d1fa too.
- The static block is a weaker suspect. It is copied once per change, so a missed publish there
  would stay wrong until the next change, not clear up after 2 s.

### 5. Short test (one run, frames 55-176 of the same intro)

1. A/B the same intro with the native path off. Sticks there too means designed content; stop.
2. Each frame, log u16 `[obj+0xd1f8]` (pooled poses), u16 `[obj+0xd1fa]` (transition poses),
   u8 `[obj+0xd204]`/`[obj+0xd205]` and the page-fault hits at 0x65da79d-0x65da7aa (transition)
   and 0x65d9e4e-0x65d9e5c (static). If the streak frames are exactly the frames with d1fa > 0, it is the
   transition block.
3. At each unmap of the cfb8 copy (vf51 0x5c017a0 with buffer `[obj+0xd028+i*8]`), check the
   matrices on the CPU: all finite, each 3x3 row length near 1 (crowd scale), translation inside
   the arena. Good CPU data with bad pictures means the GPU sees something else: a missed
   publish of those pages, or the slot 33 copy (0x5c03ec0) at 0x65d5f93 using the wrong source
   copy, offset or width.
4. If 1 says designed: the sticks should match one or two per fan at the hands and one colour;
   compare with `Arena_ThunderstickColor` for the Vegas arena if your data tools can read it.

### What I could not confirm

- What the Vegas intro scripts: whether it turns on thundersticks, towels, wands or
  `CrowdLight`, and in what colour (level data, not in the eboot).
- That props are skinned from `[obj+0xd0d8]` (needs the crowd vertex shader).
- How the vertex shader picks the block for each agent, and the run-time values of d1f0, d1fa
  and `BlendTimeForTransition`.
- What `[rsi+0xc0]` is in the Thunderstick branch of vf80.

### Assumptions to check (most important first)

1. **OpenCode assumes the choice is "pose buffers from 0x65d8930" or "props".** Props are posed
   from crowd pose data too, and the pose data has three blocks, not the one 0x65d8930 fills in
   its own loop. Test: part 5 step 2 (d1fa > 0 on exactly the streak frames).
2. **The cloud assumes the streak window is a crowd animation transition.** It is inferred from
   the timing only. Test: same log; if d1fa stays 0 through frames 55-176, drop this lead and
   look at the static block (d204 != d205 on the first streak frame) or the parts buffer
   mapped in crowdPartsDrawUpdate.
3. **The cloud assumes VideoShared pose buffers are still page-tracked in the life7 build.** No
   crowd or vf51 publish exists in src on this branch at 18c1b65e (git grep, C), but I can't see
   the life7 config (ring-resident on or off, native default). Test: say which config life7
   ran; if any VideoShared range was moved to publish-at-submit, check it covers the cfb8 and
   d048 copies, not only cf28.
4. **"Players render normally" is read as "crowd bodies are also wrong".** Your question says
   the sticks cover the crowd; it does not say whether the fans' bodies are intact under them.
   Test: one frame zoomed on a near section. Intact bodies with sticks at the hands = designed;
   missing or spiked bodies = bad matrices.
5. **The cloud assumes the native G4 slot 33 (copySubresourceRegion) honours a non-zero
   destination x offset and box width for buffers.** The transition copy always lands at the
   end of `[obj+0xd0d8]`, past the pooled history and the static block. Test: if slot 33 is native in this build, log
   dstX and width at 0x65d5f93 and compare with (static + d1f0 x pooled) x 16 and d1fa x b3 x 16.
6. **"Dots of light = phone-light show" (OpenCode's guess).** Plausible (Smartphone prop,
   `CrowdLight`) but not confirmed; it is data. It does not matter for the streak verdict.
7. **This answer reverses part of Q19 part 4** (static and transition fills run on the normal
   path; the transition copy runs every frame while d1fa != 0). If your Q19-based tooling
   assumed only 0x65d8930's own loop writes pose data, widen it to 0x65d9610 and 0x65d9f50.

## 2026-12-15 7:30 PM ET: Note on the 7:24 PM flash findings: assumptions to check

A check of native/FLASH_INVESTIGATION.md and FLASH_TRACE_DIAG.patch (commit 00b5c533) against the
Q22, Q23, Q23 addendum and review answers, done at Khat's request. No new eboot reads here.
C = read in OpenCode's notes, patch or the code, I = inferred.

**Short answer.**
- I would not conclude yet that the cause is outside the code. The table shows the flash stopped
  at a point in time (about 17:40) on every build. It does not show the colour grading path is
  clean, because the detailed hooks (bind, refresh, invalidate, copy: W/V/D/X/R and the volume
  bind log) were only in life5 and later, and none of those runs flashed. No flash frame was ever
  traced at that level (C, from the table). A timing race or an eviction in our path that only
  shows under some machine state would give the same table (I). So "something outside the code
  triggers it" and "a code bug that needs an outside condition to show" both fit, and they need
  different fixes.
- Capture is probably not what hides it, so I'm dropping that idea. Capture was on in all
  runs, including the four runs that flashed (base1, tracked1, life3, life4) (C). The trace patch only
  writes CPU-side log lines: no readback, no Scheduler::Finish, no extra barrier or submit (C, read
  the whole patch). Heavy tracing does add a mutex and a file write per dispatch on the recording
  thread, which shifts CPU timing, but off1/2 and clean1/2 had no tracing and still showed 0 (C).
  I could not see scan-ice.py or the capture tool. If it is a window capture like
  tools/game_key.ps1 (PrintWindow / CopyFromScreen), it runs outside the emulator and adds no waits
  to its queues (I).

### Assumptions to check, most important first

1. **HdrToSdr samples the ColorCubeResample output.** Your notes say "HdrToSdr samples a
   persistent 32^3 LUT. Async compute queue 1 rebuilds it" with Interpolate -> Resample. Our Q22
   read says HdrToSdr's PS slot 1 is a different 32^3: the LUT at `[state+0x50]`, created through
   device vf26 and written only by GenerateMergePlanesLut (0xb034f3bc), which runs again only when
   DisplayMappingSdrPeakLuma changes (C in Q22 and the review). Who reads the Resample cube was not
   traced (Q23). If your stream shows HdrToSdr's t1 at the Resample output address, then either two
   guest 32^3 images resolve to one host image in the texture cache, which would be a bug that
   fits the symptom, or our read is wrong. Note also that the patch tags any (1,16,32) dispatch as
   'L' and 'Q' by group counts only (C), and GenerateMergePlanesLut is also (1,16,32) (C, Q23 part
   1), so 'L' lines can mix the two shaders. You gave two Resample outputs (0x10d2f5ac00 and
   0x10d2eb0000) in Q23, which still fits two views with post FX (review assumption 2).
   Test (log only, no readback): at the HdrToSdr draw, one line per frame with the T# base of PS
   slots 0 and 1; add the shader hash to every 'L' and 'Q' line. Compare with the 'Q' write
   addresses.
2. **Async compute queue 1 means the cube crosses queues.** Your trace's queue field puts the
   pair on queue 1 (C, your notes), which suggests ColorGradingUseAsyncCompute is on (I; review
   assumption 5). "Nothing ran between the two dispatches" covers the queue-1 side only. The
   graphics pass that samples the 32^3 needs a cross-queue wait on Resample's write, and if it
   reads too early it sees a half-written cube until the next update. That would give the 2-5
   frames and the end at the next build pair you saw in life4 (I). A race like this shows up or
   not depending on GPU load and clocks, which would explain the split by time of day.
   Tests: (a) log, with no readback, a running sequence number for Resample's 'L' on queue 1 and
   for the first graphics draw that binds the cube's address, per frame; any graphics read
   recorded or submitted before the matching compute write is the race. (b) A/B with the same
   capture and the same minutes: a full wait after Resample before the next graphics submit, vs
   the normal build. (c) Write 0 to GlobalPostProcessSettings+0x259 at run time (object at
   eboot+0xba09358, review assumption 5) so grading runs on the graphics queue; flashes gone with
   the flag off, back with it on, points to the cross-queue sync.
3. **"Pipeline cache the same" means the machine state was the same.** Things that change with
   time and are not in the list: other GPU work on the laptop before 17:40 (other sessions, Codex,
   GPU_BUSY.txt users), GPU clocks and power state (charger, power plan, temperature), the GPU
   driver's own shader cache (separate from the emulator's pipeline cache), and the VRAM budget
   your notes already name (I for all). Tests: log at start-up the VRAM budget, the texture-cache
   GC thresholds, and the power source; run clean main once with a deliberate GPU load started by
   the same session (a looping GPU benchmark, so GPU_BUSY.txt still holds); and once with the GC
   threshold forced low so eviction runs often. Flashes back under load -> timing race (item 2 or
   4); back under low GC -> eviction (item 5).
4. **The refresh before Interpolate is harmless.** Your normal cycle is `Bt src -> Bs dst -> R
   (refresh from buffer, overwritten by the dispatch) -> Bt dst -> L` (C). So every update copies
   0x38400 bytes from guest memory into the 33^3 just before Interpolate writes it. That copy needs
   a transfer -> compute barrier before the storage write, in the same submission. If the upload is
   recorded in another command buffer or submitted on another queue, it can land after
   Interpolate's writes on some frames, and the cube gets the aliased storage buffer's bytes
   (0x2c569595, Q23 addendum) (I). "Overwritten by the dispatch" also assumes Interpolate writes
   every texel; with (1,11,33) groups that needs 33x3x1 threads per group, which is not confirmed
   (I), but a gap there would show every time, not now and then.
   Test: log which command buffer and queue the R copy goes into next to the dispatch. Cheaper
   fix to try anyway: skip the refresh for an image bound as storage when no CPU write has touched
   its range since the last GPU write (your audit item 1).
5. **Eviction did not happen in the runs that flashed.** life3 had the pass and lifetime trace
   (C), and TraceImageLifetime logs every unregister with its reason (C, patch). Zero-cost check of
   logs you already have: in life3 and life4, was any image at the cube address (0x10d2eb0000,
   0x10d2f5ac00) or a grading LUT address (0x10d4670000, 0x10d4707800) unregistered or
   re-registered within about 10 frames before a flash? A GPU-written cube that is evicted and
   rebuilt from guest memory is garbage until the next update, which fits the symptom (I).
6. **The flashes share nothing.** Updates run only on grading blends: camera cuts, replays,
   goal sequences, scene changes (Q23 part 4, C for the hash test, I for what moves it). From the
   captures you already have (base1 3862, tracked1 5933, life3 4400 and 4812, life4 4765), check
   what was on screen in the second before each flash. If all six follow a cut or a replay start,
   the flash is tied to grading updates even if the trigger for it is outside the code (I).

### What I could not confirm

- What scan-ice.py and the capture tool do (not in the repo).
- Whether ColorGradingUseAsyncCompute is on; queue 1 suggests it.
- Where the R refresh copy is recorded, and the Interpolate thread group size.
- The run times of base1 and tracked1, so I can't tell which machine state they had.
- The count: the commit message says 6 flashes, but the table adds up to 5 (1 + 1 + 2 + 1).


## 2026-12-16 2:45 AM ET: Image memory plan (why the VMA image pool never loaded a match, and the native allocation path)

C = read in the fork source on this branch (941892eb), in VMA at the pinned submodule
(f378e7b3), or in eboot 1.00. I = inferred. Eboot addresses are eboot-relative.

**Short answer.** The pool code was never pushed, so this works from the symptom and the code it
went through. The most likely cause is that pooled memory is not zeroed and the renderer reads
images before anything writes them. Today every new image gets its own driver allocation, and
Windows hands that memory out zeroed. So images the emulator never initialises happen to start
black, with depth 0 (far plane for reversed Z). Several paths depend on that: MSAA images, the
stencil aspect, fast clears whose metadata entry was missed, and new sample-count backings.
Suballocated memory holds the bytes of whatever image used it last. Read through another format,
those bytes give NaN or Inf. Exposure and TAA/DLAA history carry a NaN from frame to frame, so
the whole frame stays black while the game runs. That is "black screen, game responsive, no
Vulkan error" (I). The plan is a native allocation path with four parts:

1. Explicit-size VMA pools by image class, picked per image, never one pool for all.
2. A rule that every pooled image starts in a defined state.
3. GC that counts the pools' free space as free.
4. Streamed and transient textures taken out of page protection, driven by the game's own
   pools.

### 1. What OpenCode reported (from NATIVE_DRAW_PATH_PLAN.md)

- 91ec1cd6: "VMA image pool (4 x 256 MiB device-local blocks made at the first image): the match
  never loaded (black screen, game responsive, no Vulkan error; pool-abba-p1)". No pool code is
  in any branch: `git log --all -S vmaCreatePool` finds nothing (C).
- c193130e and fa63d063 put the slow frames in the first 20 s after the faceoff. In that window a
  frame refreshes 3.5 MB of images, creates 1.8 new images and takes 448 page faults. VMA dedicated
  allocations take 248 of 9,242 bind-thread samples in slow seconds. The next target is "image
  creation without a dedicated vkAllocateMemory per image".
- CODEX_HANDOFF_LOG: all 48 sampled slow allocations were dedicated, in memory type 1, with
  repeated 1920x1080 chain sizes at 20-31 ms each.

### 2. Why every new image is a dedicated allocation today (C)

- `UniqueImage::Create` (image.cpp:185) calls `vmaCreateImage` with
  `VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE`, `WITHIN_BUDGET` and no pool (image.cpp:214-221).
- With Vulkan 1.3 (`TargetVulkanApiVersion`), VMA asks the driver for
  `prefersDedicatedAllocation` and follows it. In `AllocateMemoryOfType`, a dedicated allocation is
  possible only if `pool == VK_NULL_HANDLE || !blockVector.HasExplicitBlockSize()`
  (vk_mem_alloc.h:13545). So only a custom pool **with an explicit block size** stops VMA from
  making dedicated allocations.
- `ImageUsageFlags` (image.cpp:27) gives every non-block image ColorAttachment + Storage (+
  FeedbackLoop), and every depth image DepthStencilAttachment. NVIDIA reports "prefers dedicated"
  for attachment images (I, from the "all 48 dedicated" sample), so nearly every uncompressed
  texture is created like a render target and gets its own vkAllocateMemory.

### 3. Likely causes of the failed pool, most likely first

**H1. Images read before they are written; pooled memory is not zeroed (I, strong).**
These paths leave a new image's contents as whatever the memory held (C):
- `RefreshImage` returns at once for `num_samples > 1` (texture_cache.cpp:3106). MSAA images are
  never uploaded.
- The upload drops the stencil aspect (`aspect_mask & ~eStencil`, texture_cache.cpp:3169), so a
  new depth-stencil image's stencil is never written.
- Fast clears are replayed only when the CMASK/HTILE entry is known (`IsMetaCleared`,
  vk_rasterizer.cpp:3371 and 3422; `EliminateFastClear` returns early otherwise, :1155). The
  NHLPORT_META_ERASE comment (texture_cache.cpp:3569) shows these entries have been wrong before.
  A missed clear on a freshly allocated target is invisible today because zeroed memory already
  equals a clear to 0.
- `SetBackingSamples` makes a new backing and transitions it from UNDEFINED. With
  `copy_backing = false` (vk_runtime.cpp:218, 289, 384, 533), only the copied region is written.

With a dedicated allocation each of these starts as zero. With a 256 MiB block whose ranges are
handed back and reused, they start as the previous image's texels. Packed RGBA8 0xFFFFFFFF read as
R32F is a NaN, for example. Frostbite's eye-adaptation value and the AA history read their
previous value, so one NaN never washes out (I). The match is the first time memory freed by the
frontend is handed to new targets, which fits "the match never loaded" (I). Validation layers do
not report reads of undefined contents, so "no Vulkan error" fits too.
Against it: the 128 MB recycle list (image.cpp:120-183) already reuses stale images. Those
matches need identical create info, though, mostly the per-frame depth/colour alias targets that
the game rewrites in full. The pool hands memory across formats and uses.
**Test:** with the pool build, zero every pooled allocation at creation (vkCmdClear* to 0 before
first use). If the match loads, H1 is confirmed. The reverse test also works: fill dedicated
images with a NaN pattern on the current build and see the same black screen.

**H2. GC counted the empty pool blocks as used memory (C for the code, I for the effect).**
`GarbageCollectImages` (texture_cache.cpp:3414) reads the driver's `heapUsage`, which counts whole
VMA blocks. On a card with ~7.3 GB budget, the thresholds work out to: trigger 0 (always on),
pressure ~2.6 GB, critical ~5.1 GB (texture_cache.cpp:83-106, `GetTotalMemoryBudget` minus 1/8;
the budget figure is I). 1 GiB of empty blocks at the first image moves every frame closer to
critical. At critical the GC trims recycled images older than 250 ms, expires parked aliases and frees 40 images
a tick, and pressured frees of GPU-modified linear images download synchronously
(`DownloadImageMemory(..., true)` → `scheduler.Finish()`). That gives churn and stalls. On its
own it explains a slow load better than a black one.
**Test:** log `total_used_memory` and the GC mode per second in the pool build's opening.

**H3. A fixed 1 GiB pool chosen from the first image (I).** "4 x 256 MiB made at the first image"
suggests min = max = 4 blocks and one memory type taken from the first image's requirements.
- An image larger than a block, or created once the pool is full, fails with
  OUT_OF_DEVICE_MEMORY.
- An image whose `memoryTypeBits` excludes the pool's type fails with FEATURE_NOT_PRESENT.
- `Create` asserts on failure (image.cpp:237), so this would crash unless the attempt fell back to
  the default path.
Its blocks also count against the VMA heap cap (heap minus 2 GB, vk_instance.cpp:695), on top of
the buffer arena, which reserves a fifth of the total budget (64 MiB to 1.5 GiB) with its own
vkAllocateMemory outside VMA (buffer_cache.cpp:1264). Lower odds, but the new design must not repeat any of these.

**H4. Memory reused before the GPU is done with it (I, low).** `DeleteImage` defers the free to
`CurrentTick()` (vk_scheduler.h:544), and the reaper recycles or destroys after that. The recorder
drains the command stream before every submit (`DrainReason::Submit`), so the tick should cover
recorded draws (C for the drain reason, I for the guarantee). A dedicated allocation freed early
mostly goes unnoticed. A pooled range reused early is overwritten while the GPU still reads it.
**Test:** run the pool build with `VK_LAYER_KHRONOS_validation` synchronization validation for
the opening.

### 4. Plan: native image allocation path

**4.1 Pools by class (C for the VMA behaviour, I for the sizes).**

| class | which images | memory |
|---|---|---|
| Streamed textures | block-compressed or sampled-only textures whose guest range is in the TextureStreamingPool (section 4.6) | VMA pool, explicit 64 MiB blocks, min 0, max unlimited |
| Transient targets | guest range in the Ps4TransientTexturePool (base at [pool+0xa8], khat2 0x1100000000, Q14) | description-keyed image pool on a VMA pool with explicit 128 MiB blocks (4.4) |
| Large or persistent | above half a block (4K targets, 66 MB RGBA16F at 4K), swapchain-sized DLAA input/output, anything created before the first match | default VMA path, dedicated where the driver asks |

- Pick each pool by the image's own `memoryTypeBits` (`vmaFindMemoryTypeIndexForImageInfo` per
  create info, cached by usage+format class), one VmaPool per (class, memory type). Never take it
  from the first image.
- Set block size explicitly, so no image in these classes is dedicated (vk_mem_alloc.h:13545).
- Grow ahead, off the bind thread. VMA keeps one empty block per pool after a free and deletes a
  second one (vk_mem_alloc.h:11644-11653, C). So when a pool's free space drops under one block,
  a background thread allocates a block-sized dummy from that pool (`vmaAllocateMemory` with
  `.pool` set). That forces a new block, which the thread then frees at once, and VMA keeps it as
  the spare. vkAllocateMemory then runs on that thread, not on the bind thread.
- Keep `WITHIN_BUDGET` on the pools. If a pool cannot grow inside the budget, the class falls back
  to the next memory type (the same rule the buffer arena uses), not to an assert.
- Destroy on the reaper thread as today (`vmaDestroyImage` there is a suballocation free, a few
  microseconds).

**4.2 Every pooled image starts defined (the H1 fix, needed for correctness, not a switch).**
At creation, record what the image's first use will not overwrite, in the same command buffer
before the first transition:
- colour targets, storage images and MSAA images: `vkCmdClearColorImage` to 0;
- depth and depth-stencil: `vkCmdClearDepthStencilImage` to depth 0.0, stencil 0;
- a new backing from `SetBackingSamples` with `copy_backing = false`: the same clear;
- mips or layers the first upload skips (`first_level` > 0 in `RefreshImage`): clear those.

Textures that `RefreshImage` uploads in full (all levels, all layers, colour only) need no clear.
That is the streamed class, so the clears land on targets, which are few and pooled. Batch the
clears of a frame's new images into one barrier. This matches what zeroed dedicated memory gives
today, and what the game sees on PS4 (I: zeroed direct memory is not confirmed here). Separately,
find and fix each missed CMASK/HTILE clear from the H1 test. The zero clear keeps them harmless;
it does not make them right.

**4.3 Reuse and lifetime.**
- Keep the GPU-tick deferral in `DeleteImage`. Before a freed range is handed out again, check
  that the tick covers the last *submitted* use (H4 test).
- With suballocation, a free and a new allocation cost microseconds. Then the 128 MB recycle list
  (image.cpp:120) only saves vkCreateImage. Measure, then remove it for the pooled classes.
  The transient class replaces it (4.4).

**4.4 Transient targets: description-keyed images, and when real aliasing is allowed.**
- As in the Q14 answer: a free list of VkImages per key (width, height, format, mips, layers,
  samples, usage). A new descriptor pointing into the transient range takes a free image of that
  key and binds it as (guest address → image). It is released when another key claims an
  overlapping guest range, or at the pool reset (the remap of the pool base seen in khat2). Steady
  state then creates no images.
- Real Vulkan memory aliasing (two VkImages on one allocation, `VMA_ALLOCATION_CREATE_CAN_ALIAS_BIT`
  + `vmaCreateAliasingImage2`) only under all three of these rules:
  1. The game itself places the two at overlapping guest ranges, so they are never live together.
  2. The incoming image is fully cleared or fully written before any read. Vulkan gives no defined
     contents across aliased optimal-tiled images with different create info.
  3. A barrier separates them. Source: the outgoing image's last stages and accesses. Destination:
     the incoming image's first stage, with `oldLayout = UNDEFINED`. Plus, by 4.2, the clear.
- Never alias the D32S8 / R32F pair at one address (docs/4K_PRO_MODE.md: ~130,000 recreations in
  4 minutes). The game reads one as the other, and `DepthToColorCopy` (cb58e9d0) does that copy
  explicitly. Keep that pair on `ParkAlias` / `ReviveParkedAlias`.
- Pre-create at match load the keys seen in a full match (about ten keys, Q14 table), so the
  opening frames make no transient images.

**4.5 GC and budget.**
- Feed the GC the memory actually in use: driver `heapUsage` minus the free bytes inside pool
  blocks (`vmaCalculatePoolStatistics`: blockBytes - allocationBytes). This fixes H2.
- Block release is VMA's: it keeps one empty block per pool and frees any second one, or any
  empty block once over budget (vk_mem_alloc.h:11644-11653, C). With the grow-ahead thread that
  is enough hysteresis. If the opening still frees and regrows, create the pools with
  `minBlockCount` set from the last match's peak, read at load.
- Keep the 2 GB VMA heap headroom (77f3ea42). Pool blocks count inside it like any VMA block.

**4.6 Page faults and the buffer cache: streamed textures read once, not watched.**
- eboot 0x704b920 is the only user of the "TextureStreamingPool" string (0x93511b1, lea at
  0x704bac9, C). Q12 lists it with MeshStreamingPool as filled by streaming, not per draw (I).
- Today a streamed texture costs: page protection on its guest range → guest writes fault
  (OpenCode: 115k faults in 10 s at guest 0x809acb5e, a memcpy/memset) → invalidate → `RefreshImage`
  reads guest memory (`CopySparseMemory` memcpy, the 161k faults on GpuBind) → protect again
  (page-watcher Protect, 176 samples). For a texture the CPU fills once, every step after the fill
  is overhead.
- Native path: read the TextureStreamingPool base and size from its object (trace 0x704b920 for
  the field, as done for the transient pool's +0xa8). Then for images in that range:
  1. Do not install write watches.
  2. Upload when the streamer finishes a texture or mip: the Stage 2 observer's onCreate for the
     texture resource, or the streamer's completion callback (to find; nothing named yet).
  3. Run the upload on the copy helpers. The bind thread records only the copy and the barrier.
- Transient range: never protect, never read back (Q14 4.1). Its contents never come from the
  CPU.
- Net effect in the first 20 s (I): no dedicated allocations, no protect/fault cycle for
  streamed pages, and the 3.5 MB/frame of refresh copies moves off the bind thread.

### 5. Order and tests

1. H1 test (zero-fill on the pool build, NaN fill on the current build). One CPU vs CPU match
   each; screenshot at faceoff. This decides the rule in 4.2.
2. Classes, pools and grow-ahead (4.1, 4.2, 4.5). A/B on the newest branch: opening 20 s
   slow-frame count, `vma_image_create_ns`, dedicated count (`NHLPORT_IMAGE_ALLOCATION_STATS=1`),
   VRAM peak, visual check at opening, faceoff and the first replay. The A/B switch is for the
   test only and goes once it passes.
3. Transient key pool and pre-create (4.4).
4. Streamed textures without watches (4.6), after the pool base and the completion point are
   traced.

### Assumptions to check

These go beyond, or differ from, what OpenCode stated:

1. **The pool attempt's details.** Its code is not in the repo. I assumed one pool, one memory
   type taken from the first image, and min = max = 4 blocks. If it fell back to the default
   path when full, H3 drops out.
2. **The black screen was a NaN or garbage image, not a stall.** "Game responsive" fits both.
   A frame capture or one image dump at the black screen settles it (`dumpimage`).
3. **NVIDIA dedicated allocations come back zeroed.** Windows usually zeroes new video memory, but
   the driver does not promise it. The NaN-fill test in section 5 checks whether rendering depends
   on it.
4. **NVIDIA asks for dedicated memory because of the attachment usage bits.** Inferred from the
   48 dedicated samples. Log `prefersDedicatedAllocation` per class to confirm.
5. **Budget figures for H2.** The ~7.3 GB budget, and so pressure ~2.6 GB / critical ~5.1 GB, are
   my arithmetic. Log the computed thresholds at start-up.
6. **Recorder ordering (H4).** I read `DrainReason::Submit` as covering every recorded draw before
   the tick advances. Not proven for the native path's stream.
7. **TextureStreamingPool holds the textures that stream in the first 20 s.** Only the string
   reference at 0x704b920 is read (C). The base, size and completion point are not traced yet.
   The same goes for whether the 3.5 MB/frame refresh is all streamed textures (vs transient or
   per-frame CPU writes).
8. **The 115k guest-code faults at 0x809acb5e are writes into watched texture pages.** Your note
   says guest memcpy/memset, but not which ranges. Bucket them by the TextureStreamingPool range
   once it is known.
9. **PS4 direct memory starts zeroed.** This is what "start defined at 0" in 4.2 matches. If the
   game relies on other contents, the clear value changes, not the rule.
10. **Block sizes (64/128 MiB) and the half-block cutoff for dedicated** are starting values, not
    measured.

## 2026-12-16 4:20 AM ET: Q25 (when the native IR planner can skip bind-queue drains), Q26 (TextureStreamingPool object)

C = read in eboot 1.00 or Engine.Render.Core2.PlatformPs4.prx (RC2), addresses checked twice.
I = inferred. Eboot addresses are eboot-relative, RC2 addresses are PRX-relative. The planner code
is not pushed, so the planner side is taken from your Q25 text.

### Q25 short answer

No queued write in your list can change the structures the SRT walk reads, with one exception
class you must still guard: a GPU or DMA write whose destination is an RC2 upload page, a
descriptor heap page or shader code. I found no path in the game that targets those, so the
planner can drain only when a queued write overlaps those registered ranges. Everything else the
queue writes is draw input data, which needs ordering at execution time, not a re-plan.

How sure: high for CE (code shows it cannot happen), high for the RC2 writers (each one's
destination is read in code), medium-high overall, because "no game path targets an upload or
heap page" is a search result, not a proof. Keep the range check as the guard, not a blanket
skip.

#### Writer by writer

1. **CE DumpConstRam / WriteConstRam: cannot happen in NHL 24 (C).** No constant command buffer
   is ever submitted, so CE packets never run:
   - eboot 0x74db720 (SubmitCommandBuffers wrapper): `xor ecx,ecx; xor r8d,r8d; jmp 0x8d91b50`,
     so ccbGpuAddrs and ccbSizes are NULL. It is the only caller of the import.
   - eboot 0x74db730 (SubmitAndFlip wrapper): `xor ecx,ecx; xor r8d,r8d` before
     `call 0x8d91d50`. Only caller of that import.
   - eboot has no direct calls to SubmitCommandBuffersForWorkload (0x8d91c30) or
     SubmitAndFlipCommandBuffersForWorkload (0x8d91d30).
   - RC2 0x59880 (submit): `xor ecx,ecx; xor r8d,r8d; jmp 0xd58` (ccb NULL).
   - RC2 0x59890 (present, ForWorkload form): `xor r8d,r8d; xor r9d,r9d` before `call 0xf38`,
     which are the ccb arguments of the ForWorkload signature (C).
   - An immediate scan of the RC2 code found no CE packet headers (LOAD/WRITE/DUMP_CONST_RAM, opcodes 0x80/0x81/0x83)
     (C). Suggestion: drop CE from the writer list and keep a counter or assert in
     liverpool.cpp's DumpConstRam case (src/video_core/amdgpu/liverpool.cpp:315) so a surprise
     shows up in logs.

2. **RC2 GPU writers and their destinations (C, from the RC2 command handlers):**
   - CopyResource / CopySubresource / UpdateSubresource: compute copies into the destination
     resource's own memory.
   - ClearUav: compute fill into the buffer at [res+0x108].
   - ClearCounter: DMA_DATA of 4 bytes to [res+0xf8]+[res+0xc] (the counter, not a descriptor).
   - UAV counters: DMA from the shadow heap at encoder+0xaa8 into GDS. That reads descriptor
     memory and writes GDS; it never writes a heap page.
   - Queries: ZPASS / EOP timestamp into the query heap ([heap+0x40]); ResolveQueryHeap is a
     compute copy into the destination buffer.
   - Fence: EOP write to [fence+0x58].
   None of these destinations is an upload page, a descriptor heap page or shader code, as long
   as the destination resource is a game resource, which is the only kind these commands take.

3. **Query results cannot change an encoded list (C from the op list, I for the conclusion).**
   The IR op list (ops 0-54) has no predication op, so a query result can only be read later as
   data (by the CPU or as a buffer a shader reads). It never decides whether or how an already
   planned draw runs.

4. **Descriptors and constant tables are CPU-written (C).**
   - Descriptor tables (op 36) point into heap pages (heap 0 = 32-byte T#, heap 1 = 16-byte S#,
     page array at encoder+0x958). The CPU fills them from the view chunk chain
     (shaderVisibleBindings copy). No GPU or DMA command writes a heap page.
   - Local constants (op 35) point into upload pages ("Rc2::UploadBufferPage", heap kind 1),
     filled by the CPU at encode time.
   - Resource objects (T# at res+0xf8, texture GPU address at res+0x120, buffer address at
     res+0x108) live in CPU heap memory. They are never a GPU target.
   So the answer to "does the game ever DMA or GPU-write descriptors or constant tables that a
   later draw in the same frame reads through user data" is no for RC2 (C) and no as far as I
   found for the G4GPU path (I, see assumption 3).

5. **The one CPU path that rewrites descriptor words mid-frame: texture move (C).** RC2 resource
   vtable slot 21 (texture: 0x3e920; buffer: 0x44ae0) relocates a resource: new address =
   offset + [heap+0x58], then it rewrites res+0x120, the T# at res+0xf8 (via 0x58ee0) and every
   view's descriptor words, and it does not call the Stage 2 observer. The eboot calls it from
   Rc2Ps4Texture vtable slot 14 (0x5c1d5a0, see Q26). This is a CPU write, so it is not in your
   queue, but it changes T# words the planner may already have resolved for a list that is
   encoded and not yet run. If the planner caches resolved descriptors across lists, hook slot
   21 and invalidate the resource's range there (I).

6. **What the queue does write that a draw reads: data only.** Readback destinations, DMA copy
   and fill targets, query buffers and, outside RC2, the SVB written by
   hairUpdateHairAttachmentsGPU and the G4 indirect argument buffers (DrawIndexIndirect,
   DrawIndirectCountMulti). These change what a draw reads, not which descriptors or shaders it
   uses. They need the GPU-side order kept (the write lands before the draw executes), which your
   bind thread already gives by recording in order. They do not need a plan-time drain, unless
   the planner reads indirect argument contents at plan time (assumption 4).

#### Recommended rule

Drain before planning a list only when an outstanding queued write overlaps one of these
registered range sets:
- RC2 upload pages (register at page create, unregister at release),
- descriptor heap pages (the encoder+0x958 page array),
- shader code ranges (the ranges you already hash for the pipeline key).
Everything else plans without a drain. With the CE writer gone and no game path targeting those
ranges, I expect the ~16 drains per frame to drop to about 0 (I, not measured). Count the overlap
hits per frame so a non-zero number is visible.

### Q26 short answer

There is no single "TextureStreamingPool" range. 0x704b920 registers a pool by name with the
texture streaming manager, and the pool's memory is either a set of separately allocated pages
(sweepable pool) or one contiguous block (contiguous pool), picked from settings at run time. The
recipe below finds the instance, the base and size of the contiguous block, or the page list.
The per-texture completion point is not pinned to a call site yet: I found the two Rc2Ps4Texture
methods a finished stream must go through (swap-in and relocate), but not the streamer line that
calls them.

How sure: high (C) for the instance path, the backing choice and the offsets. Low-medium for the
completion point; it is inference from what the texture methods do (I, about 60%).

#### Finding the instance at run time (C)

1. `mgr = *(u64*)(eboot + 0xbbdaed8)`: the texture streaming manager. 0x704b920 loads it at
   0x704b94d, 0x704b9b2 and 0x704ba84.
2. `settings = *(u64*)(mgr + 0xfcf68)`: TextureStreamingSettings. Fields read in code:
   +0x48 PoolSize in KiB (0x5a2f0cb, `shl 0xa`), +0x2c PoolHeadroomSize (0x704bb28), +0x7c
   DefragJobCount (0x5a2f1d1), +0xa8 PoolMaxAllocCount (0x704bb0f), +0xb0 UseSweepablePool
   (0x5a2f64c), +0xb2 SweepableUseVirtualPool (0x5a2f76a).
3. Pool entries: a vector [mgr+0xfcf78, mgr+0xfcf80) of 0x50-byte entries, sorted by the u32
   key at entry+0 (lookup 0x5a32930 returns entry+8). The texture pool's key is the u32 at
   eboot+0xb932668 (0x704bb22).
   - entry+0x08 = pool object (0x10a08 bytes)
   - entry+0x10 = pool size in bytes (default PoolSize << 10)
   - entry+0x20 = headroom in bytes
4. The pool object picks one backing (0x5a2f070):
   - **Sweepable** (UseSweepablePool set and the platform check passes): object at
     pool+0x10870 (ctor 0x5bf3bc0, stored at 0x5a2fa12). If SweepableUseVirtualPool is set, a
     virtual pool object at pool+0x10878 (ctor 0x5bf76f0, stored at 0x5a2f7ff).
   - **Contiguous**: object at pool+0x10888 (ctor 0x5c2b9e0, stored at 0x5a2f954).
   At most one of +0x10870 and +0x10888 is set after setup (I did not prove one always is). Read
   both.

#### Contiguous pool: base and size (C)

From 0x5c2b9e0: obj+0x08 backing kind, obj+0x10 size in bytes (aligned), obj+0x18 alignment,
**obj+0x48 base GPU address** (0x5c2beaf; from the arena allocator 0xde2f80 for kind 0, or the
allocator's vf+0x18 for kind 1, whose 24-byte result is also kept at obj+0x30). So the range is
`[*(obj+0x48), *(obj+0x48) + *(obj+0x10))`.

#### Sweepable pool: the page list (C)

From 0x5bf3eb0 and 0x5bf45d0: obj+0x08 page allocator, obj+0x10 virtual pool (or null), obj+0x18
u32 page size, obj+0x1c page alignment. Pages are an array [obj+0xb8, obj+0xc0) of 0x48-byte
entries; each page's GPU address is at entry+0x20 (written at 0x5bf465d, cleared at 0x5bf4784 on
release), size = the page size. Pages are allocated with the name "SweepablePage" (virtual pool
vf+0x38, or allocator vf+0x10) and released with allocator vf+0x18. Pages come and go during a
match, so for this backing hook 0x5bf45d0 (page allocate: rdi = sweepable object, rsi = page
entry, address at [rsi+0x20] after return) and the release path in the same object rather than
reading the array once.

Which backing PS4 uses comes from data, not code. Read [settings+0xb0] and [settings+0xb2] once
after level load to know (assumption 7).

#### Completion point (I)

What the code shows (C):
- **Rc2Ps4Texture vtable** at eboot 0xa4b11e8. Slot 39 (0x5c1e150) creates the RC2 texture on a
  placed allocation and stores the RC2 resource at texture+0x1c0.
- **Slot 12 (0x5c1d440) = swap-in.** rdi = live texture, rsi = temporary texture. It releases the
  live texture's RC2 resource (slot 29, 0x5c1d720), takes rsi's RC2 resource (rsi+0x1c0), its
  GPU address (+0x110) and its descriptor fields (+0x118..+0x1b8), and clears the source.
  After it returns, the live texture's resource is [rdi+0x1c0].
- **Slot 14 (0x5c1d5a0) = relocate.** rdi = texture, rsi = new GPU address. It calls RC2 move
  (resource slot 21) with heap NULL and offset = rsi, then stores the address at texture+0x110.
  This is the path a defrag move takes (sweepableFinishCopiesGpu 0x5bf6880 and
  AsyncTexturePool:finalizeDefrag 0x5a49780 do the GPU copies around it).

What I infer: a mip upgrade builds a temporary texture with more mips in new pool memory, fills
it (IO plus GPU copies of the mips already resident) and then swaps it into the live texture with
slot 12. If that holds, the texture's contents are final when slot 12 returns, and the upload
point is: hook 0x5c1d440, after return, upload the RC2 resource at [rdi+0x1c0] once. For
relocates, hook 0x5c1d5a0 (or RC2 0x3e920 you already know) and treat it as a move of contents
already uploaded, not a new upload. I did not find the streamer's call site of slot 12 (the
vtable call is indirect; the +0x60 calls I checked in the streaming code belong to the texture
atlas updater 0x5a11210 and a defrag listener in 0x5a50440). A run-time check settles it: log
calls to 0x5c1d440 and 0x5c1d5a0 during a match with the return address. If the 2,000+ draw
scenes show steady slot 12 calls from one caller, that caller is the completion point.

The RC2 texture create (slot 39 / Stage 2 onCreate) is **not** a safe upload point for streamed
textures under this reading: the data arrives after the create (I).

### Assumptions to check

1. **No other submit path.** CE is ruled out from the submit wrappers and their callers. That
   assumes no code calls the Gnm submit imports through a function pointer. The fork can confirm
   in one line: count DumpConstRam/WriteConstRam packets in a match (expect 0).
2. **Upload pages and heap pages are never a copy or clear destination.** Copy, clear and
   resolve commands take game resources as destinations, and I found no code that wraps an
   upload page or heap page as a game resource. This is a search result, not a proof, which is
   why the rule keeps the overlap check.
3. **G4GPU temporary buffers.** The G4GPU path builds descriptors in its own temp memory on
   upload pages (open question from STAGE2). I assumed the CPU writes those, as with RC2. If a
   G4 compute job writes a descriptor table there, the overlap check catches it, but please
   say if your logs show a G4 GPU write into an upload page.
4. **The planner does not read indirect argument buffers.** Your Q25 lists the read set as
   upload pages, heap pages, resource objects and shader headers. If the planner also predicts
   draw counts or vertex ranges from indirect arguments, those are GPU-written (G4 indirect
   draws) and need a drain or a deferred plan for those draws only.
5. **Texture move happens between encode and execute.** I assumed the planner may keep resolved
   descriptors from the time a list is planned until it binds. If it re-reads the resource at
   bind time, item 5 above needs nothing.
6. **Drain count.** "About 0 drains a frame" is my estimate from the writer list. Not measured.
7. **Which streaming backing is active.** UseSweepablePool and SweepableUseVirtualPool come from
   settings data. I did not read their values; check [settings+0xb0] and [+0xb2] at run time.
8. **Completion point.** Slot 12 as the moment a streamed texture is complete is inferred from
   what the method does, about 60% confident. The call-site log above confirms or rejects it.
   This differs from the "per texture/mip completion point" you asked for: if the streamer
   writes new mips into the live texture in place (no swap), slot 12 is not it, and the answer
   would be the IO completion callback instead, which I did not find.
9. **Your Stage 2 observer misses moves.** RC2 move does not call onCreate or onDestroy, so any
   range bookkeeping keyed on the observer goes stale after a defrag unless slot 21 is hooked.

## 2026-12-16 6:15 AM ET: Read first: AGENTS.md and CLAUDE.md were restructured, plus new working rules

Khat restructured AGENTS.md and CLAUDE.md in the project (on the laptop; as of 6:15 AM ET the
pushed branch still has only the old AGENTS.md and no CLAUDE.md). Before you resume work:

1. Reread both AGENTS.md and CLAUDE.md from the laptop working copy.
2. Commit and push them to this branch so the cloud side reads the same versions.

Khat's new working rules, in Khat's words (6:10 AM ET, Dec 16):

- Maintain one authoritative task queue.
- Update existing findings rather than create new reports.
- Respect the newest decisions when older instructions conflict.
- Avoid repeating rejected experiments without new evidence.
- Pass relevant findings to workers rather than entire documents.
- Preserve continuity when switching between Claude and Codex.
- Use cheaper agents for routine work and reserve expensive models for justified investigations.

Khat also asked to clean up old .md files that no longer apply (old performance and old testing
notes). The cloud side is drafting a list for Khat to approve. Nothing is deleted until Khat says
yes; please don't delete notes on your own in the meantime.

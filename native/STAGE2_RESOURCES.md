# Stage 2: RC2 resource objects, views, constants, and how to bind them natively

Static analysis of Engine.Render.Core2.PlatformPs4.prx (offsets from base 0) and the NHL 24 1.00
eboot. **C** = read in code, **I** = inferred. Cross-references: DRAW_COMMANDS.md (records),
STAGE3_LAYOUTS.md (binding signatures, ApplyResourceMeta), SLOT_NAMES.md (queue and resource vtable
slots), NATIVE_MODULE_DESIGN.md (stages), HOOK_PLAN.md. Fork state checked: Khatrie/nhl24pc-Haj
branch claude/project-thread-2isqiy at 98ad464 (src/core/native_rc2.*, bridge/fork_backend.cpp).

## 0. The result in five lines

1. Every view the game binds (RTV, DSV, T# SRV/UAV, V# CBV/SRV/UAV, VBV) is a **small heap object
   owned by its resource**, and the PRX already keeps a **view pointer → resource map** ("SHM",
   queue+0x10390). The eboot reads that same map (queue slot 78). So every pointer in a draw
   record can be turned into its RC2 resource without any guest-address lookup. (C)
2. The PRX has a **global resource observer** pointer at PRX data **+0x400140**: slot 0
   `onCreate(resource, name)` runs on every committed/mapped/placed resource creation (upload pages
   included), slot 1 `onDestroy(resource)` on every release. **It is DeviceDesc+0xe0**, copied in by
   createDevice 0x45970, and the eboot defaults it to a no-op object (eboot 0xa874e00). So it must be
   installed **after** createDevice and chain to the saved object (section 6.1, assist/ANSWER_Q11.md).
   (C; updated 2026-12-14 after the live test.)
3. Textures keep their 32-byte T# at **res+0xf8** and GPU address at **+0x120**; buffers keep
   CPU = GPU pointer at **+0xf8**, GPU address **+0x108**, size **+0x0c**; depth targets keep their
   0x34-byte DB register block at **+0xf8**. Dimension byte **+0x20** (1 = buffer). (C)
4. Op 35/38 constants live in "Rc2::UploadBufferPage" buffers that the CPU writes before execute and
   that are recycled 3 frames later. A memcpy into a native ring at queue slot 8 is always safe, and
   those pages never need memory protection. (C)
5. Bind plan: a native resource table filled by the observer, a per-view-pointer cache of
   VkImageView / buffer ranges, op 36 tables resolved through the list's own chunk chain of view
   pointers, and the ring for op 35. That removes texture lookup (18%), ObtainBuffer (17%) and
   SynchronizeMemory re-protect (11%) from the gameplay bind path. (I for the savings.)

---

## 1. Resource objects

All four resource kinds are built by ResourceBuilder slot 5 `createResource` 0x3b120 from a
0x48-byte ResourceDesc that is copied into the object at +8 (C).

| Kind | vtable | init | release (slot 38) | dtors (24/25) |
|---|---|---|---|---|
| Buffer | 0x201860 | 0x438c0 (slot 37) | 0x3ef10 | 0x44e30 / 0x44ee0 |
| Texture | 0x201a10 | 0x3d080 | 0x3ef10 (shared) | |
| DepthTarget | 0x201bc0 | (0x40570 DSV) | | |
| RenderTarget | 0x201d70 | (0x3d4e0 RTV) | | |

### 1.1 ResourceDesc (0x48 bytes, at desc+0 = object+8)

| desc | obj | Field | Conf |
|---|---|---|---|
| +0 | +0x08 | u32 0x48 (struct size) | C |
| +4 | +0x0c | u32 width, or byte size for buffers | C |
| +8 | +0x10 | u32 height | C |
| +0xc | +0x14 | u16 depth or array size | C |
| +0xe | +0x16 | u16 mip count (view mip ranges are checked against it) | C |
| +0x10 | +0x18 | u16 stride / element size | C |
| +0x14 | +0x1c | u16 bind flags (below) | C |
| +0x16 | +0x1e | u8 DXGI-style format (0x39 R16_UINT, 0x2a R32_UINT seen) | C |
| +0x17 | +0x1f | u8 heap / CPU-access kind (1 = upload pages) | C/I |
| +0x18 | +0x20 | u8 dimension: 1 buffer, 2..5 texture kinds (3/5 = 3D or cube, I) | C |
| +0x1a / +0x1c | | flags: 0x8000 local CB/VB/IB; 0x80000000 at +0x1a on upload pages | C |
| +0x28 | +0x30 | 16-byte optimized clear value (BeginRenderPass compares clears to it) | C |
| +0x38 | +0x40 | float 1.0 | C |
| +0x3c | +0x44 | alignment (0x100 for upload pages) | C |
| +0x40 | +0x48 | `const char*` name | C |

Bind flags (from the init code, which wins over SLOT_NAMES.md's guess): 1 VBV, 2 CBV, 4 IBV,
8 SRV, 0x10 RTV, 0x20 DSV, 0x40 indirect args / raw (I), 0x80 UAV; 0x300 forces SRV.

### 1.2 Common header

| Offset | Field | Conf |
|---|---|---|
| +0x24 | u16 allowed view mask | C |
| +0x26 | u16 views-created mask | C |
| +0x29 | u8 array size | C |
| +0x88 | refcount | C |
| +0xa0 / +0xa8 | per-resource view hash table: buckets, bucket count. Lookup 0x3da20 (hash 0x3dd70, compare 0x3e350, insert 0x3de80). Entry +0x20 = view object | C |
| +0xd0 | ResourceBuilder / device (its +0x2f0 is the allocator for view objects) | C |
| +0xd8 | owning process queue (its +0x10390 is the SHM view registry) | C |

### 1.3 Buffer (vtable 0x201860)

| Offset | Field | Conf |
|---|---|---|
| +0x50 | 16-byte CBV V# (built by 0x50500) | C |
| +0x70 | default VBV V# (16 bytes, +0x7c zeroed) or packed IBV | C |
| +0xc8 | default UAV view pointer | C |
| +0xf8 | CPU pointer = GPU pointer (guest VA) | C |
| +0x108 | GPU address | C |
| +0x110 / +0x114 / +0x118 | Gnm resource-register handles | C |

Vtable slots that touch memory (C): 39/41 `getAllocationInfo` 0x45080 returns
{gpu +0x108, size, size × mips}; 42 0x450b0 is the array form; **44 `write` 0x45100 = memcpy into
[+0xf8], clamped to the size**; **45 `map` 0x45120 returns [+0xf8] and the size**; 21 0x44ae0 =
rebind (re-registers views through 0x27db0).

### 1.4 Texture (vtable 0x201a10) and render target (0x201d70)

| Offset | Field | Conf |
|---|---|---|
| +0x70 | default RTV view pointer (when bind flag 0x10) | C |
| +0xc8 | default UAV view pointer (flag 0x80) | C |
| +0xf8 | **32-byte T#** (dword3 at +0x104 holds the type; RTV code tests it against 0xe0000000) | C |
| +0x118 | allocation | C |
| +0x120 | GPU address (what fork_backend.cpp reads today) | C (fork) |
| +0x128 / +0x12c / +0x130 | Gnm register handles | C |
| +0x134..+0x148 | u32 dimension and format fields read by slots 26–33 | C |

Texture move 0x3e920 changes the backing and re-registers every view (it calls 0x27db0). The
observer is **not** called on a move (C: no 0x400140 load in 0x3e920).

### 1.5 Depth target (vtable 0x201bc0)

| Offset | Field | Conf |
|---|---|---|
| +0xf8 | 0x34-byte DB register block (DSV creation copies +0xf8..+0x12c verbatim) | C |
| +0x140 / +0x144 / +0x148 | Gnm register handles | C |

### 1.6 Heaps and placed resources

createHeap (queue slot 20, 0xbd30) builds a 0x60-byte heap: vtables 0x201800/0x201838, +0x18 size
(default 0x10000), +0x20 type (1/2/3 → allocators builder+0x300/+0x2f8/+0x2f0), +0x28 name,
+0x40 device, +0x48 queue, +0x50 allocator, **+0x58 GPU base** (C). Placed variants (queue slots
22–28) put the resource at heap+0x58 + offset. ResourceBuilder slot 4 0x3ad40 makes local
CB/VB/IB/buffer views over a heap range (heap vtbl+0xb0 = GPU base) (C).

---

## 2. Views

Every view is allocated from `[res+0xd0]+0x2f0` (C), cached in the resource's own hash table
(1.2), and registered in the queue-wide SHM registry with `0x27db0(queue+0x10390, viewKey,
resource, viewDesc)` (C).

| View | Creator | Object | Contents | Conf |
|---|---|---|---|---|
| RTV | 0x3d4e0 | 0x40 bytes | CB register block built from the T# at res+0xf8 by 0x56190 (+0 base, +0x10 CB_COLOR_INFO, +0x3c w \| h<<16, slice range patched into +0xc) | C |
| DSV | 0x40570 | 0x34 bytes | copy of the depth object's DB block (+0x30 dims) | C |
| SRV (texture) | 0x3d380 / 0x3e4e0 "T#:SRV" | 0x20 bytes | T# | C |
| UAV | 0x3d6c0 / 0x3e4e0 "T#:UAV", "V#:UAV" | 0x20 bytes | T# or V# | C |
| Buffer CBV/SRV/VB | 0x43bb0 | object | V# from [res+0xf8] + viewDesc+8, size viewDesc+0x10, stride viewDesc+0x14 (0x50500 CB, 0x50530 typed/structured, 0x50370 VB) | C |
| IBV | 0x43bb0 | none: the key is the packed value `addr \| (stride!=2) \| count<<40` (same as op 32) | | C |
| Eboot-made entries | queue slot 30 0xc0f0 | | SHM insert plus a 16-byte label from slot 92 | C |

ViewDesc is 32 bytes and starts with a u16 view type (0x100/0x200 UAV kinds, 0x308 SRV family,
1 = raw buffer for map) (C).

### 2.1 The SHM registry (queue+0x10390)

Open-addressed hash map, linear probing `(key + i) % capacity` (C):

| SHM offset | Queue offset | Field |
|---|---|---|
| +0x08 | +0x10398 | values: 0x38-byte entries {+0 key, +8 **resource**, +0x10 32-byte ViewDesc, +0x30 u8 flag} |
| +0x10 | +0x103a0 | keys: u64 array |
| +0x18 | +0x103a8 | capacity (grows from table 0x6f620, "SHM::Keys"/"SHM::Values") |
| +0x20 | +0x103b0 | count |
| +0x2c | +0x103bc | max probe length |
| +0x48.. | +0x103d8.. | reader count, mutex +0x60, condvars +0x70/+0x78 (reader/writer lock) |

- Insert 0x27db0, remove 0x3fd30 (called by 0x3f610, which walks a resource's views on release;
  callers include the dtors 0x44e30/0x44ee0) (C).
- Readers: BeginRenderPass 0x33720 (RTV pointer → resource, to compare the clear color with
  res+0x30), queue slots 76/77/95 (0x14040, 0x10db0, 0x119b0) (C).
- Queue slot 78 0x11020 returns pointers to values, keys, capacity and max probe. The eboot's
  DeviceObserver caches them at eboot global 0xbcc18c0 (C, SLOT_NAMES.md). SLOT_NAMES.md calls these
  "submit counters"; they are the SHM table (C, this pass).

A view object lives until its resource is released (C). Its address is therefore a stable key for
the resource's lifetime.

---

## 3. Create, update, destroy

| Event | Where | Hook | Conf |
|---|---|---|---|
| Create (committed) | queue slots 11/12 → 0x13a30 | observer slot 0 at 0x13bb6 | C |
| Create (with data) | slots 14/16 → 0x282d0 / 0x13a30, then resource slot 44 write or 42+43 | observer slot 0 | C |
| Create (mapped, placed) | slots 18, 22–28 → 0xbce0 / 0xc0e0 → 0x28120 | observer slot 0 at 0x28291 (`onCreate(res, desc+0x40 name)`) | C |
| Upload page | 0x13750 → 0x13a30, name "Rc2::UploadBufferPage" | observer slot 0 | C |
| CPU write | resource slot 44 0x45100 (memcpy) | hook slot 44, or watch | C |
| Map / unmap | resource slot 45 0x45120; queue slots 19/29 0xbd10 → resource slot 43 | hook | C/I |
| Texture move | 0x3e920 | not observed: hook it or re-read +0x120 | C |
| Buffer rebind | resource slot 21 0x44ae0 | not observed: hook it or re-read +0x108 | C/I |
| Release | slot 38 0x3ef10, and 0x2a1a0, 0x2a4e0, 0x3f5c0 | observer slot 1 (`onDestroy(res)`) **before** the dtor (vtbl+0xc0) and free | C |

Release is immediate in the PRX (C). Any delay until the GPU is done must come from the eboot (I),
so the native side must keep its VkImage/VkBuffer alive for 3 frames after onDestroy.

The observer is the pointer at PRX data +0x400140, called as `[[obj]+0](obj, res, name)` and
`[[obj]+8](obj, res)`; return values are ignored (C). **createDevice 0x45970 overwrites it**: it
copies DeviceDesc+0xa8..+0xe7 into PRX globals 0x400108..0x400147, so 0x400140 = DeviceDesc+0xe0
(C). The eboot builds DeviceDesc in 0x5a36f10 and, when eboot byte 0xbcc1b00 is set, fills null hook
pointers with defaults; the observer default is eboot 0xa874e00, vtable 0xa664dc8 =
{ret, ret, xor eax,eax/ret, ret, ...}, a no-op (C). Only the PRX calls it (6 sites, slots 0 and 1).
A write at PRX load is therefore lost before the first resource exists. The same copy fills
0x400110/0x400118/0x400120/0x400130 from DeviceDesc+0xb0/+0xb8/+0xc0/+0xd0, and createDevice sets
0x400100 = its second argument+8 (the frame-data provider) and 0x400160 = DeviceDesc+0x80.

---

## 4. How records reference these objects

| Op | Record field | Points at | To resource |
|---|---|---|---|
| 2 BeginRenderPass | +0x13: 8 × u64 RTV pointers; +0x53 DSV pointer; +0x5b per-target flags (bit0 clear); +0x67 clear colors | 0x40-byte CB block / 0x34-byte DB block | SHM[ptr].resource (C) |
| 29 VertexBufferViews | +4.. u64 pointers to prebuilt V# pairs | buffer view objects | SHM (I) |
| 31 VertexBufferTable | +3 table object; [obj+0x48] table address | binding table | object (C) |
| 32 / 33 IndexBufferView(Desc) | +3 packed `addr\|(stride!=2)\|count<<40` | | SHM key = packed value (C for IBV insert) |
| 35 / 38 local constants | +3 value: bits 0–3 frame tag, 4–45 address, 48–63 dword count | upload page | address range (section 5) |
| 36 descriptor tables | handle = (heap, page = list id, offset) | shaderVisibleBindings copy of the list's chunk chain | chunk chain entry = view pointer → SHM (C) |
| 37 permanent tables | BindingTable object (queue slot 9 0x38bb0), address at +0x48 | long-lived table | open |
| 17 / 18 / 19 copies | +3 dst, +0xb src resource pointers | resources | direct (C) |
| 41 ResourceTransition | resource pointers | resources | direct (C/I) |

**Op 36 detail (C).** At execute, 0x39d10 takes `[list+0x44] × 32` bytes from
FrameData.shaderVisibleBindings (+0xf30, 16 MB, `lock xadd` on +0xf38), stores the base in
heapState+0x30[list id = list+0x3a], and copies each 32-byte descriptor from
`*ptr` for every ptr in the chunk chain at list+0x98 (node {+0 ptrs, +8 count, +0x10 next}).
Samplers: `[list+0x4c] × 16` bytes from +0xf48, chain list+0xa0. So **table slot k of list L is
view pointer k of L's chain**, and a handle's offset / 32 is k (I for the handle encoding; see
STAGE3_LAYOUTS.md 4).

Draws then copy descriptors out of the bound tables into a per-draw flat table (ApplyResourceMeta
list D, STAGE3_LAYOUTS.md 3). The fork today sees only those copied T#/V# bytes and resolves them
through BindResources → texture cache.

---

## 5. Per-frame constant data (op 35/38)

- **Producer (eboot, C):** 0x8d06eb0, about 8 inlined sites in 0x5acf940 (0x5ad06f3–0x5ad076a),
  G4GPU::vf43 0x5c01070. Per request: `bytes = (size+63)&~63`; if
  `used + bytes + 0x40 > cap` refill (0x5a339e0: release the page, acquire a new one); value =
  `(gpu + off) | (list[+0x30] & 0xf) | ((size << 46) & 0x3fff000000000000)`. CPU writes the data
  at once. A range never straddles pages and is at most 0xfffc bytes.
- **Pages (PRX, C):** manager at queue+0x1a0 (vtable 0x2021f0; slot 0 acquire 0x13e10, slot 1
  release 0x13f10, partial list queue+0x1a8, threshold 0x100), pool at queue+0x138 (vtable
  0x200e00). allocPage 0x13750 makes a committed buffer "Rc2::UploadBufferPage" (bind 0x14f, heap
  kind 1, align 0x100) and maps it. Page record 0x38 bytes: +0 cpu, +8 gpu (equal), +0x10 resource,
  +0x18 base, +0x20 link, +0x28 used, +0x2c cap, +0x30 oversized.
- **Page size:** device+0x40 = DeviceDesc+0x38 = BaseDisplaySettings+0x68
  RenderCore2UploadPageSize. Runtime value not in the static image (open; read it with the tracer).
- **Lifetime (C):** 3 frames in flight (eboot writes 3 at 0x5a385a8). beginFrame (queue slot 6,
  0xb480) picks FrameData = counter % 3 and calls retireFrame 0x39790 → 0x12530, which sets used = 0
  and returns that frame's pages to the pool. The PRX does no GPU wait first (device+0x7c = 1);
  pacing comes from G4GPU (I). G4GPU::vf11 releases the per-thread pages right before queue slot 8.
- **Consequence:** data for frame C is final at slot 8 of frame C and is reused only after
  beginFrame of C+3. Copy at slot 8; never watch those pages.
- **Reaching the pages at slot 8 (C):** from the queue (`this` of slot 8): manager mutex
  queue+0x1c8; this frame's pages = list *(queue+0x1b0) (full pages, = FrameData+0x1d0) plus list
  queue+0x1a8 (partly used pages), linked by page+0x20; pool free list queue+0x140; page size
  queue+0x148; current FrameData queue+0x228. Copy `[cpu+base, cpu+base+used)` per page.
- An op 35 V# covers only its range (at most 0xfffc bytes), never a whole page (C). An 8–16 MB
  buffer seen in ObtainBuffer is the fork's cache merging ranges, or the 16 MB shaderVisibleBindings
  heap (I; see assist/ANSWER_Q11.md 3).
- LocalAllocatorPs4 (FrameData+0x1c0) and manager 0x2021b8 are not on the op 35 path (C for
  structure, I for unused).

---

## 6. Hook and bind plan

### 6.1 Native resource table (replaces guest-address lookups)

1. **After createDevice** (at the first queue slot 6 call, or when createProcessQueue 0x2b030
   returns; never at PRX load), read PRX+0x400140 (module base + 0x400140 = data segment base +
   0x140, in BSS), keep it, and write a pointer to a native observer. Its vtable needs at least 4
   entries to match the eboot's: 0 `onCreate(this, res, name)`, 1 `onDestroy(this, res)`, 2 return
   0, 3 no-op, all `PS4_SYSV_ABI`. Forward each call to the saved object. Calls come from any thread
   that creates or releases resources, so keep them short and lock-light and queue the Vulkan work
   for slot 8. Seed resources created before the install from the upload-page lists (5) and by
   reading `res+0x20/+0x108/+0x120` on first bind.
   Alternatives: patch DeviceDesc+0xe0 before the eboot calls createDevice (eboot 0x5a38281 stores
   it), or hook the tails of 0x13a30 and 0x28120 and the head of 0x3ef10 (and 0x2a1a0, 0x2a4e0,
   0x3f5c0).
2. `onCreate(res, name)`: read `res+0x20`.
   - Buffer: {gpu +0x108, size +0x0c, stride +0x18, bind +0x1c, kind +0x1f}. If the name is
     "Rc2::UploadBufferPage", mark it **ring-backed** (never protect, never ObtainBuffer).
   - Texture / RT: T# at +0xf8, gpu +0x120, mips +0x16, array +0x29, format +0x1e.
   - Depth: DB block at +0xf8.
   - Insert `NativeResource` into a map keyed by the RC2 pointer, and for buffers into an interval
     map keyed by GPU range (only needed for op 35 and raw addresses).
3. `onDestroy(res)`: drop its views from the view cache (6.2), move its VkImage/VkBuffer onto the
   retire list of the current native frame (freed 3 frames later), remove it from both maps.
4. Hook 0x3e920 (texture move) and 0x44ae0 (buffer rebind), or compare `res+0x120` / `res+0x108`
   with the cached value on first use each frame, and rebuild if they differ.

### 6.2 Per-view cache (the 9 µs/draw target)

Key: the view pointer (or the packed IB value). Value: {NativeResource*, VkImageView or
{VkBuffer, offset, range}, layout/state}. Filled on first use from `SHM[ptr]` (read the 0x38-byte
entry: resource +8, ViewDesc +0x10) or, cheaper, by hooking 0x27db0 to insert into a native
`std::unordered_map` at the same time. Cleared per resource in onDestroy, or by hooking 0x3fd30.

- **Op 2:** RTV/DSV pointers → cache → color/depth attachment views. No CB/DB register decode,
  no FindImage. The 0x40/0x34 register blocks stay useful only for format/size checks.
- **Op 36:** at slot 8, for each list walk `list+0x98` once and build `viewPtr[k]` for its page.
  A handle (page, offset) then gives `viewPtr[offset/32]` → cache. ApplyResourceMeta list D
  (STAGE3_LAYOUTS.md) says which slots each draw copies, so the per-draw work becomes "look up k,
  write one descriptor".
  Simpler alternative if the chain walk is awkward: key a cache on the 32-byte T#/V# bytes
  themselves. They are deterministic per view, so hits need no FindImage; evict on onDestroy by the
  view bytes recorded at insert.
- **Op 37:** long-lived BindingTable objects: cache one descriptor set per table object and
  invalidate when the table's contents change (writer not mapped yet: open).
- **Op 29 / 32 / 33:** view pointer or packed IB key → cache → `{VkBuffer, offset}`.
- **Ops 17–19, 41:** resource pointer → NativeResource directly (what `ResolveResource` in
  fork_backend.cpp already does by kind, minus FindImageFromRange).
- Cache Vulkan descriptor sets per (pipeline, bound table set), as STAGE3_LAYOUTS.md 4 suggests.

### 6.3 Constants and CPU-written buffers (removes SynchronizeMemory re-protect)

- **Op 35/38:** at slot 8, for each record decode `addr = v & 0xfffffffffff0`,
  `bytes = (v >> 48) * 4`, check the tag against list+0x30, memcpy into a 3-deep native upload ring,
  dedupe by value within the list. Bind ring offsets. Size the ring from the tracer's per-frame sum
  of `used` over the pages on FrameData+0x1d0.
- **Buffers written through resource slot 44:** hook 0x45100 and mark the written range dirty;
  upload at the next slot 8.
- **Mapped buffers (slot 45) with CPU-visible kind:** either import the guest pages as a host-visible
  VkBuffer (VK_EXT_external_memory_host; GPU reads guest memory directly, no copy and no
  protection), or copy the dirty range at unmap (slot 43) and at slot 8. Pick by what the tracer
  shows these buffers are.
- Everything else (GPU-only textures and buffers) needs no CPU tracking at all once it is created
  from the resource table: initial data arrives through createResourceWithData / slot 44 / copies.

### 6.4 What fork_backend.cpp changes (no code written here)

| Interface | Today | Stage 2 |
|---|---|---|
| ResolveColorTarget(cb_block) | CB block → ImageDesc → tc.FindImage | RTV pointer from op 2 → view cache |
| ResolveDepthTarget(db_block) | DB block → FindImage | DSV pointer → view cache |
| ResolveBuffer(gpu, size, written) | BufferCache::ObtainBuffer | ring offset (op 35) or resource interval map |
| ResolveResource(rc2, written) | +0x20 kind, then FindImageFromRange(+0x120) | NativeResource map by pointer |
| Draw T#/V# binds | rasterizer.BindNativeDraw → BindResources | view-pointer cache (6.2), no texture-cache lookup |

---

## 7. Tracer checks before building

1. Value of PRX+0x400140 after createDevice (expected eboot 0xa874e00, the no-op observer), and the
   absolute address the install writes.
2. Runtime RenderCore2UploadPageSize and the per-frame sum of upload-page `used`.
3. Count of SHM entries over a match, and how many distinct view pointers a gameplay frame uses.
4. For a few op 36 handles, check `handle offset / 32 == k` against the chain at list+0x98.
5. How often 0x3e920 (texture move) and 0x44ae0 (buffer rebind) run in gameplay.
6. Which buffers are mapped through slot 45 and written while the GPU may read them.

## 8. Open

- Op 37 table writer and invalidation.
- Whether op 29 pointers are always SHM keys (only shown for op 2 and IBV so far).
- Whether G4GPU temp buffers on upload pages are ever GPU-written (bind mask 0x14f allows UAV).
- Desc template 0x66b80 fields not decoded (page alignment).
- The cause of the live crash at eboot 0x64ed23f (replay/state-stream job code, null list head);
  no link to RC2 found (assist/ANSWER_Q11.md 1).

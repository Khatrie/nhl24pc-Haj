# Answer to Q11 (resource observer crash, and reaching the upload pages)

Static analysis, 2026-12-14. C = read in code, I = inferred. Offsets are image-relative
(PRX base 0, eboot base 0 as in nhl24_functions_v2.txt).

## 1. Why the observer install at load did nothing, and what crashed

**The PRX overwrites +0x400140 when the device is created (C).** PRX function 0x45970 (createDevice,
string "DevicePs4") starts by copying 64 bytes of the eboot's DeviceDesc into PRX globals:

```
45970: vmovups ymm0, [rdi+0xa8] ; vmovups ymm1, [rdi+0xc8]
       vmovups [0x400108], ymm0 ; vmovups [0x400128], ymm1
```

So PRX+0x400108..+0x400147 = DeviceDesc+0xa8..+0xe7, and **PRX+0x400140 = DeviceDesc+0xe0**. It
also sets 0x400100 = arg2+8 (the frame-data provider, used by beginFrame slot +0x50) and
0x400160 = DeviceDesc+0x80 (allocator).
A pointer written at PRX load is replaced here, before any resource exists. That matches "no
upload-page create logged": the native observer was never called.

**What the eboot puts there (C).** The eboot builds DeviceDesc in 0x5a36f10 (desc at rsp+0x280).
When the byte at eboot 0xbcc1b00 is set, it fills null hook pointers with defaults (0x5a381f2..
0x5a38281):

| DeviceDesc | PRX global | Default object | Vtable |
|---|---|---|---|
| +0xb0 | 0x400110 | 0xa874de0 | 0xa664ce8 |
| +0xb8 | 0x400118 | 0xa874de8 | 0xa664d48 |
| +0xc0 | 0x400120 (called in createDevice with name strings) | 0xa874df0 | 0xa664d70 |
| +0xd0 | 0x400130 | 0xa874df8 | 0xa664d98 |
| **+0xe0** | **0x400140 (observer)** | **0xa874e00** | **0xa664dc8** |

Mapping: `PRX global = 0x400108 + (desc offset − 0xa8)`.
The default observer 0xa874e00 is a no-op: vtable 0xa664dc8 = {0x8cd4bf0 `ret`, 0x8cd4c00 `ret`,
0x8cd4c10 `xor eax,eax; ret`, 0x8cd4c20 `ret`, ...} (C). The eboot also keeps its own 64-byte copy at
eboot 0xa874da0.

**Only the PRX calls it, only slots 0 and 1 (C).** The six loads of 0x400140 are 0x13bb6 (0x13a30
committed create), 0x28291 (0x28120 mapped/placed create): `[[obj]+0](obj, res, name)`; and
0x3ef1a, 0x2a1aa, 0x2a4ee, 0x3f5ce (releases): `[[obj]+8](obj, res)`, before the dtor. The return
values are not used.

**The crash at eboot 0x64ed23f is not in the graphics code (C for the site, I for the cause).** It is
in function 0x64ed180 (called from 0x64e1160 and 0x64f5db0), in the replay/state-stream job code
(neighbours: ReplayBundle 0x64ea4b0, StateStreamReplay 0x64f2230; 0x64f5db0 uses the strings
"rplyEnableJob"/"rplyWaitJob"). The faulting instruction is `mov rcx, [r15]` with
`r15 = [r13]`, a list head that was null. Nothing there reads PRX+0x400140 or the eboot's observer.
Since the observer was overwritten before use, the likely causes are:
1. The write went to the wrong address. 0x400140 is image-relative: PRX data segment vaddr is
   0x400000 (filesz 0x100, memsz 0x5710), so the target is **module base + 0x400140**, which is
   **data segment base + 0x140** in BSS. Using "data segment base + 0x400140" lands outside the
   module and could corrupt other guest memory. Log the absolute address written.
2. Another change in the same build. Rerun that build without the observer write to check.

### Safe install

- Install **after** createDevice: at the first queue slot 6 (beginFrame) or at createProcessQueue
  (0x2b030) return, not at PRX load.
- Read the current value (the eboot's 0xa874e00 or whatever it passed), keep it, write your object.
  Forward every call to the saved object after your own work.
- Object shape: `{vtable*}`, vtable with **at least 4 entries** to match the eboot's:
  0 `onCreate(this, res, const char* name)`, 1 `onDestroy(this, res)`, 2 return 0, 3 no-op.
  All PS4_SYSV_ABI, `this` first.
- Calls come from any thread that creates or releases resources (streaming, render, job threads),
  sometimes with PRX locks held. Make both slots lock-free or use a short private lock, and don't
  call Vulkan or the PRX from inside them. Queue the work for slot 8.
- Resources created before the install are missed. Seed the table at install by walking the upload
  pages (section 2), and fall back to `res+0x20/+0x108/+0x120` reads for anything unknown at bind.
- If you would rather not touch the global: patch DeviceDesc+0xe0 in the eboot's desc before the
  createDevice call (eboot 0x5a38281 stores it), or hook PRX 0x13a30 (tail) and 0x3ef10 (head).

## 2. Reaching the upload pages at runtime

Everything hangs off the **process queue** (the `this` of every queue slot call, so slot 8's rdi) (C):

| Queue offset | What |
|---|---|
| +0x1a0 | page manager (vtable 0x2021f0); its mutex at +0x28 → **queue+0x1c8** |
| **+0x1a8** | partly used pages of this frame (linked by page+0x20) |
| **+0x1b0** | pointer to the current frame's retire list (= &FrameData+0x1d0): full pages released this frame |
| +0x138 | page pool (vtable 0x200e00); free list at **+0x140**; **page size at +0x148** |
| +0x218 | frame counter; +0xe0 = frames in flight (3) |
| +0x228 | current FrameData (0xf78 bytes; from the eboot provider 0x400100 slot +0x50) |

Page record (0x38 bytes): +0 cpu, +8 gpu (= cpu), +0x10 RC2 buffer resource, +0x18 base offset (0
for pool pages), +0x20 next, +0x28 u32 used, +0x2c u32 cap, +0x30 oversized flag.

**At slot 8 (C/I):** G4GPU::vf11 releases every thread's current page just before slot 8, and the
end-of-execute splice (0x38b13) moves queue+0x1a8 onto *(queue+0x1b0) afterwards. So at slot 8,
**this frame's pages = list *(queue+0x1b0) ∪ list queue+0x1a8**. Pages start each frame with
used = 0, so for each page copy `[cpu + base, cpu + base + used)`, under the manager mutex at
queue+0x1c8. Those bytes are final, and the guest reuses them only after beginFrame of frame C+3.

## 3. Does the shader's V# cover the whole page? No (C)

Op 35/38 V#s are built per range by ApplyResourceMeta list C (0x50500): base =
`value & 0xfffffffffff0`, size = `(value >> 46) & ~3`, at most 0xfffc bytes (STAGE3_LAYOUTS.md 3,
step 4). So an 8–16 MB read-only ObtainBuffer is not one op 35 V#.

### 3.1 The hot 8–16 MB buffer (update 2026-12-14)

The laptop ruled out the upload pages and `shaderVisibleBindings` (FrameData+0xf30). What the static
images say about other buffers of that size:

- **The PRX makes none of its own (C for the callers of 0x13a30, I that no other path does).** Its
  committed buffers are upload pages (0x13750), the per-frame
  FrameData heaps (shaderVisibleBindings 16 MB, samplers) and what the eboot asks for through the
  device's createBuffer slots (0xbbc0, 0xbc80, 0xc030, 0x282d0 → 0x13a30). So the buffer is an
  eboot request, and createBuffer passes its name to the observer (C: `onCreate(obj, res,
  desc+0x40)` at 0x13bb6).
- **Eboot candidates (I, sizes not in the static image):**
  1. Frostbite's frame-resource allocator: settings `FrameResourceSegmentSize`,
     `FrameResourceNonSegmentSize`, `FrameResourceSegmentTresholdReleaseSize` (strings 0x93559f8,
     0x9355a85, 0x9355a11; reflection registration 0x5b7ac3b/0x5b7b998). Per-frame dynamic vertex,
     index and constant data that is bound by address, which fits a large, read-only, CPU-rewritten
     buffer.
  2. Dynamic geometry rings, e.g. the decal ring (`RingBufferSizeInVerts` 0x905db97, used next to
     `DecalLifeTime_RingBuffer`).
  3. Instance-data streams (`ObjectTransform4x3InstanceData` and similar).
  None of these sizes is a literal in code near buffer creation (searched for 6, 8, 10, 12, 16 MB
  immediates in allocator/ring functions: only BugSentry 6 MB and DynamicAds 16 MB, both CPU-side).
- **How to settle it in one run:** the Stage 2 branch (`claude/stage2-native-allocator`) logs, with
  `NHLPORT_STAGE2_ALLOC=1`, every bind of 8 MB or more once per buffer:
  `Stage 2: N MB read-only bind at 0x... is in "<name>" (RC2 ...: gpu ..., N MB, bind ..., heap ...)`
  or `... is in no RC2 buffer of 1 MB or more`. The name is the eboot's own label for it. If it says
  "no RC2 buffer", the range is not an RC2 resource at all (eboot memory bound directly), which
  points at candidate 1 or a CPU heap.

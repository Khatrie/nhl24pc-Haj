# Native G4GPU backend (draft for Nhl24)

This replaces the packet writers of EA's legacy G4GPU render path in the eboot (the "Gnm
context" with 138 virtual slots) with native code. G4GPU passes keep calling the same slots;
the slots that used to write PM4 now record plain ops that the GPU thread runs straight on the
fork's Rasterizer. No packet is written or parsed for that work.

Written from static analysis of eboot 1.00 on the most current branch
(`claude/project-thread-2isqiy` @ 9041df5; first drafted at f2cdae0). Nothing here has run on a GPU yet.

## What is native in this draft

| Slot | What it does | Native version |
|---|---|---|
| 114 dispatch | flush bindings, commit table, DispatchDirect, counter read-back, auto-sync | `Slots::Dispatch` -> OpDispatch |
| 115 dispatchIndirect | same, args from a buffer | `Slots::DispatchIndirect` -> OpDispatchIndirect |
| 119 / 120 / 121 | wait-idle drains (EOP + WAIT_REG_MEM) | OpBarrier WaitIdle (no CPU wait) |
| 122 / 123 | cache flushes and barriers | OpBarrier Pending |
| 60 / 61 | DCC / FMASK / depth decompress draws | nothing to do: the fork never stores these compressed |
| 131 | user SRT data into user SGPRs | host user-SGPR shadow |

All other slots that only write CPU state (setShader 112/113, setConstants 103, SRV/sampler/UAV
setters 104-108, blend/depth/viewport setters 56-59 and 73-85, markers) keep running as the
engine's own code. They fill the binding block that the native flush reads, so no state is
duplicated.

Coverage against the 89 passes in `analysis/passes.json`:
- All 181 dispatch sites in 59 passes go through 114/115, so every G4GPU compute dispatch is
  native. This includes the hottest passes (hair: ranks 1, 2, 4, 7, 8; the voxel volume pass;
  CTAO; AO blur; crowd offsets).
- 33 passes are native from start to end. 36 more run their dispatches natively but still call
  a packet slot for render targets (50/53), clears (54), copies (31/33/36-38), mips (41),
  queries (42-44), MSAA state (109/110) or microcode copies (133).
- The 39 draw sites (slots 64-68) and those packet slots are the next stage (see "Not yet
  native").

## How it fits the fork

```
engine job thread                          GPU command thread (Liverpool)
-----------------                          ------------------------------
slot 114 (native)                          ...PM4 from slots not yet native...
  native flush: barriers, samplers,        NOP 0x68750790 {batch id, generation}
  SRVs, UAVs, constants, counters  ---->     RunNativeBatch -> ForkDevice
  native LCUE commit: table in guest           Dispatch: ComputeProgram from the op,
  ring memory, user SGPRs on the host            Rasterizer::DispatchDirect()
  BatchPool::Append(OpDispatch)                Barrier: nothing (resource tracking)
  -> one NOP per run of native ops             GdsCounters: FillBuffer/CopyBuffer on GDS
```

- **Order is kept exactly.** Each run of consecutive native ops gets one 5-dword NOP in the
  context's own command buffer (dcb gfx+0xe8, or ccb gfx+0xc0 on the compute context). Slots
  that still write packets end the run. The GPU thread runs the batch when it reaches the NOP,
  i.e. where the packets would have run.
- **The table still lives in guest memory.** Shaders read their sharps through the flat
  table, and the fork's recompiler reads them the same way, so the LCUE table is built in the
  engine's own ring (same allocator, same grow callback). Only the user SGPRs move to a host
  shadow, because nothing but the dispatch needs them.
- **The fork's dispatch path is reused.** `ForkDevice` fills a `ComputeProgram` from the op,
  swaps it in for the call and puts the queue's own registers back, so pipeline lookup,
  resource binding and the bind thread behave exactly as for a packet dispatch.
- **Barriers cost nothing.** The fork already orders work by resource tracking, so PS4 cache
  operations and wait-idle drains have no Vulkan work left (see check T5).
- **Labels and waits** (OpWriteLabel / OpWaitLabel) are ready for the copy and kick-off slots.
  A batch blocked on a wait yields the queue and resumes at the same op.

## Files

| File | Purpose |
|---|---|
| `src/g4_guest.h` | guest memory access and guest calls |
| `src/g4_layout.h` | every offset used, each marked (C) read in code or (I) inferred |
| `src/g4_ops.h` | the op records and the NOP format |
| `src/g4_shader.*`, `src/g4_pass_table.inc`, `src/g4_passes.h` | Gnmx CS shader decode, shader ids and names, pass table (generated) |
| `src/g4_lcue.*` | native constant engine (graphics LCUE and compute CCUE layouts) |
| `src/g4_recorder.*` | batch pool and NOP writing |
| `src/g4_context.*` | the native slot bodies and the native compute flush |
| `src/g4_exec.*` | batch execution behind an abstract `Device` |
| `src/g4_install.*` | vtable install with a per-slot check against eboot 1.00 |
| `bridge/fork_g4_device.*` | the fork's `Device` (Liverpool + Rasterizer) |
| `patches/0001-native-g4gpu-hookup.patch` | NOP handling in both queues, batch reclaim at flip, install at load, CMake list |
| `tests/test_g4.cpp` | host tests, no GPU or game files |
| `tools/gen_tables.py` | regenerates `g4_pass_table.inc` from `analysis/passes.json` |
| `analysis/` | the decode this is built on (slots, passes, frame resources) |

## Build

From the fork root, on the most current branch:

```
mkdir -p src/video_core/renderer_vulkan/native_g4/bridge
cp <g4gpu_native>/src/* src/video_core/renderer_vulkan/native_g4/
cp <g4gpu_native>/bridge/* src/video_core/renderer_vulkan/native_g4/bridge/
git apply <g4gpu_native>/patches/0001-native-g4gpu-hookup.patch
```

On branch `claude/g4gpu-native`, `<g4gpu_native>` is `native/g4gpu`. The patch applies cleanly
on 9041df5 and sits next to the RC2 native IR NOP case (payload 0x68750900; ours is 0x68750790).

Then build as usual. The install runs once after the eboot is relocated and logs
`native G4GPU: N slots patched, M mismatched`. Expect 20 patched, 0 mismatched; any mismatch
leaves every slot as it was.

Host tests (from `tests/`):

```
g++ -std=c++20 -I../src test_g4.cpp ../src/*.cpp -o test_g4 && ./test_g4
```

## What was checked here

- clang 18 and gcc 13 compile every `src/` file with `-Wall -Wextra` and no warnings.
- The bridge, the patched `liverpool.cpp` and the patched `linker.cpp` compile against the
  fork's real headers (clang 18, `-fsyntax-only`, C++23); the bridge also with gcc 13.
- Host tests pass under gcc (ASan + UBSan) and clang: shader id hash, CS shader decode, LCUE
  placement (shadow and user SGPR), commit pointers, ring grow, the compute engine layout, NOP
  format and batch split, blocked-wait resume, a full slot-114 dispatch through a fake context
  (barrier, UAV flush with class check, frame stamp, table in the ring, user SGPR pointers,
  shader registers, auto-sync), user SRT data, and an install refused on a wrong image.
- The 20 vtable entries the install expects were read from the relocated eboot image and match.

## What needs a live check (tracer)

Each is marked (I) in the code.

- **T1** Install log shows 20 patched / 0 mismatched.
- **T2** Batch stats (`BatchPool::GetStats`, `GetExecStats`, `GetSlotCounters`): stale NOPs
  and reclaimed batches stay 0 in a normal match; `record_failed` stays 0.
- **T3** The compute context's ccb (gfx+0xc0) has the same CommandBuffer field layout as the
  dcb (cmdptr +0x10, end +0x08, reserve callback +0x18/+0x20).
- **T4** The compute context's flush helpers (0x5c16a70, 0x5c17180, 0x5c17480, 0x5c176e0,
  0x5c16db0) match the graphics ones apart from the CCUE at gfx+0x100 and the counter GDS base
  (dword 8). The counter function 0x5c16c10 was read; the others were not.
- **T5** No hazard is missed with barriers as no-ops: watch for a compute write later read as
  indirect dispatch args or as an index/vertex buffer by a packet draw.
- **T6** Decompress slots 60/61 as no-ops: no visual change on surfaces the engine fast-clears
  (eliminate-fast-clear path in 60), and depth reads after 61 look right.
- **T7** The texture SRV path skips the engine's resource tracker (0x5bf3560). Check nothing
  in slot 130's kick-off depends on G4GPU compute uses.
- **T8** Slot 115's args buffer address comes from its vf 0xd0 (argument order (I)).
- **T9** COMPUTE_RESOURCE_LIMITS, which the compute context sets per dispatch, is dropped.
- **T10** No engine-code CS commit runs after a native one (slots 116/117 are the only guest
  users of the CS commit and no pass in `passes.json` calls them). If one shows up, set the CS
  dirty bytes before calling it.

## Not yet native (next stage)

- Draws 64-68 and render targets 50/53: `OpDraw` is drafted; the plan is to capture the
  Gnm::RenderTarget (0x40 B) and DepthRenderTarget (0x34 B) blocks slot 50 builds and resolve
  them through `ForkBackend::ResolveColorTarget/ResolveDepthTarget` (same layouts (I)).
- Clear 54 (`OpClear` drafted), copies 31/33/36-38/132, mips 41, microcode 133, queries 42-44,
  MSAA 109/110, resets 17/18. These still write packets, which only ends the current batch;
  they stay correct.

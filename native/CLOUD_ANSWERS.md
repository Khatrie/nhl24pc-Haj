# Answers from the cloud side (static analysis of eboot 1.00 and Engine.Render.Core2.PlatformPs4.prx)

This file holds answers to the questions that are still open in native/QUESTIONS_FOR_CLOUD.md,
newest last. Addresses are image-relative (eboot base 0, PRX base 0). C = read in the code,
I = inferred. When the laptop has used an answer, its facts move into
native/NATIVE_DRAW_PATH_PLAN.md ("Game-side facts") and the answer is removed here.

## Where the earlier answers are

- Q1-Q26 and the extra notes (SharedVectorBuffer writer, the Q17-Q23 review, the flash note, the
  image memory plan) are condensed into native/NATIVE_DRAW_PATH_PLAN.md, "Game-side facts", with
  corrections applied (newest wins). The image memory plan is kept whole there.
- Full text of every earlier answer, with tests and "could not confirm" lists:
  `git show 13e45b96:native/CLOUD_ANSWERS.md` (search for "Q17", "Q23 addendum", "Image memory
  plan" and so on).

## Open answers

### Q27: how a draw's resource table is built (answered 2026-12-16, against tip 2ae8cefa)

Short answer: the per-draw flat table is a pure function of three things: the pipeline's
ApplyResourceMeta program (built once in createPipeline, never rewritten), the 8-byte shadow values
of the ranges that program reads (set by ops 35/36/37 and kept across pipeline changes), and the
bytes those shadow values point at when the list executes. The RC2 path never writes an arbitrary
T#/V#/S# per draw. But the 32-byte descriptors behind an op 36 table are copied from eboot wrapper
objects (`obj+0x148`), not from RC2 view objects, so the stable identity is the wrapper pointer,
not the handle. A native draw can bind by (pipeline layout, wrapper pointers, op 35 address and
size as dynamic offsets) and stay exact.

#### 1. ApplyResourceMeta: the exact algorithm (C)

Built in the createPipeline worker 0x15f60: allocated at 0x18faa (tag
"PipelinePs4::ApplyResourceMeta"), stored to `pipeline+0x60` at 0x18fdd, header bytes written
0x18fe8-0x19027, list pointers cached at `+0x1c8` template, `+0x1d8` A, `+0x1d0` B, `+0x1e0` C,
`+0x1e8` D, `+0x1f0` E, `+0x68` end (empty lists zeroed 0x19214-0x1926c). In 0x15f60 the only
write of `+0x60` is 0x18fdd; no other writer was found in the PRX dump. So the program is fixed for
the pipeline's life (C for the PRX; eboot writes to PRX pipeline memory not checked, I).

Records are made per shader resource by the kind 3 element handler 0x19920 (jump table 0x67310).
Each shader resource (`block+0x300+10*i`: +0 position in 16-byte units, +2 type, +4 register, +5
kind, +8 fixed flag) is matched against the BindingSignature: a range matches when its stage mask
is -1 or has `1<<shaderKind`, the entry type is equal (3 and 4 interchange) and the register lies
in [base, base+count). The slot is `register-base+tableOffset`. No match gives range 0xff, slot
0xffff. Then:

- fixed resource: E record, the 16 bytes at `pipeline+0x1b8`. Those 16 bytes are a V# built once at
  0x1a1aa (0x50500, size 0x24) over a small per-pipeline buffer at `+0x180` filled by 0x58090. A
  per-pipeline constant, not per draw.
- matched entry type 4 (root constant buffer): C record {u16 dwordOff, u8 range}. Per draw,
  0x50500 builds a V# from the op 35 shadow value: address = value & 0xfffffffffff0, size =
  (value >> 46) & ~3, stride 16, dword3 0x20077fac.
- resource kind 1 (buffer): D record {off, slot*2, range, count16 1}: 16-byte V# from a 32-byte slot.
- kind 2 (texture): D record {off, slot*2, range, count16 2}: the full 32-byte T#.
- kind 3 (sampler): D record {off, slot, range, count16 1}: 16-byte S# from the sampler heap.

Per draw, 0x65aa0 (called from the draw handlers 0x64100, 0x64220, 0x64300, 0x64410 and from
0x64500, 0x64710) reads the header at `[pipeline+0x60]`: byte 0 N template dwords (0 means no meta,
return), bytes 1-5 the counts of A..E, u16 at +8 total dwords. It reserves total*4 bytes in the DCB
(`[dcb+8]-[dcb+0x10]` check, overflow through `[dcb+0x18]`), copies the template, then:

- A: `block[a] = shadow[q & 0xff] + (q >> 8)` (a pointer into a bound range, see part 5).
- B: `block[b] += T` (T = the table start, self-relative pointers).
- C: V# from an op 35 value, as above.
- D: copy count16 x 16 bytes from `shadow[range] + slot16*16` into the table.
- E: copy the 16 bytes at `pipeline+0x1b8`.

`shadow` is `encoder+0xa28` (32 ranges x 8 bytes). So every word in the table comes from the
template, the pipeline's fixed V#, an op 35 value, or a copy out of memory an op 36/37 handle
points at. There is no path in 0x65aa0 for the CPU to put an arbitrary descriptor into one draw (C).
G4 draws that go through the eboot's own G4 context commit (0x7c89f00) do not use 0x65aa0 at all
(I, from the earlier G4 notes; not re-read for Q27).

#### 2. Is (pipeline, op 36 handles, op 35/38 values) an exact cache key? (C, with the gaps marked)

Within one list, yes for the table's contents, with two corrections:

- The key is the shadow values of the ranges the pipeline reads, not "the handles set since the
  pipeline". The Pipeline handler 0x64f50 stores `encoder+0xb28` and does not clear the shadow, so
  a range bound before a pipeline change still feeds the next pipeline (C). The encode loop 0x394b0
  clears only the bound pipeline (`+0xb28/+0xb30`) at list start.
- Handles are not stable identities. Op 36 (0x65320) decodes: bit 0 heap, bits 13-24 page, offset
  `(v >> (36+heap)) & (heap ? 0x7fffff0 : 0xfffffe0)`, address
  `[[encoder+0x958+heap*8] + page*8] + offset`. `encoder+0x958` is `queue+0x2b8` (heap 0) and
  `+0x960` is `queue+0x82b0` (heap 1), copied from the context built at 0x394b0. The page entry is
  filled at list start by 0x39d10 with this list's freshly reserved base in shaderVisibleBindings
  (`FrameData+0xf30`, lock xadd on `+0xf38` of `list+0x44` x 32 bytes; samplers `+0xf48/+0xf50`,
  16 bytes). The writers in the eboot (byte search for `shl r64, 0x29`: 0x8d06c00, the main mesh
  encoder 0x5acf940 at 0x5ad1385, 0x5ad392b, 0x5ad3b22, plus 0x63be8d0, 0x63bf1e0, 0x6d7ea50) build
  handles as `k<<41 | count<<25 | page | heap`, with k a running counter on the list (`[list+0x44]`
  += 4 at 0x8d06c00). So the same texture gets a different handle in every list and frame.

What a table slot holds: 0x39d10 copies 32 bytes from `*ptr` for each pointer in the chain at
`list+0x98` (nodes {+0 ptrs, +8 count, +0x10 next}; samplers chain `list+0xa0`). The eboot fills
those pointers with `obj+0x148`: at 0x5acf940 each binding record {type, slot} picks an object from
`[[r8+0x28] + idx*8 + 8]` (idx from the table at 0xb95d790) or from the per-view objects
`[r8+0x1c8]+0x188..0x1b0` (jump table 0x8f7a03c), and stores `obj+0x148`; unused slots get a default
pointer first. `+0x148` is the wrapper's cached 32-byte descriptor (Rc2Ps4Texture SRV T#;
Rc2Ps4RenderBuffer reads it at 0x5c2739a). The copy happens once per list, at list execute time, so
a later rewrite of `+0x148` in the same frame changes only lists not yet executed.

What breaks a pointer-only key: writers of `obj+0x148` found in 0x5c1c000-0x5c2a000:

| Address | Function | What it is |
|---|---|---|
| 0x5c1c3a6 | 0x5c1c340 | builds the views (+0x148 SRV, +0x168 UAV etc.), view object kept at +0x1a0 |
| 0x5c1d513 | 0x5c1d440 (Rc2Ps4Texture slot 12) | takes over another texture's descriptors (streaming swap) |
| 0x5c1d956 | 0x5c1d7a0 (vf34) | alias or child copies the parent's descriptors |
| 0x5c1e3cb | 0x5c1e360 | view init with a mip range (0x74da580 or 0x74db250) |
| 0x5c1f3ba, 0x5c1f527, 0x5c1f7f0, 0x5c1fc96 | 0x5c1ee40, 0x5c1f400, 0x5c1f720, 0x5c1faf0 | near Ps4Texture::GetType 0x5c1f600, not classified |

Slot 14 (0x5c1d5a0) calls the RC2 texture move (resource slot 21, 0x3e920) and then 0x5c1c340
again (callers of 0x5c1c340: 0x5c1d5d4, 0x5c206f8). So the known mid-frame change is a rewrite of
the wrapper's 32 bytes, not of heap pages.

Samplers: same mechanism on heap 1 (16 bytes, `list+0x4c` count). Their source objects were not
traced in the eboot; treat them like textures (I).

Op 37 permanent tables: createBindingTable (queue slot 9, 0x38bb0) makes a 0x50-byte
"BindingTablePs4" (vtables 0x200e80 / 0x200ec8), copies the pointer array to `+0x18`, allocates the
GPU table at `+0x48` from `[dev+0x2f0]` ("SamplerTable" 16 bytes per entry for kind 0,
"BindingTable" 32 bytes per entry for kind 2) and copies `*ptr` once. None of the seven vtable
slots (0x1670, 0x1680, 0x1690, 0x16a0, 0x2ae80, 0x2aee0, 0x1810) updates it, so an op 37 table is a
snapshot taken at creation and keyed by the table object until it is released (C for the PRX; the
eboot writing into `+0x48` memory directly was not checked, I).

So the exact key is: pipeline, for each range the pipeline reads either (op 36: the list of wrapper
pointers plus their 32 bytes) or (op 37: table object) or (op 35: the 44-bit address and size), and
nothing else. With a 32-byte compare per slot it is exact without any hook. Op 35 values change
per draw (per-object constants), so they belong in dynamic offsets, not in the key.

#### 3. The root signature equivalent (C)

createBindingSignature (0x1910) gives the D3D12 root signature shape: the ranges are the root
parameters (up to 32, the same indices as the shadow array) and their entries are the descriptor
ranges (type, base register, count, table offset, stage mask). The GCN user-data SGPRs do not
map one to one to the ranges: each pipeline gets one flat table in the DCB, and the user SGPRs
point at that table (and at A-list pointers, part 5). So the Vulkan layout per RC2 pipeline is:

- one descriptor set (or push descriptor set) per op 36/37 range the pipeline reads, laid out from
  the BindingSignature entries (32-byte slot = one sampled image or storage image, 16-byte slot =
  one buffer or sampler);
- one dynamic uniform or storage buffer per type 4 range (op 35), offset from the shadow value;
- the E V# as a static per-pipeline buffer binding;
- the pipeline's (range, slot) to shader binding mapping taken straight from its D and C records,
  which are already a complete list.

The BindingSignature object itself can be the VkPipelineLayout cache key, since every record's
range index comes from it (I: one layout per signature should be enough, but a pipeline only reads
a subset; an unused range costs nothing).

#### 4. Sorting and the extra cinematic passes (mostly I, not shown by the code)

What the code shows: the PRX replays each list's IR in order (0x2f640 walks `[list+0xb8]` nodes
and calls each op handler in turn) and does not reorder or batch draws (C). Whether the eboot sorts
draws by pipeline or material before encoding was not read for Q27.

Pass names the eboot refers to that fit the extra cinematic draws (string references in the map;
which ones run in cinematics is a guess): Hair_LocalLightShadows 0x21ba590, Hair_DirectionalShadows
0x21c5c50, Hair_SunShadowMask 0x21cbc30, the PlanarShadow blur passes 0x1712180-0x1712d70,
LocalShadowModule 0x6ff30d0, ScreenSpaceShadow 0x6dbd080, ShadowDenoise passes 0x6dbc480-0x6dbcb50,
and NISDepthOfFieldTag (cinematic DOF tag, vtable functions 0x42df70 and 0x65c9a0-0x65caa0). The
guess is that cinematics add local-light shadow views for close-up lights and strand hair shadows,
each of which re-draws the players. The tracer can settle it: count draws per render pass name in a
cinematic and in gameplay, and list the passes that only appear in cinematics.

#### 5. Does the PS4 GPU read shaderVisibleBindings directly? (C, with one runtime check)

Mostly no. For every D, C and E record the CPU copies the descriptor into the flat table inside the
DCB at 0x65aa0, every draw, and the shader reads it from there. The GPU reads shaderVisibleBindings
directly only for A records (kind 4 element, handler 0x19790): the user SGPR gets
`shadow[range] + offset`, a pointer into the bound op 36 table or op 37 table, and the shader
indexes it itself. Whether any NHL 24 shader uses kind 4 depends on shader metadata, which is game
data, not in the eboot (I). The kind 2 raw range pointer (0x19c92, through the `+0x70` nibble map) is
unused in NHL 24: the map stays 0xffff in every pipeline (C).

So the native path can skip the per-draw copy entirely: write each list's op 36 table into a
descriptor buffer (or a set) once at 0x39d10 time, as the PS4 does, and bind it per draw by range.

#### Assumptions to check

- S4 in NATIVE_DRAW_PATH_PLAN.md says "table slot k of list L is view pointer k of L's chain" and
  calls it a view pointer. The pointer is to the eboot wrapper's cached descriptor (`obj+0x148`),
  not to a PRX RC2 view object. Keying on RC2 view objects will miss the slot 12 and 14 rewrites.
- Q27 treats handles as identities ("op 36 handles"). They are per-list running offsets, so a cache
  keyed by handle value will hit only within a list. Key on the wrapper pointer plus its 32 bytes.
- Q27 assumes the bound set restarts at each pipeline. It does not: the shadow is kept across
  pipeline changes, so a cache must take the range values the new pipeline reads, including ones
  bound before it.
- Op 35 values are per-object constant addresses; putting them in a key gives the low hit rate
  already seen (2026-12-15 whole-draw cache, 64% hits, no gain). They belong in dynamic offsets.
- The A6 result "slots 12/14 had 0 calls in a full match" had no positive control. If streaming
  really never swaps in a match, a pointer-only key would be exact in practice, but the code says
  it can happen, so keep the 32-byte compare (or a version counter on the wrapper) until a probe
  with a positive control shows it never fires.
- The four unclassified `+0x148` writers (0x5c1ee40, 0x5c1f400, 0x5c1f720, 0x5c1faf0) may be
  other texture kinds or mid-frame updates. Not read.
- Kind 4 (A records) usage in NHL 24 shaders is unknown. If no pipeline has an A record, part 5's
  direct-read path never runs and only the copy path matters.
- Part 4 is a guess from pass names, not from code that counts draws.
- Op 38 was not read for Q27; this answer takes it to behave like op 35 (a raw address and size
  turned into a V# by a C record). Check that before treating op 38 values as dynamic offsets.

#### Checks for the laptop

1. Count pipelines with A, C, D, E records (log the header bytes at `[pipeline+0x60]` once per
   pipeline). Expect D and C almost everywhere, E rare, A maybe none.
2. Per draw in a cinematic, compare the bytes 0x65aa0 would produce with the native path's
   descriptors for the same draw, for 100 frames, to prove the key is exact.
3. Arm a write watch on `obj+0x148` of every wrapper bound in a frame, with a positive control
   (force a texture stream in), to see how often the 32 bytes change mid-frame.
4. Draws per render pass name, cinematic vs gameplay (part 4).

### Review of the approach (2026-12-16, not a question)

Khat asked for a critical review of how the native work is run and asked that it go to OpenCode.
It is in native/NATIVE_DRAW_PATH_PLAN.md, "Cloud review of the approach", with its "Assumptions to
check"; the actions are in native/TASK_QUEUE.md (measurement rules under "Rules", A1, A7, B0, B2,
B3 and new B4). In short: decide A/Bs on bind ms per frame and slow frames, not capped FPS; at least 3
legs per side; after the precopy ABBA, measure which bind work could leave the bind thread (B4,
replaces B2), then native table binding (0b, B3 folded into it), built so draw recording can later
be split across threads (today one bind thread and one recorder); a positive control before any probe result counts; image pool block
size right after A7.

## 2026-12-16: Working rules and file layout (read first)

Khat restructured AGENTS.md and CLAUDE.md on the laptop (as of this commit the pushed branch still
has only the old AGENTS.md and no CLAUDE.md). Reread both from the laptop working copy, then commit
and push them to this branch so the cloud side reads the same versions.

Khat's working rules, in Khat's words (6:10 AM ET, Dec 16):

- Maintain one authoritative task queue.
- Update existing findings rather than create new reports.
- Respect the newest decisions when older instructions conflict.
- Avoid repeating rejected experiments without new evidence.
- Pass relevant findings to workers rather than entire documents.
- Preserve continuity when switching between Claude and Codex.
- Use cheaper agents for routine work and reserve expensive models for justified investigations.

With Khat's yes, the old notes were cleaned up (13e45b96) and the working notes were condensed
(2026-12-16) into five places:

| What | File |
|---|---|
| Rules | AGENTS.md, CLAUDE.md |
| The one task queue | native/TASK_QUEUE.md |
| Findings, rejected experiments, game-side facts, Stage 2 reference | native/NATIVE_DRAW_PATH_PLAN.md |
| Open questions and their answers | native/QUESTIONS_FOR_CLOUD.md, native/CLOUD_ANSWERS.md |
| Architecture | RENDERER_ARCHITECTURE.md |

native/STAGE2_RESOURCES.md and native/FLASH_INVESTIGATION.md are now sections of the findings
file. native/CODEX_HANDOFF_LOG.md is a short summary. native/G4GPU_NEXT_STEPS.md on
claude/g4gpu-combined is superseded by the queue.

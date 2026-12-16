# Questions for the cloud side (PlatformPs4.prx / eboot static analysis)

Only open questions live here. Add a new one at the end of "Open questions", one entry per
question, numbered from Q27 on. The cloud answers in native/CLOUD_ANSWERS.md. Once a question is
answered, its useful facts move into native/NATIVE_DRAW_PATH_PLAN.md ("Game-side facts") and the
question is removed from both files. Laptop results go into the findings file, not here.

## Open questions

Q1-Q26 are answered; Q24 was closed by Khat (designed glow sticks).

### Q27. How a draw's resource set is built (native descriptor binding, 2026-12-16)

Context: in heavy frames (2,300 draws gameplay, 3,150-3,340 in cinematics at 33-41 FPS) the bind
thread spends ~70% of busy time per draw re-deriving resources from the GCN bytes the PRX copies
into each draw's flat table: SRT walk, flattened user data, T# hashing + texture-cache lookup per
slot (15%), pipeline re-specialisation (12.5%), buffer resolve (7%). We want to bind natively by RC2
identity instead (RC2 table -> Vulkan descriptor set / descriptor-buffer range). Please answer from
PlatformPs4.prx and the eboot, marking C / I as before:

1. ApplyResourceMeta (STAGE3_LAYOUTS.md 3, list D): exact algorithm that fills a draw's flat table.
   For each flat-table slot, is the source always (bound op 36 table handle, index k) or an op 35/38
   constant, or can the CPU write arbitrary T#/V# words per draw (e.g. from a G4GPU path)? Where
   does the per-pipeline meta (which slots, from which root parameter) live in the RC2 pipeline
   object (offsets), and is it immutable after pipeline creation?
2. Given (RC2 pipeline object, the op 36 handles and op 35/38 values bound at the draw), is the
   draw's full T#/V#/S# set determined, so a cache keyed on those values is exact? Which cases break
   it: table contents rewritten after the handle was created (texture move slot 21 0x3e920 is known;
   any other writer to heap pages or shaderVisibleBindings within a frame?), samplers, op 37
   permanent tables (writer still open from S8).
3. Root signature equivalent: the per-pipeline layout of root parameters (tables vs constants) and
   how it maps to the GCN user-data SGPRs the shader reads (so a Vulkan pipeline layout can be built
   once per RC2 pipeline/root signature rather than per draw).
4. Does the eboot (G4GPU / FrameGraph) sort or batch draws by pipeline/material within a pass, and
   what distinguishes the cinematic passes (which extra passes/cameras/DOF/shadow cascades add the
   ~1,000-2,000 draws over gameplay)? Draw-count drivers we could act on natively (e.g. a pass that
   re-submits the same geometry per cascade/eye/view).
5. Is the PS4 GPU expected to read descriptors directly from shaderVisibleBindings (+0xf30) via
   pointers in user data (i.e. no per-draw copy on console), with ApplyResourceMeta only on some
   paths? If so, which paths copy and which pass pointers.

## Where the answered questions went

- Facts from Q1-Q26: native/NATIVE_DRAW_PATH_PLAN.md, "Game-side facts".
- Laptop results that were posted here: native/NATIVE_DRAW_PATH_PLAN.md, "Laptop results".
- The original question texts: `git show 13e45b96:native/QUESTIONS_FOR_CLOUD.md`.

# Stage 2 native allocator: first code (branch claude/stage2-native-allocator)

Built on 90e8d46. Nothing changes unless `NHLPORT_STAGE2_ALLOC=1` is set. That switch is for
A/B testing only: once a run shows it works, it becomes the default and the switch goes.
It works with and without `NHLPORT_NATIVE_IR`.

## What is in it

1. **Resource observer** (`src/core/native_rc2_observer.cpp`).
   - At PRX load: if eboot+0xa874e00 (the eboot's default observer object) still holds its
     vtable eboot+0xa664dc8, that vtable pointer is swapped for ours. createDevice copies that same
     object into PRX+0x400140, so every resource from the first is seen. Calls forward to the
     original vtable (four no-op slots).
   - After createDevice (first encoder patch, or first buffer bind, once PRX+0x400100 is set):
     if PRX+0x400140 is not ours yet, our object replaces it and forwards to the old one. This is
     the safe point ANSWER_Q11 section 1 names; nothing is written at PRX load into the PRX.
   - Log lines: `Stage 2: resource observer on the eboot default object at ...`, then
     `Stage 2: createDevice kept the observer (N resources so far)` or
     `Stage 2: resource observer installed after createDevice, chained to ...`.
2. **Native resource table and upload-page set** (`src/core/native_rc2_resources.*`). onCreate
   reads the object (kind, GPU address, size, format, bind flags, heap kind) and files
   "Rc2::UploadBufferPage" buffers by GPU range. onDestroy removes them. Pages whose GPU address
   is still 0 at onCreate wait in a pending list and are filed on the GPU thread once set.
3. **Upload-page ring.** In `Rasterizer::BindBuffers` and `ForkBackend::ResolveBuffer`, a
   read-only bind (at most 1 MB) that lies inside one upload page is memcpy'd into the buffer
   cache's 128 MB stream buffer and bound from there. ObtainBuffer is never called for it, so
   those pages are never turned into cached buffers, tracked or re-protected. Copying at bind time
   instead of at queue slot 8 needs no queue hook and no walk of the PRX's page lists; the data is
   final when the list runs and the page is reused only 3 frames later (STAGE2_RESOURCES.md 5).
   Everything else (written binds, other buffers, vertex/index buffers) takes the old path.
4. **Render target memo** (`ForkBackend::ResolveColorTarget/ResolveDepthTarget`). Op 2's CB/DB
   block lives in the RTV/DSV view object, so the block pointer stands for the view. The resolved
   attachment is kept per block and reused while the block bytes, the texture cache's image set
   (`ImageSetGeneration()`) and the image's VkImage are unchanged; the side effects of
   FindRenderTarget/FindDepthTarget still run (`TextureCache::ReplayTarget`). Any change falls back
   to FindImage as before.
5. **Hot-buffer trace.** Every bind of 8 MB or more is logged once per buffer with the name the
   eboot gave it (ANSWER_Q11.md 3.1).
6. Counters every ~1M ring copies: `Stage 2: N ring copies, M MB; P upload pages, R resources,
   C creates, D destroys`; and every 65,536 memo hits: `Stage 2: target memo ...`.

## Checked here (cloud, no GPU)

- `native/tests/stage2_resources_test.cpp`: table, page set, pending pages, late-mapped named
  buffers, and 3 writer threads against a reader. Passes with g++ 13 and clang++ 18, and under
  ThreadSanitizer and Address/UB sanitizers. Build line is at the top of the file.
- Every changed emulator file passes `clang++ -std=c++23 -fsyntax-only` with the real submodule
  headers (Linux target; `HMODULE` shimmed for dlss_pass.h). No Windows build was possible here.

## Laptop checks, in order

1. Build. Run one CPU vs CPU match with `NHLPORT_STAGE2_ALLOC=1` (and the usual native IR env).
2. Log: one install line, and the ring counter line climbing; `upload pages` should be a few
   dozen to a few hundred, not 0. If it stays 0, the observer never saw "Rc2::UploadBufferPage"
   (send the install lines).
3. Rendering matches a run without the switch (constants wrong = garbage lighting or skinning;
   targets wrong = black or stale frames). Also look at the rink glass and cinematics noted on
   Dec 14 to see whether they change.
4. Perf: page faults and buffer-cache uploads in hitch seconds should fall sharply (the 15,493
   uploads / 4.1 GB in QUESTIONS_FOR_CLOUD Q11); bind-phase time per draw for buffers and op 2
   should drop. A/B pairs on the newest branch as usual.
5. Read the `Stage 2: N MB read-only bind ... is in "<name>"` lines and send the names back.

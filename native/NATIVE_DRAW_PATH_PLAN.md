# Native draw path: what has to go for 60 fps in heavy scenes

Measured on the laptop, 2026-12-15, with the native default configuration (mode 2, Stage 2,
warm-up, stripes). Branch `claude/project-thread-2isqiy` @ 3a2b30da.

## Where the time goes

- **The bind thread (shadPS4:GpuBind) is the only per-draw limit.** It costs 9.4-11.7 µs per draw.
  At 16.7 ms per frame that holds 60 fps up to about 1,500 draws. Heavy frames (crowd shots,
  close-ups, around goals) have 2,000-2,500 draws and take 20-26 ms.
- The CP thread uses about 2.5 ms per frame.
- The recorder thread is about 80% idle (sample profile with `NHLPORT_CP_SAMPLE_THREAD=rec`).
  Its `rec_cyc_ms` counter includes waits.
- GPU busy time is 7-8 ms per frame.

Bind-thread profile (busy samples, `profDefault`):

| Part | Share of bind |
|---|---|
| ForkPipelines::Prepare → Rasterizer::BindResources | 44% |
|   BindTextures (FindImage 7.6, FindTexture 5.1, RefreshImage, FindView) | 18% |
|   BufferCache::ObtainBuffer (memo 7.9, SynchronizeMemory 10.7) | 16% |
|   page protection (UpdatePageWatchersForRegion 6.4, VirtualProtect 4.3) | ~11% (inside the above) |
| ForkPipelines::GetGraphics (TryReuse 8.0, FindGraphicsReuse 3.2) | 13.5% |
| CommandStream writer, EndDraw, ResetBindings, BindDispatchDirect | ~19% |
| GuestCopyWorker Drain / BeforeGuestWrite waits | ~6% |

## Tried and rejected

All runs below are in-run A/Bs unless marked otherwise.

- **Copy-worker lazy wake:** +7.5% slower, removed.
- **Obtain memo off:** inconclusive.
- **Protect gap cap with unchanged words skipped:** no gain.
- **Fault-ahead 256 pages:** more faults.
- **Hot pages:** fewer faults, but the whole hot set is re-uploaded each time, so slower.
- **Importing guest memory as Vulkan host memory:** NVIDIA refuses file-mapping views.
- **CP/planner split of lookup and resolve:** no bind gain.
- **Spinning copy worker:** 5% faster, but exposes a latent PM4 type-0 race.

## What a native draw path replaces

Halving bind needs to remove whole stages per draw, not trim them.

1. **Pipelines.** Key the Vulkan pipeline by the RC2 pipeline object (`Rc2Pipeline`), plus the
   raster/blend/depth records and attachment formats the translator already decodes. Cache that
   per object. This skips the register gather, hash and specialization replay of
   `FindGraphicsReuse`/`TryReuseGraphicsPipeline`. The specialization only depends on sharp
   formats, which come from RC2 resource objects (Stage 2 observer) instead of per-draw user data.
   Target: the 13.5% of GetGraphics.
2. **Textures.** Resolve each RC2 texture resource (observer onCreate) to its image and view once,
   and invalidate on CPU write or destroy. Per draw it is then a table lookup instead of
   FindTexture/FindImage/RefreshImage. Needs the texture layout of the resource object, which is
   cloud RE: format, tiling, dimensions, and how T#s in descriptor pages map back to their
   resource. Target: most of the 18%.
3. **Buffers.**
   - Constant buffers in upload pages are already copied at slot 8 (Stage 2) and skip protection.
   - The hot read-only buffer at 0x10de000000 (+0xadd400, stride 16) draws ~70% of all CPU write
     faults and most of SynchronizeMemory. If the cloud finds its owner and per-frame write
     cursor (asked in QUESTIONS_FOR_CLOUD.md), copy only the written slice once per frame and
     never protect it. Target: most of the 10.7% plus 11%.
4. **Descriptors.** With 1-3 in place, write descriptor sets per RC2 object once and bind them per
   draw, instead of building push descriptors from fork state. Target: part of the ~19%.

Order: 3 (needs only the owner of one buffer), then 1 (no RE needed), then 2 and 4 (need texture RE).
Each step is A/B'd in-run (`NHLPORT_AB_PERIOD=300`, switch `=ab`, `tools/ab_report.py --metric
bind_cyc_ms`). Each step's switch and the fork path it replaces are deleted once the A/B and a
visual check pass.

## Progress (2026-12-15)

The owner asked for the native draw path to replace the per-draw lookups now, not more trims.

- **Textures per game object** (`NHLPORT_NATIVE_BIND_CACHE`, default on).
  - Measured first: 99.5% of native draws bind the same T#/S# words as a draw in the previous frame.
  - Each stage's T# words map to the images, uids, backings and views they bound. A hit skips
    FindImage, FindView and building ImageInfo/ImageViewInfo for every binding.
  - Uploads of dirty images, layout transitions and samplers still run on every draw.
  - Entries are dropped when the image set changes or an image's backing changes.
  - 95.5% hits.
- **Pipeline state digest** (`NHLPORT_NATIVE_PIPELINE_DIGEST`, default on).
  - NativeRegs keeps a hash of all registers outside the user data, updated on every write
    and seed copy.
  - A digest seen before maps straight to its reuse entry, which skips the register gather,
    hash and set scan.
  - 92% of native lookups hit.
- **Both together:** in-run A/B gives -15.3% bind us/draw at 1000-1500 draws (CI -19.2..-11.3),
  -8.3% at 500-1000 and -4.8% at 1500-2000.
- **Rejected: descriptor sets on the recorder.** Pipelines with 32+ bindings get no push
  descriptors. Their sets were allocated, written and bound on the recorder thread from its own
  heap, to take the driver calls (~4% of bind) off the bind thread. In-run A/B: no bind gain
  (+3..7%, CIs span zero) and +7% frame time at 2000-2500 draws (CI +1..+13), so it was reverted.

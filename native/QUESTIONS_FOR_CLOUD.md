# Questions for the cloud side (PlatformPs4.prx / eboot static analysis)

Only open questions live here. Add a new one at the end of "Open questions", one entry per
question, numbered from Q27 on. The cloud answers in native/CLOUD_ANSWERS.md. Once a question is
answered, its useful facts move into native/NATIVE_DRAW_PATH_PLAN.md ("Game-side facts") and the
question is removed from both files. Laptop results go into the findings file, not here.

## Open questions

Q1-Q27 are answered; Q24 was closed by Khat (designed glow sticks).

Q27 answered (7ebedbfe4); facts in native/NATIVE_DRAW_PATH_PLAN.md "Engine model". Runtime result for its check 1: every executed pipeline has no D or E records (NativeRegs stubs them; stubs=0 over 8.03M draws), so NHL 24 binds through A records only.

### Q28. Where heavy and cinematic draws come from, and what can remove them without a visible change (2026-12-16)

Laptop correction: the recent uncapped test roots used a stale private XML without the shipped
prepass/cache block; `release/user/patches/nhl24.xml` and the repo XML do contain it. The quoted
draw counts describe those unpatched captures. We will measure the shipped configuration before
choosing another optimization. Please prioritize consumers and invalidation for the remaining
shadow/reflection/velocity work, not another prepass experiment.

Laptop result (2026-12-17, findings "Heavier capture"): every heavy view has a live consumer:
2048x1024 D16 = two cascades (layers 0/1) sampled by 8 RC2 PS in the 1080p lighting pass;
512x256 R16F layers 0/1 = filtered local-light shadows (PM4 gfx 0x93620308 samples, PM4 cs
0x09aee2d2 filters in place); 768x432 = local planar reflection (consumers PM4 cs 0xf9b016cb,
PM4 gfx 0x3244a24). So no pass can be dropped without an image change. Narrowed asks:
(a) `LocalLightSmartShadowCache` (WorldRenderSettings +0x645, copied at 0x72f87e9 next to the
shipped +0x609 cache flag): what does the consumer do differently from the plain cache — which
casters it keeps, its invalidation (light move, caster move, animation, LOD change), and whether
the output can differ from re-rendering (one-frame lag, update budget). We are measuring its
draw saving now. (b) Same question for the two sun cascades: is there a static-caster cache or
update-every-N-frames path for cascade 0/1 (DistantShadowCacheEnable=1 is already on), and what
gates it. (c) The planar reflection: is its scene list culled by the reflection plane/frustum,
and is there an update-on-change path (MaxContinuousLocalReflectionUpdate=1 from boot never
finished loading on Dec 10).

Context: on the native path every draw costs ~6.4-8.5 us on one bind thread; uncapped, 2000-3000
draw gameplay frames run ~60 FPS and 3000+ draw cinematic frames 44-52 FPS (3,150-3,340 draws, ~63
render passes vs ~20 in gameplay). Shipped already: depth prepass off + spotlight shadow cache on
(eboot patch, RENDERER_ARCHITECTURE.md "Result (shipped)"). Khat allows changing game DATA at
extraction or eboot settings as long as gameplay and the visible image do not change. Please
answer from the eboot (and PRX where relevant), C / I as before:

1. The WorldRender frame graph: the list of passes/views a gameplay frame and a cinematic (NIS)
   frame submit, in order, with the code that adds each pass and the settings or conditions that
   gate it (field + settings class + offset). In particular: velocity pass (what consumes it: TAA,
   motion blur, other?), planar reflection / 768x432 view, local-light shadow views (how many per
   frame, chosen how, per close-up light in NIS?), sun cascades (count, gated by what), hair /
   strand passes (Hair_LocalLightShadows, Hair_DirectionalShadows, Hair_SunShadowMask), DOF
   (NISDepthOfFieldTag), occluder-mesh prepass (0x220/0x237).
2. Duplicated work: does the engine re-submit the same meshes for several views (each shadow
   cascade, each local light, reflection, velocity) with per-view culling, or is there view
   instancing / multi-view? For crowd: is the crowd drawn instanced (one draw per batch) or per
   member, and what controls batch size?
3. Anything drawn that never reaches the final image in our configuration (e.g. a pass whose
   consumer is disabled, a debug/editor pass, a second eye/view, shadow views for lights culled
   later, envmap updates every frame vs on change).
4. Which of these can be set from data at boot (initfs startup settings, commandline.txt
   `-Render.X` style, ebx WorldRenderSettings assets) vs only by patching code; give the setting
   names exactly as the engine parses them.
5. Draw merging the engine already supports but leaves off on PS4 (e.g. a mesh batching /
   instancing / indirect-draw setting, merged shadow caster lists, GPU-driven culling paths).

## Where the answered questions went

- Facts from Q1-Q26: native/NATIVE_DRAW_PATH_PLAN.md, "Game-side facts".
- Laptop results that were posted here: native/NATIVE_DRAW_PATH_PLAN.md, "Laptop results".
- The original question texts: `git show 13e45b96:native/QUESTIONS_FOR_CLOUD.md`.

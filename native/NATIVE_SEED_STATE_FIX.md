# Native path: clip, raster and blend state one list late

Branch `claude/native-seed-state-fix`, off `claude/project-thread-2isqiy` @ 90e8d468.

## Symptom (khat2 run, build 90e8d46-dirty, NHLPORT native)

- Gameplay camera draws fine at 60 fps.
- Front-end menus draw nothing.
- Faceoff close-ups and goal replays: flat lavender ice with no lines, arena flat, player
  bodies missing (only helmets, gloves, skates, hair), some players as black shapes. HUD and
  particles still draw. Bottom score bar flickers.
- No native IR draw was skipped (skipped=0, stubs=0, skip_nopipe=0, skip_bind=0), so the draws
  are issued and land with the wrong state rather than being dropped.

## Cause

`NativeRegs` builds the `AmdGpu::Regs` the pipeline cache keys on. Registers it does not write
itself come from the seed, captured at the NativeIrList NOP: the state the GPU had at the end of
whatever ran before the list, before the list's own PM4 runs. RC2's RasterizerState and
BlendState handlers write several of those registers per record (PRX disassembly):

- RasterizerState (0x64a50 -> 0x31140): PA_CL_CLIP_CNTL 0xa204 (DX clip space, ZCLIP disable
  when depth clip is off) and PA_SU_SC_MODE_CNTL 0xa205 (cull, face, poly offset, wireframe).
- BlendState (0x30b40): CB_BLEND0..7_CONTROL 0xa1e0-0xa1e7.
- Pipeline (0x64f50), tessellated branch: LS/HS program and rsrc registers (0x2d48.., 0x2d08..),
  VGT_HOS_MAX/MIN 0xa286/7, VGT_TF_PARAM 0xa2db, VGT_LS_HS_CONFIG 0xa2d6.

The translator set Vulkan dynamic state from those records but never wrote the registers, so
the pipeline cache still read them from the seed. `vk_pipeline_cache.cpp` uses them for the
shader variant and pipeline key: clip_space / clip_disable (the VS epilogue's position
conversion), user clip planes, depth_clip_enable, polygon mode, provoking vertex,
dual-source blending and blend_self_scale from CB_BLEND0, blend_controls, and patch control
points from VGT_LS_HS_CONFIG.

In gameplay the frame is almost all RC2 lists back to back, so the seed matches. Menus,
close-ups and replays run the game's older G4GPU passes (UI, hair, cloth, crowd, planar
shadows) and helper passes between lists, and those leave other clip, raster and blend state.
The next native list then compiles or picks pipelines from that state. frames.csv agrees: those
scenes have 2 to 3 times the render passes and render target sizes of gameplay. The HUD
flicker fits state that depends on which pass ran last.

## Fix

- `NativeRegs::SetRasterizer` writes 0xa204 and 0xa205 exactly as the RC2 handler encodes them.
- `NativeRegs::SetBlend` writes CB_BLEND0..7_CONTROL with the handler's factor and op tables.
- `NativeRegs::SetPipeline` writes the LS/HS/tess registers for tessellated pipelines and logs
  the first one once ("native IR: tessellated pipeline ...").
- The constructor sets defaults for all of these so they are owned from the first list.
- `IrTranslator::SetRasterizer` / `SetBlend` call the new setters.

Diagnostic: `NHLPORT_NATIVE_SEED_DIFF=1` (skip mode only) logs, per list, the watched registers
the list's own PM4 changed from the seed (first 400 lines). After the fix, any register listed
there that the pipeline cache reads and NativeRegs does not own is the next suspect.

## Test plan (laptop, CPU vs CPU)

1. Pull the branch, build as usual.
2. Run the same 120 s native CPU vs CPU test as khat2 with native_run.ps1, one shot per second,
   and set `NHLPORT_NATIVE_SEED_DIFF=1`.
3. Check in the shots: the front-end menus draw; faceoff close-ups show ice lines and full
   player bodies; the goal replay draws; the bottom score bar no longer flickers.
4. Check gameplay is still steady at 60 fps (frames.csv) and nothing regressed versus khat2.
5. In the log, look for "native seed diff" lines and for "native IR: tessellated pipeline".

If scenes are still broken: send the log with the seed diff lines and the frames.csv. A
register that changes inside the broken scenes' lists and is not in the list above is the next
one to own. To find which record kind is responsible, bisect with NHLPORT_NATIVE_IR_MASK.

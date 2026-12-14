# Native G4GPU backend: handoff to Nhl24

Khat approved passing this draft to Nhl24 to build and test (2026-12-13, 7:28 PM ET).

## What it is

Native replacements for the packet-writing slots of the eboot's G4GPU context (dispatch 114,
dispatchIndirect 115, waits 119-121, barriers 122/123, decompress 60/61, user SRT 131), on
both context vtables. Every G4GPU compute dispatch (181 sites, 59 passes) runs straight on the
fork's Rasterizer through a NOP-tagged op batch. Draws, render targets, clears and copies still
write packets and stay correct. Full design and file list: `README.md` in this folder.

## Build (most current branch, claude/project-thread-2isqiy or newer)

```
mkdir -p src/video_core/renderer_vulkan/native_g4/bridge
cp <this folder>/src/* src/video_core/renderer_vulkan/native_g4/
cp <this folder>/bridge/* src/video_core/renderer_vulkan/native_g4/bridge/
git apply <this folder>/patches/0001-native-g4gpu-hookup.patch
```

The patch touches `CMakeLists.txt`, `src/core/linker.cpp`, `src/video_core/amdgpu/liverpool.cpp`
and `src/video_core/amdgpu/pm4_cmds.h`. It is made against 9041df5 (claude/project-thread-2isqiy with the RC2 native IR routing) and
applies cleanly there; if the branch moves again, re-apply by hand where `git apply` complains
(the hunks are small). On branch claude/g4gpu-native these files sit in `native/g4gpu/`, so
`<this folder>` is `native/g4gpu`.

## Test on the laptop

1. Build, then start a CPU vs CPU match with the usual traced setup.
2. Log must show `native G4GPU: 20 slots patched, 0 mismatched` (T1).
3. Run the tracer checks T1-T10 in `README.md` ("What needs a live check").
4. Compare against the current branch without this patch: hitches, frame time, and any visual
   change on hair, CTAO/AO, volumetrics, crowd, FXAA/TAA.
5. Report back which checks passed and anything that looks wrong.

## Already checked in the cloud

Compiles with gcc 13 / clang 18; the bridge and the patched fork files compile against the
fork's headers; host tests (`tests/test_g4.cpp`) pass, including a full slot-114 dispatch
through a fake context. Nothing has run on a GPU yet.

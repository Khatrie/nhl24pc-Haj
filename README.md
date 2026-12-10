# NHL24 PC

**NHL 24 (PS4, CUSA37933 / CUSA37934) running natively on Windows** – a single-game fork of the
[shadPS4](https://github.com/shadps4-emu/shadPS4) emulator, tuned and fixed for one title, with a launcher
that extracts the game from your own PKG and starts it. No console, no CPU emulation: the game's x86-64
code runs directly on your processor, the PS4 system libraries are replaced by native host
implementations, and the GPU work goes through Vulkan.

This repository builds on **[HajDEO/nhl24pc](https://github.com/HajDEO/nhl24pc)**, the original NHL 24 PC
port, by way of [hilals/nhl24pc](https://github.com/hilals/nhl24pc). Everything below "What this fork adds"
is HajDEO's design and work; this fork extends it with rendering performance work, launcher features and
fixes. HajDEO's later releases (v0.9.x: native Linux, Intel Arc fixes) are not merged here yet – use the
original repository for those.

| | |
|---|---|
| Original port | [HajDEO/nhl24pc](https://github.com/HajDEO/nhl24pc) – video: [NHL 24 running on PC](https://youtu.be/eGo1-W3FaYw) |
| Ready-to-run package | [Releases](https://github.com/Khatrie/nhl24pc-Haj/releases/latest): a zip with `launcher.exe`, `nhl24.exe`, runtime DLLs and a clean `user\` template |
| Needs | your own NHL 24 PKG – US (CUSA37933) or EU (CUSA37934), base v01.00 – and a Vulkan 1.3 GPU |
| License | GPL-2.0-or-later (same as shadPS4) |

## Support the original author

The NHL 24 port is HajDEO's work. In their words, the goal is "more independence, fewer limitations, and
more freedom to explore, learn, build, and share cool stuff with the community" – running open-source
models locally, reverse engineering and building new tools. Work on their next project, an **NHL 27 PC
port**, is under way: [NHL 27 running on PC](https://www.youtube.com/watch?v=SU0FeYNAgO8).

[![ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/hajdeo)

HajDEO: [ko-fi.com/hajdeo](https://ko-fi.com/hajdeo) · hilals (DLSS and display work this fork inherits):
[ko-fi.com/hishak](https://ko-fi.com/hishak)

## What this fork adds

On top of HajDEO's port:

| Area | Changes |
|---|---|
| Rendering performance | A multithreaded GPU front end: separate threads for PM4 command processing, resource binding, Vulkan command recording and guest-memory copies, with asynchronous GPU readbacks. The four threads are pinned to separate physical cores on CPUs with 6 or more cores (`NHLPORT_PIN_THREADS=0` turns this off). |
| Cutscenes and replays | A game patch turns off the redundant depth prepass and turns on the spotlight shadow cache, removing about 25% of the draws in the heaviest scenes (game version 1.00). |
| Start-up | The red-zone code analysis runs in parallel: time to first frame went from about 23 s to about 11 s on the test PC. |
| Controller prompts | PlayStation, Xbox or Nintendo button prompts, selected in the launcher (**Advanced → Controls**). |
| In-game overlay | **Menu + View** (Xbox) or **Options + Share** (PlayStation) opens graphics settings and a trophy list during play. |
| Launcher | Graphics presets (Compatibility, Balanced, Quality), a local profile name, a diagnostics page. |
| Inherited from hilals/nhl24pc | NVIDIA DLSS / DLAA, output up to 4K and ultrawide, 60–144 FPS caps, an experimental PS4 Pro mode, the cutscene black-bar fix, the Utah Mammoth mod ([notes](docs/UTAH_CREST_NOTES.md)), the persistent driver pipeline cache, and crash fixes for *Create a team* and *Be a Pro*. |
| Diagnostics | Frame-time and per-thread logs, a sampling profiler, draw and image captures – all off by default. See [docs/SWITCHES.md](docs/SWITCHES.md). |

Performance notes and measurements are in [PERFORMANCE_FINDINGS.md](PERFORMANCE_FINDINGS.md) and
[AGENT_HANDOFF.md](AGENT_HANDOFF.md); the project state is in [PROJECT_STATUS.md](PROJECT_STATUS.md).

## How it works

The PS4 is an x86-64 machine. NHL 24's executable (`eboot.bin`) and its modules are ordinary AMD64 code,
so this port **does not emulate a CPU**: the game code is loaded into the process and executed by your
CPU directly, at native speed. What the emulator provides is everything around it:

- **HLE of the PS4 operating system** – kernel calls, threads, memory, files, audio (AJM), pads, video
  output, trophies, saves… are implemented as native host code (shadPS4's "libraries"). NHL 24 needs
  about 91 % of its imports resolved by HLE; the rest comes from the game's own modules.
- **GPU** – the PS4's GCN command streams are interpreted by a command-processor thread, the GCN
  shaders are recompiled to SPIR-V and executed through Vulkan, with a texture/buffer cache keeping guest
  memory and GPU memory coherent.
- **Game-specific work** (HajDEO's full diary is `docs/DEVLOG.sk.md`): fence writes through a
  backing view instead of page faults (no GPU drain per fence), readbacks that wait only for the
  submission that wrote the data, full mip-chain depth/colour copies, CMASK/HTILE metadata with reference
  counting and a UI-coverage emulation (the game builds its HUD mask from CMASK), libSceJson2 and AJM
  fixes, wave64 lowering fixes, a GPU-thread idle backoff, a diagnostics suite compiled in but off by
  default, and memory patches (`game_patches/nhl24.xml`, loaded automatically from `user\patches\`).
- **Launcher** (`launcher/`, C# WinForms, needs only the .NET Framework 4 that ships with Windows):
  extracts the base/update PKG with shadPS4's PKG/PFS code built into `nhl24.exe`
  (`nhl24.exe --extract-pkg`), shows the installed version, exposes the settings and starts the game.

## Playing

1. Download the zip from [Releases](https://github.com/Khatrie/nhl24pc-Haj/releases/latest) and extract it somewhere you can write to (not Program Files).
2. Start `launcher.exe`. Click **Install PKG** and pick your NHL 24 **base game** package (v01.00).
   The launcher checks the title ID and the kind of package and extracts into `game\` next to the
   launcher. The 1.60 update has patch entries but limited testing.
3. Press **PLAY**. Simple view has the settings most people touch; Advanced has everything, including
   controls, display, diagnostics and performance.

First run: saves, the profile and the shader cache are created under `user\` – back it up before replacing
a build. The first minutes stutter while the shaders compile.

**Requirements**: Windows 10/11 x64; a Vulkan 1.3 GPU with current drivers (NVIDIA GTX 10xx/RTX, AMD
RDNA); 8 GB RAM (16 GB recommended); about 40 GB free for the extracted game. A gamepad (Xbox,
DualShock 4, DualSense) is detected automatically; the keyboard works too. If Windows reports a missing
`VCRUNTIME140.dll`, install the Microsoft Visual C++ 2015–2022 x64 Redistributable. Windows SmartScreen
may warn about the unsigned exe (More info → Run anyway).

## Repository layout

```
launcher/       launcher sources (Launcher.cs), pictures, prompt packs, build script
src/            emulator sources (shadPS4 fork; NHL-specific changes are marked "nhlport")
externals/      third-party libraries as git submodules (clone with --recursive)
game_patches/   nhl24.xml – memory patches applied by the emulator at start
tools/          build, run, measurement and diagnostics scripts (PowerShell / Python)
docs/           DEVLOG.sk.md (HajDEO's development diary, Slovak), switches, renderer notes, history/
documents/      shadPS4's own documentation and README
```

## Building

Only needed to change the emulator or launcher; players use the zip from [Releases](https://github.com/Khatrie/nhl24pc-Haj/releases/latest). `tools\make_release.ps1` assembles that package.

- Windows 10/11, [Visual Studio 2022 Build Tools](https://visualstudio.microsoft.com/visual-cpp-build-tools/)
  (MSVC v143 + Windows SDK), [LLVM](https://github.com/llvm/llvm-project/releases) (clang-cl, lld),
  [CMake](https://cmake.org/) 3.24+, [Ninja](https://ninja-build.org/), [Vulkan SDK](https://vulkan.lunarg.com/), Python.
- `git clone --recursive https://github.com/Khatrie/nhl24pc-Haj.git`
- `powershell -ExecutionPolicy Bypass -File tools\build_nhlport.ps1` → `build\nhl24.exe`
- `powershell -ExecutionPolicy Bypass -File launcher\build_launcher.ps1` → `build\launcher.exe`
- `powershell -ExecutionPolicy Bypass -File tools\make_release.ps1 -Out build\release-stage` → a release package

Development notes: `tools\run_nhl24.ps1` runs the build with the diagnostics log enabled
(`NHLPORT_DIAG=1`), `tools\start_cpu_match.ps1` plays an automated CPU-vs-CPU match for measurements,
and `tools\perf_report.py` summarises a session.

## Contributing

Issues and pull requests are welcome. Keep changes focused; NHL-specific code is marked `nhlport` in
comments so it can be told apart from upstream shadPS4. Please do not upload game files, PKGs, saves or
shader caches.

## Credits

- [HajDEO](https://github.com/HajDEO/nhl24pc) – the original NHL 24 PC port this project is built on.
- [hilals](https://github.com/hilals/nhl24pc) – DLSS, display options, PS4 Pro mode, the pipeline cache and other fixes.
- The [shadPS4](https://github.com/shadps4-emu/shadPS4) team and contributors – the emulator, including the
  backported renderer fixes from shadPS4 pull requests #5433, #5444, #5524 and #5726.
- LEVASTAK's NHL24PC V3.2 (GPL-2.0) – the dynamic-resolution patch signatures, the texel-buffer overlap
  approach, and the anisotropic filtering and mip-bias sampler changes.
- NVIDIA – DLSS and the NGX runtime. DLSS is a trademark of NVIDIA.
- [Xelu](https://github.com/DJLink/Xelu_Free_Controller-Key_Prompts) – controller prompt artwork (CC0).
- [ooz](https://github.com/powzix/ooz) – the archive decoder used by the prompt font helper
  (GPL-3.0-or-later; source in `tools/prompt-font-helper/ooz`).

## Legal

This project does not contain any game data. You need your own copy of NHL 24 for PlayStation 4,
dumped as a PKG from a console you own. "NHL" and "EA SPORTS" are trademarks of their respective
owners; this project is not affiliated with EA, the NHL or Sony. The emulator is derived from
[shadPS4](https://github.com/shadps4-emu/shadPS4) (GPL-2.0-or-later); this repository is distributed
under the same license, see `LICENSE` and `LICENSES/`.

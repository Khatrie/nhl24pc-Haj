# NHL 24 PC

NHL 24 (PS4) running natively on Windows. This is a fork of [hilals/nhl24pc](https://github.com/hilals/nhl24pc), which is itself based on [HajDEO/nhl24pc](https://github.com/HajDEO/nhl24pc). The emulator core is [shadPS4](https://github.com/shadps4-emu/shadPS4). The game's x86-64 code runs directly on the CPU, PS4 system libraries are reimplemented as native Windows code, and graphics go through Vulkan.

See the parent fork's README for DLSS, resolution and frame-rate options, PS4 Pro mode, the Utah Mammoth mod and the earlier crash fixes. This README covers what this fork adds on top.

## What this fork adds

| Area | Changes |
|---|---|
| Regions | EU base game (`CUSA37934`) in addition to US (`CUSA37933`). |
| Performance | A multithreaded GPU front end: separate threads for command processing, resource binding, Vulkan command recording and guest-memory copies, plus asynchronous GPU readbacks. Startup analysis runs in parallel, cutting time to the first frame from about 23 s to about 11 s on the test PC. |
| Cutscenes and replays | A game patch turns off the redundant depth prepass and turns on the spotlight shadow cache, removing about 25% of the draws in heavy scenes (game version 1.00). The four GPU threads are pinned to separate physical cores on CPUs with 6 or more cores. |
| Controller prompts | PlayStation, Xbox or Nintendo button prompts, selected in the launcher (**Advanced → Controls**). |
| In-game overlay | Press **Menu + View** (Xbox) or **Options + Share** (PlayStation) to change graphics settings and view trophies during play. |
| Launcher | Graphics presets (Compatibility, Balanced, Quality), a local profile name, and a diagnostics page. |
| Diagnostics | Frame-time and per-thread logs, a sampling profiler, and draw and image captures. All are off by default; see [docs/SWITCHES.md](docs/SWITCHES.md). |

## Requirements

- Windows 10 or 11 (x64).
- A Vulkan 1.3 GPU with current drivers.
- 8 GB of RAM (16 GB recommended).
- About 40 GB of free disk space.
- Your own NHL 24 base-game PKG, version 01.00. The 1.60 update has patch entries but limited testing.

## Playing

1. Copy the `release\` folder to a writable location.
2. Run `launcher.exe`. Choose **Install PKG** and select your base-game package. It is extracted to `game\` next to the launcher.
3. Press **Play**.

Saves, settings and caches are stored in `user\`. Back this folder up before replacing a build. The first minutes of play may stutter while shaders compile.

If Windows reports a missing `VCRUNTIME140.dll`, install the Microsoft Visual C++ 2015–2022 x64 Redistributable.

## Building

You need:

- Visual Studio 2022 Build Tools (MSVC v143 and the Windows SDK)
- LLVM (`clang-cl`, `lld`)
- CMake 3.24 or later
- Ninja
- The Vulkan SDK
- Python

Then run:

```powershell
git submodule update --init --recursive
powershell -NoProfile -ExecutionPolicy Bypass -File tools\build_nhlport.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File launcher\build_launcher.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File tools\make_release.ps1 -Out build\release-stage
```

Use an empty output folder for a distributable package. Development status and performance notes are in [PROJECT_STATUS.md](PROJECT_STATUS.md), [AGENT_HANDOFF.md](AGENT_HANDOFF.md) and [PERFORMANCE_FINDINGS.md](PERFORMANCE_FINDINGS.md).

## Credits

- [HajDEO](https://github.com/HajDEO/nhl24pc): the original NHL 24 port.
- [hilals](https://github.com/hilals/nhl24pc): DLSS, display options, PS4 Pro mode, pipeline-cache persistence and other fixes.
- [shadPS4](https://github.com/shadps4-emu/shadPS4) and its contributors, including the backported renderer fixes from PRs #5433, #5444, #5524 and #5726.
- LEVASTAK's NHL24PC V3.2: the dynamic-resolution patch signatures, the texel-buffer overlap approach, and the anisotropic filtering and mip-bias sampler changes.
- NVIDIA: DLSS and the NGX runtime. DLSS is a trademark of NVIDIA.
- [Xelu](https://github.com/DJLink/Xelu_Free_Controller-Key_Prompts): controller prompt artwork (CC0).
- [ooz](https://github.com/powzix/ooz): the archive decoder used by the prompt font helper (GPL-3.0-or-later; source in `tools/prompt-font-helper/ooz`).

## License

GPL-2.0-or-later, the same license as shadPS4. Third-party notices are in [LICENSES/](LICENSES/). Use only a game package you own. This project is not affiliated with EA, the NHL or Sony.

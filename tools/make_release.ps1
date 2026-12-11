# Assembles the ready-to-run package in <repo>\release from the current build:
#   nhl24.exe + launcher.exe (built with tools\build_nhlport.ps1 and launcher\build_launcher.ps1),
#   launcher pictures, the Visual C++ runtime DLLs the exe imports, a clean user\ template
#   (config, keyboard/controller mapping, NHL 24 memory patches) and a short README.
# No game data, saves, shader cache, logs or profile data are copied.
# An existing user\config.json and user\input_config\*.ini are kept, so settings and controls survive
# a rebuild; pass -ResetUserConfig to replace them with the clean template for a distributable package.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\make_release.ps1 [-Build ..\build] [-Out ..\release] [-ResetUserConfig]
param(
    [string]$Build = (Join-Path $PSScriptRoot '..\build'),
    [string]$Out = (Join-Path $PSScriptRoot '..\release'),
    [switch]$ResetUserConfig
)
$ErrorActionPreference = 'Stop'
$repo = Resolve-Path (Join-Path $PSScriptRoot '..')
foreach ($f in 'nhl24.exe', 'launcher.exe') {
    if (-not (Test-Path (Join-Path $Build $f))) { throw "$f missing in $Build - build it first" }
}
New-Item -ItemType Directory -Force $Out | Out-Null
foreach ($existing in 'game', 'user') {
    if (Test-Path (Join-Path $Out $existing)) {
        Write-Warning "Existing $existing remains in $Out. Use a new empty output directory for distribution."
    }
}
# binaries (the replaced ones become the single rollback copy in backup\) and launcher pictures
& (Join-Path $PSScriptRoot 'stage_build.ps1') -Build $Build -Out $Out
foreach ($pic in 'background.png', 'btn.png', 'ps4_pad.png') { Copy-Item -Force (Join-Path $repo "launcher\$pic") $Out }
# DLSS bridge (MIT). NVIDIA's nvngx_dlss.dll is not redistributed: users copy it in themselves.
$bridge = Join-Path $Build 'bbport_dlss.dll'
if (Test-Path $bridge) { Copy-Item -Force $bridge $Out } else { Write-Warning 'bbport_dlss.dll not built; DLSS/DLAA options will be inactive' }
# Visual C++ runtime (the exe imports these; shipping them avoids the "VCRUNTIME140.dll missing" error)
$redist = Get-ChildItem 'C:\Program Files*\Microsoft Visual Studio\*\*\VC\Redist\MSVC\*\x64\Microsoft.VC143.CRT' -Directory -ErrorAction SilentlyContinue |
    Sort-Object FullName -Descending | Select-Object -First 1
if ($redist) {
    foreach ($dll in 'msvcp140.dll', 'msvcp140_atomic_wait.dll', 'vcruntime140.dll', 'vcruntime140_1.dll') {
        $src = Join-Path $redist.FullName $dll
        if (Test-Path $src) { Copy-Item -Force $src $Out } else { Write-Warning "$dll not found in $($redist.FullName)" }
    }
} else {
    Write-Warning 'Visual C++ redistributable folder not found; users will need the VC++ 2015-2022 x64 runtime installed'
}
# user template: config without machine/user specific sections, controls, memory patches
$user = Join-Path $Out 'user'
New-Item -ItemType Directory -Force $user, (Join-Path $user 'input_config'), (Join-Path $user 'patches') | Out-Null
Copy-Item -Recurse -Force (Join-Path $repo 'launcher\prompt_packs') $user
$releaseTools = Join-Path $Out 'tools'
New-Item -ItemType Directory -Force $releaseTools | Out-Null
Copy-Item -Force (Join-Path $repo 'tools\select_button_prompts.ps1') $releaseTools
$fontHelper = Join-Path $Build 'prompt-font-helper'
if (-not (Test-Path (Join-Path $fontHelper 'nhl24-font-patch.exe')) -or
    -not (Test-Path (Join-Path $fontHelper 'ooz.exe'))) {
    throw 'Font helper missing. Run tools\prompt-font-helper\build.ps1 first.'
}
$helperOut = Join-Path $releaseTools 'font-helper'
New-Item -ItemType Directory -Force $helperOut | Out-Null
Copy-Item -Force (Join-Path $fontHelper 'nhl24-font-patch.exe'), (Join-Path $fontHelper 'ooz.exe') $helperOut
$decoderSourceOut = Join-Path $helperOut 'ooz-source'
New-Item -ItemType Directory -Force $decoderSourceOut | Out-Null
Get-ChildItem -LiteralPath (Join-Path $fontHelper 'ooz-source') -File | Copy-Item -Destination $decoderSourceOut -Force
$userConfig = Join-Path $user 'config.json'
if ($ResetUserConfig -or -not (Test-Path $userConfig)) {
    $cfg = Get-Content (Join-Path $Build 'user\config.json') -Raw | ConvertFrom-Json
    foreach ($section in 'Launcher') { if ($cfg.PSObject.Properties[$section]) { $cfg.PSObject.Properties.Remove($section) } }
    if ($cfg.General) {
        foreach ($k in 'addon_install_dir', 'font_dir', 'home_dir', 'sys_modules_dir') { if ($null -ne $cfg.General.PSObject.Properties[$k]) { $cfg.General.$k = '' } }
    }
    if ($cfg.GPU -and $null -ne $cfg.GPU.PSObject.Properties['dump_shaders']) { $cfg.GPU.dump_shaders = $false }
    if ($cfg.Vulkan -and $null -ne $cfg.Vulkan.PSObject.Properties['gpu_id']) { $cfg.Vulkan.gpu_id = -1 }
    $cfg | ConvertTo-Json -Depth 20 | Out-File -Encoding utf8 $userConfig
} else {
    Write-Host "Keeping existing $userConfig (use -ResetUserConfig to replace it)"
}
foreach ($ini in 'default.ini', 'global.ini') {
    $target = Join-Path $user "input_config\$ini"
    if ($ResetUserConfig -or -not (Test-Path $target)) {
        Copy-Item -Force (Join-Path $Build "user\input_config\$ini") $target
    } else {
        Write-Host "Keeping existing $target"
    }
}
Copy-Item -Force (Join-Path $repo 'game_patches\nhl24.xml') (Join-Path $user 'patches')
# readme
@'
NHL24 PC - ready-to-run package
================================
1. Keep this folder together (nhl24.exe, launcher.exe, *.dll, *.png, user\).
   Put it somewhere you can write to (not Program Files), path without special characters is safest.
2. Start launcher.exe. Choose "Install PKG" and pick your NHL 24 BASE GAME package (v01.00, title ID
   CUSA37933 or CUSA37934). Do NOT install the update PKG: the port needs game version 1.00; with the 1.6 update the
   game freezes at the first puck drop. The game is extracted into game\ next to the launcher.
3. Press PLAY. Settings (resolution, fullscreen, vsync, sharpening, controls) are in the launcher.
   Saves, profile and the shader cache are created under user\ on first run; the first minutes of
   play stutter while shaders compile, it gets smooth afterwards.
4. Red zone protection is enabled automatically on Windows.
5. DLSS / DLAA (NVIDIA RTX only): NVIDIA's DLSS library is not included. Copy nvngx_dlss.dll
   (version 3.x or newer, from any game that ships DLSS) next to nhl24.exe, then pick a DLSS
   mode under Upscaler in the launcher. "DLSS (DLAA native)" replaces the game's anti-aliasing.

Requirements: Windows 10/11 x64, a Vulkan 1.3 GPU with current drivers (NVIDIA GTX 10xx+/RTX, AMD RDNA),
8 GB RAM (16 GB recommended), ~40 GB disk for the extracted game. A gamepad (Xbox/DualShock/DualSense)
works out of the box; keyboard mapping is in user\input_config\default.ini.
If a Visual C++ runtime DLL is missing, install the Microsoft Visual C++ 2015-2022 x64 Redistributable.

Source, documentation and issues: https://github.com/HajDEO/nhl24pc

Slovensky: spustite launcher.exe, cez "Install PKG" vyberte PKG základnej hry NHL 24 v01.00 (update
neinštalujte: port potrebuje verziu hry 1.00, s update 1.6 hra zamrzne pri prvom vhadzovaní), hra sa
rozbalí do game\ vedľa launchera; potom PLAY. Uložené pozície a profil
vznikajú v user\ pri prvom spustení. Ochrana red zone je v systéme Windows zapnutá automaticky.
'@ | Out-File -Encoding utf8 (Join-Path $Out 'README.txt')
Get-ChildItem $Out -Recurse -File | Measure-Object -Property Length -Sum | ForEach-Object { 'release: {0} files, {1:N1} MB -> {2}' -f $_.Count, ($_.Sum / 1MB), $Out }

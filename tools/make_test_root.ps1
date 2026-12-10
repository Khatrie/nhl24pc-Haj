# Builds an isolated, runnable test root for a candidate nhl24.exe WITHOUT touching release\.
#   game\  -> directory junction to release\game (33 GB of game files, not copied)
#   user\  -> private copy of a frozen snapshot of release\user (config, saves, caches), minus bulky
#             logs/captures/screenshots/temp. Candidate runs can never modify release\user.
#   exe, VC runtime DLLs, pngs -> copied; the exe is the candidate you pass in.
# Usage: powershell -NoProfile -ExecutionPolicy Bypass -File tools\make_test_root.ps1 -Name warmup-a -Exe C:\github\nhl24pc-parallel-warmup\build\nhl24.exe [-RefreshSnapshot] [-Reseed]
param(
    [Parameter(Mandatory)][string]$Name,
    [Parameter(Mandatory)][string]$Exe,
    [string]$Release = 'C:\github\nhl24pc-hilals\release',
    [string]$Roots = 'C:\github\nhl24pc-test-roots',
    [switch]$RefreshSnapshot,   # re-take the frozen user snapshot from release\user
    [switch]$Reseed             # replace an existing root's user\ with the frozen snapshot
)
$ErrorActionPreference = 'Stop'
$Release = (Resolve-Path $Release).Path
$Exe = (Resolve-Path $Exe).Path
if (-not (Test-Path (Join-Path $Release 'game\eboot.bin'))) { throw "game\eboot.bin not found under $Release" }
New-Item -ItemType Directory -Force $Roots | Out-Null
$Roots = (Resolve-Path $Roots).Path
if ($Roots.StartsWith($Release, [StringComparison]::OrdinalIgnoreCase)) { throw 'Roots must be outside release\' }
$excl = @('captures', 'log', 'screenshots', 'temp', 'prompt_investigation')

$snap = Join-Path $Roots '_frozen_user'
if ($RefreshSnapshot -or -not (Test-Path $snap)) {
    Write-Host "Taking frozen snapshot of release\user -> $snap"
    robocopy (Join-Path $Release 'user') $snap /E /XJ /XD $excl /R:1 /W:1 /NFL /NDL /NJH /NJS /NP | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "snapshot robocopy failed ($LASTEXITCODE)" }
    (Get-Date -Format o) | Out-File (Join-Path $snap '..\_frozen_user.taken.txt')
}

$root = Join-Path $Roots $Name
New-Item -ItemType Directory -Force $root | Out-Null
$dstExe = Join-Path $root 'nhl24.exe'
# The exe may already live in this root (re-seeding an existing root): copying a file onto itself throws,
# which with ErrorActionPreference=Stop aborted the script BEFORE the user\ reseed below. Skip it then.
if (-not (Test-Path $dstExe) -or ((Resolve-Path $dstExe).Path -ne $Exe)) { Copy-Item -Force $Exe $dstExe }
Get-ChildItem $Release -File | Where-Object { $_.Extension -in '.dll', '.png' } | Copy-Item -Destination $root -Force

$gameLink = Join-Path $root 'game'
if (-not (Test-Path $gameLink)) { New-Item -ItemType Junction -Path $gameLink -Target (Join-Path $Release 'game') | Out-Null }

$user = Join-Path $root 'user'
if ($Reseed -and (Test-Path $user)) { Remove-Item -Recurse -Force $user }
if (-not (Test-Path $user)) {
    robocopy $snap $user /E /XJ /R:1 /W:1 /NFL /NDL /NJH /NJS /NP | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "user robocopy failed ($LASTEXITCODE)" }
    New-Item -ItemType Directory -Force (Join-Path $user 'log') | Out-Null
}
[pscustomobject]@{
    name = $Name; exe_source = $Exe; exe_sha256 = (Get-FileHash $Exe).Hash
    game_junction = (Join-Path $Release 'game'); snapshot = $snap; created = (Get-Date -Format o)
} | ConvertTo-Json | Out-File (Join-Path $root 'test_root.json') -Encoding utf8
Write-Host "Test root ready: $root"
Write-Host "Launch: `"$root\nhl24.exe`" -g `"$root\game\eboot.bin`" -p nhl24.xml   (set the same NHLPORT_* env as run_candidate.ps1)"

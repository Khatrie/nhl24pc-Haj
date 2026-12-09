# Copies freshly built binaries into the release folder and keeps exactly one rollback copy of each:
# the binary being replaced moves to <Out>\backup\<name>_<sha256-8>.exe and every older backup of
# that binary is removed. Staging the same build twice changes nothing.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\stage_build.ps1 [-Build ..\build] [-Out ..\release] [-Names nhl24.exe,launcher.exe]
param(
    [string]$Build = (Join-Path $PSScriptRoot '..\build'),
    [string]$Out = (Join-Path $PSScriptRoot '..\release'),
    [string[]]$Names = @('nhl24.exe', 'launcher.exe')
)
$ErrorActionPreference = 'Stop'
$backup = Join-Path $Out 'backup'
New-Item -ItemType Directory -Force $Out | Out-Null
foreach ($name in $Names) {
    $src = Join-Path $Build $name
    if (-not (Test-Path $src)) { throw "$name missing in $Build - build it first" }
    $dst = Join-Path $Out $name
    $stem = [IO.Path]::GetFileNameWithoutExtension($name)
    $newHash = (Get-FileHash $src -Algorithm SHA256).Hash.Substring(0, 8).ToLower()
    if (Test-Path $dst) {
        $oldHash = (Get-FileHash $dst -Algorithm SHA256).Hash.Substring(0, 8).ToLower()
        if ($oldHash -eq $newHash) {
            "$name unchanged ($newHash)"
            continue
        }
        New-Item -ItemType Directory -Force $backup | Out-Null
        $rollback = Join-Path $backup "${stem}_$oldHash.exe"
        Get-ChildItem $backup -Filter "${stem}_*.exe" | Where-Object { $_.FullName -ne $rollback } |
            Remove-Item -Force
        Move-Item -Force $dst $rollback
        "$name $oldHash -> $newHash (rollback: backup\${stem}_$oldHash.exe)"
    } else {
        "$name staged ($newHash)"
    }
    Copy-Item -Force $src $dst
}

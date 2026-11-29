$env:NHLPORT_REDZONE_PARALLEL = "1"
$releaseDir = Join-Path $PSScriptRoot '..\release'
Start-Process -FilePath (Join-Path $releaseDir 'launcher.exe') -WorkingDirectory $releaseDir

# Paired startup benchmark: ABBA (baseline, warmup-a, warmup-a, baseline). Before every run the test root's user\ is
# re-seeded from the frozen snapshot, so every run starts with identical shader/driver caches. The game is launched,
# the "Pipeline warm-up took" log line is awaited, then it is closed ~20 s later. Never touches release\.
param(
    [string]$Roots = 'C:\github\nhl24pc-test-roots',
    [string]$Main = 'C:\github\nhl24pc-hilals',
    [Parameter(Mandatory)][string[]]$Order,   # e.g. -Order baseline,candidate,candidate,baseline (roots from make_test_root.ps1)
    [int]$TimeoutSec = 600,
    [int]$SettleSec = 20
)
$ErrorActionPreference = 'Stop'
$out = Join-Path $Roots ("results\startup-" + (Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Force $out | Out-Null
$summary = @()
$i = 0
foreach ($name in $Order) {
    $i++
    $root = Join-Path $Roots $name
    $exe = Join-Path $root 'nhl24.exe'
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Main 'tools\make_test_root.ps1') -Name $name -Exe $exe -Reseed | Out-Null
    $log = Join-Path $root 'user\log\shad_log.txt'
    Remove-Item $log -ErrorAction SilentlyContinue
    $env:NHLPORT_PROMPT_LAYOUT = 'xbox'; $env:NHLPORT_FORCE_ANISO = '16'; $env:NHLPORT_LOD_BIAS = '0.00'
    $env:DISABLE_VK_LAYER_reshade_1 = '1'
    Remove-Item Env:NHLPORT_DIAG, Env:NHLPORT_DIAG_FRAMES, Env:NHLPORT_DIAG_MARKER_ONLY, Env:NHLPORT_CP_SAMPLE -ErrorAction SilentlyContinue
    Write-Host "[$i/$($Order.Count)] launching $name"
    $p = Start-Process -FilePath $exe -ArgumentList @('-g', "`"$(Join-Path $root 'game\eboot.bin')`"", '-p', 'nhl24.xml') `
         -WorkingDirectory $root -PassThru
    $sw = [Diagnostics.Stopwatch]::StartNew(); $seen = $false
    while ($sw.Elapsed.TotalSeconds -lt $TimeoutSec -and -not $p.HasExited) {
        Start-Sleep -Seconds 2
        if ((Test-Path $log) -and (Select-String -Path $log -Pattern 'Pipeline warm-up took' -Quiet)) { $seen = $true; break }
    }
    if ($seen) { Start-Sleep -Seconds $SettleSec }
    if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force; $p.WaitForExit() }
    $dest = Join-Path $out ("{0}-{1}" -f $i, $name)
    New-Item -ItemType Directory -Force $dest | Out-Null
    if (Test-Path $log) { Copy-Item $log $dest }
    Get-ChildItem (Join-Path $root 'user\log') -Filter 'crash_*.dmp' -ErrorAction SilentlyContinue | Copy-Item -Destination $dest
    $lines = if (Test-Path $log) { Select-String -Path $log -Pattern 'Pipeline warm-up took|Parsed \d+ pipelines|Created \d+ pipelines|Preloaded \d+|cached pipelines skipped|failed to build|dropped' | ForEach-Object { $_.Line.Trim() } } else { @() }
    $lines | Set-Content (Join-Path $dest 'warmup_lines.txt')
    $summary += [pscustomobject]@{ run = $i; root = $name; exe_sha256 = (Get-FileHash $exe).Hash; warmup_seen = $seen; exit = $p.ExitCode; lines = ($lines -join ' | ') }
    Write-Host "    warm-up line seen: $seen"
}
$summary | ConvertTo-Json -Depth 3 | Set-Content (Join-Path $out 'summary.json')
Write-Host "Results: $out"

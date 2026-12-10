# Paired CPU-vs-CPU match benchmark across test roots (default ABBA: baseline, scene-720p, scene-720p, baseline).
# Per run: diagnostics on (frames.csv incl. scene_w/scene_h), menu sequence into Play Now, MatchSec of match, screenshots at
# +60 s and +180 s after the sequence, graceful close. Samples process/system memory every 5 s. Never touches release\.
param(
    [string[]]$Order = @('baseline', 'scene-720p', 'scene-720p', 'baseline'),
    [int]$MatchSec = 240,
    [string]$Roots = 'C:\github\nhl24pc-test-roots',
    [string]$Main = 'C:\github\nhl24pc-hilals'
)
$ErrorActionPreference = 'Stop'
$out = Join-Path $Roots ("results\match-" + (Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Force $out | Out-Null
$key = Join-Path $Main 'tools\game_key.ps1'
$trace = Join-Path $out 'trace.log'
function T($m) { $l = "[{0}] {1}" -f (Get-Date -Format 'HH:mm:ss'), $m; Write-Host $l; Add-Content $trace $l }
function Mem($p) { try { $p.Refresh(); $os = Get-CimInstance Win32_OperatingSystem
    "private {0:N0} MB, free commit {1:N0} MB, free RAM {2:N0} MB" -f ($p.PrivateMemorySize64/1MB), ($os.FreeVirtualMemory/1KB), ($os.FreePhysicalMemory/1KB) } catch { 'n/a' } }
function WaitMem($p, $sec, $tag) { $end = (Get-Date).AddSeconds($sec); while ((Get-Date) -lt $end -and -not $p.HasExited) { Start-Sleep -Seconds 5; T "$tag $(Mem $p)" } }
$i = 0
foreach ($name in $Order) {
    $i++
    # stop any game instance started from the test roots (never one started from elsewhere)
    foreach ($g in @(Get-Process nhl24 -ErrorAction SilentlyContinue)) {
        if ($g.Path -and $g.Path.StartsWith($Roots, [StringComparison]::OrdinalIgnoreCase)) { T "closing leftover test game pid $($g.Id)"; $g.CloseMainWindow() | Out-Null; if (-not $g.WaitForExit(20000)) { $g.Kill() } }
        else { throw "nhl24 is running from $($g.Path); close it first" }
    }
    $root = Join-Path $Roots $name
    $exe = Join-Path $root 'nhl24.exe'
    $logDir = Join-Path $root 'user\log'
    Get-ChildItem $logDir -File -ErrorAction SilentlyContinue | Remove-Item -Force
    # the game writes an ~800 MB replay buffer here every match; it is recreated on launch, so clear it to save disk
    Remove-Item -Recurse -Force (Join-Path $root 'user\temp') -ErrorAction SilentlyContinue
    $free = (Get-PSDrive C).Free / 1GB
    if ($free -lt 3) { T ("C: has only {0:N1} GB free; stopping before run $i" -f $free); break }
    $env:NHLPORT_PROMPT_LAYOUT = 'xbox'; $env:NHLPORT_FORCE_ANISO = '16'; $env:NHLPORT_LOD_BIAS = '0.00'; $env:DISABLE_VK_LAYER_reshade_1 = '1'
    $env:NHLPORT_DIAG = '1'; $env:NHLPORT_DIAG_FRAMES = '1'; $env:NHLPORT_DIAG_MARKER_ONLY = '0'
    Remove-Item Env:NHLPORT_CP_SAMPLE -ErrorAction SilentlyContinue
    $psi = New-Object Diagnostics.ProcessStartInfo
    $psi.FileName = $exe; $psi.Arguments = "-g `"$(Join-Path $root 'game\eboot.bin')`" -p nhl24.xml"
    $psi.WorkingDirectory = $root; $psi.UseShellExecute = $true
    $launch = Get-Date
    $p = [Diagnostics.Process]::Start($psi)
    T "[$i/$($Order.Count)] launched $name pid $($p.Id) exe $((Get-FileHash $exe).Hash.Substring(0,12))"
    $log = Join-Path $logDir 'shad_log.txt'
    $sw = [Diagnostics.Stopwatch]::StartNew(); $seen = $false
    while ($sw.Elapsed.TotalSeconds -lt 300 -and -not $p.HasExited) {
        Start-Sleep -Seconds 2
        if ((Test-Path $log) -and (Select-String -Path $log -Pattern 'Pipeline warm-up took' -Quiet)) { $seen = $true; break }
    }
    if (-not $seen) { T "warm-up not seen, skipping run"; if (-not $p.HasExited) { $p.Kill() }; continue }
    Start-Sleep -Seconds 15
    foreach ($s in @('n',15,'n',2,'n',2,'n',5,'c','n',1,'n',1,'n',1,'n',1,'n',5,'n')) {
        if ($p.HasExited) { break }
        if ($s -is [int]) { Start-Sleep -Seconds $s } else { & powershell -NoProfile -ExecutionPolicy Bypass -File $key -ProcessName nhl24 -Keys $s | Out-Null }
    }
    $seqEnd = Get-Date
    T "sequence sent ($([int]($seqEnd - $launch).TotalSeconds) s after launch)"
    WaitMem $p 60 'match'
    if (-not $p.HasExited) { & powershell -NoProfile -ExecutionPolicy Bypass -File $key -ProcessName nhl24 -Shot (Join-Path $out "$i-$name-060s.png") -WaitMs 300 | Out-Null; T 'shot +60 s' }
    WaitMem $p 120 'match'
    if (-not $p.HasExited) { & powershell -NoProfile -ExecutionPolicy Bypass -File $key -ProcessName nhl24 -Shot (Join-Path $out "$i-$name-180s.png") -WaitMs 300 | Out-Null; T 'shot +180 s' }
    WaitMem $p ($MatchSec - 180) 'match'
    $crashed = $p.HasExited
    if (-not $p.HasExited) { $p.CloseMainWindow() | Out-Null; if (-not $p.WaitForExit(30000)) { $p.Kill(); $p.WaitForExit() } }
    T "run $i $name done: exit $($p.ExitCode), exited early: $crashed"
    $dest = Join-Path $out "$i-$name"; New-Item -ItemType Directory -Force $dest | Out-Null
    Get-ChildItem $logDir -File -ErrorAction SilentlyContinue | Copy-Item -Destination $dest
    [pscustomobject]@{ run = $i; root = $name; launch = $launch.ToString('o'); seq_end = $seqEnd.ToString('o'); seq_end_after_launch_s = [int]($seqEnd - $launch).TotalSeconds; exit = $p.ExitCode; early_exit = $crashed } |
        ConvertTo-Json | Set-Content (Join-Path $dest 'run.json')
    Remove-Item -Recurse -Force (Join-Path $root 'user\temp') -ErrorAction SilentlyContinue
    Start-Sleep -Seconds 10
}
T "all done: $out"

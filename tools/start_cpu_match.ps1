# Launches a test root, waits for startup warm-up, then plays the user's menu sequence into a CPU-vs-CPU Play Now.
# Keys (default.ini keyboard map): A=cross=n, Y=triangle=c.  The game is left running once the match is loading.
# Sequence: A,W15,A,W2,A,W2,A,W5,Y,A,W1,A,W1,A,W1,A,W1,A,W5,A
param(
    [string]$Name = 'baseline',
    [string]$Roots = 'C:\github\nhl24pc-test-roots',
    [string]$Main = 'C:\github\nhl24pc-hilals',
    [int]$StartDelaySec = 15,    # extra wait after the warm-up log line before the first A
    [int]$TimeoutSec = 300,
    [switch]$Reseed,
    [string]$GamePath,
    [switch]$FrameDiagnostics,
    [int]$MatchSeconds = 0,
    [switch]$CpSample,
    [int]$ShotEverySec = 0
)
$ErrorActionPreference = 'Stop'
$root = Join-Path $Roots $Name
$exe = Join-Path $root 'nhl24.exe'
if ($Reseed) { & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Main 'tools\make_test_root.ps1') -Name $Name -Exe $exe -Reseed | Out-Null }
$log = Join-Path $root 'user\log\shad_log.txt'
Remove-Item $log -ErrorAction SilentlyContinue
$env:NHLPORT_PROMPT_LAYOUT = 'xbox'; $env:NHLPORT_FORCE_ANISO = '16'; $env:NHLPORT_LOD_BIAS = '0.00'
$env:DISABLE_VK_LAYER_reshade_1 = '1'
Remove-Item Env:NHLPORT_DIAG, Env:NHLPORT_DIAG_FRAMES, Env:NHLPORT_DIAG_MARKER_ONLY, Env:NHLPORT_CP_SAMPLE -ErrorAction SilentlyContinue
if ($FrameDiagnostics) { $env:NHLPORT_DIAG = '1'; $env:NHLPORT_DIAG_FRAMES = '1' }
if ($CpSample) { $env:NHLPORT_DIAG = '1'; $env:NHLPORT_CP_SAMPLE = '1' }
# Launch fully detached (ShellExecute) so closing this console window can never take the game down with it.
$trace = Join-Path $Roots "start_cpu_match_$Name.log"
function Write-MatchTrace($message) {
    $line = "[{0}] {1}" -f (Get-Date -Format 'HH:mm:ss'), $message
    Write-Host $line
    for ($attempt = 1; $attempt -le 10; $attempt++) {
        try {
            [System.IO.File]::AppendAllText($trace, "$line$([Environment]::NewLine)")
            return
        } catch [System.IO.IOException] {
            if ($attempt -eq 10) {
                Write-Warning "Could not append to $trace. The line is available in the console."
                return
            }
            Start-Sleep -Milliseconds 30
        }
    }
}
function Close-FailedMatch([Diagnostics.Process]$game) {
    if (!$game.HasExited) {
        [void]$game.CloseMainWindow()
        if (!$game.WaitForExit(30000)) {
            $game.Kill()
            if (!$game.WaitForExit(10000)) { throw "Game PID $($game.Id) did not exit after startup failed" }
        }
    }
    Write-MatchTrace "game exited, code $($game.ExitCode)"
}
Set-Content $trace ''
$psi = New-Object Diagnostics.ProcessStartInfo
$psi.FileName = $exe
if (!$GamePath) { $GamePath = Join-Path $root 'game\eboot.bin' }
$psi.Arguments = "-g `"$((Resolve-Path -LiteralPath $GamePath).Path)`" -p nhl24.xml"
$psi.WorkingDirectory = $root
$psi.UseShellExecute = $true
$p = [Diagnostics.Process]::Start($psi)
Write-MatchTrace "launched $Name (pid $($p.Id))"
$sw = [Diagnostics.Stopwatch]::StartNew(); $seen = $false
while ($sw.Elapsed.TotalSeconds -lt $TimeoutSec -and -not $p.HasExited) {
    Start-Sleep -Seconds 2
    if ((Test-Path $log) -and (Select-String -Path $log -Pattern 'Pipeline warm-up took' -Quiet)) { $seen = $true; break }
}
if (-not $seen) {
    Write-MatchTrace 'warm-up line not seen; closing the game'
    Close-FailedMatch $p
    exit 3
}
Write-MatchTrace "warm-up done after $([int]$sw.Elapsed.TotalSeconds) s; waiting $StartDelaySec s"
Start-Sleep -Seconds $StartDelaySec
$key = Join-Path $Main 'tools\game_key.ps1'
$steps = @('n',15,'n',2,'n',2,'n',5,'c','n',1,'n',1,'n',1,'n',1,'n',5,'n')
foreach ($s in $steps) {
    if ($s -is [int]) { Start-Sleep -Seconds $s } else { & powershell -NoProfile -ExecutionPolicy Bypass -File $key -GamePid $p.Id -Keys $s | Out-Null; if ($LASTEXITCODE) { throw "Input failed for game PID $($p.Id)" }; Write-MatchTrace "pressed $s (game alive: $(-not $p.HasExited))" }
}
Write-MatchTrace 'sequence sent - game is loading the match'
# Self-healing start: the match is on when the frames CSV shows sustained on-ice work (1,000+
# draws and dispatches per frame). Until then the team select (or a menu) may have missed a key:
# resend Y and the A presses as background key messages (no window focus), up to 5 times.
$frames = Join-Path $root 'user\log\nhl24_frames.csv'
function Test-OnIce {
    if (-not (Test-Path $frames)) { return $null }
    $head = (Get-Content $frames -TotalCount 1) -split ','
    $di = [Array]::IndexOf($head, 'draws'); $pi = [Array]::IndexOf($head, 'dispatches')
    if ($di -lt 0) { return $null }
    $tail = Get-Content $frames -Tail 120 | Where-Object { $_ -notlike 'session*' }
    if (@($tail).Count -lt 60) { return $false }
    $heavy = @($tail | Where-Object { $c = $_ -split ','; ([int]$c[$di] + $(if ($pi -ge 0) { [int]$c[$pi] } else { 0 })) -ge 1000 }).Count
    return $heavy -ge 0.8 * @($tail).Count
}
Add-Type @"
using System; using System.Runtime.InteropServices;
public static class SCM {
  [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint msg, IntPtr key, IntPtr flags);
  [DllImport("user32.dll")] public static extern uint MapVirtualKey(uint key, uint mode);
}
"@
function Send-BackgroundKey([char]$k) {
    $p.Refresh()
    $vk = [int][char]::ToUpper($k)
    $flags = 1 -bor ([int][SCM]::MapVirtualKey($vk, 0) -shl 16)
    [void][SCM]::PostMessage($p.MainWindowHandle, 0x100, [IntPtr]$vk, [IntPtr]$flags)
    Start-Sleep -Milliseconds 150
    [void][SCM]::PostMessage($p.MainWindowHandle, 0x101, [IntPtr]$vk, [IntPtr]($flags -bor [int]0xc0000000))
}
$onIce = $null
for ($attempt = 0; $attempt -le 5 -and -not $p.HasExited; $attempt++) {
    $deadline = (Get-Date).AddSeconds(30 + 15 * $attempt)
    while ((Get-Date) -lt $deadline -and -not $p.HasExited) {
        Start-Sleep -Seconds 5
        $onIce = Test-OnIce
        if ($onIce -ne $false) { break }
    }
    if ($onIce -ne $false) { break }
    if ($attempt -eq 5) { break }
    Write-MatchTrace "match not on ice yet; retry $($attempt + 1)/5: background Y then A x6"
    Send-BackgroundKey 'c'
    foreach ($i in 1..6) { Start-Sleep -Seconds 2; Send-BackgroundKey 'n' }
}
if ($onIce -eq $false) {
    Write-MatchTrace 'match never reached the ice after 5 retries; closing the game'
    Close-FailedMatch $p
    exit 3
}
if ($onIce) { Write-MatchTrace 'match on ice' }
if (-not $p.HasExited) { & powershell -NoProfile -ExecutionPolicy Bypass -File $key -GamePid $p.Id -Shot (Join-Path $Roots "start_cpu_match_$Name.png") -WaitMs 500 | Out-Null; if (!$LASTEXITCODE) { Write-MatchTrace 'screenshot saved' } }
if ($MatchSeconds -gt 0 -and !$p.HasExited) {
    $left = [Math]::Max(0, $MatchSeconds - 20)
    for ($i = 2; $ShotEverySec -gt 0 -and $left -gt $ShotEverySec -and !$p.WaitForExit(1000 * $ShotEverySec); $i++) {
        $left -= $ShotEverySec
        & powershell -NoProfile -ExecutionPolicy Bypass -File $key -GamePid $p.Id -Shot (Join-Path $Roots "start_cpu_match_$($Name)_$i.png") -WaitMs 500 | Out-Null
    }
    if (!$p.WaitForExit(1000 * $left)) {
        [void]$p.CloseMainWindow()
        if (!$p.WaitForExit(30000)) { throw "Match finished but game PID $($p.Id) did not close" }
    }
}
Write-MatchTrace "watching game; Ctrl+C or close the game when done"
while (-not $p.HasExited) {
    Start-Sleep -Seconds 5
    try { $p.Refresh(); $os = Get-CimInstance Win32_OperatingSystem
          Write-MatchTrace ("alive: private {0:N0} MB, working set {1:N0} MB, free RAM {2:N0} MB, free commit {3:N0} MB" -f ($p.PrivateMemorySize64/1MB), ($p.WorkingSet64/1MB), ($os.FreePhysicalMemory/1KB), ($os.FreeVirtualMemory/1KB)) } catch {}
}
Write-MatchTrace "game exited, code $($p.ExitCode)"
# The game's replay buffer (~0.9 GB) is scratch; drop it so test roots do not fill the disk.
Remove-Item (Join-Path $root 'user\temp\CUSA37934\_replay0.bin') -ErrorAction SilentlyContinue

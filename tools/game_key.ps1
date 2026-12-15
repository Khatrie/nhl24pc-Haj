# Sends keyboard keys to the running game window (foreground + keybd_event) and optionally saves a
# scaled screenshot of the window. Usage: game_key.ps1 -Keys "n" [-Shot logs\x.png] [-WaitMs 4000]
param(
    [string]$Keys = '',
    [string]$Shot = '',
    [int]$WaitMs = 4000,
    [string]$ProcessName = 'nhl24',
    [int]$GamePid
)
$ErrorActionPreference = 'Stop'
Add-Type @"
using System; using System.Runtime.InteropServices;
public static class GK {
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr hWnd);
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
  [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint msg, IntPtr key, IntPtr flags);
  [DllImport("user32.dll")] public static extern uint MapVirtualKey(uint key, uint mode);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr hWnd, int n);
  [DllImport("user32.dll")] public static extern void keybd_event(byte bVk, byte bScan, uint dwFlags, UIntPtr dwExtraInfo);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out GKRECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint flags);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, IntPtr pid);
  [DllImport("kernel32.dll")] public static extern uint GetCurrentThreadId();
  [DllImport("user32.dll")] public static extern bool AttachThreadInput(uint a, uint b, bool attach);
  [DllImport("user32.dll")] public static extern bool BringWindowToTop(IntPtr h);
}
[StructLayout(LayoutKind.Sequential)] public struct GKRECT { public int L, T, R, B; }
"@
$game = if ($GamePid) { Get-Process -Id $GamePid } else { Get-Process -Name $ProcessName -ErrorAction SilentlyContinue | Select-Object -First 1 }
if (-not $game) { throw "$ProcessName is not running" }
if ($game.MainWindowHandle -eq [IntPtr]::Zero) { throw "Game PID $($game.Id) has no window" }
# Windows only lets the foreground owner hand focus over: a lone SetForegroundWindow fails while
# another window is in use, and the game ignores background key messages on its title screen.
# An ALT tap and a temporary input attach to the foreground thread make the switch allowed.
function Set-GameForeground {
    $h = $game.MainWindowHandle
    [void][GK]::ShowWindow($h, 9)
    if ([GK]::GetForegroundWindow() -eq $h) { return }
    $fgThread = [GK]::GetWindowThreadProcessId([GK]::GetForegroundWindow(), [IntPtr]::Zero)
    $me = [GK]::GetCurrentThreadId()
    $attached = $fgThread -ne 0 -and $fgThread -ne $me -and [GK]::AttachThreadInput($me, $fgThread, $true)
    [GK]::keybd_event(0x12, 0, 0, [UIntPtr]::Zero)
    [GK]::keybd_event(0x12, 0, 2, [UIntPtr]::Zero)
    [void][GK]::BringWindowToTop($h)
    [void][GK]::SetForegroundWindow($h)
    if ($attached) { [void][GK]::AttachThreadInput($me, $fgThread, $false) }
}
Set-GameForeground
Start-Sleep -Milliseconds 500
foreach ($k in $Keys.ToCharArray()) {
    if ($k -eq ' ') { Start-Sleep -Milliseconds 700; continue }
    $vk = [byte][char]::ToUpper($k)
    if ([GK]::GetForegroundWindow() -ne $game.MainWindowHandle) { Set-GameForeground; Start-Sleep -Milliseconds 200 }
    if ([GK]::GetForegroundWindow() -ne $game.MainWindowHandle) {
        "posted $k without focus"
        $flags = 1 -bor ([int][GK]::MapVirtualKey($vk, 0) -shl 16)
        if (![GK]::PostMessage($game.MainWindowHandle, 0x100, [IntPtr][int]$vk, [IntPtr]$flags)) { throw 'Game key-down failed' }
        Start-Sleep -Milliseconds 150
        if (![GK]::PostMessage($game.MainWindowHandle, 0x101, [IntPtr][int]$vk, [IntPtr]($flags -bor [int]0xc0000000))) { throw 'Game key-up failed' }
        Start-Sleep -Milliseconds 400
        continue
    }
    [GK]::keybd_event($vk, 0, 0, [UIntPtr]::Zero)
    Start-Sleep -Milliseconds 150
    [GK]::keybd_event($vk, 0, 2, [UIntPtr]::Zero)
    Start-Sleep -Milliseconds 400
    "pressed $k"
}
if ($Shot) {
    Start-Sleep -Milliseconds $WaitMs
    Add-Type -AssemblyName System.Drawing
    $r = New-Object GKRECT
    [void][GK]::GetWindowRect($game.MainWindowHandle, [ref]$r)
    $bmp = New-Object System.Drawing.Bitmap ($r.R - $r.L), ($r.B - $r.T)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    if ([GK]::GetForegroundWindow() -eq $game.MainWindowHandle) {
        $g.CopyFromScreen($r.L, $r.T, 0, 0, $bmp.Size)
    } else {
        $dc = $g.GetHdc()
        try {
            if (![GK]::PrintWindow($game.MainWindowHandle, $dc, 2)) { throw 'Game window capture failed' }
        } finally { $g.ReleaseHdc($dc) }
    }
    $g.Dispose()
    $sh = [int](640 * $bmp.Height / $bmp.Width)
    $small = New-Object System.Drawing.Bitmap -ArgumentList 640, $sh
    $g2 = [System.Drawing.Graphics]::FromImage($small)
    $g2.DrawImage($bmp, 0, 0, $small.Width, $small.Height)
    $g2.Dispose()
    $small.Save($Shot)
    $bmp.Dispose(); $small.Dispose()
    "saved $Shot"
}

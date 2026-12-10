# Read-only: top processes by committed (private) memory, grouped by name, plus totals -> C:\github\nhl24pc-test-roots\diag_mem.txt
$out = 'C:\github\nhl24pc-test-roots\diag_mem.txt'
$os = Get-CimInstance Win32_OperatingSystem
"generated $(Get-Date -Format o)  commit limit {0:N0} MB, free commit {1:N0} MB, free RAM {2:N0} MB" -f ($os.TotalVirtualMemorySize/1KB), ($os.FreeVirtualMemory/1KB), ($os.FreePhysicalMemory/1KB) | Set-Content $out
Get-Process | Group-Object Name | ForEach-Object { [pscustomobject]@{ Name = $_.Name; Count = $_.Count; PrivateMB = [int](($_.Group | Measure-Object PrivateMemorySize64 -Sum).Sum / 1MB) } } |
  Sort-Object PrivateMB -Descending | Select-Object -First 30 | Format-Table -AutoSize | Out-String -Width 200 | Add-Content $out

"== page file / disk" | Add-Content $out
Get-CimInstance Win32_PageFileUsage | ForEach-Object { "page file {0}: allocated {1} MB, in use {2} MB, peak {3} MB" -f $_.Name, $_.AllocatedBaseSize, $_.CurrentUsage, $_.PeakUsage } | Add-Content $out
Get-Item C:\pagefile.sys -Force -ErrorAction SilentlyContinue | ForEach-Object { "pagefile.sys on disk: {0:N0} MB" -f ($_.Length/1MB) } | Add-Content $out
Get-PSDrive -PSProvider FileSystem | ForEach-Object { "drive {0}: free {1:N1} GB" -f $_.Name, ($_.Free/1GB) } | Add-Content $out
"== folder sizes" | Add-Content $out
$dirs = @('C:\github\nhl24pc-test-roots\baseline\user','C:\github\nhl24pc-test-roots\scene-720p\user','C:\github\nhl24pc-test-roots\scene-540p\user','C:\github\nhl24pc-test-roots\warmup-a\user','C:\github\nhl24pc-test-roots\_frozen_user','C:\github\nhl24pc-test-roots\results',"$env:LOCALAPPDATA\NVIDIA\DXCache","$env:LOCALAPPDATA\NVIDIA\GLCache","$env:LOCALAPPDATA\Temp",'C:\Windows\Temp')
foreach ($d in $dirs) { if (Test-Path $d) { $sz = (Get-ChildItem $d -Recurse -File -Force -ErrorAction SilentlyContinue | Measure-Object Length -Sum).Sum; "{0,10:N0} MB  {1}" -f ($sz/1MB), $d | Add-Content $out } }
"== files > 500 MB written in the last 30 min on C: (top-level scan of likely places)" | Add-Content $out
foreach ($d in @('C:\', "$env:LOCALAPPDATA", "$env:TEMP", 'C:\github', 'C:\ProgramData')) { Get-ChildItem $d -Recurse -File -Force -ErrorAction SilentlyContinue -Depth 4 | Where-Object { $_.Length -gt 500MB -and $_.LastWriteTime -gt (Get-Date).AddMinutes(-30) } | ForEach-Object { "{0,10:N0} MB  {1}" -f ($_.Length/1MB), $_.FullName } | Add-Content $out }
"done2" | Add-Content $out

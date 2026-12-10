# Writes Windows' own record of how nhl24.exe processes ended (app crashes, WER, GPU driver resets, memory exhaustion)
# over the last 12 hours to C:\github\nhl24pc-test-roots\diag_exit.txt. Read-only.
$out = 'C:\github\nhl24pc-test-roots\diag_exit.txt'
$since = (Get-Date).AddHours(-12)
"generated $(Get-Date -Format o)" | Set-Content $out
"== Application log: app errors / hangs / WER for nhl24" | Add-Content $out
Get-WinEvent -FilterHashtable @{LogName='Application'; StartTime=$since; Id=1000,1001,1002,1026} -ErrorAction SilentlyContinue |
  Where-Object { $_.Message -match 'nhl24' } | ForEach-Object { "--- $($_.TimeCreated) id=$($_.Id) $($_.ProviderName)`n$($_.Message)" } | Add-Content $out
"== System log: display driver resets, resource exhaustion" | Add-Content $out
Get-WinEvent -FilterHashtable @{LogName='System'; StartTime=$since} -ErrorAction SilentlyContinue |
  Where-Object { $_.ProviderName -match 'nvlddmkm|Display|Resource-Exhaustion' -or $_.Id -in 4101,2004 } |
  ForEach-Object { "--- $($_.TimeCreated) id=$($_.Id) $($_.ProviderName)`n$($_.Message)" } | Add-Content $out
"== Resource exhaustion detector" | Add-Content $out
Get-WinEvent -FilterHashtable @{LogName='Microsoft-Windows-Resource-Exhaustion-Detector/Operational'; StartTime=$since} -ErrorAction SilentlyContinue |
  ForEach-Object { "--- $($_.TimeCreated) $($_.Message)" } | Add-Content $out
"== WER report folders" | Add-Content $out
Get-ChildItem "$env:LOCALAPPDATA\Microsoft\Windows\WER\ReportArchive","$env:ProgramData\Microsoft\Windows\WER\ReportArchive" -Directory -ErrorAction SilentlyContinue |
  Where-Object { $_.Name -match 'nhl24' -and $_.LastWriteTime -gt $since } | ForEach-Object { "--- $($_.FullName)"; Get-Content (Join-Path $_.FullName 'Report.wer') -ErrorAction SilentlyContinue | Select-String 'EventType|Sig\[|AppPath|Exception' } | Add-Content $out
"== memory" | Add-Content $out
Get-CimInstance Win32_OperatingSystem | Select-Object TotalVisibleMemorySize, FreePhysicalMemory, TotalVirtualMemorySize, FreeVirtualMemory | Format-List | Out-String | Add-Content $out
Get-CimInstance Win32_PageFileUsage | Select-Object Name, AllocatedBaseSize, CurrentUsage, PeakUsage | Format-List | Out-String | Add-Content $out
"done" | Add-Content $out

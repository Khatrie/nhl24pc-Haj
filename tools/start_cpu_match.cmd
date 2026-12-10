@echo on
rem Usage: start_cpu_match.cmd [baseline|scene-720p|scene-540p|warmup-a]   (default baseline)
set N=%1
if "%N%"=="" set N=baseline
powershell -NoProfile -ExecutionPolicy Bypass -File "C:\github\nhl24pc-hilals\tools\start_cpu_match.ps1" -Name %N%
echo.
echo Script finished. The game runs on its own now; this window can be closed.
pause

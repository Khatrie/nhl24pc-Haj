@echo on
powershell -NoProfile -ExecutionPolicy Bypass -File "C:\github\nhl24pc-hilals\tools\run_startup_pair.ps1" > "C:\github\nhl24pc-test-roots\startup_pair.log" 2>&1
type "C:\github\nhl24pc-test-roots\startup_pair.log"
echo.
echo ALL DONE - you can close this window.
pause

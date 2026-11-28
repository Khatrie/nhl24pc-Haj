@echo off
rem Readback experiment: fault readbacks of a window do not wait for in-flight readbacks of the same window (NHLPORT_READBACK_MERGE, see PERFORMANCE_FINDINGS.md).
set NHLPORT_READBACK_MERGE=1
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

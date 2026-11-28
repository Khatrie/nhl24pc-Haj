@echo off
set NHLPORT_REDZONE_PARALLEL=1
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

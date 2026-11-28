@echo off
set NHLPORT_REDZONE_PARALLEL=0
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

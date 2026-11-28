@echo off
rem Readback merge (T0-08) is on by default since Nov 28, 2026; this launcher is kept for old notes. Use NHLPORT_READBACK_MERGE=0 to turn it off.
set NHLPORT_READBACK_MERGE=1
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

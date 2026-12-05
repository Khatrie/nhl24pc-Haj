@echo off
rem CP60-07: copy worker on (stream copies off the command thread), diagnostics on.
rem Analyse with: python tools\perf_report.py --session <id> --transitions
set NHLPORT_DIAG=1
set NHLPORT_DIAG_FRAMES=1
set NHLPORT_GUEST_COPY_WORKER=1
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

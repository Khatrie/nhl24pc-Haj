@echo off
rem CP60-01: checkpoint A candidate run. Same as run_cp60.cmd plus host-memory stream copies (NHLPORT_OPT_STREAM_COPY=1).
rem Analyse with: python tools\perf_report.py --session <id> --transitions
set NHLPORT_DIAG=1
set NHLPORT_DIAG_FRAMES=1
set NHLPORT_OPT_STREAM_COPY=1
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

@echo off
rem CP60-07: copy worker with verify. Every stream copy is checked against a snapshot taken at enqueue;
rem mismatches are logged as "CP60-07 verify" warnings and counted in the "CP60-07 copy worker" lines.
rem Analyse with: python tools\perf_report.py --session <id> --transitions
set NHLPORT_DIAG=1
set NHLPORT_DIAG_FRAMES=1
set NHLPORT_GUEST_COPY_WORKER=1
set NHLPORT_GUEST_COPY_WORKER_VERIFY=1
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

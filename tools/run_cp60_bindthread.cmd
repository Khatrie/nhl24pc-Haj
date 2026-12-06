@echo off
rem CP60-10 step 4b: bind thread on (resolve on the command thread, bind on shadPS4:GpuBind),
rem wait forwarding, relaxed prepare reads; diagnostics on. Default builds keep it off.
rem Analyse with: python tools\perf_report.py --session <id> --transitions
set NHLPORT_DIAG=1
set NHLPORT_DIAG_FRAMES=1
set NHLPORT_BIND_THREAD=1
set NHLPORT_BIND_THREAD_READS=relaxed
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

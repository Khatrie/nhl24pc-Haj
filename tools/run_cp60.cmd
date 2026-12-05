@echo off
rem CP60-01: checkpoint A control run. Recorder on by default, diagnostics on, host stream copies off.
rem Analyse with: python tools\perf_report.py --session <id> --transitions
set NHLPORT_DIAG=1
set NHLPORT_DIAG_FRAMES=1
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

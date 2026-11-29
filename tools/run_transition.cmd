@echo off
rem TR-03: camera-transition standard run (CAMERA_TRANSITION_60FPS_PLAN.md section 7). Recorder on, diagnostics on.
rem Analyse with: python tools\perf_report.py --session <id> --transitions. Compare µs/draw and the transition section, not average FPS.
set NHLPORT_DIAG=1
set NHLPORT_DIAG_FRAMES=1
set NHLPORT_T1_RECORDER=1
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

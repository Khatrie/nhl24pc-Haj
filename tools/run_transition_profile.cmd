@echo off
rem TR-03: transition profile run (5 min: ice entry and two faceoffs). Recorder on, diagnostics on, command-thread sampler on.
rem Samples go to release\user\log\nhl24_cp_samples-<session>.txt; analyse with tools\cp_profile.py. Sampling adds ~4 µs/draw: do not compare FPS.
set NHLPORT_DIAG=1
set NHLPORT_DIAG_FRAMES=1
set NHLPORT_T1_RECORDER=1
set NHLPORT_CP_SAMPLE=1
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

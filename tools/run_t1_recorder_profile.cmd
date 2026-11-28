@echo off
rem T1 follow-up: recorder on plus the GPU command-thread sampling profiler, to find what the prepare side still spends at faceoffs.
rem Samples go to release\user\log\nhl24_cp_samples-<session>.txt; analyse with tools\cp_profile.py. Not for FPS comparisons (sampling overhead).
set NHLPORT_T1_RECORDER=1
set NHLPORT_CP_SAMPLE=1
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

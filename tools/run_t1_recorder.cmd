@echo off
rem T1-03: streams the draw tail to the shadPS4:GpuRecorder thread. Recorder counters in shad_log.txt ("T1 recorder:" every 500,000 draws). Compare with the 20261128-* long runs using the draws-per-frame table.
set NHLPORT_T1_RECORDER=1
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

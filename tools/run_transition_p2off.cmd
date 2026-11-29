@echo off
rem TR checkpoint 3: standard run with P2 off (texture memo on by default) and GPU timestamps. Pair with run_transition_p2.cmd.
set NHLPORT_DIAG=1
set NHLPORT_DIAG_FRAMES=1
set NHLPORT_T1_RECORDER=1
set NHLPORT_DIAG_GPU_TIMESTAMPS=1
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

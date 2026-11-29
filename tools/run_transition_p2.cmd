@echo off
rem TR checkpoint 3: standard run with P2 on (pipeline reuse, barrier fast path, refresh skip) and GPU timestamps. Pair with run_transition_p2off.cmd.
set NHLPORT_DIAG=1
set NHLPORT_DIAG_FRAMES=1
set NHLPORT_T1_RECORDER=1
set NHLPORT_DIAG_GPU_TIMESTAMPS=1
set NHLPORT_OPT_PIPE_REUSE=1
set NHLPORT_OPT_BARRIER_FAST=1
set NHLPORT_OPT_REFRESH_SKIP=1
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

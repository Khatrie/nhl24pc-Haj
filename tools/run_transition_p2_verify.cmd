@echo off
rem TR checkpoint 3: correctness run, not for timing. P2 switches + all verify modes. Gate: 0 mismatches in P2-G pipeline reuse, Barrier fast, TR tex memo lines.
set NHLPORT_DIAG=1
set NHLPORT_DIAG_FRAMES=1
set NHLPORT_T1_RECORDER=1
set NHLPORT_OPT_PIPE_REUSE=1
set NHLPORT_OPT_PIPE_REUSE_VERIFY=1
set NHLPORT_OPT_BARRIER_FAST=1
set NHLPORT_OPT_BARRIER_FAST_VERIFY=1
set NHLPORT_OPT_REFRESH_SKIP=1
set NHLPORT_OPT_REFRESH_STATS=1
set NHLPORT_OPT_TEX_MEMO_VERIFY=1
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

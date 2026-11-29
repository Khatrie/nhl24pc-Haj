@echo off
rem TR-08: standard run with all P1 switches on (texture memo, host stream copies). Recorder and diagnostics on.
rem Pair with tools\run_transition.cmd (P1 off) in alternating order; compare with perf_report.py --transitions.
set NHLPORT_DIAG=1
set NHLPORT_DIAG_FRAMES=1
set NHLPORT_T1_RECORDER=1
set NHLPORT_OPT_TEX_MEMO=1
set NHLPORT_OPT_STREAM_COPY=1
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

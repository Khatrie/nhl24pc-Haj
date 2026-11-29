@echo off
rem TR-08: correctness run, not for timing. P1 switches on plus verify modes and protect stats.
rem Gate: shad_log "TR tex memo:" shows 0 verify mismatches and 0 impure; "P1-B stream copy" and "Protect stats" lines present.
set NHLPORT_DIAG=1
set NHLPORT_DIAG_FRAMES=1
set NHLPORT_T1_RECORDER=1
set NHLPORT_OPT_TEX_MEMO=1
set NHLPORT_OPT_TEX_MEMO_VERIFY=1
set NHLPORT_OPT_STREAM_COPY=1
set NHLPORT_OPT_STREAM_COPY_VERIFY=1
set NHLPORT_OPT_PROTECT_STATS=1
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

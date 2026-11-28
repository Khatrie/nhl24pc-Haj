@echo off
rem T1-03 crash bisect: NHLPORT_T1_RECORDER_INLINE=1 (see RENDERER_ARCHITECTURE.md T1-03). Diagnostic only, not for performance comparisons.
set NHLPORT_T1_RECORDER=1
set NHLPORT_T1_RECORDER_INLINE=1
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

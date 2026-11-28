@echo off
rem T1-02: counts command-buffer uses outside the streamable draw tail (would-be recorder drains), by call site. Results in shad_log.txt ("T1 drains:"). Adds overhead: do not use for performance comparisons.
set NHLPORT_T1_DRAIN_STATS=1
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

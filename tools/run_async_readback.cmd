@echo off
rem T0 experiment: readback waits run on a completion thread instead of the GPU command thread (see RENDERER_ARCHITECTURE.md).
set NHLPORT_ASYNC_READBACK=1
start "" /D "%~dp0..\release" "%~dp0..\release\launcher.exe"

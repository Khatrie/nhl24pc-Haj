# NHLPORT_* switches and diagnostics overhead

## How switches are read

Every `NHLPORT_*` environment switch (84 names) is read once: in a constructor, a
`static const` initializer, or at diagnostics start-up. None is read per draw, per frame or
per call. A switch costs one branch on a cached value where it is checked, and nothing at all
when the feature it guards is on its default.

## What stays always-on

The perf counters in `video_core/perf_counters.h` and `common/diag_log.h` (about 100 relaxed
atomic counters) are always incremented. Everything else (draw-phase timers, TSC timing of
bind items and draw packets, the frame CSV, the stall watchdog, the CP sampler, A/B plumbing,
GPU timestamps) only runs when `NHLPORT_DIAG=1`. The launcher leaves diagnostics off unless
the diagnostics option or "record on play" is ticked.

Measured 2026-12-09: a build with all of those counters compiled out (a no-op atomic type)
against the current build, first-faceoff CPU-vs-CPU runs, alternating, 3 each:

| | current | counters compiled out |
|---|---|---|
| light frames, CP thread ms per frame | 5.85 / 5.86 / 5.62 | 5.89 / 5.53 / 5.50 |
| mid frames, CP ms | 9.50 / 9.64 / 9.39 | 9.58 / 9.17 / 9.61 |
| heavy frames, CP ms | 12.78 / 13.17 / 13.36 | 13.87 / 13.25 / 13.85 |
| frame time light / mid / heavy (ms) | 16.79-16.86 / 17.06-17.30 / 17.36-19.20 | 16.80-16.88 / 16.95-17.22 / 18.51-19.42 |
| red-zone patch digest | a51305d0d6d6dbfe | a51305d0d6d6dbfe |

The differences are inside run-to-run noise (heavy-frame content differed between runs), so
the counters stay.

## Kill switches for default-on features

Kept so a player on other hardware or drivers can turn one feature off without a new build.

| Switch | Turns off |
|---|---|
| `NHLPORT_BIND_THREAD=0` | bind thread |
| `NHLPORT_T1_RECORDER=0` | command recorder thread |
| `NHLPORT_FAST_GUEST_MUTEX=0` | user-space guest mutex fast path |
| `NHLPORT_FLIP_ON_ARRIVAL=0` | presenting late frames on arrival |
| `NHLPORT_ASYNC_PIPELINE_WARMUP=0` | background pipeline warm-up |
| `NHLPORT_PIPELINE_PER_KEY_WAIT=0` | per-pipeline waits (whole warm-up wait instead) |
| `NHLPORT_PIPELINE_CACHE_PREFETCH=0` | parallel read-ahead of the shader cache |
| `NHLPORT_LOADING_INDICATOR=0` | loading spinner before the first game frame |
| `NHLPORT_REDZONE_PATCH_CACHE=0` | red-zone analysis cache |
| `NHLPORT_PIN_THREADS=0` | pinning the command, recorder, copy and bind threads to physical cores 1-4 (only with 6 or more cores; `c,r,w,b` picks logical CPUs instead, with diagnostics on) |

The other default-on features with a switch (`OPT_TEX_MEMO`, `OPT_SPEC_REUSE`,
`T1_TAIL_BINDS`, `T1_STREAM_OPS`, `T1_STREAM_COPIES`, `VTX_KILL`, `DRIVER_CACHE_AUTOSAVE`,
`WRITEDATA_FAULT=1`, `READBACK_DRAIN=1`, `GPU_CLOCK`) are documented at their read site.

## Diagnostics

`DIAG`, `DIAG_*`, `CP_SAMPLE*`, `AB_PERIOD`, `STALL_WATCHDOG`, `BIND_OPS`,
`T1_DRAIN_STATS`, `OPT_*_STATS`, every `*_VERIFY`, `DUMP_*`, `LOG_BIND`, `CLEAR_DEBUG`,
`ARRAY_LOG`, `PKG_TRACE`, `TS_IDS`, `PORTRAIT_*`, `SILHOUETTE_HASH`,
`PIPELINE_WARMUP_THROTTLE_MS`, `PIPELINE_WARMUP_THREADS`.

## Experiments

The remaining switches are default-off experiments or tuning values (`OPT_STREAM_COPY`,
`OPT_STREAM_REUSE`, `OPT_FETCH_MEMO`, `COPY_IDLE_SPIN`, `PROTECT_GAP_CAP` and others). Their
off path is the default path, so they cost nothing when unset.

## Logs

Each launch overwrites the previous session's files in `user\log`: `shad_log.txt`,
`nhl24_diag.log`, `nhl24_frames.csv`, `nhl24_threads.csv`, `nhl24_stall.txt` and `crash.dmp`.
`NHLPORT_DIAG_APPEND=1` stacks sessions in the diag files instead.

## Release folder

`tools\stage_build.ps1` (also run by `tools\make_release.ps1` and `tools\build_and_stage.cmd`)
copies `nhl24.exe` and `launcher.exe` into `release\` and keeps exactly one rollback copy of
each in `release\backup\`, removing older ones.

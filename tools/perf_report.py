#!/usr/bin/env python3
"""Summarize NHL24 PC diagnostic sessions (nhl24_frames.csv / nhl24_threads.csv).

Complements tools/diag_report.py (spike table, glitches, markers) with sustained-slowdown
clusters, workload correlation, draw-phase breakdowns and build-to-build comparison.

Usage:
  python tools/perf_report.py LOG_DIR_OR_FRAMES_CSV [--session SEL] [--threads CSV] [--out report.md]
                            [--compare BASELINE_DIR_OR_CSV [--compare-session SEL]]
                            [--json summary.json] [--top N]
  python tools/perf_report.py LOG_DIR --list-sessions
  python tools/perf_report.py LOG_DIR --trend [--session SEL] [--out trend.md]
  python tools/perf_report.py LOG_DIR --session SEL --transitions [--transitions-csv windows.csv]
  python tools/perf_report.py LOG_DIR --scene opening [--compare CONTROL_LOG_DIR]

The game stacks every run into the same log files (see tools/diag_sessions.py). A report covers
the latest run unless --session selects others (latest, all, last:N, or IDs or any unique part of
one, such as 1531). --trend prints one row per run so builds can be tracked over many
sessions; --compare can point at the same directory with a different --compare-session.
--transitions appends the camera-transition window section (slow windows, 33 ms cadence, acceptance
gates of CAMERA_TRANSITION_60FPS_PLAN.md, command-thread load and µs/draw in windows vs normal play).

Standard library only. Per-frame thread CPU columns (cpu_ms, gpu_thr_ms, ...) are sampled with
Windows thread-time granularity (15.625 ms) and are only meaningful when aggregated, so thread
saturation is taken from nhl24_threads.csv one-second samples where available.
"""

import argparse
import csv
import json
import math
import os
import re
import sys
from collections import defaultdict

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import diag_sessions  # noqa: E402

SLOW_THRESHOLDS = (55.0, 45.0, 30.0)
NATIVE30_LO, NATIVE30_HI = 31.0, 36.0
CP_THREAD = "shadPS4:GpuCommandProcessor"
SCENE_MARKER = re.compile(
    r"^\[\s*\d+\.\d+\] marker: #\d+ at frame (\d+) \(gpu frame \d+\): "
    r"scene ([a-z0-9_-]+) (start|end)$"
)

TIME_COLUMNS = [
    ("pipe_ms", "pipeline compile"),
    ("shader_ms", "shader compile"),
    ("rb_wait_ms", "readback wait"),
    ("stall_ms", "gpu stall"),
    ("vma_image_create_cpu_ms", "vmaCreateImage"),
    ("image_alloc_cpu_ms", "image alloc+register"),
    ("expand_guest_copy_cpu_ms", "expand guest copy"),
    ("refresh_guest_copy_cpu_ms", "refresh guest copy"),
    ("expand_sync_cpu_ms", "expand buffer sync"),
    ("refresh_sync_cpu_ms", "refresh buffer sync"),
    ("expand_staging_cpu_ms", "expand staging"),
    ("refresh_staging_cpu_ms", "refresh staging"),
    ("expand_detile_cpu_ms", "expand detile"),
    ("refresh_detile_cpu_ms", "refresh detile"),
]

WINDOW_SUMS = [
    "draws", "dispatches", "pipes", "pipe_ms", "shaders", "shader_ms", "rb_wait_ms", "stall_ms",
    "gpu_busy_ms", "img_new", "img_freed", "tc_expand", "refresh", "refresh_kb", "file_reads",
    "file_kb", "page_faults", "gpu_thr_ms", "vma_image_create_cpu_ms", "image_alloc_cpu_ms",
    "expand_guest_copy_cpu_ms", "refresh_guest_copy_cpu_ms", "cpu_inval", "gpu_inval",
    "render_passes", "gfx_submits", "vk_submits", "upload_staging_new_bytes",
    "vk_rendering_begins", "draw_total_cpu_ms",
]

DRAW_PHASES = ["filter", "pipeline", "targets", "resources", "render_state", "vertex_index",
               "barriers", "descriptors", "dynamic_state", "record", "reset"]
BIND_PHASES = ["buffers", "texture_lookup", "texture_views", "samplers"]
WINDOW_SUMS += [f"draw_{p}_cpu_ms" for p in DRAW_PHASES] + ["dispatch_cpu_ms"]
WINDOW_SUMS += [f"bind_{p}_cpu_ms" for p in BIND_PHASES]
WINDOW_SUMS += ["bound_buffers", "bound_textures", "stream_copy_kb"]
BUFFER_STEPS = ["special", "sharp", "obtain_stream", "obtain_cached", "gpu_inval", "access_check"]
WINDOW_SUMS += [f"buf_{p}_cpu_ms" for p in BUFFER_STEPS] + ["buf_stream_count", "buf_cached_count"]


def fnum(value):
    try:
        return float(value)
    except (TypeError, ValueError):
        return 0.0


def resolve_paths(path, threads_override=None):
    if os.path.isdir(path):
        frames = os.path.join(path, "nhl24_frames.csv")
        threads = os.path.join(path, "nhl24_threads.csv")
    else:
        frames = path
        threads = os.path.join(os.path.dirname(path) or ".", "nhl24_threads.csv")
    if threads_override:
        threads = threads_override
    return frames, threads if os.path.exists(threads) else None


COLUMNS = set()


def load_frames(path, sessions=None):
    fields = diag_sessions.fieldnames(path)
    COLUMNS.update(fields)
    numeric = [c for c in fields if c not in ("flags", "session")]
    rows = []
    for raw in diag_sessions.iter_rows(path, sessions):
        row = {c: fnum(raw.get(c)) for c in numeric}
        row["flags"] = raw.get("flags") or ""
        rows.append(row)
    return rows


def load_threads(path, sessions=None):
    per_second = defaultdict(dict)
    if not path:
        return per_second
    for raw in diag_sessions.iter_rows(path, sessions):
        t = int(math.floor(fnum(raw.get("t_s"))))
        name = raw.get("name") or ""
        pct = fnum(raw.get("cpu_pct"))
        per_second[t][name] = per_second[t].get(name, 0.0) + pct
    return per_second


def percentile(sorted_values, p):
    if not sorted_values:
        return 0.0
    k = (len(sorted_values) - 1) * p / 100.0
    lo = math.floor(k)
    hi = min(lo + 1, len(sorted_values) - 1)
    return sorted_values[lo] + (sorted_values[hi] - sorted_values[lo]) * (k - lo)


def low_fps(sorted_dt, fraction):
    n = max(1, int(len(sorted_dt) * fraction))
    worst = sorted_dt[-n:]
    return 1000.0 / (sum(worst) / len(worst)) if worst else 0.0


def pearson(xs, ys):
    n = len(xs)
    if n < 3:
        return float("nan")
    mx, my = sum(xs) / n, sum(ys) / n
    sxy = sum((x - mx) * (y - my) for x, y in zip(xs, ys))
    sxx = sum((x - mx) ** 2 for x in xs)
    syy = sum((y - my) ** 2 for y in ys)
    if sxx <= 0 or syy <= 0:
        return float("nan")
    return sxy / math.sqrt(sxx * syy)


def build_windows(frames, threads):
    buckets = defaultdict(list)
    for r in frames:
        buckets[int(math.floor(r["t_s"]))].append(r)
    windows = []
    for t in sorted(buckets):
        rows = buckets[t]
        elapsed = sum(r["dt_ms"] for r in rows)
        w = {"t": t, "frames": len(rows), "elapsed_ms": elapsed}
        for c in WINDOW_SUMS:
            w[c] = sum(r.get(c, 0.0) for r in rows)
        w["fps"] = 1000.0 * len(rows) / elapsed if elapsed > 0 else 0.0
        w["max_dt"] = max(r["dt_ms"] for r in rows)
        in30 = sum(1 for r in rows if NATIVE30_LO <= r["dt_ms"] <= NATIVE30_HI)
        w["frac30"] = in30 / len(rows)
        w["markers"] = sum(1 for r in rows if "M" in r["flags"])
        sample = threads.get(t) or threads.get(t - 1) or {}
        w["cp_pct"] = sample.get(CP_THREAD)
        if w["cp_pct"] is None and elapsed > 0:
            w["cp_pct_est"] = 100.0 * w["gpu_thr_ms"] / elapsed
        w["gpu_busy_pct"] = 100.0 * w["gpu_busy_ms"] / elapsed if elapsed > 0 else 0.0
        w["kind"] = classify_window(w)
        windows.append(w)
    return windows


def cp_of(w):
    if w.get("cp_pct") is not None:
        return w["cp_pct"]
    return w.get("cp_pct_est", 0.0)


def classify_window(w):
    if w["frames"] == 0:
        return "empty"
    if w["max_dt"] > 1000.0:
        return "pause"
    if w["fps"] >= 55.0:
        return "ok"
    cp = cp_of(w)
    if w["frac30"] >= 0.85 and 28.0 <= w["fps"] <= 31.5 and cp < 85.0 and w["pipe_ms"] < 50.0:
        return "steady30"
    return "slow"


def clusters(windows, threshold, min_len=3):
    out, cur = [], []
    for w in windows:
        if w["kind"] in ("slow",) and w["fps"] < threshold:
            if cur and w["t"] != cur[-1]["t"] + 1:
                if len(cur) >= min_len:
                    out.append(cur)
                cur = []
            cur.append(w)
        else:
            if len(cur) >= min_len:
                out.append(cur)
            cur = []
    if len(cur) >= min_len:
        out.append(cur)
    return out


def summarize(frames, windows):
    dts = sorted(r["dt_ms"] for r in frames)
    active = [r for r in frames if r["draws"] > 0]
    total_s = sum(dts) / 1000.0
    kinds = defaultdict(int)
    for w in windows:
        kinds[w["kind"]] += 1
    s = {
        "frames": len(frames),
        "duration_s": total_s,
        "p50": percentile(dts, 50),
        "p95": percentile(dts, 95),
        "p99": percentile(dts, 99),
        "p999": percentile(dts, 99.9),
        "max": dts[-1] if dts else 0.0,
        "avg_fps": len(frames) / total_s if total_s else 0.0,
        "low1_fps": low_fps(dts, 0.01),
        "low01_fps": low_fps(dts, 0.001),
        "over_budget": sum(1 for d in dts if d > 17.5),
        "over_33": sum(1 for d in dts if d > 34.0),
        "over_50": sum(1 for d in dts if d > 50.0),
        "over_100": sum(1 for d in dts if d > 100.0),
        "active_over_50": sum(1 for r in active if r["dt_ms"] > 50.0),
        "markers": sum(1 for r in frames if "M" in r["flags"]),
        "window_kinds": dict(kinds),
        "compile_ms": sum(r["pipe_ms"] + r["shader_ms"] for r in frames),
        "readback_wait_ms": sum(r["rb_wait_ms"] for r in frames),
    }
    for thr in SLOW_THRESHOLDS:
        cl = clusters(windows, thr)
        s[f"below_{int(thr)}_clusters"] = len(cl)
        s[f"below_{int(thr)}_seconds"] = sum(len(c) for c in cl)
    run, longest, runs = 0, 0, 0
    for r in frames:
        if r["dt_ms"] > 17.5:
            run += 1
        else:
            if run >= 3:
                runs += 1
            longest = max(longest, run)
            run = 0
    s["slow_runs_ge3"] = runs
    s["longest_slow_run"] = max(longest, run)
    # GPU command thread CPU time per draw/dispatch in busy seconds (>= 40k draws/s), measured
    # from the one-second thread samples. The most robust cross-run metric (AGENT_HANDOFF.md §5).
    per_draw = sorted(w["cp_pct"] * 10000.0 / (w["draws"] + w["dispatches"]) for w in windows
                      if w.get("cp_pct") is not None and w["draws"] + w["dispatches"] >= 40000)
    s["cp_us_per_draw"] = percentile(per_draw, 50) if per_draw else float("nan")
    s["cp_us_per_draw_windows"] = len(per_draw)
    return s


def attribute(r):
    parts = [(r.get(col, 0.0), label) for col, label in TIME_COLUMNS]
    parts = [(v, l) for v, l in parts if v >= 1.0]
    parts.sort(reverse=True)
    return parts


def spike_cause(r):
    if r["draws"] == 0 and r["dispatches"] == 0:
        if r.get("sim_ms", 0) > 0.5 * r["dt_ms"]:
            return "no rendering; guest sim thread time"
        return "no rendering"
    if r["pipe_ms"] + r["shader_ms"] > 0.4 * r["dt_ms"]:
        return "compilation"
    if r["rb_wait_ms"] > 0.3 * r["dt_ms"]:
        return "readback"
    tex = (r.get("image_alloc_cpu_ms", 0) + r.get("expand_guest_copy_cpu_ms", 0) +
           r.get("refresh_guest_copy_cpu_ms", 0) + r.get("expand_sync_cpu_ms", 0) +
           r.get("refresh_sync_cpu_ms", 0))
    if tex > 0.3 * r["dt_ms"] or r["refresh_kb"] > 100 * 1024:
        return "texture streaming"
    if r["file_kb"] > 4096:
        return "file reads"
    return "unattributed"


def fmt_cp(w):
    if w.get("cp_pct") is not None:
        return f"{w['cp_pct']:.0f}%"
    return f"~{w.get('cp_pct_est', 0.0):.0f}%"


def report(name, frames, windows, threads, top):
    s = summarize(frames, windows)
    L = []
    L.append(f"# Session report: {name}\n")
    L.append("## Summary\n")
    L.append(f"- Frames {s['frames']:,}, {s['duration_s'] / 60:.1f} min, average {s['avg_fps']:.1f} FPS"
             f", markers {s['markers']}")
    L.append(f"- Frame time P50 {s['p50']:.2f} / P95 {s['p95']:.2f} / P99 {s['p99']:.2f}"
             f" / P99.9 {s['p999']:.2f} / max {s['max']:.2f} ms")
    L.append(f"- 1% low {s['low1_fps']:.1f} FPS, 0.1% low {s['low01_fps']:.1f} FPS")
    L.append(f"- Frames over 17.5 ms {s['over_budget']:,}, over 34 ms {s['over_33']:,},"
             f" over 50 ms {s['over_50']:,} ({s['active_over_50']:,} while rendering), over 100 ms {s['over_100']:,}")
    L.append(f"- Slow runs (>=3 consecutive frames over budget) {s['slow_runs_ge3']:,}; longest {s['longest_slow_run']} frames")
    L.append(f"- Total compile time {s['compile_ms']:.0f} ms, readback wait {s['readback_wait_ms']:.0f} ms")
    if s["cp_us_per_draw_windows"]:
        L.append(f"- GPU command thread {s['cp_us_per_draw']:.2f} µs per draw/dispatch (median of"
                 f" {s['cp_us_per_draw_windows']} seconds with >= 40k draws)")
    k = s["window_kinds"]
    L.append(f"- One-second windows: ok {k.get('ok', 0)}, slow {k.get('slow', 0)},"
             f" steady-30 (likely guest 30 FPS cadence) {k.get('steady30', 0)}, pause {k.get('pause', 0)}")
    for thr in SLOW_THRESHOLDS:
        L.append(f"- Sustained below {int(thr)} FPS (>=3 s, excluding steady-30): "
                 f"{s[f'below_{int(thr)}_clusters']} clusters, {s[f'below_{int(thr)}_seconds']} s")
    L.append("")

    L.append("## Sustained slowdown clusters (below 55 FPS, longest first)\n")
    cl = sorted(clusters(windows, 55.0), key=len, reverse=True)[:top]
    if cl:
        L.append("| Start s | Len s | FPS | Draws/s | Disp/s | CP CPU | GPU busy | Refresh MiB/s | Img new/s | Expand/s | File MiB/s | Compile ms/s |")
        L.append("|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
        for c in cl:
            n = len(c)
            agg = lambda key: sum(w[key] for w in c) / n
            fps = sum(w["frames"] for w in c) / (sum(w["elapsed_ms"] for w in c) / 1000.0)
            cps = [cp_of(w) for w in c]
            L.append(f"| {c[0]['t']} | {n} | {fps:.1f} | {agg('draws'):,.0f} | {agg('dispatches'):,.0f} |"
                     f" {sum(cps) / n:.0f}% | {agg('gpu_busy_pct'):.0f}% | {agg('refresh_kb') / 1024:.1f} |"
                     f" {agg('img_new'):.1f} | {agg('tc_expand'):.1f} | {agg('file_kb') / 1024:.2f} |"
                     f" {agg('pipe_ms') + agg('shader_ms'):.1f} |")
    else:
        L.append("None.")
    L.append("")

    ok = [w for w in windows if w["kind"] == "ok"]
    slow = [w for w in windows if w["kind"] == "slow"]
    if ok and slow:
        L.append("## Normal vs slow windows (means per second)\n")
        L.append("| Metric | ok | slow | ratio |")
        L.append("|---|---:|---:|---:|")
        rows = [("FPS", "fps"), ("Draws", "draws"), ("Dispatches", "dispatches"),
                ("Render passes", "render_passes"), ("GPU busy %", "gpu_busy_pct"),
                ("Refresh MiB", "refresh_kb"), ("Images created", "img_new"),
                ("Expansions", "tc_expand"), ("File MiB", "file_kb"), ("Page faults", "page_faults"),
                ("CPU invalidations", "cpu_inval"), ("Compile ms", "pipe_ms")]
        for label, key in rows:
            a = sum(w[key] for w in ok) / len(ok)
            b = sum(w[key] for w in slow) / len(slow)
            if key in ("refresh_kb", "file_kb"):
                a, b = a / 1024, b / 1024
            ratio = b / a if a else float("nan")
            L.append(f"| {label} | {a:,.2f} | {b:,.2f} | {ratio:.2f} |")
        a = sum(cp_of(w) for w in ok) / len(ok)
        b = sum(cp_of(w) for w in slow) / len(slow)
        L.append(f"| GPU command processor CPU % | {a:.1f} | {b:.1f} | {b / a if a else float('nan'):.2f} |")
        L.append("")

    rendering = [w for w in windows if w["kind"] in ("ok", "slow") and w["draws"] > 0]
    if len(rendering) > 10:
        L.append("## Correlation with window FPS (rendering windows, excluding steady-30 and pauses)\n")
        fps = [w["fps"] for w in rendering]
        L.append("| Metric | Pearson r |")
        L.append("|---|---:|")
        corr_rows = [("draws", "draws"), ("dispatches", "dispatches"), ("render passes", "render_passes"),
                     ("GPU CP CPU %", None), ("GPU busy %", "gpu_busy_pct"), ("refresh KiB", "refresh_kb"),
                     ("images created", "img_new"), ("expansions", "tc_expand"), ("file KiB", "file_kb"),
                     ("page faults", "page_faults"), ("compile ms", "pipe_ms")]
        for label, key in corr_rows:
            xs = [cp_of(w) for w in rendering] if key is None else [w[key] for w in rendering]
            L.append(f"| {label} | {pearson(xs, fps):+.2f} |")
        L.append("")
        draws_fps = sorted(rendering, key=lambda w: w["draws"])
        L.append("## FPS by draw-call load\n")
        L.append("| Draws/s bucket | Windows | Mean FPS | Mean CP CPU |")
        L.append("|---|---:|---:|---:|")
        edges = [0, 40000, 60000, 80000, 100000, 120000, 10 ** 9]
        for lo, hi in zip(edges, edges[1:]):
            b = [w for w in draws_fps if lo <= w["draws"] < hi]
            if b:
                label = f"{lo // 1000}k–{hi // 1000}k" if hi < 10 ** 9 else f">= {lo // 1000}k"
                L.append(f"| {label} | {len(b)} | {sum(w['fps'] for w in b) / len(b):.1f} |"
                         f" {sum(cp_of(w) for w in b) / len(b):.0f}% |")
        L.append("")
        # Near the command-thread limit draws/s saturates, so FPS there depends on draws per
        # frame (scene weight). Compare runs at equal draws per frame, not equal draws/s.
        L.append("## FPS by scene weight (draws per frame)\n")
        L.append("Use this table to compare runs with different scene mixes; the draws/s table above is confounded near saturation.\n")
        L.append("| Draws/frame bucket | Windows | Mean FPS | Mean CP CPU |")
        L.append("|---|---:|---:|---:|")
        dpf_edges = [0, 1000, 1500, 2000, 2500, 3000, 10 ** 9]
        weighted = [w for w in rendering if w["fps"] > 5]
        for lo, hi in zip(dpf_edges, dpf_edges[1:]):
            b = [w for w in weighted if lo <= w["draws"] / w["fps"] < hi]
            if b:
                label = f"{lo:,}–{hi:,}" if hi < 10 ** 9 else f">= {lo:,}"
                L.append(f"| {label} | {len(b)} | {sum(w['fps'] for w in b) / len(b):.1f} |"
                         f" {sum(cp_of(w) for w in b) / len(b):.0f}% |")
        L.append("")

    if "vk_rendering_begins" in COLUMNS and ok:
        L.append("## Render passes actually begun\n")
        for label, ws in (("ok", ok), ("slow", slow)):
            d = sum(w["draws"] for w in ws)
            b = sum(w["vk_rendering_begins"] for w in ws)
            if d:
                L.append(f"- {label} windows: {b / len(ws):,.0f} begins/s, {b / d:.2f} per draw")
        L.append("")

    if "draw_total_cpu_ms" in COLUMNS and sum(w["draw_total_cpu_ms"] for w in windows) > 0:
        L.append("## GPU command thread time per draw (NHLPORT_DIAG_DRAW_PHASES=1)\n")
        L.append("| Phase | ok µs/draw | slow µs/draw | slow ms/s |")
        L.append("|---|---:|---:|---:|")
        groups = [g for g in (ok, slow) if g]
        def per_draw(ws, key):
            d = sum(w["draws"] for w in ws)
            return 1000.0 * sum(w[key] for w in ws) / d if d else 0.0
        keys = [(p, f"draw_{p}_cpu_ms") for p in DRAW_PHASES] + [("all draws", "draw_total_cpu_ms")]
        for label, key in keys:
            a = per_draw(ok, key) if ok else 0.0
            b = per_draw(slow, key) if slow else 0.0
            ms = sum(w[key] for w in slow) / len(slow) if slow else 0.0
            L.append(f"| {label} | {a:.2f} | {b:.2f} | {ms:.1f} |")
        if "bind_buffers_cpu_ms" in COLUMNS:
            L.append("\nResource binding (draws and dispatches):\n")
            L.append("| Sub-phase | ok µs/draw | slow µs/draw | slow µs/item |")
            L.append("|---|---:|---:|---:|")
            items = {"buffers": "bound_buffers", "texture_lookup": "bound_textures",
                     "texture_views": "bound_textures"}
            for p in BIND_PHASES:
                key = f"bind_{p}_cpu_ms"
                a = per_draw(ok, key) if ok else 0.0
                b = per_draw(slow, key) if slow else 0.0
                n = sum(w[items[p]] for w in slow) if p in items and slow else 0
                per_item = 1000.0 * sum(w[key] for w in slow) / n if n else float("nan")
                L.append(f"| {p} | {a:.2f} | {b:.2f} | {per_item:.2f} |")
            for label, ws in (("ok", ok), ("slow", slow)):
                d = sum(w["draws"] + w["dispatches"] for w in ws)
                if d:
                    L.append(f"\n- {label}: {sum(w['bound_buffers'] for w in ws) / d:.1f} buffers and"
                             f" {sum(w['bound_textures'] for w in ws) / d:.1f} textures per draw/dispatch,"
                             f" {sum(w['stream_copy_kb'] for w in ws) / len(ws) / 1024:.0f} MiB/s copied"
                             " into the stream buffer")
        if "buf_sharp_cpu_ms" in COLUMNS and slow:
            L.append("\nBuffer binding steps (slow windows):\n")
            L.append("| Step | µs/draw | µs per buffer of that kind |")
            L.append("|---|---:|---:|")
            n_stream = sum(w["buf_stream_count"] for w in slow)
            n_cached = sum(w["buf_cached_count"] for w in slow)
            n_all = n_stream + n_cached
            for p in BUFFER_STEPS:
                key = f"buf_{p}_cpu_ms"
                n = {"obtain_stream": n_stream, "obtain_cached": n_cached, "special": 0}.get(p, n_all)
                per = 1000.0 * sum(w[key] for w in slow) / n if n else float("nan")
                L.append(f"| {p} | {per_draw(slow, key):.2f} | {per:.2f} |")
            d = sum(w["draws"] + w["dispatches"] for w in slow)
            if d:
                L.append(f"\n- {n_stream / d:.1f} stream-copied and {n_cached / d:.1f} cached buffers per draw/dispatch")
        for label, ws in (("ok", ok), ("slow", slow)):
            if ws:
                disp = sum(w["dispatch_cpu_ms"] for w in ws) / len(ws)
                draw = sum(w["draw_total_cpu_ms"] for w in ws) / len(ws)
                L.append(f"\n- {label}: draws {draw:.0f} ms/s + dispatches {disp:.0f} ms/s of GPU command thread time"
                         f" (CP CPU {sum(cp_of(w) for w in ws) / len(ws):.0f}%); the rest is PM4 processing,"
                         " submission, texture/buffer work outside draws, and waits")
        L.append("")

    L.append(f"## Top {top} frame-time spikes\n")
    L.append("| Frame | t s | dt ms | Draws | Refresh MiB | Img new | Expand | Faults | File KiB | Cause | Largest timed components |")
    L.append("|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|---|")
    for r in sorted(frames, key=lambda r: r["dt_ms"], reverse=True)[:top]:
        parts = ", ".join(f"{l} {v:.0f}" for v, l in attribute(r)[:4]) or "-"
        L.append(f"| {int(r['frame'])} | {r['t_s']:.1f} | {r['dt_ms']:.1f} | {int(r['draws'])} |"
                 f" {r['refresh_kb'] / 1024:.0f} | {int(r['img_new'])} | {int(r['tc_expand'])} |"
                 f" {int(r['page_faults']):,} | {r['file_kb']:.0f} | {spike_cause(r)} | {parts} |")
    L.append("")

    big = [r for r in frames if r["dt_ms"] > 50.0]
    if big:
        causes = defaultdict(int)
        for r in big:
            causes[spike_cause(r)] += 1
        L.append("## Causes of frames over 50 ms (heuristic)\n")
        for c, n in sorted(causes.items(), key=lambda kv: -kv[1]):
            L.append(f"- {c}: {n}")
        totals = defaultdict(float)
        for r in big:
            for col, label in TIME_COLUMNS:
                totals[label] += r.get(col, 0.0)
        frame_total = sum(r["dt_ms"] for r in big)
        L.append(f"\nTimed components across those frames ({frame_total:,.0f} ms total):\n")
        for label, v in sorted(totals.items(), key=lambda kv: -kv[1])[:10]:
            if v > 0:
                L.append(f"- {label}: {v:,.0f} ms ({100 * v / frame_total:.1f}%)")
        L.append("")

    if threads:
        totals, counts = defaultdict(float), defaultdict(int)
        for sample in threads.values():
            for n, pct in sample.items():
                totals[n] += pct
                counts[n] += 1
        L.append("## Thread CPU (one-second samples)\n")
        L.append("| Thread | Mean % | P95 % | Seconds >= 90% |")
        L.append("|---|---:|---:|---:|")
        series = defaultdict(list)
        for sample in threads.values():
            for n, pct in sample.items():
                series[n].append(pct)
        for n in sorted(series, key=lambda n: -sum(series[n]) / len(series[n]))[:12]:
            v = sorted(series[n])
            L.append(f"| {n} | {sum(v) / len(v):.1f} | {percentile(v, 95):.1f} | {sum(1 for x in v if x >= 90)} |")
        L.append("")

    if s["markers"]:
        L.append("## Marker windows (+-5 s around each F1 marker)\n")
        L.append("| Marker | t s | FPS | P99 ms | Max ms | Draws/s |")
        L.append("|---:|---:|---:|---:|---:|---:|")
        marks = [r for r in frames if "M" in r["flags"]]
        for i, m in enumerate(marks, 1):
            near = [r for r in frames if abs(r["t_s"] - m["t_s"]) <= 5.0]
            d = sorted(r["dt_ms"] for r in near)
            el = sum(d) / 1000.0
            L.append(f"| {i} | {m['t_s']:.1f} | {len(d) / el:.1f} | {percentile(d, 99):.1f} | {d[-1]:.1f} |"
                     f" {sum(r['draws'] for r in near) / el:,.0f} |")
        L.append("")
    return "\n".join(L), s


def compare(base, new):
    L = ["## Comparison (baseline → new)\n", "| Metric | Baseline | New | Change |", "|---|---:|---:|---:|"]
    keys = [("p50", "P50 ms"), ("p95", "P95 ms"), ("p99", "P99 ms"), ("p999", "P99.9 ms"), ("max", "Max ms"),
            ("avg_fps", "Average FPS"), ("low1_fps", "1% low FPS"), ("low01_fps", "0.1% low FPS"),
            ("over_50", "Frames > 50 ms"), ("over_100", "Frames > 100 ms"),
            ("below_55_seconds", "Seconds sustained < 55 FPS"), ("below_45_seconds", "Seconds sustained < 45 FPS"),
            ("below_30_seconds", "Seconds sustained < 30 FPS"), ("compile_ms", "Compile ms"),
            ("readback_wait_ms", "Readback wait ms"), ("cp_us_per_draw", "CP µs per draw (busy s)")]
    for k, label in keys:
        a, b = base.get(k, 0), new.get(k, 0)
        ch = f"{100 * (b - a) / a:+.1f}%" if a and not (math.isnan(a) or math.isnan(b)) else "n/a"
        L.append(f"| {label} | {a:,.2f} | {b:,.2f} | {ch} |")
    L.append("\nSessions differ in length and scene mix; normalize by comparing equivalent scenes"
             " (F1 markers) before attributing changes to a build.\n")
    return "\n".join(L)


def diag_log_for(frames_path):
    log = os.path.join(os.path.dirname(frames_path) or ".", "nhl24_diag.log")
    return log if os.path.exists(log) else None


def scene_report(path, threads_override, session_spec, scenes, label):
    frames_path, threads_path = resolve_paths(path, threads_override)
    sessions = pick_sessions(frames_path, session_spec)
    required = {"frame", "t_s", "dt_ms", "draws", "dispatches"}
    if missing := required.difference(diag_sessions.fieldnames(frames_path)):
        raise SystemExit(f"{label}: missing frame columns: {', '.join(sorted(missing))}")
    log = diag_log_for(frames_path)
    if log is None:
        raise SystemExit(f"{label}: missing nhl24_diag.log beside {frames_path}")
    meta = diag_sessions.log_info(log)
    results = []
    for sid in sessions:
        markers = defaultdict(list)
        for line in diag_sessions.log_lines(log, [sid]):
            match = SCENE_MARKER.match(line)
            if match:
                frame, scene, edge = match.groups()
                markers[scene].append((edge, int(frame)))
        frames = load_frames(frames_path, [sid])
        samples = load_thread_samples(threads_path, sid).get(CP_THREAD, [])
        for scene in scenes:
            edges = markers[scene]
            if [edge for edge, _ in edges] != ["start", "end"]:
                raise SystemExit(f"{label} {sid}: expected one ordered start/end pair for scene {scene}")
            first, last = (frame for _, frame in edges)
            rows = [row for row in frames if first <= row["frame"] <= last]
            if len(rows) < 2 or any(row["frame"] != first + i for i, row in enumerate(rows)) or (
                rows[-1]["frame"] != last or rows[-1]["t_s"] <= rows[0]["t_s"]
            ):
                raise SystemExit(f"{label} {sid}: incomplete frame interval for scene {scene} ({first}-{last})")
            start, end = rows[0]["t_s"], rows[-1]["t_s"]
            rows = rows[1:]
            times = sorted(row["dt_ms"] for row in rows)
            work = sum(row["draws"] + row["dispatches"] for row in rows)
            coverage = sum(max(0, min(end, b) - max(start, a)) for a, b, _ in samples)
            results.append({
                "label": label, "session": sid, "scene": scene, "start_frame": first,
                "end_frame": last, "seconds": end - start, "frames": len(rows),
                "fps": len(rows) / (end - start), "p95_ms": percentile(times, 95),
                "p99_ms": percentile(times, 99), "slow_25_pct": 100 * sum(t >= 25 for t in times) / len(times),
                "draws_dispatches_per_frame": work / len(rows),
                "cp_us_per_draw_dispatch": 1e6 * busy_seconds(samples, start, end) / work
                if work and coverage >= end - start - 0.001 else None,
                "build": meta.get(sid, {}).get("build"), "config": meta.get(sid, {}).get("config"),
                "environment": meta.get(sid, {}).get("env"),
            })
    return results


def format_scenes(results):
    lines = ["## Visually marked scenes\n",
             "Frame intervals run from the recorded start frame to the recorded end frame."
             " The start frame's duration is excluded. CP cost requires thread samples covering the interval.\n",
             "| Run | Session | Scene | Frame boundaries | Seconds | FPS | P95 ms | P99 ms | ≥25 ms | Draws+dispatches/frame | CP µs/draw+dispatch |",
             "|---|---|---|---|---:|---:|---:|---:|---:|---:|---:|"]
    for r in results:
        cp = r["cp_us_per_draw_dispatch"]
        cp_text = f"{cp:.2f}" if cp is not None else "-"
        lines.append("| {label} | {session} | {scene} | {start_frame}–{end_frame} | {seconds:.2f} |"
                     " {fps:.1f} | {p95_ms:.2f} | {p99_ms:.2f} | {slow_25_pct:.1f}% |"
                     " {draws_dispatches_per_frame:.0f} | {cp_text} |".format(**r, cp_text=cp_text))
    return "\n".join(lines)


def pick_sessions(frames_path, spec):
    ids = [sid for sid, _, _ in diag_sessions.scan(frames_path)]
    if not ids:
        raise SystemExit(f"no frames in {frames_path}")
    return diag_sessions.select(spec, ids)


def analyze(path, threads_path, top, session_spec="latest"):
    frames_path, threads_path = resolve_paths(path, threads_path)
    sessions = pick_sessions(frames_path, session_spec)
    frames = load_frames(frames_path, sessions)
    threads = load_threads(threads_path, sessions)
    if len(sessions) > 1:
        # Timestamps restart every run; offset each run so one-second windows never mix runs.
        frames, threads = concat_sessions(frames_path, threads_path, sessions)
    windows = build_windows(frames, threads)
    info = diag_sessions.log_info(diag_log_for(frames_path))
    builds = sorted({info.get(sid, {}).get("build", "?") for sid in sessions})
    name = f"{frames_path} — session {', '.join(sessions) if len(sessions) <= 4 else f'{len(sessions)} runs'}" \
           f" (build {', '.join(builds)})"
    text, summary = report(name, frames, windows, threads, top)
    summary["sessions"] = sessions
    summary["builds"] = builds
    return text, summary


def concat_sessions(frames_path, threads_path, sessions):
    frames, threads, offset = [], defaultdict(dict), 0
    for sid in sessions:
        f = load_frames(frames_path, [sid])
        t = load_threads(threads_path, [sid])
        for r in f:
            r["t_s"] += offset
        frames.extend(f)
        for sec, sample in t.items():
            threads[sec + offset] = sample
        end = max([r["t_s"] for r in f] + [offset] + [sec + offset for sec in t])
        offset = int(math.ceil(end)) + 10
    return frames, threads


# --- Camera-transition windows (--transitions; CAMERA_TRANSITION_60FPS_PLAN.md §1, §2, TR-02) ---

TR_FPS = 58.0             # a second is slow when it presents fewer frames than this
TR_MERGE_GAP_S = 2        # slow runs separated by at most this many seconds are merged
TR_MIN_LEN_S = 2          # shortest window kept
TR_MIN_DRAWS = 800        # median draws/frame a window needs to count as gameplay (not loading/menu)
TR_HEAVY_MS = 25.0        # dt >= this is a missed-vsync ("33 ms") frame
TR_GATE_33 = 2.0          # % of 33 ms frames allowed inside windows
TR_GATE_P999 = 50.0       # whole-session P99.9 frame time gate, ms
TR_RECORDER = "Recorder"  # substring of the T1 recorder thread name, when that build is used


def median(values):
    v = sorted(values)
    return percentile(v, 50) if v else float("nan")


def load_thread_samples(path, sid):
    """Raw one-second samples of one run: {name: [(t_start, t_end, pct)]}. Each sample covers
    the time since the previous sample of the same thread (the first one is taken as 1 s)."""
    out = defaultdict(list)
    if not path:
        return out
    last = {}
    for raw in diag_sessions.iter_rows(path, [sid]):
        name = raw.get("name") or ""
        t = fnum(raw.get("t_s"))
        t0 = last.get(name, t - 1.0)
        last[name] = t
        if t > t0:
            out[name].append((t0, t, fnum(raw.get("cpu_pct"))))
    return out


def busy_seconds(samples, a, b):
    """CPU seconds a thread spent in [a, b), sharing each sample out by time overlap."""
    total = 0.0
    for t0, t1, pct in samples:
        ov = min(b, t1) - max(a, t0)
        if ov > 0:
            total += pct / 100.0 * ov
    return total


def transition_windows(frames):
    """Per-second buckets plus the slow windows; see the definitions printed by the report."""
    secs = defaultdict(list)
    for r in frames:
        secs[int(math.floor(r["t_s"]))].append(r)
    if not secs:
        return secs, []
    first, last = min(secs), max(secs)
    # The first and last seconds of a run are partial; never let them start a window.
    slow = [t for t in range(first + 1, last) if len(secs.get(t, [])) < TR_FPS]
    runs = []
    for t in slow:
        if runs and t - runs[-1][1] - 1 <= TR_MERGE_GAP_S:
            runs[-1][1] = t
        else:
            runs.append([t, t])
    windows = []
    gameplay = lambda t: bool(secs.get(t)) and median(r["draws"] for r in secs[t]) >= TR_MIN_DRAWS
    for a, b in runs:
        # A loading second can be bridged onto a window by the gap merge; trim such edges.
        while a <= b and not gameplay(a):
            a += 1
        while b >= a and not gameplay(b):
            b -= 1
        if b - a + 1 < TR_MIN_LEN_S:
            continue
        rows = [r for t in range(a, b + 1) for r in secs.get(t, [])]
        if not rows or median(r["draws"] for r in rows) < TR_MIN_DRAWS:
            continue
        windows.append((a, b, rows))
    return secs, windows


def cadence(rows):
    heavy = [r for r in rows if r["dt_ms"] >= TR_HEAVY_MS]
    light = [r for r in rows if r["dt_ms"] < TR_HEAVY_MS]
    gaps = defaultdict(int)
    prev = None
    for r in rows:
        if r["dt_ms"] >= TR_HEAVY_MS:
            if prev is not None and r["frame"] - prev <= 10:
                gaps[int(r["frame"] - prev)] += 1
            prev = r["frame"]
    return heavy, light, gaps


def class_medians(rows):
    keys = ("dt_ms", "draws", "refresh_kb", "tc_overlap", "gpu_thr_ms", "gpu_busy_ms",
            "gpu_exec_ms")
    return {k: median(r.get(k, 0.0) for r in rows) if rows else float("nan") for k in keys}


def transitions_session(sid, frames, samples):
    L = []
    secs, windows = transition_windows(frames)
    cp = samples.get(CP_THREAD, [])
    rec_names = [n for n in samples if TR_RECORDER in n]
    jobs = [n for n in samples if n.startswith("Job")]
    has_phases = sum(r.get("draw_total_cpu_ms", 0.0) for r in frames) > 0
    in_win = set(t for a, b, _ in windows for t in range(a, b + 1))
    first, last = (min(secs), max(secs)) if secs else (0, -1)
    normal = [t for t in range(first + 1, last)
              if t not in in_win and len(secs.get(t, [])) >= TR_FPS
              and median(r["draws"] for r in secs[t]) >= TR_MIN_DRAWS]

    def span_stats(spans):
        """spans: list of (a, b_exclusive, rows). Thread load and µs/draw over the spans."""
        length = sum(b - a for a, b, _ in spans)
        work = sum(r["draws"] + r["dispatches"] for _, _, rows in spans for r in rows)
        st = {"seconds": length, "draws_dispatches": work}
        if cp and length:
            cps = sum(busy_seconds(cp, a, b) for a, b, _ in spans)
            st["cp_pct"] = 100.0 * cps / length
            st["cp_us_per_draw"] = 1e6 * cps / work if work else float("nan")
        for n in rec_names:
            st[n] = 100.0 * sum(busy_seconds(samples[n], a, b) for a, b, _ in spans) / length if length else 0.0
        if jobs and length:
            st["job_pct"] = 100.0 * sum(busy_seconds(samples[n], a, b) for n in jobs
                                        for a, b, _ in spans) / length / len(jobs)
        if has_phases and work:
            st["draw_phase_us"] = 1000.0 * sum(r["draw_total_cpu_ms"] for _, _, rows in spans
                                               for r in rows) / sum(r["draws"] for _, _, rows in spans
                                                                    for r in rows)
        return st

    L.append(f"### Session {sid}\n")
    if not windows:
        L.append("No slow windows.\n")
    else:
        L.append("| # | Start–end s | Len s | Mean FPS | Min FPS | Frames | 33 ms % | Heavy period | Light draws | Heavy draws | Heavy refresh KiB | Heavy overlap | Heavy GPU-thr ms | CP CPU | CP µs/draw |")
        L.append("|---:|---|---:|---:|---:|---:|---:|---|---:|---:|---:|---:|---:|---:|---:|")
    rows_csv, all_rows, all_gaps = [], [], defaultdict(int)
    for i, (a, b, rows) in enumerate(windows, 1):
        per = [len(secs.get(t, [])) for t in range(a, b + 1)]
        heavy, light, gaps = cadence(rows)
        for k, v in gaps.items():
            all_gaps[k] += v
        all_rows.extend(rows)
        hm, lm = class_medians(heavy), class_medians(light)
        period = max(gaps, key=lambda k: gaps[k]) if gaps else 0
        share = 100.0 * gaps[period] / sum(gaps.values()) if gaps else 0.0
        st = span_stats([(a, b + 1, rows)])
        row = {"session": sid, "window": i, "start_s": a, "end_s": b, "len_s": b - a + 1,
               "mean_fps": sum(per) / len(per), "min_fps": min(per), "frames": len(rows),
               "heavy_pct": 100.0 * len(heavy) / len(rows), "heavy_period": period,
               "heavy_period_share_pct": share,
               "light_draws": lm["draws"], "light_dt_ms": lm["dt_ms"], "light_refresh_kb": lm["refresh_kb"],
               "light_overlap": lm["tc_overlap"], "light_gpu_thr_ms": lm["gpu_thr_ms"],
               "heavy_draws": hm["draws"], "heavy_dt_ms": hm["dt_ms"], "heavy_refresh_kb": hm["refresh_kb"],
               "heavy_overlap": hm["tc_overlap"], "heavy_gpu_thr_ms": hm["gpu_thr_ms"],
               "cp_pct": st.get("cp_pct", float("nan")), "cp_us_per_draw": st.get("cp_us_per_draw", float("nan"))}
        rows_csv.append(row)
        pstr = f"{period} ({share:.0f}%)" if gaps else "–"
        L.append(f"| {i} | {a}–{b} | {b - a + 1} | {row['mean_fps']:.1f} | {row['min_fps']} | {len(rows)} |"
                 f" {row['heavy_pct']:.0f} | {pstr} | {lm['draws']:,.0f} | {hm['draws']:,.0f} |"
                 f" {hm['refresh_kb']:,.0f} | {hm['tc_overlap']:,.0f} | {hm['gpu_thr_ms']:.1f} |"
                 f" {row['cp_pct']:.1f}% | {row['cp_us_per_draw']:.2f} |")
    L.append("")

    dts = sorted(r["dt_ms"] for r in frames)
    p999 = percentile(dts, 99.9)
    heavy, light, _ = cadence(all_rows)
    share33 = 100.0 * len(heavy) / len(all_rows) if all_rows else 0.0
    passing = sum(1 for r in rows_csv if r["min_fps"] >= TR_FPS)
    win_s = sum(r["len_s"] for r in rows_csv)
    agg = {"session": sid, "window_count": len(windows), "window_seconds": win_s, "frames_in_windows": len(all_rows),
           "share_33ms_pct": share33, "p999_ms": p999, "windows": rows_csv}
    L.append("**All windows:** "
             f"{len(windows)} windows, {win_s} s, {len(all_rows):,} frames, "
             + (f"mean FPS {len(all_rows) / win_s:.1f}, " if win_s else "")
             + f"{share33:.1f}% of frames >= {TR_HEAVY_MS:.0f} ms.\n")
    if all_rows:
        # GPU execution time from timestamp queries, when the run had NHLPORT_DIAG_GPU_TIMESTAMPS=1.
        has_exec = any(r.get("gpu_exec_ms", 0.0) > 0 for r in all_rows)
        extra_h = " Median GPU exec ms | Median GPU busy est. ms |" if has_exec else ""
        L.append("| Frame class (all windows) | Frames | Median dt ms | Median draws | Median refresh KiB | Median overlap lookups | Median GPU-thr ms |" + extra_h)
        L.append("|---|---:|---:|---:|---:|---:|---:|" + ("---:|---:|" if has_exec else ""))
        for label, cls in (("light (dt < 25 ms)", light), ("heavy (dt >= 25 ms)", heavy)):
            m = class_medians(cls)
            extra = f" {m['gpu_exec_ms']:.2f} | {m['gpu_busy_ms']:.2f} |" if has_exec else ""
            L.append(f"| {label} | {len(cls):,} | {m['dt_ms']:.2f} | {m['draws']:,.0f} | {m['refresh_kb']:,.0f} |"
                     f" {m['tc_overlap']:,.0f} | {m['gpu_thr_ms']:.2f} |" + extra)
        if has_exec:
            L.append("GPU exec = timestamp-measured GPU execution per presented frame (lower bound: present/flip"
                     " and readback queues not covered); compare it with the 16.7 ms budget.\n")
        tot = sum(all_gaps.values())
        if tot:
            hist = ", ".join(f"{k}: {100.0 * v / tot:.0f}%" for k, v in sorted(all_gaps.items()))
            L.append(f"\nFrames between consecutive heavy frames (all windows, gaps <= 10): {hist}."
                     " A gap of 3 is the two-light-one-heavy cycle (about 45 FPS); 2 is light/heavy alternation (40 FPS); 1 is back-to-back 33 ms frames (30 FPS).")
        L.append("")

    L.append("**Acceptance (plan §1):**\n")
    L.append(f"- Windows with min per-second FPS >= {TR_FPS:.0f}: {passing}/{len(windows)}"
             " (a detected window always contains a second below the threshold, so the gate passes only when no window is detected)"
             f" — {'PASS' if not windows else 'FAIL'}")
    L.append(f"- 33 ms frames inside windows: {share33:.1f}% (gate < {TR_GATE_33:.0f}%)"
             f" — {'PASS' if share33 < TR_GATE_33 else 'FAIL'}")
    L.append(f"- Whole-session P99.9 frame time: {p999:.1f} ms (gate <= {TR_GATE_P999:.0f} ms)"
             f" — {'PASS' if p999 <= TR_GATE_P999 else 'FAIL'}")
    L.append("")

    inside = span_stats([(a, b + 1, rows) for a, b, rows in windows])
    outside = span_stats([(t, t + 1, secs[t]) for t in normal])
    dips = span_stats([(t, t + 1, secs[t]) for t in sorted(in_win) if len(secs.get(t, [])) < TR_FPS])
    agg["in_windows"], agg["normal_play"], agg["slow_seconds"] = inside, outside, dips
    if cp:
        L.append("**Thread load, windows vs normal play:**\n")
        L.append(f"| Metric | Windows | Slow seconds in windows (FPS < {TR_FPS:.0f}) | Normal play |")
        L.append("|---|---:|---:|---:|")
        cols = (inside, dips, outside)
        nan = float("nan")
        def line(label, fn):
            L.append(f"| {label} | " + " | ".join(fn(c) for c in cols) + " |")
        line("Seconds", lambda c: f"{c['seconds']}")
        line("Draws+dispatches per second",
             lambda c: f"{c['draws_dispatches'] / c['seconds']:,.0f}" if c["seconds"] else "–")
        line(f"{CP_THREAD} % of a core", lambda c: f"{c.get('cp_pct', nan):.1f}")
        for n in rec_names:
            line(f"{n} % of a core", lambda c, n=n: f"{c.get(n, 0.0):.1f}")
        if jobs:
            line(f"Guest job threads ({len(jobs)}× Job*) mean % per thread", lambda c: f"{c.get('job_pct', 0.0):.1f}")
        line("CP µs per draw/dispatch", lambda c: f"{c.get('cp_us_per_draw', nan):.2f}")
        if has_phases:
            line("Draw-phase µs/draw (draw_total_cpu_ms)", lambda c: f"{c.get('draw_phase_us', nan):.2f}")
        L.append("")
        if not rec_names:
            L.append(f"No thread named like *{TR_RECORDER}* in this run (recorder off or not in this build).\n")
    else:
        L.append("No GPU command thread samples (nhl24_threads.csv missing); thread load and µs/draw not derivable.\n")
    if not has_phases:
        L.append("draw_total_cpu_ms is zero in this run (NHLPORT_DIAG_DRAW_PHASES off), so only the"
                 " thread-sample µs/draw is shown.\n")
    return L, agg


def transitions_report(frames_path, threads_path, sessions, csv_path=None):
    L = ["## Camera-transition windows (--transitions)\n",
         "Definitions: per-second FPS = frames whose t_s falls in that wall-clock second (first and last"
         f" second of each run skipped as partial). A window is a run of seconds with FPS < {TR_FPS:.0f},"
         f" runs separated by <= {TR_MERGE_GAP_S} s merged (the bridged seconds are counted in the window),"
         f" kept when >= {TR_MIN_LEN_S} s long and the median draws/frame over its frames is >= {TR_MIN_DRAWS}"
         f" (excludes loading and menus); leading/trailing seconds with median draws/frame below that are"
         f" trimmed first. Heavy (\"33 ms\") frame: dt >= {TR_HEAVY_MS:.0f} ms; light: dt < {TR_HEAVY_MS:.0f} ms."
         " Heavy period: most common frame-number gap between consecutive heavy frames (gaps > 10 ignored), with its"
         " share. Thread load comes from nhl24_threads.csv: each sample covers the time since the previous sample of"
         " that thread and is shared out to windows by time overlap. CP µs/draw = command-thread CPU seconds in the"
         " span × 10^6 ÷ (draws + dispatches of the frames in the span). Normal play = seconds outside windows with"
         f" FPS >= {TR_FPS:.0f} and median draws/frame >= {TR_MIN_DRAWS}. Each run is analysed separately.\n"]
    aggs = []
    for sid in sessions:
        frames = load_frames(frames_path, [sid])
        samples = load_thread_samples(threads_path, sid)
        text, agg = transitions_session(sid, frames, samples)
        L.extend(text)
        aggs.append(agg)
    if csv_path:
        rows = [w for agg in aggs for w in agg["windows"]]
        cols = list(rows[0]) if rows else ["session", "window", "start_s", "end_s"]
        with open(csv_path, "w", newline="", encoding="utf-8") as f:
            wr = csv.DictWriter(f, fieldnames=cols)
            wr.writeheader()
            for r in rows:
                wr.writerow({k: (f"{v:.3f}" if isinstance(v, float) else v) for k, v in r.items()})
    return "\n".join(L), aggs


def trend(path, spec, top):
    frames_path, threads_path = resolve_paths(path, None)
    rows = diag_sessions.scan(frames_path)
    sessions = diag_sessions.select(spec, [sid for sid, _, _ in rows])
    info = diag_sessions.log_info(diag_log_for(frames_path))
    L = [f"# Performance trend: {frames_path}\n",
         "One row per run. CP µs/draw is the GPU command thread's CPU time per draw/dispatch in"
         " seconds with >= 40k draws (the cinematic bottleneck); lower is better. Runs with"
         " different settings or scene mix are not directly comparable — check the config column.\n",
         "| Session | Build | Min | Avg FPS | P99 ms | 1% low | s < 55 | s < 45 | > 50 ms | CP µs/draw | Profiling | Config |",
         "|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|---|"]
    out = []
    first_cfg = None
    for sid in sessions:
        frames = load_frames(frames_path, [sid])
        if len(frames) < 600:
            continue
        threads = load_threads(threads_path, [sid])
        s = summarize(frames, build_windows(frames, threads))
        d = info.get(sid, {})
        cfg = d.get("config", "")
        first_cfg = first_cfg or cfg
        prof = "on" if "NHLPORT_DIAG_DRAW_PHASES=1" in d.get("env", "") else "off"
        cpd = f"{s['cp_us_per_draw']:.2f}" if s["cp_us_per_draw_windows"] else "–"
        L.append(f"| {diag_sessions.label(sid)} | {d.get('build', '?')} | {s['duration_s'] / 60:.1f} |"
                 f" {s['avg_fps']:.1f} | {s['p99']:.1f} | {s['low1_fps']:.1f} |"
                 f" {s['below_55_seconds']} | {s['below_45_seconds']} | {s['over_50']} | {cpd} | {prof} |"
                 f" {'same' if cfg == first_cfg else 'CHANGED'} |")
        out.append({"session": sid, "build": d.get("build"), "config": cfg, **s})
    if not out:
        L.append("\n(no run with at least 600 frames in the selection)")
    if first_cfg:
        L.append(f"\nConfig of the first listed run: `{first_cfg}`")
    L.append("\nProfiling-on runs carry about 1 µs/draw of timer overhead; compare like with like.")
    return "\n".join(L), out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("target", metavar="LOG_DIR_OR_FRAMES_CSV")
    ap.add_argument("--session", default=None,
                    help="latest (default for reports), all (default for --trend), last:N, or IDs")
    ap.add_argument("--list-sessions", action="store_true", help="list the runs stacked in the logs")
    ap.add_argument("--trend", action="store_true", help="one summary row per run")
    ap.add_argument("--threads")
    ap.add_argument("--compare")
    ap.add_argument("--compare-session", default="latest")
    ap.add_argument("--out")
    ap.add_argument("--json")
    ap.add_argument("--top", type=int, default=15)
    ap.add_argument("--transitions", action="store_true",
                    help="append the camera-transition window section for each selected run")
    ap.add_argument("--transitions-csv", metavar="CSV", help="write one row per transition window (implies --transitions)")
    ap.add_argument("--scene", action="append", metavar="NAME",
                    help="report from 'scene NAME start' to 'scene NAME end'; repeat for multiple scenes")
    a = ap.parse_args()
    if a.scene and (a.trend or a.list_sessions or a.transitions or a.transitions_csv):
        ap.error("--scene cannot be combined with --trend, --list-sessions, or --transitions")
    if a.list_sessions:
        frames_path, _ = resolve_paths(a.target, None)
        print(diag_sessions.list_text(frames_path, diag_log_for(frames_path)))
        return
    if a.scene:
        results = []
        if a.compare:
            results.extend(scene_report(a.compare, None, a.compare_session, a.scene, "Control"))
        results.extend(scene_report(a.target, a.threads, a.session or "latest", a.scene, "Target"))
        text, summary = format_scenes(results), {"scenes": results}
    elif a.trend:
        text, summary = trend(a.target, a.session or "all", a.top)
    else:
        text, summary = analyze(a.target, a.threads, a.top, a.session or "latest")
    if a.compare and not a.trend and not a.scene:
        _, base = analyze(a.compare, None, a.top, a.compare_session)
        text += "\n" + compare(base, summary)
    if (a.transitions or a.transitions_csv) and not a.trend:
        frames_path, threads_path = resolve_paths(a.target, a.threads)
        tr_text, tr = transitions_report(frames_path, threads_path, pick_sessions(frames_path, a.session or "latest"),
                                         a.transitions_csv)
        text += "\n" + tr_text
        summary["transitions"] = tr
    if a.out:
        with open(a.out, "w", encoding="utf-8") as f:
            f.write(text + "\n")
    else:
        sys.stdout.write(text + "\n")
    if a.json:
        with open(a.json, "w", encoding="utf-8") as f:
            json.dump(summary, f, indent=2)


if __name__ == "__main__":
    main()

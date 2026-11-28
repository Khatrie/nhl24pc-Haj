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

The game stacks every run into the same log files (see tools/diag_sessions.py). A report covers
the latest run unless --session selects others (latest, all, last:N, or IDs or any unique part of
one, such as 1531). --trend prints one row per run so builds can be tracked over many
sessions; --compare can point at the same directory with a different --compare-session.

Standard library only. Per-frame thread CPU columns (cpu_ms, gpu_thr_ms, ...) are sampled with
Windows thread-time granularity (15.625 ms) and are only meaningful when aggregated, so thread
saturation is taken from nhl24_threads.csv one-second samples where available.
"""

import argparse
import csv
import json
import math
import os
import sys
from collections import defaultdict

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import diag_sessions  # noqa: E402

SLOW_THRESHOLDS = (55.0, 45.0, 30.0)
NATIVE30_LO, NATIVE30_HI = 31.0, 36.0
CP_THREAD = "shadPS4:GpuCommandProcessor"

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
    a = ap.parse_args()
    if a.list_sessions:
        frames_path, _ = resolve_paths(a.target, None)
        print(diag_sessions.list_text(frames_path, diag_log_for(frames_path)))
        return
    if a.trend:
        text, summary = trend(a.target, a.session or "all", a.top)
    else:
        text, summary = analyze(a.target, a.threads, a.top, a.session or "latest")
    if a.compare and not a.trend:
        _, base = analyze(a.compare, None, a.top, a.compare_session)
        text += "\n" + compare(base, summary)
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

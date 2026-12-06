#!/usr/bin/env python3
"""In-run A/B comparison for nhl24_frames.csv (CP60-10 M1/M2).

A run with NHLPORT_AB_PERIOD=<frames> flips the A/B arm every that many frames; a switch set to
"ab" is off in arm 0 and on in arm 1. This script compares the arms on the command thread's
cycle time per draw (cp_cyc_ms), bucketed by draws per frame:

- the first --discard frames after each flip are dropped (the switch's state settles);
- every pair of adjacent windows (arm 0 then arm 1, or the reverse) gives one difference per
  bucket, so slow drift (heat, scene, run order) cancels;
- the mean difference over the pairs is reported with a 95% confidence interval.

It also reports the recorder thread (rec_cyc_ms): microseconds per draw, its share of a core
and the load it would have at 60 FPS on the same frames.

usage: ab_report.py nhl24_frames.csv [--session ID] [--metric cp_cyc_ms] [--discard 10]
"""
import argparse
import csv
import math
import sys
from collections import defaultdict

BUCKETS = [(500, 1000), (1000, 1500), (1500, 2000), (2000, 2500), (2500, 3000), (3000, 10**9)]


def bucket_of(draws):
    for lo, hi in BUCKETS:
        if lo <= draws < hi:
            return lo
    return None


def label(lo):
    hi = dict(BUCKETS)[lo]
    return f"{lo}+" if hi >= 10**9 else f"{lo}-{hi}"


def load(path, session):
    with open(path, newline="") as f:
        reader = csv.reader(f)
        header = next(reader)
        ix = {k: i for i, k in enumerate(header)}
        for need in ("arm", "cp_cyc_ms", "draws", "dispatches"):
            if need not in ix:
                sys.exit(f"{path}: no '{need}' column (needs a CP60-10 build)")
        rows = [r for r in reader if r and len(r) == len(header)]
    sessions = []
    for r in rows:
        if not sessions or sessions[-1] != r[0]:
            if r[0] not in sessions:
                sessions.append(r[0])
    sid = session or sessions[-1]
    return [r for r in rows if r[0] == sid], ix, sid


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("csv")
    ap.add_argument("--session")
    ap.add_argument("--metric", default="cp_cyc_ms")
    ap.add_argument("--discard", type=int, default=10)
    ap.add_argument("--min-frames", type=int, default=5)
    ap.add_argument("--warmup", type=float, default=0.0, help="ignore frames before t_s")
    a = ap.parse_args()

    rows, ix, sid = load(a.csv, a.session)
    windows = []  # [arm, {bucket: [metric_ms, work, frames, rec_ms, dt_ms]}]
    last_arm = None
    since_flip = 0
    for r in rows:
        try:
            arm = int(r[ix["arm"]])
            t_s = float(r[ix["t_s"]])
            work = int(r[ix["draws"]]) + int(r[ix["dispatches"]])
            draws = int(r[ix["draws"]])
            ms = float(r[ix[a.metric]])
            rec = float(r[ix["rec_cyc_ms"]]) if "rec_cyc_ms" in ix else 0.0
            dt = float(r[ix["dt_ms"]])
        except (ValueError, KeyError):
            continue
        if arm != last_arm:
            windows.append([arm, defaultdict(lambda: [0.0, 0, 0, 0.0, 0.0])])
            last_arm = arm
            since_flip = 0
        since_flip += 1
        if since_flip <= a.discard or t_s < a.warmup:
            continue
        b = bucket_of(draws)
        if b is None or work == 0:
            continue
        acc = windows[-1][1][b]
        acc[0] += ms
        acc[1] += work
        acc[2] += 1
        acc[3] += rec
        acc[4] += dt

    print(f"session {sid}: {len(rows)} frames, {len(windows)} arm windows, metric {a.metric}, "
          f"first {a.discard} frames after each flip dropped")
    if len(windows) < 2:
        sys.exit("no arm flips in this session (NHLPORT_AB_PERIOD unset?)")

    totals = defaultdict(lambda: [0.0, 0, 0, 0.0, 0.0])  # (arm, bucket)
    for arm, acc in windows:
        for b, v in acc.items():
            t = totals[(arm, b)]
            for i in range(5):
                t[i] += v[i]

    print()
    print(f"{'draws':>10} | {'arm0 us/draw':>12} {'frames':>6} | {'arm1 us/draw':>12} {'frames':>6} | "
          f"{'pairs':>5} {'diff us':>8} {'diff %':>7} {'95% CI %':>15}")
    for lo, _ in BUCKETS:
        diffs = []
        for (arm0, acc0), (arm1, acc1) in zip(windows, windows[1:]):
            v0, v1 = acc0.get(lo), acc1.get(lo)
            if not v0 or not v1 or v0[2] < a.min_frames or v1[2] < a.min_frames:
                continue
            u0 = 1000 * v0[0] / v0[1]
            u1 = 1000 * v1[0] / v1[1]
            diffs.append((u1 - u0) if arm1 == 1 else (u0 - u1))
        t0, t1 = totals.get((0, lo)), totals.get((1, lo))
        if not t0 or not t1 or not t0[1] or not t1[1]:
            continue
        u0 = 1000 * t0[0] / t0[1]
        u1 = 1000 * t1[0] / t1[1]
        line = f"{label(lo):>10} | {u0:12.3f} {t0[2]:6d} | {u1:12.3f} {t1[2]:6d} |"
        if len(diffs) >= 3:
            mean = sum(diffs) / len(diffs)
            sd = math.sqrt(sum((d - mean) ** 2 for d in diffs) / (len(diffs) - 1))
            half = 1.96 * sd / math.sqrt(len(diffs))
            line += (f" {len(diffs):5d} {mean:8.3f} {100 * mean / u0:6.1f}% "
                     f"[{100 * (mean - half) / u0:+5.1f},{100 * (mean + half) / u0:+5.1f}]")
        else:
            line += f" {len(diffs):5d} (too few pairs)"
        print(line)

    if "rec_cyc_ms" in ix:
        print()
        print("recorder (rec_cyc_ms), both arms:")
        print(f"{'draws':>10} | {'us/draw':>8} {'core %':>7} {'at 60 FPS %':>11} | {'cp us/draw':>10} {'cp core %':>9}")
        for lo, _ in BUCKETS:
            v = [0.0, 0, 0, 0.0, 0.0]
            for arm in (0, 1):
                t = totals.get((arm, lo))
                if t:
                    for i in range(5):
                        v[i] += t[i]
            if not v[1] or not v[4]:
                continue
            rec_us = 1000 * v[3] / v[1]
            rec_core = 100 * v[3] / v[4]
            rec_60 = 100 * (v[3] / v[2]) / (1000 / 60)
            cp_us = 1000 * v[0] / v[1]
            cp_core = 100 * v[0] / v[4]
            print(f"{label(lo):>10} | {rec_us:8.3f} {rec_core:6.1f}% {rec_60:10.1f}% | {cp_us:10.3f} {cp_core:8.1f}%")


if __name__ == "__main__":
    main()

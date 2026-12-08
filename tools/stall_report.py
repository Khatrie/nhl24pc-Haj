#!/usr/bin/env python3
"""Names the call stacks of a stall-watchdog dump (log/nhl24_stall-<session>.txt).

The game writes one when no frame is presented for 1.5 s (and again at 8 s) with diagnostics on
(NHLPORT_STALL_WATCHDOG=0 disables it): the reporter lines (bind queue, T1 recorder) and the call
stack of every named thread. Frames are named with the linker map of the build that ran.

Usage: python tools/stall_report.py STALL_FILE [--map build/nhl24.map] [--all]
  --all   also list threads whose stack is only a sleep/wait in system modules
"""

import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import cp_profile  # noqa: E402


def load(path):
    dumps = []
    cur = None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.rstrip("\n")
            if line.startswith("# stall"):
                cur = {"title": line[2:], "reports": [], "modules": [], "threads": []}
                dumps.append(cur)
            elif cur is None:
                continue
            elif line.startswith("report "):
                cur["reports"].append(line[7:])
            elif line.startswith("module "):
                _, base, size, p = line.split(" ", 3)
                cur["modules"].append((int(base, 16), int(base, 16) + int(size, 16), p))
            elif line.startswith("thread "):
                _, tid, name = line.split(" ", 2)
                cur["threads"].append([tid, name, []])
            elif line.startswith("stack") and cur["threads"]:
                cur["threads"][-1][2] = [int(t, 16) for t in line.split()[1:]]
            elif line.startswith("#"):
                cur["reports"].append(line[2:])
    for d in dumps:
        d["modules"].sort()
    return dumps


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("stall_file")
    ap.add_argument("--map", default=os.path.join(os.path.dirname(__file__), "..", "build",
                                                    "nhl24.map"))
    ap.add_argument("--all", action="store_true")
    args = ap.parse_args()
    syms = cp_profile.load_map(args.map) if os.path.exists(args.map) else []
    for d in load(args.stall_file):
        sym = cp_profile.Symbolizer(d["modules"], syms)
        print(f"== {d['title']}")
        for r in d["reports"]:
            print(f"   {r}")
        for tid, name, stack in d["threads"]:
            frames = cp_profile.frame_names(sym, stack) if stack else ["(no stack)"]
            in_exe = [f for f in frames if not f.endswith("!?") and f != cp_profile.GUEST]
            if not args.all and not in_exe:
                continue
            print(f"-- {name} ({tid})")
            for fr in frames[:24]:
                print(f"     {fr}")
        print()


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Fast <15-line summary of an MCLA log (PERF-FRAMES, PERF-STAGES, errors/warnings, gate)."""

import argparse
import os
import re
from collections import Counter

RE_LINE = re.compile(r"^\[[^\]]+\]\s+\[(\w+)\]\s+(.*)$")
RE_TAG = re.compile(r"^([A-Za-z0-9_.:/-]+)")


def summarize(path: str) -> int:
    if not os.path.exists(path):
        print(f"LOG_SUMMARY: missing {path}")
        return 2

    size_b = os.path.getsize(path)
    perf_frames = []
    perf_stages = []
    slow_frames = []
    gate_lines = []
    err_tags = Counter()
    warn_tags = Counter()
    total_lines = 0

    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            total_lines += 1
            s = line.strip()
            if "PERF-FRAMES " in s:
                perf_frames.append(s.split("PERF-FRAMES ", 1)[1])
            elif "PERF-STAGES " in s:
                perf_stages.append(s.split("PERF-STAGES ", 1)[1])
            elif "PERF-SLOW-FRAME" in s:
                slow_frames.append(s.split("PERF-SLOW-FRAME", 1)[1].strip())
            if "GATE PASS" in s or "GATE FAIL" in s or "BOOT_RC=" in s:
                gate_lines.append(s)
            m = RE_LINE.match(s)
            if m:
                lvl, msg = m.group(1).lower(), m.group(2)
                tm = RE_TAG.match(msg)
                tag = tm.group(1).rstrip(":") if tm else msg[:24]
                if lvl == "error":
                    err_tags[tag] += 1
                elif lvl in ("warn", "warning"):
                    warn_tags[tag] += 1

    print(f"LOG: {path} ({total_lines} lines, {size_b:,} B)")
    if gate_lines:
        print(f"GATE: {gate_lines[-1]}")
    if perf_frames:
        print(f"PERF-FRAMES (n={len(perf_frames)} latest): {perf_frames[-1]}")
    else:
        print("PERF-FRAMES: none")
    if perf_stages:
        print(f"PERF-STAGES (n={len(perf_stages)} latest): {perf_stages[-1][:140]}")
    if slow_frames:
        print(f"PERF-SLOW-FRAME (n={len(slow_frames)} latest): {slow_frames[-1][:120]}")
    if err_tags:
        top_e = ", ".join(f"{k}={v}" for k, v in err_tags.most_common(10))
        print(f"TOP [error] ({sum(err_tags.values())}): {top_e}")
    else:
        print("TOP [error]: 0")
    if warn_tags:
        top_w = ", ".join(f"{k}={v}" for k, v in warn_tags.most_common(10))
        print(f"TOP [warn] ({sum(warn_tags.values())}): {top_w}")
    else:
        print("TOP [warn]: 0")
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log", nargs="?", default="build/cache/mcla.log")
    args = ap.parse_args()
    raise SystemExit(summarize(args.log))


if __name__ == "__main__":
    main()

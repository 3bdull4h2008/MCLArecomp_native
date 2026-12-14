#!/usr/bin/env python3
"""One-command build + unit tests + bounded soak + log summary."""

import argparse
import os
import subprocess
import sys


def run_step(cmd, desc):
    print(f"=== {desc}: {' '.join(cmd)} ===")
    rc = subprocess.call(cmd)
    if rc != 0:
        print(f"FAILED ({rc}): {desc}")
    return rc


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--skip-build", action="store_true")
    ap.add_argument("--skip-tests", action="store_true")
    ap.add_argument("--soak-sec", type=int, default=20)
    ap.add_argument("--scale", type=int, default=1)
    ap.add_argument("--tag", default="verify")
    args = ap.parse_args()

    if not args.skip_build:
        if run_step(["cmd", "/c", os.path.join(".", "build_on_e.bat"), "build"], "Build") != 0:
            return 1

    if not args.skip_tests:
        for test in ("tools/test_ppc_disasm.py", "tools/test_p0_census.py"):
            if os.path.exists(test):
                if run_step([sys.executable, test], f"Test {test}") != 0:
                    return 1

    soak_cmd = [
        sys.executable,
        "tools/soak_run.py",
        "--tag", args.tag,
        "--secs", str(args.soak_sec),
        "--scale", str(args.scale),
        "--log-level", "2",
    ]
    soak_rc = run_step(soak_cmd, "Soak")
    log_path = f"build/{args.tag}_{args.soak_sec}s.log"
    if not os.path.exists(log_path):
        log_path = "build/cache/mcla.log"
    run_step([sys.executable, "tools/log_summary.py", log_path], "Log Summary")
    return soak_rc


if __name__ == "__main__":
    raise SystemExit(main())

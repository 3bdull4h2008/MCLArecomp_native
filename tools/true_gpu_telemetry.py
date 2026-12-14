#!/usr/bin/env python3
"""True 5-bucket GPU Telemetry & Speed Capture for MCLA PC.

Runs a 55s soak with interactive 3D driving, no BMP dump overhead,
and parses PERF-FRAMES, PERF-STAGES, CACHE-HEALTH, and P2-GPU-TIME.
"""

import os
import sys
import time
import threading
import subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
CMD_FILE = os.path.join(BUILD, "cmd.txt")

if os.path.exists(CMD_FILE):
    try: os.remove(CMD_FILE)
    except Exception: pass

stop_event = threading.Event()

def send_cmd(word):
    try:
        with open(CMD_FILE, "w") as f:
            f.write(word)
    except Exception: pass

def input_worker():
    start = time.time()
    plan = [
        # Enter 3D
        (15, "A"),
        (17, "START"),
        (19, "A"),
        (23, "A"),
        # Active driving phase
        (27, "W"),
        (29, "A"),
        (31, "W"),
        (33, "D"),
        (35, "W"),
        (37, "A"),
        (39, "D"),
        (41, "W"),
        (43, "A"),
        (45, "W"),
        (47, "D"),
        (49, "W"),
        (51, "A"),
        (53, "D"),
    ]
    idx = 0
    while not stop_event.is_set():
        now = time.time() - start
        if idx < len(plan) and now >= plan[idx][0]:
            t_s, c = plan[idx]
            send_cmd(c)
            idx += 1
        time.sleep(0.2)

t_thread = threading.Thread(target=input_worker, daemon=True)
t_thread.start()

cmdline = [
    sys.executable,
    os.path.join(ROOT, "tools", "soak_run.py"),
    "--tag", "resolve_opt",
    "--secs", "55",
    "--scale", "1",
    "--log-level", "2",
    "--env", "MCLA_TEMP_CMDFILE=cmd.txt",
    "--env", "MCLA_TEMP_AUTOENTER=14,16,18,20,24",
    "--env", "MCLA_TEMP_HOLD_RT=22",
    "--env", "MCLA_PERF_FRAMES=1",
    "--env", "MCLA_PERF_STAGES=1",
]

print(f"[true_gpu_telemetry] Launching: {' '.join(cmdline)}")
res = subprocess.run(cmdline)
stop_event.set()
t_thread.join(timeout=2.0)
print(f"[true_gpu_telemetry] soak_run exited with code {res.returncode}")

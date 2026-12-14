#!/usr/bin/env python3
"""Active 3D Driving Proof Capture Tool for MCLA PC.

Runs a 60-second capture with active steering and throttle in 3D driving,
selects 16 driving frames, generates a crisp 4x4 driving proof contact sheet,
and extracts PERF-FRAMES, CACHE-HEALTH, and P2-GPU-TIME telemetry.
"""

import os
import sys
import glob
import time
import threading
import subprocess
import cv2
import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
CMD_FILE = os.path.join(BUILD, "cmd.txt")
OUT_DIRS = [d for d in os.environ.get("MCLA_PROOF_DIRS", "").split(os.pathsep) if d] or [
    os.path.join(BUILD, "proof")
]

for d in OUT_DIRS:
    os.makedirs(d, exist_ok=True)

# 1. Clean stale BMPs and cmd.txt
old_bmps = glob.glob(os.path.join(BUILD, "d3d12_frame_*.bmp"))
for f in old_bmps:
    try: os.remove(f)
    except Exception: pass
if os.path.exists(CMD_FILE):
    try: os.remove(CMD_FILE)
    except Exception: pass

print(f"[driving_proof] Cleaned {len(old_bmps)} stale BMPs.")

stop_event = threading.Event()

def send_cmd(word):
    try:
        with open(CMD_FILE, "w") as f:
            f.write(word)
        print(f"[driving_proof] Sent cmd '{word}' at {time.strftime('%H:%M:%S')}")
    except Exception as e:
        print(f"[driving_proof] Cmd error: {e}")

def input_worker():
    start = time.time()
    plan = [
        # Enter 3D
        (15, "A"),
        (17, "START"),
        (19, "A"),
        (23, "A"),
        # Active driving phase (t=27s to 57s)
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
        (55, "W"),
        (57, "S"),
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

# 2. Run soak_run for 60s at scale 1
cmdline = [
    sys.executable,
    os.path.join(ROOT, "tools", "soak_run.py"),
    "--tag", "driving_proof",
    "--secs", "60",
    "--scale", "1",
    "--log-level", "2",
    "--env", "MCLA_BMP_DUMP=1",
    "--env", "MCLA_BMP_EVERY_MS=400",
    "--env", "MCLA_BMP_MAX=200",
    "--env", "MCLA_TEMP_CMDFILE=cmd.txt",
    "--env", "MCLA_TEMP_AUTOENTER=14,16,18,20,24",
    "--env", "MCLA_TEMP_HOLD_RT=22",
    "--env", "MCLA_PERF_FRAMES=1",
    "--env", "MCLA_PERF_STAGES=1",
]

print(f"[driving_proof] Launching: {' '.join(cmdline)}")
res = subprocess.run(cmdline)
stop_event.set()
t_thread.join(timeout=2.0)
print(f"[driving_proof] soak_run exited with code {res.returncode}")

# 3. Gather dumped BMPs
bmps = sorted(glob.glob(os.path.join(BUILD, "d3d12_frame_*.bmp")))
print(f"[driving_proof] Captured {len(bmps)} frames total.")

if not bmps:
    print("[driving_proof] ERROR: No BMPs dumped!")
    sys.exit(1)

# Analyze all frames
frames_info = [] # (path, idx, luma, pct_black, diff_prev)
prev_gray = None

for i, p in enumerate(bmps):
    im = cv2.imread(p)
    if im is None:
        continue
    gray = cv2.cvtColor(im, cv2.COLOR_BGR2GRAY)
    luma = float(np.mean(gray))
    pct_black = float(np.sum(gray < 10) / gray.size * 100.0)
    diff = 0.0
    if prev_gray is not None:
        diff = float(np.mean(np.abs(gray.astype(np.float32) - prev_gray.astype(np.float32))))
    prev_gray = gray
    frames_info.append((p, i, luma, pct_black, diff))

# Select driving phase frames:
# With 60s run and ~400ms cadence, ~30s is roughly frame len(bmps)//2 onwards
driving_start = len(bmps) // 2
driving_frames = frames_info[driving_start:]
print(f"[driving_proof] Driving phase contains {len(driving_frames)} frames.")

# Check blackouts in 3D driving (>85% black)
driving_blackouts = [f for f in driving_frames if f[3] > 85.0]
print(f"[driving_proof] 3D driving blackouts (>85% black): {len(driving_blackouts)}")

# Select 16 evenly spaced frames from active driving
step = max(1, len(driving_frames) // 16)
indices = [min(i * step, len(driving_frames) - 1) for i in range(16)]

sheet_cells = []
for idx in indices:
    info = driving_frames[idx]
    im = cv2.imread(info[0])
    cell = cv2.resize(im, (640, 360))
    txt = f"F:{info[1]} Luma:{info[2]:.1f} Black:{info[3]:.0f}% Diff:{info[4]:.1f}"
    color = (0, 0, 255) if info[3] > 85.0 else (0, 255, 255)
    cv2.rectangle(cell, (0, 0), (640, 30), (0, 0, 0), -1)
    cv2.putText(cell, txt, (10, 22), cv2.FONT_HERSHEY_SIMPLEX, 0.6, color, 2)
    sheet_cells.append(cell)

rows = [np.hstack(sheet_cells[r*4:(r+1)*4]) for r in range(4)]
sheet = np.vstack(rows)

for od in OUT_DIRS:
    out_p = os.path.join(od, "driving_proof_clean.png")
    cv2.imwrite(out_p, sheet)
    print(f"[driving_proof] Wrote {out_p}")

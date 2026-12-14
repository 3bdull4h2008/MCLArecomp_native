#!/usr/bin/env python3
"""Repro Flicker & Loading Glitch Capture Tool for MCLA PC.

Launches a 55-second capture run with MCLA_BMP_DUMP=1, MCLA_BMP_EVERY_MS=300,
MCLA_TEMP_AUTOENTER and driving inputs, extracts frame-to-frame diffs/lumas,
detects flicker/swapping anomalies, and generates labeled contact sheets.
"""

import os
import sys
import glob
import time
import shutil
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

print(f"[repro_capture] Cleaned {len(old_bmps)} stale BMPs.")

stop_event = threading.Event()

def send_cmd(word):
    try:
        with open(CMD_FILE, "w") as f:
            f.write(word)
        print(f"[repro_capture] Sent cmd '{word}' at {time.strftime('%H:%M:%S')}")
    except Exception as e:
        print(f"[repro_capture] Cmd error: {e}")

def input_worker():
    start = time.time()
    plan = [
        (16, "A"),
        (18, "START"),
        (20, "A"),
        (24, "A"),
        (28, "W"),
        (33, "A"),
        (38, "D"),
        (43, "W"),
        (48, "S"),
    ]
    idx = 0
    while not stop_event.is_set():
        now = time.time() - start
        if idx < len(plan) and now >= plan[idx][0]:
            t_s, c = plan[idx]
            send_cmd(c)
            idx += 1
        time.sleep(0.3)

t_thread = threading.Thread(target=input_worker, daemon=True)
t_thread.start()

# 2. Run soak_run for 55s
cmdline = [
    sys.executable,
    os.path.join(ROOT, "tools", "soak_run.py"),
    "--tag", "repro_flicker",
    "--secs", "55",
    "--scale", "1",
    "--log-level", "2",
    "--env", "MCLA_BMP_DUMP=1",
    "--env", "MCLA_BMP_EVERY_MS=300",
    "--env", "MCLA_BMP_MAX=250",
    "--env", "MCLA_TEMP_CMDFILE=cmd.txt",
    "--env", "MCLA_TEMP_AUTOENTER=14,16,18,20,24",
    "--env", "MCLA_TEMP_HOLD_RT=22",
    "--env", "MCLA_PERF_FRAMES=1",
    "--env", "MCLA_PERF_STAGES=1",
]

print(f"[repro_capture] Launching: {' '.join(cmdline)}")
res = subprocess.run(cmdline)
stop_event.set()
t_thread.join(timeout=2.0)
print(f"[repro_capture] soak_run exited with code {res.returncode}")

# 3. Gather dumped BMPs
bmps = sorted(glob.glob(os.path.join(BUILD, "d3d12_frame_*.bmp")))
print(f"[repro_capture] Captured {len(bmps)} frames total.")

if not bmps:
    print("[repro_capture] ERROR: No BMPs dumped!")
    sys.exit(1)

# Analyze frames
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

diffs = [f[4] for f in frames_info]
lumas = [f[2] for f in frames_info]
blacks = [f[3] for f in frames_info]

print(f"[repro_capture] Luma: min={min(lumas):.1f}, avg={np.mean(lumas):.1f}, max={max(lumas):.1f}")
print(f"[repro_capture] Frame diffs: avg={np.mean(diffs):.2f}, max={max(diffs):.2f}")

# Detect flicker: alternating diffs or rapid jump back and forth
flicker_events = []
for i in range(1, len(frames_info) - 1):
    d_cur = frames_info[i][4]
    d_next = frames_info[i+1][4]
    # If consecutive frames have high diff followed by return to similar state
    if d_cur > 15.0 and d_next > 15.0:
        flicker_events.append((i, frames_info[i], frames_info[i+1]))

print(f"[repro_capture] High-diff alternation (potential flicker/swap) events: {len(flicker_events)}")
for fe in flicker_events[:10]:
    print(f"  Frame {fe[0]}: diff={fe[1][4]:.1f}, luma={fe[1][2]:.1f} -> next diff={fe[2][4]:.1f}, luma={fe[2][2]:.1f}")

# 4. Sheet 1: Overview from boot -> loading -> 3D transition (25 frames, 5x5)
step1 = max(1, len(bmps) // 25)
s1_indices = [min(i * step1, len(bmps) - 1) for i in range(25)]

s1_cells = []
for idx in s1_indices:
    info = frames_info[idx]
    im = cv2.imread(info[0])
    cell = cv2.resize(im, (384, 216))
    txt = f"F:{info[1]} L:{info[2]:.0f} B:{info[3]:.0f}% D:{info[4]:.1f}"
    color = (0, 0, 255) if info[4] > 15.0 or info[3] > 80 else (0, 255, 255)
    cv2.rectangle(cell, (0, 0), (384, 24), (0, 0, 0), -1)
    cv2.putText(cell, txt, (5, 17), cv2.FONT_HERSHEY_SIMPLEX, 0.45, color, 1)
    s1_cells.append(cell)

rows1 = [np.hstack(s1_cells[r*5:(r+1)*5]) for r in range(5)]
sheet1 = np.vstack(rows1)

for od in OUT_DIRS:
    cv2.imwrite(os.path.join(od, "repro_flicker_sheet.png"), sheet1)
print(f"[repro_capture] Wrote repro_flicker_sheet.png")

# 5. Sheet 2: 3D Driving section (last 25 frames or frames where car is moving)
# Typically later half of the capture (e.g. from 50% to 100%)
later_half = frames_info[len(frames_info)//2 :]
step2 = max(1, len(later_half) // 25)
s2_indices = [min(i * step2, len(later_half) - 1) for i in range(25)]

s2_cells = []
for idx in s2_indices:
    info = later_half[idx]
    im = cv2.imread(info[0])
    cell = cv2.resize(im, (384, 216))
    txt = f"F:{info[1]} L:{info[2]:.0f} B:{info[3]:.0f}% D:{info[4]:.1f}"
    color = (0, 0, 255) if info[4] > 15.0 or info[3] > 80 else (0, 255, 255)
    cv2.rectangle(cell, (0, 0), (384, 24), (0, 0, 0), -1)
    cv2.putText(cell, txt, (5, 17), cv2.FONT_HERSHEY_SIMPLEX, 0.45, color, 1)
    s2_cells.append(cell)

rows2 = [np.hstack(s2_cells[r*5:(r+1)*5]) for r in range(5)]
sheet2 = np.vstack(rows2)

for od in OUT_DIRS:
    cv2.imwrite(os.path.join(od, "repro_flicker_sheet_2.png"), sheet2)
print(f"[repro_capture] Wrote repro_flicker_sheet_2.png")

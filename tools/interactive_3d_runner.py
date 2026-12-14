#!/usr/bin/env python3
"""Interactive 3D driving and map zoom runner.

Launches soak_run.py with MCLA_LOG_LEVEL=2, MCLA_BMP_DUMP=1, MCLA_TEMP_CMDFILE=cmd.txt,
sends interactive controller inputs (BACK for map zoom, steering, etc.) while monitoring
frames, and generates 3d_bugs_sheet.png with detailed visual analysis.
"""

import os
import sys
import glob
import time
import shutil
import threading
import subprocess
import numpy as np
from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
CMD_FILE = os.path.join(BUILD, "cmd.txt")
AUDIT_DIR = os.path.join(BUILD, "emuaudit")
SHOTS_DIR = os.path.join(AUDIT_DIR, "shots_3d_bugs")

os.makedirs(AUDIT_DIR, exist_ok=True)
os.makedirs(SHOTS_DIR, exist_ok=True)

# 1. Clean stale frames and cmd.txt
for f in glob.glob(os.path.join(BUILD, "d3d12_frame_*.bmp")):
    try: os.remove(f)
    except Exception: pass
if os.path.exists(CMD_FILE):
    try: os.remove(CMD_FILE)
    except Exception: pass

print("[interactive_3d] Cleaned stale BMPs and cmd.txt")

stop_event = threading.Event()

def send_cmd(word):
    try:
        with open(CMD_FILE, "w") as f:
            f.write(word)
        print(f"[interactive_3d] Sent command: '{word}' at {time.strftime('%H:%M:%S')}")
    except Exception as e:
        print(f"[interactive_3d] Error writing cmd '{word}': {e}")

def controller_worker():
    start_time = time.time()
    plan = [
        (32, "BACK"),   # Open map / zoom out
        (36, "UP"),     # Zoom in on map
        (40, "DOWN"),   # Zoom out on map
        (44, "BACK"),   # Return to 3D driving
        (49, "LEFT"),   # Steer left
        (53, "RIGHT"),  # Steer right
        (58, "BACK"),   # Open map again
        (62, "A"),      # Select / zoom on player
        (67, "BACK"),   # Return to 3D driving
    ]
    plan_idx = 0
    while not stop_event.is_set():
        elapsed = time.time() - start_time
        if plan_idx < len(plan) and elapsed >= plan[plan_idx][0]:
            t_sched, cmd = plan[plan_idx]
            send_cmd(cmd)
            plan_idx += 1
        time.sleep(0.5)

controller_thread = threading.Thread(target=controller_worker, daemon=True)
controller_thread.start()

# 2. Launch soak_run.py for 75 seconds
cmdline = [
    sys.executable,
    os.path.join(ROOT, "tools", "soak_run.py"),
    "--tag", "3d_bugs",
    "--secs", "75",
    "--scale", "1",
    "--log-level", "2",
    "--env", "MCLA_BMP_DUMP=1",
    "--env", "MCLA_BMP_EVERY_MS=250",
    "--env", "MCLA_BMP_MAX=200",
    "--env", "MCLA_TEMP_CMDFILE=cmd.txt",
    "--env", "MCLA_VSYNC=0",
    "--env", "MCLA_FPS_CAP=120",
    "--env", "MCLA_TEMP_AUTOENTER=14,16,18,20,24",
    "--env", "MCLA_TEMP_HOLD_RT=22",
]

print(f"[interactive_3d] Running soak_run: {' '.join(cmdline)}")
res = subprocess.run(cmdline)
stop_event.set()
controller_thread.join(timeout=2.0)

print(f"[interactive_3d] soak_run exited with code {res.returncode}")

# 3. Collect dumped frames
bmps = sorted(glob.glob(os.path.join(BUILD, "d3d12_frame_*.bmp")))
print(f"[interactive_3d] Dumped {len(bmps)} frames total")

for b in bmps:
    shutil.copy2(b, os.path.join(SHOTS_DIR, os.path.basename(b)))

# 4. Sample 1 frame per second (cadence is ~250ms, so every 4th frame, plus any map frames)
sampled = []
if bmps:
    step = 4
    for i in range(0, len(bmps), step):
        sampled.append(bmps[i])
    if bmps[-1] not in sampled:
        sampled.append(bmps[-1])

print(f"[interactive_3d] Sampled {len(sampled)} 1-fps frames for contact sheet")

if sampled:
    cols = 10
    rows = (len(sampled) + cols - 1) // cols
    w, h = 192, 108
    sheet = Image.new("RGB", (cols * w, rows * h), (15, 15, 15))
    for idx, b in enumerate(sampled):
        try:
            im = Image.open(b)
            im_resized = im.resize((w, h), Image.Resampling.LANCZOS)
            r = idx // cols
            c = idx % cols
            sheet.paste(im_resized, (c * w, r * h))
        except Exception as e:
            print(f"Error pasting {b}: {e}")
    
    sheet_paths = [os.path.join(AUDIT_DIR, "3d_bugs_sheet.png")] + [
        os.path.join(d, "3d_bugs_sheet.png")
        for d in os.environ.get("MCLA_PROOF_DIRS", "").split(os.pathsep)
        if d
    ]
    for sp in sheet_paths:
        try:
            os.makedirs(os.path.dirname(sp), exist_ok=True)
            sheet.save(sp)
            print(f"[interactive_3d] Saved sheet to {sp}")
        except Exception as e:
            print(f"Failed to save sheet to {sp}: {e}")

# 5. Quantitative analysis for visual bugs
print("\n=== QUANTITATIVE VISUAL ANOMALY ANALYSIS ===")
white_flashes = []
black_areas = []
prev_arr = None
jitter_scores = []

for idx, b in enumerate(bmps):
    arr = np.array(Image.open(b))
    h, w, c = arr.shape
    # White flash: large area > 240
    white_ratio = (arr > 240).all(axis=2).mean()
    if white_ratio > 0.15:
        white_flashes.append((idx, os.path.basename(b), white_ratio))
    
    # Check for completely black tiles/quads in 3D (frames > 30)
    if idx >= 30:
        center = arr[h//4:3*h//4, w//4:3*w//4]
        black_ratio = (center < 2).all(axis=2).mean()
        if black_ratio > 0.40:
            black_areas.append((idx, os.path.basename(b), black_ratio))
            
    # Motion / Jitter
    if prev_arr is not None:
        diff = np.abs(arr.astype(int) - prev_arr.astype(int)).mean()
        jitter_scores.append((idx, diff))
    prev_arr = arr

print(f"White texture flash events (>15% pure white): {len(white_flashes)}")
for idx, fn, r in white_flashes[:5]:
    print(f"  Frame {idx:03d} ({fn}): {r*100:.1f}% white pixels")

print(f"Black region events in 3D/Map (>40% center black): {len(black_areas)}")
for idx, fn, r in black_areas[:5]:
    print(f"  Frame {idx:03d} ({fn}): {r*100:.1f}% black center pixels")

if jitter_scores:
    diffs = [s[1] for s in jitter_scores]
    print(f"Frame-to-frame diff: mean={np.mean(diffs):.2f}, p90={np.percentile(diffs, 90):.2f}, max={np.max(diffs):.2f}")

print("\n[interactive_3d] Interactive 3D test script finished.")

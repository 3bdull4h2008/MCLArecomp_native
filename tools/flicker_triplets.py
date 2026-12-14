#!/usr/bin/env python3
"""Find short brightness pulses in adjacent native presents."""

import argparse
from collections import deque
import json
from pathlib import Path
import re

import numpy as np
from PIL import Image


def capture_rows(directory):
    pattern = re.compile(r"bmp=(\d+),present=(\d+),ms=(\d+)")
    seen = set()
    for line in (directory / "bmp_sidecar.csv").read_text(encoding="ascii").splitlines():
        match = pattern.fullmatch(line.strip())
        if not match:
            continue
        bmp, present, time_ms = map(int, match.groups())
        path = directory / f"d3d12_frame_{bmp:04d}.bmp"
        if path.is_file() and present not in seen:
            seen.add(present)
            yield present, time_ms, path


def pulse_mask(before, middle, after, polarity):
    ends_match = np.max(np.abs(before - after), axis=2) <= 12
    if polarity == "bright":
        change = middle - np.maximum(before, after)
        endpoint = np.min(middle, axis=2) >= 200
    else:
        change = np.minimum(before, after) - middle
        endpoint = np.max(middle, axis=2) <= 55
    pulse = ends_match & endpoint & (np.min(change, axis=2) >= 32)
    height, width = pulse.shape
    tile = 16
    pad = ((0, -height % tile), (0, -width % tile))
    tile_shape = ((height + tile - 1) // tile, tile, (width + tile - 1) // tile, tile)
    stationary = np.pad(ends_match, pad, constant_values=True).reshape(tile_shape).sum(axis=(1, 3))
    hits = np.pad(pulse, pad).reshape(tile_shape).sum(axis=(1, 3))
    keep = (stationary >= 250) & (hits >= 16)
    return pulse & np.repeat(np.repeat(keep, tile, axis=0), tile, axis=1)[:height, :width]


def analyze(directory, polarity):
    captured = sorted(capture_rows(directory))
    rows = deque(maxlen=3)
    tested = 0
    candidates = []
    for present, time_ms, path in captured:
        with Image.open(path) as frame:
            pixels = np.asarray(frame.convert("RGB"), dtype=np.int16)
        rows.append((present, time_ms, path.name, pixels))
        if len(rows) != 3 or rows[2][0] - rows[0][0] != 2:
            continue
        if len({row[3].shape for row in rows}) != 1:
            continue
        tested += 1
        mask = pulse_mask(*(row[3] for row in rows), polarity)
        ys, xs = np.nonzero(mask)
        if xs.size == 0:
            continue
        candidates.append({
            "present": rows[1][0],
            "capture_ms": rows[1][1],
            "frames": [row[2] for row in rows],
            "pixels": int(xs.size),
            "coverage": round(xs.size / mask.size, 6),
            "bounds_xyxy": [int(xs.min()), int(ys.min()), int(xs.max()), int(ys.max())],
        })
    missing = sum(after[0] - before[0] - 1 for before, after in zip(captured, captured[1:]))
    return {"polarity": polarity, "captured_frames": len(captured), "missing_presents": missing,
            "adjacent_triplets": tested, "candidates": candidates}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--polarity", choices=("bright", "dark"), default="bright")
    args = parser.parse_args()
    result = analyze(args.directory, args.polarity)
    print(json.dumps(result, indent=2))
    return 0 if result["adjacent_triplets"] else 2


if __name__ == "__main__":
    raise SystemExit(main())

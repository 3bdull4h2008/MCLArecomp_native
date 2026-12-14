#!/usr/bin/env python3
"""Rank candidate one-capture flashes while keeping only three frames resident."""

import argparse
import csv
from pathlib import Path

import cv2
import numpy as np


def read_frame(path: Path):
    image = cv2.imread(str(path))
    return image.astype(np.int16) if image is not None else None


def changes(previous, current, following):
    delta = current - previous
    spike = (np.abs(delta).max(axis=2) > 40) & (
        np.abs(following - previous).max(axis=2) < 12
    )
    brightness_change = delta.sum(axis=2)
    return spike, delta, int((spike & (brightness_change > 120)).sum()), int(
        (spike & (brightness_change < -120)).sum()
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("frames_dir", type=Path)
    parser.add_argument("out_dir", type=Path)
    parser.add_argument("--start", type=int, default=0, help="first included capture number")
    parser.add_argument("--stop", type=int, help="last included capture number")
    args = parser.parse_args()

    frames = {}
    for path in args.frames_dir.glob("d3d12_frame_*.bmp"):
        suffix = path.stem.removeprefix("d3d12_frame_")
        if suffix.isdecimal():
            number = int(suffix)
            if number >= args.start and (args.stop is None or number <= args.stop):
                frames[number] = path

    rank = []
    window = []
    for number, path in sorted(frames.items()):
        image = read_frame(path)
        if image is None or (
            window and (number != window[-1][0] + 1 or image.shape != window[-1][1].shape)
        ):
            window.clear()
        if image is None:
            continue
        window.append((number, image))
        if len(window) < 3:
            continue
        (__, previous), (center, current), (_, following) = window
        spike, _, brightened, darkened = changes(previous, current, following)
        rank.append((int(spike.sum()), center, brightened, darkened))
        window.pop(0)

    if not rank:
        parser.exit(2, "need three consecutive, readable captures of the same size\n")
    rank.sort(reverse=True)
    args.out_dir.mkdir(parents=True, exist_ok=True)
    with (args.out_dir / "flash_candidates.csv").open("w", newline="", encoding="utf-8") as output:
        writer = csv.writer(output)
        writer.writerow(("changed_pixels", "capture", "brightened_pixels", "darkened_pixels"))
        writer.writerows(rank)

    for pixels, center, _, _ in rank[:6]:
        if not pixels:
            break
        previous, current, following = (read_frame(frames[i]) for i in range(center - 1, center + 2))
        spike, delta, _, _ = changes(previous, current, following)
        mask = cv2.cvtColor(spike.astype(np.uint8) * 255, cv2.COLOR_GRAY2BGR)
        row = np.hstack((previous, current, following)).astype(np.uint8)
        difference = (np.abs(delta) * 3).clip(0, 255).astype(np.uint8)
        row2 = np.hstack((mask, difference, np.zeros_like(mask)))
        cv2.imwrite(str(args.out_dir / f"spike_{center:04d}.png"), cv2.resize(np.vstack((row, row2)), (1920, 720)))

    print(f"frames {len(frames)} triplets {len(rank)}; top spikes (pixels, capture): {[(n, i) for n, i, _, _ in rank[:15]]}")
    print(f"frames with >2000 spike px: {sum(n > 2000 for n, _, _, _ in rank)}")


if __name__ == "__main__":
    main()

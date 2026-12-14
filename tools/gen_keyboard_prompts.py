#!/usr/bin/env python3
"""Generate MCLA-styled PC keyboard prompt keycaps from build/cache/mcla.toml."""

import argparse
import os
import re
from PIL import Image, ImageDraw, ImageFont

DEFAULT_TOML = "build/cache/mcla.toml"
DEFAULT_OUT_DIR = "build/game_data/mods/keyboard_prompts/keycaps"

KEY_LABELS = {
    "return": "ENTER",
    "escape": "ESC",
    "space": "SPACE",
    "tab": "TAB",
    "back": "BKSP",
    "lshift": "SHIFT",
    "rshift": "SHIFT",
    "lctrl": "CTRL",
    "rctrl": "CTRL",
    "up": "UP",
    "down": "DN",
    "left": "LT",
    "right": "RT",
}

PROMPT_SPECS = [
    ("a", ("mcla_key_a",), "Return", (68, 246, 246, 255)),
    ("b", ("mcla_key_b",), "Escape", (232, 222, 42, 255)),
    ("x", ("mcla_key_x",), "C", (68, 246, 246, 255)),
    ("y", ("mcla_key_y",), "V", (232, 222, 42, 255)),
    ("lb", ("mcla_key_lb", "mcla_key_left_shoulder"), "Q", (68, 246, 246, 255)),
    ("rb", ("mcla_key_rb", "mcla_key_right_shoulder"), "E", (68, 246, 246, 255)),
    ("lt", ("mcla_key_lt",), "S", (232, 222, 42, 255)),
    ("rt", ("mcla_key_rt",), "W", (68, 246, 246, 255)),
    ("throttle", ("mcla_key_throttle",), "W", (68, 246, 246, 255)),
    ("brake", ("mcla_key_brake",), "S", (232, 222, 42, 255)),
    ("start", ("mcla_key_start",), "Tab", (232, 222, 42, 255)),
    ("back", ("mcla_key_back",), "B", (200, 210, 220, 255)),
]


def parse_toml_kv(path: str) -> dict:
    kv = {}
    if not os.path.exists(path):
        return kv
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            s = line.strip()
            if not s or s.startswith("#") or s.startswith("[") or "=" not in s:
                continue
            k, v = s.split("=", 1)
            k = k.strip()
            v = v.split("#", 1)[0].strip().strip('"').strip("'")
            kv[k] = v
    return kv


def format_label(raw: str) -> str:
    s = raw.strip()
    low = s.lower()
    if low in KEY_LABELS:
        return KEY_LABELS[low]
    return s.upper()[:5]


def load_font(size: int):
    for candidate in (
        r"C:\Windows\Fonts\bahnschrift.ttf",
        r"C:\Windows\Fonts\arialbd.ttf",
        r"C:\Windows\Fonts\segoeui.ttf",
    ):
        if os.path.exists(candidate):
            try:
                return ImageFont.truetype(candidate, size)
            except Exception:
                pass
    return ImageFont.load_default()


def render_keycap(label: str, accent: tuple, size: int = 64) -> Image.Image:
    img = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    draw = ImageDraw.Draw(img)

    pad = 4
    r = 10
    draw.rounded_rectangle(
        [pad, pad + 2, size - pad, size - pad + 2],
        radius=r,
        fill=(10, 12, 16, 235),
    )
    draw.rounded_rectangle(
        [pad, pad, size - pad, size - pad - 2],
        radius=r,
        fill=(24, 28, 36, 245),
        outline=accent,
        width=2,
    )
    draw.rounded_rectangle(
        [pad + 3, pad + 3, size - pad - 3, size - pad - 6],
        radius=max(4, r - 3),
        fill=(34, 40, 50, 255),
        outline=(90, 100, 115, 160),
        width=1,
    )

    font_size = 24 if len(label) <= 2 else (17 if len(label) <= 4 else 14)
    font = load_font(font_size)
    bbox = draw.textbbox((0, 0), label, font=font)
    tw = bbox[2] - bbox[0]
    th = bbox[3] - bbox[1]
    tx = (size - tw) // 2 - bbox[0]
    ty = (size - th - 4) // 2 - bbox[1]
    draw.text((tx + 1, ty + 1), label, font=font, fill=(0, 0, 0, 220))
    draw.text((tx, ty), label, font=font, fill=(245, 248, 255, 255))
    return img


def patch_atlas(atlas_path: str, out_path: str, keycaps: dict):
    atlas = Image.open(atlas_path).convert("RGBA")
    aw, ah = atlas.size
    slot_w = min(64, aw // 4)
    slot_h = min(64, ah // 4)
    order = ["a", "b", "x", "y", "lb", "rb", "lt", "rt"]
    for idx, name in enumerate(order):
        if name not in keycaps:
            continue
        cap = keycaps[name].resize((slot_w, slot_h), Image.Resampling.LANCZOS)
        x = (idx % 4) * slot_w
        y = (idx // 4) * slot_h
        atlas.paste(cap, (x, y), cap)
    os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)
    atlas.save(out_path)
    print(f"Patched atlas -> {out_path} ({aw}x{ah})")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--toml", default=DEFAULT_TOML)
    ap.add_argument("--out-dir", default=DEFAULT_OUT_DIR)
    ap.add_argument("--patch-atlas", default="")
    ap.add_argument("--out", default="")
    args = ap.parse_args()

    kv = parse_toml_kv(args.toml)
    os.makedirs(args.out_dir, exist_ok=True)
    rendered = {}
    generated = []

    for slot_name, keys, fallback, accent in PROMPT_SPECS:
        raw = fallback
        for k in keys:
            if k in kv and kv[k]:
                raw = kv[k]
                break
        label = format_label(raw)
        img = render_keycap(label, accent, 64)
        rendered[slot_name] = img
        png_path = os.path.join(args.out_dir, f"key_{slot_name}.png")
        bmp_path = os.path.join(args.out_dir, f"key_{slot_name}.bmp")
        img.save(png_path)
        img.save(bmp_path)
        generated.append((slot_name, label, png_path, bmp_path))

    if args.patch_atlas:
        out_path = args.out or os.path.join(os.path.dirname(args.out_dir), "textures", "patched_atlas.bmp")
        patch_atlas(args.patch_atlas, out_path, rendered)

    print(f"Generated {len(generated)} keycap pairs in {args.out_dir}:")
    for slot_name, label, png_p, bmp_p in generated:
        print(f"  {slot_name}: [{label}] -> {png_p}, {bmp_p}")


if __name__ == "__main__":
    main()

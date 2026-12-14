#!/usr/bin/env python3
"""Offline validator for a .mclalivery layer package (v1).

A package is a folder with layers.json and the referenced PNGs:

    {
      "version": 1,
      "canvas": {"width": 512, "height": 512},
      "layers": [
        {"file": "base.png", "x": 0, "y": 0, "scale": 1.0,
         "rotation": 0.0, "opacity": 1.0, "blend": "normal",
         "color": "#FFFFFF"}
      ]
    }

It never writes to the package, the game, or a save. It answers one
question: can the runtime apply this stack without guessing?

Exit codes: 0 valid, 1 invalid, 2 usage or unreadable package.
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import struct
import sys

MAX_LAYERS = 224
CANVAS = (512, 512)
BLENDS = {"normal", "multiply", "screen", "add", "max"}
PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"


def png_size(path: str):
    with open(path, "rb") as fh:
        head = fh.read(24)
    if len(head) < 24 or head[:8] != PNG_SIGNATURE:
        return None
    if head[12:16] != b"IHDR":
        return None
    width, height = struct.unpack(">II", head[16:24])
    return int(width), int(height)


def finite_number(value) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool) and (
        value == value and value not in (float("inf"), float("-inf"))
    )


def validate_package(root: str):
    errors = []
    warnings = []
    package = Path(root).resolve()
    spec_path = package / "layers.json"
    if not spec_path.is_file():
        return ["missing layers.json"], warnings
    try:
        if not spec_path.resolve().is_relative_to(package):
            return ["layers.json must stay inside the package"], warnings
        with spec_path.open(encoding="utf-8") as fh:
            spec = json.load(fh)
    except (OSError, UnicodeError, ValueError) as exc:
        return ["layers.json: %s" % exc], warnings

    if not isinstance(spec, dict):
        return ["layers.json: top level must be an object"], warnings
    if spec.get("version") != 1:
        errors.append("version must be 1 (got %r)" % spec.get("version"))

    canvas = spec.get("canvas")
    if not isinstance(canvas, dict):
        errors.append("canvas must be an object")
    else:
        width = canvas.get("width")
        height = canvas.get("height")
        if (width, height) != CANVAS:
            errors.append("canvas must be %dx%d (got %r x %r)"
                          % (CANVAS[0], CANVAS[1], width, height))

    layers = spec.get("layers")
    if not isinstance(layers, list):
        errors.append("layers must be a list")
        return errors, warnings
    if not layers:
        errors.append("layers is empty")
    if len(layers) > MAX_LAYERS:
        errors.append("layers %d exceeds the measured %d slots"
                      % (len(layers), MAX_LAYERS))

    seen = set()
    for index, layer in enumerate(layers):
        tag = "layers[%d]" % index
        if not isinstance(layer, dict):
            errors.append(tag + ": must be an object")
            continue
        name = layer.get("file")
        if not isinstance(name, str) or not name:
            errors.append(tag + ": file must be a non-empty string")
            continue
        if os.path.isabs(name) or ".." in name.replace("\\", "/").split("/"):
            errors.append(tag + ": file must stay inside the package: %r" % name)
            continue
        if not name.lower().endswith(".png"):
            errors.append(tag + ": only .png layers are accepted: %r" % name)
            continue
        if name in seen:
            warnings.append(tag + ": duplicate file reference " + name)
        seen.add(name)
        try:
            path = (package / name).resolve()
            if not path.is_relative_to(package):
                errors.append(tag + ": file must stay inside the package: %r" % name)
                continue
            size = png_size(path)
        except FileNotFoundError:
            errors.append(tag + ": missing file " + name)
            continue
        except (OSError, RuntimeError, ValueError) as exc:
            errors.append(tag + ": cannot read %r: %s" % (name, exc))
            continue
        if size is None:
            errors.append(tag + ": not a PNG or missing IHDR: " + name)
            continue
        width, height = size
        if width > CANVAS[0] or height > CANVAS[1]:
            warnings.append("%s: %dx%d is larger than the %dx%d canvas and will be "
                            "downscaled" % (name, width, height, CANVAS[0], CANVAS[1]))

        for field in ("x", "y"):
            if not finite_number(layer.get(field, 0)):
                errors.append(tag + ": %s must be finite" % field)
        for field in ("scale", "rotation", "opacity"):
            if field in layer and not finite_number(layer[field]):
                errors.append(tag + ": %s must be finite" % field)
        scale = layer.get("scale", 1.0)
        if finite_number(scale) and not (0.01 <= scale <= 8.0):
            errors.append(tag + ": scale outside 0.01..8.0")
        rotation = layer.get("rotation", 0.0)
        if finite_number(rotation) and not (-360.0 <= rotation <= 360.0):
            errors.append(tag + ": rotation outside -360..360")
        opacity = layer.get("opacity", 1.0)
        if finite_number(opacity) and not (0.0 <= opacity <= 1.0):
            errors.append(tag + ": opacity outside 0..1")
        blend = layer.get("blend", "normal")
        if not isinstance(blend, str) or blend not in BLENDS:
            errors.append(tag + ": blend %r not in %s"
                          % (blend, ",".join(sorted(BLENDS))))
        color = layer.get("color", "#FFFFFF")
        if not (isinstance(color, str) and len(color) == 7 and color[0] == "#"
                and all(c in "0123456789abcdefABCDEF" for c in color[1:])):
            errors.append(tag + ": color must be #RRGGBB")

    return errors, warnings


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package", help="folder holding layers.json")
    parser.add_argument("--quiet", action="store_true")
    args = parser.parse_args(argv)

    if not os.path.isdir(args.package):
        print("error: not a directory: %s" % args.package)
        return 2
    errors, warnings = validate_package(args.package)
    if not args.quiet:
        print("livery: %s" % os.path.abspath(args.package))
        for warning in warnings:
            print("  warn " + warning)
        for error in errors:
            print("  error " + error)
        print("result: %s (%d error(s), %d warning(s))"
              % ("VALID" if not errors else "INVALID", len(errors), len(warnings)))
    return 0 if not errors else 1


if __name__ == "__main__":
    sys.exit(main())

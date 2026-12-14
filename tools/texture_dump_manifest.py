#!/usr/bin/env python3
"""Texture dump manifest and diff (offline, standard library only).

Works on the directory written by MCLA_DUMP_TEXTURES=1:
    build/cache/texture_dump/<16 hex content hash>_<8 hex guest addr>_<W>x<H>.bmp|.png

Commands:
    scan   --dir DIR [--out manifest.json] [--pretty] [--strict]
    verify --dir DIR [--strict]
    diff   A.json B.json [--json] [--fail-on-diff]

Exit codes: 0 ok / no differences, 1 differences with --fail-on-diff,
2 usage or input error, 3 unmatched names with --strict (or duplicates).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import sys

NAME = re.compile(
    r"^(?P<content>[0-9a-f]{16})_(?P<addr>[0-9a-f]{8})_"
    r"(?P<w>[0-9]{1,5})x(?P<h>[0-9]{1,5})\.(?P<ext>bmp|png)$",
    re.IGNORECASE,
)

SCHEMA = 1


def sha256_file(path: str, chunk: int = 1 << 20) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as fh:
        while True:
            block = fh.read(chunk)
            if not block:
                break
            digest.update(block)
    return digest.hexdigest()


def parse_name(filename: str):
    match = NAME.match(filename)
    if not match:
        return None
    return {
        "content": match.group("content").lower(),
        "addr": match.group("addr").lower(),
        "width": int(match.group("w")),
        "height": int(match.group("h")),
        "ext": match.group("ext").lower(),
        "key": match.group("content").lower() + "_" + match.group("addr").lower(),
    }


def scan_dir(root: str, strict: bool = False):
    if not os.path.isdir(root):
        raise SystemExit("scan: not a directory: %s" % root)
    entries = []
    ignored = []
    for name in sorted(os.listdir(root)):
        path = os.path.join(root, name)
        if not os.path.isfile(path):
            continue
        parsed = parse_name(name)
        if parsed is None:
            ignored.append(name)
            continue
        stat = os.stat(path)
        entries.append(
            {
                "key": parsed["key"],
                "name": name,
                "content_hash": parsed["content"],
                "guest_addr": parsed["addr"],
                "width": parsed["width"],
                "height": parsed["height"],
                "format": parsed["ext"],
                "bytes": stat.st_size,
                "sha256": sha256_file(path),
            }
        )
    entries.sort(key=lambda e: e["key"])
    document = {
        "schema": SCHEMA,
        "dir": os.path.abspath(root),
        "count": len(entries),
        "ignored": ignored,
        "entries": entries,
    }
    return document


def load_manifest(path: str):
    with open(path, "r", encoding="utf-8") as fh:
        document = json.load(fh)
    if document.get("schema") != SCHEMA:
        raise SystemExit("manifest schema %r is not %d" % (document.get("schema"), SCHEMA))
    if not isinstance(document.get("entries"), list):
        raise SystemExit("manifest has no entries list")
    return document


def index(document):
    entries = {}
    for entry in document["entries"]:
        key = entry["key"]
        if key in entries:
            raise SystemExit("manifest contains duplicate key " + key)
        entries[key] = entry
    return entries


def diff_documents(a, b):
    ia = index(a)
    ib = index(b)
    added = sorted(k for k in ib if k not in ia)
    removed = sorted(k for k in ia if k not in ib)
    changed = []
    for key in sorted(k for k in ia if k in ib):
        ea = ia[key]
        eb = ib[key]
        fields = []
        if ea.get("sha256") != eb.get("sha256"):
            fields.append("sha256")
        if ea.get("bytes") != eb.get("bytes"):
            fields.append("bytes")
        if (ea.get("width"), ea.get("height")) != (eb.get("width"), eb.get("height")):
            fields.append("size")
        if ea.get("format") != eb.get("format"):
            fields.append("format")
        if fields:
            changed.append({"key": key, "fields": fields, "a": ea.get("name"),
                            "b": eb.get("name")})
    return {"added": added, "removed": removed, "changed": changed}


def cmd_scan(args):
    document = scan_dir(args.dir, args.strict)
    text = json.dumps(document, indent=2 if args.pretty else None,
                      sort_keys=True) + "\n"
    if args.out:
        with open(args.out, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(text)
        print("scan: %d entries, %d ignored -> %s"
              % (document["count"], len(document["ignored"]), args.out))
    else:
        sys.stdout.write(text)
    return 3 if (args.strict and document["ignored"]) else 0


def cmd_verify(args):
    document = scan_dir(args.dir, args.strict)
    problems = []
    keys = set()
    for entry in document["entries"]:
        if entry["key"] in keys:
            problems.append("duplicate key " + entry["key"])
        keys.add(entry["key"])
        if entry["width"] <= 0 or entry["height"] <= 0:
            problems.append("bad dimensions in " + entry["name"])
        if entry["bytes"] <= 0:
            problems.append("empty file " + entry["name"])
    for name in document["ignored"]:
        if args.strict:
            problems.append("unmatched name " + name)
    print("verify: %d entries, %d ignored, %d problem(s)"
          % (document["count"], len(document["ignored"]), len(problems)))
    for problem in problems:
        print("  " + problem)
    return 3 if problems else 0


def cmd_diff(args):
    a = load_manifest(args.a)
    b = load_manifest(args.b)
    result = diff_documents(a, b)
    total = len(result["added"]) + len(result["removed"]) + len(result["changed"])
    if args.json:
        print(json.dumps(result, indent=2, sort_keys=True))
    else:
        print("diff: added=%d removed=%d changed=%d"
              % (len(result["added"]), len(result["removed"]),
                 len(result["changed"])))
        for key in result["added"]:
            print("  + " + key)
        for key in result["removed"]:
            print("  - " + key)
        for item in result["changed"]:
            print("  ~ %s (%s)" % (item["key"], ",".join(item["fields"])))
    if total and args.fail_on_diff:
        return 1
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)

    scan = sub.add_parser("scan")
    scan.add_argument("--dir", required=True)
    scan.add_argument("--out")
    scan.add_argument("--pretty", action="store_true")
    scan.add_argument("--strict", action="store_true")
    scan.set_defaults(func=cmd_scan)

    verify = sub.add_parser("verify")
    verify.add_argument("--dir", required=True)
    verify.add_argument("--strict", action="store_true")
    verify.set_defaults(func=cmd_verify)

    diff = sub.add_parser("diff")
    diff.add_argument("a")
    diff.add_argument("b")
    diff.add_argument("--json", action="store_true")
    diff.add_argument("--fail-on-diff", action="store_true")
    diff.set_defaults(func=cmd_diff)

    args = parser.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Read-only check that a layout satisfies the engine's DXC discovery order.

Mirrors DxcRuntime::Load() in src/renderer/dxc_runtime.cpp:338-422 so a layout
can be checked without starting the game. Exits 0 when the engine would find a
dxcompiler.dll + dxil.dll pair, 3 when it would not, 4 when this mirror has
drifted from the source literal list.

Usage:
  python tools/dxc_layout_check.py --exe build/mcla.exe --cwd build
  python tools/dxc_layout_check.py --exe <stage>/mcla.exe --cwd <stage> --json
  python tools/dxc_layout_check.py --exe build/mcla.exe --cwd build --dxc-dir "C:\\...\\x64"
"""

from __future__ import annotations

import argparse
import json
import os
import re
import struct
import sys
from pathlib import Path

SOURCE = Path("src/renderer/dxc_runtime.cpp")

ANCHORED = (
    "third_party\\dxc\\bin\\x64",
    "build\\third_party\\dxc\\bin\\x64",
    ".research\\XenosRecomp\\thirdparty\\dxc-bin\\bin\\x64",
)

MACHINE_X64 = 0x8664


def pe_machine(path: Path) -> int | None:
    try:
        data = path.read_bytes()[:0x400]
        if data[:2] != b"MZ":
            return None
        offset = struct.unpack_from("<I", data, 0x3C)[0]
        if data[offset:offset + 4] != b"PE\0\0":
            return None
        return struct.unpack_from("<H", data, offset + 4)[0]
    except (OSError, struct.error):
        return None


def candidates(exe: Path, cwd: Path, dxc_dir: str | None) -> list[tuple[str, Path]]:
    rows: list[tuple[str, Path]] = []
    if dxc_dir:
        rows.append(("MCLA_DXC_DIR", Path(dxc_dir)))
    exe_dir = exe.resolve().parent
    rows.append(("exe dir", exe_dir))
    rows.append(("exe dir/dxc", exe_dir / "dxc"))
    parent = exe_dir.parent
    for rel in ANCHORED:
        rows.append(("repo-relative (cwd)", cwd / rel))
        rows.append(("exe-anchored", exe_dir / rel))
        rows.append(("repo-anchored", parent / rel))
    return rows


def check_pair(directory: Path) -> dict:
    compiler = directory / "dxcompiler.dll"
    dxil = directory / "dxil.dll"
    compiler_ok = compiler.is_file()
    dxil_ok = dxil.is_file()
    machine = pe_machine(compiler) if compiler_ok else None
    return {
        "dir": str(directory),
        "dxcompiler": compiler_ok,
        "dxil": dxil_ok,
        "pair": compiler_ok and dxil_ok,
        "dxcompiler_machine": machine,
        "x64": machine == MACHINE_X64 if compiler_ok else None,
    }


def check_source_drift() -> list[str]:
    if not SOURCE.is_file():
        return [f"note: {SOURCE} not present; drift check skipped"]
    text = SOURCE.read_text(encoding="utf-8", errors="replace")
    found = re.findall(r'addAnchored\("((?:[^"\\]|\\.)*)"', text)
    found = [value.replace("\\\\", "\\") for value in found]
    problems = []
    if found != list(ANCHORED):
        problems.append(f"source anchored list {found} != tool list {list(ANCHORED)}")
    for token in ('GetModuleFileNameA', '\\\\dxc', "LoadLibraryExA"):
        if token not in text:
            problems.append(f"source no longer contains {token}")
    return problems


def selftest() -> int:
    import tempfile

    def pe(machine: int) -> bytes:
        header = bytearray(0x100)
        header[:2] = b"MZ"
        struct.pack_into("<I", header, 0x3C, 0x40)
        header[0x40:0x44] = b"PE\0\0"
        struct.pack_into("<H", header, 0x44, machine)
        return bytes(header)

    with tempfile.TemporaryDirectory(prefix="dxc-layout-") as temporary:
        root = Path(temporary)
        exe = root / "mcla.exe"
        exe.write_bytes(pe(MACHINE_X64))
        dlls = root / "dxcompiler.dll"
        dxil = root / "dxil.dll"
        dlls.write_bytes(pe(MACHINE_X64))
        dxil.write_bytes(b"dxil")
        rows = [check_pair(directory) for _, directory in candidates(exe, root, None)]
        found = [row for row in rows if row["pair"]]
        assert len(found) == 1 and found[0]["x64"] is True, rows
        dxil.unlink()
        rows = [check_pair(directory) for _, directory in candidates(exe, root, None)]
        assert not any(row["pair"] for row in rows)
        dlls.write_bytes(pe(0x014C))
        dxil.write_bytes(b"dxil")
        rows = [check_pair(directory) for _, directory in candidates(exe, root, None)]
        found = [row for row in rows if row["pair"]]
        assert len(found) == 1 and found[0]["x64"] is False
        nested = root / "dxc"
        nested.mkdir()
        (nested / "dxcompiler.dll").write_bytes(pe(MACHINE_X64))
        (nested / "dxil.dll").write_bytes(b"dxil")
        dlls.unlink()
        dxil.unlink()
        rows = [check_pair(directory) for _, directory in candidates(exe, root, None)]
        assert any(row["pair"] and row["dir"].endswith("dxc") for row in rows)
    assert not [item for item in check_source_drift() if not item.startswith("note:")]
    print("SELFTEST OK")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--exe", default="build/mcla.exe", help="mcla.exe path")
    parser.add_argument("--cwd", default=None, help="process CWD the engine is launched with")
    parser.add_argument("--dxc-dir", default=os.environ.get("MCLA_DXC_DIR"),
                        help="emulate MCLA_DXC_DIR")
    parser.add_argument("--json", action="store_true", help="machine-readable output")
    parser.add_argument("--selftest", action="store_true", help="run synthetic layout checks and exit")
    args = parser.parse_args(argv)
    if args.selftest:
        return selftest()

    exe = Path(args.exe)
    if not exe.is_file():
        print(f"ERROR: exe not found: {exe}", file=sys.stderr)
        return 2
    cwd = Path(args.cwd).resolve() if args.cwd else exe.resolve().parent
    source_problems = check_source_drift()
    drift = [item for item in source_problems if not item.startswith("note:")]
    notes = [item for item in source_problems if item.startswith("note:")]

    rows = [check_pair(directory) | {"origin": origin} for origin, directory in candidates(exe, cwd, args.dxc_dir)]
    first = next((row for row in rows if row["pair"]), None)
    result = {
        "exe": str(exe.resolve()),
        "cwd": str(cwd.resolve()),
        "candidates": rows,
        "found": first is not None,
        "found_via": first["origin"] if first else None,
        "found_dir": first["dir"] if first else None,
        "source_drift": drift,
        "notes": notes,
    }
    if args.json:
        print(json.dumps(result, indent=2))
    else:
        print(f"exe={result['exe']}")
        print(f"cwd={result['cwd']}")
        print(f"{'#':>2}  {'origin':<22} {'pair':<5} {'x64':<5} dir")
        for index, row in enumerate(rows, 1):
            print(f"{index:>2}  {row['origin']:<22} {'yes' if row['pair'] else 'no':<5} "
                  f"{'yes' if row['x64'] else ('no' if row['x64'] is not None else '-'):<5} {row['dir']}")
        if first:
            print(f"RESULT: the engine would use {first['dir']} ({first['origin']})")
        else:
            print("RESULT: no dxcompiler.dll + dxil.dll pair found; the engine refuses new PSO keys")
        for note in notes:
            print(note)
        for problem in drift:
            print(f"DRIFT: {problem}")

    if drift:
        return 4
    return 0 if first else 3


if __name__ == "__main__":
    raise SystemExit(main())

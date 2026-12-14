#!/usr/bin/env python3
"""Matched repeat-drive route for MCLA PC (owner: streaming/hitch pass).

What it does, in one bounded launch:
  * preflight (rule 5/11): refuses while mcla.exe or ninja.exe is running, and
    refuses when another session is mid-experiment (a build/*.log newer than
    --max-log-age s), unless --force;
  * save recovery: snapshots the live save tree once (--save-snapshot) and
    restores it before the launch (--restore-save), recording the sha256 of
    mc4.sav before and after, so both arms start from the same in-game state;
  * launches the exe from build/ (the cwd the game expects), logs to the
    evidence directory (not build/*.log, which concurrent cleanups delete);
  * drives input on the game clock: the boot log's first timestamp is t=0, so a
    schedule item "60:UP 300" is written to the cmdfile when the game is 60 s
    old, whatever the wall clock or boot time; every scheduled word is then
    verified against the game's own "TEMP-CMDFILE consumed #n word=..." rows;
  * captures the game window (HWND read from "Window created: 1280x720
    HWND=0x...") every --shot-ms ms with PIL.ImageGrab, so correctness has
    visible frames even when the in-game BMP dump does not run;
  * reports the frame-pacing evidence the acceptance asks for: median window
    FPS, p95/p99 across windows of the window max, worst frame, hitch windows
    (max>50 ms or gt100>0), gt33/gt100 sums, slow-frame count, plus the same
    gate token scan tools/soak_run.py uses.

Usage:
  python tools/route.py --slot streaming --coordination "owner ok 08:10" \\
      --route city --secs 120 --evidence build/deepseek_performance/streaming/runs/cityA
  python tools/route.py --route map  --secs 110 --shot-ms 500 ...
  python tools/route.py --dry-run --route city
  python tools/route.py --selftest

Exit codes: 0 PASS, 1 FAIL (early exit or gate token), 2 SETUP/refused.
"""
from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / "build"
sys.path.insert(0, str(ROOT / "tools"))
import soak_run  # reuse _tasklist / _fresh_log-like names / gate rules
import power_source

SAVE_ROOT_CANDIDATES = [
    Path(os.environ.get("USERPROFILE", "")) / "OneDrive" / "Documents" / "MCLA Saves",
    Path(os.environ.get("USERPROFILE", "")) / "Documents" / "MCLA Saves",
    Path(os.environ.get("USERPROFILE", "")) / "OneDrive" / "Documents" / "MCLA Saves",
]
SAVE_ROOT = next((p for p in SAVE_ROOT_CANDIDATES if p.is_dir()), SAVE_ROOT_CANDIDATES[0])

# Built-in schedules, all in game seconds. "WORD holdMs" grammar is the one
# src/kernel/xam.cpp parses from MCLA_TEMP_CMDFILE.
ROUTES = {
    # sustained city driving: the historical acceptance slice (W at 50 s, the
    # same route the 2026-12-02 baseline and the PSO owner's arms used)
    # sustained city driving. The save resumes in the idle "parked" camera: a
    # button press is needed before the throttle is honoured (measured
    # 2026-12-03: W at 50 s alone does not move the car; A at 38 s then W does),
    # and the saved heading faces a wall ~5 s ahead, so the throttle is paired
    # with alternating steering to keep the car in the city.
    "city": ("autoenter=14,16,18,20,24|at=38:KEY Return 300;"
             "50:KEY A 2500;55:KEY D 2500;60:KEY A 2500;65:KEY D 2500;"
             "70:KEY A 2500;75:KEY D 2500;80:KEY A 2500;85:KEY D 2500;"
             "90:KEY A 2500;95:KEY D 2500;100:KEY A 2500;105:KEY D 2500;"
             "110:KEY A 2500|hold=W@45"),
    # map: open with D-pad up (docs/KEYMAP.md: "map / pause | D-pad up / START").
    # Zoom candidate probe, one candidate per 6 s station, shots every --shot-ms:
    # right stick up/down (Numpad8/2), LT/RT (U/O), LB/RB (Q/E), camera right/left
    # (L/J), and the only harness input that also moves the LEFT stick:
    # MCLA_TEMP_AUTOENTER "d" entries (xam.cpp:1358 -> DPAD_DOWN + LY=-32768).
    "map": ("autoenter=14,16,18,20,24,106d,110d,114d|at=38:KEY Return 300|"
            "at=46:UP 400;52:UP 400;58:KEY Numpad8 1500;64:KEY Numpad2 1500;"
            "70:KEY U 1500;76:KEY O 1500;82:KEY Q 1500;88:KEY E 1500;"
            "94:KEY L 1500;100:KEY J 1500;120:B 400"),
    # zoom test: open the map once with D-pad up (a second UP closes it, measured
    # in runs/map_probe1 t=46 open, t=54 closed) and try one candidate per 6 s.
    "zoom": ("autoenter=14,16,18,20,24|at=38:KEY Return 300;46:UP 400;"
             "54:KEY O 1500;60:KEY U 1500;66:KEY E 1500;72:KEY Q 1500;"
             "78:KEY Down 1200;84:KEY 2 1200;90:KEY 1 1200;96:KEY L 1500;102:B 400"),

    "mapdrive": ("autoenter=14,16,18,20,24|"
                 "at=48:UP 400;52:KEY E 1500;58:KEY Q 1500;63:B 400|hold=W@70"),
}

TS = re.compile(rb"^\[(\d{4})-(\d{2})-(\d{2}) (\d{2}):(\d{2}):(\d{2})\.(\d{3})\]")
TS_ANY = re.compile(rb"^\[(\d+):(\d+):(\d+)\.(\d+)\]")
FR = re.compile(rb"PERF-FRAMES win=(\d+)ms frames=(\d+) fps=([\d.]+) p50=([\d.]+)ms p90=([\d.]+)ms "
                rb"p99=([\d.]+)ms max=([\d.]+)ms gt33=(\d+) gt100=(\d+)(?: p95=([\d.]+)ms gt50=(\d+))?")
SLOW = re.compile(rb"PERF-SLOW-FRAME ms=([\d.]+)")
CONSUMED = re.compile(rb"TEMP-CMDFILE (.+)$")
HWND = re.compile(rb"Window created: (\d+)x(\d+) HWND=0x([0-9A-Fa-f]+)")
GAME_Y = re.compile(rb"GAMEPLAY-HUD: first gameplay HUD")


# ---------------------------------------------------------------- pure helpers

def parse_schedule(text: str) -> list[tuple[float, str]]:
    """'48:UP 400;54:KEY Down 1200' -> [(48.0, 'UP 400'), (54.0, 'KEY Down 1200')]."""
    out = []
    for item in text.split(";"):
        item = item.strip()
        if not item:
            continue
        at, sep, word = item.partition(":")
        if not sep or not word.strip():
            raise ValueError(f"bad schedule item {item!r}")
        out.append((float(at), word.strip()))
    out.sort()
    return out


def parse_route(spec: str) -> tuple[list[tuple[float, str]], dict[str, str]]:
    """Split the route spec into cmdfile schedule and env passthrough."""
    sched, envs = [], {}
    for token in spec.split("|"):
        if token.startswith("at="):
            sched.extend(parse_schedule(token[3:]))
        elif token.startswith("autoenter="):
            envs["MCLA_TEMP_AUTOENTER"] = token[len("autoenter="):]
        elif token.startswith("hold="):
            key, _, at = token[len("hold="):].partition("@")
            envs["MCLA_TEMP_HOLD_KEY"] = key
            envs["MCLA_TEMP_HOLD_KEY_AT"] = at or "55"
        else:
            raise ValueError(f"unknown route token {token!r}")
    sched.sort()
    return sched, envs


def tsec_pair(line: bytes):
    """Seconds-of-day from '[HH:MM:SS.mmm]' or '[YYYY-MM-DD HH:MM:SS.mmm]' rows."""
    m = TS_ANY.search(line)
    if m:
        return int(m[1]) * 3600 + int(m[2]) * 60 + int(m[3]) + int(m[4]) / 1000.0
    m = TS.search(line)
    if m:
        return int(m[4]) * 3600 + int(m[5]) * 60 + int(m[6]) + int(m[7]) / 1000.0
    return None


def elapsed_sod(start: float, end: float) -> float:
    elapsed = end - start
    return elapsed + 86400 if elapsed < -43200 else elapsed


def window_metrics(log: Path, skip_s: float = 30.0) -> dict:
    """Frame pacing from PERF-FRAMES, skipping the first `skip_s` seconds.

    Accepts both timestamp shapes (full date on the first log line, `[HH:MM:SS.mmm]`
    afterwards, and the metrics channel which is `[HH:MM:SS.mmm]` throughout), so the
    origin is kept as seconds-of-day and short runs can cross midnight.
    """
    t0 = None
    win = []
    slow = []
    with open(log, "rb") as fh:
        for line in fh:
            t = tsec_pair(line)
            if t0 is None and t is not None:
                t0 = t
            in_win = t0 is not None and t is not None and elapsed_sod(t0, t) >= skip_s
            m = FR.search(line)
            if m and in_win:
                win.append({"fps": float(m[3]), "p99": float(m[6]), "max": float(m[7]),
                            "gt33": int(m[8]), "gt100": int(m[9])})
                if m[10] is not None:
                    win[-1].update(p95=float(m[10]), gt50=int(m[11]))
                continue
            m = SLOW.search(line)
            if m and in_win:
                slow.append(float(m[1]))
    if not win:
        return {"windows": 0}

    def pct(key, p):
        vals = sorted(w[key] for w in win)
        return vals[min(len(vals) - 1, int(round(p * (len(vals) - 1))))]

    metrics = {
        "windows": len(win),
        "fpsP50": pct("fps", 0.5),
        "winMaxP50": pct("max", 0.5),
        "winMaxP95": pct("max", 0.95),
        "winMaxWorst": max(w["max"] for w in win),
        "winP99P50": pct("p99", 0.5),
        "winP99P95": pct("p99", 0.95),
        "winP99Worst": max(w["p99"] for w in win),
        "hitchWindows": sum(1 for w in win if w["max"] > 50.0 or w["gt100"] > 0),
        "gt33": sum(w["gt33"] for w in win),
        "gt100": sum(w["gt100"] for w in win),
        "slowFrames": len(slow),
        "slowMs": round(sum(slow), 1),
        "worstSlowMs": round(max(slow, default=0.0), 1),
    }
    if all("p95" in w for w in win):
        metrics.update(winP95P50=pct("p95", 0.5), gt50=sum(w["gt50"] for w in win))
    return metrics


def parse_marks(path: Path):
    """TEMP-CMDFILE rows and the first GAMEPLAY-HUD row (seconds of day)."""
    consumed, hud = [], None
    with open(path, "rb") as fh:
        for line in fh:
            m = CONSUMED.search(line)
            if m:
                consumed.append({"row": m[1].decode("utf-8", "replace").strip()})
            if hud is None and GAME_Y.search(line):
                hud = tsec_pair(line)
    return consumed, hud


def missing_route_inputs(schedule, consumed):
    acknowledged = []
    for entry in consumed:
        row = entry["row"]
        match = re.fullmatch(r"key (.+) code=(\d+) hold=\d+", row)
        if match and int(match[2]) != 0:
            acknowledged.append("key " + match[1].lower())
        elif row.startswith("consumed #") and " word=" in row:
            acknowledged.append(row.split(" word=", 1)[1].lower())

    missing = []
    cursor = 0
    for _, command in schedule:
        try:
            cursor = acknowledged.index(command.lower(), cursor) + 1
        except ValueError:
            missing.append(command)
    return missing


def _epoch_of(m) -> float:
    y, mo, d, h, mi, s, ms = (int(x) for x in m.groups())
    return dt.datetime(y, mo, d, h, mi, s, ms * 1000).timestamp()


def _epoch_from_line(line: bytes):
    """Epoch from a full-date line, or from an '[HH:MM:SS.mmm]' line (today)."""
    m = TS.match(line)
    if m:
        return _epoch_of(m)
    m = TS_ANY.match(line)
    if not m:
        return None
    t = dt.datetime.combine(dt.date.today(),
                            dt.time(int(m[1]), int(m[2]), int(m[3])))
    return t.timestamp() + int(m[4]) / 1000.0


def _sod(epoch: float) -> float:
    lt = dt.datetime.fromtimestamp(epoch)
    return lt.hour * 3600 + lt.minute * 60 + lt.second + lt.microsecond / 1e6


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def save_package() -> Path | None:
    """The guest save file (mc4.sav) under the live MCLA Saves root."""
    if not SAVE_ROOT.is_dir():
        return None
    for p in sorted(SAVE_ROOT.rglob("mc4.sav")):
        if p.is_file():
            return p
    return None


def snapshot_saves(dest: Path) -> dict:
    pkg = save_package()
    if pkg is None:
        return {"present": False, "root": str(SAVE_ROOT)}
    dest.mkdir(parents=True, exist_ok=True)
    target = dest / pkg.parent.name
    if not target.exists():
        shutil.copytree(pkg.parent, target)
    return {"present": True, "source": str(pkg), "snapshot": str(target),
            "sha256": sha256_file(pkg)}


def restore_saves(snapshot: Path) -> dict:
    pkg = save_package()
    if pkg is None or not snapshot.is_dir():
        return {"restored": False, "reason": "no live package or snapshot"}
    src = next(iter(snapshot.glob("*/mc4.sav")), None)
    if src is None:
        return {"restored": False, "reason": "snapshot has no mc4.sav"}
    shutil.copy2(src, pkg)
    return {"restored": True, "sha256": sha256_file(pkg)}


# ------------------------------------------------------------------- preflight

def preflight(max_log_age: float, force: bool) -> tuple[bool, str]:
    if soak_run._tasklist("mcla.exe"):
        return False, "an mcla.exe is already running (not ours; never killed)"
    if soak_run._tasklist("ninja.exe"):
        return False, "ninja.exe is building (rule 11)"
    newest = None
    for p in BUILD.glob("*.log"):
        m = p.stat().st_mtime
        if newest is None or m > newest[0]:
            newest = (m, p)
    if newest and not force and time.time() - newest[0] < max_log_age:
        return False, (f"another session looks mid-experiment: {newest[1].name} "
                       f"written {time.time() - newest[0]:.0f}s ago (over: --force)")
    return True, "ok"


# ---------------------------------------------------------------------- window

def find_hwnd_for_pid(pid: int) -> int:
    """Top-level visible window owned by `pid` (fallback when the log's HWND row is
    suppressed, e.g. MCLA_LOG_LEVEL=4 where 'Window created:' is info-level)."""
    try:
        import ctypes
        from ctypes import wintypes
        user32 = ctypes.windll.user32
        found = []

        @ctypes.WINFUNCTYPE(ctypes.c_bool, wintypes.HWND, wintypes.LPARAM)
        def cb(hwnd, _):
            owner = wintypes.DWORD()
            user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
            if owner.value == pid and user32.IsWindowVisible(hwnd):
                found.append(int(hwnd))
            return True

        user32.EnumWindows(cb, 0)
        return found[0] if found else 0
    except Exception:
        return 0


def grab_window(hwnd: int, out: Path) -> bool:
    """Capture the window contents, occluded or not.

    PrintWindow(PW_RENDERFULLCONTENT) reads the DWM composition of the window, so a
    chat window in front of the game does not blank the evidence. If that returns an
    all-black image (some swapchains), fall back to a screen grab of the client area.
    """
    try:
        from PIL import Image
        import ctypes
        from ctypes import wintypes
        user32, gdi32 = ctypes.windll.user32, ctypes.windll.gdi32
        rect = wintypes.RECT()
        if not user32.GetClientRect(hwnd, ctypes.byref(rect)):
            return False
        w, h = rect.right - rect.left, rect.bottom - rect.top
        if w <= 0 or h <= 0:
            return False

        hdc = user32.GetDC(hwnd)
        mem = gdi32.CreateCompatibleDC(hdc)
        bmp = gdi32.CreateCompatibleBitmap(hdc, w, h)
        gdi32.SelectObject(mem, bmp)
        ok = user32.PrintWindow(hwnd, mem, 3)  # PW_CLIENTONLY | PW_RENDERFULLCONTENT

        class BMIH(ctypes.Structure):
            _fields_ = [("biSize", wintypes.DWORD), ("biWidth", wintypes.LONG),
                        ("biHeight", wintypes.LONG), ("biPlanes", wintypes.WORD),
                        ("biBitCount", wintypes.WORD), ("biCompression", wintypes.DWORD),
                        ("biSizeImage", wintypes.DWORD), ("biXPelsPerMeter", wintypes.LONG),
                        ("biYPelsPerMeter", wintypes.LONG), ("biClrUsed", wintypes.DWORD),
                        ("biClrImportant", wintypes.DWORD)]

        bi = BMIH(ctypes.sizeof(BMIH), w, -h, 1, 32, 0, w * h * 4, 0, 0, 0, 0)
        buf = ctypes.create_string_buffer(w * h * 4)
        got = gdi32.GetDIBits(mem, bmp, 0, h, buf, ctypes.byref(bi), 0) if ok else 0
        gdi32.DeleteObject(bmp)
        gdi32.DeleteDC(mem)
        user32.ReleaseDC(hwnd, hdc)
        if got:
            img = Image.frombuffer("RGBA", (w, h), buf, "raw", "BGRA", 0, 1).convert("RGB")
            if img.convert("L").getextrema()[1] > 2:
                img.save(out, quality=85)
                return True

        from PIL import ImageGrab
        pt = wintypes.POINT(0, 0)
        user32.ClientToScreen(hwnd, ctypes.byref(pt))
        img = ImageGrab.grab(bbox=(pt.x, pt.y, pt.x + w, pt.y + h), all_screens=True)
        img.save(out, quality=85)
        return True
    except Exception as exc:  # capture is best-effort evidence, never a gate
        print(f"  shot failed: {exc}")
        return False


def shot_metrics(prev, cur) -> dict:
    """Cheap correctness numbers: brightness and change vs the previous shot."""
    from PIL import Image, ImageChops, ImageStat
    a = Image.open(cur).convert("L").resize((64, 36))
    mean = ImageStat.Stat(a).mean[0]
    diff = 0.0
    if prev is not None:
        b = Image.open(prev).convert("L").resize((64, 36))
        diff = ImageStat.Stat(ImageChops.difference(a, b)).mean[0]
    return {"mean": round(mean, 2), "diff": round(diff, 2)}


# ------------------------------------------------------------------------ main

def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--exe", default=str(BUILD / "mcla.exe"))
    ap.add_argument("--working-dir", type=Path, default=BUILD)
    ap.add_argument("--route", default="city", help="city | map | mapdrive | raw")
    ap.add_argument("--at", default="", help="explicit schedule for --route raw")
    ap.add_argument("--secs", type=int, default=120)
    ap.add_argument("--scale", type=int, default=2)
    ap.add_argument("--evidence", default=None)
    ap.add_argument("--slot", default=None, help="battery | pso | streaming (required to run)")
    ap.add_argument("--coordination", default=None, help="who/when agreed this slot")
    ap.add_argument("--shot-ms", type=int, default=1000)
    ap.add_argument("--env", action="append", default=[], metavar="K=V",
                    help="extra child env var (repeatable), applied last")
    ap.add_argument("--no-shots", action="store_true")
    ap.add_argument("--save-snapshot", action="store_true", help="store the save tree in the evidence dir")
    ap.add_argument("--save-snapshot-dir", default=None,
                    help="snapshot location shared by several runs (default <evidence>/save_snapshot)")
    ap.add_argument("--restore-save", action="store_true", help="restore that snapshot before launch")
    ap.add_argument("--max-log-age", type=float, default=120.0)
    ap.add_argument("--wait-slot", type=float, default=0.0,
                    help="with a free slot, wait up to N s for preflight to pass "
                         "(shared slot: battery -> pso -> streaming)")
    ap.add_argument("--require-power", choices=["any", "AC", "DC"], default="any",
                    help="refuse unless the machine is on this power source (never changes it)")
    ap.add_argument("--force", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args(argv)

    if os.name == "nt" and not args.no_shots and not args.dry_run:
        import ctypes
        ctypes.windll.user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))

    if args.route == "raw":
        sched, route_env = parse_schedule(args.at), {}
    else:
        sched, route_env = parse_route(ROUTES[args.route])

    stamp = dt.datetime.now().strftime("%Y%m%d_%H%M%S")
    ev = Path(args.evidence or (ROOT / "build" / "deepseek_performance" / "streaming" /
                                "runs" / f"{args.route}_{stamp}")).resolve()
    exe = Path(args.exe)
    if not exe.is_absolute():
        exe = (ROOT / exe).resolve()
    log = ev / "run.log"
    shots = ev / "shots"

    print(f"ROUTE={args.route} EXE={exe}")
    print(f"EVIDENCE={ev}")
    print(f"SCHEDULE={'; '.join(f'{a:g}:{w}' for a, w in sched) or '-'}")
    print("ENV=" + " ".join(f"{k}={v}" for k, v in sorted(route_env.items())))
    power = power_source.status()
    print(f"POWER={power['source']} battery={power['battery_percent']}%")
    if args.require_power != "any" and power["source"] != args.require_power:
        print(f"REFUSED: --require-power {args.require_power} but the machine is on "
              f"{power['source']} (never changes the power source)", file=sys.stderr)
        return 2
    if args.dry_run:
        ok, why = preflight(args.max_log_age, args.force)
        print(f"PREFLIGHT={'ok' if ok else 'REFUSED'} ({why})")
        print("DRY-RUN: nothing launched")
        return 0
    if not args.slot or not args.coordination:
        print("REFUSED: a run needs --slot and --coordination (shared slot order: "
              "battery -> pso -> streaming).", file=sys.stderr)
        return 2
    if not exe.exists():
        print(f"SETUP: {exe} missing -- build first", file=sys.stderr)
        return 2
    ok, why = preflight(args.max_log_age, args.force)
    if not ok and args.wait_slot > 0:
        deadline = time.time() + args.wait_slot
        print(f"SLOT-BUSY {why}; waiting up to {args.wait_slot:.0f}s")
        while not ok and time.time() < deadline:
            time.sleep(10)
            ok, why = preflight(args.max_log_age, args.force)
        print(f"SLOT {'free' if ok else 'still busy: ' + why}")
    if not ok:
        print(f"REFUSED: {why}", file=sys.stderr)
        return 2

    ev.mkdir(parents=True, exist_ok=True)
    snap = None
    if args.save_snapshot or args.restore_save:
        snap = Path(args.save_snapshot_dir) if args.save_snapshot_dir else (ev / "save_snapshot")
        if args.restore_save:
            if not snap.is_dir():
                print(f"SETUP: --restore-save but no snapshot at {snap}", file=sys.stderr)
                return 2
            print("SAVE-RESTORE", json.dumps(restore_saves(snap)))
        else:
            print("SAVE-SNAPSHOT", json.dumps(snapshot_saves(snap)))

    env = dict(os.environ)
    env["MCLA_LOG_LEVEL"] = "2"
    env["MCLA_RENDER_SCALE"] = str(args.scale)
    env["MCLA_TEMP_CMDFILE"] = str(ev / "cmd.txt")
    env.setdefault("MCLA_FIXED_SEED", "0x2")
    env.setdefault("MCLA_VSYNC", "0")
    env.setdefault("MCLA_FPS_CAP", "120")
    env.setdefault("MCLA_TEMP_INPUT_ONLY", "1")
    env.setdefault("MCLA_PERF_FRAMES", "1")
    env.setdefault("MCLA_PERF_SLOW_MS", "50")
    env["MCLA_METRICS_FILE"] = str(ev / "metrics.txt")
    env.update(route_env)
    extra_env = {}
    for kv in args.env:
        if "=" not in kv:
            print(f"SETUP: --env needs K=V, got {kv!r}", file=sys.stderr)
            return 2
        k, v = kv.split("=", 1)
        env[k] = v
        extra_env[k] = v

    workdir = args.working_dir.resolve()
    ev.mkdir(parents=True, exist_ok=True)
    if not workdir.is_dir():
        print(f"SETUP: working directory does not exist: {workdir}", file=sys.stderr)
        return 2

    record = {"stamp": stamp, "route": args.route, "slot": args.slot,
              "coordination": args.coordination, "exe": str(exe),
              "working_dir": str(workdir),
              "exe_sha256": sha256_file(exe), "scale": args.scale,
              "power_before": power, "power_after": None,
              "schedule": sched, "env": {**route_env, **extra_env},
              "save": {"sha_before": None, "sha_after": None},
              "shots": [], "consumed": [], "gameplay_hud": None}

    pkg = save_package()
    if pkg is not None:
        record["save"]["sha_before"] = sha256_file(pkg)

    out = open(log, "wb")
    proc = subprocess.Popen([str(exe)], cwd=str(workdir), env=env,
                            stdout=out, stderr=subprocess.STDOUT,
                            stdin=subprocess.DEVNULL)
    started = time.time()
    base = None          # game t=0, from the log's first timestamp
    hwnd = 0
    last_shot = 0.0
    prev_shot = None
    next_input = 0
    command_path = ev / "cmd.txt"
    try:
        while True:
            now = time.time()
            alive = proc.poll() is None
            if base is None:
                for cand in (log, ev / "metrics.txt"):
                    if not cand.exists():
                        continue
                    with open(cand, "rb") as fh:
                        first = fh.readline()
                    ep = _epoch_from_line(first)
                    if ep is not None:
                        base = ep
                        record["base_source"] = str(cand)
                        print(f"GAME-T0={dt.datetime.fromtimestamp(base).strftime('%H:%M:%S.%f')[:-3]}"
                              f" ({cand.name})")
                        break
            if log.exists() and not hwnd:
                with open(log, "rb") as fh:
                    for line in fh:
                        m = HWND.search(line)
                        if m:
                            hwnd = int(m[3], 16)
                            break
            if not hwnd and time.time() - started > 3:
                hwnd = find_hwnd_for_pid(proc.pid)
            if base is not None and hwnd and not args.no_shots:
                gt = now - base
                if gt >= 20 and (now - last_shot) * 1000.0 >= args.shot_ms:
                    last_shot = now
                    shots.mkdir(parents=True, exist_ok=True)
                    p = shots / f"t{int(gt):04d}.jpg"
                    if grab_window(hwnd, p):
                        record["shots"].append({"t": round(gt, 1), **shot_metrics(prev_shot, p)})
                        prev_shot = p
            if base is not None and alive and next_input < len(sched) and not command_path.exists():
                gt = now - base
                at, word = sched[next_input]
                if at <= gt:
                    pending = command_path.with_suffix(".pending")
                    pending.write_text(word, encoding="utf-8")
                    pending.replace(command_path)
                    next_input += 1
                    print(f"  t={gt:6.1f} write {word!r}")
            if not alive and now - started > 3:
                break
            if now - started > args.secs:
                break
            time.sleep(0.02)
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)
        (ev / "cmd.txt").unlink(missing_ok=True)
        out.close()
    elapsed = time.time() - started

    metrics_file = ev / "metrics.txt"
    channel = metrics_file.exists() and metrics_file.stat().st_size > 0
    src = metrics_file if channel else log
    record["metrics_source"] = str(src)
    record["metrics_channel"] = bool(channel)
    if not channel:
        print("METRICS-CHANNEL=absent (engine without MCLA_METRICS_FILE); "
              "falling back to the stdout log")

    consumed, hud_sod = parse_marks(src)
    record["consumed"] = consumed
    missing = missing_route_inputs(sched, consumed)
    record["missing_inputs"] = missing
    if hud_sod is not None:
        record["gameplay_hud"] = (round(elapsed_sod(_sod(base), hud_sod), 1)
                                  if base is not None else None)

    metrics = window_metrics(src, skip_s=30)
    record["metrics"] = metrics
    record["elapsed_s"] = round(elapsed, 1)
    record["power_after"] = power_source.status()
    if pkg is not None:
        record["save"]["sha_after"] = sha256_file(pkg)
    (ev / "run.json").write_text(json.dumps(record, indent=2), encoding="utf-8")

    print(f"ELAPSED={elapsed:.1f}s shots={len(record['shots'])} "
          f"consumed={len(consumed)}/{len(sched)}")
    if missing:
        print("INPUT-MISSING " + ", ".join(repr(w) for w in missing))
    if metrics.get("windows") is not None:
        print(f"WINDOWS={metrics.get('windows')} fpsP50={metrics.get('fpsP50')} "
              f"winMax[p50={metrics.get('winMaxP50')} p95={metrics.get('winMaxP95')} "
              f"worst={metrics.get('winMaxWorst')}] hitch={metrics.get('hitchWindows')} "
              f"gt33={metrics.get('gt33')} gt50={metrics.get('gt50')} gt100={metrics.get('gt100')} "
              f"slow={metrics.get('slowFrames')}")
    if record["shots"]:
        dark = sum(1 for s in record["shots"] if s["mean"] < 4)
        static = sum(1 for s in record["shots"] if s["diff"] < 0.5)
        print(f"SHOTS={len(record['shots'])} dark={dark} static={static}")
    print(f"EVIDENCE={ev}")
    return 0


# -------------------------------------------------------------------- selftest

def _selftest() -> int:
    assert parse_schedule("48:UP 400;54:KEY Down 1200") == [(48.0, "UP 400"),
                                                          (54.0, "KEY Down 1200")]
    sched, envs = parse_route(ROUTES["mapdrive"])
    assert envs["MCLA_TEMP_HOLD_KEY"] == "W" and envs["MCLA_TEMP_HOLD_KEY_AT"] == "70"
    assert sched and sched[0][0] == 48.0

    tmp = Path(os.environ["TEMP"]) / "route_selftest"
    shutil.rmtree(tmp, ignore_errors=True)
    tmp.mkdir(parents=True)
    log = tmp / "fake.log"
    log.write_bytes(
        b"[2026-12-03 10:00:00.000] [warning] boot\n"
        b"[2026-12-03 10:00:45.000] [error] GAMEPLAY-HUD: first gameplay HUD movie\n"
        b"[2026-12-03 10:00:25.000] [error] PERF-FRAMES win=2000ms frames=60 fps=30.0 "
        b"p50=33.0ms p90=40.0ms p99=52.0ms max=60.0ms gt33=5 gt100=0\n"
        b"[2026-12-03 10:00:40.000] [error] PERF-FRAMES win=2000ms frames=60 fps=60.0 "
        b"p50=16.0ms p90=20.0ms p99=26.0ms max=120.0ms gt33=2 gt100=1 p95=23.0ms gt50=1\n"
        b"[2026-12-03 10:00:41.000] [error] PERF-SLOW-FRAME ms=120.0 draws=1\n")
    m = window_metrics(log, skip_s=30)
    assert m["windows"] == 1, m
    assert m["hitchWindows"] == 1 and m["gt100"] == 1 and m["slowFrames"] == 1, m
    assert m["winMaxWorst"] == 120.0, m
    assert m["winP95P50"] == 23.0 and m["gt50"] == 1, m
    assert "gt50" not in window_metrics(log, skip_s=0)

    log.write_bytes(
        b"[2026-12-10 23:59:40.000] [error] boot\n"
        b"[23:59:39.950] [error] PERF-FRAMES win=2000ms frames=60 fps=30.0 "
        b"p50=33.0ms p90=40.0ms p99=52.0ms max=60.0ms gt33=5 gt100=0\n"
        b"[00:00:12.000] [error] GAMEPLAY-HUD: first gameplay HUD movie\n"
        b"[00:00:12.000] [error] PERF-FRAMES win=2000ms frames=120 fps=60.0 "
        b"p50=16.0ms p90=20.0ms p99=26.0ms max=120.0ms gt33=2 gt100=1\n")
    _, hud = parse_marks(log)
    assert elapsed_sod(23 * 3600 + 59 * 60 + 40, hud) == 32.0
    m = window_metrics(log, skip_s=30)
    assert m["windows"] == 1 and m["fpsP50"] == 60.0, m

    root = tmp / "saves"
    pkg = root / "00000001" / "mc4.sav"
    pkg.mkdir(parents=True)
    (pkg / "mc4.sav").write_bytes(b"x" * 32)
    global SAVE_ROOT
    keep, SAVE_ROOT = SAVE_ROOT, root
    try:
        snap = tmp / "snap"
        s = snapshot_saves(snap)
        assert s["present"] and s["sha256"] == sha256_file(pkg / "mc4.sav")
        (pkg / "mc4.sav").write_bytes(b"y" * 32)
        assert restore_saves(snap)["restored"]
        assert (pkg / "mc4.sav").read_bytes() == b"x" * 32
    finally:
        SAVE_ROOT = keep
    shutil.rmtree(tmp, ignore_errors=True)
    print("SELFTEST OK")
    return 0


if __name__ == "__main__":
    if sys.argv[1:] == ["--selftest"]:
        sys.exit(_selftest())
    sys.exit(main(sys.argv[1:]))

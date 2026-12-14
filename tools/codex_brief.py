"""Print a compact, read-only starting brief for MCLA recompilation work."""

from __future__ import annotations

import csv
import subprocess
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
STATUS = ROOT / "docs" / "STATUS_CURRENT.md"


def run(args: list[str]) -> str:
    try:
        result = subprocess.run(
            args,
            cwd=ROOT,
            check=False,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=10,
        )
    except (OSError, subprocess.TimeoutExpired):
        return ""
    return result.stdout.strip()


def section(lines: list[str], heading: str, limit: int) -> list[str]:
    start = next(
        (i for i, line in enumerate(lines) if line.strip() == heading), None
    )
    if start is None:
        return []
    result = []
    for line in lines[start + 1 :]:
        if line.startswith("## "):
            break
        if line.strip().startswith("-"):
            result.append(line.strip())
            if len(result) == limit:
                break
    return result


def working_tree_summary() -> list[str]:
    output = run(["git", "status", "--short", "--untracked-files=normal"])
    if not output:
        return ["Git status unavailable or clean."]
    rows = output.splitlines()
    staged = sum(len(row) > 1 and row[0] not in " ?" for row in rows)
    unstaged = sum(len(row) > 1 and row[1] not in " ?" for row in rows)
    untracked = sum(row.startswith("??") for row in rows)
    summary = [
        f"Git changes: {len(rows)} paths ({staged} staged, {unstaged} unstaged, {untracked} untracked)."
    ]
    summary.extend(f"  {row}" for row in rows[:8])
    if len(rows) > 8:
        summary.append(f"  … {len(rows) - 8} more; inspect with git status --short")
    return summary


def live_processes() -> list[str]:
    output = run(["tasklist", "/FO", "CSV", "/NH"])
    if not output:
        return ["Live process check unavailable (tasklist not found)."]
    matches = []
    for row in csv.reader(output.splitlines()):
        if row and row[0].lower() in {"mcla.exe", "ninja.exe"}:
            matches.append(f"  {row[0]} PID {row[1] if len(row) > 1 else '?'}")
    return ["Live build/game processes:", *matches] if matches else ["No mcla.exe/ninja.exe process found."]


def main() -> None:
    print("MCLA PC — compact session brief")
    print(f"Workspace: {ROOT}")
    if not STATUS.is_file():
        print("docs/STATUS_CURRENT.md not found.")
    else:
        lines = STATUS.read_text(encoding="utf-8", errors="replace").splitlines()
        updated = next((line.strip() for line in lines if line.startswith("Updated:")), None)
        print(f"Project status: {updated.removeprefix('Updated:').strip() if updated else 'date not recorded'}")
        print("Build/run commands:")
        print("\n".join(section(lines, "## Build & Run Commands", 4)) or "  See docs/STATUS_CURRENT.md")
        open_issues = section(lines, "## Known Open Issues", 4)
        if open_issues:
            print("Known open issues:")
            print("\n".join(open_issues))
    print("Working tree:")
    print("\n".join(working_tree_summary()))
    print("\n".join(live_processes()))
    print("\nRead only the relevant doc sections; for guest facts use raw bytes/tools, not notes.")


if __name__ == "__main__":
    main()

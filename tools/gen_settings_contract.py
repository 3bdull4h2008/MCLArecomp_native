#!/usr/bin/env python3
"""Generate comment-free C++ settings contract headers from config/settings_schema.json."""

import argparse
import json
import os

SCHEMA_PATH = "config/settings_schema.json"
_PROJECT_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LAUNCHER_HEADER = os.environ.get(
    "MCLA_LAUNCHER_HEADER",
    os.path.join(
        os.path.dirname(_PROJECT_ROOT), "mcla-launcher", "src", "generated_settings_contract.h"
    ),
)
GAME_HEADER = r"src\common\generated_settings_manifest.h"


def render_launcher_header(data: dict) -> str:
    lines = [
        "#pragma once",
        "",
        "#include <set>",
        "#include <string>",
        "#include <utility>",
        "#include <vector>",
        "",
        "inline const std::set<std::string> kGeneratedEnvOk = {",
    ]
    for item in data["env_ok"]:
        lines.append(f'    "{item}",')
    lines.extend([
        "};",
        "",
        "inline const std::set<std::string> kGeneratedChildEnvAllowlist = {",
    ])
    for item in data["child_env_allowlist"]:
        lines.append(f'    "{item}",')
    lines.extend([
        "};",
        "",
        "inline const std::vector<std::pair<std::string, std::string>> kGeneratedEnvToCvarMap = {",
    ])
    for entry in data["env_to_cvar"]:
        lines.append(f'    {{"{entry["env"]}", "{entry["cvar"]}"}},')
    lines.extend([
        "};",
        "",
    ])
    return "\n".join(lines)


def render_game_header(data: dict) -> str:
    lines = [
        "#pragma once",
        "",
        "#include <string>",
        "#include <vector>",
        "",
        "inline const std::vector<std::string> kGeneratedMenuSaveNames = {",
    ]
    for item in data["menu_save_names"]:
        lines.append(f'    "{item}",')
    lines.extend([
        "};",
        "",
    ])
    return "\n".join(lines)


def sync_file(path: str, content: str, check_only: bool) -> bool:
    if check_only:
        if not os.path.exists(path):
            print(f"OUT OF SYNC (missing): {path}")
            return False
        with open(path, "r", encoding="utf-8") as f:
            existing = f.read()
        if existing != content:
            print(f"OUT OF SYNC (differs): {path}")
            return False
        print(f"IN SYNC: {path}")
        return True

    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(content)
    print(f"WROTE: {path} ({len(content)} B)")
    return True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--launcher-header", default=LAUNCHER_HEADER)
    args = ap.parse_args()

    with open(SCHEMA_PATH, "r", encoding="utf-8") as f:
        data = json.load(f)

    ok1 = sync_file(args.launcher_header, render_launcher_header(data), args.check)
    ok2 = sync_file(GAME_HEADER, render_game_header(data), args.check)
    if not (ok1 and ok2):
        raise SystemExit(1)
    print(
        f"Contract summary: menu_save_names={len(data['menu_save_names'])}, "
        f"env_ok={len(data['env_ok'])}, "
        f"child_env_allowlist={len(data['child_env_allowlist'])}, "
        f"env_to_cvar={len(data['env_to_cvar'])}"
    )


if __name__ == "__main__":
    main()

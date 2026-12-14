---
name: mcla-lean-workflow
description: Reduce Codex context use when checking MCLA status, monitoring OpenCode graphics workers, reviewing logs, or handing off a small MCLA task.
---

- For graphics worker status, run `powershell -NoProfile -File ".agents/skills/mcla-lean-workflow/scripts/graphics-status.ps1"`. Read the handoff only when its timestamp changes or when reviewing a fix. Check the actual worker status when the script reports unknown.
- For game status, use `python tools/codex_brief.py` or `python tools/log_summary.py` and read only the cited source sections. For a large log, first filter local output by relevant markers, then read bounded context. Keep full logs on disk.
- For OpenCode handoffs, send one bounded task with exact evidence paths, ownership and validation. Use the requested free model if available. If quota stops it, report that and avoid repeated retries or a paid fallback unless authorized. Keep Codex for deciding and reviewing the fix.
- For active monitoring, wait on the local job or poll compact state in the same turn. Report meaningful changes. Record the outcome, evidence and next check in one short handoff.


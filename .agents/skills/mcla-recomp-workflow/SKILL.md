---
name: mcla-recomp-workflow
description: Work efficiently and safely in the MCLA PC Xbox 360 static recompilation repository. Use for code, guest-binary, build, log, or workflow tasks in this project.
---

# MCLA recompilation workflow

- Start with `python tools/codex_brief.py` for a short, current project snapshot. It does not build, boot, edit, or read large logs.
- Read only the relevant section of `docs/STATUS_CURRENT.md`; consult `docs/CODE_INDEX.md` for symbol locations and the deeper ledger/docs only when the task needs them.
- Reuse the existing scripts: `tools/log_summary.py`, `tools/soak_census.py`, `tools/verify.py`, `tools/addr_owners.py`, `tools/ppc_disasm.py`, and `tools/ida_local.py`. Check `python tools/<name>.py --help` before inventing a wrapper.
- Treat guest claims as unproven until measured from `build/cache/mcla_pe.bin` or printed by the matching tool. Cite a source line or a tool result.
- Before adding a hook, run `python tools/addr_owners.py --check <addr-or-symbol>`.
- Before any build or boot, check for `mcla.exe` and `ninja.exe`; never stop a user-launched game process.
- Do not edit forbidden paths from the repository `AGENTS.md`, add comments under `src/`, stage broad path sets, or commit unless asked.
- Keep output short: report the evidence and changed paths; do not paste whole docs/logs when a summary or bounded search answers the question.
- Prefer existing native code and dependencies. Keep guest validation, fault recovery, and performance-critical safeguards intact; follow the MCLA guardrails in `CODE_OPTIMIZATION_PLAN.md`.

"""Decompile / disassemble guest functions with IDA Pro 9.5 idalib DIRECTLY (no HTTP bridge, no MCP).
Works when `tools/ida_dump.py` cannot (no listener on :8745). One process at a time owns the .i64:
a lock file serialises concurrent agents (they wait, they do not corrupt the database).

  python tools/ida_local.py <out_dir> 0x827BE010 0x827C1F08 ...      # writes <out_dir>/sub_<VA>.txt (+ prints path)
  python tools/ida_local.py --eval "<python using ida_* modules>"      # result of the last expression / prints
  python tools/ida_local.py --xrefs 0x827C7410                         # code refs to a VA (callers)
  python tools/ida_local.py --export-c <out_dir> [--shards N]           # resume pseudocode export
  python tools/ida_local.py --index-c <out_dir>                        # verify and merge the index
  python tools/ida_local.py --retry-c <out_dir>                        # retry failed functions without cache
  python tools/ida_local.py --coverage <mapping.csv>                   # classify recomp entries in IDA

Each dump = pseudocode + RAW BYTES beside it (RULE 0: decompiler output is a model; masks need the raw word),
+ disassembly + callers. Database: build/cache/mcla_pe_ida.bin.i64 (opened without re-analysis)."""
import argparse
import csv
import hashlib
import json
import os, sys, time, msvcrt
import re
from collections import Counter
from pathlib import Path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CACHE = os.path.join(ROOT, "build", "cache")
DATABASES = ("mcla_pe_ida.bin.i64", "mcla_pe_analyzed.i64")
DATABASE_OVERRIDE = os.environ.get("MCLA_IDA_DATABASE")
LOCK = DATABASE_OVERRIDE + ".lock" if DATABASE_OVERRIDE else os.path.join(CACHE, ".ida_local.lock")

def _lock():
    f = open(LOCK, "a+")
    while True:
        try:
            f.seek(0); msvcrt.locking(f.fileno(), msvcrt.LK_NBLCK, 1); return f
        except OSError:
            time.sleep(2)

lk = _lock()
import idapro  # must be first IDA import
paths = [DATABASE_OVERRIDE] if DATABASE_OVERRIDE else [os.path.join(CACHE, name) for name in DATABASES]
for path in paths:
    if os.path.isfile(path) and idapro.open_database(path, run_auto_analysis=False) == 0:
        break
else:
    raise SystemExit("No readable IDA database in build/cache")
import ida_hexrays, ida_funcs, ida_bytes, ida_idaapi, idautils, idc, ida_name  # noqa: E402
ida_hexrays.init_hexrays_plugin()

def dump(ea):
    f = ida_funcs.get_func(ea)
    out = []
    if not f:
        return "0x%08X: no function carved here (use raw bytes / ppc_disasm.py)\n" % ea
    out.append("== sub_%08X  [0x%08X..0x%08X) size=%d ==" % (f.start_ea, f.start_ea, f.end_ea, f.end_ea - f.start_ea))
    try:
        out.append(str(ida_hexrays.decompile(f.start_ea)))
    except Exception as e:  # decompiler failures are data, not errors
        out.append("DECOMPILE-FAILED: %r" % (e,))
    out.append("-- RAW BYTES (big-endian words) --")
    for a in range(f.start_ea, min(f.end_ea, f.start_ea + 0x400), 4):
        out.append("%08X: %08X" % (a, ida_bytes.get_dword(a)))
    out.append("-- DISASM --")
    a = f.start_ea
    while a < f.end_ea:
        out.append("%08X  %s" % (a, idc.GetDisasm(a))); a = idc.next_head(a, f.end_ea)
        if a == ida_idaapi.BADADDR: break
    out.append("-- CALLERS (code xrefs; '(none)' is an IDA carving artifact, not evidence) --")
    cs = [("%08X" % r) for r in idautils.CodeRefsTo(f.start_ea, 0)]
    out.append(", ".join(cs[:80]) or "(none)")
    return "\n".join(out) + "\n"


def export_c(argv):
    parser = argparse.ArgumentParser(description="Export IDA function pseudocode in resumable shards")
    parser.add_argument("output", type=Path)
    parser.add_argument("--shards", type=int, help="maximum number of new shards to export")
    args = parser.parse_args(argv)
    if args.shards is not None and args.shards < 1:
        parser.error("--shards must be positive")

    entries = []
    for ea in idautils.Functions():
        function = ida_funcs.get_func(ea)
        if function:
            entries.append((ea, function.end_ea, ida_name.get_name(ea)))
    if not entries:
        raise SystemExit("IDA database contains no recognized functions")

    size = 256
    signature = hashlib.sha256(json.dumps(entries, ensure_ascii=False).encode("utf-8")).hexdigest()
    metadata = {"functions": len(entries), "functions_sha256": signature, "shard_size": size,
                "shards": (len(entries) + size - 1) // size}
    root = args.output
    root.mkdir(parents=True, exist_ok=True)
    manifest = root / "manifest.json"
    if manifest.exists():
        if json.loads(manifest.read_text(encoding="utf-8")) != metadata:
            raise SystemExit("Export belongs to a different IDA function inventory; use a new output directory")
    else:
        temp = manifest.with_suffix(".tmp")
        temp.write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")
        temp.replace(manifest)

    written = 0
    for start in range(0, len(entries), size):
        page = start // size
        cfile = root / f"functions-{page:04d}.c"
        index = root / f"functions-{page:04d}.csv"
        if cfile.exists() and index.exists():
            continue
        if args.shards is not None and written >= args.shards:
            break
        ctemp = cfile.with_suffix(".c.tmp")
        itemp = index.with_suffix(".csv.tmp")
        with ctemp.open("w", encoding="utf-8") as c, itemp.open("w", encoding="utf-8", newline="") as f:
            rows = csv.writer(f)
            rows.writerow(("address", "end", "name", "status", "line", "detail"))
            line = 1
            for ea, end, name in entries[start:start + size]:
                title = f"// 0x{ea:08X}–0x{end:08X} {name}\n"
                try:
                    fn = ida_hexrays.decompile(ea)
                    if fn is None:
                        raise ValueError("Hex-Rays returned no pseudocode")
                    body = str(fn).rstrip() + "\n\n"
                    status, detail = "ok", ""
                except Exception as error:
                    body = "// Pseudocode unavailable; see CSV.\n\n"
                    status, detail = "failed", str(error)
                rows.writerow((f"0x{ea:08X}", f"0x{end:08X}", name, status, line, detail))
                c.write(title)
                c.write(body)
                line += title.count("\n") + body.count("\n")
        ctemp.replace(cfile)
        itemp.replace(index)
        written += 1
        ida_hexrays.clear_cached_cfuncs()
        print(f"IDA export shard {page + 1}/{metadata['shards']}", flush=True)


def export_mapping_coverage(path):
    mapping = Path(ROOT) / "generated" / "ppc_xenon" / "ppc_func_mapping.cpp"
    pattern = re.compile(r"\{\s*(0x[0-9a-fA-F]+),\s*(sub_[0-9a-fA-F]+)\s*\}")
    counts = Counter()
    output = Path(path)
    temp = output.with_suffix(".tmp")
    with temp.open("w", encoding="utf-8", newline="") as f:
        rows = csv.writer(f)
        rows.writerow(("entry", "mapping_symbol", "ida_status", "ida_function"))
        for symbol_address, symbol in pattern.findall(mapping.read_text(encoding="utf-8")):
            ea = int(symbol_address, 16)
            function = ida_funcs.get_func(ea)
            owner = f"0x{function.start_ea:08X}" if function else ""
            if function:
                status = "function-start" if function.start_ea == ea else "function-interior"
            else:
                status = "unassigned-code" if ida_bytes.is_code(ida_bytes.get_full_flags(ea)) else "unassigned-noncode"
            counts[status] += 1
            rows.writerow((symbol_address, symbol, status, owner))
    temp.replace(output)
    print(json.dumps(dict(counts), sort_keys=True), flush=True)


def index_export(path):
    root = Path(path)
    metadata = json.loads((root / "manifest.json").read_text(encoding="utf-8"))
    fields = ("address", "end", "name", "status", "file", "line", "detail")
    temp = root / "index.csv.tmp"
    seen = set()
    inventory = []
    totals = Counter()
    recovered = {}
    recovery = root / "recovered.csv"
    if recovery.exists():
        source = (root / "recovered.c").read_text(encoding="utf-8").split("\n")
        with recovery.open(encoding="utf-8", newline="") as shard:
            for row in csv.DictReader(shard):
                address = row["address"]
                lineno = int(row["line"])
                if address in recovered or not (1 <= lineno <= len(source)) or not source[lineno - 1].startswith(f"// {address}–"):
                    raise SystemExit(f"Invalid recovery entry: {address}, line {lineno}")
                recovered[address] = row
    with temp.open("w", encoding="utf-8", newline="") as index:
        rows = csv.DictWriter(index, fieldnames=fields)
        rows.writeheader()
        for page in range(metadata["shards"]):
            stem = f"functions-{page:04d}"
            cfile = root / (stem + ".c")
            source = cfile.read_text(encoding="utf-8").split("\n")
            with (root / (stem + ".csv")).open(encoding="utf-8", newline="") as shard:
                for row in csv.DictReader(shard):
                    address = row["address"]
                    lineno = int(row["line"])
                    if address in seen or not (1 <= lineno <= len(source)) or not source[lineno - 1].startswith(f"// {address}–"):
                        raise SystemExit(f"Invalid export entry: {stem}, {address}, line {lineno}")
                    seen.add(address)
                    inventory.append((int(address, 16), int(row["end"], 16), row["name"]))
                    merged = recovered.pop(address, None) if row["status"] == "failed" else None
                    indexed = merged or {**row, "file": cfile.name}
                    totals[indexed["status"]] += 1
                    rows.writerow(indexed)
    if recovered:
        raise SystemExit("Recovery contains addresses absent from the failed entries")
    if len(seen) != metadata["functions"]:
        raise SystemExit(f"Export count mismatch: {len(seen)} of {metadata['functions']}")
    signature = hashlib.sha256(json.dumps(inventory, ensure_ascii=False).encode("utf-8")).hexdigest()
    if signature != metadata["functions_sha256"]:
        raise SystemExit("Export function inventory does not match the manifest")
    temp.replace(root / "index.csv")
    print(json.dumps(dict(totals), sort_keys=True), flush=True)


def retry_export(path):
    root = Path(path)
    failures = []
    for shard in sorted(root.glob("functions-*.csv")):
        with shard.open(encoding="utf-8", newline="") as file:
            failures.extend(row for row in csv.DictReader(file) if row["status"] == "failed")
    if not failures:
        print("No failed decompilations to retry", flush=True)
        return

    cfile, index = root / "recovered.c", root / "recovered.csv"
    ctemp, itemp = root / "recovered.c.tmp", root / "recovered.csv.tmp"
    count = 0
    with ctemp.open("w", encoding="utf-8") as c, itemp.open("w", encoding="utf-8", newline="") as f:
        rows = csv.DictWriter(f, fieldnames=("address", "end", "name", "status", "file", "line", "detail"))
        rows.writeheader()
        line = 1
        for row in failures:
            address = row["address"]
            failure = ida_hexrays.hexrays_failure_t()
            try:
                fn = ida_hexrays.decompile(int(address, 16), failure, ida_hexrays.DECOMP_NO_CACHE)
                if fn is None:
                    raise ValueError(failure.desc())
                body = str(fn).rstrip() + "\n\n"
            except Exception as error:
                print(f"{address}: {error}", flush=True)
                continue
            title = f"// {address}–{row['end']} {row['name']}\n"
            c.write(title)
            c.write(body)
            rows.writerow({**row, "status": "ok", "file": cfile.name, "line": line, "detail": ""})
            line += title.count("\n") + body.count("\n")
            count += 1
    ctemp.replace(cfile)
    itemp.replace(index)
    print(f"Recovered {count}/{len(failures)} failed decompilations", flush=True)


try:
    args = sys.argv[1:]
    if args and args[0] == "--eval":
        exec(compile(args[1], "<eval>", "exec"), globals())
    elif args and args[0] == "--xrefs":
        ea = int(args[1], 16)
        for r in idautils.CodeRefsTo(ea, 0):
            f = ida_funcs.get_func(r)
            print("%08X  in %s" % (r, ("sub_%08X" % f.start_ea) if f else "?"))
    elif args and args[0] == "--export-c":
        export_c(args[1:])
    elif args and args[0] == "--coverage":
        export_mapping_coverage(args[1])
    elif args and args[0] == "--index-c":
        index_export(args[1])
    elif args and args[0] == "--retry-c":
        retry_export(args[1])
    else:
        outdir = args[0]; os.makedirs(outdir, exist_ok=True)
        for s in args[1:]:
            ea = int(s, 16); p = os.path.join(outdir, "sub_%08X.txt" % ea)
            open(p, "w", encoding="utf8").write(dump(ea)); print(p)
finally:
    idapro.close_database(False)

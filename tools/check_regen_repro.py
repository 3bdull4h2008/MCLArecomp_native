"""Compare scratch XenonRecomp output against the production generated files."""

import argparse
import hashlib
import sys
from pathlib import Path


# Exact SHA-256 pairs after replacing CRLF with LF, production first.
KNOWN_DELTAS = {
    "ppc_context.h": (
        "a9b99b529a4df05702ef043d835140a775a763e0b8d3696c2f75e90dcada93f9",
        "b75b0c2a2a5626b6cd466f4a220281ea54b31a1872c2b92810d0cd52c6f190e4",
        "final newline",
    ),
    "ppc_recomp.13.cpp": (
        "a9b873b982c080c6180c3d2b4b2fed381eb6bccd54fe6863e4e95691f8ea0bed",
        "a632820048f320ad0ab78533b15c6819356b97a07da59b14e37607a9f37f5e69",
        "local vTemp declaration",
    ),
    "ppc_recomp.49.cpp": (
        "dd727e6ecbeca45e3fccc6e09ba032d85ba216ce263a9aacad446e08d7e22292",
        "a1974048bcb5b036847237d9b9a00df8312f8d58f921239062d73dbc2338468d",
        "local atomic skip flag and declaration order",
    ),
    "ppc_recomp.73.cpp": (
        "40b78397a693b07f2dcff37ab53651f5291e0ed1336a0e1abf9039f316c1fc74",
        "d74a5bbcf6b08d3e09b208669e3df8dabe0a556e3e769d41c0cf37dc7bae231e",
        "local audio trace",
    ),
}

GUARD_FUNCTION = b"\nPPC_FUNC_IMPL(__imp__sub_8218CC70) {\n"
GUARD_DISPATCH = (
    b"\tctx.r8.u64 = PPC_LOAD_U32(ctx.r9.u32 + 64);\n"
    b"\tif (mcla_DispatchGuard_8218CC94(ctx.r3, ctx.r8)) {\n"
    b"\t\treturn;\n"
    b"\t}\n"
    b"\telse {\n"
    b"\t}\n"
    b"\t// mtctr r8\n"
    b"\tctr.u64 = ctx.r8.u64;\n"
    b"\t// bctr \n"
    b"\tPPC_CALL_INDIRECT_FUNC(ctr.u32);\n"
    b"\treturn;"
)


def verify(ref_dir: Path, new_dir: Path, tu_count: int) -> int:
    tu_names = {f"ppc_recomp.{index}.cpp" for index in range(tu_count)}
    expected = tu_names | {"ppc_config.h", "ppc_context.h", "ppc_func_mapping.cpp", "ppc_recomp_shared.h"}
    for directory in (ref_dir, new_dir):
        entries = {entry.name for entry in directory.iterdir()}
        missing = sorted(expected - entries)
        extra = sorted(entries - expected)
        if missing or extra:
            print(f"{directory}: expected {tu_count} guest TUs and four support files", file=sys.stderr)
            print(f"  missing: {missing}\n  unexpected: {extra}", file=sys.stderr)
            return 1

    differences = []
    accepted = []
    guard_files = []
    for name in sorted(expected):
        ref = (ref_dir / name).read_bytes().replace(b"\r\n", b"\n")
        new = (new_dir / name).read_bytes().replace(b"\r\n", b"\n")
        if name in tu_names and (GUARD_FUNCTION in ref or GUARD_FUNCTION in new):
            guard_files.append(name)
            for variant, data in (("production", ref), ("regen", new)):
                body = data.partition(GUARD_FUNCTION)[2].partition(b"\n}\n")[0]
                if data.count(GUARD_FUNCTION) != 1 or not body.endswith(GUARD_DISPATCH):
                    differences.append(f"{name}: {variant} lacks the guarded dispatch in sub_8218CC70")
        if ref == new:
            continue
        known = KNOWN_DELTAS.get(name)
        if known:
            hashes = (hashlib.sha256(ref).hexdigest(), hashlib.sha256(new).hexdigest())
            if hashes == known[:2]:
                accepted.append(f"{name} ({known[2]})")
                continue
        differences.append(f"{name}: unexpected content difference")

    if len(guard_files) != 1:
        differences.append(f"expected sub_8218CC70 in one guest TU, found: {guard_files}")
    if differences:
        print("check_regen_repro: FAILED\n  " + "\n  ".join(differences), file=sys.stderr)
        return 1
    print(f"check_regen_repro: {len(expected) - len(accepted)}/{len(expected)} files identical after CRLF normalization")
    print(f"check_regen_repro: dispatch guard verified in {guard_files[0]} on both sides")
    for delta in accepted:
        print(f"check_regen_repro: accepted {delta}")
    print("check_regen_repro: PASS")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reference", type=Path, default=Path("generated/ppc_xenon"))
    parser.add_argument("--regen", type=Path, required=True)
    parser.add_argument("--tu-count", type=int, default=176)
    args = parser.parse_args()
    try:
        return verify(args.reference, args.regen, args.tu_count)
    except OSError as error:
        print(f"check_regen_repro: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())

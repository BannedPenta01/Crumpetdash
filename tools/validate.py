#!/usr/bin/env python3
"""Validate portable SuperSlam project configuration without game-derived output."""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
from prepare import parse_fst  # noqa: F401,E402


def read_kv(path):
    out = {}
    for line in path.read_text().splitlines():
        line = line.split("#", 1)[0].strip()
        if line:
            key, value = line.split(None, 1)
            out[int(key, 16)] = value
    return out


def check():
    errors = []
    cmake = (ROOT / "CMakeLists.txt").read_text()
    for required in ("G2RE52", "635ca20e373084001c17f305e7cec10de19d7514",
                     "analysis/symbols.txt", "recomp"):
        if required not in cmake:
            errors.append(f"CMakeLists.txt lacks {required}")

    names = read_kv(ROOT / "recomp/names.txt")
    special = read_kv(ROOT / "recomp/special_calls.txt")
    idle = read_kv(ROOT / "recomp/idle.txt")
    hle = set()
    for line in (ROOT / "recomp/hle.txt").read_text().splitlines():
        line = line.split("#", 1)[0].strip()
        if line:
            hle.add(line)
    for addr, name in names.items():
        if name in hle and special and name == "OSSaveContext" and addr not in special:
            errors.append("OSSaveContext must have a special-call address")
    if set(special.values()) != {"OSSaveContext"}:
        errors.append("only OSSaveContext should be a special call initially")
    if len(idle) != 1 or next(iter(idle.values())) != "SelectThread_idle":
        errors.append("unexpected idle-loop table")
    for path in (ROOT / "recomp/patches.txt", ROOT / "recomp/options.txt"):
        for line in path.read_text().splitlines():
            if line.split("#", 1)[0].strip():
                errors.append(f"unreviewed active setting in {path.name}: {line}")

    if not (ROOT / "vendor/UPSTREAM_REVISION").read_text().strip():
        errors.append("missing upstream revision")
    if errors:
        raise SystemExit("\n".join(errors))
    print("configuration OK: G2RE52, conservative tables and pinned upstream")
    print(f"SDK names: {len(names)}, HLE routines: {len(hle)}, idle sites: {len(idle)}")


if __name__ == "__main__":
    check()

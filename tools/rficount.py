#!/usr/bin/env python3
"""How many functions contain rfi, and how many instructions that would register as
mid-function entries — the cost of the "every instruction of an rfi function is an
entry" rule."""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "vendor/gcn-recomp/recomp"))
import dol  # noqa: E402
import struct  # noqa: E402

d = dol.Dol(ROOT / "build/main.dol")
text = [(a, s, o) for a, s, o, t in d.sections if t]

# Read dtk's function ranges from the symbols the translator uses.
funcs = []
for line in open(ROOT / "analysis/symbols.txt"):
    m = re.search(r'([0-9A-Fa-f]{8}) = \S+; // type:function size:(0x[0-9A-Fa-f]+)', line)
    if m:
        funcs.append((int(m.group(1), 16), int(m.group(2), 16)))
funcs.sort()

import bisect
import re
starts = [f[0] for f in funcs]
rfi_funcs = {}
for a, s, o in text:
    for k in range(0, s - 3, 4):
        w = struct.unpack_from('>I', d.data, o + k)[0]
        if w == 0x4C000064:
            addr = a + k
            i = bisect.bisect_right(starts, addr) - 1
            if i >= 0:
                fa, fs = funcs[i]
                if fa <= addr < fa + fs:
                    rfi_funcs.setdefault(fa, 0)
                    rfi_funcs[fa] += 1
total = sum(rfi_funcs.values())
print(f"functions containing rfi: {len(rfi_funcs)}, rfi instructions: {total}")
big = sorted(rfi_funcs.items(), key=lambda kv: -kv[1])[:8]
for fa, n in big:
    print(f"  {fa:08X}: {n} rfi")

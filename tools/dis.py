#!/usr/bin/env python3
"""Dump Gekko instructions from build/main.dol at guest addresses.

`python3 tools/dis.py 80179974 [count]` prints [count] instruction words from that
address, each decoded with the recompiler's own ppc module, so the bytes are exactly
what the translator saw. The DOL's text sections are contiguous in the file at
(addr - section_addr + file_offset).
"""
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "vendor/gcn-recomp/recomp"))

import dol  # noqa: E402  (the recompiler's DOL reader)


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    addr = int(sys.argv[1], 16)
    count = int(sys.argv[2], 0) if len(sys.argv) > 2 else 12
    d = dol.Dol(ROOT / "build/main.dol")
    for pc in d.text_sections():
        start, size, off = pc
        if start <= addr < start + size:
            for k in range(count):
                a = addr + 4 * k
                if a >= start + size:
                    break
                i = struct.unpack_from(">I", d.data, off + (a - start))[0]
                print(f"{a:08X}  {i:08X}")
            return 0
    print(f"{addr:08X} is not in a text section")
    return 1


if __name__ == "__main__":
    sys.exit(main())

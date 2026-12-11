#!/usr/bin/env python3
"""Regression test for the orphan-entry analysis, using a synthetic DOL.

A function the game calls only through a run-time-built pointer is invisible to the
static seeds (entry, `bl` targets, data pointers, materialised addresses). Its prologue
follows the preceding function's `blr`, but the gap pass cannot split there if any other
path in the containing function reaches past it -- which is how 80152780 stayed inside
fn_80152658 and the intro movie died with `call_indirect: no function`.

This builds a DOL where exactly that happens: a branch at 80003108 jumps over the
prologue at 80003114 to 8000311C, and 8000311C branches past the empty function at
80003120, so the reachable extent covers the whole section and find_functions.py must
fold both into the function at 80003100. The test then checks that
find_orphan_entries.py writes 80003114 (a prologue) and 80003120 (a lone blr, the empty
virtual function 801527A8 was), and that recomp.py makes both real entries (cases in the
containing body). No game data or host toolchain is needed.

    python3 tools/test_orphan_entries.py
"""
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FIND_FUNCTIONS = ROOT / "analysis/find_functions.py"
FIND_ORPHANS = ROOT / "analysis/find_orphan_entries.py"
RECOMP = ROOT / "vendor/gcn-recomp/recomp/recomp.py"

TEXT_ADDR = 0x80003100
ORPHAN = 0x80003114      # a frame prologue nothing seeds
EMPTY = 0x80003120      # a lone blr, an empty virtual function
NOP = 0x60000000
BLR = 0x4E800020

WORDS = {
    0x80003100: 0x2C030000,  # cmpwi   r3,0
    0x80003104: 0x4182000C,  # beq     0x80003110
    0x80003108: 0x48000014,  # b       0x8000311C  (skips the prologue)
    0x8000310C: BLR,         # dead
    0x80003110: 0x4800000C,  # b       0x8000311C
    ORPHAN:     0x9421FFF8,  # stwu    r1,-8(r1)  <- the function start nothing seeds
    0x80003118: BLR,
    0x8000311C: 0x48000008,  # b       0x80003124  (skips the empty function)
    EMPTY:      BLR,         # an empty function, called only through a pointer
    0x80003124: BLR,
}


def make_dol(path):
    """A DOL with one text section holding WORDS, everything else empty."""
    text = bytearray(NOP.to_bytes(4, "big") * 0x20)
    for addr, word in WORDS.items():
        off = addr - TEXT_ADDR
        text[off:off + 4] = word.to_bytes(4, "big")
    offs = [0x100] + [0] * 17
    addrs = [TEXT_ADDR] + [0] * 17
    sizes = [len(text)] + [0] * 17
    hdr = struct.pack(">18I", *offs) + struct.pack(">18I", *addrs) + \
          struct.pack(">18I", *sizes) + struct.pack(">3I", 0, 0, TEXT_ADDR)
    hdr += bytes(0x100 - len(hdr))
    path.write_bytes(hdr + text)


GAP_TEXT = 0x80003100     # a one-instruction text section
GAP_DATA = 0x80003200     # a data section holding a function the linker left there
GAP_FN = 0x80003200


def make_dol_gap(path):
    """A DOL whose text is one `blr` and whose data section holds a real function.

    The function at GAP_DATA (mflr r0; blr) is code, but it is not inside any text
    section, so no seed can place it. It stands in for 800034A0 of the real DOL, which
    fn_80196ED0 calls indirectly and which stopped a build with
    `call_indirect: no function at 800034A0`.
    """
    text = BLR.to_bytes(4, "big")
    data = bytearray(0x40)
    data[0:4] = (0x7C0802A6).to_bytes(4, "big")  # mflr r0
    data[4:8] = BLR.to_bytes(4, "big")
    offs = [0x100, 0, 0, 0, 0, 0, 0, 0x100 + len(text)] + [0] * 10
    addrs = [GAP_TEXT, 0, 0, 0, 0, 0, 0, GAP_DATA] + [0] * 10
    sizes = [len(text), 0, 0, 0, 0, 0, 0, len(data)] + [0] * 10
    hdr = struct.pack(">18I", *offs) + struct.pack(">18I", *addrs) + \
          struct.pack(">18I", *sizes) + struct.pack(">3I", 0, 0, GAP_TEXT)
    hdr += bytes(0x100 - len(hdr))
    path.write_bytes(hdr + text + bytes(data))


def run(script, *args):
    r = subprocess.run([sys.executable, str(script), *map(str, args)],
                       capture_output=True, text=True)
    if r.returncode:
        print(r.stdout + r.stderr, file=sys.stderr)
        sys.exit(f"{script.name} failed on the synthetic DOL")
    return r.stdout + r.stderr


def main():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        dol, syms = tmp / "main.dol", tmp / "symbols.txt"
        entries, gen, tables = tmp / "entries.txt", tmp / "gen", tmp / "tables"
        make_dol(dol)
        tables.mkdir()
        gen.mkdir()

        run(FIND_FUNCTIONS, dol, syms)
        symbols = syms.read_text()
        line = next(l for l in symbols.splitlines() if l.startswith("fn_80003100"))
        if "size:0x28" not in line or f"fn_{ORPHAN:08X}" in symbols or f"fn_{EMPTY:08X}" in symbols:
            print(f"expected both orphans to stay folded into fn_80003100: {line}",
                  file=sys.stderr)
            sys.exit(1)

        run(FIND_ORPHANS, dol, syms, entries)
        text = entries.read_text()
        for addr in (ORPHAN, EMPTY):
            if not re.search(rf"^{addr:08X}\s", text, re.M):
                print(f"no entry for {addr:08X}:", file=sys.stderr)
                print(text, file=sys.stderr)
                sys.exit(1)

        # The translator reads the table from its tables directory; give it this one.
        (tables / "entries.txt").write_text(text)
        run(RECOMP, dol, syms, gen, tables)
        src = "\n".join(p.read_text() for p in sorted(gen.glob("recomp_*.c")))
        for addr in (ORPHAN, EMPTY):
            if not re.search(rf"case 0x{addr:08X}u:", src):
                print(f"recomp.py did not make {addr:08X} a dispatchable entry:",
                      file=sys.stderr)
                for l in src.splitlines():
                    if "case 0x800031" in l or "body_80003100" in l:
                        print("  " + l.strip(), file=sys.stderr)
                sys.exit(1)
        print(f"ok: {ORPHAN:08X} and {EMPTY:08X} stay folded in fn_80003100 and are "
              f"dispatchable through recomp/entries.txt")

        # An extra start outside every text section: it must be placed, sized to its
        # last non-zero word, and the text function before it must still end where the
        # data begins.
        dol2, syms2 = tmp / "gap.dol", tmp / "gap_symbols.txt"
        extra = tmp / "extra.txt"
        make_dol_gap(dol2)
        extra.write_text(f"{GAP_FN:08X} fn_{GAP_FN:08X}\n")
        run(FIND_FUNCTIONS, dol2, syms2, extra)
        text = syms2.read_text()
        line = next((l for l in text.splitlines() if l.startswith(f"fn_{GAP_FN:08X}")), "")
        if "size:0x8" not in line:
            print(f"the data-gap function was not placed with its real size: {text!r}",
                  file=sys.stderr)
            sys.exit(1)
        print(f"ok: {GAP_FN:08X} in a data section is placed from the extra starts file")


if __name__ == "__main__":
    main()

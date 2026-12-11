#!/usr/bin/env python3
"""Regression test for the translator's resume points, using a synthetic DOL.

A thread the SDK stops at a call resumes at that call's return address (OSLoadContext's
rfi to the saved SRR0), which is an instruction in the middle of whatever was running,
and the recompiled code returns there through call_indirect/blr. So every call's return
site has to be an entry into its function -- for a `bl` and equally for the indirect
calls (`bctrl`, `blrl`), which set LR the same way.

This builds the smallest DOL that has both kinds of call and checks that the generated C
has an interior entry at the instruction after each: the guest from DSK's own disc is not
needed, and neither is a host toolchain.

    python3 tools/test_ret_sites.py
"""
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RECOMP = ROOT / "vendor/gcn-recomp/recomp/recomp.py"

TEXT_ADDR = 0x80003100
BL_AT = 0x80003100          # bl fn_b
BL_RET = 0x80003104         # the return site of that bl
FN_B = 0x80003140
BCTRL_AT = 0x80003140 + 4   # bctrl (a virtual call: c->lr = pc + 4)
BCTRL_RET = 0x80003148      # the return site of that bctrl
NOP = 0x60000000
BLR = 0x4E800020

WORDS = {
    0x80003100: 0x48000041,  # bl      0x80003140  (op 18, LK=1, +0x40)
    0x80003104: 0x38000001,  # li      r0,1
    0x80003108: BLR,
    0x80003140: 0x80630000,  # lwz     r3,0(r3)
    0x80003144: 0x4E800421,  # bctrl             (op 19, xo 528, LK=1)
    BCTRL_RET: 0x38000002,   # li      r0,2
    0x8000314C: BLR,
}

SYMBOLS = f"""fn_{TEXT_ADDR:08X} = .text:0x{TEXT_ADDR:08X}; // type:function size:0xC
fn_{FN_B:08X} = .text:0x{FN_B:08X}; // type:function size:0x10
"""


def make_dol(path):
    """A DOL with one text section holding WORDS, everything else empty."""
    text = bytearray(NOP.to_bytes(4, "big") * 0x40)   # 0x100 bytes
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


def main():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        dol, syms, gen = tmp / "main.dol", tmp / "symbols.txt", tmp / "gen"
        make_dol(dol)
        syms.write_text(SYMBOLS)
        gen.mkdir()
        r = subprocess.run([sys.executable, str(RECOMP), str(dol), str(syms), str(gen),
                            str(ROOT / "recomp")], capture_output=True, text=True)
        if r.returncode:
            print(r.stdout + r.stderr, file=sys.stderr)
            sys.exit("recomp.py failed on the synthetic DOL")
        src = "\n".join(p.read_text() for p in sorted(gen.glob("recomp_*.c")))

        # Either kind of dispatch is fine: a table entry ("goto L_") or an interior
        # switch case ("body_"). Both make the address a place the runtime can enter.
        missing = [f"{a:08X}" for a in (BL_RET, BCTRL_RET)
                   if not re.search(rf"case 0x{a:08X}u:", src)]
        if missing:
            print("no interior entry for the return site(s) " + ", ".join(missing),
                  file=sys.stderr)
            for line in src.splitlines():
                if "interior_" in line or "case 0x800031" in line:
                    print("  " + line.strip(), file=sys.stderr)
            sys.exit(1)
        print(f"ok: {BL_AT:08X}'s bl and {BCTRL_AT:08X}'s bctrl are both resume points")


if __name__ == "__main__":
    main()

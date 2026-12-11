#!/usr/bin/env python3
"""Write recomp/entries.txt: function entries that the static analysis cannot prove.

find_functions.py seeds function starts from the entry point, `bl` targets, code
pointers in data, addresses code materialises with lis/addi, and gaps past what a
function can reach. A function the game calls only through a pointer it builds at run
time (a vtable, a function-pointer table whose address is loaded, an OS callback) is in
none of those sets. The gap pass would find the prologue after the preceding `blr`, but
it stops only at the *highest* instruction reachable from the function's start: as soon
as any other path in the containing function reaches past the orphan, the boundary is
invisible and the two functions stay one symbol span.

The rule here is deliberately narrow -- a callable start that no path can fall into:

    the instruction is `stwu r1,-N(r1)` or `stdu r1,-N(r1)`, or the pair
    `mflr r0; stw r0,4(r1)` (the Gekko stack-frame save a leaf does not have), or it is
    a lone `blr`/`bctr` (an empty virtual function), or an unconditional `b` (a tail-call
    thunk), and
    the instruction before it cannot fall through (blr, b, bctr, rfi, padding), and
    the address is not already a function start in symbols.txt.

A prologue restates the stack frame, so a compiler never emits one in the middle of a
function: after a terminator it is a boundary, however control reaches it. The same holds
for a lone terminator or a bare branch -- they are complete (if tiny) functions. This is a
*metadata* pass, not a split: writing the address to recomp/entries.txt makes recomp.py
add it as an entry of the function that contains it (an entry switch case, an interior
dispatcher slot and a dispatch-table wrapper), which leaves the original instruction
stream and the containing function's symbol size alone.

    find_orphan_entries.py <main.dol> <symbols.txt> <out entries.txt>

Only addresses (third-party-free metadata) are written; no generated code. The first
one found this way, 80152780, stopped the 2026-12-09 build with
`call_indirect: no function` when the intro movie's player called it from the return
site at 80170694; 801527A8, an empty virtual destructor, was the next. Prints counts
only, like find_functions.py.
"""
import bisect
import re
import sys
import os

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'vendor', 'gcn-recomp', 'recomp'))
from dol import Dol  # noqa: E402
import ppc  # noqa: E402

MFLR_R0 = 0x7C0802A6   # mflr r0, the first instruction of a frame that saves LR


def load_starts(path):
    """`name = section:0xADDR; // type:function size:0xN` -> [(addr, size, name)]"""
    out = []
    pat = re.compile(r'^(\S+) = \S+:0x([0-9A-Fa-f]+); // type:function size:0x([0-9A-Fa-f]+)')
    for line in open(path):
        m = pat.match(line)
        if m:
            out.append((int(m.group(2), 16), int(m.group(3), 16), m.group(1)))
    return sorted(out)


def main():
    dol_path, symbols_path, out_path = sys.argv[1:4]
    d = Dol(dol_path)
    texts = sorted((a, a + s) for a, s, _ in d.text_sections())

    words = {}
    for a, e in texts:
        for pc in range(a, e, 4):
            words[pc] = d.read32(pc)

    def branch(pc):
        return ppc.decode_branch(pc, words[pc])

    def terminates(pc):
        """Control cannot fall through the instruction at pc (find_functions.py's rule)."""
        w = words.get(pc)
        if w is None or w == 0:
            return True
        if (w >> 26) == 19 and ((w >> 1) & 0x3FF) == 50:  # rfi
            return True
        br = branch(pc)
        if br is None or br.cond is not None or br.ctr_dec:
            return False
        return br.kind in ('blr', 'bctr', 'b') and not br.link

    def prologue(pc):
        """The name of the prologue instruction at pc, or None."""
        w = words.get(pc)
        if w is None:
            return None
        op, rd, ra = w >> 26, (w >> 21) & 31, (w >> 16) & 31
        if op == 37 and rd == 1 and ra == 1:      # stwu r1,-N(r1)
            return 'stwu'
        if op == 62 and rd == 1 and ra == 1:      # stdu r1,-N(r1)
            return 'stdu'
        if w == MFLR_R0:
            n = words.get(pc + 4, 0)
            if (n >> 26) == 36 and ((n >> 21) & 31) == 0 and ((n >> 16) & 31) == 1 \
                    and ppc.sx16(n) == 4:         # stw r0,4(r1)
                return 'mflr'
        return None

    funcs = load_starts(symbols_path)
    starts = {a for a, _, _ in funcs}
    spans = [a for a, _, _ in funcs]

    def containing(pc):
        k = bisect.bisect_right(spans, pc) - 1
        if k < 0:
            return None
        a, size, name = funcs[k]
        return (a, size, name) if pc < a + size else None

    out = []
    for pc in sorted(words):
        if pc in starts or not terminates(pc - 4):
            continue
        kind = prologue(pc)
        if kind is not None:
            desc = f'orphan {kind} prologue'
        else:
            w = words[pc]
            br = branch(pc)
            if w == 0x4E800020:
                desc = 'orphan empty function (blr)'
            elif w == 0x4E800420:
                desc = 'orphan empty function (bctr)'
            elif br is not None and br.kind == 'b' and not br.link and br.cond is None:
                desc = 'orphan tail thunk (b)'
            else:
                continue
        g = containing(pc)
        where = f'{g[2]}+0x{pc - g[0]:X}' if g else 'no function'
        prev = words.get(pc - 4, 0)
        if prev == 0x4E800020:
            why = 'blr'
        elif prev == 0x4E800420:
            why = 'bctr'
        elif prev == 0 or prev == 0x60000000:
            why = 'padding'
        elif (prev >> 26) == 19 and ((prev >> 1) & 0x3FF) == 50:
            why = 'rfi'
        elif (br := branch(pc - 4)) is not None and br.kind == 'b':
            why = 'b'
        else:
            why = f'0x{prev:08X}'
        out.append((pc, f'{desc} after {why}, inside {where}'))

    header = '''# Callable function entries that the static analysis cannot prove. Each is directly
# after an instruction control cannot fall through, so it is a function boundary that
# find_functions.py folded into the preceding function: nothing in the code -- no bl,
# no data pointer, no lis/addi pair -- names it, and a gap cannot prove it because some
# other path in the containing function reaches past it. Three shapes are listed: a
# frame prologue (stwu/stdu r1, or mflr r0 + stw r0,4(r1)), a lone terminator (an empty
# virtual function), and a bare unconditional b (a tail-call thunk).
#
# The game calls these through pointers it builds at run time. The first boot into the
# intro movie stopped at 80152780 (called from the return site at 80170694) with
# "call_indirect: no function", then at 801527A8 (from 801706D4); the rest are the same
# shapes, so the next virtual call the intro does not reach is covered too.
#
# Format: ADDR [reason]. recomp.py adds each as an entry point to the function that
# contains it (a case in that function's entry switch, an interior dispatcher slot and
# a dispatch-table wrapper). The original machine code does not change.
#
# Regenerate with analysis/find_orphan_entries.py after re-running find_functions.py.
'''
    lines = [header]
    for pc, why in out:
        lines.append(f'{pc:08X} {why}\n')
    open(out_path, 'w', newline='\n').write(''.join(lines))
    print(f'{len(out)} orphan entries written to {out_path}')


if __name__ == '__main__':
    main()

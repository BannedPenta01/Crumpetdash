#!/usr/bin/env python3
"""Read the OSContext a crash RAM dump (GCN_RAM_DUMP) holds: the current-context
pointer, its GPRs of interest, SRR0/SRR1 and the state flags. `python3 tools/ctx.py
<ram.bin> [ctx_addr_hex]` — without an address it reads 0x800000D4."""
import struct
import sys

data = open(sys.argv[1], 'rb').read()
ctx = int(sys.argv[2], 16) if len(sys.argv) > 2 else struct.unpack_from('>I', data, 0xD4)[0]
print(f'OSCurrentContext = {ctx:08X}')
off = ctx & 0x3FFFFFFF
gprs = struct.unpack_from('>32I', data, off)
for i in range(32):
    if gprs[i]:
        print(f'  r{i:<2} = {gprs[i]:08X}')
print(f'  lr   = {struct.unpack_from("I", data, off+0x84)[0]:08X}')
print(f'  ctr  = {struct.unpack_from("I", data, off+0x88)[0]:08X}')
print(f'  srr0 = {struct.unpack_from("I", data, off+0x198)[0]:08X}')
print(f'  srr1 = {struct.unpack_from("I", data, off+0x19C)[0]:08X}')
print(f'  mode = {struct.unpack_from("H", data, off+0x1A0)[0]:04X}')
print(f'  state= {struct.unpack_from("H", data, off+0x1A2)[0]:04X}')

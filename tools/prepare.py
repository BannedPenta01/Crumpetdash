#!/usr/bin/env python3
"""Analyze and statically recompile a supplied SuperSlam G2RE52 disc image.

No disc contents are written into the source tree. Generated DOL/C files belong in
an ignored build directory and must not be distributed.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "vendor/gcn-recomp/recomp"))
sys.path.insert(0, str(ROOT / "analysis"))

import rvz  # noqa: E402


def be32(data, offset):
    return struct.unpack_from(">I", data, offset)[0]


class RvzDisc:
    """Random-access reader for the raw-data ranges of a GameCube RVZ image."""
    def __init__(self, path):
        self.file = open(path, "rb")
        h1 = self.file.read(rvz.H1_SIZE)
        if h1[:4] != rvz.RVZ_MAGIC:
            raise ValueError("only Dolphin RVZ GameCube images are supported")
        h2_size = be32(h1, 0x0C)
        self.iso_size = struct.unpack_from(">Q", h1, 0x24)[0]
        h2 = self.file.read(h2_size)
        disc_type, comp, _level, self.chunk = struct.unpack_from(">IIiI", h2)
        if disc_type != 1 or be32(h2, 0x90):
            raise ValueError("the image is not an unpartitioned GameCube disc")
        self.header = h2[0x10:0x90]
        n_raw, raw_off, raw_size = struct.unpack_from(">IQI", h2, 0xB4)
        n_groups, group_off, group_size = struct.unpack_from(">IQI", h2, 0xC4)
        props = h2[0xD5:0xD5 + h2[0xD4]]
        self.decompress = rvz._Decompressor(comp, props)
        raw_data = self.decompress(self._at(raw_off, raw_size))
        self.ranges = [struct.unpack_from(">QQII", raw_data, i * 24)
                       for i in range(n_raw)]
        group_data = self.decompress(self._at(group_off, group_size))
        self.groups = [struct.unpack_from(">III", group_data, i * 12)
                       for i in range(n_groups)]

    def _at(self, offset, size):
        self.file.seek(offset)
        data = self.file.read(size)
        if len(data) != size:
            raise ValueError("truncated RVZ image")
        return data

    def _range(self, offset):
        for entry in self.ranges:
            start, size, first, count = entry
            base = start - start % rvz.BLOCK
            end = start + size
            if base <= offset < end:
                return base, end, first + (offset - base) // self.chunk
        raise ValueError(f"disc offset {offset:#x} is not present in RVZ raw data")

    def read(self, offset, size):
        if offset < 0 or size < 0:
            raise ValueError("disc reads need nonnegative offset and size")
        out = bytearray()
        while size:
            base, end, index = self._range(offset)
            group_start = base + ((offset - base) // self.chunk) * self.chunk
            group_len = min(self.chunk, end - group_start)
            pos = offset - group_start
            amount = min(size, group_len - pos)
            if amount <= 0:
                raise ValueError("invalid RVZ raw-data range")
            off4, stored_size, packed_size = self.groups[index]
            compressed = bool(stored_size & 0x80000000)
            stored_size &= 0x7FFFFFFF
            if not stored_size:
                data = bytes(group_len)
            else:
                data = self._at(off4 * 4, stored_size)
                if compressed:
                    data = self.decompress(data)
                if packed_size:
                    data = rvz._unpack_rvz(data, group_len, group_start)
            if pos + amount > len(data):
                raise ValueError("invalid RVZ group length")
            out += data[pos:pos + amount]
            offset += amount
            size -= amount
        return bytes(out)


def parse_fst(data):
    """Return file metadata with full paths and original FST entry indices.

    File entries do not carry their parent index. Their parent is the innermost
    preceding directory whose end index contains them; only directory entries
    store an explicit parent in their offset field.
    """
    if len(data) < 12:
        raise ValueError("truncated GameCube FST")
    count = be32(data, 8)
    string_base = count * 12
    if not count or string_base > len(data):
        raise ValueError("invalid GameCube FST entry count")
    names = []
    for i in range(count):
        flags = data[i * 12]
        name_off = int.from_bytes(data[i * 12 + 1:i * 12 + 4], "big")
        offset, size = struct.unpack_from(">II", data, i * 12 + 4)
        start = string_base + name_off
        if start >= len(data):
            raise ValueError(f"invalid name in GameCube FST entry {i}")
        end = data.find(b"\0", start)
        if end < 0:
            raise ValueError(f"unterminated name in GameCube FST entry {i}")
        name = data[start:end].decode("ascii", "replace")
        names.append((name, bool(flags), offset, size))
    if not names[0][1] or names[0][3] != count:
        raise ValueError("invalid GameCube FST root directory")

    paths = [""] * count
    parents = [None] * count
    directories = [(0, count)]
    for i in range(1, count):
        while directories and i >= directories[-1][1]:
            directories.pop()
        if not directories:
            raise ValueError(f"GameCube FST entry {i} is outside the root directory")
        parent, _end = directories[-1]
        name, directory, offset, size = names[i]
        parents[i] = parent
        paths[i] = (paths[parent] + "/" if paths[parent] else "") + name
        if directory:
            if offset != parent or not i < size <= count:
                raise ValueError(f"invalid GameCube FST directory entry {i}")
            directories.append((i, size))

    return [dict(path=paths[i], directory=False, offset=entry[2], size=entry[3], index=i)
            for i, entry in enumerate(names) if i and not entry[1]]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("image", type=Path)
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build")
    parser.add_argument("--skip-recomp", action="store_true")
    args = parser.parse_args()
    disc = RvzDisc(args.image)
    disc_id = disc.header[:6].decode("ascii")
    title = disc.header[0x20:0x60].split(b"\0", 1)[0].decode("ascii", "replace")
    if disc_id != "G2RE52":
        raise SystemExit(f"unsupported disc {disc_id}; this test targets only G2RE52")
    header = disc.read(0, 0x2440)
    dol_offset, fst_offset, fst_size = struct.unpack_from(">III", header, 0x420)
    fst = disc.read(fst_offset, fst_size)
    files = parse_fst(fst)
    dol_header = disc.read(dol_offset, 0x100)
    offsets = struct.unpack(">18I", dol_header[:0x48])
    sizes = struct.unpack(">18I", dol_header[0x90:0xD8])
    dol_size = max(o + s for o, s in zip(offsets, sizes) if s)
    dol_data = disc.read(dol_offset, dol_size)
    args.build_dir.mkdir(parents=True, exist_ok=True)
    dol_path = args.build_dir / "main.dol"
    dol_path.write_bytes(dol_data)
    digest = hashlib.sha1(dol_data).hexdigest()
    info = dict(disc_id=disc_id, title=title, iso_size=disc.iso_size,
                dol_offset=dol_offset, dol_size=dol_size, dol_sha1=digest,
                fst_offset=fst_offset, fst_size=fst_size, files=files)
    (args.build_dir / "disc-info.json").write_text(json.dumps(info, indent=2) + "\n")
    print(f"Disc: {title} [{disc_id}], {disc.iso_size} bytes")
    print(f"DOL: {dol_size} bytes at {dol_offset:#x}, SHA-1 {digest}")
    print(f"FST: {len(files)} files")
    print("Largest files:")
    for entry in sorted(files, key=lambda f: f["size"], reverse=True)[:12]:
        print(f"  {entry['size']:10d}  {entry['path']}")
    (ROOT / "recomp/DOL_SHA1").write_text(digest + "\n")
    if args.skip_recomp:
        return
    import find_functions
    import find_sdk
    old_argv = sys.argv
    sys.argv = ["find_functions.py", str(dol_path), str(ROOT / "analysis/symbols.txt"),
                str(ROOT / "analysis/extra_symbols.txt")]
    try:
        find_functions.main()
    finally:
        sys.argv = old_argv
    sys.argv = ["find_sdk.py", str(dol_path), str(ROOT / "analysis/symbols.txt")]
    try:
        find_sdk.main()
    finally:
        sys.argv = old_argv
    # Prologue-shaped starts no seed reaches (run-time-built pointers): written as the
    # translator's explicit entry table, not as symbols, so the containing function keeps
    # its size and the entry is a case in its dispatcher. Needs the final symbols.txt.
    import find_orphan_entries
    sys.argv = ["find_orphan_entries.py", str(dol_path),
                str(ROOT / "analysis/symbols.txt"), str(ROOT / "recomp/entries.txt")]
    try:
        find_orphan_entries.main()
    finally:
        sys.argv = old_argv


if __name__ == "__main__":
    main()

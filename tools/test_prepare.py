#!/usr/bin/env python3
"""Source-only unit tests for GameCube FST parsing; no game data required."""
import os
import sys

# This directory goes last, not first: as sys.path[0] (where Python puts a script's own
# directory) tools/dis.py shadows the standard library's dis module, and importing
# unittest, which reaches inspect, dies with AttributeError: no attribute
# 'COMPILER_FLAG_NAMES'. So the fix runs before unittest is imported, and appending the
# directory afterwards still finds prepare.py.
_HERE = os.path.dirname(os.path.abspath(__file__))
if sys.path and os.path.abspath(sys.path[0] or ".") == _HERE:
    del sys.path[0]
sys.path.append(_HERE)

import struct  # noqa: E402
import unittest  # noqa: E402

from prepare import parse_fst  # noqa: E402


def make_fst(entries, names):
    """Build an FST from (name, is_directory, offset, size/index) tuples."""
    strings = bytearray()
    table = bytearray()
    for name, directory, offset, size in entries:
        name_offset = len(strings) if name else 0
        if name:
            if name not in names:
                names[name] = name_offset
                strings += name.encode("ascii") + b"\0"
        table.append(int(directory))
        table += names.get(name, 0).to_bytes(3, "big")
        table += struct.pack(">II", offset, size)
    return bytes(table + strings)


class FstTests(unittest.TestCase):
    def test_preserves_nested_paths_duplicates_and_indices(self):
        # root
        #   en/                  entries 2..5
        #     VOICE.DAT          entry 2
        #     fr/                entries 4..5
        #       VOICE.DAT        entry 4
        #   fr/                  entries 6..7
        #     VOICE.DAT          entry 6
        entries = [
            ("", True, 0, 7),
            ("en", True, 0, 5),
            ("VOICE.DAT", False, 0x1000, 10),
            ("fr", True, 1, 5),
            ("VOICE.DAT", False, 0x2000, 20),
            ("fr", True, 0, 7),
            ("VOICE.DAT", False, 0x3000, 30),
        ]
        files = parse_fst(make_fst(entries, {}))
        self.assertEqual(
            [(f["index"], f["path"], f["offset"], f["size"]) for f in files],
            [
                (2, "en/VOICE.DAT", 0x1000, 10),
                (4, "en/fr/VOICE.DAT", 0x2000, 20),
                (6, "fr/VOICE.DAT", 0x3000, 30),
            ],
        )
        self.assertTrue(all(not f["directory"] for f in files))

    def test_rejects_bad_directory_parent(self):
        entries = [("", True, 0, 2), ("bad", True, 1, 2)]
        with self.assertRaisesRegex(ValueError, "directory entry 1"):
            parse_fst(make_fst(entries, {}))

    def test_rejects_truncated_table(self):
        with self.assertRaisesRegex(ValueError, "entry count"):
            parse_fst(struct.pack(">III", 0, 0, 100))


if __name__ == "__main__":
    unittest.main()

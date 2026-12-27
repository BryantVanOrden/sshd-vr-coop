#!/usr/bin/env python3
r"""Give every used game file of a save folder <hearts> hearts, full (health capacity and current health, 4 units a heart; CRC fixed). For scripted fights:
a Link who stands still next to a boss lives a few seconds on 6 hearts.   python -I sshd/tools/saves/set_hearts.py <folder with save_0> <hearts>
Edits the folder in place (work on a copy; saves are never committed)."""
import os, struct, sys, zlib
p = os.path.join(sys.argv[1], "save_0", "wiiking2.sav"); n = int(sys.argv[2]) * 4
b = bytearray(open(p, "rb").read())
for k in range(4):
    s = 0x20 + k * 0x53C0
    if b[s + 0x53AD]: continue
    print("file %d: capacity %d -> %d, current %d -> %d" % (k, struct.unpack_from("<H", b, s + 0x5302)[0], n, struct.unpack_from("<H", b, s + 0x5306)[0], n))
    struct.pack_into("<H", b, s + 0x5302, n); struct.pack_into("<H", b, s + 0x5306, n)
    rec = 0x1D9B0 + k * 0x118
    struct.pack_into("<I", b, s + 0x53BC, zlib.crc32(bytes(b[s:s + 0x53BC]) + bytes(0x2238) + bytes(b[rec:rec + 0x118])) & 0xFFFFFFFF)
open(p, "wb").write(b)

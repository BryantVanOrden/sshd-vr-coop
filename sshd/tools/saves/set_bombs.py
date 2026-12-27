#!/usr/bin/env python3
r"""Give every used game file of a save folder the Bomb Bag and <n> bombs (item flag u16 +0x9EC mask 0x0004, ammo 7 bits at +0x0A62 bit 7; CRC fixed; offsets from
wii2hd.py / the save editor's inventory fields). For the Scaldera tests.   python -I sshd/tools/saves/set_bombs.py <folder with save_0> [n=10]
Edits the folder in place (work on a copy; saves are never committed)."""
import os, struct, sys, zlib
p = os.path.join(sys.argv[1], "save_0", "wiiking2.sav"); n = int(sys.argv[2]) if len(sys.argv) > 2 else 10
b = bytearray(open(p, "rb").read())
for k in range(4):
    s = 0x20 + k * 0x53C0
    if b[s + 0x53AD]: continue
    struct.pack_into("<H", b, s + 0x9EC, struct.unpack_from("<H", b, s + 0x9EC)[0] | 0x0004)
    a = struct.unpack_from("<H", b, s + 0xA62)[0]
    struct.pack_into("<H", b, s + 0xA62, (a & ~(0x7F << 7)) | ((n & 0x7F) << 7))
    rec = 0x1D9B0 + k * 0x118
    struct.pack_into("<I", b, s + 0x53BC, zlib.crc32(bytes(b[s:s + 0x53BC]) + bytes(0x2238) + bytes(b[rec:rec + 0x118])) & 0xFFFFFFFF)
    print("file %d: Bomb Bag, %d bombs" % (k, n))
open(p, "wb").write(b)

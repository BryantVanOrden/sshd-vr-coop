#!/usr/bin/env python3
r"""Give a co-op player's save what the partner's save has and theirs lacks: named item flags and counters, health capacity, rupees. Nothing is ever lowered.
   python -I sshd/tools/saves/give_items.py <main.img> <theirs.sav> <partner.sav> <out.sav> --items 71,199 --counters 508,489 --hearts --rupees [--story 849]
Item flags and counters are read through the game's own table (2 bytes a flag: word, shift << 4 | bits - 1), found in the decompressed main image. Every used game file
is changed, its CRC made right, and its saved time put a minute later, so that a guest's fetch prefers this file to the older record at the host (coop-world-save.md).
Saves and images are never committed."""
import argparse, struct, zlib
SIZE, FIRST, ITEMS, STORY = 0x53C0, 0x20, 0x9E4, 0x8E4
ap = argparse.ArgumentParser()
for a in ("img", "theirs", "partner", "out"): ap.add_argument(a)
ap.add_argument("--items", default=""); ap.add_argument("--counters", default=""); ap.add_argument("--story_bits", default="", help="bit numbers inside the story words")
ap.add_argument("--hearts", action="store_true"); ap.add_argument("--rupees", action="store_true")
o = ap.parse_args()
img, b, p = open(o.img, "rb").read(), bytearray(open(o.theirs, "rb").read()), open(o.partner, "rb").read()
ids = lambda s: [int(x) for x in s.split(",") if x]
def table():
    i, hits = -1, []
    while (i := img.find(b"\x3f\x76", i + 1)) >= 0:   # flag 499 (bombs); checked with flag 92 (Bomb Bag)
        if i >= 998 and img[i - 998 + 184:i - 998 + 186] == b"\x04\x20": hits.append(i - 998)
    if len(hits) != 1: raise SystemExit("the item flag table was not found once: %s" % hits)
    return hits[0]
T = table()
def place(n):
    w, sb = img[T + 2 * n], img[T + 2 * n + 1]
    if w > 63: raise SystemExit("flag %d has no place" % n)
    return ITEMS + 2 * w, sb >> 4, (2 << (sb & 15)) - 1
def get(s, at, n): off, sh, m = place(n); return struct.unpack_from("<H", s, at + off)[0] >> sh & m
def put(at, n, v):
    off, sh, m = place(n)
    x = struct.unpack_from("<H", b, at + off)[0]
    struct.pack_into("<H", b, at + off, x & ~(m << sh) | (v & m) << sh)
used = [FIRST + k * SIZE for k in range(4) if not p[FIRST + k * SIZE + 0x53AD]]
src = max(used, key=lambda s: struct.unpack_from("<q", p, s + 8)[0])   # the partner's newest file
for k in range(4):
    s = FIRST + k * SIZE
    if b[s + 0x53AD]: continue
    rec = 0x1D9B0 + k * 0x118
    crc = lambda: zlib.crc32(bytes(b[s:s + 0x53BC]) + bytes(0x2238) + bytes(b[rec:rec + 0x118])) & 0xFFFFFFFF
    if crc() != struct.unpack_from("<I", b, s + 0x53BC)[0]: raise SystemExit("file %d: its checksum is wrong before any change" % k)
    done = []
    for n in ids(o.items) + ids(o.counters) + ([501] if o.rupees else []):
        old, new = get(b, s, n), get(p, src, n)
        if new > old: put(s, n, new), done.append("#%d %d -> %d" % (n, old, new))
    for n in ids(o.story_bits):
        off = s + STORY + n // 16 * 2
        x = struct.unpack_from("<H", b, off)[0]
        if not x >> n % 16 & 1: struct.pack_into("<H", b, off, x | 1 << n % 16), done.append("story bit %d" % n)
    if o.hearts:
        cap, new = struct.unpack_from("<H", b, s + 0x5302)[0], struct.unpack_from("<H", p, src + 0x5302)[0]
        if new > cap: struct.pack_into("<H", b, s + 0x5302, new), struct.pack_into("<H", b, s + 0x5306, new), done.append("hearts %g -> %g" % (cap / 4, new / 4))
    if done:
        struct.pack_into("<q", b, s + 8, struct.unpack_from("<q", b, s + 8)[0] + 60)
        struct.pack_into("<I", b, s + 0x53BC, crc())
    print("file %d: %s" % (k, "; ".join(done) or "nothing to give"))
open(o.out, "wb").write(b)

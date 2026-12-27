#!/usr/bin/env python3
r"""Set the item on the B button (the equipped B-wheel item, u8 at file +0x53AE: save_file.h equipped_b_item) of every used game file of a save folder; CRC fixed.
   python -I sshd/tools/saves/set_equip.py <folder with save_0> [bombs|bow|clawshots|beetle|slingshot|gust|whip|net | 0..8]     (no item named: prints the current one)
The numbers are NOT the B-wheel slot order: 0 bombs, 1 Bow, 2 Clawshots (unchecked), 3 Beetle, 4 Slingshot, 5 Gust Bellows, 6 Whip, 7 unused, 8 Bug Net (unchecked). Edits the folder in place (work on a copy; saves are never committed)."""
import os, struct, sys, zlib
NAMES = ["bombs", "bow", "clawshots", "beetle", "slingshot", "gust", "whip", "unused7", "net"]   # by pictures from the headsets: 0, 1, 3, 4, 5, 6 seen (HUD icon and the item); 2 = Clawshots and 8 = Bug Net are NOT yet checked by a picture of the item (8 shows the net's icon); 7 shows an empty icon; 11 was read in new-game saves
p = os.path.join(sys.argv[1], "save_0", "wiiking2.sav")
want = None
if len(sys.argv) > 2: want = NAMES.index(sys.argv[2]) if sys.argv[2] in NAMES else int(sys.argv[2])
b = bytearray(open(p, "rb").read())
for k in range(4):
    s = 0x20 + k * 0x53C0
    if b[s + 0x53AD]: continue
    cur = b[s + 0x53AE]
    if want is None: print("file %d: B item %d (%s)" % (k, cur, NAMES[cur] if cur < len(NAMES) else "?")); continue
    b[s + 0x53AE] = want
    rec = 0x1D9B0 + k * 0x118
    struct.pack_into("<I", b, s + 0x53BC, zlib.crc32(bytes(b[s:s + 0x53BC]) + bytes(0x2238) + bytes(b[rec:rec + 0x118])) & 0xFFFFFFFF)
    print("file %d: B item %d (%s) -> %d (%s)" % (k, cur, NAMES[cur] if cur < len(NAMES) else "?", want, NAMES[want]))
if want is not None: open(p, "wb").write(b)

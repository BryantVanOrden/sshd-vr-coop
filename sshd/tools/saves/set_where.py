#!/usr/bin/env python3
r"""Copy a save folder and change where its used game files load (stage / room / entrance / forced layer), or check saves.
  python -I sshd/tools/saves/set_where.py <source folder with save_0> <out folder> <stage> [room] [entrance] [layer]
  python -I sshd/tools/saves/set_where.py --check <folder with save_0> [more folders ...]
Every used file (0-2 = File 1-3, 3 = autosave) gets the same place; CRCs are fixed ("-" keeps a value). Offsets:
sshd/docs/save-format.md and wii2hd.py set_where of the saves branch (t1 and t3 copies). Saves are never committed.

The stage and the ROOM are checked against the game's own stage archive (romfs Stage/<stage>/NX/<stage>_stg_l0.arc.LZ,
rarc/<stage>_rNN.arc): a room the stage does not have makes the game crash while it loads (dRoom_c binds a null
g3d/room.brres: the "B200 room 0" crash; B200 only has rooms 4 and 10). The entrance is checked against
the room's PLY list. A bad room or entrance is refused (--force writes it anyway). When an entrance is given, the
"start at the entrance" flag is set, so Link does not start at the old stage's saved position. ROMFS=<romfs folder> overrides extracted/romfs."""
import os, shutil, struct, sys, zlib
ROMFS = os.environ.get("ROMFS", "extracted/romfs")

def lz11(d):
    n = int.from_bytes(d[1:4], "little"); o = bytearray(); i = 4
    if n == 0: n = int.from_bytes(d[4:8], "little"); i = 8  # (files of 16 MB and more)
    while len(o) < n:
        f = d[i]; i += 1
        for b in range(8):
            if len(o) >= n: break
            if f & (0x80 >> b):
                a = d[i]; t = a >> 4
                if t == 0: ln = ((a & 15) << 4 | d[i + 1] >> 4) + 0x11; disp = (d[i + 1] & 15) << 8 | d[i + 2]; i += 3
                elif t == 1: ln = ((a & 15) << 12 | d[i + 1] << 4 | d[i + 2] >> 4) + 0x111; disp = (d[i + 2] & 15) << 8 | d[i + 3]; i += 4
                else: ln = t + 1; disp = (a & 15) << 8 | d[i + 1]; i += 2
                p = len(o) - disp - 1
                for k in range(ln): o.append(o[p + k])
            else: o.append(d[i]); i += 1
    return bytes(o)

def u8_files(d):
    root, = struct.unpack_from(">I", d, 4); n, = struct.unpack_from(">I", d, root + 8); st = root + n * 12; out = {}
    for k in range(n):
        e = root + k * 12; no = int.from_bytes(d[e + 1:e + 4], "big"); off, size = struct.unpack_from(">II", d, e + 4)
        if not d[e]: out[d[st + no:d.index(b"\0", st + no)].decode("latin1")] = d[off:off + size]
    return out

def room_entrances(bzs):
    """Entrance ids of a room.bzs: its PLY entries (0x18 bytes each: params, position, angles, u16 id; big endian)."""
    c, = struct.unpack_from(">H", bzs, 4); p, = struct.unpack_from(">I", bzs, 8)
    for i in range(c):
        e = p + i * 12; n, = struct.unpack_from(">H", bzs, e + 4); o, = struct.unpack_from(">I", bzs, e + 8)
        if bzs[e:e + 4] == b"PLY ": return sorted(struct.unpack_from(">H", bzs, e + o + k * 0x18 + 0x16)[0] for k in range(n))
    return []

_stages = {}
def stage_rooms(stage):
    """{room number: [entrance ids]} of a stage from its layer-0 archive (a U8 archive, LZ11 packed; rarc/<stage>_rNN.arc holds
    dat/room.bzs); None if the stage does not exist."""
    if stage in _stages: return _stages[stage]
    p = os.path.join(ROMFS, "Stage", stage, "NX", stage + "_stg_l0.arc.LZ")
    rooms = None
    if os.path.isfile(p):
        rooms = {}
        d = lz11(open(p, "rb").read())
        for name, data in (u8_files(d) if d[:4] == b"U\xaa8-" else {}).items():
            if name.startswith(stage + "_r") and name.endswith(".arc"):
                bzs = u8_files(data).get("room.bzs")
                rooms[int(name[len(stage) + 2:-4])] = room_entrances(bzs) if bzs else []
    _stages[stage] = rooms
    return rooms

def where_ok(stage, room, ent=None):
    rooms = stage_rooms(stage)
    if rooms is None: return False, "stage %s is not in %s" % (stage, os.path.join(ROMFS, "Stage"))
    if room not in rooms: return False, "stage %s has no room %d (rooms: %s)" % (stage, room, sorted(rooms))
    if ent is not None and ent not in rooms[room]: return False, "stage %s room %d has no entrance %d (entrances: %s)" % (stage, room, ent, rooms[room])
    return True, "stage %s room %d exists (rooms: %s, entrances of this room: %s)" % (stage, room, sorted(rooms), rooms[room])

def used_files(b):
    for k in range(4):
        s = 0x20 + k * 0x53C0
        if not b[s + 0x53AD]: yield k, s

def check(folders):
    bad = 0
    for f in folders:
        b = open(os.path.join(f, "save_0", "wiiking2.sav"), "rb").read()
        for k, s in used_files(b):
            stage = b[s + 0x531C:s + 0x533C].split(b"\0")[0].decode("latin1"); room = struct.unpack_from("<H", b, s + 0x5308)[0]
            atent = b[s + 0x53A9]  # 1: Link starts at the entrance, 0: at the saved position (statue saves)
            ok, why = where_ok(stage, room, b[s + 0x53A8] if atent else None)
            bad += not ok
            print("%-4s %s file %d: entrance %d (%s), %s" % ("ok" if ok else "BAD", os.path.basename(os.path.normpath(f)), k, b[s + 0x53A8],
                                                             "starts there" if atent else "starts at the saved position", why))
    return 1 if bad else 0

def main():
    a = [x for x in sys.argv[1:] if x != "--force"]; force = "--force" in sys.argv
    if a and a[0] == "--check": return check(a[1:])
    src, out, stage = a[0], a[1], a[2]
    room, ent, layer = (int(x) if x != "-" else None for x in (a[3:6] + ["-"] * 3)[:3])
    d = os.path.join(out, "save_0")
    b = bytearray(open(os.path.join(src, "save_0", "wiiking2.sav"), "rb").read())
    for k, s in used_files(b):
        r = room if room is not None else struct.unpack_from("<H", b, s + 0x5308)[0]
        ok, why = where_ok(stage, r, ent)
        if not ok and not force: print("refused:", why, "(--force to write it anyway)"); return 1
        for off in (0x531C, 0x535C):
            b[s + off:s + off + 32] = stage.encode().ljust(32, b"\0")
        if room is not None:
            struct.pack_into("<H", b, s + 0x5308, room); struct.pack_into("<h", b, s + 0x530C, room)
        if ent is not None:
            # +0x53A9 = "load at the entrance" flag: 1 = Link starts at the entrance (what the game's own autosaves have), 0 = at the saved
            # position (+0x10, statue saves). A save moved to another stage keeps the OLD stage's position, so with 0 Link starts in the void
            # and falls (B200) or is carried back (F020 -> F000).
            b[s + 0x53A8] = ent; b[s + 0x53AB] = ent; b[s + 0x53A9] = 1
        if layer is not None:
            b[s + 0x53A5] = layer; b[s + 0x53A7] = layer
        rec = 0x1D9B0 + k * 0x118
        struct.pack_into("<I", b, s + 0x53BC, zlib.crc32(bytes(b[s:s + 0x53BC]) + bytes(0x2238) + bytes(b[rec:rec + 0x118])) & 0xFFFFFFFF)
    os.makedirs(d, exist_ok=True)
    for f in os.listdir(os.path.join(src, "save_0")):
        if f != "wiiking2.sav": shutil.copy(os.path.join(src, "save_0", f), os.path.join(d, f))
    open(os.path.join(d, "wiiking2.sav"), "wb").write(b)
    print("ok", d, stage, room, ent, layer)
    return 0

if __name__ == "__main__":
    sys.exit(main())

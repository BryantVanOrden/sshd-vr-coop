#!/usr/bin/env python3
"""Wii Skyward Sword save slot (a preset from the SSWeb-Editor release) -> HD (1.0.0) wiiking2.sav.

  python -I sshd/tools/saves/wii2hd.py --editor <SSWeb-Editor.html> --list
  python -I sshd/tools/saves/wii2hd.py --editor <SSWeb-Editor.html> --preset all-dungeons-04 --name "AD04 Skyview" \
        --out <dir>            # writes <dir>/save_0/{wiiking2.sav,skip.dat}
        [--stage D100 --room 0 --entrance 0 --layer 0]   # override where Link loads

Facts used (all from docs: sshd/docs/save-format.md, the editor's published format notes, our own HD saves):
  * a game file is the same 0x53C0-byte struct on Wii (big endian) and HD (little endian); to convert, reverse each
    value in the ranges [0,0x10) x8, [0x10,0x8D4) x4, [0x8D4,0x531C) x2 and copy [0x531C,0x53BC) (strings, bytes);
  * the saved-at time (u64 at +8) is Wii ticks since 2000 (60.75 MHz) on Wii, Unix seconds on HD;
  * HD slot k lives at 0x20 + k*0x53C0; CRC32 at +0x53BC over slot data + its 0x2238-byte extra block (0x14FB0 + k*0x2238)
    + its 0x118-byte record (0x1D9B0 + k*0x118); header version u32 at 0x1C (43 = 1.0.0, 44 = 1.0.1).
The preset json is read as DATA (never executed). No code of the editor is used; this is our own implementation.
"""
import argparse, json, os, random, re, struct, sys, time, uuid, zlib

SLOT_OFF, SLOT_STRIDE, SLOT_DATA = 0x20, 0x53C0, 0x53BC
EXTRA_OFF, EXTRA_SIZE = 0x14FB0, 0x2238
REC_OFF, REC_SIZE = 0x1D9B0, 0x118
SKIP_OFF, SKIP_SIZE = 0x14F20, 0x24
FILE_SIZE = 0x1DE20
UNITS = [(0x0000, 0x0010, 8), (0x0010, 0x08D4, 4), (0x08D4, 0x531C, 2)]
WII_EPOCH_2000 = 946684800  # seconds from 1970 to 2000
WII_TICKS = 60750000

def num(v):
    return int(v, 16) if isinstance(v, str) and v.strip().lower().startswith("0x") else int(v)

# ---------------------------------------------------------------- editor data (read as data)
def load_defs(html_path):
    s = open(html_path, encoding="utf-8", errors="replace").read()
    i = s.index("SSWEB_EMBEDDED_DEFS = ") + len("SSWEB_EMBEDDED_DEFS = ")
    obj, _ = json.JSONDecoder().raw_decode(s[i:])
    return obj

def presets(defs):
    return {v["id"]: (k, v) for k, v in defs.items() if k.startswith("presets/")}

def _walk(fields):
    for f in fields or []:
        if f.get("type") == "row":
            yield from _walk(f["fields"])
        else:
            yield f

def field_index(defs):
    idx = {}
    for sec in ("general.json", "inventory.json", "equipment.json"):
        d = defs[sec]
        for g in d["groups"]:
            for f in _walk(g["fields"]):
                f = dict(f)
                f.update((f.get("variants") or {}).get("hd") or {})
                idx[d["id"] + "." + f["id"]] = f
    return idx

# ---------------------------------------------------------------- slot helpers (HD, little endian)
INT = {"u8": (1, False), "u16": (2, False), "u32": (4, False), "u64": (8, False),
       "s8": (1, True), "s16": (2, True), "s32": (4, True)}

def put_int(slot, off, size, val, signed=False, shift=0, bits=None):
    raw = int.from_bytes(slot[off:off + size], "little")
    if bits is None:
        mask, shift = (1 << (8 * size)) - 1, 0
    else:
        mask = ((1 << bits) - 1) << shift
    raw = (raw & ~mask) | ((int(val) << shift) & mask)
    slot[off:off + size] = (raw & ((1 << (8 * size)) - 1)).to_bytes(size, "little")

def set_field(slot, f, value):
    t, off = f["type"], num(f["offset"])
    if t in INT:
        size, signed = INT[t]
        put_int(slot, off, size, value, signed, num(f.get("shift", 0)), num(f["bits"]) if f.get("bits") else None)
    elif t == "f32":
        struct.pack_into("<f", slot, off, float(value))
    elif t == "bool":
        slot[off] = 1 if value else 0
    elif t == "flag":
        size = INT[f.get("storage", "u8")][0]
        m = num(f["mask"])
        raw = int.from_bytes(slot[off:off + size], "little")
        raw = (raw | m) if value else (raw & ~m)
        slot[off:off + size] = raw.to_bytes(size, "little")
    elif t == "string":
        n = num(f["length"])
        enc = "utf-16-le" if f.get("encoding") == "utf16" else "ascii"
        b = str(value).encode(enc)[:n]
        slot[off:off + n] = b.ljust(n, b"\0")
    elif t == "duration":
        struct.pack_into("<Q", slot, off, int(value) * num(f["tickRate"]))
    else:
        raise ValueError("field type %s" % t)

def field_is_empty(slot, f):
    t, off = f["type"], num(f["offset"])
    if t == "string":
        return not any(slot[off:off + num(f["length"])])
    return not any(slot[off:off + INT.get(t, (4,))[0]])

def flag_target(defs, op):
    """(offset, shift, bits) of a storyflag/itemflag/sceneflag/chestflag op in the slot."""
    kind = op["type"].replace("flag", "")
    table = defs["flags/%sflags.json" % kind]
    n = num(op["flag"])
    if kind in ("scene", "chest"):
        sc = table["scenes"][op["scene"]] if isinstance(op["scene"], str) else num(op["scene"])
        w = sc * table["wordsPerScene"] + (n >> 4)
        return num(table["base"]) + w * 2, n & 15, 1
    word, shift, bits = table["flags"][n][:3]
    if word == 255:
        raise ValueError("unused flag %s" % n)
    return num(table["base"]) + word * 2, shift, bits

def apply_ops(defs, slot, ops, idx):
    for op in ops:
        t = op.get("type")
        if "field" in op:
            f = idx[op["field"]]
            if op.get("onlyIfEmpty") and not field_is_empty(slot, f):
                continue
            set_field(slot, f, op["value"])
        elif t == "words":
            off = num(op["offset"])
            for i, w in enumerate(op["words"].split()):
                struct.pack_into("<H", slot, off + 2 * i, int(w, 16))
        elif t == "u16":
            struct.pack_into("<H", slot, num(op["offset"]), int(op["value"]))
        elif t in ("storyflag", "itemflag", "sceneflag", "chestflag"):
            off, shift, bits = flag_target(defs, op)
            put_int(slot, off, 2, 1 if op["value"] is True else (0 if op["value"] is False else op["value"]), False, shift, bits)
        else:
            raise ValueError("unknown op %r" % op)

# ---------------------------------------------------------------- Wii image -> HD slot
def wii_image_to_hd(runs):
    s = bytearray(SLOT_STRIDE)
    for off, hx in runs:
        b = bytes.fromhex(hx)
        s[num(off):num(off) + len(b)] = b
    wii_time = int.from_bytes(s[8:16], "big")
    for a, b, w in UNITS:
        for i in range(a, b, w):
            s[i:i + w] = s[i:i + w][::-1]
    unix = wii_time // WII_TICKS + WII_EPOCH_2000 if wii_time else 0
    struct.pack_into("<Q", s, 8, unix)
    s[0x53AD] = 0  # the game file is in use
    return s

def build_slot(defs, preset_id, _seen=None):
    """HD slot bytes (0x53C0) for a preset: an image of Wii slot 1, or the field / flag ops on a blank slot."""
    pr = presets(defs)
    if preset_id not in pr:
        raise KeyError(preset_id)
    _, p = pr[preset_id]
    ap = p["apply"]
    if ap and ap[0].get("type") == "image":
        first = [a for a in ap if a.get("slot") == 1][0]
        return wii_image_to_hd(first["runs"])
    slot = bytearray(SLOT_STRIDE)
    if p.get("extends"):
        slot = build_slot(defs, p["extends"])
    apply_ops(defs, slot, ap, field_index(defs))
    slot[0x53AD] = 0
    return slot

# ---------------------------------------------------------------- the HD save file
def crc_slot(buf, k):
    so = SLOT_OFF + k * SLOT_STRIDE
    eo = EXTRA_OFF + k * EXTRA_SIZE
    ro = REC_OFF + k * REC_SIZE
    c = zlib.crc32(bytes(buf[so:so + SLOT_DATA]))
    c = zlib.crc32(bytes(buf[eo:eo + EXTRA_SIZE]), c)
    c = zlib.crc32(bytes(buf[ro:ro + REC_SIZE]), c)
    return c & 0xFFFFFFFF

def fix_crc(buf, k):
    struct.pack_into("<I", buf, SLOT_OFF + k * SLOT_STRIDE + SLOT_DATA, crc_slot(buf, k))

def fresh_save(template=None, version=43):
    """A new wiiking2.sav with four empty files and new random playthrough IDs. `template` (a real HD save) only
    supplies the few non-zero bytes of the shared block; without it those stay zero."""
    b = bytearray(FILE_SIZE)
    if template and os.path.exists(template):
        t = open(template, "rb").read()
        if len(t) == FILE_SIZE:
            b[0x1D890:0x1D9B0] = t[0x1D890:0x1D9B0]
    b[0:4] = b"PROJ"
    struct.pack_into("<I", b, 0x1C, version)
    for k in range(4):
        b[SLOT_OFF + k * SLOT_STRIDE + 0x53AD] = 1
        u = uuid.uuid4().bytes
        r = REC_OFF + k * REC_SIZE
        b[r:r + 16] = u
        b[r + 0x54:r + 0x64] = u
        fix_crc(b, k)
    return b

def put_slot(buf, k, slot):
    so = SLOT_OFF + k * SLOT_STRIDE
    buf[so:so + SLOT_DATA] = slot[:SLOT_DATA]
    fix_crc(buf, k)

def set_where(slot, stage=None, room=None, entrance=None, layer=None):
    """Where Link loads: t1 (current) and t3 (the same, as the editor's presets keep them equal)."""
    if stage is not None:
        for off in (0x531C, 0x535C):
            slot[off:off + 32] = stage.encode().ljust(32, b"\0")
    if room is not None:
        struct.pack_into("<H", slot, 0x5308, room); struct.pack_into("<h", slot, 0x530C, room)
    if entrance is not None:
        # 0x53A9 = "start at the entrance" (1, as in the game's own autosaves). With 0 Link starts at the saved position (0x10), which
        # belongs to the preset's OLD stage: a void fall in B200, carried back to F000 from F020 (sshd/docs/autoload.md).
        slot[0x53A8] = entrance; slot[0x53AB] = entrance; slot[0x53A9] = 1
    if stage is not None or room is not None or entrance is not None:
        # the stage must have this room and the room this entrance: a room the stage lacks crashes the game's stage load (B200 room 0)
        import set_where as _sw
        st = slot[0x531C:0x533C].split(b"\0")[0].decode("latin1")
        ok, why = _sw.where_ok(st, struct.unpack_from("<H", slot, 0x5308)[0], slot[0x53A8] if slot[0x53A9] else None)
        if not ok:
            raise ValueError("set_where: " + why)
    if layer is not None:
        slot[0x53A5] = layer; slot[0x53A7] = layer

def set_name(slot, name):
    b = name[:8].encode("utf-16-le")
    slot[0x8D4:0x8E4] = b.ljust(16, b"\0")

def stamp_time(slot, when=None):
    struct.pack_into("<Q", slot, 8, int(when or time.time()))

def write_save(out_dir, buf):
    d = os.path.join(out_dir, "save_0")
    os.makedirs(d, exist_ok=True)
    open(os.path.join(d, "wiiking2.sav"), "wb").write(bytes(buf))
    open(os.path.join(d, "skip.dat"), "wb").write(bytes(160))
    return d

def verify(buf):
    out = []
    for k in range(4):
        so = SLOT_OFF + k * SLOT_STRIDE
        used = buf[so + 0x53AD] == 0
        ok = struct.unpack_from("<I", buf, so + SLOT_DATA)[0] == crc_slot(buf, k)
        name = bytes(buf[so + 0x8D4:so + 0x8E4]).decode("utf-16-le", "replace").rstrip("\0")
        stage = bytes(buf[so + 0x531C:so + 0x533C]).split(b"\0")[0].decode("latin1")
        out.append((k, used, ok, name, stage, buf[so + 0x53A8], struct.unpack_from("<H", buf, so + 0x5308)[0],
                    struct.unpack_from("<H", buf, so + 0x5302)[0] // 4))
    return out

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--editor", required=True)
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--preset"); ap.add_argument("--name"); ap.add_argument("--out")
    ap.add_argument("--stage"); ap.add_argument("--room", type=int); ap.add_argument("--entrance", type=int)
    ap.add_argument("--layer", type=int)
    ap.add_argument("--file", type=int, default=0, help="HD file index 0-3 to fill (default 0 = File 1)")
    ap.add_argument("--template", default="save/save_0/wiiking2.sav")
    a = ap.parse_args()
    defs = load_defs(a.editor)
    if a.list:
        for i, (k, p) in presets(defs).items():
            print(i, "|", p["title"])
        return
    slot = build_slot(defs, a.preset)
    if a.name:
        set_name(slot, a.name)
    set_where(slot, a.stage, a.room, a.entrance, a.layer)
    stamp_time(slot)
    buf = fresh_save(a.template)
    put_slot(buf, a.file, slot)
    print(write_save(a.out, buf))
    for r in verify(buf):
        print(r)

if __name__ == "__main__":
    main()

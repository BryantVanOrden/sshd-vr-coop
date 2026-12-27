#!/usr/bin/env python3
r"""List what a stage holds, read from the game's own stage archive (romfs Stage/<stage>/NX/<stage>_stg_l0.arc.LZ): every placed actor
of the stage file (dat/stage.bzs) and of each room (rarc/<stage>_rNN.arc -> dat/room.bzs), per layer, with params, position, angles and id.
  python -I sshd/tools/stage/list_actors.py <stage> [name filter regex]       one stage
  python -I sshd/tools/stage/list_actors.py --find <name regex> [stage regex]  every stage that places a matching actor (counts per room / layer)
  python -I sshd/tools/stage/list_actors.py --raw <stage>                      also the non-actor sections (PLY entrances, SCEN exits, AREA, EVNT, ...)
Names are the 8-character object names of the bzs (EEvent = EVENT_TAG, TBox = chest, ...). Nothing is written; no game data is copied out.
ROMFS=<romfs folder> overrides extracted/romfs. Scene-flag fields of the usual actors are decoded where the decomp says where they are."""
import os, re, struct, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "saves"))
from set_where import lz11, u8_files, ROMFS

OBJ_SECS = {"OBJS": 0x24, "OBJ ": 0x24, "DOOR": 0x24, "SOBS": 0x30, "SOBJ": 0x30, "STAS": 0x30, "STAG": 0x30, "SNDT": 0x30}

def parse_table(b, tab, n):
    out = []
    for i in range(n):
        e = tab + i * 12
        name = b[e:e + 4].decode("latin1"); cnt, = struct.unpack_from(">H", b, e + 4); off, = struct.unpack_from(">I", b, e + 8)
        out.append((name, cnt, e + off))
    return out

def actors(b, secs, layer):
    for name, cnt, off in secs:
        if name in OBJ_SECS:
            sz = OBJ_SECS[name]
            for k in range(cnt):
                e = off + k * sz
                p1, p2 = struct.unpack_from(">II", b, e); pos = struct.unpack_from(">3f", b, e + 8)
                if sz == 0x30: size = struct.unpack_from(">3f", b, e + 20); t = e + 32
                else: size = None; t = e + 20
                ang = struct.unpack_from(">3H", b, t); oid, = struct.unpack_from(">H", b, t + 6)
                nm = b[t + 8:t + 16].split(b"\0")[0].decode("latin1")
                yield dict(sec=name.strip(), layer=layer, name=nm, p1=p1, p2=p2, pos=pos, size=size, ang=ang, id=oid)

def bzs_all(b):
    """(top-level sections, [actor dicts]) of a bzs: the actors outside LAY are layer -1 (always there)."""
    cnt, = struct.unpack_from(">H", b, 4); tab, = struct.unpack_from(">I", b, 8)
    top = parse_table(b, tab, cnt)
    acts = list(actors(b, top, -1))
    for name, n, off in top:
        if name == "LAY ":
            for l in range(n):
                e = off + l * 8
                c, = struct.unpack_from(">H", b, e); o, = struct.unpack_from(">I", b, e + 4)
                if c: acts += list(actors(b, parse_table(b, e + o, c), l))
    return top, acts

def load_stage(stage):
    p = os.path.join(ROMFS, "Stage", stage, "NX", stage + "_stg_l0.arc.LZ")
    if not os.path.isfile(p): return None
    d = lz11(open(p, "rb").read())
    files = u8_files(d)
    out = {}
    if "stage.bzs" in files: out[-1] = files["stage.bzs"]
    for name, data in files.items():
        if name.startswith(stage + "_r") and name.endswith(".arc"):
            bzs = u8_files(data).get("room.bzs")
            if bzs: out[int(name[len(stage) + 2:-4])] = bzs
    return out

def fmt(a):
    s = "L%-2s %-4s %-8s p1 %08x p2 %08x id %04x pos %8.0f %8.0f %8.0f ang %04x %04x %04x" % (("*" if a["layer"] < 0 else a["layer"]), a["sec"], a["name"], a["p1"], a["p2"], a["id"], *a["pos"], *a["ang"])
    if a["size"]: s += " size %.0f %.0f %.0f" % a["size"]
    return s

def raw(b, top):
    for name, cnt, off in top:
        if name == "PLY ":
            for k in range(cnt):
                e = off + k * 0x18
                print("   PLY  entrance %d: bytes %s pos %.0f %.0f %.0f ang %04x %04x %04x" % (struct.unpack_from(">H", b, e + 0x16)[0], b[e:e + 4].hex(), *struct.unpack_from(">3f", b, e + 4), *struct.unpack_from(">3H", b, e + 0x10)))
        elif name == "SCEN":
            for k in range(cnt):
                e = off + k * 0x28
                print("   SCEN exit %d: -> %s room %d layer %d entrance %d (bytes %s)" % (k, b[e:e + 32].split(b"\0")[0].decode("latin1"), b[e + 32], b[e + 33], b[e + 34], b[e + 32:e + 40].hex()))
        elif name == "EVNT":
            for k in range(cnt):
                e = off + k * 0x38
                print("   EVNT %d: %s  name %s" % (k, b[e:e + 0x18].hex(), b[e + 0x18:e + 0x38].split(b"\0")[0].decode("latin1", "replace")))
        elif name == "LYSE":
            for k in range(cnt):
                e = off + k * 4
                print("   LYSE story flag %d (night %d) -> layer %d" % (struct.unpack_from(">H", b, e)[0], b[e + 2], b[e + 3]))
        elif name not in OBJ_SECS and name != "LAY ":
            print("   %s x%d" % (name, cnt))

def main():
    a = sys.argv[1:]
    if a and a[0] == "--find":
        rx = re.compile(a[1]); srx = re.compile(a[2]) if len(a) > 2 else None
        for stage in sorted(os.listdir(os.path.join(ROMFS, "Stage"))):
            if srx and not srx.search(stage): continue
            st = load_stage(stage)
            if not st: continue
            for room, b in sorted(st.items()):
                try: _, acts = bzs_all(b)
                except Exception as ex: print(stage, room, "unreadable:", ex); continue
                for x in acts:
                    if rx.search(x["name"]): print("%-7s r%-3s %s" % (stage, "stg" if room < 0 else room, fmt(x)))
        return 0
    want_raw = a and a[0] == "--raw"
    if want_raw: a = a[1:]
    stage = a[0]; rx = re.compile(a[1]) if len(a) > 1 else None
    st = load_stage(stage)
    if st is None: print("no such stage:", stage); return 1
    for room, b in sorted(st.items()):
        top, acts = bzs_all(b)
        print("== %s %s (%d actors)" % (stage, "stage file" if room < 0 else "room %d" % room, len(acts)))
        if want_raw: raw(b, top)
        for x in acts:
            if not rx or rx.search(x["name"]): print("  ", fmt(x))
    return 0

if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Build the default HD sets as folders of hard links (no extra disk, stable paths, ordered sub-folders; `a_` wins).

  python sshd/tools/texgen/hd_build.py            # packs\\hd_pc (4K) and packs\\hd_phone (2K)

Sources (all produced by texmatch.py, i.e. style-checked against the game's own textures):
  a_deconstructor  deconstructor-matched   only `matched` / `tone` (restyled ones were never written)
  b_arkup          arkup-matched           only `matched` / `tone`
  c_henriko        henriko-ss4k-matched    `matched` / `tone` plus its run-time UI textures (they were in the shipped set before)
  d_generated      generated_v2/4k (2k)    faithful upscales of the game's own textures (everything texmatch wrote)
Textures that have no decoded original (`no-original`) from deconstructor / arkup are NOT linked: they are run-time generated
UI, font and HUD textures (R8 / RG8 / RGBA8 in the dumps) and the HUD stays original. Re-run after every texmatch / mk2k pass
(it adds new files, removes links whose source disappeared). The phone set reads packs\\hd_phone_src\\{a,b,c}_* (mk2k.py output)
and generated_v2\\2k.
"""
import os, re, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import datatex
P = os.environ.get("HD_PACKS", "packs/")
ORIG = os.environ.get("HD_ORIG", "work/orig_all")  # decoded originals (romfs_scan.py with an empty pack)
SUFFIX = os.environ.get("HD_SUFFIX", "")  # build into packs\hd_pc<SUFFIX> (e.g. .new) so a running game never sees a half-built set
FIXED = P + "hd_fixed/"  # colour-fixed copies (tonefix.py); only textures that needed it, real files, cached by source mtime
NOFIX = os.environ.get("HD_NOFIX") == "1"
RN = re.compile(r"tex2d_[0-9a-f]{32}_\d+x\d+x1_0x0\.png")


def actions(d):
    """name -> (action, corr) from a texmatch.tsv"""
    t = {}
    f = os.path.join(d, "texmatch.tsv")
    if os.path.exists(f):
        for l in open(f, encoding="utf8"):
            x = l.rstrip("\n").split("\t")
            if len(x) > 1:
                try:
                    c = float(x[2])
                except (IndexError, ValueError):
                    c = 0.0
                t[x[0]] = (x[1], c)
    return t


BONUS = {"a_deconstructor": 0.03, "b_arkup": 0.0, "c_henriko": 0.0}  # a little for the 4x pack's detail when two packs are equally faithful


def colour_fix(tag, sub, name, path):
    """Return the path to use: a colour-fixed copy of `path` when its colour drifts from the original, else `path` itself."""
    if NOFIX:
        return path
    op = os.path.join(ORIG, name)
    if not os.path.exists(op):
        return path
    dst = os.path.join(FIXED, tag, sub, name)
    marker = dst + ".ok"  # empty file = checked, no fix needed
    mt = os.path.getmtime(path)
    for f in (dst, marker):
        if os.path.exists(f) and os.path.getmtime(f) >= mt:
            return dst if f == dst else path
    from PIL import Image
    from tonefix import fix
    r, info = fix(Image.open(op).convert("RGBA"), Image.open(path).convert("RGBA"))
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    for f in (dst, marker):
        if os.path.exists(f):
            os.remove(f)
    if r is None:
        open(marker, "w").close()
        return path
    r.save(dst, compress_level=3)
    return dst


def _fix_item(a):
    tag, sub, n, path = a
    return colour_fix(tag, sub, n, path)


def link_set(out, parts, tag="pc"):
    """parts: (sub, source dir, texmatch dir or None, mode). The add-on packs compete per texture: a `matched` file beats a
    `tone` one, then the higher correlation with the game's own picture wins (plus BONUS); the rest is ordered as listed."""
    os.makedirs(out, exist_ok=True)
    cand = {}  # name -> (score, sub, path)
    plain = []
    for sub, src, tsvdir, mode in parts:
        if mode == "all":
            plain.append((sub, src))
            continue
        act = actions(tsvdir)
        for n in os.listdir(src):
            if not RN.fullmatch(n):
                continue
            a, c = act.get(n, ("", 0.0))
            if a in ("matched", "tone"):
                score = (c if a == "matched" else c - 1.0) + BONUS.get(sub, 0.0)
            elif mode == "henriko" and a == "no-original":
                score = 0.5  # the shipped Henriko run-time textures: nothing to compare, nobody else has them
            else:
                continue
            if n not in cand or score > cand[n][0]:
                cand[n] = (score, sub, os.path.join(src, n))
    over = datatex.override()
    cand = {n: c for n, c in cand.items() if n not in over}  # repaint_override.txt: no pack art for these
    want = {sub: {} for sub, *_ in parts}
    items = [(tag, sub, n, path) for n, (sc, sub, path) in cand.items()]
    if NOFIX:
        res = [path for *_, path in items]
    else:
        from concurrent.futures import ProcessPoolExecutor
        with ProcessPoolExecutor(4) as ex:  # at most 4 CPU processes
            res = list(ex.map(_fix_item, items, chunksize=4))
    for (t, sub, n, _), path in zip(items, res):
        want[sub][n] = path
    seen = set(cand)
    for sub, src in plain:
        for n in os.listdir(src):
            if RN.fullmatch(n) and n not in seen and over.get(n) != "original":
                want[sub][n] = os.path.join(src, n)
                seen.add(n)
    kept = 0
    for sub, files in want.items():  # data textures (ramps, lookups: datatex.py) are never replaced, whichever pack has them
        for n in [n for n in files if datatex.reason(n)]:
            del files[n]
            kept += 1
    print(f"{out}: {kept} data textures left original")
    total = 0
    for sub, files in want.items():
        dst = os.path.join(out, sub)
        os.makedirs(dst, exist_ok=True)
        have = set(os.listdir(dst))
        for n in have - set(files):
            os.remove(os.path.join(dst, n))
        for n, s in files.items():
            if n not in have:
                os.link(s, os.path.join(dst, n))
        total += len(files)
        print(f"{out}/{sub}: {len(files)} files")
    print(f"{out}: {total} files in total")


if __name__ == "__main__":
    link_set(P + "hd_pc" + SUFFIX, [
        ("a_deconstructor", P + "deconstructor-matched", P + "deconstructor-matched", "faithful"),
        ("b_arkup", P + "arkup-matched", P + "arkup-matched", "faithful"),
        ("c_henriko", P + "henriko-ss4k-matched", P + "henriko-ss4k-matched", "henriko"),
        ("d_generated", P + "generated_v2/4k", None, "all"),
    ])
    if len(sys.argv) < 2 or sys.argv[1] != "pc":
        link_set(P + "hd_phone" + SUFFIX, [
            ("a_deconstructor", P + "hd_phone_src/a_deconstructor", P + "deconstructor-matched", "faithful"),
            ("b_arkup", P + "hd_phone_src/b_arkup", P + "arkup-matched", "faithful"),
            ("c_henriko", P + "hd_phone_src/c_henriko", P + "henriko-ss4k-matched", "henriko"),
            ("d_generated", P + "generated_v2/2k", None, "all"),
        ], "phone")

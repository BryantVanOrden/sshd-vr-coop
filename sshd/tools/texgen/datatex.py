#!/usr/bin/env python3
"""Textures that must never be replaced because they are data, not pictures (toon / light ramps, sphere lookups, gradients).

The glossy look on Link (hair, boots, sleeves; sword strap turning cyan) came from ONE replaced texture, the run-time
generated 64x4 toon ramp 390c6e48: colour-matching the model's upscale of it moved the ramp's dark step (docs/texture-packs.md, "Data textures").
Only what a shader reads as DATA stays original; art (HUD hearts, d-pad, panel frames, walls, skin) is replaced, however small or
smooth it is. reason(name, rgba) returns why the original has to stay, or None:
  ramp-strip     one side is 8 px or less: a 1D lookup stored as a strip
  lookup         listed in LOOKUPS: a sphere lookup, a wipe mask, a noise mask
  plain-colour   one flat colour and alpha: nothing to gain
is_runtime(name) marks textures the game builds in memory (not in its files): toon ramps and HUD art. Their content, and so their
file name, was the same in every run, so a replacement matches; quest_set.py keeps the HUD art sharp however small it is.
  python sshd/tools/texgen/datatex.py --sheet work/proof/datatex_removed.png --list work/datatex_removed.tsv
"""
import os
import numpy as np
from PIL import Image

PACKS = os.environ.get("HD_PACKS", "packs/")
ORIG = os.environ.get("HD_ORIG", "work/orig_all")
ROMFS_FORMATS = {0x7D, 0x79, 0x42}  # ASTC 6x6, ASTC 4x4, BC1: everything stored in the game's archives
_rom, _runtime = None, None
PICTURES = {  # strips that are art, not tables
    "tex2d_9d634af01c362f9b3ec5057379c471f6_64x8x1_0x0.png",  # painted grass edge of the sky islands (IslF000)
}
LOOKUPS = {
    "tex2d_1f48c59a819855f4d0f7ad7e882d84b1_64x64x1_0x0.png",  # sphere lookup (run time)
    "tex2d_62afabde55e2995cd1d8ac2b2696532e_64x41x1_0x0.png",  # flat white, shape in alpha: wipe mask (run time)
    "tex2d_5a1c9690aae34a8a831cdf84cb9fb288_64x64x1_0x0.png",  # grey noise mask
}


def _load():
    global _rom, _runtime
    _rom, _runtime = set(), {}
    for p in (PACKS + "generated/romfs_index.tsv", os.path.join(os.path.dirname(ORIG), "orig_index.tsv")):
        if os.path.exists(p):
            for line in open(p, encoding="utf8"):
                _rom.add(line.split("\t")[0])
    p = PACKS + "generated/src/manifest.tsv"
    if os.path.exists(p):
        for line in open(p, encoding="utf8"):
            f = line.rstrip("\n").split("\t")
            if len(f) >= 5:
                _runtime[f[0]] = int(f[1], 16)


def size_of(name):
    w, h = name.split("_")[2].split("x")[:2]
    return int(w), int(h)


def original_path(name):
    for d in (ORIG, PACKS + "generated/src"):
        p = os.path.join(d, name)
        if os.path.exists(p):
            return p
    return None


def is_plain(rgba):
    a = np.asarray(rgba, np.float32)
    return float(a.std(axis=(0, 1)).max()) < 2.0


def is_runtime(name):
    """Built in memory by the game (dumped in a non-archive format), not one of its texture files."""
    if _rom is None:
        _load()
    return name not in _rom and _runtime.get(name, 0x7D) not in ROMFS_FORMATS


def override():
    """name -> 'faithful' | 'original' from repaint_override.txt (pack repaints that look wrong on screen)."""
    out = {}
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "repaint_override.txt"), encoding="utf8") as f:
        for line in f:
            x = line.split()
            if len(x) == 2 and x[0] in ("faithful", "original"):
                out[x[1]] = x[0]
    return out


def reason(name, rgba=None):
    w, h = size_of(name)
    if min(w, h) <= 8 and name not in PICTURES:
        return "ramp-strip"
    if name in LOOKUPS:
        return "lookup"
    if rgba is None:
        p = original_path(name)
        if not p or max(w, h) > 512:
            return None
        rgba = Image.open(p).convert("RGBA")
    return "plain-colour" if is_plain(rgba) else None


def main():
    import argparse
    from PIL import ImageDraw
    ap = argparse.ArgumentParser()
    ap.add_argument("--set", default=PACKS + "hd_pc", help="a built set: sub-folders a_..d_")
    ap.add_argument("--sheet", required=True)
    ap.add_argument("--list", required=True)
    a = ap.parse_args()
    out = []
    for sub in sorted(os.listdir(a.set)):
        for n in sorted(os.listdir(os.path.join(a.set, sub))):
            r = reason(n)
            if r:
                out.append((r, n, sub))
    out.sort()
    with open(a.list, "w", encoding="utf8") as f:
        for r, n, sub in out:
            f.write(f"{n}\t{r}\t{sub}\n")
    C, cols = 128, 8
    sh = Image.new("RGB", (cols * (C + 6), max(1, (len(out) + cols - 1) // cols) * (C + 26)), (90, 0, 90))  # max: nothing to remove is fine
    d = ImageDraw.Draw(sh)
    for i, (r, n, sub) in enumerate(out):
        x, y = i % cols * (C + 6), i // cols * (C + 26)
        p = original_path(n)
        if p:
            im = Image.open(p).convert("RGBA")
            bg = Image.new("RGBA", im.size, (255, 0, 255, 255))
            bg.alpha_composite(im)
            sh.paste(bg.convert("RGB").resize((C, C), Image.NEAREST), (x, y + 24))
        d.text((x, y), n[6:14] + " " + n.split("_")[2], fill=(255, 255, 0))
        d.text((x, y + 11), r + " " + sub[:1], fill=(255, 255, 255))
    sh.save(a.sheet)
    from collections import Counter
    print(len(out), "kept original:", dict(Counter(r for r, _, _ in out)), dict(Counter(s for _, _, s in out)))


if __name__ == "__main__":
    main()

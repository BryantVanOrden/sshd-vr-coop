#!/usr/bin/env python3
"""Offline contact sheets: the game's original texture next to the same texture in several packs.

Each row is one texture; columns are `original`, then one column per --set NAME=DIR (the file with the same name, or
a grey `-` cell if that set does not have it). Every cell is the same crop (a fraction of the picture, default the
centre 50 %) scaled to --cell pixels, so the cells show the same part of the picture at their own resolution
(an original of 128 px is upscaled, a 2048 px replacement is reduced; the sharper the cell, the more real detail).

  python -I sshd/tools/texgen/packsheet.py --orig <orig_all> --set henriko=<dir> --set matched=<dir> \
      --names list.txt --out sheet.png [--cell 256] [--crop 0.5] [--cols 8]

names list: one file name per line; `name<TAB>label` adds a label under the row (e.g. the texmatch action / corr).
Only reads; never modifies a pack.
"""
import argparse, os, sys
from PIL import Image, ImageDraw


def crop_cell(path, frac, cell, cx=0.5, cy=0.5):
    im = Image.open(path).convert("RGBA")
    w, h = im.size
    cw, ch = max(1, round(w * frac)), max(1, round(h * frac))
    x0 = min(max(0, round(w * cx - cw / 2)), w - cw)
    y0 = min(max(0, round(h * cy - ch / 2)), h - ch)
    c = im.crop((x0, y0, x0 + cw, y0 + ch))
    bg = Image.new("RGBA", c.size, (96, 96, 96, 255))
    bg.alpha_composite(c)
    return bg.convert("RGB").resize((cell, cell), Image.BICUBIC if cw < cell else Image.LANCZOS), im.size


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--orig", required=True)
    ap.add_argument("--set", action="append", default=[], help="NAME=DIR")
    ap.add_argument("--names", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--cell", type=int, default=256)
    ap.add_argument("--crop", type=float, default=0.5)
    ap.add_argument("--cx", type=float, default=0.5)
    ap.add_argument("--cy", type=float, default=0.5)
    ap.add_argument("--rows", type=int, default=0, help="0 = all names, else the first N")
    a = ap.parse_args()
    sets = [("original", a.orig)] + [tuple(s.split("=", 1)) for s in a.set]
    names = []
    for l in open(a.names, encoding="utf8"):
        l = l.rstrip("\n")
        if l:
            f = l.split("\t")
            names.append((f[0], f[1] if len(f) > 1 else ""))
    if a.rows:
        names = names[: a.rows]
    cell, lab = a.cell, 34
    W, H = cell * len(sets), (cell + lab) * len(names)
    sheet = Image.new("RGB", (W, H), (30, 30, 30))
    d = ImageDraw.Draw(sheet)
    for r, (name, label) in enumerate(names):
        y = r * (cell + lab)
        sizes = []
        for c, (sn, sd) in enumerate(sets):
            p = next((os.path.join(x, name) for x in sd.split(";") if os.path.exists(os.path.join(x, name))), None)
            if p:
                im, sz = crop_cell(p, a.crop, cell, a.cx, a.cy)
                sheet.paste(im, (c * cell, y))
                sizes.append(f"{sn}:{sz[0]}x{sz[1]}")
            else:
                d.text((c * cell + 8, y + 8), f"{sn}: -", fill=(200, 200, 200))
                sizes.append(f"{sn}:-")
        d.text((4, y + cell + 2), name[7:19] + "  " + label, fill=(255, 255, 255))
        d.text((4, y + cell + 16), "  ".join(sizes), fill=(180, 220, 255))
    sheet.save(a.out)
    print(a.out, sheet.size)


if __name__ == "__main__":
    main()

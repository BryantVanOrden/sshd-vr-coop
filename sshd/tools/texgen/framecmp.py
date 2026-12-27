#!/usr/bin/env python3
"""Side-by-side crops of the same game frame from several runs: framecmp.py out.png NAME=dir ... --frames 07800,17430 --crops x,y,w,h;..."""
import sys, os
from PIL import Image, ImageDraw
args = sys.argv[1:]
out = args.pop(0)
sets = [a.split("=", 1) for a in args if "=" in a and not a.startswith("--")]
frames = next((a.split("=")[1] for a in args if a.startswith("--frames=")), "07800").split(",")
crops = [tuple(map(int, c.split(","))) for c in next((a.split("=")[1] for a in args if a.startswith("--crops=")), "0,0,1920,1080").split(";")]
scale = float(next((a.split("=")[1] for a in args if a.startswith("--scale=")), "1"))
rows = []
for fr in frames:
    for c in crops:
        cells = []
        for n, d in sets:
            im = Image.open(os.path.join(d, f"frame_{fr}.png")).convert("RGB").crop((c[0], c[1], c[0] + c[2], c[1] + c[3]))
            if scale != 1:
                im = im.resize((round(im.width * scale), round(im.height * scale)), Image.LANCZOS)
            ImageDraw.Draw(im).text((6, 4), f"{n} f{fr}", fill=(255, 255, 0))
            cells.append(im)
        rows.append(cells)
W = sum(i.width for i in rows[0]); H = sum(max(i.height for i in r) for r in rows)
sheet = Image.new("RGB", (W, H)); y = 0
for r in rows:
    x = 0
    for i in r:
        sheet.paste(i, (x, y)); x += i.width
    y += max(i.height for i in r)
sheet.save(out); print(out, sheet.size)

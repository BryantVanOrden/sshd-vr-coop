#!/usr/bin/env python3
"""Light (phone / Quest) copy of a matched pack: every texture reduced to twice the original's long side, never above 2048
(the rule texmatch.py --out2k uses); textures with no decoded original are capped at 1024. Smaller files are copied as they are.
Reads only --pack; resumable (existing outputs are skipped).
  python sshd/tools/texgen/mk2k.py --orig <orig_all> --pack <matched dir> --out <dir>
"""
import argparse, os, re, shutil, sys
from PIL import Image
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import alpha_resize
RN = re.compile(r"tex2d_[0-9a-f]{32}_\d+x\d+x1_0x0\.png")
ap = argparse.ArgumentParser(); ap.add_argument("--orig", required=True); ap.add_argument("--pack", required=True); ap.add_argument("--out", required=True)
a = ap.parse_args(); os.makedirs(a.out, exist_ok=True)
n = r = 0
for name in sorted(os.listdir(a.pack)):
    if not RN.fullmatch(name) or os.path.exists(os.path.join(a.out, name)):
        continue
    src, dst = os.path.join(a.pack, name), os.path.join(a.out, name)
    op = os.path.join(a.orig, name)
    cap = min(2 * max(Image.open(op).size), 2048) if os.path.exists(op) else 1024
    im = Image.open(src); L = max(im.size)
    if L <= cap:
        shutil.copyfile(src, dst); n += 1; continue
    k = cap / L
    cls = alpha_resize.classify(Image.open(op))[0] if os.path.exists(op) else "unclear"
    alpha_resize.resize(im, (max(1, round(im.width * k)), max(1, round(im.height * k))), cls).save(dst); r += 1
print(f"{a.pack}: copied {n}, reduced {r}")

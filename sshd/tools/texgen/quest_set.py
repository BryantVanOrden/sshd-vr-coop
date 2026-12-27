#!/usr/bin/env python
"""Build the Quest-sized texture set from the style-matched packs (docs/texture-packs.md, "Quest set").

Why: the full matched set costs +1.2 GB PSS on the Quest 3 (every replacement is RGBA8 + mips on the GPU, the originals are ASTC decoded to RGBA8
on the CPU anyway) and 3.4 s load hitches. A replacement only pays off when it adds visible detail, so this keeps a texture only if its result
is at least --gain (default 2) times the original's larger side, caps every result at --cap px (default 1024) and at --mult (default 2) times the
original (an 8x repaint of a 128 px tile costs 5.6 MB and shows the same on a Quest lens as a 2x one), drops originals under --min-orig (64 / 128
px tiles repeat across big surfaces: their upscale is not worth the memory) and downscales the rest (Lanczos; alpha_resize.py: nothing divided by alpha).
Sources are tried in order: the first pack that has the texture wins (Henriko matched first, then the generated v2 2k set).

  python sshd/tools/texgen/quest_set.py --out packs/texfix_quest1k packs/henriko-ss4k-matched packs/generated_v2/2k
  options: --cap 1024 --mult 2 --gain 2 --min-orig 128 ;  --cap 2048 --min-orig 64 --out packs/texfix_merged_new2k  = the 2k set
Resumable (existing outputs are kept); prints the count and the RGBA8 + mips memory the set costs if everything were resident.
"""
import argparse, os, re, sys
from PIL import Image
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import alpha_resize
import datatex

NAME = re.compile(r'tex2d_([0-9a-f]{32})_(\d+)x(\d+)x1_0x0\.png$')

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('packs', nargs='+')
    ap.add_argument('--out', required=True)
    ap.add_argument('--cap', type=int, default=512)
    ap.add_argument('--mult', type=float, default=2.0)
    ap.add_argument('--gain', type=float, default=2.0)
    ap.add_argument('--min-orig', type=int, default=128)
    ap.add_argument('--orig', default='', help='decoded originals: colour-fix every result (tonefix.py: the game\'s own low-frequency colour, HD detail)')
    ap.add_argument('--ui', default='', help='4x upscales (generated_v2/4k): run-time HUD art is taken from here first, at any size')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    seen = set(); kept = skipped = 0; mem = 0
    over = datatex.override()  # repaint_override.txt
    for pack in ([a.ui] if a.ui else []) + a.packs:
        for root, _, files in os.walk(pack):
            for f in sorted(files):
                m = NAME.match(f)
                if not m or f in seen: continue
                mode = over.get(f)
                if mode == 'original' or (mode == 'faithful' and 'generated' not in pack): continue
                ow, oh = int(m.group(2)), int(m.group(3))
                om = max(ow, oh)
                src = os.path.join(root, f)
                if datatex.reason(f):  # ramps / lookups stay original (datatex.py)
                    seen.add(f); skipped += 1; continue
                im = Image.open(src)
                w, h = im.size
                mx = max(w, h)
                target = min(a.cap, int(a.mult * om), mx)
                if pack == a.ui:  # HUD art the game builds at run time: always sharp (4x), whatever its size
                    if not datatex.is_runtime(f): continue
                    target = min(a.cap, 4 * om, mx)
                elif om < a.min_orig or target < a.gain * om:
                    skipped += 1; continue
                seen.add(f)
                s = target / mx
                nw, nh = max(1, round(w * s)), max(1, round(h * s))
                dst = os.path.join(a.out, f)
                mem += nw * nh * 4 * 4 // 3
                kept += 1
                if os.path.exists(dst): continue
                im = im.convert('RGBA')
                op = os.path.join(a.orig, f) if a.orig else ''
                cls = alpha_resize.classify(Image.open(op))[0] if op and os.path.exists(op) else 'unclear'
                if cls != 'opaque':
                    im = alpha_resize.resize(im, (nw, nh), cls)
                elif (nw, nh) != (w, h):
                    im = im.resize((nw, nh), Image.LANCZOS)
                if a.orig and os.path.exists(os.path.join(a.orig, f)):
                    from tonefix import fix
                    fx, _ = fix(Image.open(os.path.join(a.orig, f)).convert('RGBA'), im)
                    if fx is not None: im = fx
                if im.getchannel('A').getextrema() == (255, 255): im = im.convert('RGB')
                im.save(dst, optimize=False, compress_level=4)
    print('kept %d, skipped %d, resident cost if all loaded: %.0f MB (RGBA8 + mips)' % (kept, skipped, mem / 1e6))

if __name__ == '__main__':
    sys.exit(main())

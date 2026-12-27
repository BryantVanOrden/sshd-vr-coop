#!/usr/bin/env python3
"""Make a repaired copy of a light texture set: same names, same sizes, same pictures, the transparency done by alpha_resize.py.
The damage of the old premultiplied resize sits in the texels under alpha 16, so a cut-out is repaired from its own pixels (the set may
have other art than the full-size one under the same name, and a repair must not swap pictures). A data / unclear texture also lost the
colour under alpha 0, which only the full-size file still has: it is resized from --source when that is the same picture, else it stays.
Never writes into --set or --source. Also writes <out>.classes.tsv
(name, class, what was done, note) for texcomp --classes.

  python sshd/tools/texgen/repair_set.py --set packs/texfix_quest512 --source packs/hd_pc --orig <orig_all> --out <new folder>
"""
import argparse, os, re, shutil, sys
from concurrent.futures import ProcessPoolExecutor
import numpy as np
from PIL import Image
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import alpha_resize

RN = re.compile(r"tex2d_[0-9a-f]{32}_\d+x\d+x1_0x0\.png")
Image.MAX_IMAGE_PIXELS = None


def index(root):
    out = {}
    for d, dirs, files in os.walk(root, followlinks=True):
        dirs.sort()
        for f in sorted(files):
            if RN.fullmatch(f):
                out.setdefault(f, os.path.join(d, f))
    return out


def one(job):
    name, have, src, orig, dst = job
    if not orig:  # run-time texture: nothing to judge by, stays as it is
        shutil.copyfile(have, dst)
        return name, "runtime", "copied", ""
    cls, note = alpha_resize.classify(Image.open(orig))
    old = Image.open(have).convert("RGBA")
    if cls == "opaque":
        shutil.copyfile(have, dst)
        return name, cls, "copied", note
    if cls == "coverage":
        alpha_resize.resize(old, old.size, cls).save(dst, compress_level=4)
        return name, cls, "own-pixels", note
    new = None
    if src:
        full = Image.open(src).convert("RGBA")
        if full.width >= old.width and full.height >= old.height:
            new = alpha_resize.resize(full, old.size, cls)
            x, y = np.asarray(old, np.float32), np.asarray(new, np.float32)
            w = x[..., 3] >= 16
            if w.any() and float(np.abs(x - y)[w].mean()) > 6:  # another picture under the same name
                new, note = None, note + " full-size-differs"
    if new is None:
        shutil.copyfile(have, dst)
        return name, cls, "copied", note
    done = "from-full-size"
    new.save(dst, compress_level=4)
    return name, cls, done, note


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--set", required=True)
    ap.add_argument("--source", required=True)
    ap.add_argument("--orig", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--list", default="", help="only these names")
    a = ap.parse_args()
    out = os.path.abspath(a.out)
    for d in (a.set, a.source, a.orig):
        if out == os.path.abspath(d) or out.startswith(os.path.abspath(d) + os.sep):
            sys.exit("--out must be a new folder outside the inputs")
    os.makedirs(out, exist_ok=True)
    have, src = index(a.set), index(a.source)
    only = set(open(a.list).read().split()) if a.list else None
    jobs = [(n, p, src.get(n), os.path.join(a.orig, n) if os.path.exists(os.path.join(a.orig, n)) else None, os.path.join(out, n))
            for n, p in sorted(have.items()) if only is None or n in only]
    with ProcessPoolExecutor(4) as ex:
        rows = list(ex.map(one, jobs, chunksize=4))
    with open(out + ".classes.tsv", "w", encoding="utf8", newline="\n") as f:
        for r in rows:
            f.write("\t".join(r) + "\n")
    from collections import Counter
    print(len(rows), "files; classes", dict(Counter(r[1] for r in rows)), "; done", dict(Counter(r[2] for r in rows)),
          "; full size differs", sum("differs" in r[3] for r in rows))


if __name__ == "__main__":
    main()

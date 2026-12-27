#!/usr/bin/env python3
"""Census of third-party texture packs against the game's own texture list, and of merged sets.

  python -I sshd/tools/texgen/packcensus.py --index packs/generated/romfs_index.tsv --orig <orig_all> \
      --pack henriko=<raw dir> --matched henriko=<matched dir> ... --set base=<dirA>;<dirB>;... --set cand=<dirX>;<dirA>...

Reads only. For every --pack NAME=DIR (raw pack, files the runtime can load = `tex2d_<32 hex>_<w>x<h>x1_0x0.png`):
  files / loadable / per-mip or odd names (never loaded), how many exist in the census (`romfs_index.tsv`), how many have a
  decoded original, how many replace a texture another pack already replaces, mean replacement-to-original size ratio.
For every --matched NAME=DIR (output of texmatch.py with a texmatch.tsv): the per-action counts (matched / tone /
restyled / alpha-differs / skip-* / no-original).
For every --set NAME=dirs (`;` separated, first wins like SKYRECOMP_TEXTURE_DIR): how many of the census textures
of 64 px and up (`exists` + `dumped` + `covered`) get a replacement, how many replacement texels in total (a VRAM proxy:
4 bytes x 1.33 for mips), and the resolution histogram.
"""
import argparse, collections, os, re, struct

LOADABLE = re.compile(r"tex2d_[0-9a-f]{32}_(\d+)x(\d+)x1_0x0\.png")


def png_size(p):
    with open(p, "rb") as f:
        h = f.read(24)
    return struct.unpack(">II", h[16:24]) if h[:8] == b"\x89PNG\r\n\x1a\n" else (0, 0)


def listing(d):
    return {n: os.path.join(d, n) for n in os.listdir(d) if LOADABLE.fullmatch(n)}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--index", required=True)
    ap.add_argument("--orig", required=True)
    ap.add_argument("--pack", action="append", default=[])
    ap.add_argument("--matched", action="append", default=[])
    ap.add_argument("--set", action="append", default=[])
    a = ap.parse_args()
    idx = {}
    for l in open(a.index, encoding="utf8"):
        f = l.rstrip("\n").split("\t")
        idx[f[0]] = f
    orig = set(os.listdir(a.orig))
    big = {n for n, f in idx.items() if f[5] in ("exists", "dumped", "covered")}
    print(f"census: {len(idx)} textures, {len(big)} of 64 px and up, {len(orig)} decoded originals")
    seen = {}
    for spec in a.pack:
        name, d = spec.split("=", 1)
        allf = os.listdir(d)
        ok = listing(d)
        ratios = []
        for n in ok:
            if n in orig:
                ow, oh = png_size(os.path.join(a.orig, n))
                rw, rh = png_size(ok[n])
                if ow:
                    ratios.append(max(rw, rh) / max(ow, oh))
        prev = set().union(*seen.values()) if seen else set()
        print(f"[{name}] {len(allf)} files, {len(ok)} loadable, {len(allf) - len(ok)} never loaded (per-mip `_Nx0`, odd names, other)")
        print(f"    in census {len(set(ok) & set(idx))}, with decoded original {len(set(ok) & orig)}, in census not decoded "
              f"{len((set(ok) & set(idx)) - orig)}, not in census {len(set(ok) - set(idx))}, "
              f"also in earlier packs {len(set(ok) & prev)}, new {len(set(ok) - prev)}")
        if ratios:
            ratios.sort()
            print(f"    size ratio to original (long side): median {ratios[len(ratios)//2]:.1f}x, "
                  f"1x {sum(r <= 1.01 for r in ratios)}, 2x {sum(1.5 < r <= 2.5 for r in ratios)}, 4x {sum(3.5 < r <= 4.5 for r in ratios)}, "
                  f">4x {sum(r > 4.5 for r in ratios)}")
        seen[name] = set(ok)
    for spec in a.matched:
        name, d = spec.split("=", 1)
        c = collections.Counter(l.split("\t")[1] for l in open(os.path.join(d, "texmatch.tsv"), encoding="utf8"))
        print(f"[matched {name}] " + ", ".join(f"{k} {v}" for k, v in c.most_common()))
    for spec in a.set:
        name, dirs = spec.split("=", 1)
        dl = [x for x in dirs.split(";") if x]
        chosen = {}
        for d in dl:
            for n, p in listing(d).items():
                chosen.setdefault(n, p)
        cov = set(chosen) & big
        texels = 0
        hist = collections.Counter()
        for n in chosen:
            w, h = png_size(chosen[n])
            texels += w * h
            hist[max(w, h)] += 1
        print(f"[set {name}] {len(chosen)} replacement files, {len(cov)} of {len(big)} census textures (64 px+) covered "
              f"({100 * len(cov) / len(big):.1f} %), {texels / 1e6:.0f} Mtexel = about {texels * 4 * 1.33 / 2**30:.2f} GiB uncompressed RGBA8 with mips")
        print("    long side: " + ", ".join(f"{k}:{hist[k]}" for k in sorted(hist)))


if __name__ == "__main__":
    main()

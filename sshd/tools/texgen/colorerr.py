#!/usr/bin/env python3
"""Colour error of an HD texture set against the game's own originals (docs/texture-packs.md, "Colour fidelity").

Per texture: the HD image is box-reduced to the original size; then
  dE16   mean CIE76 delta-E (Lab) of both images reduced to 1/16 of the original size (the low-frequency colour error)
  dChroma  mean Lab chroma of HD minus original (negative = paler)
  dSat   mean HSV saturation of HD minus original
  dHue   hue difference (degrees) of the mean colours
  dL     mean Lab lightness difference
Only the opaque texels (original alpha > 128) count. Normal maps / flat / masks (texgen.classify) are skipped.
  python sshd/tools/texgen/colorerr.py --orig <orig_all> --set <hd folder, sub-folders ok> --out report.tsv [--jobs 4]
"""
import argparse, os, re, sys
import numpy as np
from PIL import Image
from concurrent.futures import ProcessPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
RN = re.compile(r"tex2d_[0-9a-f]{32}_\d+x\d+x1_0x0\.png")
Image.MAX_IMAGE_PIXELS = None


def srgb2lab(rgb):
    c = rgb / 255.0
    c = np.where(c <= 0.04045, c / 12.92, ((c + 0.055) / 1.055) ** 2.4)
    M = np.array([[0.4124, 0.3576, 0.1805], [0.2126, 0.7152, 0.0722], [0.0193, 0.1192, 0.9505]], np.float32)
    xyz = (c @ M.T) / np.array([0.95047, 1.0, 1.08883], np.float32)
    f = np.where(xyz > 0.008856, np.cbrt(xyz), 7.787 * xyz + 16 / 116)
    return np.stack([116 * f[..., 1] - 16, 500 * (f[..., 0] - f[..., 1]), 200 * (f[..., 1] - f[..., 2])], -1)


def lab2srgb(lab):
    fy = (lab[..., 0] + 16) / 116
    fx, fz = fy + lab[..., 1] / 500, fy - lab[..., 2] / 200
    f = np.stack([fx, fy, fz], -1)
    xyz = np.where(f ** 3 > 0.008856, f ** 3, (f - 16 / 116) / 7.787) * np.array([0.95047, 1.0, 1.08883], np.float32)
    Mi = np.linalg.inv(np.array([[0.4124, 0.3576, 0.1805], [0.2126, 0.7152, 0.0722], [0.0193, 0.1192, 0.9505]], np.float32)).astype(np.float32)
    c = np.clip(xyz @ Mi.T, 0, 1)
    c = np.where(c <= 0.0031308, 12.92 * c, 1.055 * c ** (1 / 2.4) - 0.055)
    return c * 255.0


def hue_deg(rgb):
    r, g, b = [float(x) / 255 for x in rgb]
    import colorsys
    return colorsys.rgb_to_hsv(r, g, b)[0] * 360


def sat(rgb):
    mx, mn = rgb.max(-1), rgb.min(-1)
    return np.where(mx > 1, (mx - mn) / np.maximum(mx, 1), 0)


def measure(args):
    name, op, hp = args
    from texgen import classify
    try:
        o = Image.open(op).convert("RGBA")
        if classify(np.asarray(o), 0):
            return name, None
        ow, oh = o.size
        h = Image.open(hp).convert("RGBA")
        hr = h.convert("RGBa").resize((ow, oh), Image.BOX).convert("RGBA") if h.size != o.size else h
        oa = np.asarray(o, np.float32)
        ha = np.asarray(hr, np.float32)
        w = (oa[..., 3] > 128)
        if w.sum() < 16:
            return name, None
        sw, sh = max(4, ow // 16), max(4, oh // 16)
        # low-frequency: reduce both (alpha weighted) to 1/16
        def lowres(a):
            wt = (a[..., 3:4] > 128).astype(np.float32)
            num = np.stack([np.asarray(Image.fromarray(np.ascontiguousarray(a[..., c] * wt[..., 0]), "F").resize((sw, sh), Image.BOX)) for c in range(3)], -1)
            den = np.asarray(Image.fromarray(np.ascontiguousarray(wt[..., 0]), "F").resize((sw, sh), Image.BOX))[..., None]
            return num / np.maximum(den, 1e-4), den[..., 0] > 0.05
        # use the ORIGINAL's opaque mask for both
        wt = w.astype(np.float32)
        def lr(a):
            num = np.stack([np.asarray(Image.fromarray(np.ascontiguousarray(a[..., c] * wt), "F").resize((sw, sh), Image.BOX)) for c in range(3)], -1)
            den = np.asarray(Image.fromarray(np.ascontiguousarray(wt), "F").resize((sw, sh), Image.BOX))[..., None]
            return num / np.maximum(den, 1e-4), den[..., 0] > 0.05
        lo_, mk = lr(oa[..., :3] if False else np.dstack([oa[..., :3], oa[..., 3:]]))
        lh_, _ = lr(np.dstack([ha[..., :3], ha[..., 3:]]))
        Lo, Lh = srgb2lab(lo_), srgb2lab(lh_)
        dE16 = float(np.sqrt(((Lo - Lh) ** 2).sum(-1))[mk].mean())
        s4w, s4h = max(4, ow // 4), max(4, oh // 4)
        def lr4(a):
            num = np.stack([np.asarray(Image.fromarray(np.ascontiguousarray(a[..., c] * wt), "F").resize((s4w, s4h), Image.BOX)) for c in range(3)], -1)
            den = np.asarray(Image.fromarray(np.ascontiguousarray(wt), "F").resize((s4w, s4h), Image.BOX))[..., None]
            return num / np.maximum(den, 1e-4), den[..., 0] > 0.05
        lo4, mk4 = lr4(oa); lh4, _ = lr4(ha)
        dE4 = float(np.sqrt(((srgb2lab(lo4) - srgb2lab(lh4)) ** 2).sum(-1))[mk4].mean())
        lo_full = srgb2lab(oa[..., :3][w])
        lh_full = srgb2lab(ha[..., :3][w])
        ch = lambda L: np.sqrt(L[:, 1] ** 2 + L[:, 2] ** 2).mean()
        dCh = float(ch(lh_full) - ch(lo_full))
        dL = float(lh_full[:, 0].mean() - lo_full[:, 0].mean())
        dSat = float(sat(ha[..., :3][w]).mean() - sat(oa[..., :3][w]).mean())
        mo, mh = oa[..., :3][w].mean(0), ha[..., :3][w].mean(0)
        dh = (hue_deg(mh) - hue_deg(mo) + 180) % 360 - 180
        return name, (dE16, dE4, dCh, dSat, dh, dL, float(ch(lo_full)))
    except Exception as e:
        return name, "err:%s" % e


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--orig", required=True)
    ap.add_argument("--set", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--jobs", type=int, default=4)
    a = ap.parse_args()
    jobs = []
    for root, _, fs in os.walk(a.set):
        for f in sorted(fs):
            if RN.fullmatch(f) and os.path.exists(os.path.join(a.orig, f)):
                jobs.append((f, os.path.join(a.orig, f), os.path.join(root, f)))
    jobs = [(n, o, h) for n, o, h in jobs]
    with open(a.out, "w") as out, ProcessPoolExecutor(min(a.jobs, 4)) as ex:
        out.write("name\tdE16\tdE4\tdChroma\tdSat\tdHue\tdL\torigChroma\tsource\n")
        for (n, o, h), (n2, r) in zip(jobs, ex.map(measure, jobs, chunksize=8)):
            if r is None or isinstance(r, str):
                continue
            src = os.path.basename(os.path.dirname(h))
            out.write(n + "\t" + "\t".join("%.3f" % x for x in r) + "\t" + src + "\n")
    print("done", len(jobs))


if __name__ == "__main__":
    main()

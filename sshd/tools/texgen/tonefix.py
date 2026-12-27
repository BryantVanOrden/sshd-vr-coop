#!/usr/bin/env python3
"""Colour fidelity fix for HD textures: keep the game's own colour, take only the detail from the HD picture.

  out = HD + upscale_bicubic( orig - reduce(HD) )       per channel in CIE Lab, opaque texels only, alpha untouched
reduce() is the box filter down to the original's size (a low-pass matched to the original's resolution), so reduce(out) equals the
original (up to the residual smoothing below) while everything finer than one original texel is the HD picture's.
Why: texmatch's `henriko` profile (also used for the deconstructor / arkup packs) restores colour only at 1/24 of the texture size, so
moss patches and warm-tint variation at medium scale came out grey-beige (Skyloft plaza floor). `generated` already uses sigma 0.
Detail preserving: the residual is always a low-pass of at least 1.5 original texels (before: sigma 0 when the structure
agreed, which replaced the HD picture's content at the original's own scale by the original's and softened about one texture in ten, p10
detail ratio 0.66; now p10 0.97, mean dE at 1/16 scale 0.37 against 0.28).
Residual smoothing by structural agreement (luminance correlation of reduce(HD) with the original): >= 0.80 none (exact colour),
0.55-0.80 sigma 1.5 original texels, below 0.55 (same material, other layout) sigma size/12 so the colour field follows the
art but no ghost of the original's pattern is painted onto different art.
Skipped by the caller: normal maps, flat / mask / data textures (texgen.classify), textures with no decoded original.
"""
import os, sys
import numpy as np
from PIL import Image
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from colorerr import srgb2lab, lab2srgb
from texgen import classify
Image.MAX_IMAGE_PIXELS = None
LUMA = np.array([0.299, 0.587, 0.114], np.float32)


def _resize(a, size, rs):
    return np.stack([np.asarray(Image.fromarray(np.ascontiguousarray(a[..., c]), "F").resize(size, rs)) for c in range(a.shape[2])], -1)


def _blur(a, sigma):
    if sigma < 0.3:
        return a
    r = max(1, int(round(sigma * 3)))
    k = np.exp(-0.5 * (np.arange(-r, r + 1) / sigma) ** 2).astype(np.float32); k /= k.sum()
    for ax in (0, 1):
        n = a.shape[ax]
        pad = [(0, 0)] * a.ndim; pad[ax] = (r, r)
        p = np.pad(a, pad, mode="wrap" if n > r else "edge")
        out = np.zeros_like(a)
        for i, w in enumerate(k):
            sl = [slice(None)] * a.ndim; sl[ax] = slice(i, i + n)
            out += w * p[tuple(sl)]
        a = out
    return a


def analyse(orig, hd):
    """-> (meanDE at original size, corr) or None when the texture is not eligible."""
    o = np.asarray(orig, np.float32)
    if classify(np.asarray(orig), 0):
        return None
    w = (o[..., 3] > 128).astype(np.float32)
    if w.sum() < 16:
        return None
    ow, oh = orig.size
    h = np.asarray(hd, np.float32)
    hr = _resize(np.dstack([h[..., :3] * w_up(w, hd.size)[..., None], w_up(w, hd.size)[..., None]]), (ow, oh), Image.BOX) if hd.size != orig.size else np.dstack([h[..., :3] * w[..., None], w[..., None]])
    d = hr[..., :3] / np.maximum(hr[..., 3:], 1e-4)
    m = w > 0
    de = float(np.sqrt(((srgb2lab(o[..., :3]) - srgb2lab(d)) ** 2).sum(-1))[m].mean())
    lo, ld = o[..., :3] @ LUMA, d @ LUMA
    corr = 1.0 if lo[m].std() < 1 or ld[m].std() < 1 else float(np.corrcoef(lo[m], ld[m])[0, 1])
    return de, corr, w, d


def w_up(w, size):
    return np.asarray(Image.fromarray(w).resize(size, Image.NEAREST))


def fix(orig, hd, de_min=0.6, sigma_min=None):  # default sigma 1.5 original texels (TONEFIX_SIGMA overrides; 0 = the old exact transfer)
    """Returns (fixed RGBA PIL image or None when no change is needed / eligible, info)."""
    a = analyse(orig, hd)
    if a is None:
        return None, dict(action="skip")
    de, corr, w, d = a
    if de < de_min:
        return None, dict(action="ok", de=de, corr=corr)
    ow, oh = orig.size
    o = np.asarray(orig, np.float32)
    sigma = 0.0 if corr >= 0.80 else (1.5 if corr >= 0.55 else min(16.0, max(1.5, max(ow, oh) / 12)))
    if sigma_min is None:
        sigma_min = float(os.environ.get("TONEFIX_SIGMA", "1.5"))
    if sigma_min > 0:  # detail-preserving: the colour correction is a low-pass of at least this many original texels
        sigma = max(sigma, sigma_min)
    res = srgb2lab(o[..., :3]) - srgb2lab(d)
    m = w[..., None]
    # opaque-only, normalised smoothing (the colour of transparent texels carries no information)
    num = _blur(res * m, sigma) if sigma else res * m
    den = _blur(m, sigma) if sigma else m
    wide = _blur(res * m, min(16.0, max(2.0, max(ow, oh) / 16))); wd = _blur(m, min(16.0, max(2.0, max(ow, oh) / 16)))
    res = np.where(den > 0.05, num / np.maximum(den, 1e-4), wide / np.maximum(wd, 1e-4))
    h = np.asarray(hd, np.float32)
    res_up = res if hd.size == orig.size else _resize(res, hd.size, Image.BICUBIC)
    lab = srgb2lab(h[..., :3]) + res_up
    rgb = lab2srgb(lab)
    out = np.concatenate([np.clip(rgb, 0, 255), h[..., 3:]], -1).round().astype(np.uint8)
    return Image.fromarray(out, "RGBA"), dict(action="fixed", de=de, corr=corr, sigma=sigma)


if __name__ == "__main__":
    o, h, out = sys.argv[1:4]
    r, info = fix(Image.open(o).convert("RGBA"), Image.open(h).convert("RGBA"))
    print(info)
    if r is not None:
        r.save(out)

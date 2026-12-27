#!/usr/bin/env python3
"""Colour / tone matching of replacement textures to the game's own originals (Sky Recomp, Skyward Sword HD).

Why: neither the generated upscales (Real-ESRGAN) nor Henriko's hand-made 4K pack keep the game's look.
  * generated: the model flattens painterly grain (cobbles, dirt) and shifts local colour a little;
  * Henriko: a re-painted pack. Tone is darker / greyer on average, and some textures are different art
    (the mossy green stair stone is plain grey stone, a colourful tile floor is blue brick).

What it does, per texture (originals = decoded RGBA PNGs with the same Ryujinx names, from romfs_scan.py / texgen src):
  1. d = replacement reduced (box filter) to the original size.
  2. mean/std match: per channel affine map of d onto the original's statistics (std gain clipped to [lo, hi],
     weighted by the original's alpha), applied to the full-size replacement.
  3. low-frequency colour transfer: delta = lowpass(original - d') at the ORIGINAL resolution, bicubic-upsampled and added to the
     replacement. sigma = 0 makes the reduced result equal the original exactly (generated: restores the painterly
     mid frequencies the model smoothed); a larger sigma keeps the pack's own mid-frequency structure and only restores
     colour / lighting (Henriko).
  4. alpha comes from the replacement untouched; RGB is clamped.
Safety rules (a texture is NOT matched, and by default not written, when):
  * the replacement is a different picture: luminance correlation with the original (at original size) < tone_corr (0.30):
    `restyled`, dropped, so the faithful upscale of the original (or the original itself) shows;
  * 0.30 <= correlation < min_corr (0.55 / 0.50): same material in another layout, only the global tone is matched (`tone`);
  * its alpha cut-out differs from the original's (`alpha-differs`): dropped;
  * the original has no usable opaque area (< 16 texels).
Never modifies the input pack; writes only into --out.

  python sshd/tools/texgen/texmatch.py --orig work/orig_all --pack packs/henriko-ss4k/4k/textures \
      --out packs/henriko-ss4k-matched --profile henriko
  python sshd/tools/texgen/texmatch.py --orig packs/generated/src --pack packs/generated/4k --out packs/generated_v2/4k --profile generated
"""
import argparse, os, re, shutil, sys, time
import numpy as np
from PIL import Image
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import alpha_resize

from texgen import classify  # the same skip rules as the generator (masks, normal maps, data textures)

PROFILES = {
    # sigma: lowpass of the colour correction in original pixels (None = fraction of the size); gain clip; strength of mean/std step
    # min_corr: structure match needed for the spatial colour transfer; tone_corr: below min_corr but above this the
    # picture is the same material in another layout: only the global per-channel tone is matched (no spatial transfer);
    # below tone_corr the replacement is a different picture and is dropped.
    "generated": dict(sigma=0.0, gain=(0.85, 1.25), min_corr=0.50, tone_corr=0.30),
    "henriko": dict(sigma=None, sigma_frac=1 / 24, gain=(0.75, 1.35), min_corr=0.55, tone_corr=0.30),
}
RUNTIME_NAME = re.compile(r"tex2d_[0-9a-f]{32}_\d+x\d+x1_0x0\.png")  # runtime/nvn/custom_tex.c accepts only this
LUMA = np.array([0.299, 0.587, 0.114], np.float32)


def gauss_blur(a, sigma):
    """Separable Gaussian with wrap padding (game textures tile); a is HxWxC float32."""
    if sigma <= 0.05:
        return a
    r = max(1, int(round(sigma * 3)))
    k = np.exp(-0.5 * (np.arange(-r, r + 1) / sigma) ** 2).astype(np.float32)
    k /= k.sum()
    for ax in (0, 1):
        n = a.shape[ax]
        pad = [(0, 0)] * 3
        pad[ax] = (r, r)
        p = np.pad(a, pad, mode="wrap" if n > 1 else "edge")
        out = np.zeros_like(a)
        for i, w in enumerate(k):
            sl = [slice(None)] * 3
            sl[ax] = slice(i, i + n)
            out += w * p[tuple(sl)]
        a = out
    return a


def resize_f(a, size, resample):
    """Resize HxWxC float32 via per-channel PIL 'F' images."""
    chans = [np.asarray(Image.fromarray(np.ascontiguousarray(a[..., c]), "F").resize(size, resample)) for c in range(a.shape[2])]
    return np.stack(chans, axis=2)


def match(orig_rgba, rep_rgba, prof):
    """Returns (result RGBA PIL image or None, info dict)."""
    ow, oh = orig_rgba.size
    why = classify(np.asarray(orig_rgba), 0)
    if why:
        return None, dict(action="skip-" + why)
    o = np.asarray(orig_rgba, np.float32)
    oa = o[..., 3]
    w = (oa > 128).astype(np.float32)
    if w.sum() < 16:
        return None, dict(action="skip-no-opaque")
    rw, rh = rep_rgba.size
    r = np.asarray(rep_rgba, np.float32)
    d = resize_f(r[..., :3], (ow, oh), Image.BOX)
    orgb = o[..., :3]
    # structure check (luminance correlation over the opaque area)
    lo, ld = orgb @ LUMA, d @ LUMA
    m = w > 0
    if lo[m].std() < 1.0 or ld[m].std() < 1.0:
        corr = 1.0
    else:
        corr = float(np.corrcoef(lo[m], ld[m])[0, 1])
    info = dict(corr=round(corr, 3))
    ra = r[..., 3]
    ra_o = np.asarray(Image.fromarray(ra.astype(np.uint8)).resize((ow, oh), Image.BOX), np.float32)
    if abs(float(ra_o.mean()) - float(oa.mean())) > 20 or float(np.abs(ra_o - oa).mean()) > 40:
        info["action"] = "alpha-differs"
        return None, info
    tone_only = corr < prof["min_corr"]
    if corr < prof["tone_corr"]:
        info["action"] = "restyled"
        return None, info
    # per-channel mean/std match on the opaque texels
    lo_g, hi_g = prof["gain"]
    gain, bias = np.ones(3, np.float32), np.zeros(3, np.float32)
    for c in range(3):
        so, sd = orgb[..., c][m].std(), d[..., c][m].std()
        g = float(np.clip(so / sd, lo_g, hi_g)) if sd > 1e-3 else 1.0
        gain[c] = g
        bias[c] = orgb[..., c][m].mean() - g * d[..., c][m].mean()
    d2 = d * gain + bias
    # colour residual at original resolution, low-passed, applied to the full-size replacement
    sigma = prof["sigma"] if prof["sigma"] is not None else max(1.0, max(ow, oh) * prof["sigma_frac"])
    res = (orgb - d2)
    # texels outside the opaque area carry no information: fill them with the opaque mean residual
    mean_res = (res * w[..., None]).sum((0, 1)) / w.sum()
    res = np.where(m[..., None], res, mean_res)
    res = gauss_blur(res, sigma)
    if tone_only:
        res = np.zeros_like(res)  # same material, other layout: the global tone only
    res_up = res if (rw, rh) == (ow, oh) else resize_f(res, (rw, rh), Image.BICUBIC)
    out_rgb = np.clip(r[..., :3] * gain + bias + res_up, 0, 255)
    out = np.concatenate([out_rgb, r[..., 3:4]], axis=2).round().astype(np.uint8)
    info.update(action="tone" if tone_only else "matched", gain=gain.round(2).tolist(), shift=(bias).round(1).tolist(), sigma=round(float(sigma), 1))
    return Image.fromarray(out, "RGBA"), info


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--orig", required=True, help="folder of decoded original textures (same file names)")
    ap.add_argument("--pack", required=True, help="folder of replacement PNGs (read only)")
    ap.add_argument("--out", required=True)
    ap.add_argument("--profile", choices=sorted(PROFILES), default="generated")
    ap.add_argument("--min-corr", type=float, default=None)
    ap.add_argument("--sigma", type=float, default=None, help="override colour-residual blur (original pixels)")
    ap.add_argument("--out2k", default="", help="also write the light set here: twice the original size, never above 2048")
    ap.add_argument("--copy-unchecked", action="store_true", help="copy replacements that have no decoded original (run-time generated UI textures) unchanged")
    ap.add_argument("--only", default="")
    ap.add_argument("--runtime-only", action="store_true",
                    help="skip names the runtime would never load (per-mip files `_1x0`..`_9x0`, `-2` / ` 0` copies, digit prefixes)")
    ap.add_argument("--limit", type=int, default=0)
    ap.add_argument("--redo", action="store_true")
    a = ap.parse_args()
    prof = dict(PROFILES[a.profile])
    if a.min_corr is not None:
        prof["min_corr"] = a.min_corr
    if a.sigma is not None:
        prof["sigma"] = a.sigma
    if os.path.abspath(a.out) == os.path.abspath(a.pack):
        sys.exit("refusing to write into the input pack")
    os.makedirs(a.out, exist_ok=True)
    rep_path = os.path.join(a.out, "texmatch.tsv")
    old = {}
    if os.path.exists(rep_path) and not a.redo:
        for l in open(rep_path, encoding="utf8"):
            f = l.rstrip("\n").split("\t")
            old[f[0]] = f
    log = open(rep_path, "a" if not a.redo else "w", encoding="utf8")
    n = nm = nr = nx = nt = 0
    t0 = time.time()
    for name in sorted(os.listdir(a.pack)):
        if not (name.startswith("tex2d_") and name.endswith(".png")) or a.only not in name:
            continue
        if a.runtime_only and not RUNTIME_NAME.fullmatch(name):
            continue
        if name in old:
            continue
        if a.limit and n >= a.limit:
            break
        n += 1
        op = os.path.join(a.orig, name)
        if not os.path.exists(op):
            log.write(f"{name}\tno-original\n"); nx += 1
            if a.copy_unchecked:
                shutil.copyfile(os.path.join(a.pack, name), os.path.join(a.out, name))
            continue
        try:
            res, info = match(Image.open(op).convert("RGBA"), Image.open(os.path.join(a.pack, name)).convert("RGBA"), prof)
        except Exception as e:
            log.write(f"{name}\tfailed:{e}\n"); nx += 1; continue
        if res is None and info["action"] == "no-original":
            pass
        if res is not None:
            res.save(os.path.join(a.out, name))
            if a.out2k:
                os.makedirs(a.out2k, exist_ok=True)
                k = min(2.0 * max(Image.open(op).size), 2048) / max(res.size)
                cls = alpha_resize.classify(Image.open(op))[0]
                (alpha_resize.resize(res, (max(1, round(res.width * k)), max(1, round(res.height * k))), cls) if k < 1 else res).save(os.path.join(a.out2k, name))
            nm += 1
            nt += info["action"] == "tone"
        else:
            nr += 1
        log.write(f"{name}\t{info['action']}\t{info.get('corr', '')}\t{info.get('gain', '')}\t{info.get('shift', '')}\n")
        log.flush()
    print(f"{n} textures: matched {nm} (of which tone-only {nt}), dropped (restyled / unusable) {nr}, no original / failed {nx} in {time.time() - t0:.0f}s")


if __name__ == "__main__":
    main()

#!/usr/bin/env python
"""Eye-pair check for the Quest stereo path (LARECOMP_SSHD_XR_EYEDUMP, runtime/xr/README.md "Eye check").

  python sshd/tools/eyecheck.py <eye0.png> <eye1.png> --fov0 l r u d --fov1 l r u d [--ipd 0.0626] [--out prefix]

fov = the tangents each eye image was submitted with (the [eyedump] log line, "fov(tan l r u d)"). Each image is reprojected onto a common
tangent-space grid over the part both eyes see (so a different field per eye - the per-eye fit - drops out), then 32 px blocks are matched
between the eyes (SAD, +-90 px horizontally, +-10 px vertically). A correct stereo pair has: vertical disparity ~0, horizontal disparity >= 0
(left-eye feature right of the right-eye one) growing toward the camera, and on the floor disparity ~ ipd * (-ty) / eye height (a line through 0 at the horizon).
Prints the statistics and writes <prefix>_common_{0,1}.png, <prefix>_anaglyph.png, <prefix>_disp.png.
"""
import argparse, sys
import numpy as np
from PIL import Image

def to_common(img, fov, W, H, tx, ty):
    l, r, u, d = fov
    cx, hx, cy, hy = (r - l) / 2, (l + r) / 2, (u - d) / 2, (u + d) / 2
    h, w = img.shape[:2]
    # tangent -> pixel (x right; y: top row is up)
    px = ((tx - cx) / hx + 1) * 0.5 * w - 0.5
    py = (1 - (ty - cy) / hy) * 0.5 * h - 0.5
    x0 = np.clip(np.floor(px).astype(int), 0, w - 2); y0 = np.clip(np.floor(py).astype(int), 0, h - 2)
    fx = (px - x0)[..., None]; fy = (py - y0)[..., None]
    a = img[y0, x0] * (1 - fx) + img[y0, x0 + 1] * fx
    b = img[y0 + 1, x0] * (1 - fx) + img[y0 + 1, x0 + 1] * fx
    return a * (1 - fy) + b * fy

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('e0'); ap.add_argument('e1')
    ap.add_argument('--fov0', nargs=4, type=float, required=True)
    ap.add_argument('--fov1', nargs=4, type=float, required=True)
    ap.add_argument('--ipd', type=float, default=0.0626)
    ap.add_argument('--ppt', type=float, default=400.0, help='common grid pixels per unit tangent')
    ap.add_argument('--out', default='eyecheck')
    a = ap.parse_args()
    i0 = np.asarray(Image.open(a.e0).convert('RGB')).astype(np.float32)
    i1 = np.asarray(Image.open(a.e1).convert('RGB')).astype(np.float32)
    f0, f1 = a.fov0, a.fov1
    lo_x = max(-f0[0], -f1[0]); hi_x = min(f0[1], f1[1]); lo_y = max(-f0[3], -f1[3]); hi_y = min(f0[2], f1[2])
    W = int((hi_x - lo_x) * a.ppt); H = int((hi_y - lo_y) * a.ppt)
    tx = lo_x + (np.arange(W) + 0.5) / a.ppt
    ty = hi_y - (np.arange(H) + 0.5) / a.ppt
    TX, TY = np.meshgrid(tx, ty)
    c0 = to_common(i0, f0, W, H, TX, TY); c1 = to_common(i1, f1, W, H, TX, TY)
    Image.fromarray(c0.clip(0, 255).astype(np.uint8)).save(a.out + '_common_0.png')
    Image.fromarray(c1.clip(0, 255).astype(np.uint8)).save(a.out + '_common_1.png')
    ana = np.stack([c0.mean(2), c1.mean(2), c1.mean(2)], 2)
    Image.fromarray(ana.clip(0, 255).astype(np.uint8)).save(a.out + '_anaglyph.png')
    g0 = c0.mean(2); g1 = c1.mean(2)
    B = 32; MX = 90; MY = 10
    ny, nx = H // B, W // B
    best = np.full((ny, nx), 1e18, np.float32); bdx = np.zeros((ny, nx), np.int32); bdy = np.zeros((ny, nx), np.int32)
    # a feature at x in eye 0 sits at x - dx in eye 1 (dx > 0 = nearer than infinity); search g1 shifted
    pad = np.pad(g1, ((MY, MY), (MX, MX)), mode='edge')
    for dy in range(-MY, MY + 1):
        for dx in range(-MX, MX + 1):
            sh = pad[MY + dy:MY + dy + H, MX - dx:MX - dx + W]
            sad = np.abs(g0 - sh)[:ny * B, :nx * B].reshape(ny, B, nx, B).sum((1, 3))
            m = sad < best
            best[m] = sad[m]; bdx[m] = dx; bdy[m] = dy
    # texture mask: ignore flat blocks
    var = g0[:ny * B, :nx * B].reshape(ny, B, nx, B).std((1, 3))
    ok = (var > 8) & (best / (B * B) < 12)
    print('common grid %dx%d (tan x %.3f..%.3f, y %.3f..%.3f), %d / %d textured blocks matched' % (W, H, lo_x, hi_x, lo_y, hi_y, ok.sum(), (var > 8).sum()))
    dxs = bdx[ok] / a.ppt; dys = bdy[ok]
    print('vertical disparity (px, common grid): mean %.2f, median %.1f, |dy|<=1 for %.0f%% of blocks, 95%% within +-%.1f px' % (dys.mean(), np.median(dys), 100 * (abs(dys) <= 1).mean(), np.percentile(abs(dys), 95)))
    print('horizontal disparity (tan): min %.4f  median %.4f  max %.4f  (dx>=0 for %.0f%%)' % (dxs.min(), np.median(dxs), dxs.max(), 100 * (dxs >= -1 / a.ppt).mean()))
    print('  = %.2f / %.2f / %.2f deg at the centre; the IPD of %.1f mm would give %.4f tan at 1 m' % (np.degrees(np.arctan(dxs.min())), np.degrees(np.arctan(np.median(dxs))), np.degrees(np.arctan(dxs.max())), a.ipd * 1000, a.ipd))
    # floor model: lower half of the picture (ty < -0.1): disparity ~ ipd * (-ty) / h
    yy = np.repeat(ty[:ny * B].reshape(ny, B).mean(1)[:, None], nx, 1)
    sel = ok & (yy < -0.15)
    if sel.sum() > 20:
        t = -yy[sel]; dd = bdx[sel] / a.ppt
        k = float((t * dd).sum() / (t * t).sum())   # through the origin
        res = dd - k * t
        print('floor-ish blocks (ty < -0.15): %d, fit disparity = %.4f * (-ty) (through 0); implied eye height ipd / slope = %.2f m, residual rms %.4f tan, corr %.2f' %
              (sel.sum(), k, a.ipd / k if k > 0 else float('nan'), float(np.sqrt((res ** 2).mean())), float(np.corrcoef(t, dd)[0, 1])))
    # disparity map picture
    dm = np.where(ok, bdx, 0).astype(np.float32)
    v = np.kron((dm - dm.min()) / max(1, dm.max() - dm.min()), np.ones((B, B)))
    Image.fromarray((v * 255).astype(np.uint8)).save(a.out + '_disp.png')
    return 0

if __name__ == '__main__':
    sys.exit(main())

#!/usr/bin/env python3
"""Batch texture upscaler for Sky Recomp (Skyward Sword HD).

Reads the textures dumped by SKYRECOMP_TEXTURE_DUMP (packs/generated/src, Ryujinx-named PNGs + manifest.tsv),
upscales the colour ones with Real-ESRGAN (realesrgan-ncnn-vulkan, Vulkan, no CUDA) and writes the same file
names to packs/generated/4k (x4 up to 512 px, x2 for 1024 / 2048; never above 4096) and
packs/generated/2k (twice the original size, capped at 2048: the light set for Android / Quest).

Run it isolated:   python -I sshd/tools/texgen/texgen.py [options]
Needs: Python 3 + Pillow + numpy (no other downloads); the upscaler under packs/tools/realesrgan-ncnn-vulkan.

Rules (documented in docs/texture-packs.md):
  * non-colour formats (BC4 / BC5 / R8 / RG8: masks, normal maps, LUT-like data) are skipped, and so are
    textures that look like normal maps (blue-dominant, red/green near 128), pure greys and flat images:
    they keep their original look (no file written); "skipped:<reason>" goes to the log.
  * tiling is kept seamless: textures whose opposite edges continue each other are wrap-padded before the
    model runs and cropped after (others are edge-padded).
  * alpha is not seen by the model: transparent texels get the colour of their nearest opaque neighbour
    (no dark halo), the RGB is upscaled by the model and the alpha channel with Lanczos.
  * resumable: files already in 4k (and 2k) are skipped; per-texture timing goes to texgen.log.
  * guards: pauses while the game runs or a file of TEXGEN_LOCKS (a list of paths) exists; stops (exit 3) when the GPU has under 600 MiB free.
"""
import argparse, atexit, os, subprocess, sys, tempfile, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import numpy as np
from PIL import Image

ROOT = os.environ.get("HD_PACKS", "packs")
LOCKS = [p for p in os.environ.get("TEXGEN_LOCKS", "").split(os.pathsep) if p]
MIN_FREE_MIB = 600
NONCOLOR_FMT = {0x01, 0x0D, 0x49, 0x4A, 0x4B, 0x4C}  # R8, RG8, BC4, BC5 (NVN format codes)


def gpu_free_mib():
    try:
        out = subprocess.run(["nvidia-smi", "--query-gpu=memory.free", "--format=csv,noheader,nounits"],
                             capture_output=True, text=True, timeout=20).stdout
        return int(out.split()[0])
    except Exception:
        return 0


def game_running(ignore_my_lock=False):
    if any(os.path.exists(p) for p in (LOCKS[1:] if ignore_my_lock else LOCKS)):
        return True
    try:
        out = subprocess.run(["tasklist", "/NH"], capture_output=True, text=True, timeout=20).stdout.lower()
        return "skyrecomp.exe" in out
    except Exception:
        return False


MATCH = [True]
WAITED = [0.0]  # seconds spent paused (the --budget counts working time only)


HELD = [False]
MY_LOCK = LOCKS[0] if LOCKS else None


def take_lock():
    """Create the first lock file of TEXGEN_LOCKS (exclusive), for programs that look for it; nothing to do without one."""
    if not MY_LOCK:
        return True
    try:
        fd = os.open(MY_LOCK, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    except FileExistsError:
        return False
    os.write(fd, ("sshd-quest texgen: upscaler batch, %s, short\n" % time.strftime("%Y-%m-%dT%H:%M:%S")).encode())
    os.close(fd)
    if game_running(ignore_my_lock=True):  # a game slipped in between the check and the lock: give way
        os.remove(MY_LOCK)
        return False
    HELD[0] = True
    return True


def release_lock():
    if HELD[0]:
        HELD[0] = False
        try:
            os.remove(MY_LOCK)
        except OSError:
            pass


def wait_for_guards(check_gpu, hold=False):
    paused = False
    t_wait = time.time()
    while True:
        if HELD[0] and not game_running(ignore_my_lock=True):
            break
        if not HELD[0] and not game_running():
            if not hold or take_lock():
                break
        if not paused:
            print("paused: a game run is active", flush=True)
            paused = True
        time.sleep(4)
    WAITED[0] += time.time() - t_wait
    if check_gpu:
        free = gpu_free_mib()
        if free < MIN_FREE_MIB:
            print(f"stopping: only {free} MiB GPU memory free (< {MIN_FREE_MIB})", flush=True)
            sys.exit(3)


def load_manifest(src):
    rows = {}
    p = os.path.join(src, "manifest.tsv")
    if os.path.exists(p):
        for line in open(p, encoding="utf8"):
            f = line.rstrip("\n").split("\t")
            if len(f) >= 5 and f[0] not in rows:
                rows[f[0]] = (int(f[1], 16), f[4])
    # The offline census (romfs_scan.py) lists every texture of the romfs with its NVN format: name, fmt, w, h, ...
    p = os.path.join(os.path.dirname(src), "romfs_index.tsv")
    if os.path.exists(p):
        for line in open(p, encoding="utf8"):
            f = line.rstrip("\n").split("\t")
            if len(f) >= 6 and f[0].startswith("tex2d_") and f[0] not in rows:
                rows[f[0]] = (int(f[1], 16), f[5])
    return rows


def data_texture_reason(rgba):
    """Textures whose RGB is not a picture: they must keep the game's own data (no replacement of any kind).
    channel-mask: opaque and only one colour channel carries information (splat / blend / lookup data);
    dark-detail:  opaque and dark all over (multiplicative grime / AO / shadow overlays; a model turns the speckle into mush)."""
    rgb = rgba[..., :3].astype(np.float32)
    if int(rgba[..., 3].min()) < 255:
        return None
    sd = rgb.reshape(-1, 3).std(axis=0)
    if sd.max() > 12 and np.sort(sd)[1] < 0.25 * sd.max():
        return "channel-mask"
    lum = rgb @ np.array([0.299, 0.587, 0.114], np.float32)
    if lum.mean() < 40 and lum.max() < 120:
        return "dark-detail"
    return None


def classify(rgba, fmt):
    """Return None when the texture should be upscaled, else the skip reason."""
    if min(rgba.shape[:2]) <= 8:
        return "ramp-strip"  # a 1D lookup (toon / light ramp): replacing one made Link glossy (datatex.py)
    if fmt in NONCOLOR_FMT:
        return "noncolor-format"
    rgb = rgba[..., :3].astype(np.int16)
    if int(rgb.max() - rgb.min()) < 6 and int(rgba[..., 3].max() - rgba[..., 3].min()) < 6:
        return "flat"
    m = rgb.reshape(-1, 3).mean(axis=0)
    if m[2] > 185 and 105 < m[0] < 150 and 105 < m[1] < 150 and rgb[..., 2].std() < 30:
        return "normal-map"
    if int(np.abs(rgb[..., 0] - rgb[..., 1]).max()) <= 3 and int(np.abs(rgb[..., 1] - rgb[..., 2]).max()) <= 3 \
            and rgba[..., 3].min() == 255:
        return "grey-mask"
    return data_texture_reason(rgba)


def is_tileable(rgb):
    a = rgb.astype(np.float32)
    h, w = a.shape[:2]
    if w < 16 or h < 16:
        return False
    def edge(e, inner):  # edge seam vs the typical neighbour step
        return float(np.abs(e).mean()), float(np.abs(inner).mean())
    sx, ix = edge(a[:, 0] - a[:, -1], a[:, 1:] - a[:, :-1])
    sy, iy = edge(a[0] - a[-1], a[1:] - a[:-1])
    return sx <= 1.6 * ix + 2 and sy <= 1.6 * iy + 2


def bleed(rgb, alpha, iters=32):
    """Fill the colour of fully / mostly transparent texels from the nearest opaque neighbours (no dark halo)."""
    known = alpha > 8
    if known.all() or not known.any():
        return rgb
    out = rgb.copy()
    known = known.copy()
    for _ in range(iters):
        if known.all():
            break
        acc = np.zeros(out.shape, np.float32)
        cnt = np.zeros(known.shape, np.float32)
        for dy, dx in ((1, 0), (-1, 0), (0, 1), (0, -1), (1, 1), (1, -1), (-1, 1), (-1, -1)):
            k = np.roll(known, (dy, dx), (0, 1))
            c = np.roll(out, (dy, dx), (0, 1)).astype(np.float32)
            acc += c * k[..., None]
            cnt += k
        fill = (~known) & (cnt > 0)
        out[fill] = (acc[fill] / cnt[fill][:, None]).round().astype(np.uint8)
        known |= fill
    return out


def choose_model(rgb):
    """--model auto: flat graphic textures (icons, trim, few colours) get the anime model (crisp ink edges); painterly
    surfaces (terrain, stone, wood, cloth) get plain x4plus. The anime model invents ink lines in painterly noise
    (cracks drawn into grass) where x4plus stays neutral (docs/texture-packs.md, proof/model_compare_close.png)."""
    lum = rgb.astype(np.float32) @ np.array([0.3, 0.59, 0.11], np.float32)
    g = np.maximum(np.abs(np.diff(lum, axis=1))[:-1], np.abs(np.diff(lum, axis=0))[:, :-1])
    flat, strong = float((g < 2).mean()), float((g > 25).mean())  # graphic = big flat areas bounded by hard edges
    return "realesrgan-x4plus-anime" if flat > 0.4 and strong > 0.04 else "realesrgan-x4plus"


def choose_scale(w, h):
    """x4 for small textures (up to 512), x2 for already-large ones (1024 / 2048); nothing is made bigger than 4096."""
    m = max(w, h)
    if m <= 512:
        return 4
    return 2 if m * 2 <= 4096 else 0


def upscale_file(exe, model, name, src_path, out4k, out2k, tile, tmp):
    im = Image.open(src_path).convert("RGBA")
    w, h = im.size
    scale = choose_scale(w, h)
    if not scale:
        return "skipped:already-large", 0.0
    px = np.asarray(im)
    t0 = time.time()
    rgb, alpha = px[..., :3], px[..., 3]
    has_alpha = int(alpha.min()) < 255
    if has_alpha:
        rgb = bleed(rgb, alpha)
    pad = 16
    mode = "wrap" if is_tileable(rgb) else "edge"
    padded = np.pad(rgb, ((pad, pad), (pad, pad), (0, 0)), mode=mode)
    if model == "auto":
        model = choose_model(rgb)
    inp, outp = os.path.join(tmp, "in.png"), os.path.join(tmp, "out.png")
    Image.fromarray(padded).save(inp)
    if os.path.exists(outp):
        os.remove(outp)
    r = subprocess.run([exe, "-i", inp, "-o", outp, "-n", model, "-s", "4", "-t", str(tile), "-g", "0", "-j", "1:1:1",
                        "-m", os.path.join(os.path.dirname(exe), "models")], capture_output=True, text=True)
    if r.returncode or not os.path.exists(outp):
        return "failed:" + (r.stderr or r.stdout).strip().replace("\n", " ")[-120:], time.time() - t0
    big = Image.open(outp).convert("RGB")
    big = big.crop((pad * 4, pad * 4, pad * 4 + w * 4, pad * 4 + h * 4))
    tw, th = w * scale, h * scale
    if scale != 4:
        big = big.resize((tw, th), Image.LANCZOS)
    if has_alpha:
        a = Image.fromarray(alpha).resize((tw, th), Image.LANCZOS)
        big = big.convert("RGBA")
        big.putalpha(a)
    if MATCH[0]:  # colour / grain back to the original (texmatch.py, profile "generated"): the model adds detail only
        import texmatch
        rgba = big if has_alpha else big.convert("RGBA")
        matched, info = texmatch.match(im, rgba, texmatch.PROFILES["generated"])
        if matched is None:
            return "skipped:match-" + info["action"] + str(info.get("corr", "")), time.time() - t0
        big = matched if has_alpha else matched.convert("RGB")
    big.save(os.path.join(out4k, name), optimize=False)
    # The light set (Android / Quest): twice the original size, never above 2048 (made from the x4 result).
    k = min(2.0 * max(w, h), 2048) / max(tw, th)
    if k < 1:
        big.resize((max(1, round(tw * k)), max(1, round(th * k))), Image.LANCZOS).save(os.path.join(out2k, name))
    else:
        big.save(os.path.join(out2k, name))
    return f"ok x{scale} {tw}x{th} {model} {mode}{' alpha' if has_alpha else ''}", time.time() - t0


atexit.register(lambda: release_lock())


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--root", default=os.path.join(ROOT, "generated"))
    ap.add_argument("--tools", default=os.path.join(ROOT, "tools", "realesrgan-ncnn-vulkan"))
    ap.add_argument("--model", default="auto", help="realesrgan-x4plus | realesrgan-x4plus-anime | realesr-animevideov3-x4 | auto (by texture class)")
    ap.add_argument("--tile", type=int, default=128, help="model tile size (VRAM: smaller = less)")
    ap.add_argument("--limit", type=int, default=0, help="stop after this many textures (0 = all)")
    ap.add_argument("--only", default="", help="substring filter on file names")
    ap.add_argument("--out", default="", help="output sub-folder suffix (compare models: --out _x4plus)")
    ap.add_argument("--no-match", action="store_true", help="write the raw model output (default: colour / grain matched to the original by texmatch.py)")
    ap.add_argument("--no-gpu-check", action="store_true")
    ap.add_argument("--hold-lock", action="store_true", help="hold the first file of TEXGEN_LOCKS while running")
    ap.add_argument("--budget", type=int, default=0, help="stop after this many seconds (short batches)")
    ap.add_argument("--max-dim", type=int, default=0, help="only textures whose larger side is <= this (0 = all)")
    ap.add_argument("--min-dim", type=int, default=0, help="only textures whose larger side is >= this")
    a = ap.parse_args()
    MATCH[0] = not a.no_match
    src = os.path.join(a.root, "src")
    out4k, out2k = os.path.join(a.root, "4k" + a.out), os.path.join(a.root, "2k" + a.out)
    os.makedirs(out4k, exist_ok=True)
    os.makedirs(out2k, exist_ok=True)
    exe = os.path.join(a.tools, "realesrgan-ncnn-vulkan.exe")
    man = load_manifest(src)
    def big_side(n):  # tex2d_<hash>_<w>x<h>x1_0x0.png
        try:
            w, h = n.split("_")[2].split("x")[:2]
            return max(int(w), int(h))
        except Exception:
            return 0
    # Small and medium textures first (most surfaces, fast); the 1024 / 2048 ones last.
    names = sorted((n for n in os.listdir(src) if n.startswith("tex2d_") and n.endswith(".png") and a.only in n
                    and (not a.max_dim or big_side(n) <= a.max_dim) and big_side(n) >= a.min_dim),
                   key=lambda n: (big_side(n) >= 1024, big_side(n) < 128, big_side(n), n))
    logp = os.path.join(a.root, "texgen.log")
    prior_skips = set()
    if os.path.exists(logp):  # (skips are decided from the file alone, so they are not redone either)
        for line in open(logp, encoding="utf8"):
            f = line.split("\t")
            if len(f) > 1 and f[1].startswith("skipped"):
                prior_skips.add(f[0])
    log = open(logp, "a", encoding="utf8")
    done = skipped = failed = 0
    t_all = time.time()
    with tempfile.TemporaryDirectory(prefix="texgen_") as tmp:
        for i, name in enumerate(names):
            if os.path.exists(os.path.join(out4k, name)) or name in prior_skips:
                continue
            if a.limit and done + skipped >= a.limit:
                break
            if a.budget and time.time() - t_all - WAITED[0] > a.budget:
                print("budget used up", flush=True)
                break
            wait_for_guards(not a.no_gpu_check and i % 4 == 0, a.hold_lock)
            fmt = man.get(name, (0, ""))[0]
            p = os.path.join(src, name)
            t0 = time.time()
            reason = classify(np.asarray(Image.open(p).convert("RGBA")), fmt)
            if reason:
                status, dt = "skipped:" + reason, time.time() - t0
                skipped += 1
            else:
                status, dt = upscale_file(exe, a.model, name, p, out4k, out2k, a.tile, tmp)
                if status.startswith("ok"):
                    done += 1
                elif status.startswith("failed"):
                    failed += 1
                else:
                    skipped += 1
            line = f"{name}\t{status}\t{dt:.2f}s\t{a.model}"
            log.write(line + "\n")
            log.flush()
            print(f"[{i + 1}/{len(names)}] {line}", flush=True)
    release_lock()
    el = time.time() - t_all
    print(f"done {done}, skipped {skipped}, failed {failed} in {el:.0f}s ({done * 60 / max(el, 1):.1f} textures/min)")


if __name__ == "__main__":
    main()

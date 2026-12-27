#!/usr/bin/env python3
"""Pictures of the speaking characters, rendered on the processor from your own romfs dump, for the private
"who says which line" page. Output is derived from the game's files: never commit it (work/ is git-ignored).

  python sshd/tools/voices/portraits.py [--romfs <romfs>] [--jobs 3] [--only SUBSTR] [--sheet out.png] [--list]

Writes work/voices/portraits/<archive>_<model>.png (480x600) and index.json. Archives are unpacked once into
work/voices/portraits/_cache. Textures are ASTC: the runtime's decoder (runtime/nvn/astc.c) is built once into the
cache with the clang of sshd/tools/env.sh (needs `clang` on PATH for that first run).
"""
import argparse, ctypes, glob, json, math, multiprocessing as mp, os, shutil, struct, subprocess, sys

import numpy as np
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
OUT = os.path.join(ROOT, 'work', 'voices', 'portraits')
CACHE = os.path.join(OUT, '_cache')
ROMFS = os.environ.get('ROMFS', 'extracted/romfs')
W, H, SS = 480, 600, 2
BG = (232, 233, 236)


def u32(d, o): return struct.unpack_from('>I', d, o)[0]
def i32(d, o): return struct.unpack_from('>i', d, o)[0]
def u16(d, o): return struct.unpack_from('>H', d, o)[0]
def s16(d, o): return struct.unpack_from('>h', d, o)[0]
def f32(d, o): return struct.unpack_from('>f', d, o)[0]
def cstr(d, o): return d[o:d.index(b'\0', o)].decode('latin1')


def group(d, o):
    out = []
    for i in range(1, u32(d, o + 4) + 1):
        e = o + 8 + 16 * i
        no, do = u32(d, e + 8), u32(d, e + 12)
        out.append((cstr(d, o + no) if no else '', o + do))
    return out


# ---------------------------------------------------------------- archives
def lz11(d):
    n = d[1] | d[2] << 8 | d[3] << 16
    p = 4
    if n == 0:
        n = struct.unpack_from('<I', d, 4)[0]
        p = 8
    out = bytearray()
    while len(out) < n:
        f = d[p]
        p += 1
        if f == 0 and len(out) + 8 <= n:
            out += d[p:p + 8]
            p += 8
            continue
        for m in (128, 64, 32, 16, 8, 4, 2, 1):
            if len(out) >= n:
                break
            if not f & m:
                out.append(d[p])
                p += 1
                continue
            b = d[p]
            t = b >> 4
            if t > 1:
                c, off = t + 1, ((b & 15) << 8 | d[p + 1]) + 1
                p += 2
            elif t == 0:
                c, off = ((b & 15) << 4 | d[p + 1] >> 4) + 17, ((d[p + 1] & 15) << 8 | d[p + 2]) + 1
                p += 3
            else:
                c, off = ((b & 15) << 12 | d[p + 1] << 4 | d[p + 2] >> 4) + 273, ((d[p + 2] & 15) << 8 | d[p + 3]) + 1
                p += 4
            s = len(out) - off
            out += out[s:s + c] if off >= c else (out[s:] * (c // off + 1))[:c]
    return bytes(out)


def u8_files(d):
    root = u32(d, 4)
    n = u32(d, root + 8)
    nt = root + n * 12
    files, stack = {}, []
    for i in range(1, n):
        w0, a, b = struct.unpack_from('>III', d, root + i * 12)
        nm = cstr(d, nt + (w0 & 0xFFFFFF))
        while stack and stack[-1][1] <= i:
            stack.pop()
        if w0 >> 24 == 1:
            stack.append((nm, b))
        else:
            files['/'.join([s[0] for s in stack] + [nm])] = d[a:a + b]
    return files


def _unpack(path):
    d = open(path, 'rb').read()
    if path.endswith('.LZ'):
        d = lz11(d)
    found = []
    for n, b in u8_files(d).items():
        if ('/' + n).count('/oarc/') and n.endswith('.arc'):
            name = n.split('/')[-1][:-4]
            p = os.path.join(CACHE, name + '.arc')
            if not os.path.exists(p):
                t = '%s.%d' % (p, os.getpid())
                with open(t, 'wb') as f:
                    f.write(b)
                try:
                    os.replace(t, p)
                except OSError:
                    os.remove(t)
            found.append(name)
    return found


def unpack_all(romfs, jobs):
    """every oarc/*.arc of the object pack and the stage archives -> CACHE (once)"""
    mark = os.path.join(CACHE, '_done')
    if os.path.exists(mark):
        return
    fs = [os.path.join(romfs, 'Object', 'NX', 'ObjectPack.arc.LZ')] + glob.glob(os.path.join(romfs, 'Stage', '*', 'NX', '*.LZ'))
    with mp.Pool(jobs) as pool:
        for _ in pool.imap_unordered(_unpack, fs):
            pass
    open(mark, 'w').close()


def arc(name):
    with open(os.path.join(CACHE, name + '.arc'), 'rb') as f:
        return u8_files(f.read())


# ---------------------------------------------------------------- textures
def astc_dll():
    p = os.path.join(CACHE, 'astc.dll' if os.name == 'nt' else 'astc.so')
    if not os.path.exists(p):
        cc = shutil.which('clang') or shutil.which('gcc') or 'clang'
        subprocess.check_call([cc, '-O2', '-shared', '-o', p, os.path.join(ROOT, 'runtime', 'nvn', 'astc.c')] + (['-Wl,--export-all-symbols'] if os.name == 'nt' else ['-fPIC']))
    lib = ctypes.CDLL(p)
    lib.astc_decode_ldr.argtypes = [ctypes.c_char_p] + [ctypes.c_uint32] * 4 + [ctypes.c_bool, ctypes.c_void_p]
    return lib


ASTC = [(4, 4), (5, 4), (5, 5), (6, 5), (6, 6), (8, 5), (8, 6), (8, 8), (10, 5), (10, 6), (10, 8), (10, 10), (12, 10), (12, 12)]
_lib = None


def deswizzle(src, wb, hb, bpb, bh):
    while bh > 0 and hb <= (8 << bh) // 2:
        bh -= 1
    row = wb * bpb
    wg = (row + 63) // 64
    x = np.arange(0, row, 16)[None, :]
    y = np.arange(hb)[:, None]
    gx, gy = x >> 6, y >> 3
    bs = 512 << bh
    off = (gy >> bh) * wg * bs + gx * bs + (gy & ((1 << bh) - 1)) * 512
    xi, yi = x & 63, y & 7
    off = off + (((xi >> 5) << 8) | ((yi >> 1) << 6) | (((xi >> 4) & 1) << 5) | ((yi & 1) << 4))
    s = np.frombuffer(src, np.uint8)
    need = int(off.max()) + 16
    if need > len(s):
        s = np.concatenate([s, np.zeros(need - len(s), np.uint8)])
    return s[off[..., None] + np.arange(16)].reshape(hb, -1)[:, :row].tobytes()


def bc_decode(lin, w, h, kind):
    """BC1/2/3 (NVN 0x42..0x47) through PIL's DDS reader"""
    import io
    four = {1: b'DXT1', 2: b'DXT3', 3: b'DXT5'}[kind]
    hdr = struct.pack('<4s7I44x2I4s20x5I', b'DDS ', 124, 0x1007, h, w, len(lin), 0, 0, 32, 4, four, 0x1000, 0, 0, 0, 0)
    return np.array(Image.open(io.BytesIO(hdr + lin)).convert('RGBA'))


def decode_xtx(t):
    global _lib
    _, fmt, w, h, _depth, _dim, _levels, bh, data = t
    if 0x79 <= fmt <= 0x94:
        bw, bhh = ASTC[(fmt - 0x79) % 14]
        wb, hb = (w + bw - 1) // bw, (h + bhh - 1) // bhh
        lin = deswizzle(data, wb, hb, 16, bh)
        out = np.zeros((h, w, 4), np.uint8)
        _lib = _lib or astc_dll()
        _lib.astc_decode_ldr(lin, w, h, bw, bhh, fmt >= 0x87, out.ctypes.data)
        return out
    if 0x42 <= fmt <= 0x47:
        kind = {0x42: 1, 0x43: 2, 0x44: 3, 0x45: 3, 0x46: 1, 0x47: 2}[fmt]
        bpb = 8 if kind == 1 else 16
        return bc_decode(deswizzle(data, (w + 3) // 4, (h + 3) // 4, bpb, bh), w, h, kind)
    if fmt in (0x25, 0x38):
        return np.frombuffer(deswizzle(data, w, h, 4, bh), np.uint8).reshape(h, w, 4).copy()
    raise ValueError('texture format %#x' % fmt)


def xtx_textures(d):
    p = u32le(d, 4)
    infos, datas = {}, {}
    while p + 0x24 <= len(d) and d[p:p + 4] == b'HBvN':
        hs, ds, doff, typ, idx = struct.unpack_from('<IQQII', d, p + 4)
        if typ == 2:
            infos[idx] = d[p + hs:p + hs + ds]
        elif typ == 3:
            datas[idx] = (p + doff, ds)
        p += hs + ds if typ != 3 else doff + ds
    out = []
    for idx in sorted(infos):
        b = infos[idx]
        if len(b) < 0x70 or idx + 1 not in datas:
            continue
        v = struct.unpack_from('<%dI' % (len(b) // 4), b)
        off, ds = datas[idx + 1]
        out.append((idx, v[7], v[3], v[4], v[5], v[6], max(v[8], 1), v[0x6c // 4], d[off:off + ds]))
    return out


def u32le(d, o): return struct.unpack_from('<I', d, o)[0]


# the textures the HD version kept in the console's own formats, inside the BRRES
def gx_decode(d, o):
    data = o + u32(d, o + 0x10)
    w, h, fmt = u16(d, o + 0x1c), u16(d, o + 0x1e), u32(d, o + 0x20)
    bw, bh, size = {0: (8, 8, 32), 1: (8, 4, 32), 2: (8, 4, 32), 3: (4, 4, 32), 4: (4, 4, 32), 5: (4, 4, 32), 6: (4, 4, 64), 14: (8, 8, 32)}[fmt]
    tx, ty = (w + bw - 1) // bw, (h + bh - 1) // bh
    a = np.frombuffer(d, np.uint8, tx * ty * size, data).reshape(ty * tx, size).astype(np.int32)
    n = ty * tx

    def c565(v):
        return np.stack([(v >> 11) * 255 // 31, ((v >> 5) & 63) * 255 // 63, (v & 31) * 255 // 31, np.full_like(v, 255)], -1)
    if fmt == 14:
        s = a.reshape(n, 4, 8)
        c0, c1 = s[..., 0] * 256 + s[..., 1], s[..., 2] * 256 + s[..., 3]
        p0, p1 = c565(c0), c565(c1)
        four = (c0 > c1)[..., None]
        p2 = np.where(four, (2 * p0 + p1) // 3, (p0 + p1) // 2)
        p3 = np.where(four, (p0 + 2 * p1) // 3, (p0 + p1) // 2)
        p3[..., 3] = np.where(four[..., 0], 255, 0)
        pal = np.stack([p0, p1, p2, p3], 2)                                  # n, 4 sub-blocks, 4 colours, rgba
        idx = ((s[..., 4:8, None] >> np.array([6, 4, 2, 0])) & 3)            # n, 4, 4 rows, 4
        px = pal[np.arange(n)[:, None, None, None], np.arange(4)[None, :, None, None], idx]
        blocks = px.reshape(n, 2, 2, 4, 4, 4).transpose(0, 1, 3, 2, 4, 5).reshape(n, 8, 8, 4)
    else:
        if fmt == 0:
            v = np.stack([a >> 4, a & 15], -1).reshape(n, -1) * 17
            px = np.stack([v, v, v, v], -1)
        elif fmt == 1:
            px = np.stack([a, a, a, a], -1)
        elif fmt == 2:
            i, al = (a & 15) * 17, (a >> 4) * 17
            px = np.stack([i, i, i, al], -1)
        elif fmt == 6:
            px = np.stack([a[:, 1:32:2], a[:, 32:64:2], a[:, 33:64:2], a[:, 0:32:2]], -1)
        else:
            v = a[:, 0::2] * 256 + a[:, 1::2]
            if fmt == 3:
                px = np.stack([v & 255] * 3 + [v >> 8], -1)
            elif fmt == 4:
                px = c565(v)
            else:
                op = v >= 0x8000
                px = np.where(op[..., None],
                              np.stack([((v >> 10) & 31) * 255 // 31, ((v >> 5) & 31) * 255 // 31, (v & 31) * 255 // 31, np.full_like(v, 255)], -1),
                              np.stack([((v >> 8) & 15) * 17, ((v >> 4) & 15) * 17, (v & 15) * 17, ((v >> 12) & 7) * 255 // 7], -1))
        blocks = px.reshape(n, bh, bw, 4)
    im = blocks.reshape(ty, tx, bh, bw, 4).transpose(0, 2, 1, 3, 4).reshape(ty * bh, tx * bw, 4)
    return im[:h, :w].astype(np.uint8).copy()


# ---------------------------------------------------------------- BRRES
class Brres:
    def __init__(self, files):
        self.d = d = files['g3d/model.brres']
        self.sec = {}
        for n, o in group(d, u16(d, 0x0c) + 8):
            self.sec[n.split('(')[0]] = dict(group(d, o))
        self.models = self.sec.get('3DModels', {})
        self.anims = self.sec.get('AnmChr', {})
        # textures: a TEX0 of 1x1 is a stub whose pixels are the xtx's next texture (same order); the others hold them themselves
        self._tex, self._stub = {}, {}
        x = xtx_textures(files['g3d/model.xtx']) if 'g3d/model.xtx' in files else []
        stubs = [(n, o) for n, o in self.sec.get('Textures', {}).items() if u16(d, o + 0x1c) == 1 and u16(d, o + 0x1e) == 1]
        for (n, _), t in zip(stubs, x):
            self._stub[n] = t

    def texture(self, name):
        if name not in self._tex:
            o = self.sec.get('Textures', {}).get(name)
            self._tex[name] = decode_xtx(self._stub[name]) if name in self._stub else gx_decode(self.d, o) if o else None
        return self._tex[name]


def rotm(r):
    x, y, z = [math.radians(a) for a in r]
    cx, sx, cy, sy, cz, sz = math.cos(x), math.sin(x), math.cos(y), math.sin(y), math.cos(z), math.sin(z)
    rx = np.array([[1, 0, 0], [0, cx, -sx], [0, sx, cx]])
    ry = np.array([[cy, 0, sy], [0, 1, 0], [-sy, 0, cy]])
    rz = np.array([[cz, -sz, 0], [sz, cz, 0], [0, 0, 1]])
    return rz @ ry @ rx


def srt(sc, rot, tr):
    m = np.eye(4)
    m[:3, :3] = rotm(rot) @ np.diag(sc)
    m[:3, 3] = tr
    return m


def _track0(d, o, fmt, rot):
    """value of an animation track at frame 0"""
    if fmt == 1:    # I4
        step, base = f32(d, o + 8), f32(d, o + 12)
        return base + step * ((u32(d, o + 16) >> 12) & 0xFFF)
    if fmt == 2:    # I6
        step, base = f32(d, o + 8), f32(d, o + 12)
        return base + step * u16(d, o + 18)
    if fmt == 3:    # I12
        return f32(d, o + 12)
    if fmt == 4:    # L1
        return f32(d, o + 4) + f32(d, o) * d[o + 8]
    if fmt == 5:    # L2
        return f32(d, o + 4) + f32(d, o) * u16(d, o + 8)
    return f32(d, o)  # L4


def chr0_pose(d, o):
    """-> {bone name: (scale|None, rot|None, trans|None)} at frame 0"""
    out = {}
    ver = u32(d, o + 8)
    for name, e in group(d, o + u32(d, o + 0x10)):
        code = u32(d, e + 4)
        p = e + 8

        def vec(n, const_bits, fmt, rot):
            nonlocal p
            vals = []
            for i in range(n):
                if code & (1 << (const_bits + i)):
                    vals.append(f32(d, p))
                else:
                    vals.append(_track0(d, e + u32(d, p), fmt, rot))
                p += 4
            return vals
        sc = rt = tr = None
        if code & 2:      # identity
            sc, rt, tr = [1, 1, 1], [0, 0, 0], [0, 0, 0]
        else:
            if code & (1 << 3):
                sc = [1, 1, 1]
            if code & (1 << 5):
                rt = [0, 0, 0]
            if code & (1 << 6):
                tr = [0, 0, 0]
            if code & (1 << 22):
                if code & (1 << 4):
                    sc = vec(1, 13, (code >> 25) & 3, False) * 3
                else:
                    sc = vec(3, 13, (code >> 25) & 3, False)
            if code & (1 << 23):
                rt = vec(3, 16, (code >> 27) & 7, True)
            if code & (1 << 24):
                tr = vec(3, 19, (code >> 30) & 3, False)
        out[name] = (sc, rt, tr)
    return out


class Model:
    def __init__(self, br, name, pose=None):
        self.br, self.name = br, name
        d = self.d = br.d
        mo = self.mo = br.models[name]

        def sec(off):
            v = u32(d, mo + off)
            return group(d, mo + v) if v else []
        bones = []
        for nm, bo in sec(0x14):
            bones.append(dict(name=nm, off=bo, idx=u32(d, bo + 0x0c), mtx=u32(d, bo + 0x10), sc=struct.unpack_from('>3f', d, bo + 0x20),
                              rot=struct.unpack_from('>3f', d, bo + 0x2c), tr=struct.unpack_from('>3f', d, bo + 0x38), po=i32(d, bo + 0x5c)))
        byoff = {b['off']: b for b in bones}
        for b in bones:
            b['par'] = byoff[b['off'] + b['po']] if b['po'] else None
        self.bones = {b['name']: b for b in bones}
        bind, posed = {}, {}

        def world(b, cache, anim):
            if b['idx'] not in cache:
                sc, rt, tr = b['sc'], b['rot'], b['tr']
                if anim and b['name'] in anim:
                    a = anim[b['name']]
                    sc, rt, tr = a[0] or sc, a[1] or rt, a[2] or tr
                m = srt(sc, rt, tr)
                if b['par'] is not None:
                    m = world(b['par'], cache, anim) @ m
                cache[b['idx']] = m
            return cache[b['idx']]
        for b in bones:
            world(b, bind, None)
            world(b, posed, pose)
        self.world = {b['name']: posed[b['idx']] for b in bones}
        # matrix id -> (matrix for the vertices, is it a single bone)
        self.mtx = {b['mtx']: posed[b['idx']] for b in bones}
        single = {b['mtx']: (posed[b['idx']] @ np.linalg.inv(bind[b['idx']])) for b in bones}
        byidx = {b['idx']: b for b in bones}
        mixes, draws = [], []
        for dn, do in sec(0x10):
            p = do
            while True:
                op = d[p]
                if op == 5 and dn == 'NodeMix':
                    single.setdefault(u16(d, p + 1), single.get(byidx[u16(d, p + 3)]['mtx']))
                    p += 5
                elif op == 3 and dn == 'NodeMix':
                    mid, n = u16(d, p + 1), d[p + 3]
                    p += 4
                    mixes.append((mid, [(u16(d, p + 6 * i), f32(d, p + 6 * i + 2)) for i in range(n)]))
                    p += 6 * n
                elif op == 4 and dn.startswith('Draw'):
                    draws.append((u16(d, p + 1), u16(d, p + 3), dn))
                    p += 8
                elif op == 2:
                    p += 5
                elif op == 6:
                    p += 4
                else:
                    break
        for mid, l in mixes:
            self.mtx[mid] = sum(w * single[r] for r, w in l)
        self.draws = sorted(draws, key=lambda x: x[2] != 'DrawOpa')
        self.arrays = {}
        for kind, off in (('pos', 0x18), ('nrm', 0x1c), ('col', 0x20), ('uv', 0x24)):
            for _, o in sec(off):
                self.arrays[(kind, u32(d, o + 0x10))] = o
        self.mats = [(n, o) for n, o in sec(0x30)]
        self.polys = [(n, o) for n, o in sec(0x38)]

    def array(self, kind, i):
        d, o = self.d, self.arrays[(kind, i)]
        data = o + u32(d, o + 8)
        comp = u32(d, o + 0x14)
        fmt = u32(d, o + 0x18)
        if kind == 'col':
            return None
        ncomp = 3 if kind == 'pos' and comp else 3 if kind == 'nrm' else 2
        div, stride, count = d[o + 0x1c], d[o + 0x1d], u16(d, o + 0x1e)
        if kind == 'nrm':
            div = {1: 6, 3: 14}.get(fmt, 0)  # fixed by the hardware for normals
            ncomp = 3
        if kind == 'pos' and not comp:
            ncomp = 2
        t = {0: 'u1', 1: 'i1', 2: '>u2', 3: '>i2', 4: '>f4'}[fmt]
        size = np.dtype(t).itemsize
        raw = np.frombuffer(d, np.uint8, stride * count, data).reshape(count, stride)
        v = raw[:, :ncomp * size].copy().view(t).reshape(count, ncomp).astype(np.float32)
        if fmt != 4:
            v /= float(1 << div)
        if ncomp == 2 and kind == 'pos':
            v = np.c_[v, np.zeros(count, np.float32)]
        return v

    def material(self, i):
        d, o = self.d, self.mats[i][1]
        nt, lo = u32(d, o + 0x2c), u32(d, o + 0x30)
        layers = []
        for k in range(nt):
            l = o + lo + k * 0x34
            layers.append((cstr(d, l + u32(d, l)), u32(d, l + 0x18), u32(d, l + 0x1c)))
        # alpha compare (BP register 0xF3) in the material's display lists
        chunk = d[o:o + u32(d, o)]
        cut = None
        j = chunk.find(b'\x61\xf3')
        if j >= 0:
            v = chunk[j + 2] << 16 | chunk[j + 3] << 8 | chunk[j + 4]
            c0, c1, ref0 = (v >> 16) & 7, (v >> 19) & 7, v & 255
            cut = ref0 if c0 in (4, 6) else 0 if c0 == 7 and c1 == 7 else None
        return dict(name=self.mats[i][0], layers=layers, cut=cut, xlu=bool(u32(d, o + 0x10) & 0x80000000), cull=u32(d, o + 0x18))

    def mesh(self, pi):
        """-> (positions, normals|None, uvs|None) per triangle corner, posed, shape (n,3,*)"""
        d, o = self.d, self.polys[pi][1]
        node = i32(d, o + 8)
        lo = hi = 0
        p, end = o + 0x18 + u32(d, o + 0x20), 0
        end = p + u32(d, o + 0x1c)
        while p < end:
            if d[p] == 8:
                reg, val = d[p + 1], u32(d, p + 2)
                if reg == 0x50:
                    lo = val
                elif reg == 0x60:
                    hi = val
                p += 6
            elif d[p] == 0x10:
                p += 5 + (u16(d, p + 1) + 1) * 4
            else:
                p += 1
        fields = []
        for i in range(9):
            if lo >> i & 1:
                fields.append(('pn' if i == 0 else 'tm', 1))
        for name, sh in (('pos', 9), ('nrm', 11), ('col0', 13), ('col1', 15)):
            t = lo >> sh & 3
            if t:
                fields.append((name, t))
        for i in range(8):
            t = hi >> (2 * i) & 3
            if t:
                fields.append(('uv%d' % i, t))
        arrs = {}
        ids = {'pos': (0x48, 'pos'), 'nrm': (0x4a, 'nrm'), 'uv0': (0x50, 'uv')}
        for k, (off, kind) in ids.items():
            i = s16(d, o + off)
            if i >= 0 and (kind, i) in self.arrays:
                arrs[k] = self.array(kind, i)
        size = sum(2 if t == 3 else 1 for _, t in fields)
        slots = {}
        P, N, U, M = [], [], [], []
        p = o + 0x24 + u32(d, o + 0x2c)
        end = p + u32(d, o + 0x28)
        while p < end:
            cmd = d[p]
            if cmd == 0:
                p += 1
                continue
            if cmd in (0x20, 0x28, 0x30, 0x38):
                if cmd == 0x20:
                    slots[(u16(d, p + 3) & 0xFFF) // 12] = u16(d, p + 1)
                p += 5
                continue
            if cmd < 0x80:
                break
            n = u16(d, p + 1)
            p += 3
            raw = np.frombuffer(d, np.uint8, n * size, p).reshape(n, size).astype(np.int64)
            p += n * size
            col, val = 0, {}
            for name, t in fields:
                if t == 3:
                    val[name] = raw[:, col] * 256 + raw[:, col + 1]
                    col += 2
                else:
                    val[name] = raw[:, col]
                    col += 1
            prim = cmd & 0xF8
            tri = []
            if prim == 0x90:
                tri = [(i, i + 1, i + 2) for i in range(0, n - 2, 3)]
            elif prim == 0x98:
                tri = [(i, i + 1, i + 2) if i % 2 == 0 else (i + 1, i, i + 2) for i in range(n - 2)]
            elif prim == 0xA0:
                tri = [(0, i, i + 1) for i in range(1, n - 1)]
            elif prim == 0x80:
                tri = [t for i in range(0, n - 3, 4) for t in ((i, i + 1, i + 2), (i, i + 2, i + 3))]
            if not tri:
                continue
            tri = np.array(tri)
            if 'pn' in val:
                mids = np.array([slots.get(s // 3, 0) for s in val['pn']])
            else:
                mids = np.full(n, node)
            P.append(arrs['pos'][val['pos']][tri])
            M.append(mids[tri])
            N.append(arrs['nrm'][val['nrm']][tri] if 'nrm' in arrs else np.zeros((len(tri), 3, 3), np.float32))
            U.append(arrs['uv0'][val['uv0']][tri] if 'uv0' in arrs else np.zeros((len(tri), 3, 2), np.float32))
        if not P:
            return None
        P, N, U, M = (np.concatenate(x) for x in (P, N, U, M))
        outp, outn = P.astype(np.float64), N.astype(np.float64)
        for mid in np.unique(M):
            m = self.mtx.get(int(mid))
            if m is None:
                continue
            sel = M == mid
            outp[sel] = outp[sel] @ m[:3, :3].T + m[:3, 3]
            outn[sel] = outn[sel] @ m[:3, :3].T
        return outp, outn, U


# ---------------------------------------------------------------- what to draw
EXTRA_TEX = ('lm', 'highlight', 'ramp', 'toon', 'env', 'sphere')


def parts_of(model, base_m=None, hide=()):
    """-> [(P, N, U, texture RGBA|None, wrapS, wrapT, alpha cut)]; base_m = 4x4 the whole model hangs on (an attached head/hair)"""
    out = []
    for mi, pi, _ in model.draws:
        mat = model.material(mi)
        if any(h in mat['name'] or h in model.polys[pi][0] for h in hide):
            continue
        mesh = model.mesh(pi)
        if mesh is None:
            continue
        P, N, U = mesh
        if base_m is not None:
            P = P @ base_m[:3, :3].T + base_m[:3, 3]
            N = N @ base_m[:3, :3].T
        tex, ws, wt = None, 1, 1
        for name, s, t in mat['layers']:
            if name.lower().startswith(EXTRA_TEX):
                continue
            tex = model.br.texture(name)
            ws, wt = s, t
            if tex is not None:
                break
        cut = mat['cut']
        if 'eye' in mat['name'].lower() and 'eyeball' not in mat['name'].lower() and model.br.sec.get('Textures') and 'eye_mat' != mat['name']:
            cut = 128      # the lid picture: its transparent part is the opening the eyeball shows through
        if cut is None:
            cut = 0
        if mat['xlu'] and cut == 0:
            cut = 96
        out.append((P, N, U, tex, ws, wt, cut))
    return out


# ---------------------------------------------------------------- rasterizer
try:
    from numba import njit
except ImportError:  # slow, but works
    def njit(**_):
        return lambda f: f


@njit(cache=False)
def raster(S, Z, U, L, tex, ws, wt, cut, col, zbuf, bias):
    th, tw = tex.shape[0], tex.shape[1]
    hh, ww = zbuf.shape
    for i in range(S.shape[0]):
        x0, y0, x1, y1, x2, y2 = S[i, 0, 0], S[i, 0, 1], S[i, 1, 0], S[i, 1, 1], S[i, 2, 0], S[i, 2, 1]
        den = (y1 - y2) * (x0 - x2) + (x2 - x1) * (y0 - y2)
        if abs(den) < 1e-9:
            continue
        ax = max(int(np.floor(min(x0, x1, x2))), 0)
        bx = min(int(np.ceil(max(x0, x1, x2))), ww - 1)
        ay = max(int(np.floor(min(y0, y1, y2))), 0)
        by = min(int(np.ceil(max(y0, y1, y2))), hh - 1)
        for y in range(ay, by + 1):
            py = y + 0.5
            for x in range(ax, bx + 1):
                px = x + 0.5
                a = ((y1 - y2) * (px - x2) + (x2 - x1) * (py - y2)) / den
                b = ((y2 - y0) * (px - x2) + (x0 - x2) * (py - y2)) / den
                c = 1.0 - a - b
                if a < -1e-6 or b < -1e-6 or c < -1e-6:
                    continue
                z = a * Z[i, 0] + b * Z[i, 1] + c * Z[i, 2] + bias
                if z <= zbuf[y, x]:
                    continue
                u = a * U[i, 0, 0] + b * U[i, 1, 0] + c * U[i, 2, 0]
                v = a * U[i, 0, 1] + b * U[i, 1, 1] + c * U[i, 2, 1]
                if ws == 0:
                    u = min(max(u, 0.0), 0.9999)
                elif ws == 2:
                    u = u % 2.0
                    u = 1.9999 - u if u > 1.0 else u
                else:
                    u = u % 1.0
                if wt == 0:
                    v = min(max(v, 0.0), 0.9999)
                elif wt == 2:
                    v = v % 2.0
                    v = 1.9999 - v if v > 1.0 else v
                else:
                    v = v % 1.0
                fx = u * tw - 0.5
                fy = v * th - 0.5
                ix = int(np.floor(fx))
                iy = int(np.floor(fy))
                fx -= ix
                fy -= iy
                xa, xb = max(ix, 0), min(ix + 1, tw - 1)
                ya, yb = max(iy, 0), min(iy + 1, th - 1)
                r = g = bl = al = 0.0
                for (tx, ty, w) in ((xa, ya, (1 - fx) * (1 - fy)), (xb, ya, fx * (1 - fy)), (xa, yb, (1 - fx) * fy), (xb, yb, fx * fy)):
                    r += tex[ty, tx, 0] * w
                    g += tex[ty, tx, 1] * w
                    bl += tex[ty, tx, 2] * w
                    al += tex[ty, tx, 3] * w
                if cut > 0 and al < cut:
                    continue
                zbuf[y, x] = z
                lit = a * L[i, 0] + b * L[i, 1] + c * L[i, 2]
                col[y, x, 0] = min(r * lit, 255.0)
                col[y, x, 1] = min(g * lit, 255.0)
                col[y, x, 2] = min(bl * lit, 255.0)


def render(parts, box, yaw=18.0, pitch=4.0):
    """box = (lo, hi) of what must be in the frame, in view space"""
    R = view_matrix(yaw, pitch)
    lo, hi = box
    ww, hh = W * SS, H * SS
    scale = min(ww * 0.94 / max(hi[0] - lo[0], 1e-3), hh * 0.94 / max(hi[1] - lo[1], 1e-3))
    cx, cy = (lo[0] + hi[0]) / 2, (lo[1] + hi[1]) / 2
    col = np.zeros((hh, ww, 3), np.float32)
    col[:] = BG
    zbuf = np.full((hh, ww), -1e18)
    light = np.array([0.35, 0.45, 0.82])
    light /= np.linalg.norm(light)
    white = np.full((1, 1, 4), 255, np.uint8)
    white[0, 0, :3] = 170
    for k, (P, N, U, tex, ws, wt, cut) in enumerate(parts):
        V = P @ R.T
        S = np.empty(V.shape[:2] + (2,))
        S[..., 0] = (V[..., 0] - cx) * scale + ww / 2
        S[..., 1] = hh / 2 - (V[..., 1] - cy) * scale
        n = N @ R.T
        n /= np.maximum(np.linalg.norm(n, axis=2, keepdims=True), 1e-9)
        d = n @ light
        L = 0.72 + 0.36 * np.clip(d, 0, 1) + 0.04 * n[..., 1]
        raster(S, V[..., 2].astype(np.float64), U.astype(np.float64), L, np.ascontiguousarray(white if tex is None else tex),
               ws, wt, cut, col, zbuf, k * 1e-4)
    im = Image.fromarray(col.clip(0, 255).astype(np.uint8))
    return im.resize((W, H), Image.LANCZOS)


def view_matrix(yaw, pitch):
    a, b = math.radians(-yaw), math.radians(pitch)
    ry = np.array([[math.cos(a), 0, math.sin(a)], [0, 1, 0], [-math.sin(a), 0, math.cos(a)]])
    rx = np.array([[1, 0, 0], [0, math.cos(b), -math.sin(b)], [0, math.sin(b), math.cos(b)]])
    return rx @ ry


# ---------------------------------------------------------------- the table
def E(arc_, model=None, who=None, actor='', note='', **kw):
    return dict(arc=arc_, model=model or arc_, character=who, actors=actor.split(), note=note, **kw)


def K(eye, hair):
    """a Kikwi's eye and leaf-hair models on its head"""
    return [dict(arc='ForestMan', model='ForestManEye' + eye), dict(arc='ForestMan', model='ForestManHair' + hair)]


# who is who: the archive names and the actor table of the decompilation, then the looks. "likely" in a note = not certain.
TABLE = [
    E('Alink', 'pl_body', 'Link', frame='bust', attach=[dict(arc='Alink', model='pl_head', joint='head'), dict(arc='Alink', model='al_face', joint='head')], actor='Link'),
    E('Zelda', 'Zelda_body', 'Zelda', actor='NpcZld', frame='bust', attach=[dict(arc='Zelda_face', model='Zelda_face'), dict(arc='Zelda_hair', model='Zelda_hair'),
      dict(arc='Zelda_handL', model='Zelda_handL', joint='HandL'), dict(arc='Zelda_handR', model='Zelda_handR', joint='HandR')]),
    E('ZeldaG', 'ZeldaG_body', 'Zelda', note='goddess-ceremony / later white dress', frame='bust', attach=[dict(arc='Zelda_face', model='Zelda_face'), dict(arc='ZeldaG_hair', model='ZeldaG_hair')]),
    E('SwordGirl', who='Fi', actor='NpcSha'),
    E('Rival', who='Groose', actor='NpcRvl', anim_arc='RivalCmnAnm'),
    E('KobunA', who='Cawlin', actor='NpcKbn'),
    E('KobunB', who='Stritch', actor='NpcKbn2'),
    E('SenpaiA', who='Pipit', actor='NpcSenp'),
    E('SenpaiB', who='Karane', actor='NpcSenb'),
    E('FriendA', who='Fledge', actor='NpcCbFd'),
    E('Daishinkan', who='Gaepora', actor='NpcDsk', note='likely'),
    E('DaishinkanN', who='Gaepora', actor='NpcDskN', note='night'),
    E('ShinkanA', who='Owlan', actor='NpcSkn', anim_arc='Shinkan_motion'),
    E('ShinkanB', who='Horwell', actor='NpcSkn2'),
    E('Lord', who='Eagus', actor='NpcKnld', note='knight commander, likely Eagus'),
    E('YoungInpa', who='Impa', actor='NpcGhm'),
    E('OldInpa', who='The Old One', actor='NpcOim', anim_arc='OldInpa_sit', frame='bust', zoom=80),
    E('Girahim', who='Ghirahim', actor='NpcGzl'),
    E('BLastBoss', 'LastBoss', 'Demise', frame='bust'),
    E('Terry', who='Beedle', actor='NpcTer', anim='Terry_TalkWait'),
    E('DevilA', who='Batreaux', actor='NpcAkum', anim_arc='Devil', note='demon form'),
    E('DevilB', who='Batreaux', actor='NpcAkuH', anim_arc='Devil', note='as a human'),
    E('Waterdragon', who='Faron', actor='NpcSha', hide=('Bodywater',)),
    E('WaterdragonL', who='Faron', note='healed or large version', hide=('Bodywater',)),
    E('Firedragon', who='Eldin', actor='NpcFdr', hide=('Bodyfire',)),
    E('Thunderdragon', who='Lanayru', actor='NpcTdr', hide=('m_cloud', 'm_Thunder')),
    E('Nusi', who='Levias', frame='whole', yaw=65),
    E('DesertRobot', who='Ancient robot', actor='NpcRobot', anim_arc='DesertRobot_motion', frame='whole'),
    E('DesertRobot', who='LD-301S Scrapper', actor='NpcSlrb NpcSlb2', anim_arc='DesertRobot_motion', suffix='scrapper', frame='whole',
      note='likely: the robot body with the porter propeller', attach=[dict(arc='DesertRobot_Sal', model='DesertRobot_Sal_Propeller')]),
    E('DesertRobotN', who='Ancient robot', note='not yet restored (no power)', frame='whole'),
    E('DesertRobotCap', who='LD-301N Skipper', actor='NpcDrbC', anim_arc='DesertRobot_motion', frame='whole'),
    E('Captain', who=None, note='robot pirate boss (Scervo), not a speaker of speakers.py', yaw=195),
    E('GoronA', who='Gorko', actor='NpcGra', note='the Goron with the map'),
    E('GoronC', who='Golo', actor='NpcGrc', note='Golo or Gortram: likely'),
    E('GoronD', who='Gortram', actor='NpcGrd', note='Gortram or Golo: likely'),
    E('ForestMan', who='Kikwi', actor='NpcKyu1', attach=K('A', 'A'), frame='whole', suffix='a', note='plain Kikwi (Machi, Oolo, Lopsa, Erla differ in leaf and eyes)'),
    E('ForestMan', who='Kikwi', actor='NpcKyu3', attach=K('B', 'B'), frame='whole', suffix='b', note='Kikwi variant'),
    E('ForestMan', who='Kikwi', actor='NpcKyu4', attach=K('C', 'C'), frame='whole', suffix='c', note='Kikwi variant'),
    E('ForestManOld', who='Bucha', actor='NpcKyuE', note='Kikwi elder', frame='whole'),
    E('ForestManWiz', who='Yerbal', actor='NpcKyuW', note='old hermit Kikwi', frame='whole'),
    E('Suisei', who='Parella', actor='NpcSui NpcSuiN', frame='whole'),
    E('SuiseiBoss', who='Parella', actor='NpcSuiS', note='the large Parella', frame='whole'),
    E('Moguma', who='Mogma', actor='NpcMole NpcMoN NpcMoN2', frame='whole', note='generic Mogma (Ledd, Silva, Nackle, Plats differ in hair, mask, belt)'),
    E('MogumaDungeonA', who='Mogma', actor='NpcMoT NpcMoT2', anim_arc='MogumaDungeon_motion', frame='whole'),
    E('MogumaEscape', who='Mogma', actor='NpcMlMg', frame='whole', note='Mogma with treasure'),
    E('MogumaOld', who='Guld', actor='NpcMoEl', anim_arc='MogumaOld_Day', frame='whole', note='old Mogma; Guld or the elder: likely'),
    E('Junk', who='Gondo', actor='NpcJkNi', anim='Junk_wait'),
    E('JunkMother', who='Greba', actor='NpcJkMo'),
    E('Douguya', who='Rupin', actor='NpcDoNi', anim='Douguya_waitB'),
    E('DouguyaMother', who='Goselle', actor='NpcDoMo'),
    E('MedicineWife', who='Luv', actor='NpcMWNi'),
    E('MedicineHusband', who='Bertie', actor='NpcMHNi'),
    E('PumpkinMaster', who='Pumm', actor='NpcPma'),
    E('PumpkinGirl', who='Kina', actor='NpcPdu', anim_arc='PumpkinGirl_stand'),
    E('Uranaiya', who='Sparrot', actor='NpcStr'),
    E('Azukariya', who='Peatrice', actor='NpcAzNi', note='item check girl'),
    E('BambooMan', who='Peater', note='Bamboo Island man, likely'),
    E('Chef', who='Piper', actor='NpcChef', note='likely'),
    E('SenpaiAMother', who='Mallara', actor='NpcSAMo', note="Pipit's mother"),
    E('SoFather', who='Jakamar', actor='NpcSoFa', note='repairman with the hammer, likely'),
    E('SoMother', who='Wryna', actor='NpcSoMo', note='likely'),
    E('SoGirl', who='Kukiel', actor='NpcSoG'),
    E('SoBoyA', who=None, actor='NpcSoBo', note='town boy'),
    E('SoWoManA', 'SoWomanA', actor='NpcSowo', note='young woman of Skyloft, possibly Orielle'),
    E('SoManA', actor='NpcSoma', note='townsman / student; possibly Dovos'),
    E('SoManB', actor='NpcSma2', anim_arc='SoManB_stand', note='young townsman; possibly Parrow'),
    E('SoManC', actor='NpcSma3', anim_arc='SoManC_stand', note='grey-bearded townsman'),
    E('SoManD', actor='NpcSMnD', note='big townsman; possibly Dodoh'),
    E('SoManE', actor='NpcSMnE', note='old man with cap; possibly Croo'),
    E('OldLady', actor='NpcCbLd', note='old woman; possibly Henya the academy cook'),
    E('RescueA', note='knight of the rescue squad', actor='NpcResc', anim_arc='Rescue_motion'),
    E('RescueB', note='knight of the rescue squad', actor='NpcResc', anim_arc='Rescue_motion'),
    E('RescueC', note='knight of the rescue squad', actor='NpcResc', anim_arc='Rescue_motion'),
    E('ToiletHand', who='Phoeni', actor='NpcGost', note='the hand in the stall', frame='whole', yaw=35),
    E('LittleBird', note='little bird (companion of a townswoman)', frame='whole'),
    E('Remly', note='Remlit (cat-like animal)', frame='whole'),
]


# ---------------------------------------------------------------- one picture
def pick_anim(br, model, want):
    """the idle animation: the wanted name, else the shortest '...wait...' of this model"""
    names = list(br.anims)
    if want and want in br.anims:
        return want
    w = [n for n in names if 'wait' in n.lower() and '_f_' not in n.lower() and not n.startswith(('F_', 'FH_'))]
    own = [n for n in w if n.lower().startswith(model.lower())]
    w = own or w
    return min(w, key=lambda n: (len(n), n)) if w else None


def load_model(spec, anims_from=()):
    """spec: dict(arc, model, anim) -> (Model, anim name)"""
    br = Brres(arc(spec['arc']))
    model = spec['model']
    pose, used = None, None
    for src in [spec.get('anim_arc')] + [None] + list(anims_from):
        ab = br if src is None else Brres(arc(src))
        used = pick_anim(ab, model, spec.get('anim'))
        if used:
            pose = chr0_pose(ab.d, ab.anims[used])
            break
    return Model(br, model, pose), used


def framing(model, parts, frame, yaw, pitch, zoom=None):
    R = view_matrix(yaw, pitch)
    V = np.concatenate([p[0].reshape(-1, 3) for p in parts]) @ R.T
    lo, hi = V.min(0), V.max(0)
    head = None
    for n, m in model.world.items():
        if n.lower() == 'head' or (head is None and n.lower().startswith('head')):
            head = m[:3, 3] @ R.T
    if frame is None:
        frame = 'bust' if head is not None else 'whole'
    if frame == 'whole' or head is None:
        return lo, hi
    top = hi[1]
    if zoom:  # a frame `zoom` high around the head, for hats taller than their wearer
        half = zoom * W / H / 2
        return np.array([head[0] - half, head[1] - zoom * 0.6, lo[2]]), np.array([head[0] + half, head[1] + zoom * 0.4, hi[2]])
    size = max((top - head[1]) * 2.3, (top - lo[1]) * 0.42)
    bottom = max(lo[1], top - size)
    half = size * W / H / 2
    return np.array([head[0] - half, bottom, lo[2]]), np.array([head[0] + half, top, hi[2]])


def make(spec):
    """one entry of the table -> its PNG; returns the index record or an error"""
    fname = '%s_%s.png' % (spec['arc'], spec['model'])
    if spec.get('suffix'):
        fname = fname[:-4] + '_' + spec['suffix'] + '.png'
    try:
        model, used = load_model(spec)
        parts = parts_of(model, hide=spec.get('hide', ()))
        for att in spec.get('attach', ()):
            am, _ = load_model(dict(arc=att['arc'], model=att['model'], anim=att.get('anim')))
            parts += parts_of(am, base_m=model.world[att.get('joint', 'Head')], hide=att.get('hide', ()))
        yaw, pitch = spec.get('yaw', 18.0), spec.get('pitch', 4.0)
        box = framing(model, parts, spec.get('frame'), yaw, pitch, spec.get('zoom'))
        im = render(parts, box, yaw, pitch)
        path = os.path.join(OUT, fname)
        im.save(path + '.tmp', 'PNG')
        os.replace(path + '.tmp', path)
        return dict(file=fname, archive=spec['arc'], model=spec['model'], actors=spec.get('actors', []),
                    character=spec.get('character'), note=spec.get('note', ''), anim=used)
    except Exception as e:  # keep going: the other pictures matter
        import traceback
        return dict(error='%s: %r %s' % (fname, e, traceback.format_exc().splitlines()[-3]))


def write_index(records):
    p = os.path.join(OUT, 'index.json')
    with open(p + '.tmp', 'w', encoding='utf-8', newline='\n') as f:
        json.dump(sorted(records, key=lambda r: r['file']), f, indent=1)
    os.replace(p + '.tmp', p)


def sheet(files, path, cols=4):
    from PIL import ImageDraw
    cw, ch = 240, 300
    rows = (len(files) + cols - 1) // cols
    im = Image.new('RGB', (cols * cw, rows * (ch + 14)), (40, 40, 40))
    dr = ImageDraw.Draw(im)
    for i, f in enumerate(files):
        x, y = i % cols * cw, i // cols * (ch + 14)
        im.paste(Image.open(os.path.join(OUT, f)).resize((cw, ch), Image.LANCZOS), (x, y))
        dr.text((x + 3, y + ch + 1), f[:-4], fill=(255, 255, 255))
    im.save(path)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--romfs', default=ROMFS)
    ap.add_argument('--jobs', type=int, default=3)
    ap.add_argument('--only', default='')
    ap.add_argument('--list', action='store_true', help='print the models and wait animations of the cached archives named in --only')
    a = ap.parse_args()
    os.makedirs(CACHE, exist_ok=True)
    unpack_all(a.romfs, min(a.jobs, 4))
    astc_dll()
    if a.list:
        for n in a.only.split(','):
            br = Brres(arc(n))
            print(n, 'models', list(br.models), 'tex', list(br.sec.get('Textures', {})), 'wait', [x for x in br.anims if 'wait' in x.lower()][:8], len(br.anims))
        return
    jobs = [s for s in TABLE if a.only in s['arc'] + '_' + s['model']]
    records = {}
    ip = os.path.join(OUT, 'index.json')
    if a.only and os.path.exists(ip):
        records = {r['file']: r for r in json.load(open(ip, encoding='utf-8'))}
    with mp.Pool(min(a.jobs, 4)) as pool:
        for i, r in enumerate(pool.imap_unordered(make, jobs)):
            if 'error' in r:
                print('FAIL', r['error'], flush=True)
                continue
            records[r['file']] = r
            print(r['file'], r['anim'], flush=True)
            if i % 10 == 9:
                write_index(records.values())
    write_index(records.values())


if __name__ == '__main__':
    main()

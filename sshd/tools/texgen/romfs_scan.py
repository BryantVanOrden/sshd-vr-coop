"""Offline texture census of the Skyward Sword HD romfs (no game run needed).

Walks your romfs dump, undoes the LZ11 compression (`*.LZ`) and the nested U8 archives (`*.arc`), parses every
`*.xtx` (Switch texture container: 'DFvN' file, 'HBvN' blocks, type 2 = texture info, type 3 = swizzled data) and feeds the
textures to `texoffline` (sshd/tools/texgen/texoffline.c), which names them exactly like the runtime's loader / dump mode
does (tex2d_<XXH3-128 of the deswizzled level chain>_<w>x<h>x1_0x0.png) and writes RGBA PNGs for the ones no pack covers.

  python -I sshd/tools/texgen/romfs_scan.py --romfs extracted/romfs --exe build/texoffline.exe \
      --out packs/generated/src --index packs/generated/romfs_index.tsv [--pack <henriko dir>;...] [--only SUBSTR] [--jobs 3]

romfs_index.tsv: name, NVN format, w, h, levels, status, first source (file inside archive). Resumable: files named in the
index of an earlier run are not redone (PNG presence is also checked by texoffline). Streams per archive, never keeps more
than one decompressed archive per worker in memory.
"""
import argparse, hashlib, multiprocessing as mp, os, struct, subprocess, sys, time


def lz11(d):
    if d[0] != 0x11:
        raise ValueError('not LZ11')
    n = d[1] | d[2] << 8 | d[3] << 16
    p = 4
    if n == 0:
        n = struct.unpack_from('<I', d, 4)[0]; p = 8
    out = bytearray(n)
    o = 0
    while o < n:
        f = d[p]; p += 1
        for i in range(8):
            if o >= n:
                break
            if f & (0x80 >> i):
                b = d[p]; t = b >> 4
                if t == 0:
                    c = ((b & 15) << 4 | d[p + 1] >> 4) + 0x11; off = ((d[p + 1] & 15) << 8 | d[p + 2]) + 1; p += 3
                elif t == 1:
                    c = ((b & 15) << 12 | d[p + 1] << 4 | d[p + 2] >> 4) + 0x111; off = ((d[p + 2] & 15) << 8 | d[p + 3]) + 1; p += 4
                else:
                    c = t + 1; off = ((b & 15) << 8 | d[p + 1]) + 1; p += 2
                s = o - off
                if off >= c:
                    out[o:o + c] = out[s:s + c]
                else:  # overlapping run
                    for k in range(c):
                        out[o + k] = out[s + k]
                o += c
            else:
                out[o] = d[p]; o += 1; p += 1
    return bytes(out)


def u8_files(d):
    root, hs, ds = struct.unpack_from('>III', d, 4)
    n = struct.unpack_from('>I', d, root + 8)[0]
    nt = root + n * 12
    files, stack = [], []
    for i in range(1, n):
        w0, a, b = struct.unpack_from('>III', d, root + i * 12)
        t, no = w0 >> 24, w0 & 0xFFFFFF
        nm = d[nt + no:d.index(b'\0', nt + no)].decode('latin1')
        while stack and stack[-1][1] <= i:
            stack.pop()
        if t == 1:
            stack.append((nm, b))
        else:
            files.append(('/'.join([s[0] for s in stack] + [nm]), d[a:a + b]))
    return files


def xtx_textures(d):
    """-> list of (fmt, w, h, levels, bh_log2, data). Only plain 2D textures (depth 1)."""
    p = struct.unpack_from('<I', d, 4)[0]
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
        size, w, h, depth, dim, fmt, levels, bh = v[0], v[3], v[4], v[5], v[6], v[7], v[8], v[0x6c // 4]
        off, ds = datas[idx + 1]
        out.append((idx, fmt, w, h, depth, dim, max(levels, 1), bh, d[off:off + ds]))
    return out


def walk(name, d, depth=0):
    """yield (path, xtx bytes) for every xtx inside d (nested U8 / LZ aware)"""
    if d[:1] == b'\x11' and name.endswith('.LZ'):
        d = lz11(d); name = name[:-3]
    if d[:4] == b'U\xaa8-':
        for fn, data in u8_files(d):
            yield from walk(name + '!' + fn, data, depth + 1)
    elif d[:4] == b'DFvN':
        yield name, d


class Namer:
    def __init__(self, exe, out, pack):
        env = dict(os.environ)
        if pack:
            env['SKYRECOMP_TEXTURE_DIR'] = pack
        self.p = subprocess.Popen([os.path.abspath(exe), os.path.abspath(out)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env, stderr=subprocess.DEVNULL)

    def name(self, fmt, w, h, levels, bh, data):
        self.p.stdin.write(struct.pack('<6I', fmt, w, h, levels, bh, len(data)) + data)
        self.p.stdin.flush()
        line = self.p.stdout.readline().decode().rstrip('\n')
        n, _, st = line.partition('\t')
        return n, st

    def close(self):
        self.p.stdin.close(); self.p.wait()


def work(args):
    path, rel, exe, out, pack = args
    t0 = time.time()
    rows, seen = [], set()
    namer = Namer(exe, out, pack)
    try:
        d = open(path, 'rb').read()
        for src, xtx in walk(rel, d):
            hsh = hashlib.sha1(xtx).digest()
            if hsh in seen:
                continue
            seen.add(hsh)
            for idx, fmt, w, h, depth, dim, levels, bh, data in xtx_textures(xtx):
                if depth != 1 or dim != 1:
                    rows.append(('-', '%#x' % fmt, w, h, levels, 'skip-dim%d-d%d' % (dim, depth), '%s#%d' % (src, idx)))
                    continue
                n, st = namer.name(fmt, w, h, levels, bh, data)
                rows.append((n, '%#x' % fmt, w, h, levels, st, '%s#%d' % (src, idx)))
    except Exception as e:  # keep going, record the failure
        rows.append(('-', '-', 0, 0, 0, 'error:%s' % e, rel))
    namer.close()
    return rel, rows, time.time() - t0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--romfs', required=True); ap.add_argument('--exe', required=True); ap.add_argument('--out', required=True)
    ap.add_argument('--index', required=True); ap.add_argument('--pack', default='')
    ap.add_argument('--only', default=''); ap.add_argument('--jobs', type=int, default=3)
    ap.add_argument('--skip-lang', default='', help='comma list of language trees to skip, e.g. CN,JP,KR,TW')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    done = set()
    if os.path.exists(a.index):
        with open(a.index) as f:
            for l in f:
                c = l.rstrip('\n').split('\t')
                if len(c) >= 8 and c[0] == '#done':
                    done.add(c[1])
    skip = set(x for x in a.skip_lang.split(',') if x)
    jobs = []
    for root, _, fs in os.walk(a.romfs):
        for f in fs:
            full = os.path.join(root, f)
            rel = os.path.relpath(full, a.romfs).replace('\\', '/')
            if rel.split('/')[0] in skip or rel in done or a.only not in rel:
                continue
            if f.endswith(('.arc', '.LZ', '.xtx')):
                jobs.append((full, rel, a.exe, a.out, a.pack))
    jobs.sort(key=lambda j: -os.path.getsize(j[0]))
    print(len(jobs), 'archives', flush=True)
    with mp.Pool(a.jobs) as pool, open(a.index, 'a') as idx:
        for rel, rows, dt in pool.imap_unordered(work, jobs):
            for r in rows:
                idx.write('\t'.join(map(str, r)) + '\n')
            idx.write('#done\t%s\t%d\t%.1f\t-\t-\t-\t-\n' % (rel, len(rows), dt))
            idx.flush()
            print('%s: %d textures %.1fs' % (rel, len(rows), dt), flush=True)


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
# How a held model sits in the game's hand, from the dumps of LARECOMP_SSHD_FP_ITEM_DUMP=<folder> (runtime/xr/xr_body.c hi_dump): per bone the centre and the long axis in
# the hand's frame, the angle of each against the controller's ray, and the far end (the mouth candidate). The numbers of ITEM_AXIS (xr_body.c) come from here.
# usage (needs numpy): py -3.13 -P sshd/tools/item_axis.py item_<count>_....bin [...]
import struct, sys
import numpy as np


def load(p):
    b = open(p, 'rb').read()
    o = 0

    def take(n):
        nonlocal o
        r = b[o:o + n]
        o += n
        return r
    magic, na, count, indexed, npal, first = struct.unpack('6I', take(24))
    H, M, MV = (np.frombuffer(take(48), '<f4').reshape(3, 4) for _ in range(3))
    ray = np.frombuffer(take(12), '<f4')
    attrs = []
    for _ in range(na):
        loc, fmt, off, stride = struct.unpack('4I', take(16))
        n, = struct.unpack('Q', take(8))
        attrs.append((loc, fmt, off, stride, take(n)))
    pal = np.frombuffer(take(48 * npal), '<f4').reshape(-1, 3, 4) if npal else None
    return dict(count=count, first=first, H=H, M=M, MV=MV, ray=ray, attrs=attrs, pal=pal)


def hand_verts(d):
    """the vertices in the game hand's frame, and each one's bone"""
    pos = [a for a in d['attrs'] if a[0] == 1][0]
    idx = range(d['first'], d['first'] + d['count'])
    P = np.array([np.frombuffer(pos[4], '<f4', 3, i * pos[3] + pos[2]) for i in idx])
    R = np.linalg.inv(d['H'][:, :3])

    def to_hand(m):
        return np.c_[R @ m[:, :3], R @ (m[:, 3] - d['H'][:, 3])]
    if d['pal'] is None:
        V = to_hand(d['M'])
        return P @ V[:, :3].T + V[:, 3], np.zeros(len(P), int)
    bone = [a for a in d['attrs'] if a[0] == 0][0]
    B = np.array([np.frombuffer(bone[4], '<u4', 1, i * bone[3] + bone[2])[0] for i in idx])
    Q = np.zeros_like(P, dtype=float)
    for b in np.unique(B):
        V = to_hand(d['pal'][b])
        Q[B == b] = P[B == b] @ V[:, :3].T + V[:, 3]
    return Q, B


def main():
    for f in sys.argv[1:]:
        d = load(f)
        Q, B = hand_verts(d)
        ray = d['MV'][:, :3].T @ d['ray']
        ray /= np.linalg.norm(ray)

        def ang(a):
            return np.degrees(np.arccos(np.clip(a @ ray / np.linalg.norm(a), -1, 1)))
        print(f, 'vertices', len(Q), 'ray in the hand frame', ray.round(3))
        for name, q in [('all', Q)] + [('bone %d' % b, Q[B == b]) for b in np.unique(B)]:
            c = q.mean(0)
            _, s, vt = np.linalg.svd(q - c, full_matrices=False)
            for k, what in ((0, 'long axis'), (2, 'normal')):
                n = vt[k] if vt[k] @ c > 0 else -vt[k]
                t = (q - c) @ n
                print('  %-7s %5d verts centre %s %s %s (%.1f deg off the ray) ends %.1f %.1f' % (name, len(q), c.round(1), what, n.round(3), ang(n), t.min(), t.max()))
            print('  %-7s hand->centre %.1f deg off the ray' % (name, ang(c)))


if __name__ == '__main__':
    main()

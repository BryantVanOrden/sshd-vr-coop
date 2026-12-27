"""Zelda -> Link bone retarget table for the P2 "Zelda skin" (runtime/coop/zelda_skin.c).

Reads your romfs dump (ObjectPack.arc.LZ -> oarc/Alink.arc, Zelda.arc, Zelda_face.arc, Zelda_hair.arc, Zelda_handL/R.arc -> g3d/model.brres, Wii NW4R BRRES, big endian),
parses the MDL0 skeletons (bone tree, matrix ids) and the NodeMix lists (which matrix id is a single node, which a weighted blend), and writes, for every matrix id j of every Zelda
model, the terms  M'_j = sum_i w_i * LinkLive[m_i] * N_ij  (LinkLive = the live bone matrix of Link's palette, N = a fixed 3x4: Link bone rest^-1 * joint offset * Zelda rest).
The runtime evaluates it on the bone palette of P2's Link (view-multiplied matrices, 3x4 row-major) and hands the result to the draws of Zelda's meshes.

Output is derived from the game's files: never commit it (it goes to work/zelda_skin/, git-ignored). Usage:
  python sshd/tools/zelda_skin/make_retarget.py --romfs extracted/romfs --out work/zelda_skin/retarget.bin [--json out.json]
"""
import argparse, importlib.util, json, math, os, struct, sys
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))


def load_scan():
    spec = importlib.util.spec_from_file_location('romfs_scan', os.path.join(HERE, '..', 'texgen', 'romfs_scan.py'))
    m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
    return m


# ---------------------------------------------------------------- BRRES (NW4R, big endian)
def u32(d, o): return struct.unpack_from('>I', d, o)[0]
def i32(d, o): return struct.unpack_from('>i', d, o)[0]
def u16(d, o): return struct.unpack_from('>H', d, o)[0]
def f32(d, o): return struct.unpack_from('>f', d, o)[0]
def cstr(d, o): return d[o:d.index(b'\0', o)].decode('latin1')


def group(d, o):
    n = u32(d, o + 4); out = []
    for i in range(1, n + 1):
        e = o + 8 + 16 * i
        no, do = u32(d, e + 8), u32(d, e + 12)
        out.append((cstr(d, o + no) if no else '', o + do))
    return out


def models(brres):
    ro = u16(brres, 0x0c)
    assert brres[ro:ro + 4] == b'root'
    out = {}
    for n, o in group(brres, ro + 8):
        if n.startswith('3DModels'):
            for mn, mo in group(brres, o):
                out[mn] = (brres, mo)
    return out


def rotm(r):
    x, y, z = [math.radians(a) for a in r]
    cx, sx, cy, sy, cz, sz = math.cos(x), math.sin(x), math.cos(y), math.sin(y), math.cos(z), math.sin(z)
    Rx = np.array([[1, 0, 0], [0, cx, -sx], [0, sx, cx]]); Ry = np.array([[cy, 0, sy], [0, 1, 0], [-sy, 0, cy]]); Rz = np.array([[cz, -sz, 0], [sz, cz, 0], [0, 0, 1]])
    return Rz @ Ry @ Rx


class Skel:
    """nodes by name: idx, mtx (matrix id), parent idx, rest world 4x4"""
    def __init__(self, d, mo):
        bs = []
        for nm, bo in group(d, mo + u32(d, mo + 0x14)):
            bs.append(dict(name=nm, off=bo, idx=u32(d, bo + 0x0c), mtx=u32(d, bo + 0x10), sc=struct.unpack_from('>3f', d, bo + 0x20),
                           rot=struct.unpack_from('>3f', d, bo + 0x2c), tr=struct.unpack_from('>3f', d, bo + 0x38), po=i32(d, bo + 0x5c)))
        byoff = {b['off']: b for b in bs}
        for b in bs:
            b['par'] = byoff[b['off'] + b['po']]['idx'] if b['po'] else -1
        self.by_idx = {b['idx']: b for b in bs}
        self.by_name = {b['name']: b for b in bs}
        self.by_mtx = {b['mtx']: b for b in bs}
        self.W = {}
        for i in self.by_idx: self.world(i)
        # NodeMix: ('s', mtx, node idx) | ('m', mtx, [(ref mtx, weight)])
        self.mix = []
        for dn, do in group(d, mo + u32(d, mo + 0x10)):
            if dn != 'NodeMix': continue
            p = do
            while True:
                op = d[p]
                if op == 5: self.mix.append(('s', u16(d, p + 1), u16(d, p + 3))); p += 5
                elif op == 3:
                    mid, n = u16(d, p + 1), d[p + 3]; p += 4; l = []
                    for _ in range(n): l.append((u16(d, p), f32(d, p + 2))); p += 6
                    self.mix.append(('m', mid, l))
                else: break

    def world(self, i):
        if i in self.W: return self.W[i]
        b = self.by_idx[i]
        M = np.eye(4); M[:3, :3] = rotm(b['rot']) @ np.diag(b['sc']); M[:3, 3] = b['tr']
        if b['par'] >= 0: M = self.world(b['par']) @ M
        self.W[i] = M
        return M

    def rest(self, name): return self.W[self.by_name[name]['idx']]


def T(d):
    M = np.eye(4); M[:3, 3] = d; return M


# ---------------------------------------------------------------- the bone map. Zelda node -> (Link node whose live matrix drives it, Link node whose rest joint it is aligned to)
# (the alignment moves her joint onto Link's joint, so a bent arm or leg pivots where Link's does; both rigs are T-posed, +Y up, facing +Z, ~153 high)
# Link's palette carries live matrices for these 19 nodes only (matrix ids 0..18); the others (center, neck, shoulders, hands) are not in it.
LINK_LIVE = ['backbone2', 'head', 'armL1', 'armL2', 'armR1', 'armR2', 'waist', 'legL1', 'legL2', 'footL', 'toeL', 'legR1', 'legR2', 'footR', 'toeR', 'fskirtL1', 'fskirtR1', 'rskirtL1', 'rskirtR1']
BODY_MAP = {
    'SklRoot': ('waist', 'waist'), 'Hip': ('waist', 'waist'), 'SkirtC': ('waist', 'waist'), 'Spine1': ('waist', 'waist'), 'Spine2': ('backbone2', 'backbone2'),
    'Neck': ('head', 'neck'), 'Head': ('head', 'head'),
    'ShoulderL': ('backbone2', 'shoulderL'), 'ArmL': ('armL1', 'armL1'), 'ElbowL': ('armL2', 'armL2'), 'HandL': ('armL2', 'handL'),
    'ShoulderR': ('backbone2', 'shoulderR'), 'ArmR': ('armR1', 'armR1'), 'ElbowR': ('armR2', 'armR2'), 'HandR': ('armR2', 'handR'),
    # the stole (her shoulder cloth): its nodes sit on the upper-arm joint and hang with the arm. Bound to the torso it stayed spread as in the T-pose: white wings at her
    # shoulders and a flap seen edge-on as a pale line behind her arm. (The "rod" that change was made for was her wrists, see the node entries below.)
    'StoleL': ('armL1', 'armL1'), 'StoleBL': ('armL1', 'armL1'), 'StoleFL': ('armL1', 'armL1'),
    'StoleR': ('armR1', 'armR1'), 'StoleBR': ('armR1', 'armR1'), 'StoleFR': ('armR1', 'armR1'), 'StoleC': ('backbone2', 'neck'),
    'LegL': ('legL1', 'legL1'), 'KneeL': ('legL2', 'legL2'), 'FootL': ('footL', 'footL'),
    'LegR': ('legR1', 'legR1'), 'KneeR': ('legR2', 'legR2'), 'FootR': ('footR', 'footR'),
    # skirt: hangs from the hip. Front / back pieces follow Link's skirt flaps, the middle and sides the waist / legs. Joint offset = the Hip's (the whole skirt keeps its shape).
    # The lower flaps of each side all follow that side's thigh (her thighs, white under the skirt, are on the same bone, so they cannot come through it: on Link's own skirt flaps, which swing
    # less than his legs when he runs, a white patch of thigh showed at her hip). The upper front / back and the waistband stay on the waist; the middle blends the two legs.
    'SkirtB': ('waist', '@Hip'), 'SkirtF': ('waist', '@Hip'), 'SkirtFL': ('legL1', '@Hip'), 'SkirtFR': ('legR1', '@Hip'),
    'SkirtBL': ('legL1', '@Hip'), 'SkirtBR': ('legR1', '@Hip'), 'SkirtSL': ('legL1', '@Hip'), 'SkirtSR': ('legR1', '@Hip'),
}
# other Zelda models: the node of the body they hang on (every node of the model follows it rigidly: hair and face are not animated here)
ATTACH = {'Zelda_face': 'Head', 'Zelda_hair': 'Head', 'Zelda_handL': 'HandL', 'Zelda_handR': 'HandR'}


FP_ARM2 = 15   # the extra entry of Zelda_handLfp / Zelda_handRfp (see build)


def build(romfs, scan):
    src = os.path.join(romfs, 'Object', 'NX', 'ObjectPack.arc.LZ')
    pack = scan.lz11(open(src, 'rb').read())
    arcs = {n.split('/')[-1]: b for n, b in scan.u8_files(pack)}
    def brres(arc):
        for fn, fb in scan.u8_files(arcs[arc]):
            if fn.endswith('model.brres'): return fb
        raise KeyError(arc)
    link = Skel(*models(brres('Alink.arc'))['pl_body'])
    link_mtx = {n: link.by_name[n]['mtx'] for n in LINK_LIVE}
    assert [link_mtx[n] for n in LINK_LIVE] == list(range(19)), link_mtx
    zb = Skel(*models(brres('Zelda.arc'))['Zelda_body'])

    def offsets(zname):
        live, tgt = BODY_MAP[zname]
        if tgt.startswith('@'):
            tz = tgt[1:]; lv, tt = BODY_MAP[tz]
            d = link.rest(tt)[:3, 3] - zb.rest(tz)[:3, 3]
        else:
            d = link.rest(tgt)[:3, 3] - zb.rest(zname)[:3, 3]
        return live, d

    def N_for(live, d, zrest):  # 4x4 : rest-pose Zelda point (world) -> Link bone local coordinates
        return np.linalg.inv(link.rest(live)) @ T(d) @ zrest

    out = {'rest': np.array([link.rest(n)[:3, :4].reshape(-1) for n in LINK_LIVE])}
    for mname, arc, attach in (('Zelda_body', 'Zelda.arc', None), ('Zelda_face', 'Zelda_face.arc', 'Head'), ('Zelda_hair', 'Zelda_hair.arc', 'Head'),
                               ('Zelda_handL', 'Zelda_handL.arc', 'HandL'), ('Zelda_handR', 'Zelda_handR.arc', 'HandR')):
        sk = zb if attach is None else Skel(*models(brres(arc))[mname])
        pre = np.eye(4) if attach is None else zb.rest(attach)
        entries = []
        node_terms = {}   # mtx id of a single node -> (link live idx, N matrix for node-local vertices, N for model-space (blend) use)
        for kind, mid, x in sk.mix:
            if kind != 's': continue
            node = sk.by_idx[x]
            zname = node['name'] if attach is None else attach
            live, d = offsets(zname)
            node_terms[mid] = (LINK_LIVE.index(live), N_for(live, d, pre @ sk.W[node['idx']]), N_for(live, d, pre))
            # N = vertices in the model's space (the palette entry is skin matrix W * invbind), Nl = vertices in the node's local space (the palette entry is W)
            entries.append((mid, [(LINK_LIVE.index(live), 1.0, node_terms[mid][2], node_terms[mid][1])]))
        # NodeMix lists a node (opcode 5) only when a blend refers to it. A node with rigid vertices only (the body's HandL / HandR: her wrists and bracelets; SklRoot; the left hand's ThumbL)
        # has a palette matrix too (its world matrix at its own matrix id) and no NodeMix line: without an entry here its vertices stayed in her NPC's own idle pose while their
        # neighbours followed the partner, and the triangles between them were drawn as long thin skin-coloured rods from the wrist to her hip (the "rod").
        for node in sorted(sk.by_idx.values(), key=lambda b: b['mtx']):
            mid = node['mtx']
            if mid in node_terms or mid >= 0xffff: continue
            zname = node['name'] if attach is None else attach
            live, d = offsets(zname)
            node_terms[mid] = (LINK_LIVE.index(live), N_for(live, d, pre @ sk.W[node['idx']]), N_for(live, d, pre))
            entries.append((mid, [(LINK_LIVE.index(live), 1.0, node_terms[mid][2], node_terms[mid][1])]))
        for kind, mid, x in sk.mix:
            if kind != 'm': continue
            terms = []
            for ref, w in x:
                if ref not in node_terms: raise SystemExit('%s: blend %d refers to matrix %d which is not a single node' % (mname, mid, ref))
                m, _, Nm = node_terms[ref]
                terms.append((m, w, Nm, Nm))
            entries.append((mid, terms))
        out[mname] = dict(nmtx=max(e[0] for e in entries) + 1, entries=sorted(entries, key=lambda e: e[0]))

    # ---- first person, for the LOCAL player who appears as Zelda (zelda_skin.c): Link's arms are not drawn there and his hands sit at the controllers.
    # Zelda_bodyns: her body for her own eyes in first person, without the stole. Its panels hang from the upper arm, a hand's width in front of the forearms (a white
    # sheet over half of each arm). Every stole matrix (and every blend with half or more of it) goes to the torso bone, which the runtime makes NaN there, so those triangles are not drawn;
    # a blend with less than half of it loses that share. With an older table the app takes Zelda_body. (The runtime holds 8 models: this one took the place of the unused Zelda_bodyfp.)
    # Zelda_handLfp / Zelda_handRfp: her hand models on Link's HAND node (not a palette bone: the runtime passes the hand's matrix as bone 0). Her forearm and wrist keep their normal entries on
    # Link's forearm bone, which the runtime replaces by one fixed to the controller's hand (FP_ARM2 below: Link's forearm in his hand node's frame).
    bb2 = LINK_LIVE.index('backbone2')
    base = dict(out['Zelda_body']['entries'])
    refs = {mid: x for kind, mid, x in zb.mix if kind == 'm'}
    stole = {zb.by_name[n]['mtx'] for n in BODY_MAP if n.startswith('Stole')}
    ns = []
    for mid, terms in base.items():
        if mid in stole: terms = [(bb2, 1.0, terms[0][2], terms[0][3])]
        elif mid in refs:
            tot = sum(w for ref, w in refs[mid] if ref in stole)
            if tot >= 0.5: terms = [(bb2, 1.0, terms[0][2], terms[0][3])]
            elif tot > 0: terms = [(m, w / (1.0 - tot), N, Nl) for (ref, _), (m, w, N, Nl) in zip(refs[mid], terms) if ref not in stole]
        ns.append((mid, terms))
    out['Zelda_bodyns'] = dict(nmtx=out['Zelda_body']['nmtx'], entries=sorted(ns, key=lambda e: e[0]))
    for side in 'LR':
        mname = 'Zelda_hand%s' % side
        sk = Skel(*models(brres(mname + '.arc'))[mname])
        R = link.rest('hand' + side)
        A = np.linalg.inv(R) @ T(R[:3, 3] - zb.rest('Hand' + side)[:3, 3]) @ zb.rest('Hand' + side)
        nt, ent = {}, []
        for node in sorted(sk.by_idx.values(), key=lambda b: b['mtx']):
            nt[node['mtx']] = (A @ sk.W[node['idx']], A)
            ent.append((node['mtx'], [(0, 1.0, A, nt[node['mtx']][0])]))
        for kind, mid, x in sk.mix:
            if kind == 'm': ent.append((mid, [(0, w, A, A) for ref, w in x]))
        K = np.linalg.inv(R) @ link.rest('arm%s2' % side)
        ent.append((FP_ARM2, [(0, 1.0, K, K)]))   # not a matrix of the model: read by the runtime (coop_skin_build with an identity bone and view)
        out[mname + 'fp'] = dict(nmtx=max(e[0] for e in ent) + 1, entries=sorted(ent, key=lambda e: e[0]))
    return out


def write_bin(path, tab):
    b = bytearray(b'ZSK2')
    rest = tab['rest']
    b += struct.pack('<I', len(tab) - 1)
    b += struct.pack('<%df' % rest.size, *[float(v) for v in rest.reshape(-1)])   # Link's 19 palette bones: rest world 3x4
    for name, m in tab.items():
        if name == 'rest': continue
        b += name.encode().ljust(16, b'\0')
        b += struct.pack('<II', m['nmtx'], len(m['entries']))
        for mid, terms in m['entries']:
            b += struct.pack('<HH', mid, len(terms))
            for lm, w, N, Nl in terms:
                b += struct.pack('<If', lm, w) + struct.pack('<12f', *[float(v) for v in N[:3, :4].reshape(-1)]) + struct.pack('<12f', *[float(v) for v in Nl[:3, :4].reshape(-1)])
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    open(path, 'wb').write(b)


if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('--romfs', default=os.path.join('extracted', 'romfs'))
    ap.add_argument('--out', default=os.path.join('work', 'zelda_skin', 'retarget.bin'))
    ap.add_argument('--json')
    a = ap.parse_args()
    tab = build(a.romfs, load_scan())
    write_bin(a.out, tab)
    for n, m in tab.items():
        if n == 'rest': continue
        print('%-12s matrices 0..%d, %d entries, %d terms' % (n, m['nmtx'] - 1, len(m['entries']), sum(len(e[1]) for e in m['entries'])))
    if a.json:
        json.dump({n: dict(nmtx=m['nmtx'], entries=[[mid, [[lm, w, np.round(N[:3], 4).tolist(), np.round(Nl[:3], 4).tolist()] for lm, w, N, Nl in t]] for mid, t in m['entries']]) for n, m in tab.items() if n != 'rest'}, open(a.json, 'w'))
    print('wrote', a.out)

"""Readers for the game's message files (Nintendo "Message Studio"): MSBT (texts + 3 attribute bytes per message) and MSBF (flows).

Skyward Sword HD keeps them big-endian, UTF-16, inside the U8 archives romfs/US/Object/en_US/*.arc. Tag numbers and their
meanings: zeldaret/ss, src/d/d_tag_processor.cpp (the Wii game; the HD files use the same tags).
"""
import os, struct, sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'texgen'))
from romfs_scan import u8_files  # noqa: E402


def sections(d):
    E = '>' if d[8:10] == b'\xfe\xff' else '<'
    n = struct.unpack_from(E + 'H', d, 14)[0]
    p, out = 32, {}
    for _ in range(n):
        magic, size = d[p:p + 4], struct.unpack_from(E + 'I', d, p + 4)[0]
        out[magic] = d[p + 16:p + 16 + size]
        p = (p + 16 + size + 15) & ~15
    return E, out


def msbt(d):
    """-> list, by message index, of (label, attribute bytes, raw UTF-16 text)"""
    E, s = sections(d)
    lbl, labels = s[b'LBL1'], {}
    for g in range(struct.unpack_from(E + 'I', lbl, 0)[0]):
        count, off = struct.unpack_from(E + 'II', lbl, 4 + 8 * g)
        for _ in range(count):
            ln = lbl[off]
            labels[struct.unpack_from(E + 'I', lbl, off + 1 + ln)[0]] = lbl[off + 1:off + 1 + ln].decode('ascii', 'replace')
            off += 5 + ln
    attrs = []
    if b'ATR1' in s:
        count, size = struct.unpack_from(E + 'II', s[b'ATR1'], 0)
        attrs = [s[b'ATR1'][8 + i * size:8 + (i + 1) * size] for i in range(count)]
    t = s[b'TXT2']
    count = struct.unpack_from(E + 'I', t, 0)[0]
    offs = list(struct.unpack_from(E + '%dI' % count, t, 4)) + [len(t)]
    return [(labels.get(i), attrs[i] if i < len(attrs) else b'', t[offs[i]:offs[i + 1]]) for i in range(count)]


def tokens(raw):
    """raw UTF-16BE -> ('text', str) | ('tag', group, number, args bytes) | ('end', group, number)"""
    i, buf = 0, []
    while i + 1 < len(raw):
        ch = struct.unpack_from('>H', raw, i)[0]
        i += 2
        if ch in (0x0E, 0x0F, 0):
            if buf:
                yield ('text', ''.join(buf))
                buf = []
            if ch == 0:
                return
            if ch == 0x0E:
                group, number, size = struct.unpack_from('>HHH', raw, i)
                yield ('tag', group, number, raw[i + 6:i + 6 + size])
                i += 6 + size
            else:
                group, number = struct.unpack_from('>HH', raw, i)
                yield ('end', group, number)
                i += 4
        else:
            buf.append(chr(ch))
    if buf:
        yield ('text', ''.join(buf))


def flow_components(d):
    """MSBF -> list of (entry label names, set of message indices of the same-named MSBT) per connected part of the graph"""
    E, s = sections(d)
    f = s[b'FLW3']
    n_nodes, n_branch = struct.unpack_from(E + 'HH', f, 0)
    nodes = [struct.unpack_from(E + 'BBHIhHHH', f, 16 + 16 * i) for i in range(n_nodes)]
    branch = struct.unpack_from(E + '%dH' % n_branch, f, 16 + 16 * n_nodes)
    parent = list(range(n_nodes))

    def find(a):
        while parent[a] != a:
            parent[a] = parent[parent[a]]
            a = parent[a]
        return a

    for i, (kind, _, _, _, nxt, _, p4, p5) in enumerate(nodes):
        links = [nxt]
        if kind == 2 and p5 != 0xFFFF:  # branch: p4 cases from the table, starting at p5
            links = list(branch[p5:p5 + p4])
        for t in links:
            if 0 <= t < n_nodes:
                parent[find(i)] = find(t)
    comps = {}
    for i, node in enumerate(nodes):
        c = comps.setdefault(find(i), (set(), set()))
        if node[0] == 1:  # message node: p4 = text index
            c[1].add(node[6])
    fen = s.get(b'FEN1')
    if fen:
        for g in range(struct.unpack_from(E + 'I', fen, 0)[0]):
            count, off = struct.unpack_from(E + 'II', fen, 4 + 8 * g)
            for _ in range(count):
                ln = fen[off]
                name = fen[off + 1:off + 1 + ln].decode('ascii', 'replace')
                node = struct.unpack_from(E + 'I', fen, off + 1 + ln)[0]
                if node < n_nodes:
                    comps[find(node)][0].add(name)
                off += 5 + ln
    return [(sorted(a), b) for a, b in comps.values() if b]


def archives(romfs, lang='US/Object/en_US'):
    """-> {'199-Demo.msbt': (archive name, bytes), ...}"""
    base = os.path.join(romfs, *lang.split('/'))
    out = {}
    for name in sorted(os.listdir(base)):
        if name.endswith('.arc'):
            with open(os.path.join(base, name), 'rb') as f:
                for path, data in u8_files(f.read()):
                    out[path.rsplit('/', 1)[-1]] = (name, data)
    return out

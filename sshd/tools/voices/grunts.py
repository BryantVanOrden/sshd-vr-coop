"""The game's own character vocal sounds, measured: which sounds each character's voice set has, their pitch and length.

  python -P sshd/tools/voices/grunts.py --romfs extracted/romfs --out work/voices/grunts [--wav]

Reads Sound/WZSound.brsar (a Wii-format "RSAR" archive, big-endian, also in the HD game) and the cutscene archives are not
read. For every wave sound whose name is a voice (SE_NV_*, V_*, VO_*, K_V_*) or whose player is one of the voice players, decodes the
DSP-ADPCM waves and writes grunts.tsv (sound id, name, player, group, rate, seconds, median f0, spectral centroid).
--wav also writes them as WAV files to listen to (game data: never commit).
"""
import argparse, mmap, os, struct, wave

import numpy as np

VOICE_PLAYERS = ('PL_SE_LINK_VOICE', 'PL_SE_ENEMY_VOICE', 'PL_SE_NPC_VOICE')


class Brsar:
    def __init__(self, path):
        self.f = open(path, 'rb')
        self.m = mmap.mmap(self.f.fileno(), 0, access=mmap.ACCESS_READ)
        assert self.m[:6] == b'RSAR\xfe\xff'
        self.symb, self.info = self.u32(0x10), self.u32(0x18)
        base = self.symb + 8
        table = base + self.u32(base)
        self.names = []
        for i in range(self.u32(table)):
            p = base + self.u32(table + 4 + 4 * i)
            self.names.append(self.m[p:self.m.find(b'\0', p)].decode('latin1'))
        self.ibase = self.info + 8

    def u32(self, p):
        return struct.unpack_from('>I', self.m, p)[0]

    def ref(self, p):  # DataRef: type u32, offset from the INFO body
        return self.ibase + self.u32(p + 4)

    def table(self, k):
        t = self.ref(self.ibase + 8 * k)
        return [self.ref(t + 4 + 8 * i) for i in range(self.u32(t))]

    def name(self, i):
        return self.names[i] if i < len(self.names) else ''


def rwav(d, p):
    """-> (rate, mono int16 samples of the first channel)"""
    info = p + struct.unpack_from('>I', d, p + 0x10)[0]
    w = info + 8
    fmt, _, _, rate_hi, rate = struct.unpack_from('>BBBBH', d, w)
    end = struct.unpack_from('>I', d, w + 12)[0]  # in nibbles (ADPCM) or samples
    chtab, dataloc = struct.unpack_from('>II', d, w + 16)
    ch = w + struct.unpack_from('>I', d, w + chtab)[0]
    dataoff, adpcm = struct.unpack_from('>II', d, ch)
    data = p + struct.unpack_from('>I', d, p + 0x18)[0] + 8 + dataoff
    rate |= rate_hi << 16
    if fmt == 0:
        return rate, (np.frombuffer(d[data:data + end], 'i1').astype(np.int16) << 8)
    if fmt == 1:
        return rate, np.frombuffer(d[data:data + end * 2], '>i2').astype(np.int16)
    coefs = struct.unpack_from('>16h', d, w + adpcm)
    h1, h2 = struct.unpack_from('>hh', d, w + adpcm + 36)
    n = end // 16 * 14 + max(0, end % 16 - 2)
    n = min(n, rate * 12)
    src = d[data:data + (n + 13) // 14 * 8]
    out = []
    for f in range(0, len(src), 8):
        head = src[f]
        c1, c2, scale = coefs[(head >> 4 & 7) * 2], coefs[(head >> 4 & 7) * 2 + 1], 2048 << (head & 15)
        for b in src[f + 1:f + 8]:
            for nib in (b >> 4, b & 15):
                v = ((nib - 16 if nib > 7 else nib) * scale + c1 * h1 + c2 * h2 + 1024) >> 11
                v = 32767 if v > 32767 else -32768 if v < -32768 else v
                out.append(v)
                h1, h2 = v, h1
    return rate, np.array(out[:n], np.int16)


def pitch(x, rate):
    """median fundamental frequency of the voiced 40 ms frames (autocorrelation, 60..900 Hz); 0 = none found"""
    n = int(rate * 0.04)
    x = x.astype(np.float64)
    if len(x) < n:
        return 0.0
    loud = max(np.sqrt(np.mean(x[i:i + n] ** 2)) for i in range(0, len(x) - n + 1, n // 2))
    found = []
    for i in range(0, len(x) - n + 1, n // 2):
        s = x[i:i + n] - x[i:i + n].mean()
        if np.sqrt(np.mean(s ** 2)) < 0.2 * loud:
            continue
        spec = np.fft.rfft(s, 4 * n)
        ac = np.fft.irfft(spec * np.conj(spec))[:n]
        lo, hi = int(rate / 900), min(int(rate / 60), n - 2)
        if ac[0] <= 0 or hi <= lo:
            continue
        ac = ac / ac[0]
        best = ac[lo:hi].max()
        if best < 0.45:
            continue
        peaks = [k for k in range(lo + 1, hi) if ac[k] >= 0.85 * best and ac[k] >= ac[k - 1] and ac[k] >= ac[k + 1]]
        if peaks:
            found.append(rate / peaks[0])
    return float(np.median(found)) if found else 0.0


def centroid(x, rate):
    if not len(x):
        return 0.0
    s = np.abs(np.fft.rfft(x.astype(np.float64)))
    return float((s * np.fft.rfftfreq(len(x), 1 / rate)).sum() / max(s.sum(), 1e-9))


def voice_sounds(b):
    """-> [(sound id, name, player name, group name, RWAV offset)]"""
    sounds, players, files, groups = b.table(0), b.table(2), b.table(3), b.table(4)
    player_names = [b.name(b.u32(p)) for p in players]
    out = []
    for sid, s in enumerate(sounds):
        name = b.name(b.u32(s))
        file_id, player = b.u32(s + 4), b.u32(s + 8)
        kind = b.m[s + 22]
        pname = player_names[player] if player < len(player_names) else ''
        if kind != 3 or not (pname in VOICE_PLAYERS or name.startswith(('SE_NV', 'V_', 'VO_', 'K_V_'))):
            continue
        wsd_index = b.u32(b.ref(s + 24))
        pos_table = b.ref(files[file_id] + 20)
        if not b.u32(pos_table):
            continue
        pos = b.ref(pos_table + 4)
        group_id, index = b.u32(pos), b.u32(pos + 4)
        g = groups[group_id]
        items = b.ref(g + 32)
        item = b.ref(items + 4 + 8 * index)
        rwsd = b.u32(g + 16) + b.u32(item + 4)
        waves = b.u32(g + 24) + b.u32(item + 12)
        if b.m[rwsd:rwsd + 4] != b'RWSD' or b.m[waves:waves + 4] != b'RWAR':
            continue
        data = rwsd + b.u32(rwsd + 0x10) + 8
        if wsd_index >= b.u32(data):
            continue
        wsd = data + b.u32(data + 4 + 8 * wsd_index + 4)
        notes = data + b.u32(wsd + 16 + 4)  # the third DataRef: note table
        if not b.u32(notes):
            continue
        tabl = waves + b.u32(waves + 0x10)
        wdata = waves + b.u32(waves + 0x18)
        seen = set()
        for k in range(min(b.u32(notes), 8)):  # a sound may pick one of several notes
            note = data + b.u32(notes + 4 + 8 * k + 4)
            wi = b.u32(note)
            if wi < b.u32(tabl + 8) and wi not in seen:
                seen.add(wi)
                out.append((sid, name, pname, b.name(b.u32(g)) if b.u32(g) != 0xFFFFFFFF else '', wdata + b.u32(tabl + 12 + 12 * wi + 4)))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--romfs', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--wav', action='store_true')
    ap.add_argument('--only', default='SE_NV', help='name prefixes to measure, comma separated')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    b = Brsar(os.path.join(a.romfs, 'Sound', 'WZSound.brsar'))
    cache = {}
    rows = []
    for sid, name, player, group, off in voice_sounds(b):
        if not name.startswith(tuple(a.only.split(','))):
            continue
        if off not in cache:
            rate, x = rwav(b.m, off)
            cache[off] = (rate, len(x) / max(rate, 1), pitch(x, rate), centroid(x, rate))
            if a.wav:
                with wave.open(os.path.join(a.out, '%s_%x.wav' % (name, off)), 'wb') as w:
                    w.setnchannels(1); w.setsampwidth(2); w.setframerate(rate); w.writeframes(x.tobytes())
        rows.append((sid, name, player, group, off, *cache[off]))
    with open(os.path.join(a.out, 'grunts.tsv'), 'w') as f:
        f.write('id\tname\tplayer\tgroup\twave\trate\tseconds\tf0_hz\tcentroid_hz\n')
        for r in rows:
            f.write('%d\t%s\t%s\t%s\t%#x\t%d\t%.2f\t%.0f\t%.0f\n' % r)
    print(len(rows), 'sound/wave pairs,', len(cache), 'different waves,', len({r[1] for r in rows}), 'sound names')


if __name__ == '__main__':
    main()

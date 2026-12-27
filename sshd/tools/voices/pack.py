"""Voice packs for runtime/hle/voices.c (format: runtime/hle/voices_core.h). Output is game-derived audio: keep it in work/, never commit.

  python -P pack.py --manifest clips.tsv --out work/voices/packs/voices0.svp      clips.tsv: key <TAB> wav (any rate; made 48 kHz mono)
  python -P pack.py --tones work/voices/dialogue.jsonl --match 'ZEL_' --out ...   placeholder beeps for testing, one per page and reply

A key is "<label>|p<page>", "<label>|c<option>|<link or zelda>", or a part: "num|<voice>|<word>", "name|<voice>|<name>", "part|<voice>|<id>".
Wav paths are relative to the manifest. A manifest line may add a third column (1: a stand-in voice), and its second may be "recipe:<voice>;c=<part key>;n=<argument>=<digits>;a=<argument>"
for a line with filled-in values (see generate.py). Clips are Opus (32 kbit/s by default) through ffmpeg's libopus.
"""
import argparse, concurrent.futures, json, math, os, re, struct, subprocess, sys, tempfile, wave

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import voicekeys  # noqa: E402


def fnv1a(s):
    h = 0xcbf29ce484222325
    for b in s.encode('utf-8'):   # (keys the game builds are ASCII)
        h = (h ^ b) * 0x100000001b3 & 0xFFFFFFFFFFFFFFFF
    return h


def ogg_packets(data):
    """-> (packets, last granule position)"""
    p, packets, partial, granule = 0, [], b'', 0
    while p + 27 <= len(data) and data[p:p + 4] == b'OggS':
        g = struct.unpack_from('<q', data, p + 6)[0]
        n = data[p + 26]
        lacing = data[p + 27:p + 27 + n]
        q = p + 27 + n
        for v in lacing:
            partial += data[q:q + v]
            q += v
            if v < 255:
                packets.append(partial)
                partial = b''
        granule = g if g >= 0 else granule
        p = q
    return packets, granule


def encode(source_args, kbps, ffmpeg):
    """-> (clip bytes, samples after preskip, preskip)"""
    with tempfile.TemporaryDirectory() as d:
        out = os.path.join(d, 'c.ogg')
        subprocess.run([ffmpeg, '-v', 'error', '-threads', '1', *source_args, '-ac', '1', '-ar', '48000', '-c:a', 'libopus', '-b:a', '%dk' % kbps,
                        '-frame_duration', '20', '-application', 'audio', out], check=True, timeout=60)
        with open(out, 'rb') as f:
            packets, granule = ogg_packets(f.read())
    assert packets[0][:8] == b'OpusHead'
    preskip = struct.unpack_from('<H', packets[0], 10)[0]
    body = b''.join(struct.pack('<H', len(x)) + x for x in packets[2:])
    return body, granule - preskip, preskip


def level_gain(wav, target=-20.0, share=0.75):
    """dB that bring a clip's speech towards one loudness; a quarter of the difference stays, so a whisper is still softer than a shout"""
    import numpy as np
    with wave.open(wav) as w:
        if w.getsampwidth() != 2:
            return 0.0
        rate, x = w.getframerate(), np.frombuffer(w.readframes(w.getnframes()), np.int16).astype(np.float32) / 32768
    n = rate // 50
    if len(x) < n:
        return 0.0
    e = (x[:len(x) // n * n].reshape(-1, n) ** 2).mean(1)
    if e.max() < 1e-7:
        return 0.0
    return float(np.clip(share * (target - 10 * np.log10(e[e > e.max() * 0.01].mean())), -6, 9))


def encode_cached(wav, kbps, ffmpeg):
    """packing is repeated while clips are still being made: each clip is encoded once, kept beside it"""
    cache = '%s.%dk.v2.opk' % (wav, kbps)
    if os.path.exists(cache) and os.path.getmtime(cache) >= os.path.getmtime(wav):
        with open(cache, 'rb') as f:
            samples, preskip = struct.unpack('<II', f.read(8))
            return f.read(), samples, preskip
    body, samples, preskip = encode(['-i', wav, '-af', 'volume=%.1fdB,alimiter=limit=0.89:level=disabled' % level_gain(wav)], kbps, ffmpeg)
    with open(cache + '.part', 'wb') as f:
        f.write(struct.pack('<II', samples, preskip) + body)
    os.replace(cache + '.part', cache)
    return body, samples, preskip


def recipe(spec):
    """"<voice>;step;..." -> VoiceRecipe + VoiceStep[] of runtime/hle/voices_core.h"""
    voice, *steps = spec.split(';')
    assert len(voice) < 16 and len(steps) <= 24
    out = struct.pack('<16sII', voice.encode('latin1'), len(steps), 0)
    for step in steps:
        kind, _, rest = step.partition('=')
        if kind == 'c':
            out += struct.pack('<BBB5xQ', 0, 0, 0, fnv1a(rest))
        elif kind == 'n':
            arg, digits = rest.split('=')
            out += struct.pack('<BBB5xQ', 1, int(arg), int(digits), 0)
        else:
            out += struct.pack('<BBB5xQ', 2, int(rest), 0, 0)
    return out


def write_pack(path, clips):
    """clips: [(key, bytes, samples, codec, preskip[, flags])]"""
    clips = sorted(clips, key=lambda c: fnv1a(c[0]))
    assert len({fnv1a(c[0]) for c in clips}) == len(clips), 'two clips with one key'
    at = 8 + 32 * len(clips)
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, 'wb') as f:
        f.write(b'SVP1' + struct.pack('<I', len(clips)))
        for key, body, samples, codec, preskip, *flags in clips:
            f.write(struct.pack('<QQIIHHI', fnv1a(key), at, len(body), samples, codec, preskip, flags[0] if flags else 0))
            at += len(body)
        for c in clips:
            f.write(c[1])


def tone_keys(jsonl, match):
    """-> [(key, seconds, Hz)]"""
    out = []
    with open(jsonl, encoding='utf-8') as f:
        rows = [json.loads(line) for line in f]
    amb = voicekeys.table(rows)
    for r in rows:
        if r['kind'] != 'spoken' or not re.search(match, r['label']):
            continue
        hz = 180 + fnv1a(r['speaker'] or '-') % 500
        named = voicekeys.name(r['label'], r.get('file'), amb)
        for i, page in enumerate(r['pages']):
            out.append(('%s|p%d' % (named, i), max(0.4, len(page.split()) / 2.5), hz))
        for i, _ in enumerate(r['choices']):
            out.append(('%s|c%d|link' % (named, i), 0.6, 220))
            out.append(('%s|c%d|zelda' % (named, i), 0.6, 440))
    return out


def main():
    ap = argparse.ArgumentParser()
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument('--manifest')
    g.add_argument('--tones')
    ap.add_argument('--match', default='.')
    ap.add_argument('--out', required=True)
    ap.add_argument('--kbps', type=int, default=32)
    ap.add_argument('--limit', type=int, default=200, help='most placeholder clips to make (each is one ffmpeg run)')
    ap.add_argument('--jobs', type=int, default=6, help='clips encoded at once')
    ap.add_argument('--ffmpeg', default='ffmpeg')
    a = ap.parse_args()
    clips = []
    if a.manifest:
        base = os.path.dirname(os.path.abspath(a.manifest))
        with open(a.manifest, encoding='utf-8') as f:
            wavs = sorted({c[1] for c in (line.rstrip('\n').split('\t') for line in f) if len(c) > 1 and not c[1].startswith('recipe:')})
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:   # (each is an ffmpeg run; below, they come out of the cache)
            for _ in pool.map(lambda w: encode_cached(os.path.join(base, w), a.kbps, a.ffmpeg) and None, wavs):
                pass
        for line in open(a.manifest, encoding='utf-8'):
            if line.strip():
                key, source, *flags = line.rstrip('\n').split('\t')
                flags = int(flags[0]) if flags else 0
                if source.startswith('recipe:'):
                    clips.append((key, recipe(source[7:]), 0, 2, 0, flags))
                else:
                    body, samples, preskip = encode_cached(os.path.join(os.path.dirname(os.path.abspath(a.manifest)), source), a.kbps, a.ffmpeg)
                    clips.append((key, body, samples, 1, preskip, flags))
    else:
        for key, seconds, hz in tone_keys(a.tones, a.match)[:a.limit]:
            src = ['-f', 'lavfi', '-i', 'sine=frequency=%d:sample_rate=48000:duration=%.2f' % (hz, seconds)]
            body, samples, preskip = encode(src, a.kbps, a.ffmpeg)
            clips.append((key, body, samples, 1, preskip))
    write_pack(a.out, clips)
    seconds = sum(c[2] for c in clips) / 48000
    size = os.path.getsize(a.out)
    print('%d clips, %.1f s, %d bytes (%.1f kbit/s)' % (len(clips), seconds, size, size * 8 / 1000 / max(seconds, 1e-9)))


if __name__ == '__main__':
    main()

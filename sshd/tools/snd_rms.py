"""RMS of each Music / Sound effects test window of a run (runtime/hle/snd_mix.c).
  python -I sshd/tools/snd_rms.py <log> <wav from LARECOMP_AUDIO_WAV> [skip seconds at each window start, default 1.5]
The log's "[snd] f... music M effects S battle music B, wav frame W" lines give where each level began in the WAV
(32-bit float stereo). Prints one row per window: level, length, RMS (dBFS) and the peak."""
import math, re, struct, sys

def main():
    log, wav = sys.argv[1], sys.argv[2]
    skip = float(sys.argv[3]) if len(sys.argv) > 3 else 1.5
    raw = open(wav, 'rb').read()
    rate = struct.unpack_from('<I', raw, 24)[0]
    data = memoryview(raw)[44:len(raw) - (len(raw) - 44) % 8].cast('f')
    total = len(data) // 2
    marks = []
    for line in open(log, errors='replace'):
        m = re.search(r'\[snd\] f(\d+) \(stage frame (-?\d+)\): music ([\d.]+) effects ([\d.]+) battle music (\d), wav frame (\d+)', line)
        if m: marks.append((int(m.group(6)), float(m.group(3)), float(m.group(4)), int(m.group(2))))
    print(f'{wav}: {total / rate:.1f} s at {rate} Hz, {len(marks)} level changes')
    print('music  effects  stage frame   from s    to s      RMS dBFS   peak')
    for i, (w, mu, sf, f) in enumerate(marks):
        end = marks[i + 1][0] if i + 1 < len(marks) else total
        a, b = min(total, w + int(skip * rate)), min(total, end)
        if b - a < rate // 2: continue
        seg = data[2 * a:2 * b]
        ss = sum(x * x for x in seg) / len(seg)
        pk = max(max(seg), -min(seg))
        db = 10 * math.log10(ss) if ss > 0 else float('-inf')
        print(f'{mu:5.2f}  {sf:7.2f}  {f:11d}  {a / rate:7.1f}  {b / rate:7.1f}  {db:12.1f}   {pk:.4f}')

main()

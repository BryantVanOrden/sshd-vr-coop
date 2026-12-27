#!/usr/bin/env python3
"""Numbers from one proof run: python -I runstats.py <run log> [vram.tsv]
registered / replaced counts and replaced texels, fps over the 2 s lines, hitches (worst frame ms per 2 s line), GPU memory."""
import re, sys
log = open(sys.argv[1], encoding="utf8", errors="replace").read().splitlines()
reg = next((int(m.group(1)) for l in log for m in [re.search(r"registered (\d+) replacement", l)] if m), 0)
rep = [re.search(r"replaced (\d+)x(\d+) -> (\d+)x(\d+)", l) for l in log if "[custom_tex] replaced" in l]
rep = [tuple(map(int, m.groups())) for m in rep if m]
texels = sum(c * d for a, b, c, d in rep)
fps, mx = [], []
for l in log:
    m = re.search(r"t=([\d.]+) frame \d+ ([\d.]+) fps max (\d+)ms", l)
    if m and float(m.group(1)) > 20:
        fps.append(float(m.group(2))); mx.append(int(m.group(3)))
print(f"registered {reg}, replacements used {len(rep)}, {texels/1e6:.0f} Mtexel after replacement (x4 B x1.33 = {texels*4*1.33/2**30:.2f} GiB if RGBA8 with mips)")
if fps:
    print(f"fps: mean {sum(fps)/len(fps):.1f}, min {min(fps):.1f} over {len(fps)} 2-s samples; worst frame in a sample: median {sorted(mx)[len(mx)//2]} ms, max {max(mx)} ms; samples with a frame > 50 ms: {sum(x>50 for x in mx)}, > 100 ms: {sum(x>100 for x in mx)}, > 250 ms: {sum(x>250 for x in mx)}")
if len(sys.argv) > 2:
    v = [l.split("\t") for l in open(sys.argv[2]).read().splitlines()[1:] if l.count("\t") >= 2]
    m = [int(x[1]) for x in v]
    if m:
        print(f"GPU memory used (whole GPU): first {m[0]} MiB, max {max(m)} MiB, last {m[-1]} MiB over {len(m)} samples")

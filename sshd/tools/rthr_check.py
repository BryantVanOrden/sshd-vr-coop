#!/usr/bin/env python3
"""Names the statics a render-thread check run found (LARECOMP_RENDER_THREAD=1 LARECOMP_RENDER_THREAD_CHECK=2, sshd/docs/render-thread.md).

  python -I sshd/tools/rthr_check.py <skyrecomp.log> <unstripped libmain.so> [--all] [--allow sshd/docs/render-thread-reviewed.txt]

The log holds "[rthr] CHECK static <library offset> len <n> written by game|render|both[ (shared pair)]" lines (the last report in the
log is used) and "[rthr] CHECK: the render thread reads the game's memory directly at <file>:<line>" lines. Each range is named with
llvm-symbolizer (DATA queries: symbol, start, size, and the declaration's file when the library has debug info). Printed:
  1. live reads of the game's memory by the render thread: always a finding;
  2. statics written by the GAME thread (or both) that are not a shared pair and are not in the reviewed list: candidates. A candidate is a
     finding when code on the draw path or in the Vulkan half of present reads it: make it a shared pair (RTHR_SHARED) or review it and
     add its name to the reviewed list with the reason.
--all also lists the render-written ones (feedback the game may read: "up" pairs).
"""
import os, re, subprocess, sys, glob

def find_symbolizer():
    sdk = os.environ.get("ANDROID_HOME") or os.path.expanduser("~/AppData/Local/Android/Sdk")
    c = sorted(glob.glob(os.path.join(sdk, "ndk", "*", "toolchains", "llvm", "prebuilt", "*", "bin", "llvm-symbolizer*")))
    return c[-1] if c else "llvm-symbolizer"

def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    if len(args) < 2:
        print(__doc__); return 2
    log, lib = args[0], args[1]
    show_all = "--all" in sys.argv
    allow = {}
    if "--allow" in sys.argv:
        for line in open(sys.argv[sys.argv.index("--allow") + 1], encoding="utf-8", errors="replace"):
            line = line.split("#")[0].strip()
            if line: allow[line.split()[0]] = True
    live, reports, cur = [], [], []
    for line in open(log, encoding="utf-8", errors="replace"):
        m = re.search(r"\[rthr\] CHECK: the render thread reads the game's memory directly at (\S+):(\d+)", line)
        if m: live.append((m.group(1), int(m.group(2))))
        m = re.search(r"\[rthr\] CHECK static (0x[0-9a-f]+) len (\d+) written by (\w+)( \(shared pair\))?", line)
        if m: cur.append((int(m.group(1), 16), int(m.group(2)), m.group(3), bool(m.group(4))))
        if "[rthr] CHECK statics:" in line and "ranges listed" in line:
            reports.append(cur); cur = []
    ranges = reports[-1] if reports else cur
    print("== live reads of the game's memory by the render thread: %d" % len(live))
    for f, l in sorted(set(live)): print("   %s:%d" % (f, l))
    if not ranges:
        print("== no statics report in the log (check mode 2 prints one every 3000 queued items)"); return 1 if live else 0
    sym = find_symbolizer()
    # every 16-byte granule of a range is asked for (a range of one kind can cover several statics), at most 256 per range
    ranges = [(a + k * 16, 16 if n > 16 else n, who, shared) for a, n, who, shared in ranges for k in range(min(n // 16, 256) or 1)]
    q = "\n".join("DATA 0x%x" % a for a, _, _, _ in ranges) + "\n"
    out = subprocess.run([sym, "--obj=" + lib], input=q, capture_output=True, text=True).stdout
    blocks = [b.strip().splitlines() for b in out.strip().split("\n\n")]
    seen, cand, cand2, other = set(), [], [], []
    for (a, n, who, shared), b in zip(ranges, blocks):
        name = b[0] if b else "?"
        where = b[2] if len(b) > 2 else ""
        key = (name, who, shared)
        if key in seen: continue
        seen.add(key)
        short = re.sub(r"^.*?/runtime/", "", where.replace("\\", "/"))
        row = "%-44s %-6s %6d bytes at +0x%x %s" % (name, who, n, a, short)
        hook = re.match(r"(xr|coop|hle|ui)/", short) is not None
        core = re.match(r"nvn/", short) is not None
        if who in ("game", "both") and not shared and name not in allow and hook: cand.append(row)
        elif who in ("game", "both") and not shared and name not in allow and core: cand2.append(row)
        elif show_all: other.append(row + (" (shared pair)" if shared else " (reviewed)" if name in allow else ""))
    print("== hook modules (xr/, coop/, hle/, ui/): statics written by the game thread, not a shared pair, not reviewed: %d" % len(cand))
    for r in sorted(cand): print("   " + r)
    print("== the renderer (nvn/): statics written while the game thread ran (a call that goes around the queue, or a lock / counter both use): %d" % len(cand2))
    for r in sorted(cand2): print("   " + r)
    if show_all:
        print("== the rest: %d" % len(other))
        for r in sorted(other): print("   " + r)
    return 1 if live or cand else 0

if __name__ == "__main__":
    sys.exit(main())

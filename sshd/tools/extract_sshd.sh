#!/bin/bash
# Unpacks YOUR OWN dump of Skyward Sword HD (an XCI, base game only, no update) into extracted/: exefs/, romfs.bin and romfs/, the layout the runtime reads (docs/game-files.md).
# Needs hactool (HACTOOL=<path>, or on PATH) and your own console's keys (KEYS=<file>, default ~/.switch/prod.keys). Key values are never printed: hactool's lines that
# echo them are filtered out. The output is game data: it is ignored by git; never share it.
#   bash sshd/tools/extract_sshd.sh <dump.xci> [out folder, default extracted/]
set -euo pipefail
XCI="${1:?usage: extract_sshd.sh <dump.xci> [out folder]}"
R=$(cd "$(dirname "$0")/../.." && pwd)
OUT="${2:-$R/extracted}"
HT=${HACTOOL:-hactool}
KEYS=${KEYS:-${USERPROFILE:-$HOME}/.switch/prod.keys}; KEYS=${KEYS//\\//}
WORK="$R/work/nca-tmp"
hac() { "$HT" -k "$KEYS" "$@" 2>&1 | grep -v -i -E '^\[WARN\]|key|[0-9a-f]{32}' || true; }
ncainfo() { "$HT" -k "$KEYS" -i "$1" 2>/dev/null | grep -v -i -E '^\[WARN\]|key area|key\b'; }

mkdir -p "$WORK" "$OUT"
echo "== 1/3 XCI secure partition -> $WORK"
[ -n "$(ls "$WORK"/*.nca 2>/dev/null)" ] || hac -t xci --securedir="$WORK" "$XCI"
echo "== 2/3 NCA contents"
PROG=""; best=0
for f in "$WORK"/*.nca; do
    info=$(ncainfo "$f")
    t=$(echo "$info" | grep -m1 'Content Type:' | awk '{print $3}')
    tid=$(echo "$info" | grep -m1 -i 'Title ID:' | awk '{print $3}')
    sz=$(stat -c %s "$f")
    echo "  $(basename "$f")  type=$t  title=$tid  size=$sz"
    if [ "$t" = "Program" ] && [ "$sz" -gt "$best" ]; then PROG=$f; best=$sz; fi
done
[ -n "$PROG" ] || { echo "no Program NCA"; exit 1; }
echo "== 3/3 program $(basename "$PROG") -> $OUT/exefs, $OUT/romfs.bin (the raw image the runtime reads), $OUT/romfs"
[ -f "$OUT/exefs/main" ] || hac --exefsdir="$OUT/exefs" "$PROG"
[ -f "$OUT/romfs.bin" ] || hac --romfs="$OUT/romfs.bin" "$PROG"
[ -d "$OUT/romfs" ] || hac --romfsdir="$OUT/romfs" "$PROG"  # (loose files: for reading and mods; ~7 GB)
ls -la "$OUT/exefs" "$OUT/romfs.bin"

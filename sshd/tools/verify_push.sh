#!/bin/bash
# Checksum pass after a push: every texture file (.png / .sastc / .sbc7) of the PC folders must be on the device with the same md5. Exit 1, naming the files,
# on any difference or missing file. A file of the right size with a few wrong bytes is what this is for (4 of 3,827
# textures arrived like that on the phone; the game only logged "cannot load ... Corrupt PNG").
#   SERIAL=<adb serial> bash sshd/tools/verify_push.sh [--exact] <device folder> <PC folder>...
# PC folders in the order they were pushed (a later one wins a duplicate name). --exact: a texture file on the device that no PC folder
# has is a difference too. The device's sums are read in ONE md5sum pass (nothing is pulled). Env: ADB (default adb).
set -u
export MSYS_NO_PATHCONV=1
ADB=${ADB:-adb}
: "${SERIAL:?set SERIAL=<adb serial>}"
exact=0; [ "${1:-}" = --exact ] && { exact=1; shift; }
[ $# -ge 2 ] || { echo "usage: verify_push.sh [--exact] <device folder> <PC folder>..."; exit 2; }
D=$1; shift
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
for d in "$@"; do (cd "$d" && find . -maxdepth 1 \( -name '*.png' -o -name '*.sastc' -o -name '*.sbc7' \) -exec md5sum {} +) || exit 2; done |
    awk '{n = $2; sub(/^\*?\.\//, "", n); s[n] = $1} END {for (n in s) print n, s[n]}' | sort > "$tmp/pc"
[ -s "$tmp/pc" ] || { echo "verify_push: no texture files in the PC folders"; exit 2; }
$ADB -s "$SERIAL" shell "cd $D && find . -maxdepth 1 \\( -name '*.png' -o -name '*.sastc' -o -name '*.sbc7' \\) -exec md5sum {} +" </dev/null | tr -d '\r' |
    awk '{n = $2; sub(/^\*?\.\//, "", n); print n, $1}' | sort > "$tmp/dev"
awk -v exact=$exact 'NR == FNR {d[$1] = $2; next}
    {if (!($1 in d)) print "missing   " $1; else if (d[$1] != $2) print "differs   " $1; delete d[$1]}
    END {if (exact) for (n in d) print "extra     " n}' "$tmp/dev" "$tmp/pc" > "$tmp/bad"
n=$(wc -l < "$tmp/pc" | tr -d ' '); b=$(wc -l < "$tmp/bad" | tr -d ' ')
if [ "$b" != 0 ]; then
    cat "$tmp/bad"
    echo "VERIFY FAILED: $b of $n files differ between the PC and $SERIAL:$D"
    exit 1
fi
echo "verified: $n files match on $SERIAL:$D"

#!/bin/bash
# Push the texture packs to an Android device running the sshd-quest app (personal-use downloads, never committed):
#   SERIAL=<adb serial> bash sshd/tools/push_android_textures.sh [package]
# To /sdcard/Android/data/<package>/files/packs/:
#   henriko1080/   Henriko Magnifico's 1080p pack (packs/henriko-ss4k/1080p/textures, 568 PNGs, ~480 MB)
#   generated2k/   the generated 2k set (packs/generated/2k, ~65 MB)
# Then turn on Settings > Video > HD Textures in the game (on by default); the runtime reads both folders at startup.
# Like push_android.sh: folders made by adb are shell-owned and group-only, so the app could not see into them: chmod 777.
# SET=phone pushes packs/hd_phone (2K, the phone default) to packs/hd_phone/ the same way.
# SET=quest: push ONLY the Quest-sized set (packs/texfix_quest512 from sshd/tools/texgen/quest_set.py, 512 px cap, ~710 files) to packs/quest/ (the loader
# prefers it over the two big sets; the quest_vr preset then turns HD textures on by itself). `adb push` of a folder straight into Android/data fails ("remote fchown failed") on the Quest: it goes to
# /data/local/tmp first and is copied as shell.
# Every push ends with a checksum pass (verify_push.sh); a difference fails the script.
# Env: PACKS=<folder with henriko-ss4k and generated> (default: packs/ in this repo).
set -euo pipefail
export MSYS_NO_PATHCONV=1
winpath() { command -v cygpath >/dev/null && cygpath -w "$1" || echo "$1"; }
PKG=${1:-com.sshdquest.flat}
: "${SERIAL:?set SERIAL=<adb serial> (adb devices -l)}"
PACKS=${PACKS:-$(cd "$(dirname "$0")/../.." && pwd)/packs}
if [ "${SET:-}" = quest ] || [ "${SET:-}" = phone ]; then
    if [ "$SET" = quest ]; then SRC=${QSRC:-$PACKS/texfix_quest512}; DEST=quest; else SRC=${QSRC:-$PACKS/hd_phone}; DEST=hd_phone; fi   # (QSRC=<folder>: another size, e.g. packs/texfix_quest1k)
    [ -d "$SRC" ] || { echo "missing $SRC (quest: python sshd/tools/texgen/quest_set.py --out $SRC ...)"; exit 1; }
    A="adb -s $SERIAL"
    D=/sdcard/Android/data/$PKG/files/packs
    T=/data/local/tmp/texset
    $A shell "rm -rf $T; mkdir -p $T"
    # (a pack folder may hold sub folders / junctions: every one of them is pushed flat, the loader matches by file name)
    pushed=()
    for d in "$SRC" $(ls -dr "$SRC"/*/ 2>/dev/null); do   # (reverse order: the first folder of the set wins a duplicate name, so it is pushed last)
        [ -d "$d" ] && ls "$d" 2>/dev/null | grep -qE '\.(png|sastc|sbc7)$' && $A push "$(winpath "$d")/." "$T/" && pushed+=("$d")
    done
    n=$($A shell "ls $T 2>/dev/null | wc -l" | tr -d '\r')
    if [ "${n:-0}" -lt 1 ]; then echo "push_android_textures: nothing arrived in $T on $SERIAL: the device's old set is LEFT IN PLACE"; exit 1; fi
    $A shell "mkdir -p $D; chmod 777 $D; rm -rf $D/$DEST.new; mkdir -p $D/$DEST.new && cp $T/* $D/$DEST.new/ && chmod 777 $D/$DEST.new && chmod -R a+rX $D/$DEST.new; rm -rf $T"
    # checksum pass before the device's set is replaced: a bad copy stays in $DEST.new and the old set stays live
    bash "$(dirname "$0")/verify_push.sh" --exact "$D/$DEST.new" "${pushed[@]}" || { echo "push_android_textures: the old set on $SERIAL is LEFT IN PLACE"; exit 1; }
    $A shell "rm -rf $D/$DEST && mv $D/$DEST.new $D/$DEST"
    echo "pushed to $SERIAL:$D/$DEST ($($A shell "ls $D/$DEST | wc -l") files)"
    exit 0
fi
H=$PACKS/henriko-ss4k/1080p/textures
G=$PACKS/generated/2k
[ -d "$H" ] || { echo "missing $H"; exit 1; }
[ -d "$G" ] || { echo "missing $G"; exit 1; }
A="adb -s $SERIAL"
D=/sdcard/Android/data/$PKG/files/packs
$A shell mkdir -p "$D/henriko1080" "$D/generated2k"
$A shell chmod 777 "$D" "$D/henriko1080" "$D/generated2k"
# (pushing a folder makes shell-owned files: they are world-readable, which is all the loader needs)
$A push "$(winpath "$H")/." "$D/henriko1080/"
$A push "$(winpath "$G")/." "$D/generated2k/"
$A shell "chmod -R a+rX $D"
bash "$(dirname "$0")/verify_push.sh" "$D/henriko1080" "$H" || exit 1
bash "$(dirname "$0")/verify_push.sh" "$D/generated2k" "$G" || exit 1
# the pack's art that must not be shown (repaint_override.txt: faithful / original, e.g. the photograph of the moon) is not left in the raw Henriko folder
skip=$(tr -d '\r' < "$(dirname "$0")/texgen/repaint_override.txt" | awk '$1=="faithful"||$1=="original"{print $2}')
if [ -n "$skip" ]; then (for n in $skip; do echo "rm -f '$D/henriko1080/$n'"; done) | $A shell; fi
echo "pushed to $SERIAL:$D ($($A shell "ls $D/henriko1080 | wc -l") + $($A shell "ls $D/generated2k | wc -l") files)"

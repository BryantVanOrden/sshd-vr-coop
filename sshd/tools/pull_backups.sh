#!/bin/bash
# sshd/tools/pull_backups.sh: copies a device's saves and the automatic save backups (sshd/stream/saves_backup.h) to the PC. Read-only on the device.
#   adb pull .../files/save-backups  ->  <DEST>/<device serial>/save-backups
#   adb pull .../files/save          ->  <DEST>/<device serial>/save            (the live saves: copy them off before anything risky)
#   adb pull .../files/stream_client/save (a headset's own copy, when there)
# Usage: bash sshd/tools/pull_backups.sh [-s SERIAL] [-p PACKAGE] [--dry-run]   (default package com.sshdquest.quest; any com.sshdquest.* app; the flat phone app: -p com.sshdquest.flat)
# DEST defaults to <the repo>/work/device-saves. Nothing is ever deleted on the device or on the PC; a second pull adds to / updates what is there.
set -uo pipefail
ADB=${ADB:-adb}
SERIAL=""; PKG=com.sshdquest.quest; DRY=0
while [ $# -gt 0 ]; do
    case "$1" in
        -s) SERIAL=${2:-}; shift 2 ;;
        -p) PKG=${2:-}; shift 2 ;;
        --dry-run) DRY=1; shift ;;
        -h|--help) sed -n 2,7p "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "unknown arg $1" >&2; exit 2 ;;
    esac
done
case "$PKG" in com.sshdquest.*) ;; *) echo "refused: package $PKG is not a com.sshdquest.* app" >&2; exit 2 ;; esac
export MSYS_NO_PATHCONV=1   # (Git Bash: don't rewrite /sdcard/... into C:/Program Files/Git/sdcard/...)
HERE=$(cd "$(dirname "$0")" && pwd)
A=("$ADB"); [ -n "$SERIAL" ] && A=("$ADB" -s "$SERIAL")
[ -n "$SERIAL" ] || SERIAL=$("${A[@]}" get-serialno </dev/null | tr -d '\r')
[ -n "$SERIAL" ] || { echo "no device" >&2; exit 1; }
DEST=${DEST:-$HERE/../../work/device-saves}/${SERIAL//:/_}
BASE=/sdcard/Android/data/$PKG/files
lp() { cygpath -m "$1" 2>/dev/null || echo "$1"; }
got=0
for sub in save-backups save stream_client/save; do
    exists=$("${A[@]}" shell "[ -d $BASE/$sub ] && echo yes" </dev/null | tr -d '\r')
    [ "$exists" = yes ] || { echo "-- $sub: not on the device"; continue; }
    out=$DEST/$sub
    if [ $DRY = 1 ]; then echo "(dry run) would pull $BASE/$sub -> $out"; got=1; continue; fi
    mkdir -p "$out"
    echo "pull $BASE/$sub -> $out"
    "${A[@]}" pull "$BASE/$sub/." "$(lp "$out")/" </dev/null >/dev/null && got=1 || echo "   pull of $sub failed"
done
[ $got = 1 ] || { echo "no saves or backups under $BASE (nothing played there yet?)" >&2; exit 1; }
echo "done: $DEST"

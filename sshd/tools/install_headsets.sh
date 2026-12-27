#!/bin/bash
# sshd/tools/install_headsets.sh: one command to put the newest build on your headset, or on both headsets of a co-op pair: the app, and the game files, resumably.
# Only com.sshdquest.* is ever touched.
#
#   HEADSETS="<serial or address:5555> [second one]" bash sshd/tools/install_headsets.sh [options]
#     --dry-run        print what would happen; no adb call at all (add --probe to also read each device: reachable? game running? heat?)
#     --probe          with --dry-run: read-only adb queries (get-state, pidof, battery); nothing is installed or pushed
#     --only 1|2       just that headset of the list (default: all)
#     --no-apk         the game files only          --no-files    the app only
#     --apk <file>     the apk (default: android/app/build/outputs/apk/quest/debug/app-quest-debug.apk)
#     --pkg <id>       the app id (default com.sshdquest.quest; must start with com.sshdquest.)
# Per headset, in order:
#   1. reachable? `adb get-state`; if not, ONE `adb connect` (never more than one per hour per address: work/adb_connect_<addr>.stamp), then it is skipped.
#   2. refuses when the game is running there (pidof) or the battery is over 48 C (rest first).
#   3. `adb install -r` the apk (the app's own data, saves and settings stay).
#   4. pushes libskygame.so(+.id), exefs/ and romfs.bin to /sdcard/Android/data/<pkg>/files/extracted with `adb push --sync`: a file whose size and time match is skipped,
#      so an interrupted 7.5 GB push is simply run again. Folders get chmod 777 (the app can't read adb-made folders otherwise).
# It never changes the game's save, settings (skyrecomp.ini), sshd.env or the Guardian, never dismisses a lock screen, never `adb kill-server`.
# Env: HEADSETS (as `adb devices` lists them), ADB (default adb), SSHD_ROOT (default: this repo), SSHD_LIB (the stripped game code; default work/libskygame.so, else
#      work/android-dyn/libskygame.so), SSHD_GAME (extracted/), MAX_TEMP_C (48).
set -uo pipefail
export MSYS_NO_PATHCONV=1   # (Git Bash: keep /sdcard/... device paths as they are)
ADB=${ADB:-adb}
ROOT=${SSHD_ROOT:-$(cd "$(dirname "$0")/../.." && pwd)}
PKG=com.sshdquest.quest
APK=$ROOT/android/app/build/outputs/apk/quest/debug/app-quest-debug.apk
GAME=${SSHD_GAME:-$ROOT/extracted}
read -ra HS <<< "${HEADSETS:-}"
[ ${#HS[@]} -gt 0 ] || { echo "set HEADSETS=\"<serial> [<serial>]\" (adb devices -l)" >&2; exit 2; }
MAX_TEMP_C=${MAX_TEMP_C:-48}
STAMPS=${STAMP_DIR:-$ROOT/work}
DRY=0; PROBE=0; ONLY=""; DO_APK=1; DO_FILES=1
usage() { sed -n 2,23p "$0" | sed 's/^# \{0,1\}//'; exit 2; }
while [ $# -gt 0 ]; do
    case "$1" in
        --dry-run) DRY=1; shift ;;
        --probe) PROBE=1; shift ;;
        --only) ONLY=${2:-}; [ -n "$ONLY" ] || usage; shift 2 ;;
        --no-apk) DO_APK=0; shift ;;
        --no-files) DO_FILES=0; shift ;;
        --apk) APK=${2:-}; shift 2 ;;
        --pkg) PKG=${2:-}; shift 2 ;;
        -h|--help) usage ;;
        *) echo "unknown argument $1" >&2; usage ;;
    esac
done
case "$PKG" in com.sshdquest.*) ;; *) echo "refused: package $PKG is not a com.sshdquest.* app" >&2; exit 2 ;; esac
case "$ONLY" in ""|[1-9]) ;; *) echo "--only 1|2" >&2; exit 2 ;; esac
winpath() { command -v cygpath >/dev/null 2>&1 && cygpath -m "$1" || echo "$1"; }
adb_() { local a=$1; shift; MSYS_NO_PATHCONV=1 "$ADB" -s "$a" "$@" </dev/null; }

LIB=${SSHD_LIB:-}
if [ -z "$LIB" ]; then
    for c in "$ROOT/work/libskygame.so" "$ROOT/work/android-dyn/libskygame.so"; do [ -f "$c" ] && { LIB=$c; break; }; done
fi
D=/sdcard/Android/data/$PKG/files/extracted

# ---- the plan: what must exist on this PC
problems=0
[ $DO_APK = 0 ] || [ -f "$APK" ] || { echo "no apk at $APK (bash sshd/tools/build_android.sh apk)"; problems=1; }
if [ $DO_FILES = 1 ]; then
    [ -n "$LIB" ] && [ -f "$LIB" ] || { echo "no game code (libskygame.so): set SSHD_LIB, or run push_android.sh's build first"; problems=1; }
    [ -n "$LIB" ] && [ -f "$LIB.id" ] || { echo "no $LIB.id next to the game code"; problems=1; }
    for f in main sdk subsdk0 subsdk1 main.npdm; do [ -f "$GAME/exefs/$f" ] || { echo "missing $GAME/exefs/$f"; problems=1; }; done
    [ -f "$GAME/romfs.bin" ] || { echo "missing $GAME/romfs.bin"; problems=1; }
fi
[ $problems = 0 ] || { [ $DRY = 1 ] || exit 1; echo "(dry run: carrying on to show the plan)"; }

[ $DRY = 0 ] || [ $PROBE = 0 ] || echo "(dry run with --probe: read-only queries)"
[ $DRY = 1 ] && [ $PROBE = 0 ] && echo "(dry run: no adb call is made)"
[ $DO_APK = 0 ] || echo "apk:  $APK $( [ -f "$APK" ] && echo "(built $(stat -c %y "$APK" | cut -c1-16))" )"
[ $DO_FILES = 0 ] || echo "game: $LIB, $GAME/exefs/*, $GAME/romfs.bin -> $D"

targets=()
for i in "${!HS[@]}"; do [ -n "$ONLY" ] && [ "$ONLY" != $((i + 1)) ] || targets+=("headset $((i + 1))|${HS[$i]}"); done
rc=0
for t in "${targets[@]}"; do
    name=${t%%|*}; addr=${t#*|}
    echo "== $name ($addr)"
    if [ $DRY = 1 ] && [ $PROBE = 0 ]; then
        echo "   would: check it is reachable (one adb connect if not), refuse if $PKG runs or it is over ${MAX_TEMP_C} C,"
        [ $DO_APK = 0 ] || echo "   would: adb install -r $(basename "$APK")"
        [ $DO_FILES = 0 ] || echo "   would: adb push --sync libskygame.so(+.id), exefs/ (5 files), romfs.bin -> $D (chmod 777)"
        continue
    fi
    state=$(adb_ "$addr" get-state 2>/dev/null | tr -d '\r')
    if [ "$state" != device ]; then
        stamp=$STAMPS/adb_connect_${addr//[:.]/_}.stamp
        now=$(date +%s); last=$(cat "$stamp" 2>/dev/null || echo 0)
        if [ $DRY = 1 ]; then echo "   not reachable ($state): a real run would try one adb connect"; rc=1; continue; fi
        if [ $((now - last)) -lt 3600 ]; then echo "   not reachable, and an adb connect was tried less than an hour ago: skipped"; rc=1; continue; fi
        mkdir -p "$STAMPS" 2>/dev/null; echo "$now" > "$stamp" 2>/dev/null
        "$ADB" connect "$addr" </dev/null >/dev/null 2>&1
        state=$(adb_ "$addr" get-state 2>/dev/null | tr -d '\r')
        [ "$state" = device ] || { echo "   not reachable - is it on and awake? skipped"; rc=1; continue; }
    fi
    running=$(adb_ "$addr" shell pidof "$PKG" 2>/dev/null | tr -d '\r\n')
    if [ -n "$running" ]; then echo "   the game is running (pid $running): close it first. skipped"; rc=1; continue; fi
    temp=$(adb_ "$addr" shell dumpsys battery 2>/dev/null | tr -d '\r' | sed -n 's/^ *temperature: *//p' | head -1)
    if [ -n "$temp" ]; then
        tc=$((temp / 10)); echo "   battery $((temp / 10)).$((temp % 10)) C"
        if [ "$tc" -ge "$MAX_TEMP_C" ]; then echo "   over ${MAX_TEMP_C} C: let it rest first. skipped"; rc=1; continue; fi
    fi
    [ $DRY = 1 ] && { echo "   reachable, the game is not running: a real run would install and push"; continue; }
    if [ $DO_APK = 1 ]; then
        out=$(adb_ "$addr" install -r "$(winpath "$APK")" 2>&1 | tr -d '\r' | tail -1)
        echo "   install: $out"
        case "$out" in *Success*) ;; *) rc=1; continue ;; esac
    fi
    if [ $DO_FILES = 1 ]; then
        adb_ "$addr" shell "mkdir -p $D/exefs && chmod 777 /sdcard/Android/data/$PKG/files $D $D/exefs" >/dev/null 2>&1
        ok=1
        push() { adb_ "$addr" push --sync "$(winpath "$1")" "$2" >/dev/null 2>&1 || { echo "   push of $(basename "$1") failed: run again, it resumes"; ok=0; }; }
        push "$LIB" "$D/libskygame.so"; push "$LIB.id" "$D/libskygame.so.id"
        for f in main sdk subsdk0 subsdk1 main.npdm; do push "$GAME/exefs/$f" "$D/exefs/$f"; done
        want=$(stat -c %s "$GAME/romfs.bin")
        have=$(adb_ "$addr" shell stat -c %s "$D/romfs.bin" 2>/dev/null | tr -d '\r')
        if [ "$have" = "$want" ]; then echo "   romfs.bin already there"; else echo "   pushing romfs.bin ($((want / 1048576)) MB)..."; push "$GAME/romfs.bin" "$D/romfs.bin"; fi
        adb_ "$addr" shell "chmod 777 $D $D/exefs; chmod 666 $D/libskygame.so $D/libskygame.so.id $D/romfs.bin $D/exefs/*" >/dev/null 2>&1
        have=$(adb_ "$addr" shell stat -c %s "$D/romfs.bin" 2>/dev/null | tr -d '\r')
        [ "$have" = "$want" ] || { echo "   romfs.bin is $have bytes, want $want: run again"; ok=0; }
        [ $ok = 1 ] && echo "   game files in place" || rc=1
    fi
done
exit $rc

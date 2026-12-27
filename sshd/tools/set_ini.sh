#!/bin/bash
# sshd/tools/set_ini.sh: set keys in a device's skyrecomp.ini (the game's settings; runtime/settings.c has an ini key for each) without launching the game from a script.
#
#   bash sshd/tools/set_ini.sh [--dry-run] <serial> key=value [key=value ...]
#   bash sshd/tools/set_ini.sh <serial> --restore <backup dir>
#   bash sshd/tools/set_ini.sh --local <dir> key=value [...]     (no adb: edits <dir>/skyrecomp.ini in place; for tests)
#
# The file (PKG=com.sshdquest.quest by default; only com.sshdquest.* is accepted): /sdcard/Android/data/$PKG/files/skyrecomp.ini
# Order: refuse when the game is running or the device shows its lock screen (never dismissed), back the file up to <BACKUPS>/<serial>-<timestamp>/skyrecomp.ini
# (BACKUPS defaults to <the repo>/work/ini-backups), then pull, set or add each key (every other line and the file's line endings kept), push, and print the before / after
# line of each key.
#   --dry-run   pull into a temp dir, edit the copies, print before / after; nothing is pushed, nothing is backed up. The game / lock checks are reported but do not stop it.
#   --restore   push <backup dir>'s file back (same game / lock checks).
# Env: ADB=<command> (default adb), PKG, BACKUPS.
set -uo pipefail
export MSYS_NO_PATHCONV=1   # (Git Bash: don't rewrite /sdcard/... into C:/Program Files/Git/sdcard/...)
ADB=${ADB:-adb}
PKG=${PKG:-com.sshdquest.quest}
HERE=$(cd "$(dirname "$0")" && pwd)
BACKUPS=${BACKUPS:-$HERE/../../work/ini-backups}
case "$PKG" in com.sshdquest.*) ;; *) echo "refused: package $PKG is not a com.sshdquest.* app" >&2; exit 2 ;; esac
D=/sdcard/Android/data/$PKG/files
NAMES=(skyrecomp.ini)

DRY=0; RESTORE=""; LOCAL=""; SERIAL=""; PAIRS=()
usage() { sed -n 2,16p "$0" | sed 's/^# \{0,1\}//'; exit 2; }
while [ $# -gt 0 ]; do
    case "$1" in
        --dry-run) DRY=1; shift ;;
        --restore) RESTORE=${2:-}; [ -n "$RESTORE" ] || usage; shift 2 ;;
        --local) LOCAL=${2:-}; [ -n "$LOCAL" ] || usage; shift 2 ;;
        -h|--help) usage ;;
        *=*) PAIRS+=("$1"); shift ;;
        -*) echo "unknown option $1" >&2; usage ;;
        *) if [ -z "$SERIAL" ] && [ -z "$LOCAL" ]; then SERIAL=$1; shift; else echo "unexpected argument $1" >&2; usage; fi ;;
    esac
done
[ -n "$LOCAL" ] || [ -n "$SERIAL" ] || usage
[ -n "$RESTORE" ] || [ ${#PAIRS[@]} -gt 0 ] || usage
for p in "${PAIRS[@]+"${PAIRS[@]}"}"; do
    k=${p%%=*}
    case "$k" in ''|*[!A-Za-z0-9_]*) echo "bad key name '$k'" >&2; exit 2 ;; esac
done
adb_() { MSYS_NO_PATHCONV=1 "$ADB" -s "$SERIAL" "$@" </dev/null; }
lp() { cygpath -m "$1" 2>/dev/null || echo "$1"; }   # (a local path adb.exe understands, with the device paths left alone)

# set_key <file> <key> <value>: replace the first "key = ..." line (every later one for the key is dropped), or add the line at the end; \r\n kept
set_key() {
    local f=$1 k=$2 v=$3 eol='\n'   # (awk -v turns the escapes into the characters)
    [ "$(tr -cd '\r' < "$f" | wc -c)" -gt 0 ] && eol='\r\n'
    awk -v k="$k" -v v="$v" -v eol="$eol" '
        { line = $0; sub(/\r$/, "", line); t = line; sub(/^[ \t]+/, "", t)
          if (match(t, /^[A-Za-z0-9_]+[ \t]*=/)) { n = t; sub(/[ \t]*=.*/, "", n)
              if (n == k) { if (!done) printf "%s = %s%s", k, v, eol; done = 1; next } }
          printf "%s%s", line, eol }
        END { if (!done) printf "%s = %s%s", k, v, eol }' "$f" > "$f.new" && mv "$f.new" "$f"
}
show() { # <file> <key> -> the key's line, or "(absent)"
    local l; l=$(grep -E "^[[:space:]]*$2[[:space:]]*=" "$1" | head -n1 | tr -d '\r'); echo "${l:-(absent)}"
}
edit_dir() { # <dir holding the file> : edit each present file for every pair, print before / after
    local d=$1 n f p k v any=0 before
    for n in "${NAMES[@]}"; do
        f=$d/$n
        [ -f "$f" ] || { echo "-- $n: not there, skipped"; continue; }
        any=1
        echo "-- $n"
        for p in "${PAIRS[@]}"; do
            k=${p%%=*}; v=${p#*=}
            before=$(show "$f" "$k")
            set_key "$f" "$k" "$v"
            echo "   before: $before"; echo "   after:  $(show "$f" "$k")"
        done
    done
    [ $any = 1 ]
}

if [ -n "$LOCAL" ]; then
    edit_dir "$LOCAL" || { echo "no ini file under $LOCAL" >&2; exit 1; }
    exit 0
fi

echo "== device $SERIAL ($PKG)"
state=$(adb_ get-state 2>&1 | tr -d '\r') || true
[ "$state" = device ] || { echo "device not ready: $state" >&2; exit 1; }
problem=""
if [ -n "$(adb_ shell pidof "$PKG" | tr -d '\r\n')" ]; then problem="the game ($PKG) is running"; fi
if adb_ shell dumpsys window 2>/dev/null | grep -q "isKeyguardShowing=true"; then problem="${problem:+$problem; }the device is on its lock screen (never dismissed here)"; fi
if [ -n "$problem" ]; then
    if [ $DRY = 1 ]; then echo "(dry run, would refuse: $problem)"; else echo "refused: $problem" >&2; exit 3; fi
fi

if [ -n "$RESTORE" ]; then
    [ -d "$RESTORE" ] || { echo "no such backup dir $RESTORE" >&2; exit 1; }
    sent=0
    for n in "${NAMES[@]}"; do
        [ -f "$RESTORE/$n" ] || { echo "-- $n: not in the backup, skipped"; continue; }
        if [ $DRY = 1 ]; then echo "(dry run) would push $RESTORE/$n -> $D/$n"; continue; fi
        adb_ push "$(lp "$RESTORE/$n")" "$D/$n" >/dev/null && echo "restored $D/$n" && sent=1
    done
    [ $DRY = 1 ] || [ $sent = 1 ] || { echo "nothing restored" >&2; exit 1; }
    exit 0
fi

TS=$(date +%Y%m%d-%H%M%S)
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
got=0
for n in "${NAMES[@]}"; do
    if adb_ pull "$D/$n" "$(lp "$W/$n")" >/dev/null 2>&1; then got=1; else echo "-- $n: not on the device, skipped"; fi
done
[ $got = 1 ] || { echo "no skyrecomp.ini under $D (the game has not been started there yet?)" >&2; exit 1; }
if [ $DRY = 0 ]; then
    B=$BACKUPS/${SERIAL//:/_}-$TS
    mkdir -p "$B"
    for n in "${NAMES[@]}"; do [ -f "$W/$n" ] && cp -p "$W/$n" "$B/$n"; done
    echo "backup: $B"
fi
edit_dir "$W" || exit 1
if [ $DRY = 1 ]; then echo "(dry run: nothing pushed)"; exit 0; fi
for n in "${NAMES[@]}"; do
    [ -f "$W/$n" ] || continue
    adb_ push "$(lp "$W/$n")" "$D/$n" >/dev/null || { echo "push of $n failed; restore with: --restore $B" >&2; exit 1; }
    adb_ shell chmod 666 "$D/$n" >/dev/null 2>&1
done
echo "pushed. restore with: bash sshd/tools/set_ini.sh $SERIAL --restore $B"

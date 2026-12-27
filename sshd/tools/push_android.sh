#!/bin/bash
# Push the SSHD game code and game files to an Android device running the sshd-quest app (flat package by default).
#   SERIAL=<adb serial> bash sshd/tools/push_android.sh [package]
# What goes to /sdcard/Android/data/<package>/files/extracted/:
#   libskygame.so + .id         (libskygame.so + its .id from the build dir, work/android-dyn by default or
#                                BUILD=<dir>; built from YOUR dump with gen.py --dyn-base: never shared, never committed)
#   exefs/                      (the runtime checks the build id)
#   romfs.bin                   (7.5 GB, pushed only when the device copy's size differs)
set -euo pipefail
export MSYS_NO_PATHCONV=1   # (Git Bash: keep /sdcard/... device paths as they are)
winpath() { command -v cygpath >/dev/null && cygpath -w "$1" || echo "$1"; }   # (Windows tools get Windows paths)
PKG=${1:-com.sshdquest.flat}
: "${SERIAL:?set SERIAL=<adb serial> (adb devices -l)}"
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
BUILD=${BUILD:-$ROOT/work/android-dyn}
LIB=$BUILD/libskygame.so
GAME=${SSHD_GAME:-$ROOT/extracted}
[ -f "$LIB" ] || { echo "build the game code first (cmake --build $BUILD --target skygame, SKY_GEN = a gen.py --dyn-base folder)"; exit 1; }
[ -f "$LIB.id" ] || { echo "$LIB.id is missing (the build writes it next to the library): rebuild the skygame target"; exit 1; }
# the id the build wrote (GAMELIB_ID; ends in -dyn for the Android runtime: runtime/gamelib.h)
ID=$(tr -d '\r\n' < "$LIB.id")
case "$ID" in *-dyn) ;; *) echo "$LIB is not dyn-base game code (id $ID): generate with gen.py --simd asm --dyn-base"; exit 1 ;; esac
A="adb -s $SERIAL"
D=/sdcard/Android/data/$PKG/files/extracted
$A shell mkdir -p "$D/exefs"
# adb makes these folders as the shell user with group-only access (drwxrws---): the app could not see into them
# ("candidate extracted/libskygame.so: not there"). Open them to the app.
$A shell chmod 777 "$D" "$D/exefs"
# (debug info off for the device copy: smaller to push and load)
STRIP=$(ls -d "${ANDROID_HOME:-$LOCALAPPDATA/Android/Sdk}"/ndk/30.0.16248370/toolchains/llvm/prebuilt/*/bin/llvm-strip* | head -1)
cp "$LIB" "$ROOT/work/libskygame.so" && "$STRIP" --strip-debug "$(winpath "$ROOT/work/libskygame.so")"
echo "$ID" > "$ROOT/work/libskygame.so.id"
$A push "$(winpath "$ROOT/work/libskygame.so")" "$(winpath "$ROOT/work/libskygame.so.id")" "$D/"
for f in main sdk subsdk0 subsdk1 main.npdm; do $A push "$(winpath "$GAME/exefs/$f")" "$D/exefs/$f"; done
want=$(stat -c %s "$GAME/romfs.bin")
have=$($A shell stat -c %s "$D/romfs.bin" 2>/dev/null | tr -d '\r' || echo 0)
[ "$have" = "$want" ] && echo "romfs.bin already there" || $A push "$(winpath "$GAME/romfs.bin")" "$D/romfs.bin"
echo "pushed to $SERIAL:$D"

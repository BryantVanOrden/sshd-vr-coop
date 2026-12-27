#!/bin/bash
# Builds sshd/tests/wt_test.c for arm64 Android (NDK clang) and runs it on a device over adb: the page write tracking
# (runtime/platform/linux_write_track.inc) against that device's kernel.
#   SERIAL=<adb serial> bash sshd/tests/wt_test.sh [seconds=20]
# Needs nothing from the app (runs as the shell user in /data/local/tmp).
set -eu
export MSYS_NO_PATHCONV=1
cd "$(dirname "$0")"
: "${SERIAL:?set SERIAL}"
NDK=${ANDROID_NDK:-${ANDROID_HOME:-$LOCALAPPDATA/Android/Sdk}/ndk/30.0.16248370}
CC=$(ls "$NDK"/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android34-clang* | head -1)
mkdir -p out
"$CC" -O2 -g -Wall -Wextra -Wno-unused-function -o out/wt_test wt_test.c -lm
adb -s "$SERIAL" push "$(cygpath -w "$PWD/out/wt_test" 2>/dev/null || echo "$PWD/out/wt_test")" /data/local/tmp/wt_test </dev/null >/dev/null
adb -s "$SERIAL" shell "chmod 755 /data/local/tmp/wt_test; /data/local/tmp/wt_test ${1:-20}; echo exit \$?; rm -f /data/local/tmp/wt_test /data/local/tmp/wt_test.bin" </dev/null

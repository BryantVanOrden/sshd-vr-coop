#!/bin/bash
# sshd/tests/android_movie_ndk.sh <adb serial>: builds android_movie_ndk.c, makes a 2 s test clip (VP9 1920x1080 60 fps + Vorbis
# stereo, the game's formats; ffmpeg's test pictures, nothing of the game) and runs it with the hardware and the software decoder.
set -e
export MSYS_NO_PATHCONV=1
SERIAL=${1:?adb serial}; A="adb -s $SERIAL"
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=$ROOT/work/test_movie_ndk; mkdir -p "$OUT"
NDK=${ANDROID_NDK:-$(cygpath -u "$LOCALAPPDATA")/Android/Sdk/ndk/30.0.16248370}
CC=$(ls "$NDK"/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android34-clang.cmd 2>/dev/null || ls "$NDK"/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android34-clang)
ffmpeg -v error -y -f lavfi -i testsrc2=size=1920x1080:rate=60 -f lavfi -i sine=frequency=440:sample_rate=48000 -t 2 \
  -c:v libvpx-vp9 -pix_fmt yuv420p -deadline realtime -cpu-used 8 -b:v 6M -c:a libvorbis -ac 2 "$(cygpath -m "$OUT/clip.webm")"
"$CC" -O2 -Wall -Wno-unused-function "$(cygpath -m "$ROOT/sshd/tests/android_movie_ndk.c")" -o "$(cygpath -m "$OUT/movie_ndk")" -lmediandk
D=/data/local/tmp/sshd_movie_test
$A shell "mkdir -p $D"; $A push "$(cygpath -m "$OUT/movie_ndk")" $D/ >/dev/null; $A push "$(cygpath -m "$OUT/clip.webm")" $D/ >/dev/null
$A shell "cd $D && chmod 755 movie_ndk && timeout 60 ./movie_ndk clip.webm 120; echo exit \$?; LARECOMP_MOVIE_SW=1 timeout 60 ./movie_ndk clip.webm 120; echo exit \$?"
$A shell "rm -rf $D"

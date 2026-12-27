#!/bin/bash
# Android build of the SSHD port: the game code (AArch64, gen.py --simd asm --dyn-base -> generated-aarch64-dyn-2, from
# YOUR dump; never shared) as work/android-dyn/libskygame.so (+ .id), then the APKs (flat and quest flavors).
#   bash sshd/tools/build_android.sh [gen|lib|apk|all]    (default all)
# The game code is regenerated only when tools/gen.py, lifter.py, simd_c.py or patches.py is newer than it.
# Needs: ANDROID_HOME (Android SDK with NDK 30.0.16248370 and CMake 3.30.4), JAVA_HOME (a JDK 21, e.g. Android Studio's jbr), android/deps/out (android/deps/build_deps.sh and
# build_ffmpeg.sh, once), tools/venv (docs/BUILD-android.md). The game library is a big compile: about 20 GB of memory (RAM + page file) with 4 jobs; JOBS=2 needs less.
set -euo pipefail
cd "$(dirname "$0")/../.."
R=$PWD
WHAT=${1:-all}
JOBS=${JOBS:-4}
SDK=${ANDROID_HOME:-${LOCALAPPDATA:-$HOME}/Android/Sdk}
SDK=${SDK//\\//}
case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) EXE=.exe; VPY=Scripts/python.exe ;; *) EXE=; VPY=bin/python ;; esac
NDK=$SDK/ndk/30.0.16248370
CM=$SDK/cmake/3.30.4/bin
GEN=$R/generated-aarch64-dyn-2
B=$R/work/android-dyn
PY=tools/venv/$VPY
mkdir -p work/logs

if [ "$WHAT" = gen ] || [ "$WHAT" = all ]; then
    stamp=$GEN/main/main_table.c
    if [ ! -f "$stamp" ] || [ -n "$(find tools/gen.py tools/lifter.py tools/simd_c.py tools/patches.py -newer "$stamp" 2>/dev/null)" ]; then
        echo "== generating $GEN"
        (cd tools && "../$PY" gen.py main ../extracted/exefs/main 0x7100004000 "$GEN/main" --simd asm --dyn-base &&
         "../$PY" gen.py sdk ../extracted/exefs/sdk 0x712E74B000 "$GEN/sdk" --hle ../runtime/hle/hle_symbols.txt --simd asm --dyn-base &&
         "../$PY" gen.py subsdk0 ../extracted/exefs/subsdk0 0x712D037000 "$GEN/subsdk0" --simd asm --dyn-base &&
         "../$PY" gen.py subsdk1 ../extracted/exefs/subsdk1 0x712D9FF000 "$GEN/subsdk1" --simd asm --dyn-base) > work/logs/gen-android-dyn.log 2>&1
    else
        echo "== $GEN is up to date"
    fi
fi
if [ "$WHAT" = lib ] || [ "$WHAT" = all ]; then
    "$CM/cmake$EXE" -S . -B "$B" -G Ninja -DCMAKE_MAKE_PROGRAM="$CM/ninja$EXE" \
        -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-34 \
        -DCMAKE_BUILD_TYPE=Release -DSKY_GEN="$GEN" > work/logs/android-dyn-cfg.log
    "$CM/cmake$EXE" --build "$B" -j$JOBS --target main skygame > work/logs/android-dyn-build.log 2>&1 || { tail -20 work/logs/android-dyn-build.log; exit 1; }
    ls -la "$B/libskygame.so" "$B"/libskygame.so.id 2>/dev/null || true
fi
if [ "$WHAT" = apk ] || [ "$WHAT" = all ]; then
    export ANDROID_HOME="$SDK"
    (cd android && ./gradlew --no-daemon -q assembleFlatDebug assembleQuestDebug --max-workers=$JOBS) > work/logs/gradle-all.log 2>&1 \
        || { tail -20 work/logs/gradle-all.log; exit 1; }
    find android/app/build/outputs/apk -name "*.apk" -exec ls -la {} \;
fi

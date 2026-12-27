#!/bin/bash
# Windows build of Sky Recomp with llvm-mingw from Git Bash (no MSYS2; sshd/tools/env.sh): runtime exe + game code DLL.
#   bash sshd/tools/build_windows.sh [make targets]     (default: build/skyrecomp.exe build/skygame.dll)
# Needs: sshd/tools/deps_windows.sh run once; generated/ from `mingw32-make gen PY=tools/venv/Scripts/python.exe`.
# The game code is a big compile: about 20 GB of memory (RAM + page file) with the default JOBS=4; JOBS=2 needs less.
set -euo pipefail
cd "$(dirname "$0")/../.."
source sshd/tools/env.sh
JOBS=${JOBS:-4}
mkdir -p build/inc work/logs
# mingw32-make's shell mangles the SMAA rule's sed quoting: make the include here (same commands as the Makefile).
[ -f build/inc/smaa_hlsl.inc ] || LC_ALL=C tr -d '\r' < third_party/smaa/SMAA.hlsl | LC_ALL=C tr '\200-\377' '?' |
    sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$/\\n"/' > build/inc/smaa_hlsl.inc
TARGETS=${*:-build/skyrecomp.exe build/skygame.dll}
# NVENC (streaming to a headset): its header is not in this repo (nvEncodeAPI.h, from NVIDIA's Video Codec SDK or FFmpeg's nv-codec-headers).
[ -f work/deps-extra/include/nvEncodeAPI.h ] || echo "note: work/deps-extra/include/nvEncodeAPI.h is missing: this build cannot stream to a headset (LARECOMP_SSHD_STREAM=host will not encode)."
mingw32-make -j"$JOBS" DEPS="$PWD/work/deps" PY=tools/venv/Scripts/python.exe \
    CC="clang -D_WIN32_WINNT=0x0A00" CXX="clang++ -D_WIN32_WINNT=0x0A00 -pthread" $TARGETS
cp -u work/deps/bin/*.dll build/
for f in third_party/fidelityfx/bin/*.dll; do [ -f "$f" ] && cp -u "$f" build/; done
for d in libc++.dll libunwind.dll libwinpthread-1.dll; do cp -u "$LLVM_MINGW/x86_64-w64-mingw32/bin/$d" build/; done

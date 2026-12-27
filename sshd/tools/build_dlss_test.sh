#!/bin/bash
# Builds tools/dlss_shim/dlss_test.c (standalone DLSS proof, no game) with llvm-mingw next to dlss_shim.dll.
#   bash sshd/tools/build_dlss_test.sh [outdir]      (default build/; the outdir must hold dlss_shim.dll + NVIDIA's DLLs: sshd/tools/build_dlss_shim.bat)
set -euo pipefail
cd "$(dirname "$0")/../.."
source sshd/tools/env.sh
OUT=${1:-build}
DEPS=${DEPS:-work/deps}
mkdir -p "$OUT"
clang -O2 -std=gnu11 -Wall -Wno-unused-function -Itools/dlss_shim -I"$DEPS/include" tools/dlss_shim/dlss_test.c -o "$OUT/dlss_test.exe" -L"$DEPS/lib" -lvulkan-1 -ldbghelp
echo "built $OUT/dlss_test.exe"

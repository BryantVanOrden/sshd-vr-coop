#!/bin/bash
# bash sshd/tools/build_treadmill_link.sh [out dir]: the PC program that sends the treadmills to the headsets (sshd/tools/treadmill_link/main.c) with the SDL3.dll next to it
set -e
cd "$(dirname "$0")/../.."
source sshd/tools/env.sh >/dev/null 2>&1 || true
D="${SDL_DEPS:-work/deps}"; O="${1:-build/treadmill_link}"; mkdir -p "$O"
clang -O2 -std=gnu11 -Wall -Wextra -I"$D/include" -o "$O/treadmill_link.exe" sshd/tools/treadmill_link/main.c sshd/kat/kat_link.c sshd/kat/kat.c -L"$D/lib" -lSDL3 -lws2_32 -liphlpapi -lwinmm -lpthread -lm
for f in SDL3.dll libwinpthread-1.dll libunwind.dll; do for p in "$D/bin/$f" "$(dirname "$(command -v clang)")/$f"; do [ -f "$O/$f" ] || { [ -f "$p" ] && cp "$p" "$O/"; } || true; done; done
echo "$O/treadmill_link.exe"

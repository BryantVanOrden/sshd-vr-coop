#!/bin/bash
# Linux build of Sky Recomp (sshd-quest) inside WSL Ubuntu 24.04 (or any Debian/Ubuntu): runtime + game code library.
#   bash sshd/tools/build_linux.sh [make targets]       (default: build/skyrecomp build/skygame.so)
# Run it from a checkout on the distro's own filesystem (e.g. ~/sshd-linux), with extracted/ -> the game dump
# (exefs/, romfs.bin; read-only, never committed). Steps, each skipped when done:
#   1. apt packages (sudo; or run the apt step as root:  SSHD_APT_ONLY=1 bash sshd/tools/build_linux.sh)
#   2. SDL3 / FFmpeg / shaderc / Vulkan headers / VMA from pinned sources into build/linux/<arch>/deps (tools/linux/build_deps.sh)
#   3. tools/venv (capstone 5.0.9, unicorn 2.1.4, lz4 4.4.5)
#   4. make gen (x86_64: --simd c), then make -j4 build/skyrecomp build/skygame.so
# JOBS: SSHD_JOBS (default 4; the game code needs about 5 GB of memory per job).
set -euo pipefail
cd "$(dirname "$0")/../.."
JOBS=${SSHD_JOBS:-4}

PKGS="build-essential clang lld make cmake ninja-build pkg-config nasm patchelf python3-venv python3-pip curl git \
 libvulkan-dev libshaderc-dev glslang-tools libvulkan1 mesa-vulkan-drivers vulkan-tools \
 libasound2-dev libpulse-dev libpipewire-0.3-dev libwayland-dev wayland-protocols libx11-dev libxext-dev libxrandr-dev \
 libxcursor-dev libxi-dev libxfixes-dev libxss-dev libxkbcommon-dev libdrm-dev libgbm-dev libudev-dev libdbus-1-dev \
 libegl1-mesa-dev libgl1-mesa-dev libdecor-0-dev"
missing=$(for p in $PKGS; do dpkg -s "$p" >/dev/null 2>&1 || echo "$p"; done | tr '\n' ' ')
if [ -n "$missing" ]; then
    SUDO=; [ "$(id -u)" = 0 ] || SUDO=sudo
    echo "apt: installing $missing"
    $SUDO apt-get update -q && DEBIAN_FRONTEND=noninteractive $SUDO apt-get install -y --no-install-recommends $missing
fi
[ -z "${SSHD_APT_ONLY:-}" ] || exit 0

[ -f extracted/exefs/main ] || { echo "extracted/exefs missing: ln -s <your extracted game folder> extracted"; exit 1; }
ARCH=$(uname -m)
DEPS=$PWD/build/linux/$ARCH/deps
JOBS=$JOBS bash tools/linux/build_deps.sh "$ARCH"

if [ ! -x tools/venv/bin/python ]; then
    python3 -m venv tools/venv
    tools/venv/bin/pip install -q capstone==5.0.9 unicorn==2.1.4 lz4==4.4.5
fi

# the heavy part: generate + compile the game code (memory hungry)
if [ -z "$(ls generated/main/*.c 2>/dev/null | head -1)" ] || [ ! -f generated/subsdk1/subsdk1_table.c ]; then
    make gen
fi
TARGETS=${*:-build/skyrecomp build/skygame.so}

make -j"$JOBS" DEPS="$DEPS" SHADERC=-lshaderc_shared $TARGETS
echo "built: $(ls -la build/skyrecomp build/skygame.so 2>/dev/null | awk '{print $5, $9}' | tr '\n' ' ')"

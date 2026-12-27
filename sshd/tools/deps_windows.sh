#!/bin/bash
# Gathers the Windows build libraries into work/deps (one prefix for the Makefile's DEPS=) by copying from:
#   SDL_DIR      SDL3's MinGW development files (SDL3-devel-3.4.x-mingw.zip from github.com/libsdl-org/SDL): the x86_64-w64-mingw32 folder
#   FFMPEG_DIR   an LGPL FFmpeg with import libraries (default build/deps-win, made by tools/build_deps_windows.sh)
#   VULKAN_SDK   the Vulkan SDK (vulkan.lunarg.com): headers, loader import library, shaderc
#   VMA_DIR      the folder with vk_mem_alloc.h (default: the SDK's Include/vma)
#   SDL_DIR=... bash sshd/tools/deps_windows.sh [out folder, default work/deps]
set -euo pipefail
R=$(cd "$(dirname "$0")/../.." && pwd)
D=${1:-$R/work/deps}
u() { command -v cygpath >/dev/null && cygpath -u "$1" || echo "$1"; }
SDL=$(u "${SDL_DIR:?set SDL_DIR=<SDL3 MinGW folder: include/ lib/ bin/>}")
FF=$(u "${FFMPEG_DIR:-$R/build/deps-win}")
V=$(u "${VULKAN_SDK:?install the Vulkan SDK or set VULKAN_SDK}")
VMA=$(u "${VMA_DIR:-$V/Include/vma}")
mkdir -p "$D/include/vma" "$D/lib" "$D/bin"
cp -r "$SDL/include/SDL3" "$D/include/"; cp "$SDL/lib/libSDL3.dll.a" "$D/lib/"; cp "$SDL/bin/SDL3.dll" "$D/bin/"
cp -r "$FF/include/"* "$D/include/"; cp "$FF/lib/"*.dll.a "$D/lib/"; cp "$FF/bin/"*.dll "$D/bin/"
cp -r "$V/Include/vulkan" "$V/Include/vk_video" "$V/Include/shaderc" "$D/include/"
cp "$V/Lib/vulkan-1.lib" "$D/lib/libvulkan-1.a"
cp "$V/Lib/shaderc_shared.lib" "$D/lib/libshaderc_shared.a"; cp "$V/Bin/shaderc_shared.dll" "$D/bin/"
cp "$VMA/vk_mem_alloc.h" "$D/include/vma/"
echo "deps in $D"

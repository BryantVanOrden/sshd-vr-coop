# Source from Git Bash: puts llvm-mingw (clang, lld, windres, mingw32-make; https://github.com/mstorsjo/llvm-mingw, a ucrt-x86_64 release) first on PATH.
#   LLVM_MINGW=<folder>   default: tools/llvm-mingw in this repo. Without that folder, the clang that is already on PATH (e.g. MSYS2 UCRT64) is used.
# The libraries (SDL3, FFmpeg, Vulkan, shaderc) are gathered into work/deps by sshd/tools/deps_windows.sh.
export LLVM_MINGW=${LLVM_MINGW:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)/tools/llvm-mingw}
[ -d "$LLVM_MINGW/bin" ] && export PATH="$LLVM_MINGW/bin:$PATH"
export MAKE=${MAKE:-mingw32-make}

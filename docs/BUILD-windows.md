# Building on Windows

*First time here? [From zero to playing](GETTING-STARTED.md) goes through everything step by step.*

You need about 40 GB of free disk space and about 20 GB of memory (RAM and page file together). Everything runs in **Git Bash**, in the repository folder.

## Install

1. [Git for Windows](https://git-scm.com), [Python 3.13](https://www.python.org) and the [Vulkan SDK](https://vulkan.lunarg.com) (it sets `VULKAN_SDK`; choose the VMA headers too).
2. [llvm-mingw](https://github.com/mstorsjo/llvm-mingw/releases), a `ucrt-x86_64` release, unpacked to `tools/llvm-mingw` (or set `LLVM_MINGW`).
3. SDL3's MinGW development files (`SDL3-devel-3.4.x-mingw.zip` from [SDL](https://github.com/libsdl-org/SDL/releases)).
4. An LGPL build of FFmpeg with import libraries. `tools/build_deps_windows.sh` makes it in an MSYS2 UCRT64 shell, into `build/deps-win`.

## Prepare, once

```bash
python -m venv tools/venv
tools/venv/Scripts/python -m pip install capstone==5.0.9 unicorn==2.1.4 lz4==4.4.5
SDL_DIR=<SDL3 folder>/x86_64-w64-mingw32 bash sshd/tools/deps_windows.sh      # libraries -> work/deps
HACTOOL=<path to hactool> bash sshd/tools/extract_sshd.sh <your dump.xci>     # your dump -> extracted/
source sshd/tools/env.sh
mingw32-make gen PY=tools/venv/Scripts/python.exe                             # the game code as C
```

If you already have `exefs/` and `romfs.bin`, put them into `extracted/` instead of using the extract script.

## Build and play

```bash
bash sshd/tools/build_windows.sh        # build/skyrecomp.exe and build/skygame.dll
build/skyrecomp.exe
```

The first build compiles the whole game and takes long; `JOBS=2 bash sshd/tools/build_windows.sh` needs less memory. Later builds only compile what changed.

## Optional

- **Streaming to a headset** needs an NVIDIA card and `nvEncodeAPI.h` (Video Codec SDK, or FFmpeg's nv-codec-headers) in `work/deps-extra/include` before the build. [Streaming](../sshd/stream/README.md).
- **DLSS:** [sshd/docs/dlss.md](../sshd/docs/dlss.md). **FSR:** `bash sshd/tools/fetch_fidelityfx.sh`.
- **Treadmill program:** `bash sshd/tools/build_treadmill_link.sh`. [Treadmill](../sshd/docs/treadmill-link.md).
- **Tests:** `bash sshd/tests/run_tests.sh`.

These steps were collected from a PC that already had everything installed; they have not been tried on a fresh one. Please report what is missing.

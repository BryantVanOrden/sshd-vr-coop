# Building for Android (arm64-v8a)

*First time here? [From zero to playing](GETTING-STARTED.md) goes through everything step by step.*

Two packages come out of one source tree and install side by side:

| package | for |
|---|---|
| `com.sshdquest.flat` | phones and tablets ([android-play.md](android-play.md)) |
| `com.sshdquest.quest` | Meta Quest 3 / 3S, standalone VR (`runtime/xr/README.md`) |

Both need Android 14 or newer (`minSdk 34`) and a Vulkan 1.3 GPU.

## What you need

* Android SDK with **NDK 30.0.16248370** and **CMake 3.30.4**; `ANDROID_HOME` points to it.
* A **JDK 21** in `JAVA_HOME` (Android Studio's `jbr` works).
* Git Bash (on Windows) or a Linux shell. For FFmpeg on Windows: WSL.
* A Python venv in `tools/venv` with `capstone==5.0.9 unicorn==2.1.4 lz4==4.4.5`.
* Your own game files in `extracted/` (`exefs/`, `romfs.bin`):
  `HACTOOL=<path> bash sshd/tools/extract_sshd.sh <your dump.xci>` ([game-files.md](game-files.md)).
* Memory for the game code: about 20 GB (RAM + page file) with 4 jobs. `JOBS=2` needs less.

## 1. Native libraries (once)

    bash android/deps/build_deps.sh                        # SDL3, shaderc, Opus, Vulkan headers, VMA, volk, the font
    wsl -d <Ubuntu distro> -- bash android/deps/build_ffmpeg.sh   # LGPL FFmpeg (the movie player)

Both fetch pinned sources and write to `android/deps/out`. Another folder can be used with `-PskyDeps=<folder>` or `SKY_ANDROID_DEPS`.

## 2. Build

    bash sshd/tools/build_android.sh all      # or one step: gen, lib, apk

| step | makes |
|---|---|
| `gen` | C code from your dump (AArch64); only redone when the generator changed |
| `lib` | `work/android-dyn/libskygame.so` (+ `.id`), the game code. It is built from your dump: never share it |
| `apk` | the flat and quest debug APKs under `android/app/build/outputs/apk/` |

Logs are in `work/logs/`.

## 3. Install and push the game

    adb install -r android/app/build/outputs/apk/quest/debug/app-quest-debug.apk
    SERIAL=<serial> bash sshd/tools/push_android.sh com.sshdquest.quest     # or com.sshdquest.flat

The push puts `libskygame.so`, `exefs/` and `romfs.bin` (7.5 GB, only when its size differs) in
`/sdcard/Android/data/<package>/files/extracted/`. The APK holds no game data and no game code.

For one headset or a co-op pair, `HEADSETS="<serial> [<serial>]" bash sshd/tools/install_headsets.sh` installs the quest APK and pushes the game files,
and can be run again after an interruption (`--dry-run` shows what it would do).

A folder made over adb is closed to the app until `chmod 777` is run on it (the scripts do this).

## The app's data folder

`/sdcard/Android/data/<package>/files/` (below: `<data>`)

| path | what |
|---|---|
| `extracted/` | the game files and game code |
| `save/` | saves |
| `skyrecomp.ini` | settings |
| `sshd.env` | environment variables for the app, one `NAME=value` a line |
| `mods/<name>/romfs/` | RomFS mods; Mods tab > Rescan, enable, Apply & Restart |
| `packs/` | HD textures ([texture-packs.md](texture-packs.md)) |
| `voices/` | voice packs you made ([../sshd/docs/voices.md](../sshd/docs/voices.md)) |
| `skyrecomp.log`, `skyrecomp_crash.log`, `skyrecomp_fatal.txt` | log, crash report |

Logcat: `adb logcat -s SkyRecomp:V SDL:V Vulkan:V AndroidRuntime:E`.

## More

* **Saves:** the About / System tab exports all save slots to `/sdcard/Download/SkyRecomp_Saves/` and imports them back.
* **Custom Vulkan driver (Adreno / Turnip):** put it at `<data>/libvulkan_custom.so`, or set `SKYRECOMP_VK_DRIVER=<path>`.
* **Pipeline cache:** it is saved when the app goes to the background, so shaders are kept.

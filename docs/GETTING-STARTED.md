# From zero to playing

This page takes you from an empty Windows PC to Skyward Sword HD running on your **Quest 3 / 3S** or your **PC**, with HD textures and voices if you want them.
You don't need to know how to program, but you will copy commands into a terminal. Take the steps in order.

**On Linux?** Steps 2 to 4 differ: use [BUILD-linux.md](BUILD-linux.md), then come back for steps 6 to 8.

| Step | | Needed for |
|---|---|---|
| [1](#1-what-you-need) | What you need | everyone |
| [2](#2-install-the-tools) | Install the tools | everyone |
| [3](#3-get-this-project-and-your-game-files) | Get this project and your game files | everyone |
| [4](#4-build-and-play-on-a-quest-3--3s) | Build and play on a Quest 3 / 3S | VR on the headset |
| [5](#5-build-and-play-on-a-pc) | Build and play on a PC | playing without VR, or streaming |
| [6](#6-add-hd-textures) | Add HD textures | optional |
| [7](#7-give-everybody-a-voice) | Give everybody a voice | optional |
| [8](#8-play-together) | Play together | two players |

> [!NOTE]
> Why no ready-made download? The finished program contains the game's own code, and that belongs to Nintendo. So everybody builds it once from their own copy.
> These steps were collected on a PC that already had the tools. If something is missing on yours, please open an issue.

## 1. What you need

- **Your own copy of Skyward Sword HD, version 1.0.0**, dumped from your own Switch as an `.xci` file (base game, no update), with your own console's keys in
  `C:\Users\<you>\.switch\prod.keys`. We can't help you get game files or keys.
- **A Windows 10 or 11 PC** (64-bit) with about **40 GB of free space** and about **20 GB of memory**. The Windows page file counts, so 16 GB of RAM works if the page file may grow.
- **For VR:** a Meta Quest 3 or 3S and a USB cable. The PC is only needed to build and copy the game. After that the headset plays on its own.
- **For the PC:** a graphics card with current drivers (Vulkan 1.3).
- **For making voices:** an NVIDIA card with at least 8.5 GB of free video memory.

## 2. Install the tools

Open **PowerShell** and run these one after another:

```powershell
winget install -e --id Git.Git
winget install -e --id Python.Python.3.13
```

**For the Quest or an Android phone**, also:

```powershell
winget install -e --id Google.AndroidStudio
wsl --install -d Ubuntu
```

Restart the PC if Windows asks for it. Start Android Studio once and let it install its standard parts. Then open **More Actions > SDK Manager**:

- **SDK Platforms:** tick Android API 36.
- **SDK Tools:** tick *Show Package Details*, then **NDK 30.0.16248370**, **CMake 3.30.4** and **Android SDK Platform-Tools**.

**For the PC version**, also:

```powershell
winget install -e --id KhronosGroup.VulkanSDK
winget install -e --id MSYS2.MSYS2
```

and download these two:

- [llvm-mingw](https://github.com/mstorsjo/llvm-mingw/releases): the newest `ucrt-x86_64` zip.
- [SDL3](https://github.com/libsdl-org/SDL/releases): `SDL3-devel-3.4.x-mingw.zip`.

**For everyone:** download [hactool](https://github.com/SciresM/hactool/releases) and unzip it, for example to `C:\hactool`.

## 3. Get this project and your game files

From here on, use **Git Bash** (in the Start menu). Go to a drive with enough room. A short path without spaces is safest:

```bash
cd /c
git clone https://github.com/BryantVanOrden/sshd-vr-coop.git
cd sshd-vr-coop
py -3.13 -m venv tools/venv
tools/venv/Scripts/python -m pip install capstone==5.0.9 unicorn==2.1.4 lz4==4.4.5
```

Unpack your dump. Put in your own paths:

```bash
HACTOOL=/c/hactool/hactool.exe bash sshd/tools/extract_sshd.sh "/c/games/skyward-sword-hd.xci"
```

When it is done there is a folder `extracted/` with `exefs/`, `romfs.bin` and `romfs/`. It stays on your PC; git ignores it.

## 4. Build and play on a Quest 3 / 3S

**Prepare the headset, once.** Turn on developer mode ([Meta's guide](https://developers.meta.com/horizon/documentation/native/android/mobile-device-setup/)), connect the USB cable, put the
headset on and allow USB debugging.

**Tell Git Bash where the tools are.** Do this again whenever you open a new window:

```bash
export ANDROID_HOME="$LOCALAPPDATA/Android/Sdk"
export JAVA_HOME="/c/Program Files/Android/Android Studio/jbr"
export PATH="$(cygpath -u "$ANDROID_HOME")/platform-tools:$PATH"
adb devices
```

The last line should show your headset's serial number and the word `device`.

**Build the libraries, once:**

```bash
bash android/deps/build_deps.sh
wsl -d Ubuntu -- sudo apt-get update
wsl -d Ubuntu -- sudo apt-get install -y build-essential curl xz-utils pkg-config
wsl -d Ubuntu -- bash android/deps/build_ffmpeg.sh
```

**Build the game.** This is the long one, because it compiles the whole game:

```bash
bash sshd/tools/build_android.sh all
```

Not enough memory? `JOBS=2 bash sshd/tools/build_android.sh all` is slower and needs less.

**Put it on the headset.** This copies about 7.5 GB. If it is interrupted, run it again and it carries on:

```bash
HEADSETS="<serial>" bash sshd/tools/install_headsets.sh
```

For two headsets: `HEADSETS="<serial 1> <serial 2>"`.

**Play.** Unplug the cable, open the headset's app library, choose *Unknown sources* and start the game. It starts in VR with settings that ran well on both headsets.
Next: [the VR moves, with pictures](vr-guide/README.md) and [everything about the headset version](../sshd/docs/quest-start.md).

*Android phone instead?* Same build: see [android-play.md](android-play.md).

## 5. Build and play on a PC

This is the version for a normal screen with a gamepad, or mouse and keyboard. It can also run the game for a headset and [stream it there](../sshd/stream/README.md).

1. Unzip llvm-mingw so that `tools/llvm-mingw/bin` exists inside the project.
2. Open the **MSYS2 UCRT64** shell from the Start menu and build the video library, once:

   ```bash
   pacman -S --needed --noconfirm make mingw-w64-ucrt-x86_64-clang mingw-w64-ucrt-x86_64-lld mingw-w64-ucrt-x86_64-nasm mingw-w64-ucrt-x86_64-pkgconf
   cd /c/sshd-vr-coop && bash tools/build_deps_windows.sh
   ```

3. Back in **Git Bash**, in the project folder:

   ```bash
   SDL_DIR="/c/SDL3-3.4.x/x86_64-w64-mingw32" bash sshd/tools/deps_windows.sh
   source sshd/tools/env.sh
   mingw32-make gen PY=tools/venv/Scripts/python.exe
   bash sshd/tools/build_windows.sh
   build/skyrecomp.exe
   ```

The build is long the first time and quick afterwards. More detail: [BUILD-windows.md](BUILD-windows.md).

## 6. Add HD textures

The texture packs are the work of their artists, so they are **not in this project**: you download them from their pages.

| Pack | Get it from | Good to know |
|---|---|---|
| Skyward Sword 4K / 1080p by Henriko Magnifico | [henrikomagnifico.com](https://www.henrikomagnifico.com/zelda-skyward-sword-4k) | repainted by hand; the easiest start |
| More 4K Textures by deconstructor | [GameBanana](https://gamebanana.com/mods/700646) | over 3,000 textures, close to the original |
| Skyward Sword HD Texture pack by arkup | [GameBanana](https://gamebanana.com/mods/700302) | builds on Henriko's work |

Unzip the pack and find the folder with the many files called `tex2d_....png`.

- **PC:** copy that folder into `mods/textures/` in the project folder and restart the game. Settings > Video > **HD Textures** switches them on and off while you play.
- **Quest:** take the **1080p** version and push it to the headset:

  ```bash
  SET=quest QSRC="<folder with the tex2d files>" SERIAL=<serial> bash sshd/tools/push_android_textures.sh com.sshdquest.quest
  ```

**The best set for a headset** is one that is cut to size: it combines the packs, keeps the game's own colours and holds the frame rate at 60. The tools for it are included; follow
[Making your own sets](texture-packs.md#making-your-own-sets-sshdtoolstexgen) and push the result with the same command, without `QSRC`.

## 7. Give everybody a voice

In the original game people grunt and sigh, but nobody speaks a line. This project can give every character a real voice. The voice files are **not in this project** because they speak the game's own text, so you make them on your PC. The
tools do the work: they read the script from your copy of the game, find out who says what, and let you choose each character's voice.

It needs an NVIDIA card. The 13,000 or so clips took about 5 to 7 hours on an RTX 4070 SUPER. You can stop and continue at any time, and play with the part that is finished: the main story comes first.

**Set up the voice model, once** (about 8 GB, in the Ubuntu window):

```bash
sudo apt-get install -y git ffmpeg python3-venv
mkdir -p ~/breeze/code && git clone https://github.com/breezeblue-ai/breeze-tts ~/breeze/code/breeze-tts-main
python3 -m venv ~/breeze/venv && source ~/breeze/venv/bin/activate
pip install -r ~/breeze/code/breeze-tts-main/requirements.txt huggingface_hub
hf download BreezeBlue/Breeze-TTS-2 --revision 3e28c5151381a722f1d8661b4118c298caa77aa4 --local-dir ~/breeze/model
```

**Make the voices:**

```bash
cd /mnt/c/sshd-vr-coop
MODEL="--model-dir $HOME/breeze/model --repo $HOME/breeze/code/breeze-tts-main"
python -P sshd/tools/voices/extract.py --romfs extracted/romfs --out work/voices       # read the script
python -P sshd/tools/voices/audition.py --backend breeze $MODEL                       # three voices to choose from for each character
python -P sshd/tools/voices/listen.py                                                 # open http://127.0.0.1:8471, listen and pick; Ctrl+C when done
python -P sshd/tools/voices/generate.py --backend breeze $MODEL                       # the long run
python -P sshd/tools/voices/pack.py --manifest work/voices/gen/breeze/manifest.tsv --out work/voices/packs/voices0.svp
```

**Install them.** On the PC, copy `work/voices/packs/voices0.svp` into a folder `voices/` in the project folder. For the headset, in Git Bash:

```bash
export MSYS_NO_PATHCONV=1
D=/sdcard/Android/data/com.sshdquest.quest/files/voices
adb shell mkdir -p $D && adb shell chmod 777 $D && adb push work/voices/packs/voices0.svp $D/
```

The voice model is for non-commercial use only, and so are the voices it makes. Don't share the packs, because they contain the game's text. All options: [voices.md](../sshd/docs/voices.md).

## 8. Play together

1. Both devices need the **same version** of this project and the **same Wi-Fi**. Any mix works: two headsets, headset and PC, PC and phone.
2. Player one picks **Host a game** (PC and phone: **Host and play**).
3. Player two picks **Join a game** and chooses the game from the list. One plays Link, the other Zelda.

If Windows asks about the firewall, allow the game on private networks. If the game doesn't show up in the list, type in the host's address. More: [co-op guide](../sshd/docs/coop-together.md).

## When something goes wrong

| What you see | Try |
|---|---|
| The build stops with "out of memory", or the PC crawls | `JOBS=2` in front of the build command, close other programs, let the page file grow |
| `adb devices` is empty, or says `unauthorized` | put the headset on and allow USB debugging; try another cable |
| The headset app says the game files are missing | run `install_headsets.sh` again; it only copies what is missing |
| No textures in the game | the `tex2d_....png` names must stay as they are; check Settings > Video > HD Textures |
| No voices | Settings > Sound > Voice acting; the file must be called `voices0.svp` |
| Your partner's game isn't in the list | same version? same Wi-Fi? type in the address instead |

Still stuck? Open an issue and say which step, which device, and the last lines you see. Look through logs for your name and network address before you post them. Known problems are in the
[roadmap](../ROADMAP.md).

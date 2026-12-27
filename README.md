# sshd-quest: Skyward Sword HD in VR, for two

An unofficial, experimental port of *The Legend of Zelda: Skyward Sword HD* that runs natively on a **Meta Quest 3 / 3S**, on **Windows and Linux PCs** and on
**Android phones**. It is a fork of [Sky Recomp](https://github.com/iWas-Coder/SkyRecomp) (static recompilation, not an emulator) and adds:

- **VR.** Standalone on the headset, or rendered by a PC and streamed to it. First person with your own hands: swing the sword and raise the shield with the controllers, aim
  the bow, slingshot, Beetle, Clawshots and bellows by pointing, climb ladders and vines, balance on ropes, turn the boss key in a small lock at your hand.
- **Co-op for two.** One plays Link, the other appears as Zelda. Shared story, enemies, bosses, chests, keys and rupees; cutscenes and talks are played together. You see each
  other's arms and head move.
- **Voices.** Every character can speak, Link and Zelda say the replies you pick and read signs aloud, a narrator announces new items. The voices are **not included**: you make
  them on your own PC from your own copy of the game.
- **And:** button names that fit your controller, HD texture packs, save sync between devices, KAT treadmill support, optional visual effects and DLSS on the PC.

> [!IMPORTANT]
> **Nothing from the game is in this repository**: no game code, files, text, sound, voices, saves or keys. You need your own legally obtained dump of Skyward Sword HD
> (**1.0.0**, without updates; VR and co-op are made for this version only). Please don't ask for game files, and don't share the libraries, packs or voices you build from yours.

> [!WARNING]
> **Experimental.** It was made and played by a very small group of people. Expect bugs, keep copies of your saves, and read the [known limits](ROADMAP.md).

## Start here

| You want to | Read |
|---|---|
| Play on a Quest 3 / 3S | [Quest guide](sshd/docs/quest-start.md), then [build for Android](docs/BUILD-android.md) |
| Play on a PC | [Build on Windows](docs/BUILD-windows.md) or [Linux](docs/BUILD-linux.md) |
| Play on an Android phone | [Phone guide](docs/android-play.md) |
| Play together | [Co-op guide](sshd/docs/coop-together.md) |
| Give the characters voices | [Voice guide](sshd/docs/voices.md) |
| Learn the VR moves | [VR controls with pictures](docs/vr-guide/README.md) |
| Use HD textures | [Texture packs](docs/texture-packs.md) |
| Stream from a PC to the headset | [Streaming](sshd/stream/README.md) |
| Walk on a KAT treadmill | [Treadmill](sshd/docs/treadmill-link.md) |
| See what works and what does not | [Roadmap and known limits](ROADMAP.md) |

There are no ready-made downloads. The game code has to be generated and compiled from your own dump, so every player builds it once: plan about 40 GB of disk space, about
20 GB of memory (RAM and page file together) and some patience.

## In short

```bash
HACTOOL=<path to hactool> bash sshd/tools/extract_sshd.sh <your dump.xci>       # your dump -> extracted/
bash sshd/tools/build_android.sh all                                           # game code + the Quest and phone apps
adb install android/app/build/outputs/apk/quest/debug/app-quest-debug.apk
SERIAL=<adb serial> bash sshd/tools/push_android.sh com.sshdquest.quest         # game code and files onto the headset
```

The guides above list what has to be installed first.

## Playing together

Both devices need the same version and the same Wi-Fi. On the start screen one player hosts (**Host a game** on the headset, **Host and play** on PC and phone), the other picks that game from the list and chooses to play as
Link or Zelda. It works between headsets, PCs and phones. There is no internet matchmaking; the host's address can be typed in for a VPN of your own.

## For developers

- `runtime/` is the port itself (`runtime/xr` VR, `runtime/coop` co-op in the game, `runtime/hle/voices.c` voices), `sshd/` holds the game-independent parts
  (co-op network, scenes, save sync, streaming, treadmill), their tests and tools. [Repository layout](docs/repository-layout.md).
- `bash sshd/tests/run_tests.sh` runs the unit tests; they need no game files.
- [sshd/docs/](sshd/docs/) explains how the pieces work, with the addresses and structures found in the game.
- [Contributing](CONTRIBUTING.md).

## Credits and licence

This project stands on [LAS Recomp](https://github.com/peiikai/LASRecomp), [Sky Recomp](https://github.com/iWas-Coder/SkyRecomp) and many others: see [CREDITS.md](CREDITS.md)
and, file by file, [sshd/PORTED.md](sshd/PORTED.md). The original README of Sky Recomp is kept in [docs/sky-recomp.md](docs/sky-recomp.md).

The code is under the [MIT License](LICENSE); parts derived from LAS Recomp stay under [LICENSE-LASRecomp](LICENSE-LASRecomp), and everything in `third_party/` keeps its own
licence.

This is an unofficial fan project, not affiliated with, endorsed by or sponsored by Nintendo, Meta or KAT VR. *The Legend of Zelda* and *Skyward Sword* are trademarks of Nintendo.

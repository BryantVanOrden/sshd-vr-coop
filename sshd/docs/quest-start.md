# Playing on a Quest 3 / 3S

*First time here? [From zero to playing](../../docs/GETTING-STARTED.md) goes through everything step by step.*

Skyward Sword HD in stereo VR on the headset itself: first person, the sword and shield in your hands, and two-player co-op.

## What you need

* A Meta Quest 3 or 3S in developer mode, with a USB cable.
* Your own copy of Skyward Sword HD, extracted ([game files](../../docs/game-files.md)). Use version 1.0.0: the VR code uses its addresses. No game data or keys are included.
* A PC with the Android SDK, NDK and Python to build the app.

## Build and install (outline)

Details of the Android toolchain: [BUILD-android.md](../../docs/BUILD-android.md). The Quest app is the `quest` flavor (package `com.sshdquest.quest`).

1. `bash sshd/tools/build_android.sh` builds the game code from your dump (`work/android-dyn/libskygame.so`) and the APKs. Read the script first: it expects certain SDK / NDK paths (`ANDROID_HOME`, `SKY_ANDROID_DEPS`).
2. `adb install -r` the APK from `android/app/build/outputs/apk/quest/`.
3. `BUILD=$PWD/work/android-dyn SERIAL=<serial> bash sshd/tools/push_android.sh com.sshdquest.quest` pushes the game code, `exefs/` and `romfs.bin` (about 7.5 GB).

No settings file is needed: the Quest build starts in stereo VR.

## First start

Start the app from the headset's app list. The start menu offers **Continue, Play alone, Host a game, Join a game, Settings, Play from a PC or phone, Quit**. Point with a controller.

* Co-op: one player picks **Host a game** (or Continue), the other **Join a game**. Both headsets must be on the same Wi-Fi. If the game is not in the list, type the host's address (like `192.168.1.20`). Networks that keep their devices apart (many hotels) do not work.
* **Play from a PC or phone**: another computer runs the game and the headset shows it ([phone-host.md](../../docs/phone-host.md)).
* In the game, hold the left **X** button for 1 second to open the settings. Its Quit tab has "Back to start menu" (it saves nothing).

## Controls

Animated guide: [docs/vr-guide](../../docs/vr-guide/README.md), also inside the VR menu. Full table: [vr-views-controls.md](vr-views-controls.md).

| Controller | Does |
|---|---|
| Swing / thrust right hand | sword swing / stab |
| Swing both | spin attack |
| Right grip at right shoulder | draw the sword |
| Left grip (not at hip); push left hand | shield; shield bash |
| Left stick / click | move / sneak on and off |
| Right stick / click | turn / map |
| Right A / B | action / back; hold B while moving to dash |
| Right trigger | use item (aim with the right hand) |
| Left trigger | lock on |
| Left X tap / hold | Fi / VR menu |
| Left Y / Menu | center the aim / pause |
| Both stick clicks, 1 s | recenter |

Talk replies are chosen by aiming your hand or with the stick. Ladders: push the stick, or squeeze a grip and pull.

## VR settings that matter

In the VR menu (changes apply at once, except where noted). A setting fixed by an environment variable is greyed.

| Setting | Quest default | Note |
|---|---|---|
| First person | on | off = third person |
| Turning / Turn speed / Snap angle | smooth / 120 deg/s / 30 deg | |
| Move by | Look | or Body |
| Vignette | 0.5 | 0 = off |
| Eye forward | 40 | raise it if you see inside his head or shoulders |
| Cutscenes | 3D | or on a flat screen |
| Sword on hand | on | needs a restart |
| HUD scale / raise / depth | 0.50 / -0.03 / 2.5 m | |
| Smooth motion (SpaceWarp) | off | [details](quest-spacewarp.md) |
| Sharpen | on | |

Only in `skyrecomp.ini`: `vr_rope_assist` (tightrope balance by your hands), `vr_climb_view` (ladders and vines in first person), `vr_climb_hands`, `vr_key_mini` (small copy of the boss-key puzzle); all on.

## HD textures (optional)

Make the Quest-sized set from a texture pack you downloaded yourself (`sshd/tools/texgen/quest_set.py`, see [texture-packs.md](../../docs/texture-packs.md)), then `SET=quest SERIAL=<serial> bash sshd/tools/push_android_textures.sh com.sshdquest.quest`. When `packs/quest` exists, HD textures turn on by themselves. The 512 px set adds about 280 MB of memory.

## What to expect

About 60 fps in Skyloft on a Quest 3, shown at 72 Hz. Busy places and walking into a new area can dip into the 50s. Several enemies at once and busy co-op scenes are not well measured.

## Known limits

* Climbing over ledges is shown in third person. Ladders, vines and tightropes are in first person.
* Swimming, crawl spaces and swinging ropes are third person. Flying the Loftwing uses a chase camera.
* Boss-key puzzle ([vr-boss-key.md](vr-boss-key.md)): solved in the game in Skyview, Earth Temple and Fire Sanctuary; solved but not walked through in the Ancient Cistern; untested in the Lanayru Mining Facility and the Sandship.
* No left-handed setting.

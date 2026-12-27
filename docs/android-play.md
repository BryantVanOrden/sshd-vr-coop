# Playing on an Android phone (flat package `com.sshdquest.flat`)

* **Start screen**: touch (tap PLAY / SETTINGS / QUIT) or a Bluetooth / USB gamepad (d-pad or left stick, A = select, B = back). PLAY starts the game; saves live in
  `<data folder>/save/` and survive restarts. Test switches (scripted runs) go in `<data folder>/sshd.env`; with `LARECOMP_NO_LAUNCHER=1` there, the start screen is skipped.
* **Controller**: any Android-supported gamepad works with no setup (SDL gamepad mapping; the game's own bindings in Settings > Controls). While one is connected the
  touch pad hides itself (Settings > Controls > auto-hide, default on on Android) and comes back when it is unplugged.
* **Touch pad** (drawn over the picture, sized in dp, so thumbs fit): left stick and d-pad at the left, right stick (sword / camera) and A B X Y at the right,
  L / ZL and R / ZR stacked in the corners (under the game's hearts), - / M / + on top (M opens the in-game menu). Anywhere else on the screen is a **floating stick**: a
  finger down in the left 38 % is a move stick centred under the thumb, in the right 55 % a sword / camera stick (a flick swings the sword; SSHD on handheld swings with the right
  stick). Double-tap a stick = stick click. A tap holds its button for at least 70 ms so quick taps are not lost between frames. Touches no longer fake mouse clicks.
  Size, opacity, haptics, layout offsets: Settings > Controls.
* **Menu**: M on the pad, or the system Back gesture / button, or Start+Select / the Guide button on a gamepad. It no longer opens the system keyboard (the menu has its own on-screen keyboard).
* **Screen fill**: Settings > Video > Aspect ratio. Android default **Unlocked**: the game's camera is widened to the screen's aspect (2.2:1 on the Red Magic), the HUD
  sits in the screen corners, no black bars; interiors the game frames at 16:9 stay centred (`runtime/hle/widescreen.c`). **Original 16:9** gives the authentic
  picture with black side bars.
* **HD textures**: see [texture-packs.md](texture-packs.md) (Android section). Default off.

## A crash at start that is not ours (Red Magic, flat package)

Android's own RenderThread can abort (`Scudo ERROR: invalid chunk state`) inside the vendor's `libgrallocutils.so` while the activity window gets its first
buffer; no frame of ours is in the stack. It has been seen twice with identical stacks, and the next start worked. Probably (not proven) a race in the
vendor's allocator with our swapchain being created at the same moment. The phone gives no logcat; the backtrace is in the drop box (keep only entries
with `Process: com.sshdquest.`):

    adb shell dumpsys dropbox --print data_app_native_crash

## Quest 3 standalone VR (flavor `com.sshdquest.quest`)

1. `bash sshd/tools/build_android.sh apk` (or the gradle `assembleQuestDebug`), install `app-quest-debug.apk`, push the game with `sshd/tools/push_android.sh` as for the phone.
2. No settings file is needed. The **quest_vr preset** turns on what measured best: multiview (60 fps per eye), no depth layer, the game camera widened to the headset's field, each eye image drawn for that eye's own asymmetric field, SMAA, and HD textures if the Quest set was pushed. Anything written in `<data>/sshd.env` wins; `LARECOMP_SSHD_PRESET=none` switches the preset off. Details: `runtime/xr/README.md`.
3. Quest HD textures (optional, +281 MB, no hitches): `SET=quest SERIAL=<ip>:5555 bash sshd/tools/push_android_textures.sh com.sshdquest.quest` ([texture-packs.md](texture-packs.md), "Quest-sized set").
4. Debug: `LARECOMP_SSHD_XR_EYEDUMP=<files>/eyedump:<present>` writes both eye images of one frame (`sshd/tools/eyecheck.py` checks the stereo pair).

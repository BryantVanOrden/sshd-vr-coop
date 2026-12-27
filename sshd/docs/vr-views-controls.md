# VR views and controls

## Views

| Situation | What you see |
|---|---|
| Walking, fighting | stereo world; first person ([first-person.md](first-person.md)) or third person, with the head turning the camera |
| Talk, shops, item-get | stereo, the text or shop panel on the HUD layer; first person stays |
| Cutscenes | stereo from the cutscene camera with head turn, a fade from black at each cut; or a flat screen (setting "Cutscenes") |
| Pause / Gear, map | flat screen over a dimmed, frozen last frame of the world |
| Title, file select, loading, videos | flat screen on black |
| Loftwing | third-person chase camera with a level horizon ([vr-polish.md](vr-polish.md)) |
| Aiming items | the head view stays and the hand aims ([vr-aim.md](vr-aim.md)); dowsing uses the game's own camera |

## Controls

Code: `runtime/xr/xr_controls.c/.h` (platform neutral; used by the headset build and the stream host). The right hand is the sword: its aim pose, angular velocity and acceleration feed the right Joy-Con. The left hand is the shield / Nunchuk.

| Touch | Skyward Sword |
|---|---|
| Swing / thrust right | sword swing in that direction / stab |
| Swing both | spin attack |
| Left grip (not at hip) | shield (L plus a left Joy-Con flick) |
| Left grip again, or push the left hand forward | shield bash; while dashing, the grip is a roll |
| Right grip at the right shoulder | draw / sheathe the sword |
| Right grip at the right hip | X held (harp, Loftwing charge) |
| Right grip elsewhere | Adventure Pouch (R) |
| Left grip at the left hip | D-pad up, held: look around / dowsing |
| Right / left trigger | ZR use item (held: item wheel) / ZL lock on |
| Right A / B | A action / B back, sheathe; hold B while moving to dash |
| Left stick / click | move / sneak on or off (the eye goes down, a slow walk; the game has no crouch of its own). A dash stands up |
| Right stick / click | turn / map |
| Left X tap / hold 1 s | Fi (D-pad down) / VR menu. On the Loftwing X acts at once (the charge) |
| Left Y | center the aim |
| Left Menu | pause / Gear |
| Both stick clicks, 1 s | recenter |

Grip zones: shoulder = behind the head and within 0.35 m of it; hip = 0.45 m or more below the head and behind it. Grips are squeezed past 0.6 and released below 0.4, like the triggers.

| Env | Meaning |
|---|---|
| `LARECOMP_SSHD_JOYDUAL` | the motion feed (setting "Sword on hand") |
| `LARECOMP_SSHD_XTAP=x` | left X tap is the game's X instead of Fi |
| `LARECOMP_SSHD_RSTICK=stick` | right click is the game's stick click instead of the map |
| `LARECOMP_SSHD_CROUCH=0` | left click is the game's own |
| `LARECOMP_SSHD_SHIELD_RAISE=1` | raising the left hand in front of the chest also raises the shield |
| `LARECOMP_SSHD_XR_TURN=snap\|smooth` (`_XR_SNAP_DEG`, `_XR_SMOOTH_DEG_S`) | comfort turn in the stream path |

Testing without a headset: `LARECOMP_SSHD_XRCTL_SCRIPT=<file>` with `LARECOMP_SSHD_XRCTL_START=<present frame>` plays synthetic poses (`swing`, `press`, `stick`, `grip`, `pose`; grammar in the .c). Unit test: `sshd/tests/test_xr_controls.c`.

The GIF guide ([docs/vr-guide](../../docs/vr-guide/README.md)) is made by `sshd/tools/make_vr_guide.py`; the in-game cards are `runtime/ui/vr_guide.mm`.

## View states (`runtime/xr/xr_view.c`)

The states come from statics in the game's `main` (offsets from main, loaded at 0x7100004000):

| Signal | Address |
|---|---|
| `dLytControlGame_c::sInstance` | `0x183ac40`; current state id at instance+`0xe8` (copy +`0x110`, transition target +`0x118`) |
| its state ids | Normal `0x164f988`, Pause `0x164fad0`, Map `0x164fbf0` (and the Set / Sync / Del steps around them) |
| `EventManager::sInstance` | `0x182ded8`; `mState` int at +`0x248` (0 none, 2 cutscene, 7 idle), `mStateFlags` +`0x24c` |
| `dScTitle_c::sInstance` | `0x2bf9a88` |
| `dLytMsgWindow_c` / `dLytSimpleWindow_c` / `dLytShop_c` | `0x183ca18` (closed state `0x1664900`) / `0x183cb28` / `0x183cb00` |
| Link, position, yaw | `0x1826ad0`, +`0x144`, s16 +`0x13e` |
| Stage | `dScGame_c::currentSpawnInfo` `0x2bf98d8` |

A video counts while a video decoder is running. A save-manager address (`0x183cae0`) is not verified, so "save = flat screen" is off (`LARECOMP_SSHD_SAVE_FLAT=1`).

* A message window is held open 45 frames after it closes, so a conversation does not flicker.
* A talk is told from a cutscene by the event name (`LARECOMP_SSHD_TALK_EVENTS`, default "Talk"). Every intro event is named "STB", so the name does not always separate them.
* A camera jump of 250 units or 40 degrees in one frame during an event fades in over 0.35 s.

| Env | Meaning |
|---|---|
| `LARECOMP_SSHD_CUTSCENE=3d\|screen` | cutscenes (setting "Cutscenes") |
| `LARECOMP_SSHD_CUT_FADE` / `_CUT_DIST` / `_CUT_DEG` | the cut fade |
| `LARECOMP_SSHD_BACKDROP` | dimming behind menu and map (0.7; 0 = black) |
| `LARECOMP_SSHD_VIEW=0` | no flat-screen mode |
| `LARECOMP_SSHD_VIEW_LOG=2` | log the signals and states (`[xr_view]`) |

A menu row whose value an environment variable decides is greyed and names the variable (`runtime/ui/env_lock.h`; change it together with the code that reads the variable).

## Eye place while hanging from the Clawshots (`xr_eyeheight.h`)

While hanging, Link's position is the hold, not his feet. Off the ground, a missing head sample is replaced by the head place the game keeps in Link (+0x6774) plus this action's measured offset from it. Without that the last offset is kept; with no sample at all a hang uses -50. Not measured in water, on ladders, on the Loftwing or in cutscenes.

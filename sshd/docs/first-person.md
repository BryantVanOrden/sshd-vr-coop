# First person

The eye is at Link's head, your controllers move his hands, and the view direction is yours: the game's third-person camera cannot pull it. On by default in the Quest build; elsewhere `LARECOMP_SSHD_FIRST_PERSON=1`. The flat game is unchanged.

Code: `runtime/xr/xr_firstperson.c/.h` (rules), `xr_body.c` (what is hidden and held), `xr_head.c` (camera hook), `xr_arms.c` (forearms), `xr_climb.h`, `xr_rope.h`.

## Settings and switches

The VR menu rows are settings in `skyrecomp.ini`; an environment variable wins over them.

| Setting / env | Default | Meaning |
|---|---|---|
| `vr_first_person` / `LARECOMP_SSHD_FIRST_PERSON` | on (Quest) | first person |
| `vr_turn` / `LARECOMP_SSHD_FP_TURN` | smooth | `snap`, `off` |
| `vr_turn_speed` / `_FP_SMOOTH_DEG_S` (alias `_FP_TURN_SPEED`) | 120 | deg/s at full stick |
| `vr_snap_deg` / `_FP_SNAP_DEG` | 30 | snap step |
| `vr_move_look` / `_FP_MOVE=look\|body` | look | what "forward" on the stick means |
| `vr_eye_fwd` / `_FP_EYE_FWD` | 40 Quest, 30 elsewhere | eye ahead of the head, game units (1 = 1 cm) |
| `vr_vignette` / `_FP_VIGNETTE` | 0.5 Quest, 0 elsewhere | edge darkening with speed and turning |
| `vr_hands` / `_FP_HANDS=hide` | shown | hands at the controllers |
| `vr_climb_view` | 1 | ladders and vines in first person |
| `vr_climb_hands` | 1 | grip and pull to climb (the stick always works) |
| `vr_rope_assist` / `_ROPE_ASSIST` | 1 | tightrope balance by the hands; 0 = the game's own |
| `_FP_TP=<list>` | `hang,swim,crawl,swingrope` | states shown in third person (also `climb`, `tightrope`, `rope`; `none`) |
| `_FP_FACE` | `follow` | `latch` = turn him only at ZL / ZR, `off`, `old` (turn in every action) |
| `_FP_NEAR` | 4 | near plane, units (0 = the game's) |
| `_FP_EYE_UP` / `_EYE_FIXED` | 0 / 0 | eye offset; fixed = 150 above his feet |
| `_FP_RUN_FWD` / `_FP_RUN_HIDE_OFF` | 15 / 0 | extra eye distance at a run; keep the legs drawn |
| `_FP_EYE_TAU_MS` / `_FP_EYE_FILTER=old` | 35 | head smoothing |
| `_FP_BLEND_S` | 0.5 | time of the switch between first and third person |
| `_FP_BODY=0`, `_FP_TORSO=show`, `_FP_FOREARMS=0` | | keep the head, keep the shirt, no forearms |

(`_FP_...` stands for `LARECOMP_SSHD_FP_...`.)

## Rules per state

Read from `dAcPy_c::mActionFlags` (+0x460) and `mCurrentAction` (+0x468).

| State | Signal | View |
|---|---|---|
| walking, fighting, lock-on, shield, crouch, roll | default | first person |
| aiming items | item action (`xr_gamecam.h`) | head view, the hand aims ([vr-aim.md](vr-aim.md)) |
| Beetle in flight | action 0x5f, Beetle flying | the eye rides the Beetle, level horizon (`LARECOMP_SSHD_BEETLE_VIEW=0` off, `=pitch`, `=cam`) |
| ladder, vines | flags 0x20000 / 0x10000 | first person |
| tightrope | flag 0x800000 | first person |
| ledge | flag 0x40 | third person |
| swimming | 0x40000 | third person (his origin is the water surface) |
| crawl space | 0x1000000 | third person (ceiling lower than the eye) |
| swinging rope | 0x400000 | third person |
| Loftwing | action 0x8A | chase camera ([vr-polish.md](vr-polish.md)) |
| Mole Mitts digging | action 0x71 | first person, eye height frozen |
| dowsing / looking (0x68, 0x56) | | the game's camera, started at the view's heading (`_FP_LOOK_VIEW=0`: the game's way) |
| talk, shop, Fi | started by a fresh A or D-pad down | first person |
| cutscenes | events | see [vr-views-controls.md](vr-views-controls.md) |
| Fatal Blow | actions 0x60-0x63 | first person; the eye glides to the landing place, no somersault |

The switch between views is a 0.5 s blend. The head hides from blend 0.35, the hands are at the controllers from 0.9; in between, held things are not drawn (`_FP_BLEND_HIDE=0`).

## How it works

* **Camera.** The `LookAtCamera` hook uses our own base heading. It starts as the game camera's and changes only by comfort turns and recenter. The headset's rotation is added on top, so culling follows the head. The horizon is level; no roll or pitch is taken from Link.
* **Eye.** It follows the face mesh's median bone in 3D, so crouching, falls and knockdowns move the view. Walking keeps a slow low-pass on height (the bob is filtered).
* **Walls.** Collision of actors and background rays keep the eye outside walls (`xr_solid.c`).
* **Movement.** The left stick is rotated before the game reads it, so that forward is the view. The game walks relative to its own pre-override camera (`LARECOMP_SSHD_FP_MOVE_REF=game`, default).
* **Near plane.** The main projection is reverse-Z with depth = 1 / distance. `xr_eye.c xr_eye_near_patch` rewrites its z row and the viewport depth range so that stored depth stays the same.
* **HUD.** A smaller, lower panel in first person.

### What is hidden

* Head, hair, hat, back parts and eyes, by mesh (vertex count and distance from Link). Never by vertex count alone: a map draw can keep a stale palette. A skinned draw is Link's when its palette's bone 0 is within 90 units of the eye.
* The torso: Link's shirt is one mesh of 3162 vertices holding torso and both sleeves, so it cannot be split by bones. Looking down you see belt, tabard, legs and boots.
* At a run (over about 230 units/s) legs, lower tunic, pouches and buckle too.
* The co-op pose capture is not affected: the rules only skip draws. The partner sees your full figure.
* A player wearing the Zelda figure keeps only her forearm sleeves.

### Hands and forearms

The hand draws (744 open / 750 gripping vertices, rigid) keep their mesh and lighting; only their model-view is replaced by one built from the grip pose (position) and aim pose (orientation; `LARECOMP_SSHD_FP_HAND_FRAME=grip`). The sleeves are re-posed from the hand to an estimated elbow (`xr_arms.c`). With no pose for 0.5 s the hands are hidden.

Each hand mesh's axes are measured from its triangles: fingers toward the surface centroid, thumb on the side of the thumb lobe; (fingers x thumb) . palm = +1 is a left hand. They map to fingers -Z, thumb +Y, palms inward. The mesh frame follows SkyRecomp-VR's `hand_k` (MIT, Copyright (c) 2026 Apolinario-coder, Copyright (c) 2026 marclemieux64 and AL56201).

Tuning and debugging: `LARECOMP_SSHD_FP_HAND_K=<rx>,<ry>,<rz>,<back cm>`, `_HAND_ROT`, `_HAND_SWAP=1`, `_HAND_TINT=1` (left red, right blue), `_HAND_DUMP=<folder>`, `LARECOMP_SSHD_FP2_LOG=<n>` (poses fresh, hands seen and placed). The gripping mesh's thumb score is weak and takes the open hand's thumb axis.

Held items: [vr-aim.md](vr-aim.md). Sword and shield: [vr-sword.md](vr-sword.md).

## Facing

Link's yaw (+0x13e) is set to the view heading while you push forward, hold ZL, attack, or shortly after an action button. Standing still, nothing is written within 45 degrees; beyond it he turns slowly (`LARECOMP_SSHD_FP_IDLE_FOLLOW=deg,seconds`, default 45,0). It waits while the game offers an A prompt (`_FP_IDLE_PROMPT=0` turns anyway).

His yaw is never written while the game leads him: flags 0x200000 (push / pull) and 0x100000 (moved to a place), actions 0x16-0x2f (walking to a place, ledges, climbing, ladders, vines), 0x36 / 0x37 (knocked back), 0x42 / 0x44 (putting down), 0x60-0x63 (Fatal Blow), 0x6a-0x6c (push / pull), and during events.

**Pushing** (rule in `xr_fp_face.h`, test `sshd/tests/test_fp_face.c`):
* Pressing A at the long side of a rolling log (actor 0x15), facing within about 63 degrees of it, turns him square to it once. Push blocks get no such turn.
* While he holds it, the stick is relative to him: forward = push. The eye sits 90 units back and 45 up (`LARECOMP_SSHD_FP_HOLD_EYE=back,up`).
* How the game does it: actions 0x6a hold, 0x6b start, 0x6c moving (table main+0x1638bd8); grab main+0xa60e24; the stick within 45 degrees of his yaw pushes (main+0xa32f10). Walking into a log without A climbs it.

**The A prompt.** `Link+0x638e` is its label (0x14 Open, 0x19 Read, 0x22 Move, 0x24 nothing; 0x24 also shows while holding a log). `AttentionManager` (pointer at main+0x1827368) +`0x198` is 1 at a chest or sign prompt, 0 otherwise (stays 0 for a log).

## Tightrope

| What | How |
|---|---|
| walk on / back | stick forward / back, whatever the head does; looking back along the rope turns "forward" round |
| balance | hold your hands like a pole: the lower hand is the side you lean to (6 degrees dead zone) |
| shake the rope ("Jostle") | shake either hand |
| drop to hang | tilt the hands hard (about 30 degrees) and hold about 2.5 s, or shake while wobbling |
| hand over hand | stick left / right, or grip and pull sideways |
| climb back up | stick up, or grip and pull down |
| let go | B |

Standing is always steady. Walking has a small sway (5.5 degrees at most, every 5 s) with a tick in the controller of the side he tips to. The eye takes 30 % of his sideways lean, the horizon stays level, and the view turns once to the rope on getting on. The game: walking is action 0x81 (`0xa3d104`), hanging 0x82 (`0xa3dfa8`), hand over hand 0x83 (`0xa3e7d8`), climbing back 0x84; tilt is his roll (+0x140), limit 0xe39. `LARECOMP_SSHD_ROPE_LOG=<n>`.

## Climbing: ladders and vines

* The eye is held out from the wall (70 units on ladders, 95 on vines, whose leaves stand out), at head height. `LARECOMP_SSHD_FP_CLIMB_DIST`.
* The view turns once to the wall (at once with snap turning); looking and turning stay free.
* His own arms stay visible on the rungs (`LARECOMP_SSHD_FP_CLIMB_ARMS=0` for the controller hands).
* Stick as pushed; or squeeze a grip and move your hand. "Leap" is a flick of the right hand, "B Let go" is B.
* `LARECOMP_SSHD_CLIMB_LOG=<n>`.
* Wall attribute `(code1 >> 8) & 0xf` of a `.plc` entry: 1 = climbable vine (word 0 also has `0x00040000`), 4 = ladder, 5 = top rung.

## Known limits

* Ledges are third person: the first-person path exists but a sideways move and pull-up were never seen working.
* The sideways leap on vines is not verified. Vine leaves fill much of the view.
* Swimming in first person would need an eye height that follows the swimming pose and a rule for the surface line.
* While a shop shows its item the game does not draw Link, so the hands are away until the talk ends.
* A press of A within 20 frames before a story trigger keeps that scene in first person.
* Arms are never drawn as a whole body (no per-vertex split of the shirt).

## Credits

SkyRecomp-VR (MIT, read only, no code copied except as noted above) used the same flag offsets and facing write, and found the Mole Mitts and water problems.

## Test aids

`LARECOMP_SSHD_XR_TOUCH_FAKE=2` with `_FAKE_HANDS=<x,y,z>` / `_FAKE_ROT=<l>,<r>[,<pitch>,<yaw>]`; `LARECOMP_SSHD_XR_HEAD_LEVEL=1[,<yaw>,<pitch>]`; `LARECOMP_SSHD_FP_GOTO=<presents>:x:y:z:viewdeg[:hisYaw]/...`; `_FP_FORCE_TP_AT=<f>:<f>`; `_FP_DRAW_LOG=<frame>`; `_FP_HIDE_LOG`, `_FP_WALL_LOG`, `_FP_SOLID_LOG`; `_FP_SHOT_LIST="<dir>|<frame>:<name>|..."`. In `<data>/xrdrive.txt`: `pull`, `shake`, `flick`, `look=<yaw>,<pitch>`, `dist=<units>`, `untilhold`.

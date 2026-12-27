# Items aimed by the hand and held in the hand

Point the right hand: a ring shows where the shot will hit. The game's own crosshair is hidden. Slingshot and Beetle aim well on a worn Quest 3.

Code: `runtime/xr/xr_aim.c/.h` (aim), `xr_body.c` `held_any` / `carried` (held things), `xr_firstperson.c` (hand ray), `xr_lock.c` + `nvn/vulkan/device.c` `lock_overlay` (ring).

## Switches

| Env (`LARECOMP_SSHD_` + ) | Default | Meaning |
|---|---|---|
| `VR_AIM` | 1 | 0: the game's aim camera and pointer |
| `VR_AIM_ACTIONS` | `45,46,56,59,5c,5e,5f,69` | hex actions the hand aims in |
| `VR_AIM_START` | 1 | 0: seeds / arrows start at the game's place |
| `VR_AIM_ACTORS` | 1 | 0: the ray ignores actors |
| `VR_AIM_RETICLE` / `_RETICLE_DEG` | 1 / 2 | the ring and its size |
| `VR_AIM_CURSOR` | hide | `show` keeps the game's crosshair too |
| `VR_AIM_GRACE` | 180 | presents the head view stays when the controller drops out (0 = none) |
| `VR_AIM_LOG` | 0 | a line every n frames; every shot is always logged |
| `FP_HELD_ANY` / `FP_HELD_LOG` | 1 / 0 | general held-item rule / its table (`=2` more) |
| `FP_ITEM_AXIS` | 1 | 0: the game's item angles |
| `FP_CARRY` | 1 | carried things follow the hands |
| `VR_THROW` / `VR_THROW_FEED` | 1 / 1 | throws start at the hand / push and toss throw too |

## How aiming works

Before each aim action's function (wrapped with `hle_override`):
1. the right controller's aim ray in the world;
2. the start point = the grip, 8 units along the ray, pulled back if a wall is between head and hand;
3. the aim point = first hit of the game's background line check (`cBgS::LineCross`) or of an actor, at most 2200 units;
4. the aim point is written to `link+0x6714` and the heading to `+0x422` (not with a lock-on target). The game turns him within its limits.

A seed or arrow is moved to the start point and its velocity turned along start to aim point. The view does not switch to the game's aim camera. Aiming never uses gyro or stick.

**Actors.** The ray stops at the shapes they are hit on: the game's target colliders (sphere, capsule, upright cylinder), filtered by the game's own test (main+0xfd425c) with what the aiming action shoots: arrow type 0x2000 groups 0x20038bb, pellet 0x80 / 0x28bb, Beetle 0x40 / 0x209b, claw 0x4000 / 0x2c7b; Gust Bellows none. Triangle shapes (shields) are left out.

**Controller drop-out.** The head view stays for the grace time; hand and item are not drawn, and a shot goes the game's way.

## The game's side (1.0.0, offsets from main; Wii names from zeldaret/ss)

| What | Where |
|---|---|
| Link's action table | `0x1638bd8`, 0x28 bytes an entry |
| aim routine | `0xa8f360` |
| aim actions | 0x46 Slingshot, 0x45 Bow, 0x59 Clawshots, 0x5f Beetle (aim and flight), 0x69 Gust Bellows, 0x68 dowsing |
| aim point | `link+0x6714` (made at `0xab8514`), copy `+0x6720` |
| look pitch / yaw | `link+0x420` / `+0x422` (s16) |
| pose angles | `link+0x1a88` pitch (negative = up), `+0x1a8a` yaw off facing; limits -0x32c8..0x2710, +-0x2aab |
| arrows and seeds | `dAcArrow_c` vtable `0x155fb60`, Move init `0x25344`; position +0x144, velocity +0x1e8, type +0x8b4 |
| crosshair | `itemCursor_00.brlyt`, drawn at `0xb24d1c`, vtable `0x16410c0` |
| equipped B item | save byte +0x53AE: 0 bombs, 1 Bow, 3 Beetle, 4 Slingshot, 5 Gust Bellows, 6 Whip, 8 Bug Net, 2 Clawshots (by elimination) (`sshd/tools/saves/set_equip.py`) |

## Held items (`held_any`)

A model of its own (rigid, or skinned with up to 64 bones) that stays at a fixed offset from one of Link's game hands is drawn at the controller hand times that offset, with the other pieces of its model memory. It is accepted after 12 steady presents with movement, or 8 while the game has something out, and dropped when the offset jumps. `LARECOMP_SSHD_FP_HAND_BLOCK_ANY=1` restores the old choice of hand block (the hands are also drawn in a depth-only pass, which must not count).

Seen in the fist: Bug Net, Bow, Slingshot, Gust Bellows, Whip grip, both Clawshots. Special cases:

* **Beetle** (768 vertices) rides Link's right forearm, not the hand; it is drawn with our forearm's transform (`FP_BEETLE_ARM=0`: with the fist).
* **Item angles** (`xr_item_axis.h`, `ITEM_AXIS` in `xr_body.c`): Gust Bellows were 57 degrees off the controller's ray, the right Clawshot 11.6, the left 15; they are turned about the grip toward the aim point. Tool: `sshd/tools/item_axis.py` with `LARECOMP_SSHD_FP_ITEM_DUMP=<folder>`.
* **Bellows fingers** stay open: the hands have no finger bones.
* **Bug Net bag:** the game hides it by scaling a bone to zero; such a bone is placed through the hand's transform.
* The skinned path has no unit test (`sshd/tests/test_held_items.c` covers rigid models and the Beetle rule).

## Carrying and throwing (bombs)

* Carrying is action 0x43 (actor at `Link+0x1b90`); 0x42 / 0x44 put down; 0x41 throw.
* The carried thing sits by the right palm (up to 45 units radius) or between both hands, upright, its top below the eye line.
* **Throw** with an overhand swing of the right hand, or push / toss at 1.5 m/s or more (`xr_throw.h`). The thing leaves from the hand, along the hand's movement (at 150 units/s or faster, up to 120 degrees off his facing), else where the hand points (60 degrees). Speed and climb stay the game's.
* The game's own rule: a swing throws only when `Link+0x6534` is over 0.7 (hand tipped up 50 degrees or more gives 0.0, so under 0.3 also throws) or under 0.3; level it rests at 0.5 and nothing happens. A push or toss gives the game the overhand gesture itself (`xr_controls.c`).
* A low hand starts the bomb low: it can hit things in front and burst near you. Bombs burst about 5.5 s after a throw.

## Measured and open

* Slingshot, headset still (Quest 3S): shots stopped 0.00 to 0.03 degrees off the hand's ray at +-15 degrees pitch and +-30 yaw.
* Clawshots (PC): the claw leaves the game's claw place and flies to the ring: 0.2 degrees off at 18 m, up to 7.2 at 1.6 m onto a high target. A shot while hanging measured 0.4 to 8 degrees.
* Not run: arrows by a person, Whip and dowsing aim, head turning while the hand stays still.
* The Beetle and Bellows heading is the hand's; their start point is still the game's hand.
* Open: the whip's cord is world-space geometry at the game's hand and can be seen; the harp stays at the game's place (the right grip then shows an empty sleeve end); pots between both hands and the low rolling throw are not seen; the Bug Net's catch area stays at the game's animated hand; the Bow's edge turning remains when the Bow aims the game's way.

## Test aids

`LARECOMP_SSHD_XR_TOUCH_FAKE_KEYS="RT:38:0.12,RB:84:0.2,LSY:42:0.5"`, `_FAKE_HANDS_CYCLE="x,y,z,pitch,yaw;...:seconds"` (both with `LARECOMP_SSHD_XR_TOUCH_FAKE=2`), `LARECOMP_SSHD_FP_SHOT_ACTION=<dir>|<action hex>|<every>|<after>`, `LARECOMP_SSHD_CARRY_PROBE=1`, `LARECOMP_SSHD_CLAW_LOG=1`.

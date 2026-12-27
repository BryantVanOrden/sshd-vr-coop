# VR sword and shield

Your right controller is the sword, your left the shield. The game reads them through the six-axis (motion control) feed (`LARECOMP_SSHD_JOYDUAL`, setting "Sword on hand").

## Moves

| Move | Gesture | Status |
|---|---|---|
| 8 swing directions | swing the right hand | works |
| Stab | thrust straight ahead | recognised well only from an arm already a bit forward; needs tuning with real hands |
| Spin (horizontal, vertical) | swing both hands together | works |
| Shield up | left grip (not at hip) | works with a shield equipped |
| Shield bash | left grip again, or push the left hand forward | works |
| Skyward Strike | hold the sword upright until charged, then swing | works |
| Fatal Blow | on a downed enemy: swing both, or stab down with the sword hand | works |

A swing also draws the sword; the right grip at the shoulder does too. A slow wind-up and a fast stroke read best: a fast wind-up can register as a swing the other way.

## Switches (`LARECOMP_SSHD_` + )

| Env | Default | Meaning |
|---|---|---|
| `LEFT_STILL` | 1 | the left Joy-Con moves only for shield flick, bash or spin; 0 = everything through |
| `BASH_PUSH` | 1 | forward push of the left hand bashes |
| `SHIELD_RAISE` | 0 | raising the left hand also raises the shield |
| `SIXAXIS_PEAK` | 1 | the game gets the largest motion since its last frame (it takes one sample a frame) |
| `SWING_FACE` | 1 | Link turns to the view while he slashes |
| `FATAL_STAB` | 1 | the one-handed Fatal Blow |
| `SKY_RAISE` | 1 | the raised-sword help for the Skyward Strike (`SKY_LOG=1` logs it) |
| `KEEP_CONTROL_OPTION` | 0 | 1 = leave the game's control option alone |
| `FP_FX` | 1 | the strike's light follows the drawn blade (`FX_LOG=1`) |

## What the game reads

* `Link+0x41e` (u16): the slash direction it detected: 0x1 down, 0x2 down-right, 0x4 right, 0x8 up-right, 0x10 up, 0x20 up-left, 0x40 left, 0x80 down-left, 0x100 stab (the blade's travel seen from behind). A swing is action 0x6d, a spin 0x30.
* The game's control option (main+0x1932358): at 1 (Button Controls, as in some saves) it ignores the six-axis feed. With `JOYDUAL` it is held at 0.
* The shield rises (action 0x49) on L or on a flick of the left Joy-Con. The bash is the left flick.

## Hits (first person)

Link's body, not the view, aims a slash, so `runtime/hle/vr_hits.c` sets his yaw (+0x13e) and steer-back yaw (+0x6aa4) to the view heading while action 0x6d runs.

A training log blocks some cut directions (mask at actor +0x57a; a guarded cut recoils, action 0x33). That is the game's own behaviour.

## Fatal Blow

* The enemy's own code sets "can be finished" (enemy +0x428 bit 0) when it is knocked down and still alive: Bokoblins (also electric and cursed), Skulltula and Keese on their backs, Guay, Lizalfos (by address only), Ghirahim 3. Stalfos and Moblin never.
* A spin attack floors a Bokoblin; a strong sword kills it outright, so it is never offered then.
* The offer needs your attention on the enemy (`Link+0x6a18`): lock on or stand close. `Link+0x454` bit 0x80000 = offered.
* The one-handed stab copies the right hand onto the left Joy-Con, and if a down slash starts first, calls the game's spin start (main+0xa6e080). While the blow is not offered, a slash stays a slash.
* The view stays in first person with a level horizon and glides to the landing place (`LARECOMP_SSHD_FP_LEAP=head` for riding his head).

## Skyward Strike

The game charges only while its blade is within 25 degrees of up and nearly still (1 degree per update), at main+0xabfe2c..0xac087c: about 1.5 s with the True Master Sword, 2.1 s with the Goddess Longsword. The blade you see is 45 degrees from the aim pose the game reads, and a real hand is never that still. So while the **seen** blade is held within 35 degrees of up (out at 45), the hand no lower than 0.35 m under your head and slow for 0.15 s, the game is given an upright, still sword. Any faster motion returns the true pose at once. Only on foot with a drawn sword that has the strike (not the Practice Sword), not with shield, item or menus. A soft tick while charging, one firm pulse when full.

The strike's particles (Link's emitters +0x2470, +0x25f0, +0x2650, +0x26b0) are moved with the drawn blade at draw time (`runtime/xr/xr_fx.c`, test `test_xr_fx.c`). The flying beam is left alone: it flies where the player looks and hits there (attack capsule `Link+0x48d0`, radius 30).

## Drawing the sword and shield

Known sword and shield draws (1056 / 630 / 42 vertices; shield 2352) are redrawn at the controller hand times their offset from Link's hand. Other swords and outfits are learned: a rigid draw that keeps a steady offset from a hand. Pieces follow only while they keep their place against the blade (scabbards stay with the body and are hidden). The log says `[fp] FAULT sword:` if a blade piece gets lost.

## Known limits

* Stabs and the feel of swings and the Skyward Strike need tuning by hand.
* The training log for stabs was not cut in testing; Skulltula finishing blows were not tried.
* One save showed a thin, unidentified needle-like blade piece.
* Fatal Blow on enemies other than Bokoblins was not tried.

## Test aids

`LARECOMP_SSHD_SWORD_PROBE=1` logs what the game decides. `LARECOMP_SSHD_HITS_LOG=<lines>` logs colliders, hits and the blow offer; `_HITS_GOTO=<frames>,<profile hex>,<id or -1>,<dist>` puts Link in front of an actor. Script lines: `swing <hand|both> <dir|thrust|shake> <ms> [fast|slow]`, `motion <hand> wx wy wz ax ay az t0 t1`, `pose`, `press`.

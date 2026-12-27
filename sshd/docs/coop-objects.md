# Objects two players move or change

Each player runs a full game. The partner is a drawn figure with no collision: nothing they do pushes or carries anything here. What crosses is **flags** (scene, enemy,
dungeon, story; `sshd_flags.c`). No object position is shared. Chests, items and "collected" marks are per player.

Scene flags are kept per block, not per stage name (stage `STIF` byte 13): Skyloft, its houses and `D000` share one; a dungeon and its boss room share one
(`sshd_stage_same_block`).

## Doors

| Door (actor profile) | Flag | Live on the partner's screen |
|---|---|---|
| bars / shutter `TstShtr` (202) | scene (two, in rotation x) | yes (seen) |
| `Door` (205) with a lock | scene, rotation x >> 8 | yes: the chains are removed (seen on two devices) |
| `Door` without a lock, house doors | none | each opens their own; the swing is shown |
| boss door `DoorBs` (204) | scene, params1 >> 6 (or story flag 5/7/9/11/13/15) | read every frame (from code) |
| stage-exit shutter (203) | scene, params1 >> 10 | read every frame (from code) |
| dungeon entrance (35), Earth Temple door (34) | scene, params1 >> 8 and >> 16; params1 & 0xff | read on each call (from code) |
| Ancient Cistern boss door (156) | scene, params1 & 0xff, read only at creation | the standing door is moved and its collision rebuilt (`sshd_door156_open`; not run) |
| Isle of the Goddess statue door | story and scene | read on each call (from code) |

Which flag each class reads: `sshd/coop/sshd_doors.h`. Not read: the Sealed Temple time-gate doors, `DmtGate`, `FShutte`, `SldDoor`, `ShtrWtr`, Silent Realm gates.
Most early doors (Academy, Sealed Temple, Skyloft) are unlocked `Door`s: nothing about them is shared.

**While your story is behind the sender's** (level players share all of the above):

| Door | What happens |
|---|---|
| bars (202) and locked doors (205) inside a stage | opens at once |
| dungeon entrance, Earth Temple door, boss doors, stage-exit shutter | stays as your own story has it, with "Your partner is further in the story: that door stays shut for you" |
| everything else (switches, walls, blocks) | waits for your step |

**Locked door.** It makes its chains as a second actor at load, so a partner's unlock would leave them on screen and the door "locked tight". `door_unlock_tick` asks
them to delete with the game's own `deleteRequest`, outside scenes. `LARECOMP_COOP_DOOR_LIVE=0` turns it off. Not shown with a real small key, or in `D301` room 1.

## A door the partner goes through

When a player goes through an ordinary door, a partner who has it loaded sees it open and close. Picture only: no events, collision, rooms or flags. The opener sends the
animation and frame about 16 times a second (event 73, `SshdDoorMsg`); the watcher plays it with the two calls the door itself makes (animation set +0x488, leaves
follow joint 0) and then restores it. Your own opening wins. Dungeon shutters are shown the same way (frame at +0x5c8). `LARECOMP_COOP_DOORSWING=0` turns it off.

## Fight rooms

Without a rule, a player walking into a fight room cleared its flag, and the clear dropped the bars in front of the partner still outside.

A shutter has a front and a back face: flags +0x7fa / +0x7fb, rooms +0x7fc / +0x7fd (params1 bits 20..25, 26..31), "has bars" +0x80c / +0x80d, mode +0x803. A face bars
the people of its own room, so the closed room is the one on the other side.

**Rule** (`sshd_door_bars_shut_out`): a partner's 1 -> 0 of a bar flag is not applied while my Link is outside the room behind the bars, if that room holds an
`ALLDIE_TAG` or is not loaded here. My own A press clears it as usual. While a partner is in that room, a state sent to them leaves those flags out. An unknown room
counts as outside. Rooms without the tag behave as before, so switch puzzles close doors in both games. `LARECOMP_COOP_BARS=0` turns it off.

An entry door that stays barred after the Skyview Stalfos fight is the original puzzle, not a fault: the Beetle opens it from the switch over its outer side.

## Other objects

| Object | In co-op |
|---|---|
| push block, log, boulder, minecart | each player moves their own; only the goal flag crosses |
| crystals, hit and timed switches | the result crosses; the switch model may not move |
| stand-on switches | one flag for both games: a partner stepping off can clear what you stand on (suspected) |
| bombable walls, ropes, vines | gone for the other on reload at the latest |
| chests | per player |
| boss key, map | dungeon flags, shared as single changes |
| pots, barrels, rocks, bombs | not shared |
| water level, sand, timeshift stones | shared: the partner's stone changes your world too |

Actors whose `create()` reads a scene flag (from code) may show a partner's change only when the room loads again: locked doors, fences, push blocks, rolling and blast
rocks, soil, crates, barrels, several switches, lifts, boats, lotus, water and lava objects.

Sharing live positions of blocks and logs is not built: writing a position under the block's own state machine would half-drive it, and each player can finish the push themselves.

## Small keys

The top rule: **nobody may ever be locked out.** The key count's bits are never shared. Each game keeps a ledger of what both did (`sshd/coop/sshd_keys.c`,
`coop_keys.txt` beside the save) and works out its own count:

    count = key sources known (chests either player opened, one-off scene flags) - key doors open in MY game

Chests are named by their chest flag, other sources by the scene flag they leave. All of it is state, so reloads, rejoins, repeated messages, both players at one door
or both taking their own copy of one key cannot count twice, and a save with too many or too few keys heals. A source missing from the ledger is still there to take in
my world, so closed doors never outnumber keys in hand plus keys still to take.

The count is written only when it has stood for 60 frames outside every scene. It is **not lowered** when the ledger file is missing and nothing came from the partner;
while a key waits for its source's flag (Sandship robot, Goron); after a key that no listed source explains (kept as `unsure`); or outside the block's own stages.

Key chest: `TBox` with angle z & 0x1ff = 1, chest flag (angle z >> 9) & 31. Key door: `TstShtr` with params1 & 0xf = 2 or 12, `Door` with params1 bit 6 (Sandship),
`ShtCS` with params1 & 0xf = 3 (Fire Sanctuary).

| Place (block) | Key sources | Key doors (scene flag) |
|---|---|---|
| Lanayru Caves / Gorge (9) | `Item` in `F302` (flag 9), the Goron's talk (107) | `F302` 14, `F303` 28 |
| Skyview (11) | two chests; second visit: a Mogma soil (15) | 7, 6, 69 |
| Ancient Cistern (12) | a chest, the Bokoblin with a key (69) | 113, 40 |
| Fire Sanctuary (15) | three chests | 85, 2, 57 |
| Lanayru Mining Facility (17) | a chest | 0 |
| Sandship (18) | a chest, the robot's event (108) | 121, 119 |
| Sky Keep (20) | a chest (`D003_6`) | 63 |

Earth Temple has no small key. Its **key pieces** are per player; their five soils in `F200` are listed in `coop/data/scene_pickups.txt`. A block not in the table is
only ever raised.

Both devices need the same build. `LARECOMP_COOP_KEYS=0` gives bit sharing back. The ledger is sent at connect, on every change and every 10 s. The exact count was seen
in Skyview on two headsets; the other blocks are covered by `test_sshd_keys` (every order of sources and doors, losses, reloads).

## Known limits

* A player who reloads or joins late gets no dungeon flags in the snapshot: map and boss key can differ until the next change (suspected).
* The gate of the eye puzzle may close again after re-entering the room (not checked).
* A "fight started" temp flag can close bars for a partner who is outside; the clear flag opens them again (suspected).
* Blocks, logs, carts and pots are where each player left them.

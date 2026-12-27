# The co-op partner as an actor in the world (1.0.0)

The partner you normally see is [pose replay](coop-pose-replay.md) wearing [Zelda's mesh](zelda-skin.md). This page keeps the facts about spawning actors, the Zelda
NPC (which still supplies Zelda's draws), and the parked experiment of a second real Link. Code: `runtime/coop/coop_avatar.c`, `partner_link.c`. Offsets are
`main+` (add `MAIN_BASE`). Actor names follow zeldaret/ss (CC0).

## Switches

`LARECOMP_COOP_AVATAR=zelda` (Zelda NPC), `fairy` / `1` (placeholder), `link2` / `zelda-link` (second Link); unset = pose replay. For the NPC: `_PROFILE`, `_PARAMS`,
`_PARAMS2`, `_YOFF`, `_FROM`, `_TEST=1|2`, `_DIAG=1`.

## 1. The live stage

`dScGame_c::currentSpawnInfo` = `main+0x2bf98d8` (stage name char[32], +0x22 room, +0x23 layer, +0x24 entrance, +0x25 night); `nextSpawnInfo` follows at +0x2c. The
save's "last place" copies and an old static that always reads "F402" are not it. `LARECOMP_COOP_STAGE_WATCH=1` finds such fields (slow).

## 2. Creating an actor

| What | Address |
|---|---|
| `fBase_c::fBase_make(profile, parent connect node, params1, group type)` | `0xf101b0` (all creation funnels here; runs the first create phases before returning) |
| `sProfileList` pointer; `m_nowLoopProc` (5 = draw) | `0x2bfe658`; `0x1688528` |
| stage `0x2bf9d90`; room parent = `[stage + 0xf0 + 8 * room]` | |
| `s_Create_Position / Rotation / Scale / Parent` | `0x2bfd8c0 / 8c8 / 8d0 / 8d8` |
| `s_Create_Subtype`, `ActorInfo *` | `0x2bfd8b8`, `0x2bfd8b0` |
| `s_Create_Params2 / RoomId / UnkFlags / ViewClipIdx` | `0x16854b8 / c4 / bc / c0` |

Profile ids are the decomp's: PLAYER 200, `NPC_ZLD` 223, ITEM 641.

**Object layout:** +0 vtable, +8 unique id, +0xc params1, +0x10 profile (u16), +0x12 lifecycle, +0x13 delete request, +0x14 create request, +0x15 group type; rotation
+0x13c (yaw +0x13e), position +0x144, scale +0x150, room +0x17c. Link: `PLAYER` `main+0x1826AD0`, vtable `0x1637D28`.

**Safety:** call from the game's main thread between draws (`SKY_AVATAR_SITE` in `tools/patches.py`, save and restore the whole CPU state). Check profile, stage and
parent before spawning; check vtable, id and lifecycle before every touch; remove with `+0x13 = 1`. A stage unload deletes the actor.

## 3. Choosing a body

Zelda's models are resident in every stage (`oarc/Zelda*.arc` in `ObjectPack.arc.LZ`), so her NPC needs no file change. A Link-model puppet actor does not exist in this
game. A second `dAcPy_c` is section 8.

## 4. Swapping Link's model files

`oarc/Alink.arc` is BRRES models plus XTX textures. An overlay `romfs/Object/NX/ObjectPack.arc.LZ` (LZ11 around U8; literals-only encoding is accepted) under `mods/`
replaces it, but for both players. Not used.

## 6. The Zelda NPC

* `params2 & 0xf` selects the variant; variant 0 has no model and crashes. The default is the standing Skyloft Zelda: params1 `0x053ffdff`, params2 `0xff5ffff1`.
  Variant 3 (gliding) is not drawn on the ground; variant 2 needs a story flag.
* She spawns in any room. Her states are Wait, Follow (walks or runs toward Link beyond 220 units) and RunUpToBurrow. Position and yaw are written every frame.
* **Talk prompt:** `doInteraction` is vtable slot **27** (`main+0xec6a24`); the prompt and arrow come from slot **57** (`main+0x50e24c`), which calls
  `AttentionManager::addTarget` (`main+0xb15e08`, manager pointer `main+0x1827368`). The puppet stubs both (`LARECOMP_COOP_PUPPET_QUIET`, default 14).
* **Story deletion:** later in the story (Skyloft after the Wing Ceremony) her `preCreate` asks virtual slot 125 whether she is gone and deletes herself. The answer is
  stubbed "no" in the class table for the length of `fBase_make` and in the puppet's copy (`QUIET` bit 8). `LARECOMP_COOP_PUPPET_TRACE=1` logs her life cycle.
* **Story events:** the quieted puppet hangs some events (the event "Oracle" never ended with it). So there is no puppet while an event runs and 30 frames after, and its
  profile id is rewritten so a profile search does not find it. While an event runs the partner shows as the recoloured Link. Which of the two measures matters is not
  known. Old behaviour: `LARECOMP_COOP_PUPPET_EVENTS=1 LARECOMP_COOP_PUPPET_HIDE=0`.

## 8. A second Link actor (parked)

`LARECOMP_COOP_AVATAR=link2` creates a real second `dAcPy_c` with `fBase_make(200, stage + 0x18, Link 1's params1, 2)`. It is not used for co-op. It is kept as a base
for a possible hit proxy.

**What assumes one player:** `PLAYER` (`0x1826AD0`, ~330 references) and `LINK2` (`0x2bf9940`, ~2,970, the pointer the game really uses). Player vtable `0x1637D28`, 209
slots: 0 create, 1 preCreate, 2 postCreate, 3 doDelete, 6 execute, 15 createHeap, 18 actorCreate, 19 actorPostCreate, 20 actorExecute, 21 in event.

**Method:** restore both pointers after creation; give P2 a vtable copy whose slots set `PLAYER = LINK2 = P2`, call the original and restore. P2 must share Link 1's Fi
reference (+0x53c8), or its first frame crashes. Matrices the player writes globally (`0x2c57924..`, `0x2c234fc..`, `0x2c23d38..`) are saved and restored so the camera
stays on Link 1.

**Traps found:** params1 is at +0xc (a wrong value left a start event running for ever: letterbox, Link 1 frozen). P2 must be spawned where there is floor, for example
behind Link 1 (`LARECOMP_P2_AHEAD=-100`); otherwise it falls and a void respawn event starts. It costs much heap: delete it when forgotten.

**Input:** pad objects (vtable `0x1686188`, pointers at `0x2bfe9e0`): held +0x28, trigger +0x2c, release +0x30, sticks +0x88..+0x94; bits in the Wii layout; P2 gets its
own copy of `pad[0x08..0x130)` around its calls. Sword swings are recognised from **globals**, not the pad object (stick words `0x192fd88..`, gesture buffers around
`0x1932000`, flags at `0x1939750..`); P2 gets its own copy of those pages (`LARECOMP_P2_GSWAP`) and replays gestures recorded from Link 1 (`LARECOMP_P2_GREC`). Running
the recogniser itself for P2 freezes the game.

**Seen:** P2 walks on its own input, swings and breaks a pot; hearts are swapped per call (`main+0x5AF0056+4`), but enemy hits on P2 were never run. Its Zelda look was
superseded by [zelda-skin.md](zelda-skin.md).

Other variables: `LARECOMP_P2_STAGE`, `_LAYER`, `_SETTLE`, `_FROM`, `_AHEAD`, `_SIDE`, `_YOFF`, `_SCRIPT`, `_REPLAY`, `_SWORD`, `_HP`, `_EXTRA`, `_ETARGET`, `_ZELDA`,
`_PARAMS`, `_NOFI`, `_PADLOG`, `_DIAG`, `_TRACE`, `_DIFF`, `_MEMWIN`, `_FNWIN`, `_EMFIX`.

## Missing sword blades (fixed)

"Only the hilt" had four causes: the Goddess swords' thin blade parts share vertex counts (168, 348) with the tunic pouches (now told apart by distance from the body);
a local Zelda had no hands to hold the sword; a sword was not "his" until carried 200 units (now known by size, `coop_carried.h`); one odd sample judged the blade to be
on his back (now needs sustained evidence). Log lines start with `FAULT`.

## Redoing this on another build

Decompress `main` with `tools/nso.py`, apply the `R_AARCH64_RELATIVE` relocations, disassemble. Anchors: the player vtable, `mov w1,#0xc8` call sites, and the one
function that loads `sProfileList[id]`, compares `m_nowLoopProc` with 5 and stores four values.

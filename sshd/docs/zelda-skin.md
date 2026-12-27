# The Zelda look

A player who appears as Zelda is drawn with the game's own Zelda model on Link's animation: on the partner's screen and on their own. It is a runtime bone retarget in
the renderer. No game file is changed and nothing game-derived is in the repository.

## Setup

Make the table once from your own game dump:

    python sshd/tools/zelda_skin/make_retarget.py --romfs extracted/romfs --out work/zelda_skin/retarget.bin

(needs numpy; reads `ObjectPack.arc.LZ`). It is found at `LARECOMP_ZELDA_SKIN_TABLE`, else `<data root>/zelda_skin/retarget.bin`, else `work/zelda_skin/`. On Android push
it to the app's `files/zelda_skin/` (through `/data/local/tmp` and `cp` if a direct push fails), folder `chmod 777`, file `666`. Regenerate it after changing the tool.
**Without the table** the partner is Link's body recoloured (pink top, blue sash, blonde hair) instead.

| Variable | Meaning |
|---|---|
| `LARECOMP_COOP_SKIN=zelda` | show the partner as Zelda regardless of their choice |
| `LARECOMP_COOP_SKIN_MESH=0` | recolour only (ignored for players by the start menu) |
| `LARECOMP_SELF_ZELDA=0/1` | force your own Zelda look off / on |
| `LARECOMP_COOP_PUPPET_ALWAYS=0`, `LARECOMP_COOP_PUPPET_QUIET` | puppet behaviour ([partner-avatar.md](partner-avatar.md)) |

## Facts about the models

Characters are in `ObjectPack.arc.LZ`: `Alink.arc` (Link) and `Zelda.arc`, `Zelda_face`, `Zelda_hair`, `Zelda_handL`, `Zelda_handR` (BRRES + XTX). Both rigs are in the same
T-pose, scale and facing: shoulder 139 / 138, hips 97.5 / 103, head 153.6 / 151.3; her arms are 8 units shorter. Each vertex has a matrix id; the vertex stage's constant
buffers 3 / 4 / 5 hold the palette (size = highest id the draw uses + 1). Link's palette entries 0..18 are his bone world matrices.

## 2. Why a runtime retarget

A rebuilt model archive would mean parsing GX display lists and would replace Link for both players. A texture swap still has Link's body. Because the rigs share a pose,
a fixed matrix per matrix id is enough: `Live_m * Rest_m^-1 * T(d)`, with `d` = Link's joint minus Zelda's. Blended matrices are the same weighted sum. (A converted
model would be needed only for hair and skirt physics.)

## 3. How it works

* `coop_avatar.c` keeps a game Zelda NPC at the partner's feet so that the game draws her. It is quieted and kept from being culled, paused or removed (actor properties
  +0x15c; its own update sets bit 28 again, so the tick clears it each frame). No puppet while an event runs.
* `zelda_skin.c` learns Link's replayed draws, takes the partner's 19 body bones, skips his body pieces (sword, shield and items stay), and gives each of her draws a
  retargeted palette (`coop_skin_build`). Unknown skinned pieces of the partner's Link (such as chain mail) are skipped too.
* Her rigid pieces (bracelet, eyeballs) have their own matrices: the bracelet takes a node's matrix only if it is that node; the eyeballs keep their place on her head,
  taken from a frame where her hair was seen.
* Her shadow pass gets matrices kept relative to her own root from the main pass (one frame late).
* The camera is `main+0x5b30e78`. Lower skirt flaps follow the thighs, so her legs do not show through.
* Changes apply only to draws of our own actor (`zskin_own.h`), never to "whatever is near the partner".

### Table lessons

Every skeleton node needs an entry, including ones with rigid vertices only (hands), or those stay in the NPC's own pose. A node's own matrix id holds its world matrix.
Her eye pieces are face polygons, not body pieces.

## 3b. Another route (not built)

With pose replay, her draws could be kept and replayed directly, or a re-skinned vertex buffer handed to `CoopPoseSkin.vbuf_*`. A per-player texture recolour (like
TrofishDotRPM/SkyRecomp's `look_texture_swap`) is not built either.

## 5. Your own Zelda

A second puppet is kept 260 units above your own Link (`LARECOMP_SELF_ZELDA_UP`) only to supply draws. Her pieces take your Link's bones; your own Link pieces are
hidden in the main pass; sword, sheath, shield and items stay. The shadow is left alone. Until her pieces are drawn you stay Link.

**First person:** her head is not drawn. `Zelda_bodyns` (without the stole, which hung in front of the forearms) shows only her arms; forearms are fixed to the
controllers' hands and her `Zelda_handLfp / Rfp` models replace Link's. Without a controller pose the arms follow the animation.

## Close-ups in story scenes

For close-ups the game swaps in other face models (654, 78, 348, 12, 2964, 234, 195, 132 vertices and a rigid 108). They are recognised by sitting on the head joint
(`coop_head.h`) rather than by number. They are not sent to the partner (too many bones); your own game's close-up face is carried to the partner's head.

## Proven

On PC pairs and PC + Red Magic: Zelda walks and runs with the partner's animation, eyes, shadow and tag ("Zelda" when the player name is just "Link" or "Zelda"), no
Talk prompt, A does nothing, also in Skyloft. On a headset: the local player as Zelda, and the figure staying in shops, talks and events.

## Known limits

* A small light patch can show on her skirt in a lunge; no hair or skirt physics.
* In close-ups on your own screen Link's face can show through hers.
* With both players as Zelda the two shadows share one relation.
* Her sleeve between shoulder and forearm in first person is a stretch of the upper sleeve, not a modelled arm.
* Her hand orientation in first person was checked with fake poses on PC; real grips may need a rotation.
* If a stage culls the puppet above your head, you fall back to Link.

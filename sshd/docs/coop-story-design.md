# Co-op story, flags and items

How the two games keep one adventure. For the player's view see [coop-together.md](coop-together.md).

Code: pure rules and wire `sshd/coop/sshd_flags.[ch]`, `sshd_story.[ch]`, `sshd_share.[ch]`, `sshd_grant_fx.[ch]`; game side `runtime/coop/coop_flags.[ch]`,
`coop_share.inc`. Tests: `sshd/tests/test_sshd_flags*.c`, `test_sshd_story.c`, `test_sshd_share.c`, `test_sshd_grant_fx.c`, `test_coop_join_save.c`.

## Switches

| Variable | Effect |
|---|---|
| `LARECOMP_COOP_FLAGS=0` / `log` / `1` | flag sharing off / log only / forced on (normally on with co-op; single player never enters the code) |
| `LARECOMP_COOP_STORY_HOLD=0` | no story steps (the old share-at-once rules, for comparison) |
| `LARECOMP_COOP_SHARE_ITEMS=0` | bought and gained things stay per player |
| `LARECOMP_COOP_BOSS_WAIT=0` | a partner's win of a per-player boss counts for me |
| `LARECOMP_COOP_DATA=<folder>` | rule tables from files |
| `LARECOMP_COOP_GIVEITEM=<hex offset>`, `LARECOMP_COOP_GIVE=actor` | other give-item paths (experiments) |
| `LARECOMP_COOP_REWARDS="<story flag>:<item>[:<count>];..."` | extra reward rules |

## The model

Skyward Sword is a long chain of story flags: doors, people, whole areas and dungeon layouts depend on them. Two separate saves would disagree within minutes. So there
is **one world**, loaded from the host's save, and each player keeps a **personal part** (items, pouch, chests, hearts, name, cutscenes seen). See
[coop-world-save.md](coop-world-save.md). Players can be anywhere: each game simulates its own surroundings. A partner who is in the same area is drawn and fights
beside you.

### The game's flag sets

The game keeps separate flag sets (zeldaret/ss `include/d/flag/`), which gives the rules:

| Set | Holds | In co-op |
|---|---|---|
| Story | story and quest progress | shared by [story steps](#story-steps); some are personal |
| Item | what a player owns | per player; some things are given to the other |
| Treasure box | opened chests | per player |
| Scene | switches, doors, moved blocks, some single pick-ups | shared, except pick-ups |
| Dungeon | keys, boss key, map, dungeon done | shared; the small-key count is worked out per game ([small keys](coop-objects.md#small-keys)) |
| Enemy | one-time enemies defeated | shared |
| Skip | cutscenes seen | per player |

## Story steps

Why: each player plays each scene alone. When story flags were shared at once, one player finished the Wing Ceremony's statue scene while the other was still before
their race. The second game then found the ceremony "done", did not start the next event, and looped: race, catch scene, statue scene, race. Replays also sent older
values back.

* **Steps.** The main story is 44 steps in order. Each ends with a **milestone**, a story flag the game sets once and keeps (Loftwing rescued #27, Wing Ceremony #39,
  Goddess Sword #3, every dungeon, trial and Imprisoned fight, Demise #490; table `STEPS` in `sshd_story.c`). A player's step is the number of milestones set, counted
  from the start with none left out. The three dragons' songs can be done in any order, so they are one step.
* Every FLAGS event carries the sender's step. A `STEP` event (68) repeats it when it changes and at connect.
* **Classes of story flags** (`sshd_story_class`):

| Class | Which | From the partner |
|---|---|---|
| milestone | the 46 flags of the step table | never applied; a game gets it by playing the scene or by a world reload ("Join") |
| chain (default: every unlisted flag) | other story flags | applied only when **my** step is past the sender's step; else held |
| side | Goddess Cubes, map places, Skyloft side quests and their "reward given" marks, Goddess Walls | at once |
| personal | respawn place (#119, #86, #218-220), night / day (#737 ...), a minigame in progress, Boss Rush, my items taken in the Bokoblin Base (#160-167), what my Scrapper carries, "I am in this room" marks, button hints and menu tab (#565-571, #846, #847 ...), one-scene marks (#43, #748, #796 ...), shop marks | never sent or accepted |

* **Held, then released.** A held flag keeps the newest value and the earliest step it was seen with. It is applied when my game passes that step, and only at a calm
  moment (no event, Link in play for a second).
* **Level players do not share chain flags live.** Two players in one step each play the scene; the other's flags arrive when the step is done. Side, scene, dungeon
  and enemy flags stay live.
* **Never backwards.** A lower story value is refused unless mine came from the partner and my game has not changed it since. Flags the story itself clears (#55, #82,
  #100, #169, #172, #175, #176, #643, #670, #680-682) are judged by step only.
* **A partner further on:** their scene, dungeon and enemy flags are not taken (that stage is in another state there). When I catch up, my game asks for their state again.
* **Cutscene trigger flags.** A stage's trigger tag starts its scene only while its scene flag is unset. Shared live, the first player would switch off the other's
  intro. 59 such placements (compiled in, `sshd_story_event_mark`) are held like chain flags.
* A build without steps sends no step: its chain flags wait for a world reload. Both players need the same build.

When one player falls behind, both get a toast, repeated every 5 minutes: who is further, and that the one behind can use "Join" or simply play on.

### Catching up: `Join <partner> here`

In the menu (Multiplayer, Session) of the player who is level or behind. It asks twice.

1. My game asks the partner's game for its current save file over the running session (`coop_world_join_request`). It works in both directions.
2. At a calm moment (or after 30 s if a scene never ends) `coop_world_join_commit` writes my save as the partner's world with my own items, pouch, chests and hearts
   over it, keeps backups (refused if a backup fails), and reboots the game in place on the file the partner saved last.
3. It is refused if the partner's last save is from before my own step. The session reconnects by itself.

The world is the partner's last **save**, and your own part is as of your last save. Save first.

**Taking a step over** (`coop_flags_take_over_request`), offered when a scene starts that the partner is already past: the save is copied to
`wiiking2.sav.before-takeover`, then the partner's held story flags, key items and passed trigger flags are applied without a reload. Refused when the partner is behind
or my boss is standing. Switches of other stages are not brought; "Join" is the complete way.

### One adventure or two

One adventure played at two speeds is often more than 4 steps apart, so distance decides only the first time.

* Two games within 4 steps when they meet are one adventure. Both keep one random number for it in `coop_adventure.txt` in the save folder.
* No common number and further apart (`SSHD_STORY_FAR`): no flags, items, grants or rupees pass in either direction. Only the step is read, so Join is offered.
* Menu, "This is our shared adventure": both must choose it; each save is copied aside first.
* "The same file" means the same slot and hero name, with a play time and step not before the first marking and a step at most 4 past the last one.
* Copying `wiiking2.sav` alone does not carry `coop_adventure.txt`.

### When sharing is silently off

The menu's **Sharing** line says which of these holds.

| When | What happens |
|---|---|
| no partner | changes are not queued; on connect each side sends story flags, key items and the stage's state |
| no Link, title / file select, unreadable stage name | nothing is watched or applied; events wait |
| first 2 frames of a stage | not watched; by frame 20 up to 4 new bits are sent as play, more count as the stage's own flags |
| a frame with many story flags or 2+ clears | taken for a load: what it set is sent if the step stayed or went one on; clears are not sent |
| a scene is running | own changes are sent, live flags applied; held flags, grants and repairs wait |
| my shared-health boss stands | the partner's story flags and that stage's flags wait |

Known: releasing more than 24 held story flags in one frame is also taken for a load (a needless resync; own changes of that frame are not sent).

## One-time things

| Thing | Rule |
|---|---|
| Chests, Goddess Chests | each player opens their own. Goddess Cubes, which raise the chests, are world |
| Heart Container pick-up | each takes their own: every `HeartCo` actor's "collected" scene flag is made per player as soon as it is seen (`heart_container_marks`) |
| Quest rewards | the quest is shared; the reward goes to both when earned (a "grant") |
| One-time shop stock (heart piece, pouch slots, wallets, Bug Net) | bought once by either, had by both, sold out for both |

## Items

* **Key items** (`sshd/coop/data/mirror_items.txt`, 48 of them: swords, Sailcloth, Harp, bows, Beetles, Clawshots, Mitts, Water Scale, Bomb Bag, Whip, Earrings, Pouch,
  songs, tablets, Triforce, the wallets): my item flag going 0 to 1 gives the partner the same once, shown as `Partner found: <item>`. Item ids are the decomp's.
* **Quest rewards** (`reward_rules.txt`): story flags that mean "reward given" (the Gratitude Crystal quests, shield, bottle, letter, medal). Each is marked "check"
  until seen in play. Rupee rewards are not listed: the wallet carries them.
* **Personal story flags** (`personal_story.txt`) and **scene pick-ups** (`scene_pickups.txt`, which lists only the Mogma soils with key pieces). Other pick-ups are
  learned: a scene flag that rises in the same frame as an item or rupee pick-up is treated as per player and logged (`learned pickup ...`).
* The tables are also compiled in (`sshd_tables_builtin.c`, generated by `sshd/tools/gen_coop_tables.py`). A file in `LARECOMP_COOP_DATA`, `coopdata/` of the app's data
  folder or `sshd/coop/data` wins; the log says which was used.

**Missed items** (`SSHD_EV_OWNED`, 69): at connect each game says which key items and quest rewards it owns. The partner takes the ones it lacks, unless the sender is
ahead in the story. Pouch items (shield, bottle, Heart Medal) need a free pouch place. Handled rewards are listed in `coop_rewards_given.txt`, so a burnt shield or a
handed-on letter never comes back. Gratitude Crystal rewards have no item flag and are not repaired.

### Bought or gained by either

Only between two games of one adventure.

**1. Levelling what is held.** Each game says what it holds (a count per kind) when it changes and every 5 s. The other adds what it lacks, one thing at a time, at a
calm moment (in play, no scene, pouch unchanged for 3 s, not in a Silent Realm). Nothing is ever lowered. It also repairs old differences and covers a player who used "Join".

| Kind | Where it is | How it is given |
|---|---|---|
| heart pieces | counter 509 (489 = count mod 4) | counters; capacity +4 when a heart completes |
| heart containers | health capacity (save +0x5302) beyond 6 hearts + pieces / 4, item flag 93 | capacity +4, flag 93 |
| pouch slots | counter 490, flag 113 | counter |
| extra wallets | counter 508, flag 199 (not the wallet items 108..111) | counter |
| bug net, big bug net | item flags 71, 140 | flag |
| bottles, medals, seed satchels, quivers, bomb bags | pouch +0x7c0, item check +0x7e0 | the game's item actor; a size up replaces the old one |
| shields 116..125 | pouch / item check; item flag = "ever had" | the same; a broken or discarded shield is not given again |

With a full pouch the thing waits until a slot is free. No slot is overwritten.

**2. Bought consumables, and a shield bought again.** A purchase is seen as rupees going down and a thing arriving within 5 s. It goes to the partner with a serial
number, kept in `coop_share.txt` until answered, so it is taken exactly once. A potion needs an empty bottle, ammunition needs the weapon; otherwise the buyer alone
keeps theirs. If both buy the same one-time thing at once, the guest gets the price back.

**3. Never twice.** The scene flag of the chest or pick-up a thing came from is noted with the count. A partner who holds that count gets the flag set too (chest open,
heart piece gone). A still-closed chest of that kind in the partner's current stage is left for them to open.

Log lines start with `[coopshare]`. Limits, not proven in play: a chest already loaded in the partner's room can still be opened; two different bottles gained while apart
count as one each; the item-check entry format is assumed to equal the pouch's.

### Rupees

One shared wallet, written through the game's `ItemflagManager`. Changes are sent as deltas. When two games of one adventure meet again, both take the **larger** total,
up to their own wallet's size, never the sum. So nobody loses rupees by reconnecting; a side that reloads an older, richer save brings that amount back for both.

### B-wheel items, sword and pouch

A partner's item is given directly (no item actor, no cutscene, no fanfare), at a moment with no event (waiting at most 30 s):

1. item flag through `ItemflagManager::setFlagOrCounterToValue`, then `commitAllFlagManagers` (`main+0xb81440`). Without the commit the HUD does not see it;
2. B-wheel items: story flag #58 (`B_WHEEL_UNLOCKED`, per player); the pouch sets #30 (shared). Without #58 the wheel is hidden;
3. swords: `updateCurrentSword` (`main+0xddd3dc`), which recomputes the byte `main+0x1671c6c` (0 practice .. 5 True Master, 6 none) that pause screen, HUD and damage
   read. The blade model follows at the next stage load, as in the game;
4. first bow / slingshot / bomb bag: arrows (item flag 498), seeds (493), bombs (499) are filled to 20 / 20 / 10.

The partner picks the new item from the wheel; nothing is auto-equipped. In house areas the wheel stays hidden, as in a solo game. The wheel is
`main+0xbbe640(slot)`, a `checkFlag` chain per slot (bow 0x5b/0x5a/0x13, beetle 0x4d/0x4c/0x4b/0x35, bombs 0x5c, net 0x8c/0x47, slingshot 0x69/0x34, clawshots 0x14,
whip 0x89, gust 0x31). There is no cache to refresh. Seen in the game: sword, pouch screen, HUD wheel, equipping and flying the Beetle.

### The game's give-item path

`dAcItem_c::giveItem(item, a, b)` is inlined at about 50 places in 1.0.0. Its body (offsets `main+`): `0x4e6050(item)` resolves the id; spawn statics are defaulted
(`0x2bfd8b0..8d8`, `0x16854b8..c4`, modes `0x158c4e8`, `0x18225fc`); then with `link = *(0x2bf9d90)`, `fBase_make(0x281 /* ITEM */, link + 0x18, 0x5bfc00 | id, 2)`
at `main+0xf101b0`. `give_item_real()` in `coop_flags.c` calls it. It works for items whose model archives are resident (rupees, arrows, fairies, key pieces, Goddess
Longsword). Key items' `Get*` archives come with the stages that hold their chests, so an actor made elsewhere never lives; hence the direct path above.

## Flags that wait for your own win

Both rules are in the flag router (`sshd_flags.c`).

**Bosses that stay per player.** While my story flag of that win is unset, what the partner's win sets is dropped:

| Boss | My win (story flag) | Held story flags | Held scene / dungeon flags |
|---|---|---|---|
| Moldarach | 812 | 812 | `B300` |
| Demise | 490 | 488, 490 | `B400` |
| the Imprisoned 1 / 2 / 3 | 131 / 132 / 133 | 131, 149 / 132 / 133, 485 | `F401`, once my fight has started (143 / 144 / 145) |
| Levias' parasite | 200 | 200 | `F023`, once started (368) |
| Ghirahim 3 | 486 | 486, 225, 489 | `F403`, once started (787) |

Nothing is stored: my own flags say whether I still have the fight, so it holds through death, reload and disconnect. Menu "Wait for my own boss fights" turns it off.
The flag numbers come from zeldaret/ss `storyflag_map.h` and the stages' layer rules; none was confirmed by beating the boss (490 is the least certain).

**Bosses with shared health.** While my copy of the boss is in the stage, the partner's story flags and that stage's scene and dungeon flags are kept, and applied when it
is gone or I leave. Kept in memory only. Other mini-bosses are not covered.

**Limit:** the join copy (`sshd_save_overlay_world`) copies the story, dungeon and scene blocks whole; neither rule applies to it.

## Where the flags are in the game (Switch 1.0.0, offsets from `main`)

`setupFlagManagers` is `main+0xe32e00..0xe33c00` (scene, chest, enemy, story, item, dungeon, skip; same order and sizes as the decomp).

| Manager | `sInstance` | Working array |
|---|---|---|
| story | `0x182e1f0` (vtable `0x1649b30`) | `0x182e1f8` (u16 x 0x80) |
| item | `0x182e168` (vtable `0x1649a30`) | `0x182e170` (u16 x 0x40) |
| scene | `0x182def8` | `0x182df00`, temp `0x182df10`, zone `0x182df18` |
| treasure box | `0x182e110` (medium confidence) | `0x182e118` |
| dungeon | `0x182e120` (medium) | `0x182e128` |
| enemy | `0x182e160` | `0x182e2f8` |
| skip | `0x182e138` | `0x182e140` |

Manager object: +0 vptr, +8 u16 count, +0x10 `FlagSpace *`, +0x18 `FlagIndex *`, +0x20 dirty, +0x30 `u16 *`, +0x38 count. `FlagIndex`: u16 count, +8 array of
{u8 word, u8 shift << 4 | bits - 1}. Vtable slots: +0x38 setFlag, +0x40 unsetFlag, +0x48 setFlagOrCounterToValue, +0x50 getCounterOrFlag (committed), +0x58
getUncommittedValue. Save file layout: story 0x8e4, item 0x9e4, dungeon 0xa64, scene 0x1a64, chest 0x2a64, enemy 0x32f4 (per file 0x53c0 + CRC; stride in memory
0x53d0). Rupees: item counter 501 (save copy `main+0x5AEB7B2`).

Story, scene, dungeon and enemy changes are found by diffing the working arrays once per frame (reads are not hooked). Wire events: `FLAGS` 64, `GRANT` 65, `WALLET`
66, `RESYNC` 67, `STEP` 68, `OWNED` 69, `ADV` 70, `PURSE` 71 (`sshd_flags.h`); `HOLD`, `MARKS`, `BUY`, `BUYACK` 74..77 (`sshd_share.h`).

## The story as data

Milestone flags are checked against real saves. Which stage sets them, the order inside a step and the dependencies are read from flag names and layer notes, not watched.

| Steps | Part | Milestones | Stages |
|---|---|---|---|
| 0-1 | start, race, Wing Ceremony | 27, 39 | F000, F020, F021 |
| 2-4 | Goddess Sword, Fi, to Faron | 3, 36, 46 | F008r, F000, F020 |
| 5-9 | Sealed Grounds to Skyview | 137, 87, 57, 83, 5 | F400-F402, F100, F101, D100 |
| 10-12 | Eldin, Earth Temple | 47, 182, 7 | F200, D200 |
| 13-17 | Lanayru, Mine, Mining Facility | 48, 190, 211, 812, 9 | F300, F300_1, D300, D301 |
| 18-21 | first Imprisoned, Farore's Courage, trial | 131, 93, 206 | F400-F402, S100 |
| 22-27 | Cistern, Sandship, their trials | 155, 11, 97, 208, 15, 98, 207 | D101, F301, D301 |
| 28-32 | Fire Sanctuary, second Imprisoned, Gate of Time | 84, 13, 132, 340, 341 | D201, F400-F402, F404 |
| 33-37 | Levias, dragons, Song of the Hero, third Imprisoned, last trial | 200, 16+170+21, 369, 133, 99, 209 | F023, F100_1, F102, F202, F301 |
| 39-43 | Stone, Sky Keep, Horde, Ghirahim, Demise | 22, 645, 134, 486, 490 | F000, D003_x, F403, B400 |

## Proven and not

* Seen in the game: the story loop and its absence with steps on (two headsets); "Join" (headset + phone); held flags released (two PC instances); chests and pick-ups
  staying per player; grants, the wallet and reward rules between two instances; wallets, heart piece, heart container and Bug Net levelled on two headsets.
* Unit tested: the step table and a replay of the looping flag sequences (`test_sshd_story`); two model games with the real router, 3000 seeds, with packet loss
  (`test_sshd_story_sim`).
* Not proven: a real shop purchase, bought potions or ammunition. Releases used written milestones, not played scenes.
* Not built: Gratitude Crystal reward repair; holding key-item grants by step (a player behind still gets them at once).
* A save edited so a milestone is missing stops the step count there.
* If a story encounter's enemies turned out to be a shared one-time flag, a reload could leave nobody able to do it; none is known.

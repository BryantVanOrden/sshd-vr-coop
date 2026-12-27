# Scenes together

Code: `sshd/coop/sshd_scenes.[ch]` (protocol, tests `sshd/tests/test_sshd_scenes.c`), `runtime/coop/coop_scenes.c` (game side). Setting "Scenes together"
(`coop_scenes`, `LARECOMP_COOP_SCENES=0|1`). With the switch off or an older partner, each plays their own scenes.

## What the players get

* One player starts a story scene or talk (the **leader**). The other's game (the **follower**) starts the same one.
* A late follower presses through their boxes, dimmed, until level.
* Text boxes advance together (either presses). The leader answers questions. A skip needs both; the leader's goes through alone after 10 s.
* No wait is endless: partner silent, paused, gone or declined gives you your own buttons again.

## Who is brought

* **From anywhere in the room:** a scene that starts by itself, and a talk whose speaker is a story character (Groose, Zelda, the headmaster, Fi, Ghirahim:
  `story_owner` in `coop_scenes.c`).
* **Small talk:** only offered ("press + to join"), within 700 units (7 m); farther off, "walk over to join".
* **Never:** your own business (chest, item get, door, push / pull, save, death, bed, shop, Fi's hints, falling back to Skyloft), or an actor's own event (named `..._c_...`,
  such as a boss or eye reaction: only that actor ends it, and switches arrive by flags anyway).
* **Only** with the same stage, room and story step, and the scene's owner actor loaded in the follower's game. A follower who is moving, flying, climbing, swimming,
  carrying, aiming or near an enemy joins when calm for half a second.

The follower is put where the leader stood (and presses A for a talk), so their own game decides to start the scene; the event name must match. If an area trigger stays
silent for 1.5 s, the event is started directly (`setEvent`). Before moving Link, the game's line check looks for ground there (none: not moved), and the fall start
(player +0x6520, +0x6670, speed) is reset so the move costs no hearts.

In a shared scene the partner stands 110 units beside you (`coop_beside`, `LARECOMP_COOP_BESIDE=<units>`, 0 = not drawn), except with the story's own Zelda in the scene.

## Rules that keep it from going wrong

* **Seen films.** Each player keeps a list of finished scenes per adventure (`coop_scenes_seen.txt`, 256 entries). A film in your list is declined silently. A talk seen
  at the same story step is only offered.
* **Rooms.** A follower joins only while in the leader's room, and only if the owner actor is not known to stand elsewhere.
* **Stuck scenes.** A followed scene that outlives the leader's and does not advance is finished with `EventManager::finishEvent` after 8 s (20 s for a film). A scene
  whose own actor is gone is finished for either side after 8 s (40 s for a film).
* **The shared enemy of a running event** is left alone until the event is over (at most 30 s).
* **Layers.** Two players in one stage can be on different layers. A second actor key (profile, room, spawn cell) finds the same person; the follow counts only if the
  event name and tool id match. The message file is not compared.
* **Cage ropes** before the Loftwing are one for both games (event 131; `LARECOMP_COOP_KNOTS=0` off).
* **A shutter track that waits for bars already closed** by the partner's flags is reported done after 60 frames at rest (`LARECOMP_COOP_SHUTTER_CUT=0` off).
* **Questions.** The leader sends the replies taken (the follower cannot aim at them in VR); the follower's game highlights the same one and A is pressed once. If the
  leader is past it, gone or silent for 1.5 s, the follower answers. A press that moves no box for 3 s also releases the buttons.
* A partner who is further in the story offers "press + to skip to your partner after this scene" ([taking a step over](coop-story-design.md#catching-up-join-partner-here)).

## Starting together

At the first frame of a shared story scene the game thread stands still until the partner is there (at most 1.2 s for the leader, 1.5 s for the follower;
`LARECOMP_COOP_GATE=0` off). An optional pace brake (`LARECOMP_COOP_PACE=1`, off) slows the game that runs ahead, at the cost of picture against music. Both are unit
tested only. A scene cannot be seeked: a late follower sees it from the start.

## Stall report

An event or text box unchanged for 45 s although A or B was pressed five times writes a block to the log and `stall_reports/stall.txt` in the app's data folder.
Nothing is sent anywhere.

## Messages and the game

Events 128 HELLO, 129 BEGIN, 130 STATE (boxes reached, waiting, replies: state is repeated, so a lost message changes nothing), 131 KNOTS, 132 SYNC (start gate).
A newer side tells the player to update both if the other's message revision is old.

Switch 1.0.0 (names from zeldaret/ss `event_manager.h`): `EventManager::sInstance` main+0x182ded8; `setEvent` main+0xb702f0; `isInEvent` / `finishEvent`
main+0xb70a98 / 0xb70b84; requested / current event at manager +0x50 / +0xe0; owner actor +0xb0, state +0x248, flags +0x24c. A scene is identified by stage, event
name, tool data id and owner actor.

## Measured and tested

Two PC instances: the follower's scene starts 1.4-1.6 s after the leader's; presses arrive within about 55 ms. On devices (Quest 3 host, phone or Red Magic guest):
two area scenes of 2 to 10 boxes stayed in step. Questions were run with a headset and a PC, both ways and with lost answers. Test switches:
`LARECOMP_SCENES_PROBE=1`, `LARECOMP_SCENES_AUTO=1`, `LARECOMP_SCENES_DROP_ANSWERS=1`, `LARECOMP_COOP_SCENES_ROOMS=0`, `LARECOMP_COOP_SCENES_STUCK_MS=<ms>`.

## Known limits

* A talk both are in that costs or gives rupees may count twice. Shops are never shared talks.
* A partner who only stands near a talk does not hear it.
* A talk whose speaker has no room of its own and is not where the leader stood (Fi, the sword spirit) is not joined.
* A film that reloads the stage into another layer does not bring the partner.
* A freeze once seen at the Loftwing cage was not reproduced.
* Not checked on devices: partner busy in a fight or carrying, a skip, a headset taken off mid-scene.

# Co-op world transfer and personal records (whose things are whose)

One world, loaded from the host's save. Every player keeps their own personal part, filed under their player **name**. Code: `sshd/coop/sshd_world_xfer.[ch]` (record
format, store, chunked transfer), `sshd_world_net.[ch]` (endpoint), `coop_join_save.[ch]`, `runtime/coop/coop_world.c`.

## What is what

| | World | Personal record |
|---|---|---|
| Content | story, dungeon, scene and enemy flag regions | the byte ranges below, plus `skip.dat` |
| Who has it | the host; a guest gets a copy at join, then live flag events | the player's own device and the host's store |

Record ranges, per used game file (decomp `SaveFile` layout, relative to the slot):

| Offset | Size | Content |
|---|---|---|
| 0x07c0 | 0x110 | Adventure Pouch and item check |
| 0x08d4 | 0x10 | file name (UTF-16) |
| 0x09e4 | 0x80 | item flags |
| 0x2a64 | 0x500 | chest flags |
| 0x52f4 | 0x0c | potion timers |
| 0x5302 | 0x06 | hearts |
| 0x53ae | 0x05 | equipped B item, pouch, shield and dowsing slots |

`skip.dat` (160 bytes) holds the cutscenes seen. Position, stage and play time are not in the record: a guest arrives where the host's file says.

Format: `"SSRC"`, version 1, name[24], role, slot mask, range table, bytes, skip.dat, CRC-32. A record that touches a world region, leaves the slot, or has another
version or a bad CRC is refused whole. A real autosave record is about 1.8 KB; a whole host save packs from 122,400 to about 2,200 bytes.

Not in the record: personal story flags and per-player scene pick-ups (they follow the live rules while playing), and rupees.

## The flows

**A guest fetches before the game starts** (`coop_world_fetch_start`). It asks the host (`REQ(name)`). The host answers with its current save and the stored record
for that name. The guest writes `save_0/wiiking2.sav` as the host's world with a personal part laid over it: the host's stored record, or this folder's previous save if
newer, or else nothing (the host's file as it is). The old file is kept as `wiiking2.sav.before-fetch`. The game then boots with `LARECOMP_SAVE_DIR`, `LARECOMP_COOP=join:...`,
`LARECOMP_COOP_ROLE`, `LARECOMP_COOP_NAME` and `LARECOMP_COOP_FETCHED=1`.

**While playing.** The guest uploads its record (built from its file on disk, so the last **saved** state) after connecting, after each write of `wiiking2.sav`, when
the host says it saved, and every 30 s if changed. The host stores it as `<save dir>/coop_players/<name>.rec` (names are case-insensitive; an older record is refused).
When either game saves, the other is told. The other game is **not** made to save: the game's save path is not safe to call from outside.

**`Join <partner> here`** uses the same exchange over the running session, in either direction ([catching up](coop-story-design.md#catching-up-join-partner-here)).

**Without the menus.** `LARECOMP_COOP_WORLD=<host's wiiking2.sav>` on a guest lays the host's world over the guest's files at start and keeps `<file>.before-join`
([coop-cross-machine.md](coop-cross-machine.md)).

## Playing alone for a while

The adventure lives on both devices. In each player's save folder:

* `coop_shared/world.sav` (+ `world.sav.1`, `info.txt`): the partner's last save, fetched on connect and after their saves (at most every 30 s), only within one
  adventure. It is a copy on the side; the game being played is not changed.
* `coop_shared/items.txt`: the shared items the partner owns, with their story step.

Playing alone:

* Shared items that your story is past and your save never got are given (`[coopflags] playing alone`).
* Play alone / Continue: if the kept world is further than your own game, it asks "Go on from our game" or "Go on from my own save". The first backs all saves up, then
  lays your own things over the kept world.
* A game played on alone stays the shared adventure: at the next session "Join" takes whichever is further.
* Separate games are separate saves ("New game").

A save that was already missing items needs one connection first. Automatic backups (`sshd/stream/saves_backup.c`) cover every save folder.

## Wire and tests

Event types 96..111: `REQ` 96, `HEAD` 97, `DATA` 98, `ACK` 99, `SAVED` 100. A blob is run-length packed, sent in 88-byte chunks with a CRC-32. The receiver acks a
bitmap, the sender resends after 300 ms with 32 chunks in flight, and an interrupted blob resumes. Unrequested blobs are ignored.

Tests: `test_sshd_world_xfer` (loss, duplicates, resume, hostile input), `test_sshd_world_net`, `test_sshd_world_coopnet`, `test_save_safety`.

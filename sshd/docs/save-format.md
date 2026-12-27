# SSHD save format (wiiking2.sav, skip.dat, screenshots)

Sources, cited as [DECOMP], [DOWNGRADE], [DIFF]:

* [DECOMP] zeldaret/ss (Wii Skyward Sword decomp, CC0), `include/toBeSorted/save_file.h`, `file_manager.h`, `src/toBeSorted/file_manager.cpp`. This is the WII layout; SSHD is a port of the same code, so the per-file structure matches, the container does not.
* [DOWNGRADE] github.com/robert-neagu/sshd-save-downgrade (MIT, (c) 2026 Robert Neagu; read at commit e60472e, README "Save format" + `sshd_save_downgrade.py` / `_gui.py`). It documents the container and the checksum. Credit: "Save conversion based on sshd-save-downgrade by Robert Neagu". We re-implemented the reader in C; no code copied.
* [DIFF] our own checks on real saves of the game (new-game runs among them). No save is committed.

## Where the files live

The runtime's save service maps the game's save-data TYPE to a folder `save_<type>` (`runtime/services/fs.c` ~line 660). The game's one save data lives in `save_0/`: `wiiking2.sav`, `skip.dat`, `<k>.screenshot`. **The `N` in `save_N` is the save-data type, NOT a game file slot.** The game's files 1..3 are inside `wiiking2.sav`.

## wiiking2.sav (0x1DE20 = 122,400 bytes, little endian)  [DOWNGRADE, confirmed by DIFF]

| Offset | Size | Contents |
|---|---|---|
| 0x00000 | 0x20 | header: "PROJ" magic; u32 version at 0x1C (43 = v1.0.0, 44 = v1.0.1); bytes 4..0x1B were zero in all real saves (the Wii header had a region code here [DECOMP file_manager.h:24]) |
| 0x00020 | 4 x 0x53C0 | game files: index 0, 1, 2 = file 1, 2, 3; **index 3 = the autosave** (the downgrade tool calls it "autosave"; in all real new-game saves ONLY index 3 is used [DIFF]) |
| 0x14F20 | 0x8A90 | other data, not covered by any slot checksum. Contents unknown (GUESS: global / profile data); one byte at 0x1D8B4 changes at the first save [DIFF] |
| 0x1D9B0 | 4 x 0x118 | slot records, one per slot: +0x00 random UUID, +0x10 u16 (counter?, always 0 in real saves [DIFF]), +0x54 copy of the UUID, +0x64 (v44 only) a 9-byte table |
| 0x1DE10 | 0x10 | zero padding |

### One game file (0x53C0 bytes, same struct as the Wii `SaveFile`)  [DECOMP save_file.h]

| +off | Field |
|---|---|
| 0x0000 | `s64 playTime` (save_file.h:12). Unit in SSHD: 19.2 MHz ticks [DOWNGRADE]. Real new-game autosaves show 12.8e9 to 13.0e9 ticks = 670-680 s, the length of the start script [DIFF] |
| 0x0008 | `s64 savedTime` (save_file.h:13). In SSHD: Unix seconds [DIFF: it matches the file's own modification time] |
| 0x0010 | Link position, 3 x f32 |
| 0x08D4 | player name, 8 x UTF-16 (decomp only, not checked in SSHD) |
| 0x53AD | `bool new_file` (save_file.h:71): 1 = empty file, cleared by saving. Our "used" test. All real saves: 1 for indices 0-2, 0 for index 3 [DIFF] |
| 0x53BC | `u32 checksum` |

### Checksum  [DOWNGRADE; verified by DIFF on all 4 slots of 12 real saves, 100 percent]

Per slot, standard CRC-32 (zlib / IEEE: poly 0xEDB88320, init and final xor 0xFFFFFFFF) over a 0x770C byte message:
`slot data (0x53BC bytes) + 0x2238 zero bytes + the slot's 0x118 record`. The 0x2238 gap is a guess at reserved memory ([DOWNGRADE]'s guess). The record (with its UUID) is inside the checksum, so a game file can only be moved between saves together with its record. The decomp's own scheme (`calcFileCRC` over `sizeof(SaveFile) - 4`, file_manager.cpp:340) is the Wii one; SSHD changed it. There is no whole-file checksum: header, "other data" and padding are not covered.

Play time, save time, "used" and checksum are what `sshd/stream/sshd_save.[ch]` reads. Which slot the game auto-selects at load: not verified (GUESS: index 3 holds the most recent autosave, files 0-2 are manual saves).

## "Save counter"

The only counter-like field is the u16 at record +0x10 [DOWNGRADE: "appears to be a counter"]. It was 0 in every real save, so the merge uses it only as the last tie-break, after play time and save time.

## skip.dat (160 bytes)

Wii: `SkipData` = u16 flags[16] + u32 CRC, 3 entries [DECOMP file_manager.h:16 and :28]; they are the "skip this cutscene" flags (`getSkipFlags`, `setSkipFlagsChecked`). SSHD's file is 160 bytes (GUESS: 4 entries x 40 bytes, one per game file incl. autosave, or a different layout); every real file is all zero, including where a CRC would sit, so the internal layout is NOT verified. The downgrade tool just copies it. Merge decision (documented, not byte-merged): it follows the side that wins the merge (see below).

## N.screenshot

`<k>.screenshot`, k = game file index 0..3, only for used files; raw RGBA, 256 x 144 x 4 = 147,456 bytes [DOWNGRADE gui: SHOT_W/SHOT_H, `load_shot(f"{k}.screenshot")`; DIFF: size matches, autosave = `3.screenshot`]. It is the thumbnail of the file with the same index.

## Merge rule used by sshd/stream/save_sync.c

Per game file (index 0..3) inside each `wiiking2.sav`: unusable (bad CRC) loses to usable; a file only one side has is taken (never lost); identical = same; else higher play time, then later savedTime, then higher counter; still equal = local kept. The merged file is the LOCAL file with the winning files (data + record) copied in and only those CRCs recomputed; header and "other data" stay local. Header versions that differ (43 vs 44) are never mixed. `<k>.screenshot` follows file k; `skip.dat` is taken only if the local one is missing or all zero, or if the incoming side won at least one file and lost none (and it is non-zero and different). Everything replaced is copied to the backup folder first; nothing is deleted.

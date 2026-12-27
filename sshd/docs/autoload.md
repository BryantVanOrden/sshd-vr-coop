# LARECOMP_AUTOLOAD: load a save straight into the world (test hook)

For scripted runs. With `LARECOMP_AUTOLOAD=<slot>` the game goes from boot through the title and the Quest Logs
screens by itself and starts the chosen quest log: no menu input, no frame numbers to tune. Same on Windows and
Android (flat phone app, Quest). Unset, nothing changes: no hook is registered. Code: `runtime/hle/autoload.c`.

## Use

| env | meaning |
|---|---|
| `LARECOMP_AUTOLOAD=<slot>` | the game file inside `wiiking2.sav` to load: `0`, `1`, `2` = File 1, 2, 3; `3` or `auto` = the autosave |
| `LARECOMP_SAVE_DIR=<folder>` | the folder that holds `save_0` (use a COPY of a save: the game writes into it) |
| `LARECOMP_AUTOLOAD_T0=1` | optional: `LARECOMP_INPUT` / `LARECOMP_INPUT_FILE` frames count from the frame Link is in the loaded stage (0 = that frame); before it the script is silent. One input script then fits every save, the PC and the phone |
| `LARECOMP_AUTOLOAD_TRIAL=1` | optional: the load is a Silent Realm trial (the spawn request's trial flag; a save cannot carry it). Use with `LARECOMP_AUTOLOAD_LAYER=2` on a save whose stage is `S100` / `S200` / `S300` / `S000`: Fi's opening talk plays and the trial starts (measured in the Faron Silent Realm) |
| `LARECOMP_AUTOLOAD_LAYER=<n>` | optional: load this layer of the stage (the spawn request's layer) |
| `LARECOMP_NO_LAUNCHER=1` | as in every scripted run |

**Which slot.** An autosave-only save (every new-game save) needs `3`. A save with only File 1 and File 2 takes `0` or `1`. The Quest Logs screen draws the
autosave on top, but the game's own index is the file index above (measured: slot 3 of an autosave-only save loads with `3`, and `0` on it reports an
empty log).

PC: set the variables and start `build/skyrecomp.exe`, for example

    LARECOMP_NO_LAUNCHER=1 LARECOMP_AUTOLOAD=0 LARECOMP_AUTOLOAD_T0=1 LARECOMP_SAVE_DIR=<copy of a save> LARECOMP_INPUT_FILE=<script> build/skyrecomp.exe

Android: push a copy of the save and put the same lines into `<app files>/sshd.env`.

To move a save to another place: `python -I sshd/tools/saves/set_where.py <save folder> <out folder> <stage> [room] [entrance] [layer]` copies it and changes
where its used files load (`-` keeps a value).

## Log lines (grep `autoload`)

```
[autoload] on: save slot 0 (file) will be loaded from the title screen
[autoload] title screen: pressing A (slot 0)
[autoload] file select: cursor -1, picking slot 0
[autoload] slot 0 picked (FileMgr selected file 0, stage D100)
[autoload] Start accepted: the game is loading the quest log
[autoload] in the world: stage D100 room 0 layer 1 at frame 514        <- Link exists in the loaded stage; T0
[autoload] stage change: F000 room 0 layer 2 at frame 900 (+386)       <- the next (up to 8) stage changes
[autoload] FAILED: slot 0 is empty (New Adventure) or unusable; ...     <- wrong slot: nothing is loaded, the menu stays
```

"in the world" comes about 9 s after the first frame on a Red Magic 10 Pro phone (frame about 515-530). A run that has "Start accepted" but no "in the world"
crashed or hung while the game loaded the stage: that is the stage or the save, not the menu.

## How it works

The game's own code does everything; the hook answers two questions for it. Three state functions of the title scene
ask the pad object "was A pressed?" (virtual trigger test, vtable `main+0x1686138` slot 6 = `0xed5378`, A = `0x800`)
and read the row under the cursor from the file-select layout (`dLytFileSelectMain_c` at manager `+0x638`, s32 at
`+0x5dd8`). They are called through state-id tables, so `hle_override` can wrap them; while one runs, the trigger test
says yes for A and the cursor field holds the slot (file list) or 7 (the Start button of the quest log screen).

| function (main+, 1.0.0) | what the hook does |
|---|---|
| `dTitleMgr_c::executeState_Title` `0xecc918`, `..._OpeningDemo` `0xecc5ac` | A: the game goes CheckSave -> FileSelect by itself |
| `dLytFileSelectMgr_c::executeState_FileSelect` `0xc14b30` | after 20 calls at step 0 (`+0x29e8`): cursor = slot, A. The game sets `FileMgr` selected file (`*0x2bf9cc0 + 0xccf0`), copies the slot into the live file (`+0x10`) and asks for state ContentIn; an empty slot moves the step on instead (new game set-up): reported as FAILED |
| `dLytFileSelectMgr_c::executeState_ContentSelect` `0xc15198` | after 20 calls at step 0: cursor = 7, A. The game sets `+0x29f0` = 1, step 1 -> 2 = its start-the-game code (flags committed, entrance from the file) |

After Start the hook only watches `dScGame_c::currentSpawnInfo` (`main+0x2bf98d8`) for the log lines. Found by
disassembly from the state names in `.rodata` (`dLytFileSelectMgr_c::StateID_*`); the Wii decomp has no file-select code.
The overrides are registered in `boot()` (after the guest window is placed, before game code runs), which is what makes
the addresses right on Android.

## Saves moved to another stage: two rules

Breaking either one crashes the game or drops Link. `set_where.py` enforces them, and `set_where.py --check <folders>` tests saves against the game's own
stage data.

1. **The room must exist in the stage.** Rooms are `rarc/<stage>_rNN.arc` inside `romfs/Stage/<stage>/NX/<stage>_stg_l0.arc.LZ`. `B200` (Scaldera) has rooms 4
   and 10 only. A save with room 0 there made `dRoom_c`'s create (`main+0xde9480`) get a null `g3d/room.brres` for `B200_r00` and crash binding it to
   `g3d/stage.brres` (`nw4r::g3d::ResFile::Bind`, `main+0xff89dc` -> dictionary lookup `0xff83c4`, read of 0x20). The Wii build read low memory there and went
   on; the Switch build has nothing mapped at 0. It cannot happen in normal play: the boss door gives room 10.
2. **Set the "start at the entrance" flag** (file `+0x53A9` = 1, as in the game's own autosaves; entrance at `+0x53A8`, which must be one of the room's `PLY`
   entries in `dat/room.bzs`). With 0 (statue saves) Link starts at the SAVED POSITION (`+0x10`), which belongs to the old stage: in `B200` he fell for ever,
   in `F020` he was carried back to Skyloft (`F000`) 98 frames after the load.

Other notes: `B100` is the Ghirahim 1 room and `B100_1` is Skyview Spring. `S100` loads as a plain stage (normal HUD) unless
`LARECOMP_AUTOLOAD_TRIAL=1` and `LARECOMP_AUTOLOAD_LAYER=2` are set: a save does not carry the trial state.

## Tested

On a Red Magic phone (flat APK) saves reached "in the world" in: D100, S100, F100, F020, F000, F004r / F002r, B100_1, B100, D200, B200 room 10, F300, D101,
F010r, F403, D301, F200, F402.

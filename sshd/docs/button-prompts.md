# Button prompts: text, pictures and voices follow the controls in use

Wherever the game tells the player to press or move something, the port makes it fit the controls in use (Quest Touch in VR, a regular pad, a Steam
Controller, keyboard and mouse): text, button pictures and spoken lines. No game text is in this file.

## Settings and files

| what | how |
|---|---|
| Setting "Button icons" | a fixed choice (Nintendo, Xbox, PlayStation, keyboard, Quest Touch, Steam Controller) wins; Auto follows the device used last |
| on-screen texts | need `voices/prompts_en.dat` (or `LARECOMP_SSHD_PROMPT_TEXT`), made from your own game files with `sshd/tools/prompts/make_text.py` |
| spoken lines | made with the voice tools, see [voices.md](voices.md) |
| `LARECOMP_PROMPTS` | test override of the scheme |

Tests: `sshd/tests/test_prompts.c` (pictures), `test_prompt_text.c` and `test_make_text.py` (texts), `voices_test.c`, `sshd/tools/voices/test_generate.py`
(voices). None of it has been watched in the running game or a headset (see "To check in the game").

## Where the game names a control

| Place | How it names it | How many |
|---|---|---|
| Tutorial captions `005-Tutorial CPT_*` | picture tags and words | 144 pages with a picture; 60 messages have a second `...B` version |
| Controls panel `010-ControllPanel TUT_J_M00-11` / `TUT_B_M00-11` | tag (2,5), "shake" / "swing" / "press" in words | 24 |
| Spoken lines (Fi, people) | tag (2,4) | 161 pages, of which 144 name a real control (17 only an arrow or a map mark); no `B` versions |
| Item descriptions, signs, objects, system messages | tag (2,4) | 14, 8, 2, 2 pages |
| HUD | layout textures `tr_aBtn_` ... `tr_crossBtnBasic*`, `th_zBtn_`, `th_nunchakuBtn_` | pictures only |
| Basic Controls screen `Layout/MenuHelp.arc controlGuide` | its own `msbt` with tag (2,4) | about 25 labels |
| Options screen `Layout/MenuOptions.arc` | words ("control stick", "motion", "button") | 3 descriptions |
| Gesture animations `Layout/DoButton.arc controllerTutorial_00` (`th_remoCon_*`, `th_nunchaku_*`), Joy-Con pictures in `MenuHelp.arc` (`joycon*_00/01`) | pictures of controllers moving | textures, no text |

Outside the `B` pairs only two messages say "Joy-Con": `SYS_GYRO_00` and `Harp_15`. 41 tutorial captions say it in their motion version. Lines that say
"swing your sword", "thrust" and so on are about Link's sword and stay true with every control.

### What a picture tag means

Tag (2,4) has one argument byte (then `cd`). The game turns it into a glyph of `Font/picture_00.brfnt` through a 58-character table in `main` (at
`0x139fa58` of the unpacked image; the Wii table of zeldaret/ss continued). Checked by drawing every entry: the argument is the Switch input below.

| Arg (hex) | Switch input | Uses | | Arg (hex) | Switch input | Uses |
|---|---|---|---|---|---|---|
| 00, 1b | A | 50 | | 10, 22 | D-pad up | 22 |
| 01, 1c | B | 24 | | 11, 23 | D-pad down | 26 |
| 02, 1f | Minus | 27 | | 13, 25 | D-pad right | 14 |
| 03, 20 | Plus | 2 | | 26 | L | 2 |
| 07, 27 | ZL | 42 | | 28 | R | 11 |
| 1d | Y | 12 | | 29 | ZR | 55 |
| 1e | X | 13 | | 2f | left stick pressed | 8 |
| 08-0e, 2a-2e, 30, 31 | left stick (still or tilted) | 30 | | 37 | right stick pressed | 4 |
| 32-36, 38, 39 | right stick | 22 | | 14-19, 1a | arrows, pointer, map marks: not controls | |

Tag (2,5) is used by the controls panel only (19 values, 00-12). What each stands for is read from the sentences around it, the pictures behind it were not
looked at: 00 A, 01 B, 02 ZL, 03 left stick pressed, 04 left stick, 05 shake left Joy-Con, 06 swing right Joy-Con, 07/08 move / tilt right Joy-Con, 09 thrust,
0a right stick pressed, 0b shake, 0c/0d/11 right stick flicks, 0e X, 0f L, 10 right stick, 12 swing both.

## How the game picks its text (read from the code, not watched)

At `main+0xc3c6f8` (captions) and `main+0xbe071c` (controls panel):

    buttons = byte[main+0x193235c] == 6 ? (u32[main+0x1932358] == 1) : byte[main+0x193235c] is 8 or 9

Captions: with `buttons`, the label `CPT_<what>_<nn>[_2]B` is tried first, else (and when there is none) the plain one. Controls panel: `TUT_B_M%02d` or `TUT_J_M%02d`.
`0x193235c` is the controller style (6 seen with our two-Joy-Con feed, `vr-sword.md`), `0x1932358` the game's "Control Mode" option.

So: **in VR the game shows its motion texts** (we hold the option at 0, `sword_probe.c`); **with a pad or keyboard it shows its own button texts**, which
are already worded for sticks and buttons. 8 and 9 for one-piece pads are not seen in a run.

## The controls, scheme by scheme

`touch` is what `runtime/xr/xr_controls.c` does (the names of two grips in `vr-views-controls.md` do not fit the game's texts). Keyboard
shows the bound key; the table has the defaults (`bindings.c`). Pads: by position unless rebound, and then the bound button is named.

"Word" is what stands on screen and is spoken, as "the ... ".

| Switch input | touch (VR): picture / word | nintendo | xbox | playstation | steam | keyboard |
|---|---|---|---|---|---|---|
| A | A / A button | A | B | Circle | B | K |
| B | B / B button | B | A | Cross | A | J |
| X | right grip "HIP" / right grip at your hip (on the Loftwing: X / left X button) | X | Y | Triangle | Y | L |
| Y | Y / Y button | Y | X | Square | X | I |
| L | left grip / left grip | L | LB | L1 | L1 | Q |
| R | right grip / right grip | R | RB | R1 | R1 | E |
| ZL | left trigger / left trigger | ZL | LT | L2 | L2 | 1 |
| ZR | right trigger / right trigger | ZR | RT | R2 | R2 | 3 |
| Plus | menu / menu button | + | Menu | Options | Menu | Enter |
| Minus | right stick pressed / right stick click | - | View | Create | View | Backspace |
| left stick pressed | left stick / left stick click | L stick | LS | L3 | L3 | F |
| right stick pressed | no control (the thrust is the hand's) | R stick | RS | R3 | R3 | numpad 0 |
| D-pad up | left grip "HIP" / left grip at your hip | Up | Up | Up | Up | Up arrow |
| D-pad down | X / left X button | Down | Down | Down | Down | Down arrow |
| D-pad left, right | no control: the game's picture stays | Left, Right | same | same | same | arrows |
| left stick / right stick | stick L / stick R; left stick / right stick | same | same | same | same | W A S D / numpad |

### Motions (only the motion texts, so only VR)

| Game says | touch word | From |
|---|---|---|
| swing the right Joy-Con | swing your right hand | the sword follows the hand |
| jab, thrust it forward | thrust your right hand forward | motion feed |
| flick both | swing both hands together | spin attack |
| flick or shake the left Joy-Con: shield | squeeze the left grip | the grip sends the shield flick |
| shake it again: bash | squeeze the left grip again (or push the left hand forward) | the flick again; `BASH_PUSH` |
| flick the left Joy-Con while dashing: roll | squeeze the left grip while dashing | with `hold_still` (default) a real shake of the left controller does not reach the game; the grip and the forward push send its flick |
| tilt the right Joy-Con | tilt your right hand | Beetle aim is by the hand (`vr-aim.md`), flight by tilt |
| point at the screen | point your right hand | hand aim |
| shake for the Fatal Blow | stab downward | `FATAL_STAB` |

## Which Switch input does what (the game's own texts; our VR guide corrected to it)

The game's input layer hands the buttons on one to one (`main+0xed53b8`: Switch A = its 0x800, B = 0x400, ...), so the text's picture is the input.

| Switch input | In VR | What the game's texts give it |
|---|---|---|
| R | right grip (not at shoulder or hip) | Adventure Pouch |
| D-pad up | left grip at the hip | look around, dowsing |
| X | right grip at the hip (on the Loftwing: left X) | harp, Loftwing charge |
| ZR held | right trigger held | item wheel |
| Y | left Y | centre the aim / reset the gyro |
| B | right B | sheathe, back, **dash** (held while moving) |
| A | right A | action |

**Dash is B** (measured on the PC, Skyloft, motion controls; `LARECOMP_SSHD_DASH_LOG=1`): stick alone about 565 units/s with full stamina; stick + B about
750 units/s uphill (565 without), stamina 1,000,000 falling about 180,000 a second; stick + A: no stamina used at all, speed as without it (675 downhill). So
right A does not dash. The treadmill's fast run holds B (`runtime/hle/kat_dash.h`): only in Link's ordinary run (action 3) after 200 ms of it, never climbing, hanging, swimming, carrying, aiming,
targeting, with the sword out or on the bird, and it lets go under 150,000 stamina until 500,000 is back.


**Left hip**: D-pad up is held as long as the grip is squeezed at the hip (a short squeeze is still a tap).

**Bow**: VR passes no left-hand pull to the game (the left Joy-Con's motion is held still but for the shield flick, bash and spin), so the box about the quick
full charge says to hold the right trigger. Aiming is the right hand's pointing.

**Tightrope** (first person): balance is the two hands like a pole, or the right stick; the right wrist's tilt does nothing there.

## When the scheme changes

| Rule | |
|---|---|
| In a stereo (VR) session | always `touch` (the setting is not looked at; the `LARECOMP_PROMPTS` test override is) |
| Setting "Button icons" | a fixed choice wins: Nintendo, Xbox, PlayStation, keyboard, Quest Touch, Steam Controller |
| Auto | the device used last: a button or clear stick / trigger movement = that controller's family; a key, mouse button or clear mouse movement = keyboard. The other takes over only after 700 ms of quiet from the one in use |
| Keyboard with mouse controls on | the mouse's picture where it does the action: target / shield bash (right), thrust (middle), the right stick (move the mouse) |
| Pictures | follow at once (`texpatch_generation`) |
| Texts | written as the game reads its message files; on a change also rewritten in memory where they still are |
| Voices | the clip is chosen as each line starts |

**Steam Controller**: the pictures are the newer layout's (A B X Y, L1 R1 L2 R2). The 2015 one (two trackpads, one stick, grips; vendor 28de, product
1102 or 1142) is told apart by `prompt_steam_old()`; its own pictures would be one more row here and in `prompt_icons.c`.

## On-screen texts (b)

`sshd/tools/prompts/make_text.py --romfs extracted/romfs --out work/buttons` reads the player's own message files, puts in our sentences (`rules.py`: our words
and line numbers only) and writes
`work/buttons/prompts_en.dat` (ignored: game text), `spoken_buttons.jsonl` and `reworded.tsv` (old and new, to read). 71 messages: for VR all motion captions
and panel lines, `Harp_15`, `SYS_GYRO_00`, and 14 lines that ask for Help; for pads and keys only the two Joy-Con lines. The tool refuses a line wider than
the widest one the game has in that file (measured with the message font), a caption that still says Joy-Con, and a motion caption without a rule.
The game gets `voices/prompts_en.dat` (or `LARECOMP_SSHD_PROMPT_TEXT`); without the file nothing changes. `runtime/hle/prompt_text.c` replaces the text
section of a message file in the bytes read from the RomFS, only where they hold the original words (other languages and versions are left alone).

Not covered: the Basic Controls screen (opened with Help, which Touch does not have), three descriptions on the Options screen, and words about "the stick"
on keys (the picture beside them shows the keys).

## Voices (c), (d)

A line with a button is said once per kind of controls: clips `<key>|touch`, `|nintendo`, `|xbox` (also Steam), `|playstation`; keys, a rebound pad or a
missing clip: the plain clip ("the button"). Whole lines, nothing spliced. `generate.py` reads `work/voices/spoken_buttons.jsonl` (make_text.py
`--install work/voices`). To have Touch made first, put this at the top of `work/voices/first.json`: `{"name": "touch lines", "schemes": ["touch"]}`.
Without it the Touch clips keep their line's place and the pads' come after everything else.

| | clips | words |
|---|---|---|
| touch | 148 | 3,128 |
| nintendo | 146 | 3,062 |
| xbox | 146 | 3,022 |
| playstation | 146 | 3,072 |

(Fi 67 of each, then Zelda, Owlan, The Old One, Groose 7-8; `generate.py --dry-run` lists every voice.)

## Known gaps

* Help has no Touch control, so the lines that ask for it were reworded (`reworded.tsv`). The Basic Controls screen is opened with Help.

## Joy-Con pictures and animations in VR (not replaced)

| Where | What |
|---|---|
| `Layout/DoButton.arc` `controllerTutorial_00` | 1 layout, 3 animations; textures 29 `th_remoCon_*`, 9 `th_nunchaku_*`, 5 `th_nunchakuBtn_*`, `th_remoConS_00`, `th_nunchakuS_00`, 13 `th_arrow_*` |
| `Layout/MenuHelp.arc` | 6 Joy-Con pictures (`joyconAttached_00/01`, `joyconL_00/01`, `joyconR_00/01`), the `controlGuide_00_motion` animation |

## To check in the game

1. VR: a motion tutorial box shows the new words and fits; the log says `[prompts] texts for the controls in use`.
2. The treadmill's fast run: does Link dash (it holds B)?
3. Left grip while dashing: a roll. Left grip: shield; again: bash. Bow: hold the right trigger until fully drawn (no left-hand pull-back: VR passes no left-hand pull to the game).
4. Right grip (free) opens the pouch; left hip looks around / dowses; right hip takes out the harp; right trigger held opens the item wheel.
5. Fi says a line with a button in Touch words (after the clips are made); a sign with a button likewise.
6. PC: switch between pad and keyboard: pictures follow, the next text and line too.

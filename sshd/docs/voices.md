# Voice acting

*First time here? [From zero to playing](../../docs/GETTING-STARTED.md) goes through everything step by step.*

The game's spoken lines can be voiced by a local speech model. The clips are made on a PC ahead of time; the game (PC or headset) only plays them.

**This repository contains no voice files, and none may be shared.** The clips are made from the game's own text, and the weights of the
recommended model (Breeze TTS 2) and their output are for research and non-commercial use only. Each player makes their own from their own dump with
`sshd/tools/voices/`. Game text and audio stay in `work/`, which git ignores.

**Rule for contributors: every voice is designed from a written description. No real person's voice is imitated, and no recording of an actor is used.**

## Make your own voices

Run all commands from the repository root (`<repo>`). The scripts need Python 3.11 or newer (`-P`). The game files are in `extracted/`, unpacked from your own dump
(`HACTOOL=<path> bash sshd/tools/extract_sshd.sh <your dump.xci>`).

**What you need**

* An NVIDIA card with 8.5 GB of free VRAM, and 4.5 GB of free RAM. The tools were written for an RTX 4070 SUPER (12 GB).
* The model, about 7.7 GB, from `huggingface.co/BreezeBlue/Breeze-TTS-2` (revision `3e28c5151381a722f1d8661b4118c298caa77aa4`). The tools never
  download anything.
* Its source, `github.com/breezeblue-ai/breeze-tts`, and a venv with its `requirements.txt` (torch, qwen-tts, transformers and others; several GB).
  It lists Linux only; the commands below run it in WSL.
* ffmpeg with libopus. For the optional check in step 5: `openai-whisper`.

The whole set is thousands of clips: plan for a long run (it can be stopped and continued). The audition reports the speed on your machine.

**1. Get the script** (writes `dialogue.jsonl`, `.tsv` and `summary.txt`; reading the placed characters takes a few minutes):

    python -P sshd/tools/voices/extract.py --romfs extracted/romfs --out work/voices

Optional, to have lines with a button say the name on the controls in use ([button-prompts.md](button-prompts.md)):

    python -P sshd/tools/prompts/make_text.py --romfs extracted/romfs --out work/buttons --install work/voices

**2. Audition.** Every named speaker, and 11 stand-ins (by sex and age, for lines nobody can be named for), gets 3 designed takes of 2 lines each.
Line 1 is designed from the description; line 2 is directed with line 1 as the reference, so you can hear whether the voice holds.

    python -P sshd/tools/voices/audition.py --backend breeze --model-dir <model folder> --repo <breeze-tts source>

It waits for room on the card, resumes where it stopped, and ends when `work/voices/STOP` exists. `audition_batch.py` (same `--model-dir` and `--repo`)
does the same eight clips at a time.

**3. Pick.** Open `http://127.0.0.1:8471` after starting the page below, or pick by hand. Picks go to `work/voices/cast.json`.

    python -P sshd/tools/voices/listen.py
    python -P sshd/tools/voices/audition.py --pick zelda 2

**4. Generate.** Look at the plan first, then run it. Only picked voices are made; the lines of every other voice wait.

    python -P sshd/tools/voices/generate.py --dry-run
    python -P sshd/tools/voices/generate.py --backend breeze --model-dir <model folder> --repo <breeze-tts source>

It takes a lock file in `work/voices/locks` (or `VOICES_LOCK_DIR`) for turns of 1440 minutes (`--turn`), so that other programs can share the card. It
pauses while a file `pc_game.lock` is in that folder. If a killed run leaves `pc_reserve.lock` there, delete it. `--batch 8` is the default and is halved when memory runs out. `--only zelda,fi`
and `--limit 200` make a part. `--retry-failed` tries the lines in `failed.tsv` again.

**5. Check and redo (optional).** A speech recognizer hears every clip on the processor. Clips that match their text badly get three more takes, and
the best one is kept (the old one is saved as `<name>.old.wav`).

    python -P sshd/tools/voices/listen_back.py
    python -P sshd/tools/voices/generate.py --backend breeze --model-dir <model folder> --repo <breeze-tts source> --second-takes
    python -P sshd/tools/voices/listen_back.py --choose

**6. Pack.** This can be done at any time, also with a half-finished set. The plan makes cutscenes and main story first, then Fi, then the rest.

    python -P sshd/tools/voices/pack.py --manifest work/voices/gen/breeze/manifest.tsv --out work/voices/packs/voices0.svp

**7. Install.** The game reads `voices/voices0.svp` to `voices7.svp` in its data folder (and `voices/prompts_en.dat`, if you made it).

* PC: put the pack in a `voices/` folder in the data folder (a source checkout: the repository root; otherwise next to the program), or set
  `LARECOMP_SSHD_VOICES_DIR=work/voices/packs`.
* Headset or phone:

        adb shell mkdir -p /sdcard/Android/data/<package>/files/voices
        adb shell chmod 777 /sdcard/Android/data/<package>/files/voices
        adb push work/voices/packs/voices0.svp /sdcard/Android/data/<package>/files/voices/

  `<package>` is `com.sshdquest.quest` or `com.sshdquest.flat`. The `chmod` is needed: a folder made over adb is otherwise closed to the app.

## Settings

| setting | meaning |
|---|---|
| Settings > Sound > *Voice acting* | on by default; without packs nothing changes |
| *Voice volume* | on top of the main volume; *Sound effects* does not change it |
| `LARECOMP_SSHD_VOICES=1` / `0` | force on / off; `2` also logs the number arguments of messages |
| `LARECOMP_SSHD_VOICES_DIR` | folder with the packs |
| `LARECOMP_SSHD_VOICES_LEAD_MS` | for a box that turns by itself, start the next clip this early (default 100) |

Log lines start with `[voices]`:

| line | meaning |
|---|---|
| `N clips in the packs` | the packs were read |
| `LABEL page N (window W, speaker S, file F)`, `LABEL reply N (Link or Zelda)` | what started to play |
| `no clip: LABEL page N (event "E", actor profile P)` | nothing in the packs for this page |
| `stand-in voice: LABEL ...` | speaker unknown; event and actor say who it was, for the speaker table |
| `LABEL page N up M ms` | time on screen; `generate.py --times <log>` fits timed lines to it |
| `box timer: M ms a count (step byte B)` | measured check of the 1/30 s below |
| `holding LABEL for its voice`, `held for M ms` | a timed talk box waited |
| `a part of a spliced line is not in the packs` | that line stays silent |

## What is voiced

| | messages | pages | words |
|---|---|---|---|
| spoken | 4,997 | 8,856 | 138,687 |
| not in this count: item boxes (said by the narrator, 270 boxes), signs, and never voiced: tutorial, system, object, menu, test, silent | 2,847 | 2,009 | 14,934 |
| hint (Sheikah stone entries: empty text) | 167 | 0 | 0 |

* Spoken: 8,844 clips (pages that have letters), 15.4 h at an assumed 2.5 words/s. Replies: 1,165 options, voiced twice (Link and Zelda), 0.46 h.
  About 15.9 h in all. The generator's plan, with parts and number clips, is 12,196 clips.
* **Signs** (window types 6-8 and the door plates, type 22 `KAN_*` / `DS_5*`; 89 pages) are read by the player's own character: two clips a page,
  `<label>|p<page>|link` and `|zelda`. In a shared co-op talk the reader is the one who went to read it, for both players. Texts that need help to be
  read aloud are listed in `work/voices/sign_text.json`. Place titles are not read.
* **Player name.** No name is spoken: `generate.py` drops `{player}` where the sentence stands without it, and says "Link" otherwise.

### Who speaks

Of the 8,856 spoken pages: 52.9 % are assigned by text rules, 25.3 % by window type, 14.9 % are named by the game (the message's speaker byte), 4.2 % by
the placed character (`actor`), 0.6 % by conversation flow or robot speech pattern, and 1.6 % (143) are unknown. About 670 pages are only known to a group
("Mogma", "Parella", robots). Fi alone is 32 % of the words.

`actors.py` reads evidence from the game data: an NPC's placement carries its flow entry in its roll angle (file * 100 + number; 10002 = `100_02`), and the
entry is walked through the MSBF graph to the message labels. Which actor is which character is a table in `actors.py`. `work/voices/actors.jsonl`
lists the actors behind each label; `actor_doubts.tsv` lists what was not applied. Not reached: event files (`zev.dat`), flows started by code and talk
triggers (`NpcTke`, `NpcStr`), so most cutscene, Fi and boss lines. 67 labels occur in more than one file; packs are keyed by label.

## The voices

`sshd/tools/voices/characters.py` holds the description of each voice. They are drafts from knowledge of the game, not from listening to it:

| character | description |
|---|---|
| Zelda | young woman about 18; bright, warm mezzo; playful and direct with Link, steady and grave later |
| Link | young man about 17; soft-spoken, earnest, plain mid-range; few words, never theatrical |
| Fi | ageless, female; clear, high, glassy and even; precise, no contractions, almost no emotion, a slight chime-like lift at sentence ends |
| Groose | young man, big chest, baritone; loud, boastful, quick; cracks into hurt or sweetness |
| Cawlin / Strich | teens: one nasal and sneering / one thin, high and pedantic |
| Gaepora | man of 60; deep, round, kindly, unhurried headmaster |
| Impa | woman of 30; low, cool, clipped, controlled |
| The Old One | very old woman; breathy, dry, slow, gentle certainty |
| Ghirahim | man; smooth light tenor, theatrical, drawn-out vowels, sudden fury |
| Demise | enormous bass; very slow, calm menace |
| Batreaux | man, big voice; fussy, eager, formal, tender; rumbling |
| Beedle | man of 30; high, sing-song salesman, turns sulky |
| Pipit / Fledge / Karane | confident young man / timid, gentle, hesitant / brisk, sharp young woman |
| instructors (Owlan, Horwell, Eagus) | three distinct adult men: scholarly-fussy / mild and precise / gruff drill master |
| townsfolk | a set of about 10 (women and men; young, middle-aged, old), assigned per conversation |
| Mogma | small, gravelly, fast, streetwise |
| Goron (Gorko) | deep, slow, friendly, enthusiastic scholar |
| Kikwi | small, very high, soft, timid; the elder slower and wheezy |
| Parella | light, watery, slow and serene |
| ancient robots | mid-high, clipped, mechanical cheer (plus a light processing effect) |
| dragons (Lanayru, Faron, Eldin) | old and grand: lively sailor-like warmth / regal woman / gruff |
| narrator | low-middle, measured storyteller |

`grunts.py --romfs extracted/romfs --out work/voices/grunts [--wav]` decodes the game's `SE_NV_*` voice sounds and measures them. Median pitch of the
exclamations: the set `NpcZld` (Zelda) 450 Hz (10-90 %: 330-600), `NpcRvl` (Groose) 270 Hz (155-515). Exclamations sit well above a speaking voice, so
these give the order and range between characters, not a speaking pitch. Which actor code is which character is inferred from the name.

### Which model

Breeze TTS 2 was chosen from model cards and the Artificial Analysis arena (which compares providers' preset voices, not designed ones): it designs a
voice from a description, takes direction per line and fits in 12 GB (about 7.7 GB of VRAM, 24 kHz). Its fast mode does not fit 12 GB.
The alternative noted is VoxCPM2 (`openbmb/VoxCPM2`, Apache-2.0, about 8 GB, 48 kHz, 4.96 GB download); the tools have no backend for it.

## How it works

### How the game shows a message

Read from the code of the Switch binary (1.0.0) and the zeldaret/ss decompilation. `W = *(main+0x183ca18)` (`dLytMsgWindow_c::sInstance`). Ordinary talk,
Fi, item boxes and cutscene subtitles all use this one window and its label; the cutscene subtitle layer (`dLytMsgWindowDemo_c`) asks `W` for the label.

| field | meaning |
|---|---|
| `W+0x58` | state: Invisible `0x1664900`, In `0x16649b8`, OutputText `0x1664a00`, page wait `0x1664a48`/`a90`, question `0x1664bb0`, Out `0x1664cd0`, DemoIn/Visible/Out `0x1664df0`/`e38`/`e80` |
| `W+0xb34` / `W+0xb74` | next label / label on screen (64 bytes) |
| `W+0xc18` | the reply chosen (-1: none) |
| `T = *(W+0xa90)` | tag processor: `+0x920` speaker, `+0x924` window type, `+0x926` number of replies, `+0x840` auto-advance timer (-1: the player advances) |

A page is counted each time the state leaves a page wait with the label unchanged. The text loader (`main+0xdb888c`) is called directly by the recompiled
code, so it cannot be hooked; the audio thread polls these fields every block (about 5 ms).

**Labels that repeat.** 56 labels have different text in two or three files (the desert's time-shifted areas, Lanayru, the sky's side games).
`M = *(main+0x192e040)` (`dMessage_c`), `M+0x5e8` is the current text file (index into the name table at `main+0x166c3f8`); the game takes that file's text
if it has the label, else the first file's that has it (`main+0xdb7bac`). Clips of these labels are keyed `<label>@<file number>|p<page>` (and `|c...`).
The list is `runtime/hle/voices_labels.h`, written by `voicekeys.py` from `dialogue.jsonl`.

**The box timer.** `T+0x840` is -1, or set from tag 1.5. Each window update takes the step byte `main+0x181bd40` off it (`main+0xbe181c`, held at -1).
That byte (written at `main+0x104a200`) is the whole part of the game's shared simulation step in 30 Hz units, so **one count is 1/30 s**. The step
never exceeds 1.0 a frame, so after a stall the box runs slightly behind the clock.

### Playback (`runtime/hle/voices.c`, `voices_core.h`)

* Clips are added to the renderer's stereo block before the output and the stream tap, so speakers, streaming and `LARECOMP_AUDIO_WAV` all get them.
* While a clip plays, the game's `PL_SE_NPC_VOICE` (replies: `PL_SE_LINK_VOICE`) players are at 20 %. A line with no clip keeps its grunt.
* A new page or label replaces the line with a 10 ms fade; a closed box or skipped cutscene fades it out.
* On choosing a reply, the player's own voice says it (Zelda if this machine's look is Zelda, else Link), on its own channel. The next line waits until
  150 ms after it, except in cutscenes, which never wait.
* **Co-op.** Each machine voices what its own window shows, so both hear a line when both see the box. The chosen reply is sent to the partner
  (event 150) and heard there in the chooser's voice. A partner who is not in the conversation hears the reply but not the lines.
* One clip per page of a multi-page box.

**Timing.** The label is written before the box opens, so the next clip is loaded then, and the following page's clip while the current one plays. A new
box starts its clip before the first letter; a page turn starts it when the game accepts the button.

**Cutscenes.** 129 of the 8,856 spoken pages turn by themselves (timer of tag 1.5, 5-440 counts); every other page waits for the player.

* 61 are talk boxes outside cutscenes: the timer is topped up until the voice ends, at most 12 s.
* 68 are cutscene boxes (50 in `Demo*` messages, 18 cinematic subtitles of window type 30): never held. `generate.py` fits the clip to the game's time:
  the natural take, then a "Speak quickly." take, then at most 1.2x tempo; what is still too long is listed in `over_time.tsv`. A clip still running goes
  on over a following page without a voice, up to 2.5 s past its box.

**Lines with filled-in values.** Such a line becomes a recipe in the pack: the fixed parts as clips of their own, numbers from number clips (0-99,
hundreds, "thousand", "oh N") and names from name clips, chosen by what the tag processor holds at that moment (`T+0x8ac` numbers, `T+0x9f8` names).
These are mostly Fi's analyses (suitability, enemies defeated, play time, pouch items, place names). The plan has 44 spliced lines, 61 fixed parts,
600 number clips and 507 name clips. A place name in neither list leaves its line silent until added with `generate.py --names`. Button icons are
worded "the button".

### Pack format

`SVP1`, count, an index of 32-byte entries sorted by the FNV-1a hash of `LABEL|pN`, `LABEL|cN|link`, `num|voice|word`, `name|voice|name` or
`part|voice|id`, then the clips (Opus, mono, 48 kHz, 20 ms packets) and the recipes. The entry's flag 1 marks a stand-in voice. `pack.py` encodes each
clip once and keeps the result beside its wav. `pack.py --tones work/voices/dialogue.jsonl --match 'ZEL_' --out ...` makes placeholder beeps for testing.

| | |
|---|---|
| bit rate | 32 kbit/s target (32.9 measured on a test sweep) |
| total size | about 235 MB for 15.9 h (24 kbit/s: 175 MB; 48: 345 MB); index 0.36 MB |
| decode cost | 0.9 ms of one core per second of speech, measured on a PC; headset estimated under 0.5 % of a core |
| memory | estimated under 1.5 MB |
| threads | a loader thread reads the files; decoding is on the audio thread |

Playback uses the same `libopus` as the game-audio stream. A build without it plays nothing.

Tests: `sshd/tests/voices_test.c` (a fake window), `sshd/tools/voices/test_voices_tools.py` and `test_generate.py` (the tools without a model).

## Known limits

* The window fields and offsets were read from the code; the log lines are the way to check them in the game.
* The speaker rules are a reading of files and labels, not checked by ear.
* The indices of the grunt players that are turned down (15 and 6) are the sound archive's list order, not verified in the game.
* The delay from button to sound against the picture is not measured (audio queue plus device roughly 30-70 ms, picture 30-50 ms).
* Menus and tutorial boxes are not voiced.

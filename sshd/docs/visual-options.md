# Painterly blur, bloom, music and sound effects

## Settings

| setting | default | test variables |
|---|---|---|
| Video > Painterly blur | off | `LARECOMP_PAINTERLY=0/1` |
| Video > Bloom: Off / Low / Normal | Low | `LARECOMP_BLOOM=0/1/2`, `LARECOMP_BLOOM_AT="from-to:mode;..."` |
| Audio > Music, Sound effects (0-100 %) | | `LARECOMP_SND_MUSIC`, `LARECOMP_SND_SFX` (0..1), `LARECOMP_SND_AT="from-to:music:sfx/..."` |
| Audio > Battle music for normal enemies | | `LARECOMP_BATTLE_BGM=0/1`, `LARECOMP_BATTLE_BGM_AT="from-to:0/..."` |

Frames in the `_AT` variables count from the loaded stage with `LARECOMP_AUTOLOAD_T0=1`.

Other test switches: `LARECOMP_SND_LOG=<lines>` (the game's own volume changes per player), `LARECOMP_SND_SOUNDS=<dumps>` (sounds on each player),
`LARECOMP_SND_GOTO="<frame>:x,y,z"` (puts Link there), `LARECOMP_SND_TRACE` (1 music only, default; 2 everything; 0 off), `LARECOMP_LOG_FILES=1` (stream files
read), `LARECOMP_POST_ALIAS_AT="from-to:i=j,i=j;..."` (screen program swaps, research). Each level change logs `[snd] ... wav frame N`, a position in
`LARECOMP_AUDIO_WAV`; `python -I sshd/tools/snd_rms.py <log> <wav>` prints the RMS of each window.

## Painterly blur

The game's "Paint" screen program is the painterly softening (smeared foreground, soft distance). The post-process manager loads 30 screen programs by name at
boot (loader main+0xe2d0a0, name table main+0x1772e70) into an array of {program*, flag} at main+0x56e3af8: 0-10 Blit_* / DebugHUD, 11 Paint_NearFar,
12 Paint_Far, 13 Paint_Bypass, 14 Paint_Constant, 15 Paint_Constant_NewKernel, 16/17 Paint debug, 18/19 BloomMask_Default / _Custom, 20-22 TimeArea_*,
23 Downsample_Depth, 24 Particle_Composite, 25 Sobel_Filter, 26/27 Dof_FogToAlpha / Dof_MaskNear, 28/29 GaussianBlur_Vertical / _Horizontal.

`runtime/hle/postfx.c` points entries 11, 12 and 14-17 at entry 13's program when the setting is off and restores the originals when on. No draws are skipped.
Swapping the Dof, Gaussian-blur and Sobel programs changed nothing visible in Link's room or on the plaza.

## Bloom

The glow chain: bloom mask (fs 69cf6362119ca044, 1920x1080 to 480x270), Gaussian passes (9d64f83d20ab11f9 / 34ed10c09fe592ea at 270x481 and 135x239,
3b64bc5307f4a913 additive), combine (c61b2c03bc9fd430, 480x270), then the draw that adds it to the scene (fragment hash 8e6c006313fee204, blend on).
`exec.c draw_` wraps that one draw: Off skips it, Low draws it with a constant-colour source factor of 0.35. On the outdoor plaza Normal adds a soft ghost over
floor and distance; Low and Off are crisp and nearly identical.

## Music and sound effects

The audio renderer only receives about 6 mono 32 kHz voices on two sub-mixes, so music and effects cannot be told apart there. They are apart in the game's
sound players (`Sound/WZSound.brsar`, 23 players): 0 `PL_BGM`, 1 `PL_BGM_BATTLE`, 2 `PL_FANFARE`, 22 `PL_BGM_MUTE` = **music**; 3-20 `PL_SE_*` = **effects**;
21 `PL_DUMMY` is silent. The cutscene archives (`Sound/demo/*.brsar`) use the same numbers.

Addresses (main, 1.0.0; the thread name `nw4r::snd::detail::SoundThread` is at main+0x1323c1e):

| what | where |
|---|---|
| `SoundArchivePlayer::Setup` / `Shutdown` | 0x101d578 (player count `+0x78`, player array `+0x80`) / 0x101dce8 |
| `SoundPlayer` (0x88 bytes) | `+0x48` playable count, `+0x4c` limit, `+0x50` mVolume, `+0x54` lpf, `+0x58` output line, `+0x5c` mMainOutVolume, `+0x68` remote out x4 |
| `BasicSound::UpdateParam` | 0x100ef28: `sound+0x20` = its player; volume x `player+0x50`; main out = `sound+0xfc` x `player+0x5c` |
| voice mix | 0x102a2e0 (with output-line bit 0 the voice's main-out level `voice+0xf4` is a factor of every main-bus send) |
| game sound manager (0xe78 bytes) | pointer at 0x2bfea98; its `SoundArchivePlayer *` at `+0xcd0` |
| cutscene archive holder (0x328 bytes) | pointer at 0x2bfed40; `SoundArchivePlayer` at `+0x1b8` |
| BGM manager | pointer at 0x2bfec20; battle sound object at `+0x360` (playing sound at `+8`, sound id at sound `+0xcc`) |

**Sliders** (`runtime/hle/snd_mix.c`): `UpdateParam` keeps the product of the sound's volume, fades and player `mVolume` on its stack (`[x29 - 0x14]`), calls the
virtual `GetBasicPlayer` (vtable `+0x40`: 0x10125dc SeqSound, 0x1030528 StrmSound, 0x1034a08 WaveSound) and stores the product. The three getters are wrapped
with `hle_override`: when the return address is 0x100f10c the product is multiplied by the Music or Effects level of the sound's player. No game data is
written and the game's own fades keep working. Writing `mMainOutVolume` changed nothing audible, and `mVolume` is written by the game during fades.

**Battle music toggle:** byte `+0x249` of the battle sound object is the game's "ordinary battle music may start" flag (reset at 0xf3c6c8, cleared for
mini-boss `BGM_MIDDLE_BOSS` 0x161b or battle-room 0x158a music at 0xf3c78c, tested by the enemy watch 0xf7bdb8, which calls `playBattleBgm` 0xf38bf4). Off,
the flag is held at 0 while no ordinary battle tune plays. Mini-boss, battle-room and boss music are untouched. A tune already playing ends by itself.

**Seen to work** (Bokoblin fight in Faron, RMS of the game's own output, PC and phone): music 0 % leaves sword and steps, effects 0 % leaves the music, both 0 %
is silence (-82.7 dBFS); with the battle switch off the ordinary battle tune never starts.

**Not checked:** a cutscene archive with a slider below 100 %, mini-boss music with the battle switch off, levels above 100 % (the rows stop at 100).

### Cutscene music in the opening

Cutscene music is streamed from `Sound/wzs` by the main archive's `PL_BGM` (`BGM_Demo<nn>_<nn>[_C<cut>_<frame>]`); the `Sound/demo` archives hold the scene's
effects. A cue with volume 0 points at a stream of zeros: the data's way of saying "no music". So in a new game Demo03_01 has no music for about 24 s, and
Demo03_03 (about 42 s, stage F001r) has none at all. That is the game's own data, not a fault of the port.

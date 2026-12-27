# Where ported code comes from

Paths starting with `runtime/`, `tools/` or `rust/` are from the repository root; the others are under `sshd/`.

Each row: the file here, where it came from (project, author, licence) and what changed. Licence texts and the full list of projects are in
[CREDITS.md](../CREDITS.md). Credit comments are kept in the files.

**"sister project"** below is the sister Breath of the Wild project: an earlier port by the author of this fork, not published, based on [LAS Recomp](https://github.com/peiikai/LASRecomp)
(MIT, Copyright (c) 2026 Peiikai).

## From the sister Breath of the Wild project

| file here | what changed |
|---|---|
| `stream/stream_proto.[ch]` | magic `BVST` -> `SSVT`, ports 47600/47601 -> 47820/47821 |
| `stream/stream_tx.[ch]`, `stream_rx.[ch]`, `compute_host.[ch]`, `compute_client.[ch]`, `sha256.[ch]`, `devname.[ch]`, `net_shim.h` | unchanged at the time of the port |
| `stream/save_sync.[ch]` | transfer engine unchanged; merge rule rewritten for one `wiiking2.sav` ([docs/save-format.md](docs/save-format.md)); reader in `sshd_save.[ch]` is new |
| `stream/stream_adapt.h` | the bit-rate rule, fed by the headset's frame-loss reports |
| `plan/plan.[ch]` | rewritten model: per person Link / Zelda, VR or flat, render device, save file, treadmill; text format `sshdplan 1` |
| `plan/plan_net.c` | port 47830, own datagram magic, stoppable thread, extra peers, loopback mode |
| `kat/kat.c`, `kat.h`, `kat_c3.h` | settings coupling replaced by setters, env `SSHD_KAT_*`, one reader per player |
| `kat/treadmill.[ch]` | rewritten as pure maths, per-player configuration and state |
| `coop/coop_net.[ch]` | rewritten from the transport part only, for two players; ports 47800/47801 (see Savage Wind below) |
| `coop/coop_session.[ch]` | only the game-independent part (notices, partner world id, events) |
| `coop/coop_pair_core.[ch]` | logic unchanged |
| `coop/coop_pair.[ch]` | settings / plan coupling replaced by a config struct and hooks |
| `runtime/xr/xr_stream_win.c`, `xr_stream.h` | rewritten for this game's stereo picture: NVENC, side-by-side eyes, head pose to eye transform, controllers, overscan |
| `runtime/xr/xr_stream_audio.[ch]` | one file for both ends; own env names |
| `runtime/xr/xr_client.c`, `.h` | shortened port; own controller input and connection |
| `runtime/xr/xr_client_gpu.inc`, `_warp.inc`, `_yuv.inc`, `_ghost.inc` | GPU sink, depth warp, ghost measure; own env names |
| `runtime/platform/android_codec.[ch]`, `android_decode.[ch]` | copied; Quest flavor only |
| `runtime/platform/linux.c` (`plat_android_device_name`) | native property instead of a Java call |
| `MainActivity.setMulticastLock` + manifest permission | cut down |
| `runtime/nvn/vulkan/vfx.c`, `vfx/`, `vfx_glsl.inc` | one file; maths moved from world space to eye view space; game units |
| `rust/rtfx_rt/` | same crate; lengths scaled to game units |
| `runtime/xr/xr_quest_input.c` (VR menu card), `runtime/ui/vr_guide.mm` (controller drawing) | adapted |
| `runtime/hle/input.c`, `runtime/kernel.c`, `runtime/nvn/objects.c`, `vulkan/textures.c`, `vulkan/device.c` (marked places) | runtime fixes carried over |
| `tests/fake_headset.c`, `tests/test_stream_*.c` | trimmed / ported |

## From other projects

| file here | from | licence | what changed |
|---|---|---|---|
| `runtime/coop/coop_pose.[ch]` | [TrofishDotRPM/SkyRecomp](https://github.com/TrofishDotRPM/SkyRecomp) `runtime/hle/coop_pose.*` | MIT, Copyright (c) Apolinario-coder and contributors | pose capture kept; new compact wire format, staleness checks, statistics |
| `runtime/nvn/vulkan/exec_pose.inc`, lines in `exec.c` | the same, `runtime/nvn/vulkan/exec.c` | the same | recognise Link's draws and re-issue them with the partner's bones |
| `sshd/coop/coop_net.*` (tag, challenge cookie, presence flags, names), via the sister project | [Savage Wind Co-op](https://github.com/Jaumjvrs/SavageWind-Coop), [Savage Wind Recomp](https://github.com/Revivedx/SavageWindRecomp) | MIT, Copyright (c) 2026 Revivedx and the Savage Wind Recomp contributors | two-player transport |
| `runtime/perfmon.[ch]`, `runtime/xr/xr_vrmath.h`, performance overlay style | Savage Wind Recomp | the same | adapted |
| `runtime/hle/sound_list.c`, `tools/patches.py` `SOUND_LIST_WALKS`, `heaps.c` check | SkywardRecomp (Ramasanjaya22 + Peiikai) `00fa88f` | MIT | copied / addresses checked (Bazaar crash) |
| `runtime/services/audio.c` splitters, `audio_downmix.h` | SkywardRecomp `77f2a1b`, `9b58213` | MIT | splitter model and channel fold-down |
| primitive restart on list topologies (`device.c`, `exec.c`, `vk.h`) | SkywardRecomp `fa6f816` | MIT | adapted |
| `runtime/hle/movie.c`, `movie_audio.h` | SkywardRecomp `9ac37e2`, `6896244` | MIT | frame-rate rounding, any audio sample format |
| carrying shader-build stall time (`frame_rate.c`, `shaders.c`) | SkywardRecomp `5b84818`, `8b925fc` | MIT | re-fitted to our frame step |
| window crop per presented texture (`objects.c`, `device.c`) | SkywardRecomp `25c24b1` | MIT | adapted |
| `vulkan/device.c` graphicsPipelineLibrary; `vulkan/shader_prep.[ch]` | SkywardRecomp `56b378a`, `b27e251` | MIT | adapted |
| `tools/gen.py` jump-table fix | SkywardRecomp `b8ffaaa` | MIT | adapted (function `f_71007c907c`) |
| `runtime/nvn/vulkan/fp_host.c` | android-recomp (mamcjr) `bc2b9ec`, itself from LASRecompAndroid `2d4996cf` | MIT | FPCR 0 around driver shader compilation, Android only |
| pipeline cache per driver (`device.c`) | android-recomp `a667465` / LASRecompAndroid `94a33fe8` | MIT | adapted |
| `stream/sshd_save.[ch]` (format facts) | [sshd-save-downgrade](https://github.com/robert-neagu/sshd-save-downgrade) by Robert Neagu | MIT, Copyright (c) 2026 Robert Neagu | "Save conversion based on sshd-save-downgrade by Robert Neagu": reader re-implemented in C, no code copied |

Used inside the effects: GTAO after Jimenez et al. 2016 / Intel XeGTAO (MIT); CAS after Lou Kramer / AMD FidelityFX CAS (MIT); `ash` (MIT / Apache-2.0, through
`Cargo.lock`). No LUT file is shipped.

## Not ported

From the sister project's co-op layer: IPv6 address book, STUN, UPnP, packet compression and fragmentation, the PC dialect, 4 players, its game packets, the
co-op overlay and the guest save download.

## Partner marker and avatar (new code)

`runtime/coop/coop_avatar.c`, `runtime/ui/coop_radar.mm` and `sshd/coop/sshd_wire.[ch]` are new here (the avatar idea follows the sister project's).
Details: [docs/partner-avatar.md](docs/partner-avatar.md). Tests: `bash sshd/tests/run_tests.sh`.

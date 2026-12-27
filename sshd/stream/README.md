# sshd/stream: compute streaming protocol, compute host / client, save sync

A PC or phone runs the game and a headset shows it. To use it, see the compute host section below and [docs/phone-host.md](../../docs/phone-host.md).

Ported from the sister Breath of the Wild project (an earlier port by the author of this fork; see [`../PORTED.md`](../PORTED.md)). Plain C11, no game code, POSIX
and Winsock behind `net_shim.h`. The game hosts with `LARECOMP_SSHD_STREAM=host` (`runtime/xr/xr_stream_win.c`); the Quest client is
`runtime/xr/xr_client.c`.

| File | What |
|---|---|
| `stream_proto.[ch]` | Packet types, pack/unpack, frame chunker and reassembler (one UDP datagram = one packet, 16-byte header) |
| `stream_tx.[ch]`, `stream_rx.[ch]` | Frame sender (chunking) and receiver (reassembly + newest-wins) |
| `compute_host.[ch]` | The PC / phone that runs the game for ONE headset: presence broadcast, accept or refuse a headset, working copy of the headset's save |
| `compute_client.[ch]` | The headset: list computes, connect, push / pull saves, keep the headset's save in step with the compute's, ask when in doubt |
| `save_sync.[ch]` | The save channel: manifest, chunked pull with resume, SHA-256 check, atomic store, backups. **The apply rule is SSHD's** (below) |
| `sha256.[ch]`, `devname.[ch]`, `net_shim.h` | SHA-256, the device's friendly name, sockets / clock / threads for both platforms |

The packets and rules are those of the sister project (see `stream_proto.h`); what differs here is below.

## Ports and the game tag

| | sister project | this game |
|---|---|---|
| presence (OFFER broadcast, `STREAM_DEFAULT_PORT`) | UDP 47600 | **UDP 47820** |
| compute session socket (`STREAM_COMPUTE_PORT`) | UDP 47601 | **UDP 47821** |

Both games can run on one LAN and one machine. So that their peers can never half-join each other even when pointed at the wrong port, the
**protocol magic is different**: the sister project's header starts with the bytes `BVST`, this one's with `SSVT` (`STREAM_MAGIC`, `STREAM_GAME_TAG "SSHD"`).
`stream_hdr_unpack` returns `STREAM_E_MAGIC` for the other game's packet and every receiver drops a packet that does not parse, silently: the other
game's host never appears in this headset's list, and its HELLO gets no answer and starts no session (and the reverse). Tested in
`tests/test_compute.c`. Within the same game, the existing HELLO / OFFER `game_version` and `game_id` fields still produce a
clear refusal message for a mismatched build (the runtime should put the generated-code id of the SSHD build in `game_id`).

## Saves: whose, where, and who decides

The headset's real save folder is what travels: the one its own game uses (`save` or `save_play`, the start screen's answer; `LARECOMP_SAVE_DIR` in tests). The compute keeps a
working copy per headset (`<stream dir>/work/<headset id>/`) and its game plays that (`runtime/services/fs.c` `fs_stream_play`). A game that had already read another save
cannot swap it: on Windows the app **starts again** for the headset's copy (never an in-place reboot under the running stream: that crashed in the GPU driver) and the headset
reconnects by itself. If a game is being played there, its player is asked first; "keep playing here", or no answer in a minute, leaves that game alone and turns headsets away
with a message until it is at the title. At connect the working copy becomes a mirror of the headset's save (what it replaces goes to `archive/`); every `Commit` of the game is sent back at once.

A save the compute's game makes while a headset is still sending its own (it plays on through a dropped link) is not mirrored over: it stays in the working copy and is offered to the headset like any other.

**The headset decides what reaches its save** (`savesync_headset_apply`), per game file, against what both sides last agreed on (`stream_client/state/base-<compute>-<folder>.txt`):

| this headset vs. the compute | result |
|---|---|
| only the compute changed, saved later-or-equal and at least as far | taken |
| only this headset changed | kept |
| both changed, no record, or the compute's copy is older or less far | **asked** (panel in the headset: hold A keep mine, hold B take theirs) |
| bad checksum on the compute's side, or a game file the compute no longer has | kept |

A replaced file is backed up first (`stream_client/backups/<time>/`), the new `wiiking2.sav` is written beside the old one, read back and checked, then renamed over it.
The compute calls its copy "unsynced" until the headset says `SAVE_APPLIED` (stored, not merely received), keeps that across a crash or a restart, and offers it at the next
connect. A question that comes up in the middle of a session is not asked over the game: it is asked at the next connect. Deleting a game file does not travel.
`wiiking2.sav`'s layout and checksums: `../docs/save-format.md`. `savemerge()` (the older "newer wins" rule) is now used by tests only.

**Two headsets, one computer:** every headset has its own working copy, stage, backups and archive (by its persistent random id). After a lost link the computer is held for that
headset for a minute; another one gets "Waiting for <name> to reconnect". A headset takes back only a copy made from its own save: it writes `stream_owner.txt` (its id and a
lineage token) beside what it offers and refuses a returned copy without them.

**The link and a stalled disk:** `stream_link.h` runs the socket on its own thread (ping / pong, video, sound, input) on both sides; the worker behind it does every file write, so a slow
disk never reads as a lost partner. A headset silent for 5 s is shown as away (nothing is freed); its session is dropped after 32 s. Coming back before that, or in the minute
after (the reservation above), it gets its place at once. While the computer's worker is held by a file, its link thread answers a connecting or syncing headset with "still saving, please wait" (`STREAM_OP_WAIT`, about once a second): the headset shows it and gives up on nothing.

## The headset's connection

`runtime/xr/xr_client.c` keeps one connection: a text panel (`xr_client_panel.inc`) says what is happening; a dropped link shows "connection lost, reconnecting" and retries until the
compute is back; after 15 s holding B goes to the start screen (the app starts again: `rt_restart_app`, one-run switches in `<data>/next_run.env`).

Build note: anything linking `save_sync.c` must also link `sshd_save.c`.

## Tests

`bash sshd/tests/run_tests.sh` (Windows llvm-mingw clang via `sshd/tools/env.sh`, or Linux): protocol round-trip, loopback over UDP on 127.0.0.1 with the
this game's ports, host <-> client (discovery, HELLO/ACK, save upload, game-code mismatch refused), the sister game's peer refused, save merge, and whole sessions through a relay that can be cut (`test_savesync_session`: normal end, dropped link, crashed compute, both changed).

## Compute host in the game (Windows, `runtime/xr/xr_stream_win.c`)

`LARECOMP_SSHD_STREAM=host` (implies the stereo preview, `LARECOMP_SSHD_SBS=1`; needs NVENC: the NVIDIA driver + `work/deps-extra/include/nvEncodeAPI.h`, which is not committed;
without either the game plays on as the plain preview and logs why). Switches: `LARECOMP_SSHD_STREAM_TARGETS` (comma list of presence targets, default broadcast; tests use `127.0.0.1`),
`_FPS` (pairs/s cap, 60), `_MBPS` (40), `_FOV` (`eye` = the headset's own field, default; `off`; `<h>x<v>`; `_FOV_DEG` is the vertical field claimed
when the camera's is not known, 50), `LARECOMP_SSHD_UNITS_PER_M` (100), `_SPREAD_US`, `_DIR` (the host's work directory, default `stream_compute`),
`_NV_PRESET`, `_PNG=<dir>` (first pairs as PNG before NVENC). More switches: [docs/phone-host.md](../../docs/phone-host.md).

The stream is `STREAM_LAYOUT_SBS`: one H.265 picture, left eye then right, each eye the window texture's size (1280x720 -> 2560x720), `eye_mask` 3,
`meta.pose` = the head pose (headset tracking space) the pair was rendered with, `meta.pose_ts_ns` = the headset's POSE `t_ns` of it. The headset must send
POSEs (head valid) at its display rate, show each picture reprojected from `meta.pose` to its current pose, and send CONTROL KEYFRAME when its decoder
loses sync.

Test without a headset: `bash sshd/tools/build_fake_headset.sh`, start the game as host, then run the built `fake_headset` with `--addr 127.0.0.1:47821`
(input script `sshd/tests/input_newgame4_120.txt` for the 120 fps mode, `frame_rate = 120` in `skyrecomp.ini`).

# sshd/coop: co-op transport, session, rules and wire formats

The game-independent part of the co-op layer, in plain C11 (POSIX and Winsock through `../stream/net_shim.h`). The game side is in `runtime/coop/`. How to play:
[coop-together.md](../docs/coop-together.md).

Credit: the datagram tag, challenge cookie, presence flags and name rules come from the sister Breath of the Wild project's `coop_net.c`, which was ported from Savage Wind
Co-op (Revivedx/SavageWindRecomp, MIT, Copyright (c) 2026 Revivedx and the Savage Wind Recomp contributors); that line is kept in `coop_net.h`.

| File | What |
|---|---|
| `coop_net.[ch]` | Transport: one `CoopNet` per instance (no globals), one worker thread, two UDP sockets. Handshake, state, aux, pose and reliable event channels, presence, invite codes, names |
| `coop_session.[ch]` | Toasts, hooks, partner world id, game events |
| `coop_pair_core.[ch]`, `coop_pair.[ch]` | "Play together": who hosts, whom to join, when to retry (pure core + driver) |
| `sshd_wire.[ch]` | Player state (96 bytes), world id (12 bytes) |
| `sshd_flags.[ch]`, `sshd_story.[ch]`, `sshd_tables_builtin.c`, `data/` | Flag rules, story steps, rule tables ([design](../docs/coop-story-design.md)) |
| `sshd_share.[ch]`, `sshd_grant_fx.[ch]`, `sshd_keys.[ch]` | Bought things, what a given item also sets, small keys |
| `sshd_enemy.[ch]`, `sshd_together.[ch]` | Enemies, bosses, realms ([design](../docs/coop-enemies.md)) |
| `sshd_scenes.[ch]`, `sshd_doors.h`, `sshd_radar.h` | Scenes, doors, partner radar |
| `sshd_world_xfer.[ch]`, `sshd_world_net.[ch]`, `coop_join_save.[ch]` | World and personal records ([design](../docs/coop-world-save.md)) |

## Ports and magics

| | Value | The sister project's |
|---|---|---|
| session | UDP **47800** (`COOP_PORT_SESSION`), magic `SSCO` + a kind byte | 47000 |
| presence / LAN discovery | UDP **47801** (`COOP_PORT_PRESENCE`), magic `SSCP`, 64 bytes, game tag `SSHD` at offset 24 | 47001 |
| datagram tag | SipHash-2-4 under a key from the join code, with its own fixed keys | |
| protocol | `COOP_PROTOCOL` = 1 (bump on any wire change) | 106+ |

(The stream layer uses 47820/47821, the planner 47830.) Datagrams of the other game are dropped or refused (`COOP_REFUSE_GAME`); tested in `test_coop_session.c`.

## Session wire (little endian; `coop_net.c` is the reference)

`magic(4) | version(1) | kind(1) | flags(2) | session(8) | echo(8) | seq(4) | payload | tag(8)`. `session` is the sender's random id; a packet whose `echo` is not ours is
dropped. The tag's key comes from the join code (`""` = open room; a generated code is 8 Crockford base32 characters, key stretched by 2^20 hashes). Kinds: HELLO,
CHALLENGE, WELCOME, REFUSE, STATE, EVENT, PING, PONG, BYE, AUX (and POSE).

* **Handshake:** HELLO (game, build, wanted role, device id, name) -> CHALLENGE (cookie, smaller than the HELLO) -> HELLO with cookie -> WELCOME or REFUSE (game,
  protocol, build, full, role taken). One guest; a silent one (5 s) gives its place away; the same address restarting takes it back. `lan_only` admits only private ranges.
* **State:** `coop_net_send_state()`, one datagram, newest wins.
* **Aux:** `coop_net_send_aux()`, a second unreliable channel with its own sequence, queued in order (enemy snapshots).
* **Pose:** up to 30 KB split into 1000-byte datagrams; a message with a lost piece is dropped.
* **Events:** `coop_net_send_event()`, reliable and ordered, up to 8 unacknowledged, resent every 40 ms.
* **Presence:** every second, broadcast unless `no_broadcast`, plus `presence_to[]`.
* **Invite code:** `SSHD-XXXX-XXXX-XXXX-XXXX-XXXX` = IPv4 + port + 40-bit join code + CRC-8, Crockford base32.

## Event types

| Types | Use |
|---|---|
| 1..63 | transport / session (`COOP_EV_WORLD`) |
| 64..71 | flags, grants, wallet, resync, step, owned items, adventure, purse |
| 72, 73 | keys, door swing |
| 74..77 | shared items (hold, marks, buy, ack) |
| 80..83 | enemies (own, hit, dead, drop) |
| 96..100 (to 111) | world / record transfer |
| 112..114 | bosses and realms |
| 128..132 | scenes |

## Player state (`sshd_wire.h`, version 1, 96 bytes)

Role, flags (ground, Loftwing, sword drawn, dead, VR, cutscene), sword state, frame, stage name, room, layer, position, facing, velocity, animation id (opaque), held item,
health, Loftwing position and rotation, stamina. The decoder rejects another version, NaN / inf, unknown values, a bad stage name and health above max.

## Not ported

IPv6 address book, STUN, UPnP, compression, more than two players, voice. So there is no internet play: the invite code carries an address, but the port must be reachable.

## Tests

`bash sshd/tests/run_tests.sh` (ports 47800-47819 on 127.0.0.1): wire, units, session, pairing, and one test per rules module. Not tested: a host noticing a guest that
vanished without BYE.

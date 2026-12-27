# Pose replay: the partner's Link, drawn from the partner's bones

The visible partner is **your game's own draws of Link, issued again with the partner's bone matrices**. Each player's Link is animated by their own game. No second
actor, no heap, no events. Enemies and physics do not see the partner ([coop-enemies.md](coop-enemies.md)).

Ported from `TrofishDotRPM/SkyRecomp` (MIT, Copyright (c) Apolinario-coder and contributors; same game build `d824d4b1...`), credit in `sshd/PORTED.md` and the file
headers. The wire format, codec, registry, budget, skin hook and loopback test are new.

## Switches

| Variable | Meaning |
|---|---|
| `LARECOMP_COOP_AVATAR` | unset or `replay` (default with co-op); `zelda`, `fairy` / `1`, `link2` / `zelda-link`: an old body instead ([partner-avatar.md](partner-avatar.md)); `none` |
| `LARECOMP_COOP_POSE_HZ` / `_KBIT` / `_DEAD` | 25 / 100 / 3 |
| `LARECOMP_COOP_POSE_TINT=r,g,b,strength` | tint the partner |
| `LARECOMP_COOP_POSE_LOG` | seconds between statistics lines (5) |
| `LARECOMP_COOP_POSE_LOOP=<right>,<forward>` | one instance: your own pose is played back as the partner (`_LOOP_LOSS=<percent>`) |
| `LARECOMP_COOP_POSE_DUMP=<file>:<after s>:<for s>` | dump poses for `sshd/tests/pose_bench.c` |
| `LARECOMP_COOP_TEST=1` | trace the draw recognition |

## Files

`runtime/coop/coop_pose.[ch]` (capture, registry, codec, ring), `runtime/nvn/vulkan/exec_pose.inc` (renderer half), `coop_pose_net.c` (rates, statistics),
`sshd/coop/coop_net.[ch]` (`COOP_K_POSE`: up to 30 KB split into 1000-byte datagrams), `sshd/tests/test_coop_pose.c`, `pose_bench.c`, `pose_peer.c`.

## How it works

* **Which draws are Link's.** Skinned draws (constant-buffer mask 0xd8) or one-bone pieces (0x18 with depth writes) whose first bone is within 250 units of Link and
  whose mesh is his or is carried by him (`coop_carried.h`). A part is named by vertex count, kind and mesh position, the same on every machine.
* **Capture.** View-space bones are converted with the game's camera matrix (`main+0x5b30e78`), made relative to his feet and yaw. Identical matrices are shared:
  1,717 slots of 15 parts are 430-440 bones. Parts keep a fixed order, and one not drawn for 20 s is marked gone, so the layout (and keyframes) stay still.
* **Replay.** For each of your own draws of his parts, the renderer copies the bone buffer, fills it from a ring of poses 100 ms behind, applies the partner's
  hidden flags and draws again. Stereo and multiview use the same call. An open hand stands in for a gripping one.
* **World.** A pose carries a hash of stage and room and is shown only in the same place. No pose for 1.5 s: the partner is not drawn.
* Close-up faces are not sent ([zelda-skin.md](zelda-skin.md#close-ups-in-story-scenes)).

## Wire (`POSE`)

Header 35 bytes: flags, seq, base seq, ack, time, feet, world, layout id, yaw, epochs. Then a bit stream: layout when changed, reference table when new, hidden flags,
and per bone one of: unchanged; delta rotation and translation; general 3x3 change; whole bone.

* **Deltas are against what the partner has acknowledged**, so a lost message costs nothing later. Keyframes (~11 KB) only on layout change, join and every 30 s.
* The delta rotation is computed closed loop, so rounding never accumulates. Small changes (under 3 steps) are not sent.
* **Reference bones:** the sender learns which earlier bone moves alike and sends each change as the difference (3x smaller).
* Idle: a heartbeat every 400 ms. Over budget: a wider dead band and fewer messages.

## Skin hook

`coop_pose_set_skin_hook(&(CoopPoseSkinHook){ begin, end })`. `begin` sees each partner draw (vertices, tag, rigid, hidden, kind, bones, textures) and may skip it,
tint it, swap a texture, or give another vertex buffer (not exercised). Render thread, 15-30 calls a frame. `coop_skin.c` uses it for the [Zelda look](zelda-skin.md).

## Measured

* Bandwidth while moving: median about 100 kbit/s, peaks 240; idle 20-50 (Red Magic). Delay: 100 ms plus half the round trip plus up to one message interval.
* Red Magic over Wi-Fi with a PC: 60 fps on the phone, 1-7 ms round trip, no bad messages. At 10 % loss 90 % of messages still decode.
* PC frame rate showed no measurable cost.

## Known limits

* Bandwidth does not drop to tens of kbit/s while moving; that needs parent-relative bones.
* No partner shadow for plain Link, no Loftwing, and no partner when your own Link is not drawn (first person without a body).
* A partner's sword or item that your game is not drawing is not shown; two different swords are not drawn properly.
* The game's camera is not in Link's draws: if `main+0x5b30e78` moves in another build, capture breaks.

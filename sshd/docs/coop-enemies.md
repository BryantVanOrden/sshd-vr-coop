# Co-op enemies, bosses and Silent Realms

The partner is a drawn pose with no actor, so it can hit nothing on your device and nothing can hit it. Enemies and hits are therefore synced as data.

Code: enemies `sshd/coop/sshd_enemy.[ch]` + `runtime/coop/coop_enemy.c`; bosses, mini-bosses, realms `sshd/coop/sshd_together.[ch]` + `runtime/coop/coop_together.c`,
`coop_boss.c`, `coop_miniroom.c`, `coop_realm.c`. Tests: `test_sshd_enemy.c`, `test_sshd_together.c`.

The enemy approach uses measured offsets, the profile table and the target override from TrofishDotRPM/SkyRecomp (MIT, same build). Defeat flags as kills follow
ss-coop (CC0).

## Settings

Menu "Share enemies" (`coop_enemies`, on). `LARECOMP_COOP_ENEMY=0|log|1`, `LARECOMP_COOP_ENEMY_DEATH=state` (default) `|remove|fx|stateall|cycle`,
`LARECOMP_COOP_ENEMY_ANIM=drive` (default for Bokoblins) `|log|off|driveall`, `LARECOMP_COOP_ENEMY_LOG=<n>`. Boss and realm switches are on the
[entry page](coop-together.md#settings-menu-multiplayer-in-vr-hold-the-left-x-button).

## Ordinary enemies

Each device runs every enemy its stage loads. **One player owns each enemy.** The owner's copy runs its AI; the other's is a **puppet**: still running its own update (so it
animates and can be hit), pulled 25 % a frame toward the owner's copy when over 25 units off and set on it over 200.

* The host owns everything at first. Ownership passes to the partner when they are nearer by 300 units, within 3000, not more than once in 2 s, and not while the enemy was hurt in the last 1.5 s.
* **Claim by hit:** if your Link hurts a puppet (health drop, or a slingshot stun), you claim it (`OWN` + `HIT`). The hit reaction has already happened on your device, so
  no damage is injected anywhere.
* Races: newer epoch wins; same epoch, hit beats nearness; then the host.
* **Health only goes down**, so both players' hits add up.
* **Death** sends `DEAD`. Persistent kills are the enemy flag, already shared.
* **Aim:** for an enemy nearer the partner, Link's position copies are moved to the partner's place for that one update, then restored.
* **Damage is per device:** an enemy hurts only the Link that is really there. The puppet plays the same attack at the same place, so nobody is hurt by an attack that is
  not on their screen.
* **Not shared:** boss stages and Silent Realms (below), enemy types not in the table (boss parts, projectiles), enemies without a usable health or a unique key, and any
  enemy while the partner is elsewhere.

**Identity.** Both load the same layout. The key hashes profile, room (+0x17c), placement id (+0x136), params2 (+0x12c) and spawn cell (+0x120, 64 units). On different
stage layers, an enemy that is the only living one of its profile, room and cell on both sides is matched by those.

**Wire.** Snapshots on an unreliable channel (`COOP_K_AUX`), 28 bytes per enemy, up to 8 per datagram, every 66 ms within 4000 units of either player (a few KB/s). The
puppet shows the owner 100 ms late. Reliable events: `OWN` 80, `HIT` 81, `DEAD` 82, `DROP` 83.

**Loot.** Each player gets their own drop. If the other copy dies by itself, it drops its own. If it has to be removed, the killer's device reports the new item actors
(profile 641) near the death and the other spawns the same ones, once each.

**Death on the other screen.** A Bokoblin dies in `dAcEbc_c::StateID_Fail`, not in its hurt state; the copy is put there the way the game does it (state manager +0x1928,
`[+0x20] = id`, vtable slot 14, or slot 5 which does all three steps), and the game finishes it: smoke, sound, drop, flag. Other types have no known death state: the
copy stands still until the owner's is gone, then gets the game's smoke and sound (`main+0x49c668` with effect only; effect 0x2cd, sound 0x4ba). `stateall` also tries
death states found by code scan for other classes (not run).

**AI state.** Snapshots carry a hash of the state name, the same on PC and phone. A Bokoblin puppet is driven into the owner's attack or hurt state after 200 ms of
difference (agreement about 95 %). State names are confirmed for Bokoblin, Deku Baba, Guay and Octorok.

### Addresses (1.0.0, `main+`)

| Field | Offset |
|---|---|
| profile id / lifecycle / delete request | actor +0x10 / +0x12 / +0x13 |
| rotation (3 x s16) / position | +0x13c / +0x144 |
| health (u16) | +0x42e |
| actor list node; execute | +0x40; vtable slot 6 |
| Link position copies (aim override) | +0x144, +0x1b0, +0x1bc, +0x1c8, +0x3d48, +0x4124, +0x4140, +0x6654, +0x6660, +0x6678, +0x67d4; model +0x200..+0x220; global `main+0x1829a30` |

Health seen: Deku Baba 12 (Skyview) or 4 (Faron), Skulltula 8 (made by code, not synced), Walltula 1, Octorok 255, Bokoblin 12 (16 for one variant), Guay 1.

## Bosses, mini-bosses and Silent Realms

**Each device keeps its own complete copy of the fight or realm. Only small facts cross, and nothing waits for the partner.** Cutscenes, defeat, Heart Container and exit
are the game's own on each device. The two copies are not frame-identical; what is shared is what decides the outcome. Each side announces its three switches (`HELLO`),
and a kind is in force only if both have it on.

Events: `HELLO` 112, `REALM` 113 (TEAR / SYNC / LEFT), `BOSS` 114 (HP / DEAD / SYNC).

### Bosses

Every boss derives `dAcEnBase_c` (health u16 at +0x42e). When my boss's health drops, the partner's copy of the same boss is lowered to it, and the reverse.

* **A shared hit never takes a boss below 1.** The last blow is struck on your own copy, so the game's real death runs for each player. Writing 0 from outside could leave
  an AI that never notices. If the partner kills theirs first you get "Partner's boss is down: finish yours".
* **Phases.** A refill from half health or less to at least 3/4 starts a new epoch. A hit from a later phase than yours puts your boss at the floor of 1 ("one hit on yours")
  and the partner's new-phase health is applied when you get there.
* Boss actors are tracked in any stage (Ghirahim 3 is in `F403`, the Imprisoned in `F401`, Levias in `F023`).

| Boss (profile) | Damage sharing |
|---|---|
| Ghirahim 1 (403) | proven with real sword hits, both phases, to defeat and exit |
| Scaldera (169) | proven, including a real defeat (below) |
| Ghirahim 2 (404), Koloktos (413), Tentalus body (195), Dreadfuse (171) | damage proven with written health |
| Ghirahim 3 | later phases (407, 408) shared; the first (406) is per player |
| Moldarach (332), Demise (333), the Imprisoned (166), Levias' parasite (184) | per player: health is not at +0x42e (or is rewritten every frame) |

For the per-player ones, the partner's win flags are [held until your own win](coop-story-design.md#flags-that-wait-for-your-own-win). Nothing in co-op ever moves the
partner to another stage. How they could be shared later: Moldarach counts hits per claw (byte +0x13 of each claw struct); Demise keeps his real count elsewhere than +0x42e.

**Scaldera's rules** (read from `dAcBvd_c`). Bomb flowers knock him down; in `FireAttack` sub-phase 2 (inhale) he sucks a bomb in, then `Eat` -> `Damage` opens the eye,
the only place a sword counts (4 each). Health is floored at 12 until the "last stand" byte +0x53ee is set, so he cannot be killed by writing health. `Dead` sets dungeon
flag #2, story #1102 and scene #36 (the Heart Container). The exit is the door at the top of the slope. Alone and in co-op he was defeated by the game's own rules with a
test autopilot (`LARECOMP_CPROBE=1 LARECOMP_CPROBE_AUTO=1`: teleports, bomb refills, placed bombs); nobody played it by hand. Each player feeds their own copy a bomb.
Because "beaten" flags are shared, the second player's exit can unlock while their own Scaldera still stands at 1.

### Mini-boss rooms

A mini-boss room is flags, not a state machine: the enemy, an `ALLDIE_TAG` (profile 630) that sets a flag when none is left, `SW_TAG`s that turn flags into others, a
door (202) and a chest (488, born opened if its own scene flag is set).

| Piece | Rule | Why |
|---|---|---|
| the enemy | shared (enemy sharing, or boss damage with the floor) | |
| the tag's flag | per player | shared, two games whose copies differ would set and clear it for ever |
| "room cleared" and the door | shared | |
| the chest | per player, including its own scene flag (learned when it rises with the chest flag; `LARECOMP_COOP_LEARN`) | shared, the partner's chest was born empty |

| Mini-boss | Where | Status |
|---|---|---|
| Stalfos (Skyview), Lizalfos pair (Earth Temple) | `D100` room 10, `D200` room 3 | proven, including a late player and each opening their own chest |
| Stalmaster (Ancient Cistern) | `D101` room 10 | proven with a caveat: a written 0 does not hold (he heals next frame); the tag stays per player |
| Scervo (Sandship) | `D301` room 15, layer 2 | damage proven; defeat only with the `Dead` state driven, not by sword |
| Dreadfuse and the Sky Keep room | `D003_6`, `D003_0` | damage / enemy sharing tracked; no kill made |
| three Stalfos (Skyview, second visit) | `B100` layer 3 | not shared |

### Silent Realms

Stages `S000`..`S300`. The **tears** are shared: each is keyed like an enemy; when one is taken, the partner's copy of the actor is removed and their counter goes up
through the game's own setter. SYNC resends them to a player who comes in later or was caught. The timer, the water, the Guardians and being caught are per player:
ending the other's trial for one slip would mean forcing a stage change at an arbitrary moment.

#### How a trial ends

The gate (`dAcOWarp_c`, profile 522) sees counter 500 >= 15, then waits for gate +0x126d, which only the **tear item's own pick-up code** sets; and the HUD only answers
when the 15th tear reached it by a pick-up. So **the counter is never written to 15**. The partner's tears take it to 14 at most; the last is a real tear made on your
own Link (the game's actor creation), made again every 2.5 s of free time until the game counts it. Then the finish, exit walk, reward (item 68, 20, 138 or 180) and
story flag (206..209) are all the game's own. Each player's gate runs separately.

Edge cases: both taking the last tear at once works; a partner who leaves at 14 leaves the last tear in your world; a count one too high ends the trial with a tear left
over, which is better than a player who can never finish.

Proven in the Faron trial on two PC instances, both roles, and with the partner dropping at 14. Not run: the other three trials, a headset, a trial played by hand, a
Guardian catch near the end. A tear counter falling from 3 to 0 after about 150 s was seen twice and never explained.

## Test hooks

`LARECOMP_COOP_ENEMY_GOTO`, `_TEST`, `_NOHANDOVER=1`, `_TESTDROP=1`, `_DEATHSHOTS=1`; `LARECOMP_COOP_TOG_PROBE=1`, `_GOTO=<frames>,<tear|tearlast|end|siren|fruit|boss>[,<dist>]`,
`_HIT=<frames>,<n>[,<every>]`, `_END`, `_KILLSTATE=<Class>,<State>`, `_QUIT_AT`, `_STOP_AT`; `LARECOMP_CPROBE=1`, `LARECOMP_CPROBE_CMD=<file>`
(`runtime/hle/combat_probe.c`). Starting a fight quickly: `EVENT_TAG` boxes start boss fights (Scaldera: `B200` room 10, at 700 7300 -21100); for Ghirahim 1 load `B100`
entrance 2 with `LARECOMP_AUTOLOAD_LAYER=1`. Pad facts: hold ZR and the right stick for the wheel (slingshot south, bombs up-right); an overhand bomb throw is the right
stick held up, then ZR.

## Known limits

* Only Bokoblins play their own death on the other screen; other types vanish with smoke.
* Puppets run their own AI, so attack timing can differ slightly.
* A player on the Game Over screen runs no enemy updates; events wait until play resumes.
* Keese and Chuchu were never met in tests.
* Slingshot stun and bomb kills claim correctly (seen on a phone host with a PC guest).

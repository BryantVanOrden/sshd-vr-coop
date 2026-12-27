# Co-op: two players in one adventure

One player hosts, one joins. One plays **Link**, the other **Zelda**: a Zelda look on a second Link, so both have the full move set. Each device runs its own
complete game. Only facts cross the network: poses, story and switch flags, enemy health, items, rupees. Nothing waits on the partner for long.

This is the entry page. The design is in the pages under [Design pages](#design-pages).

## Before you start

* Two devices with the game, on the **same Wi-Fi / LAN**. Both must run the **same build**. A host on another protocol version is not listed.
* The host listens on **UDP 47800** and announces itself on **UDP 47801**. With a firewall on (Windows), allow both inbound for the game.
* There is no internet play: no NAT traversal, and host names are not resolved (dotted IPv4 only).

## Host and join

**Headset start screen** (`runtime/ui/start_menu.mm`). Cards: Continue, Play alone, Host a game, Join a game, Settings.

* **Host a game:** pick Link or Zelda, then a save (or New game). The partner can join at any time.
* **Join a game:** games found on the Wi-Fi are listed. If yours is not, type the host's address (for example `192.168.1.20`). Then pick Link or Zelda (the other
  character than the host's is preselected; the same one is allowed) and which game to play:
  * **Take the host's place in the story:** the host's world is copied to you and your own items stay yours. It goes to a separate folder, not over your own save.
  * **Or play on your own save:** pick one below.
* **Continue** repeats the last choice. A guest's waiting page joins by itself as soon as the host's game is up; "Start now" plays without waiting.

**PC and phone start screen:** the Multiplayer page has "Host and play", the list of games, and "Join by address". Joining there always fetches the host's world. It asks
for a player name first. The host stores each guest's own items under that **name**.

**Without the menus:** `LARECOMP_COOP=host` or `LARECOMP_COOP=join:<ip>[:port]`, `LARECOMP_COOP_ROLE=link|zelda`.

## What is shared and what is per player

| Thing | Rule |
|---|---|
| Main story | One shared world, but each player plays the main-story scenes themselves. A flag from a partner who is further on waits until you have played that part ([story steps](coop-story-design.md#story-steps)) |
| Side quests, Goddess Cubes, map names | Shared at once |
| Quest rewards | Both get them |
| Key items, swords and upgrades | Both |
| Heart pieces and containers, pouch slots, wallets, shields, bottles, medals, seed / arrow / bomb bags, bug nets | Both get the thing, each in their own pouch. Current hearts, durability and contents are each player's own |
| Shop purchases | Paid once from the shared wallet; both get it (potions and ammunition only if there is room) |
| Rupees | One shared wallet |
| Chests, pick-ups, Gratitude Crystal pick-ups | Each player opens or picks up their own |
| Doors, switches, "room cleared" flags | Shared, with limits for a player who is behind ([objects](coop-objects.md)) |
| Small keys | Each game keeps its own count, worked out from both players' keys and its open doors ([small keys](coop-objects.md#small-keys)) |
| Blocks, carts, pots, boulders | Not shared: each player moves their own |
| Bug and treasure counts, cutscenes seen | Per player |
| Drops from enemies | Each player gets their own drop |

Items, flags and rupees pass only between two games of **one adventure**. Two files within 4 story steps of each other are marked as one adventure when they first meet, and
stay one at any distance. Files further apart that were never marked share nothing until both choose "This is our shared adventure", or one joins the other.

## Scenes and talks

With "Scenes together" on, when one player starts a story scene or a talk with a story character, the other joins the same one if they are in the same area, room and
story step. Text boxes advance together (either presses). The one who started it answers questions. A skip needs both (the starter's goes through alone after 10 s).
Small talk is only offered: press + to join, from within 7 m. Shops are each player's own. Details: [coop-scenes.md](coop-scenes.md).

## Fights

* Ordinary enemies are shared: either player's hits count and a kill is a kill for both ([coop-enemies.md](coop-enemies.md)).

### Bosses

* Each player plays their own copy of the boss, with their own cutscenes, ending and Heart Container. Damage counts on both.
* A shared hit never takes a boss below 1 health: each player strikes their own last blow.
* Moldarach, the Imprisoned, Levias' parasite and Demise do not share damage; Ghirahim 3 only in part. If your partner wins one of these first, that win is held back from you until you win yours
  ("Wait for my own boss fights").

### Mini-boss rooms

The mini-boss is shared. The "all enemies dead" flag and the chest are per player; the cleared room and its door are shared.

### Silent Realms

Both can be in the same realm. A tear either takes counts for both. The timer, the water and the Guardians are each player's own, and a player who is caught is sent back alone.

The design of the three: [coop-enemies.md](coop-enemies.md#bosses-mini-bosses-and-silent-realms).

## Playing apart

* **No tether.** One can be in the Sky while the other is in Faron. Flags of another area wait until you get there.
* **Catching up:** menu, Multiplayer, **Join ... here** (your partner's name) reloads your game with the partner's world as of their last save. You keep your own items as of your last save.
* **Playing alone later:** each device keeps a copy of the partner's last save. If it is further than your own game, Play alone asks which one to go on with.
  Shared items you missed are given to you ([coop-world-save.md](coop-world-save.md#playing-alone-for-a-while)).
* Really separate games are separate saves ("New game").

## Settings (menu, Multiplayer; in VR hold the left X button)

| Row | ini key | Default |
|---|---|---|
| Your name, Appear as (Link / Zelda) | | |
| Partner on the HUD / Radar size | `coop_hud_partner` / `coop_radar_size` | on / auto (35 % in VR, 100 % flat) |
| Share enemies | `coop_enemies` (`LARECOMP_COOP_ENEMY=0`) | on |
| Bosses together | `coop_bosses` | on |
| Mini-bosses together | `coop_minibosses` | on |
| Silent Realms together | `coop_realms` | on |
| Scenes together | `coop_scenes` (`LARECOMP_COOP_SCENES=0`) | on |
| Wait for my own boss fights | `coop_boss_wait` (`LARECOMP_COOP_BOSS_WAIT=0`) | on |

Bosses, mini-bosses, realms and scenes need the switch on for **both** players. `LARECOMP_COOP_TOGETHER=0` turns off the first three (`=log` only probes);
`LARECOMP_COOP_TOG_MODES` is their bit mask (1 bosses, 2 mini-bosses, 4 realms). The VR menu also has "Show my real arms to my partner" (`vr_coop_arms`, on;
[coop-real-arms.md](coop-real-arms.md)).

In a session the page also shows **Status**, **Sharing** (whether progress is passing right now, and if not, why), "This is our shared adventure" (only when needed) and
`Join <partner> here`.

Other variables: `LARECOMP_COOP_NAME`, `LARECOMP_COOP_PORT`, `LARECOMP_COOP_CODE` (join code of the room, ini `coop_code`), `LARECOMP_COOP_BIND`,
`LARECOMP_COOP_PRESENCE=0` (no announcing or discovery), `LARECOMP_SAVE_DIR`, `LARECOMP_COOP_SHARE_ITEMS=0`, `LARECOMP_COOP_STORY_HOLD=0`.

## Known limits

* A talk that both players are in and that costs or gives rupees may count twice. Shops are not affected.
* The gate of the eye puzzle may close again after re-entering the room (not checked).
* A partner who only stands near a talk does not hear it.
* Two different swords: the partner's is not drawn properly.
* There is no "warp to partner" and no reviving: a player who falls gets the game's own Game Over.
* A save cannot be made on the partner's side: "Join" and the kept copy use the partner's last save.
* Most shared fights were tested with scripted input and test aids, not played by hand. Each design page says what was seen.

## Design pages

| Page | What |
|---|---|
| [coop-story-design.md](coop-story-design.md) | Story steps, flags, items, rupees, shops |
| [coop-world-save.md](coop-world-save.md) | Whose save holds what, joining, playing alone |
| [coop-scenes.md](coop-scenes.md) | Scenes and talks together |
| [coop-enemies.md](coop-enemies.md) | Enemies, bosses, mini-boss rooms, Silent Realms |
| [coop-objects.md](coop-objects.md) | Doors, switches, blocks, small keys |
| [coop-pose-replay.md](coop-pose-replay.md), [coop-real-arms.md](coop-real-arms.md) | Drawing the partner |
| [zelda-skin.md](zelda-skin.md) | The Zelda look |
| [partner-avatar.md](partner-avatar.md) | Actor spawning, the Zelda NPC, the second-Link experiment |
| [coop-cross-machine.md](coop-cross-machine.md) | PC host with a phone guest from the command line |
| [sshd/coop/README.md](../coop/README.md) | Transport and wire format |

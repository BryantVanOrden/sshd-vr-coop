# Treadmills over Wi-Fi: the PC reads them, the headsets run the game

The game runs well on the headsets themselves, so the PC that the KAT Walk receivers are plugged into only reads them and sends each headset its own
player's walking. Streaming the game stays an option (the PC then reads the treadmill itself).

## Use

1. On the PC: build the program once (`bash sshd/tools/build_treadmill_link.sh`), then double-click `Treadmills.cmd` and leave the window open.
2. On the headsets: nothing. The game looks for the PC on the Wi-Fi by itself.
3. Which treadmill: "Your treadmill" in the VR / Play together tab. "Automatic" is the player's own one (host = player 1, the one who joins = player 2),
   or a free one while theirs is unplugged. "Off" stops the headset from looking. "Take the treadmill" gets it from another game on the PC.

## Whose treadmill is whose

Set on the PC and on each headset (in `sshd.env`):

    SSHD_KAT_PEOPLE="<serial>:<player 1|2>:<run speed>:<dash speed>:<use step rate 0|1>,..."
    SSHD_KAT_PEOPLE="C3RA00000001:1:3.5:4.5:0,C3RA00000002:2:1.3:2.5:1"

Speeds are in KAT Gateway's units; 0 = the default (run 3.5, dash 4.5). Step rate 1 is for short, quick steps: feet that slide less in a run than in a
walk. Without the variable every treadmill is used by the first player who asks, and the run / dash speed sliders in the settings give the speeds.

| other variables | meaning |
|---|---|
| `LARECOMP_KAT_LINK=0` / `1` / `<ip[:port]>` | on the game's side: never use the link / use it also on a PC / use the PC at that address |
| `LARECOMP_KAT_PLAYER=1|2` | which player this device is |
| `LARECOMP_KAT_SERIAL=<serial>` | which treadmill |
| `LARECOMP_KAT=0` | no treadmill |

## How it works

`sshd/kat/kat_link.c` (both ends, UDP 47840), `sshd/tools/treadmill_link/main.c` (the PC program), `runtime/hle/kat_sshd.c` (the game's end). The headset
broadcasts HELLO once a second; the PC answers with STATE 60 times a second. The speeds sent are the treadmill's; the run / dash calibration is applied on
the headset by serial, so it follows the treadmill. Only home-network addresses are answered.

| what happens | what the player gets |
|---|---|
| packets missing up to 0.3 s | the last speed holds |
| 0.3 to 1 s | Link stands |
| longer, PC program closed, treadmill unplugged with none free | the left stick walks |
| it comes back | the treadmill again, by itself |

Before a co-op room is joined each headset only guesses it is player 1; a player known for certain never loses their own treadmill to a guess. The PC
program holds a treadmill (with the claim files that the sister Breath of the Wild project also uses) only while a headset uses it.

## Tested, and not

* `sshd/tests/test_kat_link.c`: who gets which, gaps, unplug / replug, restart of the PC program, broken packets, over real sockets on one machine.
* A PC with two real treadmills and two stand-in headsets: found by broadcast, each got its own.
* A Quest 3 over real Wi-Fi: walk 250, run 600, backward 118 units a second, steady, 60 fps; with the PC program ended, the stick again.
* Not tested: a person walking, two headsets at once.

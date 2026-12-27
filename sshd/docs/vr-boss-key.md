# The boss door's key puzzle by hand

Turn the key with your right hand. A small copy of the lock and key floats at your left hand.

## Use

* Hold A and turn your hand: the key turns one to one. Letting go and grabbing again turns further.
* Near the right position (18 degrees) it snaps in place and the controller buzzes.
* Push the key hand forward (or toward the other hand) to put it in, or press A. B cancels, ZR turns the key back.

| Setting / env | Meaning |
|---|---|
| `vr_key_mini` / `LARECOMP_SSHD_KEY_MINI` | the small copy (on); `_KEY_MINI_SCALE`, `_KEY_MINI_GAP` |
| `LARECOMP_SSHD_KEY_HAND=left` | the other hand turns (the buzz stays right) |
| `LARECOMP_SSHD_KEY=0` | all off |
| `LARECOMP_SSHD_KEY_LOG=1` | log |

## State

| Temple | Door type | Result (scripted hands) |
|---|---|---|
| Skyview | 0 | solved and entered |
| Earth Temple | 1 | solved and entered |
| Lanayru Mining Facility | 2 | untested |
| Ancient Cistern | 3 | solved, but not walked through (the script could not enter there, with or without the puzzle) |
| Fire Sanctuary | 4 | solved and entered |
| Sandship | 5 | untested |

In co-op the puzzle runs on the player at the lock; only the game's door flags are shared.

## How it works

Code: `runtime/xr/xr_bosskey.c`, `xr_bosskey_math.h` (test `sshd/tests/test_bosskey.c`), `runtime/nvn/vulkan/exec_bosskey.inc`. Addresses: Switch 1.0.0, offsets from main. The CorrectKey state is wrapped and the key's turn is written after the game's own frame: M = F^-1 D F M0 (D = the hand's turn since the grab, F = the key's frame).

| What | Where |
|---|---|
| door | `dAcOdoorBoss_c` (actor 204); "is it locked" 0x798dc8; state CorrectKey execute 0x78e7fc (Link in action 0x8c) |
| door type | `u32 door+0xc & 0x3f` |
| sub-state | `door+0x1434`: 0 idle, 1 held, 2 fits, 3 going in, 4 turning back |
| key's turn M | 3x4 at `door+0x10f8`; updated at 0x7947b0 while held |
| fit test | 0x794360: both axes within 10 degrees; snap angles to `door+0x13c6` |
| start turn / axes / thresholds | 0x1823cc0 / 0x1823ce4, 0x1823d2c / 0x1823d74, 0x1823d8c, per type |
| key's matrix | model `door+0x6e8` (3x4 at +0x18), made by 0x799bc4, door yaw `door+0x13e` |

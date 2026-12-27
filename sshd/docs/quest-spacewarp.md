# Quest frame generation: Application SpaceWarp

**Built, measured on the Quest 3, off by default.** VR menu > Picture > "Smooth motion (SpaceWarp)" turns it on while playing (`xr_spacewarp = 1`; `LARECOMP_SSHD_XR_SPACEWARP=0|1` wins). The compositor's sharpening of the eye layer is on by default in VR (`xr_layer_filter = 4`).

## Switches

| ini / env (`LARECOMP_SSHD_` + ) | Meaning |
|---|---|
| `xr_spacewarp`, `XR_SPACEWARP` | on / off (default off) |
| `xr_layer_filter`, `XR_LAYER_FILTER` | compositor filter: 1 supersampling, 2 quality SS, 4 sharpening, 8 quality sharpening |
| `XR_SW_GOV=0` | stay on whatever the frame time |
| `XR_SW_OBJECTS=0` | camera vectors only (A/B) |
| `XR_SW_HUD=0` | the HUD keeps the scene's vectors |
| `XR_SW_TOL` | depth tolerance of a visible fragment (0.03) |
| `XR_SW_ALLMOVE=1`, `XR_SW_TEST_MV=<x>,<y>`, `XR_SW_DUMP=<dir>[:<n>]` | tests |
| `SPEED_LOG=1` | Link's ground speed against the clock |
| `LARECOMP_XR_PACE=<n>` | one game frame per n display frames |

The log reports every 10 s: `[spacewarp] submitted frames /s`, `[spacewarp] governor: on | OFF`, `[appsw] per frame:`.

## What it does

`XR_FB_space_warp`: the game shows a new picture every second display frame (36 a second at 72 Hz) with a motion-vector image and a depth image; the compositor makes the frames between. The vectors are per object:

| Pixel | Vector |
|---|---|
| static world | from depth and the two frames' cameras (each eye's `P * V`) |
| moving opaque things (Link, partner, enemies, held items, hands) | the draw is drawn again with its vertex program in a "motion" variant, run with last frame's constants and this frame's |
| HUD | zero (head-fixed) |
| particles, water, glass | not redrawn: the vector behind them |

One low-resolution multiview pass per game frame (420x440 per eye, RGBA16F + D32). Every opaque main-camera draw is recorded (about 470 in Skyloft); a draw whose model matrix equals last frame's counts as static. A jump of over 4 m is "not the same object". Draws that read textures in the vertex stage, instanced tinted runs and rebuilt index buffers are not recorded.

* **Pacing.** The frame thread waits inside its frame for the game's next one, so the runtime paces to every second display frame.
* **Governor.** Needs each game frame within 27.8 ms. Over 94 % of that for 24 frames: off; under 80 % for 100 frames: on again.
* **Game speed** follows real time down to 30 fps, so 36 fps runs at full speed.

Code: `runtime/xr/xr.c`, `runtime/nvn/vulkan/exec_motion.inc`, `runtime/nvn/maxwell/translate.c` (`ShaderKey.motion`), hooks in `exec.c` and `device.c`. No third-party code.

Conventions measured on the Quest 3: the vector is current NDC minus previous NDC, x right, y **up**; depth is the game's reverse depth, `nearZ` (depth 0) = 10000 m, `farZ` (depth 1) = 0.01 m.

## Measured (Quest 3, 72 Hz, 1280x720 per eye)

| Scene | Without | With |
|---|---|---|
| Skyloft plaza, first person | 33-36 fps | governor off (the game needs 28-30 ms) |
| Faron Woods, third person | 43-44 fps | 36 game, 72 shown, 0 stale, GPU 63 % |
| Faron, 1536x864 | 53 fps, GPU 85 % | 36 / 72, GPU 77 % |
| Skyview Temple | 52-53 fps | 36 / 72, 0 stale, GPU 67 % |
| Skyview at 90 Hz | 52 fps | governor off (half of 90 not reached) |

Pass cost: CPU 0.5-1.7 ms. With the [render thread](render-thread.md) on, the plaza also holds 36 / 72 with SpaceWarp.

## Compositor features

| Feature | Verdict |
|---|---|
| sharpening | on: clearly sharper, +0.2 ms of compositor time |
| fixed foveation | not built: the game renders its own targets and the eye image is a copy |
| higher eye resolution | not changed; `LARECOMP_XR_RES=1536x864` is safe with SpaceWarp on, 1920x1080 saturates the GPU |
| positional timewarp (`LARECOMP_SSHD_XR_DEPTH=1`) | off (cost about 10 % and was judged worse on a head) |
| 90 Hz | no: 72 Hz stays (`LARECOMP_XR_HZ` overrides) |
| MSAA | not built: later passes sample the scene targets; SMAA stays |

## Why it is off by default

* Nobody has judged it through the lenses. Captures show no tearing in slow turns, but a still cannot show judder; one fast camera spin showed a ragged edge at a depth step.
* In the heaviest places the game is too slow for half rate, so it only helps where 40+ fps already run, and trades real frames for made ones.
* With it on, the runtime also does its own positional timewarp from our depth.
* The head is predicted two display periods further ahead.

Not checked: the Quest 3S, the z component of the vectors. A camera cut or the first frame after a pause is flagged as skipped; late frames are not.

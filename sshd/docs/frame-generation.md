# Motion vectors, FSR 3 temporal upscaling and frame generation (PC)

FSR 3 and frame generation are off unless set. (With the DLSS bridge present, DLAA is the default upscaler: [dlss.md](dlss.md).)
Flat PC only; not used in VR.

## Use

Fetch AMD's signed DLLs once: `bash sshd/tools/fetch_fidelityfx.sh` (SDK v2.4.0; headers are MIT and in git, the DLLs are under AMD's binary licence, see
`third_party/fidelityfx/README.md`).

| ini | env | values |
|---|---|---|
| `upscaler` | `LARECOMP_SSHD_UPSCALER` | `fsr3` (temporal; `fsr1`, `nis`, `bilinear` as before), `dlss` |
| `frame_generation` | `LARECOMP_SSHD_FRAMEGEN` | `off` (default), `fsr3`, `dlss` |
| | `LARECOMP_SSHD_MV_DEBUG=1` | motion vectors as colour over the picture (hue = direction, brightness = pixels) |
| | `LARECOMP_SSHD_TEMPORAL_LOG=1` | GPU ms of the motion pass and the upscale, every 120 runs |
| | `LARECOMP_SSHD_FSR3_DEBUG=1` | FidelityFX debug checking (`[fsr3]` messages) |

FSR 3 takes the game's `resolution` setting (for example `resolution = 50%`) as render size and the window as display size. Frame generation needs the game
image to fill the window (no black bars) and a high-refresh display: on a 60 Hz display with vsync the game is halved to 30 fps.

## How it works

Code: `runtime/nvn/vulkan/motion.c`, `fsr3.cpp` (backend), `temporal.h` (backend-neutral interface).

1. **Jitter.** Halton (2, 3), `8 * (display / render)^2` phases, added to the main camera's projection only (`P[0][2] -= nx`, `P[1][2] -= ny`). The HUD and
   post chain are not jittered.
2. **Motion vectors.** At the first HUD draw, one fullscreen pass rebuilds each point from depth with the unjittered inverse projection and projects it with
   last frame's `P * V`. Sky (depth 0) counts as very far. Camera cuts (60 m in a frame or more than 37 degrees) and gaps of more than 3 presents reset.
3. **Upscale.** HUD-less colour, depth and vectors in; a display-size `R16G16B16A16_SFLOAT` image out (inverted infinite depth, sRGB colour).
4. **Sharp HUD.** At present, every pixel whose 3x3 neighbourhood differs between the finished game image and the HUD-less copy takes the ordinary EASU / RCAS
   upscale; every other pixel takes the FSR 3 picture. Fades fall back to the old path by themselves.
5. **Frame generation.** The HUD-less scene is given as `HUDLessColor`, so the SDK re-composites the HUD. No SDK swapchain: the interpolated image goes onto a
   second acquired window image and is presented before the real frame, with FIFO present mode.

**Interface for other backends** (`temporal.h`), once per frame: HUD-less colour (RGBA8 gamma, render size), depth (R32F, reverse infinite,
`d = near / view distance`), motion vectors (RG16F, pixels, `mv = prev_pos - cur_pos`, +x right, +y towards higher rows), jitter in pixels, near / FOV /
units-to-metres (0.01), frame time, reset flag; all images in `VK_IMAGE_LAYOUT_GENERAL`. A backend is a `TemporalBackend` table.

## Measured (RTX 4070 SUPER shared with other jobs, so about +-50 %; 1280x720 to 2560x1440)

| step | GPU ms |
|---|---|
| motion vectors + depth and scene copy | 0.05-0.11 |
| FSR 3 upscale | 0.9-2.6 (typical 1.7) |
| frame interpolation | about 2.5 |

With `LARECOMP_VK_PRESENT=immediate` (no vsync, tearing, a throughput test) 60 game fps were shown as 120 images a second for 330 s. Frame N reaches the
screen one refresh later with frame generation (about +8 ms at 120 Hz plus the interpolation; estimated, not measured). Not checked on a 120 Hz display.

## Known limits

* Moving objects (Link, enemies, particles) carry the camera's motion only. Per-object vectors would need a re-draw of the skinned geometry with two frames'
  bones. There is no reactive mask; fast sword swings and particles can ghost.
* Stereo, Quest and Android are not covered here. The headset's motion vectors are a separate thing: [quest-spacewarp.md](quest-spacewarp.md).
* The output size changes when the game crops (some intro cuts), which recreates the contexts.
* No menu entries for these settings.

# A phone as the stream host (Red Magic to headset)

The flat Android app can be the host that the PC otherwise is: the phone runs the game, renders one picture per eye and streams it to a headset. This page
also holds the measurements of streaming to a Quest from a phone and from a PC.

## Use

**Phone (host):** install the flat APK (`com.sshdquest.flat`). In `<data>/sshd.env` (push it with adb, then `chmod 666`, or the app silently shows the
start screen):

    LARECOMP_SSHD_STREAM=host

In `skyrecomp.ini`: `frame_rate = 120`, `aspect = original`. Keep the phone on power, the screen on and the app in the foreground (the stream stops when the
app goes to the background).

**PC (host):** `LARECOMP_SSHD_STREAM=host`. Build with `work/deps-extra/include/nvEncodeAPI.h`, otherwise there is no encoder.

**Headset (client),** `sshd.env` of `com.sshdquest.quest`:

    LARECOMP_SSHD_STREAM=client
    LARECOMP_SSHD_STREAM_HOST=<host ip>

Use one access point on 5 or 6 GHz. Ports: UDP 47820 (presence) and 47821 (session).

| host variable | meaning |
|---|---|
| `LARECOMP_SSHD_STREAM_EYE_H` | phone: lines per eye (default 720; lower, e.g. 540, for a higher rate) |
| `LARECOMP_SSHD_STREAM_MBPS`, `_FPS` | bit rate cap, frame rate |
| `LARECOMP_SSHD_STREAM_RANGE` | 1 full (default), 2 limited |
| `LARECOMP_SSHD_STREAM_CODEC_NAME`, `_KEY_SECS`, `_TARGETS` | encoder name, key frame period, presence unicast targets |
| `LARECOMP_SSHD_MV=0` | PC: no multiview (each eye every second frame) |
| `LARECOMP_SSHD_STREAM_FOV` | `eye` (default: the headset's field) / `off` (the game's own) / `<h>x<v>`; `_FOV_SCALE` (default 1) |
| `LARECOMP_SSHD_STREAM_PREDICT` | `auto` (default) / `0` / `<ms>`; `_PREDICT_EXTRA_MS` |
| `LARECOMP_SSHD_STREAM_OVERSCAN_K`, `_OVERSCAN_MAX` | wider field while the head turns (up to 30 deg a side) |
| `LARECOMP_SSHD_HEAD_GAME=1` | the head also turns the game camera |

| client variable | meaning |
|---|---|
| `LARECOMP_SSHD_STREAM_HZ` | display rate (default: 120 Hz for 60 pairs/s, 90 for 30 / 45) |
| `LARECOMP_SSHD_STREAM_SINK=surface` | the plain Surface path instead of the GPU sink |
| `LARECOMP_SSHD_STREAM_WARP=0` | no depth warp; `_WARP_GRID` (default 128), `_WARP_RATIO`, `_WARP_TEST` |
| `LARECOMP_SSHD_STREAM_COLOR=full709` / `limited709` | force the decoder colour keys (default: what the stream says) |

## How it works

The game renders one frame per eye; each pair is encoded as HEVC and sent over SSVT. The client's POSEs set the eye cameras, its buttons and sticks go to
the game pad, and game audio goes back as Opus.

`runtime/xr/xr_stream_win.c` is the host on both systems. With `SSHD_STREAM_HOST` (CMake, flat flavor) it builds for Android, and
`runtime/xr/xr_stream_android.c` replaces NVENC: the pair is blitted side by side into a Vulkan swapchain on the input surface of an NDK `AMediaCodec`
(`c2.qti.hevc.encoder`, CBR, low latency, 60 fps, key frame every 2 s and on request). There is no CPU readback.

* **Multiview (PC):** both eyes are the two layers of one game frame, so the pair rate is the game rate.
* **Field of view:** the headset sends its eye fields (`STREAM_OP_FOV_L / _R`), the game camera is widened to them, and each picture carries the field the
  camera really drew.
* **Prediction and overscan:** the headset reports pose age and black-edge share once a second (`STREAM_OP_LATENCY`); the host turns the pose ahead by the
  latency and widens the field with the turn rate. (Method from the sister Breath of the Wild project.)
* **Client:** a GPU sink (decoded planes to RGBA by shader, so each layer carries exactly its pose) and a depth-mesh warp from a grey depth strip under the
  picture, redrawn every display frame from the current head pose.
* A picture with no pose (the host is in a flat menu or cutscene) is shown at the current head pose.
* **Haptics:** `xr_stream_haptic(hand, amp, freq, ms)` exists, but the game's vibration calls are inert in this port;
  `LARECOMP_SSHD_STREAM_HAPTIC_TEST=1` sends a test pulse.

Things the encoder needs on the phone: its surface demands at least 34 swapchain images (about 250 MB at 2560x720), and the colour range must be set to
FULL, or black comes out as 16. The phone's encoder reports no colour matrix; colours looked right.

## Test without wearing the headset

`adb shell am broadcast -a com.oculus.vrpowermanager.prox_close` keeps a Quest awake (undo with `automation_disable`); `adb exec-out screencap -p` shows
both eyes. `LARECOMP_SSHD_XR_FAKEHEAD=yaw-sweep|pitch-sweep|move-sweep` (`_FAKE_PERIOD_S`) and `LARECOMP_SSHD_XR_FAKE_YAW_RATE=<deg/s>` send a moving head;
`LARECOMP_SSHD_XRCTL_SCRIPT=<file>` (`_DELAY_S`, `_LOOP`) sends scripted Touch input; `LARECOMP_SSHD_STREAM_GHOST=1` measures ghosting (costs about 22 ms
of CPU a picture, so its runs give no latency numbers). `LARECOMP_SSHD_VIEW_FORCE=play` on the host forces the world view. `sshd/tests/fake_headset.c` is a
PC client (`--addr <ip>:47821 --secs 600 --out <dir>`).

## Measured (nobody wore a headset in any of these runs)

**Phone host** (Red Magic 10 Pro, Adreno 830, 2560x720, 40 Mbit/s cap, PC test client over Wi-Fi):

* Light scene: 58.4 pairs/s of 60 sent, 0 lost, pose to complete picture p50 41 ms / p95 48 ms; audio 0 lost, A/V offset 10-30 ms.
* Ten minutes: 8,873 pictures, 0 lost, 28 Mbit/s mean, audio 599.9 s with 0 lost. In a heavy cutscene (30 fps also without a client): 15 pairs/s,
  132 ms. Thermal status stayed at "none", battery 34 to 36 C.
* Streaming costs roughly 20-30 % of the game frame rate in light scenes (no clean A/B).

**To a Quest 3S** (Surface sink, no warp):

| host | game | pairs/s | lost | pose to picture p50 / p95 / p99 | decode p50 / p95 | bit rate |
|---|---|---|---|---|---|---|
| PC (NVENC), light scene | 60 fps | 30 (before multiview) | 0 in 140 s | 77 / 95 / 111 ms | 5.4 / 6.3 ms | 10-15 Mbit/s |
| Red Magic, heavy scene | 40-47 fps | 22 | 0 in 210 s | 119 / 138 / 150 ms | 10.2 / 11.5 ms | 37 Mbit/s |

Head tracking with a swept head, and the scripted controller input, reached both hosts.

**PC host with multiview, over loopback** (no Wi-Fi, no decoder): Link's room (21,700 draws): 60.0 fps, 57-58 pairs/s, 33 Mbit/s, 0 lost, host pose arrived
to sent 18.9 / 27.3 ms (p50 / p95), pose to complete picture 16-26 ms p50. The picture is 0.4 ms off its pose stamp. A light scene ran 650 s with 0 lost.

**PC host to a Quest 3** (120 Hz, multiview, 2560x720 plus a 192-row depth strip, Link's room):

| | Surface sink, no warp | GPU sink + depth warp |
|---|---|---|
| pairs/s, loss | 57.6, 0 | 55.3, 0 in 10.8 min |
| pose to picture p50 / p95 (the warp shows it from the current pose) | 23.3 / 40.6 ms | 28.5-36.3 / 44-46 ms |
| decode p50 / p95 | 5.5 / 5.9 ms | 6.3 / 7.8 ms |
| black edge at 300 deg/s, as submitted | 1.29 % average | 0.00 % |
| ghost luma error, head moving | 2.4 | 0.7 |

A warp grid of 256 cost 4.7-6 ms a draw; 128 costs 1.3-1.7 ms. In the 10 minute run audio lost nothing and headset PSS stayed at 120 MB.

## Known limits

* Nobody has worn a headset on a stream: real head, real Touch controllers, comfort and the look of the warp are untested.
* A phone gives 22-30 pairs/s in heavy scenes.
* The picture is soft: the camera draws about 138 x 112 deg into 1280x720 per eye, about 2.4 pixels per degree (a Quest 3S shows about 20).
  `_FOV_SCALE=0.8` trades the edges for sharpness.
* The HUD is part of the picture, there is no settings entry, H.264 is not offered, and there is no rate above 60 pairs/s.
* The fake headset's "A/V offset" drifts with the game's frame-rate shortfall (audio clock against wall time, not lip sync).

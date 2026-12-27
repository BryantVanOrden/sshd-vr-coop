# The render thread

The game thread records the game's commands; a second thread translates them, draws and presents. On the Quest 3 this took Skyloft from 35 to 55 fps and Faron from 44 to the 60 cap.

`LARECOMP_RENDER_THREAD=1|0`. Default: on in the Quest app, off elsewhere. Off, one thread does everything, as before.

| Env (`LARECOMP_` + ) | Meaning |
|---|---|
| `RENDER_THREAD_LATE_START=0` | start the next game frame at once (more latency) |
| `RENDER_THREAD_RELATCH=0` | no head re-latch |
| `RENDER_THREAD_RECOVER=0` | no stall recovery |
| `RENDER_THREAD_CHECK=1\|2` | find hook code that breaks the rule below |
| `RENDER_THREAD_TEST_DELAY`, `_TEST_STALL=<from>[:<to>]`, `XR_TEST_DROP_RELEASE` | fault injection |
| `RT_PROBE=<n>`, `RT_PROBE_CHECK=0` | timing probe |

Code: `runtime/nvn/render_thread.{c,h}`, `runtime/nvn/objects.c`, `vulkan/device.c` (`backend_present` in two halves), `runtime/xr/xr_stereo.c`, `runtime/nvn/rt_probe.c`.

## 1. Why it is legal

The game records one main command list per frame and submits it at the end; command memory, constants and vertex data are double-buffered and guarded by fences. It was written for a GPU that runs up to a frame behind. With the render thread the fences are honest, so game logic of frame N+1 runs beside the drawing of frame N.

## 2. How it works

* **Queue** (`rthr_post`): command lists, present, fences, texture and program registrations and frees, in order. Some calls wait for it to run empty. Rare paths use `rthr_pause()` / `rthr_resume()`.
* **Fences:** `NvnSync` counts recorded and executed fences; a wait waits for the execution, then the GPU submission.
* **Pacing:** at most one frame queued; the game thread starts late enough to finish as the render thread becomes free.
* **Head re-latch:** when the render thread starts a frame it takes the newest head sample for the eye transforms and submitted poses; the frame is submitted with the pose it was drawn with.

## 3. The rule for hook code

Code called from the draw path (`exec.c`, `exec_pose.inc`, `exec_motion.inc`, `xr_eye`, `xr_hud`, `xr_body`, `zelda_skin`, pose replay, the Vulkan half of present) runs on the render thread while the game thread is a frame ahead.

1. **It must not read the game's memory** (Link, camera, flags), except what the draw points at. Read on the game thread with `rthr_capture(fn)` and hand it over.
2. **It must not share a static with game-thread code**, except through a shared pair:
   ```c
   static struct { float cam_pos[3]; bool running; } g_fp_down[2];   // [0] the game thread's copy, [1] the render thread's
   RTHR_SHARE_CTOR(g_fp_down, false)                                 // false: game -> render ("down"); true: render -> game ("up")
   #define FD (g_fp_down[rthr_side()])                               // every use, on either thread, goes through this
   ```
   A "down" pair takes effect when the queued item starts; an "up" pair arrives one frame later (`rthr_feedback`, `rthr_feedback_lag()`).
3. Atomics do not make it right: they stop torn reads, not wrong frames.
4. With the switch off, a pair is one struct and captures are never called.

Finding a miss:

* `RENDER_THREAD_CHECK=1` logs each direct game-memory read from the render thread that goes through `rd32` / `rd64` (or `rthr_live`); a raw cast is invisible to it.
* `=2` (Android / Linux) runs in lockstep and records which statics each thread writes. `python -I sshd/tools/rthr_check.py <log> <unstripped libmain.so> --allow sshd/docs/render-thread-reviewed.txt` lists unreviewed ones. Run it after touching hook code; pair each or add it to the reviewed file with the reason. It names statics by 16-byte granule.

## 4. Measured (Quest 3, same APK)

| Scene | Off | On |
|---|---|---|
| Skyloft plaza | 35-36 | 54-56 |
| Skyloft lake | 35 | 52.5 |
| Faron Woods | 44 | 59.7 |
| plaza with SpaceWarp | 33-35, governor off | 36 locked |

Pose age at display in the plaza: 81 ms off, 74 on, 65 with SpaceWarp. Boot frames are pixel-identical on and off; an 11.5-minute new game with co-op loopback ran without hangs. After 10 minutes: CPU 70-72 C, no thermal throttling.

## Known limits

* **A rare stall, cause not found** (seen twice): from a stage load on, every swapchain wait takes 100 ms or more, and the headset's system log says the compositor refuses the app's frames. It points at the headset runtime. Recovery: after 3 slow waits totalling 500 ms the render thread goes off (`[rthr] RECOVERY`) and returns after 200 quick waits, at most 3 times a session.
* While the overlay menu is open the game thread waits for each present.
* Present and submit are assumed to come from one thread. The exit path does not wait for the render thread.
* The Zelda skin's caches still have first-use races. Sleep / wake of the headset was not tested.

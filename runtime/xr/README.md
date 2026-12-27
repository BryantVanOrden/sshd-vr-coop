# runtime/xr: the VR code (OpenXR)

Built with CMake `SKY_XR=ON` (Gradle flavor `quest`, package `com.sshdquest.quest`). Without it, the OpenXR session code (`xr.c`) is not compiled. Much of the stereo and first-person code is platform neutral and also runs in the PC side-by-side preview (`LARECOMP_SSHD_SBS=1`) and the stream host. Playing: [quest-start.md](../../sshd/docs/quest-start.md).

## Files

| Files | Role |
|---|---|
| `xr.c`, `xr.h`, `xr_vrmath.h`, `xr_gpugov.h` | OpenXR instance, session, swapchains, frame thread, layers, pacing |
| `xr_stereo.c`, `xr_eye.c`, `xr_fov.c`, `xr_head.c`, `camscan.c` | per-eye camera `P * E`, game field of view, head into the game camera |
| `xr_view.c` | which view: stereo, flat screen, cutscene |
| `xr_comfort.c`, `xr_hudpanel.c`, `xr_hud.c` | where 2D things go; HUD |
| `xr_quest_input.c`, `xr_controls.c` | Touch controllers to Joy-Con pad and motion |
| `xr_firstperson.c`, `xr_body.c`, `xr_arms.c`, `xr_solid.c`, `xr_climb.h`, `xr_rope.h` | first person |
| `xr_aim.c`, `xr_throw.h`, `xr_item_axis.h`, `xr_bosskey.c`, `xr_fx.c`, `xr_chase.c`, `xr_lock.c` | aiming, items, puzzles, Loftwing |
| `xr_client*.{c,inc}` | headset as a stream client |
| `xr_stream_win.c`, `xr_stream_android.c`, `xr_stream_audio.c` | the stream host |

Related: [views and controls](../../sshd/docs/vr-views-controls.md), [first person](../../sshd/docs/first-person.md), [aiming](../../sshd/docs/vr-aim.md), [sword](../../sshd/docs/vr-sword.md), [multiview](../../sshd/docs/multiview-port-map.md), [SpaceWarp](../../sshd/docs/quest-spacewarp.md), [render thread](../../sshd/docs/render-thread.md), [streaming](../../docs/phone-host.md).

## Modes

The Quest build is stereo VR with no configuration. Settings come from `skyrecomp.ini`; `<data>/sshd.env` holds environment lines, which win.

| Env | Meaning |
|---|---|
| `LARECOMP_SSHD_XR_MODE=stereo\|screen` | stereo (default on Quest) or one virtual screen |
| `LARECOMP_SSHD_PRESET=quest_vr\|none` | the preset below (also implies stereo) or none |
| `LARECOMP_XR=0` | flat window path even in the quest flavor |
| `LARECOMP_XR_SCREEN=head\|world` (`xr_head_locked`) | screen mode: head- or world-locked |
| `LARECOMP_XR_RES`, `LARECOMP_XR_SCREEN_RES` | eye images (1280x720), flat screen (1920x1080) |
| `LARECOMP_XR_HZ`, `LARECOMP_XR_LEAD` | display rate (72), head prediction |

### Quest VR preset `quest_vr` (`runtime/paths.c`)

Applied whenever the mode is stereo; anything already set wins.

| Value | Why |
|---|---|
| `LARECOMP_SSHD_MV=1` | both eyes from one game frame |
| `LARECOMP_SSHD_XR_DEPTH=0` | the depth layer costs about 10 % |
| `LARECOMP_SSHD_XR_FOV=eye`, `_XR_FIT=1` | game camera covers both eyes; each eye image is its own asymmetric field |
| `antialias = smaa` | unless the ini has the key |
| Quest only: `_COMFORT_HUD_H_DEG=24`, `_V_DEG=17`, `_HUD_LOW=0`, `_XR_HUDQUAD=0`, `LARECOMP_XR_LEAD=2` | HUD in the eye images, so the HUD sliders act on it |

HD textures turn on when `packs/quest` exists, and the sharpening filter is set (`settings.c`).

## Start-up and screen mode

`xr_init()` runs before Vulkan; the instance and device are created through OpenXR (`XR_KHR_vulkan_enable2`). The game draws into a ring of images that is copied to the OpenXR swapchain (game bytes are already gamma-encoded). `vkQueueSubmit2` is wrapped with a lock shared with the OpenXR calls, because the session shares the renderer's queue. The frame thread runs `xrWaitFrame` / `xrEndFrame`; the game never waits for the display. If a step fails, the flat window path is used and the log says which (`OpenXR unavailable:`, tags `skyxr` and `SkyRecomp`). The screen is 16:9, 2.5 m away; the system recenter places it again.

## Stereo

* The frame thread locates head and eyes each display frame and submits a projection layer; each view carries the pose and field its image was drawn with, so the compositor reprojects.
* Yaw and pitch go into the game camera (culling follows; `LARECOMP_SSHD_XR_HEAD_GAME=0` = render side only); roll, position and eye offset go into `E`, applied as `P * E`. 100 game units per metre (`LARECOMP_SSHD_XR_UNITS_PER_M`).
* Menus, map, title, loading and videos use a flat screen (`xr_view_wants_flat`).
* **Field of view.** The game camera (about 92 x 60 degrees) is narrower than an eye (94 x 99), and what is outside is culled. `runtime/quality.c` (from the `LookAtCamera` hook) widens `dCamera_c.mView.mFov` (+0xd8) before the projection and culling frustum are built. Each eye's projection is then sheared and scaled (`P * S`, also in vfx.c and motion.c) to that eye's asymmetric field. Flat use: `game_fov = <h>x<v>` / `LARECOMP_GAME_FOV`; `LARECOMP_SSHD_XR_FOV=<h>x<v>`, `_FOV_SCALE`, `LARECOMP_SSHD_XR_FIT=0` (symmetric).

### Eye check

* Checking the eye pair: `LARECOMP_SSHD_XR_EYEDUMP=<dir>[:<present>]` and `sshd/tools/eyecheck.py`. The left / right framing difference seen in lens screenshots is the headset's asymmetric field, not a fault.

### Testing without a person

* Test without a head: `LARECOMP_SSHD_XR_FAKEHEAD=yaw-sweep|pitch-sweep|move-sweep`, `LARECOMP_SSHD_XR_HEAD_LEVEL=1[,<yaw>,<pitch>]`.
* Test without hands: `LARECOMP_SSHD_XR_TOUCH_FAKE`, `LARECOMP_SSHD_XRCTL_SCRIPT`, or `<data>/xrdrive.txt` (synthetic controllers while it exists; format in `xr_quest_input.c`; delete it afterwards). `LARECOMP_SAVE_PICK_BASE=<folder>` points the save question at test folders.

Controllers: `xr_quest_input.c` syncs the `oculus/touch_controller` actions, builds a pose message and runs `xr_controls`. Nothing is written to the pad while no controller is active. `LARECOMP_SSHD_XR_TOUCH=0` off, `_PAD_OVERLAY=1` keeps the on-screen pad.

## 2D things are sized by angle (`xr_comfort.{h,c}`)

The corners of an eye image are hard to see, so nothing 2D is sized as a share of it.

| Kind | Used for | Default |
|---|---|---|
| `XC_SCREEN` | menus, map, title, cutscene screen, loading | 60 degrees wide, about 2.5 m |
| `XC_OVERLAY` | our own menus, keyboard, radar | same box |
| `XC_HUD` | third-person HUD panel | within +-25 horizontal, +-18 vertical degrees, hung low (first person: smaller, `vr_hud_scale`) |

`LARECOMP_SSHD_COMFORT=0`, `_COMFORT_SCREEN_DEG`, `_COMFORT_OVERLAY_DEG`, `_COMFORT_HUD_H_DEG` / `_V_DEG` (half angles), `_COMFORT_HUD_LOW`. The PC preview takes the Quest 3's field (`LARECOMP_SSHD_LENS_FOV="l,r,u,d"`, `_LENS_MASK=1`, `_LENS_MASK_N`). The numbers follow the Quest 3 lens field (54 out, 40 in, 44 up, 55 down).

The flat screen renders at full 1920x1080; eye frames use an eye-sized corner of the window image.

## Streaming

A PC (or phone) runs the game and the headset shows it. Setup and measured numbers: [phone-host.md](../../docs/phone-host.md).

### Host

`LARECOMP_SSHD_STREAM=host`, with `LARECOMP_SSHD_HEAD_GAME=1` recommended (PC builds need NVENC's `nvEncodeAPI.h`). It draws multiview by itself (`LARECOMP_SSHD_MV=0`: two-frame) and fits each eye to the headset's field. `LARECOMP_SSHD_STREAM_FOV=off`, `_PREDICT=0`, `_OVERSCAN_MAX=0` turn the extras off.

* A client that sends `STREAM_CAP_FLAT` gets flat screens as one mono picture at 1920x1080 on a quad (`LARECOMP_SSHD_STREAM_FLAT=0`: pairs).
* The HUD is drawn back into both eyes as a head-locked inset (`LARECOMP_SSHD_STREAM_HUD_INSET=0`). Our overlay menus are not in the stream.

### Headset as client

`LARECOMP_SSHD_STREAM=client`, or `stream_client = 1` and `stream_host = <ip[:port]>`, or the start menu's "Play from a PC or phone". No game files are needed on the headset. If it cannot start, the normal flavor starts.

* It takes `LARECOMP_SSHD_STREAM_HOST` / `stream_host` (port 47821), else the first compatible host announced by broadcast (UDP 47820). Wi-Fi access point isolation blocks that.
* Every display frame it sends head, eyes and controllers, and shows the newest picture: H.265 decoded by MediaCodec into an Android-surface swapchain, submitted with the host's render pose so the compositor reprojects (rotation only). Lost frames freeze until the next key frame.
* Also: `LARECOMP_SSHD_IPD_UM`, `LARECOMP_SSHD_STREAM_NAME`, `_STREAM_META_LAG_MS` (4), `_STREAM_COLOR`.
* Test: `LARECOMP_SSHD_XR_FAKEHEAD` (client only; also `level`), `_XR_FAKE_YAW_RATE`, `_XRCTL_SCRIPT`, host `_STREAM_HAPTIC_TEST=1`, `sshd/tests/out/fake_headset.exe`.

Controllers are mapped on the host by `xr_controls` (same table as standalone). The pad is released when the session ends, the headset pauses, or no pose arrives for 0.5 s.

**Motion on a host** (`LARECOMP_SSHD_JOYDUAL`; on by itself after a headset with tracked hands, remembered as `stream_hands`; the host restarts once for its first such headset). `q_switch = Ci * (conj(ref_yaw) * q_xr) * Cq`, Cq = -90 degrees about x (Switch (x, y, z) = XR (x, -z, y)); angular velocity in rotations per second, XR (a, b, c) to Switch (a, -c, b). Invalid poses report "at rest". When the host switches the game to motion controls, the game's card waits for Y; the host presses it within 10 s while Link stands still, at most 3 times.

Not done: GPU decode path and depth-mesh warp (ghosting when the head moves sideways), waiting panel, d-pad.

## Credits

The OpenXR shell, vector math, decoder and several designs started from the sister Breath of the Wild project (its `runtime/xr/` and `runtime/platform/android_codec`, `android_decode`), rewritten and trimmed here.

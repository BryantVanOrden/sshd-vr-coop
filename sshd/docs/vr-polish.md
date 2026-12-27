# VR: HUD panel, skinned meshes, Loftwing chase camera

## HUD on its own panel (`runtime/xr/xr_hudpanel.c`)

SSHD draws the HUD into the 3D picture, in a last pass with a centred orthographic projection. Two ways to show it in stereo:

* **Panel** (PC preview, stream): the HUD draws are redirected to a transparent image and composited per eye at a set distance. Alpha is kept (premultiplied), and a pane that samples the picture behind it is skipped.
* **In the eye images** (the Quest preset): each HUD draw is shifted and scaled per eye (`xr_hud.c`). HUD scale, height, raise and depth settings act on this.

| Env (`LARECOMP_SSHD_` + ) | Meaning |
|---|---|
| `HUD_PANEL=0` | no panel: the in-eye way |
| `HUD_DEPTH_M` / `HUD_SCALE` / `HUD_DROP` | 1.75 m / 0.85 / 0.075 of the eye height below centre |
| `XR_HUDQUAD` | 1 = the headset shows the panel as an OpenXR quad layer (head-locked; `_HUDLOCK=world`, `_XR_HUD_DEG` width). The Quest preset sets 0 |
| `HUD_EYE_SCALE`, `_Y`, `HUD_EYE_UP` | in-eye HUD (settings `vr_hud_scale`, `vr_hud_tall`, `vr_hud_up`) |
| `HUD_TEXT_SCALE=1` / `HUD_TEXT_WIDE` | old text size / width factor |

In the in-eye way, corner groups and the action prompt are drawn 1.5 high about their own anchor so text reads better. A world marker inside a corner group's area is scaled with it. A full-screen fade drawn after the first HUD draw lands on the panel only. The co-op radar is held inside the comfort box.

A consumer of the panel must call `xr_hudpanel_set_consumer(true)`, else the HUD stays in the eye images. `xr_hud_image()` returns the RGBA8 image (premultiplied, rows flipped: lower-left origin; use array layer 0 under multiview) and `xr_hud_panel_layout()` where to hang it. Copy it with one blit to a scratch image plus one raw copy: a row-by-row flip copy stalled the Adreno driver.

## First-person body: how SSHD draws skinned meshes

Skinning is rigid: vertex attribute 0 is one u32 bone index (NVN format 0xb, stride 40; attribute 1 the position), and vertex constant buffer slot 3 is the model's palette of 3x4 row-major matrices already multiplied by the main camera's view. `LARECOMP_SSHD_BODY_LOG=<frame>` dumps the draws, `LARECOMP_SSHD_FP_LOG=<frame>` the hide decisions. What is hidden: [first-person.md](first-person.md).

## Loftwing chase camera (`runtime/xr/xr_chase.c`)

While riding (`mCurrentAction` at Link+0x468 == 0x8A), in stereo the camera sits behind and above Link (position = Link - heading x 650 + 220 up, looking 1000 ahead), level, following the direction of travel at most 100 deg/s. The head turns on top. The bird's roll is ignored.

| Env | Meaning |
|---|---|
| `LARECOMP_SSHD_LOFTWING=chase\|screen\|game` | default chase; flat screen; the game's camera |
| `LARECOMP_SSHD_CHASE_DIST` / `_HEIGHT` / `_AHEAD` | tuning |
| `LARECOMP_SSHD_CHASE_LOG=1`, `_FORCE_LOFTWING=1` | log; test without a bird |

The camera was tested by forcing the riding state on the ground; it has no recorded test in real flight.

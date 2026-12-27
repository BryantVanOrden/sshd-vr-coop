# VR picture quality: anti-aliasing, visual stack, under water

## Recommendations

* **Quest:** `antialias = smaa` (on by default in VR; about 0.3 ms). There is no temporal AA on the headset (FSR 3 and DLSS load Windows libraries).
* **PC preview / stream host** at eye resolution: `upscaler = fsr3` at native render size, about 2 ms for both eyes. DLSS with `dlss_quality = dlaa` also works per eye but cost about 1.5 times as much here.
* Cheap option: `ssaa = 1.5`. Its cost grows with scene size; do not combine with temporal AA.

## Temporal AA per eye (`runtime/nvn/vulkan/motion.c`)

Each eye has its own history: camera `P * E * V` (so motion vectors are exact for the static world), Halton jitter per eye, a depth / motion pass reading that eye's layer, two FSR 3 contexts or DLSS viewports 0 / 1. In alternate-frame stereo one eye runs per present; on a multiview frame that is not clean the right eye's history is reset. Frame generation is off in stereo.

Measured on an RTX 4070 SUPER, 1280x720 per eye, one indoor room: FSR 3 native AA 1.7-2.8 ms for both eyes, SMAA 0.2-0.4 ms, DLAA about 3.3 ms; all held 60 fps.

## Visual stack under multiview (`vfx.c`)

Effects run once per eye layer, with per-eye history and matrices; `visual = balanced` cost about 0.65-1.0 ms. Known look problems (also in flat play): `balanced` over-sharpens menus, and its contact shadows leave dotted blotches on floors. Lower `vfx_sharpen` before using it in VR.

## Under water

Under water the game lays a copy of the scene back with a wavy full-screen quad (fragment program `ac087a3e8a968efc`) using a centred ortho, which the in-eye HUD rule would shrink (a second small picture in each eye). In stereo that quad keeps its own matrices (`exec.c screen_warp_skip`). `LARECOMP_SSHD_SCREEN_WARP=0` leaves the wave out. It is drawn when the game's third-person camera is below a water surface, not while wading or swimming on top. Any other HUD-matrix draw that samples the scene is logged once as `[warp-unknown]`.

To dump eye pictures: `LARECOMP_SSHD_XR_EYEDUMP=<dir>:<present>[,<present>...]`.

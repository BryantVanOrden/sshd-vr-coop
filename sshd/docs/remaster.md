# PC remaster look

The aim: Skyward Sword HD looking like a modern remaster on the PC, true to its painted art. Details of each effect: [visual-stack.md](visual-stack.md),
[visual-options.md](visual-options.md), [dlss.md](dlss.md).

## On by default on the PC

| what | default | setting |
|---|---|---|
| anisotropic filtering | 16x | `aniso` |
| anti-aliasing | SMAA (DLAA when the DLSS bridge is present) | `antialias`, `upscaler` |
| visual stack | preset `max`: full-res GTAO, clarity grade, CAS 0.45, contact shadows, half-res GI (0.6), aerial haze, god rays | `visual`; off in VR, the stereo preview and as stream host unless asked |
| actor draw distance | x2.5 (`mCullingDistance` scaled in `dAcObjBase_c::preDraw`) | `draw_distance` / `LARECOMP_DRAW_DISTANCE` |
| grass fade distance | follows the draw distance | `LARECOMP_GRASS_DIST` |
| projected-shadow textures | x4 (64 to 256 px) | `shadow_res` (up to 8) |

An older settings file is moved to these defaults once (`remaster_v1`).

Off by default: ray-query shadows (`vfx_shadows = rt`; stair-stepped edges from the depth mesh, even with the 3x3 blur), reflections
(`vfx_reflections = 1`; the mask takes flat floors such as cobbles and steps for water), `ssaa`, DLSS frame generation (it forces an immediate present and
needs a focused window; worth it on a 120 Hz display).

## How it is tuned

* Grade: local contrast 0.22, curve 0.20, vibrance saturation 1.12, split tone 0.35 (cool shadows, warm lights), vignette 0.10. Stronger clarity
  amplified the chroma noise of 4K texture packs into blotches.
* Sun: `vfx_sun` is a fixed default, Skyloft's key light, world (0.60, 0.53, 0.60), about 32 degrees up. Other areas have other light directions.
  `LARECOMP_VFX_LIGHTSCAN=<present>,...` searches the draws' constant buffers for them.
* `atmo.frag`: haze fades the distance to pale sky blue (warmer towards the sun); god rays march 32 taps towards the sun through the sky. Keys `vfx_haze`,
  `vfx_rays`; env `LARECOMP_VFX_HAZE_K`, `_HAZE_START`, `_HAZE_DENS`, `LARECOMP_VFX_RAYS_K`.
* Grass: `GrassModelData::draw(radius, fade distance, matrix)` is main+0xe7cf28; a hook scales the fade distance.
* A/B inside one run: `LARECOMP_VFX_SCHED="<frame>:<state>,..."` (frames after the autoload's T0). State 0 = everything off, 8 = the configured stack,
  12 / 13 / 14 = rays / haze / both, `20+n` = `LARECOMP_VFX_VAR<n>="key=value,..."` (keys: gtao grade sharpen shadows refl gi quality rays haze gtao_k gi_k
  refl_k shadow_k rays_k haze_k haze_start haze_dens clar curve sat vign tone shadow_len shadow_dark ao_r sunx suny sunz).
* `LARECOMP_SHOT_T0=<frames>` saves the game image at those frames (`_WIN=1`: also the window picture).

## Measured: PC (RTX 4070 SUPER, 2560x1440, Skyloft plaza, GPU ms per frame)

| effect | ms |
|---|---|
| GTAO full-res, quality 2 | 2.80 |
| clarity grade | 0.32 |
| contact shadows | 0.36 |
| GI (half-res, accumulated) | 0.35 |
| CAS, haze, god rays | about 0.1 each |
| preset `max` in all | 3.1-3.3 |
| plus ray-query shadows and reflections | 4.8 |
| DLAA | 1.1-1.4 |

60 fps held with everything on at 1440p. Draw calls on the plaza with x3 draw distance: 567 to 712. 4K was not measured. No trails behind Link or the HUD
were seen with DLAA or DLSS at 75 %; the interpolated frames of frame generation were not looked at one by one.

## Quest (stereo multiview, 1280x720 per eye, Quest 3 / 3S)

**On by default** (preset `quest_vr`): 4x anisotropic filtering and the game's projected shadows at x2. Free (Faron 56.8 to 56.5 fps).
**Optional** (`visual = quest`, or `LARECOMP_VISUAL=quest` in sshd.env): aerial haze, a gentle grade and CAS 0.25 in one pass per eye (`vfx/quest.frag`),
about 1 ms of GPU for both eyes. With the headset compositor's sharpening (`xr_layer_filter`, on by default) the CAS is skipped. Effects that use the image
centre or edges (vignette, god rays) are not used: each eye has its own off-axis projection.

| fps, 60 s mean | off | preset + aniso + shadows |
|---|---|---|
| Faron | 56.6-57.0 | 54.1-54.4 |
| Skyloft | 53.5-53.8 | 52.6-53.5 |
| with the render thread (`LARECOMP_RENDER_THREAD=1`) | 60.0 | 59.8-60.0 (GPU 84-85 %) |

Tried and dropped there: half-res AO and contact shadows (noise differs between the eyes), a larger eye image (1600x900 is much clearer but costs 2.4 ms of
GPU and 4 fps; `LARECOMP_XR_RES=1600x900`), a longer actor draw distance (-3 % and nothing new visible). The grass fade hook does not take effect there.

For a phone GPU: haze is cheap; CAS is fine; clarity, full-res GTAO, GI and god rays are too dear; aniso 4 and `shadow_res` 2.

## Known limits

* Ground textures stay as soft as the originals.
* Faron grass comes out dark (AO on foliage; lower `gtao_k`), and a hard AO / contact edge can cross a slope.

# Visual stack: post-process and ray-traced effects

Everything here is off by default on the headset and in the stereo preview; on the flat PC the remaster defaults turn the stack on ([remaster.md](remaster.md)).
Code: `runtime/nvn/vulkan/vfx.c`, shaders in `runtime/nvn/vulkan/vfx/` (`tools/gen_vfx_inc.py` makes `vfx_glsl.inc`; check a shader with `glslangValidator -V`
after prepending `#version 450` and `common.glsl`), Rust module `rust/rtfx_rt`. Ported from the sister Breath of the Wild project: [../PORTED.md](../PORTED.md).

## Settings

`skyrecomp.ini` key, or env var (wins). `visual` is the combined preset; the per-effect keys override it (empty = follow the preset).

| ini | env | values |
|---|---|---|
| `visual` | `LARECOMP_VISUAL` | `off`, `balanced`, `max`, `ultra`, `quest` |
| `vfx_gtao` | `LARECOMP_VFX_GTAO` | `0` / `half` / `full`: ambient occlusion |
| `vfx_grade` | `LARECOMP_VFX_GRADE` | `off`, `clarity`, `vivid`, `warm`, or a `.cube` 3D LUT file (none is shipped) |
| `vfx_sharpen` | `LARECOMP_VFX_SHARPEN` | `0` / `1`: contrast-adaptive sharpening (CAS) |
| `vfx_shadows` | `LARECOMP_VFX_SHADOWS` | `0`, `1` contact shadows, `2` / `rt` ray-query shadows (`rtfx_rt.dll`; else contact shadows) |
| `vfx_reflections` | `LARECOMP_VFX_REFLECTIONS` | `0` / `1`: mirror rays on flat up-facing surfaces |
| `vfx_gi` | `LARECOMP_VFX_GI` | `0` / `1`: one-bounce screen-space GI, half resolution, accumulated |
| `vfx_quality` | `LARECOMP_VFX_QUALITY` | `0` low, `1` medium, `2` high: AO slices, GI steps, RT mesh cell (8 / 6 / 4 px) |
| `vfx_sun` | `LARECOMP_VFX_SUN` | `x,y,z` towards the sun in the world, y up |

Presets: `balanced` = half-res AO, clarity grade, CAS, contact shadows; `max` = full-res AO, grade, CAS, shadows, reflections, GI, quality 2 (the PC remaster
value of `max` differs, see remaster.md); `quest` = see remaster.md.

Ray-query shadows need the DLL next to the exe: `cd rust/rtfx_rt && cargo build --release --locked`, then copy `target/release/rtfx_rt.dll` to `build/`.

| debug env | effect |
|---|---|
| `LARECOMP_VFX_UNITS` | game units per metre (100) |
| `LARECOMP_VFX_GTAO_K`, `_GI_K`, `_REFL_K`, `_SHADOW_K` | strength multipliers |
| `LARECOMP_VFX_FLIPY`, `LARECOMP_VFX_RT_HW=1` | flip; ray-tracing device extensions without `shadows = 2` |
| `LARECOMP_VFX_LOG=1` | GPU ms every 300 runs |
| `LARECOMP_VFX_VIEW=4|5|6` | distance bands / eye-space normals / up-facing mask |
| `LARECOMP_VFX_DIAG=<frame>` (`_DIAG2`) | pass list, depth statistics, depth and scene PNGs of that frame |
| `LARECOMP_VFX_CYCLE=<frame>` (`_PERIOD`, default 60) | step through each effect in one run, logging GPU ms; with `LARECOMP_SCREENSHOT_EVERY` / `_FROM` an image of each |

## How it works

* The 3D pass draws with the main camera in vertex cbuf 0 (hardware cbuf 3): perspective `P` at +0 floats (row-major, last row `0 0 -1 0`, row 2
  `0 0 0 near`), 3x4 view at +16. Reverse infinite Z, near = 1 unit (depth = 1 / view distance, sky = 0), about 1 cm a unit. Depth is `D32_SFLOAT_S8_UINT`,
  colour RGBA8 with gamma bytes; image row 0 is the screen's bottom.
* The scene target is the game's internal-resolution target (1280x720 by default). The HUD's first orthographic draw marks the end of the world, so
  `vfx_draw()` (from `exec.c draw_`) runs the effects exactly there: the HUD stays untouched and is drawn on top.
* The maths is in the eye's view space, normals come from the depth. In stereo, `vfx.c` rebuilds `P * E` with `xr_eye_current()`; GI and reflections keep a
  history per eye. No effect needs the other eye. Multiview single-frame stereo would need the passes per layer (not verified).
* The sun is a fixed world direction (`vfx_sun`); the game's light manager is not read, so shadows are plausible, not matched to the game's.

## Cost (RTX 4070 SUPER, 1280x720 scene, GPU ms per frame, shared card: about +-50 %)

| effect | ms |
|---|---|
| GTAO full-res, quality 2 | 1.1-3.4 (typical 2.2) |
| GTAO half-res | 0.5 (quality 0) |
| clarity grade, CAS | 0.11-0.13, 0.05-0.06 |
| contact shadows / ray-query shadows | 0.08-0.33 / 1.0-2.0 |
| reflections, GI | 0.06-0.27, 0.09-0.26 (plus apply) |
| preset `balanced` / `max` | 1.5 / 2.3-2.6 |

Ray-query shadows are harder and stair-stepped (depth mesh), and with a fixed sun indoors look arbitrary. Reflections take any flat floor for a mirror.

## Ray tracing on the Quest (not built)

The Quest 3S has Vulkan 1.3.295 with `VK_KHR_ray_query` and acceleration structures (no ray-tracing pipelines), multiview, fragment density map and fragment
shading rate. `rtfx_rt` uses only ray queries in compute, so `vfx_shadows = rt` is possible, but it needs an Android build of the crate and its cost there is
unmeasured.

## Close-range quality: filtering, draw distance, shadow maps, supersampling, field of view

For first person and VR, where low detail shows. Code: `runtime/quality.c/.h`, `runtime/xr/xr_fov.c/.h`.

| ini | env | values | what |
|---|---|---|---|
| `aniso` | `LARECOMP_ANISO` | `game`, `2`..`16` | anisotropic filtering on mipmapped colour samplers; no measurable cost at 720p |
| `mip_bias` | `LARECOMP_MIP_BIAS` | -4..4 (0 off) | LOD bias, e.g. -1 with a temporal upscaler |
| `lod` | `LARECOMP_LOD` | `game`, `high`, `max` | accepted but not implemented |
| `draw_distance` | `LARECOMP_DRAW_DISTANCE` | 0.25..16 | actors' culling distance |
| `shadow_res` | `LARECOMP_SHADOW_RES` | `1`, `2`, `4`, up to 8 | size of the small projected-shadow textures |
| `ssaa` | `LARECOMP_SSAA` | `1`, `1.5`, `2` (up to 3) | internal resolution multiplier (`Match display` and `%` modes); `2` cost +2-3 ms at 1440p internal |
| `game_fov` | `LARECOMP_GAME_FOV` | `<h>x<v>` or `<v>` degrees | the game camera widened, drawn and culled |
| `visual = ultra` | | | `max` + aniso 16, draw distance 2, shadow_res 4, ssaa 1.5 |

### Game addresses (SSHD 1.0.0 `main`, offsets from main+0; `LARECOMP_Q_DUMP` to check)

| what | where |
|---|---|
| `dCamera_c` | the `LookAtCamera` object (`doUpdateMatrix` = main+0xedc180) is `dCamera_c + 0x268`; the active camera pointer is at main+0x2bf9958; `updateView` main+0xb65420 |
| camera view | `mView` = +0xc0: position +0xc0, target +0xcc, vertical FOV +0xd8 (degrees), tilt +0xdc; frustum +0xf0, near / far +0x160 / +0x164 |
| actor frustum and distance cull | box main+0xdf5ab4, sphere main+0xdf5994 |
| actor culling distance | `dAcObjBase_c::mCullingDistance` = actor+0x23c (default 8000, Skyloft 7800), read by `preDraw` main+0xb114e0; view-clip index +0x139, table main+0x2bfd740 |
| projected shadows | `mShadow_c`: 13 targets of 64x64 (format 0x25) on the plaza, fragment shader 70a50ab2b8a9dc53 |
| model LOD | only the mushroom actor has distance LOD (`dLOD_c`); its Switch address was not found |
| sun direction | only in the stage palette (`dLightEnv_c::mStagePalette.mSunMoonAngle1/2`, +0xc / +0x10, byte-swapped in place from main+0xffa930); the live object was not located |

## Not done

A menu page (ini and env only), real geometry for the ray-traced shadows (the depth mesh is what makes them blocky), the game's own light direction, SGSR 2.

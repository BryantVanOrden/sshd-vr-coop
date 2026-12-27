# Single-frame stereo (Vulkan multiview)

Both eyes are drawn from **one** game frame, instead of one game frame per eye. This gives the full frame rate per eye and no frozen world on the right eye. The Quest preset turns it on (59.3 fps per eye measured in an indoor room).

## Switches

| Env (`LARECOMP_SSHD_` + ) | Meaning |
|---|---|
| `MV=1` | with `SBS=1` (PC), `XR_MODE=stereo` (Quest) or a stream host: multiview stereo (log `[mv] multiview stereo: ...`) |
| `MV_STEREO=0` | keep the two-frame mode (2-layer targets, same eye in both layers) |
| `MV_INV=<present>` | pass inventory for one frame (`[mvinv]`) |
| `MV_LOG=<present>` | per draw: program, camera rows |
| `MV_DBG=<bits>` | 1 no camera block, 2 no array sampling, 4 raw rows, 8 no `gl_ViewIndex`, 16 declared but unused, 64 / 128 only presented / other targets |
| `MV_DBG_CYCLE`, `MV_NOVS=<vs,...>` | cycle the bits; keep those programs on the ordinary block |
| `MV_PTEX=0\|2` | the particle fix off / off and on every 100 presents |
| `MV_SCREEN=<present>` with `DUMP_DIR` | dump an unknown scene-copy reader |
| `XR_DEPTH=0` | no depth layer |

Log: `[mv] stereo frames: N of 600 clean`. A frame that cannot be drawn for both eyes shows the left eye twice; nothing is drawn broken.

## How it works

* **Device.** Needs the `multiview` feature and at least 2 views. Dynamic rendering only, `viewMask = 3`.
* **Which targets get two layers.** A draw with per-eye inputs (main camera, a 2-layer texture) marks its targets; they are recreated with 2 layers at the frame end (2D, one level, one sample, not CPU-read, at least 128 px). `b->layers` stays 1, so older code sees layer 0 = left eye. A pass is multiview only if every attachment has two layers.
* **Camera.** Only rows 0..3 of vertex cbuf 3 (`P * E` per eye) differ. A multiview vertex shader reads them from a small block `CBMV` (binding 22, index `gl_ViewIndex * 4 + row`, `ShaderKey.multiview`), filled per draw: main camera, HUD ortho per eye, or the draw's own rows twice. Dynamic reads and other rows keep the left eye's block. Bones are already multiplied by the view on the CPU.
* **Textures.** A fragment shader sampling a 2-layer image gets `sampler2DArray` at layer `gl_ViewIndex` (`ShaderKey.mv_tex`). Shadow samplers and feedback snapshots are not converted and mark the frame unclean.
* **Copies.** 2-layer to 2-layer moves both, mono to 2-layer fills both, 2-layer to mono marks unclean.
* **Present.** One image: the preview draws layer 0 and 1 side by side, the stream host copies both, the Quest copies both into the eye swapchains, each with its own pose.
* **Depth layer.** `XR_KHR_composition_layer_depth` when offered (`minDepth 0, maxDepth 1, nearZ 10000, farZ 0.01`).

## Particles that read the scene copy

Distortion particles (such as the Gust Bellows' wind) carry a screen matrix made from the game camera's projection; with eye projections they show an enlarged second picture. A draw whose first element holds exactly that product gets it remade per eye (`exec.c mv_ptex_draw`, `ShaderKey.mv_cb4 == 2`). The lake's refraction is the same kind of fault and is handled by `mv_texgen_*`. A main-camera draw that reads the scene copy and matched neither is logged once as `[mvscreen-unknown]`: start there if a ghost copy appears.

## Limits

* The two-frame mode (`MV=0`, the PC default) has that particle fault too. Judge stereo with `MV=1`.
* Not yet exercised: heat haze, explosions, portals, time stones.
* Effects that rebuild positions in the fragment stage from the camera are not made per eye.
* The GPU cost was about +0.5 ms per frame at 720p on an RTX 4070 SUPER before per-eye shaders.

The multiview approach follows the sister Breath of the Wild project; its PC fork measured 147 fps multiview against 98 two-pass on an RTX 3090.

# Quest draw path: cost and switches

On the Quest 3, Skyloft is bound by the game thread (about 740 draws a frame). These are the cuts made to the renderer (all give the same pictures) and what was measured. Profile with `simpleperf record --app com.sshdquest.quest -g`, symbolised with the unstripped `libmain.so` of the same build.

## Cuts

| What | Effect | Switch |
|---|---|---|
| fragment program hash cached per code address | 6.6 % to 0.2 % of the thread | |
| program / pipeline key hashes in four lanes | 3 % to 1 % | |
| descriptor set reuse | 2.7 % to 0.3 % | `LARECOMP_VK_SET_REUSE=0` |
| shared sets with dynamic uniform buffers (Android default) | 2-4 % to 1 % | `LARECOMP_VK_DYN_UBO=0\|1`, `LARECOMP_VK_SET_CACHE=0` |
| per-eye camera patch memoised | 3.5 % to 1.5 % | `LARECOMP_SSHD_EYE_MEMO=0` |
| bone medians by quickselect; prompt checks and write-tracking queries skipped when nothing changed | 1-2 % each | |
| a clear before the pass's first draw becomes its loadOp | about 0.4 ms in the clearing pass | `LARECOMP_VK_CLEAR_FOLD=0` |
| the full-screen scene copy does not load colour | about 0.2 ms | `LARECOMP_VK_OVERWRITE=0` (`=2` paints magenta, test) |

Also: build the runtime optimised (`-O2`). At `-O0` heavy places ran 46-58 fps, at `-O2` 56-60 (Faron, Skyloft, Eldin, Lanayru; Quest 3, standing at entrances).

With the CPU out of the way the GPU can fill up, and from about 94 % load the headset's compositor misses frames. `xr_gpugov.h` then holds the game back by up to 4.1 ms and releases it as load allows (`LARECOMP_SSHD_XR_GPU_PACE=0` off; `LARECOMP_SSHD_XR_FRAMELOG=1` shows load and held time). `LARECOMP_SSHD_XR_GPU_BOOST=1` is accepted and changes nothing.

Walking in Skyloft runs 56-60 fps with single frames of 28-35 ms. A fight with one enemy held 60. Several enemies at once and co-op are not measured.

What is left per frame: game code about 36 %, the Adreno driver 13 %, constant-buffer copies and the renderer spread thin. A draw costs about 17 us all in; further gains need fewer draws or passes.

## Measuring

* A frame rate at the 60 fps cap says nothing about a speed-up.
* Symbolise with the library of the build that is installed.
* Scripted walking covers a distance that depends on fps: compare standing still.
* `LARECOMP_SHOT_AT` frames are pixel-identical between runs only where nothing depends on time (boot screens). For a random fault, run the same boot many times with and without the suspect.
* `LARECOMP_COPY_TRACE=<present>` lists passes and state; `LARECOMP_GPUPROF_AT`, `LARECOMP_VK_PROF=1`, `LARECOMP_VK_LATE_CYCLE=<n>` (changes on every other n frames).

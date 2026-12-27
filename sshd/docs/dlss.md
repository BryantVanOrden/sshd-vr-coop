# NVIDIA DLSS (Super Resolution / DLAA and Frame Generation)

PC (Windows) only, NVIDIA cards. No NVIDIA file or SDK is in this repository.

## Use

1. Get Streamline 2.14.16:
   `gh release download v2.14.16 -R NVIDIAGameWorks/Streamline -p streamline-sdk-v2.14.16.zip`, unzip to `work/downloads/streamline-2.14.16/sdk` (or set `SL_SDK`).
2. Build the bridge with MSVC: `sshd\tools\build_dlss_shim.bat [outdir]`. It copies NVIDIA's DLLs next to the bridge (`SL_DEV=1`: the unsigned development
   binaries).
3. Put these next to the exe: `dlss_shim.dll`, `sl.interposer.dll`, `sl.common.dll`, `sl.dlss.dll`, `sl.dlss_g.dll`, `sl.reflex.dll`, `sl.pcl.dll`,
   `nvngx_dlss.dll`, `nvngx_dlssg.dll`, `NvLowLatencyVk.dll` (about 70 MB).

With `dlss_shim.dll` present, DLAA becomes the default upscaler (once, when the settings file is migrated or new). Frame generation is off unless set.

| ini (`skyrecomp.ini`) | env | values |
|---|---|---|
| `upscaler` | `LARECOMP_SSHD_UPSCALER` | `dlss` |
| `frame_generation` | `LARECOMP_SSHD_FRAMEGEN` | `dlss` |
| `dlss_quality` | `LARECOMP_DLSS_QUALITY` | `quality`, `balanced`, `performance`, `ultra`, `dlaa` |

| env | effect |
|---|---|
| `LARECOMP_DLSS=0` | turns both off |
| `LARECOMP_DLSS_DEV=1` | accept the development binaries |
| `LARECOMP_DLSS_VERBOSE=1` | more log |
| `LARECOMP_DLSS_JITTER_SIGN=sx,sy` | flip the jitter sign given to DLSS (default -1,-1) |
| `LARECOMP_DLSS_RAISE=1` | tests only: raises the window |

If anything is missing (bridge, NVIDIA DLLs, GPU, driver, signature) one `[dlss] ...: DLSS off` line is logged and the game runs on plain Vulkan. DLSS is not
used in VR. The bridge checks NVIDIA's signature on `sl.interposer.dll` and only loads plugins from its own folder.

## How it works

| piece | where |
|---|---|
| C API of the bridge | `tools/dlss_shim/dlss_shim.h` (ABI 3) |
| bridge (MSVC, Streamline manual hooking for Vulkan) | `tools/dlss_shim/dlss_shim.cpp` |
| standalone test without the game | `tools/dlss_shim/dlss_test.c`, `sshd/tools/build_dlss_test.sh` |
| backend | `runtime/nvn/vulkan/dlss.c`, `dlss.h`; `motion.c` picks it for `upscaler = dlss` |
| device hooks | `runtime/nvn/vulkan/device.c` |

The inputs are those of [frame-generation.md](frame-generation.md). Conventions that were measured: the scene sampled at pixel centre + j needs
`jitterOffset = -j`; motion vectors are previous - current in pixels with `mvecScale = 1 / render size`; depth is inverted (reverse infinite Z). FSR 3 stays
the only interpolation backend of its own; `frame_generation = dlss` is Streamline's swapchain frame generation.

What Streamline frame generation needs from the Vulkan setup:

1. `slInit` before the first Vulkan call. Production Streamline refuses NGX features with its temporary application id: the bridge sends engine type custom,
   version and an upper-case project GUID. NVIDIA wants an application id before a commercial release.
2. Instance, physical-device enumeration and device through Streamline's proxies (a native enumeration crashes). The proxies add extensions and queues.
3. The window surface through the proxy too.
4. `slDLSSGSetOptions` before the swapchain exists; present mode IMMEDIATE (VSync with frame generation is D3D12 only); 8-bit swapchain formats.
5. Per frame: frame token, Reflex sleep and markers, acquire with a semaphore the first submit waits on, present waiting on the last submit's semaphore,
   constants once per frame with the same frame index as the markers, tags for HUD-less colour, depth and motion vectors. Reflex low latency must be on.
6. To turn it off or on, or to resize: mode off, wait idle through the proxy, rebuild the swapchain.
7. Streamline cannot track command buffer state here: pipeline and descriptors must be re-bound after `sr_evaluate` / `fg_tag`.

Not passed to DLSS-G yet: real camera matrices to the previous frame (identity is passed).

## Measured (RTX 4070 SUPER, driver 621.14, window 2560x1440)

| | result |
|---|---|
| GPU ms of the upscale, 1280x720 to 2560x1440 | DLSS Quality 1.1-3.5 (3.1 typical); FSR 3 2.7-3.0; DLAA at native 3.2 (FSR 3 native 3.3). 59-60 fps in all |
| frame generation | 1.90 images shown per game frame, 111 per second at 59 game fps |
| video memory of super resolution at 1440p | 143-204 MiB |
| standalone test, PSNR against supersampled truth | Performance 18.59 dB (bilinear 15.10), Quality 24.27 (17.60), DLAA 25.00 (24.72) |

Only 2x generation on this card (more needs an RTX 50). Needs driver 527.64 or newer, Windows 10 build 19041 or newer and hardware GPU scheduling.

## Known limits

* Streamline switches frame generation off while the window is not focused, and at pauses and scene changes.
* Render sizes outside DLSS's range for the output (some intro crops) fall back to the old upscaler.
* Linux: not supported. `dlss.c` compiles there and looks for `libsshd_dlss.so` with the same C API, but that library is not written (NGX directly, from
  NVIDIA's DLSS repository, would be the way; no frame generation on that route).

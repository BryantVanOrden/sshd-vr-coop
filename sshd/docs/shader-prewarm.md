# Shader and pipeline prewarm

The first time the game uses a shader there is a stall. The runtime logs every pipeline it builds and builds them again in the background on the next start.

| Env | Default | Meaning |
|---|---|---|
| `LARECOMP_SHADER_PREWARM=0` | on | log only, no prewarm |
| `LARECOMP_SHADER_KEYLOG=0` | on | neither |
| `LARECOMP_SHADER_PREWARM_WINDOW` | 3 | builds in flight |
| `LARECOMP_SHADER_WAIT_BUDGET_MS` | 100 | wait per frame for a build before the draw is skipped (0 = unbounded; wait-compile mode is never cut) |
| `LARECOMP_SHADER_CACHE_DIR` | user data | cache, pipeline cache and key log elsewhere (cold tests) |

The overlay shows "Preparing shaders N/M"; F10 or Skip stops it. Log lines: `[shaderprep]`, `[frames] running:` every 10 s, `[frames] hitch N ms` over 100 ms.

## How it works

Code: `runtime/nvn/vulkan/shader_prep.{c,h}`, `exec_prep.inc`, hooks in `exec.c`, `device.c`, `menu.mm`.

* The key log `<cache>/shader_keys.txt` has one line per pipeline (hashes of the shader code and the keys). A file of another layout is moved to `.old`.
* At the first draw a thread reads `romfs/Shaders/Shaders.arc.gz` (1889 stage codes, about 140 ms) and builds each logged pipeline through the draw path's own functions.
* Pipeline cache file: `vk_pipelines_<vendor>_<device>_<driver>.bin`. Failed out-of-memory pipelines are retried after 5 s.

Ideas credited to SkywardRecomp `shader_prep.c` / `b27e251` (MIT) and `shader_wait_budget_ms` of the sister Breath of the Wild project; the code is our own.

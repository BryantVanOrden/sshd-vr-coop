# Optional texture packs and ReShade

*Just want HD textures in your game? The short way is [step 6 of the start guide](GETTING-STARTED.md#6-add-hd-textures).*

Vulkan builds can replace 2D game textures with PNG files using Ryujinx's `tex2d_<XXH3-128>_<width>x<height>x1_0x0.png` naming scheme. Keep the original filenames and put the texture directory in `mods/textures/`. Subdirectories are supported. A directory link avoids copying a large installed pack; `SKYRECOMP_TEXTURE_DIR` can override the directory for testing. Restart the game after changing packs.

The renderer checks the original texture data, loads matching PNGs on demand, preserves the texture's color space and generates mipmaps. Unsupported textures, invalid PNGs and failed replacement allocations retain the original texture. Built-in button prompt edits take priority. The pack is not loaded into RAM all at once, but large replacements still use additional graphics and staging memory.

The upstream Sky Recomp Windows visual release includes the [Henriko Magnifico Skyward Sword pack](https://www.henrikomagnifico.com/zelda-skyward-sword-4k), its shaders and presets as ordinary files. **This repository includes no texture pack**. The pictures and the film in `docs/media/` only show what the packs look like in the game.

In **ESC > Video**, **4K Textures** switches replacements on and off while playing. Already uploaded textures are refreshed even when the original game texture has not changed. The choice is saved in `skyrecomp.ini`.

## ReShade on Windows

Windows releases bundle the official ReShade 6.8.0 runtime, so players do not download or run a ReShade installer. The local Vulkan installation uses `reshade/ReShade64.dll` and `reshade/ReShade64.json` next to `skyrecomp.exe`, with `ReShade.ini`, the selected preset and `reshade-shaders/` beside the executable. The launcher enables this local layer only for its process; it does not register a system-wide layer. **ESC > Video > ReShade** saves the choice immediately. If ReShade is loaded, its effects switch on/off while playing and remain synchronized across swapchain recreation and returning to the launcher. Starting with Off prevents loading the layer, including an implicit ReShade layer; to turn it on from that state, close and reopen the application. `SKYRECOMP_RESHADE=0` disables local loading for troubleshooting, but environment variables cannot override the saved Off choice.

Shader and texture search paths must include the preset's subdirectories. The supplied Henriko configuration was adapted locally to use `reshade-shaders/Shaders/**` and `reshade-shaders/Textures/**`. Only enabled effects are compiled at startup.

The default preset is **HenrikoMagnifico_Ultra_NO_MOTION_BLUR_v8.ini**. Its supplied copy still enabled motion estimation and motion blur; these two techniques are disabled in the packaged no-motion-blur presets. The original files in the user's pack folder remain unchanged. Other presets retain their original settings, and their older motion estimation shader can report a read/write conflict with ReShade 6.8. The separate Remove blur setting controls the game's tilt-shift blur; it does not control ReShade.

## Merged pack directories and generated textures

`SKYRECOMP_TEXTURE_DIR` may hold several directories separated by `;`. A texture found in an earlier directory wins, so the hand-made Henriko pack can come first and generated upscales fill the rest, for example `SKYRECOMP_TEXTURE_DIR=packs\henriko-ss4k\4k\textures;packs\generated\4k`. The registry holds up to 8,192 replacements.

### Dumping the game's own textures

`SKYRECOMP_TEXTURE_DUMP=<existing dir>` (off by default) writes each 2D game texture once as a decoded RGBA PNG with exactly the name the loader would match (`tex2d_<XXH3-128 of the linear level chain>_<w>x<h>x1_0x0.png`). Render targets, textures under 64 px in both directions and textures the active pack already replaces are not written. `<dir>/manifest.tsv` gets a line for every texture seen (name, NVN format, format name, levels, status = `dumped`, `covered`, `tiny`, `undecoded`); several runs can share one directory (names are deduplicated per run, so `sort -u -k1,1` the manifest). Decoded: ASTC (all LDR block sizes), BC1-BC5, RGBA8 / RGBX8, RGB8, R8, RG8; BC6H / BC7 and float / integer formats are logged as `undecoded`. Run the game with the Henriko pack active (`SKYRECOMP_TEXTURE_DIR`) to dump only what it does not cover. `tools/test_texture_dump.c` checks naming, BC1 decoding, deduplication and the manifest.

## Packs that work

All use our file names (`tex2d_..._0x0.png`; other names, such as arkup's per-mip files, are ignored). Each player downloads them from their authors.

| pack | where | licence | notes |
|---|---|---|---|
| Henriko Magnifico, Skyward Sword 4K / 1080p | [henrikomagnifico.com](https://www.henrikomagnifico.com/zelda-skyward-sword-4k) | see the author's page | 568 files. Re-painted, not an upscale |
| arkup "Skyward Sword HD Texture pack" 1.2 | gamebanana.com/mods/700302 | CC BY-NC-ND 4.0 | 1,637 loadable files, mostly 2x, built on Henriko's repaint; work in progress |
| deconstructor "More 4K Textures" 1.3.5 | gamebanana.com/mods/700646 | CC BY-NC-ND 4.0 | 3,073 loadable files, 4x, faithful |

**Personal use only** for the two CC packs: redistributing them, or changed versions, needs the author's permission, and commercial use is not allowed. So
never commit them, or the `-matched` pictures made from them, and never put them in a release.

Archive sha256 of the checked downloads (3 RAR parts each; their MD5 equals GameBanana's):

* arkup: `59949b8aa2c12ae5917433bc6e05ca993ec12dbe7d86249c9b221711cd362d28`, `3b54c4b783487b20060e82ab6f3fd4c02b7fef93e09a2a6a07255139b9abc21f`, `49ae8690960cef12ef0933d87c222fb0fe2273edba92436dd2723f5e44b6eec2`
* deconstructor: `69b3e17f6119ce4f2227a4d86a8e09b563319641714346271cff89ea7d8ade97`, `0c430736c5e359d7e614ba5b6a12cadba25f661eb138de0c36c4c8423c3eaef0`, `26d534f3cce68a6dc9be1007905bc17ec797935adeb23242efac0e707d4e721e`

## Where the loader looks, and settings

`hd_textures` is **on** by default on every platform (Settings > Video > **HD Textures**). It only does something when a pack folder exists. An older
`skyrecomp.ini` is moved to the new default once (`hd_default_v2 = 1`).

The first folder that has textures wins. `SKYRECOMP_TEXTURE_DIR=a;b` replaces the whole list.

| platform | folders, in order |
|---|---|
| PC | `mods/textures`, then the folders listed in `packs/hd_pack.txt` (a path or `;` list per line, `#` comments, relative to the data folder), else `packs/hd_pc`, else `packs/hd`, else `packs/texfix_merged_new` |
| Quest | `mods/textures`, then `packs/quest` (the Quest-sized set, 512 px cap), else `packs/quest1k`, else `packs/henriko1080` + `packs/generated2k` |
| phone | `mods/textures`, then `packs/hd_phone` (2K), else `packs/quest`, else the older two |

| variable | effect |
|---|---|
| `LARECOMP_HD_SYNC=1` or `LARECOMP_HD_LEGACY=1` | old synchronous loading, for A/B runs (loading is asynchronous by default) |
| `LARECOMP_HD_FRAME_MB` | upload budget per frame (default 6) |
| `LARECOMP_HD_COMPRESSED=0` | use the PNGs instead of compressed files |
| `LARECOMP_SLOW_MS=<ms>` | log texture work slower than this |
| `LARECOMP_HITCH_MS=<ms>` | dump the guest threads at a hitch |
| `LARECOMP_FRAME_LOG=<file>` | one line per presented frame, for 1 % lows and worst frames |
| `LARECOMP_VMA_BLOCK_MB` | GPU memory block size (Android uses 64) |

## Android, Quest and phone

The packs are read from `<data folder>/packs/` (`/sdcard/Android/data/<package>/files/packs/`):

    SERIAL=<adb serial> bash sshd/tools/push_android_textures.sh [package]              # henriko1080/ and generated2k/
    SET=quest SERIAL=<ip>:5555 bash sshd/tools/push_android_textures.sh com.sshdquest.quest   # packs/quest/
    SET=phone SERIAL=<adb serial> bash sshd/tools/push_android_textures.sh com.sshdquest.flat # packs/hd_phone/

`PACKS=<folder>` changes the source (default `packs/`). The script opens the folders it creates to the app (`chmod 777`), copies a set through
`/data/local/tmp` (a folder push straight into `Android/data` fails on the Quest), and checks every file's md5 (`sshd/tools/verify_push.sh`): a push can
deliver a file of the right size with a few wrong bytes, whose only sign in the game is `cannot load ...: Corrupt PNG`. With the `quest_vr` preset, HD
textures turn on by themselves when `packs/quest` exists.

## Making your own sets (`sshd/tools/texgen/`)

Needs Python with Pillow and numpy (run the scripts without `-I` if those are in the user site). Folders: `HD_PACKS` (default `packs/`), `HD_ORIG` (decoded
originals, default `work/orig_all`), `TEXGEN_LOCKS` (optional list of lock files that pause the upscaler).

**1. Get the game's textures without playing it.** Build `texoffline.c` against the runtime sources (it uses the runtime's own decoding, hashing and PNG code):

    clang -pthread -I runtime -I runtime/nvn -I <deps>/include sshd/tools/texgen/texoffline.c runtime/nvn/{tegra,astc,formats}.c -L<deps>/lib -lSDL3 -o build/texoffline.exe
    python -I sshd/tools/texgen/romfs_scan.py --romfs extracted/romfs --exe build/texoffline.exe \
        --out packs/generated/src --index packs/generated/romfs_index.tsv [--pack <pack folders>]

About 8 minutes with 3 workers. It writes the textures no pack covers. A scan with an empty pack into `work/orig_all` gives all the originals.

**2. Upscale what no pack covers.** `python sshd/tools/texgen/texgen.py` writes `packs/generated/4k` and `2k` under the same names. It needs
realesrgan-ncnn-vulkan 20220424 (xinntao/Real-ESRGAN release `v0.2.5.0`, sha256 `abc02804e17982a3be33675e4d471e91ea374e65b70167abc09e31acb412802d`;
BSD-3-Clause, wrapper MIT) in `packs/tools/realesrgan-ncnn-vulkan`.

* Model: `--model auto` (default) uses `realesrgan-x4plus-anime` for graphic textures (over 40 % flat area and 4 % hard edges) and `x4plus` for the rest.
* Scale: x4 up to 512 px, x2 for 1024 / 2048 px, never above 4096. `2k/` is twice the original, at most 2048.
* Kept original: non-colour formats (BC4, BC5, R8, RG8), normal maps, grey masks, flat pictures, single-channel data, dark detail overlays.
* Tiling textures are wrap-padded by 16 px; alpha is resized apart from the model.
* It pauses while `skyrecomp.exe` or a lock file exists and stops under 600 MiB of free GPU memory. Resumable. `--max-dim`, `--min-dim`, `--budget` limit a run.

**3. Match the game's look.** Neither a re-painted pack nor a raw upscale keeps the colour and lighting of the original:

    python sshd/tools/texgen/texmatch.py --orig work/orig_all --pack <henriko>/4k/textures --out packs/henriko-ss4k-matched --profile henriko --copy-unchecked
    python sshd/tools/texgen/texmatch.py --orig packs/generated/src --pack packs/generated/4k --out packs/generated_v2/4k --out2k packs/generated_v2/2k --profile generated

Use `--runtime-only` for arkup and deconstructor. By luminance correlation with the original: under 0.30 the picture is `restyled` and dropped (so the
original or its faithful upscale shows); up to 0.55 (0.50 for generated) it gets a tone match only; above that the colour residual of the original is added
back. Alpha always comes from the replacement. Results are listed in `texmatch.tsv`; runs can be resumed.

**4. Build the default sets.** `python sshd/tools/texgen/hd_build.py` makes `packs/hd_pc` (4K) and `packs/hd_phone` (2K) from hard links, so they take no
extra disk. It reads `deconstructor-matched`, `arkup-matched`, `henriko-ss4k-matched` and `generated_v2` under `HD_PACKS`; the phone set reads
`packs/hd_phone_src` (made with `mk2k.py`) and `generated_v2/2k`. Per texture, a `matched` picture beats a `tone` one, then the higher correlation wins
(deconstructor gets +0.03); the generated upscales fill the rest. Files without a decoded original from arkup / deconstructor are left out (run-time HUD
and text stay original). `bash sshd/tools/texgen/hd_refresh.sh` updates the sets. `HD_SUFFIX=.new` builds beside a set in use.

**5. Quest-sized set.**

    python sshd/tools/texgen/quest_set.py --out packs/texfix_quest512 --orig work/orig_all --ui packs/generated_v2/4k \
        packs/henriko-ss4k-matched packs/generated_v2/2k

It keeps a texture only if the result is at least twice the original, caps it at 512 px (`--cap`) and twice the original (`--mult`), and skips originals
under 128 px; run-time HUD art (`--ui`) is taken at 4x whatever its size.

**6. Compress (optional).** `sshd/tools/texcomp` (Rust: `cargo build --release`) turns PNG sets into ASTC (Quest, phone) or BC7 (PC) files with mips:

    texcomp enc --codec astc|bc7 --index <orig_index.tsv> --classes <set>.classes.tsv --out <new folder> <png folder>...
    texcomp dec <file.sastc|file.sbc7> out.png [level]

## How it works

**Loading.** The original uploads at once; a worker thread finds and decodes the PNG; the render thread swaps the HD image in at the texture's next bind, at
most 6 MB a frame (a 2k / 4k one alone, at most every third frame). Freeing images at a stage unload is spread out, about 2 ms per submission. Compressed
files (`tex2d_....sastc`, preferred, or `.sbc7`) are used when the GPU can sample the codec (log `[hd] compressed replacements: ASTC yes/no, BC7 yes/no`);
they need no PNG decode and no mip blits. The file is a 24-byte header (`runtime/nvn/sktx.h`) and the levels, largest first.

**The game's textures.** SSHD keeps `U8` archives (`*.arc`, mostly LZ11-compressed `*.arc.LZ`, nested up to three deep). 3D textures are `g3d/*.xtx`
(`DFvN` header, `HBvN` blocks; type 2 = info, type 3 = swizzled data; formats ASTC 4x4 / 6x6 and BC1). Info block, little-endian u32: `[0]` size, `[3]`
width, `[4]` height, `[7]` NVN format (0x7d ASTC 6x6, 0x79 ASTC 4x4, 0x42 BC1 sRGB), `[8]` mip levels, `[27]` log2 of the GOB block height. UI textures are
converted by the game at load time, so they exist only at run time.

**Data textures stay original** (`datatex.py`): a side of 8 px or less (ramps), known lookups and masks (`LOOKUPS`) and flat one-colour textures. Never
colour-match or upscale a texture a shader reads as a table: an upscaled 64x4 toon ramp gave Link glassy highlights and wrong colours.

**Repaints** (`repaint_override.txt`): on big tiling grass, dirt and step textures the packs paint strokes that read as repeating noise. `faithful` entries
use the upscale of the game's own texture; `original` entries are not replaced.

**Colour fix** (`tonefix.py`, used by `hd_build.py` and `quest_set.py`): the colour difference to the original, low-passed over at least 1.5 original texels
(`TONEFIX_SIGMA`), is added back, so moss tints and warmth survive. Fixed copies go to `packs/hd_fixed`; `HD_NOFIX=1` turns it off.

**Transparency** (`alpha_resize.py`): resizing with premultiplied alpha made speckles and black next to cut-out edges. Cut-outs now get the nearest opaque
colour under transparent texels and nothing is premultiplied; data alpha is resized channel by channel. `repair_set.py --set <light set> --source
<full set> --orig work/orig_all --out <new folder>` repairs an existing set.

## Measured

| what | result |
|---|---|
| PC (RTX 4070 SUPER), 4K set of 3,464 textures | 59.4 fps mean, worst frame 438 ms at a scene load; synchronous loading: 58.1 fps, 3,315 ms. About +2.0 GB of GPU memory |
| Red Magic 10 Pro, 2K set | 59.7-59.9 fps with HD on, 59.8 off |
| Red Magic 10 Pro, 1080p set, Link's room | 59.5 fps (59.9 off), +146 MB PSS, +131 MB graphics memory |
| Quest 3, 512 px set (708 files) | 59.9 per eye (59.3 without), +281 MB PSS; cap 1024: 57.7, +541 MB; full set: 56.9, +1.2 GB |
| Quest 3S, 512 px set (2,388 files, 425 MB) | 60.0 fps, +146 MB PSS |
| Quest 3, ASTC sets, Faron scene | fps and load hitch as with PNG; PSS about 260 MB lower than the PNG set (one VMA block at 256 MB blocks) |
| Coverage of 3,831 textures of 64 px and up | Henriko-matched + generated: 23 % at the time; with deconstructor 74.3 %; with arkup 77.1 % |

Set sizes (2,388 textures): 512 px ASTC 264 MB of files against 1,581 MB as RGBA8 with mips; BC7 397 MB; 1024 cap ASTC (2,916 textures) 673 MB against
3,842 MB.

Not measured: Skyloft outdoors on a headset or phone, and memory growth over long play.

## Validation

`tools/test_visual_pack.py` checks relocatable paths, complete copying, preset preparation, unsafe destination rejection and installer checksum rejection. `tools/test_texture_toggle.c`, linked with the runtime and its application `main` renamed, checks real Vulkan uploads through on/off/on changes without a new frame or modified game data, plus reading and saving both settings.

`tools/test_custom_tex.c` checks a known XXH3-128 vector, filename validation, loading replacement pixels, matching mip zero when a mip chain exists, changed source data, render-target exclusion and corrupt PNG fallback. Compile it with `runtime/nvn/tegra.c` and SDL3; pass an empty temporary directory.

Windows now backs guest heap pages on access instead of committing the entire requested heap at startup. File I/O commits guest buffers before entering the OS, and external GPU imports still commit the complete imported range. The optional vertex import falls back to copied vertices when Windows lacks memory headroom. `tools/test_guest_io.c`, linked with `runtime/platform/windows.c`, verifies lazy page access and file reads/writes using previously reserved pages; pass a temporary filename.

Windows/Vulkan testing covered the launcher-to-game transition at 3840x2160 and loading the initial bedroom at 1280x720 with 94 Henriko PNG replacements. ReShade was tested separately and together with the pack; the selected no-motion-blur preset compiled without shader errors. A complete playthrough and Metal support have not been validated.

## Building a Windows release

Run `make dist VISUAL_PACK=/path/to/4K` after preparing the normal Windows build dependencies and helpers. The pack directory must contain `reshade-shaders/`, the Henriko presets, and one directory of `tex2d_*.png` files (the supplied nested `4K texturas/contents/.../textures/` layout is supported). `PACK_PY` selects the build machine's Python executable if it is not `python3`.

`tools/fetch_reshade.py` downloads the official installer **only on the build machine**, checks its pinned SHA-256 and extracts just the 64-bit Vulkan runtime without executing the installer. `tools/package_visuals.py` copies the complete provided visual pack and writes portable configuration, credits and the [ReShade BSD license](https://github.com/crosire/reshade/blob/v6.8.0/LICENSE.md). Packaging fails if the visual assets are missing, rather than producing a release with empty folders. Neither script runs on players' machines.


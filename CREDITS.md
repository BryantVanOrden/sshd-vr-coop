# Credits

## The projects this is built from

| Project | What for | Licence, copyright |
|---|---|---|
| [LAS Recomp](https://github.com/peiikai/LASRecomp) | the recompiler, the runtime, the launcher | MIT, Copyright (c) 2026 Peiikai ([LICENSE-LASRecomp](LICENSE-LASRecomp)) |
| [Sky Recomp](https://github.com/iWas-Coder/SkyRecomp) | the port of Skyward Sword HD, with everybody who contributed to it | MIT, Copyright (c) 2026 Apolinario-coder ([LICENSE](LICENSE)) |
| SkyRecomp-Android (Tell-Shanks) | the first Android port of Sky Recomp | MIT, Copyright (c) 2026 Apolinario-coder |
| [SkyRecomp-VR](https://github.com/marclemieux64/SkyRecomp-VR) | parts of the first-person view | MIT, Copyright (c) 2026 marclemieux64 and AL56201 (VR support) |
| SkyRecomp (TrofishDotRPM) | drawing a second player by replaying Link's pose | MIT, Copyright (c) 2026 Apolinario-coder and contributors |
| SkywardRecomp (Ramasanjaya22) | game fixes: sound lists, audio, movies, frame pacing | MIT, Copyright (c) 2026 Peiikai (LAS Recomp, upstream), Copyright (c) 2026 SkywardRecomp contributors |
| android-recomp (mamcjr), LASRecompAndroid | Android fixes: floating-point state, pipeline cache | MIT, Copyright (c) 2026 Peiikai |
| [Savage Wind Recomp](https://github.com/Revivedx/SavageWindRecomp), [SavageWind-Coop](https://github.com/Jaumjvrs/SavageWind-Coop), BOTW-VR-RECOMP | co-op transport ideas and code, VR maths, performance display | MIT, Copyright (c) 2026 Revivedx and the Savage Wind Recomp contributors |
| [zeldaret/ss](https://github.com/zeldaret/ss) | names and structures of the game (facts; the decompilation is CC0) | CC0 |
| sshd-save-downgrade (Robert Neagu) | the layout of the save file | MIT, Copyright (c) 2026 Robert Neagu |
| ss-coop (ItsPainY) | ideas for safe sharing of story flags | CC0 |

Large parts of the VR, co-op, streaming and treadmill code come from a Breath of the Wild recompilation by the author of this fork, itself based on LAS Recomp (MIT).
Which file came from where: [sshd/PORTED.md](sshd/PORTED.md).

## Techniques and libraries

- [Dear ImGui](https://github.com/ocornut/imgui) (MIT), [SMAA](https://github.com/iryoku/smaa) (MIT), [AMD FidelityFX](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) FSR and CAS (MIT),
  ambient occlusion after Jimenez et al. 2016 and Intel XeGTAO (MIT), [xxHash](https://github.com/Cyan4973/xxHash) (BSD 2-clause), [Vulkan Memory Allocator](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator) (MIT),
  [ReShade](https://github.com/crosire/reshade) API headers (BSD 3-clause). Their licence texts are in `third_party/`.
- Built from source or fetched by the build, not included: [SDL](https://libsdl.org) (zlib), [FFmpeg](https://ffmpeg.org) (LGPL 2.1+), [shaderc](https://github.com/google/shaderc) (Apache 2.0),
  [Opus](https://opus-codec.org) (BSD), [volk](https://github.com/zeux/volk) (MIT), the Khronos OpenXR loader (Apache 2.0), [ash](https://github.com/ash-rs/ash) (MIT / Apache 2.0),
  [Capstone](https://www.capstone-engine.org) (BSD), [Unicorn](https://www.unicorn-engine.org) (GPL 2, used only by the build tools), DejaVu Sans.
- Font: [Baloo 2](https://github.com/EkType/Baloo2) by Ek Type (SIL Open Font License, [fonts/Baloo2-OFL.txt](fonts/Baloo2-OFL.txt)).
- [envytools](https://github.com/envytools/envytools) and [Switchbrew](https://switchbrew.org) for documentation.

The exact versions Sky Recomp's own releases use, with links to their source code, are listed in [docs/sky-recomp.md](docs/sky-recomp.md).

## Not included, thanked all the same

- HD textures by [Henriko Magnifico](https://www.henrikomagnifico.com/zelda-skyward-sword-4k) and the other pack authors named in [docs/texture-packs.md](docs/texture-packs.md). Get the packs from them; do not redistribute them.
- [Breeze TTS 2](https://huggingface.co/BreezeBlue/Breeze-TTS-2) by BreezeBlue, the speech model of the voice tools: its weights and what they make are for research and non-commercial use only.
  The computer-made voices in the demo film `docs/media/ghirahim-coop.mp4` were made with it. The film is a free, non-commercial demonstration; please don't use it in anything that earns money.
- The pictures and the film in `docs/media/` show Nintendo's game, partly with the texture packs above. They are not under this project's licence.

## The MIT licence, for all parts marked MIT above

> Permission is hereby granted, free of charge, to any person obtaining a copy
> of this software and associated documentation files (the "Software"), to deal
> in the Software without restriction, including without limitation the rights
> to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
> copies of the Software, and to permit persons to whom the Software is
> furnished to do so, subject to the following conditions:
>
> The above copyright notice and this permission notice shall be included in all
> copies or substantial portions of the Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
> IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
> FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
> AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
> LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
> OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
> SOFTWARE.

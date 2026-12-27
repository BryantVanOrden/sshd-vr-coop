# AMD FidelityFX SDK (FSR 3 upscaling + frame generation)

* Source: https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK, tag `v2.4.0` (commit 7539ae8b6568ad29ed78a753404351daf3b5cca7), fetched 2026-12-19.
* `Kits/FidelityFX/...` here are only the public C headers of the FidelityFX API (MIT, see the header comments), used by `runtime/nvn/vulkan/fsr3.cpp`.
* The runtime is AMD's prebuilt signed DLLs from `Kits/FidelityFX/signedbin/` of the same tag, NOT committed (36 MB each; AMD's binary-only redistribution
  licence, `LICENSE-FidelityFX-SDK.md`: binary form only, no reverse engineering, keep the notice). Put them in `third_party/fidelityfx/bin/` (git-ignored);
  `sshd/tools/build_windows.sh` copies them next to the exe. `sshd/tools/fetch_fidelityfx.sh` downloads and hash-checks them.

| file | bytes | sha256 |
| --- | --- | --- |
| amd_fidelityfx_loader_vk.dll | 39184 | 38a56a01fb3565c0757d9f5c1e4e69de4b65e5f2e5769b323b200dc1f142bab9 |
| amd_fidelityfx_upscaler_vk.dll | 36135696 | 4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7 |
| amd_fidelityfx_framegeneration_vk.dll | 36806928 | d002dabff8c5e71eaa715fc99438cd4dc81230262a7897b16bc402efec3498b4 |

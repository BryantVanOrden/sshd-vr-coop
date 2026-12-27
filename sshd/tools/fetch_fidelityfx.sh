#!/bin/bash
# Fetches AMD's signed FidelityFX Vulkan DLLs (SDK v2.4.0, official GPUOpen repo) into third_party/fidelityfx/bin and checks their sha256.
set -euo pipefail
cd "$(dirname "$0")/../.."
B=https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/v2.4.0/Kits/FidelityFX/signedbin
mkdir -p third_party/fidelityfx/bin
while read -r h f; do
  [ -f "third_party/fidelityfx/bin/$f" ] && echo "$h  third_party/fidelityfx/bin/$f" | sha256sum -c --status && continue
  curl -sSfL -o "third_party/fidelityfx/bin/$f" "$B/$f"
  echo "$h  third_party/fidelityfx/bin/$f" | sha256sum -c
done <<'LIST'
38a56a01fb3565c0757d9f5c1e4e69de4b65e5f2e5769b323b200dc1f142bab9 amd_fidelityfx_loader_vk.dll
4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7 amd_fidelityfx_upscaler_vk.dll
d002dabff8c5e71eaa715fc99438cd4dc81230262a7897b16bc402efec3498b4 amd_fidelityfx_framegeneration_vk.dll
LIST

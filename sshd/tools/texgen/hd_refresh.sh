#!/bin/bash
# Bring the default HD sets (packs\hd_pc 4K, packs\hd_phone 2K) up to date with the newest generated upscales.
# Resumable and cheap (texmatch ~0.2 s per new texture). Usage: bash sshd/tools/texgen/hd_refresh.sh
cd "$(dirname "$0")/../../.." || exit 1
O=${HD_ORIG:-work/orig_all} # decoded originals (romfs_scan.py with an empty pack)
P=${HD_PACKS:-packs}
python sshd/tools/texgen/texmatch.py --orig $O --pack $P/generated/4k --out $P/generated_v2/4k --out2k $P/generated_v2/2k --profile generated
python sshd/tools/texgen/hd_build.py

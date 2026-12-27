#!/bin/bash
# GLSL -> SPIR-V for the rtfx_rt compute shaders (the .spv files are committed: no shader compiler is needed to build the crate)
cd "$(dirname "$0")/shaders" || exit 1
G=${GLSLANG:-${VULKAN_SDK:+$VULKAN_SDK/Bin/}glslangValidator}
for n in verts idx shadow; do
  "${PYTHON:-python}" - $n <<'PY'
import sys
n=sys.argv[1]; L=open(n+'.comp').read().split('\n'); i=0
while L[i].startswith('#'): i+=1
open('_'+n+'.comp','w').write('\n'.join(L[:i])+'\n'+open('common.glsl').read()+'\n'.join(L[i:]))
PY
  $G -V --target-env vulkan1.2 _$n.comp -o $n.spv || exit 1
  rm _$n.comp
done

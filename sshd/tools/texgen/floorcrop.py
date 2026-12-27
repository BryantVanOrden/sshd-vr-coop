#!/usr/bin/env python3
"""Before/after crop of the Skyloft plaza floor: python floorcrop.py <before frame png> <after frame png> <out png>
Crop box = one outdoor scene (lower-left 640x420 of the 1280x720 frame); left = before, right = after."""
import sys
from PIL import Image
b, a, out = sys.argv[1:4]
box = (0, 300, 640, 720)
S = Image.new("RGB", (1280, 420))
S.paste(Image.open(b).convert("RGB").crop(box), (0, 0)); S.paste(Image.open(a).convert("RGB").crop(box), (640, 0))
S.save(out)

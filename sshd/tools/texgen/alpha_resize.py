#!/usr/bin/env python3
"""Resize a replacement texture without damaging what is under its transparency (docs/texture-packs.md "Transparency").

Why: the light sets were resized with premultiplied alpha (quest_set.py, and Pillow does it by itself for RGBA in mk2k.py / texmatch
--out2k): dividing 8-bit colour by a tiny alpha gave saturated red / yellow / green speckles, and alpha 0 became black. The renderer's
mips average those into the visible edge, so leaves get dark and coloured rims.

What alpha means is decided from the GAME'S ORIGINAL texture (classify):
  opaque    no transparency
  coverage  a cut-out: nearly all alpha near 0 or 255, and the colour under it is black or just the neighbouring colour run outwards
            -> texels under 16/255 take the colour of the nearest opaque texel; each channel resized by itself; alpha as resized
  data      alpha is something else (gloss, mask, soft value): every channel resized by itself, nothing filled, so colour survives
  unclear   could be either: treated as data (never destroys anything), and listed by repair_set.py
Nothing here ever premultiplies or divides by alpha.
"""
import numpy as np
from PIL import Image
from scipy import ndimage

LOW, SOLID = 16, 128


def classify(orig):
    """orig: RGBA PIL image of the game's own texture -> (class, note)"""
    a = np.asarray(orig.convert("RGBA"), np.float32)
    al = a[..., 3]
    if al.min() >= 250:
        return "opaque", ""
    near = float(((al < LOW) | (al > 255 - LOW)).mean())
    zero = float((al < LOW).mean())
    note = f"near0or255={near:.2f} near0={zero:.2f}"
    if zero < 0.002:
        return "data", note + " never-transparent"
    hidden = al < 8
    black = bool(hidden.any()) and float(a[hidden][:, :3].max(1).mean()) < 8
    bleed = False
    solid = al >= SOLID
    if hidden.any() and solid.any():
        dist, idx = ndimage.distance_transform_edt(~solid, return_indices=True)
        edge = hidden & (dist <= 2)
        if edge.any():
            bleed = float(np.abs(a[..., :3][idx[0][edge], idx[1][edge]] - a[..., :3][edge]).mean()) < 24
    note += " hidden=" + ("black" if black else "bleed" if bleed else "own-colour")
    if near >= 0.85 and solid.any():
        return ("coverage" if black or bleed else "unclear"), note
    return ("unclear" if black and zero > 0.25 else "data"), note


def fill_hidden(a):
    """a: float HxWx4. Texels with alpha under LOW take the RGB of the nearest solid texel (in place)."""
    solid = a[..., 3] >= SOLID
    hidden = a[..., 3] < LOW
    if not solid.any() or not hidden.any():
        return a
    idx = ndimage.distance_transform_edt(~solid, return_distances=False, return_indices=True)
    a[..., :3][hidden] = a[..., :3][idx[0][hidden], idx[1][hidden]]
    return a


def resize(im, size, cls):
    """RGBA image -> RGBA image of `size`, channel by channel in float (Lanczos)."""
    a = np.array(im.convert("RGBA"), np.float32)
    if cls == "coverage":
        fill_hidden(a)
    if tuple(size) != im.size:
        a = np.stack([np.asarray(Image.fromarray(np.ascontiguousarray(a[..., c]), "F").resize(size, Image.LANCZOS)) for c in range(4)], -1)
    a = np.clip(a + 0.5, 0, 255).astype(np.uint8).astype(np.float32)
    if cls == "coverage":
        fill_hidden(a)
    return Image.fromarray(a.astype(np.uint8), "RGBA")

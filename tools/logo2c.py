#!/usr/bin/env python3
"""Make desk/beats_logo.c from desk/beats_logo.svg: Beats' logo as A8 masks
(alpha only, drawn in the theme's text colour), 22 px tall for the launcher
and the switcher, 64 px for the top of a chat.  Needs rsvg-convert and
ImageMagick.   tools/logo2c.py"""
import os
import subprocess

B = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SVG = os.path.join(B, "desk", "beats_logo.svg")
SIZES = (22, 64)


def mask(h):
    """the logo h px tall: (w, bytes), white on nothing -> coverage"""
    png = subprocess.run(["rsvg-convert", "-h", str(h), SVG], check=True, capture_output=True).stdout
    w = int(subprocess.run(["magick", "png:-", "-format", "%w", "info:"], input=png, check=True,
                           capture_output=True).stdout)
    # flattened on black, the grey is coverage x brightness: the faces that fade
    # to black in the logo fade to nothing
    raw = subprocess.run(["magick", "png:-", "-background", "black", "-flatten", "-colorspace", "gray",
                          "-depth", "8", "gray:-"], input=png, check=True, capture_output=True).stdout
    assert len(raw) == w * h
    return w, raw


out = ["/* Beats' logo (desk/beats_logo.svg), A8 masks: made by tools/logo2c.py */",
       '#include "beats_logo.h"', ""]
for h in SIZES:
    w, raw = mask(h)
    out.append("static const uint8_t px%d[%d * %d] = {" % (h, w, h))
    for y in range(h):
        out.append("\t" + ", ".join("0x%02x" % b for b in raw[y * w:(y + 1) * w]) + ",")
    out.append("};")
    out.append("const lv_image_dsc_t beats_logo_%d = {" % h)
    out.append("\t.header = { .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_A8, .w = %d, .h = %d, .stride = %d }," % (w, h, w))
    out.append("\t.data = px%d," % h)
    out.append("\t.data_size = sizeof(px%d)," % h)
    out.append("};")
    out.append("")
with open(os.path.join(B, "desk", "beats_logo.c"), "w") as f:
    f.write("\n".join(out))

#!/usr/bin/env python3
"""Draws assets/zeroremote.png."""
import os
from PIL import Image, ImageDraw
S = 4
im = Image.new("RGBA", (100 * S, 100 * S), (0, 0, 0, 0))
d = ImageDraw.Draw(im)
def r(x0, y0, x1, y1, rad, c): d.rounded_rectangle([v * S for v in (x0, y0, x1, y1)], rad * S, fill=c)
r(2, 2, 98, 98, 20, (22, 32, 58, 255))
r(14, 20, 86, 68, 6, (228, 236, 250, 255))
r(19, 25, 81, 63, 3, (30, 110, 220, 255))
r(44, 68, 56, 77, 0, (170, 182, 205, 255))
r(32, 76, 68, 82, 3, (228, 236, 250, 255))
d.polygon([(x * S, y * S) for x, y in ((40, 30), (40, 56), (47, 50), (52, 60), (57, 57), (52, 48), (61, 47))], fill=(255, 255, 255, 255))
im.resize((100, 100), Image.LANCZOS).save(os.path.join(os.path.dirname(__file__), "..", "assets", "zeroremote.png"))

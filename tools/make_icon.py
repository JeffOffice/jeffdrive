#!/usr/bin/env python3
"""Draws JeffDrive's icon: a white "J" and a stack of three drives on graphite,
a rounded square like the JeffOffice apps' icons.

    tools/make_icon.py

Writes resources/app.png (256 px; the Mac .icns and the Linux icon are made from
it) and resources/app.ico (16 to 256 px, for Windows). Needs Python 3 with Pillow.
"""
import os
from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RES = os.path.join(ROOT, "resources")
SCALE = 4  # draw large, then shrink for smooth edges
ACCENT = (0x3A, 0x3D, 0x42)
W = (255, 255, 255)


def rr(d, box, r, **k):
    d.rounded_rectangle([round(v) for v in box], radius=round(r), **k)


def drives(d, x, y, w, h, t, acc):
    # a stack of three drives, each with its light
    gap = t * 0.7; bh = (h - 2 * gap) / 3
    for i in range(3):
        y0 = y + i * (bh + gap)
        rr(d, (x, y0, x + w, y0 + bh), bh * 0.3, fill=W)
        r = bh * 0.2; c = (x + w - bh * 0.55, y0 + bh / 2)
        d.ellipse((c[0] - r, c[1] - r, c[0] + r, c[1] + r), fill=acc)


def icon(size):
    s = size * SCALE
    im = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    d.rounded_rectangle((0, 0, s - 1, s - 1), radius=int(s * 0.22), fill=ACCENT)
    f = ImageFont.truetype(os.path.join(RES, "fonts", "Montserrat-Bold.ttf"), int(s * 0.52))
    b = d.textbbox((0, 0), "J", font=f)
    jw, jh = b[2] - b[0], b[3] - b[1]
    gap, gw = s * 0.06, s * 0.36  # the space after the J, and the stack's width
    x0, y0 = (s - (jw + gap + gw)) / 2, (s - jh) / 2
    d.text((x0 - b[0], y0 - b[1]), "J", font=f, fill=W)
    drives(d, x0 + jw + gap, y0, gw, jh, s * 0.058, ACCENT)
    return im.resize((size, size), Image.LANCZOS)


sizes = [16, 20, 24, 32, 40, 48, 64, 128, 256]
big = icon(256)
big.save(os.path.join(RES, "app.png"))
big.save(os.path.join(RES, "app.ico"), sizes=[(n, n) for n in sizes], append_images=[icon(n) for n in sizes[:-1]])

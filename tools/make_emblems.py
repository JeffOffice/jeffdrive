#!/usr/bin/env python3
"""Draws the three emblems JeffDrive puts on files and folders in a Linux file manager.

    tools/make_emblems.py

Writes resources/emblems/scalable/<name>.svg and resources/emblems/<n>x<n>/<name>.png (16, 22, 24, 32 px), for the names jeffdrive-synced,
jeffdrive-syncing, and jeffdrive-problem. The packages install them in the hicolor icon theme, under emblems/, so a file manager finds them
by name (app/marksettings.h). Each is a round badge with a white ring and a plain white glyph, thick enough to read at 16 px: a check on green,
circular arrows on the JeffDrive graphite, an exclamation mark on red. Needs Python 3 with Pillow; the same shapes feed the SVG and the PNGs.
"""
import math
import os
from PIL import Image, ImageDraw

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "resources", "emblems")
SIZES = (16, 22, 24, 32)
SCALE = 8          # draw large, then shrink for smooth edges
GRAPHITE = "#3A3D42"
GREEN = "#2E8B57"
RED = "#C8382E"
WHITE = "#FFFFFF"
GRID = 64          # the SVG's own coordinates

# The glyphs, in the 64 x 64 grid. Each is a list of strokes (points, width) and dots (center, radius), all white, round ends.
def arc(a0, a1, r=15.0, c=(32.0, 32.0), steps=24):
    return [(c[0] + r * math.cos(math.radians(a0 + (a1 - a0) * i / steps)), c[1] + r * math.sin(math.radians(a0 + (a1 - a0) * i / steps))) for i in range(steps + 1)]

def head(a, r=15.0, c=(32.0, 32.0)):
    # an arrowhead at angle a (degrees, clockwise from east), pointing the way the arc runs (clockwise)
    p = (c[0] + r * math.cos(math.radians(a)), c[1] + r * math.sin(math.radians(a)))
    t = (-math.sin(math.radians(a)), math.cos(math.radians(a)))   # clockwise tangent
    n = (math.cos(math.radians(a)), math.sin(math.radians(a)))    # outward
    tip = (p[0] + t[0] * 10, p[1] + t[1] * 10)
    return [tip, (p[0] + n[0] * 10.5, p[1] + n[1] * 10.5), (p[0] - n[0] * 10.5, p[1] - n[1] * 10.5)]

SYNC_STROKES = [(arc(208, 308, r=16.5), 7.5), (arc(28, 128, r=16.5), 7.5)]
SYNC_HEADS = [head(308, r=16.5), head(128, r=16.5)]
EMBLEMS = {
    "jeffdrive-synced": (GREEN, [([(18, 33), (28, 43), (47, 22)], 8.0)], [], []),
    "jeffdrive-syncing": (GRAPHITE, SYNC_STROKES, [], SYNC_HEADS),
    "jeffdrive-problem": (RED, [([(32, 17), (32, 36)], 8.0)], [((32, 47.5), 4.8)], []),
}

def pts(p):
    return " ".join("%.2f,%.2f" % q for q in p)

def svg(color, strokes, dots, heads):
    o = ['<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">',
         '  <circle cx="32" cy="32" r="28.5" fill="%s" stroke="%s" stroke-width="3"/>' % (color, WHITE)]
    for p, w in strokes:
        o.append('  <polyline points="%s" fill="none" stroke="%s" stroke-width="%g" stroke-linecap="round" stroke-linejoin="round"/>' % (pts(p), WHITE, w))
    for c, r in dots:
        o.append('  <circle cx="%g" cy="%g" r="%g" fill="%s"/>' % (c[0], c[1], r, WHITE))
    for h in heads:
        o.append('  <polygon points="%s" fill="%s" stroke="%s" stroke-width="2" stroke-linejoin="round"/>' % (pts(h), WHITE, WHITE))
    o.append("</svg>")
    return "\n".join(o) + "\n"

def png(color, strokes, dots, heads, size):
    s = size * SCALE
    k = s / GRID
    im = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    def X(p): return [(x * k, y * k) for x, y in p]
    d.ellipse((3 * k, 3 * k, 61 * k, 61 * k), fill=WHITE)
    d.ellipse((4.5 * k, 4.5 * k, 59.5 * k, 59.5 * k), fill=color)
    for p, w in strokes:
        q = X(p)
        d.line(q, fill=WHITE, width=round(w * k), joint="curve")
        for x, y in q:
            r = w * k / 2
            d.ellipse((x - r, y - r, x + r, y + r), fill=WHITE)
    for c, r in dots:
        x, y = c[0] * k, c[1] * k
        d.ellipse((x - r * k, y - r * k, x + r * k, y + r * k), fill=WHITE)
    for h in heads:
        d.polygon(X(h), fill=WHITE)
    return im.resize((size, size), Image.LANCZOS)

def main():
    os.makedirs(os.path.join(OUT, "scalable"), exist_ok=True)
    for name, (color, strokes, dots, heads) in EMBLEMS.items():
        with open(os.path.join(OUT, "scalable", name + ".svg"), "w") as f:
            f.write(svg(color, strokes, dots, heads))
        for size in SIZES:
            d = os.path.join(OUT, "%dx%d" % (size, size))
            os.makedirs(d, exist_ok=True)
            png(color, strokes, dots, heads, size).save(os.path.join(d, name + ".png"), optimize=True)

if __name__ == "__main__":
    main()

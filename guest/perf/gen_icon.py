#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

"""Draws the Perf app's Home Screen icon: a gauge, its needle well to the right.

  gen_icon.py DIR    writes AppIcon60x60@2x.png and AppIcon60x60@3x.png into DIR

The pictures are made here from a few shapes (no drawing library, no picture in the
repository): scripts/build-perf.sh runs this into the app's bundle, where Info.plist's
CFBundleIconFiles names them. Square and opaque; iOS rounds the corners.
"""
import math
import struct
import sys
import zlib

SUPER = 3                    # samples a pixel, each way
START, SWEEP = 225.0, 270.0  # the dial: from the lower left, clockwise, to the lower right
NEEDLE = 0.78                # where the needle points, as a part of the dial


def mix(a, b, t):
    return tuple(x + (y - x) * t for x, y in zip(a, b))


def dial_colour(t):
    green, yellow, red = (52, 199, 89), (255, 204, 0), (255, 69, 58)
    return mix(green, yellow, t * 2) if t < 0.5 else mix(yellow, red, t * 2 - 1)


def along(angle):
    """How far clockwise from the dial's start a direction is, in degrees."""
    return (START - angle) % 360.0


def segment_distance(px, py, ax, ay, bx, by):
    dx, dy = bx - ax, by - ay
    t = max(0.0, min(1.0, ((px - ax) * dx + (py - ay) * dy) / (dx * dx + dy * dy)))
    return math.hypot(px - ax - t * dx, py - ay - t * dy)


def sample(x, y):
    """The colour at (x, y), both from -1 to 1, y up."""
    colour = mix((28, 32, 48), (10, 12, 20), (1 - y) / 2)  # the night behind the dial
    cy = -0.12  # the dial's centre, a little under the icon's
    r = math.hypot(x, y - cy)
    turned = along(math.degrees(math.atan2(y - cy, x)))
    if 0.56 <= r <= 0.72 and turned <= SWEEP:
        colour = dial_colour(turned / SWEEP)
    # The dial's ends are round.
    for t in (0.0, 1.0):
        a = math.radians(START - SWEEP * t)
        if math.hypot(x - 0.64 * math.cos(a), y - cy - 0.64 * math.sin(a)) <= 0.08:
            colour = dial_colour(t)
    a = math.radians(START - SWEEP * NEEDLE)
    if segment_distance(x, y, 0.0, cy, 0.5 * math.cos(a), cy + 0.5 * math.sin(a)) <= 0.045:
        colour = (245, 245, 250)
    if r <= 0.12:
        colour = (245, 245, 250)
    return colour


def render(size):
    n = size * SUPER
    rows = []
    for py in range(size):
        row = bytearray([0])  # the PNG filter of the row: none
        for px in range(size):
            total = [0.0, 0.0, 0.0]
            for sy in range(SUPER):
                for sx in range(SUPER):
                    x = ((px * SUPER + sx + 0.5) / n) * 2 - 1
                    y = 1 - ((py * SUPER + sy + 0.5) / n) * 2
                    for i, v in enumerate(sample(x, y)):
                        total[i] += v
            row += bytes(int(round(v / (SUPER * SUPER))) for v in total)
        rows.append(bytes(row))
    return b"".join(rows)


def chunk(kind, data):
    body = kind + data
    return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body))


def png(size):
    header = struct.pack(">IIBBBBB", size, size, 8, 2, 0, 0, 0)  # 8 bits, RGB
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(render(size), 9))
            + chunk(b"IEND", b""))


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    for scale in (2, 3):
        with open(f"{sys.argv[1]}/AppIcon60x60@{scale}x.png", "wb") as f:
            f.write(png(60 * scale))


if __name__ == "__main__":
    main()

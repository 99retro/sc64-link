#!/usr/bin/env python3
"""Build the SC64 Link logo: the SummerCart64 logo with LINK set under the C, on the same slant.

The SummerCart64 logo is (c) Mateusz Faderewski, from https://github.com/Polprzewodnikowy/SummerCart64
(assets/sc64_logo.svg, GPL-3.0); its 13 shapes are in sc64_paths.txt, as they are there.

    python3 make_logo.py        # writes logo.svg, icon.svg and the PNGs (needs rsvg-convert)
"""
import subprocess

LETTERS = {  # 18 wide, 24 tall, 6 thick, like the 64
    "L": [(0, 0), (6, 0), (6, 18), (18, 18), (18, 24), (0, 24)],
    "I": [(0, 0), (18, 0), (18, 6), (12, 6), (12, 18), (18, 18), (18, 24), (0, 24), (0, 18), (6, 18), (6, 6), (0, 6)],
    "N": [(0, 0), (6, 0), (12, 13), (12, 0), (18, 0), (18, 24), (12, 24), (6, 11), (6, 24), (0, 24)],
    "K": [(0, 0), (6, 0), (6, 9), (12, 0), (18, 0), (10.5, 11.5), (18, 24), (12, 24), (6, 14.5), (6, 24), (0, 24)],
}
X0, Y0, PITCH, SLANT = 147.1, 174.8, 25.0, 4.99571 / 18.64423      # under the C, parallel to its lower edge
RED = "#c40027"


def link():
    out = []
    for i, letter in enumerate("LINK"):
        points = " ".join(f"{X0 + i * PITCH + x:.2f},{Y0 + y - SLANT * (i * PITCH + x):.2f}" for x, y in LETTERS[letter])
        out.append(f'<polygon fill="{RED}" points="{points}"/>')
    return "\n  ".join(out)


def svg(view, width, height):
    shapes = "\n  ".join(f'<path fill="{fill}" d="{d}"/>' for fill, d in PATHS)
    return (f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="{view}" width="{width}" height="{height}">\n'
            f'  <title>SC64 Link</title>\n  {shapes}\n  {link()}\n</svg>\n')


PATHS = [tuple(line.rstrip("\n").split("\t")) for line in open(__file__.replace("make_logo.py", "sc64_paths.txt"))]
open("logo.svg", "w").write(svg("8 4 240 200", 480, 400))
open("icon.svg", "w").write(svg("0 -24 256 256", 256, 256))          # square, for app icons
for name, source, size in (("logo.png", "logo.svg", 480), ("logo@2x.png", "logo.svg", 960), ("icon.png", "icon.svg", 256),
                           ("icon@2x.png", "icon.svg", 512)):
    subprocess.run(["rsvg-convert", "-w", str(size), source, "-o", name], check=True)

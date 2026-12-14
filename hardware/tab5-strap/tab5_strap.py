#!/usr/bin/env python3
"""One back strap that runs the width of the deck and ties the Tab5 Keyboard
to the Tab5.

A bar lies across the keyboard's back just below the seam and screws into the
keyboard's two brass inserts. Three tabs reach up over the seam into the
Tab5's bottom row of brass inserts (both corners and the middle one).

Coordinates are the deck seen from the FRONT: X from the left edge (0..128),
Y up from the Tab5/keyboard seam, Z = 0 on the face that touches the deck.
Tab5 insert positions come from M5Stack's Tab5 model; the keyboard inserts and
the case screws come from a photo of the deck's back scaled from those, so:
  - the middle Tab5 hole is round and is the datum,
  - the corner Tab5 holes are slotted along X (ASA shrinks ~0.5 % over 120 mm),
  - the keyboard holes are slotted along Y and a little wider.

Print flat, outer face down (the pockets then face up and need no bridging).
ASA, 0.2 mm layers, 100 % infill or 6 walls. Screws: 5 x M3x8.

Requires: pip install manifold3d numpy
"""
import sys

import numpy as np
from manifold3d import CrossSection, Manifold

W = 128.0
T = 4.5                  # thickness
EDGE = 0.5               # stay this far inside the side edges
R_TAB = 4.8              # tab end radius round a Tab5 insert
BAR = (-14.0, -3.5)      # bar band on the keyboard back (Y0, Y1)
R_CORNER = 3.0           # bar corner rounding
HOLE = 3.5               # M3 clearance
TAB5_SLOT = 0.8          # corner Tab5 holes: half-length along X
KB_SLOT, KB_HOLE = 1.2, 4.0   # keyboard holes: half-length along Y, width
RELIEF_D, RELIEF_H = 8.0, 1.2  # pockets over flush case screws (contact face)

TAB5_INSERTS = [(3.97, 4.03), (76.98, 3.97), (124.03, 4.03)]
KB_INSERTS = [(15.1, -8.45), (112.9, -8.45)]
CASE_SCREWS = [(4.8, -2.9), (123.2, -2.9),   # keyboard corner screws
               (10.5, 4.6), (70.8, 4.6)]     # Tab5 rim screws by the inserts

# keep-outs on the back (X0, X1, Y0, Y1)
KEEP_OUT = {
    "ExtPort header": (18.1, 33.8, -3.0, 6.2),
    "battery": (82.3, 119.4, 9.5, 80.0),
    "LoRa module": (24.5, 84.2, 15.8, 73.6),
}


def circle(c, r, n=64):
    return CrossSection.circle(r, n).translate(c)


def rect(x0, x1, y0, y1):
    return CrossSection.square([x1 - x0, y1 - y0]).translate([x0, y0])


def stadium(a, b, r):
    return (circle(a, r) + circle(b, r)).hull()


def outline():
    y0, y1 = BAR
    x0, x1 = EDGE, W - EDGE
    r = R_CORNER
    bar = (circle((x0 + r, y0 + r), r) + circle((x1 - r, y0 + r), r)
           + circle((x0 + r, y1 - r), r) + circle((x1 - r, y1 - r), r)).hull()
    shape = bar
    for (x, y) in TAB5_INSERTS:
        foot = rect(x - R_TAB, x + R_TAB, y1 - 1, y1)
        shape += (circle((x, y), R_TAB) + foot).hull()
    # corner tabs are wider at the foot so the side edge runs straight down
    shape += rect(x0, TAB5_INSERTS[0][0], y0 + r, TAB5_INSERTS[0][1])
    shape += rect(TAB5_INSERTS[2][0], x1, y0 + r, TAB5_INSERTS[2][1])
    return shape ^ rect(x0, x1, -100, 100)


def strap():
    shape = outline()
    body = Manifold.extrude(shape, T)
    cut = lambda cs: Manifold.extrude(cs, T + 2).translate([0, 0, -1])
    mid = TAB5_INSERTS[1]
    body -= cut(circle(mid, HOLE / 2))
    for (x, y) in (TAB5_INSERTS[0], TAB5_INSERTS[2]):
        body -= cut(stadium((x - TAB5_SLOT, y), (x + TAB5_SLOT, y), HOLE / 2))
    for (x, y) in KB_INSERTS:
        body -= cut(stadium((x, y - KB_SLOT), (x, y + KB_SLOT), KB_HOLE / 2))
    for c in CASE_SCREWS:
        body -= Manifold.extrude(circle(c, RELIEF_D / 2), RELIEF_H + 1).translate([0, 0, -1])
    return body, shape


def check(shape):
    for name, (x0, x1, y0, y1) in KEEP_OUT.items():
        overlap = (shape ^ rect(x0, x1, y0, y1)).area()
        assert overlap < 1e-6, f"strap overlaps the {name} by {overlap:.2f} mm^2"


def to_stl(m, path):
    mesh = m.to_mesh()
    v = np.asarray(mesh.vert_properties)[:, :3]
    tri = v[np.asarray(mesh.tri_verts)]
    n = np.cross(tri[:, 1] - tri[:, 0], tri[:, 2] - tri[:, 0])
    n /= np.linalg.norm(n, axis=1, keepdims=True) + 1e-12
    rec = np.zeros(len(tri), dtype=[("n", "<f4", 3), ("v", "<f4", (3, 3)), ("a", "<u2")])
    rec["n"], rec["v"] = n, tri
    with open(path, "wb") as fh:
        fh.write(b"tab5-strap".ljust(80, b" "))
        fh.write(np.uint32(len(tri)).tobytes())
        fh.write(rec.tobytes())


if __name__ == "__main__":
    out = sys.argv[1] if len(sys.argv) > 1 else "tab5_strap.stl"
    body, shape = strap()
    check(shape)
    # print orientation: flip about X so the outer face is on the bed
    printed = body.rotate([180, 0, 0]).translate([0, 0, T])
    lo, hi = np.array(printed.bounding_box()[:3]), np.array(printed.bounding_box()[3:])
    print(f"strap {body.volume():.0f} mm^3 (~{body.volume() * 1.07e-3:.1f} g ASA); "
          f"{hi[0]-lo[0]:.1f} x {hi[1]-lo[1]:.1f} x {hi[2]-lo[2]:.1f} mm")
    to_stl(printed, out)
    print("wrote", out)

#!/usr/bin/env python3
"""Build the street mesh and the rain gages from the extracted WASHTREET data.

usage: python3 -I build_model.py EXTRACTED_DIR DECKS_DIR
Writes DECKS_DIR/street_mesh.inc (vertices, quads, couplings) and
DECKS_DIR/rain_{30,50,80}.inc (one gage per vessel of the 0.5 m rain grid).
Coordinates are those of the data set: x across the road from the curb, y along
it, z the levelled datum of XYZ_Puntual.xyz.
"""
import glob
import sys

import numpy as np
from scipy.spatial import cKDTree

SRC, OUT = sys.argv[1], sys.argv[2]

# --- grid lines (m). The load zones (0.15, 0.30, 1.0, 2.0), the pot edges
# (0.02, 0.32) and the vacuumed strips (0.30, 2.0) all fall on lines.
XL = np.r_[-1.2, -0.9, -0.6, -0.4, -0.2, -0.05, 0, 0.02, 0.06, 0.105, 0.15, 0.2,
           0.25, 0.30, 0.32, 0.4, 0.5, 0.62, 0.75, 0.87, 1.0, 1.15, 1.3, 1.47,
           1.64, 1.82, 2.0, np.linspace(2.2, 4.5, 13)]
YL = np.r_[np.arange(0, 5.8001, 0.05), 5.82, 6.0]          # last two: channel
POTS = {"GP1": (0.02, 0.32, 1.4, 1.7), "GP2": (0.02, 0.32, 5.0, 5.3)}
SINK = 0.03          # pot cells lie this far below the street (assumed, numerical)
CH_X1 = 5.5          # channel runs from x = -1.2 to 5.5: 6.7 m
CH_SLOPE = 0.0142    # table 2 of the physical model description
CH_TOP = 0.78        # channel bed at its upper end (assumed: below the street edge)

sfm = np.loadtxt(glob.glob(f"{SRC}/3_*/3_*/XYZ_SFM.xyz")[0])
keep = np.ones(len(sfm), bool)
for x0, x1, y0, y1 in POTS.values():   # the grate and its rim are not street
    keep &= ~((sfm[:, 0] > x0 - 0.02) & (sfm[:, 0] < x1 + 0.03)
              & (sfm[:, 1] > y0 - 0.03) & (sfm[:, 1] < y1 + 0.03))
sfm = sfm[keep]
tree = cKDTree(sfm[:, :2])


def ground(x, y, r):
    """median surveyed level within r of (x, y), widening until there is data"""
    # the curb face (-0.05 < x < 0) is smeared in the survey: read clear of it
    xq = 0.04 if 0 <= x < 0.04 else -0.07 if -0.07 < x < 0 else x
    side = xq > 0
    while True:
        i = np.array(tree.query_ball_point((xq, min(max(y, 0.0), 5.8)), r), int)
        i = i[(sfm[i, 0] > 0.015) == side] if len(i) else i
        if len(i) >= 10:
            return float(np.median(sfm[i, 2]))
        r *= 1.4


xl = np.r_[XL, 4.75, 5.0, 5.25, CH_X1]                      # channel extension
nx, nstreet = len(xl), len(XL)
vid, verts, quads = {}, [], []


def vertex(i, j):
    if (i, j) not in vid:
        x, y = xl[i], YL[j]
        if y > 5.81 or x > 4.5:
            z = CH_TOP - CH_SLOPE * (x + 1.2)
        else:
            z = ground(x, y, 0.025 if x < 0.4 else 0.05)
            for x0, x1, y0, y1 in POTS.values():
                if x0 + 1e-6 < x < x1 - 1e-6 and y0 + 1e-6 < y < y1 - 1e-6:
                    z -= SINK
        vid[i, j] = len(verts)
        verts.append((x, y, z))
    return vid[i, j]


ZONES = [(0, 0.15, "Z1"), (0.15, 0.30, "Z2"), (0.30, 1.0, "Z3"), (1.0, 2.0, "Z4")]
pot_cells = {k: [] for k in POTS}
end_cells = []
for j in range(len(YL) - 1):
    yc = 0.5 * (YL[j] + YL[j + 1])
    channel = yc > 5.8
    for i in range(nx - 1 if channel else nstreet - 1):
        if xl[i] >= 4.5 - 1e-9 and j == len(YL) - 3:        # no street beyond x=4.5
            continue
        xc = 0.5 * (xl[i] + xl[i + 1])
        tag = "ROAD" if xc > 0 else "WALK"
        if channel:
            tag = "CHAN"
        elif yc > 0.3:
            tag = next((t for a, b, t in ZONES if a < xc < b), tag)
        for k, (x0, x1, y0, y1) in POTS.items():
            if not channel and x0 < xc < x1 and y0 < yc < y1:
                tag = k
                pot_cells[k].append(len(quads))
            elif not channel and 0 < xc < x0 and y0 < yc < y1:
                tag = "CURB"         # beside a pot: no sediment was laid there
        if channel and i == nx - 2:
            end_cells.append(len(quads))
        quads.append((vertex(i, j), vertex(i + 1, j), vertex(i + 1, j + 1),
                      vertex(i, j + 1), tag))

V = np.array(verts)
with open(f"{OUT}/street_mesh.inc", "w") as f:
    f.write("[2D_VERTICES]\n")
    f.writelines(f"{x:g} {y:g} {z:.4f}\n" for x, y, z in verts)
    f.write("[2D_QUADS]\n;; vertices, Manning n, initial depth, tag\n")
    f.writelines(f"{a} {b} {c} {d} {{n_{'CH' if t == 'CHAN' else 'ST'}}} 0 {t}\n"
                 for a, b, c, d, t in quads)
    f.write("[2D_TRIANGLE_NODE_MAP]\n;; cell, node, Cd, area (m2)\n")
    for k, cells in {**pot_cells, "BOX": end_cells}.items():
        for c in cells:
            q = V[list(quads[c][:4])]
            a = (q[:, 0].max() - q[:, 0].min()) * (q[:, 1].max() - q[:, 1].min())
            f.write(f"{c} {k} 0.65 {a:.6f}\n")

print(len(verts), "vertices", len(quads), "cells")
for k, cells in {**pot_cells, "BOX": end_cells}.items():
    zc = [V[list(quads[c][:4]), 2].mean() for c in cells]
    print(k, len(cells), "coupled cells, lowest / highest bed", min(zc), max(zc))
for k, (x0, x1, y0, y1) in POTS.items():
    m = [z for x, y, z in verts if abs(x - x1) < 1e-6 and y0 <= y <= y1]
    print(k, "street level at the pot", np.mean(m))

for inten in (30, 50, 80):
    r = np.loadtxt(glob.glob(f"{SRC}/2_*/2_*/Rain_intensity_{inten}mmh.csv")[0],
                   delimiter=";", skiprows=1)
    with open(f"{OUT}/rain_{inten}.inc", "w") as f:
        f.write("[RAINGAGES]\n;; one gage per vessel of the measured intensity map\n")
        f.writelines(f"R{i} INTENSITY 0:05 1.0 TIMESERIES R{i}\n" for i in range(len(r)))
        f.write("[TIMESERIES]\n")
        f.writelines(f"R{i} 01/01/2026 0:00 {v:g}\nR{i} 01/01/2026 0:05 0\n" for i, (_, _, v) in enumerate(r))
        f.write("[SYMBOLS]\n")
        f.writelines(f"R{i} {x:g} {y:g}\n" for i, (x, y, _) in enumerate(r))

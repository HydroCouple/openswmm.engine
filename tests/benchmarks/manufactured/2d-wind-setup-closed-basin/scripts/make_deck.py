#!/usr/bin/env python3
"""Write the closed-basin wind-setup deck (2D surface wind stress, Chapter 9 section 9.10).

A closed 10 km x 1 km rectangular basin, flat bed at -2.00 m, still water at 0 m (depth
h0 = 2.00 m), 250 m squares split into 320 triangles, Manning n 0.02, steady wind from the
west (FROM bearing 270) for 3 days.

usage: make_deck.py OUT_DIR SPEED_MPS [FULL_SWE|LOCAL_INERTIAL] [RECONSTRUCTION_ORDER] [REST|EXACT]

START REST (default) begins with still water at 0 m, so the wind spins up a seiche (period
2L/sqrt(g*h0) = 75 min) that Manning friction damps only slowly at mm/s speeds. START EXACT
begins on the exact steady profile (exact.py) at each cell centroid, so any velocity left
at the end is the scheme's own imbalance, not a decaying seiche.
"""
import os
import sys

from exact import DX, H0, L, W, profile

out, speed = sys.argv[1], float(sys.argv[2])
momentum = sys.argv[3] if len(sys.argv) > 3 else "FULL_SWE"
order = int(sys.argv[4]) if len(sys.argv) > 4 else 1
start = sys.argv[5].upper() if len(sys.argv) > 5 else "REST"
dx, h0, n = DX, H0, 0.02
nx, ny = int(L / dx), int(W / dx)
os.makedirs(out, exist_ok=True)
vid = lambda i, j: j * (nx + 1) + i
verts = [(i * dx, j * dx, -h0) for j in range(ny + 1) for i in range(nx + 1)]
tris = []
for j in range(ny):
    for i in range(nx):
        a, b, c, d = vid(i, j), vid(i + 1, j), vid(i + 1, j + 1), vid(i, j + 1)
        tris += [(a, b, c), (a, c, d)]
with open(os.path.join(out, "basin.2dm"), "w") as f:
    f.write("[2D_VERTICES]\n" + "".join(f"{x} {y} {z}\n" for x, y, z in verts))
    f.write("[2D_TRIANGLES]\n" + "".join(f"{a} {b} {c} {n}\n" for a, b, c in tris))
    eta = profile(speed) if start == "EXACT" else (lambda x: 0.0)
    cx = [(verts[a][0] + verts[b][0] + verts[c][0]) / 3.0 for a, b, c in tris]
    f.write("[2D_INITIAL_HGL]\n" + "".join(f"{k} {float(eta(x)):.9f}\n" for k, x in enumerate(cx)))
with open(os.path.join(out, "basin.inp"), "w") as f:
    f.write(f"""[TITLE]
Wind setup in a closed basin: {speed:g} m/s from the west, {momentum}, order {order}, start {start}

[OPTIONS]
FLOW_UNITS           CMS
FLOW_ROUTING         DYNWAVE
START_DATE           01/01/2021
START_TIME           00:00
REPORT_START_DATE    01/01/2021
REPORT_START_TIME    00:00
END_DATE             01/04/2021
END_TIME             00:00
REPORT_STEP          00:15:00
ROUTING_STEP         0:00:05

[OUTFALLS]
O1  0  FREE  NO

[COORDINATES]
O1  -5000  -5000

[TIMESERIES]
WSPD 01/01/2021 00:00 {speed}
WSPD 01/05/2021 00:00 {speed}
WDIR 01/01/2021 00:00 270
WDIR 01/05/2021 00:00 270

[2D_OPTIONS]
REPORT_2D              YES
OUTPUT_FILE            basin.2d.h5
RAINFALL_MODE          NONE
MOMENTUM_EQUATION      {momentum}
RECONSTRUCTION_ORDER   {order}
REPORT_2D_VARIABLES    DEPTH VELOCITY
DRY_DEPTH              0.003
MAX_TIMESTEP           30
WIND_STRESS            YES
WIND_SPEED_SERIES      WSPD
WIND_DIRECTION_SERIES  WDIR
WIND_SPEED_UNITS       MPS

[2D_MESH_FILE]
FILE basin.2dm
""")

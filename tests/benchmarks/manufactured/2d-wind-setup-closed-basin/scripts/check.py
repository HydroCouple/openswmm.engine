#!/usr/bin/env python3
"""Compare a closed-basin run (make_deck.py) with the exact steady wind setup.

The exact steady profile is in exact.py.

Reports, over the last 12 h of the run (48 report steps):
  rise_walls  eta(L) - eta(0) of the exact profile (wall to wall)
  rise_cells  model vs exact between the outermost cell centroids (x = 125 m and 9875 m),
              the mean head of the cells in each end column
  max |model - exact| over all cells, and the residual speed (max and mean |u|), split into
  the mean downwind velocity and the oscillation at the basin centre (the 75-min seiche)

usage: check.py RUN_DIR SPEED_MPS
"""
import sys

import h5py
import numpy as np

from exact import H0, L as LBASIN, drag, kinematic_stress, profile

run, U = sys.argv[1], float(sys.argv[2])
k, cd = kinematic_stress(U), drag(U)
L, h0 = LBASIN, H0
with h5py.File(f"{run}/basin.2d.h5", "r") as f:
    head = f["Mesh2_face_head"][:]
    x = f["Mesh2_face_x"][:]
    vx, vy = f["Mesh2_face_vx"][:], f["Mesh2_face_vy"][:]
last = head[-48:].mean(0)
speed = np.hypot(vx[-48:], vy[-48:])
exact = profile(U)
west, east = x < 250, x > L - 250
print(f"U {U:g} m/s  Cd {cd:.4e}  k {k:.4e} m2/s2  h0 {h0:.2f} m")
print(f"rise_walls exact {exact(L) - exact(0):.4f} m")
print(f"rise_cells model {last[east].mean() - last[west].mean():.4f} m  "
      f"exact {exact(x[east].mean()) - exact(x[west].mean()):.4f} m")
print(f"max |model - exact| {np.abs(last - exact(x)).max():.2e} m")
print(f"residual speed max {speed.max():.2e} m/s  mean {speed.mean():.2e} m/s")
mid = (x > 4750) & (x < 5250)
print(f"mean downwind vx {vx[-48:].mean():.2e} m/s (steady part)  "
      f"basin-centre oscillation std {vx[-48:, mid].mean(1).std():.2e} m/s (seiche part)")

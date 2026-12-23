#!/usr/bin/env python3
"""
Generate reference CSV for the reaction-logistic-biofilm-detachment benchmark.

dX/dt = mu*X*(1 - X/Xmax) - kd*X

This is logistic with rate r = mu - kd and capacity K = Xmax*(1 - kd/mu).

Output: ../reference.csv
"""

import math
import pathlib

MU = 0.01     # 1/s
KD = 0.002    # 1/s
XMAX = 100.0  # mg/L
X0 = 5.0      # mg/L
TIMES = [100.0 * i for i in range(11)]  # s

R = MU - KD
K = XMAX * (1.0 - KD / MU)

out = pathlib.Path(__file__).resolve().parent.parent / "reference.csv"
with out.open("w") as f:
    f.write("# Exact solution: logistic growth with first-order detachment\n")
    f.write("# mu = 0.01 1/s, kd = 0.002 1/s, Xmax = 100 mg/L, X(0) = 5 mg/L\n")
    f.write("# X(t) = K/(1 + (K/X0 - 1)*exp(-r*t)), r = mu - kd, K = Xmax*(1 - kd/mu)\n")
    f.write("t_s,X_mgl\n")
    for t in TIMES:
        x = K / (1.0 + (K / X0 - 1.0) * math.exp(-R * t))
        f.write(f"{t!r},{x!r}\n")

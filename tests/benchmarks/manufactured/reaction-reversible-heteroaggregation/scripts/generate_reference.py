#!/usr/bin/env python3
"""
Generate reference CSV for the reaction-reversible-heteroaggregation benchmark.

dP_free/dt = -kf*P_free + kb*P_het
dP_het/dt  =  kf*P_free - kb*P_het

Closed form: relaxation at rate (kf+kb) towards the attached fraction
kf/(kf+kb); P_free + P_het is constant.

Output: ../reference.csv
"""

import math
import pathlib

KF = 0.02    # 1/s
KB = 0.005   # 1/s
P0 = 100.0   # mg/L, all free at t = 0
TIMES = [20.0 * i for i in range(11)]  # s

out = pathlib.Path(__file__).resolve().parent.parent / "reference.csv"
with out.open("w") as f:
    f.write("# Exact solution: reversible heteroaggregation P_free <-> P_het\n")
    f.write("# kf = 0.02 1/s, kb = 0.005 1/s, P_free(0) = 100 mg/L, P_het(0) = 0\n")
    f.write("# P_het(t) = P0*kf/(kf+kb)*(1 - exp(-(kf+kb)*t)); P_free = P0 - P_het\n")
    f.write("t_s,P_free_mgl,P_het_mgl\n")
    for t in TIMES:
        het = P0 * KF / (KF + KB) * -math.expm1(-(KF + KB) * t)
        f.write(f"{t!r},{P0 - het!r},{het!r}\n")

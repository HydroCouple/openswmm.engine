#!/usr/bin/env python3
"""
Generate reference CSV for the reaction-bateman-dissolution-sorption benchmark.

P_free --k1--> C_dis --k2--> C_sorb   (Bateman chain, k1 != k2)

Output: ../reference.csv
"""

import math
import pathlib

K1 = 0.02    # 1/s, dissolution
K2 = 0.005   # 1/s, sorption
P0 = 100.0   # mg/L, all particulate at t = 0
TIMES = [60.0 * i for i in range(11)]  # s

out = pathlib.Path(__file__).resolve().parent.parent / "reference.csv"
with out.open("w") as f:
    f.write("# Exact Bateman solution: P_free -> C_dis -> C_sorb\n")
    f.write("# k1 = 0.02 1/s, k2 = 0.005 1/s, P_free(0) = 100 mg/L, others 0\n")
    f.write("t_s,P_free_mgl,C_dis_mgl,C_sorb_mgl\n")
    for t in TIMES:
        a = P0 * math.exp(-K1 * t)
        b = P0 * K1 / (K2 - K1) * (math.exp(-K1 * t) - math.exp(-K2 * t)) + 0.0
        f.write(f"{t!r},{a!r},{b!r},{P0 - a - b!r}\n")

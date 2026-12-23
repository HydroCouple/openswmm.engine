#!/usr/bin/env python3
"""
Generate reference CSV for the reaction-heteroaggregation-host-settling benchmark.

dP_free/dt = -kf*P_free + kb*P_het
dP_het/dt  =  kf*P_free - (kb + ks)*P_het

l1, l2 are the eigenvalues of [[-kf, kb], [kf, -(kb+ks)]]. The settled loss
is the analytic integral of ks*P_het, not P0 - P_free - P_het.

Output: ../reference.csv
"""

import math
import pathlib

KF = 0.02    # 1/s
KB = 0.005   # 1/s
KS = 0.01    # 1/s
P0 = 100.0   # mg/L, all free at t = 0
TIMES = [40.0 * i for i in range(11)]  # s

tr = -(KF + KB + KS)
det = KF * KS
root = math.sqrt(tr * tr - 4.0 * det)
L1 = 0.5 * (tr + root)
L2 = 0.5 * (tr - root)

out = pathlib.Path(__file__).resolve().parent.parent / "reference.csv"
with out.open("w") as f:
    f.write("# Exact solution: heteroaggregation with first-order settling of P_het\n")
    f.write("# kf = 0.02 1/s, kb = 0.005 1/s, ks = 0.01 1/s, P_free(0) = 100 mg/L\n")
    f.write("# loss = integral of ks*P_het from 0 to t\n")
    f.write("t_s,P_free_mgl,P_het_mgl,loss_mgl\n")
    for t in TIMES:
        e1, e2 = math.exp(L1 * t), math.exp(L2 * t)
        free = P0 / (L1 - L2) * ((L1 + KB + KS) * e1 - (L2 + KB + KS) * e2)
        het = P0 * KF / (L1 - L2) * (e1 - e2)
        loss = KS * P0 * KF / (L1 - L2) * (math.expm1(L1 * t) / L1 - math.expm1(L2 * t) / L2)
        f.write(f"{t!r},{free!r},{het!r},{loss!r}\n")

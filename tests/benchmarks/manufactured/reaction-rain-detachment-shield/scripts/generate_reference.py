#!/usr/bin/env python3
"""
Generate reference CSV for the reaction-rain-detachment-shield benchmark.

Single-class Hairsine-Rose rain detachment and redetachment in well-mixed water
of constant depth, with rain balanced by a withdrawal at the cell concentration.
With DEP < M_STAR the system is linear:

    d(C)/dt   = a11*C + a12*DEP + b1
    d(DEP)/dt = a21*C + a22*DEP

The closed form is evaluated and then checked against an independent
fourth-order Runge-Kutta integration of the nonlinear system (H = min(.., 1)).

Output: ../reference.csv
"""

import math
import pathlib

RAIN = 360.0     # mm/hr
D = 0.02         # m, water depth (constant)
WS = 5.0e-4      # m/s, settling velocity
A_DET = 2.0e4    # mg/L, detachability of the original soil
A_RED = 2.0e5    # mg/L, detachability of the deposited layer
M_STAR = 2.0e5   # mg/m2, deposited mass that shields completely
TIMES = [60.0 * i for i in range(21)]  # s

P = RAIN / 3600.0        # rain, L/m2/s; the withdrawal is the same
LITRES = 1000.0 * D      # water over 1 m2, L
A11 = -(1000.0 * WS + P) / LITRES
A12 = (A_RED - A_DET) * P / (M_STAR * LITRES)
B1 = A_DET * P / LITRES
A21 = 1000.0 * WS
A22 = -A_RED * P / M_STAR

H_EQ = 1.0 / (1.0 + P * A_RED / (1000.0 * WS * A_DET))
DEP_EQ = H_EQ * M_STAR
C_EQ = A_RED * P * H_EQ / (1000.0 * WS)


def closed_form(t):
    """Eigen-solution from C = DEP = 0; the two eigenvalues are real and distinct."""
    half_trace = 0.5 * (A11 + A22)
    root = math.sqrt(half_trace**2 - (A11 * A22 - A12 * A21))
    l1, l2 = half_trace + root, half_trace - root
    u0, v0 = -C_EQ, -DEP_EQ
    e1, e2 = math.exp(l1 * t), math.exp(l2 * t)
    # exp(A t) = [e1*(A - l2) - e2*(A - l1)] / (l1 - l2)
    s, r = (e1 - e2) / (l1 - l2), (l1 * e2 - l2 * e1) / (l1 - l2)
    u = s * (A11 * u0 + A12 * v0) + r * u0
    v = s * (A21 * u0 + A22 * v0) + r * v0
    return C_EQ + u, DEP_EQ + v


def rates(c, m, withdrawal=P):
    h = min(m / M_STAR, 1.0)
    detach, redetach = A_DET * P * (1.0 - h), A_RED * P * h
    return ((detach + redetach - 1000.0 * WS * c - withdrawal * c) / LITRES,
            1000.0 * WS * c - redetach)


def runge_kutta(t_end, h=0.05, c=0.0, m=0.0, withdrawal=P):
    for _ in range(round(t_end / h)):
        k1 = rates(c, m, withdrawal)
        k2 = rates(c + h / 2 * k1[0], m + h / 2 * k1[1], withdrawal)
        k3 = rates(c + h / 2 * k2[0], m + h / 2 * k2[1], withdrawal)
        k4 = rates(c + h * k3[0], m + h * k3[1], withdrawal)
        c += h / 6 * (k1[0] + 2 * k2[0] + 2 * k3[0] + k4[0])
        m += h / 6 * (k1[1] + 2 * k2[1] + 2 * k3[1] + k4[1])
    return c, m


def split_error(dt):
    """Largest error of rain and withdrawal, then kinetics, step by step, as on the mesh."""
    c = m = worst = 0.0
    for k in range(1, round(TIMES[-1] / dt) + 1):
        c *= LITRES / (LITRES + P * dt)
        c, m = runge_kutta(dt, 0.05, c, m, withdrawal=0.0)
        if k * dt in TIMES:
            c_ref, m_ref = closed_form(k * dt)
            worst = max(worst, abs(c - c_ref) / C_EQ, abs(m - m_ref) / DEP_EQ)
    return worst


rows = []
for t in TIMES:
    c, m = closed_form(t) if t > 0.0 else (0.0, 0.0)
    c_rk, m_rk = runge_kutta(t)
    assert abs(c - c_rk) < 1e-9 * C_EQ and abs(m - m_rk) < 1e-9 * DEP_EQ, (t, c, c_rk, m, m_rk)
    rows.append((t, c, m))

out = pathlib.Path(__file__).resolve().parent.parent / "reference.csv"
with out.open("w") as f:
    f.write("# Closed form: single-class rain detachment with a deposited-layer shield\n")
    f.write(f"# equilibrium: H = {H_EQ!r}, C = {C_EQ!r} mg/L, DEP = {DEP_EQ!r} mg/m2\n")
    f.write(f"# splitting error of the mesh test: {split_error(1.0):.6e} at a 1 s step, "
            f"{split_error(0.5):.6e} at 0.5 s\n")
    f.write("t_s,C_mgl,DEP_mgm2\n")
    for row in rows:
        f.write(",".join(repr(v) for v in row) + "\n")

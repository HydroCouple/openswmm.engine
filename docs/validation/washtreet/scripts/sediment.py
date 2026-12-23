"""Closure, initial load and observables of the wash-off runs."""
import json
import os
import re
import sys

import numpy as np
import pandas as pd

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import washtreet as w  # noqa: E402

DOC = os.path.dirname(w.HERE)
GRADING = json.load(open(f"{DOC}/data_derived/grading.json"))
HYD = json.load(open(f"{DOC}/hydraulic_parameters.json"))
RHO, NU, G = 2557.0, 1.0e-6, 9.81          # measured density; water at 20 C
R = RHO / 1000 - 1
ZONE = {"Z1": 104.0e3, "Z2": 13.3e3, "Z3": 2.6e3, "Z4": 0.6e3}   # mg/m2, measured load
LOAD_G = 99.494                 # on the mesh: zone areas times ZONE (rig: 99.44)
POT_AREA = 0.09
PIPES = {"P1": (0.085, 5.30), "P2": (0.085, 5.25), "P3": (0.19, 3.72), "P45": (0.19, 4.16)}

# defaults: assumed values; what is calibrated is overwritten from sediment_parameters.json
DEFAULT = dict(A_RED=2.0e5, M_STAR=5.0e4, K_E=1.0e-3, F_CR=1.0, K_EP=1.0e-3, K_REL=0.0, F_WS=1.0, F_WP=1.0)


def settling(d):
    """Ferguson and Church (2004), natural grains, C1 = 18, C2 = 1.0 [m/s]"""
    return R * G * d ** 2 / (18 * NU + np.sqrt(0.75 * 1.0 * R * G * d ** 3))


def ustar_crit(d):
    """Shields curve after Soulsby (1997) [m/s]"""
    ds = d * (R * G / NU ** 2) ** (1 / 3)
    theta = 0.30 / (1 + 1.2 * ds) + 0.055 * (1 - np.exp(-0.020 * ds))
    return np.sqrt(theta * R * G * d)


def rxn(sed, p):
    d = np.array(GRADING[sed]["class_d_um"]) * 1e-6
    ws, uc = settling(d), ustar_crit(d)
    K = (1, 2, 3)
    j = lambda f: "\n".join(f.format(k=k) for k in K)
    con = "\n".join(f"CONSTANT WS_{k} {ws[k-1]:.4e}       ; m/s, class median {d[k-1]*1e6:.1f} um\n"
                    f"CONSTANT USC_{k} {uc[k-1]:.4e}      ; m/s, Shields" for k in K)
    return f"""; WASHTREET wash-off, sediment {sed}: three classes of equal mass. Metric, L/s.
; BULK C_k suspended (mg/L); WALL BED_k deposited on street and pipes, TRAP_k in
; the pots (mg/m2); WALL ON marks where the bed exchanges: 1 street, 2 pipe, 0 the
; cells over a pot, which only pass water on.
; rain   Kr   = A_RED * RAIN/3600 / MAX(BED_1+BED_2+BED_3, M_STAR)       [1/s]
;               redetachment of a loose layer (Hairsine-Rose); 0 in the pipes
; flow   Ke_k = rate * MAX((US/(F_CR*USC_k))^2 - 1, 0)                    [1/s]
;               rate K_E on the street, K_EP in the pipes
; settle Ks_k = WS_k / MAX(D, D_MIN)                                      [1/s]
; pot    settle as above; release K_REL * MAX(Q/Q_C - 1, 0)
[REACTION_OPTIONS]
SOLVER RK5
COUPLING FULL
RATE_UNITS SEC
WALL_GEOMETRY YES
AREA_UNITS M2
ATOL 1.0e-4
RTOL 1.0e-4
[REACTION_SPECIES]
{j("BULK C_{k} MG")}
{j("WALL BED_{k} MG")}
{j("WALL TRAP_{k} MG")}
WALL ON MG
[REACTION_COEFFICIENTS]
{con}
CONSTANT D_MIN 1.0e-4
CONSTANT A_RED {p['A_RED']:.5g}      ; mg/L
CONSTANT M_STAR {p['M_STAR']:.5g}     ; mg/m2
CONSTANT K_E {p['K_E']:.5g}        ; 1/s
CONSTANT K_EP {p['K_EP']:.5g}       ; 1/s
CONSTANT F_CR {p['F_CR']:.5g}       ; -
CONSTANT F_WS {p['F_WS']:.5g}       ; settling multiplier, street and pipes
CONSTANT F_WP {p['F_WP']:.5g}       ; settling multiplier, pots
CONSTANT K_REL {p['K_REL']:.5g}      ; 1/s
CONSTANT Q_C 0.1           ; L/s
[REACTION_TERMS]
Kr A_RED * RAIN / 3600 / MAX(BED_1 + BED_2 + BED_3, M_STAR)
KF K_E + (K_EP - K_E) * STEP(ON - 1.5)
wet STEP(AV) * STEP(ON - 0.5)
{j("E_{k} wet * (Kr + KF * MAX((US / (F_CR * USC_{k}))^2 - 1, 0)) * BED_{k}")}
{j("Ks_{k} wet * F_WS * WS_{k} / MAX(D, D_MIN)")}
{j("Kp_{k} STEP(AV) * F_WP * WS_{k} / MAX(D, 0.01)")}
Kq K_REL * MAX(Q / Q_C - 1, 0)
area 1 / MAX(AV, 1.0e-12)
[REACTION_PIPES]
{j("RATE C_{k} E_{k} * AV - Ks_{k} * C_{k}")}
{j("RATE BED_{k} Ks_{k} * C_{k} * area - E_{k}")}
[REACTION_TANKS]
{j("RATE C_{k} Kq * TRAP_{k} * AV - Kp_{k} * C_{k}")}
{j("RATE TRAP_{k} Kp_{k} * C_{k} * area - Kq * TRAP_{k}")}
[REACTION_WALLS]
NODE GP1 {POT_AREA}
NODE GP2 {POT_AREA}
[REACTION_QUALITY]
{chr(10).join(f"LINK {l} ON 2" for l in ("P0", "P1", "P2", "P3", "P45"))}
[REACTION_PARTICLES]
{j("C_{k} BED_{k}")}
"""


def load():
    q = {(z, f"BED_{k}"): m / 3 for z, m in ZONE.items() for k in (1, 2, 3)}
    q.update({(t, "ON"): 1 for t in ("ROAD", "WALK", "CURB", "CHAN", *ZONE)})
    return q


def simulate(rain, sed, p, inc, folder, name, **kw):
    w.write_deck(folder, name, rain, f"WASHTREET wash-off, {rain} mm/h, sediment {sed}", inc,
                 HYD["n_street"], loss_depth=HYD["loss_depth"], loss_rate=HYD["loss_rate"],
                 rxn=rxn(sed, {**DEFAULT, **p}), load=load(), **kw)
    w.run(folder, name)
    return observe(folder, name)


def observe(folder, name):
    """pot inflow and outlet series per class [mg/L], final masses [g]"""
    t, N, L = w.read_out(f"{folder}/{name}.out")
    r = {"t": t, "Q_outlet": L["P45"]["flow"]}
    for k in (1, 2, 3):
        r[f"out_{k}"] = N["OUT"][f"C_{k}"]
    # Pot inflow concentration from the pot's own balance over each 5 s: stored and
    # trapped mass gained, plus what left by the pipe, over the water that came in.
    # (Cell concentration times cell flux in the .h5 is not usable here: the pot
    # cells drain dry between frames.)
    for pot, pipe in (("GP1", "P1"), ("GP2", "P2")):
        q = np.asarray(N[pot]["lateral"], float)
        r[f"Q_{pot}"] = q
        qm = (q + np.r_[0, q[:-1]]) / 2
        for k in (1, 2, 3):
            c = np.asarray(N[pot][f"C_{k}"], float)
            stored = N[pot][f"TRAP_{k}"] * POT_AREA + c * N[pot]["volume"] * 1000
            leave = c * L[pipe]["flow"]
            into = np.diff(stored, prepend=0) / 5 + (leave + np.r_[0, leave[:-1]]) / 2
            r[f"in_{pot}_{k}"] = into                                       # mg/s
            r[f"{pot}_{k}"] = np.where(qm > 0.004, into / np.maximum(qm, 0.004), 0)
    r = pd.DataFrame({k: np.asarray(v)[:120] for k, v in r.items()})
    mass = {}
    for k in (1, 2, 3):
        for pot in ("GP1", "GP2"):
            mass[pot, k] = (N[pot][f"TRAP_{k}"][-1] * POT_AREA + N[pot][f"C_{k}"][-1] * N[pot]["volume"][-1] * 1000) / 1000
        mass["pipes", k] = sum(L[l][f"BED_{k}"][-1] * np.pi * dd * ln for l, (dd, ln) in PIPES.items()) / 1000
        mass["out", k] = float((r.Q_outlet * r[f"out_{k}"]).sum() * 5 / 1000)
    txt = open(f"{folder}/{name}.rpt", encoding="latin-1").read()
    # The .rpt prints 1 g steps. The street keeps the load less what entered the network;
    # the network inflow is taken from the masses above, good to its closure error.
    for k in (1, 2, 3):
        mass["surface", k] = LOAD_G / 3 - sum(mass[c, k] for c in ("GP1", "GP2", "pipes", "out"))
    close = {}
    for title, sps in (("2D Surface Species Continuity", 1), ("Reaction Species Routing", 1),
                       ("2D Attached Species Storage", 3)):
        part = txt[txt.index(title + " "):]
        close[title] = [float(v) for v in
                        re.search(r"Continuity Error \(%\) \.+(.*)", part)[1].split()][:3]
    close["Flow Routing"] = [float(re.search(r"Continuity Error \(%\) \.+(.*)", txt)[1])]
    return r, mass, close

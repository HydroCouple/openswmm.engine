"""Diagnostic: a step of tracer in a uniform channel against the exact solution.

One 650 m reach (A = 0.40 m2, Q = 0.0125 m3/s, D = 0.30 m2/s, no storage, no lateral
inflow) is split into conduits of different lengths. The exact solution does not depend
on the split, so any dependence is the engine's. Writes dispersion_diagnostic.csv.
"""
import csv
from math import erfc, exp, pi, sqrt

import numpy as np
from scipy.special import erfcx

import compare as c
import uvas

O = {"tstart": 8.25, "tfinal": 24.0, "nreach": 1, "isorb": 0, "print": [300.0, 600.0],
     "bc": [(8.25, 3.7), (8.4, 11.4)], "q0": 0.0125,
     "reach": [dict(nseg=650, length=650.0, disp=0.30, area2=0.05, alpha=0.0, qlat=0.0,
                    area=0.40, clat=3.7)]}
U, D = O["q0"] / 0.40, 0.30


def exact(x, t):
    """Step response for a flux (third-type) inlet, which is what an inflow concentration is.

    van Genuchten and Alves (1982), case A2. The fixed-concentration (Ogata-Banks) solution
    arrives D / U**2 = 5.1 minutes earlier and is the wrong reference for this inlet.
    """
    out = []
    for s in np.maximum(t, 1e-9):
        r = 2 * sqrt(D * s)
        g = exp(-((x - U * s) ** 2) / (4 * D * s))
        out.append(0.5 * erfc((x - U * s) / r) + sqrt(U * U * s / (pi * D)) * g
                   - 0.5 * (1 + U * x / D + U * U * s / D) * erfcx((x + U * s) / r) * g)
    return np.array(out)


def main():
    rows = []
    for solver, sub, dx in [("EULERIAN_ARD", 1000.0, 1.0), ("EULERIAN_ARD", 75.0, 1.0),
                            ("EULERIAN_ARD", 19.0, 1.0), ("EULERIAN_ARD", 5.0, 1.0),
                            ("EULERIAN_ARD", 19.0, 0.5), ("LEGACY", 19.0, 1.0)]:
        case = f"diag_{solver.lower()}_sub{int(sub)}_dx{dx}"
        res, bal = c.run_engine(case, O, "CL", solver=solver, sub=sub, dx=dx)
        n = len(uvas.layout(O, sub))
        for j, x in enumerate(O["print"]):
            t = res[0]
            w = t > 8.4
            sim = (res[1][w, j] - 3.7) / 7.7
            ref = exact(x, (t[w] - 8.4) * 3600)
            half = lambda y: c.crossing(t[w], y, 0.5, True)
            # 10-90 % rise time measures the spreading of the front
            width = lambda y: c.crossing(t[w], y, 0.9, True) - c.crossing(t[w], y, 0.1, True)
            rows.append({"solver": solver, "conduits": n, "target_dx_m": dx, "station_m": x,
                         "half_rise_err_min": 60 * (half(sim) - half(ref)),
                         "rise_10_90_engine_min": 60 * width(sim),
                         "rise_10_90_exact_min": 60 * width(ref),
                         "max_abs_err_frac": float(np.abs(sim - ref).max()),
                         "species_continuity_pct": bal["species_continuity_pct"],
                         "warnings": bal["warnings"]})
            print({k: (round(v, 3) if isinstance(v, float) else v) for k, v in rows[-1].items()})
    with open(c.HERE / "dispersion_diagnostic.csv", "w", newline="") as f:
        w = csv.DictWriter(f, rows[0].keys())
        w.writeheader()
        w.writerows(rows)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Stage 1: calibrate the street on the 80 mm/h tests, then predict 50 and 30.

usage: python3 -I hydraulics.py INCLUDE_DIR RUN_DIR
Calibrated on HY05/HY06 only: Manning n of the street, initial and steady surface
loss. Objective: mean NSE of the two pot inflows and the outlet flow.
"""
import itertools
import json
import os
import sys
from concurrent.futures import ThreadPoolExecutor

import h5py
import numpy as np
import pandas as pd

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import washtreet as w  # noqa: E402

INC, RUN = sys.argv[1], sys.argv[2]
DOC = os.path.dirname(w.HERE)
OBS = pd.read_csv(f"{DOC}/data_derived/hydraulic_observations.csv")
LIM = json.load(open(f"{DOC}/acceptance.json"))["hydraulics"]
SURF = {"S7": (.1, 1.048), "S8": (.1, 2.798), "S9": (.1, 4.535),
        "S10": (1, 1.551), "S11": (1, 3.022), "S12": (1, 4.533)}
PIPE = {"S1": "P1", "S2": "P2", "S3": "P3", "S4": "P3", "S5": "P45", "S6": "P45"}


def nse(s, o):
    m = np.isfinite(o)
    return 1 - ((s - o)[m] ** 2).sum() / ((o[m] - o[m].mean()) ** 2).sum()


def flows(folder, name):
    t, N, L = w.read_out(f"{folder}/{name}.out")
    s = {"Q_GP1": N["GP1"]["lateral"], "Q_GP2": N["GP2"]["lateral"],
         "Q_channel": N["BOX"]["lateral"], "Q_outlet": L["P45"]["flow"]}
    return {k: np.r_[0, v][:121] for k, v in s.items()}, L


def simulate(rain, n, depth, rate, folder, name, **kw):
    w.write_deck(folder, name, rain, f"WASHTREET street, {rain} mm/h, clear water",
                 INC, n, loss_depth=depth, loss_rate=rate, **kw)
    w.run(folder, name)
    return flows(folder, name)


def main():
    o80 = OBS[OBS.rain == 80]
    grid = list(itertools.product((.014, .018, .022, .026, .030, .034),
                                  (.3, .4, .5, .6, .7), (6., 7., 8., 9., 10.)))

    def one(p):
        s, _ = simulate(80, *p, f"{RUN}/cal_{p[0]}_{p[1]}_{p[2]}", "H")
        return [nse(s[k], o80[k].values) for k in ("Q_GP1", "Q_GP2", "Q_outlet")]

    with ThreadPoolExecutor(3) as ex:
        r = list(ex.map(one, grid))
    g = pd.DataFrame([(*p, *v, np.mean(v)) for p, v in zip(grid, r)],
                     columns=["n_street", "loss_depth_mm", "loss_rate_mmh",
                              "nse_GP1", "nse_GP2", "nse_outlet", "objective"])
    g.sort_values("objective", ascending=False).round(4).to_csv(
        f"{DOC}/hydraulic_calibration.csv", index=False)
    best = g.loc[g.objective.idxmax()]
    par = [float(best.n_street), float(best.loss_depth_mm), float(best.loss_rate_mmh)]
    print("best", par, float(best.objective))

    rows, out = [], []
    for rain in (80, 50, 30):
        o = OBS[OBS.rain == rain].reset_index(drop=True)
        folder = f"{RUN}/final"
        s, L = simulate(rain, *par, folder, f"hydraulic_{rain}", h5=True,
                        mesh=f"street_{rain}.2dm")
        t = o.t_s.values
        win = (t >= 240) & (t <= 300)
        role = "calibration" if rain == 80 else "validation"
        for k, v in s.items():
            q = o[k].values
            a, b = v[win].mean(), np.nanmean(q[win])
            e, ev = 100 * (a / b - 1), 100 * (v.sum() / np.nansum(q) - 1)
            ok = (abs(a - b) <= LIM["channel_plateau_error_max_lps"] if k == "Q_channel" else
                  nse(v, q) >= LIM["hydrograph_nse_min"] and abs(e) <= LIM["plateau_flow_error_max_pct"]
                  and abs(ev) <= LIM["volume_error_max_pct"])
            rows.append((rain, role, k, b, a, e, ev, nse(v, q), ok))
            o[f"sim_{k}"] = np.round(v, 5)
        with h5py.File(f"{folder}/hydraulic_{rain}.h5") as h:
            x, y = h["Mesh2_face_x"][:], h["Mesh2_face_y"][:]
            d = h["Mesh2_face_depth"][:]
        for k in range(1, 13):
            k = f"S{k}"
            if k in PIPE:
                v = np.r_[0, L[PIPE[k]]["depth"]][:121] * 1000
            else:
                c = np.hypot(x - SURF[k][0], y - SURF[k][1]).argsort()[:4]
                v = np.interp(t, 5.0 * np.arange(len(d)), d[:, c].mean(1)) * 1000
            a, b = v[win].mean(), np.nanmean(o[f"{k}_mm"].values[win])
            lim = LIM["pipe_depth_plateau_error_max_mm" if k in PIPE else "surface_depth_plateau_error_max_mm"]
            rows.append((rain, role, f"{k}_mm", b, a, np.nan, np.nan, np.nan, abs(a - b) <= lim))
            o[f"sim_{k}_mm"] = np.round(v, 3)
        out.append(o)
    m = pd.DataFrame(rows, columns=["rain", "role", "quantity", "measured_plateau", "simulated_plateau",
                                    "plateau_error_pct", "volume_error_pct", "nse", "meets_threshold"])
    m.round(4).to_csv(f"{DOC}/hydraulic_metrics.csv", index=False)
    pd.concat(out).to_csv(f"{DOC}/hydraulic_comparison.csv", index=False)
    json.dump(dict(n_street=par[0], loss_depth=par[1], loss_rate=par[2]),
              open(f"{DOC}/hydraulic_parameters.json", "w"))
    print(m.round(3).to_string())


main()

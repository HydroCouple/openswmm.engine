#!/usr/bin/env python3
"""Stage 3: calibrate the free closure parameters, then run every condition once.

usage: python3 -I washoff.py INCLUDE_DIR RUN_DIR PARAMETER [PARAMETER ...]
Calibration set, chosen before any sediment comparison: the 50 mm/h tests of D1
and D5 (ST11, ST12, ST19, ST20). Every other test is validation.
With no PARAMETER the stored values are kept and only the final runs are made.
"""
import json
import os
import sys
from concurrent.futures import ThreadPoolExecutor

import numpy as np
import pandas as pd

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import evaluate as ev  # noqa: E402
import sediment as sd  # noqa: E402
from identifiability import COND, residuals  # noqa: E402

INC, RUN, FREE = sys.argv[1], sys.argv[2], sys.argv[3:]
PAR = f"{ev.DOC}/sediment_parameters.json"
POOL = ThreadPoolExecutor(4)


def vector(p, tag):
    """weighted residuals of the calibration set, as a future-free callable"""
    out = []
    for rain, sed in COND:
        r, m, _ = sd.simulate(rain, sed, p, INC, f"{RUN}/cal_{tag}_{sed}", "T")
        s, o, e = residuals(rain, sed, r, m)
        out.append((s - o) / e)
    return np.concatenate(out)


def calibrate():
    """Levenberg-Marquardt in ln of the free parameters; steps limited to a factor e"""
    x = np.log([sd.DEFAULT[k] for k in FREE])
    par = lambda v: {k: float(np.exp(a)) for k, a in zip(FREE, v)}
    f, lam, log = vector(par(x), "0"), 1.0, []
    log.append(dict(iteration=0, cost=float(f @ f), **par(x)))
    print(log[-1], len(f), flush=True)
    for it in range(1, 9):
        h = 0.10
        g = list(POOL.map(lambda i: vector(par(x + h * np.eye(len(x))[i]), f"d{i}"), range(len(x))))
        J = np.column_stack([(a - f) / h for a in g])
        A, b = J.T @ J, -J.T @ f
        lams = [lam / 10, lam, lam * 10, lam * 100]
        steps = [np.clip(np.linalg.solve(A + l * np.diag(np.diag(A)), b), -1, 1) for l in lams]
        tr = list(POOL.map(lambda i: vector(par(x + steps[i]), f"s{i}"), range(4)))
        c = [float(t @ t) for t in tr]
        i = int(np.argmin(c))
        old = float(f @ f)
        if c[i] < old:
            x, f, lam = x + steps[i], tr[i], lams[i]
        log.append(dict(iteration=it, cost=float(f @ f), **par(x)))
        print(log[-1], flush=True)
        if old - float(f @ f) < 0.005 * old:
            break
    pd.DataFrame(log).to_csv(f"{ev.DOC}/sediment_calibration.csv", index=False, float_format="%.5g")
    cov = np.linalg.inv(A) * float(f @ f) / (len(f) - len(x))
    json.dump({"calibrated": FREE, "values": {**sd.DEFAULT, **par(x)},
               "ln_standard_error": dict(zip(FREE, np.sqrt(np.diag(cov)).round(4).tolist())),
               "weighted_cost": float(f @ f), "observations": len(f),
               "calibration_tests": [t for c in COND for t in ev.tests(*c)]},
              open(PAR, "w"), indent=1)


def final():
    p = json.load(open(PAR))["values"]
    cond = [(rain, f"D{k}") for rain in (80, 50, 30) for k in range(1, 6)]
    cond = [c for c in cond if ev.tests(*c)]
    res = list(POOL.map(lambda c: sd.simulate(*c, p, INC, f"{RUN}/final/{c[0]}_{c[1]}", "washoff"), cond))
    rows, series, shift, closure = [], [], [], []
    for (rain, sed), (r, mass, close) in zip(cond, res):
        role = "calibration" if (rain, sed) in COND else "validation"
        rows += [{"role": role, **x} for x in ev.score(rain, sed, r, mass)]
        s = pd.DataFrame({"rain": rain, "sediment": sed, "t_s": r.t, "Q_outlet": r.Q_outlet,
                          **{f"{q}_{k}": r[f"{c}_{k}"] for q, c in
                             (("GP1", "GP1"), ("GP2", "GP2"), ("Outlet", "out")) for k in (1, 2, 3)}})
        series.append(s.astype({c: float for c in s if c != "sediment"}).round(3))
        closure.append(dict(rain=rain, sediment=sed, flow_1d_pct=close["Flow Routing"][0],
                            mesh_species_pct=max(map(abs, close["2D Surface Species Continuity"])),
                            mesh_attached_pct=max(map(abs, close["2D Attached Species Storage"])),
                            **{f"network_C{k}_pct": close["Reaction Species Routing"][k - 1] for k in (1, 2, 3)}))
        d = np.array(sd.GRADING[sed]["class_d_um"])
        for test in ev.tests(rain, sed):
            row = dict(test=test, role=role)
            for point in ("GP1", "GP2", "Outlet"):
                m = ev.PSD[(ev.PSD.test == test) & (ev.PSD.kind == "sample") & (ev.PSD.point == point)]
                if not len(m):
                    continue
                f = m[["f1", "f2", "f3"]].mean().values
                q = np.array([np.interp(m.t_s.astype(float), r.t, r[f"{'out' if point == 'Outlet' else point}_{k}"])
                              for k in (1, 2, 3)])
                q = q[:, q.sum(0) > 1.0]
                g = (q / q.sum(0)).mean(1) if q.size else np.full(3, np.nan)
                row.update({f"{point}_samples": len(m), f"{point}_obs_d50_um": m.d50_um.mean(),
                            f"{point}_obs_dmean_um": f @ d, f"{point}_sim_dmean_um": g @ d,
                            **{f"{point}_obs_f{k+1}": f[k] for k in range(3)},
                            **{f"{point}_sim_f{k+1}": g[k] for k in range(3)}})
            shift.append(row)
    m = pd.DataFrame(rows).sort_values(["role", "test"])
    m.round(3).to_csv(f"{ev.DOC}/washoff_metrics.csv", index=False)
    pd.concat(series).to_csv(f"{ev.DOC}/washoff_simulated_series.csv", index=False)
    pd.DataFrame(shift).sort_values("test").round(3).to_csv(f"{ev.DOC}/size_shift.csv", index=False)
    pd.DataFrame(closure).to_csv(f"{ev.DOC}/engine_closure.csv", index=False)


if __name__ == "__main__":
    if FREE:
        calibrate()
    final()

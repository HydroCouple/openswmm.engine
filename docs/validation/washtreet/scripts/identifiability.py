#!/usr/bin/env python3
"""Local sensitivity and Fisher information of the wash-off closure.

usage: python3 -I identifiability.py INCLUDE_DIR RUN_DIR LABEL [PARAMETER_JSON]
At the assumed starting values (no JSON) or at given ones. Observations: tests at
50 mm/h with sediments D1 and D5. Parameters in ln units, so a standard error of
0.1 is 10 percent. No sediment parameter has been fitted when LABEL is 'prior'.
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

COND = [(50, "D1"), (50, "D5")]


def residuals(rain, sed, r, mass):
    """(simulated, observed, standard error) of every observation, assumed errors:
    TSS 20 % + 50 mg/L at the pots, 15 % + 10 mg/L at the outlet; masses 5 g on the
    surface, 2 g in pots and pipes, 3 g exported (replicates differ by that much)"""
    s, o, e = [], [], []
    t = np.r_[0, r.t.values]
    for test in ev.tests(rain, sed):
        for p, rel, ab in (("GP1", .2, 50), ("GP2", .2, 50), ("Outlet", .15, 10)):
            ts, v = ev.samples(test, p)
            s += list(np.interp(ts, t, np.r_[0, ev.total(r, "out" if p == "Outlet" else p)]))
            o += list(v)
            e += list(np.hypot(rel * v, ab))
        m, _ = ev.measured_masses(test)
        for c, sig in (("surface", 5), ("GP1", 2), ("GP2", 2), ("pipes", 2), ("out", 3)):
            s.append(sum(mass[c, k] for k in (1, 2, 3)))
            o.append(m[c])
            e.append(sig)
    return np.array(s), np.array(o), np.array(e)


def main():
    inc, run, label = sys.argv[1:4]
    base = {**sd.DEFAULT, "K_REL": 1e-4}
    if len(sys.argv) > 4:
        base.update(json.load(open(sys.argv[4]))["values"])
        base["K_REL"] = max(base["K_REL"], 1e-4)
    names = list(base)
    H = 0.10
    jobs = [(c, n, h) for c in COND for n in names for h in (-H, H)]

    def one(j):
        (rain, sed), n, h = j
        p = {**base, n: base[n] * np.exp(h)}
        r, m, _ = sd.simulate(rain, sed, p, inc, f"{run}/{label}_{sed}_{n}_{h:+g}", "T")
        return residuals(rain, sed, r, m)

    with ThreadPoolExecutor(4) as ex:
        res = dict(zip(jobs, ex.map(one, jobs)))
    J = np.vstack([np.column_stack([(res[c, n, H][0] - res[c, n, -H][0]) / (2 * H) / res[c, n, H][2]
                                    for n in names]) for c in COND])
    F = J.T @ J
    val, vec = np.linalg.eigh(F)
    C = np.linalg.pinv(F, rcond=1e-12)
    se = np.sqrt(np.diag(C))
    out = pd.DataFrame({"parameter": names, "value": [base[n] for n in names],
                        "sensitivity_norm": np.sqrt(np.diag(F)),
                        "se_alone": 1 / np.sqrt(np.diag(F)), "se_joint": se})
    corr = pd.DataFrame(C / np.outer(se, se), index=names, columns=names)
    print(out.round(3).to_string(), "\n", corr.round(2).to_string())
    print("eigenvalues", val.round(2))
    print(pd.DataFrame(vec, index=names).round(2).to_string())
    out.to_csv(f"{ev.DOC}/identifiability_{label}.csv", index=False, float_format="%.4g")
    np.savetxt(f"{run}/{label}_fisher.txt", F, header=" ".join(names))
    json.dump({"names": names, "fisher": F.tolist(), "eigenvalues": val.tolist(),
               "eigenvectors": vec.T.tolist(), "correlation": corr.values.tolist()},
              open(f"{ev.DOC}/identifiability_{label}.json", "w"))


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Reduce the WASHTREET files to the small tables the comparison reads.

usage: python3 -I extract_observations.py EXTRACTED_DIR DERIVED_DIR
Data: Naves, Anta, Suarez, Puertas (2019), doi:10.5281/zenodo.3935914, CC-BY-4.0.
Changes made: resampling to 5 s, selection, binning of the size distributions.
"""
import glob
import json
import os
import re
import sys

import numpy as np
import pandas as pd

SRC, OUT = sys.argv[1], sys.argv[2]
HY, ST = f"{SRC}/5_Hydraulic_tests", f"{SRC}/7_Wash-off_tests/7_Wash-off_tests"


def table(path):
    d = pd.read_csv(path, sep=None, engine="python", encoding="latin1")
    return d.apply(pd.to_numeric, errors="coerce").to_numpy(float)


def block(a, col, t):
    """median of the samples within 2.5 s of each t"""
    return [round(float(np.nanmedian(v)), 5) if len(v := a[np.abs(a[:, 0] - x) <= 2.5, col]) and np.isfinite(v).any()
            else np.nan for x in t]


t = np.arange(0, 601, 5)

# --- hydraulic tests: pots and channel from the _GP test, outlet from the _O test
rows = []
for inten, gp, o in ((30, "HY01_30_GP", "HY02_30_O"), (50, "HY03_50_GP", "HY04_50_O"),
                     (80, "HY05_80_GP", "HY06_80_O")):
    fg, fo = table(f"{HY}/{gp}/Flow_Processed(Ls).csv"), table(f"{HY}/{o}/Flow_Processed(Ls).csv")
    dg, do = table(f"{HY}/{gp}/Depth_Processed(mm).csv"), table(f"{HY}/{o}/Depth_Processed(mm).csv")
    d = {"rain": inten, "t_s": t, "Q_GP1": block(fg, 2, t), "Q_GP2": block(fg, 3, t),
         "Q_channel": block(fg, 1, t), "Q_outlet": block(fo, 1, t)}
    d.update({f"S{k}_mm": block(do, k, t) for k in range(1, 7)})      # pipes, connected
    d.update({f"S{k}_mm": block(dg, k, t) for k in range(7, 13)})     # surface
    rows.append(pd.DataFrame(d))
pd.concat(rows).to_csv(f"{OUT}/hydraulic_observations.csv", index=False)

# --- grading of the five sediments; three classes of equal mass per sediment
g = pd.read_csv(f"{ST}/SedimentClasses_granulometries.csv", sep=";").to_numpy(float)
diam = g[:, 0]


def cdf(v, volume_is_cumulative):
    c = v if volume_is_cumulative else np.cumsum(v)
    return np.maximum.accumulate(c / c[-1])


cumulative = {k: bool(np.all(np.diff(g[:, k]) >= -1e-9)) for k in range(1, 6)}
grading = {}
for k in range(1, 6):
    c = cdf(g[:, k], cumulative[k])
    q = lambda p: float(np.interp(p, c, diam))
    grading[f"D{k}"] = {"d10": q(.1), "d50": q(.5), "d90": q(.9), "bounds_um": [q(1 / 3), q(2 / 3)],
                        "class_d_um": [q(1 / 6), q(.5), q(5 / 6)]}
json.dump(grading, open(f"{OUT}/grading.json", "w"), indent=1)


def classes(path, bounds):
    """d50 and the mass fractions below, between and above the class bounds"""
    a = table(path)
    a = a[np.isfinite(a).all(1)]
    c = cdf(a[:, 1], bool(np.all(np.diff(a[:, 1]) >= -1e-6)))
    f = np.interp(bounds, a[:, 0], c)
    return float(np.interp(.5, c, a[:, 0])), f[0], f[1] - f[0], 1 - f[1]


mb = pd.read_csv(f"{ST}/Mass_Balance.csv", sep=";").rename(columns=str.strip).set_index("Test ID")
mb.columns = [c.replace(" (g)", "").replace(" ", "_") for c in mb.columns]
mb = mb[mb.index.str.startswith("ST")].apply(pd.to_numeric)
tss, turb, psd = [], [], []
for h in sorted(glob.glob(f"{ST}/ST*")):
    n = os.path.basename(h)
    if n not in mb.index:
        continue                                                      # not performed
    s = table(f"{h}/TSSsamples.csv")
    for k, p in enumerate(("GP1", "GP2", "Outlet")):
        if s.shape[1] > 2 * k + 1:
            tss += [(n, p, a, b) for a, b in s[:, 2 * k:2 * k + 2] if np.isfinite(a) and np.isfinite(b)]
    q = table(glob.glob(f"{h}/Flow_Processed*")[0]) if glob.glob(f"{h}/Flow_Processed*") else None
    tb = table(glob.glob(f"{h}/Turbidity*")[0]) if glob.glob(f"{h}/Turbidity*") else None
    turb.append(pd.DataFrame({"test": n, "t_s": t,
                              "Q_outlet": block(q, 1, t) if q is not None else np.nan,
                              "TSS_turbidity": block(tb, 2, t) if tb is not None and tb.shape[1] > 2 else np.nan}))
    sed = n.split("_")[2]
    for kind, sub in (("sample", "PSDSamples"), ("balance", "PSDMassB")):
        for f in sorted(glob.glob(f"{h}/{sub}/*.csv")):
            m = re.match(r"P[A-Za-z]+_([\w+]+?)(?:_(\d+)s?)?\.csv$", os.path.basename(f))
            try:
                d50, a, b, c = classes(f, grading[sed]["bounds_um"])
            except (ValueError, IndexError) as e:
                print("unreadable:", f, e)
                continue
            psd.append((n, kind, m[1], m[2] or "", d50, a, b, c))
mb.round(3).to_csv(f"{OUT}/mass_balance.csv", index_label="test")
pd.DataFrame(tss, columns=["test", "point", "t_s", "TSS_mgL"]).to_csv(f"{OUT}/tss_samples.csv", index=False)
pd.concat(turb).to_csv(f"{OUT}/outlet_series.csv", index=False)
pd.DataFrame(psd, columns=["test", "kind", "point", "t_s", "d50_um", "f1", "f2", "f3"]
             ).round(4).to_csv(f"{OUT}/size_classes.csv", index=False)
print("cumulative columns", cumulative)
print(json.dumps(grading, indent=0))

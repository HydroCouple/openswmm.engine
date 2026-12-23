"""Scores of one simulated condition against the tests run at it."""
import json

import numpy as np
import pandas as pd

from sediment import DOC

LIM = json.load(open(f"{DOC}/acceptance.json"))["sediment"]
TSS = pd.read_csv(f"{DOC}/data_derived/tss_samples.csv")
OUT = pd.read_csv(f"{DOC}/data_derived/outlet_series.csv")
MB = pd.read_csv(f"{DOC}/data_derived/mass_balance.csv", index_col="test")
PSD = pd.read_csv(f"{DOC}/data_derived/size_classes.csv")
HYO = pd.read_csv(f"{DOC}/data_derived/hydraulic_observations.csv")
SURF = [f"Surface_{k}" for k in range(1, 8)] + ["Outflow_channel"]


def tests(rain, sed):
    return [t for t in MB.index if t.split("_")[1:3] == [str(rain), sed]]


def nse(s, o):
    return 1 - ((s - o) ** 2).sum() / ((o - o.mean()) ** 2).sum()


def samples(test, point):
    d = TSS[(TSS.test == test) & (TSS.point == point)].sort_values("t_s")
    return d.t_s.values.astype(float), d.TSS_mgL.values


def measured_masses(test):
    """g: surface with channel, pots, pipes as collected; export from flow x TSS"""
    m, o = MB.loc[test], OUT[OUT.test == test]
    q = o.Q_outlet.interpolate(limit_direction="both").values
    src = "turbidity"
    if np.isnan(q).all():                          # ST05: no record; clear-water flow
        q = HYO[HYO.rain == int(test.split("_")[1])].Q_outlet.values
    c = o.TSS_turbidity.interpolate(limit_direction="both").values
    if np.isnan(c).all():
        t, v = samples(test, "Outlet")
        c, src = np.interp(o.t_s, np.r_[t[0] - 10, t, 600], np.r_[0, v, 0]), "grab samples"
    return dict(surface=m[SURF].sum(), GP1=m.Gully_pot_1, GP2=m.Gully_pot_2, pipes=m.Pipes,
                out=float(np.nansum(np.maximum(q, 0) * np.maximum(c, 0)) * 5 / 1000)), src


def total(r, p):
    return sum(r[f"{p}_{k}"].values for k in (1, 2, 3))


def score(rain, sed, r, mass):
    rows = []
    sim = {c: sum(mass[c, k] for k in (1, 2, 3)) for c in ("surface", "GP1", "GP2", "pipes", "out")}
    t = np.r_[0, r.t.values]
    for test in tests(rain, sed):
        obs, src = measured_masses(test)
        row = dict(test=test, rain=rain, sediment=sed, export_from=src)
        for c in sim:
            row[f"obs_{c}_g"], row[f"sim_{c}_g"] = obs[c], sim[c]
        d = [abs(sim["surface"] - obs["surface"]), abs(sim["GP1"] + sim["GP2"] - obs["GP1"] - obs["GP2"]),
             abs(sim["pipes"] - obs["pipes"]), abs(sim["out"] - obs["out"])]
        row["obs_recovered_g"] = sum(obs.values())
        row["max_compartment_error_g"] = max(d)
        row["masses_ok"] = max(d) <= LIM["compartment_error_max_g"]
        for p in ("GP1", "GP2", "Outlet"):
            ts, o = samples(test, p)
            if not len(o):
                continue
            s = np.interp(ts, t, np.r_[0, total(r, "out" if p == "Outlet" else p)])
            row[f"{p}_nse"], row[f"{p}_mean_ratio"] = nse(s, o), s.mean() / o.mean()
            row[f"{p}_peak_error_pct"] = 100 * (s.max() / o.max() - 1)
            if p == "Outlet":
                row["Outlet_mass_error_pct"] = 100 * (sim["out"] / obs["out"] - 1)
                row["Outlet_ok"] = (row["Outlet_nse"] >= LIM["outlet_tss_nse_min"]
                                    and abs(row["Outlet_peak_error_pct"]) <= LIM["outlet_peak_error_max_pct"]
                                    and abs(row["Outlet_mass_error_pct"]) <= LIM["outlet_mass_error_max_pct"])
            else:
                f = LIM["pot_inflow_mean_tss_factor_max"]
                row[f"{p}_ok"] = (row[f"{p}_nse"] >= LIM["pot_inflow_tss_nse_min"]
                                  and 1 / f <= row[f"{p}_mean_ratio"] <= f)
        rows.append(row)
    return rows

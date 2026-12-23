"""Run the laboratory records through the engine and score them.

usage: python3 compare.py [scratch run folder]

Writes hydraulics.csv, stages.csv, solute_metrics.csv,
step_response.csv, results_summary.json and data_derived/simulated_curves.csv.
Thresholds come from acceptance.json; nothing here is fitted to solute data.
"""
import csv
import json
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

import numpy as np

from sheffield import A_MH, A_PIPE, HERE, REPO, deck, flows, run, steady

RUN = Path(sys.argv[1]) if len(sys.argv) > 1 else REPO / "build/sed/sheffield_solute_run"
ACC = json.loads((HERE / "acceptance.json").read_text())
SOLVERS = ("LEGACY", "EULERIAN_ARD", "LAGRANGIAN")
MOMENTA = ("LOCAL_INERTIAL", "FULL_SWE")
Q = flows()
trapz = np.trapezoid


def records():
    """Laboratory records: baseline-corrected curves, window end and pulse windows."""
    raw = {}
    with open(HERE / "data_derived/curves.csv") as f:
        for r in csv.DictReader(f):
            raw.setdefault(r["record"], []).append(
                [float(r[k] or "nan") for k in ("time_s", "lab_upstream", "lab_downstream",
                                                "cfd_downstream")])
    out = {}
    for name, rows in raw.items():
        t, us, ds, cfd = np.array(rows).T
        up = us > 0.1 * us.max()
        rise = t[1:][up[1:] & ~up[:-1]]
        fall = t[1:][~up[1:] & up[:-1]]
        pre = t < rise[0] - 1
        us, ds = us - np.median(us[pre]), ds - np.median(ds[pre])
        end = rise[len(fall)] - 1 if len(rise) > len(fall) else t[-1]
        keep = t <= end
        out[name] = {"t": t[keep], "us": us[keep], "ds": ds[keep], "cfd": cfd[keep],
                     "pulses": [(a - 1, min(b + 12, end)) for a, b in zip(rise, fall)]}
    return out


REC = records()


def moments(t, c, pulses):
    """Integral over the pulse windows, and pulse-averaged centroid and variance."""
    m, mean, var = [], [], []
    for a, b in pulses:
        g = np.arange(a, b + 0.05, 0.1)
        y = np.interp(g, t, c)
        m.append(trapz(y, g))
        mean.append(trapz(y * g, g) / m[-1])
        var.append(trapz(y * (g - mean[-1]) ** 2, g) / m[-1])
    return sum(m), np.mean(mean), np.mean(var)


def peak(t, c):
    g = np.arange(t[0], t[-1], 0.1)
    return np.convolve(np.interp(g, t, c), np.ones(10) / 10, "valid").max()


def plateau(r, key):
    """Mean over the 3 s that end 3 s before each pulse's upstream fall (window end - 12 s)."""
    return np.mean([r[key][(r["t"] > b - 18) & (r["t"] < b - 15)].mean() for _, b in r["pulses"]])


def inflow_series(r):
    """The measured upstream curve, zero outside the window."""
    s = [(-100.0, 0.0), (r["t"][0], 0.0)]
    s += [(t, max(c, 0.0)) for t, c in zip(r["t"][1:], r["us"][1:])]
    return s + [(r["t"][-1] + 0.1, 0.0), (r["t"][-1] + 100, 0.0)]


def stage_for(test, momentum):
    """Outlet stage that gives the measured sewer outflow (flow data only)."""
    q = Q[test]
    target = q["q_out_sewer_lps"] / 1000

    def out(h):
        s, _ = run(RUN / f"stage/{test}_{momentum}.inp",
                   deck(q, h, [(-20.0, 0.0), (0.0, 0.0)], momentum=momentum, end_s=300))
        return steady(s)["q_out"] - target

    h0 = q["p_out_sewer_mm"] / 1000
    h1 = h0 - 0.05
    f0, f1 = out(h0), out(h1)
    while abs(f1) > 0.0005 * target:
        h0, h1, f0 = h1, h1 - f1 * (h1 - h0) / (f1 - f0), f1
        f1 = out(h1)
    return test, momentum, h1


def one(job):
    name, variant, solver, momentum, stage = job
    r, q = REC[name], Q[name.split("-")[0]]
    end = int(300 + r["t"][-1] + 60)
    text = deck(q, stage, inflow_series(r), solver, momentum, end_s=end,
                shaft=variant != "junction_sensitivity")
    path = RUN / f"{variant}/{name}_{solver}_{momentum}.inp"
    s, bal = run(path, text)
    if solver == "LEGACY" and momentum == "LOCAL_INERTIAL" and variant == "flow_matched" \
            and name in ("1", "2", "3", "4-i", "5-i", "6-i"):
        (HERE / "decks").mkdir(exist_ok=True)
        (HERE / f"decks/test_{name}.inp").write_text(text)
    st = steady(s)
    t = s["t"]
    row = {"record": name, "variant": variant, "solver": solver, "momentum": momentum}
    # Whole-run partition: every gram has left the network by the end.
    m_in = trapz(s["q_p1"] * s["c_cy1"], t)
    phi = st["q_e"] / st["q_in"]
    row["sim_surface_flow_fraction"] = phi
    row["sim_surface_mass_fraction"] = (s["m_to_2d"][-1] - s["m_from_2d"][-1]) / m_in
    row["sim_pipe_mass_fraction"] = trapz(s["q_p3"] * s["c_cy2"], t) / m_in
    sus, sds = moments(t, s["c_cy1"], r["pulses"]), moments(t, s["c_cy2"], r["pulses"])
    lus, lds = (moments(r["t"], r[k], r["pulses"]) for k in ("us", "ds"))
    row["lab_surface_flow_fraction"] = q["q_exchange_lps"] / q["q_in_sewer_lps"]
    row["lab_surface_mass_fraction"] = 1 - (q["q_out_sewer_lps"] * lds[0]
                                            / (q["q_in_sewer_lps"] * lus[0]))
    sim = np.interp(r["t"], t, s["c_cy2"])
    row["nse"] = 1 - ((sim - r["ds"]) ** 2).sum() / ((r["ds"] - r["ds"].mean()) ** 2).sum()
    row["lab_peak"], row["sim_peak"] = peak(r["t"], r["ds"]), peak(r["t"], sim)
    row["lab_added_lag_s"], row["sim_added_lag_s"] = lds[1] - lus[1], sds[1] - sus[1]
    row["lab_added_variance_s2"], row["sim_added_variance_s2"] = lds[2] - lus[2], sds[2] - sus[2]
    row["lab_plateau_ratio"] = plateau(r, "ds") / plateau(r, "us")
    row["pipe_travel_s"] = 0.9 * A_PIPE * 1000 * (1 / q["q_in_sewer_lps"] + 1 / q["q_out_sewer_lps"])
    row["full_shaft_residence_s"] = A_MH * st["h_mh"] / st["q_in"]
    row.update(bal)
    keep = [np.interp(r["t"], t, s[k]) for k in ("c_mh", "c_cy2")]
    return row, st, keep


def step(job):
    """Unit step at the manhole inlet, against the authors' CFD (Figure 6)."""
    test, stage = job
    lead = 0.9 * A_PIPE * 1000 / Q[test]["q_in_sewer_lps"]
    s, _ = run(RUN / f"step/{test}.inp",
               deck(Q[test], stage, [(-20.0, 0.0), (0.0, 0.0), (0.05, 1.0), (60.0, 1.0)], end_s=360))
    st = steady(s)
    g = np.arange(0.02, 35.0, 0.1)
    rate = np.gradient(s["m_to_2d"], s["t"]) / st["q_in"]
    return test, g, np.interp(g + lead, s["t"], rate), st["q_e"] / st["q_in"]


def write(name, rows):
    with open(HERE / name, "w", newline="") as f:
        w = csv.DictWriter(f, rows[0], lineterminator="\n")
        w.writeheader()
        w.writerows([{k: round(v, 5) if isinstance(v, float) else v for k, v in r.items()}
                     for r in rows])


def main():
    tests = ("1", "2", "3", "4", "5", "6")
    with ProcessPoolExecutor(2) as pool:
        stage = {}
        jobs = [(t, m) for t in tests for m in MOMENTA]
        for t, m, h in pool.map(stage_for, *zip(*jobs)):
            stage[t, m] = h
        jobs = [(n, v, s, m, Q[n.split("-")[0]]["p_out_sewer_mm"] / 1000 if v == "primary"
                 else stage[n.split("-")[0], m])
                for v in ("primary", "flow_matched") for n in REC for s in SOLVERS for m in MOMENTA]
        # Added after the first scoring, as a sensitivity: a manhole without storage.
        jobs += [(n, "junction_sensitivity", "LEGACY", "LOCAL_INERTIAL",
                  stage[n.split("-")[0], "LOCAL_INERTIAL"]) for n in REC]
        res = list(pool.map(one, jobs))
        # The workbook labels the Figure 6 columns 2A, 3A, 4A; their flow ratios are those of
        # tests 4, 2 and 3 (see review.md), so they are matched by flow ratio.
        steps = list(pool.map(step, [(t, stage[t, "LOCAL_INERTIAL"]) for t in ("1", "2", "3", "4")]))

    write("stages.csv", [{"test": t, "momentum": m, "measured_p_out_m": Q[t]["p_out_sewer_mm"] / 1000,
                          "flow_matched_stage_m": h} for (t, m), h in stage.items()])
    u, hyd = ACC["hydraulics"]["flow_meter_relative_uncertainty"], []
    for (n, v, s, m, h), (_, st, _) in zip(jobs, res):
        if s == "LEGACY" and n in ("1", "2", "3", "4-i", "5-i", "6-i"):
            q = Q[n.split("-")[0]]
            band = u * np.hypot(q["q_in_sewer_lps"], q["q_out_sewer_lps"])
            err = 1000 * st["q_e"] - q["q_exchange_lps"]
            hyd.append({"test": n.split("-")[0], "variant": v, "momentum": m, "outlet_stage_m": h,
                        "lab_q_e_lps": q["q_exchange_lps"], "sim_q_e_lps": 1000 * st["q_e"],
                        "error_lps": err, "error_pct": 100 * err / q["q_exchange_lps"],
                        "lab_band_lps": band,
                        "lab_surface_flow_fraction": q["q_exchange_lps"] / q["q_in_sewer_lps"],
                        "sim_surface_flow_fraction": st["q_e"] / st["q_in"],
                        "sim_manhole_head_m": st["h_mh"], "drift_pct": st["drift_pct"],
                        "pass": "" if v != "primary" else
                        bool(abs(err) <= band and abs(st["drift_pct"]) <= 2.0)})
    write("hydraulics.csv", hyd)

    sol, bal, rows = ACC["solute"], ACC["engine_mass_balance"], [r for r, _, _ in res]
    for r in rows:
        r["pass_donor"] = abs(r["sim_surface_mass_fraction"] - r["sim_surface_flow_fraction"]) \
            <= sol["donor_concentration_mass_minus_flow_fraction_max"]
        r["pass_partition"] = abs(r["sim_surface_mass_fraction"] - r["lab_surface_mass_fraction"]) \
            <= sol["mass_partition_vs_lab_max"]
        r["pass_nse"] = r["nse"] >= sol["curve_nse_min"]
        r["pass_peak"] = abs(r["sim_peak"] / r["lab_peak"] - 1) * 100 <= sol["curve_peak_error_max_pct"]
        r["pass_lag"] = abs(r["sim_added_lag_s"] - r["lab_added_lag_s"]) <= sol["curve_added_lag_error_max_s"]
        f = r["sim_added_variance_s2"] / r["lab_added_variance_s2"]
        r["pass_variance"] = 1 / sol["curve_added_variance_factor_max"] <= f \
            <= sol["curve_added_variance_factor_max"]
        r["pass_balance"] = abs(r["flow_routing_continuity_pct"]) <= bal["flow_routing_continuity_max_pct"] \
            and abs(r["quality_routing_continuity_pct"]) <= bal["quality_routing_continuity_max_pct"] \
            and abs(r["surface_species_closure_pct"]) <= bal["surface_species_closure_max_pct"]
        for k in list(r):
            if k.startswith("pass"):
                r[k] = bool(r[k])
    write("solute_metrics.csv", rows)

    with open(HERE / "data_derived/simulated_curves.csv", "w", newline="") as f:
        w = csv.writer(f, lineterminator="\n")
        w.writerow(["record", "solver", "time_s", "sim_manhole", "sim_downstream"])
        for (n, v, s, m, _), (_, _, keep) in zip(jobs, res):
            if v != "primary" and m == "LOCAL_INERTIAL" and n in ("1", "3", "4-i", "6-iii"):
                s = "LEGACY_JUNCTION" if v == "junction_sensitivity" else s
                for t, a, b in list(zip(REC[n]["t"], *keep))[::2]:
                    w.writerow([n, s, round(t, 2), round(a, 4), round(b, 4)])

    cfd = {}
    with open(HERE / "data_derived/cfd_step_response.csv") as f:
        for r in csv.DictReader(f):
            cfd.setdefault(r["test"], []).append([float(r[k] or "nan") for k in
                                                  ("time_s", "surface_mass_ratio", "surface_flow_ratio")])
    out = []
    for t, g, y, phi in steps:
        key = min(cfd, key=lambda k: abs(np.nanmean([c[2] for c in cfd[k]])
                                         - Q[t]["q_exchange_lps"] / Q[t]["q_in_sewer_lps"]))
        c = np.array(cfd[key])
        yc = np.interp(g, c[:, 0], c[:, 1], right=np.nan)
        out += [{"test": t, "workbook_label": key, "time_s": float(a), "sim_surface_mass_ratio": float(b),
                 "cfd_surface_mass_ratio": float(d), "sim_flow_ratio": phi} for a, b, d in zip(g, y, yc)]
    write("step_response.csv", out)

    def summary(sel):
        p = lambda k: f"{sum(r[k] for r in sel)}/{len(sel)}"
        rng = lambda f: [round(float(x), 4) for x in (min(map(f, sel)), np.mean(list(map(f, sel))),
                                                      max(map(f, sel)))]
        return {"passes": {k[5:]: p(k) for k in sel[0] if k.startswith("pass")},
                "min_mean_max": {
                    "nse": rng(lambda r: r["nse"]),
                    "sim_mass_minus_flow_fraction": rng(lambda r: r["sim_surface_mass_fraction"] - r["sim_surface_flow_fraction"]),
                    "sim_minus_lab_surface_mass_fraction": rng(lambda r: r["sim_surface_mass_fraction"] - r["lab_surface_mass_fraction"]),
                    "lab_mass_minus_flow_fraction": rng(lambda r: r["lab_surface_mass_fraction"] - r["lab_surface_flow_fraction"]),
                    "peak_error_pct": rng(lambda r: 100 * (r["sim_peak"] / r["lab_peak"] - 1)),
                    "lab_added_lag_s": rng(lambda r: r["lab_added_lag_s"]),
                    "sim_added_lag_s": rng(lambda r: r["sim_added_lag_s"]),
                    "lab_added_variance_s2": rng(lambda r: r["lab_added_variance_s2"]),
                    "sim_added_variance_s2": rng(lambda r: r["sim_added_variance_s2"]),
                    "lab_manhole_lag_over_full_shaft_residence": rng(lambda r: (r["lab_added_lag_s"] - r["pipe_travel_s"]) / r["full_shaft_residence_s"]),
                    "flow_routing_continuity_pct": rng(lambda r: r["flow_routing_continuity_pct"]),
                    "quality_routing_continuity_pct": rng(lambda r: r["quality_routing_continuity_pct"]),
                    "surface_species_closure_pct": rng(lambda r: r["surface_species_closure_pct"])}}

    js = {"hydraulics_primary_pass": {m: f"{sum(h['pass'] is True for h in hyd if h['momentum'] == m)}/6"
                                      for m in MOMENTA},
          "solute": {f"{v}/{s}/{m}": summary([r for r in rows if (r["variant"], r["solver"], r["momentum"]) == (v, s, m)])
                     for v in ("primary", "flow_matched") for s in SOLVERS for m in MOMENTA}}
    js["solute"]["junction_sensitivity/LEGACY/LOCAL_INERTIAL"] = summary(
        [r for r in rows if r["variant"] == "junction_sensitivity"])
    (HERE / "results_summary.json").write_text(json.dumps(js, indent=1) + "\n")


if __name__ == "__main__":
    main()

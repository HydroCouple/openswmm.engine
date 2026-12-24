"""Figures for the Uvas Creek record. Usage: python3 scripts/plot.py (after compare.py)."""
import csv
from collections import defaultdict

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt

from uvas import HERE

INK, GRID = "#222222", "#d9d9d9"
COL = {"otis": "#222222", "ard": "#1f6fb4", "legacy": "#d9822b", "ard_coarse": "#3a9d5d"}
LAB = {"otis": "OTIS (USGS, as shipped)", "ard": "engine, EULERIAN_ARD, 36 conduits",
       "legacy": "engine, LEGACY, 36 conduits", "ard_coarse": "engine, EULERIAN_ARD, 6 conduits"}


def series():
    s = defaultdict(lambda: ([], [], []))
    for r in csv.DictReader(open(HERE / "data_derived/series.csv")):
        k = (r["case"], float(r["station_m"]))
        for a, v in zip(s[k], (r["hour"], r["engine"], r["otis"])):
            a.append(float(v))
    obs = defaultdict(lambda: ([], []))
    for r in csv.DictReader(open(HERE / "data_derived/observations.csv")):
        k = (r["species"], float(r["station_m"]))
        obs[k][0].append(float(r["hour"]))
        obs[k][1].append(float(r["mg_per_l"]))
    return s, obs


def breakthrough(tag, title, s, obs):
    xs = sorted({k[1] for k in s if k[0] == f"{tag}_ard"})
    fig, ax = plt.subplots(len(xs), 1, figsize=(7.5, 11), sharex=True)
    for a, x in zip(ax, xs):
        t, _, ref = s[(f"{tag}_ard", x)]
        a.plot(*obs[(tag, x)], "o", ms=3, mfc="none", color="#888888", label="field observations")
        a.plot(t, ref, color=COL["otis"], lw=1.6, label=LAB["otis"])
        for v in ("ard", "ard_coarse", "legacy"):
            a.plot(t, s[(f"{tag}_{v}", x)][1], color=COL[v], lw=1.2, label=LAB[v])
        a.set_title(f"{x:.0f} m", loc="left", fontsize=9, color=INK)
        a.set_ylabel("mg/L")
        a.grid(color=GRID, lw=0.6)
        a.set_xlim(8, 24)
    ax[0].legend(fontsize=7, frameon=False, ncol=2)
    ax[-1].set_xlabel("time of day, hours")
    fig.suptitle(title, x=0.02, ha="left", fontsize=11)
    fig.tight_layout()
    fig.savefig(HERE / f"figures/{tag}_breakthrough.png", dpi=150)
    plt.close(fig)


def dispersion():
    rows = list(csv.DictReader(open(HERE / "dispersion_diagnostic.csv")))
    rows = [r for r in rows if r["solver"] == "EULERIAN_ARD" and r["target_dx_m"] == "1.0"
            and r["rise_10_90_engine_min"] != "nan"]
    fig, a = plt.subplots(figsize=(6.5, 4))
    for x, c in (("300.0", "#1f6fb4"), ("600.0", "#d9822b")):
        rr = [r for r in rows if r["station_m"] == x]
        a.plot([int(r["conduits"]) for r in rr], [float(r["rise_10_90_engine_min"]) for r in rr],
               "o-", color=c, label=f"engine at {float(x):.0f} m")
        a.axhline(float(rr[0]["rise_10_90_exact_min"]), color=c, ls="--", lw=1,
                  label=f"exact at {float(x):.0f} m")
    a.set_xscale("log")
    a.set_xlabel("number of conduits the 650 m channel is split into")
    a.set_ylabel("10 to 90 % rise time of the front, minutes")
    a.set_title("Front spreading falls as a uniform channel is split into more conduits",
                loc="left", fontsize=9)
    a.grid(color=GRID, lw=0.6)
    a.legend(fontsize=8, frameon=False)
    fig.tight_layout()
    fig.savefig(HERE / "figures/dispersion_diagnostic.png", dpi=150)
    plt.close(fig)


if __name__ == "__main__":
    S, O = series()
    breakthrough("cl", "Uvas Creek chloride: engine against OTIS application 1", S, O)
    breakthrough("sr", "Uvas Creek strontium: engine against OTIS application 2", S, O)
    dispersion()

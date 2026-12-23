"""Draw the figures from the committed CSV files; no engine run.

usage: python3 plot.py
"""
import csv

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np

from sheffield import HERE

INK, MUTED, GRID = "#191919", "#666666", "#e4e4e4"
BLUE, ORANGE, AQUA = "#257de0", "#f47230", "#00b894"
plt.rcParams.update({"font.size": 9, "axes.edgecolor": MUTED, "axes.labelcolor": INK,
                     "xtick.color": MUTED, "ytick.color": MUTED, "axes.grid": True,
                     "grid.color": GRID, "grid.linewidth": 0.6, "axes.spines.top": False,
                     "axes.spines.right": False, "legend.frameon": False, "axes.titlesize": 9,
                     "axes.titlelocation": "left"})


def read(name):
    with open(HERE / name) as f:
        return list(csv.DictReader(f))


def num(rows, key):
    return np.array([float(r[key] or "nan") for r in rows])


def save(fig, name):
    fig.savefig(HERE / "figures" / name, dpi=150, bbox_inches="tight")
    plt.close(fig)


met = [r for r in read("solute_metrics.csv")
       if r["solver"] == "LEGACY" and r["momentum"] == "LOCAL_INERTIAL"]
primary = [r for r in met if r["variant"] == "primary"]
matched = [r for r in met if r["variant"] == "flow_matched"]

fig, ax = plt.subplots(1, 2, figsize=(9.2, 4.4))
for a, xlab, ylab in ((ax[0], "Surface flow fraction Q_e/Q_InS (LAB)",
                       "Surface mass fraction (LAB, by difference)"),
                      (ax[1], "Surface mass fraction (LAB, by difference)",
                       "Surface mass fraction (SIMULATED)")):
    a.fill_between([0.1, 0.65], [0.07, 0.62], [0.13, 0.68], color="#efefef", lw=0)
    a.plot([0.1, 0.65], [0.1, 0.65], color=MUTED, lw=1)
    a.set(xlabel=xlab, ylabel=ylab, xlim=(0.15, 0.45), aspect="equal")
ax[0].set_ylim(0.15, 0.45)
ax[1].set_ylim(0.15, 0.6)
ax[0].plot(num(matched, "lab_surface_flow_fraction"), num(matched, "lab_surface_mass_fraction"),
           "o", color=INK, ms=7, mec="white")
ax[0].set_title("Laboratory: mass follows flow (1:1, band 0.03)")
ax[1].plot(num(primary, "lab_surface_mass_fraction"), num(primary, "sim_surface_mass_fraction"),
           "s", color=ORANGE, ms=7, mec="white", label="2017 rig model, uncalibrated")
ax[1].plot(num(matched, "lab_surface_mass_fraction"), num(matched, "sim_surface_mass_fraction"),
           "o", color=BLUE, ms=7, mec="white", label="outlet stage set to match flow")
ax[1].set_title("Simulated against laboratory (1:1, band 0.03)")
ax[1].legend(loc="upper center", bbox_to_anchor=(0.5, -0.14))
save(fig, "mass_partition.png")

obs, sim = read("data_derived/curves.csv"), read("data_derived/simulated_curves.csv")
fig, axes = plt.subplots(2, 2, figsize=(9.2, 6), sharey=True,
                         gridspec_kw={"hspace": 0.3})
for a, rec in zip(axes.flat, ("1", "3", "4-i", "6-iii")):
    o = [r for r in obs if r["record"] == rec]
    s = [r for r in sim if r["record"] == rec and r["solver"] == "LEGACY"]
    a.plot(num(o, "time_s"), num(o, "lab_upstream"), color="#a8a8a8", lw=1.2,
           label="Cyclops 1, upstream (LAB, model inflow)")
    a.plot(num(o, "time_s"), num(o, "lab_downstream"), color=INK, lw=2, label="Cyclops 2 (LAB)")
    a.plot(num(o, "time_s"), num(o, "cfd_downstream"), color=AQUA, lw=1.4, ls="--",
           label="Cyclops 2 (AUTHORS' CFD)")
    a.plot(num(s, "time_s"), num(s, "sim_downstream"), color=BLUE, lw=2,
           label="Cyclops 2 (SIMULATED, mixed shaft)")
    s = [r for r in sim if r["record"] == rec and r["solver"] == "LEGACY_JUNCTION"]
    a.plot(num(s, "time_s"), num(s, "sim_downstream"), color=ORANGE, lw=1.6,
           label="Cyclops 2 (SIMULATED, no manhole storage)")
    a.set(title=f"Record {rec}", xlim=(-2, 30 if rec == "4-i" else 55))
for a in axes[1]:
    a.set_xlabel("Time (s)")
for a in axes[:, 0]:
    a.set_ylabel("Concentration (1e-6 mg/L)")
fig.legend(*axes[0, 0].get_legend_handles_labels(), loc="upper center", ncol=2,
           bbox_to_anchor=(0.5, 1.04))
save(fig, "concentration_curves.png")

fig, a = plt.subplots(figsize=(7.4, 3.8))
o = [r for r in obs if r["record"] == "4-i"]
a.plot(num(o, "time_s"), num(o, "lab_downstream"), color=INK, lw=2, label="LAB")
for solver, c, ls, lw in (("LEGACY", BLUE, "-", 4), ("EULERIAN_ARD", ORANGE, "-", 2),
                          ("LAGRANGIAN", AQUA, "--", 1.6)):
    s = [r for r in sim if r["record"] == "4-i" and r["solver"] == solver]
    a.plot(num(s, "time_s"), num(s, "sim_downstream"), color=c, ls=ls, lw=lw,
           label=f"SIMULATED {solver}")
a.set(xlim=(-1, 28), xlabel="Time (s)", ylabel="Concentration (1e-6 mg/L)",
      title="Record 4-i at Cyclops 2, flow matched, three network quality solvers")
a.legend()
save(fig, "solver_comparison.png")

step = read("step_response.csv")
fig, axes = plt.subplots(1, 4, figsize=(11, 3.1), sharey=True)
for a, t in zip(axes, ("1", "2", "3", "4")):
    s = [r for r in step if r["test"] == t]
    a.plot(num(s, "time_s"), num(s, "cfd_surface_mass_ratio"), color=AQUA, lw=1.4,
           label="AUTHORS' CFD")
    a.plot(num(s, "time_s"), num(s, "sim_surface_mass_ratio"), color=BLUE, lw=2,
           label="SIMULATED, mixed node")
    a.axhline(float(s[0]["sim_flow_ratio"]), color=MUTED, lw=1, ls=":")
    a.set(title=f"Test {t}", xlabel="Time since arrival (s)", xlim=(0, 30))
axes[0].set_ylabel("Surface mass rate / inlet mass rate")
fig.legend(*axes[0].get_legend_handles_labels(), loc="upper center", ncol=2,
           bbox_to_anchor=(0.5, 1.08))
save(fig, "step_response.png")

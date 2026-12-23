#!/usr/bin/env python3
"""Figures of the record, from the committed tables only. usage: python3 plot.py"""
import os

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402
import pandas as pd  # noqa: E402

DOC = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
INK, MUTED, BLUE, ORANGE, AQUA = "#191919", "#666666", "#257de0", "#f47230", "#00b894"
plt.rcParams.update({"font.size": 8, "axes.spines.top": False, "axes.spines.right": False,
                     "axes.edgecolor": "#b0b0b0", "axes.labelcolor": MUTED, "xtick.color": MUTED,
                     "ytick.color": MUTED, "text.color": INK, "axes.titlesize": 8.5,
                     "axes.titlelocation": "left", "axes.grid": True, "grid.color": "#ececec",
                     "axes.axisbelow": True, "legend.frameon": False, "figure.dpi": 110})
csv = lambda n: pd.read_csv(f"{DOC}/{n}.csv")


def save(fig, name):
    fig.tight_layout(rect=(0, 0, 1, 0.95))
    fig.savefig(f"{DOC}/figures/{name}.png", dpi=110, pil_kwargs={"optimize": True})
    # a palette of 64 colours: about a third of the size, no visible change
    from PIL import Image
    p = f"{DOC}/figures/{name}.png"
    Image.open(p).convert("RGB").quantize(64).save(p, optimize=True)


def head(fig, title):
    """title at left and the one legend of the figure at right"""
    fig.text(0.01, 0.985, title, fontsize=10, va="top")
    h, l = fig.axes[0].get_legend_handles_labels()
    fig.legend(h, l, loc="upper right", ncol=len(l), bbox_to_anchor=(0.995, 0.998))


ROLE = {80: "calibration", 50: "prediction", 30: "prediction"}
h = csv("hydraulic_comparison")
fig, ax = plt.subplots(3, 4, figsize=(10, 6), sharex=True)
for i, rain in enumerate((80, 50, 30)):
    d = h[h.rain == rain]
    for j, (q, n) in enumerate((("Q_GP1", "gully pot 1 inflow"), ("Q_GP2", "gully pot 2 inflow"),
                                ("Q_channel", "outflow channel"), ("Q_outlet", "pipe outlet"))):
        a = ax[i, j]
        a.plot(d.t_s, d[q], color=INK, lw=0, marker="o", ms=2, label="measured")
        a.plot(d.t_s, d[f"sim_{q}"], color=BLUE, lw=2, label="simulated")
        a.set_title(f"{rain} mm/h, {n}")
        if j == 0:
            a.set_ylabel(f"L/s ({ROLE[rain]})")
        if i == 2:
            a.set_xlabel("s after rain start")
head(fig, "Clear-water hydrographs")
save(fig, "hydrographs")

S, T, O = csv("washoff_simulated_series"), csv("data_derived/tss_samples"), csv("data_derived/outlet_series")
M = csv("washoff_metrics")
cond = [(r, f"D{k}") for r in (80, 50, 30) for k in range(1, 6)]
fig, ax = plt.subplots(5, 6, figsize=(12, 9), sharex=True)
show = [(80, "D1"), (80, "D3"), (80, "D5"), (50, "D1"), (50, "D5"), (30, "D1"), (30, "D5"), (80, "D4"), (50, "D4"), (50, "D3")]
for i, (rain, sed) in enumerate(show):
    s = S[(S.rain == rain) & (S.sediment == sed)]
    tests = M[(M.rain == rain) & (M.sediment == sed)]
    for j, p in enumerate(("GP1", "GP2", "Outlet")):
        a = ax[i % 5, 3 * (i // 5) + j]
        for test, mk in zip(tests.test, ("o", "s")):
            d = T[(T.test == test) & (T.point == p)]
            a.plot(d.t_s, d.TSS_mgL / 1000, color=INK, lw=0, marker=mk, ms=3.2,
                   mfc=INK if mk == "o" else "white", mew=.8, label="grab samples" if mk == "o" else None)
            if p == "Outlet":
                d = O[O.test == test]
                a.plot(d.t_s, d.TSS_turbidity / 1000, color=MUTED, lw=.8)
        a.plot(s.t_s, s[[f"{p}_{k}" for k in (1, 2, 3)]].sum(axis=1) / 1000, color=BLUE, lw=2, label="simulated")
        top = T[T.test.isin(tests.test) & (T.point == p)].TSS_mgL.max() / 1000
        a.set_ylim(0, 1.6 * top if np.isfinite(top) else None)
        cal = tests.role.iloc[0][:3]
        a.set_title(f"{rain} mm/h {sed} {p} ({cal}.)")
        if j == 0:
            a.set_ylabel("TSS, g/L")
        if i % 5 == 4:
            a.set_xlabel("s after rain start")
head(fig, "TSS at the pot entrances and the pipe outlet (thin grey: outlet turbidity record; axes cut at 1.6 x the largest sample)")
save(fig, "pollutographs")

m = M.sort_values(["rain", "sediment", "test"], ascending=[False, True, True])
parts = (("surface", "left on street", INK), ("pots", "gully pots", AQUA), ("pipes", "pipes", ORANGE), ("out", "exported", BLUE))
fig, ax = plt.subplots(1, 2, figsize=(10, 6.2), sharey=True, sharex=True)
for a, side, title in zip(ax, ("obs", "sim"), ("Measured (as recovered)", "Simulated")):
    left = np.zeros(len(m))
    for c, lab, col in parts:
        v = (m[f"{side}_GP1_g"] + m[f"{side}_GP2_g"] if c == "pots" else m[f"{side}_{c}_g"]).values
        a.barh(m.test + np.where(m.role == "calibration", " *", ""), v, left=left, color=col,
               edgecolor="white", lw=1, height=.75, label=lab)
        for y, (x0, w) in enumerate(zip(left, v)):
            if w > 7:
                a.text(x0 + w / 2, y, f"{w:.0f}", ha="center", va="center", fontsize=7,
                       color="white" if col in (INK, BLUE) else INK)
        left += v
    a.set_title(title)
    a.set_xlabel("g of 99.4 g laid down")
    a.grid(axis="y", visible=False)
ax[0].invert_yaxis()
head(fig, "Final mass balance (* calibration test)")
save(fig, "mass_balance")

z = csv("size_shift_by_condition").iloc[::-1].reset_index(drop=True)
fig, ax = plt.subplots(1, 2, figsize=(9, 4))
for a, side, title in zip(ax, ("obs", "sim"), ("Measured samples", "Simulated, same times (no outlet dot: below 1 mg/L)")):
    y = np.arange(len(z))
    pot, o = z[f"pot_{side}_um"], z[f"outlet_{side}_um"]
    a.hlines(y, o, pot, color="#c8c8c8", lw=2)
    a.plot(pot, y, lw=0, marker="o", ms=7, color=ORANGE, mec="white", label="pot entrance")
    a.plot(o, y, lw=0, marker="o", ms=7, color=BLUE, mec="white", label="pipe outlet")
    a.set_yticks(y, z.condition)
    a.set_xlim(0, 380)
    a.set_title(title)
    a.set_xlabel("mean diameter over the three classes, µm")
head(fig, "Size shift from pot entrance to pipe outlet")
save(fig, "size_shift")

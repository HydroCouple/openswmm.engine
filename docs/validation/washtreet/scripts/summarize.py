#!/usr/bin/env python3
"""results_summary.json and size_shift_by_condition.csv from the result tables."""
import json
import os

import numpy as np
import pandas as pd

DOC = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
csv = lambda n: pd.read_csv(f"{DOC}/{n}.csv")
js = lambda n: json.load(open(f"{DOC}/{n}.json"))
LIM = js("acceptance")
z, m, hm, c = csv("size_shift"), csv("washoff_metrics"), csv("hydraulic_metrics"), csv("engine_closure")

# pot entrance from the _GP test, outlet from the _O replicate where both exist
z["condition"] = z.test.str.split("_").str[1] + " mm/h " + z.test.str.split("_").str[2]
rows = []
for cond, g in z.groupby("condition"):
    f = lambda cols: float(np.nanmean(g[cols].values)) if g[cols].notna().any().any() else np.nan
    row = dict(condition=cond, role=g.role.iloc[0],
               **{f"{p}_{s}_um": f([f"{q}_{s}_dmean_um" for q in qs])
                  for s in ("obs", "sim") for p, qs in (("pot", ("GP1", "GP2")), ("outlet", ("Outlet",)))})
    if np.isfinite(row["pot_obs_um"]) and np.isfinite(row["outlet_obs_um"]):
        r = row["outlet_sim_um"] / row["outlet_obs_um"]
        row["measured_finer_at_outlet"] = row["outlet_obs_um"] < row["pot_obs_um"]
        row["simulated_finer_at_outlet"] = row["outlet_sim_um"] < row["pot_sim_um"] if np.isfinite(r) else "no outlet load"
        row["meets_threshold"] = bool(np.isfinite(r) and row["outlet_sim_um"] < row["pot_sim_um"] and 1 / 1.5 <= r <= 1.5)
        rows.append(row)
z = pd.DataFrame(rows)
z.round(1).to_csv(f"{DOC}/size_shift_by_condition.csv", index=False)


def tally(d, col):
    v = d[col].dropna().astype(bool)
    return f"{int(v.sum())} of {len(v)}"


wash = {}
for role, d in m.groupby("role"):
    wash[role] = {"tests": len(d), "final_masses_within_10_g": tally(d, "masses_ok"),
                  "GP1_TSS": tally(d, "GP1_ok"), "GP2_TSS": tally(d, "GP2_ok"), "outlet_TSS": tally(d, "Outlet_ok"),
                  "size_shift": tally(z[z.role == role], "meets_threshold")}
    # reference: everything stays on the street
    o = m.loc[d.index]
    e = np.maximum.reduce([(99.44 - o.obs_surface_g).abs(), (o.obs_GP1_g + o.obs_GP2_g).abs(), o.obs_pipes_g.abs(), o.obs_out_g.abs()])
    wash[role]["final_masses_within_10_g_if_nothing_moved"] = f"{int((e <= 10).sum())} of {len(d)}"
hyd = {}
for rain, d in hm.groupby("rain"):
    q = d[d.quantity.str.startswith("Q_")].set_index("quantity")
    hyd[f"{rain}_mm_h"] = {"role": d.role.iloc[0],
                           **{k: dict(plateau_error_pct=round(v.plateau_error_pct, 1), volume_error_pct=round(v.volume_error_pct, 1),
                                      nse=round(v.nse, 3), meets_threshold=bool(v.meets_threshold)) for k, v in q.iterrows()},
                           "surface_depths": tally(d[d.quantity.isin([f"S{k}_mm" for k in range(7, 13)])], "meets_threshold"),
                           "pipe_depths": tally(d[d.quantity.isin([f"S{k}_mm" for k in range(1, 7)])], "meets_threshold")}
net = c[[k for k in c if k.startswith("network")]].abs()
json.dump({"acceptance": LIM, "hydraulic_parameters": js("hydraulic_parameters"), "hydraulics": hyd,
           "sediment_parameters": js("sediment_parameters"), "washoff_thresholds_met": wash,
           "engine_closure_max_abs_pct": {"flow_1d": float(c.flow_1d_pct.abs().max()), "species_on_mesh": float(c.mesh_species_pct.max()),
                                          "attached_on_mesh": float(c.mesh_attached_pct.max()), "species_in_network": float(net.max().max())}},
          open(f"{DOC}/results_summary.json", "w"), indent=1)
print(json.dumps(wash, indent=1), "\n", z.round(1).to_string())

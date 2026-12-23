"""Compare the authors' CFD with the laboratory and the mixed node (reference only).

usage: python3 reference_cfd.py

Writes reference_cfd_partition.csv (CFD and laboratory surface mass fraction over the same
pulse windows; the CFD inflow was the measured upstream curve) and
reference_cfd_step.csv (time for the surface mass rate to reach half and 90 % of the
flow partition after a step). No engine run.
"""
import csv

import numpy as np

from compare import HERE, Q, moments, records, write

raw = {}
with open(HERE / "data_derived/curves.csv") as f:
    for r in csv.DictReader(f):
        raw.setdefault(r["record"], []).append(
            [float(r[k] or "nan") for k in ("time_s", "lab_upstream", "cfd_downstream")])
rows = []
for name, r in records().items():
    q = Q[name.split("-")[0]]
    t, us, cfd = np.array(raw[name]).T
    ok = np.isfinite(cfd)
    pulses = [p for p in r["pulses"] if p[1] <= t[ok][-1]]
    if not pulses:
        continue
    ratio = q["q_out_sewer_lps"] / q["q_in_sewer_lps"]
    # The CFD took the raw upstream curve, so no baseline is subtracted here.
    a, b = moments(t, us, pulses), moments(t[ok], cfd[ok], pulses)
    la, lb = moments(r["t"], r["us"], pulses), moments(r["t"], r["ds"], pulses)
    rows.append({"record": name, "pulses": len(pulses), "lab_flow_fraction": 1 - ratio,
                 "lab_mass_fraction": 1 - ratio * lb[0] / la[0],
                 "cfd_mass_fraction": 1 - ratio * b[0] / a[0],
                 "lab_added_lag_s": lb[1] - la[1], "cfd_added_lag_s": b[1] - a[1],
                 "lab_added_variance_s2": lb[2] - la[2], "cfd_added_variance_s2": b[2] - a[2]})
write("reference_cfd_partition.csv", rows)

step = {}
with open(HERE / "step_response.csv") as f:
    for r in csv.DictReader(f):
        step.setdefault(r["test"], []).append([float(v) for k, v in r.items()
                                               if k not in ("test", "workbook_label")])
rows = []
for test, v in step.items():
    t, sim, cfd, phi = np.array(v).T
    smooth = np.convolve(np.nan_to_num(cfd, nan=phi[0]), np.ones(10) / 10, "same")
    row = {"test": test, "sim_flow_ratio": phi[0]}
    for p in (0.5, 0.9):
        row[f"sim_t{int(100 * p)}_s"] = t[np.argmax(sim >= p * phi[0])]
        row[f"cfd_t{int(100 * p)}_s"] = t[np.argmax(smooth >= p * phi[0])]
    rows.append({k: float(x) if k != "test" else x for k, x in row.items()})
write("reference_cfd_step.csv", rows)

"""Extract the observations of Beg et al. (2020) from the open workbook.

usage: python3 -I extract_observations.py data_raw/OpenAccess_published_Water.xlsx data_derived

Writes flows.csv (LAB), curves.csv (LAB Cyclops 1 and 2, CFD Cyclops 2, in
1e-6 mg/L) and cfd_step_response.csv (CFD only, Figure 6). Nothing is smoothed;
the baselines and pulse windows are derived later, in compare.py.
"""
import csv
import sys

import openpyxl

src, out = sys.argv[1:3]
wb = openpyxl.load_workbook(src, data_only=True)

with open(f"{out}/flows.csv", "w", newline="") as f:
    w = csv.writer(f, lineterminator="\n")
    w.writerow(["test", "source", "q_in_surface_lps", "q_in_sewer_lps", "q_out_sewer_lps",
                "q_exchange_lps", "p_out_sewer_mm"])
    for r in list(wb["Hydraulic_Conditions"].iter_rows(values_only=True))[2:]:
        if r[0] is None:
            continue
        name = str(r[0]).replace("Test ", "").split(",")[0].split("-")[0]
        # 1B and 1C were run in CFD only (paper, section 2.3).
        w.writerow([name, "CFD" if name in ("1B", "1C") else "LAB"] + [round(v, 5) for v in r[1:6]])

rows = list(wb["Calibration_comparison_Fig_4"].iter_rows(values_only=True))
with open(f"{out}/curves.csv", "w", newline="") as f:
    w = csv.writer(f, lineterminator="\n")
    w.writerow(["record", "time_s", "lab_upstream", "lab_downstream", "cfd_downstream"])
    for j, h in enumerate(rows[0]):
        if h and str(h).startswith("Time_Test_"):
            for r in rows[1:]:
                if isinstance(r[j], (int, float)):
                    w.writerow([h[10:], round(r[j], 3)] +
                               ["" if v is None else round(v * 1e6, 5) for v in r[j + 1:j + 4]])

rows = list(wb["Data_of_Production_run_Fig_6"].iter_rows(values_only=True))
with open(f"{out}/cfd_step_response.csv", "w", newline="") as f:
    w = csv.writer(f, lineterminator="\n")
    w.writerow(["test", "time_s", "surface_mass_ratio", "pipe_mass_ratio",
                "surface_flow_ratio", "pipe_flow_ratio"])
    for j, h in enumerate(rows[0]):
        if h and str(h).startswith("Time_Test_"):
            for r in rows[1:]:
                if isinstance(r[j], (int, float)):
                    w.writerow([h[10:], round(r[j], 3)] +
                               ["" if v is None else round(v, 5) for v in r[j + 1:j + 5]])

#!/usr/bin/env python3
"""Peak rise of a water table under a 2 m column at rest: CLOSURE CLOSED_FORM
and the default 8-layer SIGMA column against a 32-layer SIGMA column.

One mesh cell (a 50 m² triangle) over a 4 m aquifer whose table starts 2 m
below the ground, at rest. A junction above the cell carries a through-flow
for 600 s; its steady head drives a recharge of about 2e-6 m/s into the
saturated zone through a semi-confining bed ([2D_AQUIFER_NODE]). When the
through-flow stops the junction empties and the bed gives nothing more.
The run continues to three hours. Every combination of the three soil laws
that take the Alpha column (GARDNER, RUSSO, VAN_GENUCHTEN), four saturated
conductivities (1e-3 to 1e-6 m/s) and three closures (CLOSED_FORM, SIGMA
with 8 layers, SIGMA with 32 layers) is run; the 32-layer column is the
reference.

Writes, under the output folder, one folder per run with its deck, console
log, report and HDF5 fields, then results.csv (one row per run),
summary.csv and summary.md (peak ratios against the 32-layer column) and
provenance.json (engine library hash, input hashes, command). Reproduces
the figures quoted in the hydrology reference manual, Chapter 9 §9.3.

    python3 gw_closed_form_peak.py <openswmm CLI> <output folder>
        [--engine-commit <sha>] [--only LAW:KS:CLOSURE ...]
        [--copy-decks <folder>]
"""

import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

import h5py
import numpy as np

from soa_review_baseline import engine, sha

LAWS = ("GARDNER", "RUSSO", "VAN_GENUCHTEN")
KS_M_S = (1e-3, 1e-4, 1e-5, 1e-6)
CLOSURES = (("CLOSED_FORM", 0), ("SIGMA", 8), ("SIGMA", 32))
CLOSURE_CODE = {"CLOSED_FORM": 0, "ENSLAVED": 1, "SIGMA": 2}

PULSE_S = 600.0
HOURS = 3.0
# Junction invert 9.5 m, rim 10 m (the ground). With 0.05 m³/s through a
# 0.5 m pipe at 0.5 % the junction holds about 0.15 m, so its head is about
# 9.65 m. The bed is 1.5 m thick: its contact is the junction invert less
# the thickness, 8.0 m, the initial table, so the driver is the head
# difference 1.63 m and KC = 2e-6 m/s × 1.5 m / 1.63 m = 1.84e-6 m/s =
# 6.6 mm/hr over the cell's 50 m².
KC_MM_HR = 6.6
DC_M = 1.5

DECK = """; gw_closed_form_peak.py: {law} Ks {ks:g} m/s {closure_label}
[OPTIONS]
FLOW_UNITS CMS
FLOW_ROUTING DYNWAVE
START_DATE 01/01/2026
START_TIME 00:00:00
END_DATE 01/01/2026
END_TIME {end_time}
REPORT_START_DATE 01/01/2026
REPORT_START_TIME 00:00:00
ROUTING_STEP 1
REPORT_STEP 00:00:10
THREADS 1

[JUNCTIONS]
J1 9.5 0.5

[OUTFALLS]
O1 8.5 FREE NO

[CONDUITS]
C1 J1 O1 100 0.013 0 0 0 0

[XSECTIONS]
C1 CIRCULAR 0.5 0 0 0 1

[INFLOWS]
J1 FLOW PULSE FLOW 1.0 1.0

[TIMESERIES]
PULSE 0.0 0.05
PULSE {pulse_end_h:.6f} 0.05
PULSE {pulse_off_h:.6f} 0.0
PULSE {hours:.1f} 0.0

[2D_OPTIONS]
INTEGRATOR EXPLICIT
BACKEND CPU
LTS_TIERS 1
MAX_TIMESTEP 1
DRY_DEPTH 0.00000001
REPORT_2D YES
OUTPUT_FILE fields.2d.h5
OUTPUT_PRECISION FLOAT64
REPORT_2D_VARIABLES ALL

[2D_VERTICES]
0 0 10
10 0 10
0 10 10

[2D_TRIANGLES]
0 1 2 0.03 0

[2D_AQUIFER_OPTIONS]
SOIL_CHAR {law}
CLOSURE {closure}
{layers_row}FORCE_CLOSED_FORM YES
NODE_ENROLMENT ROWS
GW_ET NONE

[2D_AQUIFER]
* {ks_mm_hr:.6g} 4 0.45 0.1 2 HG0 2

[2D_AQUIFER_NODE]
J1 1 KC {kc:g} DC {dc:g}

[COORDINATES]
J1 3 3
O1 50 50
"""


def label(closure, layers):
    return closure if layers == 0 else f"{closure}{layers}"


def deck(law, ks, closure, layers):
    return DECK.format(
        law=law,
        ks=ks,
        closure=closure,
        closure_label=label(closure, layers),
        layers_row=f"M_LAYERS {layers}\n" if layers else "",
        ks_mm_hr=ks * 3.6e6,
        kc=KC_MM_HR,
        dc=DC_M,
        end_time=f"{int(HOURS):02d}:00:00",
        pulse_end_h=PULSE_S / 3600.0,
        pulse_off_h=(PULSE_S + 1.0) / 3600.0,
        hours=HOURS,
    )


def read(path):
    with h5py.File(path, "r") as h:
        time_s = (h["time"][:] - h["time"][0]) * 86400.0
        hg = h["Mesh2_face_gw_hg"][:, 0].astype(float)
        closure = int(np.asarray(h["Mesh2_face_gw_closure"][:]).ravel()[0])
        node_m3 = None
        for name, item in h.items():
            if "ledger" in name and isinstance(item, h5py.Dataset) and "terms" in item.attrs:
                terms = item.attrs["terms"]
                terms = (terms.decode() if isinstance(terms, bytes) else str(terms)).split(",")
                for i, term in enumerate(terms):
                    if "node" in term:
                        values = item[:]
                        node_m3 = float(values[-1, i] if values.ndim == 2 else values[-1, ..., i].sum())
                        break
            if node_m3 is not None:
                break
    return time_s, hg, closure, node_m3


def metrics(time_s, hg):
    rise = hg - hg[0]
    peak = int(np.argmax(rise))
    final = float(rise[-1])
    t90 = None
    if final > 0:
        above = np.nonzero(rise >= 0.9 * final)[0]
        t90 = float(time_s[above[0]]) if above.size else None
    return {
        "hg0_m": float(hg[0]),
        "peak_rise_mm": float(rise[peak] * 1000.0),
        "t_peak_s": float(time_s[peak]),
        "final_rise_mm": final * 1000.0,
        "t90_s": t90,
    }


def run(cli, folder, law, ks, closure, layers):
    folder.mkdir(parents=True, exist_ok=True)
    text = deck(law, ks, closure, layers)
    (folder / "model.inp").write_text(text)
    env = {k: v for k, v in os.environ.items() if not k.startswith("OPENSWMM_")}
    with (folder / "console.log").open("w") as log:
        subprocess.run(
            [str(cli), "model.inp", "model.rpt", "model.out"],
            cwd=folder,
            env=env,
            stdout=log,
            stderr=subprocess.STDOUT,
            check=True,
        )
    report = (folder / "model.rpt").read_text(encoding="latin-1")
    if "ERROR " in report or "Unknown section" in report:
        raise ValueError(f"the engine did not accept {folder / 'model.inp'}")
    time_s, hg, code, node_m3 = read(folder / "fields.2d.h5")
    if code != CLOSURE_CODE[closure]:
        raise ValueError(f"{folder}: closure code {code}, expected {CLOSURE_CODE[closure]}")
    row = {
        "law": law,
        "ks_m_s": ks,
        "closure": label(closure, layers),
        "layers": layers,
        **metrics(time_s, hg),
        "node_delivered_m3": node_m3,
        "input_sha256": sha(folder / "model.inp"),
        "fields_sha256": sha(folder / "fields.2d.h5"),
    }
    return row


def summarise(rows):
    by = {(r["law"], r["ks_m_s"], r["closure"]): r for r in rows}
    out = []
    for law in LAWS:
        for ks in KS_M_S:
            ref = by.get((law, ks, "SIGMA32"))
            if ref is None:
                continue
            for name in ("CLOSED_FORM", "SIGMA8"):
                r = by.get((law, ks, name))
                if r is None:
                    continue
                out.append({
                    "law": law,
                    "ks_m_s": ks,
                    "closure": name,
                    "peak_rise_mm": r["peak_rise_mm"],
                    "reference_peak_rise_mm": ref["peak_rise_mm"],
                    "peak_ratio_minus_one_pct": 100.0 * (r["peak_rise_mm"] / ref["peak_rise_mm"] - 1.0)
                    if ref["peak_rise_mm"] else None,
                    "t90_s": r["t90_s"],
                    "reference_t90_s": ref["t90_s"],
                })
    return out


def markdown(summary):
    lines = []
    for name, title in (("CLOSED_FORM", "`CLOSED_FORM` against 32 `SIGMA` layers"),
                        ("SIGMA8", "8 `SIGMA` layers (the default) against 32")):
        lines.append(f"**{title}**, peak rise of the table\n")
        lines.append("| Ks (m/s) | " + " | ".join(f"`{law}`" for law in LAWS) + " |")
        lines.append("|---|" + "---|" * len(LAWS))
        for ks in KS_M_S:
            cells = []
            for law in LAWS:
                r = next((s for s in summary if (s["law"], s["ks_m_s"], s["closure"]) == (law, ks, name)), None)
                cells.append("" if r is None or r["peak_ratio_minus_one_pct"] is None
                             else f"{r['peak_ratio_minus_one_pct']:+.0f} %")
            lines.append(f"| {ks:g} | " + " | ".join(cells) + " |")
        lines.append("")
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("engine", type=Path, help="the openswmm command-line program")
    parser.add_argument("output", type=Path, help="folder for the runs and the results")
    parser.add_argument("--engine-commit", default="", help="git commit the program was built from")
    parser.add_argument("--only", nargs="*", default=None,
                        help="LAW:KS:CLOSURE selections, e.g. RUSSO:1e-4:CLOSED_FORM RUSSO:1e-4:SIGMA32")
    parser.add_argument("--copy-decks", type=Path, help="also copy every deck run into this folder")
    args = parser.parse_args()

    selections = None
    if args.only:
        selections = set()
        for item in args.only:
            law, ks, closure = item.split(":")
            selections.add((law, float(ks), closure))

    args.output.mkdir(parents=True, exist_ok=True)
    rows = []
    for law in LAWS:
        for ks in KS_M_S:
            for closure, layers in CLOSURES:
                name = label(closure, layers)
                if selections is not None and (law, ks, name) not in selections:
                    continue
                folder = args.output / f"{law}_ks{ks:g}_{name}"
                print(f"{law:14s} Ks {ks:g} {name:12s}", end=" ", flush=True)
                row = run(args.engine, folder, law, ks, closure, layers)
                rows.append(row)
                print(f"peak {row['peak_rise_mm']:7.2f} mm at {row['t_peak_s']:6.0f} s, "
                      f"final {row['final_rise_mm']:7.2f} mm, t90 {row['t90_s']}, "
                      f"node {row['node_delivered_m3']}")
                if args.copy_decks:
                    args.copy_decks.mkdir(parents=True, exist_ok=True)
                    (args.copy_decks / f"{folder.name}.inp").write_text((folder / "model.inp").read_text())

    with (args.output / "results.csv").open("w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        writer.writeheader()
        writer.writerows(rows)
    summary = summarise(rows)
    if summary:
        with (args.output / "summary.csv").open("w", newline="") as f:
            writer = csv.DictWriter(f, fieldnames=list(summary[0].keys()))
            writer.writeheader()
            writer.writerows(summary)
        (args.output / "summary.md").write_text(markdown(summary))
        print(markdown(summary))
    provenance = {
        "command": " ".join(sys.argv),
        "engine_cli": str(args.engine.resolve()),
        "engine_library": engine(args.engine),
        "engine_commit": args.engine_commit,
        "pulse_s": PULSE_S,
        "bed_kc_mm_hr": KC_MM_HR,
        "bed_dc_m": DC_M,
        "runs": len(rows),
    }
    (args.output / "provenance.json").write_text(json.dumps(provenance, indent=2) + "\n")


if __name__ == "__main__":
    main()

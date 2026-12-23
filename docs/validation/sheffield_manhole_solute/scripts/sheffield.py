"""Deck builder and runner for the Sheffield surcharging-manhole solute tests.

The rig, mesh, boundary types and exchange-law options are those of
tests/unit/engine/test_2d_exchange_rubinato_model.cpp (physical-shaft form);
the differences are listed in ../review.md. SI units; concentrations are in
1e-6 mg/L (written to the engine as mg/L, the transport is linear).
"""
import csv
import ctypes as ct
import math
import os
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent.parent
REPO = HERE.parents[2]
LIB = os.environ.get("OPENSWMM_LIB", REPO / "build/sed/src/engine/libopenswmm.engine.so")
L, W, SLOPE, N_SURF = 8.0, 4.0, 0.001, 0.009
Z_CREST, D_MH, D_PIPE, DX = 0.478, 0.24, 0.075, 0.2
A_MH = math.pi * D_MH**2 / 4
A_PIPE = math.pi * D_PIPE**2 / 4
SPINUP = 300.0  # s of clean steady flow before record time zero of the inflow series


def flows():
    with open(HERE / "data_derived/flows.csv") as f:
        return {r["test"]: {k: float(v) for k, v in r.items() if k not in ("test", "source")}
                for r in csv.DictReader(f)}


def deck(q, stage, series, solver="LEGACY", momentum="LOCAL_INERTIAL", dt=0.05, end_s=400,
         shaft=True, dx=DX):
    """series: (time after SPINUP in s, concentration) pairs; q: a flows() row."""
    nx, ny = round(L / dx) + 1, round(W / dx) + 1
    x = np.linspace(0, L, nx)
    y = np.linspace(0, W, ny)
    v = lambda i, j: j * nx + i
    o = [f"""[TITLE]
Sheffield manhole solute test (Beg et al. 2020): see docs/validation/sheffield_manhole_solute

[OPTIONS]
FLOW_UNITS CMS
FLOW_ROUTING DYNWAVE
FORCE_MAIN_EQUATION D-W
START_DATE 01/01/2026
START_TIME 00:00:00
END_DATE 01/01/2026
END_TIME {end_s // 3600:02d}:{end_s // 60 % 60:02d}:{end_s % 60:02d}
REPORT_STEP 00:00:01
ROUTING_STEP {dt}
HEAD_TOLERANCE 0.00001
QUALITY_SOLVER {solver}
MIN_SURFAREA 0.0005

[JUNCTIONS]
CY1 0 1.5 0 0 0
CY2 0 1.5 0 0 0
""" + ("" if shaft else f"MH 0 {Z_CREST} 0 0 0\n")]
    if shaft:
        o.append(f"[STORAGE]\nMH 0 {Z_CREST} 0 FUNCTIONAL 0 0 {A_MH:.6f} 0 0\n")
    o.append(f"""[OUTFALLS]
OUT 0 FIXED {stage:.6f} NO

[CONDUITS]
;; Cyclops 1 to manhole, manhole to Cyclops 2, Cyclops 2 to the outlet pressure sensor
P1 CY1 MH 0.9 0.009 0 0 0
P2 MH CY2 0.9 0.009 0 0 0
P3 CY2 OUT 4.3 0.009 0 0 0

[XSECTIONS]
;; wall roughness height 0.0005 mm, the value Beg et al. (2020) state
P1 FORCE_MAIN {D_PIPE} 0.0005 0 0 1
P2 FORCE_MAIN {D_PIPE} 0.0005 0 0 1
P3 FORCE_MAIN {D_PIPE} 0.0005 0 0 1

[POLLUTANTS]
DYE MG/L 0 0 0 0 NO * 0 0 0

[INFLOWS]
CY1 FLOW "" FLOW 1.0 1.0 {q["q_in_sewer_lps"] / 1000:.8f}
CY1 DYE UPSTREAM CONCEN 1.0 1.0

[TIMESERIES]""")
    o += [f"UPSTREAM {(SPINUP + t) / 3600:.8f} {c:.5f}" for t, c in series]
    o.append(f"""
[REPORT]
NODES ALL
LINKS ALL

[2D_OPTIONS]
MOMENTUM_EQUATION {momentum}
MAX_TIMESTEP 1
DRY_DEPTH 0.0002
REPORT_2D NO
COUPLING_LAW WEIR_ORIFICE
COUPLING_HEAD STENCIL_WET_MEAN
COUPLING_POND_MODE CHAMBER

[2D_NODE_COUPLING]
MH MANHOLE D={D_MH} COEFFS=RUBINATO2017 H_EPS=0.0033333

[2D_VERTICES]""")
    o += [f"{x[i]:.6g} {y[j]:.6g} {Z_CREST + SLOPE * (L / 2 - x[i]):.7g}"
          for j in range(ny) for i in range(nx)]
    o.append("\n[2D_TRIANGLES]")
    bc, tri = [], 0
    for j in range(ny - 1):
        for i in range(nx - 1):
            o.append(f"{v(i, j)} {v(i + 1, j)} {v(i + 1, j + 1)} {N_SURF}")
            o.append(f"{v(i, j)} {v(i + 1, j + 1)} {v(i, j + 1)} {N_SURF}")
            if i == nx - 2:
                bc.append(f"{tri} 0 NORMAL_FLOW {SLOPE}")
            if i == 0:
                bc.append(f"{tri + 1} 1 SPECIFIED_FLOW {-q['q_in_surface_lps'] / 1000 / W:.9f}")
            tri += 2
    o += ["\n[2D_VERTEX_NODE_MAP]", f"{v((nx - 1) // 2, (ny - 1) // 2)} MH",
          "\n[2D_BOUNDARY_CONDITIONS]", *bc, ""]
    return "\n".join(o)


def run(path, text):
    """Run one deck through the C API; returns per-step series and end-of-run balances."""
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    e = ct.CDLL(str(LIB))
    e.swmm_engine_create.restype = ct.c_void_p
    h = ct.c_void_p(e.swmm_engine_create())
    d = ct.c_double

    def ok(code, what):
        if code != 0:
            raise RuntimeError(f"{path.name}: {what} returned {code}; see {path.with_suffix('.rpt')}")

    ok(e.swmm_engine_open(h, str(path).encode(), str(path.with_suffix(".rpt")).encode(),
                          str(path.with_suffix(".out")).encode(), None), "open")
    ok(e.swmm_engine_initialize(h), "initialize")
    ok(e.swmm_engine_start(h, 1), "start")
    node = {k: e.swmm_node_index(h, k.encode()) for k in ("CY1", "MH", "CY2", "OUT")}
    link = {k: e.swmm_link_index(h, k.encode()) for k in ("P1", "P2", "P3")}
    val = d()

    def get(fn, *a):
        ok(getattr(e, fn)(h, *a, ct.byref(val)), fn)
        return val.value

    rows, t = [], d()
    while True:
        ok(e.swmm_engine_step(h, ct.byref(t)), "step")
        if t.value <= 0:
            break
        m = [d() for _ in range(10)]
        ok(e.swmm_2d_get_mass_balance(h, *[ct.byref(q) for q in m]), "2d mass balance")
        rows.append([t.value * 86400 - SPINUP,
                     get("swmm_link_get_flow", link["P1"]), get("swmm_link_get_flow", link["P3"]),
                     get("swmm_node_get_head", node["MH"]),
                     get("swmm_node_get_quality", node["CY1"], 0),
                     get("swmm_node_get_quality", node["MH"], 0),
                     get("swmm_node_get_quality", node["CY2"], 0),
                     get("swmm_node_get_quality", node["OUT"], 0),
                     m[3].value - m[4].value,
                     get("swmm_2d_get_species_ledger", 0, 7), get("swmm_2d_get_species_ledger", 0, 8),
                     get("swmm_2d_get_species_ledger", 0, 4), get("swmm_2d_get_species_ledger", 0, 0),
                     m[8].value])
    ok(e.swmm_engine_end(h), "end")
    bal = {"flow_routing_continuity_pct": 100 * get("swmm_get_routing_report_continuity_error"),
           "quality_routing_continuity_pct": 100 * get("swmm_get_quality_continuity_error", 0),
           "surface_water_continuity_pct": 100 * get("swmm_2d_get_continuity_error")}
    e.swmm_engine_report(h)
    e.swmm_engine_close(h)
    e.swmm_engine_destroy(h)
    cols = ["t", "q_p1", "q_p3", "h_mh", "c_cy1", "c_mh", "c_cy2", "c_out", "v_exch",
            "m_to_2d", "m_from_2d", "m_2d_out", "m_2d_store", "v_2d_out"]
    s = dict(zip(cols, np.array(rows).T))
    bal["surface_species_closure_pct"] = float(
        100 * (s["m_to_2d"][-1] - s["m_from_2d"][-1] - s["m_2d_out"][-1] - s["m_2d_store"][-1])
        / s["m_to_2d"][-1]) if s["m_to_2d"][-1] > 0 else 0.0
    return s, bal


def steady(s):
    """Mean flows over the last 60 s before the dye (m3/s) and the drift of the exchange, %."""
    t, v = s["t"], s["v_exch"]
    r = lambda a, b: float(np.interp(b, t, v) - np.interp(a, t, v)) / (b - a)
    w = (t > -72) & (t <= -12)
    q_e = r(-72, -12)
    return {"q_in": float(s["q_p1"][w].mean()), "q_out": float(s["q_p3"][w].mean()), "q_e": q_e,
            "h_mh": float(s["h_mh"][w].mean()),
            "drift_pct": 100 * (r(-42, -12) - r(-72, -42)) / q_e if q_e else 0.0}

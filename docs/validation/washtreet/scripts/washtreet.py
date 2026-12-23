"""Shared pieces of the WASHTREET comparison: deck writer, runner, result readers."""
import os
import struct
import subprocess

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "../../../.."))
BIN = os.path.join(ROOT, "build/sed/bin/RelWithDebInfo/openswmm")

# pipe system: table 2 of 1_Physical_model_description.pdf, hung from the pots.
# Pots are 0.28 m deep below the street, their outlet 0.098 m above the floor.
# Pipe 1 enters pipe 3 at 0.030 m, not the tabulated 0.0515 m: the tabulated
# slopes, offsets and pot levels do not close by 0.022 m; both are free falls.
FLOOR = {"GP1": 0.8199 - 0.28, "GP2": 0.8080 - 0.28}
NET = """[JUNCTIONS]
BOX 0.543 0.085 0 0 0
JU 0.5378 0.30 0 0 0
JD 0.5177 0.30 0 0 0
[STORAGE]
;; pot: plan 0.3 x 0.3 m; the rim is set 0.055 m or more under the sunk pot cells
GP1 0.5399 0.193 0 FUNCTIONAL 0 0 0.09 0 0
GP2 0.5280 0.190 0 FUNCTIONAL 0 0 0.09 0 0
[OUTFALLS]
OUT 0.4954 FREE NO
[CONDUITS]
;; P0 is an assumed connector from the end of the outflow channel to pipe 3
P0 BOX JU 0.7 {np} 0 0 0
P1 GP1 JD 5.30 {np} 0.098 0.0301 0
P2 GP2 JU 5.25 {np} 0.098 0.0425 0
P3 JU JD 3.72 {np} 0 0 0
;; pipes 4 and 5 as one: same bore, slopes 0.58 and 0.52 percent
P45 JD OUT 4.16 {np} 0 0 0
[XSECTIONS]
P0 CIRCULAR 0.085 0 0 0
P1 CIRCULAR 0.085 0 0 0
P2 CIRCULAR 0.085 0 0 0
P3 CIRCULAR 0.19 0 0 0
P45 CIRCULAR 0.19 0 0 0
"""


def write_deck(folder, name, rain, title, incdir, n_street, n_pipe=0.009,
               n_channel=0.010, momentum="LOCAL_INERTIAL", step=0.5,                loss_rate=0.0, loss_depth=0.0, loss_decay=180.0,
               rxn=None, load=None, report=5, end="00:10:00", mesh="street.2dm",
               backend="CPU", h5=False):
    """loss_rate [mm/h] and loss_depth [mm]: steady and initial surface loss, written as
    Horton f = rate + depth*decay*exp(-decay t). rain: 30/50/80; rxn: text of the .rxn; load: {(tag, species): mg/m2}"""
    os.makedirs(folder, exist_ok=True)
    with open(f"{incdir}/street_mesh.inc") as f:
        m = f.read().replace("{n_ST}", f"{n_street:g}").replace("{n_CH}", f"{n_channel:g}")
    with open(f"{folder}/{mesh}", "w") as f:
        f.write(";; UNITS: SI (m)\n" + m)
    t = [";; UNITS: SI (m)", "[TITLE]", title, "[OPTIONS]", "FLOW_UNITS LPS",
         "FLOW_ROUTING FV", "FV_CELL_LENGTH 0.25", "START_DATE 12/31/2025", "START_TIME 23:54:50",
         "REPORT_START_DATE 01/01/2026", "REPORT_START_TIME 00:00:00",
         "END_DATE 01/01/2026", f"END_TIME {end}", "WET_STEP 00:00:05",
         "DRY_STEP 00:00:05", f"ROUTING_STEP {step}", "VARIABLE_STEP 0",
         f"REPORT_STEP 00:00:{report:02d}", "MIN_SURFAREA 0.005", "QUALITY_SOLVER EULERIAN_ARD"]
    t.append(NET.format(np=f"{n_pipe:g}"))
    with open(f"{incdir}/rain_{rain}.inc") as f:
        t.append(f.read())
    # The pots start full to their outlets. An initial depth on them would also fill
    # pipes 1 and 2 under FV routing, so 8.8 L run in over the 5 minutes before the rain.
    t += ["[INFLOWS]", "GP1 FLOW Fill", "GP2 FLOW Fill", "[TIMESERIES]",
          "Fill 12/31/2025 23:54:50 0.0294", "Fill 12/31/2025 23:59:49 0.0294",
          "Fill 12/31/2025 23:59:50 0"]
    t += ["[2D_OPTIONS]", f"MOMENTUM_EQUATION {momentum}", f"BACKEND {backend}",
          "RAINFALL_MODE NATURAL_NEIGHBOUR", "DRY_DEPTH 0.00005", "H_MOVE 0.0001",
          "EVAPORATION NO", "INFIL_STEP 1"]
    if loss_rate or loss_depth:
        t += ["[2D_INFILTRATION_DEFAULTS]",
                   f"* HORTON {loss_rate + loss_depth * loss_decay:g} {loss_rate:g} "
                   f"{loss_decay:g} 7 0"]
        t += ["[2D_OPTIONS]"]
    if h5:
        t += [f"OUTPUT_FILE {name}.h5", "REPORT_2D_VARIABLES DEPTH VELOCITY SPECIES COUPLING"]
    t += ["[2D_MESH_FILE]", f"FILE {mesh}"]
    if rxn:
        t += ["[PROCESS_COMPONENTS]",
              f'org.hydrocouple.openswmm.reactions config="{name}.rxn"',
              "[2D_INITIAL_QUALITY]"]
        t += [f"TAG {tag} {sp} {v:.6g}" for (tag, sp), v in load.items()]
        with open(f"{folder}/{name}.rxn", "w") as f:
            f.write(rxn)
    t += ["[REPORT]", "INPUT NO", "NODES ALL", "LINKS ALL", ""]
    with open(f"{folder}/{name}.inp", "w") as f:
        f.write("\n".join(t))


def run(folder, name, threads=1):
    r = subprocess.run([BIN, f"{name}.inp", f"{name}.rpt", f"{name}.out"], cwd=folder,
                       capture_output=True, text=True,
                       env={**os.environ, "OMP_NUM_THREADS": str(threads)})
    with open(f"{folder}/{name}.log", "w") as f:
        f.write(r.stdout + r.stderr)
    if r.returncode:
        raise RuntimeError(f"{name}: exit {r.returncode}\n{(r.stdout + r.stderr)[-1500:]}")


def read_out(path):
    """SWMM binary output -> (t [s], {node: {var: series}}, {link: {var: series}})"""
    b = open(path, "rb").read()
    i4 = lambda o: struct.unpack_from("<i", b, o)[0]
    idpos, proppos, respos, nper = (i4(len(b) - 24 + 4 * k) for k in range(4))
    nsub, nnode, nlink, npol = (i4(12 + 4 * k) for k in range(4))
    o, names = idpos, []
    for _ in range(nsub + nnode + nlink + npol):
        n = i4(o)
        names.append(b[o + 4:o + 4 + n].decode())
        o += 4 + n
    nodes, links = names[nsub:nsub + nnode], names[nsub + nnode:nsub + nnode + nlink]
    pol = names[nsub + nnode + nlink:]
    nsv, nnv, nlv, nsys = 8 + npol, 6 + npol, 5 + npol, 15
    size = 8 + 4 * (nsub * nsv + nnode * nnv + nlink * nlv + nsys)
    a = np.frombuffer(b, np.uint8, nper * size, respos).reshape(nper, size)
    t = np.ascontiguousarray(a[:, :8]).view("<f8")[:, 0]
    r = np.ascontiguousarray(a[:, 8:]).view("<f4")
    report = i4(respos - 4)
    t = report * np.arange(1, nper + 1)
    nv = ["depth", "head", "volume", "lateral", "inflow", "flood"] + pol
    lv = ["flow", "depth", "velocity", "volume", "capacity"] + pol
    k = nsub * nsv
    N = {n: dict(zip(nv, r[:, k + i * nnv:k + (i + 1) * nnv].T)) for i, n in enumerate(nodes)}
    k += nnode * nnv
    L = {n: dict(zip(lv, r[:, k + i * nlv:k + (i + 1) * nlv].T)) for i, n in enumerate(links)}
    return t, N, L

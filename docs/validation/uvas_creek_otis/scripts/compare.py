"""Run OTIS and the engine on Uvas Creek applications 1 and 2 and score them.

Usage: python3 scripts/compare.py        (after ./fetch_data.sh)
Run files go to build/sed/uvas_run/runs; results to this record.
"""
import csv
import json
import shutil
import struct
import subprocess
from pathlib import Path

import numpy as np

import uvas

HERE, REPO = uvas.HERE, uvas.REPO
RAW = HERE / "data_raw"
OTIS = RAW / "build/otis/otis"
RUNS = REPO / "build/sed/uvas_run/runs"
ACC = json.loads((HERE / "acceptance.json").read_text())
APPS = {"cl": ("app1", "CL", "cl.out"), "sr": ("app2", "SR", "str.out")}


def read_out(path):
    """SWMM binary output -> (t [s], {node: {var: series}}, {link: {var: series}})"""
    b = open(path, "rb").read()
    i4 = lambda o: struct.unpack_from("<i", b, o)[0]
    idpos, _, respos, nper = (i4(len(b) - 24 + 4 * k) for k in range(4))
    nsub, nnode, nlink, npol = (i4(12 + 4 * k) for k in range(4))
    o, names = idpos, []
    for _ in range(nsub + nnode + nlink + npol):
        n = i4(o)
        names.append(b[o + 4:o + 4 + n].decode())
        o += 4 + n
    nodes, links = names[nsub:nsub + nnode], names[nsub + nnode:nsub + nnode + nlink]
    pol = names[nsub + nnode + nlink:]
    nnv, nlv = 6 + npol, 5 + npol
    size = 8 + 4 * (nsub * (8 + npol) + nnode * nnv + nlink * nlv + 15)
    a = np.frombuffer(b, np.uint8, nper * size, respos).reshape(nper, size)
    r = np.ascontiguousarray(a[:, 8:]).view("<f4")
    t = i4(respos - 4) * np.arange(1, nper + 1)
    nv = ["depth", "head", "volume", "lateral", "inflow", "flood"] + pol
    lv = ["flow", "depth", "velocity", "volume", "capacity"] + pol
    k = nsub * (8 + npol)
    N = {n: dict(zip(nv, r[:, k + i * nnv:k + (i + 1) * nnv].T)) for i, n in enumerate(nodes)}
    k += nnode * nnv
    L = {n: dict(zip(lv, r[:, k + i * nlv:k + (i + 1) * nlv].T)) for i, n in enumerate(links)}
    return t, N, L


def run_otis(tag, app, storage=True):
    """Run OTIS on an application's shipped inputs; storage=False sets ALPHA to zero."""
    d = RUNS / f"otis_{tag}"
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True)
    src = RAW / "examples/otis/examples" / app
    for f in ("control.inp", "params.inp", "q.inp"):
        shutil.copy(src / f, d / f)
    if not storage:
        lines, out, seen = (d / "params.inp").read_text().splitlines(), [], 0
        for l in lines:
            p = l.split()
            if not l.startswith("#") and len(p) == 5 and seen < 5 and p[0].isdigit():
                l, seen = l[:l.rindex(p[4])] + "0.0", seen + 1
            out.append(l)
        (d / "params.inp").write_text("\n".join(out) + "\n")
    subprocess.run([str(OTIS)], cwd=d, check=True, capture_output=True)
    name = APPS[tag.split("_")[0]][2]
    if storage:  # the build must reproduce the output shipped by USGS, byte for byte
        assert (d / name).read_bytes() == (src / name).read_bytes(), f"{name} differs from USGS"
    a = np.loadtxt(d / name)
    return a[:, 0], a[:, 1:6]


def run_engine(case, o, species, **kw):
    d = RUNS / case
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True)
    inp, rxn, ard, nodes = uvas.deck(o, case, species, **kw)
    (d / f"{case}.inp").write_text(inp)
    (d / f"{case}.rxn").write_text(rxn)
    if ard:
        (d / f"{case}.ard").write_text(ard)
    p = subprocess.run([str(uvas.ENGINE), f"{case}.inp", f"{case}.rpt", f"{case}.out"], cwd=d,
                       capture_output=True, text=True)
    (d / "run.log").write_text(p.stdout + p.stderr)
    rpt = (d / f"{case}.rpt").read_text() if (d / f"{case}.rpt").exists() else ""
    if p.returncode or not (d / f"{case}.out").exists() or "ERROR" in rpt:
        msg = [l.strip() for l in (rpt + p.stdout + p.stderr).splitlines() if "ERROR" in l.upper()]
        return None, {"refused_or_failed": msg[:3] or [f"exit {p.returncode}"]}
    t, N, L = read_out(d / f"{case}.out")
    cont = [float(l.split()[-1]) for l in rpt.splitlines() if "Continuity Error (%)" in l]
    cond = uvas.layout(o, kw.get("sub", 19.0))
    area = max(abs(L[f"C{i}"]["volume"][-1] / (b - a) / o["reach"][ri]["area"] - 1) * 100
               for i, (a, b, ri) in enumerate(cond))
    warn = sum("WARNING" in l for l in rpt.splitlines())
    bal = {"flow_continuity_pct": cont[0], "species_continuity_pct": cont[1],
           "attached_continuity_pct": max(abs(c) for c in cont[2:]), "area_error_max_pct": float(area),
           "warnings": warn, "min_conc": float(min(N[n][species].min() for n in nodes))}
    return (t / 3600.0, np.array([N[n][species] for n in nodes]).T), bal


def crossing(t, c, level, rising):
    """First time c rises through level, or last time it falls through it (linear)."""
    s = np.sign(c - level)
    idx = np.where((s[:-1] < 0) & (s[1:] >= 0))[0] if rising else np.where((s[:-1] >= 0) & (s[1:] < 0))[0]
    if len(idx) == 0:
        return float("nan")
    i = idx[0] if rising else idx[-1]
    return float(t[i] + (level - c[i]) * (t[i + 1] - t[i]) / (c[i + 1] - c[i]))


def score(t, sim, ref, bg):
    """NSE, peak-excess error and half-rise/half-fall time errors of sim against ref."""
    e, r = sim - bg, ref - bg
    half = 0.5 * r.max()
    return {"nse": float(1 - ((e - r) ** 2).sum() / ((r - r.mean()) ** 2).sum()),
            "peak_err_pct": float(100 * (e.max() - r.max()) / r.max()),
            "rise_err_min": 60 * (crossing(t, e, half, True) - crossing(t, r, half, True)),
            "fall_err_min": 60 * (crossing(t, e, half, False) - crossing(t, r, half, False))}


def observations(app, x):
    f = RAW / "examples/otis/examples" / app / f"obs{int(x)}.dat"
    rows = []
    for l in f.read_text().splitlines():
        p = l.split()
        try:
            if len(p) == 2:
                rows.append((float(p[0]), float(p[1])))
        except ValueError:
            pass
    return np.array(rows)


def main():
    c2c, fld, bal, series, obs_rows = [], [], [], [], []
    lim = ACC["code_to_code_vs_otis"]
    variants = [("ard", dict(solver="EULERIAN_ARD")), ("legacy", dict(solver="LEGACY")),
                ("lagrangian", dict(solver="LAGRANGIAN")),
                ("ard_fine", dict(solver="EULERIAN_ARD", dx=0.5, dt=2.5)),
                ("ard_nostorage", dict(solver="EULERIAN_ARD", storage=False)),
                # added after the first comparison, see review.md: one conduit between
                # consecutive reach ends and print locations (6 conduits)
                ("ard_coarse", dict(solver="EULERIAN_ARD", sub=1000.0, lat_split=True))]
    for tag, (app, species, _) in APPS.items():
        o = uvas.read_otis(RAW / "examples/otis/examples" / app)
        bg = o["bc"][0][1]
        ref = {True: run_otis(tag, app), False: run_otis(f"{tag}_nostorage", app, storage=False)}
        for j, x in enumerate(o["print"]):
            ob = observations(app, x)
            obs_rows += [[tag, x, a, b] for a, b in ob]
            w = (ob[:, 0] >= o["tstart"]) & (ob[:, 0] <= o["tfinal"])
            s = score(ob[w, 0], np.interp(ob[w, 0], ref[True][0], ref[True][1][:, j]), ob[w, 1], bg)
            fld.append({"species": tag, "model": "otis", "station_m": x, "n_obs": int(w.sum()), **s})
        for vname, kw in variants:
            case = f"{tag}_{vname}"
            res, b = run_engine(case, o, species, **kw)
            bal.append({"case": case, **b})
            if res is None:
                continue
            t_ref, c_ref = ref[kw.get("storage", True)]
            for j, x in enumerate(o["print"]):
                sim = np.interp(t_ref, res[0], res[1][:, j])
                s = score(t_ref, sim, c_ref[:, j], bg)
                ok = (s["nse"] >= lim["nse_min"]
                      and abs(s["peak_err_pct"]) <= lim["peak_excess_error_max_pct"]
                      and abs(s["rise_err_min"]) <= lim["half_rise_time_error_max_min"]
                      and abs(s["fall_err_min"]) <= lim["half_fall_time_error_max_min"])
                c2c.append({"case": case, "station_m": x, **s, "pass": bool(ok)})
                series += [[case, x, a, b, c] for a, b, c in zip(t_ref, sim, c_ref[:, j])]
                if kw.get("storage", True):
                    ob = observations(app, x)
                    w = (ob[:, 0] >= o["tstart"]) & (ob[:, 0] <= o["tfinal"])
                    s = score(ob[w, 0], np.interp(ob[w, 0], res[0], res[1][:, j]), ob[w, 1], bg)
                    fld.append({"species": tag, "model": case, "station_m": x,
                                "n_obs": int(w.sum()), **s})

    def write(name, rows, header=None):
        with open(HERE / name, "w", newline="") as f:
            w = csv.writer(f)
            if header:
                w.writerow(header)
                w.writerows(rows)
            else:
                keys = list(dict.fromkeys(k for r in rows for k in r))
                w.writerow(keys)
                w.writerows([[r.get(k, "") for k in keys] for r in rows])

    write("code_to_code.csv", c2c)
    write("field_comparison.csv", fld)
    write("balances.csv", bal)
    write("data_derived/series.csv", series, ["case", "station_m", "hour", "engine", "otis"])
    write("data_derived/observations.csv", obs_rows, ["species", "station_m", "hour", "mg_per_l"])
    summ = {"code_to_code_pass": {}, "balances": bal}
    for r in c2c:
        p = summ["code_to_code_pass"].setdefault(r["case"], [0, 0])
        p[0] += r["pass"]
        p[1] += 1
    (HERE / "results_summary.json").write_text(json.dumps(summ, indent=1) + "\n")
    for k, v in summ["code_to_code_pass"].items():
        print(k, f"{v[0]}/{v[1]}")
    for b in bal:
        print(b)


if __name__ == "__main__":
    main()

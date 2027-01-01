"""Compare explicit 1D/2D FV worker selections, the single-tier surface window and the 2D AUTO
selection of that window, with the double-precision host plugin."""
import argparse
import contextlib
import ctypes as ct
import os
from pathlib import Path
import re
import subprocess
import tempfile

import h5py
import numpy as np


def make_model(network, surface, tiers=1, momentum="FULL_SWE", terrace=False):
    fixture = Path(__file__).parent / "data/fv_device/coupled_chamber.inp"
    deck = fixture.read_text().replace("00:40:00", "00:00:12").replace("00:01:00", "00:00:01")
    deck = deck.replace("ROUTING_STEP 20", f"ROUTING_STEP 1\nFV_MIN_CELLS 8\nFV_BACKEND {network}")
    # The terrace cases measure face precision, so they run without the coupling equalize cap
    # (on by default since 3bdd6e2c). With the cap, faces by the chamber reverse inside a report
    # step and the FP32 error of that swing lands on near-zero values: FULL_SWE face 88 depth
    # differed by 6.4e-4 m on an M1 Max (macOS 27.2), 4.5e-8 m with the cap off.
    # They also turn off LTS_WINDOW_ALIGN (on by default since 1a450632): Metal face offload
    # always takes the global tail steps, so the host must take them too or the two runs step
    # differently, which alone moves LOCAL_INERTIAL depths by centimetres.
    terrace_options = "COUPLING_EQUALIZE NO\nLTS_WINDOW_ALIGN NO\n" if terrace else ""
    if terrace:
        # For the same reason the chamber J1 gets a floor 1 m lower, with its rim where it was
        # and its outlet pipe at the same slope. At 1 m deep it peaked 2 mm below its rim while
        # the exchange law was evaluated after each substep's cell update; evaluated on the
        # surface the substep starts from (#357) the chamber fills to 1.30 m between reports.
        # The 7 mm film beside it then runs at 7 m/s and a nearly still face next to it took an
        # FP32 error of 5.9e-4 m/s, outside the tolerance, on an M1 Max and with the CPU control
        # alike. With the lower floor the chamber never fills and FULL_SWE depths agree to
        # 2e-7 m.
        for old, new in (("J1 0.0 1.0 0 0 0", "J1 -1.0 2.0 0 0 0"),
                         ("O1 -0.5 FREE NO", "O1 -1.5 FREE NO")):
            assert deck.count(old) == 1, old
            deck = deck.replace(old, new)
    deck = deck.replace("MOMENTUM_EQUATION LOCAL_INERTIAL",
                        f"BACKEND {surface}\nLTS_TIERS {tiers}\nRECONSTRUCTION_ORDER 1\n"
                        f"{terrace_options}MOMENTUM_EQUATION {momentum}")
    deck = deck.replace("REPORT_2D NO", "REPORT_2D YES\nOUTPUT_FILE surface.h5\n"
                        "OUTPUT_PRECISION FLOAT64\nREPORT_2D_VARIABLES DEPTH VELOCITY")
    deck = deck.replace("CONTINUITY YES", "CONTINUITY YES\nNODES ALL\nLINKS ALL")
    prefix, triangles = deck.split("[2D_TRIANGLES]")
    rows, suffix = triangles.split("[2D_VERTEX_NODE_MAP]")
    rows = [row for row in rows.splitlines() if row.strip()]
    if terrace:
        # A 1 cm film on a terrace 0.5 m above a 0.3 m deep basin. The film's cells
        # take a coarser LTS tier than the faces they drain through, so each face
        # fires several times per firing of its exporting cell.
        head, vertices = prefix.split("[2D_VERTICES]")
        points = [row.split() for row in vertices.splitlines() if row.strip()]
        prefix = head + "[2D_VERTICES]\n" + "\n".join(
            f"{x} {y} {1.5 if float(x) >= 6 else 1.0}" for x, y, _ in points) + "\n\n"
        on_terrace = [sum(float(points[int(v)][0]) for v in row.split()[:3]) / 3 > 5.5
                      for row in rows]
        wet = [row + (" 0.01" if high else " 0.3") for row, high in zip(rows, on_terrace)]
    else:
        # A wet depth discontinuity produces nonzero surface flux on the flat mesh.
        wet = [row + (" 0.12" if int(row.split()[0]) < 55 else " 0.10") for row in rows]
    return prefix + "[2D_TRIANGLES]\n" + "\n".join(wet) + "\n\n[2D_VERTEX_NODE_MAP]" + suffix


def network_fields(library, path):
    library.swmm_output_open.argtypes = [ct.c_char_p]
    library.swmm_output_open.restype = ct.c_void_p
    handle = library.swmm_output_open(os.fsencode(path))
    assert handle, path
    handle = ct.c_void_p(handle)
    try:
        periods = library.swmm_output_get_period_count(handle)
        assert periods == 12, periods
        fields = {}
        for kind, variables in (("node", ["depth"]), ("link", ["flow", "depth"])):
            count = getattr(library, f"swmm_output_get_{kind}_count")(handle)
            assert count > 0
            read = getattr(library, f"swmm_output_get_{kind}_result")
            for variable, name in enumerate(variables):
                values = (ct.c_float * count)()
                frames = []
                for period in range(periods):
                    assert read(handle, period, variable, values) == 0
                    frames.append(values[:])
                fields[f"{kind}_{name}"] = np.array(frames)
        return fields
    finally:
        library.swmm_output_close(handle)


def run(args, root, network, surface, *, receipt_trace=False, tiers=1, momentum="FULL_SWE",
        terrace=False, window=False, refused=None):
    """Run the coupled chamber. window: True requires the surface window
    (OPENSWMM_2D_METAL_WINDOW=1), False keeps face offload (=0), None leaves the switch unset,
    which runs the window for a model in its scope."""
    name = f"{network}-{surface}" + ("-trace" if receipt_trace else "")
    if terrace:
        name += f"-terrace-{momentum.lower()}-k{tiers}"
    if window is not False:
        name += "-window" if window else "-default"
    directory = root / name
    directory.mkdir()
    (directory / "model.inp").write_text(make_model(network, surface, tiers, momentum, terrace))
    env = os.environ.copy()
    for key in ("OPENSWMM_2D_BACKEND", "OPENSWMM_FV_BACKEND", "OPENSWMM_2D_METAL_FACES",
                "OPENSWMM_FV_RECEIPT_TRACE", "OPENSWMM_2D_METAL_WINDOW",
                "OPENSWMM_2D_MIN_PARALLEL_CELLS_DEVICE"):
        env.pop(key, None)
    env.update(OPENSWMM_GPU_PLUGIN_PATH=str(args.plugin_dir), OMP_NUM_THREADS="2",
               OPENSWMM_2D_THREADS="2", OMP_PROC_BIND="false")
    if receipt_trace:
        env["OPENSWMM_FV_RECEIPT_TRACE"] = str(directory / "trace.csv")
    if window is not None:
        # 1: the whole one-tier advance on the worker (ExplicitKokkosSurfaceSolver advanceWindow);
        # 0: face offload, which a model in the window's scope otherwise no longer runs.
        env["OPENSWMM_2D_METAL_WINDOW"] = "1" if window else "0"
    if surface == "AUTO":
        # The chamber is far below the 10,000-cell floor at which AUTO considers a device.
        env["OPENSWMM_2D_MIN_PARALLEL_CELLS_DEVICE"] = "1"
    if args.hidden_only:
        env["ACPP_VISIBILITY_MASK"] = "omp"
    result = subprocess.run([args.cli, "model.inp", "model.rpt", "model.out"], cwd=directory,
                            env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, timeout=120)
    if receipt_trace:
        assert 0 < result.returncode < 128, result.stdout
        assert "Metal FV network cannot advance with accepted-water tracking" in result.stdout, result.stdout
        return
    if args.hidden_only and surface == "AUTO":
        # AUTO probes the GPU first and keeps today's selection when there is none.
        assert result.returncode == 0, result.stdout
        assert "AUTO did not select the Metal surface window" in result.stdout, result.stdout
        assert "face_operator" not in result.stdout, result.stdout
        print(directory.name, "fell back")
        return
    if args.hidden_only:
        assert 0 < result.returncode < 128, result.stdout
        assert "no Metal GPU available for OpenSWMM face flow" in result.stdout, result.stdout
        assert "face_worker_complete" not in result.stdout, result.stdout
        return
    if refused:
        assert 0 < result.returncode < 128, result.stdout
        assert refused in result.stdout, result.stdout
        print(directory.name, "refused:", refused)
        return
    assert result.returncode == 0, result.stdout
    # The chamber is first order and water only: tiers and momentum decide the window's scope.
    in_scope = momentum == "FULL_SWE" and tiers == 1
    surface_metal = surface == "METAL" or (surface == "AUTO" and in_scope)
    windowed = window or (window is None and in_scope)
    surface_domain = ("surface-window" if windowed else
                      "local-inertial" if momentum == "LOCAL_INERTIAL" else "surface-fv")
    expected = {"network-fv"} if network == "METAL" else set()
    if surface_metal:
        expected.add(surface_domain)
    started = re.findall(r"face_operator=(\S+) queue_device=(.+?) domain=(\S+)", result.stdout)
    completed = re.findall(r"face_worker_complete (?:sweeps|windows)=([1-9]\d*) "
                           r"(?:evaluations|requests)=([1-9]\d*) .*?domain=(\S+)", result.stdout)
    assert all(backend == args.operator for backend, _, _ in started), started
    # AUTO first asks a short-lived worker for the GPU: one more start, in the probe's
    # local-inertial domain, that ends with no work done (so it never counts as completed).
    probe = {"local-inertial"} if surface == "AUTO" and surface_metal else set()
    assert {domain for _, _, domain in started} == expected | probe, result.stdout
    assert {domain for _, _, domain in completed} == expected, result.stdout
    print(directory.name, started, completed)
    fields = network_fields(ct.CDLL(str(args.library)), directory / "model.out")
    with h5py.File(directory / "surface.h5") as h5:
        for name in ("time", "Mesh2_face_depth", "Mesh2_face_vx", "Mesh2_face_vy"):
            fields[name] = h5[name][:]
    assert fields["Mesh2_face_depth"].shape[0] > 1
    assert np.max(abs(fields["link_flow"])) > 0 and np.max(abs(fields["Mesh2_face_vy"])) > 0
    report = (directory / "model.rpt").read_text(errors="replace")
    fields["internal_steps"] = int(re.search(r"Internal Steps \.+\s+(\d+)", report).group(1))
    error = re.search(r"2D Surface Routing Continuity.*?Continuity Error \(%\) \.+\s+(\S+)",
                      report, re.S)
    fields["continuity"] = float(error.group(1))
    if terrace:
        stats = re.split(r"\n\s*\n", report.split("2D Solver Statistics", 1)[1], maxsplit=1)[0]
        occupied = [int(k) for k, share in re.findall(r"LTS Tier (\d) Occupancy \(%\) \.\s+(\S+)", stats)
                    if float(share) > 0]
        assert len(occupied) > 1, f"{name}: one LTS tier only\n{stats}"
        assert abs(fields["continuity"]) < 1e-3, f"{name}: 2D continuity {fields['continuity']}"
    return fields


def assert_parity(actual, reference, label, atol=1e-5, names=None):
    np.testing.assert_array_equal(actual["time"], reference["time"])
    for name in names or reference.keys() - {"time", "internal_steps", "continuity"}:
        assert np.isfinite(actual[name]).all() and np.isfinite(reference[name]).all(), name
        # Velocity near a wet/dry interface is sensitive to division by depth. In the
        # 2 to 6 mm deep cell that drains into the chamber, FP32 velocities differ from
        # the double host by up to 4e-4 of their value on an M1 Max and 7e-4 on a CI runner.
        velocity = name in ("Mesh2_face_vx", "Mesh2_face_vy")
        np.testing.assert_allclose(actual[name], reference[name], atol=atol,
                                   rtol=2e-3 if velocity else 1e-4, err_msg=f"{label} {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for flag in ("cli", "library", "plugin-dir"):
        parser.add_argument("--" + flag, required=True, type=lambda v: Path(v).resolve())
    parser.add_argument("--operator", choices=("metal", "sycl-cpu-control"), required=True)
    parser.add_argument("--hidden-only", action="store_true", help="Require a clean error with the GPU hidden")
    parser.add_argument("--work-dir", type=lambda v: Path(v).resolve(),
                        help="Keep each run's files in this new directory instead of a temporary one")
    args = parser.parse_args()
    if args.work_dir:
        args.work_dir.mkdir(parents=True)
    with tempfile.TemporaryDirectory() if not args.work_dir else contextlib.nullcontext(args.work_dir) as work:
        root = Path(work)
        if args.hidden_only:
            run(args, root, "METAL", "OMP")
            run(args, root, "OMP", "METAL")
            run(args, root, "OMP", "METAL", window=True)
            run(args, root, "OMP", "METAL", window=None)
            run(args, root, "OMP", "AUTO", window=None)
            print("PASS explicit 1D and 2D Metal requests rejected the hidden GPU; AUTO fell back")
            return
        run(args, root, "METAL", "OMP", receipt_trace=True)
        reference = run(args, root, "OMP", "OMP")
        for network, surface in (("METAL", "OMP"), ("OMP", "METAL"), ("METAL", "METAL")):
            actual = run(args, root, network, surface)
            assert_parity(actual, reference, f"{network}/{surface}")
        # The single-tier FULL_SWE window on the worker against the same double reference: depth
        # within 2e-4 m at every report time (the cell state is FP32 for the whole window; the
        # chamber's velocities in its 2 to 6 mm cell differ by up to 0.04 m/s), the same internal
        # step count and 2D continuity at 0.000 %. A tiered model is refused with a message.
        actual = run(args, root, "OMP", "METAL", window=True)
        assert_parity(actual, reference, "window", atol=2e-4, names=("Mesh2_face_depth",))
        assert actual["internal_steps"] == reference["internal_steps"], \
            (actual["internal_steps"], reference["internal_steps"])
        assert abs(actual["continuity"]) < 5e-4, actual["continuity"]
        run(args, root, "OMP", "METAL", window=True, tiers=4, terrace=True,
            refused="Metal surface window requires FULL_SWE, first order, one LTS tier and water "
                    "only; this model uses LTS_TIERS 4")
        # Without the switch, METAL runs the window for this model, and AUTO selects the same
        # window: byte-identical results and step counts.
        default = run(args, root, "OMP", "METAL", window=None)
        auto = run(args, root, "OMP", "AUTO", window=None)
        for name in ("Mesh2_face_depth", "Mesh2_face_vx", "Mesh2_face_vy", "link_flow"):
            np.testing.assert_array_equal(default[name], actual[name], err_msg=f"default {name}")
            np.testing.assert_array_equal(auto[name], actual[name], err_msg=f"AUTO {name}")
        assert default["internal_steps"] == auto["internal_steps"] == actual["internal_steps"]
        for momentum in ("LOCAL_INERTIAL", "FULL_SWE"):
            tiered = dict(tiers=4, momentum=momentum, terrace=True)
            reference = run(args, root, "OMP", "OMP", **tiered)
            actual = run(args, root, "OMP", "METAL", **tiered)
            # The draining film is thin, so FP32 differences show above 1e-5 (at most
            # 4.3e-5 on an M1 Max, 5.9e-5 with the CPU control). Giving every firing
            # the whole budget share instead moves depths 7e-3 m and velocities 6e-2 m/s.
            # The network is left out: its weir turns erratic late in this case, and a
            # 1e-7 THETA change on the double host moves its link flows by 2e-3 m3/s.
            assert_parity(actual, reference, f"LTS_TIERS 4 {momentum}", atol=2e-4,
                          names=("Mesh2_face_depth", "Mesh2_face_vx", "Mesh2_face_vy"))
        # Outside the window's scope AUTO never starts the worker (run() checks no Metal domain).
        run(args, root, "OMP", "AUTO", window=None, tiers=4, terrace=True)
    print(f"PASS 1D, 2D and coupled FV face routing and hydraulic parity, single and multiple "
          f"LTS tiers, the single-tier surface window, by default and under AUTO "
          f"({args.operator})")


if __name__ == "__main__":
    main()

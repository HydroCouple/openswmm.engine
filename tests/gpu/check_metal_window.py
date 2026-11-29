"""Check the Metal worker's surface window mode against the protocol in FaceProtocol.hpp.

The driver speaks the protocol on its own, over a socketpair, from the table below (which must
agree with kWindowArrays): hello, init, zero-length windows, reset, the refusals and the
contract errors, a version mismatch, and a clean exit. With --hidden-only it checks instead that
the worker exits 77 when no Metal GPU is visible.

    python check_metal_window.py --worker <openswmm_metal_faces or openswmm_faces_cpu_control>
"""
import argparse
import os
import socket
import struct
import subprocess
from pathlib import Path

SURFACE_WINDOW = 0x53574632 + 3
VERSION = 1
INIT, WINDOW, RESET = 1, 2, 3
OK, REFUSED, BAD_REQUEST = 0, 1, 2
F32, I32 = 1, 2
G_INIT, G_WINDOW, G_OPTIONAL, G_RESET, G_RESULT = 1, 2, 4, 8, 16
NO_METAL_DEVICE = 77

SIZES = ("n_cells", "n_faces", "n_vertices", "n_csr", "n_walls", "n_bc_slots", "n_bc_runs",
         "n_points", "n_point_groups", "n_head_cells", "n_stencil", "n_nodes")
EXTENTS = {
    "cells": lambda s: s["n_cells"], "cells_plus_one": lambda s: s["n_cells"] + 1,
    "cell_slots": lambda s: 4 * s["n_cells"], "cell_vertices": lambda s: 4 * s["n_cells"],
    "faces": lambda s: s["n_faces"], "csr": lambda s: s["n_csr"],
    "vertices_plus_one": lambda s: s["n_vertices"] + 1, "walls": lambda s: s["n_walls"],
    "bc_slots": lambda s: s["n_bc_slots"], "bc_runs_plus_one": lambda s: s["n_bc_runs"] + 1,
    "points": lambda s: s["n_points"], "points_x3": lambda s: 3 * s["n_points"],
    "points_x5": lambda s: 5 * s["n_points"],
    "point_groups_plus_one": lambda s: s["n_point_groups"] + 1,
    "head_cells": lambda s: s["n_head_cells"], "stencil": lambda s: s["n_stencil"],
    "nodes": lambda s: s["n_nodes"],
}
# (name, groups, type, extent), in wire-id order: FaceProtocol.hpp kWindowArrays.
ARRAYS = [
    ("cell_area", G_INIT, F32, "cells"), ("cell_vertex_z", G_INIT, F32, "cell_vertices"),
    ("cell_nv", G_INIT, I32, "cells"), ("cell_lpos", G_INIT, F32, "cells"),
    ("cell_manning_n", G_INIT, F32, "cells"),
    ("face_cl", G_INIT, I32, "faces"), ("face_cr", G_INIT, I32, "faces"),
    ("face_xi", G_INIT, F32, "faces"), ("face_nx", G_INIT, F32, "faces"),
    ("face_ny", G_INIT, F32, "faces"), ("cell_ptr", G_INIT, I32, "cells_plus_one"),
    ("cell_edge", G_INIT, I32, "csr"), ("cell_sign", G_INIT, F32, "csr"),
    ("slot_length", G_INIT, F32, "cell_slots"), ("slot_nx", G_INIT, F32, "cell_slots"),
    ("slot_ny", G_INIT, F32, "cell_slots"), ("wall_ptr", G_INIT, I32, "cells_plus_one"),
    ("wall_slot", G_INIT, I32, "walls"),
    ("bc_cell", G_INIT, I32, "bc_slots"), ("bc_slot", G_INIT, I32, "bc_slots"),
    ("bc_run_ptr", G_INIT, I32, "bc_runs_plus_one"),
    ("cp_cell", G_INIT, I32, "points"), ("cp_vertex", G_INIT, I32, "points"),
    ("cp_node", G_INIT, I32, "points"), ("cp_law", G_INIT, I32, "points"),
    ("cp_eq", G_INIT, I32, "points"), ("cp_head_b", G_INIT, I32, "points"),
    ("cp_head_e", G_INIT, I32, "points"), ("cp_cd", G_INIT, F32, "points"),
    ("cp_area", G_INIT, F32, "points"), ("cp_geo", G_INIT, F32, "points_x3"),
    ("cp_coef", G_INIT, F32, "points_x5"), ("head_cells", G_INIT, I32, "head_cells"),
    ("cp_group_ptr", G_INIT, I32, "point_groups_plus_one"),
    ("cp_group_item", G_INIT, I32, "points"), ("vs_ptr", G_INIT, I32, "vertices_plus_one"),
    ("vs_idx", G_INIT, I32, "stencil"),
    ("node_invert", G_INIT, F32, "nodes"), ("node_full_depth", G_INIT, F32, "nodes"),
    ("node_full_volume", G_INIT, F32, "nodes"),
    ("volume", G_WINDOW | G_RESET, F32, "cells"), ("eta", G_WINDOW | G_RESET, F32, "cells"),
    ("qx", G_WINDOW | G_RESET, F32, "cells"), ("qy", G_WINDOW | G_RESET, F32, "cells"),
    ("pin_t0", G_INIT | G_WINDOW | G_OPTIONAL, I32, "cells"),
    ("rain", G_WINDOW, F32, "cells"), ("evaporation", G_WINDOW, F32, "cells"),
    ("coupling", G_WINDOW, F32, "cells"), ("infiltration", G_WINDOW, F32, "cells"),
    ("bc_type", G_WINDOW, I32, "bc_slots"), ("bc_slope", G_WINDOW, F32, "bc_slots"),
    ("bc_head", G_WINDOW, F32, "bc_slots"), ("bc_flow", G_WINDOW, F32, "bc_slots"),
    ("bc_conv", G_WINDOW, F32, "bc_slots"), ("node_head", G_WINDOW, F32, "nodes"),
    ("node_depth", G_WINDOW, F32, "nodes"), ("node_volume", G_WINDOW, F32, "nodes"),
    ("node_pond_area", G_WINDOW, F32, "nodes"),
    ("conveyance", G_INIT | G_WINDOW | G_OPTIONAL, F32, "faces"),
    ("dvolume", G_RESULT, F32, "cells"), ("qx_out", G_RESULT, F32, "cells"),
    ("qy_out", G_RESULT, F32, "cells"), ("face_q", G_RESULT, F32, "faces"),
    ("active", G_RESULT, I32, "cells"), ("bc_accum", G_RESULT, F32, "bc_slots"),
    ("exchange", G_RESULT, F32, "points"), ("bc_in", G_RESULT, F32, "bc_slots"),
    ("bc_out", G_RESULT, F32, "bc_slots"), ("bc_requested", G_RESULT, F32, "bc_slots"),
    ("bc_last_flow", G_RESULT, F32, "bc_slots"), ("bc_last_dt", G_RESULT, F32, "bc_slots"),
    ("evap_applied", G_RESULT, F32, "cells"), ("infil_applied", G_RESULT, F32, "cells"),
    ("coupling_applied", G_RESULT, F32, "cells"),
]
ID = {name: i for i, (name, *_) in enumerate(ARRAYS)}

# Two triangles on a 1 m square, a boundary run of two slots, one coupling point, one node.
MESH = dict(n_cells=2, n_faces=5, n_vertices=4, n_csr=6, n_walls=2, n_bc_slots=2, n_bc_runs=1,
            n_points=1, n_point_groups=1, n_head_cells=2, n_stencil=3, n_nodes=1)
SCOPE = dict(momentum=0, order=1, tiers=1, features=0, vfr_closure=1, front_rebuild=1)
OPTIONS = (0.001, 0.5, 10.0, 0.003, 0.8, 0.01, 1.0, 1.0)
# Values whose bits a float round trip would not keep if anything but a copy touched them:
# negative zero, the smallest subnormal, the largest finite float and a plain value.
Q_BITS = [(0x80000000, 0x00000001), (0x7F7FFFFF, 0x3E4CCCCD)]


def recv_exact(sock, n):
    data = b""
    while len(data) < n:
        chunk = sock.recv(n - len(data))
        if not chunk:
            raise EOFError(f"worker closed the socket with {n - len(data)} bytes outstanding")
        data += chunk
    return data


def array_block(name, sizes, count=None, words=None):
    _, _, kind, extent = ARRAYS[ID[name]]
    n = EXTENTS[extent](sizes) if count is None else count
    if words is None:
        words = [(i * 2654435761 + ID[name]) & 0x3FFFFFFF for i in range(n)]
    return struct.pack("<IIQ", ID[name], kind, n) + struct.pack(f"<{n}I", *words)


def init_message(sizes=MESH, scope=SCOPE, override=None, skip=()):
    head = struct.pack("<18I8d", *(sizes[k] for k in SIZES), scope["momentum"], scope["order"],
                       scope["tiers"], scope["features"], scope["vfr_closure"],
                       scope["front_rebuild"], *OPTIONS)
    names = [n for n, g, *_ in ARRAYS if g & G_INIT and n not in skip]
    blocks = [override.get(n) or array_block(n, sizes) for n in names] if override else \
        [array_block(n, sizes) for n in names]
    return struct.pack("<4I", INIT, VERSION, len(blocks), OK) + head + b"".join(blocks)


def window_message(t0, t1, cycles, extra=(), skip=(), q=None, version=VERSION):
    head = struct.pack("<4diI", t0, t1, t0, 300.0, cycles, 0)
    names = [n for n, g, *_ in ARRAYS if g & G_WINDOW and not g & G_OPTIONAL and n not in skip]
    blocks = []
    for n in list(names) + list(extra):
        words = None
        if q is not None and n in ("qx", "qy"):
            words = [pair[0 if n == "qx" else 1] for pair in q]
        blocks.append(array_block(n, MESH, words=words))
    return struct.pack("<4I", WINDOW, version, len(blocks), OK) + head + b"".join(blocks)


def reset_message(cycles):
    names = [n for n, g, *_ in ARRAYS if g & G_RESET]
    blocks = [array_block(n, MESH) for n in names]
    return struct.pack("<4I", RESET, VERSION, len(blocks), OK) + struct.pack("<iI", cycles, 0) + \
        b"".join(blocks)


def response(sock, op):
    rop, version, n_arrays, status = struct.unpack("<4I", recv_exact(sock, 16))
    assert (rop, version) == (op, VERSION), (rop, version)
    if status != OK:
        assert n_arrays == 0
        return status, recv_exact(sock, 256).split(b"\0", 1)[0].decode(), None, None
    result, arrays = None, {}
    if op == WINDOW:
        result = struct.unpack("<3d3Q2iIi", recv_exact(sock, 64))
        for _ in range(n_arrays):
            aid, kind, count = struct.unpack("<IIQ", recv_exact(sock, 16))
            assert kind == ARRAYS[aid][2], (ARRAYS[aid][0], kind)
            arrays[ARRAYS[aid][0]] = list(struct.unpack(f"<{count}I", recv_exact(sock, 4 * count)))
    else:
        assert n_arrays == 0
    return status, None, result, arrays


def expect_error(sock, message, op, status, text):
    sock.sendall(message)
    got_status, got_text, _, _ = response(sock, op)
    assert (got_status, got_text) == (status, text), (got_status, got_text)
    print(f"PASS {['', 'init', 'window', 'reset'][op]} -> {got_text}")


def spawn(worker, env=None):
    parent, child = socket.socketpair()
    proc = subprocess.Popen([str(worker), "surface-window"], stdin=child.fileno(),
                            stderr=subprocess.PIPE, env=env)
    child.close()
    return parent, proc


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--worker", required=True, type=lambda v: Path(v).resolve())
    parser.add_argument("--hidden-only", action="store_true",
                        help="Require exit 77 with the GPU hidden (ACPP_VISIBILITY_MASK=omp)")
    args = parser.parse_args()

    if args.hidden_only:
        sock, proc = spawn(args.worker, dict(os.environ, ACPP_VISIBILITY_MASK="omp"))
        assert sock.recv(1) == b"", "the worker sent a hello with the GPU hidden"
        err = proc.communicate(timeout=120)[1].decode()
        assert proc.returncode == NO_METAL_DEVICE, (proc.returncode, err)
        print(f"PASS hidden GPU: exit {proc.returncode}")
        return

    sock, proc = spawn(args.worker)
    op, device = struct.unpack("<I128s", recv_exact(sock, 132))
    assert op == SURFACE_WINDOW, hex(op)
    name = device.split(b"\0", 1)[0].decode()
    print(f"PASS hello: surface-window on {name}")

    expect_error(sock, window_message(0.0, 0.0, 1000), WINDOW, BAD_REQUEST,
                 "window request before init")
    sock.sendall(init_message())
    assert response(sock, INIT)[0] == OK
    print("PASS init")
    expect_error(sock, init_message(override={"cell_area": array_block("cell_area", MESH, 3)}),
                 INIT, BAD_REQUEST, "array cell_area has 3 elements; the init's sizes give 2")
    expect_error(sock, init_message(skip=("vs_idx",)), INIT, BAD_REQUEST,
                 "init request lacks array vs_idx")
    expect_error(sock, init_message(scope=dict(SCOPE, momentum=1, order=2, tiers=4, features=16)),
                 INIT, REFUSED,
                 "Metal surface window requires FULL_SWE, first order, one LTS tier and water "
                 "only; this model uses MOMENTUM_EQUATION LOCAL_INERTIAL, RECONSTRUCTION_ORDER 2, "
                 "LTS_TIERS 4, ADVECTION YES")
    expect_error(sock, init_message(scope=dict(SCOPE, features=1 | 2 | 4 | 8)), INIT, REFUSED,
                 "Metal surface window requires FULL_SWE, first order, one LTS tier and water "
                 "only; this model uses pollutant transport rows, 2D groundwater, 2D heat, "
                 "momentum physics")

    # The refused and malformed inits changed nothing: the first init still serves windows.
    for extra in ((), ("conveyance", "pin_t0")):
        sock.sendall(window_message(3600.0, 3600.0, 7, extra=extra, q=Q_BITS))
        status, _, result, arrays = response(sock, WINDOW)
        assert status == OK
        t_end, last_dt, dt0, steps, substeps, passes, cycles, n_active, breach, bad = result
        assert (t_end, last_dt, steps, substeps, passes, cycles, n_active, breach, bad) == \
            (3600.0, 0.0, 0, 0, 0, 7, 0, 0, -1), result
        assert list(arrays) == [n for n, g, *_ in ARRAYS if g & G_RESULT], list(arrays)
        assert arrays["qx_out"] == [p[0] for p in Q_BITS], arrays["qx_out"]
        assert arrays["qy_out"] == [p[1] for p in Q_BITS], arrays["qy_out"]
        for name, words in arrays.items():
            if name not in ("qx_out", "qy_out"):
                assert words == [0] * EXTENTS[ARRAYS[ID[name]][3]](MESH), name
        print(f"PASS zero-length window{' with ' + ', '.join(extra) if extra else ''}: "
              "dvolume 0, q returned bit for bit, ledgers 0")

    expect_error(sock, window_message(0.0, 1.0, 1000), WINDOW, BAD_REQUEST,
                 "this worker answers zero-length windows only")
    expect_error(sock, window_message(0.0, 0.0, 1000, skip=("rain",)), WINDOW, BAD_REQUEST,
                 "window request lacks array rain")
    expect_error(sock, window_message(0.0, 0.0, 1000, extra=("cell_area",)), WINDOW, BAD_REQUEST,
                 "array cell_area does not belong in a window request")
    expect_error(sock, window_message(0.0, 0.0, 1000, extra=("qx",)), WINDOW, BAD_REQUEST,
                 "array qx sent twice")
    sock.sendall(reset_message(1000))
    assert response(sock, RESET)[0] == OK
    print("PASS reset")
    expect_error(sock, window_message(0.0, 0.0, 1000, version=VERSION + 1), WINDOW, BAD_REQUEST,
                 f"surface window protocol version {VERSION + 1}; this worker speaks {VERSION}")
    assert sock.recv(1) == b"", "the worker kept the session after a version mismatch"
    sock.close()
    err = proc.communicate(timeout=120)[1].decode()
    assert proc.returncode == 0, (proc.returncode, err)
    assert "face_worker_complete windows=2 requests=14 domain=surface-window" in err, err
    print("PASS surface window protocol (worker exited 0: windows=2 requests=14)")


if __name__ == "__main__":
    main()

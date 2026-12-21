"""Particle tracking bindings: run over a synthetic 2D results file and read the trace back.

The results fixture (unit quads, depth 1 m, uniform flow, open boundaries) is written with
h5py into ``tests/_artifacts/particle_tracking`` so the files can be inspected afterwards.
"""
import math
import os

import numpy as np
import pytest

from openswmm.engine import (
    ParticleTracker, ParticleTrace, ParticleSettings, ParticleSchedule, ParticleSource,
    ArrivalTarget, ParticleDispersion, ParticleRelease, ParticleSourceKind, ParticleState,
    ParticleBalanceTerm, BadParamError, BadHandleError, BadIndexError, EngineError, ErrorCode,
)
from tests._paths import ARTIFACTS_DIR

h5py = pytest.importorskip("h5py")

pytestmark = pytest.mark.skipif(not ParticleTracker.available(),
                                reason="engine built without 2D HDF5 output")

ARTIFACTS = os.path.join(ARTIFACTS_DIR, "particle_tracking")


def write_results(path, nx, ny, u, frames, step_s, edge_flux=True):
    """nx x ny unit quads, CCW (v0 v1 v2 v3); edge e joins v[(e+1)%4], v[(e+2)%4], so the
    right edge (e = 0) carries +u and the left (e = 2) carries -u."""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    xs, ys = np.meshgrid(np.arange(nx + 1, dtype=float), np.arange(ny + 1, dtype=float))
    nc = nx * ny
    v0 = (np.arange(nx)[None, :] + (nx + 1) * np.arange(ny)[:, None]).ravel()
    nodes = np.stack([v0, v0 + 1, v0 + nx + 2, v0 + nx + 1], axis=1).astype(np.int32)
    flux = np.zeros((frames, nc, 4), dtype=np.float32)
    flux[:, :, 0] = u
    flux[:, :, 2] = -u
    with h5py.File(path, "w") as f:
        f["Mesh2_node_x"] = xs.ravel()
        f["Mesh2_node_y"] = ys.ravel()
        f["Mesh2_node_z"] = np.zeros(xs.size)
        faces = f.create_dataset("Mesh2_face_nodes", data=nodes)
        faces.attrs["start_index"] = np.bytes_("0")
        faces.attrs["_FillValue"] = np.int32(-1)
        f["Mesh2_face_nv"] = np.full(nc, 4, dtype=np.int8)
        t = f.create_dataset("time", data=45000 + np.arange(frames) * step_s / 86400.0)
        t.attrs["units"] = np.bytes_("days since 1899-12-30 00:00:00")
        f["Mesh2_face_depth"] = np.ones((frames, nc), dtype=np.float32)
        if edge_flux:
            f["Mesh2_edge_flux"] = flux
        f["Mesh2_face_mannings_n"] = np.full(nc, 0.03)
        crs = f.create_dataset("crs", data=np.int32(0))
        crs.attrs["model_crs"] = np.bytes_("EPSG:32617")
        crs.attrs["metres_per_model_unit"] = 1.0
    return path


@pytest.fixture(scope="module")
def uniform_results():
    return write_results(os.path.join(ARTIFACTS, "uniform_results.h5"), 20, 10, 0.5, 11, 4.0)


def test_defaults_and_info(uniform_results):
    settings = ParticleTracker.default_settings()
    assert settings == ParticleSettings()
    assert settings.dispersion is ParticleDispersion.CONSTANT
    assert ParticleTracker.default_schedule() == ParticleSchedule()
    with ParticleTracker(uniform_results) as tracker:
        info = tracker.info
        assert (info.cell_count, info.triangle_count, info.vertex_count) == (200, 400, 231)
        assert info.frame_count == 11
        assert info.has_edge_flux and info.has_mannings_n
        assert not info.has_eddy_viscosity and not info.has_coupling_flux
        assert info.duration_s == pytest.approx(40)
        assert info.time_origin_days == 45000
        assert info.extent == (0, 0, 20, 10)
        assert tracker.locate(1.5, 5.5)[1] == 101
        assert tracker.locate(-1, 5.5) == (-1, -1)
        assert tracker.run_info is None
        assert tracker.sources == () and tracker.targets == ()
    with pytest.raises(BadHandleError):
        tracker.info


def test_run_and_read_back(uniform_results):
    trace_path = os.path.join(ARTIFACTS, "uniform_results.ptrace-1.h5")
    if os.path.exists(trace_path):
        os.remove(trace_path)
    with ParticleTracker(uniform_results) as tracker:
        assert ParticleTracker.default_path(uniform_results) == trace_path
        tracker.settings = ParticleSettings(seed=42)
        assert tracker.settings.seed == 42
        tracker.schedule = ParticleSchedule(mass=2, particle_count=500)
        assert tracker.schedule.particle_count == 500
        with pytest.raises(BadParamError):
            tracker.run()  # no sources
        tracker.add_source(ParticleSource(ParticleSourceKind.POINT, ((1.5, 5.5),), source_id=7))
        with pytest.raises(BadIndexError):
            tracker.add_source(ParticleSource(ParticleSourceKind.CELL, cell=200))
        with pytest.raises(ValueError):
            tracker.add_source(ParticleSource(ParticleSourceKind.SEGMENT, ((0, 0),)))
        column = [15 + 20 * j for j in range(10)]
        tracker.add_target("column 15", column)
        with pytest.raises(BadIndexError):
            tracker.add_target("bad", [200])
        assert tracker.targets == (ArrivalTarget("column 15", tuple(column)),)
        calls = []
        info = tracker.run(progress=lambda fraction, stage: calls.append((fraction, stage)))
        assert info is tracker.run_info
        assert info.output_path == trace_path
        assert calls and calls[-1][0] == 1 and all(isinstance(c[1], str) for c in calls)
        assert [c[0] for c in calls] == sorted(c[0] for c in calls)
        assert info.output_frames == 11 and info.particle_count == 500
        assert info.unplaced == 0 and info.target_count == 1
        assert info.balance.released == pytest.approx(2)
        assert info.balance.exited_boundary == pytest.approx(2)
        assert info.balance.active == pytest.approx(0)
        assert info.released[0].source_id == 7 and info.released[0].particles == 500
        assert sum(e.mass for e in info.boundary_exits) == pytest.approx(2)
        assert info.coupling_exits == ()
        assert ParticleTracker.default_path(uniform_results).endswith(".ptrace-2.h5")

    with pytest.raises(BadParamError):
        ParticleTrace(uniform_results)  # a results file is not a trace
    with ParticleTrace(trace_path) as trace:
        ti = trace.info
        assert ti.format_version == 1
        assert ti.results_path == os.path.abspath(uniform_results)
        assert ti.crs == "EPSG:32617"
        assert (ti.results_frames, ti.cell_count, ti.frame_count) == (11, 200, 11)
        assert (ti.source_count, ti.target_count, ti.particle_count) == (1, 1, 500)
        assert ti.unplaced == 0 and ti.held_warnings == 0 and ti.has_arrival_mass
        assert ti.extent == (0, 0, 20, 10)
        assert ti.range_mass == pytest.approx((2 / 500, 2 / 500))
        assert ti.range_speed[1] == pytest.approx(0.5)
        assert ti.range_concentration[1] == pytest.approx(2)
        assert ti.results_size > 0 and ti.results_modified_ms > 0
        assert trace.settings.seed == 42
        assert trace.schedule == ParticleSchedule(mass=2, particle_count=500)
        assert trace.sources == (ParticleSource(ParticleSourceKind.POINT, ((1.5, 5.5),), 7),)
        assert trace.targets == (ArrivalTarget("column 15", tuple(column)),)
        assert trace.released[0].mass == pytest.approx(2)
        days = trace.times_days
        assert days.dtype == np.float64 and days.shape == (11,)
        assert days[0] == 45000 and days[10] == pytest.approx(45000 + 40 / 86400)
        assert list(trace.result_frames) == list(range(11))
        # Frame 0 is published before the first release; after one 4 s step the pulse sits
        # at x = 3.5 in cell 103.
        assert trace.frame_size(0) == 0 and trace.frame_size(1) == 500
        frame = trace.read_frame(1)
        assert len(frame) == 500 and frame.result_frame == 1
        assert np.all(frame.state == ParticleState.ACTIVE) and np.all(frame.source == 7)
        assert np.all(frame.cell == 103)
        assert frame.x == pytest.approx(np.full(500, 3.5), abs=1e-6)
        assert frame.age_s == pytest.approx(np.full(500, 4.0), abs=1e-6)
        assert frame.mass == pytest.approx(np.full(500, 2 / 500))
        assert len(trace.read_frame(10)) == 0
        with pytest.raises(BadIndexError):
            trace.read_frame(11)
        c = trace.concentration(1)
        assert c.dtype == np.float32 and c.shape == (200,)
        assert c[103] == pytest.approx(2) and c.sum() == pytest.approx(2)
        balance = trace.balance()
        assert balance.shape == (11, 7)
        assert balance[1, ParticleBalanceTerm.RELEASED] == pytest.approx(2)
        assert balance[10, ParticleBalanceTerm.EXITED_BOUNDARY] == pytest.approx(2)
        exits = trace.boundary_exits()
        assert sum(e.mass for e in exits) == pytest.approx(2)
        assert all(0 <= e.edge <= 2 for e in exits)
        assert trace.coupling_exits() == ()
        first, mass = trace.arrivals(0)
        assert first.shape == (500,) and mass.shape == (500,)
        assert np.all(np.isfinite(first)) and np.all((first >= 24) & (first <= 32))
        assert mass == pytest.approx(np.full(500, 2 / 500), abs=1e-6)
        with pytest.raises(BadIndexError):
            trace.arrivals(1)


def test_cancel_refusals_and_polygon_sources():
    results = write_results(os.path.join(ARTIFACTS, "polygon_results.h5"), 8, 8, 0.25, 6, 4.0)
    cancelled = os.path.join(ARTIFACTS, "polygon_results.cancelled.h5")
    with ParticleTracker(results) as tracker:
        tracker.add_source(ParticleSource(ParticleSourceKind.POLYGON,
                                          ((1, 1), (3, 1), (3, 3), (1, 3)), source_id=3))
        tracker.add_source(ParticleSource(ParticleSourceKind.CELL, cell=36, source_id=4, weight=1))
        tracker.schedule = ParticleSchedule(ParticleRelease.CONSTANT, duration_s=8,
                                            rate_per_s=0.5, particle_count=200)
        tracker.settings = ParticleSettings(dispersion=ParticleDispersion.EDDY_VISCOSITY)
        with pytest.raises(BadParamError, match="eddy viscosity"):
            tracker.run(cancelled)
        tracker.settings = ParticleSettings(dispersion=ParticleDispersion.ELDER)
        with pytest.raises(ValueError):
            tracker.settings = ParticleSettings(courant=0)
        with pytest.raises(EngineError) as excinfo:
            tracker.run(cancelled, progress=lambda fraction, stage: True)
        assert excinfo.value.code == ErrorCode.CANCELLED
        assert not os.path.exists(cancelled)

        class Boom(RuntimeError):
            pass

        def explode(fraction, stage):
            raise Boom("stop")

        with pytest.raises(Boom):
            tracker.run(cancelled, progress=explode)
        assert not os.path.exists(cancelled)
        trace_path = os.path.join(ARTIFACTS, "polygon_results.ptrace-1.h5")
        if os.path.exists(trace_path):
            os.remove(trace_path)
        info = tracker.run()
        assert info.output_path == trace_path
        assert [r.source_id for r in info.released] == [3, 4]
        assert sum(r.particles for r in info.released) == 200
        assert info.balance.released == pytest.approx(4)
    with ParticleTrace(trace_path) as trace:
        sources = trace.sources
        assert sources[0].kind is ParticleSourceKind.POLYGON
        assert sources[0].points == ((1, 1), (3, 1), (3, 3), (1, 3))
        assert sources[1] == ParticleSource(ParticleSourceKind.CELL, (), 4, 36, 1.0)
        assert trace.settings.dispersion is ParticleDispersion.ELDER
        assert trace.schedule.mode is ParticleRelease.CONSTANT
        assert trace.info.target_count == 0 and not trace.info.has_arrival_mass
        with pytest.raises(BadIndexError):
            trace.arrivals(0)


def test_results_without_edge_flux_are_refused():
    results = write_results(os.path.join(ARTIFACTS, "no_flux_results.h5"), 4, 4, 0.25, 3, 4.0,
                            edge_flux=False)
    with ParticleTracker(results) as tracker:
        assert not tracker.info.has_edge_flux
        tracker.add_source(ParticleSource(points=((2, 2),)))
        with pytest.raises(BadParamError, match="Mesh2_edge_flux"):
            tracker.run()
    assert not os.path.exists(os.path.join(ARTIFACTS, "no_flux_results.ptrace-1.h5"))


def test_bad_paths():
    with pytest.raises(EngineError):
        ParticleTracker(os.path.join(ARTIFACTS, "missing.h5"))
    with pytest.raises(EngineError):
        ParticleTrace(os.path.join(ARTIFACTS, "missing.h5"))
    with pytest.raises(ValueError):
        ParticleTracker("bad\0path")

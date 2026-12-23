# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Caleb Buahin
"""Particle tracking on saved 2D results, and the trace files it writes.

A post-processor over a closed 2D HDF5 result file: particles released from
point, segment, triangle, cell or polygon sources follow the saved edge fluxes
(RT0 reconstruction) with a random-walk dispersion, strand in dry cells, leave
through outflow boundary edges and 1D coupling, decay and expire. Each run
writes one sidecar trace file ``<results stem>.ptrace-<n>.h5`` that
:class:`ParticleTrace` reads back. Positions are the results file's stored
coordinates (SI metres); times are seconds since the first result frame, or days
since 1899-12-30 where named so. Runs are reproducible for a given seed.
"""
from dataclasses import dataclass
import os
import numpy as np
cimport numpy as np
from libc.stdint cimport uint64_t
from libcpp.vector cimport vector
from ._enums import (ErrorCode, ParticleDispersion, ParticleRelease, ParticleSourceKind,
                     ParticleState, ParticleBalanceTerm)
from ._exceptions import BadHandleError, raise_for_code

cdef extern from "openswmm/engine/openswmm_particle_tracking.h" nogil:
    ctypedef void* SWMM_ParticleTracker
    ctypedef void* SWMM_ParticleTrace
    ctypedef int (*SWMM_ParticleProgress)(double, const char*, void*) noexcept
    ctypedef struct SWMM_ParticleSettings:
        double dry_depth_m
        int dispersion
        double longitudinal_m2s
        double transverse_m2s
        double elder_longitudinal
        double elder_transverse
        double schmidt
        double fischer_width_m
        double fischer_transverse
        double courant
        double diffusion_number
        int max_substeps
        double decay_rate_per_s
        int decay_while_stranded
        double max_life_s
        double max_step_s
        int output_stride
        uint64_t seed
    ctypedef struct SWMM_ParticleSchedule:
        int mode
        double start_s
        double duration_s
        double mass
        double rate_per_s
        int particle_count
    ctypedef struct SWMM_ParticleSource:
        int kind
        int source_id
        int cell
        double weight
        double x[3]
        double y[3]
    ctypedef struct SWMM_ParticleResultsInfo:
        int cell_count
        int triangle_count
        int vertex_count
        int frame_count
        int has_edge_flux
        int has_mannings_n
        int has_eddy_viscosity
        int has_coupling_flux
        double time_origin_days
        double duration_s
        double metres_per_model_unit
        double extent[4]
    ctypedef struct SWMM_ParticleRunInfo:
        int output_frames
        int particle_count
        int unplaced
        int held_warnings
        int released_count
        int boundary_exit_count
        int coupling_exit_count
        int target_count
        double balance[7]
    ctypedef struct SWMM_ParticleTraceInfo:
        int format_version
        int results_frames
        int cell_count
        int frame_count
        int source_count
        int target_count
        int released_count
        int particle_count
        int unplaced
        int held_warnings
        int has_extent
        int has_arrival_mass
        double metres_per_model_unit
        double time_origin_days
        double results_size
        double results_modified_ms
        double extent[4]
        double range_age[2]
        double range_mass[2]
        double range_speed[2]
        double range_depth[2]
        double range_concentration[2]
    ctypedef struct SWMM_ParticleRecord:
        int id
        int source
        int state
        int cell
        double x
        double y
        double age_s
        double mass
        double speed_mps
        double depth_m
    int swmm_ptrack_available()
    const char* swmm_ptrack_error()
    void swmm_ptrack_default_settings(SWMM_ParticleSettings*)
    void swmm_ptrack_default_schedule(SWMM_ParticleSchedule*)
    int swmm_ptrack_default_path(const char*, char*, size_t, size_t*)
    int swmm_ptrack_open(const char*, SWMM_ParticleTracker*)
    void swmm_ptrack_close(SWMM_ParticleTracker)
    int swmm_ptrack_get_info(SWMM_ParticleTracker, SWMM_ParticleResultsInfo*)
    int swmm_ptrack_set_settings(SWMM_ParticleTracker, const SWMM_ParticleSettings*)
    int swmm_ptrack_get_settings(SWMM_ParticleTracker, SWMM_ParticleSettings*)
    int swmm_ptrack_set_schedule(SWMM_ParticleTracker, const SWMM_ParticleSchedule*)
    int swmm_ptrack_get_schedule(SWMM_ParticleTracker, SWMM_ParticleSchedule*)
    int swmm_ptrack_add_source(SWMM_ParticleTracker, const SWMM_ParticleSource*, const double*, int)
    int swmm_ptrack_clear_sources(SWMM_ParticleTracker)
    int swmm_ptrack_add_target(SWMM_ParticleTracker, const char*, const int*, int)
    int swmm_ptrack_clear_targets(SWMM_ParticleTracker)
    int swmm_ptrack_locate(SWMM_ParticleTracker, double, double, int*, int*)
    int swmm_ptrack_run(SWMM_ParticleTracker, const char*, SWMM_ParticleProgress, void*)
    int swmm_ptrack_get_run_info(SWMM_ParticleTracker, SWMM_ParticleRunInfo*)
    int swmm_ptrack_output_path(SWMM_ParticleTracker, char*, size_t, size_t*)
    int swmm_ptrack_get_boundary_exits(SWMM_ParticleTracker, int*, int*, double*, int)
    int swmm_ptrack_get_coupling_exits(SWMM_ParticleTracker, int*, double*, int)
    int swmm_ptrack_get_released(SWMM_ParticleTracker, int*, int*, double*, int)
    int swmm_ptrace_open(const char*, SWMM_ParticleTrace*)
    void swmm_ptrace_close(SWMM_ParticleTrace)
    int swmm_ptrace_get_info(SWMM_ParticleTrace, SWMM_ParticleTraceInfo*)
    int swmm_ptrace_results_path(SWMM_ParticleTrace, char*, size_t, size_t*)
    int swmm_ptrace_crs(SWMM_ParticleTrace, char*, size_t, size_t*)
    int swmm_ptrace_get_settings(SWMM_ParticleTrace, SWMM_ParticleSettings*)
    int swmm_ptrace_get_schedule(SWMM_ParticleTrace, SWMM_ParticleSchedule*)
    int swmm_ptrace_get_source(SWMM_ParticleTrace, int, SWMM_ParticleSource*, double*, int, int*)
    int swmm_ptrace_get_target(SWMM_ParticleTrace, int, char*, size_t, size_t*, int*, int, int*)
    int swmm_ptrace_get_released(SWMM_ParticleTrace, int*, int*, double*, int)
    int swmm_ptrace_times(SWMM_ParticleTrace, double*, int)
    int swmm_ptrace_result_frames(SWMM_ParticleTrace, int*, int)
    int swmm_ptrace_frame_size(SWMM_ParticleTrace, int, int*)
    int swmm_ptrace_read_frame(SWMM_ParticleTrace, int, SWMM_ParticleRecord*, int, int*)
    int swmm_ptrace_read_concentration(SWMM_ParticleTrace, int, float*, int)
    int swmm_ptrace_read_balance(SWMM_ParticleTrace, double*, int)
    int swmm_ptrace_read_boundary_exits(SWMM_ParticleTrace, int*, int*, double*, int, int*)
    int swmm_ptrace_read_coupling_exits(SWMM_ParticleTrace, int*, double*, int, int*)
    int swmm_ptrace_read_arrivals(SWMM_ParticleTrace, int, float*, float*, int)


cdef void _ptrack_check(int status) except *:
    if status:
        raise_for_code(status, (<bytes>swmm_ptrack_error()).decode('utf-8', 'replace'))


cdef bytes _path_bytes(path):
    cdef bytes encoded = os.fsencode(path)
    if b'\0' in encoded:
        raise ValueError('Embedded NUL in path')
    return encoded


cdef int _progress(double fraction, const char* stage, void* user) noexcept with gil:
    context = <object>user
    try:
        return 1 if context[0](fraction, stage.decode('utf-8') if stage != NULL else '') else 0
    except BaseException as exc:
        # Never let Python exceptions escape through the native callback ABI.
        context[1] = exc
        return 1


# ---------------------------------------------------------------------------
# Records

@dataclass(frozen=True)
class ParticleSettings:
    """Tracker numerics in SI units; ``ParticleTracker.default_settings()`` gives the defaults.

    ``dispersion`` selects the model: CONSTANT uses ``longitudinal_m2s`` and
    ``transverse_m2s``; ELDER and FISCHER need Manning's n in the results; EDDY_VISCOSITY
    needs the saved eddy viscosity. Zero ``max_life_s`` means no expiry and zero
    ``max_step_s`` means one step per result frame.
    """
    dry_depth_m: float = 0.001
    dispersion: ParticleDispersion = ParticleDispersion.CONSTANT
    longitudinal_m2s: float = 0.0
    transverse_m2s: float = 0.0
    elder_longitudinal: float = 5.93
    elder_transverse: float = 0.15
    schmidt: float = 1.0
    fischer_width_m: float = 10.0
    fischer_transverse: float = 0.6
    courant: float = 0.25
    diffusion_number: float = 0.1
    max_substeps: int = 100000
    decay_rate_per_s: float = 0.0
    decay_while_stranded: bool = True
    max_life_s: float = 0.0
    max_step_s: float = 0.0
    output_stride: int = 1
    seed: int = 1


@dataclass(frozen=True)
class ParticleSchedule:
    """Release schedule: a PULSE of ``mass`` over ``duration_s`` (0 = instantaneous) or a
    CONSTANT ``rate_per_s`` over ``duration_s``, starting ``start_s`` after the first frame."""
    mode: ParticleRelease = ParticleRelease.PULSE
    start_s: float = 0.0
    duration_s: float = 0.0
    mass: float = 1.0
    rate_per_s: float = 0.0
    particle_count: int = 1000


@dataclass(frozen=True)
class ParticleSource:
    """One release geometry element in stored coordinates.

    ``points`` holds ``((x, y), ...)``: one for POINT, two for SEGMENT, three for TRIANGLE,
    the ring (3+) for POLYGON and none for CELL, which names ``cell``. ``weight`` is the share
    of particles and mass; 0 uses the geometric measure (1, length or area).
    """
    kind: ParticleSourceKind = ParticleSourceKind.POINT
    points: tuple = ()
    source_id: int = 0
    cell: int = -1
    weight: float = 0.0


@dataclass(frozen=True)
class ArrivalTarget:
    """A named set of cells whose first reach each particle records."""
    name: str = ''
    cells: tuple = ()


@dataclass(frozen=True)
class ParticleResultsInfo:
    """What an opened 2D results file offers the tracker."""
    cell_count: int
    triangle_count: int
    vertex_count: int
    frame_count: int
    has_edge_flux: bool
    has_mannings_n: bool
    has_eddy_viscosity: bool
    has_coupling_flux: bool
    time_origin_days: float
    duration_s: float
    metres_per_model_unit: float
    extent: tuple


@dataclass(frozen=True)
class ParticleBalance:
    """Mass balance terms (the columns of the balance table)."""
    released: float = 0.0
    active: float = 0.0
    stranded: float = 0.0
    exited_boundary: float = 0.0
    exited_1d: float = 0.0
    decayed: float = 0.0
    expired: float = 0.0


@dataclass(frozen=True)
class ReleaseTotal:
    """Particles and mass one source id placed over a run."""
    source_id: int
    particles: int
    mass: float


@dataclass(frozen=True)
class BoundaryExit:
    """Mass that left through one outflow boundary edge (display triangle, local edge)."""
    triangle: int
    edge: int
    mass: float


@dataclass(frozen=True)
class CouplingExit:
    """Mass removed into the 1D network from one cell."""
    cell: int
    mass: float


@dataclass(frozen=True)
class ParticleRunInfo:
    """Summary of a finished run and the trace file it wrote."""
    output_path: str
    output_frames: int
    particle_count: int
    unplaced: int
    held_warnings: int
    target_count: int
    balance: ParticleBalance
    released: tuple
    boundary_exits: tuple
    coupling_exits: tuple


@dataclass(frozen=True)
class ParticleTraceInfo:
    """Header of a trace file. Ranges are whole-run ``(min, max)`` per particle field."""
    format_version: int
    results_path: str
    crs: str
    results_frames: int
    cell_count: int
    frame_count: int
    source_count: int
    target_count: int
    particle_count: int
    unplaced: int
    held_warnings: int
    has_arrival_mass: bool
    metres_per_model_unit: float
    time_origin_days: float
    results_size: int
    results_modified_ms: int
    extent: tuple
    range_age: tuple
    range_mass: tuple
    range_speed: tuple
    range_depth: tuple
    range_concentration: tuple


@dataclass(frozen=True)
class ParticleFrame:
    """The active and stranded particles stored for one output frame, as parallel arrays."""
    time_days: float
    result_frame: int
    id: np.ndarray
    source: np.ndarray
    state: np.ndarray
    cell: np.ndarray
    x: np.ndarray
    y: np.ndarray
    age_s: np.ndarray
    mass: np.ndarray
    speed_mps: np.ndarray
    depth_m: np.ndarray

    def __len__(self):
        return int(self.id.shape[0])


cdef object _settings(const SWMM_ParticleSettings& c):
    return ParticleSettings(
        c.dry_depth_m, ParticleDispersion(c.dispersion), c.longitudinal_m2s, c.transverse_m2s,
        c.elder_longitudinal, c.elder_transverse, c.schmidt, c.fischer_width_m,
        c.fischer_transverse, c.courant, c.diffusion_number, c.max_substeps,
        c.decay_rate_per_s, bool(c.decay_while_stranded), c.max_life_s, c.max_step_s,
        c.output_stride, int(c.seed))


cdef SWMM_ParticleSettings _settings_c(object s) except *:
    cdef SWMM_ParticleSettings c
    c.dry_depth_m = s.dry_depth_m
    c.dispersion = int(ParticleDispersion(s.dispersion))
    c.longitudinal_m2s = s.longitudinal_m2s
    c.transverse_m2s = s.transverse_m2s
    c.elder_longitudinal = s.elder_longitudinal
    c.elder_transverse = s.elder_transverse
    c.schmidt = s.schmidt
    c.fischer_width_m = s.fischer_width_m
    c.fischer_transverse = s.fischer_transverse
    c.courant = s.courant
    c.diffusion_number = s.diffusion_number
    c.max_substeps = s.max_substeps
    c.decay_rate_per_s = s.decay_rate_per_s
    c.decay_while_stranded = 1 if s.decay_while_stranded else 0
    c.max_life_s = s.max_life_s
    c.max_step_s = s.max_step_s
    c.output_stride = s.output_stride
    seed = int(s.seed)
    if not 0 <= seed < (1 << 64):
        raise ValueError('seed must fit an unsigned 64-bit integer')
    c.seed = seed
    return c


cdef object _schedule(const SWMM_ParticleSchedule& c):
    return ParticleSchedule(ParticleRelease(c.mode), c.start_s, c.duration_s, c.mass,
                            c.rate_per_s, c.particle_count)


cdef SWMM_ParticleSchedule _schedule_c(object r) except *:
    cdef SWMM_ParticleSchedule c
    c.mode = int(ParticleRelease(r.mode))
    c.start_s = r.start_s
    c.duration_s = r.duration_s
    c.mass = r.mass
    c.rate_per_s = r.rate_per_s
    c.particle_count = r.particle_count
    return c


cdef object _source(const SWMM_ParticleSource& c, object ring):
    kind = ParticleSourceKind(c.kind)
    if kind == ParticleSourceKind.POLYGON:
        points = tuple(ring)
    elif kind == ParticleSourceKind.CELL:
        points = ()
    else:
        n = 1 if kind == ParticleSourceKind.POINT else 2 if kind == ParticleSourceKind.SEGMENT else 3
        # A plain loop: a generator would capture the const struct in a closure.
        pts = []
        for k in range(n):
            pts.append((c.x[k], c.y[k]))
        points = tuple(pts)
    return ParticleSource(kind, points, c.source_id, c.cell, c.weight)


cdef object _balance(const double* b):
    return ParticleBalance(b[0], b[1], b[2], b[3], b[4], b[5], b[6])


cdef str _ptrack_text(int (*fn)(void*, char*, size_t, size_t*) noexcept nogil, void* handle):
    cdef size_t required = 0
    cdef vector[char] buffer
    _ptrack_check(fn(handle, NULL, 0, &required))
    buffer.resize(required)
    _ptrack_check(fn(handle, buffer.data(), required, &required))
    return (<bytes>buffer.data()).decode('utf-8', 'replace')


# ---------------------------------------------------------------------------
# Tracker

cdef class ParticleTracker:
    """A tracking job over one saved 2D results file.

    Configure ``settings``, ``schedule``, sources and targets, then :meth:`run`. The handle
    is used by one thread at a time; ``run`` releases the GIL and calls ``progress`` on the
    calling thread. Supports the context-manager protocol.
    """
    cdef SWMM_ParticleTracker _handle
    cdef bint _busy
    cdef object _path, _sources, _targets, _run_info

    def __init__(self, results_path):
        cdef bytes encoded = _path_bytes(results_path)
        if self._handle != NULL:
            raise RuntimeError('ParticleTracker is already initialized')
        self._path = os.fspath(results_path)
        self._sources = []
        self._targets = []
        self._run_info = None
        _ptrack_check(swmm_ptrack_open(encoded, &self._handle))

    @staticmethod
    def available():
        """Whether the linked engine was built with the 2D HDF5 result backend."""
        return bool(swmm_ptrack_available())

    @staticmethod
    def default_settings():
        """The native default settings."""
        cdef SWMM_ParticleSettings c
        swmm_ptrack_default_settings(&c)
        return _settings(c)

    @staticmethod
    def default_schedule():
        """The native default schedule: an instantaneous unit pulse of 1000 particles."""
        cdef SWMM_ParticleSchedule c
        swmm_ptrack_default_schedule(&c)
        return _schedule(c)

    @staticmethod
    def default_path(results_path):
        """First unused ``<results stem>.ptrace-<n>.h5`` beside ``results_path``."""
        cdef bytes encoded = _path_bytes(results_path)
        cdef size_t required = 0
        cdef vector[char] buffer
        _ptrack_check(swmm_ptrack_default_path(encoded, NULL, 0, &required))
        buffer.resize(required)
        _ptrack_check(swmm_ptrack_default_path(encoded, buffer.data(), required, &required))
        return os.fsdecode(<bytes>buffer.data())

    cdef SWMM_ParticleTracker _h(self) except NULL:
        if self._busy:
            raise RuntimeError('ParticleTracker is in use by another operation')
        if self._handle == NULL:
            raise BadHandleError(ErrorCode.BADHANDLE, 'ParticleTracker is closed')
        return self._handle

    def close(self):
        """Release the results file; repeated closes are harmless."""
        if self._busy:
            raise RuntimeError('ParticleTracker is in use by another operation')
        if self._handle != NULL:
            swmm_ptrack_close(self._handle)
            self._handle = NULL

    def __dealloc__(self):
        if self._handle != NULL:
            swmm_ptrack_close(self._handle)

    def __enter__(self):
        self._h()
        return self

    def __exit__(self, *args):
        self.close()
        return False

    @property
    def path(self):
        """The results file this tracker reads."""
        return self._path

    @property
    def info(self):
        """What the results file offers: counts, available datasets, time span, extent."""
        cdef SWMM_ParticleResultsInfo c
        _ptrack_check(swmm_ptrack_get_info(self._h(), &c))
        return ParticleResultsInfo(
            c.cell_count, c.triangle_count, c.vertex_count, c.frame_count,
            bool(c.has_edge_flux), bool(c.has_mannings_n), bool(c.has_eddy_viscosity),
            bool(c.has_coupling_flux), c.time_origin_days, c.duration_s,
            c.metres_per_model_unit, (c.extent[0], c.extent[1], c.extent[2], c.extent[3]))

    @property
    def settings(self):
        """Tracker numerics; assign a :class:`ParticleSettings` to replace them."""
        cdef SWMM_ParticleSettings c
        _ptrack_check(swmm_ptrack_get_settings(self._h(), &c))
        return _settings(c)

    @settings.setter
    def settings(self, value):
        cdef SWMM_ParticleSettings c = _settings_c(value)
        _ptrack_check(swmm_ptrack_set_settings(self._h(), &c))

    @property
    def schedule(self):
        """Release schedule; assign a :class:`ParticleSchedule` to replace it."""
        cdef SWMM_ParticleSchedule c
        _ptrack_check(swmm_ptrack_get_schedule(self._h(), &c))
        return _schedule(c)

    @schedule.setter
    def schedule(self, value):
        cdef SWMM_ParticleSchedule c = _schedule_c(value)
        _ptrack_check(swmm_ptrack_set_schedule(self._h(), &c))

    def add_source(self, source):
        """Append a :class:`ParticleSource`."""
        cdef SWMM_ParticleSource c
        cdef vector[double] ring
        cdef int k
        kind = ParticleSourceKind(source.kind)
        points = tuple((float(p[0]), float(p[1])) for p in source.points)
        c.kind = int(kind)
        c.source_id = source.source_id
        c.cell = source.cell
        c.weight = source.weight
        for k in range(3):
            c.x[k] = c.y[k] = 0
        if kind == ParticleSourceKind.POLYGON:
            for x, y in points:
                ring.push_back(x)
                ring.push_back(y)
        elif kind != ParticleSourceKind.CELL:
            needed = 1 if kind == ParticleSourceKind.POINT else 2 if kind == ParticleSourceKind.SEGMENT else 3
            if len(points) != needed:
                raise ValueError(f'{kind.name} source needs {needed} point(s)')
            for k, (x, y) in enumerate(points):
                c.x[k] = x
                c.y[k] = y
        _ptrack_check(swmm_ptrack_add_source(self._h(), &c, ring.data() if ring.size() else NULL,
                                     <int>(ring.size() // 2)))
        self._sources.append(ParticleSource(kind, points, source.source_id, source.cell,
                                            source.weight))

    @property
    def sources(self):
        """The release sources added so far."""
        self._h()
        return tuple(self._sources)

    def clear_sources(self):
        _ptrack_check(swmm_ptrack_clear_sources(self._h()))
        self._sources = []

    def add_target(self, name, cells):
        """Append an arrival target: a name and the file cells it covers."""
        cdef vector[int] c
        cdef bytes encoded = str(name).encode('utf-8')
        if b'\0' in encoded:
            raise ValueError('Target names cannot contain NUL characters')
        for cell in cells:
            c.push_back(cell)
        if c.empty():
            raise ValueError('A target needs at least one cell')
        _ptrack_check(swmm_ptrack_add_target(self._h(), encoded, c.data(), <int>c.size()))
        self._targets.append(ArrivalTarget(str(name), tuple(int(v) for v in cells)))

    @property
    def targets(self):
        """The arrival targets added so far."""
        self._h()
        return tuple(self._targets)

    def clear_targets(self):
        _ptrack_check(swmm_ptrack_clear_targets(self._h()))
        self._targets = []

    def locate(self, x, y):
        """``(display triangle, cell)`` holding a point, or ``(-1, -1)`` outside the mesh."""
        cdef int tri = -1, cell = -1
        _ptrack_check(swmm_ptrack_locate(self._h(), x, y, &tri, &cell))
        return tri, cell

    def run(self, output_path=None, *, progress=None):
        """Track the particles and write the trace file.

        ``output_path`` defaults to :meth:`default_path`. ``progress(fraction, stage)`` is
        called synchronously; returning true cancels the run (``EngineError`` with
        ``ErrorCode.CANCELLED``) and no file is left behind. A results file without edge
        fluxes, a dispersion model the file cannot feed, or no sources raise
        ``BadParamError``. Returns the :class:`ParticleRunInfo`, also kept as ``run_info``.
        """
        cdef bytes encoded
        cdef const char* path_ptr = NULL
        cdef SWMM_ParticleProgress callback = NULL
        cdef void* user = NULL
        cdef SWMM_ParticleTracker h = self._h()
        cdef int status
        if output_path is not None:
            encoded = _path_bytes(output_path)
            path_ptr = encoded
        if progress is not None and not callable(progress):
            raise TypeError('progress must be callable')
        context = [progress, None]
        if progress is not None:
            callback, user = _progress, <void*>context
        self._run_info = None
        self._busy = True
        try:
            with nogil:
                status = swmm_ptrack_run(h, path_ptr, callback, user)
        finally:
            self._busy = False
        if context[1] is not None:
            raise context[1]
        _ptrack_check(status)
        self._run_info = self._collect_run_info()
        return self._run_info

    cdef object _collect_run_info(self):
        cdef SWMM_ParticleRunInfo c
        cdef vector[int] ids, counts, tris, edges, cells
        cdef vector[double] masses
        cdef SWMM_ParticleTracker h = self._h()
        cdef int i
        _ptrack_check(swmm_ptrack_get_run_info(h, &c))
        ids.resize(c.released_count)
        counts.resize(c.released_count)
        masses.resize(c.released_count)
        _ptrack_check(swmm_ptrack_get_released(h, ids.data(), counts.data(), masses.data(),
                                       c.released_count))
        released = tuple(ReleaseTotal(ids[i], counts[i], masses[i])
                         for i in range(c.released_count))
        tris.resize(c.boundary_exit_count)
        edges.resize(c.boundary_exit_count)
        masses.resize(c.boundary_exit_count)
        _ptrack_check(swmm_ptrack_get_boundary_exits(h, tris.data(), edges.data(), masses.data(),
                                             c.boundary_exit_count))
        boundary = tuple(BoundaryExit(tris[i], edges[i], masses[i])
                         for i in range(c.boundary_exit_count))
        cells.resize(c.coupling_exit_count)
        masses.resize(c.coupling_exit_count)
        _ptrack_check(swmm_ptrack_get_coupling_exits(h, cells.data(), masses.data(),
                                             c.coupling_exit_count))
        coupling = tuple(CouplingExit(cells[i], masses[i]) for i in range(c.coupling_exit_count))
        return ParticleRunInfo(_ptrack_text(swmm_ptrack_output_path, h), c.output_frames,
                               c.particle_count, c.unplaced, c.held_warnings, c.target_count,
                               _balance(c.balance), released, boundary, coupling)

    @property
    def run_info(self):
        """Summary of the last successful run, or None."""
        return self._run_info


# ---------------------------------------------------------------------------
# Trace file reader

cdef class ParticleTrace:
    """Read a particle trace file (format version 1) written by :meth:`ParticleTracker.run`.

    Bulk data come back as NumPy arrays that own their memory. Supports the
    context-manager protocol.
    """
    cdef SWMM_ParticleTrace _handle
    cdef object _path

    def __init__(self, path):
        cdef bytes encoded = _path_bytes(path)
        if self._handle != NULL:
            raise RuntimeError('ParticleTrace is already initialized')
        self._path = os.fspath(path)
        _ptrack_check(swmm_ptrace_open(encoded, &self._handle))

    cdef SWMM_ParticleTrace _h(self) except NULL:
        if self._handle == NULL:
            raise BadHandleError(ErrorCode.BADHANDLE, 'ParticleTrace is closed')
        return self._handle

    def close(self):
        """Release the file; repeated closes are harmless."""
        if self._handle != NULL:
            swmm_ptrace_close(self._handle)
            self._handle = NULL

    def __dealloc__(self):
        if self._handle != NULL:
            swmm_ptrace_close(self._handle)

    def __enter__(self):
        self._h()
        return self

    def __exit__(self, *args):
        self.close()
        return False

    @property
    def path(self):
        return self._path

    @property
    def info(self):
        """The trace header."""
        cdef SWMM_ParticleTraceInfo c
        cdef SWMM_ParticleTrace h = self._h()
        _ptrack_check(swmm_ptrace_get_info(h, &c))
        return ParticleTraceInfo(
            c.format_version, _ptrack_text(swmm_ptrace_results_path, h), _ptrack_text(swmm_ptrace_crs, h),
            c.results_frames, c.cell_count, c.frame_count, c.source_count, c.target_count,
            c.particle_count, c.unplaced, c.held_warnings, bool(c.has_arrival_mass),
            c.metres_per_model_unit, c.time_origin_days, int(c.results_size),
            int(c.results_modified_ms),
            (c.extent[0], c.extent[1], c.extent[2], c.extent[3]) if c.has_extent else (),
            (c.range_age[0], c.range_age[1]), (c.range_mass[0], c.range_mass[1]),
            (c.range_speed[0], c.range_speed[1]), (c.range_depth[0], c.range_depth[1]),
            (c.range_concentration[0], c.range_concentration[1]))

    @property
    def settings(self):
        """The settings the trace was run with."""
        cdef SWMM_ParticleSettings c
        _ptrack_check(swmm_ptrace_get_settings(self._h(), &c))
        return _settings(c)

    @property
    def schedule(self):
        """The release schedule the trace was run with."""
        cdef SWMM_ParticleSchedule c
        _ptrack_check(swmm_ptrace_get_schedule(self._h(), &c))
        return _schedule(c)

    @property
    def sources(self):
        """The release sources as the user gave them."""
        cdef SWMM_ParticleTraceInfo info
        cdef SWMM_ParticleSource c
        cdef vector[double] ring
        cdef int i, k, count
        cdef SWMM_ParticleTrace h = self._h()
        _ptrack_check(swmm_ptrace_get_info(h, &info))
        out = []
        for i in range(info.source_count):
            count = 0
            _ptrack_check(swmm_ptrace_get_source(h, i, &c, NULL, 0, &count))
            ring.resize(2 * count)
            if count:
                _ptrack_check(swmm_ptrace_get_source(h, i, &c, ring.data(), count, &count))
            out.append(_source(c, [(ring[2 * k], ring[2 * k + 1]) for k in range(count)]))
        return tuple(out)

    @property
    def targets(self):
        """The arrival targets."""
        cdef SWMM_ParticleTraceInfo info
        cdef vector[char] name
        cdef vector[int] cells
        cdef size_t required = 0
        cdef int i, count = 0
        cdef SWMM_ParticleTrace h = self._h()
        _ptrack_check(swmm_ptrace_get_info(h, &info))
        out = []
        for i in range(info.target_count):
            _ptrack_check(swmm_ptrace_get_target(h, i, NULL, 0, &required, NULL, 0, &count))
            name.resize(required)
            cells.resize(count)
            _ptrack_check(swmm_ptrace_get_target(h, i, name.data(), required, &required,
                                         cells.data() if count else NULL, count, &count))
            out.append(ArrivalTarget((<bytes>name.data()).decode('utf-8', 'replace'),
                                     tuple(cells[k] for k in range(count))))
        return tuple(out)

    @property
    def released(self):
        """Particles and mass each source id placed."""
        cdef SWMM_ParticleTraceInfo info
        cdef vector[int] ids, counts
        cdef vector[double] masses
        cdef int i
        cdef SWMM_ParticleTrace h = self._h()
        _ptrack_check(swmm_ptrace_get_info(h, &info))
        ids.resize(info.released_count)
        counts.resize(info.released_count)
        masses.resize(info.released_count)
        _ptrack_check(swmm_ptrace_get_released(h, ids.data(), counts.data(), masses.data(),
                                       info.released_count))
        return tuple(ReleaseTotal(ids[i], counts[i], masses[i]) for i in range(info.released_count))

    @property
    def times_days(self):
        """Output frame times, days since 1899-12-30 (float64)."""
        cdef SWMM_ParticleTraceInfo info
        cdef SWMM_ParticleTrace h = self._h()
        _ptrack_check(swmm_ptrace_get_info(h, &info))
        values = np.empty(info.frame_count, dtype=np.float64)
        if info.frame_count:
            _ptrack_check(swmm_ptrace_times(h, <double*>np.PyArray_DATA(values), info.frame_count))
        return values

    @property
    def result_frames(self):
        """The results frame index each output frame was taken at (int32)."""
        cdef SWMM_ParticleTraceInfo info
        cdef SWMM_ParticleTrace h = self._h()
        _ptrack_check(swmm_ptrace_get_info(h, &info))
        values = np.empty(info.frame_count, dtype=np.int32)
        if info.frame_count:
            _ptrack_check(swmm_ptrace_result_frames(h, <int*>np.PyArray_DATA(values), info.frame_count))
        return values

    def frame_size(self, frame):
        """Particle records stored for an output frame."""
        cdef int count = 0
        _ptrack_check(swmm_ptrace_frame_size(self._h(), frame, &count))
        return count

    def read_frame(self, frame):
        """The particles of one output frame as a :class:`ParticleFrame`."""
        cdef vector[SWMM_ParticleRecord] records
        cdef int count = 0, i
        cdef SWMM_ParticleTrace h = self._h()
        _ptrack_check(swmm_ptrace_frame_size(h, frame, &count))
        records.resize(count)
        _ptrack_check(swmm_ptrace_read_frame(h, frame, records.data() if count else NULL, count, &count))
        ids = np.empty(count, dtype=np.int64)
        source = np.empty(count, dtype=np.int32)
        state = np.empty(count, dtype=np.int32)
        cell = np.empty(count, dtype=np.int32)
        x = np.empty(count, dtype=np.float64)
        y = np.empty(count, dtype=np.float64)
        age = np.empty(count, dtype=np.float64)
        mass = np.empty(count, dtype=np.float64)
        speed = np.empty(count, dtype=np.float64)
        depth = np.empty(count, dtype=np.float64)
        cdef long long[::1] ids_v = ids
        cdef int[::1] source_v = source, state_v = state, cell_v = cell
        cdef double[::1] x_v = x, y_v = y, age_v = age, mass_v = mass, speed_v = speed, depth_v = depth
        for i in range(count):
            ids_v[i] = records[i].id
            source_v[i] = records[i].source
            state_v[i] = records[i].state
            cell_v[i] = records[i].cell
            x_v[i] = records[i].x
            y_v[i] = records[i].y
            age_v[i] = records[i].age_s
            mass_v[i] = records[i].mass
            speed_v[i] = records[i].speed_mps
            depth_v[i] = records[i].depth_m
        days = self.times_days
        frames = self.result_frames
        return ParticleFrame(float(days[frame]), int(frames[frame]), ids, source, state, cell,
                             x, y, age, mass, speed, depth)

    def concentration(self, frame):
        """Concentration per cell for one output frame (float32, mass per m3 of water)."""
        cdef SWMM_ParticleTraceInfo info
        cdef SWMM_ParticleTrace h = self._h()
        _ptrack_check(swmm_ptrace_get_info(h, &info))
        values = np.empty(info.cell_count, dtype=np.float32)
        if info.cell_count:
            _ptrack_check(swmm_ptrace_read_concentration(h, frame, <float*>np.PyArray_DATA(values),
                                                 info.cell_count))
        return values

    def balance(self):
        """Mass balance table, ``(frame_count, 7)`` float64; columns follow ParticleBalanceTerm."""
        cdef SWMM_ParticleTraceInfo info
        cdef SWMM_ParticleTrace h = self._h()
        _ptrack_check(swmm_ptrace_get_info(h, &info))
        values = np.empty((info.frame_count, 7), dtype=np.float64)
        if info.frame_count:
            _ptrack_check(swmm_ptrace_read_balance(h, <double*>np.PyArray_DATA(values), values.size))
        return values

    def boundary_exits(self):
        """Mass that left through each outflow boundary edge."""
        cdef vector[int] tris, edges
        cdef vector[double] masses
        cdef int count = 0, i
        cdef SWMM_ParticleTrace h = self._h()
        _ptrack_check(swmm_ptrace_read_boundary_exits(h, NULL, NULL, NULL, 0, &count))
        tris.resize(count)
        edges.resize(count)
        masses.resize(count)
        if count:
            _ptrack_check(swmm_ptrace_read_boundary_exits(h, tris.data(), edges.data(), masses.data(),
                                                  count, &count))
        return tuple(BoundaryExit(tris[i], edges[i], masses[i]) for i in range(count))

    def coupling_exits(self):
        """Mass removed into the 1D network per cell."""
        cdef vector[int] cells
        cdef vector[double] masses
        cdef int count = 0, i
        cdef SWMM_ParticleTrace h = self._h()
        _ptrack_check(swmm_ptrace_read_coupling_exits(h, NULL, NULL, 0, &count))
        cells.resize(count)
        masses.resize(count)
        if count:
            _ptrack_check(swmm_ptrace_read_coupling_exits(h, cells.data(), masses.data(), count, &count))
        return tuple(CouplingExit(cells[i], masses[i]) for i in range(count))

    def arrivals(self, target):
        """``(first_arrival_s, mass)`` per particle for one target (float32, NaN = never).

        ``mass`` is None for a trace written before the arrival mass table existed.
        """
        cdef SWMM_ParticleTraceInfo info
        cdef SWMM_ParticleTrace h = self._h()
        cdef float* mass_ptr = NULL
        _ptrack_check(swmm_ptrace_get_info(h, &info))
        first = np.empty(info.particle_count, dtype=np.float32)
        mass = np.empty(info.particle_count, dtype=np.float32) if info.has_arrival_mass else None
        if mass is not None:
            mass_ptr = <float*>np.PyArray_DATA(mass)
        if info.particle_count:
            _ptrack_check(swmm_ptrace_read_arrivals(h, target, <float*>np.PyArray_DATA(first), mass_ptr,
                                            info.particle_count))
        else:
            _ptrack_check(swmm_ptrace_read_arrivals(h, target, NULL, NULL, 0))
        return first, mass

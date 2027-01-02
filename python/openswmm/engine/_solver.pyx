# SPDX-License-Identifier: Apache-2.0
#
# Copyright 2026 Caleb Buahin
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""
Engine lifecycle (Pythonic v1 surface)
======================================

:author: Caleb Buahin
:copyright: Copyright (c) 2026 Caleb Buahin
:license: Apache-2.0

The :class:`Solver` class is the entry point for running, inspecting, and
editing a SWMM model from Python.

Compared to the pre-v1 surface:

* Lifecycle methods (:meth:`open`, :meth:`initialize`, :meth:`start`,
  :meth:`end`, :meth:`report`, :meth:`close`) **raise** on failure instead
  of returning an integer code. :meth:`step` / :meth:`stride` return a
  :class:`datetime.timedelta` (``timedelta(0)`` once the simulation ends).
* :attr:`Solver.state` returns an :class:`EngineState` enum value.
* :attr:`Solver.elapsed` and :attr:`Solver.routing_step` return
  :class:`datetime.timedelta`. :attr:`Solver.current_datetime`,
  :attr:`Solver.start_datetime`, :attr:`Solver.end_datetime`, and
  :attr:`Solver.report_start_datetime` return :class:`datetime.datetime`.
* :meth:`Solver.steps` and :meth:`Solver.until` provide explicit iteration
  helpers; bare ``iter(solver)`` is intentionally not provided.
* :attr:`Solver.options`, :attr:`Solver.userflags`, :attr:`Solver.events`
  are view objects (``MutableMapping`` / ``MutableSequence``) that replace
  the prior free-floating ``get_option`` / ``userflag_*`` / ``events_*``
  methods.
* :attr:`Solver.nodes`, :attr:`Solver.links`, ... are lazy collection
  accessors. In P1 they return the existing collection classes; full
  wrapper-object treatment lands in P2-P8.
* :attr:`Solver.surface2d` is the lazy :class:`Surface2D` view over the
  2D overland-flow mesh (check :attr:`Surface2D.is_active` before use).

.. code-block:: python

    from datetime import timedelta
    from pathlib import Path
    from openswmm.engine import Solver, EngineState

    with Solver(Path("model.inp"), Path("model.rpt"), Path("model.out")) as s:
        print(s.start_datetime, s.routing_step)
        for elapsed in s.steps():
            if elapsed >= timedelta(hours=24):
                break
"""

# cython: language_level=3

import os
from collections.abc import MutableMapping, MutableSequence
from datetime import datetime, timedelta
from typing import Iterator, NamedTuple, Optional, Union

from ._common cimport *
from ._dates import datetime_to_oadate, oadate_to_datetime
from ._enums import EngineState, FlowUnits, ErrorCode

# Canonical EngineError hierarchy lives in :mod:`_exceptions`. Re-exported for
# both intra-module raises and backward-compatible imports.
from ._exceptions import (
    EngineError,
    BadHandleError,
    BadIndexError,
    BadParamError,
    LifecycleError,
    HotStartError,
    PluginError,
    FileError,
    ParseError,
    NumericalError,
    CRSError,
    DependencyError,
    StaleObjectError,
)


# =============================================================================
# Helpers
# =============================================================================

_SECONDS_PER_DAY = 86400.0


class BackendInfo(NamedTuple):
    """Whether a compute backend is usable on this machine; from :func:`backend_info`."""
    usable: bool
    device_name: str
    device_mem_bytes: int
    reason: str


class GpuDevice(NamedTuple):
    """One device a GPU backend's plugin can run on; from :func:`gpu_devices`."""
    index: int
    usable: bool
    name: str
    mem_bytes: int
    compute: str
    pci_bus_id: str
    reason: str


class InputError(NamedTuple):
    """One error recorded while opening a model, with the input row it was found at.

    ``section`` is the ``[SECTION]`` name without brackets and ``line`` the 1-based file line;
    both are empty (``""`` and 0) for an error not tied to a row of an ``.inp`` file.
    """
    message: str
    section: str
    line: int


def backend_info(solver, backend: str) -> BackendInfo:
    """Whether a compute backend is installed and usable on this machine, without a model.

    *solver* is a :class:`BackendSolver` (or its integer value); *backend* is a name as written
    in an input file: ``"CPU"``, ``"AUTO"``, ``"OMP"``, ``"CUDA"``, ``"HIP"`` or ``"SYCL"``.
    Returns a :class:`BackendInfo`: ``usable``, ``device_name``, ``device_mem_bytes`` (0 when
    unknown) and ``reason`` (empty when usable). A model that asks for an unusable backend still
    runs on the CPU solver.
    """
    cdef SWMM_BackendInfo info
    cdef bytes name = str(backend).encode("utf-8")
    _check(swmm_backend_info(int(solver), name, &info))
    return BackendInfo(
        info.usable != 0,
        (<bytes>info.device_name).decode("utf-8", "replace"),
        int(info.device_mem_bytes),
        (<bytes>info.reason).decode("utf-8", "replace"),
    )


def gpu_set_device(int index) -> None:
    """Choose the GPU device this process's device backends (CUDA, HIP, SYCL) run on.

    The choice belongs to the process, not to a model: a device backend starts once per process
    on one device, so a choice made after one has started takes effect only after a restart. The
    ``OPENSWMM_GPU_DEVICE`` environment variable, when set to a whole number, overrides it.

    :param index: Device index as :func:`gpu_devices` numbers them, or -1 for each backend's
        default (its first device).
    :raises EngineError: For an index below -1.
    """
    _check(swmm_gpu_set_device(index))


def gpu_device() -> int:
    """The GPU device index this process asks for: ``OPENSWMM_GPU_DEVICE`` when set, else the
    value of :func:`gpu_set_device`, else -1 (each backend's first device)."""
    cdef int index = -1
    _check(swmm_gpu_get_device(&index))
    return index


def gpu_devices(str backend) -> list:
    """The devices a backend's plugin sees, without starting its parallel runtime.

    :param backend: ``"OMP"``, ``"CUDA"``, ``"HIP"`` or ``"SYCL"``, in any case. OMP has one
        device, the CPU.
    :returns: One :class:`GpuDevice` per device; empty when the plugin is not installed, was
        built for another engine or sees none (:func:`backend_info` gives the reason).
    :raises EngineError: For another backend name.
    """
    cdef bytes b = backend.encode("utf-8")
    cdef SWMM_GpuDeviceInfo info
    cdef int n = 0, i
    _check(swmm_gpu_device_count(b, &n))
    out = []
    for i in range(n):
        _check(swmm_gpu_device_info(b, i, &info))
        out.append(GpuDevice(
            i, info.usable != 0,
            (<bytes>info.name).decode("utf-8", "replace"),
            int(info.mem_bytes),
            (<bytes>info.compute).decode("utf-8", "replace"),
            (<bytes>info.pci_bus_id).decode("utf-8", "replace"),
            (<bytes>info.reason).decode("utf-8", "replace")))
    return out


def gpu_active_device(str backend) -> int:
    """The device index a backend's plugin runs on in this process, or -1 when no run has
    started the backend yet (or it is not installed).

    :param backend: ``"OMP"``, ``"CUDA"``, ``"HIP"`` or ``"SYCL"``, in any case.
    :raises EngineError: For another backend name.
    """
    cdef bytes b = backend.encode("utf-8")
    cdef int index = -1
    _check(swmm_gpu_active_device(b, &index))
    return index


def abi_tag() -> str:
    """Return the immutable C ABI identity of the engine loaded by these bindings.

    Compare it with a native host's engine identity before sharing handles.
    This query creates no solver and is valid before opening a model.
    The wheel's ``openswmm/engine/_abi.json`` records its expected build identity.
    """
    return swmm_engine_abi_tag().decode("utf-8")


def compatibility_key() -> str:
    """Return the stable compatibility key of the engine loaded by these bindings.

    The key is ``openswmm-engine-compat/1:<api>:<toolchain>``. The text before the
    last colon is the API piece: the public headers and the optional modules that
    change the exported API, the same on every platform. The text after it is the
    toolchain piece: platform, processor, pointer size, C++ ABI and C++ library.
    The key stays the same from one engine version to the next until one of those
    changes, so it is what a separately shipped native component is matched on.
    Plugin loading still compares :func:`abi_tag`.
    ``compatibility_key().rpartition(":")`` splits the two pieces.
    This query creates no solver and is valid before opening a model.
    The wheel's ``openswmm/engine/_abi.json`` records the same key.
    """
    return swmm_engine_compatibility_key().decode("utf-8")


def plugin_search_path_add(directory) -> None:
    """Add *directory* to the search path for file-format (I/O) plugin libraries.

    An engine looks for plugin libraries beside its own library, then in each folder
    of the ``OPENSWMM_PLUGIN_PATH`` environment variable, then in each folder added
    here, in the order added. A ``[PLUGINS]`` row or a file-format option can then
    name a plugin found there by its ID or ``id:version``, so the model holds no
    path. A plugin beside the engine keeps its bare ID when a searched folder holds
    another with the same ID.

    The list belongs to the process and is read when an engine is created, so call
    this before creating the :class:`Solver` that should see the folder. The search
    loads every shared library in a folder to read its plugin information: add only
    folders whose contents you trust. Adding a folder twice keeps one entry.

    :param directory: An existing folder.
    :raises BadParamError: *directory* is empty or is not a folder.
    """
    cdef bytes b = os.fspath(directory).encode("utf-8")
    _check(swmm_plugin_search_path_add(b))

#: Registered id of the built-in GeoPackage model writer/reader plugin. Pass to
#: :meth:`Solver.write_with_plugin` (or use :meth:`Solver.write_geopackage`).
GEOPACKAGE_PLUGIN_ID = "org.hydrocouple.openswmm.plugins.geopackage"


def _path_to_str(p) -> str:
    """Accept ``str``, ``os.PathLike``, or ``None``; return a ``str`` (empty
    when input is None). Used to support :class:`pathlib.Path` arguments."""
    if p is None:
        return ""
    return os.fspath(p)


cdef extern from "openswmm/engine/openswmm_engine.h":
    int swmm_engine_advance_to(SWMM_Engine, double, double*) nogil
    int swmm_engine_get_elapsed_seconds(SWMM_Engine, double*) nogil

cdef inline double _td_to_days(object td):
    """Convert a :class:`timedelta` (or numeric) to decimal days."""
    if isinstance(td, timedelta):
        return td.total_seconds() / _SECONDS_PER_DAY
    return float(td) / _SECONDS_PER_DAY  # accept raw seconds as a courtesy


cdef inline object _days_to_td(double days):
    """Convert decimal days to a :class:`timedelta`."""
    return timedelta(seconds=days * _SECONDS_PER_DAY)


# =============================================================================
# C trampolines for step callbacks
# =============================================================================

cdef extern from "openswmm/engine/openswmm_engine.h":
    ctypedef void (*SWMM_PhaseCallback)(SWMM_Engine, int, double, double, void*) noexcept
    int swmm_set_phase_callback(SWMM_Engine, SWMM_PhaseCallback, void*)

cdef void _phase_trampoline(SWMM_Engine engine, int phase, double start,
                            double end, void* user_data) noexcept with gil:
    (<object>user_data)(phase, start, end)

cdef void _step_begin_trampoline(SWMM_Engine engine, double sim_time,
                                  double dt, void* user_data) noexcept with gil:
    (<object>user_data)(sim_time, dt)


cdef void _step_end_trampoline(SWMM_Engine engine, double sim_time,
                                double dt, void* user_data) noexcept with gil:
    (<object>user_data)(sim_time, dt)


cdef void _progress_trampoline(void* engine, double elapsed_frac,
                               double sim_time, void* user_data) noexcept with gil:
    # A callback that returns False asks the run to stop at the next step.
    if (<object>user_data)(elapsed_frac) is False:
        swmm_engine_request_cancel(<SWMM_Engine>engine)


cdef void _warning_trampoline(SWMM_Engine engine, int code, const char* msg,
                               void* user_data) noexcept with gil:
    cdef bytes b = msg if msg is not NULL else b""
    (<object>user_data)(code, b.decode("utf-8", "replace"))


# =============================================================================
# Solver
# =============================================================================

from threading import get_ident

from ._access import NativeAccess, Callback, register_owner, _owners

cdef class Solver:
    """SWMM engine lifecycle and entry point to every domain accessor.

    :param inp: Path to the SWMM input file (``.inp``). Accepts ``str``,
        :class:`pathlib.Path`, or any :class:`os.PathLike`.
    :param rpt: Path for the report file (``.rpt``). ``None`` skips
        reporting.
    :param out: Path for the binary output file (``.out``). ``None`` skips.
    :param plugin_lib: Optional path to a plugin shared library, loaded
        before parsing.

    The Solver supports the context manager protocol; in the typical case
    the only code you write is the simulation loop:

    .. code-block:: python

        from datetime import timedelta
        from openswmm.engine import Solver, EngineState

        with Solver("model.inp", "model.rpt", "model.out") as s:
            for elapsed in s.steps():
                if elapsed >= timedelta(hours=24):
                    break

    On entry the solver runs ``open → initialize → start``; on exit it runs
    ``end → report → close → destroy``. Any non-zero return from the C API
    raises an :class:`EngineError` subclass (see :doc:`/guide/error_handling`).
    """

    def __init__(self,
                 inp="",
                 rpt=None,
                 out=None,
                 *,
                 plugin_lib: Optional[Union[str, "os.PathLike"]] = None):
        self._access = NativeAccess()
        self._inp = _path_to_str(inp)
        self._rpt = _path_to_str(rpt)
        self._out = _path_to_str(out)
        self._elapsed = 0.0
        self._handle = NULL
        self._borrowed = False
        self._step_begin_cb = None
        self._step_end_cb = None
        self._warning_cb = None
        self._progress_cb = None
        self._phase_cb = None
        self._split_cb = None
        self._material_transport_cb = None
        self._material_peer = None
        self._options = None
        self._userflags = None
        self._events_view = None
        self._nodes = None
        self._links = None
        self._subcatchments = None
        self._aquifers = None
        self._snowpacks = None
        self._gages = None
        self._pollutants = None
        self._tables = None
        self._patterns = None
        self._inflows = None
        self._controls = None
        self._forcing = None
        self._climate = None
        self._infrastructure = None
        self._spatial = None
        self._quality = None
        self._initial_quality = None
        self._reactions = None
        self._heat = None
        self._water_age = None
        self._process_components = None
        self._statistics = None
        self._mass_balance = None
        self._editor = None
        self._hotstart = None
        self._surface2d = None
        self._generation = 0
        # Stash the plugin_lib for ``open()`` to consume. We don't pass it to
        # __init__ purely for symmetry with the v0 surface (which took it via
        # ``open(plugin_lib=...)``) — both call shapes are now supported.
        self._plugin_lib = _path_to_str(plugin_lib) if plugin_lib else None

    # Non-cdef attribute — declared here, not in the pxd, so Python attribute
    # assignment works inside __init__. Cython lets us mix cdef and pure-Python
    # attributes on a cdef class as long as the class declares __dict__.
    # (We rely on the default behaviour — cdef classes without `cdef dict` get
    #  __slots__-like semantics, so this lives as a Python attribute via
    #  __init__-side __dict__ activation if we needed it; in practice we use
    #  the explicit cdef slot _plugin_lib instead. Declared inline below.)

    @staticmethod
    def from_handle(address, *, bint owns=False):
        """Wrap an engine that a host created, such as an application embedding Python.

        :param address: The host's ``SWMM_Engine`` pointer as an integer.
        :param owns: ``False`` (default) borrows the engine. The solver reads
            and edits the host's model, but the host keeps its lifecycle and
            its callbacks: ``create``, ``set_lenient_open``, the ``open``
            calls, ``initialize``, ``start``, ``advance_to`` (also through
            ``coupling``), ``step``, ``stride``, ``end``, ``report``,
            ``destroy``, ``split.evaluate``, ``checkpoints.start_session`` and
            ``checkpoints.restore``, the runoff interface calls, the ``with``
            block and every callback setter raise :class:`LifecycleError`.
            :meth:`close` only lets go of the engine. ``True`` takes
            ownership: the solver runs and destroys it like an engine it
            created.
        :returns: A :class:`Solver` usable only on the calling thread; any
            other thread gets :class:`LifecycleError`.
        :raises BadHandleError: If ``address`` is null.
        :raises LifecycleError: If another live Python object already holds
            this engine.

        The host must call :meth:`close` on the borrowing thread before it
        closes, destroys or replaces the engine. That bumps
        :attr:`generation`, so nodes, links and other views taken from the
        solver go stale. Garbage collection never destroys a borrowed engine.
        """
        if not isinstance(address, int) or isinstance(address, bool):
            raise TypeError("address must be an int")
        if address <= 0:
            raise BadHandleError(ErrorCode.BADHANDLE, "Engine address is null")
        existing = _owners.get(address)
        if existing is not None:
            if isinstance(existing, Solver):  # without its thread check
                held = (<Solver>existing)._handle == <SWMM_Engine><size_t>address
            else:
                try:
                    held = existing.handle == address
                except BadHandleError:
                    held = False
                except LifecycleError:  # in use on another thread
                    held = True
            if held:
                raise LifecycleError(ErrorCode.LIFECYCLE,
                                     "This engine already has a Python owner; use it, "
                                     "or close() it before wrapping the engine again")
        cdef Solver solver = Solver()
        solver._handle = <SWMM_Engine><size_t>address
        solver._borrowed = not owns
        solver._access.thread = get_ident()
        register_owner(solver, address)
        return solver

    def _refuse_borrowed(self, str what) -> None:
        """Raise LifecycleError when the host owns this engine's lifecycle and callbacks."""
        if self._borrowed:
            raise LifecycleError(ErrorCode.LIFECYCLE,
                                 f"{what} is refused on a borrowed engine: its host owns the "
                                 "lifecycle and the callbacks; close() lets go of it")

    # ------------------------------------------------------------------
    # Lifecycle — raise on failure, no integer return codes
    # ------------------------------------------------------------------

    def create(self) -> None:
        """Allocate the engine handle. Usually called implicitly by
        :meth:`open` or the context manager."""
        self._refuse_borrowed("create()")
        self._access.require_idle()
        if self._handle != NULL:
            return
        self._handle = swmm_engine_create()
        if self._handle == NULL:
            raise MemoryError("Failed to allocate SWMM engine handle")

    def set_lenient_open(self, bint on=True) -> None:
        """Enable or disable permissive ("lenient") open on this engine.

        When enabled, a subsequent :meth:`open` records post-parse validation
        errors (undefined objects, missing curves, bad references) but still
        leaves the engine ``OPENED`` with all parsed objects intact and
        editable, instead of failing. This is intended for editor/GUI loads
        that must show as much of a broken model as possible; the accumulated
        errors are then readable via :attr:`open_errors`. Hard reader failures
        still fail the open. The default is strict. Running a model still needs
        a fresh, strict open.

        :param on: ``True`` to enable lenient open, ``False`` for strict.
        :raises EngineError: If the engine handle cannot be allocated.
        """
        self._refuse_borrowed("set_lenient_open()")
        if self._handle == NULL:
            self.create()
        swmm_engine_set_lenient_open(<SWMM_Engine><size_t>self.handle, 1 if on else 0)

    def open(self,
             plugin_lib: Optional[Union[str, "os.PathLike"]] = None) -> None:
        """Open the input file; transition to ``OPENED``.

        :param plugin_lib: Override the ``plugin_lib`` passed to
            :meth:`__init__`. Pass ``None`` to use the constructor value.
        :raises EngineError: On C API failure (specific subclass per code).
        """
        self._refuse_borrowed("open()")
        self._access.require_idle()
        if self._handle == NULL:
            self.create()
        cdef bytes b_inp = self._inp.encode('utf-8')
        cdef bytes b_rpt = self._rpt.encode('utf-8')
        cdef bytes b_out = self._out.encode('utf-8')
        cdef bytes b_plugin
        cdef const char* c_plugin = NULL
        resolved_plugin = (
            _path_to_str(plugin_lib) if plugin_lib else self._plugin_lib
        )
        if resolved_plugin:
            b_plugin = resolved_plugin.encode('utf-8')
            c_plugin = b_plugin
        with self._operation():
            rc = swmm_engine_open(<SWMM_Engine><size_t>self.handle, b_inp, b_rpt, b_out, c_plugin)
        self._generation += 1
        self._surface2d = None
        self._access.raise_callback_error()
        _check_engine(rc, self._handle)

    def open_metadata(self) -> None:
        """Parse configured metadata without runtime plugins or output files.

        Existing model, species and option accessors inspect the parsed model.
        Close and open normally before initializing a simulation.
        """
        self._refuse_borrowed("open_metadata()")
        self._access.require_idle()
        if self._handle == NULL:
            self.create()
        cdef bytes b_inp = self._inp.encode('utf-8')
        with self._operation():
            rc = swmm_engine_open_metadata(<SWMM_Engine><size_t>self.handle, b_inp)
        self._generation += 1
        self._surface2d = None
        self._access.raise_callback_error()
        _check_engine(rc, self._handle)

    def open_simulation_period(self) -> None:
        """Open the configured model only as far as its simulation period.

        A metadata open (see :meth:`open_metadata`) that leaves out the 2D
        mesh and every row that addresses its cells: the built-in reader
        skips the mesh sections and the per-cell ones, and a
        ``[2D_MESH_FILE]`` is not read, so a large 2D model opens in a
        fraction of the time and memory. The start and end times are the
        ones :meth:`open_metadata` gives. Other answers can differ: there is
        no 2D mesh, the ``[GW_*]`` rows are not checked, heat overrides
        scoped ``CELL2D`` or ``MESH_TAG`` are dropped, and a mesh or cell row
        a full open would refuse is not detected. Close and open normally
        before initializing a simulation.

        :raises EngineError: On C API failure (specific subclass per code).
        """
        self._refuse_borrowed("open_simulation_period()")
        self._access.require_idle()
        if self._handle == NULL:
            self.create()
        cdef bytes b_inp = self._inp.encode('utf-8')
        with self._operation():
            rc = swmm_engine_open_simulation_period(<SWMM_Engine><size_t>self.handle, b_inp)
        self._generation += 1
        self._surface2d = None
        self._access.raise_callback_error()
        _check_engine(rc, self._handle)

    def open_results(self, *, surface=None, bint live=False):
        """Open independent result readers for this solver's configured files.

        Call after end(), or after the solver context exits. While the engine
        remains open, its resolved 2D output path is discovered automatically;
        after destroy(), supply surface explicitly to include that file.
        live=True opens only the configured binary 1D output during a run.
        The returned Results owns its readers and must be closed separately.
        """
        from ._results import Results
        from pathlib import Path
        self._access.require_idle()
        cdef _TextBufs t
        cdef int status
        if self._handle != NULL:
            if not live and self.state not in (EngineState.ENDED, EngineState.CLOSED):
                raise LifecycleError(ErrorCode.LIFECYCLE, 'Call end() before opening saved results, or use live=True for 1D output')
            if surface is None and not live:
                _tb_open(&t, 2)
                try:
                    while True:
                        status = swmm_file_path_get(self._handle, <SWMM_FilePathRole>12, b'',
                                                    t.p[0], t.size, t.p[1], t.size)
                        if status != 0 or not _tb_retry(&t):
                            break
                    if status == 0:
                        configured = _tb_str(&t, 0) or _tb_str(&t, 1)
                        if configured:
                            candidate = Path(configured)
                            surface = candidate if candidate.is_absolute() else Path(self._inp).resolve().parent / candidate
                finally:
                    _tb_close(&t)
        return Results.open(self._out or None, surface=surface, live=live)

    def initialize(self) -> None:
        """Initialize the simulation; transition to ``INITIALIZED``."""
        self._refuse_borrowed("initialize()")
        self._access.require_idle()
        with self._operation():
            rc = swmm_engine_initialize(<SWMM_Engine><size_t>self.handle)
        self._access.raise_callback_error()
        _check_engine(rc, self._handle)

    def start(self, bint save_results=True) -> None:
        """Start the simulation; transition to ``STARTED``.

        :param save_results: If ``True``, write binary output to the
            ``.out`` file. When ``False`` the file is not produced.
        """
        self._refuse_borrowed("start()")
        self._access.require_idle()
        with self._operation():
            rc = swmm_engine_start(<SWMM_Engine><size_t>self.handle, 1 if save_results else 0)
        self._access.raise_callback_error()
        _check_engine(rc, self._handle)

    def set_run_actor(self, str author, agent_session=None, app=None) -> None:
        """Name the person, and any agent session acting for them, who starts this run.

        A GeoPackage results file stores them with the run and in its PROV-JSON.
        Call after the model is open and before :meth:`start`; opening a model
        forgets them, so each run names its own.

        :param author: Person responsible for the run; ``""`` records no one.
        :param agent_session: Script or AI agent session acting for them, if any.
        :param app: Client that started the run, for example ``"SWMMVis 6.0.0"``.
        :raises LifecycleError: Before open, or once the run has started.
        """
        self._refuse_borrowed("set_run_actor()")
        self._access.require_idle()
        cdef bytes b_author = author.encode('utf-8')
        cdef bytes b_session = (agent_session or '').encode('utf-8')
        cdef bytes b_app = (app or '').encode('utf-8')
        rc = swmm_engine_set_run_actor(<SWMM_Engine><size_t>self.handle, b_author, b_session,
                                       b_app)
        _check_engine(rc, self._handle)

    def set_run_controller(self, str name, version=None, digest=None, uri=None) -> None:
        """Name what drives this run: a real-time controller, a script or an agent.

        A GeoPackage results file stores it with the run, and the run's PROV-JSON
        names it as an entity the run used. Call after the model is open and before
        :meth:`start`; opening a model forgets it, so each run names its own.

        :param name: The controller's name; ``""`` records nothing.
        :param version: Its version, if any.
        :param digest: What identifies its code exactly, for example a Git commit or
            a file's SHA-256.
        :param uri: Where to find it, if anywhere.
        :raises LifecycleError: Before open, or once the run has started.
        """
        self._refuse_borrowed("set_run_controller()")
        self._access.require_idle()
        cdef bytes b_name = name.encode('utf-8')
        cdef bytes b_version = (version or '').encode('utf-8')
        cdef bytes b_digest = (digest or '').encode('utf-8')
        cdef bytes b_uri = (uri or '').encode('utf-8')
        rc = swmm_engine_set_run_controller(<SWMM_Engine><size_t>self.handle, b_name, b_version,
                                            b_digest, b_uri)
        _check_engine(rc, self._handle)

    def set_run_series(self, str family) -> None:
        """Write an optional series family of ``[REPORT] SERIES``, for this run only.

        The model and its hash stay as they are. Call after the model is open and
        before :meth:`start`; opening a model forgets it.

        :param family: ``"RDII"`` (RDII inflow by unit hydrograph group),
            ``"LANDUSES"`` (pollutant buildup and washoff by land use),
            ``"INFLOWS"`` (parts of a node's lateral inflow), ``"NODEBALANCE"``,
            ``"STORAGE"``, ``"SETTINGS"``, ``"REGIME"``, ``"LINKLOSSES"``,
            ``"LID"``, ``"INLETS"`` or ``"SURFACE"``.
        :raises LifecycleError: Before open, or once the run has started.
        """
        self._refuse_borrowed("set_run_series()")
        self._access.require_idle()
        cdef bytes b_family = family.encode('utf-8')
        rc = swmm_engine_set_run_series(<SWMM_Engine><size_t>self.handle, b_family)
        _check_engine(rc, self._handle)

    def set_run_writers(self, str output_writer, report_writer=None, path=None) -> None:
        """Also write this run's results and report with plugin writers, for this run only.

        Names the writers without storing them in the model, so the model and its
        hash stay as they are. A role the model already gives a writer keeps it.
        The .out and .rpt files given to the solver are written as well. Call after
        the model is open and before :meth:`start`; opening a model forgets them.

        :param output_writer: Plugin ID for the results, for example
            ``"org.hydrocouple.openswmm.plugins.geopackage"``; ``""`` adds none.
            ``"org.hydrocouple.openswmm.plugins.hdf5"`` records the run in the
            GeoPackage project ``path`` and keeps its time series in an HDF5 file
            beside it, which no one can read until the run ends. With an ``.h5``
            ``path`` it writes that file alone, which ``GeoPackage`` opens.
        :param report_writer: Plugin ID for the summary statistics, if any.
        :param path: Destination of both writers, relative to the input's folder;
            ``None`` uses the input's name with the writer's extension.
        :raises LifecycleError: Before open, or once the run has started.
        """
        self._refuse_borrowed("set_run_writers()")
        self._access.require_idle()
        cdef bytes b_output = output_writer.encode('utf-8')
        cdef bytes b_report = (report_writer or '').encode('utf-8')
        cdef bytes b_path = os.fspath(path).encode('utf-8') if path is not None else b''
        rc = swmm_engine_set_run_writers(<SWMM_Engine><size_t>self.handle, b_output, b_report,
                                         b_path)
        _check_engine(rc, self._handle)

    def advance_to(self, double seconds) -> timedelta:
        """Advance to exact elapsed seconds and settle both 2D domains."""
        self._refuse_borrowed("advance_to()")
        self._access.require_idle()
        cdef double actual=0.0
        cdef SWMM_Engine h=<SWMM_Engine><size_t>self.handle
        cdef int rc
        with self._operation(<size_t>h):
            with nogil:
                rc=swmm_engine_advance_to(h,seconds,&actual)
        self._elapsed=actual/86400.0
        self._access.raise_callback_error()
        _check(rc)
        return _days_to_td(self._elapsed)

    @property
    def split(self):
        """Experimental native water peer and owned phase/packet snapshots."""
        from ._split import SplitParticipant
        return SplitParticipant(self)

    @property
    def passive_exchange(self):
        """Experimental integrated passive exchange and exact V1 observations."""
        from ._passive_exchange import PassiveExchange
        return PassiveExchange(self)

    @property
    def material_split(self):
        """Experimental in-process material peer and schema-10 packet codec."""
        from ._split import MaterialSplitParticipant
        return MaterialSplitParticipant(self)

    @property
    def coupling(self):
        from ._coupling import Coupling
        return Coupling(self)

    @property
    def groundwater2d(self):
        return self.surface2d.groundwater

    def step(self) -> timedelta:
        """Advance one routing step.

        :returns: The elapsed simulation time after the step as a
            :class:`timedelta`. ``timedelta(0)`` indicates the simulation
            has ended — callers should break out of their loop.
        :raises EngineError: On any non-zero C API return.
        """
        self._refuse_borrowed("step()")
        self._access.require_idle()
        cdef double elapsed = 0.0
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self.handle
        cdef int rc
        with self._operation(<size_t>h):
            with nogil:
                rc = swmm_engine_step(h, &elapsed)
        self._elapsed = elapsed
        self._access.raise_callback_error()
        _check(rc)
        return _days_to_td(elapsed)

    def stride(self, int n_steps) -> timedelta:
        """Advance ``n_steps`` routing steps in one call.

        :returns: Elapsed simulation time after the last step taken, as a
            :class:`timedelta`. ``timedelta(0)`` once the simulation has
            ended.
        """
        self._refuse_borrowed("stride()")
        self._access.require_idle()
        cdef double elapsed = 0.0
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self.handle
        cdef int rc
        with self._operation(<size_t>h):
            with nogil:
                rc = swmm_engine_stride(h, n_steps, &elapsed)
        self._elapsed = elapsed
        self._access.raise_callback_error()
        _check(rc)
        return _days_to_td(elapsed)

    def request_cancel(self) -> None:
        """Ask the running simulation to stop at its next step.

        The next :meth:`step`, :meth:`stride` or :meth:`advance_to` raises
        :class:`EngineError` with :attr:`ErrorCode.CANCELLED` before advancing
        and clears the request; the engine stays ``RUNNING``, so :meth:`end`
        finalizes the accepted steps normally and stepping may even resume.
        The one solver call that may be made from another thread while this
        thread is inside a step, for a stop button or a timeout.
        """
        _check(swmm_engine_request_cancel(<SWMM_Engine><size_t>self.handle))

    def end(self) -> None:
        """End the simulation; transition to ``ENDED``."""
        self._refuse_borrowed("end()")
        self._access.require_idle()
        with self._operation():
            rc = swmm_engine_end(<SWMM_Engine><size_t>self.handle)
        self._access.raise_callback_error()
        _check_engine(rc, self._handle)

    def report(self) -> None:
        """Write the summary report to the ``.rpt`` file."""
        self._refuse_borrowed("report()")
        self._access.require_idle()
        with self._operation():
            rc = swmm_engine_report(<SWMM_Engine><size_t>self.handle)
        self._access.raise_callback_error()
        _check_engine(rc, self._handle)

    def close(self) -> None:
        """Close all files; transition to ``CLOSED``. Idempotent.

        On an engine borrowed with :meth:`from_handle` this only lets go of it:
        the host's engine stays as it is, and views taken from this solver go stale.
        """
        self._access.require_idle()
        if self._handle == NULL:
            return
        if self._borrowed:
            self._handle = NULL
            self._generation += 1
            self._surface2d = None
            return
        with self._operation():
            rc = swmm_engine_close(<SWMM_Engine><size_t>self.handle)
        self._access.raise_callback_error()
        _check_engine(rc, self._handle)
        self._generation += 1
        self._surface2d = None
        if self._material_peer is not None:
            (<Solver>self._material_peer)._material_peer = None
        self._material_peer = None

    def destroy(self) -> None:
        """Destroy the engine handle. Idempotent."""
        self._refuse_borrowed("destroy()")
        self._access.require_idle()
        if self._material_peer is not None:
            (<Solver>self._material_peer)._access.require_idle()
        if self._handle != NULL:
            swmm_engine_destroy(<SWMM_Engine><size_t>self.handle)
            self._handle = NULL
            self._generation += 1
            self._surface2d = None
            self._phase_cb = None
            self._split_cb = None
            self._material_transport_cb = None
            if self._material_peer is not None:
                (<Solver>self._material_peer)._material_peer = None
            self._material_peer = None

    # ------------------------------------------------------------------
    # Iteration helpers
    # ------------------------------------------------------------------

    def steps(self) -> Iterator[timedelta]:
        """Iterate routing steps until the simulation ends.

        Each iteration yields the elapsed :class:`timedelta` after the
        most recent step. The loop terminates automatically when the
        engine reports zero elapsed time:

        .. code-block:: python

            from datetime import timedelta
            with Solver("model.inp") as s:
                for elapsed in s.steps():
                    if elapsed >= timedelta(hours=24):
                        break

        :raises EngineError: Propagated from :meth:`step`.
        """
        while True:
            elapsed = self.step()
            if not elapsed:
                return
            yield elapsed

    def until(self, target) -> timedelta:
        """Stride forward until the engine reaches ``target``.

        :param target: Either a :class:`datetime.datetime` (an absolute
            target moment) or a :class:`datetime.timedelta` (an elapsed
            duration measured from the simulation start). Naive datetimes
            are interpreted in the simulation's native frame.
        :returns: The actual elapsed :class:`timedelta` reached. May be
            **less than** the requested target when the simulation ends
            first; callers should check the return value (or
            :attr:`state`) to detect end-of-run.

        Internally this calls :meth:`step` in a tight loop. Use it when
        you want "advance to noon on day 3" semantics:

        .. code-block:: python

            from datetime import timedelta
            with Solver("model.inp") as s:
                s.until(timedelta(hours=12))
                snapshot = s.nodes.depths.copy()    # state at t=12h
        """
        # Resolve target -> required elapsed days from the simulation start.
        cdef double target_days
        if isinstance(target, timedelta):
            target_days = target.total_seconds() / _SECONDS_PER_DAY
        elif isinstance(target, datetime):
            start_dt = self.start_datetime
            delta = target - start_dt
            target_days = delta.total_seconds() / _SECONDS_PER_DAY
        else:
            raise TypeError(
                "until(target) expects datetime or timedelta, got "
                + type(target).__name__
            )
        if target_days <= self._elapsed:
            return _days_to_td(self._elapsed)

        while True:
            elapsed = self.step()
            if not elapsed or self._elapsed >= target_days:
                return elapsed

    # ------------------------------------------------------------------
    # Convenience: run-to-completion
    # ------------------------------------------------------------------

    def run(self) -> None:
        """Run the full simulation lifecycle in one call.

        Equivalent to::

            self.open()
            self.initialize()
            self.start()
            for _ in self.steps():
                pass
            self.end()
            self.report()
            self.close()

        Useful as a non-context-manager convenience when you have nothing
        to do between steps. The free function :func:`run` accepts the
        same arguments via the constructor; this method is a method-form
        equivalent for clients that already hold a :class:`Solver`.
        """
        self.open()
        self.initialize()
        self.start()
        for _ in self.steps():
            pass
        self.end()
        try:
            self.report()
        finally:
            self.close()

    # ------------------------------------------------------------------
    # State, timing properties (typed)
    # ------------------------------------------------------------------

    @property
    def elapsed(self) -> timedelta:
        """Current elapsed simulation time, also live inside step callbacks."""
        cdef double seconds=0.0
        cdef SWMM_Engine h=<SWMM_Engine><size_t>self.handle
        with self._operation(<size_t>h):
            _check(swmm_engine_get_elapsed_seconds(h,&seconds))
        return timedelta(seconds=seconds)

    @property
    def state(self) -> EngineState:
        """Current lifecycle state as an :class:`EngineState` enum."""
        cdef int s = 0
        _check(swmm_engine_get_state(<SWMM_Engine><size_t>self.handle, &s))
        return EngineState(s)

    @property
    def handle(self) -> int:
        """Raw C engine handle as an integer pointer value.

        Provided for advanced interop (e.g. passing the handle to other
        Cython modules). The Python-level surface should never need it.
        """
        self._access.check()
        if self._borrowed and self._handle == NULL:
            raise BadHandleError(ErrorCode.BADHANDLE,
                                 "This solver let go of its borrowed engine; wrap the engine again")
        return register_owner(self, <size_t>self._handle)

    @property
    def open_errors(self) -> list:
        """Validation errors accumulated on the engine during :meth:`open`.

        Populated primarily after a lenient open (see
        :meth:`set_lenient_open`); a strict open that succeeds leaves this
        empty. Each entry is a human-readable message string.

        :rtype: list[str]
        """
        cdef int n = swmm_get_error_count(<SWMM_Engine><size_t>self.handle)
        cdef int i
        cdef const char* msg
        cdef list out = []
        for i in range(n):
            msg = swmm_get_error_at(<SWMM_Engine><size_t>self.handle, i)
            out.append(msg.decode('utf-8') if msg != NULL else "")
        return out

    @property
    def open_error_locations(self) -> list:
        """:attr:`open_errors` with the input row each was found at.

        One :class:`InputError` per error, in the same order: the message, the
        ``[SECTION]`` it was read in and the 1-based line of the ``.inp`` file,
        as legacy SWMM reports it. An error not tied to a row, or of a model
        not read from an ``.inp`` file, has ``section == ""`` and ``line == 0``.

        :rtype: list[InputError]
        """
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self.handle
        cdef int n = swmm_get_error_count(h)
        cdef int i, line
        cdef const char* msg
        cdef const char* section
        cdef list out = []
        for i in range(n):
            msg = swmm_get_error_at(h, i)
            line = 0
            section = swmm_get_error_location_at(h, i, &line)
            out.append(InputError(msg.decode('utf-8') if msg != NULL else "",
                                  section.decode('utf-8') if section != NULL else "",
                                  line))
        return out

    @property
    def open_warnings(self) -> list:
        """Warnings accumulated on the engine during :meth:`open`.

        Each entry is a human-readable message string.

        :rtype: list[str]
        """
        cdef int n = swmm_get_warning_count(<SWMM_Engine><size_t>self.handle)
        cdef int i
        cdef const char* msg
        cdef list out = []
        for i in range(n):
            msg = swmm_get_warning_at(<SWMM_Engine><size_t>self.handle, i)
            out.append(msg.decode('utf-8') if msg != NULL else "")
        return out

    @property
    def generation(self) -> int:
        """Monotonic counter bumped on every structural mutation (add /
        delete / rename). Wrapper objects in P2+ use this to detect
        staleness."""
        return int(self._generation)

    def _operation(self, expected=0):
        """Internal nonblocking guard for native calls that release the GIL."""
        if self._material_peer is None:
            return self._access.operation(self, expected)
        from contextlib import ExitStack
        stack = ExitStack()
        try:
            stack.enter_context(self._access.operation(self, expected))
            if self._material_peer is not None:
                stack.enter_context((<Solver>self._material_peer)._access.operation(self._material_peer))
        except BaseException:
            stack.close()
            raise
        return stack

    def _bump_generation(self) -> None:
        """Increment the staleness counter. Called by collection-level
        editors (``solver.nodes.add``, ``rename``, ``delete``, …) so
        that wrappers minted before the mutation can detect they are
        out of date. Internal: do not call directly."""
        self._generation += 1

    @property
    def routing_step(self) -> timedelta:
        """Routing timestep as a :class:`timedelta`."""
        cdef double v = 0.0
        _check(swmm_get_routing_step(<SWMM_Engine><size_t>self.handle, &v))
        return timedelta(seconds=v)

    # ------------------------------------------------------------------
    # Datetime properties
    # ------------------------------------------------------------------

    @property
    def start_datetime(self) -> datetime:
        """Simulation start :class:`datetime.datetime`."""
        cdef double v = 0.0
        _check(swmm_options_get_start_date(<SWMM_Engine><size_t>self.handle, &v))
        return oadate_to_datetime(v)

    @start_datetime.setter
    def start_datetime(self, value: datetime) -> None:
        _check(swmm_options_set_start_date(<SWMM_Engine><size_t>self.handle, datetime_to_oadate(value)))

    @property
    def end_datetime(self) -> datetime:
        """Simulation end :class:`datetime.datetime`."""
        cdef double v = 0.0
        _check(swmm_options_get_end_date(<SWMM_Engine><size_t>self.handle, &v))
        return oadate_to_datetime(v)

    @end_datetime.setter
    def end_datetime(self, value: datetime) -> None:
        _check(swmm_options_set_end_date(<SWMM_Engine><size_t>self.handle, datetime_to_oadate(value)))

    @property
    def report_start_datetime(self) -> datetime:
        """Report start :class:`datetime.datetime`."""
        cdef double v = 0.0
        _check(swmm_options_get_report_start(<SWMM_Engine><size_t>self.handle, &v))
        return oadate_to_datetime(v)

    @report_start_datetime.setter
    def report_start_datetime(self, value: datetime) -> None:
        _check(swmm_options_set_report_start(<SWMM_Engine><size_t>self.handle, datetime_to_oadate(value)))

    @property
    def current_datetime(self) -> datetime:
        """Current simulation :class:`datetime.datetime`.

        Equivalent to ``start_datetime + elapsed``. After the simulation
        ends this returns the end-of-simulation moment.
        """
        # swmm_get_current_time returns elapsed *seconds* from the start
        # (context().current_time), not an absolute OADate, so feeding it to
        # oadate_to_datetime yields the 1899 epoch. Build the absolute moment
        # from the (already-correct) start_datetime + elapsed timedelta, which
        # is exactly the documented contract.
        return self.start_datetime + self.elapsed

    @property
    def sim_start_time(self) -> datetime:
        """Resolved simulation start as a :class:`datetime.datetime`.

        The engine's resolved start of the routing window (from
        ``swmm_get_start_time``), as distinct from the configured
        :attr:`start_datetime` option.
        """
        cdef double v = 0.0
        _check(swmm_get_start_time(<SWMM_Engine><size_t>self.handle, &v))
        return oadate_to_datetime(v)

    @property
    def sim_end_time(self) -> datetime:
        """Resolved simulation end as a :class:`datetime.datetime`.

        The engine's resolved end of the routing window (from
        ``swmm_get_end_time``).
        """
        cdef double v = 0.0
        _check(swmm_get_end_time(<SWMM_Engine><size_t>self.handle, &v))
        return oadate_to_datetime(v)

    @property
    def event_count(self) -> int:
        """Number of ``[EVENTS]`` entries defined on the model.

        @rtype: int
        """
        cdef int v = 0
        _check(swmm_get_event_count(<SWMM_Engine><size_t>self.handle, &v))
        return v

    # ------------------------------------------------------------------
    # CRS
    # ------------------------------------------------------------------

    @property
    def crs(self) -> str:
        """Coordinate reference system string from ``[OPTIONS]``."""
        return _read_engine_string(<SWMM_Engine><size_t>self.handle, swmm_get_crs)

    # ------------------------------------------------------------------
    # Steady-state skip
    # ------------------------------------------------------------------

    @property
    def steady_state_skip(self) -> bool:
        cdef int v = 0
        _check(swmm_get_steady_state_skip(<SWMM_Engine><size_t>self.handle, &v))
        return v != 0

    @steady_state_skip.setter
    def steady_state_skip(self, value: bool) -> None:
        _check(swmm_set_steady_state_skip(<SWMM_Engine><size_t>self.handle, 1 if value else 0))

    @property
    def is_between_events(self) -> bool:
        """``True`` when the model has at least one ``[EVENTS]`` window.

        Despite its name it does not look at the simulation clock, so it does
        not say whether routing is being skipped now."""
        cdef int v = 0
        _check(swmm_is_between_events(<SWMM_Engine><size_t>self.handle, &v))
        return v != 0

    # ------------------------------------------------------------------
    # Model write
    # ------------------------------------------------------------------

    def write_staged(self, final_path, mapper):
        """Serialize each physical output to mapper(final_path, kind).

        kind is 0=model, 1=mesh, 2=component configuration. The mapper returns
        a distinct staging path or None to refuse. References use final paths.
        The caller owns validation, publication and cleanup, including failure.
        Engine access inside the mapper is forbidden; exceptions are re-raised.
        """
        from ._access import StageMapper
        from os import fspath
        state = StageMapper(self._access, mapper)
        cdef bytes path = fspath(final_path).encode('utf-8')
        cdef int rc
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self.handle
        with self._operation():
            rc = swmm_model_write_staged(h, path, _stage_mapper, <void*>state)
        if state.error is not None:
            raise state.error
        self._access.raise_callback_error()
        _check_engine(rc, h)

    def write_compat(self, path, profile):
        """Write FULL, OpenSWMM legacy, or stock EPA SWMM 5 input.

        Conversion warnings appear in ``open_warnings``. The live model is not
        changed. Compatibility profiles may omit unsupported model features.
        """
        from ._enums import InpProfile
        self._access.require_idle()
        cdef bytes destination = _path_to_str(path).encode('utf-8')
        cdef int selected = int(InpProfile(profile))
        with self._operation():
            result = swmm_model_write_compat(self._handle, destination, selected)
        self._access.raise_callback_error()
        _check_engine(result, self._handle)

    def write(self, path) -> None:
        """Write the current model to a SWMM ``.inp`` file."""
        cdef bytes b = _path_to_str(path).encode('utf-8')
        self._access.require_idle()
        with self._operation():
            result = swmm_model_write(self._handle, b)
        self._access.raise_callback_error()
        _check_engine(result, self._handle)

    def write_with_plugin(self, path, str output_plugin_id="") -> None:
        """Write the current model using an output plugin.

        Pass an empty ``output_plugin_id`` (the default) for the built-in
        ``.inp`` writer; pass a registered plugin id (e.g.
        :data:`GEOPACKAGE_PLUGIN_ID`) to serialise the model with that plugin.

        @param path: Destination file path.
        @param output_plugin_id: Plugin id, or ``""`` for the built-in writer.
        @raise EngineError: On C API failure (e.g. unknown plugin id).
        """
        cdef bytes bp = _path_to_str(path).encode('utf-8')
        cdef bytes bid = output_plugin_id.encode('utf-8')
        self._access.require_idle()
        with self._operation():
            result = swmm_model_write_with_plugin(self._handle, bp, bid)
        self._access.raise_callback_error()
        _check_engine(result, self._handle)

    def write_geopackage(self, path, crs=None) -> None:
        """Write the model to an OGC GeoPackage (``.gpkg``).

        Convenience wrapper over :meth:`write_with_plugin` using the built-in
        GeoPackage writer. Network nodes, links, subcatchments and rain gages
        are written as feature layers.

        @param path: Destination ``.gpkg`` path.
        @param crs: Optional coordinate reference system string (e.g.
            ``"EPSG:2284"``). When given it is applied via
            ``solver.spatial.crs`` first, so every feature is tagged with that
            SRS — without it the geometries are written with an undefined SRS
            and GIS tools cannot place them. Pass ``None`` to keep the model's
            existing CRS.
        @raise EngineError: On C API failure.
        """
        if crs is not None:
            self.spatial.crs = crs
        self.write_with_plugin(path, GEOPACKAGE_PLUGIN_ID)

    # ------------------------------------------------------------------
    # Views: options / userflags / events
    # ------------------------------------------------------------------

    # ------------------------------------------------------------------
    # [PLUGINS] rows (the same four calls as ModelBuilder's)
    # ------------------------------------------------------------------

    def plugins_count(self) -> int:
        """Number of ``[PLUGINS]`` rows on the engine."""
        cdef int count = 0
        _check(swmm_plugins_count(self._handle, &count))
        return count

    def plugin_get(self, int idx) -> tuple:
        """One ``[PLUGINS]`` row by index.

        :param idx: Index in ``[0, plugins_count())``.
        :returns: ``(path_or_id, args)``, args as one space-joined string.
        """
        return _read_engine_plugin(self._handle, idx)

    def plugin_set(self, str path_or_id, str args="") -> None:
        """Add a ``[PLUGINS]`` row, or replace the args of the row with this path or id.

        :param path_or_id: Library path, plugin id, or ``id:version``.
        :param args: Space-separated argument tokens; ``""`` for none.
        """
        cdef bytes b_path = path_or_id.encode('utf-8')
        cdef bytes b_args = args.encode('utf-8')
        _check(swmm_plugin_set(self._handle, b_path, b_args))

    def plugin_remove(self, str path_or_id) -> None:
        """Remove the ``[PLUGINS]`` row with this path or id; nothing when there is none."""
        cdef bytes b = path_or_id.encode('utf-8')
        _check(swmm_plugin_remove(self._handle, b))

    @property
    def options(self):
        """``solver.options`` — a :class:`SimulationOptions` view.

        Exposes string-keyed ``[OPTIONS]`` access (``solver.options[key]``)
        plus typed properties for the dates / routing step / CRS. Cached
        on first access.
        """
        if self._options is None:
            self._options = SimulationOptions(self)
        return self._options

    @property
    def flow_units(self):
        """``solver.flow_units`` — the model's flow-unit system.

        Returns a :class:`~openswmm.engine.FlowUnits` enum member via the
        engine's typed ``swmm_get_flow_units`` accessor. This is the
        first-class way to discover the units a running model exchanges:
        because the C API returns every quantity in the units declared in
        the ``.inp`` file (project units), consumers should read this to
        interpret returned magnitudes correctly.

        @return: The active flow-unit system.
        @rtype: L{openswmm.engine.FlowUnits}
        @raise EngineError: On C API failure.
        """
        cdef int v = 0
        _check(swmm_get_flow_units(<SWMM_Engine><size_t>self.handle, &v))
        return FlowUnits(v)

    @property
    def unit_system(self):
        """``solver.unit_system`` — ``'US'`` or ``'SI'``.

        Returns the engine's typed ``swmm_get_unit_system`` result
        (``0`` = US/imperial, ``1`` = SI/metric). ``CFS``/``GPM``/``MGD``
        are US customary; ``CMS``/``LPS``/``MLD`` are SI. Length, area, and
        volume getters return values in the corresponding project units.

        @return: ``'US'`` for US-customary models, ``'SI'`` for metric.
        @rtype: str
        @raise EngineError: On C API failure.
        """
        cdef int v = 0
        _check(swmm_get_unit_system(<SWMM_Engine><size_t>self.handle, &v))
        return "SI" if v == 1 else "US"

    @property
    def userflags(self):
        """``solver.userflags`` — a :class:`UserFlags` mapping.

        Reads / writes user-defined flags by name. Assigning a Python
        ``bool``, ``int``, or ``float`` chooses the matching C setter.
        """
        if self._userflags is None:
            self._userflags = UserFlags(self)
        return self._userflags

    def frozen_ground_rows(self, bint mesh=False) -> dict:
        """Authored frozen-ground rows as ``{name: values}``.

        ``mesh=False`` reads ``[FROZEN_GROUND]`` (names are subcatchments or ``*``);
        ``mesh=True`` reads ``[2D_FROZEN_GROUND]``. Each value is a 10-tuple: thickness (m),
        conductivity (W/m/K), heat capacity (J/m3/K), freezable water content, deep
        temperature (C), deep depth (m), initial temperature (C), exponent, snow conductivity
        (W/m/K) and snow density (kg/m3).
        """
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self.handle
        cdef int n = 0, i
        cdef double v[10]
        cdef _TextBufs t
        _check(swmm_frozen_ground_count(h, 1 if mesh else 0, &n))
        rows = {}
        _tb_open(&t, 1)
        try:
            for i in range(n):
                while True:
                    _check(swmm_frozen_ground_get(h, 1 if mesh else 0, i, t.p[0], t.size, v))
                    if not _tb_retry(&t):
                        break
                rows[_tb_str(&t, 0)] = tuple(v[k] for k in range(10))
        finally:
            _tb_close(&t)
        return rows

    def set_frozen_ground(self, str name, values, bint mesh=False) -> None:
        """Add or replace one frozen-ground row (see :meth:`frozen_ground_rows`).

        The row is authored input and takes effect when the model is next initialized.
        """
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self.handle
        cdef double v[10]
        cdef int k
        if len(values) != 10:
            raise ValueError("a frozen-ground row has ten values")
        for k in range(10):
            v[k] = values[k]
        _check(swmm_frozen_ground_set(h, 1 if mesh else 0, name.encode("utf-8"), v))

    def remove_frozen_ground(self, str name, bint mesh=False) -> None:
        """Remove the frozen-ground row with this name."""
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self.handle
        _check(swmm_frozen_ground_remove(h, 1 if mesh else 0, name.encode("utf-8")))

    @property
    def events(self):
        """``solver.events`` — a :class:`EventsView` ``MutableSequence``.

        ``[EVENTS]`` rows as :class:`Event` records; supports indexing,
        slicing (read-only slices), ``append``, ``insert``, ``__delitem__``,
        and ``clear``.
        """
        if self._events_view is None:
            self._events_view = EventsView(self)
        return self._events_view

    # ------------------------------------------------------------------
    # Collection accessors — stubbed in P1, full wrappers in P2-P8
    # ------------------------------------------------------------------

    @property
    def nodes(self):
        """``solver.nodes`` — node collection. In P1 returns the legacy
        :class:`Nodes` helper; the wrapper-object collection lands in P2."""
        if self._nodes is None:
            from ._nodes import Nodes
            self._nodes = Nodes(self)
        return self._nodes

    @property
    def links(self):
        if self._links is None:
            from ._links import Links
            self._links = Links(self)
        return self._links

    @property
    def subcatchments(self):
        if self._subcatchments is None:
            from ._subcatchments import Subcatchments
            self._subcatchments = Subcatchments(self)
        return self._subcatchments

    @property
    def aquifers(self):
        """``solver.aquifers`` — :class:`Aquifers` collection of ``[AQUIFERS]``."""
        if self._aquifers is None:
            from ._subcatchments import Aquifers
            self._aquifers = Aquifers(self)
        return self._aquifers

    @property
    def snowpacks(self):
        """``solver.snowpacks`` — :class:`Snowpacks` collection of ``[SNOWPACKS]``."""
        if self._snowpacks is None:
            from ._subcatchments import Snowpacks
            self._snowpacks = Snowpacks(self)
        return self._snowpacks

    @property
    def gages(self):
        if self._gages is None:
            from ._gages import Gages
            self._gages = Gages(self)
        return self._gages

    @property
    def pollutants(self):
        if self._pollutants is None:
            from ._pollutants import Pollutants
            self._pollutants = Pollutants(self)
        return self._pollutants

    @property
    def tables(self):
        if self._tables is None:
            from ._tables import Tables
            self._tables = Tables(self)
        return self._tables

    @property
    def patterns(self):
        """``solver.patterns`` — :class:`Patterns` collection."""
        if self._patterns is None:
            from ._tables import Patterns
            self._patterns = Patterns(self)
        return self._patterns

    @property
    def inflows(self):
        if self._inflows is None:
            from ._inflows import Inflows
            self._inflows = Inflows(self)
        return self._inflows

    @property
    def controls(self):
        if self._controls is None:
            from ._controls import Controls
            self._controls = Controls(self)
        return self._controls

    @property
    def forcing(self):
        if self._forcing is None:
            from ._forcing import Forcing
            self._forcing = Forcing(self)
        return self._forcing

    @property
    def checkpoints(self):
        """Managed checkpoint session, save/restore and inspection access."""
        from ._checkpoint import Checkpoints
        return Checkpoints(self)

    @property
    def snow(self):
        """Snow configuration, UEB parameters and accepted subcatchment state (SI)."""
        from ._snow import Snow
        return Snow(self)

    @property
    def climate(self):
        if self._climate is None:
            from ._climate import Climate
            self._climate = Climate(self)
        return self._climate

    @property
    def infrastructure(self):
        if self._infrastructure is None:
            from ._infrastructure import Infrastructure
            self._infrastructure = Infrastructure(self)
        return self._infrastructure

    @property
    def spatial(self):
        if self._spatial is None:
            from ._spatial import Spatial
            self._spatial = Spatial(self)
        return self._spatial

    @property
    def quality(self):
        if self._quality is None:
            from ._quality import Quality
            self._quality = Quality(self)
        return self._quality

    @property
    def initial_quality(self):
        if self._initial_quality is None:
            from ._initial_quality import InitialQuality
            self._initial_quality = InitialQuality(self)
        return self._initial_quality

    @property
    def reactions(self):
        if self._reactions is None:
            from ._reactions import Reactions
            self._reactions = Reactions(self)
        return self._reactions

    @property
    def heat(self):
        if self._heat is None:
            from ._heat import Heat
            self._heat = Heat(self)
        return self._heat

    @property
    def water_age(self):
        if self._water_age is None:
            from ._water_age import WaterAge
            self._water_age = WaterAge(self)
        return self._water_age

    @property
    def process_components(self):
        if self._process_components is None:
            from ._process_components import ProcessComponents
            self._process_components = ProcessComponents(self)
        return self._process_components

    @property
    def statistics(self):
        if self._statistics is None:
            from ._statistics import Statistics
            self._statistics = Statistics(self)
        return self._statistics

    @property
    def mass_balance(self):
        if self._mass_balance is None:
            from ._massbalance import MassBalance
            self._mass_balance = MassBalance(self)
        return self._mass_balance

    @property
    def editor(self):
        if self._editor is None:
            from ._edit import ModelEditor
            self._editor = ModelEditor(self)
        return self._editor

    @property
    def save_schedule(self):
        """``solver.save_schedule`` — :class:`MutableSequence` over the
        ``[SAVE HOTSTART]`` block. Entries are
        :class:`SaveScheduleEntry` records carrying ``when: datetime``
        and ``path: str``."""
        if self._hotstart is None:
            from ._hotstart import SaveSchedule
            self._hotstart = SaveSchedule(self)
        return self._hotstart

    @property
    def restart(self):
        """``solver.restart`` — the ``[RESTART]`` section: the saved state the run
        starts from and where it records its own (see
        :class:`~openswmm.engine._hotstart.RestartSettings`)."""
        from ._hotstart import RestartSettings
        return RestartSettings(self)

    @property
    def transport(self):
        """ARD transport configuration and authored boundary/source rows."""
        from ._transport import Transport
        return Transport(self)

    def fv_device_supported(self) -> tuple:
        """Whether the model's options are in the 1D finite volume device backend's scope.

        Returns ``(supported, why)``: *why* names the first option out of scope, and is empty
        when supported. A model out of scope still runs; the CPU solver integrates it.
        """
        cdef int supported = 0
        cdef int size = 256
        cdef char* why
        while True:
            why = <char*>malloc(size)
            if why == NULL:
                raise MemoryError()
            try:
                why[0] = 0
                _check(swmm_fv_device_supported(self._handle, &supported, why, size))
                if strlen(why) < <size_t>(size - 1) or size >= 64 * 1024:
                    return supported != 0, (<bytes>why).decode("utf-8", "replace")
            finally:
                free(why)
            size *= 2

    @property
    def thread_info(self):
        """Process-wide hardware and OpenMP limits."""
        from ._transport import thread_info
        return thread_info()

    def effective_threads(self, requested=0):
        """Thread team sizes for this model; zero requests automatic selection."""
        from ._transport import effective_threads
        return effective_threads(self, requested)

    @property
    def transport_matrix(self):
        """Capability matrix keyed by domain and species class, with reasons."""
        from ._transport import transport_matrix
        return transport_matrix(self)

    @property
    def surface2d(self):
        """``solver.surface2d`` — the :class:`Surface2D` overland-flow view.

        Mesh queries, per-triangle state, statistics, forcing, edge
        boundary conditions, and edge conveyance for the 2D diffusion-wave
        surface. Check :meth:`Surface2D.is_active` before use — a model
        with no ``[2D_*]`` sections has an inactive surface.

        @return: The cached L{Surface2D} view for this solver's engine.
        @rtype: Surface2D
        @raise ImportError: When the extension was built without 2D
            support.
        """
        if self._surface2d is None or not self._surface2d._is_current():
            from ._2d import Surface2D
            self._surface2d = Surface2D(self)
        return self._surface2d

    # ------------------------------------------------------------------
    # Runoff interface file
    # ------------------------------------------------------------------

    def open_runoff_interface_write(self, path) -> None:
        """Open the runoff interface file in SAVE mode."""
        self._refuse_borrowed("open_runoff_interface_write()")
        cdef bytes b = _path_to_str(path).encode('utf-8')
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self.handle
        cdef const char* p = b
        cdef int err
        with self._operation(<size_t>h):
            with nogil:
                err = swmm_runoff_iface_open_write(h, p)
        _check(err)

    def open_runoff_interface_read(self, path) -> None:
        """Open the runoff interface file in USE mode."""
        self._refuse_borrowed("open_runoff_interface_read()")
        cdef bytes b = _path_to_str(path).encode('utf-8')
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self.handle
        cdef const char* p = b
        cdef int err
        with self._operation(<size_t>h):
            with nogil:
                err = swmm_runoff_iface_open_read(h, p)
        _check(err)

    def save_runoff_step(self, dt) -> None:
        """Force one runoff substep snapshot to the open SAVE file.

        :param dt: Substep duration. Accepts :class:`timedelta` or a
            number of seconds.
        """
        self._refuse_borrowed("save_runoff_step()")
        cdef double dt_s
        if isinstance(dt, timedelta):
            dt_s = dt.total_seconds()
        else:
            dt_s = float(dt)
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self.handle
        cdef int err
        with self._operation(<size_t>h):
            with nogil:
                err = swmm_runoff_iface_save_step(h, dt_s)
        _check(err)

    def read_runoff_step(self) -> bool:
        """Read one substep from the USE-mode runoff interface file.

        :returns: ``True`` when a record was read, ``False`` on EOF.
        """
        self._refuse_borrowed("read_runoff_step()")
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self.handle
        cdef int has = 0
        cdef int err
        with self._operation(<size_t>h):
            with nogil:
                err = swmm_runoff_iface_read_step(h, &has)
        _check(err)
        return bool(has)

    def close_runoff_interface(self) -> None:
        """Close the runoff interface file. Idempotent."""
        self._refuse_borrowed("close_runoff_interface()")
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self.handle
        cdef int err
        with self._operation(<size_t>h):
            with nogil:
                err = swmm_runoff_iface_close(h)
        _check(err)

    # ------------------------------------------------------------------
    # Callbacks
    # ------------------------------------------------------------------

    def set_phase_callback(self, callback) -> None:
        """Read-only observer(phase, start_seconds, end_seconds); None unregisters.

        Do not mutate or recursively advance/close/destroy an engine in this
        callback. The first Python failure is raised after the native step returns.
        """
        self._refuse_borrowed("set_phase_callback()")
        self._access.require_idle()
        if callback is None:
            _check(swmm_set_phase_callback(self._handle, NULL, NULL))
            self._phase_cb = None
        else:
            state = Callback(self._access, callback)
            _check(swmm_set_phase_callback(self._handle, _phase_trampoline, <void*>state))
            self._phase_cb = state

    def set_step_begin_callback(self, callback) -> None:
        """Register a callback invoked at the start of each timestep.

        The callable receives ``(sim_time: float, dt: float)`` where
        ``sim_time`` is the current SWMM DateTime double and ``dt`` is
        seconds. Pass ``None`` to unregister.
        """
        self._refuse_borrowed("set_step_begin_callback()")
        self._access.require_idle()
        if callback is None:
            self._step_begin_cb = None
            _check(swmm_set_step_begin_callback(<SWMM_Engine><size_t>self.handle, NULL, NULL))
        else:
            self._step_begin_cb = Callback(self._access, callback)
            _check(swmm_set_step_begin_callback(
                <SWMM_Engine><size_t>self.handle, _step_begin_trampoline,
                <void*>self._step_begin_cb))

    def set_step_end_callback(self, callback) -> None:
        """Register a callback invoked at the end of each timestep."""
        self._refuse_borrowed("set_step_end_callback()")
        self._access.require_idle()
        if callback is None:
            self._step_end_cb = None
            _check(swmm_set_step_end_callback(<SWMM_Engine><size_t>self.handle, NULL, NULL))
        else:
            self._step_end_cb = Callback(self._access, callback)
            _check(swmm_set_step_end_callback(
                <SWMM_Engine><size_t>self.handle, _step_end_trampoline,
                <void*>self._step_end_cb))

    def set_warning_callback(self, callback) -> None:
        """Register a callback invoked on each non-fatal engine warning.

        The callable receives ``(code: int, message: str)``. Pass ``None``
        to unregister.
        """
        self._refuse_borrowed("set_warning_callback()")
        self._access.require_idle()
        if callback is None:
            self._warning_cb = None
            _check(swmm_set_warning_callback(<SWMM_Engine><size_t>self.handle, NULL, NULL))
        else:
            self._warning_cb = Callback(self._access, callback)
            _check(swmm_set_warning_callback(
                <SWMM_Engine><size_t>self.handle, _warning_trampoline,
                <void*>self._warning_cb))

    def set_progress_callback(self, callback) -> None:
        """Register a callback invoked as the simulation advances.

        The callable receives a single ``float`` — the elapsed fraction of
        the simulation in ``[0.0, 1.0]`` — suitable for driving a progress
        bar. Pass ``None`` to unregister.

        @param callback: A callable ``(elapsed_frac: float) -> bool | None``,
            or ``None`` to clear. Returning ``False`` requests a cancel: the
            next step raises :class:`EngineError` with ``ErrorCode.CANCELLED``
            (see :meth:`request_cancel`).
        """
        self._refuse_borrowed("set_progress_callback()")
        self._access.require_idle()
        if callback is None:
            self._progress_cb = None
            _check(swmm_set_progress_callback(<SWMM_Engine><size_t>self.handle, NULL, NULL))
        else:
            self._progress_cb = Callback(self._access, callback)
            _check(swmm_set_progress_callback(
                <SWMM_Engine><size_t>self.handle, _progress_trampoline,
                <void*>self._progress_cb))

    # ------------------------------------------------------------------
    # Context manager
    # ------------------------------------------------------------------

    def __enter__(self):
        self._refuse_borrowed("A with block")
        self.open()
        self.initialize()
        self.start()
        return self

    def __exit__(self, exc_type, exc_val, exc_tb):
        # Preserve a failing report/finalizer while still releasing every resource.
        cleanup_error = None
        for cleanup in (self.end, self.report, self.close, self.destroy):
            try:
                cleanup()
            except BaseException as error:
                if cleanup_error is None:
                    cleanup_error = error
        if exc_val is not None and cleanup_error is not None:
            if hasattr(exc_val, "add_note"):
                exc_val.add_note(f"Solver cleanup also failed: {cleanup_error}")
            else:
                exc_val.__context__ = cleanup_error
        if exc_type is None and cleanup_error is not None:
            raise cleanup_error
        return False

    def __repr__(self) -> str:
        try:
            st = self.state.name
        except Exception:
            st = "?"
        return f"<Solver state={st} inp={self._inp!r}>"


# =============================================================================
# View classes
# =============================================================================

# A small named-tuple-like record so events surface as ``(start, end)``
# accessible by attribute or index.
from collections import namedtuple
Event = namedtuple("Event", ["start", "end"])

# A user-flag schema definition record: ``(name, type, description)``
# where ``type`` is 0=BOOLEAN, 1=INTEGER, 2=REAL, 3=STRING.
UserFlagDef = namedtuple("UserFlagDef", ["name", "type", "description"])


class SimulationOptions(MutableMapping):
    """``solver.options`` view.

    Acts as a :class:`MutableMapping` over the string-keyed ``[OPTIONS]``
    block, *and* exposes the typed properties below for the dates and
    routing parameters that are awkward as raw strings.

    String-keyed access:

    .. code-block:: python

        solver.options["FLOW_UNITS"]            # 'CFS'
        solver.options["FLOW_UNITS"] = "CMS"

    Typed shortcuts (for keys whose natural type is not ``str``):

    .. code-block:: python

        solver.options.start_datetime           # datetime
        solver.options.routing_step             # timedelta
    """

    def __init__(self, solver):
        self._solver = solver
        # Sub-namespace for the [OPTIONS_EXT] block.
        self.ext = _OptionsExtView(solver)


    def __getitem__(self, key: str) -> str:
        try:
            return _options_get(self._solver, key)
        except BadParamError as e:
            raise KeyError(key) from e

    def __setitem__(self, key: str, value) -> None:
        _options_set(self._solver, key, value if isinstance(value, str) else str(value))

    def __delitem__(self, key: str) -> None:
        raise TypeError("SWMM options cannot be deleted; assign an empty string instead")

    def __iter__(self):
        # Every standard key the engine accepts (canonical spellings, [REPORT]
        # keys under their RPT_ prefix), in the engine's order.
        return iter(_options_keys())

    def __len__(self) -> int:
        return swmm_options_key_count()

    def __contains__(self, key) -> bool:
        if not isinstance(key, str):
            return False
        try:
            self[key]
            return True
        except KeyError:
            return False

    # Typed shortcuts mirror the Solver-level properties so users can write
    # ``solver.options.start_datetime`` as well as ``solver.start_datetime``.
    @property
    def start_datetime(self) -> datetime:
        return self._solver.start_datetime

    @start_datetime.setter
    def start_datetime(self, value: datetime) -> None:
        self._solver.start_datetime = value

    @property
    def end_datetime(self) -> datetime:
        return self._solver.end_datetime

    @end_datetime.setter
    def end_datetime(self, value: datetime) -> None:
        self._solver.end_datetime = value

    @property
    def report_start_datetime(self) -> datetime:
        return self._solver.report_start_datetime

    @report_start_datetime.setter
    def report_start_datetime(self, value: datetime) -> None:
        self._solver.report_start_datetime = value

    @property
    def routing_step(self) -> timedelta:
        return self._solver.routing_step

    @property
    def crs(self) -> str:
        return self._solver.crs

    def __repr__(self) -> str:
        return f"<SimulationOptions of {self._solver!r}>"


class _OptionsExtView(MutableMapping):
    """Sub-namespace for the ``[OPTIONS_EXT]`` block. Same protocol as
    :class:`SimulationOptions` but routes to the ``*_ext`` C entry points."""

    def __init__(self, solver):
        self._solver = solver

    def __getitem__(self, key: str) -> str:
        try:
            return _options_ext_get(self._solver, key)
        except BadParamError as e:
            raise KeyError(key) from e

    def __setitem__(self, key: str, value) -> None:
        _options_ext_set(
            self._solver,
            key,
            value if isinstance(value, str) else str(value),
        )

    def __delitem__(self, key: str) -> None:
        raise TypeError("SWMM extended options cannot be deleted")

    def __iter__(self):
        # 2D keys first (when the model has a 2D surface), then stored extension keys.
        return iter(_options_ext_keys(self._solver))

    def __len__(self) -> int:
        cdef int n = 0
        _check(swmm_options_ext_key_count(<SWMM_Engine><size_t>self._solver.handle, &n))
        return n


def _options_keys() -> tuple:
    cdef char buf[256]
    cdef int i
    keys = []
    for i in range(swmm_options_key_count()):
        _check(swmm_options_key_at(i, buf, sizeof(buf)))
        keys.append((<bytes>buf).decode('utf-8'))
    return tuple(keys)


def _options_ext_keys(solver) -> tuple:
    cdef SWMM_Engine h = <SWMM_Engine><size_t>solver.handle
    cdef int n = 0
    cdef int i
    _check(swmm_options_ext_key_count(h, &n))
    keys = []
    for i in range(n):
        keys.append(_read_engine_index_string(h, i, swmm_options_ext_key_at))
    return tuple(keys)


def _options_get(solver, str key) -> str:
    cdef SWMM_Engine h = <SWMM_Engine><size_t>solver.handle
    cdef bytes b = key.encode('utf-8')
    return _read_engine_key_string(h, b, swmm_options_get)


def _options_set(solver, str key, str value) -> None:
    cdef SWMM_Engine h = <SWMM_Engine><size_t>solver.handle
    cdef bytes b_key = key.encode('utf-8')
    cdef bytes b_val = value.encode('utf-8')
    _check(swmm_options_set(h, b_key, b_val))


def _options_ext_get(solver, str key) -> str:
    cdef SWMM_Engine h = <SWMM_Engine><size_t>solver.handle
    cdef bytes b = key.encode('utf-8')
    return _read_engine_key_string(h, b, swmm_options_get_ext)


def _options_ext_set(solver, str key, str value) -> None:
    cdef SWMM_Engine h = <SWMM_Engine><size_t>solver.handle
    cdef bytes b_key = key.encode('utf-8')
    cdef bytes b_val = value.encode('utf-8')
    _check(swmm_options_set_ext(h, b_key, b_val))


class UserFlags(MutableMapping):
    """``solver.userflags`` — typed name-keyed user-flag access.

    Reading the flag tries ``bool → int → real`` in order so callers see a
    Python value of the right native type. Writing chooses the matching
    C setter based on ``type(value)``.

    ``del solver.userflags[name]`` removes the flag's schema definition and
    every per-object value assigned to it (``swmm_userflag_undefine``).

    Beyond the mapping interface, the view exposes the ``[USER_FLAGS]``
    schema (:meth:`define`, :meth:`undefine`, :meth:`definitions`) and the
    ``[USER_FLAG_VALUES]`` per-object values (:meth:`get_value`,
    :meth:`set_value`, :meth:`clear_value`).
    """

    def __init__(self, solver):
        self._solver = solver

    def __getitem__(self, key):
        if not isinstance(key, str):
            raise TypeError(f"user flag name must be str, got {type(key).__name__}")
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self._solver.handle
        cdef bytes b = (<str>key).encode('utf-8')
        cdef int iv = 0
        cdef double dv = 0.0
        cdef _TextBufs t
        cdef int found = 0
        # Try bool first, then int, then real, then string (the scalar
        # store is the MODEL-scoped per-object value). If all four fail
        # the key isn't a user flag at all.
        cdef int rc = swmm_userflag_get_bool(h, b, &iv)
        if rc == 0:
            return bool(iv)
        rc = swmm_userflag_get_int(h, b, &iv)
        if rc == 0:
            return int(iv)
        rc = swmm_userflag_get_real(h, b, &dv)
        if rc == 0:
            return float(dv)
        _tb_open(&t, 1)
        try:
            while True:
                rc = swmm_userflag_value_get(h, b"MODEL", b"", b, t.p[0], t.size, &found)
                if rc != 0 or not found or not _tb_retry(&t):
                    break
            if rc == 0 and found:
                return _tb_str(&t, 0)
        finally:
            _tb_close(&t)
        raise KeyError(key)

    def __setitem__(self, key, value):
        if not isinstance(key, str):
            raise TypeError(f"user flag name must be str, got {type(key).__name__}")
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self._solver.handle
        cdef bytes b = (<str>key).encode('utf-8')
        cdef bytes b_val
        if isinstance(value, bool):
            _check(swmm_userflag_set_bool(h, b, 1 if value else 0))
        elif isinstance(value, int):
            _check(swmm_userflag_set_int(h, b, <int>value))
        elif isinstance(value, float):
            _check(swmm_userflag_set_real(h, b, <double>value))
        elif isinstance(value, str):
            # Mirror the typed setters: auto-define as STRING, then store
            # the MODEL-scoped value.
            _check(swmm_userflag_define(h, b, 3, b""))
            b_val = (<str>value).encode('utf-8')
            _check(swmm_userflag_value_set(h, b"MODEL", b"", b, b_val))
        else:
            raise TypeError(
                "user flag value must be bool, int, float, or str; got "
                + type(value).__name__
            )

    def __delitem__(self, key):
        if not isinstance(key, str):
            raise TypeError(f"user flag name must be str, got {type(key).__name__}")
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self._solver.handle
        cdef bytes b = (<str>key).encode('utf-8')
        if swmm_userflag_undefine(h, b) != 0:
            raise KeyError(key)

    def __iter__(self):
        return iter([d.name for d in self.definitions()])

    def __len__(self) -> int:
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self._solver.handle
        cdef int v = 0
        _check(swmm_userflag_def_count(h, &v))
        return v

    def __contains__(self, key) -> bool:
        try:
            self[key]
            return True
        except KeyError:
            return False
        except TypeError:
            return False

    # -- [USER_FLAGS] schema definitions -----------------------------------

    def define(self, str name, int type, str description="") -> None:
        """Define (or redefine) a user flag (C{[USER_FLAGS]} schema).

        Redefining an existing name overwrites its definition; previously
        assigned per-object values are kept as-is.

        @param name: Flag name (stored uppercase).
        @type name: str
        @param type: Flag type: 0=BOOLEAN, 1=INTEGER, 2=REAL, 3=STRING
            (see L{UserFlagType}).
        @type type: int
        @param description: Optional description.
        @type description: str
        @return: None
        @rtype: None
        @raise EngineError: On empty name or invalid type.
        """
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self._solver.handle
        cdef bytes b_name = name.encode('utf-8')
        cdef bytes b_desc = description.encode('utf-8')
        _check(swmm_userflag_define(h, b_name, type, b_desc))

    def undefine(self, str name) -> None:
        """Remove a flag definition and all its per-object values.

        @param name: Flag name (case-insensitive).
        @type name: str
        @return: None
        @rtype: None
        @raise EngineError: If the flag is not defined.
        """
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self._solver.handle
        cdef bytes b = name.encode('utf-8')
        _check(swmm_userflag_undefine(h, b))

    def definitions(self) -> list:
        """Return every user-flag schema definition, in insertion order.

        @return: List of L{UserFlagDef} named tuples
            C{(name, type, description)}.
        @rtype: list[UserFlagDef]
        @raise EngineError: On C API failure.
        """
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self._solver.handle
        cdef int n = 0
        cdef int t = 0
        cdef _TextBufs tb
        _check(swmm_userflag_def_count(h, &n))
        out = []
        _tb_open(&tb, 2)
        try:
            for i in range(n):
                while True:
                    _check(swmm_userflag_def_get(h, i, tb.p[0], tb.size, &t,
                                                 tb.p[1], tb.size))
                    if not _tb_retry(&tb):
                        break
                out.append(UserFlagDef(_tb_str(&tb, 0), t,
                                       _tb_str(&tb, 1)))
        finally:
            _tb_close(&tb)
        return out

    # -- [USER_FLAG_VALUES] per-object values -------------------------------

    def get_value(self, str obj_type, str obj_name, str flag_name):
        """Return the flag value assigned to a specific object, as a string.

        String form is symmetric with the INP encoding: BOOLEAN as
        C{YES}/C{NO}, INTEGER as a decimal, REAL as C{%g}, STRING verbatim.

        @param obj_type: Object type token (e.g. C{"NODE"}, C{"LINK"},
            C{"SUBCATCHMENT"}); case-insensitive.
        @type obj_type: str
        @param obj_name: Object identifier (case-preserved).
        @type obj_name: str
        @param flag_name: Flag name (case-insensitive).
        @type flag_name: str
        @return: The value string, or C{None} when no value is assigned.
        @rtype: str or None
        @raise EngineError: On C API failure.
        """
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self._solver.handle
        cdef bytes b_type = obj_type.encode('utf-8')
        cdef bytes b_name = obj_name.encode('utf-8')
        cdef bytes b_flag = flag_name.encode('utf-8')
        cdef _TextBufs t
        cdef int found = 0
        _tb_open(&t, 1)
        try:
            while True:
                _check(swmm_userflag_value_get(h, b_type, b_name, b_flag,
                                               t.p[0], t.size, &found))
                if not found:
                    return None
                if not _tb_retry(&t):
                    break
            return _tb_str(&t, 0)
        finally:
            _tb_close(&t)

    def set_value(self, str obj_type, str obj_name, str flag_name,
                  str value) -> None:
        """Assign a flag value to a specific object from a string.

        The flag must already be defined (its declared type drives parsing).
        BOOLEAN accepts C{YES}/C{NO}/C{TRUE}/C{FALSE}/C{1}/C{0}; INTEGER a
        decimal integer; REAL a decimal number; STRING is stored verbatim.

        @param obj_type: Object type token; case-insensitive.
        @type obj_type: str
        @param obj_name: Object identifier (case-preserved).
        @type obj_name: str
        @param flag_name: Flag name (case-insensitive); must be defined.
        @type flag_name: str
        @param value: Value string parsed per the flag's declared type.
        @type value: str
        @return: None
        @rtype: None
        @raise EngineError: On undefined flag or a value that does not
            parse as the declared type.
        """
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self._solver.handle
        cdef bytes b_type = obj_type.encode('utf-8')
        cdef bytes b_name = obj_name.encode('utf-8')
        cdef bytes b_flag = flag_name.encode('utf-8')
        cdef bytes b_val = value.encode('utf-8')
        _check(swmm_userflag_value_set(h, b_type, b_name, b_flag, b_val))

    def clear_value(self, str obj_type, str obj_name, str flag_name) -> None:
        """Remove the flag value assigned to a specific object (mark unset).

        Clearing an unassigned value succeeds (idempotent).

        @param obj_type: Object type token; case-insensitive.
        @type obj_type: str
        @param obj_name: Object identifier (case-preserved).
        @type obj_name: str
        @param flag_name: Flag name (case-insensitive).
        @type flag_name: str
        @return: None
        @rtype: None
        @raise EngineError: On C API failure.
        """
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self._solver.handle
        cdef bytes b_type = obj_type.encode('utf-8')
        cdef bytes b_name = obj_name.encode('utf-8')
        cdef bytes b_flag = flag_name.encode('utf-8')
        _check(swmm_userflag_value_clear(h, b_type, b_name, b_flag))


class EventsView(MutableSequence):
    """``solver.events`` — ``MutableSequence[Event]`` for the ``[EVENTS]`` block.

    Each entry is an :class:`Event` named tuple with ``.start`` and ``.end``
    attributes typed as :class:`datetime.datetime`.

    .. code-block:: python

        solver.events.append(start=datetime(2024,1,1), end=datetime(2024,1,2))
        for ev in solver.events:
            print(ev.start, ev.end)
        del solver.events[0]
        solver.events.clear()
    """

    def __init__(self, solver):
        self._solver = solver

    def _count(self) -> int:
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self._solver.handle
        cdef int v = 0
        _check(swmm_events_count(h, &v))
        return v

    def __len__(self) -> int:
        return self._count()

    def __getitem__(self, idx):
        if isinstance(idx, slice):
            return [self[i] for i in range(*idx.indices(len(self)))]
        if not isinstance(idx, int):
            raise TypeError(
                "Event index must be int or slice, got " + type(idx).__name__
            )
        n = len(self)
        if idx < 0:
            idx += n
        if idx < 0 or idx >= n:
            raise IndexError(idx)
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self._solver.handle
        cdef double s = 0.0
        cdef double e = 0.0
        _check(swmm_events_get(h, idx, &s, &e))
        return Event(oadate_to_datetime(s), oadate_to_datetime(e))

    def __setitem__(self, idx, value):
        if not isinstance(idx, int):
            raise TypeError("Event index must be int")
        n = len(self)
        if idx < 0:
            idx += n
        if idx < 0 or idx >= n:
            raise IndexError(idx)
        start, end = self._unpack(value)
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self._solver.handle
        _check(swmm_events_set(
            h, idx, datetime_to_oadate(start), datetime_to_oadate(end)))

    def __delitem__(self, idx):
        if not isinstance(idx, int):
            raise TypeError("Event index must be int")
        n = len(self)
        if idx < 0:
            idx += n
        if idx < 0 or idx >= n:
            raise IndexError(idx)
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self._solver.handle
        _check(swmm_events_remove(h, idx))

    def insert(self, idx, value):
        """Insert *value* at *idx* (emulated via clear + re-add; the C event API is append-only)."""
        # The C API only supports append; emulate insert by clearing and
        # re-adding. For ``idx >= len(self)`` this degenerates to append.
        n = len(self)
        if idx < 0:
            idx += n
        idx = max(0, min(idx, n))
        existing = [self[i] for i in range(n)]
        existing.insert(idx, value)
        self.clear()
        for ev in existing:
            self.append(ev)

    def append(self, value):
        """Append a reporting / hot-start event *value*."""
        start, end = self._unpack(value)
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self._solver.handle
        cdef int new_idx = -1
        _check(swmm_events_add(
            h, datetime_to_oadate(start), datetime_to_oadate(end), &new_idx))

    def clear(self):
        """Remove all scheduled events."""
        cdef SWMM_Engine h = <SWMM_Engine><size_t>self._solver.handle
        _check(swmm_events_clear(h))

    @staticmethod
    def _unpack(value):
        """Accept Event(start, end), (start, end), or {'start':..., 'end':...}."""
        if isinstance(value, Event):
            return value.start, value.end
        if isinstance(value, dict):
            return value["start"], value["end"]
        try:
            s, e = value
            return s, e
        except (TypeError, ValueError) as exc:
            raise TypeError(
                "Event entry must be an Event, (start, end) tuple, or "
                "dict with 'start'/'end' keys"
            ) from exc

    def __repr__(self) -> str:
        try:
            return f"<EventsView n={len(self)}>"
        except EngineError:
            return "<EventsView (engine closed)>"


# =============================================================================
# Module-level convenience functions — raise on failure now (no int rc).
# =============================================================================

def run(inp, rpt=None, out=None, *, plugin_lib=None) -> None:
    """Run a SWMM simulation from start to finish in a single call.

    :raises EngineError: On any non-zero C return.
    """
    cdef bytes b_inp = _path_to_str(inp).encode('utf-8')
    cdef bytes b_rpt = _path_to_str(rpt).encode('utf-8')
    cdef bytes b_out = _path_to_str(out).encode('utf-8')
    cdef bytes b_plugin
    cdef const char* c_plugin = NULL
    cdef const char* c_inp = b_inp
    cdef const char* c_rpt = b_rpt
    cdef const char* c_out = b_out
    cdef int rc
    pl = _path_to_str(plugin_lib) if plugin_lib else None
    if pl:
        b_plugin = pl.encode('utf-8')
        c_plugin = b_plugin
    with nogil:
        rc = swmm_engine_run(c_inp, c_rpt, c_out, c_plugin)
    _check(rc)


def run_with_callback(inp, rpt=None, out=None,
                      callback=None, *, plugin_lib=None) -> None:
    """Run a SWMM simulation with an optional progress callback.

    The GIL is released while the engine runs, so other Python threads keep
    running; the callback reacquires it.

    :param callback: A callable receiving ``(progress: float)`` where
        progress is in ``[0, 1]``. ``None`` to disable. A callback that returns
        ``False`` cancels the run: it stops at the next step, the results so
        far are finalized and written, and :class:`EngineError` with
        :attr:`ErrorCode.CANCELLED` is raised.
    :raises EngineError: On any non-zero C return.
    """
    cdef bytes b_inp = _path_to_str(inp).encode('utf-8')
    cdef bytes b_rpt = _path_to_str(rpt).encode('utf-8')
    cdef bytes b_out = _path_to_str(out).encode('utf-8')
    cdef bytes b_plugin
    cdef const char* c_plugin = NULL
    cdef const char* c_inp = b_inp
    cdef const char* c_rpt = b_rpt
    cdef const char* c_out = b_out
    cdef void* user_data
    cdef int rc
    pl = _path_to_str(plugin_lib) if plugin_lib else None
    if pl:
        b_plugin = pl.encode('utf-8')
        c_plugin = b_plugin
    if callback is None:
        with nogil:
            rc = swmm_engine_run(c_inp, c_rpt, c_out, c_plugin)
        _check(rc)
        return
    user_data = <void*>callback
    with nogil:
        rc = swmm_engine_run_with_callback(c_inp, c_rpt, c_out, c_plugin,
                                           _progress_trampoline, user_data)
    _check(rc)


cdef extern from "openswmm/engine/openswmm_model.h":
    int swmm_model_write_compat(SWMM_Engine, const char*, int)


cdef const char* _stage_mapper(void* data, const char* path, int kind) noexcept with gil:
    # Storage lives in state until the next callback, as required by the API.
    try:
        state = <object>data
        state.map(path.decode('utf-8'), kind)
        return <const char*>state.storage if state.error is None else NULL
    except BaseException as error:
        (<object>data).error = error
        return NULL

cdef extern from "openswmm/engine/openswmm_model.h":
    ctypedef const char* (*SWMM_StageOutputCallback)(void*, const char*, int) noexcept
    int swmm_model_write_staged(SWMM_Engine, const char*, SWMM_StageOutputCallback, void*)

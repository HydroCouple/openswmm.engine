
from ._coupling import Coupling
from ._groundwater import Groundwater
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
Engine Lifecycle (Pythonic v1 surface)
======================================

:author: Caleb Buahin
:copyright: Copyright (c) 2026 Caleb Buahin
:license: Apache-2.0

Type stubs for :mod:`openswmm.engine._solver`.
"""

from collections.abc import MutableMapping, MutableSequence, Sequence
from datetime import datetime, timedelta
from os import PathLike
from typing import TYPE_CHECKING, Any, Callable, Iterator, NamedTuple, Optional, Union

from ._enums import EngineState, FlowUnits

if TYPE_CHECKING:
    from ._split import SplitParticipant, MaterialSplitParticipant
    from ._passive_exchange import PassiveExchange
    from ._results import Results
    # Imports for type-checking only — avoids cycles at runtime because the
    # collection modules import Solver themselves.
    from ._2d import Surface2D
    from ._climate import Climate
    from ._checkpoint import Checkpoints
    from ._snow import Snow
    from ._controls import Controls
    from ._edit import ModelEditor
    from ._forcing import Forcing
    from ._gages import Gages
    from ._heat import Heat
    from ._hotstart import RestartSettings, SaveSchedule
    from ._infrastructure import Infrastructure
    from ._inflows import Inflows
    from ._initial_quality import InitialQuality
    from ._links import Links
    from ._massbalance import MassBalance
    from ._nodes import Nodes
    from ._pollutants import Pollutants
    from ._process_components import ProcessComponents
    from ._quality import Quality
    from ._reactions import Reactions
    from ._spatial import Spatial
    from ._water_age import WaterAge
    from ._statistics import Statistics
    from ._subcatchments import Aquifers, Snowpacks, Subcatchments
    from ._tables import Patterns, Tables

# Re-exported exception hierarchy. Canonical definitions in :mod:`_exceptions`.
from ._exceptions import (
    BadHandleError as BadHandleError,
    BadIndexError as BadIndexError,
    BadParamError as BadParamError,
    CRSError as CRSError,
    DependencyError as DependencyError,
    EngineError as EngineError,
    FileError as FileError,
    HotStartError as HotStartError,
    LifecycleError as LifecycleError,
    NumericalError as NumericalError,
    ParseError as ParseError,
    PluginError as PluginError,
)

_PathLike = Union[str, PathLike[str]]

GEOPACKAGE_PLUGIN_ID: str = "org.hydrocouple.openswmm.plugins.geopackage"


# ---------------------------------------------------------------------------
# Event record
# ---------------------------------------------------------------------------


class Event(NamedTuple):
    start: datetime
    end: datetime


# ---------------------------------------------------------------------------
# View classes (returned by Solver.options / .userflags / .events)
# ---------------------------------------------------------------------------


class SimulationOptions(MutableMapping[str, str]):
    """View over the ``[OPTIONS]`` block. See :class:`Solver.options`."""

    ext: "_OptionsExtView"

    def __init__(self, solver: "Solver") -> None: ...

    # MutableMapping protocol
    def __getitem__(self, key: str) -> str: ...
    def __setitem__(self, key: str, value: Any) -> None: ...
    def __delitem__(self, key: str) -> None: ...
    def __iter__(self) -> Iterator[str]: ...
    def __len__(self) -> int: ...
    def __contains__(self, key: object) -> bool: ...

    # Typed shortcuts
    @property
    def start_datetime(self) -> datetime: ...
    @start_datetime.setter
    def start_datetime(self, value: datetime) -> None: ...
    @property
    def end_datetime(self) -> datetime: ...
    @end_datetime.setter
    def end_datetime(self, value: datetime) -> None: ...
    @property
    def report_start_datetime(self) -> datetime: ...
    @report_start_datetime.setter
    def report_start_datetime(self, value: datetime) -> None: ...
    @property
    def routing_step(self) -> timedelta: ...
    @property
    def crs(self) -> str: ...


class _OptionsExtView(MutableMapping[str, str]):
    """Sub-mapping for the ``[OPTIONS_EXT]`` block."""

    def __init__(self, solver: "Solver") -> None: ...
    def __getitem__(self, key: str) -> str: ...
    def __setitem__(self, key: str, value: Any) -> None: ...
    def __delitem__(self, key: str) -> None: ...
    def __iter__(self) -> Iterator[str]: ...
    def __len__(self) -> int: ...


class UserFlagDef(NamedTuple):
    """A ``[USER_FLAGS]`` schema definition: ``(name, type, description)``.

    ``type`` is 0=BOOLEAN, 1=INTEGER, 2=REAL, 3=STRING
    (see :class:`UserFlagType`).
    """

    name: str
    type: int
    description: str


class UserFlags(MutableMapping[str, Union[bool, int, float, str]]):
    """Typed user-flag mapping. See :class:`Solver.userflags`."""

    def __init__(self, solver: "Solver") -> None: ...
    def __getitem__(self, key: str) -> Union[bool, int, float, str]: ...
    def __setitem__(self, key: str, value: Union[bool, int, float, str]) -> None: ...
    def __delitem__(self, key: str) -> None: ...
    def __iter__(self) -> Iterator[str]: ...
    def __len__(self) -> int: ...
    def __contains__(self, key: object) -> bool: ...

    # [USER_FLAGS] schema definitions
    def define(self, name: str, type: int, description: str = "") -> None: ...
    def undefine(self, name: str) -> None: ...
    def definitions(self) -> list[UserFlagDef]: ...

    # [USER_FLAG_VALUES] per-object values
    def get_value(self, obj_type: str, obj_name: str, flag_name: str) -> Optional[str]: ...
    def set_value(self, obj_type: str, obj_name: str, flag_name: str, value: str) -> None: ...
    def clear_value(self, obj_type: str, obj_name: str, flag_name: str) -> None: ...


class EventsView(MutableSequence[Event]):
    """``[EVENTS]`` block as a ``MutableSequence``. See :class:`Solver.events`."""

    def __init__(self, solver: "Solver") -> None: ...
    def __len__(self) -> int: ...
    def __getitem__(self, idx: Any) -> Any: ...
    def __setitem__(self, idx: Any, value: Any) -> None: ...
    def __delitem__(self, idx: Any) -> None: ...
    def insert(self, idx: int, value: Any) -> None: ...
    def append(self, value: Any) -> None: ...
    def clear(self) -> None: ...


# ---------------------------------------------------------------------------
# Module-level free functions
# ---------------------------------------------------------------------------


class BackendInfo(NamedTuple):
    """Whether a compute backend is usable on this machine; from ``backend_info()``."""
    usable: bool
    device_name: str
    device_mem_bytes: int
    reason: str


class GpuDevice(NamedTuple):
    """One device a GPU backend's plugin can run on; from ``gpu_devices()``."""
    index: int  # type: ignore[assignment]  # hides tuple.index()
    usable: bool
    name: str
    mem_bytes: int
    compute: str
    pci_bus_id: str
    reason: str


class InputError(NamedTuple):
    """One error recorded while opening a model, with the input row it was found at
    (``section == ""`` and ``line == 0`` when it has none)."""
    message: str
    section: str
    line: int


def backend_info(solver: int, backend: str) -> BackendInfo:
    """Whether a compute backend is installed and usable on this machine, without a model."""
    ...


def gpu_set_device(index: int) -> None:
    """Choose the GPU device this process's device backends run on; -1 for each backend's first.
    Process-wide; ``OPENSWMM_GPU_DEVICE`` overrides it."""
    ...


def gpu_device() -> int:
    """The GPU device index this process asks for; -1 for each backend's first device."""
    ...


def gpu_devices(backend: str) -> list[GpuDevice]:
    """The devices a backend's plugin (OMP, CUDA, HIP or SYCL) sees; empty when it is not
    installed or sees none."""
    ...


def gpu_active_device(backend: str) -> int:
    """The device a backend's plugin runs on in this process, or -1 before any run started it."""
    ...


def abi_tag() -> str:
    """Return the immutable C ABI identity of the engine loaded by these bindings.

    Compare it with a native host's engine identity before sharing handles.
    This query creates no solver and is valid before opening a model.
    The wheel's ``openswmm/engine/_abi.json`` records its expected build identity.
    """
    ...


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
    ...


def plugin_search_path_add(directory: _PathLike) -> None:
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
    ...


def run(
    inp: _PathLike,
    rpt: Optional[_PathLike] = None,
    out: Optional[_PathLike] = None,
    *,
    plugin_lib: Optional[_PathLike] = None,
) -> None:
    """Run a SWMM simulation start-to-finish. Raises :class:`EngineError` on
    failure."""
    ...


def run_with_callback(
    inp: _PathLike,
    rpt: Optional[_PathLike] = None,
    out: Optional[_PathLike] = None,
    callback: Optional[Callable[[float], Optional[bool]]] = None,
    *,
    plugin_lib: Optional[_PathLike] = None,
) -> None:
    """Run a SWMM simulation with an optional progress callback; the GIL is
    released while the engine runs. A callback that returns ``False`` cancels
    the run at its next step: the accepted steps are finalized and reported,
    and :class:`EngineError` with ``ErrorCode.CANCELLED`` is raised. Raises
    :class:`EngineError` on failure."""
    ...


# ---------------------------------------------------------------------------
# Solver
# ---------------------------------------------------------------------------


from ._transport import Transport, ThreadInfo, EffectiveThreads, TransportCell
from ._enums import TransportDomain, TransportClass, InpProfile

class Solver:
    """SWMM engine lifecycle manager.

    Accepts ``str`` or :class:`pathlib.Path` for every file argument.

    .. code-block:: python

        from datetime import timedelta
        from openswmm.engine import Solver

        with Solver("model.inp", "model.rpt", "model.out") as s:
            for elapsed in s.steps():
                if elapsed >= timedelta(hours=24):
                    break
    """
    def write_staged(self, final_path: _PathLike, mapper: Callable[[str, int], _PathLike | None]) -> None: ...
    def write_compat(self, path: _PathLike, profile: InpProfile) -> None: ...

    def fv_device_supported(self) -> tuple[bool, str]: ...
    @property
    def thread_info(self) -> ThreadInfo: ...
    def effective_threads(self, requested: int = ...) -> EffectiveThreads: ...
    @property
    def transport_matrix(self) -> dict[TransportDomain, dict[TransportClass, TransportCell]]: ...
    @property
    def transport(self) -> Transport: ...


    def __init__(
        self,
        inp: _PathLike = "",
        rpt: Optional[_PathLike] = None,
        out: Optional[_PathLike] = None,
        *,
        plugin_lib: Optional[_PathLike] = None,
    ) -> None: ...

    # ------------- Lifecycle (raise on failure) -------------
    @staticmethod
    def from_handle(address: int, *, owns: bool = False) -> Solver:
        """Wrap a host's engine; borrowed unless ``owns``, usable only on this thread."""
        ...
    def create(self) -> None: ...
    def set_lenient_open(self, on: bool = ...) -> None: ...
    def open(self, plugin_lib: Optional[_PathLike] = None) -> None: ...
    def open_metadata(self) -> None: ...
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
        ...
    def initialize(self) -> None: ...
    def start(self, save_results: bool = True) -> None: ...
    def set_run_actor(
        self, author: str, agent_session: Optional[str] = ..., app: Optional[str] = ...
    ) -> None:
        """Name who starts this run; a GeoPackage results file records them."""
        ...
    def set_run_controller(
        self,
        name: str,
        version: Optional[str] = ...,
        digest: Optional[str] = ...,
        uri: Optional[str] = ...,
    ) -> None:
        """Name what drives this run; a GeoPackage results file records it."""
        ...
    def set_run_series(self, family: str) -> None:
        """Write an optional series family such as ``"RDII"`` or ``"INFLOWS"``, for this run only."""
        ...
    def set_run_writers(
        self,
        output_writer: str,
        report_writer: Optional[str] = ...,
        path: Optional[_PathLike] = ...,
    ) -> None:
        """Also write this run's results and report with plugin writers, for this run only."""
        ...
    def open_results(self, *, surface: Optional[_PathLike] = ..., live: bool = ...) -> "Results":
        """Open independent results after end(); live=True opens only 1D output."""
        ...
    def advance_to(self, seconds: float) -> timedelta: ...
    @property
    def coupling(self) -> Coupling: ...
    @property
    def groundwater2d(self) -> Groundwater: ...
    def step(self) -> timedelta: ...
    def stride(self, n_steps: int) -> timedelta: ...
    def request_cancel(self) -> None:
        """Ask the running simulation to stop at its next step: that ``step()``, ``stride()`` or
        ``advance_to()`` raises ``EngineError`` with ``ErrorCode.CANCELLED`` and the engine stays
        running, so ``end()`` finalizes normally. May be called from another thread."""
        ...
    def end(self) -> None: ...
    def report(self) -> None: ...
    def close(self) -> None: ...
    def destroy(self) -> None: ...
    def run(self) -> None: ...

    # ------------- Iteration helpers -------------
    def steps(self) -> Iterator[timedelta]: ...
    def until(self, target: Union[datetime, timedelta]) -> timedelta: ...

    # ------------- Typed properties -------------
    @property
    def elapsed(self) -> timedelta: ...
    @property
    def state(self) -> EngineState: ...
    @property
    def handle(self) -> int: ...
    @property
    def open_errors(self) -> list[str]: ...
    @property
    def open_error_locations(self) -> list[InputError]: ...
    @property
    def open_warnings(self) -> list[str]: ...
    @property
    def generation(self) -> int: ...
    @property
    def routing_step(self) -> timedelta: ...
    @property
    def crs(self) -> str: ...
    @property
    def is_between_events(self) -> bool: ...

    @property
    def steady_state_skip(self) -> bool: ...
    @steady_state_skip.setter
    def steady_state_skip(self, value: bool) -> None: ...

    @property
    def start_datetime(self) -> datetime: ...
    @start_datetime.setter
    def start_datetime(self, value: datetime) -> None: ...
    @property
    def end_datetime(self) -> datetime: ...
    @end_datetime.setter
    def end_datetime(self, value: datetime) -> None: ...
    @property
    def report_start_datetime(self) -> datetime: ...
    @report_start_datetime.setter
    def report_start_datetime(self, value: datetime) -> None: ...
    @property
    def current_datetime(self) -> datetime: ...
    @property
    def sim_start_time(self) -> datetime:
        """Resolved simulation start (``swmm_get_start_time``).

        @rtype: datetime
        """
        ...
    @property
    def sim_end_time(self) -> datetime:
        """Resolved simulation end (``swmm_get_end_time``).

        @rtype: datetime
        """
        ...
    @property
    def event_count(self) -> int:
        """Number of ``[EVENTS]`` entries on the model.

        @rtype: int
        """
        ...

    # ------------- Units -------------
    @property
    def flow_units(self) -> FlowUnits:
        """The model's flow-unit system, resolved from ``FLOW_UNITS``.

        @return: Active flow-unit system; read this to interpret the
            project-unit magnitudes returned by all getters.
        @rtype: L{FlowUnits}
        """
        ...
    @property
    def unit_system(self) -> str:
        """``'US'`` (CFS/GPM/MGD) or ``'SI'`` (CMS/LPS/MLD).

        @rtype: str
        """
        ...
    # ------------- Views -------------
    @property
    def options(self) -> SimulationOptions: ...
    @property
    def userflags(self) -> UserFlags: ...
    @property
    def events(self) -> EventsView: ...
    def frozen_ground_rows(self, mesh: bool = ...) -> dict[str, tuple[float, ...]]: ...
    def set_frozen_ground(self, name: str, values: Sequence[float], mesh: bool = ...) -> None: ...
    def remove_frozen_ground(self, name: str, mesh: bool = ...) -> None: ...

    # ------------- Collection accessors (typed) -------------
    @property
    def nodes(self) -> "Nodes": ...
    @property
    def links(self) -> "Links": ...
    @property
    def subcatchments(self) -> "Subcatchments": ...
    @property
    def aquifers(self) -> "Aquifers": ...
    @property
    def snowpacks(self) -> "Snowpacks": ...
    @property
    def gages(self) -> "Gages": ...
    @property
    def pollutants(self) -> "Pollutants": ...
    @property
    def tables(self) -> "Tables": ...
    @property
    def patterns(self) -> "Patterns": ...
    @property
    def inflows(self) -> "Inflows": ...
    @property
    def controls(self) -> "Controls": ...
    @property
    def forcing(self) -> "Forcing": ...
    @property
    def climate(self) -> "Climate": ...
    @property
    def checkpoints(self) -> "Checkpoints": ...
    @property
    def snow(self) -> "Snow": ...
    @property
    def infrastructure(self) -> "Infrastructure": ...
    @property
    def spatial(self) -> "Spatial": ...
    @property
    def quality(self) -> "Quality": ...
    @property
    def initial_quality(self) -> "InitialQuality": ...
    @property
    def reactions(self) -> "Reactions": ...
    @property
    def heat(self) -> "Heat": ...
    @property
    def water_age(self) -> "WaterAge": ...
    @property
    def process_components(self) -> "ProcessComponents": ...
    @property
    def statistics(self) -> "Statistics": ...
    @property
    def mass_balance(self) -> "MassBalance": ...
    @property
    def editor(self) -> "ModelEditor": ...
    @property
    def save_schedule(self) -> "SaveSchedule": ...
    @property
    def restart(self) -> "RestartSettings": ...
    @property
    def surface2d(self) -> "Surface2D": ...

    # ------------- Model write -------------
    def write(self, path: _PathLike) -> None: ...
    def write_with_plugin(self, path: _PathLike, output_plugin_id: str = ...) -> None: ...
    def write_geopackage(self, path: _PathLike, crs: Optional[str] = ...) -> None: ...

    # ------------- [PLUGINS] rows -------------
    def plugins_count(self) -> int:
        """Number of ``[PLUGINS]`` rows on the engine."""
        ...
    def plugin_get(self, idx: int) -> tuple[str, str]:
        """One ``[PLUGINS]`` row by index: ``(path_or_id, args)``, args space-joined."""
        ...
    def plugin_set(self, path_or_id: str, args: str = "") -> None:
        """Add a ``[PLUGINS]`` row, or replace the args of the row with this path or id."""
        ...
    def plugin_remove(self, path_or_id: str) -> None:
        """Remove the ``[PLUGINS]`` row with this path or id; nothing when there is none."""
        ...

    # ------------- Runoff interface file -------------
    def open_runoff_interface_write(self, path: _PathLike) -> None: ...
    def open_runoff_interface_read(self, path: _PathLike) -> None: ...
    def save_runoff_step(self, dt: Union[timedelta, float]) -> None: ...
    def read_runoff_step(self) -> bool: ...
    def close_runoff_interface(self) -> None: ...

    # ------------- Callbacks -------------
    @property
    def split(self) -> SplitParticipant: ...
    @property
    def material_split(self) -> MaterialSplitParticipant: ...
    @property
    def passive_exchange(self) -> PassiveExchange: ...
    def set_phase_callback(self, callback: Callable[[int, float, float], None] | None) -> None: ...
    def set_step_begin_callback(
        self, callback: Optional[Callable[[float, float], None]]
    ) -> None: ...
    def set_step_end_callback(
        self, callback: Optional[Callable[[float, float], None]]
    ) -> None: ...
    def set_warning_callback(
        self, callback: Optional[Callable[[int, str], None]]
    ) -> None: ...
    def set_progress_callback(
        self, callback: Optional[Callable[[float], Optional[bool]]]
    ) -> None:
        """Register a progress callback receiving the elapsed fraction [0, 1].

        @param callback: ``(elapsed_frac: float) -> bool | None`` or ``None``
            to clear. Returning ``False`` requests a cancel: the next step
            raises :class:`EngineError` with ``ErrorCode.CANCELLED`` (see
            :meth:`request_cancel`).
        """
        ...

    # ------------- Context manager -------------
    def __enter__(self) -> "Solver": ...
    def __exit__(
        self,
        exc_type: Optional[type],
        exc_val: Optional[BaseException],
        exc_tb: Optional[object],
    ) -> bool: ...
    def __repr__(self) -> str: ...

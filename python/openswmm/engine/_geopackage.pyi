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
GeoPackage Access
=================

:author: Caleb Buahin
:copyright: Copyright (c) 2026 Caleb Buahin
:license: Apache-2.0

Type stubs for :mod:`openswmm.engine._geopackage`.

The :class:`GeoPackage` class provides read/write access to SWMM GeoPackage
databases for querying multi-run simulation results, importing observed data,
and performing spatial analysis.

This module is optional - it is only available when the package is built
with ``OPENSWMM_WITH_GEOPACKAGE=ON``.
"""

from types import TracebackType
from typing import (Any, Dict, List, Literal, NamedTuple, Optional, Sequence, Tuple, Type,
                    Union)

from ._exceptions import GeoPackageError

import numpy as np
import numpy.typing as npt


class ResultObject(NamedTuple):
    """One object a run reports."""

    object_id: str
    sub_id: Optional[str]


class ResultVariable(NamedTuple):
    """One variable a run reports."""

    name: str
    category: str
    units: Optional[str]
    units_us: Optional[str]


class RunFacts(NamedTuple):
    """What a run was and how it ended.

    Dates are days since 12/30/1899, C{report_step} is seconds and the
    continuity errors are percent. A number the file does not hold is NaN.
    """
    start_date: float
    end_date: float
    report_step: float
    continuity_error_runoff: float
    continuity_error_flow: float
    continuity_error_quality: float
    flow_units: Optional[int]
    step_count: int
    status: str
    engine_version: str


class ControlAction(NamedTuple):
    """One setting a rule or an API call changed during a run."""

    seq: int
    elapsed_seconds: float
    date: float
    link_id: Optional[str]
    source: str
    rule_name: Optional[str]
    kind: str
    before: float
    after: float

class RunEvent(NamedTuple):
    """One rule change made while a run went."""

    seq: int
    elapsed_seconds: float
    date: float
    call: str
    rule_name: Optional[str]
    rule_text_before: Optional[str]
    rule_text_after: Optional[str]

class GeoPackage:
    """GeoPackage database access for SWMM models, results, and observed data.

    Wraps the C{swmm_gpkg_*} entry points of the OpenSWMM GeoPackage
    plugin. Supports the context-manager protocol for automatic resource
    cleanup.

    Example::

        from openswmm.engine import GeoPackage

        with GeoPackage("model.gpkg") as gpkg:
            sims = gpkg.simulation_ids()
            times, depths = gpkg.read_result_ts(
                sims[0], "NODE", "J1", "depth")

    @ivar last_error: The most recent error message reported by the
        underlying GeoPackage library.
    """

    def __init__(self, path: str) -> None:
        """Open a GeoPackage file.

        @param path: Path to the C{.gpkg} file.
        @type path: str
        @raise GeoPackageError: If the file cannot be opened.
        """
        ...

    def __enter__(self) -> "GeoPackage":
        """Enter the context-manager scope.

        @return: This L{GeoPackage} instance.
        @rtype: GeoPackage
        """
        ...

    def __exit__(
        self,
        exc_type: Optional[Type[BaseException]],
        exc_val: Optional[BaseException],
        exc_tb: Optional[TracebackType],
    ) -> bool:
        """Close the database when leaving the context-manager scope.

        @param exc_type: Exception type if one was raised, otherwise
            C{None}.
        @type exc_type: Optional[Type[BaseException]]
        @param exc_val: Exception instance if one was raised, otherwise
            C{None}.
        @type exc_val: Optional[BaseException]
        @param exc_tb: Traceback if one was raised, otherwise C{None}.
        @type exc_tb: Optional[TracebackType]
        @return: Always C{False} (do not suppress exceptions).
        @rtype: bool
        """
        ...

    # ====================================================================
    # File lifecycle (open/close)
    # ====================================================================

    def close(self) -> None:
        """Close the database connection.

        Calling C{close} more than once is harmless.
        """
        ...

    @property
    def last_error(self) -> str:
        """The last error message from the GeoPackage library.

        @return: Error message string, or C{""} if no error has been
            reported.
        @rtype: str
        """
        ...

    # ====================================================================
    # File lifecycle - transactions
    # ====================================================================

    def begin(self) -> None:
        """Begin a transaction for bulk operations.

        @raise LifecycleError: If a transaction is already active.
        @raise GeoPackageError: If the transaction cannot be started.
        """
        ...

    def commit(self) -> None:
        """Commit the current transaction.

        @raise LifecycleError: If no transaction is active.
        @raise GeoPackageError: If the commit fails.
        """
        ...

    def rollback(self) -> None:
        """Roll back the current transaction.

        @raise GeoPackageError: If the rollback fails.
        """
        ...

    # ====================================================================
    # Read operations - simulation metadata
    # ====================================================================

    def simulation_count(self) -> int:
        """Return the number of simulation runs in the file.

        @return: Simulation count.
        @rtype: int
        """
        ...

    def simulation_ids(self) -> List[str]:
        """Return all simulation IDs as a list of strings.

        @return: List of simulation identifier strings.
        @rtype: List[str]
        """
        ...

    def object_counts(self, sim_id: str) -> Dict[str, int]:
        """Return model object counts for a simulation.

        @param sim_id: Simulation identifier.
        @type sim_id: str
        @return: Dict with keys C{"nodes"}, C{"links"},
            C{"subcatchments"}, and C{"gages"}.
        @rtype: dict
        """
        ...

    def variable_count(self) -> int:
        """Return the number of output variables defined.

        @return: Variable count.
        @rtype: int
        """
        ...

    def topology_edge_count(self, sim_id: str) -> int:
        """Return the number of topology edges for a simulation.

        @param sim_id: Simulation identifier.
        @type sim_id: str
        @return: Topology edge count.
        @rtype: int
        """
        ...

    # ====================================================================
    # Read operations - result timeseries
    # ====================================================================

    def result_ts_count(
        self, sim_id: str, obj_type: str, obj_id: str, variable: str
    ) -> int:
        """Return the number of result timeseries records for a query.

        @param sim_id: Simulation identifier.
        @type sim_id: str
        @param obj_type: One of C{"NODE"}, C{"LINK"}, C{"SUBCATCH"},
            or C{"SYSTEM"}.
        @type obj_type: str
        @param obj_id: Object identifier (e.g. C{"J1"}).
        @type obj_id: str
        @param variable: Variable name (e.g. C{"depth"}, C{"flow"}).
        @type variable: str
        @return: Record count.
        @rtype: int
        """
        ...

    def read_result_ts(
        self, sim_id: str, obj_type: str, obj_id: str, variable: str,
        sub_id: Optional[str] = ...
    ) -> Tuple[npt.NDArray[np.float64], npt.NDArray[np.float64]]:
        """Read a result timeseries as NumPy arrays. GIL is released for
        the duration of the SQL execution.

        @param sim_id: Simulation identifier.
        @type sim_id: str
        @param obj_type: One of C{"NODE"}, C{"LINK"}, C{"SUBCATCH"},
            or C{"SYSTEM"}.
        @type obj_type: str
        @param obj_id: Object identifier.
        @type obj_id: str
        @param variable: Variable name.
        @type variable: str
        @param sub_id: A part of the object, as L{result_objects} gives it: a
            unit hydrograph group for C{"RDII"}, a land use for C{"COVERAGE"}.
        @type sub_id: str or None
        @return: Tuple C{(times, values)} as NumPy C{float64} arrays.
        @rtype: Tuple[np.ndarray, np.ndarray]
        @see: L{result_ts_count}
        """
        ...

    # ====================================================================
    # Read operations - summary statistics
    # ====================================================================

    def read_summary(
        self, sim_id: str, obj_type: str, obj_id: str, variable: str,
        sub_id: Optional[str] = ...
    ) -> float:
        """Read a single summary statistic value.

        @param sim_id: Simulation identifier.
        @type sim_id: str
        @param obj_type: One of C{"NODE"}, C{"LINK"}, or C{"SUBCATCH"}.
        @type obj_type: str
        @param obj_id: Object identifier.
        @type obj_id: str
        @param variable: Variable name (e.g. C{"max_depth"}).
        @type variable: str
        @param sub_id: A part of the object, as L{result_objects} gives it: a
            unit hydrograph group for C{"RDII"}, a land use for C{"COVERAGE"}.
        @type sub_id: str or None
        @return: Statistic value.
        @rtype: float
        @raise KeyError: If the summary record is not found.
        """
        ...
    def result_objects(self, sim_id: str, obj_type: str) -> List[ResultObject]:
        """List the objects of one type a run reports."""
        ...
    def result_variables(self, sim_id: str, obj_type: str) -> List[ResultVariable]:
        """List the variables a run reports for one object type."""
        ...
    def result_times(self, sim_id: str) -> npt.NDArray[np.float64]:
        """Read a run's report dates, in days since 12/30/1899."""
        ...
    def read_result_step(
        self, sim_id: str, obj_type: str, variable: str, step: int
    ) -> npt.NDArray[np.float64]:
        """Read one variable of every reported object of a type at one report step."""
        ...
    def result_frame(self, sim_id: str, obj_type: str, variable: str) -> Any:
        """Read one variable of every reported object as a pandas data frame."""
        ...
    def run_facts(self, sim_id: str) -> RunFacts:
        """Read a run's dates, report step, flow units, continuity errors and engine."""
        ...
    def run_surface_file(self, sim_id: str) -> Optional[str]:
        """The 2D results a run kept beside its HDF5 results, or None."""
        ...
    def control_actions(self, sim_id: str) -> List[ControlAction]:
        """What rules and API calls set during a run, in the order they set it."""
        ...
    def run_events(self, sim_id: str) -> List[RunEvent]:
        """The rule changes made during a run, in order."""
        ...

    # ====================================================================
    # Write operations - observed data
    # ====================================================================

    def create_observed_series(
        self,
        name: str,
        variable: str,
        obj_type: str = "",
        obj_id: str = "",
        source: str = "",
        units: str = "",
    ) -> int:
        """Create an observed-data series.

        @param name: Unique series name.
        @type name: str
        @param variable: Variable being measured.
        @type variable: str
        @param obj_type: Model object type for linking, or C{""} for
            none.
        @type obj_type: str
        @param obj_id: Model object ID for linking, or C{""} for none.
        @type obj_id: str
        @param source: Data source description, or C{""} for none.
        @type source: str
        @param units: Measurement units, or C{""} for none.
        @type units: str
        @return: Series ID (M{>= 0}).
        @rtype: int
        @raise GeoPackageError: If the series cannot be created.
        """
        ...

    def write_observed_value(
        self, series_id: int, timestamp: str, value: float, flag: str = ""
    ) -> None:
        """Write a single observed data point.

        @param series_id: Series ID returned by
            L{create_observed_series}.
        @type series_id: int
        @param timestamp: ISO 8601 timestamp string.
        @type timestamp: str
        @param value: Measured value.
        @type value: float
        @param flag: Quality flag (e.g. C{"A"}, C{"P"}), or C{""} for
            none.
        @type flag: str
        @raise GeoPackageError: If the write fails.
        """
        ...

    def write_observed_values(
        self,
        series_id: int,
        timestamps: List[str],
        values: npt.ArrayLike,
        flags: Optional[List[str]] = None,
    ) -> None:
        """Bulk-write observed data points. GIL is released for the
        duration of the bulk SQL insert.

        For best performance wrap the call in a transaction::

            gpkg.begin()
            gpkg.write_observed_values(sid, timestamps, values)
            gpkg.commit()

        @param series_id: Series ID.
        @type series_id: int
        @param timestamps: List of ISO 8601 timestamp strings.
        @type timestamps: List[str]
        @param values: List or NumPy array of values.
        @type values: npt.ArrayLike
        @param flags: Optional list of quality-flag strings, one per
            timestamp.
        @type flags: Optional[List[str]]
        @raise GeoPackageError: If the bulk write fails.
        @raise MemoryError: If the C string-pointer arrays cannot be
            allocated.
        """
        ...

    # ====================================================================
    # Read operations - observed data
    # ====================================================================

    def observed_series_count(self) -> int:
        """Return the number of observed-data series.

        @return: Observed-series count.
        @rtype: int
        """
        ...

    def observed_value_count(self, series_id: int) -> int:
        """Return the number of values in an observed series.

        @param series_id: Series ID.
        @type series_id: int
        @return: Value count.
        @rtype: int
        """
        ...

    def read_observed_values(
        self, series_id: int
    ) -> Tuple[List[str], npt.NDArray[np.float64]]:
        """Read observed-timeseries values. GIL is released for the
        duration of the SQL read.

        @param series_id: Series ID.
        @type series_id: int
        @return: Tuple C{(timestamps, values)} where C{timestamps} is a
            list of ISO 8601 strings and C{values} is a NumPy
            C{float64} array.
        @rtype: Tuple[List[str], np.ndarray]
        """
        ...

    # ====================================================================
    # Layer queries (ad-hoc SQL)
    # ====================================================================

    def query_int(self, sql: str) -> int:
        """Execute a read-only SQL query and return the first integer result.

        @param sql: C{SELECT} query string.
        @type sql: str
        @return: Integer result of the query.
        @rtype: int
        """
        ...

    def query_double(self, sql: str) -> float:
        """Execute a read-only SQL query and return the first double result.

        @param sql: C{SELECT} query string.
        @type sql: str
        @return: Double-precision result of the query.
        @rtype: float
        @raise GeoPackageError: If the query fails.
        """
        ...

    def query_text(self, sql: str) -> str:
        """Execute a read-only SQL query and return the first result as text.

        @param sql: C{SELECT} query string.
        @type sql: str
        @return: Text of the first row's first column; C{""} for a NULL value.
        @rtype: str
        @raise GeoPackageError: If the query fails or returns no row.
        """
        ...


# ====================================================================
# Schema queries - module-level registration
# ====================================================================

def register(
    key: str = "",
    org: str = "",
    email: str = "",
    deploy: str = "",
) -> bool:
    """Register the GeoPackage plugin.

    @param key: License key, or C{""} if not required.
    @type key: str
    @param org: Organisation name, or C{""}.
    @type org: str
    @param email: Contact e-mail, or C{""}.
    @type email: str
    @param deploy: Deployment identifier, or C{""}.
    @type deploy: str
    @return: C{True} if registration succeeded.
    @rtype: bool
    """
    ...


def is_registered() -> bool:
    """Check whether the GeoPackage plugin is registered.

    @return: C{True} if registered.
    @rtype: bool
    """
    ...


# ====================================================================
# Scenario and revision history (openswmm_scenario.h)
# ====================================================================

class HistoryError(GeoPackageError):
    """A history call failed.

    @ivar reason: Why, as one word: C{not_found}, C{ambiguous}, C{dirty},
        C{no_working_copy}, C{exists}, C{invalid}, C{corrupt}, C{conflict},
        C{model} or C{error}.
    """

    reason: str

    def __init__(self, reason: str, message: str) -> None: ...


class HistoryStatus(NamedTuple):
    """The working copy against the revision it started from; from ``History.status()``."""
    scenario: str
    base_revision_id: str
    base_model_hash: str
    model_hash: str
    has_working_copy: bool
    dirty: bool
    objects: int
    added: int
    removed: int
    modified: int
    moved: int
    renamed: int


class HistoryRef(NamedTuple):
    """A scenario or milestone; from ``History.refs()``."""
    name: str
    kind: str
    revision_id: str
    description: Optional[str]
    created_at: str
    updated_at: str
    follows: Optional[str] = None


class HistoryChange(NamedTuple):
    """One change between two states of the project; from ``History.compare()``."""
    object_kind: str
    object_id: str
    change: str
    table_name: Optional[str]
    column_name: Optional[str]
    old_value: Optional[str]
    new_value: Optional[str]
    renamed_from: Optional[str]
    extent: Optional[Tuple[float, float, float, float]]
    display_units: bool


class DirtyObject(NamedTuple):
    """One object of the working copy that differs from its base; from ``History.dirty()``."""
    object_kind: str
    object_id: str
    change: str
    renamed_from: Optional[str]
    tables: List[str]
    first_at: Optional[str]


class PrunedRevision(NamedTuple):
    """A revision whose model a prune frees; its row stays. From ``History.prune()``."""
    revision_id: str
    kind: str
    message: str
    created_at: str


class PruneRun(NamedTuple):
    """A run whose revision is not a head or a milestone; from ``History.prune()``."""
    run_id: str
    revision_id: Optional[str]
    created_at: str
    removed: bool
    bytes: int = ...


class PruneReport(NamedTuple):
    """What a prune frees (or, from ``History.prune_check()``, would free)."""
    snapshots: int
    revisions: List[PrunedRevision]
    model_rows: int
    runs: List[PruneRun]
    file_bytes: int
    free_bytes: int
    compacted_bytes: Optional[int]
    model_bytes: int = ...
    kept: Optional[Dict[str, int]] = ...


class Revision(NamedTuple):
    """One revision of the history; from ``History.log()``."""
    revision_id: str
    snapshot_id: str
    model_hash: str
    kind: str
    message: Optional[str]
    author: Optional[str]
    agent_session: Optional[str]
    app: Optional[str]
    created_at: str
    rebased_from: Optional[str]
    parents: List[str]
    scenarios: List[str]
    milestones: List[str]
    runs: List[str]
    patch_author: Optional[str] = None


class JournalEntry(NamedTuple):
    """One entry of the intent journal; from ``History.journal()``."""
    session_id: str
    seq: int
    at: str
    actor: str
    agent_session: Optional[str]
    description: str
    object_refs: Optional[str]
    undone: bool
    revision_id: Optional[str]


class ExportFile(NamedTuple):
    """An input file the working copy names; from ``History.export_project_check()``."""
    name: str
    stored: bool
    bytes: int


class ExportReport(NamedTuple):
    """What a project holds, by the parts an export can leave out. Byte counts are estimates."""
    scenarios: int
    milestones: int
    revisions: int
    runs: int
    newest_runs: int
    model_bytes: int
    history_bytes: int
    run_bytes: int
    newest_run_bytes: int
    result_file_bytes: int
    newest_result_file_bytes: int
    files: List[ExportFile]


class Attachment(NamedTuple):
    """Content kept with a revision under a kind; from ``History.attachments()``."""
    revision_id: str
    kind: str
    content: str
    created_at: str
    actor: str


class PatchInfo(NamedTuple):
    """A patch file's header and block counts; from ``inspect_patch()``. Absent text is ``""``."""
    patch_id: str
    title: str
    author: str
    agent: str
    created: str
    source: str
    from_revision: str
    from_model: str
    to_revision: str
    to_model: str
    schema: str
    units: str
    crs: str
    omitted: str
    verified: bool
    hash_version: int
    changes: int
    added: int
    removed: int
    modified: int
    renamed: int
    moved: int
    replaced: int


class MatchCandidate(NamedTuple):
    """One candidate of an ambiguous match by location, as the ID map entry that picks it; in
    ``PatchChange.candidates``."""
    kind: str
    source: str
    target_id: str
    distance: float


class PatchChange(NamedTuple):
    """One change of a patch checked or applied against a model; in ``PatchReport.changes``."""
    block: int
    object_kind: str
    object_id: str
    target_id: Optional[str]
    change: str
    table_name: Optional[str]
    column_name: Optional[str]
    key: Optional[str]
    expected: Optional[str]
    target: Optional[str]
    patch: Optional[str]
    status: str
    reason: Optional[str]
    action: Optional[str]
    written: Optional[str]
    extent: Optional[Tuple[float, float, float, float]]
    matched_by: Optional[str]
    match_distance: Optional[float]
    candidates: Tuple[MatchCandidate, ...] = ()


class PatchReport(NamedTuple):
    """What checking or applying a patch did; from ``History.check_patch()``,
    ``History.apply_patch()`` and ``apply_patch_to_inp()``."""
    patch_id: str
    title: str
    clean: int
    already: int
    conflicts: int
    skipped: int
    resolved: int
    overwritten: int
    written: int
    applied: bool
    refused: Optional[str]
    applied_in: Optional[str]
    revision_id: Optional[str]
    error: Optional[str]
    warnings: List[str]
    model_errors: List[str]
    model_warnings: List[str]
    changes: List[PatchChange]


class SeriesPatch(NamedTuple):
    """One patch of a series; in ``SeriesReport.patches``. ``number`` is its place in the
    series, from 1, and 0 for a revision a create skipped."""
    number: int
    path: Optional[str]
    revision_id: Optional[str]
    patch_id: Optional[str]
    title: str
    author: str
    status: str
    reason: Optional[str]
    report: Optional[PatchReport]


class SeriesReport(NamedTuple):
    """What creating, checking or applying a patch series did; from
    ``History.patch_create_series()``, ``History.check_patch_series()`` and
    ``History.apply_patch_series()``."""
    written: int
    skipped: int
    stopped_at: int
    refused: Optional[str]
    patches: List[SeriesPatch]


class MergeConflict(NamedTuple):
    """One conflict of a merge; in ``MergeResult.conflicts``."""
    seq: int
    object_kind: str
    object_id: str
    table_name: Optional[str]
    column_name: Optional[str]
    key: Optional[str]
    ancestor: Optional[str]
    ours: Optional[str]
    theirs: Optional[str]
    reason: Optional[str]
    choice: Optional[str]
    value: Optional[str]
    can_take: bool
    can_value: bool


class MergeResult(NamedTuple):
    """The merge in progress; from ``History.merge()`` and ``History.resolve()``."""
    ours: str
    theirs: str
    ancestor: str
    started_at: str
    actor: str
    open: int
    written: bool
    refused: Optional[str]
    conflicts: List[MergeConflict]
    report: PatchReport


class UpdateChange(NamedTuple):
    """One change of a scenario's update; in ``UpdateScenario.changes``."""
    object_kind: str
    object_id: str
    table_name: Optional[str]
    column_name: Optional[str]
    key: Optional[str]
    ancestor: Optional[str]
    source: Optional[str]
    scenario: Optional[str]
    status: str
    reason: Optional[str]
    choice: Optional[str]
    value: Optional[str]
    can_keep: bool
    can_take: bool
    can_value: bool


class UpdateScenario(NamedTuple):
    """What an update did to one scenario; in ``UpdateResult.scenarios``."""
    name: str
    built_on: Optional[str]
    outcome: str
    revision_id: Optional[str]
    reason: Optional[str]
    changes: List[UpdateChange]


class UpdateResult(NamedTuple):
    """The outcome of ``History.update_from()``."""
    batch: Optional[str]
    scenarios: List[UpdateScenario]


class History:
    """Scenarios, revisions and the edit journal of one GeoPackage project.

    A thin layer over the C{swmm_scn_*} calls of C{openswmm_scenario.h}.
    Every C{ref} argument takes a scenario or milestone name, a revision ID
    or a unique prefix of one (four characters or more), or a run ID.
    """

    def __init__(self, gpkg: GeoPackage) -> None:
        """Use the history of an open project."""
        ...

    def enable(self) -> None:
        """Create the history tables; harmless when they exist."""
        ...

    def adopt(self) -> int:
        """Turn the saved model and the runs of an older file into revisions; return how many."""
        ...

    def status(self) -> HistoryStatus:
        """The working copy against the revision it started from."""
        ...

    def commit(self, message: Optional[str], author: str,
               agent_session: Optional[str] = None, app: Optional[str] = None) -> str:
        """Record the working copy as a revision; return its ID (the base's when nothing changed)."""
        ...

    def switch(self, ref: str, on_dirty: Literal["refuse", "park", "discard"] = "refuse",
               author: Optional[str] = None, agent_session: Optional[str] = None,
               app: Optional[str] = None) -> None:
        """Make a revision the working copy, and its scenario current; parked changes are by
        the author named, else by the newest uncommitted journal entry's."""
        ...

    def revert(self, ref: str, message: Optional[str], author: str,
               agent_session: Optional[str] = None, app: Optional[str] = None) -> str:
        """Undo a revision as a new revision of kind revert; return its ID (the base's when
        the working copy holds none of its changes)."""
        ...

    def create(self, name: str, from_ref: Optional[str] = None,
               description: Optional[str] = None) -> None:
        """Start a scenario."""
        ...

    def rename(self, name: str, new_name: str) -> None:
        """Give a scenario another name; what follows it and the updates that moved it take it."""
        ...

    def delete(self, name: str) -> None:
        """Delete a scenario: its name, not its revisions or runs."""
        ...

    def tag(self, name: str, ref: Optional[str] = None, note: Optional[str] = None) -> None:
        """Name a revision with a milestone that never moves."""
        ...

    def refs(self) -> List[HistoryRef]:
        """Scenarios and milestones, by name."""
        ...

    def compare(self, from_ref: Optional[str] = None,
                to_ref: Optional[str] = None) -> List[HistoryChange]:
        """What changed between two refs; C{None} means the base and the working copy."""
        ...

    def log(self, ref: Optional[str] = None) -> List[Revision]:
        """A revision and its ancestors, newest first."""
        ...

    def run_revision(self, simulation_id: str) -> Optional[str]:
        """The revision a run used, or C{None} for a run of a file without history."""
        ...

    def journal_append(self, session: str, description: str, author: str,
                       object_refs: Optional[List[Dict[str, str]]] = None,
                       agent_session: Optional[str] = None, app: Optional[str] = None) -> None:
        """Record one edit in the journal of uncommitted changes."""
        ...

    def journal_undo(self, session: str) -> int:
        """Flag the newest standing entry of a session as undone; return its number or 0."""
        ...

    def journal_redo(self, session: str) -> int:
        """Clear the undone flag of the oldest undone entry; return its number or 0."""
        ...

    def journal_draft(self) -> str:
        """A commit message drafted from the standing uncommitted entries."""
        ...

    def journal(self, revision_id: Optional[str] = None) -> List[JournalEntry]:
        """The journal entries of a revision, or the uncommitted ones (C{None})."""
        ...

    def patch_text(self, from_ref: Optional[str] = None, to_ref: Optional[str] = None,
                   kinds: Optional[List[str]] = None, ids: Optional[List[str]] = None,
                   title: Optional[str] = None, author: Optional[str] = None,
                   agent_session: Optional[str] = None, app: Optional[str] = None) -> str:
        """The patch from one state of the project to another, as text."""
        ...

    def patch_create(self, path: str, from_ref: Optional[str] = None,
                     to_ref: Optional[str] = None, kinds: Optional[List[str]] = None,
                     ids: Optional[List[str]] = None, title: Optional[str] = None,
                     author: Optional[str] = None, agent_session: Optional[str] = None,
                     app: Optional[str] = None) -> None:
        """Write the patch from one state of the project to another."""
        ...

    def export_inp(self, path: str, ref: Optional[str] = None) -> None:
        """Write a revision's model, or the working copy, as an .inp file."""
        ...

    def export_prov(self, path: str, simulation_id: Optional[str] = None) -> None:
        """Write a W3C PROV-JSON document: a run's, or the head revision's lineage."""
        ...

    def export_project_check(self) -> ExportReport:
        """What an export of the project would hold, writing nothing."""
        ...

    def export_project(self, path: str, history: bool = True, runs: str = "all",
                       result_files: bool = True) -> None:
        """Write a copy of the project to one self-contained GeoPackage."""
        ...

    def check_patch(self, path: str, mode: str = "strict", reverse: bool = False,
                    id_map: Optional[str] = None,
                    resolutions: Optional[Dict[int, Any]] = None,
                    match_tolerance: float = 0.0,
                    write_map: Optional[str] = None) -> PatchReport:
        """Classify every change of a patch against the working copy; write nothing."""
        ...

    def apply_patch(self, path: str, mode: str = "strict", reverse: bool = False,
                    id_map: Optional[str] = None, commit: bool = False,
                    message: Optional[str] = None, author: Optional[str] = None,
                    agent_session: Optional[str] = None, app: Optional[str] = None,
                    resolutions: Optional[Dict[int, Any]] = None,
                    match_tolerance: float = 0.0,
                    write_map: Optional[str] = None) -> PatchReport:
        """Apply a patch to the working copy; a refused apply returns its report."""
        ...

    def patch_create_series(self, folder: str, from_ref: str, to_ref: Optional[str] = None,
                            kinds: Optional[Sequence[str]] = None,
                            ids: Optional[Sequence[str]] = None) -> SeriesReport:
        """Write one patch per revision of a first-parent line into a folder."""
        ...

    def check_patch_series(self, paths: Union[str, Sequence[str]], mode: str = "strict",
                           reverse: bool = False, id_map: Optional[str] = None,
                           resolutions: Optional[Dict[int, Any]] = None,
                           match_tolerance: float = 0.0) -> SeriesReport:
        """Check a patch series against the working copy; write nothing."""
        ...

    def apply_patch_series(self, paths: Union[str, Sequence[str]], mode: str = "strict",
                           reverse: bool = False, id_map: Optional[str] = None,
                           author: Optional[str] = None, agent_session: Optional[str] = None,
                           app: Optional[str] = None,
                           resolutions: Optional[Dict[int, Any]] = None,
                           match_tolerance: float = 0.0) -> SeriesReport:
        """Apply a patch series as one revision per patch, all or nothing; a refused series
        returns its report."""
        ...

    def merge(self, theirs: Optional[str] = None) -> Optional[MergeResult]:
        """Combine another revision into the working copy (a three-way merge), or report
        the merge in progress; ``None`` when there is nothing to combine."""
        ...

    def merge_check(self, theirs: Optional[str] = None) -> Optional[MergeResult]:
        """Report what ``merge()`` would do now, writing nothing."""
        ...

    def resolve(self, conflict: int, choice: Any) -> MergeResult:
        """Answer one conflict of the merge in progress: ``"ours"``, ``"theirs"`` or
        ``("value", text)``."""
        ...

    def update_from(self, source: str = "Baseline",
                    targets: Union[None, str, Sequence[str]] = None, *,
                    method: str = "rebase", revisions: Optional[Sequence[str]] = None,
                    include_children: bool = False, dry_run: bool = False,
                    message: Optional[str] = None, author: Optional[str] = None,
                    agent_session: Optional[str] = None, app: Optional[str] = None,
                    resolutions: Optional[Dict[Tuple[str, int], Any]] = None) -> UpdateResult:
        """Carry a source's revisions into the scenarios built on it, by ``"rebase"`` or
        ``"merge"``; a scenario with a conflict left is reported and left as it is."""
        ...

    def update_undo(self, batch: Optional[str] = None) -> None:
        """Put every scenario of an update or a follow (``None``: the newest not undone) back."""
        ...

    def set_follow(self, scenario: str, source: Optional[str] = None) -> None:
        """Make a scenario follow another (Follow Baseline); ``None`` for none."""
        ...

    def follow_report(self) -> UpdateResult:
        """What the follow of the last commit, revert, patch apply or update did."""
        ...

    def dirty(self) -> List[DirtyObject]:
        """The working copy's objects that differ from its base, from the edit record."""
        ...

    def prune_check(self, runs_older_than_days: Optional[float] = None,
                    keep_latest_run: bool = False) -> PruneReport:
        """What ``prune()`` would free, writing nothing."""
        ...

    def prune(self, runs_older_than_days: Optional[float] = None, keep_latest_run: bool = False,
              compact: bool = False, keep_models: bool = False) -> PruneReport:
        """Free the stored models nothing needs; delete runs and compact when asked."""
        ...

    def attach(self, kind: str, content: str, author: str, ref: Optional[str] = None,
               agent_session: Optional[str] = None, app: Optional[str] = None) -> None:
        """Keep content with a revision under a kind, replacing what it had under that kind."""
        ...

    def attachments(self, ref: Optional[str] = None,
                    kind: Optional[str] = None) -> List[Attachment]:
        """A revision's attachments, by kind; ``kind`` picks one."""
        ...


def apply_patch_to_inp(inp_in: str, path: str, inp_out: Optional[str] = None,
                       mode: str = "strict", reverse: bool = False,
                       id_map: Optional[str] = None,
                       resolutions: Optional[Dict[int, Any]] = None) -> PatchReport:
    """Apply a patch to a model kept as an .inp file; the old file is kept as .orig."""
    ...


def inspect_patch(path: str) -> PatchInfo:
    """Read a patch file without a model: its header, whether its patch-id
    verifies, and its blocks by change."""
    ...


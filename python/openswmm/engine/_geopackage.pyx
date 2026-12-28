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

The :class:`GeoPackage` class provides read/write access to SWMM GeoPackage
databases for querying multi-run simulation results, importing observed data,
and performing spatial analysis.

.. code-block:: python

    from openswmm.engine import GeoPackage

    with GeoPackage("model.gpkg") as gpkg:
        sims = gpkg.simulation_ids()
        times, depths = gpkg.read_result_ts(sims[0], "NODE", "J1", "depth")
"""

# cython: language_level=3

import numpy as np
cimport numpy as np
from typing import NamedTuple, Optional

from ._common cimport _TextBufs, _tb_open, _tb_retry, _tb_str, _tb_close
from openswmm.engine._enums import ErrorCode
from openswmm.engine._exceptions import GeoPackageError, LifecycleError

# Messages the C layer gives for transaction calls made in the wrong state.
_TRANSACTION_STATE = ("No active transaction", "Transaction already active")


def _gpkg_error(str what, str detail):
    """Typed error for a failed GeoPackage call.

    Transaction misuse (commit without begin, a second begin) is a
    L{LifecycleError}; anything else is a L{GeoPackageError}. Both are also
    C{RuntimeError}s.
    """
    if detail in _TRANSACTION_STATE:
        return LifecycleError(ErrorCode.LIFECYCLE, f"{what}: {detail}")
    return GeoPackageError(ErrorCode.IO, f"{what}: {detail}" if detail else what)

cdef extern from "openswmm_geopackage.h":
    ctypedef void* SWMM_Gpkg

    # Lifecycle — file I/O, marked nogil so the SQLite open/close
    # does not block the interpreter on another thread.
    SWMM_Gpkg swmm_gpkg_open(const char* path) nogil
    void swmm_gpkg_close(SWMM_Gpkg gpkg) nogil
    const char* swmm_gpkg_last_error(SWMM_Gpkg gpkg)

    int swmm_gpkg_begin(SWMM_Gpkg gpkg) nogil
    int swmm_gpkg_commit(SWMM_Gpkg gpkg) nogil
    int swmm_gpkg_rollback(SWMM_Gpkg gpkg) nogil

    int swmm_gpkg_register(const char* key, const char* org,
                           const char* email, const char* deploy)
    int swmm_gpkg_is_registered()

    int swmm_gpkg_simulation_count(SWMM_Gpkg gpkg) nogil
    int swmm_gpkg_simulation_id(SWMM_Gpkg gpkg, int index, char* buf, int bufsz) nogil

    int swmm_gpkg_node_count(SWMM_Gpkg gpkg, const char* sim_id) nogil
    int swmm_gpkg_link_count(SWMM_Gpkg gpkg, const char* sim_id) nogil
    int swmm_gpkg_subcatch_count(SWMM_Gpkg gpkg, const char* sim_id) nogil
    int swmm_gpkg_gage_count(SWMM_Gpkg gpkg, const char* sim_id) nogil
    int swmm_gpkg_topology_edge_count(SWMM_Gpkg gpkg, const char* sim_id) nogil
    int swmm_gpkg_variable_count(SWMM_Gpkg gpkg) nogil

    # Time-series read is the heaviest single call — a SQL query that
    # may return tens of thousands of rows. Definitely worth releasing
    # the GIL.
    int swmm_gpkg_result_ts_count(SWMM_Gpkg gpkg, const char* sim_id,
                                   const char* obj_type, const char* obj_id,
                                   const char* var_name) nogil
    int swmm_gpkg_read_result_ts(SWMM_Gpkg gpkg, const char* sim_id,
                                  const char* obj_type, const char* obj_id,
                                  const char* var_name,
                                  double* times, double* values, int max_count) nogil

    # What a run reports, and what the run was.
    ctypedef void* SWMM_GpkgResultObjects
    ctypedef struct SWMM_GpkgResultObject:
        const char* object_id
        const char* sub_id
    int swmm_gpkg_result_objects(SWMM_Gpkg gpkg, const char* sim_id, const char* obj_type,
                                 SWMM_GpkgResultObjects* out) nogil
    int swmm_gpkg_result_object_count(SWMM_GpkgResultObjects objects)
    int swmm_gpkg_result_object_get(SWMM_GpkgResultObjects objects, int index,
                                    SWMM_GpkgResultObject* out)
    void swmm_gpkg_result_objects_free(SWMM_GpkgResultObjects objects)
    ctypedef void* SWMM_GpkgResultVariables
    ctypedef struct SWMM_GpkgResultVariable:
        const char* name
        const char* category
        const char* units
        const char* units_us
    int swmm_gpkg_result_variables(SWMM_Gpkg gpkg, const char* sim_id, const char* obj_type,
                                   SWMM_GpkgResultVariables* out) nogil
    int swmm_gpkg_result_variable_count(SWMM_GpkgResultVariables variables)
    int swmm_gpkg_result_variable_get(SWMM_GpkgResultVariables variables, int index,
                                      SWMM_GpkgResultVariable* out)
    void swmm_gpkg_result_variables_free(SWMM_GpkgResultVariables variables)
    int swmm_gpkg_read_result_times(SWMM_Gpkg gpkg, const char* sim_id, double* times,
                                    int max_count) nogil
    int swmm_gpkg_read_result_step(SWMM_Gpkg gpkg, const char* sim_id, const char* obj_type,
                                   const char* var_name, int step, double* values,
                                   int max_count) nogil
    ctypedef struct SWMM_GpkgRunFacts:
        double start_date
        double end_date
        double report_step
        double continuity_error_runoff
        double continuity_error_flow
        double continuity_error_quality
        int flow_units
        int step_count
        char status[32]
        char engine_version[64]
    int swmm_gpkg_run_facts(SWMM_Gpkg gpkg, const char* sim_id, SWMM_GpkgRunFacts* out) nogil
    int swmm_gpkg_run_surface_file(SWMM_Gpkg gpkg, const char* sim_id, char* buf, int bufsz) nogil

    int swmm_gpkg_read_result_part_ts(SWMM_Gpkg gpkg, const char* sim_id,
        const char* obj_type, const char* obj_id, const char* sub_id, const char* variable,
        double* times, double* values, int max_count) nogil
    int swmm_gpkg_read_part_summary(SWMM_Gpkg gpkg, const char* sim_id,
        const char* obj_type, const char* obj_id, const char* sub_id, const char* variable,
        double* value)
    int swmm_gpkg_read_summary(SWMM_Gpkg gpkg, const char* sim_id,
                                const char* obj_type, const char* obj_id,
                                const char* var_name, double* value) nogil

    # What controls did during a run (#399).
    ctypedef void* SWMM_GpkgControlActions
    ctypedef struct SWMM_GpkgControlAction:
        long long seq
        double elapsed_seconds
        double date
        const char* link_id
        const char* source
        const char* rule_name
        const char* kind
        double before
        double after
    int swmm_gpkg_control_actions(SWMM_Gpkg gpkg, const char* sim_id,
                                  SWMM_GpkgControlActions* out) nogil
    int swmm_gpkg_control_action_count(SWMM_GpkgControlActions actions)
    int swmm_gpkg_control_action_get(SWMM_GpkgControlActions actions, int index,
                                     SWMM_GpkgControlAction* out)
    void swmm_gpkg_control_actions_free(SWMM_GpkgControlActions actions)
    ctypedef void* SWMM_GpkgRunEvents
    ctypedef struct SWMM_GpkgRunEvent:
        long long seq
        double elapsed_seconds
        double date
        const char* call
        const char* rule_name
        const char* rule_text_before
        const char* rule_text_after
    int swmm_gpkg_run_events(SWMM_Gpkg gpkg, const char* sim_id, SWMM_GpkgRunEvents* out) nogil
    int swmm_gpkg_run_event_count(SWMM_GpkgRunEvents events)
    int swmm_gpkg_run_event_get(SWMM_GpkgRunEvents events, int index, SWMM_GpkgRunEvent* out)
    void swmm_gpkg_run_events_free(SWMM_GpkgRunEvents events)

    # Observed-data writers and readers — disk-backed SQL ops.
    int swmm_gpkg_create_observed_series(SWMM_Gpkg gpkg, const char* name,
                                          const char* var_name, const char* obj_type,
                                          const char* obj_id, const char* source,
                                          const char* units) nogil
    int swmm_gpkg_write_observed_value(SWMM_Gpkg gpkg, int series_id,
                                        const char* timestamp, double value,
                                        const char* quality_flag) nogil
    int swmm_gpkg_write_observed_values(SWMM_Gpkg gpkg, int series_id,
                                         const char** timestamps,
                                         const double* values,
                                         const char** quality_flags, int count) nogil

    int swmm_gpkg_observed_series_count(SWMM_Gpkg gpkg) nogil
    int swmm_gpkg_observed_value_count(SWMM_Gpkg gpkg, int series_id) nogil
    int swmm_gpkg_read_observed_values(SWMM_Gpkg gpkg, int series_id,
                                        char* timestamps, int ts_buf_len,
                                        double* values, int max_count) nogil

    int swmm_gpkg_query_int(SWMM_Gpkg gpkg, const char* sql) nogil
    int swmm_gpkg_query_double(SWMM_Gpkg gpkg, const char* sql, double* result) nogil
    int swmm_gpkg_query_text(SWMM_Gpkg gpkg, const char* sql, char* buf, int bufsz) nogil


class ResultObject(NamedTuple):
    """One object a run reports; from :meth:`GeoPackage.result_objects`."""
    object_id: str
    sub_id: Optional[str]


class ResultVariable(NamedTuple):
    """One variable a run reports; from :meth:`GeoPackage.result_variables`."""
    name: str
    category: str
    units: Optional[str]
    units_us: Optional[str]


class RunFacts(NamedTuple):
    """What a run was and how it ended; from :meth:`GeoPackage.run_facts`.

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
    """One setting a rule or an API call changed during a run; from :meth:`GeoPackage.control_actions`."""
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
    """One rule change made while a run went; from :meth:`GeoPackage.run_events`."""
    seq: int
    elapsed_seconds: float
    date: float
    call: str
    rule_name: Optional[str]
    rule_text_before: Optional[str]
    rule_text_after: Optional[str]


cdef class GeoPackage:
    """GeoPackage database access for SWMM models, results, and observed data.

    Wraps the C{swmm_gpkg_*} entry points of the OpenSWMM GeoPackage
    plugin. Supports the context-manager protocol for automatic resource
    cleanup::

        with GeoPackage("model.gpkg") as gpkg:
            print(gpkg.simulation_count())

    @ivar last_error: The most recent error message reported by the
        underlying GeoPackage library.
    """

    cdef object _lock
    cdef SWMM_Gpkg _handle

    def __cinit__(self, str path):
        """Open a GeoPackage file, or an HDF5 model as a project.

        @param path: Path to the C{.gpkg} file, or to an C{.h5} model.
        @type path: str
        @raise GeoPackageError: If the file cannot be opened.
        """
        from threading import RLock
        self._lock = RLock()
        cdef bytes b = path.encode('utf-8')
        self._handle = swmm_gpkg_open(b)
        if self._handle is NULL:
            raise _gpkg_error(f"Failed to open {path}",
                              (<bytes>swmm_gpkg_last_error(NULL)).decode("utf-8", "replace"))

    def __dealloc__(self):
        """Release the underlying C{SWMM_Gpkg} handle when garbage-collected."""
        if self._handle is not NULL:
            swmm_gpkg_close(self._handle)
            self._handle = NULL

    # ====================================================================
    # File lifecycle (open/close)
    # ====================================================================

    cdef void _check_access(self) except *:
        if not self._lock.acquire(blocking=False):
            from ._exceptions import LifecycleError
            from ._enums import ErrorCode
            raise LifecycleError(ErrorCode.LIFECYCLE, "GeoPackage is in use by another thread")
        self._lock.release()

    cdef SWMM_Gpkg _h(self) except NULL:
        self._check_access()
        if self._handle == NULL:
            from ._exceptions import BadHandleError
            from ._enums import ErrorCode
            raise BadHandleError(ErrorCode.BADHANDLE, "GeoPackage is closed")
        return self._handle

    def close(self):
        """Close the database connection.

        Calling C{close} more than once is harmless.
        """
        self._check_access()
        if self._handle is not NULL:
            swmm_gpkg_close(self._handle)
            self._handle = NULL

    def __enter__(self):
        """Enter the context-manager scope.

        @return: This L{GeoPackage} instance.
        @rtype: GeoPackage
        """
        return self

    def __exit__(self, *args):
        """Close the database when leaving the context-manager scope.

        @param args: Standard C{(exc_type, exc_val, exc_tb)} tuple.
        @return: Always C{False} (do not suppress exceptions).
        @rtype: bool
        """
        self.close()
        return False

    @property
    def last_error(self) -> str:
        """The last error message from the GeoPackage library.

        @return: Error message string, or C{""} if no error has been
            reported.
        @rtype: str
        """
        cdef const char* msg = swmm_gpkg_last_error(self._h())
        return msg.decode('utf-8') if msg else ""

    # ====================================================================
    # File lifecycle - transactions
    # ====================================================================

    def begin(self):
        """Begin a transaction for bulk operations.

        @raise LifecycleError: If a transaction is already active.
        @raise GeoPackageError: If the transaction cannot be started.
        """
        if swmm_gpkg_begin(self._h()) != 0:
            raise _gpkg_error("Transaction begin failed", self.last_error)

    def commit(self):
        """Commit the current transaction.

        @raise LifecycleError: If no transaction is active.
        @raise GeoPackageError: If the commit fails.
        """
        if swmm_gpkg_commit(self._h()) != 0:
            raise _gpkg_error("Transaction commit failed", self.last_error)

    def rollback(self):
        """Roll back the current transaction.

        @raise GeoPackageError: If the rollback fails.
        """
        if swmm_gpkg_rollback(self._h()) != 0:
            raise _gpkg_error("Transaction rollback failed", self.last_error)

    # ====================================================================
    # Read operations - simulation metadata
    # ====================================================================

    def simulation_count(self) -> int:
        """Return the number of simulation runs in the file.

        @return: Simulation count.
        @rtype: int
        """
        return swmm_gpkg_simulation_count(self._h())

    def simulation_ids(self) -> list:
        """Return all simulation IDs as a list of strings.

        @return: List of simulation identifier strings.
        @rtype: list
        """
        cdef int n = swmm_gpkg_simulation_count(self._h())
        cdef _TextBufs t
        result = []
        _tb_open(&t, 1)
        try:
            for i in range(n):
                while swmm_gpkg_simulation_id(self._h(), i, t.p[0], t.size) == 0:
                    if not _tb_retry(&t):
                        result.append(_tb_str(&t, 0))
                        break
        finally:
            _tb_close(&t)
        return result

    def object_counts(self, str sim_id) -> dict:
        """Return model object counts for a simulation.

        @param sim_id: Simulation identifier.
        @type sim_id: str
        @return: Dict with keys C{"nodes"}, C{"links"},
            C{"subcatchments"}, and C{"gages"}.
        @rtype: dict
        """
        cdef bytes b = sim_id.encode('utf-8')
        return {
            "nodes": swmm_gpkg_node_count(self._h(), b),
            "links": swmm_gpkg_link_count(self._h(), b),
            "subcatchments": swmm_gpkg_subcatch_count(self._h(), b),
            "gages": swmm_gpkg_gage_count(self._h(), b),
        }

    def variable_count(self) -> int:
        """Return the number of output variables defined.

        @return: Variable count.
        @rtype: int
        """
        return swmm_gpkg_variable_count(self._h())

    def topology_edge_count(self, str sim_id) -> int:
        """Return the number of topology edges for a simulation.

        @param sim_id: Simulation identifier.
        @type sim_id: str
        @return: Topology edge count.
        @rtype: int
        """
        cdef bytes b = sim_id.encode('utf-8')
        return swmm_gpkg_topology_edge_count(self._h(), b)

    # ====================================================================
    # Read operations - result timeseries (zero-copy numpy)
    # ====================================================================

    def result_ts_count(self, str sim_id, str obj_type, str obj_id,
                        str variable) -> int:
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
        return swmm_gpkg_result_ts_count(
            self._h(), sim_id.encode('utf-8'),
            obj_type.encode('utf-8'), obj_id.encode('utf-8'),
            variable.encode('utf-8'))

    def read_result_ts(self, str sim_id, str obj_type, str obj_id,
                       str variable, str sub_id=None):
        """Read a result timeseries as NumPy arrays.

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
        @rtype: tuple
        @see: L{result_ts_count}
        """
        # A part is in the run's blocks, which have every report step.
        cdef int n = (swmm_gpkg_read_result_times(self._h(), sim_id.encode('utf-8'), NULL, 0)
                      if sub_id else swmm_gpkg_result_ts_count(
            self._h(), sim_id.encode('utf-8'),
            obj_type.encode('utf-8'), obj_id.encode('utf-8'),
            variable.encode('utf-8')))
        if n <= 0:
            return np.empty(0, dtype=np.float64), np.empty(0, dtype=np.float64)

        cdef np.ndarray[double, ndim=1] times = np.empty(n, dtype=np.float64)
        cdef np.ndarray[double, ndim=1] values = np.empty(n, dtype=np.float64)
        # Re-encode strings outside the nogil block so the bytes objects
        # remain owned with the GIL held; then snapshot the raw pointers.
        cdef bytes b_sim = sim_id.encode('utf-8')
        cdef bytes b_otype = obj_type.encode('utf-8')
        cdef bytes b_oid = obj_id.encode('utf-8')
        cdef bytes b_var = variable.encode('utf-8')
        cdef bytes b_sub = (sub_id or '').encode('utf-8')
        cdef SWMM_Gpkg gpkg = self._h()
        cdef const char* p_sim = b_sim
        cdef const char* p_otype = b_otype
        cdef const char* p_oid = b_oid
        cdef const char* p_var = b_var
        cdef const char* p_sub = b_sub
        cdef double* p_times = <double*>times.data
        cdef double* p_values = <double*>values.data
        cdef int read
        # SQL execution can take many milliseconds for large series — worth
        # releasing the GIL so another thread can do useful work meanwhile.
        with self._lock:
            with nogil:
                if p_sub[0]:
                    read = swmm_gpkg_read_result_part_ts(
                        gpkg, p_sim, p_otype, p_oid, p_sub, p_var,
                        p_times, p_values, n)
                else:
                    read = swmm_gpkg_read_result_ts(
                        gpkg, p_sim, p_otype, p_oid, p_var,
                        p_times, p_values, n)
        if read < 0:
            raise _gpkg_error("read_result_ts", self.last_error)
        return times[:read], values[:read]

    # ====================================================================
    # Read operations - what a run reports
    # ====================================================================

    def result_objects(self, str sim_id, str obj_type) -> list:
        """List the objects of one type a run reports.

        In the model's order; by ID for a run stored by an engine before
        GeoPackage schema 1.4.0.

        @param sim_id: The run's simulation identifier; an unknown one gives an empty list.
        @type sim_id: str
        @param obj_type: C{"NODE"}, C{"LINK"}, C{"SUBCATCH"} or C{"SYSTEM"}.
        @type obj_type: str
        @rtype: list of L{ResultObject}
        @raise GeoPackageError: If the file cannot be read.
        """
        cdef SWMM_GpkgResultObjects objects = NULL
        cdef SWMM_GpkgResultObject o
        cdef bytes b_sim = sim_id.encode('utf-8'), b_type = obj_type.encode('utf-8')
        if swmm_gpkg_result_objects(self._h(), b_sim, b_type, &objects) != 0:
            raise _gpkg_error("result_objects", self.last_error)
        out = []
        try:
            for i in range(swmm_gpkg_result_object_count(objects)):
                swmm_gpkg_result_object_get(objects, i, &o)
                out.append(ResultObject(o.object_id.decode('utf-8'), _dec(o.sub_id)))
        finally:
            swmm_gpkg_result_objects_free(objects)
        return out

    def result_variables(self, str sim_id, str obj_type) -> list:
        """List the variables a run reports for one object type.

        @param sim_id: The run's simulation identifier; an unknown one gives an empty list.
        @type sim_id: str
        @param obj_type: C{"NODE"}, C{"LINK"}, C{"SUBCATCH"} or C{"SYSTEM"}.
        @type obj_type: str
        @rtype: list of L{ResultVariable}
        @raise GeoPackageError: If the file cannot be read.
        """
        cdef SWMM_GpkgResultVariables variables = NULL
        cdef SWMM_GpkgResultVariable v
        cdef bytes b_sim = sim_id.encode('utf-8'), b_type = obj_type.encode('utf-8')
        if swmm_gpkg_result_variables(self._h(), b_sim, b_type, &variables) != 0:
            raise _gpkg_error("result_variables", self.last_error)
        out = []
        try:
            for i in range(swmm_gpkg_result_variable_count(variables)):
                swmm_gpkg_result_variable_get(variables, i, &v)
                out.append(ResultVariable(v.name.decode('utf-8'), v.category.decode('utf-8'),
                                          _dec(v.units), _dec(v.units_us)))
        finally:
            swmm_gpkg_result_variables_free(variables)
        return out

    def result_times(self, str sim_id):
        """Read a run's report dates.

        @param sim_id: The run's simulation identifier; an unknown one has no dates.
        @type sim_id: str
        @return: Days since 12/30/1899, as a NumPy C{float64} array.
        @rtype: numpy.ndarray
        @raise GeoPackageError: If the file cannot be read.
        """
        cdef bytes b_sim = sim_id.encode('utf-8')
        cdef int n = swmm_gpkg_read_result_times(self._h(), b_sim, NULL, 0)
        if n < 0:
            raise _gpkg_error("result_times", self.last_error)
        cdef np.ndarray[double, ndim=1] times = np.empty(n, dtype=np.float64)
        if n:
            n = swmm_gpkg_read_result_times(self._h(), b_sim, <double*>times.data, n)
            if n < 0:
                raise _gpkg_error("result_times", self.last_error)
        return times[:n]

    def read_result_step(self, str sim_id, str obj_type, str variable, int step):
        """Read one variable of every reported object of a type at one report step.

        @param sim_id: The run's simulation identifier.
        @type sim_id: str
        @param obj_type: C{"NODE"}, C{"LINK"}, C{"SUBCATCH"} or C{"SYSTEM"}.
        @type obj_type: str
        @param variable: Variable name.
        @type variable: str
        @param step: Report step from 0; its date is C{result_times(sim_id)[step]}.
        @type step: int
        @return: Values in the order of L{result_objects}, as a NumPy C{float64}
            array; empty when the run has no such variable or step.
        @rtype: numpy.ndarray
        @raise GeoPackageError: If the file cannot be read.
        """
        cdef bytes b_sim = sim_id.encode('utf-8'), b_type = obj_type.encode('utf-8')
        cdef bytes b_var = variable.encode('utf-8')
        cdef int n = len(self.result_objects(sim_id, obj_type))
        cdef np.ndarray[double, ndim=1] values = np.empty(n, dtype=np.float64)
        if n:
            n = swmm_gpkg_read_result_step(self._h(), b_sim, b_type, b_var, step,
                                           <double*>values.data, n)
            if n < 0:
                raise _gpkg_error("read_result_step", self.last_error)
        return values[:n]

    def result_frame(self, str sim_id, str obj_type, str variable):
        """Read one variable of every reported object as a pandas data frame.

        @param sim_id: The run's simulation identifier.
        @type sim_id: str
        @param obj_type: C{"NODE"}, C{"LINK"}, C{"SUBCATCH"} or C{"SYSTEM"}.
        @type obj_type: str
        @param variable: Variable name.
        @type variable: str
        @return: One row per report date (to the second), one column per object ID;
            for a type stored in parts, one per C{(object ID, part)}.
        @rtype: pandas.DataFrame
        @raise ImportError: If pandas is not installed.
        """
        import pandas as pd
        days = self.result_times(sim_id)
        index = pd.DatetimeIndex(np.datetime64("1899-12-30", "s")
                                 + np.rint(days * 86400.0).astype("timedelta64[s]"),
                                 name="date_time")
        columns = {}
        for o in self.result_objects(sim_id, obj_type):
            values = self.read_result_ts(sim_id, obj_type, o.object_id, variable, o.sub_id)[1]
            if len(values) == len(index):
                columns[o.object_id if o.sub_id is None else (o.object_id, o.sub_id)] = values
        return pd.DataFrame(columns, index=index)

    def run_facts(self, str sim_id):
        """Read a run's dates, report step, flow units, continuity errors and engine.

        @param sim_id: The run's simulation identifier.
        @type sim_id: str
        @rtype: L{RunFacts}
        @raise GeoPackageError: If the file has no such run or cannot be read.
        """
        cdef SWMM_GpkgRunFacts f
        cdef bytes b_sim = sim_id.encode('utf-8')
        if swmm_gpkg_run_facts(self._h(), b_sim, &f) != 0:
            raise _gpkg_error("run_facts", self.last_error)
        return RunFacts(f.start_date, f.end_date, f.report_step, f.continuity_error_runoff,
                        f.continuity_error_flow, f.continuity_error_quality,
                        None if f.flow_units < 0 else f.flow_units, f.step_count,
                        f.status.decode('utf-8'), f.engine_version.decode('utf-8'))

    def run_surface_file(self, str sim_id):
        """The 2D results a run kept beside its HDF5 results.

        The 2D results of a run that keeps its series in the project are in
        the file the model's C{OUTPUT_FILE} names, which each run replaces.

        @param sim_id: The run's simulation identifier.
        @type sim_id: str
        @return: The file's path, or C{None} when the run has no such file.
        @rtype: str or None
        @raise GeoPackageError: If the file cannot be read.
        """
        cdef bytes b_sim = sim_id.encode('utf-8')
        cdef int n = swmm_gpkg_run_surface_file(self._h(), b_sim, NULL, 0)
        if n < 0:
            raise _gpkg_error("run_surface_file", self.last_error)
        cdef bytearray buf = bytearray(n + 1)
        if swmm_gpkg_run_surface_file(self._h(), b_sim, <char*>buf, n + 1) != n:
            raise _gpkg_error("run_surface_file", self.last_error)
        return bytes(buf[:n]).decode('utf-8') if n else None

    # ====================================================================
    # Read operations - summary statistics
    # ====================================================================

    def read_summary(self, str sim_id, str obj_type, str obj_id,
                     str variable, str sub_id=None) -> float:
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
        cdef double v = 0.0
        cdef int rc
        if sub_id:
            rc = swmm_gpkg_read_part_summary(
                self._h(), sim_id.encode('utf-8'),
                obj_type.encode('utf-8'), obj_id.encode('utf-8'),
                sub_id.encode('utf-8'), variable.encode('utf-8'), &v)
        else:
            rc = swmm_gpkg_read_summary(
                self._h(), sim_id.encode('utf-8'),
                obj_type.encode('utf-8'), obj_id.encode('utf-8'),
                variable.encode('utf-8'), &v)
        if rc != 0:
            raise KeyError(f"Summary not found: {obj_type}/{obj_id}/{variable}")
        return v

    # ====================================================================
    # Read operations - what controls did during a run
    # ====================================================================

    def control_actions(self, str sim_id) -> list:
        """What rules and API calls set during a run, in the order they set it.

        Rule actions with a numeric setting are always kept; curve, time-series
        and PID actions only when the model set C{RECORD_MODULATED_CONTROLS}.
        API calls are kept when they changed a value; a status is 1 open, 0
        closed. A file written before runs kept them gives an empty list.

        @param sim_id: The run's simulation identifier.
        @type sim_id: str
        @return: The actions, first first.
        @rtype: list of L{ControlAction}
        @raise GeoPackageError: If the file cannot be read.
        """
        cdef SWMM_GpkgControlActions actions = NULL
        cdef SWMM_GpkgControlAction a
        cdef bytes b_sim = sim_id.encode('utf-8')
        if swmm_gpkg_control_actions(self._h(), b_sim, &actions) != 0:
            raise _gpkg_error("control_actions", self.last_error)
        out = []
        try:
            for i in range(swmm_gpkg_control_action_count(actions)):
                swmm_gpkg_control_action_get(actions, i, &a)
                out.append(ControlAction(a.seq, a.elapsed_seconds, a.date, _dec(a.link_id),
                                         a.source.decode('utf-8'), _dec(a.rule_name),
                                         a.kind.decode('utf-8'), a.before, a.after))
        finally:
            swmm_gpkg_control_actions_free(actions)
        return out

    def run_events(self, str sim_id) -> list:
        """The rule changes made during a run, in order.

        A run with any had its model changed while it went. A file written
        before runs kept them gives an empty list.

        @param sim_id: The run's simulation identifier.
        @type sim_id: str
        @return: The events, first first.
        @rtype: list of L{RunEvent}
        @raise GeoPackageError: If the file cannot be read.
        """
        cdef SWMM_GpkgRunEvents events = NULL
        cdef SWMM_GpkgRunEvent v
        cdef bytes b_sim = sim_id.encode('utf-8')
        if swmm_gpkg_run_events(self._h(), b_sim, &events) != 0:
            raise _gpkg_error("run_events", self.last_error)
        out = []
        try:
            for i in range(swmm_gpkg_run_event_count(events)):
                swmm_gpkg_run_event_get(events, i, &v)
                out.append(RunEvent(v.seq, v.elapsed_seconds, v.date, v.call.decode('utf-8'),
                                    _dec(v.rule_name), _dec(v.rule_text_before),
                                    _dec(v.rule_text_after)))
        finally:
            swmm_gpkg_run_events_free(events)
        return out

    # ====================================================================
    # Write operations - observed data
    # ====================================================================

    def create_observed_series(self, str name, str variable,
                                str obj_type="", str obj_id="",
                                str source="", str units="") -> int:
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
        # NOTE: keep the encoded bytes alive in locals before extracting the
        # raw `const char*` — under Cython >= 3.0.12 the conditional
        # expression `x.encode('utf-8') if x else NULL` cannot unify
        # `bytes` and `void*` and fails to transpile (see plan §Appendix A).
        cdef bytes b_name = name.encode('utf-8')
        cdef bytes b_var = variable.encode('utf-8')
        cdef bytes b_otype = obj_type.encode('utf-8') if obj_type else b""
        cdef bytes b_oid = obj_id.encode('utf-8') if obj_id else b""
        cdef bytes b_src = source.encode('utf-8') if source else b""
        cdef bytes b_units = units.encode('utf-8') if units else b""
        cdef const char* p_otype = <const char*>b_otype if obj_type else NULL
        cdef const char* p_oid = <const char*>b_oid if obj_id else NULL
        cdef const char* p_src = <const char*>b_src if source else NULL
        cdef const char* p_units = <const char*>b_units if units else NULL
        cdef int sid = swmm_gpkg_create_observed_series(
            self._h(),
            b_name, b_var,
            p_otype, p_oid, p_src, p_units)
        if sid < 0:
            raise _gpkg_error("Failed to create series", self.last_error)
        return sid

    def write_observed_value(self, int series_id, str timestamp,
                              double value, str flag=""):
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
        # See create_observed_series above for the encode/NULL pattern
        # rationale.
        cdef bytes b_ts = timestamp.encode('utf-8')
        cdef bytes b_flag = flag.encode('utf-8') if flag else b""
        cdef const char* p_flag = <const char*>b_flag if flag else NULL
        cdef int rc = swmm_gpkg_write_observed_value(
            self._h(), series_id,
            b_ts, value, p_flag)
        if rc != 0:
            raise _gpkg_error("Write failed", self.last_error)

    def write_observed_values(self, int series_id, timestamps, values,
                               flags=None):
        """Bulk-write observed data points.

        For best performance wrap the call in a transaction::

            gpkg.begin()
            gpkg.write_observed_values(sid, timestamps, values)
            gpkg.commit()

        @param series_id: Series ID.
        @type series_id: int
        @param timestamps: List of ISO 8601 timestamp strings.
        @type timestamps: list
        @param values: List or NumPy array of values.
        @type values: np.ndarray
        @param flags: Optional list of quality-flag strings, one per
            timestamp.
        @type flags: list
        @raise GeoPackageError: If the bulk write fails.
        @raise MemoryError: If the C string-pointer arrays cannot be
            allocated.
        """
        cdef int n = len(timestamps)
        cdef np.ndarray[double, ndim=1] vals = np.ascontiguousarray(values, dtype=np.float64)

        self._h()
        if len(vals) != n:
            raise ValueError("timestamps and values must have the same length")
        if flags is not None and len(flags) not in (0, n):
            raise ValueError("flags must be empty or match the timestamp count")
        if n == 0:
            return

        # Build C string arrays
        cdef list ts_bytes = [t.encode('utf-8') for t in timestamps]
        cdef list fl_bytes = ([f.encode('utf-8') for f in flags]
                              if flags else [b""] * n)

        cdef const char** c_ts = <const char**>malloc(n * sizeof(char*))
        cdef const char** c_fl = <const char**>malloc(n * sizeof(char*))
        if c_ts is NULL or c_fl is NULL:
            if c_ts: free(c_ts)
            if c_fl: free(c_fl)
            raise MemoryError()

        cdef SWMM_Gpkg gpkg = self._h()
        cdef const double* p_vals = <const double*>vals.data
        cdef const char** c_fl_arg
        cdef int rc_c
        try:
            for i in range(n):
                c_ts[i] = ts_bytes[i]
                c_fl[i] = fl_bytes[i]
            c_fl_arg = c_fl if flags else NULL
            # Bulk SQL inserts can take a long time for large series;
            # release the GIL so peer threads continue.
            with self._lock:
                with nogil:
                    rc_c = swmm_gpkg_write_observed_values(
                        gpkg, series_id, c_ts, p_vals, c_fl_arg, n)
            if rc_c != 0:
                raise _gpkg_error("Bulk write failed", self.last_error)
        finally:
            free(c_ts)
            free(c_fl)

    # ====================================================================
    # Read operations - observed data
    # ====================================================================

    def observed_series_count(self) -> int:
        """Return the number of observed-data series.

        @return: Observed-series count.
        @rtype: int
        """
        return swmm_gpkg_observed_series_count(self._h())

    def observed_value_count(self, int series_id) -> int:
        """Return the number of values in an observed series.

        @param series_id: Series ID.
        @type series_id: int
        @return: Value count.
        @rtype: int
        """
        return swmm_gpkg_observed_value_count(self._h(), series_id)

    def read_observed_values(self, int series_id):
        """Read observed-timeseries values.

        @param series_id: Series ID.
        @type series_id: int
        @return: Tuple C{(timestamps, values)} where C{timestamps} is a
            list of ISO 8601 strings and C{values} is a NumPy
            C{float64} array.
        @rtype: tuple
        """
        cdef int n = swmm_gpkg_observed_value_count(self._h(), series_id)
        if n <= 0:
            return [], np.empty(0, dtype=np.float64)

        cdef int ts_len = 32
        cdef bytearray ts_buf = bytearray(n * ts_len)
        cdef np.ndarray[double, ndim=1] values = np.empty(n, dtype=np.float64)
        cdef SWMM_Gpkg gpkg = self._h()
        cdef char* p_ts = <char*>ts_buf
        cdef double* p_v = <double*>values.data
        cdef int read
        with self._lock:
            with nogil:
                read = swmm_gpkg_read_observed_values(
                    gpkg, series_id, p_ts, ts_len, p_v, n)

        timestamps = []
        for i in range(read):
            ts_raw = ts_buf[i * ts_len:(i + 1) * ts_len]
            ts_str = ts_raw.split(b'\x00')[0].decode('utf-8')
            timestamps.append(ts_str)

        return timestamps, values[:read]

    # ====================================================================
    # Layer queries (ad-hoc SQL)
    # ====================================================================

    def query_int(self, str sql) -> int:
        """Execute a read-only SQL query and return the first integer result.

        @param sql: C{SELECT} query string.
        @type sql: str
        @return: Integer result of the query.
        @rtype: int
        """
        return swmm_gpkg_query_int(self._h(), sql.encode('utf-8'))

    def query_double(self, str sql) -> float:
        """Execute a read-only SQL query and return the first double result.

        @param sql: C{SELECT} query string.
        @type sql: str
        @return: Double-precision result of the query.
        @rtype: float
        @raise GeoPackageError: If the query fails.
        """
        cdef double v = 0.0
        cdef int rc = swmm_gpkg_query_double(self._h(),
                                              sql.encode('utf-8'), &v)
        if rc != 0:
            raise _gpkg_error("Query failed", self.last_error)
        return v

    def query_text(self, str sql) -> str:
        """Execute a read-only SQL query and return the first result as text.

        @param sql: C{SELECT} query string.
        @type sql: str
        @return: Text of the first row's first column; C{""} for a NULL value.
        @rtype: str
        @raise GeoPackageError: If the query fails or returns no row.
        """
        cdef bytes b_sql = sql.encode('utf-8')
        cdef int n = swmm_gpkg_query_text(self._h(), b_sql, NULL, 0)
        if n < 0:
            raise _gpkg_error("Query failed", self.last_error)
        cdef bytearray buf = bytearray(n + 1)
        if swmm_gpkg_query_text(self._h(), b_sql, <char*>buf, n + 1) < 0:
            raise _gpkg_error("Query failed", self.last_error)
        return bytes(buf[:n]).decode('utf-8')


# ====================================================================
# Schema queries - module-level registration
# ====================================================================

def register(str key="", str org="", str email="", str deploy="") -> bool:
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
    # See GeoPackage.create_observed_series for the encode/NULL pattern
    # rationale (Cython >= 3.0.12 cannot unify bytes / void* in a conditional).
    cdef bytes b_key = key.encode('utf-8') if key else b""
    cdef bytes b_org = org.encode('utf-8') if org else b""
    cdef bytes b_email = email.encode('utf-8') if email else b""
    cdef bytes b_deploy = deploy.encode('utf-8') if deploy else b""
    cdef const char* p_key = <const char*>b_key if key else NULL
    cdef const char* p_org = <const char*>b_org if org else NULL
    cdef const char* p_email = <const char*>b_email if email else NULL
    cdef const char* p_deploy = <const char*>b_deploy if deploy else NULL
    return swmm_gpkg_register(p_key, p_org, p_email, p_deploy) != 0

def is_registered() -> bool:
    """Check whether the GeoPackage plugin is registered.

    @return: C{True} if registered.
    @rtype: bool
    """
    return swmm_gpkg_is_registered() != 0



# ====================================================================
# Scenario and revision history (openswmm_scenario.h)
# ====================================================================

cdef extern from "openswmm_scenario.h":
    ctypedef struct SWMM_ScnActor:
        const char* author
        const char* agent_session
        const char* app
    ctypedef struct SWMM_ScnStatus:
        char scenario[256]
        char base_revision_id[65]
        char base_model_hash[65]
        char model_hash[65]
        int has_working_copy
        int dirty
        int objects
        int added
        int removed
        int modified
        int moved
        int renamed
    ctypedef void* SWMM_ScnChanges
    ctypedef struct SWMM_ScnChange:
        const char* object_kind
        const char* object_id
        const char* change
        const char* table_name
        const char* column_name
        const char* old_value
        const char* new_value
        const char* renamed_from
        int has_extent
        double min_x
        double min_y
        double max_x
        double max_y
        int display_units
    ctypedef void* SWMM_ScnLog
    ctypedef struct SWMM_ScnRevision:
        const char* revision_id
        const char* snapshot_id
        const char* model_hash
        const char* kind
        const char* message
        const char* author
        const char* agent_session
        const char* app
        const char* created_at
        const char* rebased_from
        int parent_count
        int scenario_count
        int milestone_count
        int run_count
    ctypedef void* SWMM_ScnRefs
    ctypedef struct SWMM_ScnRef:
        const char* name
        const char* kind
        const char* revision_id
        const char* description
        const char* created_at
        const char* updated_at
    ctypedef void* SWMM_ScnJournal
    ctypedef struct SWMM_ScnJournalEntry:
        const char* session_id
        int seq
        const char* at
        const char* actor
        const char* agent_session
        const char* description
        const char* object_refs
        int undone
        const char* revision_id
    ctypedef struct SWMM_ScnPatchFilter:
        const char* kinds
        const char* const* ids
        int id_count
        const char* title
        const SWMM_ScnActor* who
    ctypedef struct SWMM_ScnPatchInfo:
        char patch_id[65]
        int verified
        char title[256]
        char author[256]
        char agent[256]
        char created[32]
        char source[256]
        char from_revision[65]
        char from_model[65]
        char to_revision[65]
        char to_model[65]
        char schema[16]
        int hash_version
        char units[8]
        char crs[64]
        char omitted[64]
        int changes
        int added
        int removed
        int modified
        int renamed
        int moved
        int replaced
        char error[256]
    ctypedef struct SWMM_ScnResolution:
        int change
        int choice
        const char* value
    ctypedef struct SWMM_ScnApplyOptions:
        int mode
        int reverse
        const char* id_map_path
        int commit
        const char* message
        const SWMM_ScnActor* who
        const SWMM_ScnResolution* resolutions
        int resolution_count
        double match_tolerance
        const char* write_map_path
    ctypedef void* SWMM_ScnApplyReport
    ctypedef struct SWMM_ScnApplySummary:
        const char* patch_id
        const char* title
        int clean
        int already
        int conflicts
        int skipped
        int resolved
        int overwritten
        int written
        int applied
        const char* refused
        const char* applied_in
        const char* revision_id
        int warning_count
        int model_error_count
        int model_warning_count
        const char* error
    ctypedef struct SWMM_ScnApplyChange:
        int block
        const char* object_kind
        const char* object_id
        const char* target_id
        const char* change
        const char* table_name
        const char* column_name
        const char* key
        const char* expected
        const char* target
        const char* patch
        const char* status
        const char* reason
        const char* action
        const char* written
        int has_extent
        double min_x
        double min_y
        double max_x
        double max_y
    ctypedef struct SWMM_ScnMatchCandidate:
        const char* kind
        const char* source
        const char* target_id
        double distance
    ctypedef void* SWMM_ScnSeriesReport
    ctypedef struct SWMM_ScnSeriesPatch:
        int index
        const char* path
        const char* revision_id
        const char* patch_id
        const char* title
        const char* author
        const char* status
        const char* reason
    ctypedef struct SWMM_ScnSeriesSummary:
        int patches
        int written
        int skipped
        int stopped_at
        const char* refused
    ctypedef void* SWMM_ScnMerge
    ctypedef struct SWMM_ScnMergeSummary:
        const char* ours
        const char* theirs
        const char* ancestor
        const char* started_at
        const char* actor
        int conflicts
        int open
        int written
    ctypedef struct SWMM_ScnMergeConflict:
        int seq
        const char* object_kind
        const char* object_id
        const char* table_name
        const char* column_name
        const char* key
        const char* ancestor
        const char* ours
        const char* theirs
        const char* reason
        int choice
        const char* value
        int can_take
        int can_value
    ctypedef struct SWMM_ScnUpdateResolution:
        const char* scenario
        int change
        int choice
        const char* value
    ctypedef struct SWMM_ScnUpdateOptions:
        int method
        const char* const* revisions
        int revision_count
        int include_children
        int dry_run
        const SWMM_ScnActor* actor
        const char* batch_message
        const SWMM_ScnUpdateResolution* resolutions
        int resolution_count
    ctypedef void* SWMM_ScnUpdateReport
    ctypedef struct SWMM_ScnUpdateScenario:
        const char* name
        const char* built_on
        int outcome
        const char* revision_id
        const char* reason
    ctypedef struct SWMM_ScnUpdateChange:
        const char* object_kind
        const char* object_id
        const char* table_name
        const char* column_name
        const char* key
        const char* ancestor
        const char* source
        const char* scenario
        const char* status
        const char* reason
        int choice
        const char* value
        int can_keep
        int can_take
        int can_value

    int swmm_scn_enable(SWMM_Gpkg g) nogil
    int swmm_scn_adopt_history(SWMM_Gpkg g) nogil
    int swmm_scn_status(SWMM_Gpkg g, SWMM_ScnStatus* out) nogil
    int swmm_scn_commit(SWMM_Gpkg g, const char* message, const SWMM_ScnActor* who,
                        char* revision_id, int bufsz) nogil
    int swmm_scn_switch(SWMM_Gpkg g, const char* ref, int on_dirty) nogil
    int swmm_scn_switch_as(SWMM_Gpkg g, const char* ref, int on_dirty,
                           const SWMM_ScnActor* who) nogil
    int swmm_scn_revert(SWMM_Gpkg g, const char* ref, const char* message,
                        const SWMM_ScnActor* who, char* revision_id, int bufsz) nogil
    int swmm_scn_create(SWMM_Gpkg g, const char* name, const char* from_ref,
                        const char* description) nogil
    int swmm_scn_rename(SWMM_Gpkg g, const char* name, const char* new_name) nogil
    int swmm_scn_delete(SWMM_Gpkg g, const char* name) nogil
    int swmm_scn_tag(SWMM_Gpkg g, const char* name, const char* ref, const char* note) nogil
    int swmm_scn_refs(SWMM_Gpkg g, SWMM_ScnRefs* out) nogil
    int swmm_scn_refs_count(SWMM_ScnRefs refs)
    int swmm_scn_refs_get(SWMM_ScnRefs refs, int index, SWMM_ScnRef* out)
    const char* swmm_scn_refs_follows(SWMM_ScnRefs refs, int index)
    void swmm_scn_refs_free(SWMM_ScnRefs refs)
    int swmm_scn_compare(SWMM_Gpkg g, const char* from_ref, const char* to_ref,
                         SWMM_ScnChanges* out) nogil
    int swmm_scn_changes_count(SWMM_ScnChanges changes)
    int swmm_scn_changes_get(SWMM_ScnChanges changes, int index, SWMM_ScnChange* out)
    void swmm_scn_changes_free(SWMM_ScnChanges changes)
    int swmm_scn_log(SWMM_Gpkg g, const char* ref, SWMM_ScnLog* out) nogil
    int swmm_scn_log_count(SWMM_ScnLog log)
    int swmm_scn_log_get(SWMM_ScnLog log, int index, SWMM_ScnRevision* out)
    const char* swmm_scn_log_parent(SWMM_ScnLog log, int index, int k)
    const char* swmm_scn_log_scenario(SWMM_ScnLog log, int index, int k)
    const char* swmm_scn_log_milestone(SWMM_ScnLog log, int index, int k)
    const char* swmm_scn_log_run(SWMM_ScnLog log, int index, int k)
    const char* swmm_scn_log_patch_author(SWMM_ScnLog log, int index)
    void swmm_scn_log_free(SWMM_ScnLog log)
    int swmm_scn_run_revision(SWMM_Gpkg g, const char* simulation_id,
                              char* revision_id, int bufsz) nogil
    int swmm_scn_journal_append(SWMM_Gpkg g, const char* session, const char* description,
                                const char* object_refs_json, const SWMM_ScnActor* who) nogil
    int swmm_scn_journal_undo(SWMM_Gpkg g, const char* session) nogil
    int swmm_scn_journal_redo(SWMM_Gpkg g, const char* session) nogil
    int swmm_scn_journal_draft(SWMM_Gpkg g, char* buf, int bufsz) nogil
    int swmm_scn_journal(SWMM_Gpkg g, const char* revision_id, SWMM_ScnJournal* out) nogil
    int swmm_scn_journal_count(SWMM_ScnJournal journal)
    int swmm_scn_journal_get(SWMM_ScnJournal journal, int index, SWMM_ScnJournalEntry* out)
    void swmm_scn_journal_free(SWMM_ScnJournal journal)
    int swmm_scn_patch_create(SWMM_Gpkg g, const char* from_ref, const char* to_ref,
                              const SWMM_ScnPatchFilter* filter, const char* path) nogil
    int swmm_scn_patch_text(SWMM_Gpkg g, const char* from_ref, const char* to_ref,
                            const SWMM_ScnPatchFilter* filter, char* buf, int bufsz) nogil
    int swmm_scn_patch_inspect(const char* path, SWMM_ScnPatchInfo* out) nogil
    int swmm_scn_patch_check(SWMM_Gpkg g, const char* path, const SWMM_ScnApplyOptions* options,
                             SWMM_ScnApplyReport* out) nogil
    int swmm_scn_patch_apply(SWMM_Gpkg g, const char* path, const SWMM_ScnApplyOptions* options,
                             SWMM_ScnApplyReport* out) nogil
    int swmm_scn_patch_apply_inp(const char* inp_in, const char* path, const char* inp_out,
                                 const SWMM_ScnApplyOptions* options,
                                 SWMM_ScnApplyReport* out) nogil
    int swmm_scn_apply_summary(SWMM_ScnApplyReport report, SWMM_ScnApplySummary* out)
    int swmm_scn_apply_count(SWMM_ScnApplyReport report)
    int swmm_scn_apply_get(SWMM_ScnApplyReport report, int index, SWMM_ScnApplyChange* out)
    int swmm_scn_apply_match(SWMM_ScnApplyReport report, int index, const char** matched_by,
                             double* distance)
    int swmm_scn_apply_candidate_count(SWMM_ScnApplyReport report, int index)
    int swmm_scn_apply_candidate(SWMM_ScnApplyReport report, int index, int candidate,
                                 SWMM_ScnMatchCandidate* out)
    const char* swmm_scn_apply_message(SWMM_ScnApplyReport report, int which, int index)
    void swmm_scn_apply_free(SWMM_ScnApplyReport report)
    int swmm_scn_patch_create_series(SWMM_Gpkg g, const char* from_ref, const char* to_ref,
                                     const SWMM_ScnPatchFilter* filter, const char* folder,
                                     SWMM_ScnSeriesReport* out) nogil
    int swmm_scn_patch_check_series(SWMM_Gpkg g, const char* const* paths, int n,
                                    const SWMM_ScnApplyOptions* options,
                                    SWMM_ScnSeriesReport* out) nogil
    int swmm_scn_patch_apply_series(SWMM_Gpkg g, const char* const* paths, int n,
                                    const SWMM_ScnApplyOptions* options,
                                    SWMM_ScnSeriesReport* out) nogil
    int swmm_scn_series_summary(SWMM_ScnSeriesReport report, SWMM_ScnSeriesSummary* out)
    int swmm_scn_series_count(SWMM_ScnSeriesReport report)
    int swmm_scn_series_get(SWMM_ScnSeriesReport report, int index, SWMM_ScnSeriesPatch* out)
    SWMM_ScnApplyReport swmm_scn_series_report(SWMM_ScnSeriesReport report, int index)
    void swmm_scn_series_free(SWMM_ScnSeriesReport report)
    int swmm_scn_merge(SWMM_Gpkg g, const char* theirs_ref, SWMM_ScnMerge* out) nogil
    int swmm_scn_merge_check(SWMM_Gpkg g, const char* theirs_ref, SWMM_ScnMerge* out) nogil
    int swmm_scn_resolve(SWMM_Gpkg g, int conflict, int choice, const char* value) nogil
    int swmm_scn_merge_summary(SWMM_ScnMerge merge, SWMM_ScnMergeSummary* out)
    SWMM_ScnApplyReport swmm_scn_merge_report(SWMM_ScnMerge merge)
    int swmm_scn_merge_conflict_count(SWMM_ScnMerge merge)
    int swmm_scn_merge_conflict_get(SWMM_ScnMerge merge, int index, SWMM_ScnMergeConflict* out)
    void swmm_scn_merge_free(SWMM_ScnMerge merge)
    int swmm_scn_update_from(SWMM_Gpkg g, const char* source_ref, const char* const* targets,
                             int n_targets, const SWMM_ScnUpdateOptions* opt,
                             SWMM_ScnUpdateReport* out) nogil
    int swmm_scn_update_undo(SWMM_Gpkg g, const char* batch_id) nogil
    int swmm_scn_update_count(SWMM_ScnUpdateReport report)
    int swmm_scn_update_get(SWMM_ScnUpdateReport report, int index, SWMM_ScnUpdateScenario* out)
    int swmm_scn_update_change_count(SWMM_ScnUpdateReport report, int scenario)
    int swmm_scn_update_change_get(SWMM_ScnUpdateReport report, int scenario, int index,
                                   SWMM_ScnUpdateChange* out)
    const char* swmm_scn_update_batch(SWMM_ScnUpdateReport report)
    void swmm_scn_update_free(SWMM_ScnUpdateReport report)
    int swmm_scn_set_follow(SWMM_Gpkg g, const char* scenario, const char* source) nogil
    int swmm_scn_follow_report(SWMM_Gpkg g, SWMM_ScnUpdateReport* out)
    ctypedef void* SWMM_ScnDirtyList
    ctypedef struct SWMM_ScnDirtyObject:
        const char* object_kind
        const char* object_id
        const char* change
        const char* renamed_from
        const char* tables
        const char* first_at
    int swmm_scn_dirty(SWMM_Gpkg g, SWMM_ScnDirtyList* out) nogil
    int swmm_scn_dirty_count(SWMM_ScnDirtyList dirty)
    int swmm_scn_dirty_get(SWMM_ScnDirtyList dirty, int index, SWMM_ScnDirtyObject* out)
    void swmm_scn_dirty_free(SWMM_ScnDirtyList dirty)
    ctypedef void* SWMM_ScnAttachments
    ctypedef struct SWMM_ScnAttachment:
        const char* revision_id
        const char* kind
        const char* content
        const char* created_at
        const char* actor
    int swmm_scn_attach(SWMM_Gpkg g, const char* ref, const char* kind, const char* content,
                        const SWMM_ScnActor* who) nogil
    int swmm_scn_attachments(SWMM_Gpkg g, const char* ref, const char* kind,
                             SWMM_ScnAttachments* out) nogil
    int swmm_scn_attachments_count(SWMM_ScnAttachments attachments)
    int swmm_scn_attachments_get(SWMM_ScnAttachments attachments, int index,
                                 SWMM_ScnAttachment* out)
    void swmm_scn_attachments_free(SWMM_ScnAttachments attachments)
    int swmm_scn_export_inp(SWMM_Gpkg g, const char* ref, const char* inp_path) nogil
    int swmm_scn_export_prov(SWMM_Gpkg g, const char* simulation_id, const char* path) nogil
    ctypedef struct SWMM_ScnExportOptions:
        int without_history
        int runs
        int without_result_files
    int swmm_scn_export_project(SWMM_Gpkg g, const char* path,
                                const SWMM_ScnExportOptions* opt) nogil
    ctypedef void* SWMM_ScnExportReport
    ctypedef struct SWMM_ScnExportSummary:
        int scenarios
        int milestones
        int revisions
        int runs
        int newest_runs
        long long model_bytes
        long long history_bytes
        long long run_bytes
        long long newest_run_bytes
        long long result_file_bytes
        long long newest_result_file_bytes
    ctypedef struct SWMM_ScnExportFile:
        const char* name
        int stored
        long long bytes
    int swmm_scn_export_project_check(SWMM_Gpkg g, SWMM_ScnExportReport* out) nogil
    int swmm_scn_export_project_summary(SWMM_ScnExportReport report, SWMM_ScnExportSummary* out)
    int swmm_scn_export_project_file_count(SWMM_ScnExportReport report)
    int swmm_scn_export_project_file_get(SWMM_ScnExportReport report, int index,
                                         SWMM_ScnExportFile* out)
    void swmm_scn_export_project_free(SWMM_ScnExportReport report)
    ctypedef struct SWMM_ScnPruneOptions:
        double runs_older_than_days
        int keep_latest_run
        int compact
        int keep_models
    ctypedef void* SWMM_ScnPruneReport
    ctypedef struct SWMM_ScnPruneSummary:
        int snapshots
        int revisions
        long long model_rows
        int runs
        int runs_removed
        long long file_bytes
        long long free_bytes
        long long compacted_bytes
        long long model_bytes
    ctypedef struct SWMM_ScnPrunedRevision:
        const char* revision_id
        const char* kind
        const char* message
        const char* created_at
    ctypedef struct SWMM_ScnPruneRun:
        const char* run_id
        const char* revision_id
        const char* created_at
        int removed
        long long bytes
    ctypedef struct SWMM_ScnPruneKept:
        int heads
        int milestones
        int runs
        int patches
        int update
        int attachments
        int merge
        int forks
        int shared
        int pruned
    int swmm_scn_prune_kept(SWMM_ScnPruneReport report, SWMM_ScnPruneKept* out)
    int swmm_scn_prune_check(SWMM_Gpkg g, const SWMM_ScnPruneOptions* opt,
                             SWMM_ScnPruneReport* out) nogil
    int swmm_scn_prune(SWMM_Gpkg g, const SWMM_ScnPruneOptions* opt,
                       SWMM_ScnPruneReport* out) nogil
    int swmm_scn_prune_summary(SWMM_ScnPruneReport report, SWMM_ScnPruneSummary* out)
    int swmm_scn_prune_revision_count(SWMM_ScnPruneReport report)
    int swmm_scn_prune_revision_get(SWMM_ScnPruneReport report, int index,
                                    SWMM_ScnPrunedRevision* out)
    int swmm_scn_prune_run_count(SWMM_ScnPruneReport report)
    int swmm_scn_prune_run_get(SWMM_ScnPruneReport report, int index, SWMM_ScnPruneRun* out)
    void swmm_scn_prune_free(SWMM_ScnPruneReport report)


# Return codes of openswmm_scenario.h, by name.
_SCN_REASONS = {-1: "error", -2: "not_found", -3: "ambiguous", -4: "dirty",
                -5: "no_working_copy", -6: "exists", -7: "invalid", -8: "corrupt",
                -9: "conflict", -10: "model", -11: "pruned"}
_ON_DIRTY = {"refuse": 0, "park": 1, "discard": 2}
_APPLY_MODES = {"strict": 0, "interactive": 1, "three_way": 2, "force": 3}
_CHOICES = {"keep": 0, "take": 1}
_MERGE_CHOICES = {"ours": 0, "theirs": 1}
_MERGE_CHOICE_NAMES = {0: "ours", 1: "theirs", 2: "value"}
_UPDATE_METHODS = {"rebase": 0, "merge": 1}
_UPDATE_CHOICES = {"scenario": 0, "source": 1}
_UPDATE_CHOICE_NAMES = {0: "scenario", 1: "source", 2: "value"}
_UPDATE_OUTCOMES = {0: "up_to_date", 1: "clean", 2: "conflict", 3: "commit_first"}


class HistoryError(GeoPackageError):
    """A history call failed.

    @ivar reason: Why, as one word: C{not_found} (a ref names nothing),
        C{ambiguous} (a revision prefix matches several), C{dirty}
        (uncommitted changes and C{on_dirty="refuse"}), C{no_working_copy},
        C{exists} (a scenario or milestone of that name), C{invalid} (an
        argument), C{corrupt} (a snapshot lost its hash), C{conflict} (a
        patch's or a merge's conflict has no answer), C{model} (a patched or
        combined model does not load), C{pruned} (the revision's model was
        pruned) or C{error}.
    """

    def __init__(self, reason, message):
        super().__init__(ErrorCode.IO, message)
        self.reason = reason


cdef inline bytes _enc(object s):
    return None if s is None else (<str>s).encode('utf-8')


cdef inline const char* _ptr(bytes b):
    # An if, not a conditional expression: Cython cannot unify NULL and const char*.
    if b is None:
        return NULL
    return <const char*>b


cdef inline object _dec(const char* s):
    return None if s is NULL else s.decode('utf-8')


class HistoryStatus(NamedTuple):
    """The working copy against the revision it started from; from :meth:`History.status`."""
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
    """A scenario or milestone; from :meth:`History.refs`."""
    name: str
    kind: str
    revision_id: str
    description: Optional[str]
    created_at: str
    updated_at: str
    follows: Optional[str] = None


class HistoryChange(NamedTuple):
    """One change between two states of the project; from :meth:`History.compare`."""
    object_kind: str
    object_id: str
    change: str
    table_name: Optional[str]
    column_name: Optional[str]
    old_value: Optional[str]
    new_value: Optional[str]
    renamed_from: Optional[str]
    extent: Optional[tuple]
    display_units: bool


class DirtyObject(NamedTuple):
    """One object of the working copy that differs from its base; from :meth:`History.dirty`."""
    object_kind: str
    object_id: str
    change: str
    renamed_from: Optional[str]
    tables: list
    first_at: Optional[str]


class PrunedRevision(NamedTuple):
    """A revision whose model a prune frees; its row stays. From :meth:`History.prune`."""
    revision_id: str
    kind: str
    message: str
    created_at: str


class PruneRun(NamedTuple):
    """A run whose revision is not a head or a milestone; from :meth:`History.prune`."""
    run_id: str
    revision_id: Optional[str]
    created_at: str
    removed: bool
    bytes: int = 0  # about how much of the file its rows take


class PruneReport(NamedTuple):
    """What a prune frees (or, from :meth:`History.prune_check`, would free)."""
    snapshots: int
    revisions: list
    model_rows: int
    runs: list
    file_bytes: int
    free_bytes: int
    compacted_bytes: Optional[int]
    model_bytes: int = 0  # about how much of the file the freed model rows take
    kept: Optional[dict] = None  # why the other revisions keep their model: reason to count


class ExportFile(NamedTuple):
    """An input file the working copy names; from :meth:`History.export_project_check`."""
    name: str
    stored: bool  # the project holds a copy, which every export carries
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
    files: list


class Revision(NamedTuple):
    """One revision of the history; from :meth:`History.log`."""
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
    parents: list
    scenarios: list
    milestones: list
    runs: list
    patch_author: Optional[str] = None  # who wrote the patch it applied; None when none


class JournalEntry(NamedTuple):
    """One entry of the intent journal; from :meth:`History.journal`."""
    session_id: str
    seq: int
    at: str
    actor: str
    agent_session: Optional[str]
    description: str
    object_refs: Optional[str]
    undone: bool
    revision_id: Optional[str]


class Attachment(NamedTuple):
    """Content kept with a revision under a kind; from :meth:`History.attachments`."""
    revision_id: str
    kind: str
    content: str
    created_at: str
    actor: str


class PatchInfo(NamedTuple):
    """A patch file's header and block counts; from :func:`inspect_patch`. Absent text is ``""``."""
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
    :attr:`PatchChange.candidates`."""
    kind: str
    source: str
    target_id: str
    distance: float


class PatchChange(NamedTuple):
    """One change of a patch checked or applied against a model; in :attr:`PatchReport.changes`."""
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
    extent: Optional[tuple]
    matched_by: Optional[str]
    match_distance: Optional[float]
    candidates: tuple = ()


class PatchReport(NamedTuple):
    """What checking or applying a patch did; from :meth:`History.check_patch`,
    :meth:`History.apply_patch` and :func:`apply_patch_to_inp`."""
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
    warnings: list
    model_errors: list
    model_warnings: list
    changes: list


class SeriesPatch(NamedTuple):
    """One patch of a series; in :attr:`SeriesReport.patches`. C{number} is its place in the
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
    :meth:`History.patch_create_series`, :meth:`History.check_patch_series` and
    :meth:`History.apply_patch_series`."""
    written: int
    skipped: int
    stopped_at: int
    refused: Optional[str]
    patches: list


class MergeConflict(NamedTuple):
    """One conflict of a merge; in :attr:`MergeResult.conflicts`."""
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
    """The merge in progress; from :meth:`History.merge` and :meth:`History.resolve`."""
    ours: str
    theirs: str
    ancestor: str
    started_at: str
    actor: str
    open: int
    written: bool
    refused: Optional[str]
    conflicts: list
    report: PatchReport


class UpdateChange(NamedTuple):
    """One change of a scenario's update; in :attr:`UpdateScenario.changes`."""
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
    """What an update did to one scenario; in :attr:`UpdateResult.scenarios`."""
    name: str
    built_on: Optional[str]
    outcome: str
    revision_id: Optional[str]
    reason: Optional[str]
    changes: list


class UpdateResult(NamedTuple):
    """The outcome of :meth:`History.update_from`."""
    batch: Optional[str]
    scenarios: list


cdef class History:
    """Scenarios, revisions and the edit journal of one GeoPackage project.

    A thin layer over the C{swmm_scn_*} calls of C{openswmm_scenario.h}, so a
    revision made from Python shows up in SWMMVis and the CLI like one made
    by hand. Every C{ref} argument takes a scenario or milestone name, a
    revision ID or a unique prefix of one (four characters or more), or a
    run ID, which means the revision that run used::

        with GeoPackage("project.gpkg") as gpkg:
            history = History(gpkg)
            history.commit("Upsized the trunk", author="Ada Modeler")
            for change in history.compare("Baseline", "Alt A"):
                print(change["object_id"], change["change"])
    """

    cdef GeoPackage _gpkg

    def __init__(self, GeoPackage gpkg not None):
        """Use the history of an open project.

        @param gpkg: The open project.
        @type gpkg: GeoPackage
        """
        self._gpkg = gpkg

    cdef int _check(self, int rc, str what) except? -100:
        if rc < 0:
            detail = self._gpkg.last_error
            raise HistoryError(_SCN_REASONS.get(rc, "error"),
                               f"{what}: {detail}" if detail else what)
        return rc

    def enable(self):
        """Create the history tables; harmless when they exist."""
        self._check(swmm_scn_enable(self._gpkg._h()), "Enabling history failed")

    def adopt(self) -> int:
        """Turn the saved model and the runs of an older file into revisions.

        @return: Revisions made; 0 when there was nothing to adopt.
        @rtype: int
        """
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef int rc
        with nogil:
            rc = swmm_scn_adopt_history(g)
        return self._check(rc, "Adopting history failed")

    def status(self) -> HistoryStatus:
        """The working copy against the revision it started from.

        @return: C{scenario} (C{""} when on none), C{base_revision_id},
            C{base_model_hash}, C{model_hash}, C{has_working_copy},
            C{dirty}, C{objects}, and the object counts C{added},
            C{removed}, C{modified}, C{moved} and C{renamed}.
        @rtype: HistoryStatus
        """
        cdef SWMM_ScnStatus s
        self._check(swmm_scn_status(self._gpkg._h(), &s), "Status failed")
        return HistoryStatus(
            scenario=s.scenario.decode('utf-8'),
            base_revision_id=s.base_revision_id.decode('utf-8'),
            base_model_hash=s.base_model_hash.decode('utf-8'),
            model_hash=s.model_hash.decode('utf-8'),
            has_working_copy=bool(s.has_working_copy),
            dirty=bool(s.dirty),
            objects=s.objects,
            added=s.added,
            removed=s.removed,
            modified=s.modified,
            moved=s.moved,
            renamed=s.renamed,
        )

    def commit(self, message, str author, agent_session=None, app=None) -> str:
        """Record the working copy as a revision of the current scenario.

        @param message: What changed and why, or C{None}.
        @param author: Person responsible.
        @param agent_session: Script or AI agent acting for them, or C{None}.
        @param app: Application name and version, or C{None}.
        @return: The new revision's ID; when nothing changed, the ID of the
            revision the working copy already equals.
        @rtype: str
        """
        cdef bytes b_msg = _enc(message), b_author = _enc(author)
        cdef bytes b_session = _enc(agent_session), b_app = _enc(app)
        cdef SWMM_ScnActor who
        who.author = _ptr(b_author)
        who.agent_session = _ptr(b_session)
        who.app = _ptr(b_app)
        cdef char buf[65]
        buf[0] = 0
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef const char* c_msg = _ptr(b_msg)
        cdef int rc
        with nogil:
            rc = swmm_scn_commit(g, c_msg, &who, buf, 65)
        self._check(rc, "Commit failed")
        return buf.decode('utf-8')

    def revert(self, str ref, message, str author, agent_session=None, app=None) -> str:
        """Undo a revision: record a revision of kind C{revert} that takes
        its changes back out of the working copy.

        Nothing is written when a later change touched the same values
        (L{HistoryError} with reason C{conflict}), when the working copy has
        uncommitted changes (C{dirty}), or for a first revision (C{invalid}).

        @param ref: The revision to undo: scenario, milestone, revision or run.
        @param message: Commit message, or C{None} for C{Revert "<its first line>"}.
        @param author: Person responsible.
        @param agent_session: Script or AI agent acting for them, or C{None}.
        @param app: Application name and version, or C{None}.
        @return: The new revision's ID; when the working copy holds none of
            its changes, the ID of the working copy's base.
        @rtype: str
        """
        cdef bytes b_ref = _enc(ref), b_msg = _enc(message), b_author = _enc(author)
        cdef bytes b_session = _enc(agent_session), b_app = _enc(app)
        cdef SWMM_ScnActor who
        who.author = _ptr(b_author)
        who.agent_session = _ptr(b_session)
        who.app = _ptr(b_app)
        cdef char buf[65]
        buf[0] = 0
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef const char* c_ref = _ptr(b_ref)
        cdef const char* c_msg = _ptr(b_msg)
        cdef int rc
        with nogil:
            rc = swmm_scn_revert(g, c_ref, c_msg, &who, buf, 65)
        self._check(rc, f"Reverting {ref} failed")
        return buf.decode('utf-8')

    def switch(self, str ref, str on_dirty="refuse", author=None, agent_session=None, app=None):
        """Make a revision the working copy, and its scenario current.

        @param ref: Scenario, milestone, revision or run.
        @param on_dirty: What to do with uncommitted changes: C{"refuse"}
            raises L{HistoryError} with reason C{dirty}; C{"park"} keeps them
            as a revision no scenario points at; C{"discard"} drops them.
        @param author: Person the parked revision is by; its journal entries
            keep their own authors. C{None} for the author of the newest
            uncommitted journal entry, or C{openswmm.engine} without one.
        @param agent_session: Script or AI agent acting for the author, or C{None}.
        @param app: Application name and version, or C{None}. Parking with
            this or C{agent_session} but no author raises L{HistoryError}
            with reason C{invalid}.
        """
        if on_dirty not in _ON_DIRTY:
            raise ValueError(f"on_dirty must be one of {sorted(_ON_DIRTY)}, not {on_dirty!r}")
        cdef bytes b_ref = _enc(ref), b_author = _enc(author)
        cdef bytes b_session = _enc(agent_session), b_app = _enc(app)
        cdef SWMM_ScnActor who
        who.author = _ptr(b_author)
        who.agent_session = _ptr(b_session)
        who.app = _ptr(b_app)
        cdef bint named = not (author is None and agent_session is None and app is None)
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef const char* c_ref = _ptr(b_ref)
        cdef int mode = _ON_DIRTY[on_dirty]
        cdef int rc
        with nogil:
            if named:
                rc = swmm_scn_switch_as(g, c_ref, mode, &who)
            else:
                rc = swmm_scn_switch(g, c_ref, mode)
        self._check(rc, f"Switch to {ref} failed")

    def create(self, str name, from_ref=None, description=None):
        """Start a scenario.

        @param name: Its name.
        @param from_ref: Where it starts; C{None} for the working copy's base.
        @param description: What it is for, or C{None}.
        """
        cdef bytes b_name = _enc(name), b_from = _enc(from_ref), b_desc = _enc(description)
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef const char* c_name = _ptr(b_name)
        cdef const char* c_from = _ptr(b_from)
        cdef const char* c_desc = _ptr(b_desc)
        cdef int rc
        with nogil:
            rc = swmm_scn_create(g, c_name, c_from, c_desc)
        self._check(rc, f"Creating scenario {name} failed")

    def rename(self, str name, str new_name):
        """Give a scenario another name.

        The working copy, the scenarios that follow it and the updates that
        moved it take the new name.

        @param name: The scenario; not C{"Baseline"}.
        @param new_name: Its new name.
        """
        cdef bytes b_name = _enc(name), b_new = _enc(new_name)
        self._check(swmm_scn_rename(self._gpkg._h(), _ptr(b_name), _ptr(b_new)),
                    f"Renaming scenario {name} failed")

    def delete(self, str name):
        """Delete a scenario: its name, not its revisions or runs.

        L{create} from its last revision (see L{refs}) brings it back.
        Scenarios that follow it follow none.

        @param name: The scenario; neither C{"Baseline"} nor the open one.
        """
        cdef bytes b_name = _enc(name)
        self._check(swmm_scn_delete(self._gpkg._h(), _ptr(b_name)),
                    f"Deleting scenario {name} failed")

    def tag(self, str name, ref=None, note=None):
        """Name a revision with a milestone that never moves.

        @param name: The milestone's name.
        @param ref: The revision; C{None} for the working copy's base.
        @param note: Note, or C{None}.
        """
        cdef bytes b_name = _enc(name), b_ref = _enc(ref), b_note = _enc(note)
        self._check(swmm_scn_tag(self._gpkg._h(), _ptr(b_name), _ptr(b_ref), _ptr(b_note)),
                    f"Tagging {name} failed")

    def refs(self) -> list:
        """Scenarios and milestones, by name.

        @return: One L{HistoryRef} per ref: C{name}, C{kind} (C{scenario} or
            C{milestone}), C{revision_id}, C{description}, C{created_at},
            C{updated_at}, and C{follows}: the scenario it follows
            (L{set_follow}), or C{None}.
        @rtype: list
        """
        cdef SWMM_ScnRefs refs = NULL
        cdef SWMM_ScnRef r
        self._check(swmm_scn_refs(self._gpkg._h(), &refs), "Listing refs failed")
        out = []
        try:
            for i in range(swmm_scn_refs_count(refs)):
                swmm_scn_refs_get(refs, i, &r)
                out.append(HistoryRef(name=_dec(r.name), kind=_dec(r.kind),
                                      revision_id=_dec(r.revision_id),
                                      description=_dec(r.description),
                                      created_at=_dec(r.created_at),
                                      updated_at=_dec(r.updated_at),
                                      follows=_dec(swmm_scn_refs_follows(refs, i))))
        finally:
            swmm_scn_refs_free(refs)
        return out

    def compare(self, from_ref=None, to_ref=None) -> list:
        """What changed between two refs.

        @param from_ref: The older side; C{None} for the working copy's base.
        @param to_ref: The newer side; C{None} for the working copy.
        @return: One L{HistoryChange} per change: C{object_kind}, C{object_id},
            C{change} (added, removed, modified, moved or renamed),
            C{table_name}, C{column_name}, C{old_value}, C{new_value},
            C{renamed_from}, C{extent} (C{(min_x, min_y, max_x, max_y)} or
            C{None}) and C{display_units}.
        @rtype: list
        """
        cdef bytes b_from = _enc(from_ref), b_to = _enc(to_ref)
        cdef SWMM_ScnChanges changes = NULL
        cdef SWMM_ScnChange c
        self._check(swmm_scn_compare(self._gpkg._h(), _ptr(b_from), _ptr(b_to), &changes),
                    "Compare failed")
        out = []
        try:
            for i in range(swmm_scn_changes_count(changes)):
                swmm_scn_changes_get(changes, i, &c)
                out.append(HistoryChange(
                    object_kind=_dec(c.object_kind), object_id=_dec(c.object_id),
                    change=_dec(c.change), table_name=_dec(c.table_name),
                    column_name=_dec(c.column_name),
                    old_value=_dec(c.old_value), new_value=_dec(c.new_value),
                    renamed_from=_dec(c.renamed_from),
                    extent=((c.min_x, c.min_y, c.max_x, c.max_y) if c.has_extent else None),
                    display_units=bool(c.display_units)))
        finally:
            swmm_scn_changes_free(changes)
        return out

    def log(self, ref=None) -> list:
        """A revision and its ancestors, newest first.

        @param ref: Where to start; C{None} for the working copy's base.
        @return: One L{Revision} per revision: C{revision_id}, C{snapshot_id},
            C{model_hash}, C{kind}, C{message}, C{author},
            C{agent_session}, C{app}, C{created_at}, C{rebased_from}, and
            the lists C{parents}, C{scenarios}, C{milestones} and C{runs}.
        @rtype: list
        """
        cdef bytes b_ref = _enc(ref)
        cdef SWMM_ScnLog log = NULL
        cdef SWMM_ScnRevision r
        self._check(swmm_scn_log(self._gpkg._h(), _ptr(b_ref), &log), "Log failed")
        out = []
        try:
            for i in range(swmm_scn_log_count(log)):
                swmm_scn_log_get(log, i, &r)
                out.append(Revision(
                    revision_id=_dec(r.revision_id), snapshot_id=_dec(r.snapshot_id),
                    model_hash=_dec(r.model_hash), kind=_dec(r.kind),
                    message=_dec(r.message), author=_dec(r.author),
                    agent_session=_dec(r.agent_session), app=_dec(r.app),
                    created_at=_dec(r.created_at), rebased_from=_dec(r.rebased_from),
                    parents=[_dec(swmm_scn_log_parent(log, i, k))
                             for k in range(r.parent_count)],
                    scenarios=[_dec(swmm_scn_log_scenario(log, i, k))
                               for k in range(r.scenario_count)],
                    milestones=[_dec(swmm_scn_log_milestone(log, i, k))
                                for k in range(r.milestone_count)],
                    runs=[_dec(swmm_scn_log_run(log, i, k)) for k in range(r.run_count)],
                    patch_author=_dec(swmm_scn_log_patch_author(log, i)),
                ))
        finally:
            swmm_scn_log_free(log)
        return out

    def run_revision(self, str simulation_id):
        """The revision a run used.

        @param simulation_id: The run.
        @return: Its revision ID, or C{None} for a run of a file without history.
        @rtype: str or None
        """
        cdef bytes b_id = _enc(simulation_id)
        cdef char buf[65]
        buf[0] = 0
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef const char* c_id = _ptr(b_id)
        cdef int rc
        with nogil:
            rc = swmm_scn_run_revision(g, c_id, buf, 65)
        self._check(rc, f"Run {simulation_id}")
        return buf.decode('utf-8') or None

    def journal_append(self, str session, str description, str author,
                       object_refs=None, agent_session=None, app=None):
        """Record one edit in the journal of uncommitted changes.

        @param session: Editing session (an undo stack).
        @param description: What the edit did, in words.
        @param author: Person responsible.
        @param object_refs: Objects touched, as a list of flat dicts such as
            C{{"kind": "node", "id": "J1"}}; C{"renamed_from"} pairs a rename.
            C{None} for none.
        @param agent_session: Script or AI agent acting for them, or C{None}.
        @param app: Application, or C{None}.
        """
        import json
        cdef bytes b_session = _enc(session), b_desc = _enc(description)
        cdef bytes b_refs = None if object_refs is None else json.dumps(object_refs).encode('utf-8')
        cdef bytes b_author = _enc(author), b_agent = _enc(agent_session), b_app = _enc(app)
        cdef SWMM_ScnActor who
        who.author = _ptr(b_author)
        who.agent_session = _ptr(b_agent)
        who.app = _ptr(b_app)
        self._check(swmm_scn_journal_append(self._gpkg._h(), _ptr(b_session), _ptr(b_desc),
                                            _ptr(b_refs), &who), "Journal append failed")

    def journal_undo(self, str session) -> int:
        """Flag the newest standing entry of a session as undone.

        @return: Its sequence number, or 0 when there is none.
        @rtype: int
        """
        cdef bytes b = _enc(session)
        return self._check(swmm_scn_journal_undo(self._gpkg._h(), _ptr(b)), "Journal undo failed")

    def journal_redo(self, str session) -> int:
        """Clear the undone flag of the oldest undone entry of a session.

        @return: Its sequence number, or 0 when there is none.
        @rtype: int
        """
        cdef bytes b = _enc(session)
        return self._check(swmm_scn_journal_redo(self._gpkg._h(), _ptr(b)), "Journal redo failed")

    def journal_draft(self) -> str:
        """A commit message drafted from the standing uncommitted entries.

        @return: Their descriptions joined with C{"; "}; C{""} when none.
        @rtype: str
        """
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef int n = self._check(swmm_scn_journal_draft(g, NULL, 0), "Journal draft failed")
        cdef bytearray buf = bytearray(n + 1)
        self._check(swmm_scn_journal_draft(g, <char*>buf, n + 1), "Journal draft failed")
        return bytes(buf[:n]).decode('utf-8')

    def journal(self, revision_id=None) -> list:
        """The journal entries of a revision, or the uncommitted ones.

        Each entry stays whole, where L{journal_draft} joins their descriptions.

        @param revision_id: Revision whose entries to list; C{None} for the
            entries no revision holds yet.
        @return: One L{JournalEntry} per entry, by time, session and position,
            undone ones included.
        @rtype: list
        """
        cdef bytes b_rev = _enc(revision_id)
        cdef SWMM_ScnJournal journal = NULL
        cdef SWMM_ScnJournalEntry e
        self._check(swmm_scn_journal(self._gpkg._h(), _ptr(b_rev), &journal), "Journal failed")
        out = []
        try:
            for i in range(swmm_scn_journal_count(journal)):
                swmm_scn_journal_get(journal, i, &e)
                out.append(JournalEntry(
                    session_id=_dec(e.session_id), seq=e.seq, at=_dec(e.at),
                    actor=_dec(e.actor), agent_session=_dec(e.agent_session),
                    description=_dec(e.description), object_refs=_dec(e.object_refs),
                    undone=bool(e.undone), revision_id=_dec(e.revision_id)))
        finally:
            swmm_scn_journal_free(journal)
        return out

    def patch_text(self, from_ref=None, to_ref=None, kinds=None, ids=None, title=None,
                   author=None, agent_session=None, app=None) -> str:
        """The patch from one state of the project to another, as text.

        @param from_ref: Older state; C{None} for the working copy's base.
        @param to_ref: Newer state; C{None} for the working copy.
        @param kinds: Object kinds to keep, such as C{["node", "link"]};
            C{None} for all.
        @param ids: Object IDs to keep, old or new for a rename; C{None} for
            all.
        @param title: C{None}: the newest revision's message.
        @param author: C{None}: the newest revision's author.
        @param agent_session: Script or AI agent acting for C{author}.
        @param app: Application name and version.
        @return: The text C{patch_create} writes.
        @rtype: str
        """
        return self._patch(None, from_ref, to_ref, kinds, ids, title, author, agent_session, app)

    def patch_create(self, str path, from_ref=None, to_ref=None, kinds=None, ids=None,
                     title=None, author=None, agent_session=None, app=None):
        """Write the patch from one state of the project to another.

        @param path: File to write; it is replaced.
        @param from_ref: Older state; C{None} for the working copy's base.
        @param to_ref: Newer state; C{None} for the working copy.
        @param kinds: Object kinds to keep; C{None} for all.
        @param ids: Object IDs to keep; C{None} for all.
        @param title: C{None}: the newest revision's message.
        @param author: C{None}: the newest revision's author.
        @param agent_session: Script or AI agent acting for C{author}.
        @param app: Application name and version.
        """
        self._patch(path, from_ref, to_ref, kinds, ids, title, author, agent_session, app)

    def _patch(self, path, from_ref, to_ref, kinds, ids, title, author, agent_session, app):
        cdef bytes b_path = _enc(path), b_from = _enc(from_ref), b_to = _enc(to_ref)
        cdef bytes b_kinds = _enc(",".join(kinds) if kinds else None)
        cdef bytes b_title = _enc(title), b_author = _enc(author)
        cdef bytes b_session = _enc(agent_session), b_app = _enc(app)
        cdef list b_ids = [_enc(i) for i in ids] if ids else []
        cdef SWMM_ScnActor who
        who.author = _ptr(b_author)
        who.agent_session = _ptr(b_session)
        who.app = _ptr(b_app)
        cdef SWMM_ScnPatchFilter f
        f.kinds = _ptr(b_kinds)
        f.id_count = len(b_ids)
        f.title = _ptr(b_title)
        f.who = &who if author is not None else NULL
        cdef const char** id_ptrs = <const char**>malloc(max(1, len(b_ids)) * sizeof(char*))
        if id_ptrs == NULL:
            raise MemoryError()
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef const char* c_from = _ptr(b_from)
        cdef const char* c_to = _ptr(b_to)
        cdef const char* c_path = _ptr(b_path)
        cdef int n, rc
        cdef bytearray buf
        try:
            for k in range(len(b_ids)):
                id_ptrs[k] = _ptr(b_ids[k])
            f.ids = id_ptrs if b_ids else NULL
            if path is not None:
                with nogil:
                    rc = swmm_scn_patch_create(g, c_from, c_to, &f, c_path)
                self._check(rc, f"Writing patch {path} failed")
                return None
            buf = bytearray(64 * 1024)
            n = self._check(swmm_scn_patch_text(g, _ptr(b_from), _ptr(b_to), &f, <char*>buf,
                                                len(buf)), "Patch failed")
            if n >= len(buf):
                buf = bytearray(n + 1)
                n = self._check(swmm_scn_patch_text(g, _ptr(b_from), _ptr(b_to), &f, <char*>buf,
                                                    n + 1), "Patch failed")
            return bytes(buf[:n]).decode('utf-8')
        finally:
            free(id_ptrs)

    def export_inp(self, str path, ref=None):
        """Write a revision's model, or the working copy, as an .inp file.

        The file is the one opening the project at that revision and saving it
        as an .inp writes, without switching: the working copy, the head and
        the history are not touched. The model is read from the file on disk.

        @param path: The .inp file to write; it is replaced.
        @param ref: Revision, scenario, milestone or run; C{None} for the
            working copy.
        @raise HistoryError: Reason C{not_found} or C{ambiguous} for a
            reference that names no one revision (nothing is written);
            C{invalid} when the model cannot be read or written.
        """
        cdef bytes b_path = _enc(path), b_ref = _enc(ref)
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef const char* c_ref = _ptr(b_ref)
        cdef const char* c_path = _ptr(b_path)
        cdef int rc
        with nogil:
            rc = swmm_scn_export_inp(g, c_ref, c_path)
        self._check(rc, f"Exporting {path} failed")

    def export_prov(self, str path, simulation_id=None):
        """Write a W3C PROV-JSON document: a run's, or the head revision's lineage.

        A run's document has the shape of hydrocouple.platform's
        C{Provenance.to_prov()}; it is associated with the person who started
        the run, or with the author of the revision it used when the run names
        no one. The head revision's document is the one kept
        in C{gpkg_metadata}.

        @param path: File to write; it is replaced.
        @param simulation_id: The run; C{None} for the head revision.
        @raise HistoryError: Reason C{not_found} for no such run, a run that
            names no revision (call L{adopt} first) or no revision yet.
        """
        cdef bytes b_path = _enc(path), b_run = _enc(simulation_id)
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef const char* c_run = _ptr(b_run)
        cdef const char* c_path = _ptr(b_path)
        cdef int rc
        with nogil:
            rc = swmm_scn_export_prov(g, c_run, c_path)
        self._check(rc, f"Writing provenance {path} failed")

    def export_project_check(self):
        """What L{export_project} would write, writing nothing.

        @return: An L{ExportReport}: the counts of C{scenarios}, C{milestones},
            C{revisions}, C{runs} and C{newest_runs} (the runs C{runs="newest"}
            keeps); the estimated sizes C{model_bytes} (always written),
            C{history_bytes}, C{run_bytes} and C{newest_run_bytes}; and
            C{files}, one L{ExportFile} per input file the working copy names.
            A file that is not C{stored} did not exist when the model was
            saved, so no export carries it.
        @rtype: ExportReport
        """
        cdef SWMM_ScnExportReport report = NULL
        cdef SWMM_ScnExportSummary s
        cdef SWMM_ScnExportFile f
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef int rc
        with nogil:
            rc = swmm_scn_export_project_check(g, &report)
        self._check(rc, "Checking the export failed")
        try:
            swmm_scn_export_project_summary(report, &s)
            files = []
            for i in range(swmm_scn_export_project_file_count(report)):
                swmm_scn_export_project_file_get(report, i, &f)
                files.append(ExportFile(name=_dec(f.name), stored=bool(f.stored), bytes=f.bytes))
            return ExportReport(scenarios=s.scenarios, milestones=s.milestones,
                                revisions=s.revisions, runs=s.runs, newest_runs=s.newest_runs,
                                model_bytes=s.model_bytes, history_bytes=s.history_bytes,
                                run_bytes=s.run_bytes, newest_run_bytes=s.newest_run_bytes,
                                result_file_bytes=s.result_file_bytes,
                                newest_result_file_bytes=s.newest_result_file_bytes,
                                files=files)
        finally:
            swmm_scn_export_project_free(report)

    def export_project(self, str path, bint history=True, runs="all", bint result_files=True):
        """Write a copy of the project to one self-contained GeoPackage.

        The copy holds the working copy as last saved, with the input files the
        project stores, and the history and runs unless they are left out. The
        project is only read.

        @param path: The GeoPackage to write; it is replaced once the copy is
            whole.
        @param history: C{False} for the working copy alone, without any run.
        @param runs: C{"all"}, C{"newest"} (the newest run of each scenario and
            milestone) or C{"none"}.
        @param result_files: C{False} leaves out the HDF5 files of the runs, which
            are then listed without results.
        @raise HistoryError: Reason C{invalid} when C{path} is the project
            itself, its folder does not exist or the disk has no room.
        """
        cdef dict kept = {"all": 0, "newest": 1, "none": 2}
        if runs not in kept:
            raise ValueError("runs must be 'all', 'newest' or 'none'")
        cdef SWMM_ScnExportOptions o
        o.without_history = 0 if history else 1
        o.runs = kept[runs]
        o.without_result_files = 0 if result_files else 1
        cdef bytes b_path = _enc(path)
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef const char* c_path = _ptr(b_path)
        cdef int rc
        with nogil:
            rc = swmm_scn_export_project(g, c_path, &o)
        self._check(rc, f"Exporting the project to {path} failed")

    def check_patch(self, str path, mode="strict", reverse=False, id_map=None,
                    resolutions=None, match_tolerance=0.0, write_map=None) -> object:
        """Classify every change of a patch against the working copy; write nothing.

        @param path: The patch file.
        @param mode: C{"strict"}, C{"interactive"}, C{"three_way"} or C{"force"}.
        @param reverse: Check taking the patch's changes back out.
        @param id_map: CSV file of source ID and target ID, or C{None}.
        @param resolutions: Interactive answers, checked against the report:
            a dict from change index to C{"keep"}, C{"take"} or
            C{("value", text)}.
        @param match_tolerance: As L{apply_patch}.
        @param write_map: As L{apply_patch}.
        @return: The report; see L{apply_patch}.
        @rtype: dict
        @raise HistoryError: Reason C{invalid} for a file that is not a patch,
            a patch-id that does not match its body or an unknown schema, in
            C{"three_way"} mode for a patch whose from revision the project's
            history does not hold, for a C{match_tolerance} below 0 or not a
            number, for matching when the patch's CRS is not the project's,
            and for a C{write_map} file that cannot be written.
        """
        return _apply_call(self, None, path, None, mode, reverse, id_map, False, None, None,
                           None, None, resolutions, True, match_tolerance, write_map)

    def apply_patch(self, str path, mode="strict", reverse=False, id_map=None, commit=False,
                    message=None, author=None, agent_session=None, app=None,
                    resolutions=None, match_tolerance=0.0, write_map=None) -> object:
        """Apply a patch to the working copy.

        Writes the changes in one transaction, loads the result through the
        engine and keeps the working copy as it was when it does not load.
        With C{commit}, the result becomes a revision of kind C{patch}.

        @param path: The patch file.
        @param mode: C{"strict"} (a conflict stops the apply), C{"interactive"}
            (every conflict has an answer in C{resolutions}), C{"three_way"}
            (as interactive, against the patch's from revision, which the
            project's history must hold: rules and text sections merge line
            by line, and an object the project removed and the patch changes
            is one conflict) or C{"force"} (every conflict takes the patch's
            value).
        @param reverse: Take the patch's changes back out.
        @param id_map: CSV file of source ID and target ID, or C{None}.
        @param commit: Commit a revision of kind C{patch}; needs C{author}.
        @param message: Its message; C{None} for "Apply patch: <title>".
        @param author: Who applies it; also names the apply's journal entry.
        @param agent_session: Script or AI agent acting for the author.
        @param app: Application, such as "my-tool 1.0".
        @param resolutions: A dict from change index (from L{check_patch}) to
            C{"keep"}, C{"take"} or C{("value", text)}.
        @param match_tolerance: Find the nodes and links that neither their ID
            nor C{id_map} finds by location, within this distance in the
            project's CRS units: a node by the one free node that near, a link
            by the one link joining its end nodes. Two candidates, or a node
            added that near a node, are a conflict; an ID match farther than
            this from the patch's location is a warning. 0 does not match.
        @param write_map: Write the ID map, with every match made by
            location, to this CSV file (C{kind,source,target} lines), to
            review and pass as C{id_map}; C{None} for none.
        @return: C{patch_id}, C{title}, the counts C{clean}, C{already},
            C{conflicts}, C{skipped}, C{resolved}, C{overwritten} and
            C{written}; C{applied}; C{refused} (C{"conflict"}, C{"model"} or
            C{None}); C{applied_in} and C{revision_id}; the lists
            C{warnings}, C{model_errors} and C{model_warnings}; and
            C{changes}, one dict per change (C{block}, C{object_kind},
            C{object_id}, C{target_id}, C{change}, C{table_name},
            C{column_name}, C{key}, C{expected}, C{target}, C{patch},
            C{status}, C{reason}, C{action}, C{written}, C{extent},
            C{matched_by} (C{"id"}, C{"map"}, C{"location"}, or C{None} for an
            object the project lacks), C{match_distance} (from the patch's
            location, when matching measured it; else C{None}) and
            C{candidates} (an ambiguous match's L{MatchCandidate}s, nearest
            first: the C{kind,source,target} ID map entries that pick them)).
        @rtype: dict
        @raise HistoryError: As L{check_patch}; reason C{dirty} when asked to
            commit a working copy with uncommitted changes. A refused apply
            is not raised: it returns the report with C{refused} set.
        """
        return _apply_call(self, None, path, None, mode, reverse, id_map, commit, message,
                           author, agent_session, app, resolutions, False, match_tolerance,
                           write_map)

    def patch_create_series(self, str folder, str from_ref, to_ref=None, kinds=None,
                            ids=None) -> object:
        """Write one patch per revision of a first-parent line into a folder.

        The revisions after C{from_ref} up to C{to_ref}, following first
        parents, are each compared with the one before them (a merge revision
        with its first parent). Each file is an ordinary patch named
        C{NNNN-<slug>.swmmpatch} from 0001, with its revision's message as its
        title and its author, so an older engine applies the files one at a
        time. A revision with no change once the filter is applied is skipped
        and listed; the next patch starts from the last one written.

        @param folder: Created when missing; it must hold no .swmmpatch file.
        @param from_ref: The revision the series starts after.
        @param to_ref: The last revision; C{None} for the working copy's base.
        @param kinds: Object kinds to keep; C{None} for all.
        @param ids: Object IDs to keep; C{None} for all.
        @return: One entry per revision, C{"written"} or C{"skipped"}.
        @rtype: SeriesReport
        @raise HistoryError: Reason C{not_found} or C{ambiguous} for a
            reference; C{invalid} for a C{from_ref} not on C{to_ref}'s
            first-parent line, an empty range or a folder that holds patches.
        """
        cdef bytes b_folder = _enc(folder), b_from = _enc(from_ref), b_to = _enc(to_ref)
        cdef bytes b_kinds = _enc(",".join(kinds) if kinds else None)
        cdef list b_ids = [_enc(i) for i in ids] if ids else []
        cdef SWMM_ScnPatchFilter f
        f.kinds = _ptr(b_kinds)
        f.id_count = len(b_ids)
        f.title = NULL
        f.who = NULL
        cdef const char** id_ptrs = <const char**>malloc(max(1, len(b_ids)) * sizeof(char*))
        if id_ptrs == NULL:
            raise MemoryError()
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef const char* c_from = _ptr(b_from)
        cdef const char* c_to = _ptr(b_to)
        cdef const char* c_folder = _ptr(b_folder)
        cdef SWMM_ScnSeriesReport report = NULL
        cdef int rc
        try:
            for k in range(len(b_ids)):
                id_ptrs[k] = _ptr(b_ids[k])
            f.ids = id_ptrs if b_ids else NULL
            with nogil:
                rc = swmm_scn_patch_create_series(g, c_from, c_to, &f, c_folder, &report)
            self._check(rc, f"Writing a patch series to {folder} failed")
            return _series_report(report)
        finally:
            free(id_ptrs)
            swmm_scn_series_free(report)

    def check_patch_series(self, paths, mode="strict", reverse=False, id_map=None,
                           resolutions=None, match_tolerance=0.0) -> object:
        """Check a patch series against the working copy; write nothing.

        The series is put in order by its chain (patch k starts where patch
        k-1 ends), whatever the file names say; a gap, a fork or the same
        patch twice is refused. Each patch is checked against the result of
        the ones before it. The check stops at the first patch with a
        conflict left without an answer; the patches after it are
        C{"not checked"}. A patch the history records as applied on the
        working copy's line is C{"already"} and not checked again.

        @param paths: A folder of .swmmpatch files, one file, or a list of
            them.
        @param mode: As L{apply_patch}.
        @param reverse: Check the series last to first, each patch reversed.
        @param id_map: CSV file of source ID and target ID, or C{None}.
        @param resolutions: A dict from change index to an answer, as
            L{apply_patch}; the series' changes are numbered as one list, in
            the order the patches apply.
        @param match_tolerance: As L{apply_patch}; a series writes no ID map.
        @return: Each patch's status and report; C{refused} and
            C{stopped_at} name the patch that stops the series.
        @rtype: SeriesReport
        @raise HistoryError: Reason C{invalid} for a series that does not
            chain or a file that is not a patch.
        """
        return _series_call(self, paths, mode, reverse, id_map, None, None, None, resolutions,
                            True, match_tolerance)

    def apply_patch_series(self, paths, mode="strict", reverse=False, id_map=None, author=None,
                           agent_session=None, app=None, resolutions=None,
                           match_tolerance=0.0) -> object:
        """Apply a patch series as one revision of kind C{patch} per patch, all or nothing.

        Every patch is checked as L{check_patch_series} checks it, and its
        result loaded through the engine, before anything is written. Then
        each patch that changes the model becomes a revision whose message is
        the patch's title and whose author is C{author}; the patch's own
        author is kept with it. The current scenario moves to the last
        revision. A patch already in the model, or applied before on this
        line, writes no revision, so a series applied twice writes nothing
        the second time.

        @param paths: As L{check_patch_series}.
        @param mode: As L{apply_patch}.
        @param reverse: Take the series back out, last patch first.
        @param id_map: CSV file of source ID and target ID, or C{None}.
        @param author: Who applies it; required.
        @param agent_session: Script or AI agent acting for the author.
        @param app: Application, such as "my-tool 1.0".
        @param resolutions: As L{check_patch_series}.
        @param match_tolerance: As L{apply_patch}.
        @return: Each patch's status, report and revision. A refused series
            is not raised: nothing is written and C{refused} is set.
        @rtype: SeriesReport
        @raise HistoryError: As L{check_patch_series}; reason C{invalid}
            without an author, C{dirty} for uncommitted changes.
        """
        return _series_call(self, paths, mode, reverse, id_map, author, agent_session, app,
                            resolutions, False, match_tolerance)

    def merge(self, theirs=None) -> object:
        """Combine another revision into the working copy (a three-way merge), or report
        the merge in progress.

        A change only one side made since the common ancestor is taken, the
        same change once; rules and text sections merge line by line. A value
        changed both ways, an object deleted on one side and changed on the
        other, an object added on both sides under one ID, a list changed
        both ways and lines changed both ways are conflicts, which
        L{resolve} answers. The merge is kept in the file. Once no conflict
        is open, the combined model is written to the working copy and
        L{commit} makes a revision of kind C{merge} whose parents are the
        base and theirs. To give a merge up, switch to the current scenario
        with C{on_dirty="discard"}.

        @param theirs: The revision to combine; C{None} to report the merge
            in progress.
        @return: C{None} when there is nothing to combine (theirs is the
            working copy's base or one of its ancestors). Else the merge:
            C{ours}, C{theirs} and C{ancestor} (revision IDs); C{started_at};
            C{actor}; C{open}, the conflicts without an answer; C{written},
            true when the combined model is in the working copy; C{refused}
            (C{"conflict"} while a conflict is open, C{"model"} when the
            combined model does not load, else C{None}); C{conflicts}, one
            per conflict (C{seq}, C{object_kind}, C{object_id},
            C{table_name}, C{column_name}, C{key}, C{ancestor}, C{ours},
            C{theirs}, C{reason}, C{choice} (C{None}, C{"ours"},
            C{"theirs"} or C{"value"}), C{value}, C{can_take},
            C{can_value}); and C{report}, theirs' changes checked or written
            as L{apply_patch} reports them, whose C{warnings} also name edits
            made one link apart.
        @rtype: MergeResult
        @raise HistoryError: Reason C{dirty} when the working copy has
            uncommitted changes; C{invalid} when theirs shares no history
            with it or changes the 2D mesh, or another merge is in progress;
            C{not_found} with no C{theirs} and no merge in progress.
        """
        return self._merge(theirs, False)

    def merge_check(self, theirs=None) -> object:
        """Report what L{merge} would do now, writing nothing.

        With no merge in progress, a merge of C{theirs} is checked as
        L{merge} would start it, with the same refusals; its conflicts are
        all open and carry the C{seq} a merge started now would give them,
        so answers can be prepared first. With a merge in progress, it is
        checked again with its answers. A combined model that does not load
        is found only by L{merge}.

        @param theirs: As L{merge}.
        @return: As L{merge}, nothing stored; C{refused} is C{"conflict"}
            while a conflict has no answer.
        @rtype: MergeResult
        @raise HistoryError: As L{merge}; reason C{not_found} also for a file
            without the history tables, which a check does not create.
        """
        return self._merge(theirs, True)

    def _merge(self, theirs, bint check):
        cdef bytes b_ref = _enc(theirs)
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef const char* c_ref = _ptr(b_ref)
        cdef SWMM_ScnMerge m = NULL
        cdef int rc
        if check:
            with nogil:
                rc = swmm_scn_merge_check(g, c_ref, &m)
        else:
            with nogil:
                rc = swmm_scn_merge(g, c_ref, &m)
        try:
            if rc < 0 and rc not in (-9, -10):
                self._check(rc, f"Combining {theirs} failed" if theirs is not None
                            else "Reading the merge failed")
            if rc == 1:
                return None
            return _merge_result(m, rc)
        finally:
            swmm_scn_merge_free(m)

    def resolve(self, int conflict, choice) -> object:
        """Answer one conflict of the merge in progress.

        @param conflict: The conflict's C{seq}, from L{merge}.
        @param choice: C{"ours"} keeps the working copy's value; C{"theirs"}
            takes theirs (for an object deleted here, theirs' whole object);
            C{("value", text)} gives the value (for an object added on both
            sides, a new ID for theirs').
        @return: The merge after the answer, as L{merge} reports it; the
            last answer writes the combined model.
        @rtype: MergeResult
        @raise HistoryError: Reason C{invalid} for an unknown conflict, an
            answer the conflict cannot take or a merge already written;
            C{not_found} with no merge in progress; C{dirty} when the working
            copy changed during the merge.
        """
        cdef bytes b_value = None
        cdef int code
        if isinstance(choice, tuple) and len(choice) == 2 and choice[0] == "value":
            b_value = _enc(str(choice[1]))
            code = 2
        elif choice in _MERGE_CHOICES:
            code = _MERGE_CHOICES[choice]
        else:
            raise ValueError(f"answer to conflict {conflict} must be 'ours', 'theirs' or "
                             f"('value', text), not {choice!r}")
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef const char* c_value = _ptr(b_value)
        cdef int rc
        with nogil:
            rc = swmm_scn_resolve(g, conflict, code, c_value)
        if rc < 0 and rc not in (-9, -10):
            self._check(rc, f"Answering conflict {conflict} failed")
        return self.merge()

    def update_from(self, source="Baseline", targets=None, *, method="rebase", revisions=None,
                    include_children=False, dry_run=False, message=None, author=None,
                    agent_session=None, app=None, resolutions=None) -> UpdateResult:
        """Carry a source's revisions into the scenarios built on it.

        Each scenario gets one new revision holding the source's changes and
        its own: under C{"rebase"} its own changes are applied again on the
        source's head (a revision of kind C{rebase} that names the head it
        replaces); under C{"merge"} the source's changes are combined into
        it (kind C{merge}, parents the scenario's head and the source's).
        For the same answers both give one model. A scenario built on
        another one of the update is updated after it, onto its new head.
        A scenario with a conflict left, a model that does not load, or (the
        open one) uncommitted changes is left as it is; the others are
        updated, together one batch that L{update_undo} takes back.

        @param source: The scenario or revision to update from.
        @param targets: A scenario name, a list of them, or C{None} for every
            scenario built on the source.
        @param method: C{"rebase"} or C{"merge"}.
        @param revisions: Only these revisions of the source (refs), as one
            revision of kind C{patch} per scenario; C{None} for all a
            scenario lacks.
        @param include_children: Also update the scenarios built on an
            updated one.
        @param dry_run: Report the outcomes and write nothing.
        @param message: Message of every new revision; C{None} for one of
            each.
        @param author: Person responsible; C{None} for the engine.
        @param agent_session: Script or AI agent acting for them, or C{None}.
        @param app: Application name and version, or C{None}.
        @param resolutions: Answers to conflicts, by C{(scenario, change)}
            where change is the index in that scenario's C{changes} from a
            dry run with the same method and revisions: C{"scenario"} keeps
            the scenario's value, C{"source"} takes the source's,
            C{("value", text)} gives one.
        @return: C{batch} (C{"update:<n>"}, or C{None} when nothing moved
            or in a dry run) and C{scenarios}, parents first: C{name},
            C{built_on} (the scenario it is updated onto when that one is in
            the update, else the source's revision it is built on),
            C{outcome} (C{"up_to_date"}, C{"clean"}, C{"conflict"} or
            C{"commit_first"}), C{revision_id} (its new head, or C{None}),
            C{reason}, and C{changes}: under C{"rebase"} the scenario's own,
            else the source's, each with C{ancestor}, C{source} and
            C{scenario} values, C{status}, C{reason}, C{choice} (C{None},
            C{"scenario"}, C{"source"} or C{"value"}), C{value},
            C{can_keep}, C{can_take} and C{can_value}.
        @rtype: UpdateResult
        @raise HistoryError: Reason C{not_found} for an unknown source or
            scenario; C{invalid} for a target that is no scenario or is the
            source, a revision the source does not hold, or an answer to a
            change that is no conflict (nothing is written then).
        """
        if method not in _UPDATE_METHODS:
            raise ValueError(f"method must be 'rebase' or 'merge', not {method!r}")
        if isinstance(targets, str):
            targets = [targets]
        cdef list b_targets = [_enc(t) for t in targets] if targets else []
        cdef list b_revisions = [_enc(r) for r in revisions] if revisions else []
        answers = list((resolutions or {}).items())
        cdef list b_answers = []
        cdef bytes b_source = _enc(source), b_message = _enc(message)
        cdef bytes b_author = _enc(author), b_session = _enc(agent_session), b_app = _enc(app)
        cdef SWMM_ScnActor who
        who.author = _ptr(b_author)
        who.agent_session = _ptr(b_session)
        who.app = _ptr(b_app)
        cdef SWMM_ScnUpdateOptions o
        o.method = _UPDATE_METHODS[method]
        o.revision_count = len(b_revisions)
        o.include_children = 1 if include_children else 0
        o.dry_run = 1 if dry_run else 0
        o.actor = &who if author is not None else NULL
        o.batch_message = _ptr(b_message)
        o.resolution_count = len(answers)
        cdef const char** c_targets = <const char**>malloc(
            max(1, len(b_targets)) * sizeof(char*))
        cdef const char** c_revisions = <const char**>malloc(
            max(1, len(b_revisions)) * sizeof(char*))
        cdef SWMM_ScnUpdateResolution* c_answers = <SWMM_ScnUpdateResolution*>malloc(
            max(1, len(answers)) * sizeof(SWMM_ScnUpdateResolution))
        cdef SWMM_ScnUpdateReport report = NULL
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef const char* c_source = _ptr(b_source)
        cdef int n_targets = len(b_targets)
        cdef int rc
        try:
            if c_targets == NULL or c_revisions == NULL or c_answers == NULL:
                raise MemoryError()
            for k in range(len(b_targets)):
                c_targets[k] = _ptr(b_targets[k])
            for k in range(len(b_revisions)):
                c_revisions[k] = _ptr(b_revisions[k])
            for k, (where, choice) in enumerate(answers):
                scenario, change = where
                b_answers.append(_enc(str(scenario)))
                c_answers[k].scenario = _ptr(b_answers[-1])
                c_answers[k].change = int(change)
                c_answers[k].value = NULL
                if isinstance(choice, tuple) and len(choice) == 2 and choice[0] == "value":
                    b_answers.append(_enc(str(choice[1])))
                    c_answers[k].choice = 2
                    c_answers[k].value = _ptr(b_answers[-1])
                elif choice in _UPDATE_CHOICES:
                    c_answers[k].choice = _UPDATE_CHOICES[choice]
                else:
                    raise ValueError(f"answer to change {change} of {scenario} must be "
                                     f"'scenario', 'source' or ('value', text), not {choice!r}")
            o.revisions = c_revisions if b_revisions else NULL
            o.resolutions = c_answers if answers else NULL
            with nogil:
                rc = swmm_scn_update_from(g, c_source, c_targets if n_targets else NULL,
                                          n_targets, &o, &report)
            if rc < 0 and rc != -9:
                self._check(rc, f"Updating from {source} failed")
            return _update_result(report)
        finally:
            free(c_targets)
            free(c_revisions)
            free(c_answers)
            swmm_scn_update_free(report)

    def update_undo(self, batch=None):
        """Put every scenario of an update back where the update found it.

        The update's revisions stay in the history; the pointers move back
        (a batch C{undo:<n>}, or C{undo:follow:<n>} for a follow), and the
        open scenario's working copy with them.

        @param batch: The update's batch (C{"update:<n>"}) or a follow's
            (C{"follow:<n>"}); C{None} for the newest of either not undone.
        @raise HistoryError: Reason C{not_found} when there is no such
            update, or none left to undo; C{invalid} for a batch that is no
            update, one undone already, or one with a scenario that moved
            since; C{dirty} when the open scenario is one of them and has
            uncommitted changes.
        """
        cdef bytes b_batch = _enc(batch)
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef const char* c_batch = _ptr(b_batch)
        cdef int rc
        with nogil:
            rc = swmm_scn_update_undo(g, c_batch)
        self._check(rc, f"Undoing {batch or 'the last update'} failed")

    def set_follow(self, str scenario, source=None):
        """Make a scenario follow another (Follow Baseline), or follow none.

        While it follows, each new head of the source (a commit, revert,
        patch apply or update) rebases it onto that head in the same call,
        as L{update_from} does: a clean follower moves, one with a conflict
        or (open) uncommitted changes stays, and a follower that moved takes
        its own followers along. The moves of one call are one batch,
        C{"follow:<n>"}, which L{update_undo} takes back; L{follow_report}
        says what the follow did. Setting it moves nothing.

        @param scenario: The scenario that follows.
        @param source: The scenario it follows, usually C{"Baseline"}; C{None}
            for none.
        @raise HistoryError: Reason C{not_found} for a name that is no
            scenario; C{invalid} for a milestone, the scenario itself, or a
            source that follows the scenario already.
        """
        cdef bytes b_scenario = _enc(scenario), b_source = _enc(source)
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef const char* c_scenario = _ptr(b_scenario)
        cdef const char* c_source = _ptr(b_source)
        cdef int rc
        with nogil:
            rc = swmm_scn_set_follow(g, c_scenario, c_source)
        self._check(rc, f"Making {scenario} follow {source} failed" if source
                    else f"Stopping {scenario} from following failed")

    def follow_report(self) -> UpdateResult:
        """What the follow of this project's last commit, revert, patch
        apply or update did.

        @return: As L{update_from}: C{batch} (C{"follow:<n>"}, or C{None}
            when no follower moved) and C{scenarios}, the followers in the
            order they were updated; empty when that call started no follow.
        @rtype: UpdateResult
        """
        cdef SWMM_ScnUpdateReport report = NULL
        self._check(swmm_scn_follow_report(self._gpkg._h(), &report),
                    "Reading the follow failed")
        try:
            return _update_result(report)
        finally:
            swmm_scn_update_free(report)

    def dirty(self) -> list:
        """The working copy's objects that differ from its base.

        On a project with history, triggers record each working-copy row that
        changes, whoever writes it: SWMMVis, QGIS or a script. The objects they
        name are hashed and compared with the base, so the list holds the
        objects L{compare} reports for the working copy, and an object changed
        and changed back is not in it. When the record cannot be trusted (a
        head moved by an older engine, a model table whose columns changed),
        the whole working copy is hashed.

        @return: One L{DirtyObject} per object, by kind and ID: C{object_kind},
            C{object_id}, C{change} (C{added}, C{removed}, C{renamed},
            C{modified}, or C{moved} when only the geometry changed),
            C{renamed_from}, C{tables} (the tables the record saw change; empty
            when the whole model was hashed) and C{first_at} (UTC, or C{None}).
        @rtype: list
        """
        cdef SWMM_ScnDirtyList dirty = NULL
        cdef SWMM_ScnDirtyObject o
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef int rc
        with nogil:
            rc = swmm_scn_dirty(g, &dirty)
        self._check(rc, "Listing the working copy's changes failed")
        out = []
        try:
            for i in range(swmm_scn_dirty_count(dirty)):
                swmm_scn_dirty_get(dirty, i, &o)
                tables = _dec(o.tables)
                out.append(DirtyObject(object_kind=_dec(o.object_kind),
                                       object_id=_dec(o.object_id), change=_dec(o.change),
                                       renamed_from=_dec(o.renamed_from),
                                       tables=tables.split(",") if tables else [],
                                       first_at=_dec(o.first_at)))
        finally:
            swmm_scn_dirty_free(dirty)
        return out

    def prune_check(self, runs_older_than_days=None, bint keep_latest_run=False):
        """What :meth:`prune` would free, writing nothing.

        @param runs_older_than_days: Delete runs at least this many days old (0: any age);
            C{None} deletes none. Never a run whose revision is a scenario head or a milestone,
            nor one a kept run started from.
        @param keep_latest_run: Keep the newest run of each revision.
        @return: A L{PruneReport}; its C{runs} lists every run whose revision is not a head or
            a milestone, C{removed} marking the ones that would go. Its C{kept} counts the
            revisions that keep their model, each once under its first reason: C{heads},
            C{milestones}, C{runs}, C{patches}, C{update}, C{attachments}, C{merge}, C{forks},
            C{shared} (the same model as a kept one) and C{pruned} (freed by an earlier prune).
            Byte counts of models and runs are estimates.
        @rtype: PruneReport
        """
        return self._prune(False, runs_older_than_days, keep_latest_run, False, False)

    def prune(self, runs_older_than_days=None, bint keep_latest_run=False, bint compact=False,
              bint keep_models=False):
        """Free the stored models nothing needs, delete runs when asked, and compact when asked.

        A model is freed when no protected revision and no kept run uses it. A revision is
        protected when it is a scenario head or a milestone, the working copy's base, a revision
        of a merge in progress, named by an applied patch, moved from or to by the latest update,
        carrying an attachment, or the fork point of two scenario heads or milestones. A freed
        revision keeps its row, message and place in the log; switching to it, exporting it and
        comparing it with anything but its parent raise L{HistoryError} C{pruned}.

        @param runs_older_than_days: As for L{prune_check}.
        @param keep_latest_run: As for L{prune_check}.
        @param compact: VACUUM afterwards; it needs free disk space about the size of the file
            and raises L{HistoryError} C{invalid} when there is less (the prune is kept).
        @param keep_models: Free no stored model: only delete runs or compact.
        @return: What was freed.
        @rtype: PruneReport
        """
        return self._prune(True, runs_older_than_days, keep_latest_run, compact, keep_models)

    def _prune(self, bint write, runs_older_than_days, bint keep_latest_run, bint compact,
               bint keep_models):
        cdef SWMM_ScnPruneOptions o
        o.runs_older_than_days = -1.0 if runs_older_than_days is None else float(runs_older_than_days)
        if runs_older_than_days is not None and o.runs_older_than_days < 0:
            raise ValueError("runs_older_than_days must be 0 or more, or None")
        o.keep_latest_run = 1 if keep_latest_run else 0
        o.compact = 1 if compact else 0
        o.keep_models = 1 if keep_models else 0
        cdef SWMM_ScnPruneReport report = NULL
        cdef SWMM_ScnPruneSummary s
        cdef SWMM_ScnPrunedRevision v
        cdef SWMM_ScnPruneRun r
        cdef SWMM_ScnPruneKept k
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef int rc
        with nogil:
            if write:
                rc = swmm_scn_prune(g, &o, &report)
            else:
                rc = swmm_scn_prune_check(g, &o, &report)
        self._check(rc, "Pruning failed" if write else "Checking the prune failed")
        try:
            swmm_scn_prune_summary(report, &s)
            swmm_scn_prune_kept(report, &k)
            revisions = []
            for i in range(swmm_scn_prune_revision_count(report)):
                swmm_scn_prune_revision_get(report, i, &v)
                revisions.append(PrunedRevision(revision_id=_dec(v.revision_id),
                                                kind=_dec(v.kind), message=_dec(v.message),
                                                created_at=_dec(v.created_at)))
            runs = []
            for i in range(swmm_scn_prune_run_count(report)):
                swmm_scn_prune_run_get(report, i, &r)
                runs.append(PruneRun(run_id=_dec(r.run_id), revision_id=_dec(r.revision_id),
                                     created_at=_dec(r.created_at), removed=bool(r.removed),
                                     bytes=r.bytes))
            return PruneReport(snapshots=s.snapshots, revisions=revisions,
                               model_rows=s.model_rows, runs=runs, file_bytes=s.file_bytes,
                               free_bytes=s.free_bytes,
                               compacted_bytes=None if s.compacted_bytes < 0 else s.compacted_bytes,
                               model_bytes=s.model_bytes,
                               kept=dict(heads=k.heads, milestones=k.milestones, runs=k.runs,
                                         patches=k.patches, update=k.update,
                                         attachments=k.attachments, merge=k.merge, forks=k.forks,
                                         shared=k.shared, pruned=k.pruned))
        finally:
            swmm_scn_prune_free(report)

    def attach(self, str kind, str content, str author, ref=None, agent_session=None,
               app=None):
        """Keep content with a revision under a kind, such as SWMMVis's map view.

        It replaces what the revision had under that kind. The content is not
        part of the model: the revision's ID and model hash do not change.

        @param kind: What the content is, for example C{"view"}.
        @param content: The content, text such as JSON.
        @param author: Person responsible.
        @param ref: The revision; C{None} for the working copy's base.
        @param agent_session: Script or AI agent acting for them, or C{None}.
        @param app: Application name and version, or C{None}.
        @raise HistoryError: Reason C{invalid} for an empty kind or author;
            C{not_found} or C{ambiguous} for a ref that names no one revision.
        """
        cdef bytes b_ref = _enc(ref), b_kind = _enc(kind), b_content = _enc(content)
        cdef bytes b_author = _enc(author), b_session = _enc(agent_session), b_app = _enc(app)
        cdef SWMM_ScnActor who
        who.author = _ptr(b_author)
        who.agent_session = _ptr(b_session)
        who.app = _ptr(b_app)
        cdef SWMM_Gpkg g = self._gpkg._h()
        cdef const char* c_ref = _ptr(b_ref)
        cdef const char* c_kind = _ptr(b_kind)
        cdef const char* c_content = _ptr(b_content)
        cdef int rc
        with nogil:
            rc = swmm_scn_attach(g, c_ref, c_kind, c_content, &who)
        self._check(rc, f"Attaching {kind} failed")

    def attachments(self, ref=None, kind=None) -> list:
        """A revision's attachments, by kind.

        @param ref: The revision; C{None} for the working copy's base.
        @param kind: Only this kind; C{None} for every kind.
        @return: One L{Attachment} per kind: C{revision_id}, C{kind},
            C{content}, C{created_at}, C{actor}; empty when there is none.
        @rtype: list
        @raise HistoryError: Reason C{not_found} or C{ambiguous} for a ref that
            names no one revision.
        """
        cdef bytes b_ref = _enc(ref), b_kind = _enc(kind)
        cdef SWMM_ScnAttachments list_ = NULL
        cdef SWMM_ScnAttachment a
        self._check(swmm_scn_attachments(self._gpkg._h(), _ptr(b_ref), _ptr(b_kind), &list_),
                    "Listing attachments failed")
        out = []
        try:
            for i in range(swmm_scn_attachments_count(list_)):
                swmm_scn_attachments_get(list_, i, &a)
                out.append(Attachment(revision_id=_dec(a.revision_id), kind=_dec(a.kind),
                                      content=_dec(a.content), created_at=_dec(a.created_at),
                                      actor=_dec(a.actor)))
        finally:
            swmm_scn_attachments_free(list_)
        return out


def inspect_patch(str path) -> object:
    """Read a patch file without a model.

    @param path: The patch file.
    @return: Its header (C{patch_id}, C{title}, C{author}, C{agent},
        C{created}, C{source}, C{from_revision}, C{from_model},
        C{to_revision}, C{to_model}, C{schema}, C{hash_version}, C{units},
        C{crs}, C{omitted}); C{verified}, true when the patch-id is the
        SHA-256 of the body; C{changes}, the number of blocks; and blocks by
        change: C{added}, C{removed}, C{modified}, C{renamed}, C{moved},
        C{replaced}. Absent text is C{""}.
    @rtype: dict
    @raise HistoryError: Reason C{invalid} when the file is not a patch (the
        message names the line), C{error} when it cannot be read.
    """
    cdef bytes b_path = _enc(path)
    cdef SWMM_ScnPatchInfo info
    cdef int rc = swmm_scn_patch_inspect(_ptr(b_path), &info)
    if rc != 0:
        raise HistoryError(_SCN_REASONS.get(rc, "error"), info.error.decode('utf-8', 'replace'))
    text = {name: value.decode('utf-8') for name, value in (
        ("patch_id", info.patch_id), ("title", info.title), ("author", info.author),
        ("agent", info.agent), ("created", info.created), ("source", info.source),
        ("from_revision", info.from_revision), ("from_model", info.from_model),
        ("to_revision", info.to_revision), ("to_model", info.to_model),
        ("schema", info.schema), ("units", info.units), ("crs", info.crs),
        ("omitted", info.omitted))}
    text.update(verified=bool(info.verified), hash_version=info.hash_version,
                changes=info.changes, added=info.added, removed=info.removed,
                modified=info.modified, renamed=info.renamed, moved=info.moved,
                replaced=info.replaced)
    return PatchInfo(**text)


def apply_patch_to_inp(str inp_in, str path, inp_out=None, mode="strict", reverse=False,
                       id_map=None, resolutions=None) -> object:
    """Apply a patch to a model kept as an .inp file.

    The model is read into a GeoPackage beside C{inp_out}, patched there and
    written back; an existing C{inp_out} is kept as C{<inp_out>.orig}.

    @param inp_in: The model.
    @param path: The patch file.
    @param inp_out: Where to write the patched model; C{None} for C{inp_in}.
    @return: The report, as L{History.apply_patch}.
    @rtype: dict
    @raise HistoryError: Reason C{invalid} when the model or the patch cannot
        be read.
    """
    return _apply_call(None, inp_in, path, inp_out if inp_out is not None else inp_in, mode,
                       reverse, id_map, False, None, None, None, None, resolutions, False, 0.0,
                       None)


cdef object _apply_report(SWMM_ScnApplyReport report):
    cdef SWMM_ScnApplySummary s
    cdef SWMM_ScnApplyChange c
    cdef SWMM_ScnMatchCandidate m
    cdef const char* by
    cdef double distance
    swmm_scn_apply_summary(report, &s)
    out = {"patch_id": _dec(s.patch_id), "title": _dec(s.title), "clean": s.clean,
           "already": s.already, "conflicts": s.conflicts, "skipped": s.skipped,
           "resolved": s.resolved, "overwritten": s.overwritten, "written": s.written,
           "applied": bool(s.applied), "refused": _dec(s.refused),
           "applied_in": _dec(s.applied_in), "revision_id": _dec(s.revision_id),
           "error": _dec(s.error)}
    for key, which, n in (("warnings", 0, s.warning_count), ("model_errors", 1, s.model_error_count),
                          ("model_warnings", 2, s.model_warning_count)):
        out[key] = [_dec(swmm_scn_apply_message(report, which, i)) for i in range(n)]
    changes = []
    for i in range(swmm_scn_apply_count(report)):
        swmm_scn_apply_get(report, i, &c)
        by = NULL
        distance = -1
        swmm_scn_apply_match(report, i, &by, &distance)
        candidates = []
        for k in range(max(swmm_scn_apply_candidate_count(report, i), 0)):
            swmm_scn_apply_candidate(report, i, k, &m)
            candidates.append(MatchCandidate(_dec(m.kind), _dec(m.source), _dec(m.target_id),
                                             m.distance))
        changes.append({
            "block": c.block, "object_kind": _dec(c.object_kind), "object_id": _dec(c.object_id),
            "target_id": _dec(c.target_id), "change": _dec(c.change),
            "table_name": _dec(c.table_name), "column_name": _dec(c.column_name),
            "key": _dec(c.key), "expected": _dec(c.expected), "target": _dec(c.target),
            "patch": _dec(c.patch), "status": _dec(c.status), "reason": _dec(c.reason),
            "action": _dec(c.action), "written": _dec(c.written),
            "extent": (c.min_x, c.min_y, c.max_x, c.max_y) if c.has_extent else None,
            "matched_by": _dec(by), "match_distance": distance if distance >= 0 else None,
            "candidates": tuple(candidates)})
    out["changes"] = [PatchChange(**change) for change in changes]
    return PatchReport(**out)


cdef object _series_report(SWMM_ScnSeriesReport report):
    cdef SWMM_ScnSeriesSummary s
    cdef SWMM_ScnSeriesPatch p
    cdef SWMM_ScnApplyReport r
    swmm_scn_series_summary(report, &s)
    patches = []
    for i in range(swmm_scn_series_count(report)):
        swmm_scn_series_get(report, i, &p)
        r = swmm_scn_series_report(report, i)
        patches.append(SeriesPatch(
            number=p.index, path=_dec(p.path), revision_id=_dec(p.revision_id),
            patch_id=_dec(p.patch_id), title=_dec(p.title) or "", author=_dec(p.author) or "",
            status=_dec(p.status), reason=_dec(p.reason),
            report=_apply_report(r) if r != NULL else None))
    return SeriesReport(written=s.written, skipped=s.skipped, stopped_at=s.stopped_at,
                        refused=_dec(s.refused), patches=patches)


cdef object _merge_result(SWMM_ScnMerge merge, int rc):
    cdef SWMM_ScnMergeSummary s
    cdef SWMM_ScnMergeConflict c
    swmm_scn_merge_summary(merge, &s)
    conflicts = []
    for i in range(swmm_scn_merge_conflict_count(merge)):
        swmm_scn_merge_conflict_get(merge, i, &c)
        conflicts.append(MergeConflict(
            seq=c.seq, object_kind=_dec(c.object_kind), object_id=_dec(c.object_id),
            table_name=_dec(c.table_name), column_name=_dec(c.column_name), key=_dec(c.key),
            ancestor=_dec(c.ancestor), ours=_dec(c.ours), theirs=_dec(c.theirs),
            reason=_dec(c.reason), choice=_MERGE_CHOICE_NAMES.get(c.choice),
            value=_dec(c.value), can_take=bool(c.can_take), can_value=bool(c.can_value)))
    return MergeResult(
        ours=_dec(s.ours), theirs=_dec(s.theirs), ancestor=_dec(s.ancestor),
        started_at=_dec(s.started_at), actor=_dec(s.actor), open=s.open,
        written=bool(s.written), refused={-9: "conflict", -10: "model"}.get(rc),
        conflicts=conflicts, report=_apply_report(swmm_scn_merge_report(merge)))


cdef object _update_result(SWMM_ScnUpdateReport report):
    cdef SWMM_ScnUpdateScenario u
    cdef SWMM_ScnUpdateChange c
    scenarios = []
    for i in range(swmm_scn_update_count(report)):
        swmm_scn_update_get(report, i, &u)
        changes = []
        for k in range(swmm_scn_update_change_count(report, i)):
            swmm_scn_update_change_get(report, i, k, &c)
            changes.append(UpdateChange(
                object_kind=_dec(c.object_kind), object_id=_dec(c.object_id),
                table_name=_dec(c.table_name), column_name=_dec(c.column_name), key=_dec(c.key),
                ancestor=_dec(c.ancestor), source=_dec(c.source), scenario=_dec(c.scenario),
                status=_dec(c.status), reason=_dec(c.reason),
                choice=_UPDATE_CHOICE_NAMES.get(c.choice), value=_dec(c.value),
                can_keep=bool(c.can_keep), can_take=bool(c.can_take),
                can_value=bool(c.can_value)))
        scenarios.append(UpdateScenario(
            name=_dec(u.name), built_on=_dec(u.built_on), outcome=_UPDATE_OUTCOMES[u.outcome],
            revision_id=_dec(u.revision_id), reason=_dec(u.reason), changes=changes))
    return UpdateResult(batch=_dec(swmm_scn_update_batch(report)), scenarios=scenarios)


cdef int _fill_answers(SWMM_ScnResolution* answers, list items, list b_values) except -1:
    """Write interactive answers (change index, choice) into @p answers; values stay alive
    in @p b_values."""
    for k, (index, choice) in enumerate(items):
        answers[k].change = int(index)
        answers[k].value = NULL
        if isinstance(choice, tuple) and len(choice) == 2 and choice[0] == "value":
            b_values.append(_enc(str(choice[1])))
            answers[k].choice = 2
            answers[k].value = _ptr(b_values[-1])
        elif choice in _CHOICES:
            answers[k].choice = _CHOICES[choice]
        else:
            raise ValueError(f"resolution for change {index} must be 'keep', 'take' or "
                             f"('value', text), not {choice!r}")
    return 0


def _series_call(History history, paths, mode, reverse, id_map, author, agent_session, app,
                 resolutions, check, match_tolerance):
    if mode not in _APPLY_MODES:
        raise ValueError(f"mode must be one of {sorted(_APPLY_MODES)}, not {mode!r}")
    single = isinstance(paths, str) or hasattr(paths, "__fspath__")
    cdef list b_paths = [_enc(str(p)) for p in ([paths] if single else paths)]
    cdef bytes b_map = _enc(id_map), b_author = _enc(author)
    cdef bytes b_session = _enc(agent_session), b_app = _enc(app)
    items = list((resolutions or {}).items())
    cdef list b_values = []
    cdef SWMM_ScnActor who
    who.author = _ptr(b_author)
    who.agent_session = _ptr(b_session)
    who.app = _ptr(b_app)
    cdef SWMM_ScnApplyOptions o
    o.mode = _APPLY_MODES[mode]
    o.reverse = 1 if reverse else 0
    o.id_map_path = _ptr(b_map)
    o.match_tolerance = match_tolerance
    o.write_map_path = NULL
    o.commit = 0 if check else 1
    o.message = NULL
    o.who = &who if author is not None else NULL
    o.resolution_count = len(items)
    cdef SWMM_ScnResolution* answers = <SWMM_ScnResolution*>malloc(
        max(1, len(items)) * sizeof(SWMM_ScnResolution))
    cdef const char** c_paths = <const char**>malloc(max(1, len(b_paths)) * sizeof(char*))
    if answers == NULL or c_paths == NULL:
        free(answers)
        free(c_paths)
        raise MemoryError()
    cdef SWMM_ScnSeriesReport report = NULL
    cdef SWMM_Gpkg g = history._gpkg._h()
    cdef int n = len(b_paths)
    cdef int rc
    try:
        _fill_answers(answers, items, b_values)
        o.resolutions = answers if items else NULL
        for k in range(n):
            c_paths[k] = _ptr(b_paths[k])
        if check:
            with nogil:
                rc = swmm_scn_patch_check_series(g, c_paths, n, &o, &report)
        else:
            with nogil:
                rc = swmm_scn_patch_apply_series(g, c_paths, n, &o, &report)
        if rc < 0 and rc not in (-9, -10):
            history._check(rc, "Applying a patch series failed" if not check
                           else "Checking a patch series failed")
        return _series_report(report)
    finally:
        free(answers)
        free(c_paths)
        swmm_scn_series_free(report)


def _apply_call(History history, inp_in, str path, inp_out, mode, reverse, id_map, commit,
                message, author, agent_session, app, resolutions, check, match_tolerance,
                write_map):
    if mode not in _APPLY_MODES:
        raise ValueError(f"mode must be one of {sorted(_APPLY_MODES)}, not {mode!r}")
    cdef bytes b_path = _enc(path), b_in = _enc(inp_in), b_out = _enc(inp_out)
    cdef bytes b_map = _enc(id_map), b_message = _enc(message), b_author = _enc(author)
    cdef bytes b_session = _enc(agent_session), b_app = _enc(app)
    cdef bytes b_write_map = _enc(None if write_map is None else str(write_map))
    items = list((resolutions or {}).items())
    cdef list b_values = []
    cdef SWMM_ScnActor who
    who.author = _ptr(b_author)
    who.agent_session = _ptr(b_session)
    who.app = _ptr(b_app)
    cdef SWMM_ScnApplyOptions o
    o.mode = _APPLY_MODES[mode]
    o.reverse = 1 if reverse else 0
    o.id_map_path = _ptr(b_map)
    o.match_tolerance = match_tolerance
    o.write_map_path = _ptr(b_write_map)
    o.commit = 1 if commit else 0
    o.message = _ptr(b_message)
    o.who = &who if author is not None else NULL
    o.resolution_count = len(items)
    cdef SWMM_ScnResolution* answers = <SWMM_ScnResolution*>malloc(
        max(1, len(items)) * sizeof(SWMM_ScnResolution))
    if answers == NULL:
        raise MemoryError()
    cdef SWMM_ScnApplyReport report = NULL
    cdef SWMM_Gpkg g = history._gpkg._h() if history is not None else NULL
    cdef const char* c_in = _ptr(b_in)
    cdef const char* c_path = _ptr(b_path)
    cdef const char* c_out = _ptr(b_out)
    cdef int rc
    try:
        _fill_answers(answers, items, b_values)
        o.resolutions = answers if items else NULL
        if history is None:
            with nogil:
                rc = swmm_scn_patch_apply_inp(c_in, c_path, c_out, &o, &report)
        elif check:
            with nogil:
                rc = swmm_scn_patch_check(g, c_path, &o, &report)
        else:
            with nogil:
                rc = swmm_scn_patch_apply(g, c_path, &o, &report)
        result = _apply_report(report) if report != NULL else None
        if rc < 0 and rc not in (-9, -10):
            if history is not None:
                history._check(rc, f"Applying patch {path} failed")
            raise HistoryError(_SCN_REASONS.get(rc, "error"),
                               (result.error if result is not None else None)
                               or f"Applying patch {path} failed")
        return result
    finally:
        free(answers)
        swmm_scn_apply_free(report)


# C memory management (for bulk write)
from libc.stdlib cimport malloc, free

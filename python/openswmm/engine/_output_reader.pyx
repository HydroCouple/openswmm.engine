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
Binary output file reader (Pythonic v1 surface)
===============================================

:author: Caleb Buahin
:copyright: Copyright (c) 2026 Caleb Buahin
:license: Apache-2.0

The :class:`OutputReader` reads a SWMM binary ``.out`` file
independently of any running engine.

.. code-block:: python

    from pathlib import Path
    from openswmm.engine import OutputReader, OutNodeVar

    with OutputReader(Path("model.out")) as out:
        print(out.start_datetime, out.report_step, out.period_count)

        # Enum-typed variable selection, str or int object selector.
        depths = out.node_series("J1", OutNodeVar.DEPTH)

        # All-attribute dict for a single object at a single period.
        attrs = out.node_attributes("J1", period=10)
        print(attrs[OutNodeVar.DEPTH], attrs[OutNodeVar.HEAD])

        # period_times is a datetime64[us] array ready for matplotlib.
        ax.plot(out.period_times, depths)
"""

# cython: language_level=3

import os
from datetime import datetime, timedelta
from typing import Dict, List, NamedTuple, Optional

import numpy as np
cimport numpy as np

from ._common cimport *
from ._dates import oadate_to_datetime
from ._enums import (
    FlowUnits,
    OutLinkVar,
    OutNodeVar,
    OutSubcatchVar,
    OutSystemVar,
)


cdef extern from "openswmm/engine/openswmm_output.h":
    int swmm_output_has_subcatch_variable(SWMM_Output,int)
    int swmm_output_get_pollut_units(SWMM_Output, int)
    ctypedef struct SWMM_OutputColumn:
        const char* object_type
        const char* object_id
        const char* sub_id
        const char* variable
        const char* units
    int swmm_output_has_node_variable(SWMM_Output, int)
    int swmm_output_column_count(SWMM_Output)
    int swmm_output_get_column(SWMM_Output, int, SWMM_OutputColumn*)
    int swmm_output_get_column_series(SWMM_Output, int, int, int, float*) nogil
    int swmm_output_get_column_result(SWMM_Output, int, float*) nogil


class ReportSeries(NamedTuple):
    """One optional series of ``[REPORT] SERIES``."""
    object_type: str
    """``NODE``, ``LINK``, ``SUBCATCH``, ``RDII``, ``COVERAGE``, ``LID`` or ``INLET``."""
    object_id: str
    """The node, link or subcatchment."""
    sub_id: Optional[str]
    """Its unit hydrograph group, land use, LID unit (such as ``RG#1``) or inlet;
    ``None`` for the whole object."""
    variable: str
    """For example ``rdii_flow`` or ``washoff:TSS``."""
    units: str
    """Units of the values."""


cdef class OutputReader:
    """Read a SWMM binary ``.out`` file.

    Supports the context-manager protocol. Operates on a file produced
    by any past run; does not require an active :class:`Solver`.

    :param path: ``str``, :class:`pathlib.Path`, or any
        :class:`os.PathLike`.
    :raises FileError: If the file cannot be opened.
    """

    cdef object _lock
    cdef SWMM_Output _handle
    cdef object _node_ids       # cached list[str]
    cdef object _link_ids
    cdef object _subcatch_ids
    cdef object _pollutant_ids
    cdef object _period_times   # cached np.ndarray[datetime64[us]]

    def __init__(self, path, *, bint live=False):
        from threading import RLock
        self._lock = RLock()
        cdef bytes b = os.fspath(path).encode('utf-8')
        self._handle = swmm_output_open_live(b) if live else swmm_output_open(b)
        if self._handle == NULL:
            from ._exceptions import FileError
            from ._enums import ErrorCode
            raise FileError(ErrorCode.OUTFILE.value,
                            f"cannot open output file: {os.fspath(path)}")
        self._node_ids = None
        self._link_ids = None
        self._subcatch_ids = None
        self._pollutant_ids = None
        self._period_times = None

    # ------------------------------------------------------------------
    # Lifecycle
    # ------------------------------------------------------------------

    cdef void _check_access(self) except *:
        if not self._lock.acquire(blocking=False):
            from ._exceptions import LifecycleError
            from ._enums import ErrorCode
            raise LifecycleError(ErrorCode.LIFECYCLE, "OutputReader is in use by another thread")
        self._lock.release()

    cdef SWMM_Output _h(self) except NULL:
        self._check_access()
        if self._handle == NULL:
            from ._exceptions import BadHandleError
            from ._enums import ErrorCode
            raise BadHandleError(ErrorCode.BADHANDLE, "OutputReader is closed")
        return self._handle

    def has_subcatch_variable(self, int code):
        """Whether this file contains a core/optional subcatchment variable."""
        return bool(swmm_output_has_subcatch_variable(self._h(),code))

    def has_node_variable(self, code):
        """Whether this file contains a core/optional node variable."""
        return bool(swmm_output_has_node_variable(self._h(), int(code)))

    def report_series(self) -> List[ReportSeries]:
        """List the optional series this file holds, RDII parts and land-use loads.

        Empty for a run that asked for none, and while the file is live: its
        writer names them when the run ends. The RDII inflow of a whole node
        is not listed; read it with ``node_series(node, OutNodeVar.RDII_INFLOW)``.
        """
        cdef SWMM_Output h = self._h()
        cdef SWMM_OutputColumn c
        cdef int k
        out = []
        for k in range(swmm_output_column_count(h)):
            swmm_output_get_column(h, k, &c)
            out.append(ReportSeries(
                c.object_type.decode('utf-8'), c.object_id.decode('utf-8'),
                None if c.sub_id == NULL else c.sub_id.decode('utf-8'),
                c.variable.decode('utf-8'), c.units.decode('utf-8')))
        return out

    @property
    def is_live(self):
        """Whether the reader is waiting for the writer's closing records."""
        return bool(swmm_output_is_live(self._h()))

    def refresh(self):
        """Refresh completed periods and invalidate cached timestamps.

        Once closing records appear this becomes an ordinary reader.
        Returns the available period count. Does not modify the file.
        """
        cdef int periods = 0
        cdef int rc = swmm_output_refresh(self._h(), &periods)
        if rc:
            raise RuntimeError("Unable to refresh output file")
        self._period_times = None
        return periods

    def close(self) -> None:
        """Close the binary output file and release its handle."""
        self._check_access()
        if self._handle != NULL:
            swmm_output_close(self._handle)
            self._handle = NULL

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.close()
        return False

    def __dealloc__(self):
        if self._handle != NULL:
            swmm_output_close(self._handle)
            self._handle = NULL

    # ------------------------------------------------------------------
    # Metadata properties
    # ------------------------------------------------------------------

    @property
    def version(self) -> int:
        return swmm_output_get_version(self._h())

    @property
    def flow_units(self):
        return FlowUnits(swmm_output_get_flow_units(self._h()))

    @property
    def period_count(self) -> int:
        return swmm_output_get_period_count(self._h())

    @property
    def report_step(self) -> timedelta:
        """Reporting interval, including a sub-second step.

        The file header stores whole seconds (0 for a 0.05 s step), so the
        interval is the spacing of the first two saved period times; the
        header value is used when fewer than two periods are saved.
        """
        times = self.period_times
        if len(times) >= 2:
            return timedelta(microseconds=int((times[1] - times[0]) / np.timedelta64(1, 'us')))
        return timedelta(seconds=swmm_output_get_report_step(self._h()))

    @property
    def start_datetime(self) -> datetime:
        cdef double v = 0.0
        cdef int rc = swmm_output_get_start_date(self._h(), &v)
        if rc != 0:
            from ._exceptions import raise_for_code
            raise_for_code(rc)
        return oadate_to_datetime(v)

    @property
    def pollutant_count(self) -> int:
        return swmm_output_get_pollut_count(self._h())

    @property
    def node_count(self) -> int:
        return swmm_output_get_node_count(self._h())

    @property
    def link_count(self) -> int:
        return swmm_output_get_link_count(self._h())

    @property
    def subcatchment_count(self) -> int:
        return swmm_output_get_subcatch_count(self._h())

    @property
    def error_code(self) -> int:
        """SWMM error code stored in the file footer (0 = clean run)."""
        return swmm_output_get_error_code(self._h())

    # ------------------------------------------------------------------
    # Object id arrays
    # ------------------------------------------------------------------

    @property
    def node_ids(self) -> List[str]:
        self._h()
        if self._node_ids is None:
            self._node_ids = self._read_node_ids()
        return list(self._node_ids)

    @property
    def link_ids(self) -> List[str]:
        self._h()
        if self._link_ids is None:
            self._link_ids = self._read_link_ids()
        return list(self._link_ids)

    @property
    def subcatchment_ids(self) -> List[str]:
        self._h()
        if self._subcatch_ids is None:
            self._subcatch_ids = self._read_subcatch_ids()
        return list(self._subcatch_ids)

    @property
    def pollutant_ids(self) -> List[str]:
        """Species (pollutant) column names, in column order.

        Reading these names is the only way to identify what a species column
        holds: the per-column unit field is a three-value concentration enum,
        so the water-age column (``__WATER_AGE__``, reported in HOURS) reuses
        a concentration code. Key on the name, not on the unit code.
        """
        self._h()
        if self._pollutant_ids is None:
            self._pollutant_ids = self._read_pollutant_ids()
        return list(self._pollutant_ids)

    @property
    def pollutant_units(self):
        """Unit labels in species-column order, including reserved age/heat."""
        cdef SWMM_Output h = self._h()
        labels = {0: 'mg/L', 1: 'ug/L', 2: 'count/L'}
        reserved = {'__WATER_AGE__': 'h', '__TEMPERATURE__': 'degC'}
        return [reserved.get(name, labels.get(swmm_output_get_pollut_units(h, i)))
                for i, name in enumerate(self.pollutant_ids)]

    cdef list _read_node_ids(self):
        cdef int n = swmm_output_get_node_count(self._h())
        cdef const char* raw
        out = []
        for i in range(n):
            raw = swmm_output_get_node_id(self._h(), i)
            out.append(raw.decode('utf-8') if raw != NULL else "")
        return out

    cdef list _read_link_ids(self):
        cdef int n = swmm_output_get_link_count(self._h())
        cdef const char* raw
        out = []
        for i in range(n):
            raw = swmm_output_get_link_id(self._h(), i)
            out.append(raw.decode('utf-8') if raw != NULL else "")
        return out

    cdef list _read_subcatch_ids(self):
        cdef int n = swmm_output_get_subcatch_count(self._h())
        cdef const char* raw
        out = []
        for i in range(n):
            raw = swmm_output_get_subcatch_id(self._h(), i)
            out.append(raw.decode('utf-8') if raw != NULL else "")
        return out

    cdef list _read_pollutant_ids(self):
        cdef int n = swmm_output_get_pollut_count(self._h())
        cdef const char* raw
        out = []
        for i in range(n):
            raw = swmm_output_get_pollut_id(self._h(), i)
            out.append(raw.decode('utf-8') if raw != NULL else "")
        return out

    # ------------------------------------------------------------------
    # Time axis
    # ------------------------------------------------------------------

    @property
    def period_times(self) -> np.ndarray:
        """All reporting-period times as a ``datetime64[us]`` numpy array.

        Sub-second report steps keep their fractional times. SWMM writes each
        report date 1 ms after its instant; that offset is removed from every
        value that is not on a whole second, so a 5-minute run reads
        ``00:05:00`` and a 0.05 s run ``00:00:00.050``. A value already on a
        whole second is kept as written.

        Computed lazily and cached so the second access is free.
        """
        self._h()
        if self._period_times is not None:
            return self._period_times
        cdef int n = swmm_output_get_period_count(self._h())
        cdef double t = 0.0
        cdef int rc
        days = np.empty(n, dtype=np.float64)
        for i in range(n):
            rc = swmm_output_get_period_time(self._h(), i, &t)
            if rc != 0:
                from ._exceptions import raise_for_code
                raise_for_code(rc)
            days[i] = t
        # Whole days and the day fraction separately: the fraction is exact, so
        # rounding it to microseconds recovers a millisecond-grid stamp exactly.
        whole = np.floor(days)
        us = (whole.astype(np.int64) * 86400000000
              + np.rint((days - whole) * 86400000000.0).astype(np.int64))
        us -= np.where(us % 1000000 != 0, 1000, 0)
        py_dts = np.datetime64('1899-12-30', 'us') + us.astype('timedelta64[us]')
        self._period_times = py_dts
        return py_dts

    # ------------------------------------------------------------------
    # Index resolution from string ids (no engine handle available)
    # ------------------------------------------------------------------

    cdef int _resolve(self, key, str kind) except -1:
        if isinstance(key, str):
            if kind == "node":
                ids = self.node_ids
            elif kind == "link":
                ids = self.link_ids
            else:
                ids = self.subcatchment_ids
            try:
                return ids.index(key)
            except ValueError:
                raise KeyError(key)
        if isinstance(key, bool):
            raise TypeError(f"{kind} key must be int or str, got bool")
        if isinstance(key, int):
            if kind == "node":
                count = swmm_output_get_node_count(self._h())
            elif kind == "link":
                count = swmm_output_get_link_count(self._h())
            else:
                count = swmm_output_get_subcatch_count(self._h())
            if not 0 <= key < count:
                raise IndexError(f"{kind} index {key} out of range [0, {count})")
            return key
        if hasattr(key, "__index__"):
            return self._resolve(int(key.__index__()), kind)
        raise TypeError(
            f"{kind} key must be int or str, got {type(key).__name__}")

    # ------------------------------------------------------------------
    # Per-period results — variable is enum, returns all-object array
    # ------------------------------------------------------------------

    def node_result(self, int period, var) -> np.ndarray:
        """All nodes' value of ``var`` at ``period``."""
        cdef int v = int(var)
        cdef int n = swmm_output_get_node_count(self._h())
        cdef np.ndarray[float, ndim=1] buf = np.empty(n, dtype=np.float32)
        cdef int rc = swmm_output_get_node_result(
            self._h(), period, v, <float*>buf.data)
        if rc != 0:
            from ._exceptions import raise_for_code
            raise_for_code(rc)
        return buf

    def link_result(self, int period, var) -> np.ndarray:
        """Return an array of *var* values for every link at output *period*."""
        cdef int v = int(var)
        cdef int n = swmm_output_get_link_count(self._h())
        cdef np.ndarray[float, ndim=1] buf = np.empty(n, dtype=np.float32)
        cdef int rc = swmm_output_get_link_result(
            self._h(), period, v, <float*>buf.data)
        if rc != 0:
            from ._exceptions import raise_for_code
            raise_for_code(rc)
        return buf

    def subcatchment_result(self, int period, var) -> np.ndarray:
        """Return an array of *var* values for every subcatchment at output *period*."""
        cdef int v = int(var)
        cdef int n = swmm_output_get_subcatch_count(self._h())
        cdef np.ndarray[float, ndim=1] buf = np.empty(n, dtype=np.float32)
        cdef int rc = swmm_output_get_subcatch_result(
            self._h(), period, v, <float*>buf.data)
        if rc != 0:
            from ._exceptions import raise_for_code
            raise_for_code(rc)
        return buf

    def system_result(self, int period, var) -> float:
        """Return the system-wide *var* value at output *period*."""
        cdef int v = int(var)
        cdef float value = 0.0
        cdef int rc = swmm_output_get_system_result(
            self._h(), period, v, &value)
        if rc != 0:
            from ._exceptions import raise_for_code
            raise_for_code(rc)
        return float(value)

    # ------------------------------------------------------------------
    # Time series per object — int | str, enum
    # ------------------------------------------------------------------

    def _series_range(self, int period_count, start, end):
        if start is None:
            start = 0
        if end is None:
            end = period_count - 1
        if not 0 <= start <= end <= period_count - 1:
            raise IndexError(
                f"period range [{start}, {end}] out of [0, {period_count - 1}]")
        return int(start), int(end)

    def node_series(self, node, var, *, start=None, end=None) -> np.ndarray:
        """Return the time series of *var* for *node* over the reporting window."""
        cdef int idx = self._resolve(node, "node")
        cdef int v = int(var)
        cdef int period_count = swmm_output_get_period_count(self._h())
        cdef int s, e
        s, e = self._series_range(period_count, start, end)
        cdef int n = e - s + 1
        cdef np.ndarray[float, ndim=1] buf = np.empty(n, dtype=np.float32)
        cdef SWMM_Output h = self._h()
        cdef float* p = <float*>buf.data
        cdef int rc
        with self._lock:
            with nogil:
                rc = swmm_output_get_node_series(h, idx, v, s, e, p)
        if rc != 0:
            from ._exceptions import raise_for_code
            raise_for_code(rc)
        return buf

    def link_series(self, link, var, *, start=None, end=None) -> np.ndarray:
        """Return the time series of *var* for *link* over the reporting window."""
        cdef int idx = self._resolve(link, "link")
        cdef int v = int(var)
        cdef int period_count = swmm_output_get_period_count(self._h())
        cdef int s, e
        s, e = self._series_range(period_count, start, end)
        cdef int n = e - s + 1
        cdef np.ndarray[float, ndim=1] buf = np.empty(n, dtype=np.float32)
        cdef SWMM_Output h = self._h()
        cdef float* p = <float*>buf.data
        cdef int rc
        with self._lock:
            with nogil:
                rc = swmm_output_get_link_series(h, idx, v, s, e, p)
        if rc != 0:
            from ._exceptions import raise_for_code
            raise_for_code(rc)
        return buf

    def subcatchment_series(self, sub, var, *, start=None, end=None) -> np.ndarray:
        """Return the time series of *var* for *sub* over the reporting window."""
        cdef int idx = self._resolve(sub, "subcatchment")
        cdef int v = int(var)
        cdef int period_count = swmm_output_get_period_count(self._h())
        cdef int s, e
        s, e = self._series_range(period_count, start, end)
        cdef int n = e - s + 1
        cdef np.ndarray[float, ndim=1] buf = np.empty(n, dtype=np.float32)
        cdef SWMM_Output h = self._h()
        cdef float* p = <float*>buf.data
        cdef int rc
        with self._lock:
            with nogil:
                rc = swmm_output_get_subcatch_series(h, idx, v, s, e, p)
        if rc != 0:
            from ._exceptions import raise_for_code
            raise_for_code(rc)
        return buf

    def system_series(self, var, *, start=None, end=None) -> np.ndarray:
        """Return the system-wide time series of *var* over the reporting window."""
        cdef int v = int(var)
        cdef int period_count = swmm_output_get_period_count(self._h())
        cdef int s, e
        s, e = self._series_range(period_count, start, end)
        cdef int n = e - s + 1
        cdef np.ndarray[float, ndim=1] buf = np.empty(n, dtype=np.float32)
        cdef SWMM_Output h = self._h()
        cdef float* p = <float*>buf.data
        cdef int rc
        with self._lock:
            with nogil:
                rc = swmm_output_get_system_series(h, v, s, e, p)
        if rc != 0:
            from ._exceptions import raise_for_code
            raise_for_code(rc)
        return buf

    def report_series_values(self, int index, *, start=None, end=None) -> np.ndarray:
        """Return one optional series over the reporting window.

        :param index: Its position in :meth:`report_series`.
        """
        cdef SWMM_Output h = self._h()
        if index < 0 or index >= swmm_output_column_count(h):
            raise IndexError(f"no optional series {index} in this file")
        cdef int s, e
        s, e = self._series_range(swmm_output_get_period_count(h), start, end)
        cdef np.ndarray[float, ndim=1] buf = np.empty(e - s + 1, dtype=np.float32)
        cdef float* p = <float*>buf.data
        cdef int rc
        with self._lock:
            with nogil:
                rc = swmm_output_get_column_series(h, index, s, e, p)
        if rc != 0:
            from ._exceptions import raise_for_code
            raise_for_code(rc)
        return buf

    def report_series_at(self, int period) -> np.ndarray:
        """Return every optional series at one period, in :meth:`report_series` order."""
        cdef SWMM_Output h = self._h()
        cdef int n = swmm_output_column_count(h)
        cdef np.ndarray[float, ndim=1] buf = np.empty(n, dtype=np.float32)
        if n == 0:
            return buf
        if period < 0 or period >= swmm_output_get_period_count(h):
            raise IndexError(f"period {period} out of range")
        cdef float* p = <float*>buf.data
        cdef int rc
        with self._lock:
            with nogil:
                rc = swmm_output_get_column_result(h, period, p)
        if rc != 0:
            from ._exceptions import raise_for_code
            raise_for_code(rc)
        return buf

    # ------------------------------------------------------------------
    # All-attribute dict at one period
    # ------------------------------------------------------------------

    def node_attributes(self, node, int period) -> Dict[OutNodeVar, float]:
        """Return all output variables for *node* at output *period* as a dict."""
        cdef int idx = self._resolve(node, "node")
        cdef int n_attrs = 0
        cdef int budget = max(32, int(OutNodeVar.POLLUT_BASE) + self.pollutant_count)
        cdef np.ndarray[float, ndim=1] buf = np.empty(budget, dtype=np.float32)
        cdef int rc = swmm_output_get_node_attribute(
            self._h(), idx, period, <float*>buf.data, &n_attrs)
        if rc != 0:
            from ._exceptions import raise_for_code
            raise_for_code(rc)
        return self._attrs_to_dict(OutNodeVar, buf[:n_attrs])

    def link_attributes(self, link, int period) -> Dict[OutLinkVar, float]:
        """Return all output variables for *link* at output *period* as a dict."""
        cdef int idx = self._resolve(link, "link")
        cdef int n_attrs = 0
        cdef int budget = max(32, int(OutLinkVar.POLLUT_BASE) + self.pollutant_count)
        cdef np.ndarray[float, ndim=1] buf = np.empty(budget, dtype=np.float32)
        cdef int rc = swmm_output_get_link_attribute(
            self._h(), idx, period, <float*>buf.data, &n_attrs)
        if rc != 0:
            from ._exceptions import raise_for_code
            raise_for_code(rc)
        return self._attrs_to_dict(OutLinkVar, buf[:n_attrs])

    def subcatchment_attributes(self, sub, int period) -> Dict[OutSubcatchVar, float]:
        """Return all output variables for *sub* at output *period* as a dict."""
        cdef int idx = self._resolve(sub, "subcatchment")
        cdef int n_attrs = 0
        cdef int budget = max(32, int(OutSubcatchVar.POLLUT_BASE) + self.pollutant_count)
        cdef np.ndarray[float, ndim=1] buf = np.empty(budget, dtype=np.float32)
        cdef int rc = swmm_output_get_subcatch_attribute(
            self._h(), idx, period, <float*>buf.data, &n_attrs)
        if rc != 0:
            from ._exceptions import raise_for_code
            raise_for_code(rc)
        return self._attrs_to_dict(OutSubcatchVar, buf[:n_attrs])

    @staticmethod
    def _attrs_to_dict(enum_cls, values):
        """Build ``{enum_member: float}`` for base attributes; pollutant
        slots (index >= ``POLLUT_BASE``) become keyed by integer index
        because the enum doesn't enumerate them individually."""
        out = {}
        try:
            base = int(enum_cls.POLLUT_BASE)
        except AttributeError:
            base = len(values)
        for i, v in enumerate(values):
            if i < base:
                try:
                    out[enum_cls(i)] = float(v)
                except ValueError:
                    out[i] = float(v)
            else:
                out[i] = float(v)
        return out

    # ------------------------------------------------------------------
    # Per-node summary stats — re-derived from the .out file
    # ------------------------------------------------------------------

    def node_stats(self, node):
        """Cumulative flooding/overflow stats for ``node``.

        The values are aggregated over the file's report-step samples; for
        runs with a much finer routing step the engine-side stats
        (:attr:`Node.stats`) are more precise.
        """
        cdef int idx = self._resolve(node, "node")
        return _OutputNodeStats(self, idx)

    def __repr__(self) -> str:
        try:
            return (f"<OutputReader periods={self.period_count} "
                    f"nodes={self.node_count} links={self.link_count}>")
        except Exception:
            return "<OutputReader (closed)>"


cdef class _OutputNodeStats:
    """View returned by :meth:`OutputReader.node_stats`."""
    cdef object _reader
    cdef int _index

    def __init__(self, reader, int index):
        self._reader = reader
        self._index = index

    @property
    def max_depth(self) -> float:
        cdef OutputReader r = <OutputReader>self._reader
        cdef double v = 0.0
        cdef int rc = swmm_output_get_node_stat_max_depth(
            r._handle, self._index, &v)
        if rc != 0:
            from ._exceptions import raise_for_code
            raise_for_code(rc)
        return v

    @property
    def max_overflow(self) -> float:
        cdef OutputReader r = <OutputReader>self._reader
        cdef double v = 0.0
        cdef int rc = swmm_output_get_node_stat_max_overflow(
            r._handle, self._index, &v)
        if rc != 0:
            from ._exceptions import raise_for_code
            raise_for_code(rc)
        return v

    @property
    def vol_flooded(self) -> float:
        cdef OutputReader r = <OutputReader>self._reader
        cdef double v = 0.0
        cdef int rc = swmm_output_get_node_stat_vol_flooded(
            r._handle, self._index, &v)
        if rc != 0:
            from ._exceptions import raise_for_code
            raise_for_code(rc)
        return v

    @property
    def time_flooded(self) -> float:
        """Cumulative flooded duration in seconds."""
        cdef OutputReader r = <OutputReader>self._reader
        cdef double v = 0.0
        cdef int rc = swmm_output_get_node_stat_time_flooded(
            r._handle, self._index, &v)
        if rc != 0:
            from ._exceptions import raise_for_code
            raise_for_code(rc)
        return v

    def __repr__(self) -> str:
        return f"<_OutputNodeStats index={self._index}>"

cdef extern from "openswmm/engine/openswmm_output.h":
    SWMM_Output swmm_output_open_live(const char*)
    int swmm_output_refresh(SWMM_Output, int*)
    int swmm_output_is_live(SWMM_Output)

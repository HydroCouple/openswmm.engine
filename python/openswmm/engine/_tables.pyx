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
Tables, curves, patterns (Pythonic v1 surface)
==============================================

:author: Caleb Buahin
:copyright: Copyright (c) 2026 Caleb Buahin
:license: Apache-2.0

Three collections live on the engine — time series, curves, and
patterns — and the C side stores time series and curves in a single
`tables` namespace. The Pythonic surface exposes:

* :class:`Tables` — the unified ``solver.tables`` collection. Indexable
  by ``int | str``. Items are :class:`TimeSeries` or :class:`Curve`
  wrappers depending on the type at construction time. Add new entries
  with ``tables.add_timeseries(id)`` or ``tables.add_curve(id, type)``.
* :class:`TimeSeries` — ``.points`` returns a structured numpy array
  with ``x`` as ``datetime64[s]``; supports point-list editing.
* :class:`Curve` — ``.points`` returns a ``float64`` ``(n, 2)`` array
  and ``Curve.lookup(x)`` runs the engine's interpolation.
* :class:`Patterns` — ``solver.patterns``, indexable; entries are
  :class:`Pattern` wrappers with a ``.factors`` numpy array.
"""

# cython: language_level=3

from ._exceptions import ElementNotFoundError, ErrorCode, LifecycleError
from typing import Tuple

import numpy as np
cimport numpy as np

from ._common cimport *
from ._dates import oadate_to_datetime, datetime_to_oadate
from ._enums import PatternType, SeriesQuantity, TableType


cdef inline SWMM_Engine _h(solver):
    return <SWMM_Engine><size_t>solver.handle


def _raise_table_lifecycle(solver, str op):
    """Re-raise a table/pattern-creation L{LifecycleError} with actionable
    guidance about which lifecycle states allow creation.

    Table, curve, and pattern *creation* is valid only in C{BUILDING} or
    C{OPENED} state. The most common trip-up is the C{with Solver(...)}
    context manager, which auto-runs C{open()->initialize()->start()} and so
    leaves the engine in C{RUNNING} by the time the body executes.
    """
    state = getattr(solver, "state", None)
    state_txt = state.name if state is not None else "unknown"
    raise LifecycleError(
        int(ErrorCode.LIFECYCLE),
        f"{op} requires the engine in BUILDING or OPENED state "
        f"(current: {state_txt}). Add tables/curves/patterns on a Solver "
        f"after open() but before initialize()/start(). Note: the "
        f"`with Solver(...)` context manager auto-runs "
        f"open()->initialize()->start(), so use an explicit open() instead:\n"
        f"    s = Solver('model.inp'); s.open()\n"
        f"    ts = s.tables.add_timeseries('inflow1'); ts.add(...)\n"
        f"    s.initialize(); s.start()"
    )


cdef inline int _resolve_table(solver, key) except -1:
    return _resolve_index(
        _h(solver), key, swmm_table_index, swmm_table_count, "Table")


# A pattern collection has no swmm_pattern_index helper; we resolve by
# scanning the (small) pattern set.


# =============================================================================
# TimeSeries / Curve / shared point editor
# =============================================================================

cdef class _PointTable:
    """Common behaviour for TimeSeries + Curve — both store (x, y) points."""
    cdef object _solver
    cdef int _index
    cdef str _captured_id

    def __init__(self, solver, int index):
        self._solver = solver
        self._index = index
        cdef const char* raw = swmm_table_id(_h(solver), index)
        self._captured_id = raw.decode('utf-8') if raw != NULL else ""

    @property
    def id(self) -> str:
        cdef const char* raw = swmm_table_id(_h(self._solver), self._index)
        return raw.decode('utf-8') if raw != NULL else ""

    @property
    def index(self) -> int:
        return self._index

    @property
    def solver(self):
        return self._solver

    def __len__(self) -> int:
        cdef int n = 0
        _check(swmm_table_get_point_count(_h(self._solver), self._index, &n))
        return n

    def add_point(self, double x, double y) -> None:
        """Append an ``(x, y)`` point to the table."""
        _check(swmm_table_add_point(_h(self._solver), self._index, x, y))

    def clear(self) -> None:
        """Remove all points."""
        _check(swmm_table_clear(_h(self._solver), self._index))

    def validate_points(self, points, *, int relative_count=0, double anchor=0):
        """Preflight raw (x, y) rows; x and anchor use native OADate days for series."""
        self._replace_points(points, relative_count, anchor, None, False)

    def replace_points(self, points, *, int relative_count=0, double anchor=0, file_token=None):
        """Atomically replace raw rows and relative metadata; None preserves FILE, '' detaches."""
        self._replace_points(points, relative_count, anchor, file_token, True)

    def _replace_points(self, points, int relative_count, double anchor, file_token, bint publish):
        cdef np.ndarray[double, ndim=2] rows
        cdef np.ndarray[double, ndim=1] x, y
        cdef bytes token
        cdef const char* raw_token = NULL
        cdef int count
        with self._solver._operation():
            values = list(points)
            rows = np.array(values, dtype=np.float64, order='C') if values else np.empty((0, 2))
            if rows.shape[1] != 2:
                raise ValueError("points must contain (x, y) rows")
            x = np.ascontiguousarray(rows[:, 0])
            y = np.ascontiguousarray(rows[:, 1])
            count = len(values)
            if file_token is not None:
                token = str(file_token).encode('utf-8')
                if b'\0' in token:
                    raise ValueError("file_token must not contain NUL")
                raw_token = token
            if self.id != self._captured_id:
                from ._exceptions import StaleObjectError
                raise StaleObjectError("Table changed; reacquire it before replacing points")
            if publish:
                _check(swmm_table_replace_points(_h(self._solver), self._index,
                    &x[0] if count else NULL, &y[0] if count else NULL,
                    count, relative_count, anchor, raw_token))
            else:
                _check(swmm_table_validate_points(_h(self._solver), self._index,
                    &x[0] if count else NULL, &y[0] if count else NULL,
                    count, relative_count, anchor))

    def lookup(self, double x) -> float:
        """Interpolate y at x using the underlying SWMM lookup."""
        cdef double v = 0.0
        _check(swmm_table_lookup(_h(self._solver), self._index, x, &v))
        return v

    def _raw_points(self):
        cdef int n = 0
        _check(swmm_table_get_point_count(_h(self._solver), self._index, &n))
        cdef np.ndarray[double, ndim=2] buf = np.empty((n, 2), dtype=np.float64)
        cdef double x = 0.0, y = 0.0
        for i in range(n):
            _check(swmm_table_get_point(_h(self._solver), self._index, i, &x, &y))
            buf[i, 0] = x
            buf[i, 1] = y
        return buf

    @property
    def points(self):
        """Raw ``float64`` ``(n_points, 2)`` array of ``(x, y)`` points.

        Generic view exposed on every table handed back by
        :meth:`Tables.__getitem__`.  The typed :class:`TimeSeries` /
        :class:`Curve` subclasses override this with domain dtypes.
        """
        return self._raw_points()

    def __repr__(self) -> str:
        try:
            return f"<{type(self).__name__} id={self._captured_id!r} n_points={len(self)}>"
        except Exception:
            return f"<{type(self).__name__} index={self._index} (closed)>"


cdef class TimeSeries(_PointTable):
    """A SWMM time series — x is a SWMM DateTime double; we surface it as
    ``datetime64[s]``."""

    @property
    def relative_info(self):
        """(number of leading relative rows, OADate anchor in days).

        Stored x values are absolute. Subtract the anchor to recover authored
        elapsed days. This metadata controls time-only INP serialization.
        """
        cdef int count = 0
        cdef double anchor = 0
        _check(swmm_timeseries_get_relative_info(_h(self._solver), self._index, &count, &anchor))
        return (count, anchor)

    def set_relative_info(self, int count, double anchor):
        """Mark leading rows as relative without changing stored x values.

        Call after rebuilding points. Count zero marks all rows explicitly dated.
        """
        _check(swmm_timeseries_set_relative_info(_h(self._solver), self._index, count, anchor))

    @property
    def quantity(self) -> SeriesQuantity:
        """What the values are, as the inputs that use the series read them.

        A series that is unused, or used as different quantities, reads
        L{SeriesQuantity.UNUSED} or L{SeriesQuantity.MIXED}; a flow-units
        change leaves such a series unchanged.
        """
        cdef int q = 0
        _check(swmm_timeseries_get_quantity(_h(self._solver), self._index, &q))
        return SeriesQuantity(q)

    @property
    def points(self):
        """Structured numpy array with columns ``time: datetime64[s]`` and
        ``value: float64``."""
        raw = self._raw_points()
        n = raw.shape[0]
        dtype = np.dtype([("time", "datetime64[s]"), ("value", "float64")])
        out = np.empty(n, dtype=dtype)
        for i in range(n):
            dt = oadate_to_datetime(float(raw[i, 0])).replace(microsecond=0)
            out["time"][i] = np.datetime64(dt)
        out["value"][:] = raw[:, 1]
        return out

    def add(self, when, double value) -> None:
        """Append a ``(when, value)`` point. ``when`` is :class:`datetime` or
        a SWMM DateTime float."""
        from datetime import datetime
        cdef double x
        if isinstance(when, datetime):
            x = datetime_to_oadate(when)
        else:
            x = float(when)
        self.add_point(x, value)


cdef class Curve(_PointTable):
    """A SWMM curve — x and y are both ordinary floats."""

    @property
    def points(self):
        """``float64`` ``(n_points, 2)`` numpy array."""
        return self._raw_points()

    @property
    def vertices(self):
        """``float64`` ``(n_points, 3)`` numpy array of ``(x, y, bulge)`` rows.

        The bulge column carries an ``XPOLYGON`` boundary's arcs
        (``tan(sweep / 4)`` per vertex, for the element leaving it); every
        other curve type reads back zeros there.
        """
        cdef int n = 0
        _check(swmm_table_get_point_count(_h(self._solver), self._index, &n))
        cdef np.ndarray[double, ndim=2] buf = np.empty((n, 3), dtype=np.float64)
        cdef double x = 0.0, y = 0.0, b = 0.0
        for i in range(n):
            _check(swmm_curve_get_vertex(_h(self._solver), self._index, i, &x, &y, &b))
            buf[i, 0] = x
            buf[i, 1] = y
            buf[i, 2] = b
        return buf

    def add_vertex(self, double x, double y, double bulge=0.0) -> None:
        """Append an ``(x, y, bulge)`` vertex to an ``XPOLYGON`` curve.

        @raise BadParamError: The curve is not an ``XPOLYGON``, a value is not
            finite, or the bulge lies outside [-1, 1].
        """
        _check(swmm_curve_add_vertex(_h(self._solver), self._index, x, y, bulge))

    def set_vertices(self, vertices) -> None:
        """Replace an ``XPOLYGON`` curve's chain with ``(x, y[, bulge])`` rows.

        The engine runs the boundary builder on the chain first: a chain that
        cannot form a section is refused and the curve keeps its vertices.

        @param vertices: Rows of ``(x, y)`` or ``(x, y, bulge)``.
        @raise ValueError: The rows are not all 2 or all 3 values wide.
        @raise GeometryError: The chain is not a valid simple boundary.
        @raise BadParamError: The curve is not an ``XPOLYGON``.
        """
        cdef np.ndarray[double, ndim=2] rows
        cdef np.ndarray[double, ndim=1] x, y, b
        cdef const double* bp = NULL
        cdef int count
        with self._solver._operation():
            values = list(vertices)
            rows = np.array(values, dtype=np.float64, order='C') if values else np.empty((0, 2))
            if rows.shape[1] != 2 and rows.shape[1] != 3:
                raise ValueError("vertices must contain (x, y) or (x, y, bulge) rows")
            x = np.ascontiguousarray(rows[:, 0])
            y = np.ascontiguousarray(rows[:, 1])
            count = rows.shape[0]
            if rows.shape[1] == 3 and count:
                b = np.ascontiguousarray(rows[:, 2])
                bp = &b[0]
            if self.id != self._captured_id:
                from ._exceptions import StaleObjectError
                raise StaleObjectError("Table changed; reacquire it before replacing vertices")
            _check(swmm_curve_set_vertices(_h(self._solver), self._index,
                &x[0] if count else NULL, &y[0] if count else NULL, bp, count))


# =============================================================================
# Tables collection (unified time-series + curves)
# =============================================================================

cdef class Tables:
    """``solver.tables`` — indexable collection of :class:`TimeSeries` and
    :class:`Curve` wrappers.

    The C side gives them a single shared id namespace, so this view
    indexes both. The returned wrapper class depends on how the entry
    was originally added (``add_timeseries`` vs ``add_curve``).
    """

    cdef object _solver

    def __init__(self, solver):
        self._solver = solver

    # ---- Container -----------------------------------------------

    def __len__(self) -> int:
        return swmm_table_count(_h(self._solver))

    def __iter__(self):
        cdef int n = swmm_table_count(_h(self._solver))
        for i in range(n):
            yield self._wrap(i)

    def __getitem__(self, key):
        cdef int i = _resolve_table(self._solver, key)
        return self._wrap(i)

    def __contains__(self, key) -> bool:
        try:
            _resolve_table(self._solver, key)
            return True
        except (KeyError, IndexError, TypeError):
            return False

    def get_index(self, str table_id) -> int:
        """Return the zero-based index of table *table_id* (raises if unknown)."""
        cdef bytes b = table_id.encode('utf-8')
        cdef int i = swmm_table_index(_h(self._solver), b)
        if i < 0:
            raise ElementNotFoundError(table_id)
        return i

    def get_id(self, int idx) -> str:
        """Return the ID string of the table at *idx*."""
        if not (0 <= idx < len(self)):
            raise IndexError(idx)
        cdef const char* raw = swmm_table_id(_h(self._solver), idx)
        return raw.decode('utf-8') if raw != NULL else ""

    def get_type(self, key) -> TableType:
        """The type of a table, as a L{TableType}.

        Tables (time series and curves) share one unified array; this
        partitions it — e.g. for a Data-Objects browser that lists time
        series separately from each curve kind.

        @param key: Table index (int) or id (str).
        @type key: int or str
        @return: The table's type code.
        @rtype: L{TableType}
        @raise KeyError: If a string id is not found.
        @raise EngineError: On C API failure.
        """
        cdef int i = _resolve_table(self._solver, key)
        cdef int v = 0
        _check(swmm_table_get_type(_h(self._solver), i, &v))
        return TableType(v)

    def rename(self, key, str new_id) -> None:
        """Rename a table before initialization, preserving its references.

        IDs must be unique within their curve or timeseries namespace.
        Other generation-checked structural views must be reacquired after editing.
        """
        if '\0' in new_id:
            raise ValueError("new_id must not contain NUL")
        cdef int index = _resolve_table(self._solver, key)
        cdef bytes encoded = new_id.encode('utf-8')
        _check(swmm_table_rename(_h(self._solver), index, encoded))
        self._solver._bump_generation()

    def set_type(self, key, kind) -> None:
        """Change a curve's TableType, preserving points and references.

        Conversion to or from TIMESERIES is refused. Edit before initialization.
        """
        cdef int index = _resolve_table(self._solver, key)
        cdef int value = TableType(kind)
        _check(swmm_table_set_type(_h(self._solver), index, value))
        self._solver._bump_generation()

    # ---- Creation -----------------------------------------------

    def add_timeseries(self, str ts_id) -> TimeSeries:
        """Add a new time series *ts_id* and return its :class:`TimeSeries` handle.

        Valid in ``BUILDING`` or ``OPENED`` state (i.e. on a Solver after
        ``open()`` but before ``initialize()``/``start()``).
        """
        cdef bytes b = ts_id.encode('utf-8')
        cdef int idx
        try:
            _check(swmm_timeseries_add(_h(self._solver), b))
        except LifecycleError:
            _raise_table_lifecycle(self._solver, "add_timeseries")
        self._solver._bump_generation()
        idx = swmm_table_index(_h(self._solver), b)
        return TimeSeries(self._solver, idx)

    def add_curve(self, str curve_id, int curve_type=0) -> Curve:
        """``curve_type`` is the legacy CurveType integer code; the C
        API accepts 0 for the default.

        Valid in ``BUILDING`` or ``OPENED`` state (i.e. on a Solver after
        ``open()`` but before ``initialize()``/``start()``).
        """
        cdef bytes b = curve_id.encode('utf-8')
        cdef int idx
        try:
            _check(swmm_curve_add(_h(self._solver), b, curve_type))
        except LifecycleError:
            _raise_table_lifecycle(self._solver, "add_curve")
        self._solver._bump_generation()
        idx = swmm_table_index(_h(self._solver), b)
        return Curve(self._solver, idx)

    # ---- Internal -----------------------------------------------

    def _wrap(self, int idx):
        # No type-discriminator entry-point on the C side today; we hand back
        # the generic _PointTable which behaves correctly for both. Callers
        # that want the typed view can construct ``TimeSeries(solver, idx)``
        # or ``Curve(solver, idx)`` explicitly.
        return _PointTable(self._solver, idx)

    def as_timeseries(self, key) -> TimeSeries:
        """Return a :class:`TimeSeries` view of the table identified by *key*."""
        cdef int i = _resolve_table(self._solver, key)
        return TimeSeries(self._solver, i)

    def as_curve(self, key) -> Curve:
        """Return a :class:`Curve` view of the table identified by *key*."""
        cdef int i = _resolve_table(self._solver, key)
        return Curve(self._solver, i)

    def __repr__(self) -> str:
        try:
            return f"<Tables n={len(self)}>"
        except Exception:
            return "<Tables (engine closed)>"


# =============================================================================
# Patterns
# =============================================================================

cdef class Pattern:
    """One ``[PATTERNS]`` entry."""
    cdef object _solver
    cdef int _index

    def __init__(self, solver, int index):
        self._solver = solver
        self._index = index

    @property
    def index(self) -> int:
        """The pattern's zero-based index within L{Patterns}.

        @rtype: int
        """
        return self._index

    @property
    def id(self) -> str:
        """The pattern's string identifier (from the INP C{[PATTERNS]} section).

        @rtype: str
        """
        cdef const char* raw = swmm_pattern_id(_h(self._solver), self._index)
        return raw.decode('utf-8') if raw != NULL else ""

    @property
    def solver(self):
        """The parent L{Solver}."""
        return self._solver

    @property
    def type(self):
        """The pattern's type as a L{PatternType} (MONTHLY/DAILY/HOURLY/WEEKEND).

        @rtype: L{PatternType}
        """
        cdef int v = 0
        _check(swmm_pattern_get_type(_h(self._solver), self._index, &v))
        return PatternType(v)

    @property
    def factors(self):
        """The pattern's multiplier factors as a list of floats.

        The length depends on L{type}: 12 (monthly), 7 (daily), 24 (hourly),
        or 24 (weekend).

        @rtype: list[float]
        """
        cdef int n = 0
        _check(swmm_pattern_get_factor_count(_h(self._solver), self._index, &n))
        cdef double v = 0.0
        out = []
        cdef int i
        for i in range(n):
            _check(swmm_pattern_get_factor(_h(self._solver), self._index, i, &v))
            out.append(v)
        return out

    def set_factors(self, values, type=PatternType.HOURLY) -> None:
        """Replace the pattern factors.

        @param values: Sequence of multiplier factors. Length must be
            12 (monthly), 7 (daily), 24 (hourly), or 24 (weekend).
        @param type: Ignored placeholder kept for backward compatibility;
            the pattern type is fixed at creation.
        """
        cdef np.ndarray[double, ndim=1] arr = np.ascontiguousarray(
            values, dtype=np.float64)
        cdef int n = arr.shape[0]
        _check(swmm_pattern_set_factors(
            _h(self._solver), self._index, <const double*>arr.data, n))

    def __repr__(self) -> str:
        return f"<Pattern index={self._index}>"


cdef class Patterns:
    """Indexable, iterable collection of L{Pattern} wrappers.

    Reachable as C{solver.tables.patterns}. Items are addressed by integer
    index or by string id.
    """

    cdef object _solver

    def __init__(self, solver):
        self._solver = solver

    def __len__(self) -> int:
        return swmm_pattern_count(_h(self._solver))

    def __iter__(self):
        cdef int n = swmm_pattern_count(_h(self._solver))
        for i in range(n):
            yield Pattern(self._solver, i)

    def get_index(self, str pattern_id) -> int:
        """Resolve a pattern's zero-based index from its string id.

        @param pattern_id: The pattern's string identifier.
        @return: Zero-based index.
        @rtype: int
        @raise KeyError: If no pattern has that id.
        """
        cdef bytes b = pattern_id.encode('utf-8')
        cdef int i = swmm_pattern_index(_h(self._solver), b)
        if i < 0:
            raise ElementNotFoundError(pattern_id)
        return i

    def __getitem__(self, key):
        cdef int idx
        cdef int n = len(self)
        if isinstance(key, str):
            idx = self.get_index(key)
        else:
            idx = key
            if idx < 0:
                idx += n
            if not 0 <= idx < n:
                raise IndexError(key)
        return Pattern(self._solver, idx)

    def __contains__(self, key) -> bool:
        try:
            self[key]
            return True
        except (KeyError, IndexError):
            return False

    def add(self, str pattern_id, type=PatternType.HOURLY) -> Pattern:
        """Append a new time pattern and return its wrapper.

        Valid in ``BUILDING`` or ``OPENED`` state (i.e. on a Solver after
        ``open()`` but before ``initialize()``/``start()``).

        @param pattern_id: Unique identifier for the new pattern.
        @param type: The L{PatternType} (defaults to HOURLY).
        @rtype: L{Pattern}
        """
        cdef bytes b = pattern_id.encode('utf-8')
        try:
            _check(swmm_pattern_add(_h(self._solver), b, int(type)))
        except LifecycleError:
            _raise_table_lifecycle(self._solver, "patterns.add")
        self._solver._bump_generation()
        # Newly-added pattern is the last one.
        return Pattern(self._solver, swmm_pattern_count(_h(self._solver)) - 1)

    def remove(self, key) -> None:
        """Remove a pattern (by index or id), clearing any reference sites.

        @param key: Integer index or string id of the pattern to remove.
        """
        cdef int idx = self.get_index(key) if isinstance(key, str) else key
        _check(swmm_pattern_remove(_h(self._solver), idx))
        self._solver._bump_generation()

    def rename(self, key, str new_id) -> None:
        """Rename a pattern, updating every stored reference to it.

        @param key: Integer index or string id of the pattern to rename.
        @param new_id: The new identifier.
        """
        cdef int idx = self.get_index(key) if isinstance(key, str) else key
        cdef bytes b = new_id.encode('utf-8')
        _check(swmm_pattern_rename(_h(self._solver), idx, b))
        self._solver._bump_generation()

    def __repr__(self) -> str:
        try:
            return f"<Patterns n={len(self)}>"
        except Exception:
            return "<Patterns (engine closed)>"


cdef extern from "openswmm/engine/openswmm_tables.h":
    int swmm_timeseries_get_relative_info(SWMM_Engine, int, int*, double*)
    int swmm_timeseries_set_relative_info(SWMM_Engine, int, int, double)
    int swmm_timeseries_get_quantity(SWMM_Engine, int, int*)

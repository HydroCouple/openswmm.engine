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
2D Surface Routing
==================

:author: Caleb Buahin
:copyright: Copyright (c) 2026 Caleb Buahin
:license: Apache-2.0

Cython wrapper for the 2D surface routing C API.

The :class:`Surface2D` class wraps the C functions declared in
``openswmm_2d.h`` and supports NumPy arrays for bulk data access. The
2D module is optional and is only available when the package is built
with ``OPENSWMM_BUILD_2D=ON``.
"""

cimport numpy as np
import numpy as np
from libc.stdint cimport uintptr_t
from libc.stdlib cimport calloc, free
from libc.string cimport memcpy

from collections import namedtuple
from collections.abc import Mapping, MutableMapping

from ._2d cimport *
from ._enums import (SurfaceForcingMode, ForcingPersist, SurfaceBoundaryType,
                     SurfaceInfilMethod, SurfaceInfilDest, NodeCoupling2DType)


from ._common cimport (_check, _read_engine_index_string, _TextBufs, _tb_open,
                       _tb_retry, _tb_str, _tb_close)
from ._common cimport SWMM_Engine, swmm_gage_index, swmm_subcatch_index, SWMM_NodeCoupling2DParam, swmm_node_validate_2d_coupling, swmm_node_replace_2d_coupling, swmm_node_count
from ._access import resolve_owner
from ._exceptions import StaleObjectError, raise_for_code

#: An authored [2D_INITIAL_QUALITY] row; scope 0 = '*', 1 = TAG, 2 = CELL (0-based).
InitialQuality2D = namedtuple('InitialQuality2D', 'scope tag cell species conc')
#: The cells around the mesh hole holding one outline; hole -1 = in no hole, -2 = no usable shape.
HoleCells2D = namedtuple('HoleCells2D', 'hole perimeter cells fractions')
#: An authored [2D_BOUNDARY_QUALITY] row: inflow concentration through a boundary edge.
BoundaryQuality2D = namedtuple('BoundaryQuality2D', 'cell edge species conc')


cdef object _surface_owner_indices(object rows):
    from operator import index
    values = [index(row) for row in rows]
    if any(value < 0 or value > 2147483647 for value in values):
        raise ValueError("Ownership indices must be nonnegative C integers")
    # Empty proposals pass NULL to the native API.
    return np.asarray(values, dtype=np.intc) if values else np.zeros(0, dtype=np.intc)


cdef class Surface2D:
    """Read/write interface to the optional 2D surface routing module.

    The module solves the depth-averaged shallow-water equations on an
    unstructured mixed-cell mesh and is integrated in time with the
    explicit local-inertial finite-volume marcher. Two-way coupling with
    the 1D drainage network is supported per-vertex and per-triangle.

    Views retain their engine owner and raise C{StaleObjectError} after
    close, destroy, or structural edits. Use C{solver.surface2d}.
    """

    cdef object _owner
    cdef long long _generation
    cdef object _groundwater
    cdef object _infiltration
    cdef object _rainfall_tags

    def __cinit__(self, owner):
        self._owner = resolve_owner(owner)
        self._generation = self._owner.generation
        self._infiltration = None
        self._rainfall_tags = None
        self._groundwater = None

    @property
    def quality(self):
        """Surface land-use coverages, initial loadings, curb lengths and buildup."""
        self._h()
        from ._surface_quality import SurfaceQuality
        return SurfaceQuality(self._owner)

    def get_rainfall_bulk(self):
        """Current rainfall rate per cell, m/s. Returns an owned float64 array."""
        cdef int n = 0
        _check(swmm_2d_cell_count(self._h(), &n))
        cdef double[::1] values = np.zeros(max(n, 1), dtype=np.float64)
        cdef void* h = self._h()
        cdef int rc
        with self._owner._operation(<size_t>h):
            with nogil:
                rc = swmm_2d_get_rainfall_bulk(h, &values[0])
        _check(rc)
        return np.asarray(values)[:n]

    def get_surface_owners(self):
        """Authored SUBCATCH UNIFORM ownership records as zero-based source indices."""
        cdef int count = 0
        cdef void* h = self._h()
        _check(swmm_surface_owner_get(h, NULL, 0, &count))
        cdef int[::1] rows = np.zeros(max(count, 1), dtype=np.intc)
        _check(swmm_surface_owner_get(h, &rows[0], count, &count))
        return np.asarray(rows)[:count]

    def preview_surface_owners(self, rows=None):
        """Review stored (None) or proposed source indices without changing the model.

        Returns objects, shares, mesh_weather_area (m2), valid, token and
        diagnostics. Requires editing state; reviewed records do not activate
        recharge. Native diagnostic text is limited to 16383 UTF-8 bytes.
        """
        cdef int[::1] proposed = np.zeros(1, dtype=np.intc)
        cdef int count = -1
        if rows is not None:
            proposed = _surface_owner_indices(rows)
            count = len(proposed)
        cdef void* h = self._h()
        cdef int on = 0, sn = 0, an = 0, valid = 0, rc
        cdef int oc, sc, ac
        cdef char token[17]
        cdef char diagnostics[16384]
        cdef SWMM_SurfaceOwnerObject* objects = NULL
        cdef SWMM_SurfaceOwnerShare* shares = NULL
        cdef double[::1] areas
        try:
            with self._owner._operation(<size_t>h):
                with nogil:
                    rc = swmm_surface_owner_preview(h, &proposed[0] if count else NULL, count,
                        NULL, 0, &on, NULL, 0, &sn, NULL, 0, &an, &valid,
                        token, 17, diagnostics, 16384, NULL, NULL)
                _check(rc)
                oc, sc, ac = on, sn, an
                objects = <SWMM_SurfaceOwnerObject*>calloc(max(oc, 1), sizeof(SWMM_SurfaceOwnerObject))
                shares = <SWMM_SurfaceOwnerShare*>calloc(max(sc, 1), sizeof(SWMM_SurfaceOwnerShare))
                if objects == NULL or shares == NULL:
                    raise MemoryError()
                areas = np.zeros(max(ac, 1), dtype=np.float64)
                with nogil:
                    rc = swmm_surface_owner_preview(h, &proposed[0] if count else NULL, count,
                        objects, oc, &on, shares, sc, &sn, &areas[0], ac, &an, &valid,
                        token, 17, diagnostics, 16384, NULL, NULL)
                _check(rc)
            result_objects = []
            for i in range(on):
                result_objects.append(dict(subcatch=objects[i].subcatch,
                    reviewed=bool(objects[i].reviewed), lumped=bool(objects[i].lumped), status=objects[i].status,
                    name=objects[i].name.decode('utf-8', 'replace'), tag=objects[i].tag.decode('utf-8', 'replace'),
                    reason=objects[i].reason.decode('utf-8', 'replace'),
                    declared_area=objects[i].declared_area, polygon_area=objects[i].polygon_area,
                    lid_area=objects[i].lid_area, pervious_area=objects[i].pervious_area,
                    impervious_area=objects[i].impervious_area, native_lid_area=objects[i].native_lid_area,
                    inside_area=objects[i].inside_area, outside_area=objects[i].outside_area))
            result_shares = [dict(subcatch=shares[i].subcatch, cell=shares[i].cell,
                weather_area=shares[i].weather_area, pervious_area=shares[i].pervious_area,
                impervious_area=shares[i].impervious_area, lid_area=shares[i].lid_area,
                native_lid_area=shares[i].native_lid_area) for i in range(sn)]
            return dict(objects=result_objects, shares=result_shares,
                mesh_weather_area=np.asarray(areas)[:an], valid=bool(valid),
                token=token.decode('ascii'), diagnostics=diagnostics.decode('utf-8', 'replace'))
        finally:
            free(objects)
            free(shares)

    def replace_surface_owners(self, rows, str expected_token):
        """Atomically replace ownership using the latest preview token; [] clears it.

        Stale tokens or invalid proposals leave the authored records unchanged.
        """
        cdef int[::1] proposed = _surface_owner_indices(rows)
        cdef int count = len(proposed), rc
        cdef bytes token_bytes = expected_token.encode('ascii')
        if b"\0" in token_bytes:
            raise ValueError("Ownership tokens cannot contain NUL")
        cdef const char* token = token_bytes
        cdef char diagnostics[16384]
        cdef void* h = self._h()
        diagnostics[0] = 0
        with self._owner._operation(<size_t>h):
            with nogil:
                rc = swmm_surface_owner_replace(h, &proposed[0] if count else NULL, count,
                                                token, diagnostics, 16384)
        if rc and diagnostics[0]:
            raise_for_code(rc, diagnostics.decode('utf-8', 'replace'))
        _check(rc)

    def get_report_rainfall_bulk(self, double report_date):
        """Rainfall at an absolute SWMM DateTime (decimal days), in SI m/s.

        Uses saved-report time selection rather than the routing-window mean.
        """
        cdef int n = 0, rc
        cdef void* h = self._h()
        _check(swmm_2d_cell_count(h, &n))
        cdef double[::1] values = np.zeros(max(n, 1), dtype=np.float64)
        with self._owner._operation(<size_t>h):
            with nogil:
                rc = swmm_2d_get_report_rainfall_bulk(h, report_date, &values[0])
        _check(rc)
        return np.asarray(values)[:n]

    def get_rain_volume_bulk(self):
        """Cumulative rain volume per cell, m³. Returns an owned float64 array."""
        cdef int n = 0
        _check(swmm_2d_cell_count(self._h(), &n))
        cdef double[::1] values = np.zeros(max(n, 1), dtype=np.float64)
        cdef void* h = self._h()
        cdef int rc
        with self._owner._operation(<size_t>h):
            with nogil:
                rc = swmm_2d_get_rain_volume_bulk(h, &values[0])
        _check(rc)
        return np.asarray(values)[:n]

    def get_coupling_volume_bulk(self):
        """Cumulative signed coupling volume, m³; positive from 1D to 2D. Returns an owned float64 array."""
        cdef int n = 0
        _check(swmm_2d_cell_count(self._h(), &n))
        cdef double[::1] values = np.zeros(max(n, 1), dtype=np.float64)
        cdef void* h = self._h()
        cdef int rc
        with self._owner._operation(<size_t>h):
            with nogil:
                rc = swmm_2d_get_coupling_volume_bulk(h, &values[0])
        _check(rc)
        return np.asarray(values)[:n]

    def get_node_spill_withheld_bulk(self):
        """Per node, the 1D-to-2D spill volume the per-routing-step pond budget withheld so far, m³ (0 for a node that is not coupled). Returns an owned float64 array."""
        cdef int n = swmm_node_count(<SWMM_Engine>self._h())
        cdef double[::1] values = np.zeros(max(n, 1), dtype=np.float64)
        cdef void* h = self._h()
        cdef int rc
        with self._owner._operation(<size_t>h):
            with nogil:
                rc = swmm_2d_get_node_spill_withheld_bulk(h, &values[0])
        _check(rc)
        return np.asarray(values)[:n]

    def rainfall_weights(self, int cell):
        """Return (method, gage indices, weights) as owned snapshots.

        Method: 0 natural neighbour, 1 IDW, 2 nearest, 3 the cell's
        C{[2D_RAINFALL]} row (weight = its factor), -1 not applicable.
        """
        cdef int method = -1
        cdef int count = 0
        cdef void* h = self._h()
        _check(swmm_2d_get_rainfall_weights(h, cell, &method, NULL, NULL, 0, &count))
        cdef int[::1] indices = np.zeros(max(count, 1), dtype=np.intc)
        cdef double[::1] weights = np.zeros(max(count, 1), dtype=np.float64)
        if count:
            _check(swmm_2d_get_rainfall_weights(h, cell, &method, &indices[0], &weights[0], count, &count))
        return method, np.asarray(indices)[:count], np.asarray(weights)[:count]

    @staticmethod
    def output_variables():
        """Supported 2D output variable names in native order."""
        return tuple(swmm_2d_output_variable_name(i).decode('utf-8')
                     for i in range(swmm_2d_output_variable_count()))

    @staticmethod
    def output_variable_mask(str text):
        """Parse DEFAULT/MINIMAL/ALL or a native variable list into a mask."""
        cdef bytes encoded = text.encode('utf-8')
        cdef unsigned mask = swmm_2d_output_variable_mask(encoded)
        if not mask:
            raise ValueError("Invalid or empty 2D output variable selection")
        return mask

    @staticmethod
    def output_variable_text(unsigned mask):
        """Return canonical variable text for a mask."""
        cdef const char* text = swmm_2d_output_variable_text(mask)
        return text.decode('utf-8') if text != NULL else ''

    @property
    def snow(self):
        """Shared named snowpacks, cell assignments and accepted snapshots (SI)."""
        self._h()
        from ._snow2d import MeshSnow
        return MeshSnow(self._owner)

    @property
    def groundwater(self):
        """Two-zone aquifer authoring and runtime snapshots."""
        self._h()
        from ._groundwater import Groundwater
        if self._groundwater is None:
            self._groundwater = Groundwater(self._owner)
        return self._groundwater

    @property
    def sources(self):
        """Runtime external sources and cumulative accepted-transfer receipts."""
        self._h()
        from ._coupling import DomainSources
        return DomainSources(self._owner, 'surface')

    def set_head_boundary(self, int cell, int edge, double head_m, concentrations=None):
        self.sources.set_boundary(cell,edge,1,head_m,concentrations)

    def set_flow_boundary(self, int cell, int edge, double flow_m3_s, concentrations=None):
        """Total outward m³/s, with inflow quality; overrides authored series."""
        self.sources.set_boundary(cell,edge,2,flow_m3_s,concentrations)

    def clear_boundary(self, int cell, int edge):
        self.clear_edge_bc(cell,edge)

    def boundary_flow(self, int cell, int edge):
        """Last published window-mean outward flow in total m³/s."""
        self.get_edge_bc_type(cell,edge)  # native cell/perimeter index validation
        return self.get_edge_flux_bulk()[cell*self.edge_stride+edge]

    def boundary_receipt(self, int cell, int edge):
        """Applied boundary transfer, positive inward, including advective heat."""
        return self.sources.boundary_receipt(cell,edge)

    def species_ledger(self, species):
        return self.sources.species_ledger(species)

    def set_water_source(self, cells, flow_m3_s, **kwargs):
        self.sources.set_source(cells, flow_m3_s, **kwargs)

    def set_heat_source(self, cells, heat_w, *, source_id='heat', until_seconds=None):
        self.sources.set_source(cells, heat_w=heat_w, source_id=source_id, until_seconds=until_seconds)

    def set_species_source(self, cells, species_rates, *, source_id='species', until_seconds=None):
        self.sources.set_source(cells, species_rates=species_rates, source_id=source_id, until_seconds=until_seconds)

    def clear_source(self, source_id='external', cell=None):
        self.sources.clear_source(source_id,cell)

    def source_receipt(self, source_id='external', cell=0):
        return self.sources.source_receipt(source_id, cell)

    def _is_current(self):
        return self._generation == self._owner.generation

    cdef void* _h(self) except NULL:
        if not self._is_current():
            raise StaleObjectError("2D view was invalidated; reacquire solver.surface2d")
        return <void*><uintptr_t>self._owner.handle

    # ====================================================================
    # Mesh definition - status
    # ====================================================================

    @property
    def is_active(self) -> bool:
        """C{True} if the 2D module is active for this simulation.

        @return: Activation flag.
        @rtype: bool
        @raise EngineError: If the C API call fails.
        """
        cdef int active = 0
        _check(swmm_2d_is_active(self._h(), &active))
        return bool(active)

    # ====================================================================
    # Mesh definition - geometry
    # ====================================================================

    def set_results_file(self, path: str) -> None:
        """Bind a fresh absolute HDF5 destination on an executable OPENED model.

        Creates no file. Start creates it exclusively; an existing destination
        is refused. Metadata-only and initialized/running handles are refused.
        Other output channels retain their configured destinations.
        """
        cdef bytes encoded = path.encode('utf-8')
        _check(swmm_2d_set_results_file(self._h(), encoded))

    def prepare_for_edit(self) -> None:
        """Make the parsed 2D mesh editable without a full ``initialize()``.

        Mesh-edit setters (vertex Z, triangle Manning's *n*, triangle/vertex
        tags, vertex→node coupling) work as soon as the mesh is parsed, but
        per-edge boundary-condition and conveyance edits additionally need the
        authored ``[2D_BOUNDARY_CONDITIONS]`` / ``[2D_EDGE_CONVEYANCE]`` rows
        drained into live storage first. Call this once before editing those
        so the changes take effect and are written on save. No-op when the
        engine is already initialized/drained.

        @raise EngineError: If no 2D mesh is present.
        """
        _check(swmm_2d_prepare_for_edit(self._h()))

    @property
    def geometry_scale_to_si(self) -> float:
        """Multiply current mesh coordinates by this factor to obtain metres."""
        cdef double scale = 0
        _check(swmm_2d_geometry_scale_to_si(self._h(), &scale))
        return scale

    @property
    def n_vertices(self) -> int:
        """Number of mesh vertices.

        @return: Vertex count.
        @rtype: int
        @raise EngineError: If the C API call fails.
        """
        cdef int count = 0
        _check(swmm_2d_vertex_count(self._h(), &count))
        return count

    @property
    def n_triangles(self) -> int:
        """Number of mesh cells (triangles + quads; historical name).

        @return: Cell count.
        @rtype: int
        @raise EngineError: If the C API call fails.
        """
        cdef int count = 0
        _check(swmm_2d_triangle_count(self._h(), &count))
        return count

    @property
    def n_cells(self) -> int:
        """Number of mesh cells (triangles + quads)."""
        cdef int count = 0
        _check(swmm_2d_cell_count(self._h(), &count))
        return count

    @property
    def n_quads(self) -> int:
        """Number of quadrilateral cells (0 for an all-triangle mesh)."""
        cdef int count = 0
        _check(swmm_2d_quad_count(self._h(), &count))
        return count

    @property
    def edge_stride(self) -> int:
        """Edge slots per cell row in the bulk edge arrays: 3 for an
        all-triangle mesh (historical C{[tri*3 + localEdge]} layout), 4 once
        the mesh holds any quad (C{[cell*4 + localEdge]})."""
        cdef int stride = 3
        _check(swmm_2d_edge_stride(self._h(), &stride))
        return stride

    def get_cell_vertex_count(self, int idx) -> int:
        """Vertices (== edges) of a cell: 3 or 4."""
        cdef int nv = 0
        _check(swmm_2d_cell_vertex_count(self._h(), idx, &nv))
        return nv

    def get_cell_vertices(self, int idx):
        """Vertex indices of any cell as a tuple of length 3 or 4.
        Local edge k has endpoints v[(k+1)%nv], v[(k+2)%nv]."""
        cdef int v[4]
        cdef int nv = 0
        _check(swmm_2d_cell_get_vertices(self._h(), idx, v, &nv))
        return tuple(v[k] for k in range(nv))

    def get_cell_neighbours(self, int idx):
        """Neighbour cell across each local edge (-1 = boundary), length 3 or 4."""
        cdef int n[4]
        cdef int nv = 0
        _check(swmm_2d_cell_get_neighbours(self._h(), idx, n, &nv))
        return tuple(n[k] for k in range(nv))

    def get_vertex_coords(self):
        """Return (x, y, z) NumPy arrays for all vertices.

        @return: Tuple C{(x, y, z)}, each of shape C{(n_vertices,)} with
            dtype C{float64}.
        @rtype: tuple
        @raise EngineError: If the C API call fails.
        """
        cdef int n = self.n_vertices
        cdef np.ndarray[double, ndim=1] x = np.empty(n, dtype=np.float64)
        cdef np.ndarray[double, ndim=1] y = np.empty(n, dtype=np.float64)
        cdef np.ndarray[double, ndim=1] z = np.empty(n, dtype=np.float64)
        cdef void* eng = self._h()
        cdef double* px = <double*>x.data
        cdef double* py = <double*>y.data
        cdef double* pz = <double*>z.data
        cdef int err
        with self._owner._operation(<uintptr_t>eng):
            with nogil:
                err = swmm_2d_vertex_get_xyz_bulk(eng, px, py, pz)
        _check(err)
        return x, y, z

    def set_vertex_z(self, int idx, double z) -> None:
        """Set the ground elevation of a mesh vertex.

        Updates derived geometry for every triangle incident to this
        vertex (centroid Z, per-edge midpoint Z). XY-derived fields are
        unaffected. When called during a running simulation, solver
        state (head, depth) is intentionally not rewritten — the implied
        depth = head - bed therefore changes by the same amount as bed.

        @param idx: Vertex index (0-based).
        @type idx: int
        @param z: New ground elevation (project vertical units).
        @type z: float
        @raise EngineError: If the C API call fails.
        """
        _check(swmm_2d_set_vertex_z(self._h(), idx, z))

    def set_vertex_z_bulk(self, z) -> None:
        """Set EVERY vertex ground elevation in one call.

        Equivalent to calling :meth:`set_vertex_z` for each vertex in turn —
        the dependent geometry (centroid Z, per-edge midpoint Z) ends up
        bitwise identical — but the whole mesh is rescanned once instead of
        once per vertex, so this is C{O(n_vertices + n_triangles)} rather than
        C{O(n_vertices * n_triangles)}. Editors rewriting a whole mesh should
        prefer it. XY-derived fields are unaffected, and solver state (head,
        depth) is not rewritten when the engine is running.

        @param z: Sequence or NumPy array of C{n_vertices} ground elevations
            (project vertical units), indexed by vertex.
        @type z: collections.abc.Sequence or np.ndarray
        @raise ValueError: If C{len(z)} does not equal L{n_vertices}.
        @raise EngineError: If the C API call fails.
        """
        cdef np.ndarray[double, ndim=1] arr = np.ascontiguousarray(
            z, dtype=np.float64).reshape(-1)
        cdef int n = <int>arr.shape[0]
        cdef int expected = self.n_vertices
        if n != expected:
            raise ValueError(
                f"set_vertex_z_bulk expects one Z per vertex: got {n}, "
                f"mesh has {expected}")
        cdef void* eng = self._h()
        cdef const double* p = <const double*>arr.data
        cdef int err
        with self._owner._operation(<uintptr_t>eng):
            with nogil:
                err = swmm_2d_set_vertex_z_bulk(eng, p, n)
        _check(err)

    def get_vertex_xyz(self, int idx):
        """Return the C{(x, y, z)} coordinates of one mesh vertex.

        Scalar counterpart to :meth:`get_vertex_coords` (which returns
        whole-mesh arrays). Values are in project coordinate/vertical units.

        @param idx: Vertex index (0-based).
        @type idx: int
        @return: C{(x, y, z)}.
        @rtype: tuple[float, float, float]
        @raise EngineError: If the C API call fails.
        """
        cdef double x = 0.0, y = 0.0, z = 0.0
        _check(swmm_2d_vertex_get_xyz(self._h(), idx, &x, &y, &z))
        return (x, y, z)

    def get_vertex_head(self, int idx) -> float:
        """Return the water-surface head at one mesh vertex.

        Scalar counterpart to :meth:`get_heads`. Value is in project
        vertical units.

        @param idx: Vertex index (0-based).
        @type idx: int
        @return: Head at the vertex.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double head = 0.0
        _check(swmm_2d_vertex_get_head(self._h(), idx, &head))
        return head

    def get_vertex_tag(self, int idx) -> str:
        """Return the descriptive tag of a vertex (C{[2D_VERTICES]} TAG).

        Distinct from the 1D<->2D coupling node (see
        :meth:`get_vertex_coupled_node`).

        @param idx: Vertex index (0-based).
        @type idx: int
        @return: The tag string; empty when the vertex has no tag.
        @rtype: str
        @raise EngineError: If the C API call fails.
        """
        return _read_engine_index_string(self._h(), idx, swmm_2d_get_vertex_tag)

    def set_vertex_tag(self, int idx, str tag) -> None:
        """Set the descriptive tag of a vertex (C{[2D_VERTICES]} TAG).

        @param idx: Vertex index (0-based).
        @type idx: int
        @param tag: New tag; an empty string clears it.
        @type tag: str
        @raise EngineError: If the C API rejects the assignment.
        """
        cdef bytes b = (tag or "").encode('utf-8')
        _check(swmm_2d_set_vertex_tag(self._h(), idx, b))

    def get_triangle_vertices(self, int idx):
        """Return the (v0, v1, v2) vertex indices for a triangle.

        @param idx: Triangle index.
        @type idx: int
        @return: Tuple of three vertex indices.
        @rtype: tuple
        @raise EngineError: If the C API call fails.
        """
        cdef int v0, v1, v2
        _check(swmm_2d_triangle_get_vertices(self._h(), idx, &v0, &v1, &v2))
        return v0, v1, v2

    def get_triangle_area(self, int idx) -> float:
        """Return the area of a triangle.

        @param idx: Triangle index.
        @type idx: int
        @return: Triangle area in project units squared.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double area
        _check(swmm_2d_triangle_get_area(self._h(), idx, &area))
        return area

    def get_triangle_centroid(self, int idx):
        """Return the (cx, cy, cz) centroid coordinates for a triangle.

        @param idx: Triangle index.
        @type idx: int
        @return: Tuple C{(cx, cy, cz)} centroid coordinates.
        @rtype: tuple
        @raise EngineError: If the C API call fails.
        """
        cdef double cx, cy, cz
        _check(swmm_2d_triangle_get_centroid(self._h(), idx, &cx, &cy, &cz))
        return cx, cy, cz

    def get_triangle_mannings(self, int idx) -> float:
        """Return Manning's M{n} for a triangle.

        @param idx: Triangle index.
        @type idx: int
        @return: Manning's M{n} roughness.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double n
        _check(swmm_2d_triangle_get_mannings(self._h(), idx, &n))
        return n

    def set_triangle_mannings(self, int idx, double n) -> None:
        """Set Manning's M{n} for a triangle.

        Persists in the C{MANNINGS_N} column of C{[2D_TRIANGLES]} on save.

        @param idx: Triangle index (0-based).
        @type idx: int
        @param n: New Manning's roughness; must be strictly positive.
        @type n: float
        @raise EngineError: If the C API rejects the value (e.g. C{n <= 0}).
        """
        _check(swmm_2d_set_triangle_mannings(self._h(), idx, n))

    def get_triangle_init_depth(self, int idx) -> float:
        """Return the initial water depth of a triangle.

        The value is in B{mesh length units} — feet on a US-C{FLOW_UNITS}
        project, metres on SI or on a mesh file that declared
        C{;; UNITS: SI (m)} — the same convention as the vertex Z column.

        @param idx: Triangle index (0-based).
        @type idx: int
        @return: Initial depth; C{0.0} means the triangle starts dry.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double d
        _check(swmm_2d_triangle_get_init_depth(self._h(), idx, &d))
        return d

    def set_triangle_init_depth(self, int idx, double depth) -> None:
        """Set the initial water depth of a triangle.

        Applied to the solver state when the 2D surface initializes, and
        persisted in the C{INIT_DEPTH} column of C{[2D_TRIANGLES]} on save.

        @param idx: Triangle index (0-based).
        @type idx: int
        @param depth: Initial depth in mesh length units; must be M{>= 0}.
        @type depth: float
        @raise EngineError: If the C API rejects the value (e.g. negative).
        """
        _check(swmm_2d_set_triangle_init_depth(self._h(), idx, depth))

    def get_triangle_init_hgl(self, int idx) -> float:
        """Return a cell's prescribed initial water-surface elevation.

        The value is an absolute elevation in B{mesh length units} on the
        vertex Z datum.

        @param idx: Cell index (0-based; triangles then quads).
        @type idx: int
        @return: Prescribed elevation, or C{nan} when none is set and the
            cell starts from its initial depth.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double h
        _check(swmm_2d_triangle_get_init_hgl(self._h(), idx, &h))
        return h

    def set_triangle_init_hgl(self, int idx, double hgl) -> None:
        """Prescribe a cell's initial water-surface elevation.

        An alternative to the initial depth: while set it overrides the
        cell's C{INIT_DEPTH}. When the 2D surface initializes the elevation
        is converted to water volume and clamped at the cell invert, so an
        elevation at or below the bed starts the cell dry. Persisted in
        C{[2D_INITIAL_HGL]} on save.

        @param idx: Cell index (0-based; triangles then quads).
        @type idx: int
        @param hgl: Elevation in mesh length units on the vertex Z datum,
            or C{nan} to clear the prescription.
        @type hgl: float
        @raise EngineError: If the C API rejects the value (infinite).
        """
        _check(swmm_2d_set_triangle_init_hgl(self._h(), idx, hgl))

    def get_triangle_init_velocity(self, int idx):
        """Return the C{(u, v)} initial velocity of a triangle.

        @param idx: Triangle index (0-based).
        @type idx: int
        @return: Tuple C{(u, v)} in m/s; C{(0.0, 0.0)} when at rest.
        @rtype: tuple
        @raise EngineError: If the C API call fails.
        """
        cdef double u, v
        _check(swmm_2d_triangle_get_init_velocity(self._h(), idx, &u, &v))
        return u, v

    def set_triangle_init_velocity(self, int idx, double u, double v) -> None:
        """Set the C{(u, v)} initial velocity of a triangle.

        Projected onto the explicit marcher's face normals as M{(h*u, h*v)}
        when the 2D surface initializes — at M{t = 0} only; hotstart and
        reinitialize still zero the face momentum. Persisted as sparse
        C{[2D_INITIAL_VELOCITY]} rows on save.

        @param idx: Triangle index (0-based).
        @type idx: int
        @param u: X-component of velocity in m/s; must be finite.
        @type u: float
        @param v: Y-component of velocity in m/s; must be finite.
        @type v: float
        @raise EngineError: If the C API rejects a non-finite value.
        """
        _check(swmm_2d_set_triangle_init_velocity(self._h(), idx, u, v))

    def get_triangle_tag(self, int idx) -> str:
        """Return the descriptive tag of a triangle (C{[2D_TRIANGLES]} TAG).

        @param idx: Triangle index (0-based).
        @type idx: int
        @return: The tag string; empty when the triangle has no tag.
        @rtype: str
        @raise EngineError: If the C API call fails.
        """
        return _read_engine_index_string(self._h(), idx, swmm_2d_get_triangle_tag)

    def set_triangle_tag(self, int idx, str tag) -> None:
        """Set the descriptive tag of a triangle (C{[2D_TRIANGLES]} TAG).

        @param idx: Triangle index (0-based).
        @type idx: int
        @param tag: New tag; an empty string clears it.
        @type tag: str
        @raise EngineError: If the C API rejects the assignment.
        """
        cdef bytes b = (tag or "").encode('utf-8')
        _check(swmm_2d_set_triangle_tag(self._h(), idx, b))

    def get_triangle_neighbours(self, int idx):
        """Return the (n0, n1, n2) neighbour triangle indices.

        @param idx: Triangle index.
        @type idx: int
        @return: Tuple of three neighbour triangle indices; C{-1}
            indicates a boundary edge.
        @rtype: tuple
        @raise EngineError: If the C API call fails.
        """
        cdef int n0, n1, n2
        _check(swmm_2d_triangle_get_neighbours(self._h(), idx, &n0, &n1, &n2))
        return n0, n1, n2

    # ====================================================================
    # Coupling
    # ====================================================================

    @property
    def vertex_coupling_count(self) -> int:
        """Number of vertex-to-node coupling points.

        @return: Coupling count.
        @rtype: int
        @raise EngineError: If the C API call fails.
        """
        cdef int count = 0
        _check(swmm_2d_vertex_coupling_count(self._h(), &count))
        return count

    @property
    def triangle_coupling_count(self) -> int:
        """Number of triangle-to-node coupling points.

        @return: Coupling count.
        @rtype: int
        @raise EngineError: If the C API call fails.
        """
        cdef int count = 0
        _check(swmm_2d_triangle_coupling_count(self._h(), &count))
        return count

    def get_vertex_coupled_node(self, int vertex_idx) -> int:
        """Return the SWMM node index coupled to a vertex.

        @param vertex_idx: Vertex index.
        @type vertex_idx: int
        @return: Node index, or C{-1} if no coupling exists.
        @rtype: int
        @raise EngineError: If the C API call fails.
        """
        cdef int node_idx
        _check(swmm_2d_vertex_get_coupled_node(self._h(), vertex_idx,
                                                 &node_idx))
        return node_idx

    def set_vertex_coupled_node(self, int vertex_idx, str node_name) -> None:
        """Couple a mesh vertex to a 1D SWMM node by name.

        Establishes the per-vertex 1D<->2D exchange point. Pass an empty
        string to clear the coupling. The name is resolved against the 1D
        node registry by the C API.

        @param vertex_idx: Vertex index (0-based).
        @type vertex_idx: int
        @param node_name: Target 1D node id, or C{""} to clear.
        @type node_name: str
        @raise EngineError: If the C API rejects the assignment (e.g. the
            node name does not resolve).
        """
        cdef bytes b = (node_name or "").encode('utf-8')
        _check(swmm_2d_set_vertex_coupled_node(self._h(), vertex_idx, b))

    def get_vertex_coupling_cd(self, int vertex_idx) -> float:
        """Return the coupling discharge coefficient of a vertex.

        Corresponds to the C{[2D_VERTEX_NODE_MAP]} CD column
        (default 0.65).

        @param vertex_idx: Vertex index (0-based).
        @type vertex_idx: int
        @return: Discharge coefficient.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double cd = 0.0
        _check(swmm_2d_get_vertex_coupling_cd(self._h(), vertex_idx, &cd))
        return cd

    def set_vertex_coupling_cd(self, int vertex_idx, double cd) -> None:
        """Set the coupling discharge coefficient of a vertex.

        Corresponds to the C{[2D_VERTEX_NODE_MAP]} CD column and is
        persisted by the C{.inp} writer.

        @param vertex_idx: Vertex index (0-based).
        @type vertex_idx: int
        @param cd: Discharge coefficient; must be > 0.
        @type cd: float
        @raise EngineError: If the C API rejects the value (e.g. a
            non-positive coefficient).
        """
        _check(swmm_2d_set_vertex_coupling_cd(self._h(), vertex_idx, cd))

    def get_vertex_coupling_area(self, int vertex_idx) -> float:
        """Return the coupling exchange area of a vertex.

        Corresponds to the C{[2D_VERTEX_NODE_MAP]} AREA column in m^2
        (default 1.0).

        @param vertex_idx: Vertex index (0-based).
        @type vertex_idx: int
        @return: Exchange area in m^2.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double area = 0.0
        _check(swmm_2d_get_vertex_coupling_area(self._h(), vertex_idx,
                                                  &area))
        return area

    def set_vertex_coupling_area(self, int vertex_idx, double area) -> None:
        """Set the coupling exchange area of a vertex.

        Corresponds to the C{[2D_VERTEX_NODE_MAP]} AREA column (m^2) and
        is persisted by the C{.inp} writer.

        @param vertex_idx: Vertex index (0-based).
        @type vertex_idx: int
        @param area: Exchange area in m^2; must be > 0.
        @type area: float
        @raise EngineError: If the C API rejects the value (e.g. a
            non-positive area).
        """
        _check(swmm_2d_set_vertex_coupling_area(self._h(), vertex_idx,
                                                  area))

    def get_triangle_coupled_node(self, int tri_idx) -> int:
        """Return the SWMM node index coupled to a triangle.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @return: Node index, or C{-1} if no coupling exists.
        @rtype: int
        @raise EngineError: If the C API call fails.
        """
        cdef int node_idx
        _check(swmm_2d_triangle_get_coupled_node(self._h(), tri_idx,
                                                    &node_idx))
        return node_idx

    def add_triangle_coupling(self, int tri_idx, str node_name,
                              double cd, double area) -> None:
        """Append one node->cell coupling row for a triangle.

        Corresponds to the C{[2D_TRIANGLE_NODE_MAP]} repeated-row form. A
        triangle may carry several coupling rows (one per node), so this
        APPENDS rather than overwrites (contrast
        L{set_vertex_coupled_node}). The node name is stored verbatim and
        resolved against the current model; the C{.inp} writer emits one
        row per coupling.

        @param tri_idx: Triangle index (0-based).
        @type tri_idx: int
        @param node_name: Target 1D node id; must be non-empty.
        @type node_name: str
        @param cd: Discharge coefficient; must be > 0, or NaN for a row
            that does not author one (C{[2D_OPTIONS] COUPLING_CD} applies).
        @type cd: float
        @param area: Effective exchange area in mesh length units^2; must
            be > 0, or NaN for a row that does not author one (the node's
            2D coupling structure applies).
        @type area: float
        @raise EngineError: If the C API rejects the row (bad triangle
            index, empty name, or a non-positive cd/area).
        """
        cdef bytes b = (node_name or "").encode('utf-8')
        _check(swmm_2d_add_triangle_coupling(self._h(), tri_idx, b,
                                              cd, area))

    def clear_triangle_couplings(self) -> None:
        """Remove every authored node->cell coupling row (all triangles).

        Also clears the legacy per-triangle mirror (coupled node, CD and
        AREA back to defaults). Vertex couplings are untouched.

        @raise EngineError: If the C API call fails.
        """
        _check(swmm_2d_clear_triangle_couplings(self._h()))

    cdef int _subcatch(self, object subcatch) except -1:
        """Index of a subcatchment given by index or ID."""
        cdef bytes name
        cdef int i
        if not isinstance(subcatch, str):
            return int(subcatch)
        name = subcatch.encode("utf-8")
        i = swmm_subcatch_index(self._h(), name)
        if i < 0:
            raise KeyError(subcatch)
        return i

    def set_subcatch_cells(self, subcatch, cells=None, fractions=None) -> None:
        """Send a subcatchment's runoff straight to mesh cells, replacing its outlet.

        Writes C{[2D_SUBCATCHMENT_CELL_MAP]} rows and the outlet C{*}. Built
        for roofs: a building is a hole in the mesh and its roof drains to the
        cells around the hole.

        @param subcatch: Subcatchment index or ID.
        @type subcatch: int | str
        @param cells: Receiving cells, or C{None} for the automatic row: the
            cells around the hole holding the subcatchment's polygon, shared
            by edge length and found when the solver initializes.
        @type cells: Sequence[int] | None
        @param fractions: Share per cell, summing to 1; C{None} shares equally.
        @type fractions: Sequence[float] | None
        @raise EngineError: On a bad cell or fraction, or once initialized.
        """
        cdef void* eng = self._h()
        cdef int index = self._subcatch(subcatch)
        cdef np.ndarray[int, ndim=1, mode="c"] c
        cdef np.ndarray[double, ndim=1, mode="c"] f
        cdef const double* fp = NULL
        if cells is None:
            if fractions is not None:
                raise ValueError("fractions need cells")
            _check(swmm_2d_subcatch_cells_set(eng, index, 0, NULL, NULL))
            return
        c = np.ascontiguousarray(cells, dtype=np.intc)
        if c.shape[0] == 0:
            raise ValueError("cells is empty; pass None for the automatic row")
        if fractions is not None:
            f = np.ascontiguousarray(fractions, dtype=np.float64)
            if f.shape[0] != c.shape[0]:
                raise ValueError(f"{c.shape[0]} cells but {f.shape[0]} fractions")
            fp = &f[0]
        _check(swmm_2d_subcatch_cells_set(eng, index, <int>c.shape[0], &c[0], fp))

    def clear_subcatch_cells(self, subcatch) -> None:
        """Stop a subcatchment delivering to cells; it is left with no outlet.

        @param subcatch: Subcatchment index or ID.
        @type subcatch: int | str
        """
        _check(swmm_2d_subcatch_cells_clear(self._h(), self._subcatch(subcatch)))

    def get_subcatch_cells(self, subcatch):
        """How a subcatchment delivers to mesh cells.

        @param subcatch: Subcatchment index or ID.
        @type subcatch: int | str
        @return: C{None} when it does not, C{[]} for the automatic row, else
            C{(cell, fraction)} pairs in file order.
        @rtype: list[tuple[int, float]] | None
        """
        cdef void* eng = self._h()
        cdef int index = self._subcatch(subcatch)
        cdef int n = 0
        cdef np.ndarray[int, ndim=1, mode="c"] c
        cdef np.ndarray[double, ndim=1, mode="c"] f
        _check(swmm_2d_subcatch_cells_count(eng, index, &n))
        if n < 0:
            return None
        if n == 0:
            return []
        c = np.empty(n, dtype=np.intc)
        f = np.empty(n, dtype=np.float64)
        _check(swmm_2d_subcatch_cells_get(eng, index, &c[0], &f[0], n))
        return list(zip(c.tolist(), f.tolist()))

    def subcatch_cell_rows(self) -> list:
        """Every subcatchment's cell rows in one call, in file order.

        @return: C{(subcatchment, cell, fraction)} per row; the cell is C{None}
            for an automatic row and -2 for a tag that resolved to no cell.
        @rtype: list[tuple[int, int | None, float]]
        """
        cdef void* eng = self._h()
        cdef int n = 0
        cdef np.ndarray[int, ndim=1, mode="c"] s
        cdef np.ndarray[int, ndim=1, mode="c"] c
        cdef np.ndarray[double, ndim=1, mode="c"] f
        _check(swmm_2d_subcatch_cells_rows(eng, NULL, NULL, NULL, 0, &n))
        if n == 0:
            return []
        s = np.empty(n, dtype=np.intc)
        c = np.empty(n, dtype=np.intc)
        f = np.empty(n, dtype=np.float64)
        _check(swmm_2d_subcatch_cells_rows(eng, &s[0], &c[0], &f[0], n, &n))
        return [(i, None if k == -1 else k, share)
                for i, k, share in zip(s.tolist(), c.tolist(), f.tolist())]

    @staticmethod
    def hole_cells(x, y, cells, outlines):
        """The cells an automatic row would give each outline, on any mesh.

        Uses the run's own search and needs no model.

        @param x: Vertex X.
        @param y: Vertex Y.
        @param cells: C{(n, 4)} vertex indices, -1 in the fourth column for a triangle.
        @param outlines: One C{(m, 2)} array of coordinates per outline.
        @return: One L{HoleCells2D} per outline.
        @rtype: list[HoleCells2D]
        """
        cdef np.ndarray[double, ndim=1, mode="c"] vx = np.ascontiguousarray(x, dtype=np.float64)
        cdef np.ndarray[double, ndim=1, mode="c"] vy = np.ascontiguousarray(y, dtype=np.float64)
        cdef np.ndarray[int, ndim=2, mode="c"] cv = np.ascontiguousarray(cells, dtype=np.intc)
        rings = [np.asarray(ring, dtype=np.float64).reshape(-1, 2) for ring in outlines]
        if vx.shape[0] != vy.shape[0]:
            raise ValueError("x and y differ in length")
        if cv.shape[1] != 4:
            raise ValueError("cells needs four columns")
        if vx.shape[0] == 0 or cv.shape[0] == 0:
            raise ValueError("the mesh is empty")
        cdef int n = <int>len(rings)
        cdef np.ndarray[int, ndim=1, mode="c"] ptr = np.concatenate(
            ([0], np.cumsum([len(r) for r in rings], dtype=np.int64))).astype(np.intc)
        # A trailing zero keeps every buffer non-empty.
        xy = np.concatenate(rings + [np.zeros((1, 2))])
        cdef np.ndarray[double, ndim=1, mode="c"] rx = xy[:, 0].copy()
        cdef np.ndarray[double, ndim=1, mode="c"] ry = xy[:, 1].copy()
        cdef np.ndarray[int, ndim=1, mode="c"] hole = np.empty(n + 1, dtype=np.intc)
        cdef np.ndarray[double, ndim=1, mode="c"] perimeter = np.empty(n + 1, dtype=np.float64)
        cdef np.ndarray[int, ndim=1, mode="c"] at = np.empty(n + 1, dtype=np.intc)
        cdef np.ndarray[int, ndim=1, mode="c"] c
        cdef np.ndarray[double, ndim=1, mode="c"] f
        cdef int nv = <int>vx.shape[0], nc = <int>cv.shape[0]
        _check(swmm_2d_hole_cells(nv, &vx[0], &vy[0], nc, &cv[0, 0], n, &ptr[0], &rx[0], &ry[0],
                                  &hole[0], &perimeter[0], &at[0], NULL, NULL, 0))
        c = np.empty(at[n] + 1, dtype=np.intc)
        f = np.empty(at[n] + 1, dtype=np.float64)
        _check(swmm_2d_hole_cells(nv, &vx[0], &vy[0], nc, &cv[0, 0], n, &ptr[0], &rx[0], &ry[0],
                                  &hole[0], &perimeter[0], &at[0], &c[0], &f[0], at[n] + 1))
        return [HoleCells2D(int(hole[r]), float(perimeter[r]), c[at[r]:at[r + 1]].copy(),
                            f[at[r]:at[r + 1]].copy()) for r in range(n)]

    @property
    def triangle_coupling_rows(self) -> int:
        """Number of authored node->cell coupling rows.

        This counts C{[2D_TRIANGLE_NODE_MAP]} rows and is >= the number of
        distinct coupled triangles (a triangle may carry several rows).

        @return: Row count.
        @rtype: int
        @raise EngineError: If the C API call fails.
        """
        cdef int count = 0
        _check(swmm_2d_triangle_coupling_rows(self._h(), &count))
        return count

    def get_triangle_coupling_row(self, int row_idx):
        """Read one authored node->cell coupling row by row index.

        @param row_idx: Row index in C{[0, triangle_coupling_rows)}.
        @type row_idx: int
        @return: Tuple C{(tri_idx, node_idx, cd, area)} where C{node_idx}
            is C{-1} if the node name is unresolved.
        @rtype: tuple[int, int, float, float]
        @raise EngineError: If the C API call fails.
        """
        cdef int tri_idx = 0
        cdef int node_idx = 0
        cdef double cd = 0.0
        cdef double area = 0.0
        _check(swmm_2d_get_triangle_coupling_row(self._h(), row_idx,
                                                  &tri_idx, &node_idx,
                                                  &cd, &area))
        return (tri_idx, node_idx, cd, area)

    # ====================================================================
    # Per-node coupling type ([2D_NODE_COUPLING]) — node data, valid with
    # or without a mesh
    # ====================================================================

    cdef _coupling_record(self, int node_idx, int coupling_type, params, bint authored, bint validate):
        cdef SWMM_Engine h
        cdef int count
        cdef SWMM_NodeCoupling2DParam* rows = NULL
        with self._owner._operation():
            encoded = [] if params is None else [(str(k).encode('utf-8'), str(v).encode('utf-8')) for k, v in params.items()]
            if any(b'\0' in key or b'\0' in value for key, value in encoded):
                raise ValueError("Coupling parameters cannot contain null bytes")
            count = len(encoded)
            if count:
                rows = <SWMM_NodeCoupling2DParam*>calloc(count, sizeof(SWMM_NodeCoupling2DParam))
                if rows == NULL:
                    raise MemoryError()
            try:
                for i in range(count):
                    rows[i].key = <bytes>encoded[i][0]
                    rows[i].value = <bytes>encoded[i][1]
                h = self._h()
                if validate:
                    _check(swmm_node_validate_2d_coupling(h, node_idx, authored, coupling_type, rows, count))
                else:
                    _check(swmm_node_replace_2d_coupling(h, node_idx, authored, coupling_type, rows, count))
            finally:
                free(rows)

    def validate_node_coupling(self, int node_idx, int coupling_type, params=None, *, bint authored=True):
        """Validate a complete node coupling row without mutation, before initialization."""
        self._coupling_record(node_idx, coupling_type, params, authored, True)

    def replace_node_coupling(self, int node_idx, int coupling_type, params=None, *, bint authored=True):
        """Atomically replace a node coupling row; parameters use authored project units."""
        self._coupling_record(node_idx, coupling_type, params, authored, False)

    def get_node_coupling_type(self, int node_idx):
        """Return a node's effective coupling type.

        @param node_idx: Node index (0-based).
        @type node_idx: int
        @return: Tuple C{(type, authored)}: the L{NodeCoupling2DType} and
            whether the node has a C{[2D_NODE_COUPLING]} row (C{False} means
            the type is its class default).
        @rtype: tuple[NodeCoupling2DType, bool]
        @raise EngineError: If the C API call fails.
        """
        cdef int t = 0
        cdef int authored = 0
        _check(swmm_node_get_2d_coupling_type(self._h(), node_idx, &t, &authored))
        return (NodeCoupling2DType(t), bool(authored))

    def get_node_coupling_default_type(self, int node_idx):
        """Return a node's class default coupling type (its type without a row).

        @param node_idx: Node index (0-based).
        @type node_idx: int
        @rtype: NodeCoupling2DType
        @raise EngineError: If the C API call fails.
        """
        cdef int t = 0
        _check(swmm_node_get_2d_coupling_default_type(self._h(), node_idx, &t))
        return NodeCoupling2DType(t)

    def set_node_coupling_type(self, int node_idx, int coupling_type) -> None:
        """Author a node's coupling type; parameters that do not apply to the
        new type are dropped.

        @param node_idx: Node index (0-based).
        @type node_idx: int
        @param coupling_type: A L{NodeCoupling2DType}.
        @type coupling_type: int
        @raise EngineError: If the type is illegal for the node's class
            (C{OUTFALL} only on outfalls, C{OPEN} only on storage nodes).
        """
        _check(swmm_node_set_2d_coupling_type(self._h(), node_idx, coupling_type))

    def reset_node_coupling(self, int node_idx) -> None:
        """Remove a node's C{[2D_NODE_COUPLING]} row (back to the class default).

        @param node_idx: Node index (0-based).
        @type node_idx: int
        @raise EngineError: If the C API call fails.
        """
        _check(swmm_node_reset_2d_coupling(self._h(), node_idx))

    def get_node_coupling_param(self, int node_idx, str key) -> str:
        """Return an authored coupling parameter as its section token.

        Keys: C{D}, C{PERIMETER}, C{AREA}, C{CHAMBER_AREA},
        C{LID_OPEN_FRACTION}, C{CREST}, C{COEFFS}, C{CW}, C{CSW}, C{COI},
        C{COO}, C{LAW}, C{SPREAD}, C{TAILWATER_RELAX}, C{H_EPS}.

        @param node_idx: Node index (0-based).
        @type node_idx: int
        @param key: Parameter key (case-insensitive).
        @type key: str
        @return: The value token, or C{""} when not authored.
        @rtype: str
        @raise EngineError: For an unknown key.
        """
        cdef bytes bkey = key.encode('utf-8')
        cdef char buf[128]
        _check(swmm_node_get_2d_coupling_param(self._h(), node_idx, bkey, buf, 128))
        return buf.decode('utf-8')

    def set_node_coupling_param(self, int node_idx, str key, value) -> None:
        """Author a coupling parameter from its section token; C{None} or
        C{""} clears it. A node without a row gets one at its class default.

        @param node_idx: Node index (0-based).
        @type node_idx: int
        @param key: Parameter key (case-insensitive).
        @type key: str
        @param value: Value token (numbers may be passed as numbers).
        @raise EngineError: For an unknown key, a key that does not apply to
            the node's type, or an invalid value.
        """
        cdef bytes bkey = key.encode('utf-8')
        cdef bytes bval = (str(value) if value is not None else "").encode('utf-8')
        _check(swmm_node_set_2d_coupling_param(self._h(), node_idx, bkey, bval))

    def get_node_lid_state(self, int node_idx):
        """Return a node's sealed-lid state during a run.

        A 2D-coupled node with SurDepth > 0 starts with a sealed lid; when its
        head reaches rim + SurDepth the lid blows out for its BLOWOUT_DURATION.

        @param node_idx: Node index (0-based).
        @type node_idx: int
        @return: Tuple C{(state, time_blown, remaining)}: state 0 no sealed
            lid, 1 sealed, 2 blown out; seconds blown out so far; seconds
            until a blown-out lid is capped again (-1 never, 0 in any other
            state).
        @rtype: tuple[int, float, float]
        @raise EngineError: If the surface router is not active or the index
            is invalid.
        """
        cdef int state = 0
        cdef double time_blown = 0.0
        cdef double remaining = 0.0
        _check(swmm_node_get_2d_lid_state(self._h(), node_idx, &state, &time_blown, &remaining))
        return (state, time_blown, remaining)

    def get_node_lid_states(self):
        """Return the sealed-lid state code of every node (see L{get_node_lid_state}).

        @return: Array of shape C{(n_nodes,)} with dtype C{intc}.
        @rtype: np.ndarray
        @raise EngineError: If the surface router is not active.
        """
        cdef int n = swmm_node_count(<SWMM_Engine>self._h())
        cdef int[::1] values = np.zeros(max(n, 1), dtype=np.intc)
        _check(swmm_node_get_2d_lid_states_bulk(self._h(), &values[0], max(n, 1)))
        return np.asarray(values)[:n]


    # ====================================================================
    # [2D_REFINEMENT] — the refinement tree behind the triangles (AMR A2')
    # ====================================================================

    def refinement_rows(self):
        """The mesh's C{[2D_REFINEMENT]} rows as two C{int32} arrays: C{base} of
        shape C{(n_base, 3)} (the vertex ids of each base triangle) and C{split}
        of shape C{(n_split, 4)} (node, M12, M23, M31). Both are empty when the
        mesh carries no tree."""
        cdef int nb = 0, ns = 0
        cdef void* h = self._h()
        _check(swmm_2d_refinement_count(h, &nb, &ns))
        cdef np.ndarray[np.int32_t, ndim=2, mode="c"] base = np.zeros((nb, 3), dtype=np.int32)
        cdef np.ndarray[np.int32_t, ndim=2, mode="c"] split = np.zeros((ns, 4), dtype=np.int32)
        _check(swmm_2d_refinement_get(h, <int*>base.data, nb * 3, <int*>split.data, ns * 4))
        return base, split

    def set_refinement(self, base, split):
        """Replace the C{[2D_REFINEMENT]} rows: C{base} is C{(n, 3)} vertex ids
        per base triangle, C{split} is C{(m, 4)} rows of node, M12, M23, M31
        (see L{RefinementForest.rows}). An empty C{base} clears the tree; the
        rows are checked against the cells at initialize."""
        cdef np.ndarray[np.int32_t, ndim=2, mode="c"] b = np.ascontiguousarray(
            np.asarray(base, dtype=np.int32).reshape(-1, 3))
        cdef np.ndarray[np.int32_t, ndim=2, mode="c"] s = np.ascontiguousarray(
            np.asarray(split, dtype=np.int32).reshape(-1, 4))
        _check(swmm_2d_refinement_set(self._h(), <const int*>b.data, <int>b.shape[0],
                                      <const int*>s.data, <int>s.shape[0]))

    def refinement_check(self):
        """Attach the rows and compare their closure to the cells, as initialize
        does. Returns C{(valid, why)}; C{why} is empty when valid and names the
        first difference otherwise (also when the mesh carries no rows)."""
        cdef int valid = 0
        cdef void* h = self._h()
        cdef _TextBufs t
        _tb_open(&t, 1)
        try:
            while True:
                _check(swmm_2d_refinement_check(h, &valid, t.p[0], t.size))
                if not _tb_retry(&t):
                    break
            why = _tb_str(&t, 0)
        finally:
            _tb_close(&t)
        return bool(valid), why

    # ====================================================================
    # State (depth/velocity) - per triangle bulk arrays
    # ====================================================================

    def get_depths(self):
        """Return depths for all triangles as a NumPy array.

        @return: Array of shape C{(n_triangles,)} with dtype C{float64}.
        @rtype: np.ndarray
        @raise EngineError: If the C API call fails.
        """
        cdef int n = self.n_triangles
        cdef np.ndarray[double, ndim=1] arr = np.empty(n, dtype=np.float64)
        cdef void* eng = self._h()
        cdef double* p = <double*>arr.data
        cdef int err
        with self._owner._operation(<uintptr_t>eng):
            with nogil:
                err = swmm_2d_get_depths_bulk(eng, p)
        _check(err)
        return arr

    def get_heads(self):
        """Return total heads for all triangles as a NumPy array. The GIL
        is released during the C call.

        @return: Array of shape C{(n_triangles,)} with dtype C{float64}.
        @rtype: np.ndarray
        @raise EngineError: If the C API call fails.
        """
        cdef int n = self.n_triangles
        cdef np.ndarray[double, ndim=1] arr = np.empty(n, dtype=np.float64)
        cdef void* eng = self._h()
        cdef double* p = <double*>arr.data
        cdef int err
        with self._owner._operation(<uintptr_t>eng):
            with nogil:
                err = swmm_2d_get_heads_bulk(eng, p)
        _check(err)
        return arr

    def get_velocities(self):
        """Return physical Cartesian cell velocities as independent X/Y arrays.

        Each float64 array has shape ``(n_cells,)`` and units m/s, matching
        ``Mesh2_face_vx`` and ``Mesh2_face_vy``. FULL_SWE uses accepted cell
        momentum; other closures use the native hydraulic reconstruction.
        Dry cells return zero. Paired NaNs identify indeterminate wet-cell
        velocities and are preserved. Refreshes derived fields without
        advancing hydraulics; the GIL is released during the native call.
        """
        cdef int n = self.n_cells
        cdef np.ndarray[double, ndim=1] vx = np.empty(n, dtype=np.float64)
        cdef np.ndarray[double, ndim=1] vy = np.empty(n, dtype=np.float64)
        cdef void* eng = self._h()
        cdef int err
        with self._owner._operation(<uintptr_t>eng):
            with nogil:
                err = swmm_2d_get_velocities_bulk(eng, <double*>vx.data, <double*>vy.data)
        _check(err)
        return vx, vy

    def get_wind_stress(self):
        """Return the per-cell kinematic wind stress (kx, ky), m²/s².

        The stress tau/rho_w after the drag law and before the depth ramp,
        in the mesh x/y frame, from the last routed step. Zeros when
        WIND_STRESS is off. Hydraulics Reference Chapter 9, section 9.2.5.
        """
        cdef int n = self.n_cells
        cdef np.ndarray[double, ndim=1] kx = np.zeros(max(n, 1), dtype=np.float64)
        cdef np.ndarray[double, ndim=1] ky = np.zeros(max(n, 1), dtype=np.float64)
        cdef void* eng = self._h()
        cdef int err
        with self._owner._operation(<uintptr_t>eng):
            with nogil:
                err = swmm_2d_get_wind_stress_bulk(eng, <double*>kx.data, <double*>ky.data)
        _check(err)
        return kx[:n], ky[:n]

    def get_coupling_fluxes(self):
        """Return coupling fluxes for all triangles as a NumPy array. The
        GIL is released during the C call.

        @return: Array of shape C{(n_triangles,)} with dtype C{float64}.
            Positive values denote flux into the 2D surface.
        @rtype: np.ndarray
        @raise EngineError: If the C API call fails.
        """
        cdef int n = self.n_triangles
        cdef np.ndarray[double, ndim=1] arr = np.empty(n, dtype=np.float64)
        cdef void* eng = self._h()
        cdef double* p = <double*>arr.data
        cdef int err
        with self._owner._operation(<uintptr_t>eng):
            with nogil:
                err = swmm_2d_get_coupling_fluxes_bulk(eng, p)
        _check(err)
        return arr

    def get_edge_flux_bulk(self):
        """Return normal edge fluxes for all triangle edges as a NumPy array.
        The GIL is released during the C call.

        The array is indexed as C{[cell*edge_stride + localEdge]} (stride 3 for
        an all-triangle mesh, 4 when quads exist; see L{edge_stride}). Positive
        flux flows outward through the edge's outward normal.

        @return: Array of shape C{(n_triangles*edge_stride,)} with dtype C{float64}.
        @rtype: np.ndarray
        @raise EngineError: If the C API call fails.
        """
        cdef int n = self.n_triangles * self.edge_stride
        cdef np.ndarray[double, ndim=1] arr = np.empty(n, dtype=np.float64)
        cdef void* eng = self._h()
        cdef double* p = <double*>arr.data
        cdef int err
        with self._owner._operation(<uintptr_t>eng):
            with nogil:
                err = swmm_2d_get_edge_flux_bulk(eng, p)
        _check(err)
        return arr

    @property
    def species(self):
        """Surface-transported species names in native row order: pollutants,
        MSX species, C{__WATER_AGE__}, C{__TEMPERATURE__}. Empty when the
        surface carries no transport.

        @rtype: tuple
        @raise EngineError: If the C API call fails.
        """
        cdef void* eng = self._h()
        cdef int count = 0, index
        cdef _TextBufs t
        _check(swmm_2d_species_count(eng, &count))
        names = []
        _tb_open(&t, 1)
        try:
            for index in range(count):
                while True:
                    _check(swmm_2d_species_name(eng, index, t.p[0], t.size))
                    if not _tb_retry(&t):
                        break
                names.append(_tb_str(&t, 0))
        finally:
            _tb_close(&t)
        return tuple(names)

    def concentrations(self, int species):
        """Per-cell concentration of one surface species. The GIL is released
        during the C call.

        Pollutant and MSX rows are in their declared units, the temperature
        row in degC and the water-age row in seconds. Dry cells report 0.

        @param species: Row index into L{species}.
        @type species: int
        @return: Owned array of shape C{(n_triangles,)}, dtype C{float64}.
        @rtype: np.ndarray
        @raise EngineError: If the C API call fails.
        """
        cdef int n = self.n_triangles, written = 0
        cdef np.ndarray[double, ndim=1] arr = np.empty(max(n, 1), dtype=np.float64)
        cdef void* eng = self._h()
        cdef double* p = <double*>arr.data
        cdef int err
        with self._owner._operation(<uintptr_t>eng):
            with nogil:
                err = swmm_2d_get_cell_conc(eng, species, p, n, &written)
        _check(err)
        return arr[:written].copy()

    def get_edge_geometry_bulk(self):
        """Return time-invariant edge lengths and outward unit normal components.
        The GIL is released during the C call.

        Returns arrays indexed as C{[tri*3 + localEdge]}.  Use together
        with L{get_edge_flux_bulk} to reconstruct cell-centred velocity via
        the RT0 scheme.

        @return: Tuple C{(length, nx, ny)}, each of shape
            C{(n_triangles*3,)} with dtype C{float64}.
        @rtype: tuple
        @raise EngineError: If the C API call fails.
        """
        cdef int n = self.n_triangles * self.edge_stride
        cdef np.ndarray[double, ndim=1] length = np.empty(n, dtype=np.float64)
        cdef np.ndarray[double, ndim=1] nx = np.empty(n, dtype=np.float64)
        cdef np.ndarray[double, ndim=1] ny = np.empty(n, dtype=np.float64)
        cdef void* eng = self._h()
        cdef double* pL = <double*>length.data
        cdef double* pX = <double*>nx.data
        cdef double* pY = <double*>ny.data
        cdef int err
        with self._owner._operation(<uintptr_t>eng):
            with nogil:
                err = swmm_2d_edge_get_geometry_bulk(eng, pL, pX, pY)
        _check(err)
        return length, nx, ny

    # ====================================================================
    # State (depth/velocity) - per triangle scalar
    # ====================================================================

    def get_depth(self, int idx) -> float:
        """Return the water depth at a specific triangle.

        @param idx: Triangle index.
        @type idx: int
        @return: Water depth.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double val
        _check(swmm_2d_get_depth(self._h(), idx, &val))
        return val

    def get_head(self, int idx) -> float:
        """Return the total head at a specific triangle.

        @param idx: Triangle index.
        @type idx: int
        @return: Total head.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double val
        _check(swmm_2d_get_head(self._h(), idx, &val))
        return val

    def get_rainfall(self, int idx) -> float:
        """Return the current rainfall at a specific triangle.

        @param idx: Triangle index.
        @type idx: int
        @return: Rainfall rate.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double val
        _check(swmm_2d_get_rainfall(self._h(), idx, &val))
        return val

    def get_net_source(self, int idx) -> float:
        """Return the net source term at a specific triangle.

        @param idx: Triangle index.
        @type idx: int
        @return: Net source term.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double val
        _check(swmm_2d_get_net_source(self._h(), idx, &val))
        return val

    def get_coupling_flux(self, int idx) -> float:
        """Return the coupling flux at a specific triangle.

        @param idx: Triangle index.
        @type idx: int
        @return: Coupling flux value (positive = into 2D surface).
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double val
        _check(swmm_2d_get_coupling_flux(self._h(), idx, &val))
        return val

    # ====================================================================
    # Bulk array access - per vertex state
    # ====================================================================

    def get_vertex_heads(self):
        """Return reconstructed heads at all vertices as a NumPy array.

        @return: Array of shape C{(n_vertices,)} with dtype C{float64}.
        @rtype: np.ndarray
        @raise EngineError: If the C API call fails.
        """
        cdef int n = self.n_vertices
        cdef np.ndarray[double, ndim=1] arr = np.empty(n, dtype=np.float64)
        cdef void* eng = self._h()
        cdef double* p = <double*>arr.data
        cdef int err
        with self._owner._operation(<uintptr_t>eng):
            with nogil:
                err = swmm_2d_vertex_get_heads_bulk(eng, p)
        _check(err)
        return arr

    def get_vertex_render_depths(self):
        """Return render-oriented signed water depths at all vertices.

        This is the wet-masked, depth-weighted free-surface reconstruction
        C{eta_v - z_v} (m): dry-cell bed elevations never contribute (unlike
        L{get_vertex_heads}, whose dry-cell value is the bed elevation). The
        value is negative over the dry side of partially wet cells (sub-cell
        shoreline intercept) and C{0} where no incident cell is wet. This is
        the field GUIs should interpolate for water-surface rendering and
        profiles.

        @return: Array of shape C{(n_vertices,)} with dtype C{float64}.
        @rtype: np.ndarray
        @raise EngineError: If the C API call fails.
        """
        cdef int n = self.n_vertices
        cdef np.ndarray[double, ndim=1] arr = np.empty(n, dtype=np.float64)
        cdef void* eng = self._h()
        cdef double* p = <double*>arr.data
        cdef int err
        with self._owner._operation(<uintptr_t>eng):
            with nogil:
                err = swmm_2d_vertex_get_render_depths_bulk(eng, p)
        _check(err)
        return arr

    # ====================================================================
    # State (depth/velocity) - statistics
    # ====================================================================

    @property
    def max_depth(self) -> float:
        """Maximum depth across all triangles.

        @return: Maximum depth.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double val
        _check(swmm_2d_get_max_depth(self._h(), &val))
        return val

    @property
    def total_volume(self) -> float:
        """Total 2D surface volume (sum of M{depth x area}).

        @return: Total volume.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double val
        _check(swmm_2d_get_total_volume(self._h(), &val))
        return val

    @property
    def total_exchange_flow(self) -> float:
        """Total exchange flow rate.

        @return: Exchange flow rate in C{m^3/s} (positive = into 1D
            network).
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double val
        _check(swmm_2d_get_total_exchange_flow(self._h(), &val))
        return val

    @property
    def solver_steps(self) -> int:
        """Number of explicit-marcher sub-steps in the last advance.

        Renamed from C{cvode_steps} with the D2 CVODE/ARKODE retirement.

        @return: Step count.
        @rtype: int
        @raise EngineError: If the C API call fails.
        """
        cdef long val
        _check(swmm_2d_get_solver_steps(self._h(), &val))
        return val

    @property
    def solver_last_step(self) -> float:
        """The explicit marcher's last sub-step size in seconds.

        Renamed from C{cvode_last_step} with the D2 CVODE/ARKODE
        retirement.

        @return: Step size.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double val
        _check(swmm_2d_get_solver_last_step(self._h(), &val))
        return val

    @property
    def run_stats(self) -> dict:
        """Cumulative marcher statistics and the backend of this 2D run.

        Readable during the run (after C{start}). Keys: C{backend} (solver
        label chosen at initialize), C{momentum} (C{LOCAL_INERTIAL} /
        C{FULL_SWE} / C{DIFFUSIVE_WAVE}), C{lts_tiers} (configured),
        C{steps}, C{face_evals}, C{last_step}, C{active_frac}
        (min, mean, max; -1 = not populated) and C{tier_cells} (cumulative
        rebuild-sampled cells per LTS tier, C{n_tiers} entries).

        @return: Statistics dictionary.
        @rtype: dict
        @raise EngineError: If the C API call fails.
        """
        cdef SWMM_2DRunStats st
        _check(swmm_2d_get_run_stats(self._h(), &st))
        names = ("LOCAL_INERTIAL", "FULL_SWE", "DIFFUSIVE_WAVE")
        return {
            "backend": (<bytes>st.backend).decode("utf-8", "replace"),
            "momentum": names[st.momentum] if 0 <= st.momentum < 3 else st.momentum,
            "lts_tiers": st.lts_tiers,
            "steps": st.steps,
            "face_evals": st.face_evals,
            "last_step": st.last_step,
            "active_frac": (st.active_frac_min, st.active_frac_mean,
                            st.active_frac_max),
            "tier_cells": [st.tier_cells[k] for k in range(st.n_tiers)],
        }

    def get_stat_max_depths(self):
        """Return cumulative maximum-depth envelope for all triangles.

        @return: Array of shape C{(n_triangles,)} with dtype C{float64}, in m.
        @rtype: np.ndarray
        @raise EngineError: If the C API call fails.
        """
        cdef int n = self.n_triangles
        cdef np.ndarray[double, ndim=1] arr = np.empty(n, dtype=np.float64)
        _check(swmm_2d_get_stat_max_depths(self._h(), &arr[0]))
        return arr

    def get_stat_max_velocities(self):
        """Return cumulative maximum velocity-magnitude envelope for all triangles.

        @return: Array of shape C{(n_triangles,)} with dtype C{float64}, in m/s.
        @rtype: np.ndarray
        @raise EngineError: If the C API call fails.
        """
        cdef int n = self.n_triangles
        cdef np.ndarray[double, ndim=1] arr = np.empty(n, dtype=np.float64)
        _check(swmm_2d_get_stat_max_velocities(self._h(), &arr[0]))
        return arr

    def get_stat_max_continuity_err(self):
        """Return cumulative maximum M{abs(continuity residual)} envelope per triangle.

        @return: Array of shape C{(n_triangles,)} with dtype C{float64}, in
            C{m^3/s}.
        @rtype: np.ndarray
        @raise EngineError: If the C API call fails.
        """
        cdef int n = self.n_triangles
        cdef np.ndarray[double, ndim=1] arr = np.empty(n, dtype=np.float64)
        _check(swmm_2d_get_stat_max_continuity_err(self._h(), &arr[0]))
        return arr

    @property
    def continuity_error(self) -> float:
        """Global 2D surface continuity error.

        @return: M{(total_in - total_out) / total_in}, the domain mass-balance
            error as a fraction.
        @rtype: float
        @raise EngineError: If the 2D module did not run.
        """
        cdef double val
        _check(swmm_2d_get_continuity_error(self._h(), &val))
        return val

    def get_mass_balance(self):
        """Return the global 2D mass-balance terms.

        @return: Mapping with keys C{init_storage}, C{final_storage},
            C{rainfall_in}, C{coupling_1d_to_2d_in}, C{coupling_2d_to_1d_out},
            C{outfall_in}, C{outfall_out}, C{boundary_in}, C{boundary_out},
            C{evap_out}, C{external_in}, C{external_out} (all C{m^3})
            and C{continuity_error} (fraction).
        @rtype: dict[str, float]
        @raise EngineError: If the 2D module did not run.
        """
        cdef double init_storage = 0.0
        cdef double final_storage = 0.0
        cdef double rainfall_in = 0.0
        cdef double coupling_in = 0.0
        cdef double coupling_out = 0.0
        cdef double outfall_in = 0.0
        cdef double outfall_out = 0.0
        cdef double boundary_in = 0.0
        cdef double boundary_out = 0.0
        cdef double evap_out = 0.0
        cdef double err = 0.0
        _check(swmm_2d_get_mass_balance(self._h(),
                                        &init_storage, &final_storage,
                                        &rainfall_in, &coupling_in,
                                        &coupling_out, &outfall_in,
                                        &outfall_out, &boundary_in,
                                        &boundary_out, &evap_out))
        _check(swmm_2d_get_continuity_error(self._h(), &err))
        return {
            "init_storage": init_storage,
            "final_storage": final_storage,
            "rainfall_in": rainfall_in,
            "coupling_1d_to_2d_in": coupling_in,
            "coupling_2d_to_1d_out": coupling_out,
            "outfall_in": outfall_in,
            "outfall_out": outfall_out,
            "boundary_in": boundary_in,
            "boundary_out": boundary_out,
            "evap_out": evap_out,
            **self.sources.water_totals,
            "continuity_error": err,
        }

    # ====================================================================
    # Boundary conditions - forcing
    # ====================================================================

    def force_rainfall(self, int idx, double value, *,
                       mode=SurfaceForcingMode.OVERRIDE,
                       persist=ForcingPersist.RESET):
        """Force rainfall on a specific triangle.

        @param idx: Triangle index.
        @type idx: int
        @param value: Rainfall rate (m/s).
        @type value: float
        @param mode: How the value is applied. C{OVERRIDE} replaces the
            computed rainfall; C{ADD} adds to it.
        @type mode: L{SurfaceForcingMode}
        @param persist: C{PERSIST} holds the forcing until cleared; C{RESET}
            applies it for a single step.
        @type persist: L{ForcingPersist}
        @raise EngineError: If the C API rejects the forcing.
        """
        _check(swmm_2d_force_rainfall(self._h(), idx, value,
                                      int(mode), int(persist)))

    def force_rainfall_uniform(self, double value, *,
                               mode=SurfaceForcingMode.OVERRIDE,
                               persist=ForcingPersist.RESET):
        """Force uniform rainfall on all triangles.

        @param value: Rainfall rate (m/s).
        @type value: float
        @param mode: How the value is applied (C{OVERRIDE} or C{ADD}).
        @type mode: L{SurfaceForcingMode}
        @param persist: C{PERSIST} to hold until cleared; C{RESET} for a
            single step.
        @type persist: L{ForcingPersist}
        @raise EngineError: If the C API rejects the forcing.
        """
        _check(swmm_2d_force_rainfall_uniform(self._h(), value,
                                              int(mode), int(persist)))

    def force_rainfall_bulk(self, values, cells=None, *,
                            mode=SurfaceForcingMode.OVERRIDE,
                            persist=ForcingPersist.RESET):
        """Force rainfall on every triangle, or on a list of them, in one call.

        The same as L{force_rainfall} on each cell in turn, but the solver
        synchronizes once for the whole call, which matters on a GPU. For a
        fixed gage per region use L{rainfall_tags} instead.

        @param values: Rainfall rates (m/s): one per triangle, or one per
            entry of C{cells}.
        @type values: collections.abc.Sequence or np.ndarray
        @param cells: Triangle indices, or C{None} for every triangle in
            index order. Triangles not listed keep their forcing.
        @type cells: collections.abc.Sequence or np.ndarray or None
        @param mode: How the values are applied (C{OVERRIDE} or C{ADD}).
        @type mode: L{SurfaceForcingMode}
        @param persist: C{PERSIST} to hold until cleared; C{RESET} for a
            single step.
        @type persist: L{ForcingPersist}
        @raise ValueError: If C{values} has the wrong length.
        @raise EngineError: If the C API rejects the forcing; nothing has
            changed then.
        """
        cdef np.ndarray[double, ndim=1] v = np.ascontiguousarray(
            values, dtype=np.float64).reshape(-1)
        cdef np.ndarray[np.int32_t, ndim=1] c
        cdef const int* idx = NULL
        cdef int n = <int>v.shape[0]
        cdef int expected
        if cells is None:
            expected = self.n_triangles
        else:
            c = np.ascontiguousarray(cells, dtype=np.int32).reshape(-1)
            expected = <int>c.shape[0]
            idx = <const int*>c.data
        if n != expected:
            raise ValueError(
                f"force_rainfall_bulk expects {expected} values, got {n}")
        if n == 0:
            return
        cdef void* eng = self._h()
        cdef const double* p = <const double*>v.data
        cdef int m = int(mode)
        cdef int hold = int(persist)
        cdef int err
        with self._owner._operation(<uintptr_t>eng):
            with nogil:
                err = swmm_2d_force_rainfall_bulk(eng, idx, p, n, m, hold)
        _check(err)

    def force_wind_bulk(self, u10, v10, cells=None, *,
                        mode=SurfaceForcingMode.OVERRIDE,
                        persist=ForcingPersist.RESET):
        """Force the 10 m wind on every cell, or on a list of them, in one call.

        The wind counterpart of L{force_rainfall_bulk}, for gridded, station
        or storm-model wind. The drag law (WIND_DRAG) is applied per cell from
        the resulting wind. Requires ``[2D_OPTIONS] WIND_STRESS YES``; its
        series may be unset, and the wind is then calm wherever it is not
        forced. Hydraulics Reference Chapter 9, section 9.2.5.

        @param u10: Winds toward mesh +x (m/s): one per cell, or one per entry
            of C{cells}.
        @type u10: collections.abc.Sequence or np.ndarray
        @param v10: Winds toward mesh +y (m/s), the same length.
        @type v10: collections.abc.Sequence or np.ndarray
        @param cells: Cell indices, or C{None} for every cell in index order.
            Cells not listed keep their forcing.
        @type cells: collections.abc.Sequence or np.ndarray or None
        @param mode: C{OVERRIDE} replaces the series wind, C{ADD} adds to it
            as a vector and C{NONE} returns to it.
        @type mode: L{SurfaceForcingMode}
        @param persist: C{PERSIST} to hold until cleared; C{RESET} for a
            single step.
        @type persist: L{ForcingPersist}
        @raise ValueError: If C{u10} or C{v10} has the wrong length.
        @raise EngineError: If the C API rejects the forcing; nothing has
            changed then.
        """
        cdef np.ndarray[double, ndim=1] u = np.ascontiguousarray(
            u10, dtype=np.float64).reshape(-1)
        cdef np.ndarray[double, ndim=1] v = np.ascontiguousarray(
            v10, dtype=np.float64).reshape(-1)
        cdef np.ndarray[np.int32_t, ndim=1] c
        cdef const int* idx = NULL
        cdef int n = <int>u.shape[0]
        cdef int expected
        if cells is None:
            expected = self.n_cells
        else:
            c = np.ascontiguousarray(cells, dtype=np.int32).reshape(-1)
            expected = <int>c.shape[0]
            idx = <const int*>c.data
        if n != expected or v.shape[0] != expected:
            raise ValueError(
                f"force_wind_bulk expects {expected} values each, got {n} "
                f"and {v.shape[0]}")
        if n == 0:
            return
        cdef void* eng = self._h()
        cdef const double* pu = <const double*>u.data
        cdef const double* pv = <const double*>v.data
        cdef int m = int(mode)
        cdef int hold = int(persist)
        cdef int err
        with self._owner._operation(<uintptr_t>eng):
            with nogil:
                err = swmm_2d_force_wind_bulk(eng, idx, pu, pv, n, m, hold)
        _check(err)

    def force_evap(self, int idx, double value, *,
                   mode=SurfaceForcingMode.OVERRIDE,
                   persist=ForcingPersist.RESET):
        """Force evaporation on a specific triangle.

        The rate is a demand: wet cells lose depth at this rate, shutting
        off smoothly as a cell dries (depths never go negative). The default
        rate is 0 unless forced. Negative values are treated as zero.

        @param idx: Triangle index.
        @type idx: int
        @param value: Evaporation rate (m/s; same SI convention as rainfall).
        @type value: float
        @param mode: How the value is applied. C{OVERRIDE} replaces the
            computed rate; C{ADD} adds to it.
        @type mode: L{SurfaceForcingMode}
        @param persist: C{PERSIST} holds the forcing until cleared; C{RESET}
            applies it for a single step.
        @type persist: L{ForcingPersist}
        @raise EngineError: If the C API rejects the forcing.
        """
        _check(swmm_2d_force_evap(self._h(), idx, value,
                                  int(mode), int(persist)))

    def force_evap_uniform(self, double value, *,
                           mode=SurfaceForcingMode.OVERRIDE,
                           persist=ForcingPersist.RESET):
        """Force uniform evaporation on all triangles.

        @param value: Evaporation rate (m/s; same SI convention as rainfall).
        @type value: float
        @param mode: How the value is applied (C{OVERRIDE} or C{ADD}).
        @type mode: L{SurfaceForcingMode}
        @param persist: C{PERSIST} to hold until cleared; C{RESET} for a
            single step.
        @type persist: L{ForcingPersist}
        @raise EngineError: If the C API rejects the forcing.
        """
        _check(swmm_2d_force_evap_uniform(self._h(), value,
                                          int(mode), int(persist)))

    def force_coupling_flux(self, int idx, double value, *,
                            mode=SurfaceForcingMode.OVERRIDE,
                            persist=ForcingPersist.RESET):
        """Force a coupling flux on a specific triangle.

        @param idx: Triangle index.
        @type idx: int
        @param value: Coupling flux value (m/s, positive = into 2D).
        @type value: float
        @param mode: How the value is applied (C{OVERRIDE} or C{ADD}).
        @type mode: L{SurfaceForcingMode}
        @param persist: C{PERSIST} to hold until cleared; C{RESET} for a
            single step.
        @type persist: L{ForcingPersist}
        @raise EngineError: If the C API rejects the forcing.
        """
        _check(swmm_2d_force_coupling_flux(self._h(), idx, value,
                                           int(mode), int(persist)))

    def force_clear_all(self):
        """Clear all 2D forcings.

        @raise EngineError: If the C API call fails.
        """
        _check(swmm_2d_force_clear_all(self._h()))

    # ====================================================================
    # Mesh definition - solver options
    # ====================================================================

    @property
    def dry_depth(self) -> float:
        """Dry-depth threshold (m); triangles below this are treated as dry.

        @return: Threshold depth.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double val
        _check(swmm_2d_get_dry_depth(self._h(), &val))
        return val

    @dry_depth.setter
    def dry_depth(self, double value):
        """Set the dry-depth threshold.

        @param value: New threshold depth (m).
        @type value: float
        @raise EngineError: If the C API rejects the value.
        """
        _check(swmm_2d_set_dry_depth(self._h(), value))

    # ====================================================================
    # Boundary conditions - boundary edges
    # ====================================================================

    @property
    def boundary_edge_count(self) -> int:
        """Number of boundary edges in the 2D mesh.

        @return: Boundary edge count.
        @rtype: int
        @raise EngineError: If the C API call fails.
        """
        cdef int count = 0
        _check(swmm_2d_boundary_edge_count(self._h(), &count))
        return count

    def edge_is_exterior(self, int cell, int edge) -> bool:
        """Inspect a triangle or quad edge after ``prepare_for_edit()``.

        Returns native endpoint-incidence classification without initializing
        the solver. Invalid indices or unprepared storage raise EngineError.
        This does not resolve neighbours or validate manifold topology.
        """
        cdef int exterior = 0
        _check(swmm_2d_edge_is_exterior(self._h(), cell, edge, &exterior))
        return bool(exterior)

    def get_edge_bc_type(self, int tri_idx, int edge):
        """Return the boundary condition type for a triangle edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @return: Boundary condition type.
        @rtype: L{SurfaceBoundaryType}
        @raise EngineError: If the C API call fails.
        """
        cdef int bc_type = 0
        _check(swmm_2d_get_edge_bc_type(self._h(), tri_idx, edge, &bc_type))
        return SurfaceBoundaryType(bc_type)

    def set_edge_bc_concentrations(self, int cell, int edge, concentrations):
        """Set inflow quality by species name; omitted species arrive at zero.

        Includes `__TEMPERATURE__` (°C) and `__WATER_AGE__` (seconds) if enabled.
        """
        cdef void* h=self._h()
        names=list(self.species)
        unknown=set(concentrations)-set(names)
        if unknown: raise ValueError(f'Unknown or disabled species: {sorted(unknown)}')
        cdef np.ndarray[np.float64_t, ndim=1] values=np.array(
            [concentrations.get(n,0.0) for n in names],dtype=np.float64)
        with self._owner._operation(<size_t>h):
            _check(swmm_2d_set_edge_bc_concentrations(h,cell,edge,<double*>values.data,len(names)))

    def clear_edge_bc(self, int cell, int edge):
        """Restore the boundary prescription that preceded runtime API edits."""
        _check(swmm_2d_clear_edge_bc(self._h(), cell, edge))

    @property
    def initial_quality(self):
        """Authored [2D_INITIAL_QUALITY] rows (:class:`InitialQuality2D`)."""
        cdef void* h = self._h()
        cdef int count = 0, index, scope = 0, cell = -1
        cdef double conc = 0
        cdef _TextBufs t
        _check(swmm_2d_initial_quality_count(h, &count))
        rows = []
        _tb_open(&t, 2)
        try:
            for index in range(count):
                while True:
                    _check(swmm_2d_get_initial_quality(h, index, &scope, t.p[0], t.size,
                                                       &cell, t.p[1], t.size, &conc))
                    if not _tb_retry(&t):
                        break
                rows.append(InitialQuality2D(scope, _tb_str(&t, 0), cell,
                                             _tb_str(&t, 1), conc))
        finally:
            _tb_close(&t)
        return tuple(rows)

    def set_initial_quality(self, str species, double conc, *, tag=None, cell=None):
        """Add or replace an initial-concentration row (species units, >= 0).

        Give ``cell`` (0-based) or ``tag``; neither means the ``*`` row.
        Edit before initialization.
        """
        cdef int scope = 2 if cell is not None else (1 if tag else 0)
        cdef bytes t = (tag or '').encode('utf-8')
        cdef bytes sp = species.encode('utf-8')
        _check(swmm_2d_set_initial_quality(self._h(), scope, t,
                                           cell if cell is not None else -1, sp, conc))

    def remove_initial_quality(self, int index):
        """Remove an initial-quality row; later rows shift down."""
        _check(swmm_2d_remove_initial_quality(self._h(), index))

    @property
    def initial_bed_quality(self):
        """Authored [2D_INITIAL_BED_QUALITY] rows (:class:`InitialQuality2D`)."""
        cdef void* h = self._h()
        cdef int count = 0, index, scope = 0, cell = -1
        cdef double conc = 0
        cdef _TextBufs t
        _check(swmm_2d_initial_bed_quality_count(h, &count))
        rows = []
        _tb_open(&t, 2)
        try:
            for index in range(count):
                while True:
                    _check(swmm_2d_get_initial_bed_quality(h, index, &scope, t.p[0], t.size,
                                                           &cell, t.p[1], t.size, &conc))
                    if not _tb_retry(&t):
                        break
                rows.append(InitialQuality2D(scope, _tb_str(&t, 0), cell,
                                             _tb_str(&t, 1), conc))
        finally:
            _tb_close(&t)
        return tuple(rows)

    def set_initial_bed_quality(self, str species, double conc, *, tag=None, cell=None):
        """Add or replace an initial bed-porewater concentration row (species units, >= 0).

        Give ``cell`` (0-based) or ``tag``; neither means the ``*`` row.
        Edit before initialization.
        """
        cdef int scope = 2 if cell is not None else (1 if tag else 0)
        cdef bytes t = (tag or '').encode('utf-8')
        cdef bytes sp = species.encode('utf-8')
        _check(swmm_2d_set_initial_bed_quality(self._h(), scope, t,
                                           cell if cell is not None else -1, sp, conc))

    def remove_initial_bed_quality(self, int index):
        """Remove an initial bed-quality row; later rows shift down."""
        _check(swmm_2d_remove_initial_bed_quality(self._h(), index))

    def set_auto_backend_cpu(self, enabled=True):
        """Prefer CPU for unoverridden AUTO before initialization.

        Explicit backend and environment choices take precedence. This session
        policy is not serialized; reapply it after opening a model.
        """
        from operator import index
        _check(swmm_2d_set_auto_backend_cpu(self._h(), index(enabled)))

    @property
    def boundary_quality(self):
        """Authored [2D_BOUNDARY_QUALITY] rows (:class:`BoundaryQuality2D`)."""
        cdef void* h = self._h()
        cdef int count = 0, index, cell = 0, edge = 0
        cdef double conc = 0
        cdef _TextBufs t
        _check(swmm_2d_boundary_quality_count(h, &count))
        rows = []
        _tb_open(&t, 1)
        try:
            for index in range(count):
                while True:
                    _check(swmm_2d_get_boundary_quality(h, index, &cell, &edge,
                                                        t.p[0], t.size, &conc))
                    if not _tb_retry(&t):
                        break
                rows.append(BoundaryQuality2D(cell, edge, _tb_str(&t, 0), conc))
        finally:
            _tb_close(&t)
        return tuple(rows)

    def set_boundary_quality(self, int cell, int edge, str species, double conc):
        """Add or replace the inflow concentration of ``species`` through a
        boundary edge (species units, >= 0). Edit before initialization."""
        cdef bytes sp = species.encode('utf-8')
        _check(swmm_2d_set_boundary_quality(self._h(), cell, edge, sp, conc))

    def remove_boundary_quality(self, int index):
        """Remove a boundary-quality row; later rows shift down."""
        _check(swmm_2d_remove_boundary_quality(self._h(), index))

    def set_edge_bc_type(self, int tri_idx, int edge, bc_type):
        """Set the boundary condition type for a triangle edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @param bc_type: Boundary condition type.
        @type bc_type: L{SurfaceBoundaryType}
        @raise EngineError: If the C API rejects the assignment.
        """
        _check(swmm_2d_set_edge_bc_type(self._h(), tri_idx, edge,
                                        int(bc_type)))

    def get_edge_bc_head(self, int tri_idx, int edge) -> float:
        """Return the boundary head for a triangle edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @return: Boundary head value.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double head = 0.0
        _check(swmm_2d_get_edge_bc_head(self._h(), tri_idx, edge, &head))
        return head

    def set_edge_bc_head(self, int tri_idx, int edge, double head):
        """Set the boundary head for a triangle edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @param head: Boundary head value.
        @type head: float
        @raise EngineError: If the C API rejects the assignment.
        """
        _check(swmm_2d_set_edge_bc_head(self._h(), tri_idx, edge, head))

    def set_edge_bc_group(self, int tri_idx, int edge, str group):
        """Author a boundary group token without changing its hydraulic condition.

        Requires OPENED/BUILDING state and prepared boundary storage (call
        ``prepare_for_edit()`` first). Nonempty names require an exterior edge
        and cannot contain whitespace, INP delimiters or NUL. Empty clears the
        group. Names are UTF-8 metadata and do not change boundary flow or drag.
        """
        if "\0" in group:
            raise ValueError("Boundary group cannot contain NUL")
        cdef bytes b = group.encode("utf-8")
        _check(swmm_2d_set_edge_bc_group(self._h(), tri_idx, edge, b))

    def get_edge_wall_drag(self, int tri_idx, int edge) -> float:
        """Return dimensionless tangential WALL Cw (zero means free slip)."""
        cdef double cw = 0.0
        _check(swmm_2d_get_edge_wall_drag(self._h(), tri_idx, edge, &cw))
        return cw

    def set_edge_wall_drag(self, int tri_idx, int edge, double cw):
        """Author selected exterior WALL drag before a run: tau/rho=-Cw|ut|ut.

        Cw must be finite and nonnegative. CPU FULL_SWE, one tier and
        uncoupled hydraulics are required to execute positive wall drag.
        """
        _check(swmm_2d_set_edge_wall_drag(self._h(), tri_idx, edge, cw))

    def get_edge_bc_slope(self, int tri_idx, int edge) -> float:
        """Return the boundary slope for a triangle edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @return: Boundary slope.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double slope = 0.0
        _check(swmm_2d_get_edge_bc_slope(self._h(), tri_idx, edge, &slope))
        return slope

    def set_edge_bc_slope(self, int tri_idx, int edge, double slope):
        """Set the boundary slope for a triangle edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @param slope: Boundary slope.
        @type slope: float
        @raise EngineError: If the C API rejects the assignment.
        """
        _check(swmm_2d_set_edge_bc_slope(self._h(), tri_idx, edge, slope))

    def get_edge_bc_cum_flux(self, int tri_idx, int edge) -> float:
        """Return the cumulative boundary flux for a triangle edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @return: Cumulative boundary flux through the edge.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double cum_flux = 0.0
        _check(swmm_2d_get_edge_bc_cum_flux(self._h(), tri_idx, edge, &cum_flux))
        return cum_flux

    def get_edge_bc_flow(self, int tri_idx, int edge) -> float:
        """Return the prescribed flow per metre for a SPECIFIED_FLOW edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @return: Prescribed flow per metre of edge (C{m^3/s/m}).
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double flow = 0.0
        _check(swmm_2d_get_edge_bc_flow(self._h(), tri_idx, edge, &flow))
        return flow

    def set_edge_bc_flow(self, int tri_idx, int edge, double flow):
        """Set the prescribed flow per metre for a SPECIFIED_FLOW edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @param flow: Prescribed flow per metre of edge (C{m^3/s/m}).
        @type flow: float
        @raise EngineError: If the C API rejects the assignment.
        """
        _check(swmm_2d_set_edge_bc_flow(self._h(), tri_idx, edge, flow))

    def set_edge_bc_tseries_name(self, int tri_idx, int edge, str name):
        """Set the timeseries name driving a SPECIFIED_STAGE edge.

        The name is resolved against the model's timeseries registry on the
        next forcing-step lookup. Pass an empty string to clear the slot
        (reverting to the constant C{edge_bc_head}).

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @param name: Timeseries name, or C{""} to clear.
        @type name: str
        @raise EngineError: If the C API rejects the assignment.
        """
        cdef bytes b = name.encode("utf-8")
        _check(swmm_2d_set_edge_bc_tseries_name(self._h(), tri_idx, edge, b))

    def get_edge_bc_tseries_name(self, int tri_idx, int edge) -> str:
        """Return the timeseries name driving a SPECIFIED_STAGE edge.

        The mirror of L{set_edge_bc_tseries_name}, so an edit can be read
        back and verified.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @return: Timeseries name; C{""} when the slot is clear (the edge uses
            the constant C{edge_bc_head}).
        @rtype: str
        @raise EngineError: If the C API call fails.
        """
        cdef _TextBufs t
        _tb_open(&t, 1)
        try:
            while True:
                _check(swmm_2d_get_edge_bc_tseries_name(
                    self._h(), tri_idx, edge, t.p[0], t.size))
                if not _tb_retry(&t):
                    break
            return _tb_str(&t, 0)
        finally:
            _tb_close(&t)

    def set_edge_bc_flow_tseries_name(self, int tri_idx, int edge, str name):
        """Set the timeseries name driving a SPECIFIED_FLOW edge.

        Same resolution contract as L{set_edge_bc_tseries_name}. Pass an
        empty string to clear the slot.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @param name: Timeseries name, or C{""} to clear.
        @type name: str
        @raise EngineError: If the C API rejects the assignment.
        """
        cdef bytes b = name.encode("utf-8")
        _check(swmm_2d_set_edge_bc_flow_tseries_name(self._h(), tri_idx, edge, b))

    def get_edge_bc_flow_tseries_name(self, int tri_idx, int edge) -> str:
        """Return the timeseries name driving a SPECIFIED_FLOW edge.

        Same contract as L{get_edge_bc_tseries_name}.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @return: Timeseries name; C{""} when the slot is clear (no series
            bound).
        @rtype: str
        @raise EngineError: If the C API call fails.
        """
        cdef _TextBufs t
        _tb_open(&t, 1)
        try:
            while True:
                _check(swmm_2d_get_edge_bc_flow_tseries_name(
                    self._h(), tri_idx, edge, t.p[0], t.size))
                if not _tb_retry(&t):
                    break
            return _tb_str(&t, 0)
        finally:
            _tb_close(&t)

    def set_edge_bc_rating_curve_name(self, int tri_idx, int edge, str name):
        """Set the rating-curve name driving a RATING_CURVE edge.

        The stage-to-flow lookup is resolved against the model's curve
        registry on the next forcing-step lookup. Pass an empty string to
        clear the slot.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @param name: Rating-curve name, or C{""} to clear.
        @type name: str
        @raise EngineError: If the C API rejects the assignment.
        """
        cdef bytes b = name.encode("utf-8")
        _check(swmm_2d_set_edge_bc_rating_curve_name(self._h(), tri_idx, edge, b))

    def get_edge_bc_rating_curve_name(self, int tri_idx, int edge) -> str:
        """Return the rating-curve name driving a RATING_CURVE edge.

        Same contract as L{get_edge_bc_tseries_name}.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @return: Rating-curve name; C{""} when the slot is clear (no curve
            bound).
        @rtype: str
        @raise EngineError: If the C API call fails.
        """
        cdef _TextBufs t
        _tb_open(&t, 1)
        try:
            while True:
                _check(swmm_2d_get_edge_bc_rating_curve_name(
                    self._h(), tri_idx, edge, t.p[0], t.size))
                if not _tb_retry(&t):
                    break
            return _tb_str(&t, 0)
        finally:
            _tb_close(&t)

    # ------------------------------------------------------------------
    # Edge conveyance factor (§11A of docs/2dModelStrategy.md)
    # ------------------------------------------------------------------

    def get_edge_conveyance(self, int tri, int edge) -> float:
        """Return the per-edge conveyance factor in C{[0, 1]}.

        @param tri: Triangle index in C{[0, triangle_count)}.
        @type tri: int
        @param edge: Local edge index in C{{0, 1, 2}}.
        @type edge: int
        @return: Conveyance factor (1.0 = unrestricted, 0.0 = wall).
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef double c = 1.0
        _check(swmm_2d_get_edge_conveyance(self._h(), tri, edge, &c))
        return c

    def set_edge_conveyance(self, int tri, int edge, double conveyance):
        """Set the per-edge conveyance factor in C{[0, 1]}.

        For interior edges the value is mirrored to the partner slot on
        the neighbouring triangle so mass conservation is preserved.

        @param tri: Triangle index in C{[0, triangle_count)}.
        @type tri: int
        @param edge: Local edge index in C{{0, 1, 2}}.
        @type edge: int
        @param conveyance: New value in C{[0, 1]}.
        @type conveyance: float
        @raise EngineError: If the C API rejects the assignment.
        """
        _check(swmm_2d_set_edge_conveyance(self._h(), tri, edge, conveyance))

    def get_edge_conveyance_bulk(self):
        """Return a NumPy array of all per-edge conveyance factors.

        Length is C{triangle_count * edge_stride}, indexed C{[cell*stride + edge]}.
        """
        import numpy as np
        cdef int nt = 0
        _check(swmm_2d_triangle_count(self._h(), &nt))
        cdef int stride = 3
        _check(swmm_2d_edge_stride(self._h(), &stride))
        cdef double[::1] out = np.empty(nt * stride, dtype=np.float64)
        if nt == 0:
            return np.asarray(out)
        cdef void* eng = self._h()
        cdef double* p = &out[0]
        cdef int err
        with self._owner._operation(<uintptr_t>eng):
            with nogil:
                err = swmm_2d_get_edge_conveyance_bulk(eng, p)
        _check(err)
        return np.asarray(out)

    def reset_edge_conveyance(self):
        """Reset every edge's conveyance factor to 1.0 (unrestricted)."""
        _check(swmm_2d_reset_edge_conveyance(self._h()))

    # ------------------------------------------------------------------
    # Per-cell infiltration (plan §5.5, track I)
    # ------------------------------------------------------------------

    @property
    def infiltration(self):
        """``surface2d.infiltration`` — the L{Infiltration2DView} sub-view.

        Per-cell infiltration for the C{GROUNDWATER OFF} path: options,
        the tag-default mapping, per-cell overrides, and the held-rate /
        cumulative-depth readers.

        @return: The cached L{Infiltration2DView} for this mesh.
        @rtype: Infiltration2DView
        """
        self._h()
        if self._infiltration is None:
            self._infiltration = Infiltration2DView(self._owner)
        return self._infiltration

    @property
    def rainfall_tags(self):
        """``surface2d.rainfall_tags`` — region tag → L{Rainfall2DRow} mapping.

        @return: The cached L{Rainfall2DTags} for this mesh.
        @rtype: Rainfall2DTags
        """
        self._h()
        if self._rainfall_tags is None:
            self._rainfall_tags = Rainfall2DTags(self._owner)
        return self._rainfall_tags


# ========================================================================
# Rainfall by region tag — [2D_RAINFALL]
# ========================================================================

Rainfall2DRow = namedtuple("Rainfall2DRow", "gage factor", defaults=(1.0,))
Rainfall2DRow.__doc__ = """One C{[2D_RAINFALL]} row: a rain gage index and a factor on its rainfall."""


class Rainfall2DTags(MutableMapping):
    """``surface2d.rainfall_tags`` — region tag → L{Rainfall2DRow} mapping.

    Mirrors C{[2D_RAINFALL]}: every cell carrying the tag takes the gage's
    rainfall times the factor, and every other cell follows
    C{[2D_OPTIONS] RAINFALL_MODE}.

    .. code-block:: python

        tags = solver.surface2d.rainfall_tags
        tags["URBAN"] = Rainfall2DRow(gage=1, factor=0.8)
        tags["PARK"] = {"gage": "RG2"}      # a gage ID works too; factor 1
        del tags["PARK"]

    Assignment is only accepted before the solver initializes, when the tags
    are matched to the mesh; a tag on no cell is an error there.
    """

    def __init__(self, owner):
        self._owner = resolve_owner(owner)
        self._generation = self._owner.generation

    def _address(self):
        if self._generation != self._owner.generation:
            raise StaleObjectError("Rainfall tags were invalidated")
        return self._owner.handle

    def __len__(self):
        cdef void* eng = <void*><uintptr_t>self._address()
        cdef int n = 0
        _check(swmm_2d_rainfall_tags_count(eng, &n))
        return n

    def _tags(self):
        """Return the tags in file order."""
        cdef void* eng = <void*><uintptr_t>self._address()
        cdef int n = 0
        cdef _TextBufs t
        cdef int i
        _check(swmm_2d_rainfall_tags_count(eng, &n))
        out = []
        _tb_open(&t, 1)
        try:
            for i in range(n):
                while True:
                    _check(swmm_2d_rainfall_tags_get_tag(eng, i, t.p[0], t.size))
                    if not _tb_retry(&t):
                        break
                out.append(_tb_str(&t, 0))
        finally:
            _tb_close(&t)
        return out

    def __iter__(self):
        return iter(self._tags())

    def __getitem__(self, key):
        cdef void* eng = <void*><uintptr_t>self._address()
        cdef int gage = -1
        cdef double factor = 0.0
        cdef int i
        tags = self._tags()
        for i in range(len(tags)):
            if tags[i] != key:
                continue
            _check(swmm_2d_rainfall_tags_get(eng, i, &gage, &factor))
            return Rainfall2DRow(gage, factor)
        raise KeyError(key)

    def __setitem__(self, key, value):
        cdef void* eng = <void*><uintptr_t>self._address()
        cdef bytes tag = str(key).encode("utf-8")
        cdef bytes gage_id
        cdef int gage
        row = Rainfall2DRow(**value) if isinstance(value, Mapping) else Rainfall2DRow(*value)
        if isinstance(row.gage, str):
            gage_id = row.gage.encode("utf-8")
            gage = swmm_gage_index(eng, gage_id)
            if gage < 0:
                raise KeyError(row.gage)
        else:
            gage = int(row.gage)
        _check(swmm_2d_rainfall_tags_set(eng, tag, gage, float(row.factor)))

    def __delitem__(self, key):
        cdef void* eng = <void*><uintptr_t>self._address()
        cdef bytes tag
        if key not in self:
            raise KeyError(key)
        tag = str(key).encode("utf-8")
        _check(swmm_2d_rainfall_tags_remove(eng, tag))

    def __repr__(self):
        try:
            return f"<Rainfall2DTags {sorted(self)}>"
        except Exception:
            return "<Rainfall2DTags (unavailable)>"


# ========================================================================
# Per-cell infiltration (plan §5.5.6, track I step I6)
# ========================================================================

Infil2DRow = namedtuple(
    "Infil2DRow", "method params dest",
    defaults=((0.0, 0.0, 0.0, 0.0, 0.0), SurfaceInfilDest.LOST),
)
Infil2DRow.__doc__ = """One infiltration specification.

``method`` is a L{SurfaceInfilMethod}, or ``None`` for "no infiltration
model" (the C{NONE} token). ``params`` is a tuple of up to five
POSITIONAL values in B{PROJECT UNITS} — the same numbers a user types
into a legacy C{[INFILTRATION]} row (in/hr and in on a US-C{FLOW_UNITS}
project, mm/hr and mm on SI):

    ==================  =========  ====  ============  ============  ====
    method              params[0]  [1]   [2]           [3]           [4]
    ==================  =========  ====  ============  ============  ====
    HORTON              f0         fmin  decay (1/hr)  dry_time (d)  Fmax
    MOD_HORTON          f0         fmin  decay (1/hr)  dry_time (d)  Fmax
    GREEN_AMPT          suction    Ks    IMD           --            --
    MOD_GREEN_AMPT      suction    Ks    IMD           --            --
    CURVE_NUMBER        CN         --    dry_time (d)  --            --
    CONSTANT            rate       --    --            --            --
    ==================  =========  ====  ============  ============  ====

``dest`` is a L{SurfaceInfilDest}; only C{LOST} is routed in this release.
"""

Infil2DCell = namedtuple("Infil2DCell", "row is_override")
Infil2DCell.__doc__ = """The infiltration specification in force at one cell.

Unpacks as ``row, is_override = surface2d.infiltration.cell(tri)``.
``is_override`` is C{True} when the row came from the per-cell
C{[2D_INFILTRATION]} layer rather than a tag / C{'*'} default.
"""


cdef void _infil_row_to_c(object row, SWMM_Infil2DRow* out) except *:
    """Fill a C{SWMM_Infil2DRow} from an L{Infil2DRow} (or a NONE row).

    @param row: The row to convert; C{None} or a row whose C{method} is
        C{None} produces the C{NONE} specification.
    @raise ValueError: If more than five parameters are supplied.
    """
    cdef int k
    out.has_method = 0
    out.method = 0
    for k in range(5):
        out.p[k] = 0.0
    out.dest = <int>SurfaceInfilDest.LOST

    if row is None or row.method is None:
        return

    params = tuple(row.params) if row.params is not None else ()
    if len(params) > 5:
        raise ValueError(
            f"at most 5 infiltration parameters, got {len(params)}")

    out.has_method = 1
    out.method = <int>int(SurfaceInfilMethod(row.method))
    for k in range(len(params)):
        out.p[k] = float(params[k])
    out.dest = <int>int(SurfaceInfilDest(row.dest))


cdef object _infil_row_from_c(SWMM_Infil2DRow* c):
    """Build an L{Infil2DRow} from a C{SWMM_Infil2DRow}."""
    cdef object params = (c.p[0], c.p[1], c.p[2], c.p[3], c.p[4])
    if not c.has_method:
        return Infil2DRow(None, params, SurfaceInfilDest.LOST)
    return Infil2DRow(SurfaceInfilMethod(c.method), params,
                      SurfaceInfilDest(c.dest))


class Infil2DDefaults(MutableMapping):
    """``surface2d.infiltration.defaults`` — tag → L{Infil2DRow} mapping.

    Mirrors C{[2D_INFILTRATION_DEFAULTS]}. The key C{"*"} is the mesh-wide
    fallback; every other key matches the C{TAG} column of
    C{[2D_TRIANGLES]}. Resolution order is
    C{per-cell override > tag row > '*' row > none}.

    .. code-block:: python

        infil = solver.surface2d.infiltration
        infil.defaults["*"] = Infil2DRow(None)                  # no default
        infil.defaults["LAWN"] = Infil2DRow(
            SurfaceInfilMethod.HORTON, (3.0, 0.5, 4.14, 7.0, 0.0))
        del infil.defaults["WOODS"]

    Assignment is only accepted before the solver initializes — see
    L{Infiltration2DView} for the staleness rule.
    """

    def __init__(self, owner):
        self._owner = resolve_owner(owner)
        self._generation = self._owner.generation

    def _address(self):
        if self._generation != self._owner.generation:
            raise StaleObjectError("Infiltration defaults were invalidated")
        return self._owner.handle

    def __len__(self):
        cdef void* eng = <void*><uintptr_t>self._address()
        cdef int n = 0
        _check(swmm_infil2d_defaults_count(eng, &n))
        return n

    def _tags(self):
        """Return the authored tags in file order (C{'*'} may be anywhere)."""
        cdef void* eng = <void*><uintptr_t>self._address()
        cdef int n = 0
        cdef _TextBufs t
        cdef int i
        _check(swmm_infil2d_defaults_count(eng, &n))
        out = []
        _tb_open(&t, 1)
        try:
            for i in range(n):
                while True:
                    _check(swmm_infil2d_get_default_tag(eng, i, t.p[0], t.size))
                    if not _tb_retry(&t):
                        break
                out.append(_tb_str(&t, 0))
        finally:
            _tb_close(&t)
        return out

    def __iter__(self):
        # Materialised deliberately: a generator would put the C text
        # buffer in a closure, which Cython cannot do.
        return iter(self._tags())

    def __getitem__(self, key):
        cdef void* eng = <void*><uintptr_t>self._address()
        cdef SWMM_Infil2DRow row
        cdef int i
        tags = self._tags()
        for i in range(len(tags)):
            if tags[i] != key:
                continue
            _check(swmm_infil2d_get_default(eng, i, &row))
            return _infil_row_from_c(&row)
        raise KeyError(key)

    def __setitem__(self, key, value):
        cdef void* eng = <void*><uintptr_t>self._address()
        cdef bytes tag = str(key).encode("utf-8")
        cdef SWMM_Infil2DRow row
        _infil_row_to_c(value, &row)
        _check(swmm_infil2d_set_default(eng, tag, &row))

    def __delitem__(self, key):
        cdef void* eng = <void*><uintptr_t>self._address()
        cdef bytes tag
        if key not in self:
            raise KeyError(key)
        tag = str(key).encode("utf-8")
        _check(swmm_infil2d_remove_default(eng, tag))

    def __repr__(self):
        try:
            return f"<Infil2DDefaults {sorted(self)}>"
        except Exception:
            return "<Infil2DDefaults (unavailable)>"


cdef class Infiltration2DView:
    """``surface2d.infiltration`` — per-cell infiltration on the 2D mesh.

    The C{GROUNDWATER OFF} loss model (plan §5.5): a held per-cell rate,
    recomputed on the C{INFIL_STEP} cadence and consumed by the explicit
    marcher. Wraps C{openswmm_infil2d.h}.

    .. code-block:: python

        infil = solver.surface2d.infiltration
        infil.infil_step = 300.0                       # seconds
        infil.defaults["LAWN"] = Infil2DRow(
            SurfaceInfilMethod.HORTON, (3.0, 0.5, 4.14, 7.0, 0.0))
        infil.set_cells([12, 13, 14], Infil2DRow(
            SurfaceInfilMethod.CURVE_NUMBER, (85.0, 0.0, 7.0)))

        row, is_override = infil.cell(12)
        f = infil.rate()          # m/s, per triangle
        F = infil.cumulative()    # m,   per triangle
        infil.total_volume        # m^3, the infil_out ledger row

    B{Units.} Row parameters are in B{project units} (see L{Infil2DRow});
    every readback channel is SI, like the rest of the 2D API.

    B{Staleness.} Parameters are baked into per-cell kernel state once,
    when the 2D surface initializes, and there is no per-cell re-init path.
    Every writer here therefore raises C{LifecycleError} (engine
    C{SWMM_ERR_LIFECYCLE}) once the solver has been initialized; edit in the
    opened state, then initialize.

    @ivar _engine: Internal pointer to the underlying C{SWMM_Engine} handle.
    """

    cdef object _owner
    cdef long long _generation
    cdef object _defaults

    def __cinit__(self, owner):
        self._owner = resolve_owner(owner)
        self._generation = self._owner.generation
        self._defaults = None

    cdef void* _h(self) except NULL:
        if self._generation != self._owner.generation:
            raise StaleObjectError("Infiltration view was invalidated")
        return <void*><uintptr_t>self._owner.handle

    def authored_rows(self):
        """Ordered raw records with cell/tag, row and destination inheritance flag."""
        cdef int count = 0
        cdef void* h = self._h()
        _check(swmm_infil2d_get_authored_rows(h, NULL, 0, &count))
        cdef SWMM_Infil2DAuthoredRow* rows = <SWMM_Infil2DAuthoredRow*>calloc(max(count, 1), sizeof(SWMM_Infil2DAuthoredRow))
        if rows == NULL:
            raise MemoryError()
        try:
            _check(swmm_infil2d_get_authored_rows(h, rows, count, &count))
            result = []
            for i in range(count):
                result.append(dict(cell=rows[i].cell, tag=rows[i].tag.decode('utf-8'),
                    row=Infil2DRow(SurfaceInfilMethod(rows[i].row.method) if rows[i].row.has_method else None,
                        tuple(rows[i].row.p[j] for j in range(5)), SurfaceInfilDest(rows[i].row.dest)),
                    dest_explicit=bool(rows[i].dest_explicit)))
            return result
        finally:
            free(rows)

    def replace_authored_rows(self, records):
        """Atomically restore ordered records before initialization, including duplicates.

        Preserves obsolete destinations for migration/undo; initialization
        still rejects unsupported routing. Invalid batches change nothing.
        """
        values = list(records)
        cdef int count = len(values)
        cdef SWMM_Infil2DAuthoredRow* rows = <SWMM_Infil2DAuthoredRow*>calloc(max(count, 1), sizeof(SWMM_Infil2DAuthoredRow))
        cdef bytes tag
        if rows == NULL:
            raise MemoryError()
        try:
            from operator import index
            for i, record in enumerate(values):
                rows[i].cell = index(record["cell"])
                tag = record["tag"].encode('utf-8')
                if len(tag) >= 4096 or b"\0" in tag:
                    raise ValueError("Tags must fit 4095 UTF-8 bytes and contain no NUL")
                memcpy(rows[i].tag, <const char*>tag, len(tag) + 1)
                _infil_row_to_c(record["row"], &rows[i].row)
                rows[i].row.dest = int(SurfaceInfilDest(record["row"].dest))
                rows[i].dest_explicit = bool(record["dest_explicit"])
            _check(swmm_infil2d_replace_authored_rows(self._h(), rows, count))
        finally:
            free(rows)

    def ownership(self, int cell):
        """Return (owner, aquifer row, conflict) before initialization.

        Owners: 0 disabled, 1 surface bank, 2 aquifer. Conflicts: 0 none,
        1 explicit cell method, 2 obsolete destination. Aquifer row -1 is implicit.
        """
        cdef int owner = 0, aquifer_row = -1, conflict = 0
        _check(swmm_infil2d_get_ownership(self._h(), cell, &owner, &aquifer_row, &conflict))
        return owner, aquifer_row, conflict

    def ownership_bulk(self):
        """Owned integer arrays (owners, aquifer rows, conflicts) for all cells."""
        cdef int n = 0, written = 0
        cdef void* h = self._h()
        _check(swmm_2d_triangle_count(h, &n))
        cdef int[::1] owners = np.zeros(max(n, 1), dtype=np.intc)
        cdef int[::1] aquifer_rows = np.zeros(max(n, 1), dtype=np.intc)
        cdef int[::1] conflicts = np.zeros(max(n, 1), dtype=np.intc)
        _check(swmm_infil2d_get_ownership_bulk(h, &owners[0], &aquifer_rows[0], &conflicts[0], n, &written))
        return np.asarray(owners)[:written], np.asarray(aquifer_rows)[:written], np.asarray(conflicts)[:written]

    # -- options -------------------------------------------------------

    @property
    def infil_step(self) -> float:
        """Evaluation cadence in B{seconds} (C{[2D_INFILTRATION_OPTIONS]}).

        C{<= 0} means "use the project C{WET_STEP}", which the 2D surface
        resolves when it initializes. The value reported is the authored
        one, not the resolved one.

        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        cdef SWMM_Infil2DOptions opts
        _check(swmm_infil2d_get_options(self._h(), &opts))
        return opts.infil_step

    @infil_step.setter
    def infil_step(self, double seconds) -> None:
        cdef SWMM_Infil2DOptions opts
        opts.infil_step = seconds
        _check(swmm_infil2d_set_options(self._h(), &opts))

    # -- tag defaults --------------------------------------------------

    @property
    def defaults(self):
        """The C{[2D_INFILTRATION_DEFAULTS]} tag → L{Infil2DRow} mapping.

        @rtype: Infil2DDefaults
        """
        self._h()
        if self._defaults is None:
            self._defaults = Infil2DDefaults(self._owner)
        return self._defaults

    # -- per-cell overrides --------------------------------------------

    def cell(self, int tri):
        """Return the infiltration specification in force at one triangle.

        After the solver initializes this is the B{resolved} row, with
        C{is_override} reporting the resolved provenance. Before it
        initializes only the per-cell override layer is visible, so a cell
        carrying no override reports a C{NONE} row even when a tag or
        C{'*'} default would later apply.

        @param tri: Triangle index (0-based).
        @type tri: int
        @return: C{(row, is_override)}.
        @rtype: Infil2DCell
        @raise EngineError: If the C API call fails.
        """
        cdef SWMM_Infil2DRow row
        cdef int is_override = 0
        _check(swmm_infil2d_get_cell(self._h(), tri, &row, &is_override))
        return Infil2DCell(_infil_row_from_c(&row), bool(is_override))

    def set_cell(self, int tri, row) -> None:
        """Set (or clear) the per-cell override of one triangle.

        C{row=None} CLEARS the override so the cell falls back to its tag
        row / the C{'*'} row. That differs from an L{Infil2DRow} whose
        C{method} is C{None}, which stores an explicit C{NONE} override and
        so suppresses the defaults for that cell.

        @param tri: Triangle index (0-based).
        @type tri: int
        @param row: Row to store (parameters in B{project units}), or
            C{None} to clear the override.
        @type row: Infil2DRow or None
        @raise EngineError: If the C API rejects the assignment (including
            after the solver has been initialized).
        """
        cdef SWMM_Infil2DRow crow
        if row is None:
            _check(swmm_infil2d_set_cell(self._h(), tri, NULL))
            return
        _infil_row_to_c(row, &crow)
        _check(swmm_infil2d_set_cell(self._h(), tri, &crow))

    def set_cells(self, tris, row) -> None:
        """Assign one specification to many triangles in a single call.

        The select-many-cells-then-assign entry point: one validation pass,
        then one apply. B{All-or-nothing} — if any index is out of range
        nothing at all is written. An empty C{tris} is a no-op.

        @param tris: Iterable of 0-based triangle indices.
        @type tris: sequence[int]
        @param row: Row to store on every listed triangle (parameters in
            B{project units}), or C{None} to clear their overrides.
        @type row: Infil2DRow or None
        @raise EngineError: If the C API rejects the assignment.
        """
        cdef SWMM_Infil2DRow crow
        cdef np.ndarray[int, ndim=1] arr = np.ascontiguousarray(
            tris, dtype=np.intc).reshape(-1)
        cdef int n = <int>arr.shape[0]
        if n == 0:
            return
        if row is None:
            _check(swmm_infil2d_set_cells(self._h(), <int*>arr.data, n, NULL))
            return
        _infil_row_to_c(row, &crow)
        _check(swmm_infil2d_set_cells(self._h(), <int*>arr.data, n, &crow))

    # -- state readback (SI) -------------------------------------------

    def rate(self):
        """Return the held per-cell infiltration rate as a NumPy array.

        Units are B{m/s}, C{>= 0}, one entry per triangle. The rate is
        recomputed on the C{INFIL_STEP} cadence and held constant between
        updates. A mesh with no resolved model returns all zeros.

        @rtype: np.ndarray
        @raise EngineError: If the C API call fails.
        """
        cdef int nt = 0
        _check(swmm_2d_triangle_count(self._h(), &nt))
        cdef double[::1] out = np.zeros(max(nt, 1), dtype=np.float64)
        cdef double* p = &out[0]
        cdef void* eng = self._h()
        cdef int err
        with self._owner._operation(<uintptr_t>eng):
            with nogil:
                err = swmm_infil2d_get_rate_bulk(eng, p, nt if nt > 0 else 1)
        _check(err)
        return np.asarray(out)[:nt]

    def frozen_ground(self):
        """Return the frozen-ground state of the mesh cells as three NumPy arrays.

        ``(temperature, frozen_fraction, infiltration_factor)``: the ground slab temperature in
        degrees Celsius, the frozen share of its freezable water (0 to 1) and the multiplier
        applied to the cell's intake (0 to 1), one entry per triangle. A cell that no
        ``[2D_FROZEN_GROUND]`` row covers reports 0, 0 and 1.

        @rtype: tuple[np.ndarray, np.ndarray, np.ndarray]
        @raise EngineError: If the C API call fails.
        """
        cdef int nt = 0
        _check(swmm_2d_triangle_count(self._h(), &nt))
        cdef double[::1] t = np.zeros(max(nt, 1), dtype=np.float64)
        cdef double[::1] frozen = np.zeros(max(nt, 1), dtype=np.float64)
        cdef double[::1] factor = np.ones(max(nt, 1), dtype=np.float64)
        cdef double* pt = &t[0]
        cdef double* pf = &frozen[0]
        cdef double* po = &factor[0]
        cdef void* eng = self._h()
        cdef int err
        with self._owner._operation(<uintptr_t>eng):
            with nogil:
                err = swmm_infil2d_get_frozen_ground_bulk(eng, pt, pf, po, nt if nt > 0 else 1)
        _check(err)
        return np.asarray(t)[:nt], np.asarray(frozen)[:nt], np.asarray(factor)[:nt]

    def cumulative(self):
        """Return the cumulative infiltrated depth per cell as a NumPy array.

        Units are B{m}, one entry per triangle — the C{infil_cum} sidecar
        variable. A mesh with no resolved model returns all zeros.

        @rtype: np.ndarray
        @raise EngineError: If the C API call fails.
        """
        cdef int nt = 0
        _check(swmm_2d_triangle_count(self._h(), &nt))
        cdef double[::1] out = np.zeros(max(nt, 1), dtype=np.float64)
        cdef double* p = &out[0]
        cdef void* eng = self._h()
        cdef int err
        with self._owner._operation(<uintptr_t>eng):
            with nogil:
                err = swmm_infil2d_get_cum_bulk(eng, p, nt if nt > 0 else 1)
        _check(err)
        return np.asarray(out)[:nt]

    @property
    def total_volume(self) -> float:
        """Cumulative 2D infiltration loss in B{m³} (the C{infil_out} row).

        The whole-domain companion to L{cumulative}. Requires the 2D mass
        balance to be live (the same contract as
        C{Surface2D.get_mass_balance}).

        @rtype: float
        @raise EngineError: If the 2D mass balance is not active.
        """
        cdef double v = 0.0
        _check(swmm_infil2d_get_total_volume(self._h(), &v))
        return v

    def __repr__(self) -> str:
        try:
            return (f"<Infiltration2DView infil_step={self.infil_step} "
                    f"defaults={len(self.defaults)}>")
        except Exception:
            return "<Infiltration2DView (unavailable)>"



ForestNode = namedtuple("ForestNode", "v1 v2 v3 level is_leaf")
ForestClosure = namedtuple("ForestClosure", "x y z triangles node level green")


cdef class RefinementForest:
    """A red-green refinement forest over a base triangle mesh: the tool a
    mesher builds a C{[2D_REFINEMENT]} tree with (AMR A2').

    Build it from the base mesh, L{refine} the leaves the terrain asks for,
    give the new midpoints their elevations with L{set_vertex_z}, then write
    L{closure} as the model's C{[2D_VERTICES]}/C{[2D_TRIANGLES]} and L{rows}
    (or L{section}) as its C{[2D_REFINEMENT]}. Standalone: no engine needed.
    """

    cdef void* _f

    def __cinit__(self, x, y, z, triangles):
        self._f = NULL
        cdef np.ndarray[np.float64_t, ndim=1, mode="c"] ax = np.ascontiguousarray(x, dtype=np.float64)
        cdef np.ndarray[np.float64_t, ndim=1, mode="c"] ay = np.ascontiguousarray(y, dtype=np.float64)
        cdef np.ndarray[np.float64_t, ndim=1, mode="c"] az = np.ascontiguousarray(z, dtype=np.float64)
        cdef np.ndarray[np.int32_t, ndim=2, mode="c"] tri = np.ascontiguousarray(
            np.asarray(triangles, dtype=np.int32).reshape(-1, 3))
        if ax.shape[0] != ay.shape[0] or ax.shape[0] != az.shape[0]:
            raise ValueError("x, y and z must have one entry per vertex")
        self._f = swmm_2d_forest_create(<int>ax.shape[0], <const double*>ax.data,
                                        <const double*>ay.data, <const double*>az.data,
                                        <int>tri.shape[0], <const int*>tri.data)
        if self._f == NULL:
            raise ValueError(swmm_2d_forest_last_error().decode("utf-8", "replace"))

    def __dealloc__(self):
        if self._f != NULL:
            swmm_2d_forest_destroy(self._f)
            self._f = NULL

    cdef void* _h(self) except NULL:
        if self._f == NULL:
            raise StaleObjectError("RefinementForest is closed")
        return self._f

    def _counts(self):
        cdef int nv = 0, nn = 0, nl = 0
        _check(swmm_2d_forest_counts(self._h(), &nv, &nn, &nl))
        return nv, nn, nl

    @property
    def vertex_count(self) -> int:
        """Base vertices plus the midpoints made so far."""
        return self._counts()[0]

    @property
    def node_count(self) -> int:
        """Tree nodes: base triangles plus four per split."""
        return self._counts()[1]

    @property
    def leaf_count(self) -> int:
        """Red leaves (the cells before green closure)."""
        return self._counts()[2]

    def leaves(self):
        """The red leaves' node ids in leaf order (base order, then depth first)."""
        cdef int n = self._counts()[2]
        cdef np.ndarray[np.int32_t, ndim=1, mode="c"] ids = np.zeros(max(n, 1), dtype=np.int32)
        _check(swmm_2d_forest_leaves(self._h(), <int*>ids.data, max(n, 1)))
        return ids[:n]

    def node(self, int node):
        """A node's three vertex ids, level (0 for a base triangle) and leaf flag."""
        cdef int v1 = 0, v2 = 0, v3 = 0, level = 0, leaf = 0
        _check(swmm_2d_forest_node(self._h(), node, &v1, &v2, &v3, &level, &leaf))
        return ForestNode(v1, v2, v3, level, bool(leaf))

    def refine(self, nodes) -> int:
        """Split the listed leaves red, with the balance and closure splits that
        follow; returns the number of red splits made. New midpoints start at
        the mean elevation of their edge's ends."""
        cdef np.ndarray[np.int32_t, ndim=1, mode="c"] ids = np.ascontiguousarray(
            np.asarray(nodes, dtype=np.int32).reshape(-1))
        cdef int made = 0
        _check(swmm_2d_forest_refine(self._h(), <const int*>ids.data, <int>ids.shape[0], &made))
        return made

    def vertex(self, int vertex):
        """C{(x, y, z)} of one vertex."""
        cdef double x = 0.0, y = 0.0, z = 0.0
        _check(swmm_2d_forest_vertex_get_xyz(self._h(), vertex, &x, &y, &z))
        return x, y, z

    def vertices(self):
        """C{(x, y, z)} float64 arrays over every vertex, base vertices first."""
        cdef int n = self._counts()[0]
        cdef np.ndarray[np.float64_t, ndim=1, mode="c"] x = np.zeros(n, dtype=np.float64)
        cdef np.ndarray[np.float64_t, ndim=1, mode="c"] y = np.zeros(n, dtype=np.float64)
        cdef np.ndarray[np.float64_t, ndim=1, mode="c"] z = np.zeros(n, dtype=np.float64)
        _check(swmm_2d_forest_vertices(self._h(), <double*>x.data, <double*>y.data,
                                       <double*>z.data, n))
        return x, y, z

    def set_vertex_z(self, int vertex, double z):
        """Set one vertex's elevation (a terrain sample at a new midpoint)."""
        _check(swmm_2d_forest_set_vertex_z(self._h(), vertex, z))

    def set_vertex_z_bulk(self, vertices, z):
        """Set the elevations of several vertices at once."""
        cdef np.ndarray[np.int32_t, ndim=1, mode="c"] ids = np.ascontiguousarray(
            np.asarray(vertices, dtype=np.int32).reshape(-1))
        cdef np.ndarray[np.float64_t, ndim=1, mode="c"] zs = np.ascontiguousarray(
            np.asarray(z, dtype=np.float64).reshape(-1))
        if ids.shape[0] != zs.shape[0]:
            raise ValueError("vertices and z must have the same length")
        _check(swmm_2d_forest_set_vertex_z_bulk(self._h(), <const int*>ids.data,
                                                <const double*>zs.data, <int>ids.shape[0]))

    def terrain_error(self, int node) -> float:
        """The terrain a node hides: the largest distance from the plane through
        its corners to a midpoint inside it. 0 for a node never split."""
        cdef double e = 0.0
        _check(swmm_2d_forest_terrain_error(self._h(), node, &e))
        return e

    def closure(self):
        """The conforming closure (the mesh to write): C{x, y, z} per vertex and,
        per cell, C{triangles} C{(n, 3)}, the tree C{node}, its C{level} and a
        C{green} flag for the halves that close a hanging node."""
        cdef int nv = 0, nc = 0
        cdef void* f = self._h()
        _check(swmm_2d_forest_closure_counts(f, &nv, &nc))
        cdef np.ndarray[np.float64_t, ndim=1, mode="c"] x = np.zeros(nv, dtype=np.float64)
        cdef np.ndarray[np.float64_t, ndim=1, mode="c"] y = np.zeros(nv, dtype=np.float64)
        cdef np.ndarray[np.float64_t, ndim=1, mode="c"] z = np.zeros(nv, dtype=np.float64)
        _check(swmm_2d_forest_closure_vertices(f, <double*>x.data, <double*>y.data,
                                               <double*>z.data, nv))
        cdef np.ndarray[np.int32_t, ndim=2, mode="c"] tri = np.zeros((nc, 3), dtype=np.int32)
        cdef np.ndarray[np.int32_t, ndim=1, mode="c"] node = np.zeros(nc, dtype=np.int32)
        cdef np.ndarray[np.int32_t, ndim=1, mode="c"] level = np.zeros(nc, dtype=np.int32)
        cdef np.ndarray[np.int32_t, ndim=1, mode="c"] green = np.zeros(nc, dtype=np.int32)
        _check(swmm_2d_forest_closure_cells(f, <int*>tri.data, <int*>node.data,
                                            <int*>level.data, <int*>green.data, nc))
        return ForestClosure(x, y, z, tri, node, level, green)

    def rows(self):
        """The C{[2D_REFINEMENT]} rows that re-create the tree, numbered as the
        closure is: C{base} C{(n, 3)} and C{split} C{(m, 4)} int32 arrays, the
        form L{Surface2D.set_refinement} takes."""
        cdef int nb = 0, ns = 0
        cdef void* f = self._h()
        _check(swmm_2d_forest_rows_counts(f, &nb, &ns))
        cdef np.ndarray[np.int32_t, ndim=2, mode="c"] base = np.zeros((nb, 3), dtype=np.int32)
        cdef np.ndarray[np.int32_t, ndim=2, mode="c"] split = np.zeros((ns, 4), dtype=np.int32)
        _check(swmm_2d_forest_rows(f, <int*>base.data, nb * 3, <int*>split.data, ns * 4))
        return base, split

    def section(self) -> str:
        """The C{[2D_REFINEMENT]} section as text, ready to append to a .inp or .2dm."""
        cdef int needed = 0
        cdef void* f = self._h()
        _check(swmm_2d_forest_section(f, NULL, 0, &needed))
        cdef np.ndarray[np.uint8_t, ndim=1, mode="c"] buf = np.zeros(max(needed, 1), dtype=np.uint8)
        _check(swmm_2d_forest_section(f, <char*>buf.data, max(needed, 1), NULL))
        return (<const char*>buf.data).decode("utf-8", "replace")

    def __repr__(self):
        try:
            nv, nn, nl = self._counts()
            return f"<RefinementForest vertices={nv} nodes={nn} leaves={nl}>"
        except Exception:
            return "<RefinementForest (closed)>"

cdef extern from "openswmm/engine/openswmm_2d.h":
    int swmm_2d_get_rainfall_bulk(void*, double*) noexcept nogil
    int swmm_2d_get_rain_volume_bulk(void*, double*) noexcept nogil
    int swmm_2d_get_coupling_volume_bulk(void*, double*) noexcept nogil
    int swmm_2d_get_node_spill_withheld_bulk(void*, double*) noexcept nogil
    int swmm_2d_get_rainfall_weights(void*, int, int*, int*, double*, int, int*)
    int swmm_2d_output_variable_count()
    const char* swmm_2d_output_variable_name(int)
    unsigned swmm_2d_output_variable_mask(const char*)
    const char* swmm_2d_output_variable_text(unsigned)

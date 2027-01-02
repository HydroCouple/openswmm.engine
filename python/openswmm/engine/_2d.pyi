from ._snow2d import MeshSnow

from typing import Any, Mapping
from ._coupling import DomainSources, SourceReceipt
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

Type stubs for :mod:`openswmm.engine._2d`.

The :class:`Surface2D` class provides read/write access to the optional 2D
surface routing module (requires ``OPENSWMM_BUILD_2D=ON``).
"""

from collections.abc import Iterator, MutableMapping, Sequence
from typing import Any, NamedTuple

import numpy as np
import numpy.typing as npt

from ._surface_quality import SurfaceQuality
from ._groundwater import Groundwater
from ._solver import Solver
from ._model import ModelBuilder

from ._enums import (
    SurfaceForcingMode,
    ForcingPersist,
    SurfaceBoundaryType,
    NodeCoupling2DType,
    SurfaceInfilMethod,
    SurfaceInfilDest,
)


class InitialQuality2D(NamedTuple):
    scope: int
    tag: str
    cell: int
    species: str
    conc: float

class HoleCells2D(NamedTuple):
    """The cells around the mesh hole holding one outline.

    C{hole} is equal for outlines in one hole, -1 for an outline in no hole
    and -2 for one with no usable shape; C{cells} is empty for both.
    """

    hole: int
    perimeter: float
    cells: npt.NDArray[np.intc]
    fractions: npt.NDArray[np.float64]


class BoundaryQuality2D(NamedTuple):
    cell: int
    edge: int
    species: str
    conc: float

class Surface2D:
    """Read/write interface to the optional 2D surface routing module.

    The module solves the depth-averaged shallow-water equations on an
    unstructured mixed-cell mesh and is integrated in time with the
    explicit local-inertial finite-volume marcher. Two-way coupling with
    the 1D drainage network is supported per-vertex and per-triangle.

    Example::

        from openswmm.engine import Solver
        from openswmm.engine._2d import Surface2D

        with Solver("model.inp", "model.rpt", "model.out") as s:
            mesh = s.surface2d
            if mesh.is_active:
                depths = mesh.get_depths()

    @ivar _engine: Internal pointer to the underlying C{SWMM_Engine}
        handle (managed by the Cython extension).
    """
    def get_rainfall_bulk(self) -> np.ndarray: ...
    def get_report_rainfall_bulk(self, report_date: float) -> np.ndarray: ...
    def get_surface_owners(self) -> npt.NDArray[np.intc]: ...
    def preview_surface_owners(self, rows: Sequence[int] | None = ...) -> dict[str, Any]: ...
    def replace_surface_owners(self, rows: Sequence[int], expected_token: str) -> None: ...
    def get_rain_volume_bulk(self) -> np.ndarray: ...
    def get_coupling_volume_bulk(self) -> np.ndarray: ...
    def get_node_spill_withheld_bulk(self) -> np.ndarray: ...
    def rainfall_weights(self, cell: int) -> tuple[int, np.ndarray, np.ndarray]: ...
    @staticmethod
    def output_variables() -> tuple[str, ...]: ...
    @staticmethod
    def output_variable_mask(text: str) -> int: ...
    @staticmethod
    def output_variable_text(mask: int) -> str: ...


    @property
    def quality(self) -> SurfaceQuality: ...

    @property
    def groundwater(self) -> Groundwater: ...

    @property
    def snow(self) -> MeshSnow: ...

    def __init__(self, owner: Solver | ModelBuilder | int) -> None:
        """Construct an accessor retaining its engine owner. Raw registered
        pointers are deprecated; use ``solver.surface2d``.

        @param owner: The owning solver or model builder.
        """
        ...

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
        ...

    # ====================================================================
    # Mesh definition - geometry
    # ====================================================================

    @property
    def geometry_scale_to_si(self) -> float: ...

    @property
    def n_vertices(self) -> int:
        """Number of mesh vertices.

        @return: Vertex count.
        @rtype: int
        @raise EngineError: If the C API call fails.
        """
        ...

    @property
    def n_triangles(self) -> int:
        """Number of mesh triangles.

        @return: Triangle count.
        @rtype: int
        @raise EngineError: If the C API call fails.
        """
        ...

    @property
    def n_cells(self) -> int:
        """Number of mesh cells (triangles + quads)."""
        ...

    @property
    def n_quads(self) -> int:
        """Number of quadrilateral cells (0 for an all-triangle mesh)."""
        ...

    @property
    def edge_stride(self) -> int:
        """Edge slots per cell row in the bulk edge arrays (3 all-tri, 4 mixed)."""
        ...

    def get_cell_vertex_count(self, idx: int) -> int:
        """Vertices (== edges) of a cell: 3 or 4."""
        ...

    def get_cell_vertices(self, idx: int) -> tuple[int, ...]:
        """Vertex indices of any cell (length 3 or 4)."""
        ...

    def get_cell_neighbours(self, idx: int) -> tuple[int, ...]:
        """Neighbour cell across each local edge (-1 = boundary), length 3 or 4."""
        ...

    def get_vertex_coords(
        self,
    ) -> tuple[
        npt.NDArray[np.float64],
        npt.NDArray[np.float64],
        npt.NDArray[np.float64],
    ]:
        """Return (x, y, z) NumPy arrays for all vertices. GIL is released
        during the C call.

        @return: Tuple C{(x, y, z)}, each of shape C{(n_vertices,)} with
            dtype C{float64}.
        @rtype: tuple[np.ndarray, np.ndarray, np.ndarray]
        @raise EngineError: If the C API call fails.
        """
        ...

    def set_results_file(self, path: str) -> None:
        """Bind a fresh absolute HDF5 destination before initialize; opens at start."""
        ...

    def prepare_for_edit(self) -> None:
        """Make the parsed 2D mesh editable without a full ``initialize()``."""
        ...

    def set_vertex_z(self, idx: int, z: float) -> None:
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
        ...

    def set_vertex_z_bulk(self, z: Sequence[float] | npt.NDArray[np.float64]) -> None:
        """Set EVERY vertex ground elevation in one call.

        Equivalent to calling :meth:`set_vertex_z` per vertex, but rescans the
        mesh once instead of once per vertex. GIL is released during the C
        call.

        @param z: One ground elevation per vertex (project vertical units).
        @type z: Sequence[float] | np.ndarray
        @raise ValueError: If C{len(z)} does not equal L{n_vertices}.
        @raise EngineError: If the C API call fails.
        """
        ...

    def get_vertex_xyz(self, idx: int) -> tuple[float, float, float]:
        """Scalar ``(x, y, z)`` for one mesh vertex (project units).

        @rtype: tuple[float, float, float]
        """
        ...
    def get_vertex_head(self, idx: int) -> float:
        """Scalar water-surface head at one mesh vertex (project units).

        @rtype: float
        """
        ...

    def get_triangle_vertices(self, idx: int) -> tuple[int, int, int]:
        """Return the (v0, v1, v2) vertex indices for a triangle.

        @param idx: Triangle index.
        @type idx: int
        @return: Tuple of three vertex indices.
        @rtype: tuple[int, int, int]
        @raise EngineError: If the C API call fails.
        """
        ...

    def get_triangle_area(self, idx: int) -> float:
        """Return the area of a triangle.

        @param idx: Triangle index.
        @type idx: int
        @return: Triangle area in project units squared.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        ...

    def get_triangle_centroid(self, idx: int) -> tuple[float, float, float]:
        """Return the (cx, cy, cz) centroid coordinates for a triangle.

        @param idx: Triangle index.
        @type idx: int
        @return: Tuple C{(cx, cy, cz)} centroid coordinates.
        @rtype: tuple[float, float, float]
        @raise EngineError: If the C API call fails.
        """
        ...

    def get_triangle_mannings(self, idx: int) -> float:
        """Return Manning's M{n} for a triangle.

        @param idx: Triangle index.
        @type idx: int
        @return: Manning's M{n} roughness.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        ...

    def set_triangle_mannings(self, idx: int, n: float) -> None:
        """Set Manning's M{n} for a triangle (must be strictly positive)."""
        ...

    def get_triangle_init_depth(self, idx: int) -> float:
        """Return the initial water depth of a triangle, in mesh length units."""
        ...

    def set_triangle_init_depth(self, idx: int, depth: float) -> None:
        """Set the initial water depth of a triangle (mesh length units, M{>= 0})."""
        ...

    def get_triangle_init_hgl(self, idx: int) -> float:
        """Return a cell's prescribed initial water-surface elevation (NaN if unset)."""
        ...

    def set_triangle_init_hgl(self, idx: int, hgl: float) -> None:
        """Prescribe a cell's initial water-surface elevation (NaN clears it)."""
        ...

    def get_triangle_init_velocity(self, idx: int) -> tuple[float, float]:
        """Return the C{(u, v)} initial velocity of a triangle, in m/s."""
        ...

    def set_triangle_init_velocity(self, idx: int, u: float, v: float) -> None:
        """Set the C{(u, v)} initial velocity of a triangle (m/s, finite)."""
        ...

    def get_triangle_tag(self, idx: int) -> str:
        """Return the descriptive tag of a triangle (C{[2D_TRIANGLES]} TAG)."""
        ...

    def set_triangle_tag(self, idx: int, tag: str) -> None:
        """Set the descriptive tag of a triangle (empty string clears it)."""
        ...

    def get_vertex_tag(self, idx: int) -> str:
        """Return the descriptive tag of a vertex (C{[2D_VERTICES]} TAG)."""
        ...

    def set_vertex_tag(self, idx: int, tag: str) -> None:
        """Set the descriptive tag of a vertex (empty string clears it)."""
        ...

    def get_triangle_neighbours(self, idx: int) -> tuple[int, int, int]:
        """Return the (n0, n1, n2) neighbour triangle indices.

        @param idx: Triangle index.
        @type idx: int
        @return: Tuple of three neighbour triangle indices; C{-1}
            indicates a boundary edge.
        @rtype: tuple[int, int, int]
        @raise EngineError: If the C API call fails.
        """
        ...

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
        ...

    @property
    def triangle_coupling_count(self) -> int:
        """Number of triangle-to-node coupling points.

        @return: Coupling count.
        @rtype: int
        @raise EngineError: If the C API call fails.
        """
        ...

    def get_vertex_coupled_node(self, vertex_idx: int) -> int:
        """Return the SWMM node index coupled to a vertex.

        @param vertex_idx: Vertex index.
        @type vertex_idx: int
        @return: Node index, or C{-1} if no coupling exists.
        @rtype: int
        @raise EngineError: If the C API call fails.
        """
        ...

    def set_vertex_coupled_node(self, vertex_idx: int, node_name: str) -> None:
        """Couple a mesh vertex to a 1D SWMM node by name (C{""} clears)."""
        ...

    def get_vertex_coupling_cd(self, vertex_idx: int) -> float:
        """Return the coupling discharge coefficient of a vertex.

        Corresponds to the C{[2D_VERTEX_NODE_MAP]} CD column
        (default 0.65).

        @param vertex_idx: Vertex index (0-based).
        @type vertex_idx: int
        @return: Discharge coefficient.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        ...

    def set_vertex_coupling_cd(self, vertex_idx: int, cd: float) -> None:
        """Set the coupling discharge coefficient of a vertex (must be > 0)."""
        ...

    def get_vertex_coupling_area(self, vertex_idx: int) -> float:
        """Return the coupling exchange area of a vertex.

        Corresponds to the C{[2D_VERTEX_NODE_MAP]} AREA column in m^2
        (default 1.0).

        @param vertex_idx: Vertex index (0-based).
        @type vertex_idx: int
        @return: Exchange area in m^2.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        ...

    def set_vertex_coupling_area(self, vertex_idx: int, area: float) -> None:
        """Set the coupling exchange area of a vertex in m^2 (must be > 0)."""
        ...

    def get_triangle_coupled_node(self, tri_idx: int) -> int:
        """Return the SWMM node index coupled to a triangle.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @return: Node index, or C{-1} if no coupling exists.
        @rtype: int
        @raise EngineError: If the C API call fails.
        """
        ...

    def add_triangle_coupling(self, tri_idx: int, node_name: str,
                              cd: float, area: float) -> None:
        """Append one node->cell coupling row for a triangle
        (C{[2D_TRIANGLE_NODE_MAP]} repeated-row form; appends, does not
        overwrite)."""
        ...

    def clear_triangle_couplings(self) -> None:
        """Remove every authored node->cell coupling row; vertex couplings
        are untouched."""
        ...

    def set_subcatch_cells(
        self,
        subcatch: int | str,
        cells: Sequence[int] | npt.NDArray[np.intc] | None = None,
        fractions: Sequence[float] | npt.NDArray[np.float64] | None = None,
    ) -> None:
        """Send a subcatchment's runoff straight to mesh cells, replacing its outlet."""
        ...

    def clear_subcatch_cells(self, subcatch: int | str) -> None:
        """Stop a subcatchment delivering to cells; it is left with no outlet."""
        ...

    def get_subcatch_cells(self, subcatch: int | str) -> list[tuple[int, float]] | None:
        """C{None} when it does not deliver to cells, C{[]} for the automatic row, else the rows."""
        ...

    def subcatch_cell_rows(self) -> list[tuple[int, int | None, float]]:
        """Every subcatchment's cell rows in one call: C{(subcatchment, cell or None, fraction)}."""
        ...

    @staticmethod
    def hole_cells(
        x: npt.ArrayLike,
        y: npt.ArrayLike,
        cells: npt.ArrayLike,
        outlines: Sequence[npt.ArrayLike],
    ) -> list[HoleCells2D]:
        """The cells an automatic row would give each outline, on any mesh."""
        ...

    @property
    def triangle_coupling_rows(self) -> int:
        """Number of authored node->cell coupling rows."""
        ...

    def get_triangle_coupling_row(
        self, row_idx: int
    ) -> tuple[int, int, float, float]:
        """Read one authored row: C{(tri_idx, node_idx, cd, area)};
        C{node_idx} is C{-1} if unresolved."""
        ...

    # ====================================================================
    # Per-node coupling type ([2D_NODE_COUPLING])
    # ====================================================================

    def validate_node_coupling(self, node_idx: int, coupling_type: int, params: dict[str, object] | None = ..., *, authored: bool = ...) -> None: ...
    def replace_node_coupling(self, node_idx: int, coupling_type: int, params: dict[str, object] | None = ..., *, authored: bool = ...) -> None: ...
    def get_node_coupling_type(self, node_idx: int) -> tuple[NodeCoupling2DType, bool]:
        """Effective coupling type and whether it is authored (else the class default)."""
        ...

    def get_node_coupling_default_type(self, node_idx: int) -> NodeCoupling2DType:
        """Class default coupling type of a node."""
        ...

    def set_node_coupling_type(self, node_idx: int, coupling_type: int) -> None:
        """Author a node's coupling type (drops parameters that do not apply)."""
        ...

    def reset_node_coupling(self, node_idx: int) -> None:
        """Remove a node's [2D_NODE_COUPLING] row."""
        ...

    def get_node_coupling_param(self, node_idx: int, key: str) -> str:
        """Authored parameter token, or "" when not authored."""
        ...

    def set_node_coupling_param(self, node_idx: int, key: str, value: object) -> None:
        """Author a parameter from its token; None or "" clears it."""
        ...

    def get_node_lid_state(self, node_idx: int) -> tuple[int, float, float]:
        """Sealed-lid (state, seconds blown out, seconds until capped again) during a run."""
        ...

    def get_node_lid_states(self) -> npt.NDArray[np.intc]:
        """Sealed-lid state code of every node (0 none, 1 sealed, 2 blown out)."""
        ...

    # ====================================================================
    # State (depth/velocity) - per triangle bulk arrays
    #
    # Every bulk getter in this section releases the GIL for the C call.
    # ====================================================================

    def refinement_rows(self) -> tuple[npt.NDArray[np.int32], npt.NDArray[np.int32]]:
        """The mesh's [2D_REFINEMENT] rows: base (n_base, 3) vertex ids and split
        (n_split, 4) rows of node, M12, M23, M31; both empty without a tree."""
        ...

    def set_refinement(self, base: npt.ArrayLike, split: npt.ArrayLike) -> None:
        """Replace the [2D_REFINEMENT] rows; an empty base clears the tree."""
        ...

    def refinement_check(self) -> tuple[bool, str]:
        """Attach the rows and compare their closure to the cells, as initialize
        does: (valid, why), why empty when valid."""
        ...

    def get_depths(self) -> npt.NDArray[np.float64]:
        """Return depths for all triangles as a NumPy array. GIL is
        released during the C call.

        @return: Array of shape C{(n_triangles,)} with dtype C{float64}, in m
            (the 2D solver runs in SI after initialize, whatever the flow units).
        @rtype: np.ndarray
        @raise LifecycleError: Before C{initialize()} on a model with a 2D mesh.
        @raise EngineError: If the C API call fails.
        """
        ...

    def get_heads(self) -> npt.NDArray[np.float64]:
        """Return total heads for all triangles as a NumPy array. GIL is
        released during the C call.

        @return: Array of shape C{(n_triangles,)} with dtype C{float64}, in m.
        @rtype: np.ndarray
        @raise EngineError: If the C API call fails.
        """
        ...

    def get_velocities(self) -> tuple[npt.NDArray[np.float64], npt.NDArray[np.float64]]:
        """Independent physical Cartesian X/Y velocity arrays in m/s.

        Both float64 arrays have shape ``(n_cells,)`` and match native output.
        FULL_SWE uses accepted momentum; other closures use native diagnostic
        reconstruction. Dry cells return zero; indeterminate wet cells retain
        paired NaNs. Refreshing does not advance hydraulics and releases the
        GIL. Requires an initialized surface; stale views are rejected.
        """
        ...

    def get_wind_stress(self) -> tuple[npt.NDArray[np.float64], npt.NDArray[np.float64]]:
        """Per-cell kinematic wind stress (kx, ky) in m²/s², mesh x/y frame,
        after the drag law and before the depth ramp, from the last routed
        step. Zeros when WIND_STRESS is off.
        """
        ...

    def get_coupling_fluxes(self) -> npt.NDArray[np.float64]:
        """Return coupling fluxes for all triangles as a NumPy array. GIL
        is released during the C call.

        @return: Array of shape C{(n_triangles,)} with dtype C{float64}.
            Positive values denote flux into the 2D surface.
        @rtype: np.ndarray
        @raise EngineError: If the C API call fails.
        """
        ...

    def get_edge_flux_bulk(self) -> npt.NDArray[np.float64]:
        """Return normal edge fluxes for all triangle edges. GIL is
        released during the C call.

        Indexed as C{[tri*3 + localEdge]}.
        @return: Array of shape C{(n_triangles*3,)} with dtype C{float64}.
        """
        ...

    @property
    def species(self) -> tuple[str, ...]:
        """Surface-transported species names in native row order: pollutants,
        MSX species, C{__WATER_AGE__}, C{__TEMPERATURE__}."""
        ...

    def concentrations(self, species: int) -> npt.NDArray[np.float64]:
        """Per-cell concentration of one surface species (declared units;
        degC for temperature, seconds for age; dry cells report 0)."""
        ...

    def get_edge_geometry_bulk(self) -> tuple[npt.NDArray[np.float64], npt.NDArray[np.float64], npt.NDArray[np.float64]]:
        """Return time-invariant edge lengths and outward unit normal components.
        GIL is released during the C call.

        Returns C{(length, nx, ny)}, each indexed as C{[tri*3 + localEdge]}.

        @return: Tuple C{(length, nx, ny)}, each of shape C{(n_triangles*3,)}.
        """
        ...

    # ====================================================================
    # State (depth/velocity) - per triangle scalar
    # ====================================================================

    def get_depth(self, idx: int) -> float:
        """Return the water depth at a specific triangle.

        @param idx: Triangle index.
        @type idx: int
        @return: Water depth (m).
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        ...

    def get_head(self, idx: int) -> float:
        """Return the total head at a specific triangle.

        @param idx: Triangle index.
        @type idx: int
        @return: Total head (m).
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        ...

    def get_rainfall(self, idx: int) -> float:
        """Return the current rainfall at a specific triangle.

        @param idx: Triangle index.
        @type idx: int
        @return: Rainfall rate.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        ...

    def get_net_source(self, idx: int) -> float:
        """Return the net source term at a specific triangle.

        @param idx: Triangle index.
        @type idx: int
        @return: Net source term.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        ...

    def get_coupling_flux(self, idx: int) -> float:
        """Return the coupling flux at a specific triangle.

        @param idx: Triangle index.
        @type idx: int
        @return: Coupling flux value (positive = into 2D surface).
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        ...

    # ====================================================================
    # Bulk array access - per vertex state
    # ====================================================================

    def get_vertex_heads(self) -> npt.NDArray[np.float64]:
        """Return reconstructed heads at all vertices as a NumPy array.
        GIL is released during the C call.

        @return: Array of shape C{(n_vertices,)} with dtype C{float64}.
        @rtype: np.ndarray
        @raise EngineError: If the C API call fails.
        """
        ...

    def get_vertex_render_depths(self) -> npt.NDArray[np.float64]:
        """Return render-oriented signed water depths at all vertices.

        The wet-masked, depth-weighted free-surface reconstruction
        C{eta_v - z_v} (m) that GUIs should interpolate for water-surface
        rendering. GIL is released during the C call.

        @return: Array of shape C{(n_vertices,)} with dtype C{float64}.
        @rtype: np.ndarray
        @raise EngineError: If the C API call fails.
        """
        ...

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
        ...

    @property
    def total_volume(self) -> float:
        """Total 2D surface volume (sum of M{depth x area}).

        @return: Total volume.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        ...

    @property
    def total_exchange_flow(self) -> float:
        """Total exchange flow rate.

        @return: Exchange flow rate in C{m^3/s} (positive = into 1D
            network).
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        ...

    @property
    def solver_steps(self) -> int:
        """Number of explicit-marcher sub-steps in the last advance.

        Renamed from C{cvode_steps} with the D2 CVODE/ARKODE retirement.

        @return: Step count.
        @rtype: int
        @raise EngineError: If the C API call fails.
        """
        ...

    @property
    def solver_last_step(self) -> float:
        """The explicit marcher's last sub-step size in seconds.

        Renamed from C{cvode_last_step} with the D2 CVODE/ARKODE
        retirement.

        @return: Step size.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        ...

    @property
    def run_stats(self) -> dict[str, Any]:
        """Cumulative marcher statistics and the backend of this 2D run.

        Keys: C{backend}, C{momentum}, C{lts_tiers}, C{steps},
        C{face_evals}, C{last_step}, C{active_frac} (min, mean, max) and
        C{tier_cells} (one entry per populated LTS tier).

        The value type is C{Any} because the mapping is heterogeneous:
        C{str} for C{backend}, C{str} or C{int} for C{momentum}, C{int}
        counts, C{float} for C{last_step}, a 3-tuple for C{active_frac} and
        a list for C{tier_cells}.

        @return: Statistics dictionary.
        @rtype: dict[str, Any]
        @raise EngineError: If the C API call fails.
        """
        ...

    def get_stat_max_depths(self) -> npt.NDArray[np.float64]:
        """Return cumulative maximum-depth envelope for all triangles.

        @return: Array of shape C{(n_triangles,)} with dtype C{float64}, in m.
        @rtype: np.ndarray
        @raise EngineError: If the C API call fails.
        """
        ...

    def get_stat_max_velocities(self) -> npt.NDArray[np.float64]:
        """Return cumulative maximum velocity-magnitude envelope per triangle.

        @return: Array of shape C{(n_triangles,)} with dtype C{float64}, in m/s.
        @rtype: np.ndarray
        @raise EngineError: If the C API call fails.
        """
        ...

    def get_stat_max_continuity_err(self) -> npt.NDArray[np.float64]:
        """Return cumulative maximum M{abs(continuity residual)} envelope per triangle.

        @return: Array of shape C{(n_triangles,)} with dtype C{float64}, in
            C{m^3/s}.
        @rtype: np.ndarray
        @raise EngineError: If the C API call fails.
        """
        ...

    @property
    def continuity_error(self) -> float:
        """Global 2D surface continuity error.

        @return: M{(total_in - total_out) / total_in}, the domain mass-balance
            error as a fraction.
        @rtype: float
        @raise EngineError: If the 2D module did not run.
        """
        ...

    def get_mass_balance(self) -> dict[str, float]:
        """Return the global 2D mass-balance terms.

        @return: Mapping with keys C{init_storage}, C{final_storage},
            C{rainfall_in}, C{coupling_1d_to_2d_in}, C{coupling_2d_to_1d_out},
            C{outfall_in}, C{boundary_in}, C{boundary_out}, C{evap_out}
            (all C{m^3}) and C{continuity_error} (fraction).
        @rtype: dict[str, float]
        @raise EngineError: If the 2D module did not run.
        """
        ...

    # ====================================================================
    # Boundary conditions - forcing
    # ====================================================================

    def force_rainfall(
        self,
        idx: int,
        value: float,
        *,
        mode: SurfaceForcingMode = ...,
        persist: ForcingPersist = ...,
    ) -> None:
        """Force rainfall on a specific triangle.

        @param idx: Triangle index.
        @type idx: int
        @param value: Rainfall rate (m/s).
        @type value: float
        @param mode: How the value is applied (C{OVERRIDE} or C{ADD}).
        @type mode: L{SurfaceForcingMode}
        @param persist: C{PERSIST} to hold until cleared; C{RESET} for a
            single step.
        @type persist: L{ForcingPersist}
        @raise EngineError: If the C API rejects the forcing.
        """
        ...

    def force_rainfall_uniform(
        self,
        value: float,
        *,
        mode: SurfaceForcingMode = ...,
        persist: ForcingPersist = ...,
    ) -> None:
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
        ...

    def force_rainfall_bulk(
        self,
        values: npt.ArrayLike,
        cells: npt.ArrayLike | None = ...,
        *,
        mode: SurfaceForcingMode = ...,
        persist: ForcingPersist = ...,
    ) -> None:
        """Force rainfall (m/s) on every triangle, or on the listed C{cells},
        in one call. A refused call changes nothing.
        """
        ...

    def force_wind_bulk(
        self,
        u10: npt.ArrayLike,
        v10: npt.ArrayLike,
        cells: npt.ArrayLike | None = ...,
        *,
        mode: SurfaceForcingMode = ...,
        persist: ForcingPersist = ...,
    ) -> None:
        """Force the 10 m wind (m/s, toward mesh +x and +y) on every cell, or
        on the listed C{cells}, in one call. Needs ``WIND_STRESS YES``. A
        refused call changes nothing.
        """
        ...

    def force_evap(
        self,
        idx: int,
        value: float,
        *,
        mode: SurfaceForcingMode = ...,
        persist: ForcingPersist = ...,
    ) -> None:
        """Force evaporation on a specific triangle.

        The rate is a demand: wet cells lose depth at this rate, shutting
        off smoothly as a cell dries (depths never go negative). The default
        rate is 0 unless forced. Negative values are treated as zero.

        @param idx: Triangle index.
        @type idx: int
        @param value: Evaporation rate (m/s; same SI convention as rainfall).
        @type value: float
        @param mode: How the value is applied (C{OVERRIDE} or C{ADD}).
        @type mode: L{SurfaceForcingMode}
        @param persist: C{PERSIST} to hold until cleared; C{RESET} for a
            single step.
        @type persist: L{ForcingPersist}
        @raise EngineError: If the C API rejects the forcing.
        """
        ...

    def force_evap_uniform(
        self,
        value: float,
        *,
        mode: SurfaceForcingMode = ...,
        persist: ForcingPersist = ...,
    ) -> None:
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
        ...

    def force_coupling_flux(
        self,
        idx: int,
        value: float,
        *,
        mode: SurfaceForcingMode = ...,
        persist: ForcingPersist = ...,
    ) -> None:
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
        ...

    def force_clear_all(self) -> None:
        """Clear all 2D forcings.

        @raise EngineError: If the C API call fails.
        """
        ...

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
        ...

    @dry_depth.setter
    def dry_depth(self, value: float) -> None:
        """Set the dry-depth threshold.

        @param value: New threshold depth (m).
        @type value: float
        @raise EngineError: If the C API rejects the value.
        """
        ...

    @property
    def boundary_edge_count(self) -> int:
        """Number of boundary edges in the 2D mesh.

        @return: Boundary edge count.
        @rtype: int
        @raise EngineError: If the C API call fails.
        """
        ...

    def edge_is_exterior(self, cell: int, edge: int) -> bool:
        """Inspect native exterior-edge classification after prepare_for_edit().

        Invalid indices or unprepared storage raise EngineError. Does not
        initialize the solver, resolve neighbours or validate manifold topology.
        """
        ...

    def get_edge_bc_type(self, tri_idx: int, edge: int) -> SurfaceBoundaryType:
        """Return the boundary condition type for a triangle edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @return: Boundary condition type.
        @rtype: L{SurfaceBoundaryType}
        @raise EngineError: If the C API call fails.
        """
        ...

    @property
    def sources(self) -> DomainSources: ...
    def boundary_receipt(self, cell: int, edge: int) -> SourceReceipt: ...
    def species_ledger(self, species: str) -> dict[str, float]: ...
    def set_water_source(self, cells: Any, flow_m3_s: Any, **kwargs: Any) -> None: ...
    def set_heat_source(self, cells: Any, heat_w: Any, *, source_id: str = ..., until_seconds: float | None = ...) -> None: ...
    def set_species_source(self, cells: Any, species_rates: Mapping[str, Any], *, source_id: str = ..., until_seconds: float | None = ...) -> None: ...
    def clear_source(self, source_id: str = ..., cell: int | None = ...) -> None: ...
    def source_receipt(self, source_id: str = ..., cell: int = ...) -> SourceReceipt: ...
    def set_head_boundary(self, cell: int, edge: int, head_m: float, concentrations: Mapping[str, float] | None = ...) -> None: ...
    def set_flow_boundary(self, cell: int, edge: int, flow_m3_s: float, concentrations: Mapping[str, float] | None = ...) -> None: ...
    def clear_boundary(self, cell: int, edge: int) -> None: ...
    def boundary_flow(self, cell: int, edge: int) -> float: ...
    def set_edge_bc_concentrations(self, cell: int, edge: int, concentrations: Mapping[str, float]) -> None: ...
    @property
    def initial_quality(self) -> tuple[InitialQuality2D, ...]: ...
    def set_initial_quality(self, species: str, conc: float, *, tag: str | None = ...,
                            cell: int | None = ...) -> None: ...
    def remove_initial_quality(self, index: int) -> None: ...
    @property
    def initial_bed_quality(self) -> tuple[InitialQuality2D, ...]: ...
    def set_initial_bed_quality(self, species: str, conc: float, *, tag: str | None = ...,
                            cell: int | None = ...) -> None: ...
    def remove_initial_bed_quality(self, index: int) -> None: ...
    def set_auto_backend_cpu(self, enabled: bool = ...) -> None: ...
    @property
    def boundary_quality(self) -> tuple[BoundaryQuality2D, ...]: ...
    def set_boundary_quality(self, cell: int, edge: int, species: str, conc: float) -> None: ...
    def remove_boundary_quality(self, index: int) -> None: ...
    def clear_edge_bc(self, cell: int, edge: int) -> None: ...

    def set_edge_bc_type(
        self, tri_idx: int, edge: int, bc_type: SurfaceBoundaryType
    ) -> None:
        """Set the boundary condition type for a triangle edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @param bc_type: Boundary condition type.
        @type bc_type: L{SurfaceBoundaryType}
        @raise EngineError: If the C API rejects the assignment.
        """
        ...

    def get_edge_bc_head(self, tri_idx: int, edge: int) -> float:
        """Return the boundary head for a triangle edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @return: Boundary head value.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        ...

    def set_edge_bc_head(self, tri_idx: int, edge: int, head: float) -> None:
        """Set the boundary head for a triangle edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @param head: Boundary head value.
        @type head: float
        @raise EngineError: If the C API rejects the assignment.
        """
        ...

    def set_edge_bc_group(self, tri_idx: int, edge: int, group: str) -> None:
        """Author or clear a UTF-8 group token in OPENED/BUILDING state.

        Call ``prepare_for_edit()`` first. Nonempty groups require an exterior
        edge and cannot contain whitespace, INP delimiters or NUL. Hydraulic
        boundary values are preserved; an empty name clears the group.
        """
        ...

    def get_edge_wall_drag(self, tri_idx: int, edge: int) -> float:
        """Return dimensionless tangential WALL Cw; zero means free slip."""
        ...

    def set_edge_wall_drag(self, tri_idx: int, edge: int, cw: float) -> None:
        """Author finite nonnegative WALL Cw in OPENED/BUILDING state.

        Requires prepared storage and an exterior WALL edge for positive Cw.
        Positive drag runs with CPU FULL_SWE, one tier and uncoupled hydraulics.
        """
        ...

    def get_edge_bc_slope(self, tri_idx: int, edge: int) -> float:
        """Return the boundary slope for a triangle edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @return: Boundary slope.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        ...

    def set_edge_bc_slope(
        self, tri_idx: int, edge: int, slope: float
    ) -> None:
        """Set the boundary slope for a triangle edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @param slope: Boundary slope.
        @type slope: float
        @raise EngineError: If the C API rejects the assignment.
        """
        ...

    def get_edge_bc_cum_flux(self, tri_idx: int, edge: int) -> float:
        """Return the cumulative boundary flux for a triangle edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @return: Cumulative boundary flux through the edge.
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        ...

    def get_edge_bc_flow(self, tri_idx: int, edge: int) -> float:
        """Return the prescribed flow per metre for a SPECIFIED_FLOW edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @return: Prescribed flow per metre of edge (C{m^3/s/m}).
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        ...

    def set_edge_bc_flow(self, tri_idx: int, edge: int, flow: float) -> None:
        """Set the prescribed flow per metre for a SPECIFIED_FLOW edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @param flow: Prescribed flow per metre of edge (C{m^3/s/m}).
        @type flow: float
        @raise EngineError: If the C API rejects the assignment.
        """
        ...

    def set_edge_bc_tseries_name(
        self, tri_idx: int, edge: int, name: str
    ) -> None:
        """Set the timeseries name driving a SPECIFIED_STAGE edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @param name: Timeseries name, or C{""} to clear.
        @type name: str
        @raise EngineError: If the C API rejects the assignment.
        """
        ...

    def get_edge_bc_tseries_name(self, tri_idx: int, edge: int) -> str:
        """Return the timeseries name driving a SPECIFIED_STAGE edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @return: Timeseries name; C{""} when the slot is clear.
        @rtype: str
        @raise EngineError: If the C API call fails.
        """
        ...

    def set_edge_bc_flow_tseries_name(
        self, tri_idx: int, edge: int, name: str
    ) -> None:
        """Set the timeseries name driving a SPECIFIED_FLOW edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @param name: Timeseries name, or C{""} to clear.
        @type name: str
        @raise EngineError: If the C API rejects the assignment.
        """
        ...

    def get_edge_bc_flow_tseries_name(self, tri_idx: int, edge: int) -> str:
        """Return the timeseries name driving a SPECIFIED_FLOW edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @return: Timeseries name; C{""} when the slot is clear.
        @rtype: str
        @raise EngineError: If the C API call fails.
        """
        ...

    def set_edge_bc_rating_curve_name(
        self, tri_idx: int, edge: int, name: str
    ) -> None:
        """Set the rating-curve name driving a RATING_CURVE edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @param name: Rating-curve name, or C{""} to clear.
        @type name: str
        @raise EngineError: If the C API rejects the assignment.
        """
        ...

    def get_edge_bc_rating_curve_name(self, tri_idx: int, edge: int) -> str:
        """Return the rating-curve name driving a RATING_CURVE edge.

        @param tri_idx: Triangle index.
        @type tri_idx: int
        @param edge: Edge index in C{0}-C{2}.
        @type edge: int
        @return: Rating-curve name; C{""} when the slot is clear.
        @rtype: str
        @raise EngineError: If the C API call fails.
        """
        ...

    # ====================================================================
    # Edge conveyance factor
    # ====================================================================

    def get_edge_conveyance(self, tri: int, edge: int) -> float:
        """Return the per-edge conveyance factor in C{[0, 1]}.

        @param tri: Triangle index in C{[0, triangle_count)}.
        @type tri: int
        @param edge: Local edge index in C{{0, 1, 2}}.
        @type edge: int
        @return: Conveyance factor (1.0 = unrestricted, 0.0 = wall).
        @rtype: float
        @raise EngineError: If the C API call fails.
        """
        ...

    def set_edge_conveyance(self, tri: int, edge: int, conveyance: float) -> None:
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
        ...

    def get_edge_conveyance_bulk(self) -> npt.NDArray[np.float64]:
        """Return a NumPy array of all per-edge conveyance factors.

        Length is C{triangle_count * 3}, indexed C{[tri*3 + edge]}.
        @rtype: np.ndarray
        """
        ...

    def reset_edge_conveyance(self) -> None:
        """Reset every edge's conveyance factor to 1.0 (unrestricted)."""
        ...

    # ====================================================================
    # Per-cell infiltration
    # ====================================================================

    @property
    def rainfall_tags(self) -> Rainfall2DTags:
        """``surface2d.rainfall_tags`` — region tag → L{Rainfall2DRow} mapping."""
        ...

    @property
    def infiltration(self) -> "Infiltration2DView":
        """``surface2d.infiltration`` — the per-cell infiltration sub-view.

        @rtype: Infiltration2DView
        """
        ...


class Infil2DRow(NamedTuple):
    """One infiltration specification.

    C{method} is C{None} for "no infiltration model". C{params} carries up
    to five POSITIONAL values in B{PROJECT UNITS} (the same numbers a user
    types into a legacy C{[INFILTRATION]} row). Only
    C{SurfaceInfilDest.LOST} is routed in this release.
    """

    method: SurfaceInfilMethod | None
    params: tuple[float, ...] = (0.0, 0.0, 0.0, 0.0, 0.0)
    dest: SurfaceInfilDest = SurfaceInfilDest.LOST


class Infil2DCell(NamedTuple):
    """The infiltration specification in force at one cell."""

    row: Infil2DRow
    is_override: bool


class Rainfall2DRow(NamedTuple):
    """One C{[2D_RAINFALL]} row: a rain gage index and a factor on its rainfall."""

    gage: int
    factor: float = ...


class Rainfall2DTags(MutableMapping[str, Rainfall2DRow]):
    """``surface2d.rainfall_tags`` — region tag → L{Rainfall2DRow} mapping.

    Mirrors C{[2D_RAINFALL]}. Cells without a row follow C{RAINFALL_MODE}.
    """

    def __init__(self, owner: Solver | ModelBuilder | int) -> None: ...
    def __len__(self) -> int: ...
    def __iter__(self) -> Iterator[str]: ...
    def __getitem__(self, key: str) -> Rainfall2DRow: ...
    def __setitem__(
        self,
        key: str,
        value: Rainfall2DRow | tuple[int | str, float] | Mapping[str, Any],
    ) -> None:
        """Set the row of a tag. The gage is an index or a gage ID; a mapping may omit C{factor}."""
        ...
    def __delitem__(self, key: str) -> None: ...


class Infil2DDefaults(MutableMapping[str, Infil2DRow]):
    """``surface2d.infiltration.defaults`` — tag → L{Infil2DRow} mapping.

    Mirrors C{[2D_INFILTRATION_DEFAULTS]}. The key C{"*"} is the mesh-wide
    fallback.
    """

    def __init__(self, owner: Solver | ModelBuilder | int) -> None: ...
    def __len__(self) -> int: ...
    def __iter__(self) -> Iterator[str]: ...
    def __getitem__(self, key: str) -> Infil2DRow: ...
    def __setitem__(self, key: str, value: Infil2DRow | None) -> None: ...
    def __delitem__(self, key: str) -> None: ...


class Infiltration2DView:
    """``surface2d.infiltration`` — per-cell infiltration on the 2D mesh.

    Row parameters are in B{project units}; every readback channel is SI.
    Writers raise C{RuntimeError} once the solver has been initialized.
    """
    def authored_rows(self) -> list[dict[str, Any]]: ...
    def replace_authored_rows(self, records: Sequence[dict[str, Any]]) -> None: ...
    def ownership(self, cell: int) -> tuple[int, int, int]: ...
    def ownership_bulk(self) -> tuple[npt.NDArray[np.intc], npt.NDArray[np.intc], npt.NDArray[np.intc]]: ...

    def __init__(self, owner: Solver | ModelBuilder | int) -> None: ...

    @property
    def infil_step(self) -> float:
        """Evaluation cadence in seconds; C{<= 0} means "use C{WET_STEP}"."""
        ...

    @infil_step.setter
    def infil_step(self, seconds: float) -> None: ...

    @property
    def defaults(self) -> Infil2DDefaults:
        """The C{[2D_INFILTRATION_DEFAULTS]} tag → row mapping."""
        ...

    def cell(self, tri: int) -> Infil2DCell:
        """Return C{(row, is_override)} for one triangle."""
        ...

    def set_cell(self, tri: int, row: Infil2DRow | None) -> None:
        """Set (C{row}) or clear (C{None}) the per-cell override."""
        ...

    def set_cells(
        self, tris: Sequence[int], row: Infil2DRow | None
    ) -> None:
        """Assign one row to many triangles — all-or-nothing."""
        ...

    def rate(self) -> npt.NDArray[np.float64]:
        """Held per-cell infiltration rate (m/s), one entry per triangle."""
        ...

    def frozen_ground(
        self,
    ) -> tuple[npt.NDArray[np.float64], npt.NDArray[np.float64], npt.NDArray[np.float64]]:
        """Ground temperature (C), frozen fraction and infiltration factor per triangle."""
        ...

    def cumulative(self) -> npt.NDArray[np.float64]:
        """Cumulative infiltrated depth (m), one entry per triangle."""
        ...

    @property
    def total_volume(self) -> float:
        """Cumulative 2D infiltration loss (m³) — the C{infil_out} row."""
        ...


class ForestNode(NamedTuple):
    v1: int
    v2: int
    v3: int
    level: int
    is_leaf: bool


class ForestClosure(NamedTuple):
    x: npt.NDArray[np.float64]
    y: npt.NDArray[np.float64]
    z: npt.NDArray[np.float64]
    triangles: npt.NDArray[np.int32]
    node: npt.NDArray[np.int32]
    level: npt.NDArray[np.int32]
    green: npt.NDArray[np.int32]


class RefinementForest:
    """A red-green refinement forest over a base triangle mesh: the tool a mesher
    builds a [2D_REFINEMENT] tree with. Standalone; no engine needed."""

    def __init__(self, x: npt.ArrayLike, y: npt.ArrayLike, z: npt.ArrayLike,
                 triangles: npt.ArrayLike) -> None: ...

    @property
    def vertex_count(self) -> int: ...

    @property
    def node_count(self) -> int: ...

    @property
    def leaf_count(self) -> int: ...

    def leaves(self) -> npt.NDArray[np.int32]:
        """The red leaves' node ids in leaf order."""
        ...

    def node(self, node: int) -> ForestNode: ...

    def refine(self, nodes: npt.ArrayLike) -> int:
        """Split the listed leaves red, with balance and closure; the number of red splits."""
        ...

    def vertex(self, vertex: int) -> tuple[float, float, float]: ...

    def vertices(self) -> tuple[npt.NDArray[np.float64], npt.NDArray[np.float64], npt.NDArray[np.float64]]: ...

    def set_vertex_z(self, vertex: int, z: float) -> None: ...

    def set_vertex_z_bulk(self, vertices: npt.ArrayLike, z: npt.ArrayLike) -> None: ...

    def terrain_error(self, node: int) -> float:
        """The terrain a node hides: largest midpoint distance to its corner plane."""
        ...

    def closure(self) -> ForestClosure:
        """The conforming closure: the mesh to write."""
        ...

    def rows(self) -> tuple[npt.NDArray[np.int32], npt.NDArray[np.int32]]:
        """The [2D_REFINEMENT] rows, numbered as the closure is."""
        ...

    def section(self) -> str:
        """The [2D_REFINEMENT] section text."""
        ...

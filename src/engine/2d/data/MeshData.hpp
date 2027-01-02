// SPDX-License-Identifier: Apache-2.0
//
// Copyright 2026 Caleb Buahin
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/**
 * @file      MeshData.hpp
 * @brief     Structure-of-Arrays (SoA) storage for 2D triangular mesh geometry.
 *
 * @details Stores vertex coordinates, triangle connectivity, edge geometry,
 *          neighbour adjacency, vertex reconstruction stencils, and coupling
 *          maps to SWMM nodes. Follows the same data-oriented SoA pattern
 *          used throughout the engine (NodeData, LinkData, etc.).
 *
 * @see TWO_DIMENSIONAL_SURFACE_ROUTING_IMPLEMENTATION_STRATEGY.md §2.1
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_2D_MESH_DATA_HPP
#define OPENSWMM_ENGINE_2D_MESH_DATA_HPP

#include "InternedStrings.hpp"
#include "LazyArray.hpp"
#include <bit>
#include <vector>
#include <string>
#include <cstdint>
#include <cmath>
#include <limits>

namespace openswmm::twoD {

/// Maximum vertices (and therefore edge slots) per cell. The mesh is a mixed
/// triangle / convex-quadrilateral mesh (2D_TRI_QUAD_MESH_PLAN_2026-09-06):
/// every per-cell connectivity and edge SoA is padded to this fixed stride so
/// the flat `[cell * kMaxCellVerts + k]` addressing the solvers, the C API,
/// the HDF5 layout and the GUI all share stays a plain stride, never a CSR.
/// Slots k ≥ cell_nv[c] are padding (vertex −1, neighbour −2, zero geometry).
inline constexpr int kMaxCellVerts = 4;

/**
 * @brief SoA storage for 2D mixed triangle/quad mesh geometry and topology.
 *
 * All vertex arrays are indexed by vertex index [0, n_vertices). All cell arrays are indexed by
 * cell index [0, n_triangles()) — the historical `tri_*` names are kept for the per-cell scalar
 * arrays; a "tri" is any cell (triangle or quad). Cells are ordered triangles first, then quads
 * (the `[2D_TRIANGLES]` rows, then the `[2D_QUADS]` rows). Edge / connectivity arrays are flat
 * 2D: [cell * kMaxCellVerts + k] for k in [0, cell_nv[cell]).
 *
 * Local-edge convention (unified for both shapes): edge k has endpoints `v[(k+1) % nv], v[(k+2)
 * % nv]`. For a triangle this is the historical "edge k is opposite vertex k" rule, so every
 * existing `TRI EDGE` row keeps its meaning; for a quad it is a fixed rotation of the natural
 * numbering.
 */
struct MeshData {

    // -----------------------------------------------------------------------
    // Vertex arrays — indexed by vertex index [0, n_vertices)
    // -----------------------------------------------------------------------

    std::vector<double> vx; ///< Vertex X coordinate
    std::vector<double> vy; ///< Vertex Y coordinate
    std::vector<double> vz; ///< Vertex Z (ground elevation)
    InternedStrings vtag;   ///< Optional vertex tag

    // -----------------------------------------------------------------------
    // Cell static properties — indexed by cell index [0, n_triangles())
    // -----------------------------------------------------------------------

    /// Vertices per cell: 3 (triangle) or 4 (quadrilateral).
    std::vector<uint8_t> cell_nv;
    /// Connectivity, padded: [cell * kMaxCellVerts + k]; −1 in padding slots.
    /// Counter-clockwise order (MeshBuilder orients the outward normals from
    /// the centroid, so a clockwise triangle still works; quads are validated
    /// CCW + convex at parse time).
    std::vector<int> cell_v;
    /// Neighbour across local edge k, padded: [cell * kMaxCellVerts + k].
    /// −1 = boundary edge, −2 = padding slot (k ≥ cell_nv).
    std::vector<int> cell_nbr;

    // Precomputed geometry (per cell)
    std::vector<double> tri_area; ///< Planimetric area (m²)
    std::vector<double> tri_cx;   ///< Centroid X (area centroid)
    std::vector<double> tri_cy;   ///< Centroid Y (area centroid)
    std::vector<double> tri_cz;   ///< Mean of the cell's vertex elevations

    // Edge geometry — flat 2D: [cell * kMaxCellVerts + k]
    std::vector<double> edge_length; ///< Length of each edge
    std::vector<double> edge_nx;     ///< Outward normal X component
    std::vector<double> edge_ny;     ///< Outward normal Y component

    /// Quad VFR precomputed data (B&S 2007 two-plane storage model, see
    /// mesh/QuadVfr.hpp): per CELL, six sorted sub-triangle elevations
    /// [cell*6 + k] and two sub-triangle areas [cell*2 + k]. Allocated only
    /// when the mesh holds at least one quad (empty otherwise); triangle rows
    /// are zero and never read. Rebuilt by MeshBuilder with the z-dependents.
    std::vector<double> quad_vfr_z;
    std::vector<double> quad_vfr_a;

    /// Per-edge conveyance factor in [0, 1], flat 2D [cell * kMaxCellVerts + k].
    /// Default 1.0 (unrestricted) for every edge. Scales transported and
    /// reported interior face flux; zero blocks exchange. The explicit local-inertial
    /// solvers keep ψ separate from geometric width and CFL lengths.
    /// Symmetric: an interior edge's two MeshData::slot(cell, edge) entries
    /// must carry the same value;
    /// SurfaceRouter2D::initialize enforces this when draining the
    /// [2D_EDGE_CONVEYANCE] pending rows.  See §11A of
    /// docs/2dModelStrategy.md.
    ///
    /// Cross-reference: this is the edge transmissivity ψ in the
    /// Integral-Porosity Shallow-Water literature (Sanders, Schubert and
    /// Gallegos 2008; Bruwier et al. 2017).
    std::vector<double> edge_conveyance;
    /// Change epoch of `edge_conveyance` (P4, WebGPU prep): every writer of the factors bumps it
    /// after writing, so a device backend rescans the edges only when a factor could have moved
    /// (OPENSWMM_2D_EPOCH_CHECK=1 rescans anyway and fails on a change under an unmoved epoch).
    std::uint64_t edge_conveyance_epoch = 0;

    // Surface properties
    std::vector<double> mannings_n;     ///< Manning's roughness coefficient
    std::vector<double> tri_init_depth; ///< Initial water depth (m, default 0 = dry)
    /// [2D_INITIAL_HGL] initial water-surface elevation (m, mesh datum). NaN = not
    /// prescribed, the cell then starts from tri_init_depth. A finite value overrides
    /// tri_init_depth and is clamped at the cell invert when the surface initializes.
    LazyArray<double> tri_init_hgl;
    LazyArray<double> tri_init_u; ///< [2D_INITIAL_VELOCITY] u (m/s, default 0)
    LazyArray<double> tri_init_v; ///< [2D_INITIAL_VELOCITY] v (m/s, default 0)
    InternedStrings tri_tag;      ///< Optional triangle tag

    // -----------------------------------------------------------------------
    // Vertex reconstruction stencil (pseudo-Laplacian weights)
    // -----------------------------------------------------------------------
    // Stored as CSR (compressed sparse row) for variable stencil sizes
    std::vector<int> vert_stencil_ptr;   ///< [n_vertices + 1] row pointers
    std::vector<int> vert_stencil_idx;   ///< Column indices (triangle indices)
    std::vector<double> vert_stencil_wt; ///< Pseudo-Laplacian weights

    // -----------------------------------------------------------------------
    // Coupling maps
    // -----------------------------------------------------------------------

    std::vector<int> vert_coupled_node; ///< SWMM node index (-1 = none)
    std::vector<int> tri_coupled_node;  ///< SWMM node index (-1 = none)

    // Coupling parameters (per vertex/triangle coupling point)
    std::vector<double> vert_coupling_cd; ///< Discharge coefficient (default 0.65)
    /// 1 when the coupling CD was authored (a [2D_VERTEX_NODE_MAP] CD token or
    /// an API edit). Coupling points without one take [2D_OPTIONS] COUPLING_CD.
    std::vector<uint8_t> vert_coupling_cd_set;
    std::vector<double> vert_coupling_area; ///< Effective exchange area (m²)
    /// 1 when the [2D_VERTEX_NODE_MAP] row authored an explicit AREA token.
    /// Rows without one keep the 1.0 default value but are eligible for the
    /// COUPLING_AREA AUTO derivation at coupling-point resolve.
    std::vector<uint8_t> vert_coupling_area_set;
    std::vector<double> tri_coupling_cd;   ///< Discharge coefficient
    std::vector<double> tri_coupling_area; ///< Effective exchange area

    // Deferred resolution names (populated during parsing, cleared after resolve)
    InternedStrings vert_coupled_node_name;
    InternedStrings tri_coupled_node_name;

    /// One authored node→cell coupling row (repeated-row form of
    /// [2D_TRIANGLE_NODE_MAP]). A triangle may carry several rows — one per
    /// coupled node — so these live in a flat vector, not per-triangle
    /// arrays. Source of truth for cell couplings: the parser, the GUI C API
    /// and (synthesised at resolve time) the legacy per-triangle arrays all
    /// feed this vector, and buildCouplingPoints() iterates it. The legacy
    /// arrays above are kept as a last-row-wins mirror for the existing
    /// getter API and the GeoPackage writer (single-coupling only).
    struct TriCouplingRow {
        int tri = -1;          ///< Triangle index
        int node = -1;         ///< SWMM node index (-1 until resolved)
        std::string node_name; ///< Deferred name (cleared after resolve)
        double cd = 0.65;      ///< Discharge coefficient
        bool cd_set = false;   ///< True when CD was authored; otherwise
                               ///< [2D_OPTIONS] COUPLING_CD applies.
        double area = 1.0;     ///< Effective exchange area
        bool area_set = false; ///< True when the row authored an
                               ///< explicit AREA token (COUPLING_AREA
                               ///< AUTO derives the rest at resolve).
    };
    std::vector<TriCouplingRow> tri_couplings;

    /// One [2D_SUBCATCHMENT_CELL_MAP] row: a subcatchment whose runoff goes
    /// straight to mesh cells instead of an outlet node. An empty cell token
    /// is the AUTO form: the cells around the mesh hole that holds the
    /// subcatchment's polygon. Rows append; names, cells and fractions are
    /// resolved and checked when the model opens.
    struct SubcatchCellRow {
        std::string subcatch_name; ///< Subcatchment name as authored
        std::string cell_token;    ///< Cell index or tag; empty = AUTO
        double fraction = 1.0;     ///< Share of the subcatchment's runoff
        bool fraction_set = false; ///< True when the row authored a fraction
        int subcatch = -1;         ///< Subcatchment index (resolved at open)
        int cell = -1;             ///< Cell index (resolved at open, explicit rows)
    };
    std::vector<SubcatchCellRow> subcatch_cells;

    /// [2D_REFINEMENT] (plans/2D_AMR_COARSENING_REFRAME_PLAN_2026-12-19.md): the
    /// refinement tree whose closure is the authored triangles. A BASE row is the three
    /// vertex ids of a base triangle; a SPLIT row is a node id and the vertex ids at its
    /// three edge midpoints (M12, M23, M31), in the order the tree was built. Empty when
    /// the mesh carries no tree. Read and written with the mesh; checked against the
    /// triangles at initialize and ignored, with a warning, when they disagree.
    std::vector<int> refine_base;  ///< 3 ints per BASE row
    std::vector<int> refine_split; ///< 4 ints per SPLIT row: node, m12, m23, m31
    /// True when [2D_REFINEMENT] rows are held.
    bool has_refinement() const noexcept { return !refine_base.empty(); }

    // -----------------------------------------------------------------------
    // Capacity queries
    // -----------------------------------------------------------------------

    /**
     * @brief Read the vertex-array extent.
     * @return Number of vx entries narrowed to int; parallel vertex arrays are expected to
     * match.
     * @note Read-only and allocation-free. Serialize reads with mesh resizing/mutation.
     */
    int n_vertices() const noexcept { return static_cast<int>(vx.size()); }
    /**
     * @brief Number of CELLS (triangles + quads). The historical name is kept for the ~200 call
     * sites; `n_cells()` is the same value.
     *
     * @note Read the historical per-cell extent.
     * @return Number of mixed cells, triangles plus quadrilaterals, narrowed to int.
     * @note Read-only and allocation-free. Serialize reads with mesh resizing/mutation.
     */
    int n_triangles() const noexcept { return static_cast<int>(cell_nv.size()); }
    /**
     * @brief Read the mixed-cell extent.
     * @return Number of cell_nv entries narrowed to int.
     * @note Read-only and allocation-free. Serialize reads with mesh resizing/mutation.
     */
    int n_cells() const noexcept { return static_cast<int>(cell_nv.size()); }
    /**
     * @brief Number of quadrilateral cells (O(n) scan; not a hot path).
     *
     * @note Count quadrilateral cells.
     * @return Count of entries equal to four; scans all cell_nv values without validating other
     * counts.
     * @note Read-only and allocation-free. Serialize reads with mesh resizing/mutation.
     */
    int n_quads() const noexcept {
        int q = 0;
        for (uint8_t nv : cell_nv)
            q += (nv == 4);
        return q;
    }
    /**
     * @brief Edge-slot stride of the PUBLIC (API / HDF5) layout: 3 for an all-triangle mesh
     * (byte-compatible with every existing consumer), kMaxCellVerts once a quad exists. Internal
     * SoAs always use kMaxCellVerts.
     *
     * @note Select the packed public edge-array stride.
     * @return Four when any quad exists, otherwise three, including an empty mesh; O(cell_count)
     * scan.
     * @note Read-only and allocation-free. Serialize reads with mesh resizing/mutation.
     */
    int edge_stride() const noexcept { return n_quads() > 0 ? kMaxCellVerts : 3; }
    /**
     * @brief Number of internal edge slots (n_cells * kMaxCellVerts).
     *
     * @note Read the padded internal edge-array extent.
     * @return n_cells() * kMaxCellVerts; caller ensures the int multiplication is representable.
     * @note Read-only and allocation-free. Serialize reads with mesh resizing/mutation.
     */
    int n_edge_slots() const noexcept { return n_cells() * kMaxCellVerts; }

    // -----------------------------------------------------------------------
    // Cell / edge-slot accessors
    // -----------------------------------------------------------------------

    /**
     * @brief Flat edge/vertex slot of local index k in cell c.
     *
     * @note Convert mixed-mesh padded slot coordinates.
     * @param[in] c Nonnegative zero-based cell index.
     * @param[in] k Local padded slot in [0,kMaxCellVerts).
     * @return Padded internal offset c*kMaxCellVerts+k; arithmetic and ranges are unchecked.
     * @note Pure integer mapping; caller prevents signed overflow.
     */
    static constexpr int slot(int c, int k) noexcept { return c * kMaxCellVerts + k; }
    /**
     * @brief Local index k of a flat slot; cell of a flat slot.
     *
     * @note Convert mixed-mesh padded slot coordinates.
     * @param[in] s Nonnegative padded internal slot.
     * @return Local padded offset s % kMaxCellVerts.
     * @note Pure integer mapping; caller prevents signed overflow.
     */
    static constexpr int slot_local(int s) noexcept { return s % kMaxCellVerts; }
    /**
     * @brief Convert mixed-mesh padded slot coordinates.
     * @param[in] s Nonnegative padded internal slot.
     * @return Owning cell offset s / kMaxCellVerts.
     * @note Pure integer mapping; caller prevents signed overflow.
     */
    static constexpr int slot_cell(int s) noexcept { return s / kMaxCellVerts; }

    /**
     * @brief Read one mixed-cell topology field.
     * @param[in] c Zero-based cell in [0,n_cells()); unchecked.
     * @return Stored vertex count, normally three or four.
     * @note Read-only, unchecked and allocation-free; backing arrays must be coherently sized
     * and stable.
     */
    int cell_vertex_count(int c) const noexcept { return cell_nv[static_cast<std::size_t>(c)]; }
    /**
     * @brief Read one mixed-cell topology field.
     * @param[in] c Zero-based cell in [0,n_cells()); unchecked.
     * @param[in] k Local padded slot in [0,kMaxCellVerts); caller distinguishes actual edges
     * from padding.
     * @return Zero-based referenced vertex, or -1 in a triangle padding slot.
     * @note Read-only, unchecked and allocation-free; backing arrays must be coherently sized
     * and stable.
     */
    int cell_vertex(int c, int k) const noexcept {
        return cell_v[static_cast<std::size_t>(slot(c, k))];
    }
    /**
     * @brief Area centroid of one cell from its vertex coordinates.
     * @param[in] c Zero-based cell in [0,n_cells()); unchecked.
     * @param[out] x,y Centroid in the vertex coordinate units. A quad takes the area-weighted
     * centroid of its sub-triangles (v0,v1,v2) and (v0,v2,v3), or the vertex mean at zero area.
     * @note Needs only vertices and topology, so it is valid before MeshBuilder fills
     * tri_cx/tri_cy (which it does with this function).
     */
    void cell_centroid_xy(int c, double& x, double& y) const noexcept {
        if (cell_vertex_count(c) == 3) {
            const int v0 = cell_vertex(c, 0), v1 = cell_vertex(c, 1), v2 = cell_vertex(c, 2);
            x = (vx[v0] + vx[v1] + vx[v2]) / 3.0;
            y = (vy[v0] + vy[v1] + vy[v2]) / 3.0;
            return;
        }
        double px[4], py[4];
        for (int k = 0; k < 4; ++k) {
            const int v = cell_vertex(c, k);
            px[k] = vx[v];
            py[k] = vy[v];
        }
        const double a1 =
            std::abs(0.5 * ((px[1] - px[0]) * (py[2] - py[0]) - (px[2] - px[0]) * (py[1] - py[0])));
        const double a2 =
            std::abs(0.5 * ((px[2] - px[0]) * (py[3] - py[0]) - (px[3] - px[0]) * (py[2] - py[0])));
        const double area = a1 + a2;
        if (area > 0.0) {
            x = (a1 * ((px[0] + px[1] + px[2]) / 3.0) + a2 * ((px[0] + px[2] + px[3]) / 3.0)) /
                area;
            y = (a1 * ((py[0] + py[1] + py[2]) / 3.0) + a2 * ((py[0] + py[2] + py[3]) / 3.0)) /
                area;
        } else {
            x = 0.25 * (px[0] + px[1] + px[2] + px[3]);
            y = 0.25 * (py[0] + py[1] + py[2] + py[3]);
        }
    }
    /**
     * @brief Read one mixed-cell topology field.
     * @param[in] c Zero-based cell in [0,n_cells()); unchecked.
     * @param[in] k Local padded slot in [0,kMaxCellVerts); caller distinguishes actual edges
     * from padding.
     * @return Adjacent cell, -1 for exterior edges, or -2 for padding.
     * @note Read-only, unchecked and allocation-free; backing arrays must be coherently sized
     * and stable.
     */
    int cell_neighbour(int c, int k) const noexcept {
        return cell_nbr[static_cast<std::size_t>(slot(c, k))];
    }
    /**
     * @brief Read one mixed-cell topology field.
     * @param[in] c Zero-based cell in [0,n_cells()); unchecked.
     * @return True exactly when the stored vertex count is four.
     * @note Read-only, unchecked and allocation-free; backing arrays must be coherently sized
     * and stable.
     */
    bool is_quad(int c) const noexcept { return cell_nv[static_cast<std::size_t>(c)] == 4; }

    /**
     * @brief Endpoint vertices of local edge k of cell c: v[(k+1)%nv], v[(k+2)%nv].
     *
     * @param[in] c Valid zero-based cell index with a nonzero stored vertex count.
     * @param[in] k Actual local edge, in [0,cell_vertex_count(c)).
     * @param[out] a First endpoint's zero-based vertex index.
     * @param[out] b Second endpoint's zero-based vertex index; use a distinct output reference.
     * @note Uses the shared rotated cyclic-edge convention for triangles and quads; no checks,
     * allocation or mutation.
     */
    void cell_edge_vertices(int c, int k, int& a, int& b) const noexcept {
        const int nv = cell_nv[static_cast<std::size_t>(c)];
        a = cell_v[static_cast<std::size_t>(slot(c, (k + 1) % nv))];
        b = cell_v[static_cast<std::size_t>(slot(c, (k + 2) % nv))];
    }

    /**
     * @brief Assign 3-vertex connectivity to one preallocated cell.
     * @param[in] c Valid zero-based cell index with allocated cell_nv/cell_v storage.
     * @param[in] v0 Valid vertex index in cyclic order; not checked.
     * @param[in] v1 Valid vertex index in cyclic order; not checked.
     * @param[in] v2 Valid vertex index in cyclic order; not checked.
     * @post Updates only vertex count/connectivity; the fourth vertex slot becomes -1. Neighbor
     * topology, geometry, quad VFR and stencils must be rebuilt by the caller. No allocation,
     * orientation validation, or runtime state changes.
     */
    void set_triangle(int c, int v0, int v1, int v2) noexcept {
        cell_nv[static_cast<std::size_t>(c)] = 3;
        cell_v[static_cast<std::size_t>(slot(c, 0))] = v0;
        cell_v[static_cast<std::size_t>(slot(c, 1))] = v1;
        cell_v[static_cast<std::size_t>(slot(c, 2))] = v2;
        cell_v[static_cast<std::size_t>(slot(c, 3))] = -1;
    }
    /**
     * @brief Assign 4-vertex connectivity to one preallocated cell.
     * @param[in] c Valid zero-based cell index with allocated cell_nv/cell_v storage.
     * @param[in] v0 Valid vertex index in cyclic order; not checked.
     * @param[in] v1 Valid vertex index in cyclic order; not checked.
     * @param[in] v2 Valid vertex index in cyclic order; not checked.
     * @param[in] v3 Valid vertex index in cyclic order; not checked.
     * @post Updates only vertex count/connectivity. Neighbor topology, geometry, quad VFR and
     * stencils must be rebuilt by the caller. No allocation, orientation validation, or runtime
     * state changes.
     */
    void set_quad(int c, int v0, int v1, int v2, int v3) noexcept {
        cell_nv[static_cast<std::size_t>(c)] = 4;
        cell_v[static_cast<std::size_t>(slot(c, 0))] = v0;
        cell_v[static_cast<std::size_t>(slot(c, 1))] = v1;
        cell_v[static_cast<std::size_t>(slot(c, 2))] = v2;
        cell_v[static_cast<std::size_t>(slot(c, 3))] = v3;
    }

    // -----------------------------------------------------------------------
    // Resize / allocation
    // -----------------------------------------------------------------------

    /**
     * @brief Resize vertex coordinates, tags and vertex coupling arrays.
     * @param[in] nv Nonnegative target vertex count, representable as size_t.
     * @post Preserves existing entries, initializes new coordinates/tags and coupling defaults,
     * and truncates removed entries. Does not rebuild cell references/stencils or validate
     * dangling connectivity.
     * @note Vector allocations may throw after partial resize; requires exclusive mesh access
     * and invalidates element pointers/references. No rollback or unit conversion.
     */
    void resize_vertices(int nv) {
        auto n = static_cast<std::size_t>(nv);
        vx.resize(n, 0.0);
        vy.resize(n, 0.0);
        vz.resize(n, 0.0);
        vtag.resize(n);
        vert_coupled_node.resize(n, -1);
        vert_coupled_node_name.resize(n);
        vert_coupling_cd.resize(n, 0.65);
        vert_coupling_cd_set.resize(n, 0);
        vert_coupling_area.resize(n, 1.0);
        vert_coupling_area_set.resize(n, 0);
    }

    /**
     * @brief Resize the authored per-cell arrays to nt cells. New cells are TRIANGLES
     * (cell_nv = 3, vertex slots 0 / padding −1) until set_quad() is called.
     *
     * @param[in] nt Nonnegative target mixed-cell count; the historical name includes quads.
     * @post Preserves existing entries and initializes appended properties and padded slots.
     * Does not touch the derived arrays (cell_nbr, tri_area, tri_cx/cy/cz, edge_length/nx/ny/
     * mx/my/mz/dist_c): buildMeshTopology sizes and fills those (size_neighbours,
     * size_geometry), so a parsed, not yet initialized mesh does not carry their 272 B per
     * cell. Does not rebuild topology/stencils, resize existing quad VFR side data, or prune
     * tri_couplings referring to removed cells.
     * @note Callers reconstruct those dependent arrays before use. Vector allocations may throw
     * after partial resize and invalidate references; requires exclusive mesh access. No
     * physical-unit conversion.
     */
    void resize_triangles(int nt) {
        auto n = static_cast<std::size_t>(nt);
        const auto old_n = cell_nv.size();
        cell_nv.resize(n, 3);
        const auto n4 = n * static_cast<std::size_t>(kMaxCellVerts);
        cell_v.resize(n4, 0);
        // Padding slot of every NEW triangle: vertex −1.
        for (std::size_t c = old_n; c < n; ++c)
            cell_v[c * kMaxCellVerts + 3] = -1;
        edge_conveyance.resize(n4, 1.0); // §11A — default unrestricted, authored
        ++edge_conveyance_epoch;

        mannings_n.resize(n, 0.035);
        tri_init_depth.resize(n, 0.0);
        tri_init_hgl.resize(n, std::numeric_limits<double>::quiet_NaN());
        tri_init_u.resize(n, 0.0);
        tri_init_v.resize(n, 0.0);
        tri_tag.resize(n);
        tri_coupled_node.resize(n, -1);
        tri_coupled_node_name.resize(n);
        tri_coupling_cd.resize(n, 0.65);
        tri_coupling_area.resize(n, 1.0);
    }

    /**
     * @brief Make room for at least nv vertices in every array resize_vertices() sizes.
     * @param[in] nv Nonnegative vertex count the caller expects to reach.
     * @post Extents and contents unchanged; each array's capacity is at least nv (see
     * grow_capacity for how much more). A reader that calls this before every section (repeated
     * headers, inline rows then sidecar rows) still appends in linear total time.
     * @note Reserve, never resize: n_vertices() is the extent the row parsers append at. Vector
     * allocations may throw; requires exclusive mesh access.
     */
    void reserve_vertices(int nv) {
        const auto n = static_cast<std::size_t>(nv);
        grow_capacity(vx, n);
        grow_capacity(vy, n);
        grow_capacity(vz, n);
        grow_capacity(vtag, n);
        grow_capacity(vert_coupled_node, n);
        grow_capacity(vert_coupled_node_name, n);
        grow_capacity(vert_coupling_cd, n);
        grow_capacity(vert_coupling_cd_set, n);
        grow_capacity(vert_coupling_area, n);
        grow_capacity(vert_coupling_area_set, n);
    }

    /**
     * @brief Make room for at least nt cells in every array resize_triangles() sizes.
     * @param[in] nt Nonnegative mixed-cell count the caller expects to reach.
     * @post As reserve_vertices(): extents and contents unchanged, capacity at least nt cells
     * (nt x kMaxCellVerts slots for the padded arrays).
     * @note Vector allocations may throw; requires exclusive mesh access.
     */
    void reserve_triangles(int nt) {
        const auto n = static_cast<std::size_t>(nt);
        const auto n4 = n * static_cast<std::size_t>(kMaxCellVerts);
        grow_capacity(cell_nv, n);
        grow_capacity(cell_v, n4);
        grow_capacity(edge_conveyance, n4);
        ++edge_conveyance_epoch;
        grow_capacity(mannings_n, n);
        grow_capacity(tri_init_depth, n);
        grow_capacity(tri_init_hgl, n);
        grow_capacity(tri_init_u, n);
        grow_capacity(tri_init_v, n);
        grow_capacity(tri_tag, n);
        grow_capacity(tri_coupled_node, n);
        grow_capacity(tri_coupled_node_name, n);
        grow_capacity(tri_coupling_cd, n);
        grow_capacity(tri_coupling_area, n);
    }

    /**
     * @brief Size cell_nbr for n_triangles() cells: −1 on real edge slots, −2 on padding.
     * @post neighbours_built() is true; the values are placeholders until buildMeshTopology or
     * buildCellNeighbours fills them.
     */
    void size_neighbours() {
        const auto n = cell_nv.size();
        cell_nbr.assign(n * static_cast<std::size_t>(kMaxCellVerts), -1);
        for (std::size_t c = 0; c < n; ++c)
            for (int k = cell_nv[c]; k < kMaxCellVerts; ++k)
                cell_nbr[c * kMaxCellVerts + static_cast<std::size_t>(k)] = -2;
    }

    /**
     * @brief Size the cell and edge geometry arrays for n_triangles() cells, zero-filled.
     * @post geometry_built() is true; buildMeshTopology overwrites every element.
     */
    void size_geometry() {
        const auto n = cell_nv.size();
        const auto n4 = n * static_cast<std::size_t>(kMaxCellVerts);
        for (auto* v : {&tri_area, &tri_cx, &tri_cy, &tri_cz})
            v->assign(n, 0.0);
        for (auto* v : {&edge_length, &edge_nx, &edge_ny})
            v->assign(n4, 0.0);
    }

    /// cell_nbr covers every cell (buildCellNeighbours or buildMeshTopology has run).
    bool neighbours_built() const noexcept {
        return cell_nbr.size() == cell_nv.size() * static_cast<std::size_t>(kMaxCellVerts);
    }

    /// The cell / edge geometry arrays cover every cell (buildMeshTopology has run).
    bool geometry_built() const noexcept {
        return tri_cz.size() == cell_nv.size() &&
               edge_length.size() == cell_nv.size() * static_cast<std::size_t>(kMaxCellVerts);
    }

    /**
     * @brief Midpoint of an edge slot: half the sum of its two vertices' coordinates.
     *
     * Computed from the vertices where it is read (boundary and wall edges, report-time
     * velocities, building the solver's edges) rather than stored for every slot: three doubles
     * per slot were 96 MB per million cells. A triangle's padding slot gives 0, as does an edge
     * whose vertices are not in the mesh (cells sized before their vertices). The z midpoint
     * follows the current vertex elevations, so a bed edit needs no refresh.
     * @param[in] s Edge slot, slot(cell, edge), of an existing cell.
     */
    double edge_mx(std::size_t s) const noexcept { return edge_mid(vx, s); }
    double edge_my(std::size_t s) const noexcept { return edge_mid(vy, s); } ///< @copydoc edge_mx
    double edge_mz(std::size_t s) const noexcept { return edge_mid(vz, s); } ///< @copydoc edge_mx
    /**
     * @brief Centroid-to-edge normal distance of an edge slot (the ghost-cell arm), m.
     *
     * (midpoint - centroid) . outward normal. For a triangle this equals the classic 2A/(3 xi)
     * (the centroid sits one third of the altitude up); for a quad it is the exact normal
     * distance: the ghost-cell arm every boundary-edge law uses. Computed where read
     * (boundary edges, groundwater boundaries and faces at setup) rather than stored for every
     * slot (32 MB per million cells). 0 on a triangle's padding slot and when the edge's vertices
     * are not in the mesh.
     * @param[in] s Edge slot, slot(cell, edge), of an existing cell with built geometry.
     */
    double edge_dist_c(std::size_t s) const noexcept {
        int a, b;
        if (s >= edge_nx.size() || !edge_ends(s, a, b))
            return 0.0;
        const auto c = static_cast<std::size_t>(slot_cell(static_cast<int>(s)));
        const double to_mid_x =
            0.5 * (vx[static_cast<std::size_t>(a)] + vx[static_cast<std::size_t>(b)]) - tri_cx[c];
        const double to_mid_y =
            0.5 * (vy[static_cast<std::size_t>(a)] + vy[static_cast<std::size_t>(b)]) - tri_cy[c];
        return to_mid_x * edge_nx[s] + to_mid_y * edge_ny[s];
    }
    /// The centroid distances of every slot as the array they replaced (empty until
    /// geometry_built()): what a checkpoint identity encodes.
    std::vector<double> edge_dist_c_values() const {
        std::vector<double> v(geometry_built() ? edge_length.size() : 0);
        for (std::size_t s = 0; s < v.size(); ++s)
            v[s] = edge_dist_c(s);
        return v;
    }
    /// The midpoints of every slot as the arrays they replaced (empty until geometry_built()):
    /// what a checkpoint identity encodes. axis 0 = x, 1 = y, 2 = z.
    std::vector<double> edge_mid_values(int axis) const {
        const auto& coord = axis == 0 ? vx : axis == 1 ? vy : vz;
        std::vector<double> v(geometry_built() ? edge_length.size() : 0);
        for (std::size_t s = 0; s < v.size(); ++s)
            v[s] = edge_mid(coord, s);
        return v;
    }

private:
    /// The two vertices of an edge slot; false for a triangle's padding slot and for a mesh sized
    /// without its vertices (size_geometry() on hand-set cells), whose geometry is zero.
    bool edge_ends(std::size_t s, int& a, int& b) const noexcept {
        const int c = slot_cell(static_cast<int>(s)), k = slot_local(static_cast<int>(s));
        if (k >= cell_nv[static_cast<std::size_t>(c)])
            return false;
        cell_edge_vertices(c, k, a, b);
        return a >= 0 && b >= 0 && static_cast<std::size_t>(a) < vx.size() &&
               static_cast<std::size_t>(b) < vx.size();
    }
    double edge_mid(const std::vector<double>& coord, std::size_t s) const noexcept {
        int a, b;
        if (!edge_ends(s, a, b))
            return 0.0;
        return 0.5 * (coord[static_cast<std::size_t>(a)] + coord[static_cast<std::size_t>(b)]);
    }

    /**
     * @brief Raise a vector's capacity to the power of two at or above `need`.
     * @param[in,out] v Vector whose extent and contents stay unchanged.
     * @param[in] need Minimum capacity in elements.
     * @details With libc++ and libstdc++, which double, that is the capacity the vector reached
     * growing one row at a time, now reached without the copies (MSVC grows 1.5x, so there the
     * untouched tail can be larger). The headroom usually absorbs a small following section
     * (quads after triangles) that an exact or doubling reserve would copy every array for:
     * measured on the 1 M mixed deck, peak footprint 0.55 GB against 0.79 GB with no reserve and
     * 0.90 GB with max(need, 2 x capacity) (tests/output/mesh_open_engine_2026-11-11/e2). Once
     * capacity is a power of two every regrowth doubles it, so repeated sections stay linear.
     */
    template <class V> static void grow_capacity(V& v, std::size_t need) {
        if (need > v.capacity())
            v.reserve(std::bit_ceil(need));
    }
};

} // namespace openswmm::twoD

#endif // OPENSWMM_ENGINE_2D_MESH_DATA_HPP

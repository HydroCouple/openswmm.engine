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
 * @file      SpatialFrame.hpp
 * @brief     Spatial frame — CRS specification and coordinate data for nodes/links.
 *
 * @details The spatial frame encapsulates the coordinate reference system (CRS)
 *          and georeferenced coordinates of nodes, link centroids, and
 *          subcatchment centroids. This is a new addition in version 6.0.0
 *          that prepares the engine for 2D coupling.
 *
 * ### 2D Coupling Readiness (R30)
 *
 * The SpatialFrame is designed to serve as the interface point for future
 * 2D component coupling. A 2D SWMM component will register ICouplingPoint
 * objects that map 1D nodes/links to cells in the 2D mesh.
 *
 * @see src/engine/core/SimulationOptions.hpp — CRS stored here too
 * @see Legacy reference: src/solver/objects.h — TNode.x, TNode.y coordinates
 * @see docs/MASTER_IMPLEMENTATION_PLAN.md AD-9 (CRS), R30 (2D coupling)
 *
 * @ingroup engine_core
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_SPATIAL_FRAME_HPP
#define OPENSWMM_ENGINE_SPATIAL_FRAME_HPP

#include <string>
#include <vector>
#include <cstdint>

namespace openswmm {

// ============================================================================
// Forward declarations for 2D coupling (R30)
// ============================================================================

/**
 * @brief Abstract coupling point between a 1D SWMM object and a 2D mesh cell.
 *
 * @details This will be implemented by the 2D SWMM component to register
 *          exchange points. The 1D engine does not depend on the 2D
 *          implementation — coupling is always optional.
 *
 * @ingroup engine_core
 */
class ICouplingPoint {
public:
    /**
     * @brief Destroy the concrete coupling point through its interface.
     *
     * SpatialFrame stores non-owning pointers and never invokes this destructor on registration or
     * destruction.
     */
    virtual ~ICouplingPoint() = default;

    /**
     * @brief Identify the referenced 1D object within its type-specific table.
     * @return Zero-based object index interpreted according to object_type(); validity is the
     *     implementer's responsibility.
     */
    virtual int object_index() const noexcept = 0;

    /**
     * @brief Identify the referenced 1D object category.
     * @return Borrowed category token such as NODE, LINK or SUBCATCH; pointer lifetime is defined by
     *     the implementation.
     */
    virtual const char* object_type() const noexcept = 0;

    /**
     * @brief Deliver a 1D-side sample to the concrete coupling implementation.
     *
     * This abstract interface imposes no clock, ownership, synchronization or conservation policy.
     *
     * @param[in] value Sample whose physical quantity, units and sign convention are defined by that
     *     implementation.
     */
    virtual void exchange_to_2d(double value) = 0;

    /**
     * @brief Read the sample provided by the concrete 2D coupling implementation.
     * @return Sample in the quantity/units defined by the concrete implementation; no clock advancement
     *     is prescribed by this interface.
     */
    virtual double receive_from_2d() const = 0;
};

// ============================================================================
// SpatialFrame
// ============================================================================

/**
 * @brief Spatial frame containing CRS and georeferenced coordinates.
 *
 * @details Coordinates are stored in the CRS specified by the `crs` field.
 *          If `crs` is empty, coordinates are in model units (as in legacy SWMM).
 *
 * Arrays are indexed identically to the corresponding SoA data stores
 * (NodeData, LinkData, SubcatchData). Index i in `node_x` corresponds
 * to node i in NodeData.
 *
 * @ingroup engine_core
 */
struct SpatialFrame {
    // -----------------------------------------------------------------------
    // Coordinate reference system
    // -----------------------------------------------------------------------

    /**
     * @brief CRS specification string.
     *
     * @details EPSG code (e.g., "EPSG:4326") or PROJ string
     *          (e.g., "+proj=utm +zone=33 +datum=WGS84").
     *          Empty string means no CRS is specified (legacy behavior).
     *
     * Set from the CRS key in [OPTIONS]:
     * @code
     * [OPTIONS]
     * CRS  EPSG:4326
     * @endcode
     */
    std::string crs;

    /**
     * @brief True if the CRS represents geographic coordinates (lon/lat).
     * @details Used for distance calculations and 2D coupling.
     */
    bool is_geographic = false;

    // -----------------------------------------------------------------------
    // Map extents (from [MAP] DIMENSIONS)
    // -----------------------------------------------------------------------

    /** @brief Map extent minimum X (left). */
    double map_x1 = 0.0;

    /** @brief Map extent minimum Y (bottom). */
    double map_y1 = 0.0;

    /** @brief Map extent maximum X (right). */
    double map_x2 = 0.0;

    /** @brief Map extent maximum Y (top). */
    double map_y2 = 0.0;

    /**
     * @brief Map units string from [MAP] UNITS keyword.
     * @details Typically NONE, FEET, METERS, or DEGREES.
     */
    std::string map_units;

    // -----------------------------------------------------------------------
    // Node coordinates (indexed parallel to NodeData)
    // -----------------------------------------------------------------------

    /** @brief Node X coordinates (easting or longitude). */
    std::vector<double> node_x;

    /** @brief Node Y coordinates (northing or latitude). */
    std::vector<double> node_y;

    /** @brief G-X2 (2026-09-19): 1 when the node's coordinates were authored
     *  ([COORDINATES], the GeoPackage geometry, the spatial C API or a
     *  virtual-junction split). A node whose entry is 0 sits at the (0, 0)
     *  fill and must not be located on a mesh by it. Sized with node_x. */
    std::vector<uint8_t> node_has_xy;

    // -----------------------------------------------------------------------
    // Link coordinates (one point per link — nominal centroid or from-node)
    // -----------------------------------------------------------------------

    /** @brief Link centroid X coordinates. */
    std::vector<double> link_x;

    /** @brief Link centroid Y coordinates. */
    std::vector<double> link_y;

    // -----------------------------------------------------------------------
    // Subcatchment centroid coordinates
    // -----------------------------------------------------------------------

    /** @brief Subcatchment centroid X. */
    std::vector<double> subcatch_x;

    /** @brief Subcatchment centroid Y. */
    std::vector<double> subcatch_y;

    // -----------------------------------------------------------------------
    // Link vertices (polyline points between from-node and to-node)
    // -----------------------------------------------------------------------

    /** @brief Per-link X vertices. link_vertices_x[link_idx] is a vector of X coords. */
    std::vector<std::vector<double>> link_vertices_x;

    /** @brief Per-link Y vertices. link_vertices_y[link_idx] is a vector of Y coords. */
    std::vector<std::vector<double>> link_vertices_y;

    // -----------------------------------------------------------------------
    // Subcatchment polygon vertices
    // -----------------------------------------------------------------------

    /** @brief Per-subcatchment X vertices. Multiple rings are concatenated with
     * explicit closures; the final ring may be open. */
    std::vector<std::vector<double>> subcatch_polygon_x;

    /** @brief Per-subcatchment polygon Y vertices. */
    std::vector<std::vector<double>> subcatch_polygon_y;

    // -----------------------------------------------------------------------
    // Storage footprints
    // -----------------------------------------------------------------------

    /** @brief Per-node footprint X vertices: [POLYGONS] rows naming a storage node, as the EPA
     *  SWMM 5.2.4 GUI keeps them. Display geometry only. Rings as subcatch_polygon_x. Sized
     *  lazily: a node past the end has none. Only storage nodes' footprints are written. */
    std::vector<std::vector<double>> storage_polygon_x;

    /** @brief Per-node footprint Y vertices, parallel to storage_polygon_x. */
    std::vector<std::vector<double>> storage_polygon_y;

    // -----------------------------------------------------------------------
    // Gage coordinates
    // -----------------------------------------------------------------------

    /** @brief Gage X coordinates. */
    std::vector<double> gage_x;

    /** @brief Gage Y coordinates. */
    std::vector<double> gage_y;

    // -----------------------------------------------------------------------
    // 2D coupling interface (R30)
    // -----------------------------------------------------------------------

    /**
     * @brief Registered 2D coupling points.
     *
     * @details 2D components register ICouplingPoint objects here to establish
     *          exchange at specific 1D objects. Registration stores the pointers only; a driver integrating this interface
     *          must invoke exchange_to_2d()/receive_from_2d() explicitly. The concrete
     *          SurfaceRouter2D uses its own coupling data structures.
     *
     * Not owned — the 2D component manages the lifetime of these objects.
     */
    std::vector<ICouplingPoint*> coupling_points;

    /**
     * @brief Append a borrowed coupling point without deduplication.
     *
     * Does not invoke exchange methods, locate the object on a mesh or take ownership. Caller
     * serializes vector mutation and traversal.
     *
     * @param[in] point Non-owning pointer that must outlive all uses of the frame entry; NULL is
     *     ignored.
     */
    void register_coupling_point(ICouplingPoint* point) {
        if (point)
            coupling_points.push_back(point);
    }

    /**
     * @brief Check whether the registration vector contains any entries.
     * @return True when coupling_points is nonempty; does not validate object indices, point lifetime
     *     or solver wiring.
     */
    bool has_2d_coupling() const noexcept { return !coupling_points.empty(); }

    /**
     * @brief Request capacity reduction for coordinate and vertex arrays.
     *
     * Preserves values but can invalidate references, pointers and iterators if a vector reallocates.
     * Visits outer and inner geometry vectors; node_has_xy and coupling_points are not compacted.
     * Standard vector capacity requests need not reduce allocation.
     */
    void shrink_to_fit() {
        node_x.shrink_to_fit();
        node_y.shrink_to_fit();
        link_x.shrink_to_fit();
        link_y.shrink_to_fit();
        subcatch_x.shrink_to_fit();
        subcatch_y.shrink_to_fit();
        gage_x.shrink_to_fit();
        gage_y.shrink_to_fit();

        link_vertices_x.shrink_to_fit();
        for (auto& v : link_vertices_x)
            v.shrink_to_fit();
        link_vertices_y.shrink_to_fit();
        for (auto& v : link_vertices_y)
            v.shrink_to_fit();

        subcatch_polygon_x.shrink_to_fit();
        for (auto& v : subcatch_polygon_x)
            v.shrink_to_fit();
        subcatch_polygon_y.shrink_to_fit();
        for (auto& v : subcatch_polygon_y)
            v.shrink_to_fit();

        storage_polygon_x.shrink_to_fit();
        for (auto& v : storage_polygon_x)
            v.shrink_to_fit();
        storage_polygon_y.shrink_to_fit();
        for (auto& v : storage_polygon_y)
            v.shrink_to_fit();
    }
};

} /* namespace openswmm */

#endif /* OPENSWMM_ENGINE_SPATIAL_FRAME_HPP */

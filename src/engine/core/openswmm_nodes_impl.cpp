#include "../hydrology/LidNode.hpp"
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
 * @file      openswmm_nodes_impl.cpp
 * @brief     C API implementation — node identity, creation, properties, state, bulk.
 *
 * @see include/openswmm/engine/openswmm_nodes.h
 * @ingroup engine_api
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "openswmm_api_common.hpp"
#include "NamedObjectOverrides.hpp"
#include "TypeHelpers.hpp"
#include "../../../include/openswmm/engine/openswmm_nodes.h"
#include "../data/StorageGeometry.hpp"
#include "../edit/VirtualJunctionOps.hpp"
#include "../hydraulics/Node.hpp"
#include "../input/PostParseResolver.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

using openswmm::c_to_internal_node_type;
using openswmm::internal_to_c_node_type;
using openswmm::StorageShape;
using openswmm::storage_shape_is_valid_code;
using openswmm::storage_shape_is_geometric;
using openswmm::storage_shape_coeffs;

extern "C" {

// ============================================================================
// Identity
// ============================================================================

SWMM_ENGINE_API int swmm_node_count(SWMM_Engine engine) {
    if (!engine)
        return -1;
    return to_engine(engine)->context().n_nodes();
}

SWMM_ENGINE_API int swmm_node_index(SWMM_Engine engine, const char* id) {
    if (!engine || !id)
        return -1;
    return to_engine(engine)->context().node_names.find(id);
}

SWMM_ENGINE_API const char* swmm_node_id(SWMM_Engine engine, int idx) {
    if (!engine)
        return nullptr;
    const auto& ctx = to_engine(engine)->context();
    if (idx < 0 || idx >= ctx.n_nodes())
        return nullptr;
    return ctx.node_names.name_of(idx).c_str();
}

SWMM_ENGINE_API int swmm_node_get_export_receipt(SWMM_Engine engine, int idx,
                                                 SWMM_OutfallExportReceipt* receipt,
                                                 double* amounts, int count) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    if (idx < 0 || idx >= ctx.n_nodes())
        return SWMM_ERR_BADINDEX;
    if (!receipt || count < 0 || (count && !amounts) || count != ctx.n_pollutants())
        return SWMM_ERR_BADPARAM;
    if (ctx.nodes.type[idx] != openswmm::NodeType::OUTFALL)
        return SWMM_ERR_BADPARAM;
    const int row = ctx.node_subtypes.outfall_row(idx);
    if (row < 0 || ctx.node_subtypes.outfalls.route_to[row] >= 0 ||
        (static_cast<std::size_t>(idx) < ctx.surface_outfall_link_limit.size() &&
         std::isfinite(ctx.surface_outfall_link_limit[idx])))
        return SWMM_ERR_BADPARAM;
    if (ctx.outfall_exports.water_m3.size() != static_cast<std::size_t>(ctx.n_nodes()))
        return SWMM_ERR_LIFECYCLE;
    unsigned flags = 1;
    if (!ctx.options.ignore_quality &&
        ctx.options.quality_solver == openswmm::QualitySolverKind::LEGACY)
        flags |= 2;
    if (ctx.options.heat_transport &&
        ctx.options.quality_solver == openswmm::QualitySolverKind::LEGACY)
        flags |= 4;
    *receipt = {ctx.outfall_exports.water_m3[idx], ctx.outfall_exports.reverse_m3[idx],
                ctx.outfall_exports.heat_j[idx], flags};
    for (int p = 0; p < count; ++p)
        amounts[p] =
            ctx.outfall_exports.pollutant_amounts[static_cast<std::size_t>(idx) * count + p];
    return SWMM_OK;
}

// ============================================================================
// Creation (BUILDING or OPENED — "editable" states)
// ============================================================================
// Nodes may be appended in either BUILDING (programmatic construction) or
// OPENED (interactive editing after the .inp has been parsed). The engine's
// per-index SoA is pure append-resize plus value assignment; no solver state
// depends on node count being frozen until swmm_engine_initialize runs.

SWMM_ENGINE_API int swmm_node_add(SWMM_Engine engine, const char* id, int type) {
    CHECK_HANDLE(engine);
    if (!id)
        return SWMM_ERR_BADPARAM;

    openswmm::NodeType internal_type = openswmm::NodeType::JUNCTION;
    if (!c_to_internal_node_type(type, internal_type))
        return SWMM_ERR_BADPARAM;

    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);

    // Check for duplicate ID
    if (ctx.node_names.find(id) >= 0)
        return SWMM_ERR_BADPARAM;

    // Add to name index (assigns next sequential index)
    int idx = ctx.node_names.add(id);

    // Grow SoA and spatial arrays to accommodate new node (preserving existing data)
    int n = ctx.node_names.size();
    ctx.nodes.grow_to(n);
    const auto un = static_cast<std::size_t>(n);
    if (ctx.spatial.node_x.size() < un)
        ctx.spatial.node_x.resize(un, 0.0);
    if (ctx.spatial.node_y.size() < un)
        ctx.spatial.node_y.resize(un, 0.0);

    // Set type and create the subtype side-table row (single source of truth).
    ctx.node_subtypes.set_node_type(ctx.nodes, idx, internal_type);

    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_pop_last(SWMM_Engine engine, const char* id) {
    CHECK_HANDLE(engine);
    if (!id)
        return SWMM_ERR_BADPARAM;

    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);

    const int n = ctx.node_names.size();
    if (n <= 0)
        return SWMM_ERR_BADINDEX;

    const int tail = n - 1;
    if (ctx.node_names.name_of(tail) != id)
        return SWMM_ERR_BADINDEX;

    // Guard against dangling link references. The GUI must cascade-remove
    // any link whose from/to endpoint is the tail node before popping it.
    for (int i = 0; i < ctx.n_links(); ++i) {
        if (ctx.links.node1[static_cast<std::size_t>(i)] == tail ||
            ctx.links.node2[static_cast<std::size_t>(i)] == tail) {
            return SWMM_ERR_BADPARAM;
        }
    }

    ctx.node_names.pop_back();
    ctx.nodes.erase_at(tail);
    ctx.node_subtypes.erase_node(tail, ctx.nodes.count());
    // Shrink spatial arrays to match reduced node count
    if (!ctx.spatial.node_x.empty())
        ctx.spatial.node_x.pop_back();
    if (!ctx.spatial.node_y.empty())
        ctx.spatial.node_y.pop_back();
    // A node added later must not take this one's footprint.
    if (ctx.spatial.storage_polygon_x.size() > static_cast<std::size_t>(tail)) {
        ctx.spatial.storage_polygon_x.resize(static_cast<std::size_t>(tail));
        ctx.spatial.storage_polygon_y.resize(static_cast<std::size_t>(tail));
    }
    return SWMM_OK;
}

// ============================================================================
// Geometry setters (BUILDING or OPENED only)
// ============================================================================

SWMM_ENGINE_API int swmm_node_set_invert_elev(SWMM_Engine engine, int idx, double elev) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    ctx.nodes.invert_elev[static_cast<std::size_t>(idx)] =
        to_internal(ctx, openswmm::ucf::LENGTH, elev); // units
    // The conduits ending here have a new drop (#354).
    openswmm::input::refresh_node_conduit_slopes(ctx, idx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_max_depth(SWMM_Engine engine, int idx, double depth) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    ctx.nodes.full_depth[static_cast<std::size_t>(idx)] =
        to_internal(ctx, openswmm::ucf::LENGTH, depth); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_surcharge_depth(SWMM_Engine engine, int idx, double depth) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    ctx.nodes.sur_depth[static_cast<std::size_t>(idx)] =
        to_internal(ctx, openswmm::ucf::LENGTH, depth); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_storage_area(SWMM_Engine engine, int idx, double area) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (!std::isfinite(area) || area < 0.0 || ctx.nodes.type[idx] != openswmm::NodeType::JUNCTION ||
        ctx.nodes.is_virtual[idx] || ctx.nodes.is_inlet[idx])
        return SWMM_ERR_BADPARAM;
    const double f = openswmm::ucf::UCF(openswmm::ucf::LENGTH, ctx.options);
    const double internal_area = area / (f * f);
    if (!std::isfinite(internal_area))
        return SWMM_ERR_BADPARAM;
    ctx.nodes.storage_area[idx] = exact_inverse(internal_area, f * f, area);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_storage_area(SWMM_Engine engine, int idx, double* area) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (!area)
        return SWMM_ERR_BADPARAM;
    const double f = openswmm::ucf::UCF(openswmm::ucf::LENGTH, ctx.options);
    *area = ctx.nodes.storage_area[idx] * (f * f);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_pond_area(SWMM_Engine engine, int idx, double area) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    // units: ponded area = LENGTH^2 (ft2/m2); one factor both ways so the area reads back
    const double f = openswmm::ucf::UCF(openswmm::ucf::LENGTH, ctx.options);
    const double f2 = f * f;
    ctx.nodes.ponded_area[static_cast<std::size_t>(idx)] = exact_inverse(area / f2, f2, area);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_initial_depth(SWMM_Engine engine, int idx, double depth) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    // The authored initial condition: initialize() derives the starting depth, head and volume from
    // it and the .inp writer saves it. Writing the current depth instead was lost at initialize();
    // after initialize() the start state already exists, so the setter refuses (LIFECYCLE).
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    ctx.nodes.init_depth[static_cast<std::size_t>(idx)] =
        to_internal(ctx, openswmm::ucf::LENGTH, depth); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_rim_depth(SWMM_Engine engine, int idx, double depth) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    // Rendering-only (see header): stored like any other length, read by no
    // solver path. Negative input means "unset".
    const double d = (depth > 0.0) ? to_internal(ctx, openswmm::ucf::LENGTH, depth) : 0.0; // units
    ctx.nodes.rim_depth[static_cast<std::size_t>(idx)] = d;
    return SWMM_OK;
}

// ============================================================================
// Geometry getters
// ============================================================================

SWMM_ENGINE_API int swmm_node_get_type(SWMM_Engine engine, int idx, int* type) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (type)
        *type = internal_to_c_node_type(ctx.nodes.type[static_cast<std::size_t>(idx)]);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_is_virtual(SWMM_Engine engine, int idx, int* is_virtual) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (is_virtual) {
        const auto ui = static_cast<std::size_t>(idx);
        *is_virtual = (ui < ctx.nodes.is_virtual.size() && ctx.nodes.is_virtual[ui]) ? 1 : 0;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_virtual(SWMM_Engine engine, int idx, int make_virtual) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int code = openswmm::edit::vj_set_virtual(ctx, idx, make_virtual != 0);
    if (code == 0)
        return SWMM_OK;
    if (code == -1)
        return SWMM_ERR_BADPARAM; // non-junction node
    return code;                  // distinct ERR_VJ_* rule code (see openswmm_nodes.h)
}

SWMM_ENGINE_API int swmm_node_virtual_eligible(SWMM_Engine engine, int idx, int* rule_code) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (rule_code)
        *rule_code = openswmm::edit::vj_rule_violation(ctx, idx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_is_inlet(SWMM_Engine engine, int idx, int* is_inlet) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (is_inlet) {
        const auto ui = static_cast<std::size_t>(idx);
        *is_inlet = (ui < ctx.nodes.is_inlet.size() && ctx.nodes.is_inlet[ui]) ? 1 : 0;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_inlet_eligible(SWMM_Engine engine, int idx, int for_drop_inlet,
                                             int* rule_code) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (rule_code)
        *rule_code = openswmm::edit::ij_rule_violation(ctx, idx, for_drop_inlet != 0);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_inlet(SWMM_Engine engine, int idx, int make_inlet) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int code = openswmm::edit::ij_set_inlet(ctx, idx, make_inlet != 0);
    if (code == 0)
        return SWMM_OK;
    if (code == -1)
        return SWMM_ERR_BADPARAM; // non-junction node
    return code;                  // distinct ERR_VJ_* / ERR_IJ_* rule code (openswmm_nodes.h)
}

SWMM_ENGINE_API int swmm_node_get_invert_elev(SWMM_Engine engine, int idx, double* elev) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (elev)
        *elev = to_display(ctx, openswmm::ucf::LENGTH,
                           ctx.nodes.invert_elev[static_cast<std::size_t>(idx)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_max_depth(SWMM_Engine engine, int idx, double* depth) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (depth)
        *depth = to_display(ctx, openswmm::ucf::LENGTH,
                            ctx.nodes.full_depth[static_cast<std::size_t>(idx)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_rim_depth(SWMM_Engine engine, int idx, double* depth) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (depth)
        *depth = to_display(ctx, openswmm::ucf::LENGTH,
                            ctx.nodes.rim_depth[static_cast<std::size_t>(idx)]); // units
    return SWMM_OK;
}

// ============================================================================
// Hydraulic state getters/setters
// ============================================================================

SWMM_ENGINE_API int swmm_node_get_depth(SWMM_Engine engine, int idx, double* depth) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (depth)
        *depth = to_display(ctx, openswmm::ucf::LENGTH,
                            ctx.nodes.depth[static_cast<std::size_t>(idx)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_depth(SWMM_Engine engine, int idx, double depth) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_RUNNING(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    ctx.nodes.depth[static_cast<std::size_t>(idx)] =
        to_internal(ctx, openswmm::ucf::LENGTH, depth); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_head(SWMM_Engine engine, int idx, double* head) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (head)
        *head = to_display(ctx, openswmm::ucf::LENGTH,
                           ctx.nodes.head[static_cast<std::size_t>(idx)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_volume(SWMM_Engine engine, int idx, double* volume) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (volume)
        *volume = to_display(ctx, openswmm::ucf::VOLUME,
                             ctx.nodes.volume[static_cast<std::size_t>(idx)] +
                                 openswmm::lidnode::heldVolume(ctx, idx)); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_lateral_inflow(SWMM_Engine engine, int idx, double* inflow) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (inflow)
        *inflow = to_display(ctx, openswmm::ucf::FLOW,
                             ctx.nodes.lat_flow[static_cast<std::size_t>(idx)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_overflow(SWMM_Engine engine, int idx, double* overflow) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (overflow)
        *overflow = to_display(ctx, openswmm::ucf::FLOW,
                               ctx.nodes.overflow[static_cast<std::size_t>(idx)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_inflow(SWMM_Engine engine, int idx, double* inflow) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    // Total inflow = lateral + upstream — upstream computed during routing
    if (inflow)
        *inflow = to_display(ctx, openswmm::ucf::FLOW,
                             ctx.nodes.lat_flow[static_cast<std::size_t>(idx)]); // units
    return SWMM_OK;
}

// ============================================================================
// Runtime forcing (RUNNING state only)
// ============================================================================

SWMM_ENGINE_API int swmm_node_set_lateral_inflow(SWMM_Engine engine, int idx, double flow) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_RUNNING(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    auto uidx = static_cast<std::size_t>(idx);
    if (uidx >= ctx.nodes.user_lat_flow.size()) {
        // Lazily resize if not yet allocated (e.g. hot-started context)
        ctx.nodes.user_lat_flow.resize(ctx.nodes.lat_flow.size(), 0.0);
    }
    ctx.nodes.user_lat_flow[uidx] = to_internal(ctx, openswmm::ucf::FLOW, flow); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_quality_mass_flux(SWMM_Engine engine, int node_idx,
                                                    int pollutant_idx, double mass_rate) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_RUNNING(ctx);
    CHECK_INDEX(node_idx >= 0 && node_idx < ctx.n_nodes());
    int np = ctx.n_pollutants();
    CHECK_INDEX(pollutant_idx >= 0 && pollutant_idx < np);
    auto flat = static_cast<std::size_t>(node_idx) * static_cast<std::size_t>(np) +
                static_cast<std::size_t>(pollutant_idx);
    if (flat >= ctx.nodes.user_conc_mass_flux.size()) {
        // Lazily resize if not yet allocated
        ctx.nodes.user_conc_mass_flux.resize(
            static_cast<std::size_t>(ctx.n_nodes()) * static_cast<std::size_t>(np), 0.0);
    }
    ctx.nodes.user_conc_mass_flux[flat] = mass_rate;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_head_boundary(SWMM_Engine engine, int idx, double head) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_RUNNING(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    auto uidx = static_cast<std::size_t>(idx);
    if (ctx.nodes.type[uidx] != openswmm::NodeType::OUTFALL)
        return SWMM_ERR_BADPARAM;
    const int r = ctx.node_subtypes.outfall_row(idx);
    if (r >= 0) {
        const auto ur = static_cast<std::size_t>(r);
        ctx.node_subtypes.outfalls.param[ur] =
            to_internal(ctx, openswmm::ucf::LENGTH, head); // units
        ctx.node_subtypes.outfalls.bc_type[ur] = openswmm::OutfallType::FIXED;
    }
    return SWMM_OK;
}

// ============================================================================
// Water quality (Phase 8)
// ============================================================================

SWMM_ENGINE_API int swmm_node_get_quality(SWMM_Engine engine, int node_idx, int pollutant_idx,
                                          double* conc) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(node_idx >= 0 && node_idx < ctx.n_nodes());
    int np = ctx.n_pollutants();
    CHECK_INDEX(pollutant_idx >= 0 && pollutant_idx < np);
    if (conc)
        *conc = ctx.nodes.conc[static_cast<std::size_t>(node_idx) * static_cast<std::size_t>(np) +
                               static_cast<std::size_t>(pollutant_idx)];
    return SWMM_OK;
}

// ============================================================================
// Bulk access
// ============================================================================

SWMM_ENGINE_API int swmm_node_get_depths_bulk(SWMM_Engine engine, double* buf, int count) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const int n = std::min(count, ctx.n_nodes());
    for (int i = 0; i < n; ++i)
        buf[i] = to_display(ctx, openswmm::ucf::LENGTH,
                            ctx.nodes.depth[static_cast<std::size_t>(i)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_heads_bulk(SWMM_Engine engine, double* buf, int count) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const int n = std::min(count, ctx.n_nodes());
    for (int i = 0; i < n; ++i)
        buf[i] = to_display(ctx, openswmm::ucf::LENGTH,
                            ctx.nodes.head[static_cast<std::size_t>(i)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_inflows_bulk(SWMM_Engine engine, double* buf, int count) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const int n = std::min(count, ctx.n_nodes());
    for (int i = 0; i < n; ++i)
        buf[i] = to_display(ctx, openswmm::ucf::FLOW,
                            ctx.nodes.lat_flow[static_cast<std::size_t>(i)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_overflows_bulk(SWMM_Engine engine, double* buf, int count) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const int n = std::min(count, ctx.n_nodes());
    for (int i = 0; i < n; ++i)
        buf[i] = to_display(ctx, openswmm::ucf::FLOW,
                            ctx.nodes.overflow[static_cast<std::size_t>(i)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_depths_bulk(SWMM_Engine engine, const double* buf, int count) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_RUNNING(ctx);
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const int n = std::min(count, ctx.n_nodes());
    for (int i = 0; i < n; ++i)
        ctx.nodes.depth[static_cast<std::size_t>(i)] =
            to_internal(ctx, openswmm::ucf::LENGTH, buf[i]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_lat_inflows_bulk(SWMM_Engine engine, const double* buf,
                                                   int count) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_RUNNING(ctx);
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const int n = std::min(count, ctx.n_nodes());
    for (int i = 0; i < n; ++i)
        ctx.nodes.lat_flow[static_cast<std::size_t>(i)] =
            to_internal(ctx, openswmm::ucf::FLOW, buf[i]); // units
    return SWMM_OK;
}

// ----------------------------------------------------------------------------
// Phase 3 bulk getters — volumes, outflows, losses, lateral_inflows, ids.
// Each follows the same "memcpy into caller's buffer" pattern as the bulk
// getters above. Non-pump links / non-existent state is not a concern here
// because every node maintains all of these fields after initialization.
//
// Naming note: `swmm_node_get_lateral_inflows_bulk` reads the same `lat_flow`
// SoA column as the pre-existing `swmm_node_get_inflows_bulk`; the older
// name was labelled "total inflows" in error and is retained for backward
// compatibility. New callers should prefer the explicitly-named variant.
// See docs/C_API_BINDINGS_MCP_IMPROVEMENT_PLAN.md Appendix A item 3.
// ----------------------------------------------------------------------------

SWMM_ENGINE_API int swmm_node_get_volumes_bulk(SWMM_Engine engine, double* buf, int count) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const int n = std::min(count, ctx.n_nodes());
    for (int i = 0; i < n; ++i)
        buf[i] = to_display(ctx, openswmm::ucf::VOLUME,
                            ctx.nodes.volume[static_cast<std::size_t>(i)] +
                                openswmm::lidnode::heldVolume(ctx, i)); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_outflows_bulk(SWMM_Engine engine, double* buf, int count) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const int n = std::min(count, ctx.n_nodes());
    for (int i = 0; i < n; ++i)
        buf[i] = to_display(ctx, openswmm::ucf::FLOW,
                            ctx.nodes.outflow[static_cast<std::size_t>(i)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_losses_bulk(SWMM_Engine engine, double* buf, int count) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const int n = std::min(count, ctx.n_nodes());
    for (int i = 0; i < n; ++i)
        buf[i] = to_display(ctx, openswmm::ucf::FLOW,
                            ctx.nodes.losses[static_cast<std::size_t>(i)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_lateral_inflows_bulk(SWMM_Engine engine, double* buf, int count) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const int n = std::min(count, ctx.n_nodes());
    for (int i = 0; i < n; ++i)
        buf[i] = to_display(ctx, openswmm::ucf::FLOW,
                            ctx.nodes.lat_flow[static_cast<std::size_t>(i)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_ids_bulk(SWMM_Engine engine, char* buf, int stride, int count) {
    CHECK_HANDLE(engine);
    if (!buf || stride < 2 || count <= 0)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    const int n = std::min(count, ctx.n_nodes());
    const std::size_t s = static_cast<std::size_t>(stride);

    // Zero the requested region up front; that way any IDs shorter than
    // stride are NUL-terminated without an explicit per-slot write, and a
    // partial read leaves a clean tail.
    std::fill_n(buf, s * static_cast<std::size_t>(n), '\0');

    for (int i = 0; i < n; ++i) {
        const std::string& name = ctx.node_names.name_of(i);
        // Truncate (never overflow): leave the last byte of each slot as
        // the NUL terminator.
        const std::size_t copy_n = std::min(name.size(), s - 1);
        std::memcpy(buf + static_cast<std::size_t>(i) * s, name.data(), copy_n);
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_quality_bulk(SWMM_Engine engine, int pollutant_idx, double* buf,
                                               int count) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    int np = ctx.n_pollutants();
    CHECK_INDEX(pollutant_idx >= 0 && pollutant_idx < np);
    const int n = std::min(count, ctx.n_nodes());
    for (int i = 0; i < n; ++i) {
        buf[i] = ctx.nodes.conc[static_cast<std::size_t>(i) * static_cast<std::size_t>(np) +
                                static_cast<std::size_t>(pollutant_idx)];
    }
    return SWMM_OK;
}

// ============================================================================
// Storage Node API
// ============================================================================

SWMM_ENGINE_API int swmm_node_set_storage_curve(SWMM_Engine engine, int idx, int curve_idx) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int r = ctx.node_subtypes.storage_row(idx);
    if (r >= 0) {
        const auto ur = static_cast<std::size_t>(r);
        ctx.node_subtypes.storages.curve[ur] = curve_idx;
        // Keep shape coherent with the curve so a caller can never wedge a node into
        // "shape says PYRAMIDAL but a curve is attached". Attaching ⇒ TABULAR;
        // detaching ⇒ back to FUNCTIONAL, which is what curve < 0 has always meant.
        ctx.node_subtypes.storages.shape[ur] =
            (curve_idx >= 0) ? StorageShape::TABULAR : StorageShape::FUNCTIONAL;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_storage_curve(SWMM_Engine engine, int idx, int* curve_idx) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int r = ctx.node_subtypes.storage_row(idx);
    if (curve_idx)
        *curve_idx = (r >= 0) ? ctx.node_subtypes.storages.curve[static_cast<std::size_t>(r)] : -1;
    return SWMM_OK;
}

// TODO(units): storage/exfil rate-unit conversion unverified
SWMM_ENGINE_API int swmm_node_set_storage_functional(SWMM_Engine engine, int idx, double a,
                                                     double b, double c) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int r = ctx.node_subtypes.storage_row(idx);
    if (r >= 0) {
        const auto ur = static_cast<std::size_t>(r);
        ctx.node_subtypes.storages.a[ur] = a;
        ctx.node_subtypes.storages.b[ur] = b;
        ctx.node_subtypes.storages.c[ur] = c;
        // Writing power-law coefficients means the node IS functional: drop any curve
        // and any geometric shape, else the solver would read these a/b/c as the
        // quadratic coefficients of a cone.
        ctx.node_subtypes.storages.shape[ur] = StorageShape::FUNCTIONAL;
        ctx.node_subtypes.storages.curve[ur] = -1;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_storage_functional(SWMM_Engine engine, int idx, double* a,
                                                     double* b, double* c) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int r = ctx.node_subtypes.storage_row(idx);
    if (r >= 0) {
        const auto ur = static_cast<std::size_t>(r);
        if (a)
            *a = ctx.node_subtypes.storages.a[ur];
        if (b)
            *b = ctx.node_subtypes.storages.b[ur];
        if (c)
            *c = ctx.node_subtypes.storages.c[ur];
    } else {
        if (a)
            *a = 0.0;
        if (b)
            *b = 0.0;
        if (c)
            *c = 0.0;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_storage_shape(SWMM_Engine engine, int idx, int shape) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (!storage_shape_is_valid_code(shape))
        return SWMM_ERR_BADPARAM;

    const int r = ctx.node_subtypes.storage_row(idx);
    if (r >= 0) {
        const auto ur = static_cast<std::size_t>(r);
        auto& S = ctx.node_subtypes.storages;
        const auto s = static_cast<StorageShape>(shape);
        S.shape[ur] = s;
        // A geometric shape cannot also be tabulated; drop the curve and re-derive the
        // coefficients from whatever raw params the row already carries. If those are
        // still at their 0 defaults the derivation fails and a/b/c are left alone —
        // the caller is expected to follow with set_storage_geometry().
        if (storage_shape_is_geometric(s)) {
            S.curve[ur] = -1;
            double a = 0.0, b = 0.0, c = 0.0;
            if (storage_shape_coeffs(s, S.p1[ur], S.p2[ur], S.p3[ur], a, b, c)) {
                S.a[ur] = a;
                S.b[ur] = b;
                S.c[ur] = c;
            }
        } else if (s == StorageShape::FUNCTIONAL) {
            S.curve[ur] = -1;
        }
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_storage_shape(SWMM_Engine engine, int idx, int* shape) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int r = ctx.node_subtypes.storage_row(idx);
    if (shape) {
        *shape =
            (r >= 0)
                ? static_cast<int>(ctx.node_subtypes.storages.shape[static_cast<std::size_t>(r)])
                : static_cast<int>(StorageShape::FUNCTIONAL);
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_storage_geometry(SWMM_Engine engine, int idx, double p1,
                                                   double p2, double p3) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());

    const int r = ctx.node_subtypes.storage_row(idx);
    if (r >= 0) {
        const auto ur = static_cast<std::size_t>(r);
        auto& S = ctx.node_subtypes.storages;
        const StorageShape s = S.shape[ur];
        if (!storage_shape_is_geometric(s))
            return SWMM_ERR_BADPARAM; // set the shape first
        // Reject bad dimensions BEFORE mutating, so a failed call leaves the node on
        // its previous valid geometry rather than half-written.
        double a = 0.0, b = 0.0, c = 0.0;
        if (!storage_shape_coeffs(s, p1, p2, p3, a, b, c))
            return SWMM_ERR_BADPARAM;
        S.p1[ur] = p1;
        S.p2[ur] = p2;
        S.p3[ur] = p3;
        S.a[ur] = a;
        S.b[ur] = b;
        S.c[ur] = c;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_storage_geometry(SWMM_Engine engine, int idx, double* p1,
                                                   double* p2, double* p3) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int r = ctx.node_subtypes.storage_row(idx);
    if (r >= 0) {
        const auto ur = static_cast<std::size_t>(r);
        if (p1)
            *p1 = ctx.node_subtypes.storages.p1[ur];
        if (p2)
            *p2 = ctx.node_subtypes.storages.p2[ur];
        if (p3)
            *p3 = ctx.node_subtypes.storages.p3[ur];
    } else {
        if (p1)
            *p1 = 0.0;
        if (p2)
            *p2 = 0.0;
        if (p3)
            *p3 = 0.0;
    }
    return SWMM_OK;
}

// TODO(units): storage/exfil rate-unit conversion unverified
// The storage seepage rate is the constant-rate form of storage exfiltration
// (a [STORAGE] row ending in a bare Ksat): Ksat with zero suction and IMD. A
// separate seep_rate was never read by routing, so a rate set here had no
// effect; it now drives the exfiltration the solver computes.
SWMM_ENGINE_API int swmm_node_set_storage_seep_rate(SWMM_Engine engine, int idx, double rate) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (!(rate >= 0.0))
        return SWMM_ERR_BADPARAM;
    // Only a storage unit seeps: any other node refuses the rate rather than drop the value.
    const int r = ctx.node_subtypes.storage_row(idx);
    if (r < 0)
        return SWMM_ERR_BADPARAM;
    auto& S = ctx.node_subtypes.storages;
    const auto ur = static_cast<std::size_t>(r);
    S.exfil_suction[ur] = 0.0;
    S.exfil_ksat[ur] = rate;
    S.exfil_imd[ur] = 0.0;
    S.seep_rate[ur] = rate;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_storage_seep_rate(SWMM_Engine engine, int idx, double* rate) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int r = ctx.node_subtypes.storage_row(idx);
    double value = 0.0;
    if (r >= 0) {
        const auto& S = ctx.node_subtypes.storages;
        const auto ur = static_cast<std::size_t>(r);
        if (S.exfil_suction[ur] == 0.0 && S.exfil_imd[ur] == 0.0)
            value = S.exfil_ksat[ur];
    }
    if (rate)
        *rate = value;
    return SWMM_OK;
}

// TODO(units): storage/exfil rate-unit conversion unverified
SWMM_ENGINE_API int swmm_node_set_exfil_params(SWMM_Engine engine, int idx, double suction,
                                               double ksat, double imd) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int r = ctx.node_subtypes.storage_row(idx);
    if (r >= 0) {
        const auto ur = static_cast<std::size_t>(r);
        ctx.node_subtypes.storages.exfil_suction[ur] = suction;
        ctx.node_subtypes.storages.exfil_ksat[ur] = ksat;
        ctx.node_subtypes.storages.exfil_imd[ur] = imd;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_exfil_params(SWMM_Engine engine, int idx, double* suction,
                                               double* ksat, double* imd) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int r = ctx.node_subtypes.storage_row(idx);
    if (r >= 0) {
        const auto ur = static_cast<std::size_t>(r);
        if (suction)
            *suction = ctx.node_subtypes.storages.exfil_suction[ur];
        if (ksat)
            *ksat = ctx.node_subtypes.storages.exfil_ksat[ur];
        if (imd)
            *imd = ctx.node_subtypes.storages.exfil_imd[ur];
    } else {
        if (suction)
            *suction = 0.0;
        if (ksat)
            *ksat = 0.0;
        if (imd)
            *imd = 0.0;
    }
    return SWMM_OK;
}

// ============================================================================
// Outfall Node API
// ============================================================================

SWMM_ENGINE_API int swmm_node_set_outfall_type(SWMM_Engine engine, int idx, int type) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int r = ctx.node_subtypes.outfall_row(idx);
    if (r >= 0)
        ctx.node_subtypes.outfalls.bc_type[static_cast<std::size_t>(r)] =
            static_cast<openswmm::OutfallType>(type);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_outfall_type(SWMM_Engine engine, int idx, int* type) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int r = ctx.node_subtypes.outfall_row(idx);
    if (type)
        *type =
            (r >= 0)
                ? static_cast<int>(ctx.node_subtypes.outfalls.bc_type[static_cast<std::size_t>(r)])
                : static_cast<int>(openswmm::OutfallType::FREE);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_outfall_stage(SWMM_Engine engine, int idx, double stage) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const double sv = to_internal(ctx, openswmm::ucf::LENGTH, stage); // units
    const int r = ctx.node_subtypes.outfall_row(idx);
    if (r >= 0) {
        const auto ur = static_cast<std::size_t>(r);
        ctx.node_subtypes.outfalls.param[ur] = sv;
        ctx.node_subtypes.outfalls.bc_type[ur] = openswmm::OutfallType::FIXED;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_outfall_tidal(SWMM_Engine engine, int idx, int curve_idx) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int r = ctx.node_subtypes.outfall_row(idx);
    if (r >= 0) {
        const auto ur = static_cast<std::size_t>(r);
        ctx.node_subtypes.outfalls.param[ur] = static_cast<double>(curve_idx);
        ctx.node_subtypes.outfalls.bc_type[ur] = openswmm::OutfallType::TIDAL;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_outfall_timeseries(SWMM_Engine engine, int idx, int ts_idx) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int r = ctx.node_subtypes.outfall_row(idx);
    if (r >= 0) {
        const auto ur = static_cast<std::size_t>(r);
        ctx.node_subtypes.outfalls.param[ur] = static_cast<double>(ts_idx);
        ctx.node_subtypes.outfalls.bc_type[ur] = openswmm::OutfallType::TIMESERIES;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_outfall_param(SWMM_Engine engine, int idx, double* param) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int r = ctx.node_subtypes.outfall_row(idx);
    const auto otype = (r >= 0) ? ctx.node_subtypes.outfalls.bc_type[static_cast<std::size_t>(r)]
                                : openswmm::OutfallType::FREE;
    const double opar =
        (r >= 0) ? ctx.node_subtypes.outfalls.param[static_cast<std::size_t>(r)] : 0.0;
    if (param) {
        // units: param holds a LENGTH (stage) only when type==FIXED; for
        // TIDAL/TIMESERIES it is a raw curve/timeseries index — never convert.
        if (otype == openswmm::OutfallType::FIXED)
            *param = to_display(ctx, openswmm::ucf::LENGTH, opar); // units
        else
            *param = opar;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_outfall_tidal(SWMM_Engine engine, int idx, int* curve_idx) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (!curve_idx)
        return SWMM_ERR_BADPARAM;
    const int r = ctx.node_subtypes.outfall_row(idx);
    const auto otype = (r >= 0) ? ctx.node_subtypes.outfalls.bc_type[static_cast<std::size_t>(r)]
                                : openswmm::OutfallType::FREE;
    if (otype != openswmm::OutfallType::TIDAL)
        return SWMM_ERR_BADPARAM;
    *curve_idx = static_cast<int>(ctx.node_subtypes.outfalls.param[static_cast<std::size_t>(r)]);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_outfall_timeseries(SWMM_Engine engine, int idx, int* ts_idx) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (!ts_idx)
        return SWMM_ERR_BADPARAM;
    const int r = ctx.node_subtypes.outfall_row(idx);
    const auto otype = (r >= 0) ? ctx.node_subtypes.outfalls.bc_type[static_cast<std::size_t>(r)]
                                : openswmm::OutfallType::FREE;
    if (otype != openswmm::OutfallType::TIMESERIES)
        return SWMM_ERR_BADPARAM;
    *ts_idx = static_cast<int>(ctx.node_subtypes.outfalls.param[static_cast<std::size_t>(r)]);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_outfall_flap_gate(SWMM_Engine engine, int idx, int has_gate) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int r = ctx.node_subtypes.outfall_row(idx);
    if (r >= 0)
        ctx.node_subtypes.outfalls.has_flap_gate[static_cast<std::size_t>(r)] = (has_gate != 0);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_outfall_flap_gate(SWMM_Engine engine, int idx, int* has_gate) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int r = ctx.node_subtypes.outfall_row(idx);
    const int hf =
        (r >= 0) ? ctx.node_subtypes.outfalls.has_flap_gate[static_cast<std::size_t>(r)] : 0;
    if (has_gate)
        *has_gate = hf ? 1 : 0;
    return SWMM_OK;
}

// ============================================================================
// Divider Node API
// ============================================================================

SWMM_ENGINE_API int swmm_node_set_divider_type(SWMM_Engine engine, int idx, int type) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (type < 0 || type > static_cast<int>(openswmm::DividerType::WEIR))
        return SWMM_ERR_BADPARAM;
    const int r = ctx.node_subtypes.divider_row(idx);
    if (r >= 0)
        ctx.node_subtypes.dividers.method[static_cast<std::size_t>(r)] =
            static_cast<openswmm::DividerType>(type);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_divider_type(SWMM_Engine engine, int idx, int* type) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int r = ctx.node_subtypes.divider_row(idx);
    if (type)
        *type =
            (r >= 0)
                ? static_cast<int>(ctx.node_subtypes.dividers.method[static_cast<std::size_t>(r)])
                : static_cast<int>(openswmm::DividerType::CUTOFF);
    return SWMM_OK;
}

// ============================================================================
// Node Geometry/State Getters
// ============================================================================

SWMM_ENGINE_API int swmm_node_get_divider_params(SWMM_Engine engine, int idx,
                                                 SWMM_DividerParams* out) {
    CHECK_HANDLE(engine);
    if (!out)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int row = ctx.node_subtypes.divider_row(idx);
    if (row < 0)
        return SWMM_ERR_BADPARAM;
    const auto r = static_cast<std::size_t>(row);
    const auto& d = ctx.node_subtypes.dividers;
    *out = {static_cast<int>(d.method[r]),
            d.link[r],
            d.curve[r],
            to_display(ctx, openswmm::ucf::FLOW, d.cutoff[r]),
            d.max_depth[r],
            d.cd[r]};
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_divider_params(SWMM_Engine engine, int idx,
                                                 const SWMM_DividerParams* value) {
    CHECK_HANDLE(engine);
    if (!value)
        return SWMM_ERR_BADPARAM;
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int row = ctx.node_subtypes.divider_row(idx);
    if (row < 0 || value->method < 0 || value->method > 3 || !std::isfinite(value->cutoff_flow) ||
        value->cutoff_flow < 0 || !std::isfinite(value->weir_height) || value->weir_height < 0 ||
        !std::isfinite(value->weir_coefficient) || value->weir_coefficient < 0 ||
        value->diversion_link < -1 || value->diversion_link >= ctx.n_links() ||
        (value->diversion_link >= 0 &&
         ctx.links.node1[static_cast<std::size_t>(value->diversion_link)] != idx) ||
        value->curve < -1 || value->curve >= ctx.n_tables() ||
        (value->curve >= 0 &&
         ctx.tables[value->curve].type != openswmm::TableType::CURVE_DIVERSION) ||
        (value->method == 2 && value->curve < 0) ||
        (value->method == 3 && (value->weir_height <= 0 || value->weir_coefficient <= 0)))
        return SWMM_ERR_BADPARAM;
    const auto r = static_cast<std::size_t>(row);
    auto& d = ctx.node_subtypes.dividers;
    d.method[r] = static_cast<openswmm::DividerType>(value->method);
    d.link[r] = value->diversion_link;
    d.curve[r] = value->curve;
    d.link_name[r] =
        value->diversion_link >= 0 ? ctx.link_names.name_of(value->diversion_link) : "";
    d.curve_name[r] = value->curve >= 0 ? ctx.tables[value->curve].id : "";
    d.cutoff[r] = to_internal(ctx, openswmm::ucf::FLOW, value->cutoff_flow);
    d.max_depth[r] = value->weir_height;
    d.cd[r] = value->weir_coefficient;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_surcharge_depth(SWMM_Engine engine, int idx, double* depth) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (depth)
        *depth = to_display(ctx, openswmm::ucf::LENGTH,
                            ctx.nodes.sur_depth[static_cast<std::size_t>(idx)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_ponded_area(SWMM_Engine engine, int idx, double* area) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    // units: ponded area = LENGTH^2 (ft2/m2)
    if (area) {
        const double f = openswmm::ucf::UCF(openswmm::ucf::LENGTH, ctx.options);
        const double f2 = f * f;
        const double a = ctx.nodes.ponded_area[static_cast<std::size_t>(idx)];
        *area = f2 == 1.0 ? a : snap_display(a * f2);
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_initial_depth(SWMM_Engine engine, int idx, double* depth) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (depth)
        *depth = to_display(ctx, openswmm::ucf::LENGTH,
                            ctx.nodes.init_depth[static_cast<std::size_t>(idx)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_crown_elev(SWMM_Engine engine, int idx, double* elev) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (elev)
        *elev = to_display(ctx, openswmm::ucf::LENGTH,
                           ctx.nodes.crown_elev[static_cast<std::size_t>(idx)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_full_volume(SWMM_Engine engine, int idx, double* vol) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (vol)
        *vol = to_display(ctx, openswmm::ucf::VOLUME,
                          ctx.nodes.full_volume[static_cast<std::size_t>(idx)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_losses(SWMM_Engine engine, int idx, double* losses) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (losses)
        *losses = to_display(ctx, openswmm::ucf::FLOW,
                             ctx.nodes.losses[static_cast<std::size_t>(idx)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_outflow(SWMM_Engine engine, int idx, double* outflow) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (outflow)
        *outflow = to_display(ctx, openswmm::ucf::FLOW,
                              ctx.nodes.outflow[static_cast<std::size_t>(idx)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_degree(SWMM_Engine engine, int idx, int* degree) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (degree)
        *degree = ctx.nodes.degree[static_cast<std::size_t>(idx)];
    return SWMM_OK;
}

// ============================================================================
// Node Statistics
// ============================================================================

SWMM_ENGINE_API int swmm_node_get_stat_max_depth(SWMM_Engine engine, int idx, double* val) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (val)
        *val = to_display(ctx, openswmm::ucf::LENGTH,
                          ctx.nodes.stat_max_depth[static_cast<std::size_t>(idx)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_stat_max_overflow(SWMM_Engine engine, int idx, double* val) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (val)
        *val = to_display(ctx, openswmm::ucf::FLOW,
                          ctx.nodes.stat_max_overflow[static_cast<std::size_t>(idx)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_stat_vol_flooded(SWMM_Engine engine, int idx, double* val) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (val)
        *val = to_display(ctx, openswmm::ucf::VOLUME,
                          ctx.nodes.stat_vol_flooded[static_cast<std::size_t>(idx)]); // units
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_stat_time_flooded(SWMM_Engine engine, int idx, double* val) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (val)
        *val = ctx.nodes.stat_time_flooded[static_cast<std::size_t>(idx)];
    return SWMM_OK;
}

// ============================================================================
// Outfall route-to
// ============================================================================

SWMM_ENGINE_API int swmm_node_set_outfall_route_to(SWMM_Engine engine, int idx, int subcatch_idx) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int r = ctx.node_subtypes.outfall_row(idx);
    if (r >= 0)
        ctx.node_subtypes.outfalls.route_to[static_cast<std::size_t>(r)] = subcatch_idx;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_outfall_route_to(SWMM_Engine engine, int idx, int* subcatch_idx) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const int r = ctx.node_subtypes.outfall_row(idx);
    if (subcatch_idx)
        *subcatch_idx =
            (r >= 0) ? ctx.node_subtypes.outfalls.route_to[static_cast<std::size_t>(r)] : -1;
    return SWMM_OK;
}

// ============================================================================
// Depth from volume
// ============================================================================

SWMM_ENGINE_API int swmm_node_get_depth_from_volume(SWMM_Engine engine, int idx, double volume,
                                                    double* depth) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    if (depth) {
        // units: input volume is display VOLUME, output is display LENGTH.
        // getDepth needs the real unit system: FUNCTIONAL storage coefficients
        // are stored in USER units and converted per call (legacy node.c
        // regime), as are TABULAR curve lookups.
        double vol_internal = to_internal(ctx, openswmm::ucf::VOLUME, volume);
        const int us = openswmm::ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
        double depth_internal = openswmm::node::getDepth(ctx.nodes, idx, vol_internal, &ctx.tables,
                                                         us, &ctx.node_subtypes);
        *depth = to_display(ctx, openswmm::ucf::LENGTH, depth_internal);
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_rename(SWMM_Engine engine, int idx, const char* newId) {
    CHECK_HANDLE(engine);
    if (!newId || newId[0] == '\0')
        return SWMM_ERR_BADPARAM;
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const std::string previous = ctx.node_names.name_of(idx);
    std::vector<std::string*> node_beds;
    if (ctx.twod_io.aquifer_nodes)
        for (auto& name : *ctx.twod_io.aquifer_nodes)
            if (ctx.node_names.find(name) == idx)
                node_beds.push_back(&name);
    std::vector<int> drains;
    const int same_named_catchment = ctx.subcatch_names.find(newId);
    for (int row = 0; row < ctx.lid_usage.count(); ++row) {
        const auto& target = ctx.lid_usage.drain_to[row];
        const int node = ctx.node_names.find(target);
        // Node-first drain lookup must not capture an existing catchment route.
        if (node < 0 && same_named_catchment >= 0 &&
            ctx.subcatch_names.find(target) == same_named_catchment)
            return SWMM_ERR_BADPARAM;
        if (node == idx)
            drains.push_back(row);
    }
    if (!ctx.node_names.rename(idx, newId))
        return SWMM_ERR_BADPARAM;
    for (auto* name : node_beds)
        *name = ctx.node_names.name_of(idx);
    for (int row : drains)
        ctx.lid_usage.drain_to[row] = ctx.node_names.name_of(idx);
    openswmm::moveNamedOverrides(ctx, "NODE", idx, previous, ctx.node_names.name_of(idx));
    openswmm::refreshNamedHeatOverrides(ctx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_get_tag(SWMM_Engine engine, int idx, char* buf, int buflen) {
    CHECK_HANDLE(engine);
    if (!buf || buflen <= 0)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const auto u = static_cast<std::size_t>(idx);
    const std::string& s = (u < ctx.nodes.tags.size()) ? ctx.nodes.tags[u] : std::string{};
    const int copy_len = std::min(static_cast<int>(s.size()), buflen - 1);
    if (copy_len > 0)
        std::memcpy(buf, s.c_str(), static_cast<std::size_t>(copy_len));
    buf[copy_len] = '\0';
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_node_set_tag(SWMM_Engine engine, int idx, const char* tag) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_nodes());
    const auto u = static_cast<std::size_t>(idx);
    if (u >= ctx.nodes.tags.size())
        ctx.nodes.tags.resize(u + 1);
    ctx.nodes.tags[u] = (tag != nullptr) ? std::string(tag) : std::string{};
    return SWMM_OK;
}

} /* extern "C" */

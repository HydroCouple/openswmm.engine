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
 * @file      openswmm_links_impl.cpp
 * @brief     C API implementation — link identity, creation, properties, state, bulk.
 *
 * @see include/openswmm/engine/openswmm_links.h
 * @ingroup engine_api
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "openswmm_api_common.hpp"
#include "NamedObjectOverrides.hpp"
#include "../../../include/openswmm/engine/openswmm_links.h"
#include "../input/PostParseResolver.hpp"
#include "../hydraulics/Link.hpp"
#include "../hydraulics/Transect.hpp"
#include "TypeHelpers.hpp"
#include "StringCase.hpp"
#include "../hydraulics/XSectBoundary.hpp"
#include "../hydraulics/ChebSection.hpp"
#include "../hydraulics/Routing.hpp"
#include "Constants.hpp"

#include <algorithm>
#include <vector>
#include <cmath>
#include <cstring>
#include <string>

// ============================================================================
// ABI ⇄ storage shape-code parity (compile-time)
// ============================================================================
//
// swmm_link_set_xsect/get_xsect pass the shape code straight through with a
// static_cast between `int` and openswmm::XsectShape — there is no translation
// step and there must not be one, because SWMM_XSectShape IS the storage
// numbering. These assertions are what make that cast sound: renumber either
// side and the build breaks here instead of silently storing the wrong shape.
//
// This is not hypothetical. Before 6.0 the two disagreed for every code from 8
// up (SWMM_XSECT_IRREGULAR=19 landed on VERT_ELLIPSE), and with nothing pinning
// them the defect reached the GUI's shape picker and the Python enum. Keep the
// list exhaustive — a shape added to XsectShape but not asserted here is
// exactly the hole that let it happen.
//
// NOTE: the legacy/batch openswmm::XSectShape (XSectBatch.hpp) is a THIRD,
// unrelated numbering used by the geometry kernels; cross it only through
// link::translateShape().
namespace {
/**
 * @brief Require a public section-shape ordinal to equal its internal storage enum at compile time.
 *
 * This macro declares a static assertion, not a callable. Compilation fails on numbering drift; no
 * runtime work, evaluation side effects or unit conversion.
 *
 * @param[in] abi Public SWMM_XSECT_* enum constant used in static_assert.
 * @param[in] stored Unqualified XsectShape enumerator token expanded into the internal enum.
 */
#define OPENSWMM_ASSERT_SHAPE(abi, stored)                                                         \
    static_assert(static_cast<int>(abi) == static_cast<int>(openswmm::XsectShape::stored),         \
                  #abi " must equal openswmm::XsectShape::" #stored                                \
                       " — the C ABI and the engine's storage codes are the "                      \
                       "same numbering (see openswmm_links.h)")

OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_CIRCULAR, CIRCULAR);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_FILLED_CIRCULAR, FILLED_CIRCULAR);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_RECT_CLOSED, RECT_CLOSED);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_RECT_OPEN, RECT_OPEN);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_TRAPEZOIDAL, TRAPEZOIDAL);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_TRIANGULAR, TRIANGULAR);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_PARABOLIC, PARABOLIC);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_POWER, POWER);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_MOD_BASKET, MODBASKETHANDLE);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_EGGSHAPED, EGGSHAPED);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_HORSESHOE, HORSESHOE);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_GOTHIC, GOTHIC);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_CATENARY, CATENARY);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_SEMIELLIPTICAL, SEMIELLIPTICAL);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_BASKETHANDLE, BASKETHANDLE);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_SEMICIRCULAR, SEMICIRCULAR);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_RECT_TRIANG, RECT_TRIANG);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_RECT_ROUND, RECT_ROUND);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_HORIZ_ELLIPSE, HORIZ_ELLIPSE);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_VERT_ELLIPSE, VERT_ELLIPSE);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_ARCH, ARCH);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_IRREGULAR, IRREGULAR);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_CUSTOM, CUSTOM);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_FORCE_MAIN, FORCE_MAIN);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_STREET, STREET_XSECT);
OPENSWMM_ASSERT_SHAPE(SWMM_XSECT_DUMMY, DUMMY);

#undef OPENSWMM_ASSERT_SHAPE
} // namespace

extern "C" {

// ============================================================================
// Identity
// ============================================================================

SWMM_ENGINE_API int swmm_link_count(SWMM_Engine engine) {
    if (!engine)
        return -1;
    return to_engine(engine)->context().n_links();
}

SWMM_ENGINE_API int swmm_link_index(SWMM_Engine engine, const char* id) {
    if (!engine || !id)
        return -1;
    return to_engine(engine)->context().link_names.find(id);
}

SWMM_ENGINE_API const char* swmm_link_id(SWMM_Engine engine, int idx) {
    if (!engine)
        return nullptr;
    const auto& ctx = to_engine(engine)->context();
    if (idx < 0 || idx >= ctx.n_links())
        return nullptr;
    return ctx.link_names.name_of(idx).c_str();
}

// ============================================================================
// Creation (BUILDING or OPENED — "editable" states)
// ============================================================================

SWMM_ENGINE_API int swmm_link_add(SWMM_Engine engine, const char* id, int type) {
    CHECK_HANDLE(engine);
    if (!id)
        return SWMM_ERR_BADPARAM;

    openswmm::LinkType internal_type = openswmm::LinkType::CONDUIT;
    if (!openswmm::c_to_internal_link_type(type, internal_type))
        return SWMM_ERR_BADPARAM;

    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);

    if (ctx.link_names.find(id) >= 0)
        return SWMM_ERR_BADPARAM;

    int idx = ctx.link_names.add(id);
    int n = ctx.link_names.size();
    ctx.links.grow_to(n);
    const auto un = static_cast<std::size_t>(n);
    if (ctx.spatial.link_x.size() < un)
        ctx.spatial.link_x.resize(un, 0.0);
    if (ctx.spatial.link_y.size() < un)
        ctx.spatial.link_y.resize(un, 0.0);
    if (ctx.spatial.link_vertices_x.size() < un)
        ctx.spatial.link_vertices_x.resize(un);
    if (ctx.spatial.link_vertices_y.size() < un)
        ctx.spatial.link_vertices_y.resize(un);
    // Set type and create the subtype side-table row (single source of truth).
    // Mirrors swmm_node_add; keeps the wide type slot in sync via set_link_type.
    ctx.link_subtypes.set_link_type(ctx.links, idx, internal_type);

    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_pop_last(SWMM_Engine engine, const char* id) {
    CHECK_HANDLE(engine);
    if (!id)
        return SWMM_ERR_BADPARAM;

    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);

    const int n = ctx.link_names.size();
    if (n <= 0)
        return SWMM_ERR_BADINDEX;

    const int tail = n - 1;
    if (ctx.link_names.name_of(tail) != id)
        return SWMM_ERR_BADINDEX;

    auto& anchors = ctx.lid_node_outlets;
    anchors.erase(std::remove_if(anchors.begin(), anchors.end(),
                                 [tail](const auto& a) { return a.link == tail; }),
                  anchors.end());
    ctx.link_names.pop_back();
    ctx.links.erase_at(tail);
    ctx.link_subtypes.erase_link(tail, ctx.links.count());
    // Shrink spatial arrays to match reduced link count
    if (!ctx.spatial.link_x.empty())
        ctx.spatial.link_x.pop_back();
    if (!ctx.spatial.link_y.empty())
        ctx.spatial.link_y.pop_back();
    if (!ctx.spatial.link_vertices_x.empty())
        ctx.spatial.link_vertices_x.pop_back();
    if (!ctx.spatial.link_vertices_y.empty())
        ctx.spatial.link_vertices_y.pop_back();
    return SWMM_OK;
}

// ============================================================================
// Connectivity
// ============================================================================

SWMM_ENGINE_API int swmm_link_set_nodes(SWMM_Engine engine, int idx, int from_node_idx,
                                        int to_node_idx) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    ctx.links.node1[static_cast<std::size_t>(idx)] = from_node_idx;
    ctx.links.node2[static_cast<std::size_t>(idx)] = to_node_idx;
    ++ctx.link_ends_generation;
    openswmm::input::refresh_conduit_slope(ctx, idx); // the drop is between the new ends (#354)
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_links_restore_authored_orientation(SWMM_Engine engine, int* count) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    const int n = openswmm::input::restore_authored_orientation(ctx);
    if (count)
        *count = n;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_from_node(SWMM_Engine engine, int idx, int* node_idx) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    if (node_idx)
        *node_idx = ctx.links.node1[static_cast<std::size_t>(idx)];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_to_node(SWMM_Engine engine, int idx, int* node_idx) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    if (node_idx)
        *node_idx = ctx.links.node2[static_cast<std::size_t>(idx)];
    return SWMM_OK;
}

// ============================================================================
// Geometry setters
// ============================================================================

SWMM_ENGINE_API int swmm_link_set_length(SWMM_Engine engine, int idx, double length) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // Only a conduit has a length: any other link refuses it rather than drop the value.
    const int cr = ctx.link_subtypes.conduit_row(idx);
    if (cr < 0)
        return SWMM_ERR_BADPARAM;
    // units: display LENGTH -> internal ft
    ctx.link_subtypes.conduits.length[static_cast<std::size_t>(cr)] =
        to_internal(ctx, openswmm::ucf::LENGTH, length);
    openswmm::input::refresh_conduit_slope(ctx, idx); // the slope is over the length (#354)
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_set_roughness(SWMM_Engine engine, int idx, double n) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // Only a conduit has a roughness: any other link refuses it rather than drop the value.
    const int cr = ctx.link_subtypes.conduit_row(idx);
    if (cr < 0)
        return SWMM_ERR_BADPARAM;
    ctx.link_subtypes.conduits.roughness[static_cast<std::size_t>(cr)] = n;
    // Refresh the conduit's derived dynamic-wave coefficients so the edited
    // roughness actually changes the simulation (slope and section geometry
    // are unaffected by a roughness edit, so this recompute is exact).
    openswmm::input::recompute_conduit_flow_properties(ctx, idx);
    return SWMM_OK;
}

// Link offsets cross the C API as AUTHORED values (what the .inp carries). A
// resolved FILLED_CIRCULAR conduit stores them raised by the sediment depth
// (link::filledCircularOffsetBump); the accessors add / remove that amount so a
// get→set round trip and a saved file both keep the authored value.
/**
 * @brief Read the resolved filled-circular sediment adjustment for authored link offsets.
 *
 * Accessors remove/add this term to preserve authored offset round trips; does not mutate offsets
 * or recompute geometry.
 *
 * @param[in] ctx Borrowed model link arrays and lifecycle state.
 * @param[in] idx Existing link index, validated by the caller.
 * @return Internal-feet bump supplied by filledCircularOffsetBump, using unresolved policy while
 *     BUILDING.
 */
static double offsetBump(const openswmm::SimulationContext& ctx, int idx) {
    return openswmm::link::filledCircularOffsetBump(ctx.links, static_cast<std::size_t>(idx),
                                                    ctx.state != openswmm::EngineState::BUILDING);
}

SWMM_ENGINE_API int swmm_link_set_offset_up(SWMM_Engine engine, int idx, double offset) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const double internal = to_internal(ctx, openswmm::ucf::LENGTH, offset);
    const int weir = ctx.link_subtypes.weir_row(idx), outlet = ctx.link_subtypes.outlet_row(idx);
    if (weir >= 0 || outlet >= 0) {
        if (weir >= 0)
            ctx.link_subtypes.weirs.crest_height[weir] = internal;
        if (outlet >= 0)
            ctx.link_subtypes.outlets.crest_height[outlet] = internal;
        ctx.links.offset1[idx] = ctx.links.offset2[idx] = internal;
    } else
        ctx.links.offset1[idx] = internal + offsetBump(ctx, idx);
    openswmm::input::refresh_conduit_slope(ctx, idx); // an offset moves the drop (#354)
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_set_offset_dn(SWMM_Engine engine, int idx, double offset) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // Regulators have one authored crest, not independently authored end offsets.
    if (ctx.link_subtypes.weir_row(idx) >= 0 || ctx.link_subtypes.outlet_row(idx) >= 0)
        return SWMM_ERR_BADPARAM;
    ctx.links.offset2[idx] = to_internal(ctx, openswmm::ucf::LENGTH, offset) + offsetBump(ctx, idx);
    openswmm::input::refresh_conduit_slope(ctx, idx); // an offset moves the drop (#354)
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_set_initial_flow(SWMM_Engine engine, int idx, double flow) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    // The authored initial condition (q0): initialize() sets the starting flow, depth and volume
    // from it and the .inp writer saves it. Writing the current flow instead was lost at
    // initialize(); after initialize() the start state already exists, so the setter refuses.
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // units: display FLOW -> internal cfs
    ctx.links.q0[static_cast<std::size_t>(idx)] = to_internal(ctx, openswmm::ucf::FLOW, flow);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_set_max_flow(SWMM_Engine engine, int idx, double flow) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // units: display FLOW -> internal cfs
    ctx.links.q_limit[static_cast<std::size_t>(idx)] = to_internal(ctx, openswmm::ucf::FLOW, flow);
    return SWMM_OK;
}

// Engine gap BN-LINK-01a (added 2026-05-25) — symmetric getter for
// swmm_link_set_initial_flow. Reads the same SoA slot the setter writes.
// Read-only: usable in any post-construction state (no CHECK_GEOMETRY).
SWMM_ENGINE_API int swmm_link_get_initial_flow(SWMM_Engine engine, int idx, double* flow) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // units: internal cfs -> display FLOW
    if (flow)
        *flow = to_display(ctx, openswmm::ucf::FLOW, ctx.links.q0[static_cast<std::size_t>(idx)]);
    return SWMM_OK;
}

// Engine gap BN-LINK-01b (added 2026-05-25) — symmetric getter for
// swmm_link_set_max_flow. Reads the `q_limit` SoA slot. 0.0 means no
// limit (mirrors the setter's contract documented in openswmm_links.h:223).
SWMM_ENGINE_API int swmm_link_get_max_flow(SWMM_Engine engine, int idx, double* flow) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // units: internal cfs -> display FLOW
    if (flow)
        *flow =
            to_display(ctx, openswmm::ucf::FLOW, ctx.links.q_limit[static_cast<std::size_t>(idx)]);
    return SWMM_OK;
}

// Engine gap BN-LINK-02 (added 2026-05-25) — orifice TYPE (SIDE / BOTTOM)
// accessors. Stored in `links.param1` per the legacy convention documented
// in LinkData.hpp:379 and LinksHandler.cpp:138 — 0.0 = BOTTOM, 1.0 = SIDE.
// The integer ABI here uses 0 = SIDE, 1 = BOTTOM to match the legacy
// SWMM-GUI combo order (SWMM-GUI/Epaswmm5/objprops.txt:862 lists
// 'SIDE' first, 'BOTTOM' second). The engine-internal float storage
// stays as-is; the int↔float mapping lives in this accessor pair so
// callers always see the legacy enum ordering.
//
// Returns SWMM_ERR_BADPARAM if the link type isn't ORIFICE; tests pin the
// contract so callers don't silently mutate a conduit's `param1` slot
// (which means something else for conduits).
SWMM_ENGINE_API int swmm_link_set_orifice_type(SWMM_Engine engine, int idx, int type) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const auto uidx = static_cast<std::size_t>(idx);
    if (ctx.links.type[uidx] != openswmm::LinkType::ORIFICE)
        return SWMM_ERR_BADPARAM;
    if (type != 0 && type != 1)
        return SWMM_ERR_BADPARAM;
    // GUI 0=SIDE → engine 1.0=SIDE ; GUI 1=BOTTOM → engine 0.0=BOTTOM.
    {
        const int orr = ctx.link_subtypes.orifice_row(idx);
        if (orr >= 0)
            ctx.link_subtypes.orifices.orifice_type[static_cast<std::size_t>(orr)] =
                (type == 0) ? 1.0 : 0.0;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_orifice_type(SWMM_Engine engine, int idx, int* type) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const auto uidx = static_cast<std::size_t>(idx);
    if (ctx.links.type[uidx] != openswmm::LinkType::ORIFICE)
        return SWMM_ERR_BADPARAM;
    if (type) {
        // Engine 1.0=SIDE → GUI 0=SIDE; Engine 0.0=BOTTOM → GUI 1=BOTTOM.
        const int orr = ctx.link_subtypes.orifice_row(idx);
        const double p1 =
            (orr >= 0) ? ctx.link_subtypes.orifices.orifice_type[static_cast<std::size_t>(orr)]
                       : 0.0;
        *type = (p1 >= 0.5) ? 0 : 1;
    }
    return SWMM_OK;
}

// Engine gap BN-LINK-03 (added 2026-05-25) — weir TYPE accessors. Five
// values matching the legacy WeirType enum order in
// `legacy/engine/enums.h:925`: TRANSVERSE=0, SIDEFLOW=1, VNOTCH=2,
// TRAPEZOIDAL=3, ROADWAY=4. Stored in `links.param1` per the legacy
// convention (LinksHandler.cpp:171-178). ROADWAY is accepted by the
// accessor even though the .inp parser doesn't yet recognise the
// "ROADWAY" keyword — the engine simulation code (legacy/engine/link.c)
// has the case branch, so an interactively-set ROADWAY weir does work.
// Filing the .inp parser-side ROADWAY tokenisation as a separate gap.
SWMM_ENGINE_API int swmm_link_set_weir_type(SWMM_Engine engine, int idx, int type) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const auto uidx = static_cast<std::size_t>(idx);
    if (ctx.links.type[uidx] != openswmm::LinkType::WEIR)
        return SWMM_ERR_BADPARAM;
    if (type < 0 || type > 4)
        return SWMM_ERR_BADPARAM;
    {
        const int wr = ctx.link_subtypes.weir_row(idx);
        if (wr >= 0)
            ctx.link_subtypes.weirs.weir_type[static_cast<std::size_t>(wr)] =
                static_cast<double>(type);
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_weir_type(SWMM_Engine engine, int idx, int* type) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const auto uidx = static_cast<std::size_t>(idx);
    if (ctx.links.type[uidx] != openswmm::LinkType::WEIR)
        return SWMM_ERR_BADPARAM;
    if (type) {
        // Round to nearest int — weir_type is a double slot but only
        // discrete integer-valued weir-type codes are stored.
        const int wr = ctx.link_subtypes.weir_row(idx);
        const double p1 =
            (wr >= 0) ? ctx.link_subtypes.weirs.weir_type[static_cast<std::size_t>(wr)] : 0.0;
        const int raw = static_cast<int>(p1 + 0.5);
        *type = (raw < 0 || raw > 4) ? 0 : raw;
    }
    return SWMM_OK;
}

// Engine gap BN-LINK-04 (added 2026-05-25) — outlet RATING CURVE TYPE
// accessors. Four values: 0=FUNCTIONAL_HEAD, 1=FUNCTIONAL_DEPTH,
// 2=TABULAR_HEAD, 3=TABULAR_DEPTH. Encoding matches the existing
// LinksHandler.cpp:214-221 convention; stored in `links.param1` per the
// established legacy pattern.
//
// Functional coefficient (`links.cd`) and tabular curve index
// (`links.pump_curve`) reuse the existing scalar accessors
// (`swmm_link_set_discharge_coeff` / `swmm_link_set_pump_curve`); only
// the type code and the functional exponent (`links.param2`) need
// new outlet-typed accessor pairs to be unambiguous about which
// link kind they apply to.
SWMM_ENGINE_API int swmm_link_set_outlet_rating_type(SWMM_Engine engine, int idx, int type) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const auto uidx = static_cast<std::size_t>(idx);
    if (ctx.links.type[uidx] != openswmm::LinkType::OUTLET)
        return SWMM_ERR_BADPARAM;
    if (type < 0 || type > 3)
        return SWMM_ERR_BADPARAM;
    {
        const int olr = ctx.link_subtypes.outlet_row(idx);
        if (olr >= 0)
            ctx.link_subtypes.outlets.outlet_type[static_cast<std::size_t>(olr)] =
                static_cast<double>(type);
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_outlet_rating_type(SWMM_Engine engine, int idx, int* type) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const auto uidx = static_cast<std::size_t>(idx);
    if (ctx.links.type[uidx] != openswmm::LinkType::OUTLET)
        return SWMM_ERR_BADPARAM;
    if (type) {
        const int olr = ctx.link_subtypes.outlet_row(idx);
        const double p1 =
            (olr >= 0) ? ctx.link_subtypes.outlets.outlet_type[static_cast<std::size_t>(olr)] : 0.0;
        const int raw = static_cast<int>(p1 + 0.5);
        *type = (raw < 0 || raw > 3) ? 0 : raw;
    }
    return SWMM_OK;
}

// Outlet functional exponent (`links.param2`). Only valid for outlets;
// for the TABULAR/* rating types the engine ignores the stored value.
SWMM_ENGINE_API int swmm_link_set_outlet_expon(SWMM_Engine engine, int idx, double expon) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const auto uidx = static_cast<std::size_t>(idx);
    if (ctx.links.type[uidx] != openswmm::LinkType::OUTLET)
        return SWMM_ERR_BADPARAM;
    {
        const int olr = ctx.link_subtypes.outlet_row(idx);
        if (olr >= 0)
            ctx.link_subtypes.outlets.expon[static_cast<std::size_t>(olr)] = expon;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_outlet_expon(SWMM_Engine engine, int idx, double* expon) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const auto uidx = static_cast<std::size_t>(idx);
    if (ctx.links.type[uidx] != openswmm::LinkType::OUTLET)
        return SWMM_ERR_BADPARAM;
    if (expon) {
        const int olr = ctx.link_subtypes.outlet_row(idx);
        *expon = (olr >= 0) ? ctx.link_subtypes.outlets.expon[static_cast<std::size_t>(olr)] : 0.0;
    }
    return SWMM_OK;
}

// Engine gap BN-LINK-05 (added 2026-05-25) — pump startup / shutoff
// depth accessors. Engine state already exists at LinkData.hpp:310-313
// (`pump_startup`, `pump_shutoff`); these accessors expose it through
// the public ABI. Non-pump links rejected.
SWMM_ENGINE_API int swmm_link_set_pump_startup_depth(SWMM_Engine engine, int idx, double depth) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const auto uidx = static_cast<std::size_t>(idx);
    if (ctx.links.type[uidx] != openswmm::LinkType::PUMP)
        return SWMM_ERR_BADPARAM;
    // units: display LENGTH -> internal ft
    {
        const double d = to_internal(ctx, openswmm::ucf::LENGTH, depth);
        const int pr = ctx.link_subtypes.pump_row(idx);
        if (pr >= 0)
            ctx.link_subtypes.pumps.startup[static_cast<std::size_t>(pr)] = d;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_pump_startup_depth(SWMM_Engine engine, int idx, double* depth) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const auto uidx = static_cast<std::size_t>(idx);
    if (ctx.links.type[uidx] != openswmm::LinkType::PUMP)
        return SWMM_ERR_BADPARAM;
    // units: internal ft -> display LENGTH
    const int pr = ctx.link_subtypes.pump_row(idx);
    if (depth)
        *depth = to_display(
            ctx, openswmm::ucf::LENGTH,
            (pr >= 0) ? ctx.link_subtypes.pumps.startup[static_cast<std::size_t>(pr)] : 0.0);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_set_pump_shutoff_depth(SWMM_Engine engine, int idx, double depth) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const auto uidx = static_cast<std::size_t>(idx);
    if (ctx.links.type[uidx] != openswmm::LinkType::PUMP)
        return SWMM_ERR_BADPARAM;
    // units: display LENGTH -> internal ft
    {
        const double d = to_internal(ctx, openswmm::ucf::LENGTH, depth);
        const int pr = ctx.link_subtypes.pump_row(idx);
        if (pr >= 0)
            ctx.link_subtypes.pumps.shutoff[static_cast<std::size_t>(pr)] = d;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_pump_shutoff_depth(SWMM_Engine engine, int idx, double* depth) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const auto uidx = static_cast<std::size_t>(idx);
    if (ctx.links.type[uidx] != openswmm::LinkType::PUMP)
        return SWMM_ERR_BADPARAM;
    // units: internal ft -> display LENGTH
    const int pr = ctx.link_subtypes.pump_row(idx);
    if (depth)
        *depth = to_display(
            ctx, openswmm::ucf::LENGTH,
            (pr >= 0) ? ctx.link_subtypes.pumps.shutoff[static_cast<std::size_t>(pr)] : 0.0);
    return SWMM_OK;
}

// Engine gap BN-LINK-06 (added 2026-05-25) — orifice open/close rate
// accessor pair. Engine state exists at LinkData.hpp:390 (`orate`).
// Stores fraction per second (0 = instantaneous) per the legacy
// convention; legacy SWMM-GUI uses the "Time to Open/Close" label in
// hours, but the engine stores the rate. The GUI's
// `setOrificeOrateHours` helper converts the legacy hours-based value
// to the engine's rate-per-second on write.
SWMM_ENGINE_API int swmm_link_set_orifice_open_close_rate(SWMM_Engine engine, int idx,
                                                          double rate) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const auto uidx = static_cast<std::size_t>(idx);
    if (ctx.links.type[uidx] != openswmm::LinkType::ORIFICE)
        return SWMM_ERR_BADPARAM;
    {
        const int orr = ctx.link_subtypes.orifice_row(idx);
        if (orr >= 0)
            ctx.link_subtypes.orifices.orate[static_cast<std::size_t>(orr)] = rate;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_orifice_open_close_rate(SWMM_Engine engine, int idx,
                                                          double* rate) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const auto uidx = static_cast<std::size_t>(idx);
    if (ctx.links.type[uidx] != openswmm::LinkType::ORIFICE)
        return SWMM_ERR_BADPARAM;
    if (rate) {
        const int orr = ctx.link_subtypes.orifice_row(idx);
        *rate = (orr >= 0) ? ctx.link_subtypes.orifices.orate[static_cast<std::size_t>(orr)] : 0.0;
    }
    return SWMM_OK;
}

// ============================================================================
// Cross-section
// ============================================================================

SWMM_ENGINE_API int swmm_link_set_xsect(SWMM_Engine engine, int idx, int shape, double geom1,
                                        double geom2, double geom3, double geom4) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    auto uidx = static_cast<std::size_t>(idx);

    // The stored offsets of a resolved FILLED_CIRCULAR conduit carry the
    // sediment bump (see swmm_link_set_offset_up). A shape edit changes that
    // amount, not the authored offsets, so every exit below re-bases them.
    const double old_bump = offsetBump(ctx, idx);
    const auto rebump = [&]() {
        const double d = offsetBump(ctx, idx) - old_bump;
        if (d != 0.0) {
            ctx.links.offset1[uidx] += d;
            ctx.links.offset2[uidx] += d;
        }
    };

    auto xs = static_cast<openswmm::XsectShape>(shape);
    // A CUSTOM section is drawn by a SHAPE curve, named by its table index in
    // geom2, at the full depth in geom1: refuse anything else before the link
    // changes.
    if (xs == openswmm::XsectShape::CUSTOM) {
        const int ci = std::isfinite(geom2) ? static_cast<int>(std::llround(geom2)) : -1;
        if (ci < 0 || ci >= ctx.n_tables() ||
            ctx.tables[ci].type != openswmm::TableType::CURVE_SHAPE ||
            ctx.tables[ci].x.size() < 2 || !std::isfinite(geom1) || !(geom1 > 0.0))
            return SWMM_ERR_BADPARAM;
    }
    // On an opened model, the link's section table when the link already draws
    // a section of this shape from source `name` (CUSTOM: at full depth
    // `y_full`, ft): setting it again rebuilds the source's tables in place
    // instead of appending another (#319). Read before the branches below
    // overwrite the link's reference.
    const openswmm::XsectShape old_shape = ctx.links.xsect_shape[uidx];
    const auto own_table = [&](const std::string& name, double y_full) -> int {
        const int ti = ctx.links.xsect_curve[uidx];
        if (ctx.state != openswmm::EngineState::OPENED || old_shape != xs ||
            !openswmm::ieq(ctx.links.pump_curve_name[uidx], name) || ti < 0 ||
            static_cast<std::size_t>(ti) >= ctx.transect_tables.size())
            return -1;
        if (xs == openswmm::XsectShape::CUSTOM &&
            (ctx.links.xsect_y_full[uidx] != y_full ||
             ctx.transect_tables[static_cast<std::size_t>(ti)].y_full != y_full))
            return -1;
        return ti;
    };
    ctx.links.xsect_shape[uidx] = xs;

    // A shape edit replaces the link's compiled section (a POLYGON's, or the
    // circle EXACT compiled for it): the link leaves its slot, which is freed
    // when no other link shares it. The POLYGON arm below compiles into a slot
    // again; every other shape evaluates through its LEGACY tables from here.
    {
        const int old_cheb = ctx.links.xsect_cheb_idx[uidx];
        ctx.links.xsect_cheb_idx[uidx] = -1;
        openswmm::input::release_cheb_slot(ctx, old_cheb);
    }

    // Retain the raw [XSECTIONS] Geom1–Geom4 (display units) for lossless
    // serialization — the derived fields set below (y_full/w_max/a_full/...)
    // cannot reproduce the input bottom width and side slopes for trapezoids
    // and similar multi-parameter shapes.  See LinkData::xsect_geom1.
    ctx.links.xsect_geom1[uidx] = geom1;
    ctx.links.xsect_geom2[uidx] = geom2;
    ctx.links.xsect_geom3[uidx] = geom3;
    ctx.links.xsect_geom4[uidx] = geom4;

    // STREET cross-sections reference a named [STREETS] entry by index in
    // geom1 (mirroring IRREGULAR/transects). geom1 is an index, not a length,
    // so resolve it here — before the length-unit conversions below. Record
    // the street name for round-trip [XSECTIONS] export and build + attach the
    // street transect table exactly like PostParseResolver::resolve so the
    // link's geometry is valid for same-session hydraulics.
    if (xs == openswmm::XsectShape::STREET_XSECT) {
        const int si = static_cast<int>(std::llround(geom1));
        if (si < 0 || si >= ctx.streets.count())
            return SWMM_ERR_BADPARAM;
        const auto su = static_cast<std::size_t>(si);
        const bool again = own_table(ctx.streets.names[su], 0.0) >= 0;
        ctx.links.pump_curve_name[uidx] = ctx.streets.names[su];
        if (again) { // rebuild its table, and every other drawn from this street
            openswmm::input::rebuild_street_sections(ctx, si);
            openswmm::input::refresh_tabulated_link(ctx, idx);
            rebump();
            return SWMM_OK;
        }

        openswmm::transect::TransectData td;
        td.name = ctx.streets.names[su];
        openswmm::input::build_street_table(ctx, si, td);

        const int idx_tbl = static_cast<int>(ctx.transect_tables.size());
        ctx.transect_tables.push_back(std::move(td));
        const auto& built = ctx.transect_tables[static_cast<std::size_t>(idx_tbl)];
        ctx.links.xsect_curve[uidx] = idx_tbl;
        ctx.links.xsect_y_full[uidx] = built.y_full;
        ctx.links.xsect_a_full[uidx] = built.a_full;
        ctx.links.xsect_r_full[uidx] = built.r_full;
        ctx.links.xsect_w_max[uidx] = built.w_max;
        // An opened model was resolved already: give the link every full value and
        // its flow scalars, as the open does (finalize's resolver does it while BUILDING).
        if (ctx.state == openswmm::EngineState::OPENED)
            openswmm::input::refresh_tabulated_link(ctx, idx);
        rebump();
        return SWMM_OK;
    }

    // IRREGULAR cross-sections reference a [TRANSECTS] entry by index in
    // geom1, mirroring STREET. geom1 is an index, not a length; without this
    // branch it fell into the default arm below, which stored the index as
    // y_full (feet) and left the transect reference dangling — the GUI's
    // transect picker corrupted the link it assigned to.
    if (xs == openswmm::XsectShape::IRREGULAR) {
        const int si = static_cast<int>(std::llround(geom1));
        if (si < 0 || si >= ctx.transects.count())
            return SWMM_ERR_BADPARAM;
        const auto su = static_cast<std::size_t>(si);
        const int own = own_table(ctx.transects.names[su], 0.0);
        ctx.links.pump_curve_name[uidx] = ctx.transects.names[su];
        // geom1 for IRREGULAR is the transect reference, whose identity is the
        // NAME in pump_curve_name — never keep the numeric index in retained
        // storage where a fallback path could read it as a dimension. geom2-4
        // stay as plain retained storage (already set above): they are not
        // part of the section's geometry, but the GUI's inline editors expect
        // sibling values to survive a set/get cycle.
        ctx.links.xsect_geom1[uidx] = 0.0;

        // After a deck open PostParseResolver builds ctx.transect_tables
        // store-aligned, so row si usually already has its table — reuse it,
        // matching the resolver's xsect_curve = store index. A transect added
        // through the API after open has no table yet: build one from the
        // store with the shared helper (bit-identical to the resolver) and
        // push it, once: setting the link again reuses it. Push-back only —
        // cached table pointers must stay stable
        // (test_transect_table_stability).
        int ti = own;
        if (ti < 0 && su < ctx.transect_tables.size() &&
            ctx.transect_tables[su].name == ctx.transects.names[su])
            ti = si;
        if (ti < 0) {
            const int t_us = openswmm::ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
            const double t_ucf =
                openswmm::ucf::Ucf[openswmm::ucf::LENGTH][static_cast<std::size_t>(t_us)];
            openswmm::transect::TransectData td;
            if (!openswmm::transect::buildFromStore(ctx.transects, si, t_ucf, td))
                return SWMM_ERR_BADPARAM; // no valid channel Manning's n
            ti = static_cast<int>(ctx.transect_tables.size());
            ctx.transect_tables.push_back(std::move(td));
        }
        const auto& built = ctx.transect_tables[static_cast<std::size_t>(ti)];
        ctx.links.xsect_curve[uidx] = ti;
        ctx.links.xsect_y_full[uidx] = built.y_full;
        ctx.links.xsect_a_full[uidx] = built.a_full;
        ctx.links.xsect_r_full[uidx] = built.r_full;
        ctx.links.xsect_w_max[uidx] = built.w_max;
        // An opened model: rebuild the table from the transect's current data
        // (edits made while no link drew it never reached it) and give the link
        // every full value and its flow scalars, as the open does.
        if (ctx.state == openswmm::EngineState::OPENED) {
            openswmm::input::rebuild_transect_sections(ctx, si);
            openswmm::input::refresh_tabulated_link(ctx, idx);
        }
        rebump();
        return SWMM_OK;
    }

    // POLYGON cross-sections reference a [CURVES] XPOLYGON entry by table
    // index in geom3; geom1 is the scale (project length units, 0 meaning 1)
    // and geom2 the open-channel flag, the columns of the [XSECTIONS] row.
    // Like IRREGULAR, the reference's identity is the NAME in
    // pump_curve_name, so the index never reaches retained storage.
    if (xs == openswmm::XsectShape::POLYGON) {
        const int ci = static_cast<int>(std::llround(geom3));
        if (ci < 0 || ci >= ctx.n_tables() ||
            ctx.tables[ci].type != openswmm::TableType::CURVE_XPOLYGON)
            return SWMM_ERR_BADPARAM;
        ctx.links.pump_curve_name[uidx] = ctx.tables[ci].id;
        ctx.links.xsect_geom3[uidx] = 0.0;
        ctx.links.xsect_geom4[uidx] = 0.0;
        ctx.links.xsect_y_full[uidx] = 0.0;
        ctx.links.xsect_a_full[uidx] = 0.0;
        ctx.links.xsect_r_full[uidx] = 0.0;
        ctx.links.xsect_w_max[uidx] = 0.0;
        // While BUILDING, finalize's resolver compiles every POLYGON; an
        // opened model was resolved already, so compile now with the
        // resolver's own per-link body and refresh the conduit's flow
        // scalars, as the run-time geometry setters do.
        if (ctx.state == openswmm::EngineState::OPENED) {
            if (openswmm::input::resolve_polygon_section(ctx, idx, nullptr) != 0)
                return SWMM_ERR_GEOMETRY;
            openswmm::input::recompute_conduit_flow_properties(ctx, idx);
        }
        rebump();
        return SWMM_OK;
    }

    // CUSTOM cross-sections reference a [CURVES] SHAPE entry by table index in
    // geom2 (checked above); geom1 is the full depth. Like POLYGON, the
    // curve's identity is the NAME in pump_curve_name, so the index never
    // reaches retained storage, and the unused geom3/geom4 are saved as 0.
    if (xs == openswmm::XsectShape::CUSTOM) {
        const int ci = static_cast<int>(std::llround(geom2));
        // The deck open's own conversion (y / Ucf), so the section matches a
        // deck's bit for bit.
        const int us = openswmm::ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
        const double y_full =
            geom1 / openswmm::ucf::Ucf[openswmm::ucf::LENGTH][static_cast<std::size_t>(us)];
        const bool again = own_table(ctx.tables[ci].id, y_full) >= 0;
        ctx.links.pump_curve_name[uidx] = ctx.tables[ci].id;
        ctx.links.xsect_geom2[uidx] = 0.0;
        ctx.links.xsect_geom3[uidx] = 0.0;
        ctx.links.xsect_geom4[uidx] = 0.0;
        ctx.links.xsect_y_full[uidx] = y_full;
        // While BUILDING, finalize's resolver builds every CUSTOM section; an
        // opened model was resolved already, so build it now with the
        // resolver's own tables and refresh the conduit's flow scalars. Set
        // again, the link's table and every other drawn from the curve are
        // rebuilt in place.
        if (again) {
            openswmm::input::rebuild_shape_curve_sections(ctx, ci);
            openswmm::input::refresh_tabulated_link(ctx, idx);
        } else if (ctx.state == openswmm::EngineState::OPENED) {
            openswmm::input::resolve_custom_link(ctx, idx);
        }
        rebump();
        return SWMM_OK;
    }

    // units: convert incoming DISPLAY geom values to INTERNAL (ft) following the
    // same shape-dependent field roles as PostParseResolver::convert_inputs_to_internal.
    //   geom1 (y_full / full depth or diameter): LENGTH for ALL shapes.
    //   geom2 (w_max / width):                   LENGTH except FORCE_MAIN
    //                                            (geom2 is a roughness coeff there — raw).
    //   geom3 (y_bot):                           LENGTH only for RECT_TRIANG,
    //                                            RECT_ROUND, MODBASKETHANDLE; for other
    //                                            shapes it is a side-slope/exponent — raw.
    //   geom4: dimensionless side-slope in every supported shape here — raw.
    geom1 = to_internal(ctx, openswmm::ucf::LENGTH, geom1);
    if (xs != openswmm::XsectShape::FORCE_MAIN)
        geom2 = to_internal(ctx, openswmm::ucf::LENGTH, geom2);
    if (xs == openswmm::XsectShape::RECT_TRIANG || xs == openswmm::XsectShape::RECT_ROUND ||
        xs == openswmm::XsectShape::MODBASKETHANDLE)
        geom3 = to_internal(ctx, openswmm::ucf::LENGTH, geom3);
    // geom4 left raw (dimensionless side-slope for the shapes handled below).

    switch (xs) {
    case openswmm::XsectShape::CIRCULAR: {
        double d = geom1;
        ctx.links.xsect_y_full[uidx] = d;
        // Same expression as xsect::setParams, so the placeholder equals the
        // geometry resolve_cross_references computes at finalize bit for bit.
        ctx.links.xsect_a_full[uidx] = openswmm::constants::PI / 4.0 * d * d;
        ctx.links.xsect_w_max[uidx] = d;
        break;
    }
    case openswmm::XsectShape::RECT_CLOSED:
    case openswmm::XsectShape::RECT_OPEN: {
        double h = geom1, w = geom2;
        ctx.links.xsect_y_full[uidx] = h;
        ctx.links.xsect_a_full[uidx] = h * w;
        ctx.links.xsect_w_max[uidx] = w;
        break;
    }
    case openswmm::XsectShape::TRAPEZOIDAL: {
        double h = geom1, bw = geom2, ss1 = geom3, ss2 = geom4;
        ctx.links.xsect_y_full[uidx] = h;
        double tw = bw + (ss1 + ss2) * h;
        ctx.links.xsect_a_full[uidx] = (bw + tw) * h / 2.0;
        ctx.links.xsect_w_max[uidx] = tw;
        break;
    }
    case openswmm::XsectShape::TRIANGULAR: {
        double h = geom1, tw = geom2;
        ctx.links.xsect_y_full[uidx] = h;
        ctx.links.xsect_a_full[uidx] = tw * h / 2.0;
        ctx.links.xsect_w_max[uidx] = tw;
        break;
    }
    case openswmm::XsectShape::FILLED_CIRCULAR: {
        // Same single source of truth as PostParseResolver's default arm:
        // legacy-faithful xsect::setParams on the RAW Geom1–4 retained
        // above, so the sediment fields (y_bot / a_bot / s_bot / r_bot) and
        // the reduced full-flow values match a deck open exactly — the
        // offset bump re-based below reads y_bot. Invalid geometry
        // (sediment >= diameter) keeps the generic fallback with no bump.
        const int us = openswmm::ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
        const double ucf_len =
            openswmm::ucf::Ucf[openswmm::ucf::LENGTH][static_cast<std::size_t>(us)];
        openswmm::XSectParams xsp;
        const double p[4] = {ctx.links.xsect_geom1[uidx], ctx.links.xsect_geom2[uidx],
                             ctx.links.xsect_geom3[uidx], ctx.links.xsect_geom4[uidx]};
        if (openswmm::xsect::setParams(xsp, openswmm::link::translateShape(xs), p, ucf_len) == 0 &&
            xsp.a_full > 0.0) {
            ctx.links.xsect_y_full[uidx] = xsp.y_full;
            ctx.links.xsect_a_full[uidx] = xsp.a_full;
            ctx.links.xsect_r_full[uidx] = xsp.r_full;
            ctx.links.xsect_s_full[uidx] = xsp.s_full;
            ctx.links.xsect_s_max[uidx] = xsp.s_max;
            ctx.links.xsect_w_max[uidx] = xsp.w_max;
            ctx.links.xsect_yw_max[uidx] = xsp.yw_max;
            ctx.links.xsect_y_bot[uidx] = xsp.y_bot;
            ctx.links.xsect_a_bot[uidx] = xsp.a_bot;
            ctx.links.xsect_s_bot[uidx] = xsp.s_bot;
            ctx.links.xsect_r_bot[uidx] = xsp.r_bot;
            break;
        }
        ctx.links.xsect_y_full[uidx] = geom1;
        ctx.links.xsect_a_full[uidx] = geom1 * geom2;
        ctx.links.xsect_w_max[uidx] = geom2;
        ctx.links.xsect_y_bot[uidx] = 0.0;
        break;
    }
    default: {
        // Generic fallback: store geom1 as y_full, compute area if possible
        ctx.links.xsect_y_full[uidx] = geom1;
        ctx.links.xsect_a_full[uidx] = geom1 * geom2;
        ctx.links.xsect_w_max[uidx] = geom2;
        break;
    }
    }

    // An opened model was resolved already, so the values above are only
    // placeholders there. A circle takes the resolver's own body instead: its
    // full values and the conduit's flow scalars are those a deck open computes,
    // and under XSECT_GEOMETRY EXACT it is compiled as a true circle, so it routes
    // as if the deck had that size.
    if (ctx.state == openswmm::EngineState::OPENED &&
        (xs == openswmm::XsectShape::CIRCULAR || xs == openswmm::XsectShape::FORCE_MAIN))
        openswmm::input::resolve_circle_link(ctx, idx);

    (void)geom3;
    (void)geom4;
    rebump();
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_xsect(SWMM_Engine engine, int idx, int* shape, double* geom1,
                                        double* geom2, double* geom3, double* geom4) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    auto uidx = static_cast<std::size_t>(idx);
    const auto xs = ctx.links.xsect_shape[uidx];
    if (shape)
        *shape = static_cast<int>(xs);

    // STREET links report geom1 = street index (mirroring IRREGULAR/transect).
    // The street identity is the name retained in pump_curve_name; xsect_curve
    // points at the built geometry table, not the [STREETS] index, so resolve
    // the name back to a street index here.
    if (xs == openswmm::XsectShape::STREET_XSECT) {
        int si = -1;
        const auto& nm = ctx.links.pump_curve_name[uidx];
        if (!nm.empty()) {
            for (int s = 0; s < ctx.streets.count(); ++s) {
                if (openswmm::ieq(ctx.streets.names[static_cast<std::size_t>(s)], nm)) {
                    si = s;
                    break;
                }
            }
        }
        if (geom1)
            *geom1 = static_cast<double>(si);
        if (geom2)
            *geom2 = 0.0;
        if (geom3)
            *geom3 = 0.0;
        if (geom4)
            *geom4 = 0.0;
        return SWMM_OK;
    }

    // IRREGULAR links report geom1 = transect index, mirroring STREET. The
    // transect identity is the name retained in pump_curve_name (xsect_curve
    // can point at a session-pushed table, not the store row). The old default
    // path returned y_full here — a depth where a reference belongs — so any
    // get→set cycle rewrote the reference as a number.
    if (xs == openswmm::XsectShape::IRREGULAR) {
        int si = -1;
        const auto& nm = ctx.links.pump_curve_name[uidx];
        if (!nm.empty()) {
            for (int t = 0; t < ctx.transects.count(); ++t) {
                if (openswmm::ieq(ctx.transects.names[static_cast<std::size_t>(t)], nm)) {
                    si = t;
                    break;
                }
            }
        } else if (ctx.links.xsect_curve[uidx] >= 0 &&
                   ctx.links.xsect_curve[uidx] < ctx.transects.count()) {
            si = ctx.links.xsect_curve[uidx];
        }
        if (geom1)
            *geom1 = static_cast<double>(si);
        // geom2-4: plain retained storage (0 for parser-loaded links — the
        // [XSECTIONS] handler retains nothing for IRREGULAR).
        if (geom2)
            *geom2 = ctx.links.xsect_geom2[uidx];
        if (geom3)
            *geom3 = ctx.links.xsect_geom3[uidx];
        if (geom4)
            *geom4 = ctx.links.xsect_geom4[uidx];
        return SWMM_OK;
    }

    // POLYGON links report geom1 = scale (1 when the file left it 0, as the
    // writer saves it), geom2 = open flag, geom3 = the XPOLYGON curve's table
    // index, or -1 for a boundary installed without a curve.
    if (xs == openswmm::XsectShape::POLYGON) {
        if (geom1)
            *geom1 = ctx.links.xsect_geom1[uidx] > 0.0 ? ctx.links.xsect_geom1[uidx] : 1.0;
        if (geom2)
            *geom2 = ctx.links.xsect_geom2[uidx] != 0.0 ? 1.0 : 0.0;
        if (geom3) {
            const auto& nm = ctx.links.pump_curve_name[uidx];
            *geom3 = nm.empty() ? -1.0 : static_cast<double>(ctx.find_curve(nm));
        }
        if (geom4)
            *geom4 = 0.0;
        return SWMM_OK;
    }

    // CUSTOM links report geom1 = full depth and geom2 = the SHAPE curve's
    // table index, or -1 when its name matches no curve; geom3/geom4 are 0, as
    // the writer saves them. geom2's retained slot holds the curve's NAME token
    // as a number (0), never its index.
    if (xs == openswmm::XsectShape::CUSTOM) {
        if (geom1)
            *geom1 = ctx.links.xsect_geom1[uidx] > 0.0
                         ? ctx.links.xsect_geom1[uidx]
                         : to_display(ctx, openswmm::ucf::LENGTH, ctx.links.xsect_y_full[uidx]);
        if (geom2) {
            const auto& nm = ctx.links.pump_curve_name[uidx];
            *geom2 = nm.empty() ? -1.0 : static_cast<double>(ctx.find_curve(nm));
        }
        if (geom3)
            *geom3 = 0.0;
        if (geom4)
            *geom4 = 0.0;
        return SWMM_OK;
    }

    // Prefer the retained raw Geom1–Geom4 (set by swmm_link_set_xsect / the
    // [XSECTIONS] parser) so the call mirrors what was supplied — these survive
    // the derived-geometry overwrite that loses trapezoid bottom width / side
    // slopes.  xsect_geom1 == 0 means "not populated" (object built by a path
    // that doesn't set these); fall back to the legacy derived reconstruction.
    if (ctx.links.xsect_geom1[uidx] != 0.0) {
        if (geom1)
            *geom1 = ctx.links.xsect_geom1[uidx];
        if (geom2)
            *geom2 = ctx.links.xsect_geom2[uidx];
        if (geom3)
            *geom3 = ctx.links.xsect_geom3[uidx];
        if (geom4)
            *geom4 = ctx.links.xsect_geom4[uidx];
        return SWMM_OK;
    }

    // units: INTERNAL -> DISPLAY following the same shape-dependent field roles
    // as PostParseResolver::convert_inputs_to_internal (mirrored, inverse direction).
    // geom1 = y_full (full depth/diameter): LENGTH for ALL shapes.
    if (geom1)
        *geom1 = to_display(ctx, openswmm::ucf::LENGTH, ctx.links.xsect_y_full[uidx]);
    // geom2 = w_max (width): LENGTH except FORCE_MAIN (roughness coeff there — raw).
    if (geom2) {
        *geom2 = (xs == openswmm::XsectShape::FORCE_MAIN)
                     ? ctx.links.xsect_w_max[uidx]
                     : to_display(ctx, openswmm::ucf::LENGTH, ctx.links.xsect_w_max[uidx]);
    }
    // geom3 = a_full (full flow area): LENGTH-SQUARED → apply LENGTH factor twice.
    if (geom3) {
        const double f = openswmm::ucf::UCF(openswmm::ucf::LENGTH, ctx.options);
        *geom3 = ctx.links.xsect_a_full[uidx] * f * f;
    }
    if (geom4)
        *geom4 = 0.0;
    return SWMM_OK;
}

// ============================================================================
// Geometry getters
// ============================================================================

SWMM_ENGINE_API int swmm_link_get_type(SWMM_Engine engine, int idx, int* type) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    if (type)
        *type = static_cast<int>(ctx.links.type[static_cast<std::size_t>(idx)]);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_length(SWMM_Engine engine, int idx, double* length) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // units: internal ft -> display LENGTH
    const int cr = ctx.link_subtypes.conduit_row(idx);
    const double L =
        (cr >= 0) ? ctx.link_subtypes.conduits.length[static_cast<std::size_t>(cr)] : 0.0;
    if (length)
        *length = to_display(ctx, openswmm::ucf::LENGTH, L);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_roughness(SWMM_Engine engine, int idx, double* n) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const int cr = ctx.link_subtypes.conduit_row(idx);
    if (n)
        *n = (cr >= 0) ? ctx.link_subtypes.conduits.roughness[static_cast<std::size_t>(cr)] : 0.01;
    return SWMM_OK;
}

// ============================================================================
// Hydraulic state
// ============================================================================

SWMM_ENGINE_API int swmm_link_get_flow(SWMM_Engine engine, int idx, double* flow) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // units: internal cfs -> display FLOW
    if (flow)
        *flow = to_display(ctx, openswmm::ucf::FLOW, ctx.links.flow[static_cast<std::size_t>(idx)]);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_set_flow(SWMM_Engine engine, int idx, double flow) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_RUNNING(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // units: display FLOW -> internal cfs
    ctx.links.flow[static_cast<std::size_t>(idx)] = to_internal(ctx, openswmm::ucf::FLOW, flow);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_depth(SWMM_Engine engine, int idx, double* depth) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // units: internal ft -> display LENGTH
    if (depth)
        *depth =
            to_display(ctx, openswmm::ucf::LENGTH, ctx.links.depth[static_cast<std::size_t>(idx)]);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_velocity(SWMM_Engine engine, int idx, double* velocity) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    if (velocity) {
        auto uidx = static_cast<std::size_t>(idx);
        // Same arithmetic as the .out reporting path (link::getVelocity at
        // the published depth): the true cross-section area replaces the old
        // linear depth-ratio approximation, and multi-barrel conduits divide
        // the aggregate flow across barrels. The published depth is clamped
        // to y_full, so above the crown this is the conveyance velocity —
        // never diluted by Preissmann-slot area.
        double v_internal = 0.0;
        if (ctx.links.xsect_y_full[uidx] > 0.0) {
            const openswmm::XSectParams xs = openswmm::link::buildXSectParams(
                ctx.links, uidx, &ctx.transect_tables, &ctx.cheb_sections);
            const int cr = ctx.link_subtypes.conduit_row(idx);
            const int nb =
                (cr >= 0) ? ctx.link_subtypes.conduits.barrels[static_cast<std::size_t>(cr)] : 1;
            v_internal =
                openswmm::link::getVelocity(xs, ctx.links.flow[uidx], ctx.links.depth[uidx], nb);
        }
        // units: internal ft/s -> display LENGTH (velocity carries LENGTH UCF)
        *velocity = to_display(ctx, openswmm::ucf::LENGTH, v_internal);
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_capacity(SWMM_Engine engine, int idx, double* capacity) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    if (capacity) {
        auto uidx = static_cast<std::size_t>(idx);
        double q = ctx.links.flow[uidx];
        const int cr = ctx.link_subtypes.conduit_row(idx);
        double qf =
            (cr >= 0) ? ctx.link_subtypes.conduits.q_full[static_cast<std::size_t>(cr)] : 0.0;
        *capacity = (qf > 1.0e-12) ? q / qf : 0.0;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_volume(SWMM_Engine engine, int idx, double* volume) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // units: internal ft^3 -> display VOLUME
    if (volume)
        *volume =
            to_display(ctx, openswmm::ucf::VOLUME, ctx.links.volume[static_cast<std::size_t>(idx)]);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_slot_volume(SWMM_Engine engine, int idx, double* volume) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // units: internal ft^3 -> display VOLUME. FV routing only; 0.0 under DW.
    if (volume)
        *volume = to_display(ctx, openswmm::ucf::VOLUME,
                             ctx.links.slot_volume[static_cast<std::size_t>(idx)]);
    return SWMM_OK;
}

// ============================================================================
// Runtime forcing
// ============================================================================

SWMM_ENGINE_API int swmm_link_set_control_setting(SWMM_Engine engine, int idx, double setting) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_RUNNING(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    double& value = ctx.links.setting[static_cast<std::size_t>(idx)];
    if (value != setting)
        ctx.recordControlAction(ctx.apiChange(idx, "setting", value, setting));
    value = setting;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_control_setting(SWMM_Engine engine, int idx, double* setting) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    if (setting)
        *setting = ctx.links.setting[static_cast<std::size_t>(idx)];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_set_target_setting(SWMM_Engine engine, int idx, double setting) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_RUNNING(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    double& value = ctx.links.target_setting[static_cast<std::size_t>(idx)];
    if (value != setting)
        ctx.recordTargetSetting(ctx.apiChange(idx, "target_setting", value, setting), false);
    value = setting;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_target_setting(SWMM_Engine engine, int idx, double* setting) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    if (setting)
        *setting = ctx.links.target_setting[static_cast<std::size_t>(idx)];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_set_closed(SWMM_Engine engine, int idx, int closed) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_RUNNING(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const bool was_closed = ctx.links.is_closed[static_cast<std::size_t>(idx)];
    if (was_closed != (closed != 0))
        ctx.recordControlAction(
            ctx.apiChange(idx, "status", was_closed ? 0.0 : 1.0, closed != 0 ? 0.0 : 1.0));
    ctx.links.is_closed[static_cast<std::size_t>(idx)] = (closed != 0);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_closed(SWMM_Engine engine, int idx, int* closed) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    if (closed)
        *closed = ctx.links.is_closed[static_cast<std::size_t>(idx)] ? 1 : 0;
    return SWMM_OK;
}

// ============================================================================
// Water quality (Phase 8)
// ============================================================================

SWMM_ENGINE_API int swmm_link_get_quality(SWMM_Engine engine, int link_idx, int pollutant_idx,
                                          double* conc) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(link_idx >= 0 && link_idx < ctx.n_links());
    int np = ctx.n_pollutants();
    CHECK_INDEX(pollutant_idx >= 0 && pollutant_idx < np);
    if (conc)
        *conc = ctx.links.conc[static_cast<std::size_t>(link_idx) * static_cast<std::size_t>(np) +
                               static_cast<std::size_t>(pollutant_idx)];
    return SWMM_OK;
}

// ============================================================================
// Bulk access
// ============================================================================

SWMM_ENGINE_API int swmm_link_get_flows_bulk(SWMM_Engine engine, double* buf, int count) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const int n = std::min(count, ctx.n_links());
    // units: internal cfs -> display FLOW (per element)
    for (int i = 0; i < n; ++i)
        buf[i] = to_display(ctx, openswmm::ucf::FLOW, ctx.links.flow[static_cast<std::size_t>(i)]);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_depths_bulk(SWMM_Engine engine, double* buf, int count) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const int n = std::min(count, ctx.n_links());
    // units: internal ft -> display LENGTH (per element)
    for (int i = 0; i < n; ++i)
        buf[i] =
            to_display(ctx, openswmm::ucf::LENGTH, ctx.links.depth[static_cast<std::size_t>(i)]);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_set_flows_bulk(SWMM_Engine engine, const double* buf, int count) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_RUNNING(ctx);
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const int n = std::min(count, ctx.n_links());
    // units: display FLOW -> internal cfs (per element)
    for (int i = 0; i < n; ++i)
        ctx.links.flow[static_cast<std::size_t>(i)] = to_internal(ctx, openswmm::ucf::FLOW, buf[i]);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_quality_bulk(SWMM_Engine engine, int pollutant_idx, double* buf,
                                               int count) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    int np = ctx.n_pollutants();
    CHECK_INDEX(pollutant_idx >= 0 && pollutant_idx < np);
    const int n = std::min(count, ctx.n_links());
    for (int i = 0; i < n; ++i) {
        buf[i] = ctx.links.conc[static_cast<std::size_t>(i) * static_cast<std::size_t>(np) +
                                static_cast<std::size_t>(pollutant_idx)];
    }
    return SWMM_OK;
}

// ----------------------------------------------------------------------------
// Phase 3 bulk getters — Links.
//
// Three of these (volumes, control_settings, target_settings) are simple SoA
// memcpys. Three (velocities, capacities, hyd_powers) recompute a derived
// quantity per link — there is no SoA column for them — but bulk-mode still
// saves the C ABI crossing cost and any Python-level iteration. The
// arithmetic is taken verbatim from the matching scalar accessors above so
// the bulk vs scalar parity tests stay bit-equivalent.
//
// Stride-packed IDs follow the same format as swmm_node_get_ids_bulk.
// ----------------------------------------------------------------------------

SWMM_ENGINE_API int swmm_link_get_velocities_bulk(SWMM_Engine engine, double* buf, int count) {
    CHECK_HANDLE(engine);
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    const int n = std::min(count, ctx.n_links());
    for (int i = 0; i < n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        // Verbatim the scalar swmm_link_get_velocity arithmetic (true
        // cross-section area at the published depth, aggregate flow split
        // across barrels) so bulk vs scalar stays bit-equivalent.
        double v_internal = 0.0;
        if (ctx.links.xsect_y_full[ui] > 0.0) {
            const openswmm::XSectParams xs = openswmm::link::buildXSectParams(
                ctx.links, ui, &ctx.transect_tables, &ctx.cheb_sections);
            const int cr = ctx.link_subtypes.conduit_row(i);
            const int nb =
                (cr >= 0) ? ctx.link_subtypes.conduits.barrels[static_cast<std::size_t>(cr)] : 1;
            v_internal =
                openswmm::link::getVelocity(xs, ctx.links.flow[ui], ctx.links.depth[ui], nb);
        }
        // units: internal ft/s -> display LENGTH (velocity carries LENGTH UCF)
        buf[i] = to_display(ctx, openswmm::ucf::LENGTH, v_internal);
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_capacities_bulk(SWMM_Engine engine, double* buf, int count) {
    CHECK_HANDLE(engine);
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    const int n = std::min(count, ctx.n_links());
    for (int i = 0; i < n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const double q = ctx.links.flow[ui];
        const int cr = ctx.link_subtypes.conduit_row(i);
        const double qf =
            (cr >= 0) ? ctx.link_subtypes.conduits.q_full[static_cast<std::size_t>(cr)] : 0.0;
        buf[i] = (qf > 1.0e-12) ? q / qf : 0.0;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_volumes_bulk(SWMM_Engine engine, double* buf, int count) {
    CHECK_HANDLE(engine);
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    const int n = std::min(count, ctx.n_links());
    // units: internal ft^3 -> display VOLUME (per element)
    for (int i = 0; i < n; ++i)
        buf[i] =
            to_display(ctx, openswmm::ucf::VOLUME, ctx.links.volume[static_cast<std::size_t>(i)]);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_control_settings_bulk(SWMM_Engine engine, double* buf,
                                                        int count) {
    CHECK_HANDLE(engine);
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    const int n = std::min(count, ctx.n_links());
    std::copy(ctx.links.setting.begin(), ctx.links.setting.begin() + n, buf);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_target_settings_bulk(SWMM_Engine engine, double* buf, int count) {
    CHECK_HANDLE(engine);
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    const int n = std::min(count, ctx.n_links());
    std::copy(ctx.links.target_setting.begin(), ctx.links.target_setting.begin() + n, buf);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_hyd_powers_bulk(SWMM_Engine engine, double* buf, int count) {
    CHECK_HANDLE(engine);
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    const int n = std::min(count, ctx.n_links());
    for (int i = 0; i < n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const int n1 = ctx.links.node1[ui];
        const int n2 = ctx.links.node2[ui];
        const double h1 = (n1 >= 0) ? ctx.nodes.head[static_cast<std::size_t>(n1)] : 0.0;
        const double h2 = (n2 >= 0) ? ctx.nodes.head[static_cast<std::size_t>(n2)] : 0.0;
        buf[i] =
            openswmm::constants::GAMMA_WATER * std::fabs(ctx.links.flow[ui]) * std::fabs(h1 - h2);
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_ids_bulk(SWMM_Engine engine, char* buf, int stride, int count) {
    CHECK_HANDLE(engine);
    if (!buf || stride < 2 || count <= 0)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    const int n = std::min(count, ctx.n_links());
    const std::size_t s = static_cast<std::size_t>(stride);

    std::fill_n(buf, s * static_cast<std::size_t>(n), '\0');
    for (int i = 0; i < n; ++i) {
        const std::string& name = ctx.link_names.name_of(i);
        const std::size_t copy_n = std::min(name.size(), s - 1);
        std::memcpy(buf + static_cast<std::size_t>(i) * s, name.data(), copy_n);
    }
    return SWMM_OK;
}

// ============================================================================
// Pump Link API
// ============================================================================

SWMM_ENGINE_API int swmm_link_set_pump_curve(SWMM_Engine engine, int idx, int curve_idx) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    {
        const int pr = ctx.link_subtypes.pump_row(idx);
        if (pr >= 0) {
            ctx.link_subtypes.pumps.curve[static_cast<std::size_t>(pr)] = curve_idx;
        } else {
            const int olr = ctx.link_subtypes.outlet_row(idx);
            if (olr >= 0)
                ctx.link_subtypes.outlets.curve[static_cast<std::size_t>(olr)] = curve_idx;
        }
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_pump_curve(SWMM_Engine engine, int idx, int* curve_idx) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    if (curve_idx) {
        const int pr = ctx.link_subtypes.pump_row(idx);
        if (pr >= 0) {
            *curve_idx = ctx.link_subtypes.pumps.curve[static_cast<std::size_t>(pr)];
        } else {
            const int olr = ctx.link_subtypes.outlet_row(idx);
            *curve_idx =
                (olr >= 0) ? ctx.link_subtypes.outlets.curve[static_cast<std::size_t>(olr)] : -1;
        }
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_set_pump_init_state(SWMM_Engine engine, int idx, int on) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INITIAL_COND(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    {
        const int pr = ctx.link_subtypes.pump_row(idx);
        if (pr >= 0) {
            ctx.link_subtypes.pumps.init_state[static_cast<std::size_t>(pr)] =
                (on != 0) ? uint8_t{1} : uint8_t{0};
            // The run starts from the settings, as the [PUMPS] handler leaves them.
            ctx.links.setting[static_cast<std::size_t>(idx)] = on != 0 ? 1.0 : 0.0;
            ctx.links.target_setting[static_cast<std::size_t>(idx)] = on != 0 ? 1.0 : 0.0;
        }
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_pump_init_state(SWMM_Engine engine, int idx, int* on) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    if (on) {
        const int pr = ctx.link_subtypes.pump_row(idx);
        *on = (pr >= 0 && ctx.link_subtypes.pumps.init_state[static_cast<std::size_t>(pr)]) ? 1 : 0;
    }
    return SWMM_OK;
}

// ============================================================================
// Weir Link API
// ============================================================================

SWMM_ENGINE_API int swmm_link_set_crest_height(SWMM_Engine engine, int idx, double h) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // Only a weir or an outlet has a crest: any other link refuses it rather than drop the value.
    if (ctx.link_subtypes.weir_row(idx) >= 0 || ctx.link_subtypes.outlet_row(idx) >= 0)
        return swmm_link_set_offset_up(engine, idx, h);
    return SWMM_ERR_BADPARAM;
}

SWMM_ENGINE_API int swmm_link_get_crest_height(SWMM_Engine engine, int idx, double* h) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // units: internal ft -> display LENGTH
    if (h) {
        const int wr = ctx.link_subtypes.weir_row(idx);
        double ch;
        if (wr >= 0) {
            ch = ctx.link_subtypes.weirs.crest_height[static_cast<std::size_t>(wr)];
        } else {
            const int olr = ctx.link_subtypes.outlet_row(idx);
            ch = (olr >= 0) ? ctx.link_subtypes.outlets.crest_height[static_cast<std::size_t>(olr)]
                            : 0.0;
        }
        *h = to_display(ctx, openswmm::ucf::LENGTH, ch);
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_set_discharge_coeff(SWMM_Engine engine, int idx, double cd) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // Only an orifice, a weir or an outlet has a discharge coefficient: a conduit or a pump
    // refuses it rather than drop the value.
    const int orr = ctx.link_subtypes.orifice_row(idx);
    if (orr >= 0) {
        ctx.link_subtypes.orifices.cd[static_cast<std::size_t>(orr)] = cd;
        return SWMM_OK;
    }
    const int wr = ctx.link_subtypes.weir_row(idx);
    if (wr >= 0) {
        ctx.link_subtypes.weirs.cd[static_cast<std::size_t>(wr)] = cd;
        return SWMM_OK;
    }
    const int olr = ctx.link_subtypes.outlet_row(idx);
    if (olr >= 0) {
        ctx.link_subtypes.outlets.coeff[static_cast<std::size_t>(olr)] = cd;
        return SWMM_OK;
    }
    return SWMM_ERR_BADPARAM;
}

SWMM_ENGINE_API int swmm_link_get_discharge_coeff(SWMM_Engine engine, int idx, double* cd) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    if (cd) {
        const int orr = ctx.link_subtypes.orifice_row(idx);
        if (orr >= 0) {
            *cd = ctx.link_subtypes.orifices.cd[static_cast<std::size_t>(orr)];
        } else {
            const int wr = ctx.link_subtypes.weir_row(idx);
            if (wr >= 0) {
                *cd = ctx.link_subtypes.weirs.cd[static_cast<std::size_t>(wr)];
            } else {
                const int olr = ctx.link_subtypes.outlet_row(idx);
                *cd = (olr >= 0) ? ctx.link_subtypes.outlets.coeff[static_cast<std::size_t>(olr)]
                                 : 0.0;
            }
        }
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_set_end_contractions(SWMM_Engine engine, int idx, double n) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // Only a weir has end contractions: any other link refuses them rather than drop the value.
    const int wr = ctx.link_subtypes.weir_row(idx);
    if (wr < 0)
        return SWMM_ERR_BADPARAM;
    ctx.link_subtypes.weirs.end_contractions[static_cast<std::size_t>(wr)] = n;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_end_contractions(SWMM_Engine engine, int idx, double* n) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    if (n) {
        const int wr = ctx.link_subtypes.weir_row(idx);
        *n = (wr >= 0) ? ctx.link_subtypes.weirs.end_contractions[static_cast<std::size_t>(wr)]
                       : 0.0;
    }
    return SWMM_OK;
}

// ============================================================================
// Conduit Loss Coefficients
// ============================================================================

SWMM_ENGINE_API int swmm_link_set_loss_coeff(SWMM_Engine engine, int idx, double inlet,
                                             double outlet, double avg) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    auto uidx = static_cast<std::size_t>(idx);
    {
        const int cr = ctx.link_subtypes.conduit_row(idx);
        if (cr >= 0) {
            const auto ucr = static_cast<std::size_t>(cr);
            ctx.link_subtypes.conduits.loss_inlet[ucr] = inlet;
            ctx.link_subtypes.conduits.loss_outlet[ucr] = outlet;
            ctx.link_subtypes.conduits.loss_avg[ucr] = avg;
        }
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_loss_coeff(SWMM_Engine engine, int idx, double* inlet,
                                             double* outlet, double* avg) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const int cr = ctx.link_subtypes.conduit_row(idx);
    const auto& CD = ctx.link_subtypes.conduits;
    if (inlet)
        *inlet = (cr >= 0) ? CD.loss_inlet[static_cast<std::size_t>(cr)] : 0.0;
    if (outlet)
        *outlet = (cr >= 0) ? CD.loss_outlet[static_cast<std::size_t>(cr)] : 0.0;
    if (avg)
        *avg = (cr >= 0) ? CD.loss_avg[static_cast<std::size_t>(cr)] : 0.0;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_set_flap_gate(SWMM_Engine engine, int idx, int has_gate) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    ctx.links.has_flap_gate[static_cast<std::size_t>(idx)] = (has_gate != 0);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_flap_gate(SWMM_Engine engine, int idx, int* has_gate) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    if (has_gate)
        *has_gate = ctx.links.has_flap_gate[static_cast<std::size_t>(idx)] ? 1 : 0;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_set_seep_rate(SWMM_Engine engine, int idx, double rate) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // Only a conduit seeps: any other link refuses the rate rather than drop the value.
    const int cr = ctx.link_subtypes.conduit_row(idx);
    if (cr < 0)
        return SWMM_ERR_BADPARAM;
    // units: display RAINFALL -> internal ft/sec
    ctx.link_subtypes.conduits.seep_rate[static_cast<std::size_t>(cr)] =
        to_internal(ctx, openswmm::ucf::RAINFALL, rate);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_seep_rate(SWMM_Engine engine, int idx, double* rate) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // units: internal ft/sec -> display RAINFALL
    const int cr = ctx.link_subtypes.conduit_row(idx);
    const double sr =
        (cr >= 0) ? ctx.link_subtypes.conduits.seep_rate[static_cast<std::size_t>(cr)] : 0.0;
    if (rate)
        *rate = to_display(ctx, openswmm::ucf::RAINFALL, sr);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_set_culvert_code(SWMM_Engine engine, int idx, int code) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    {
        const int cr = ctx.link_subtypes.conduit_row(idx);
        if (cr >= 0)
            ctx.link_subtypes.conduits.culvert_code[static_cast<std::size_t>(cr)] = code;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_culvert_code(SWMM_Engine engine, int idx, int* code) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    if (code) {
        const int cr = ctx.link_subtypes.conduit_row(idx);
        *code =
            (cr >= 0) ? ctx.link_subtypes.conduits.culvert_code[static_cast<std::size_t>(cr)] : 0;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_set_barrels(SWMM_Engine engine, int idx, int n) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_GEOMETRY(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    {
        const int cr = ctx.link_subtypes.conduit_row(idx);
        if (cr >= 0)
            ctx.link_subtypes.conduits.barrels[static_cast<std::size_t>(cr)] = n;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_barrels(SWMM_Engine engine, int idx, int* n) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    if (n) {
        const int cr = ctx.link_subtypes.conduit_row(idx);
        *n = (cr >= 0) ? ctx.link_subtypes.conduits.barrels[static_cast<std::size_t>(cr)] : 1;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_slope(SWMM_Engine engine, int idx, double* slope) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const int cr = ctx.link_subtypes.conduit_row(idx);
    if (slope)
        *slope = (cr >= 0) ? ctx.link_subtypes.conduits.slope[static_cast<std::size_t>(cr)] : 0.0;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_offset_up(SWMM_Engine engine, int idx, double* offset) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // units: internal ft -> display LENGTH; stored -> authored (sediment bump)
    if (offset) {
        const int wr = ctx.link_subtypes.weir_row(idx), out = ctx.link_subtypes.outlet_row(idx);
        const double value = wr >= 0    ? ctx.link_subtypes.weirs.crest_height[wr]
                             : out >= 0 ? ctx.link_subtypes.outlets.crest_height[out]
                                        : ctx.links.offset1[idx] - offsetBump(ctx, idx);
        *offset = to_display(ctx, openswmm::ucf::LENGTH, value);
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_offset_dn(SWMM_Engine engine, int idx, double* offset) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // units: internal ft -> display LENGTH; stored -> authored (sediment bump)
    if (offset)
        *offset =
            to_display(ctx, openswmm::ucf::LENGTH,
                       ctx.links.offset2[static_cast<std::size_t>(idx)] - offsetBump(ctx, idx));
    return SWMM_OK;
}

// ============================================================================
// Link Statistics
// ============================================================================

SWMM_ENGINE_API int swmm_link_get_stat_max_flow(SWMM_Engine engine, int idx, double* val) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // units: internal cfs -> display FLOW
    if (val)
        *val = to_display(ctx, openswmm::ucf::FLOW,
                          ctx.links.stat_max_flow[static_cast<std::size_t>(idx)]);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_stat_max_velocity(SWMM_Engine engine, int idx, double* val) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // units: internal ft/s -> display LENGTH (velocity carries LENGTH UCF)
    if (val)
        *val = to_display(ctx, openswmm::ucf::LENGTH,
                          ctx.links.stat_max_veloc[static_cast<std::size_t>(idx)]);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_stat_max_filling(SWMM_Engine engine, int idx, double* val) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    if (val)
        *val = ctx.links.stat_max_filling[static_cast<std::size_t>(idx)];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_stat_peak_slot_share(SWMM_Engine engine, int idx, double* val) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // dimensionless 0..1; FV routing only, 0 under DW
    if (val)
        *val = ctx.links.stat_peak_slot_share[static_cast<std::size_t>(idx)];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_stat_slot_share(SWMM_Engine engine, int idx, double* val) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // run-level time-integrated share: (∫slot dt)/(∫stored dt), 0..1
    const auto u = static_cast<std::size_t>(idx);
    const double denom = ctx.links.stat_vol_dt[u];
    if (val)
        *val = (denom > 0.0) ? ctx.links.stat_slot_vol_dt[u] / denom : 0.0;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_stat_vol_flow(SWMM_Engine engine, int idx, double* val) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // units: internal ft^3 -> display VOLUME
    if (val)
        *val = to_display(ctx, openswmm::ucf::VOLUME,
                          ctx.links.stat_vol_flow[static_cast<std::size_t>(idx)]);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_stat_surcharge_time(SWMM_Engine engine, int idx, double* val) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    if (val)
        *val = ctx.links.stat_time_surcharged[static_cast<std::size_t>(idx)];
    return SWMM_OK;
}

// ============================================================================
// Pump utilization statistics
// ============================================================================

SWMM_ENGINE_API int swmm_link_get_stat_pump_cycles(SWMM_Engine engine, int idx, int* cycles) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    if (cycles)
        *cycles = ctx.links.stat_pump_cycles[static_cast<std::size_t>(idx)];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_stat_pump_on_time(SWMM_Engine engine, int idx, double* seconds) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    if (seconds)
        *seconds = ctx.links.stat_pump_on_time[static_cast<std::size_t>(idx)];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_stat_pump_volume(SWMM_Engine engine, int idx, double* volume) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    // units: internal ft^3 -> display VOLUME
    if (volume)
        *volume = to_display(ctx, openswmm::ucf::VOLUME,
                             ctx.links.stat_pump_volume[static_cast<std::size_t>(idx)]);
    return SWMM_OK;
}

// ----------------------------------------------------------------------------
// Bulk pump statistics — single pass over all links.
//
// Non-pump links receive sentinel values (cycles = -1, on_time = 0.0,
// volume = 0.0) so the caller can distinguish them. Any of cycles / on_time
// / volume may be NULL if the caller does not need that output.
//
// Design note: we deliberately do NOT early-exit the iteration when all
// outputs are NULL — that case is reported as SWMM_ERR_BADPARAM at entry,
// rather than silently being a no-op (the caller almost certainly made a
// mistake if they call with all three null).
// ----------------------------------------------------------------------------

SWMM_ENGINE_API int swmm_link_get_pump_stats_bulk(SWMM_Engine engine, int* cycles, double* on_time,
                                                  double* volume, int count) {
    CHECK_HANDLE(engine);
    if (count <= 0)
        return SWMM_ERR_BADPARAM;
    if (!cycles && !on_time && !volume)
        return SWMM_ERR_BADPARAM;

    const auto& ctx = to_engine(engine)->context();
    const int n_links = ctx.n_links();
    const int n = std::min(count, n_links);

    // Defensive: the per-link statistics vectors are sized at engine init.
    // If for some reason they have not been sized (caller invoked too early),
    // fall back to sentinel for the entire range rather than dereferencing.
    const bool stats_sized = static_cast<int>(ctx.links.stat_pump_cycles.size()) >= n_links &&
                             static_cast<int>(ctx.links.stat_pump_on_time.size()) >= n_links &&
                             static_cast<int>(ctx.links.stat_pump_volume.size()) >= n_links;

    for (int i = 0; i < n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const bool is_pump = stats_sized && ctx.links.type[ui] == openswmm::LinkType::PUMP;

        if (cycles)
            cycles[i] = is_pump ? ctx.links.stat_pump_cycles[ui] : -1;
        if (on_time)
            on_time[i] = is_pump ? ctx.links.stat_pump_on_time[ui] : 0.0;
        // units: volume component internal ft^3 -> display VOLUME; cycles
        // (count) and on_time (seconds) stay raw.
        if (volume)
            volume[i] = is_pump
                            ? to_display(ctx, openswmm::ucf::VOLUME, ctx.links.stat_pump_volume[ui])
                            : 0.0;
    }
    return SWMM_OK;
}

// ============================================================================
// Hydraulic power
// ============================================================================

// TODO(units): hydraulic power composite-unit conversion
SWMM_ENGINE_API int swmm_link_get_hyd_power(SWMM_Engine engine, int idx, double* power) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    auto ui = static_cast<std::size_t>(idx);
    int n1 = ctx.links.node1[ui];
    int n2 = ctx.links.node2[ui];
    double h1 = (n1 >= 0) ? ctx.nodes.head[static_cast<std::size_t>(n1)] : 0.0;
    double h2 = (n2 >= 0) ? ctx.nodes.head[static_cast<std::size_t>(n2)] : 0.0;
    if (power)
        *power =
            openswmm::constants::GAMMA_WATER * std::fabs(ctx.links.flow[ui]) * std::fabs(h1 - h2);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_rename(SWMM_Engine engine, int idx, const char* newId) {
    CHECK_HANDLE(engine);
    if (!newId || newId[0] == '\0')
        return SWMM_ERR_BADPARAM;
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const std::string previous = ctx.link_names.name_of(idx);
    if (!ctx.link_names.rename(idx, newId))
        return SWMM_ERR_BADPARAM;
    openswmm::moveNamedOverrides(ctx, "LINK", idx, previous, ctx.link_names.name_of(idx));
    openswmm::refreshNamedHeatOverrides(ctx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_tag(SWMM_Engine engine, int idx, char* buf, int buflen) {
    CHECK_HANDLE(engine);
    if (!buf || buflen <= 0)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const auto u = static_cast<std::size_t>(idx);
    const std::string& s = (u < ctx.links.tags.size()) ? ctx.links.tags[u] : std::string{};
    const int copy_len = std::min(static_cast<int>(s.size()), buflen - 1);
    if (copy_len > 0)
        std::memcpy(buf, s.c_str(), static_cast<std::size_t>(copy_len));
    buf[copy_len] = '\0';
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_set_tag(SWMM_Engine engine, int idx, const char* tag) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_links());
    const auto u = static_cast<std::size_t>(idx);
    if (u >= ctx.links.tags.size())
        ctx.links.tags.resize(u + 1);
    ctx.links.tags[u] = (tag != nullptr) ? std::string(tag) : std::string{};
    return SWMM_OK;
}

} /* extern "C" */

/* =========================================================================
 * Polygon cross-section (Phase 7) — exact boundary, changeable at run time
 * ========================================================================= */

SWMM_ENGINE_API int swmm_link_set_section_boundary(SWMM_Engine engine, int link, const double* x,
                                                   const double* y, const double* bulge, int n,
                                                   int is_open, int policy,
                                                   double* displaced_volume_out) {
    if (displaced_volume_out)
        *displaced_volume_out = 0.0;
    CHECK_HANDLE(engine);
    auto* eng = to_engine(engine);
    auto& ctx = eng->context();
    CHECK_READABLE(ctx);
    CHECK_INDEX(link >= 0 && link < ctx.n_links());
    if (!x || !y || n < 3)
        return SWMM_ERR_BADPARAM;
    if (policy != 0 && policy != 1)
        return SWMM_ERR_BADPARAM;
    const auto uj = static_cast<std::size_t>(link);
    if (ctx.links.type[uj] != openswmm::LinkType::CONDUIT)
        return SWMM_ERR_BADPARAM;

    const bool running = (ctx.state == openswmm::EngineState::RUNNING);

    // Gap D. Once the run is under way, only FV can adopt a new section: its
    // state is per-cell flow AREA, which is exactly what the reconciliation
    // acts on. DYNWAVE/KINWAVE hold per-link quantities derived from the
    // section at init (conveyance, full flow, the Picard depth/area history)
    // with no defined mid-Picard re-seed, so this is refused rather than left
    // undefined. Before the run starts, every model accepts it — the section is
    // just part of the model then.
    if (running && ctx.options.routing_model != openswmm::RoutingModel::FV)
        return SWMM_ERR_GEOMETRY;

    // Vertices arrive in PROJECT length units, like every other geometry
    // setter here (see swmm_link_set_xsect's geom1 handling).
    std::vector<double> xi(static_cast<std::size_t>(n)), yi(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        xi[ui] = to_internal(ctx, openswmm::ucf::LENGTH, x[ui]);
        yi[ui] = to_internal(ctx, openswmm::ucf::LENGTH, y[ui]);
    }

    // The boundary compiler shifts the chain so its lowest point sits at
    // y = 0, because every accessor measures depth from the section's own
    // invert. Capture the shift first: y = 0 in the CALLER's frame is the
    // conduit's invert elevation, so a boundary whose minimum is above 0 sits
    // on a raised bed (sediment, a liner floor) and the conduit's flow bed has
    // to rise with it. Without this the fill reads as EXTRA capacity near the
    // invert — a flat sediment bed is wider there than the round invert it
    // replaced — which is the opposite of what the caller asked for.
    double bed_offset = yi[0];
    for (int i = 1; i < n; ++i)
        bed_offset = std::min(bed_offset, yi[static_cast<std::size_t>(i)]);
    if (bed_offset < 0.0)
        bed_offset = 0.0; // below the invert: no bed rise

    std::vector<openswmm::xsboundary::BElem> elems;
    // A bulge is tan(sweep/4), dimensionless: it needs no unit conversion.
    if (openswmm::xsboundary::fromArcSpec(xi.data(), yi.data(), bulge, n, elems) != 0)
        return SWMM_ERR_GEOMETRY;

    // The open flag is part of the compiled section: a closed chain has a
    // crown, which is what makes the Preissmann slot (and hence a finite
    // surcharge depth) apply, and compile() takes a different branch for an
    // open channel (see ChebSection::is_open).
    openswmm::chebsec::ChebSection cs{};
    if (openswmm::chebsec::compile(cs, elems.data(), static_cast<int>(elems.size()),
                                   is_open != 0) != 0)
        return SWMM_ERR_GEOMETRY;
    if (!(cs.y_full > 0.0) || !(cs.a_full > 0.0))
        return SWMM_ERR_GEOMETRY;

    // Everything the router could still refuse is checked now, on the candidate,
    // before a single field changes: a refused call must leave the link, the
    // section list and the solver exactly as they were. (The link may be a
    // DUMMY conduit the FV mesh never meshed, or the closure may have no slot.)
    if (running) {
        openswmm::XSectParams cand{};
        cand.type = openswmm::link::translateShape(openswmm::XsectShape::POLYGON);
        cand.y_full = cs.y_full;
        cand.a_full = cs.a_full;
        cand.w_max = cs.w_max;
        cand.r_full = cs.r_full;
        cand.s_full = cs.s_full;
        cand.s_max = cs.s_max;
        cand.cheb = &cs;
        if (!eng->router().canRefreshConduitGeometry(ctx, link, cand))
            return SWMM_ERR_GEOMETRY;
    }

    // The section takes a slot of the pool rather than appending one per call.
    // Before the run nothing reads the pool, so a section no other link shares
    // is overwritten in place. During a run the solver reconciles the cells
    // against the OLD section through the mesh's pointer into the pool, so the
    // link's slot is left alone and a free slot (or a new one) is taken; the
    // old slot is released once the refresh below is done, and the next change
    // takes it back. A client re-applying a section thousands of times (a slowly
    // filling sediment bed) therefore holds at most two slots.
    const int old_idx = ctx.links.xsect_cheb_idx[uj];
    const int cheb_idx = openswmm::input::take_cheb_slot(ctx, link, /*reuse_own=*/!running);
    ctx.cheb_boundaries[static_cast<std::size_t>(cheb_idx)] = elems;
    ctx.cheb_sections[static_cast<std::size_t>(cheb_idx)] = cs;
    const auto& stored = ctx.cheb_sections[static_cast<std::size_t>(cheb_idx)];

    ctx.links.xsect_shape[uj] = openswmm::XsectShape::POLYGON;
    ctx.links.xsect_cheb_idx[uj] = cheb_idx;
    ctx.links.xsect_y_full[uj] = stored.y_full;
    ctx.links.xsect_a_full[uj] = stored.a_full;
    ctx.links.xsect_w_max[uj] = stored.w_max;
    ctx.links.xsect_r_full[uj] = stored.r_full;
    ctx.links.xsect_s_full[uj] = stored.s_full;
    ctx.links.xsect_s_max[uj] = stored.s_max;
    ctx.links.xsect_yw_max[uj] = stored.yw_max;
    // The installed boundary is the link's section now. It names no curve, so
    // a save writes it as the XPOLYGON curve <link>_XSECT with scale 1 and
    // this open flag (see InpWriter), and swmm_link_get_xsect reports the same.
    ctx.links.pump_curve_name[uj].clear();
    ctx.links.xsect_geom1[uj] = 1.0;
    ctx.links.xsect_geom2[uj] = (is_open != 0) ? 1.0 : 0.0;
    ctx.links.xsect_geom3[uj] = 0.0;
    ctx.links.xsect_geom4[uj] = 0.0;
    ++ctx.xsect_generation;

    // Conveyance, full flow and the derived conduit scalars are all functions
    // of the section; the same helper every other cross-section setter here
    // uses recomputes them.
    openswmm::input::recompute_conduit_flow_properties(ctx, link);

    if (!running) {
        // Router::init has not run; nothing cached yet.
        if (cheb_idx != old_idx)
            openswmm::input::release_cheb_slot(ctx, old_idx);
        return SWMM_OK;
    }

    double displaced_ft3 = 0.0;
    const auto pol = (policy == 0) ? openswmm::fv::GeomChangePolicy::CONSERVE_DEPTH
                                   : openswmm::fv::GeomChangePolicy::CONSERVE_VOLUME;
    if (!eng->router().refreshConduitGeometry(ctx, link, pol, 0.001 * ctx.elapsed_ms, bed_offset,
                                              &displaced_ft3))
        return SWMM_ERR_GEOMETRY;
    // Every cell and face of the link evaluates through the new slot now;
    // nothing reads the old one any more.
    openswmm::input::release_cheb_slot(ctx, old_idx);

    // Record each link only ONCE, however many times its section is changed
    // during the run: SWMMEngine::end() reports this list's SIZE as "N link(s)
    // had their cross-section changed", and a caller reasonably re-applying a
    // polygon repeatedly (e.g. tracking a slowly filling sediment bed) would
    // otherwise inflate that count to the number of CALLS rather than the
    // number of LINKS. A linear scan is fine — this fires only on an explicit,
    // rare API call, never on the routing hot path, so the list stays small.
    if (std::find(ctx.xsect_runtime_changed_links.begin(), ctx.xsect_runtime_changed_links.end(),
                  link) == ctx.xsect_runtime_changed_links.end())
        ctx.xsect_runtime_changed_links.push_back(link);
    if (displaced_volume_out)
        *displaced_volume_out = to_display(ctx, openswmm::ucf::VOLUME, displaced_ft3);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_set_polygon(SWMM_Engine engine, int link, const double* x,
                                          const double* y, int n, int policy,
                                          double* displaced_volume_out) {
    return swmm_link_set_section_boundary(engine, link, x, y, nullptr, n, 0, policy,
                                          displaced_volume_out);
}

SWMM_ENGINE_API int swmm_link_get_section_boundary(SWMM_Engine engine, int link, double* x,
                                                   double* y, double* bulge, int* n, int* is_open) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_READABLE(ctx);
    CHECK_INDEX(link >= 0 && link < ctx.n_links());
    if (!n)
        return SWMM_ERR_BADPARAM;
    if (is_open)
        *is_open = 0;

    const auto uj = static_cast<std::size_t>(link);
    const int ci = ctx.links.xsect_cheb_idx[uj];
    if (ci < 0 || static_cast<std::size_t>(ci) >= ctx.cheb_boundaries.size()) {
        *n = 0;
        return SWMM_ERR_GEOMETRY;
    }
    const auto& elems = ctx.cheb_boundaries[static_cast<std::size_t>(ci)];
    const int have = static_cast<int>(elems.size());
    const int cap = *n;
    *n = have;
    if (is_open && static_cast<std::size_t>(ci) < ctx.cheb_sections.size())
        *is_open = ctx.cheb_sections[static_cast<std::size_t>(ci)].is_open ? 1 : 0;
    if (!x && !y && !bulge)
        return SWMM_OK; // count query
    if (cap < have)
        return SWMM_ERR_BADPARAM;

    for (int i = 0; i < have; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const auto& e = elems[ui];
        if (x)
            x[ui] = to_display(ctx, openswmm::ucf::LENGTH, e.x0);
        if (y)
            y[ui] = to_display(ctx, openswmm::ucf::LENGTH, e.y0);
        // The chain is stored as arcs; the input format and
        // swmm_link_set_section_boundary describe one by tan(sweep / 4).
        if (bulge)
            bulge[ui] = (e.radius != 0.0) ? std::tan(0.25 * (e.a1 - e.a0)) : 0.0;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_link_get_polygon(SWMM_Engine engine, int link, double* x, double* y,
                                          int* n) {
    return swmm_link_get_section_boundary(engine, link, x, y, nullptr, n, nullptr);
}

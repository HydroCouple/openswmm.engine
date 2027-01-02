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
 * @file      openswmm_infrastructure_impl.cpp
 * @brief     C API implementation — transects, streets, inlets, LID controls, LID usage.
 *
 * @see include/openswmm/engine/openswmm_infrastructure.h
 * @ingroup engine_api
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "openswmm_api_common.hpp"
#include "../../../include/openswmm/engine/openswmm_infrastructure.h"
#include "StringCase.hpp"
#include "ErrorCodes.hpp"
#include "../edit/ObjectDeleter.hpp"
#include "../edit/VirtualJunctionOps.hpp"
#include "../input/PostParseResolver.hpp"

#include <cctype>
#include <cmath>
#include <string>

extern "C" {

// ============================================================================
// Transects
// ============================================================================

SWMM_ENGINE_API int swmm_transect_add(SWMM_Engine engine, const char* id) {
    CHECK_HANDLE(engine);
    if (!id)
        return SWMM_ERR_BADPARAM;

    auto& ctx = to_engine(engine)->context();
    auto& ts = ctx.transects;

    // Reject duplicates (case-insensitive, legacy hash.c parity).
    for (const auto& existing : ts.names)
        if (openswmm::ieq(existing, id))
            return SWMM_ERR_BADPARAM;

    ts.names.push_back(id);
    ts.comments.push_back(std::string{});
    ts.n_left.push_back(0.0);
    ts.n_right.push_back(0.0);
    ts.n_channel.push_back(0.0);
    ts.x_left_bank.push_back(0.0);
    ts.x_right_bank.push_back(0.0);
    ts.x_left_encroachment.push_back(0.0);
    ts.x_right_encroachment.push_back(0.0);
    ts.x_factor.push_back(1.0);
    // y_factor is an ADDITIVE elevation offset (legacy transect.c:382:
    // Yfactor = x9/UCF, applied as elev + Yfactor), not a multiplier — it gets
    // no 0→1 normalization. 1.0 here silently shifted every API-created
    // transect up one length unit; 0.0 is the neutral value and the INP
    // parser's default.
    ts.y_factor.push_back(0.0);
    ts.length_factor.push_back(1.0);
    ts.stations.push_back({});
    ts.elevations.push_back({});

    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_transect_set_roughness(SWMM_Engine engine, int idx, double n_left,
                                                double n_right, double n_channel) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.transects.count());
    const auto ui = static_cast<std::size_t>(idx);
    ctx.transects.n_left[ui] = n_left;
    ctx.transects.n_right[ui] = n_right;
    ctx.transects.n_channel[ui] = n_channel;
    openswmm::input::rebuild_transect_sections(ctx, idx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_transect_add_station(SWMM_Engine engine, int idx, double station,
                                              double elevation) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.transects.count());
    const auto ui = static_cast<std::size_t>(idx);
    ctx.transects.stations[ui].push_back(station);
    ctx.transects.elevations[ui].push_back(elevation);
    openswmm::input::rebuild_transect_sections(ctx, idx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_transect_count(SWMM_Engine engine) {
    if (!engine)
        return -1;
    return to_engine(engine)->context().transects.count();
}

SWMM_ENGINE_API int swmm_transect_index(SWMM_Engine engine, const char* id) {
    if (!engine || !id)
        return -1;
    // Case-insensitive (legacy hash.c parity)
    const auto& names = to_engine(engine)->context().transects.names;
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (openswmm::ieq(names[i], id))
            return static_cast<int>(i);
    }
    return -1;
}

SWMM_ENGINE_API const char* swmm_transect_id(SWMM_Engine engine, int idx) {
    if (!engine)
        return nullptr;
    const auto& names = to_engine(engine)->context().transects.names;
    if (idx < 0 || idx >= static_cast<int>(names.size()))
        return nullptr;
    return names[static_cast<std::size_t>(idx)].c_str();
}

// ----------------------------------------------------------------------------
// Per-field getters / setters (DA-ENG-09 + BQ-TR-02)
// ----------------------------------------------------------------------------

SWMM_ENGINE_API int swmm_transect_get_roughness(SWMM_Engine engine, int idx, double* n_left,
                                                double* n_right, double* n_channel) {
    CHECK_HANDLE(engine);
    auto& ts = to_engine(engine)->context().transects;
    CHECK_INDEX(idx >= 0 && idx < ts.count());
    const auto ui = static_cast<std::size_t>(idx);
    if (n_left)
        *n_left = ts.n_left[ui];
    if (n_right)
        *n_right = ts.n_right[ui];
    if (n_channel)
        *n_channel = ts.n_channel[ui];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_transect_set_bank_stations(SWMM_Engine engine, int idx, double x_left,
                                                    double x_right) {
    CHECK_HANDLE(engine);
    auto& ts = to_engine(engine)->context().transects;
    CHECK_INDEX(idx >= 0 && idx < ts.count());
    const auto ui = static_cast<std::size_t>(idx);
    ts.x_left_bank[ui] = x_left;
    ts.x_right_bank[ui] = x_right;
    openswmm::input::rebuild_transect_sections(to_engine(engine)->context(), idx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_transect_get_bank_stations(SWMM_Engine engine, int idx, double* x_left,
                                                    double* x_right) {
    CHECK_HANDLE(engine);
    auto& ts = to_engine(engine)->context().transects;
    CHECK_INDEX(idx >= 0 && idx < ts.count());
    const auto ui = static_cast<std::size_t>(idx);
    if (x_left)
        *x_left = ts.x_left_bank[ui];
    if (x_right)
        *x_right = ts.x_right_bank[ui];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_transect_set_encroachment_stations(SWMM_Engine engine, int idx,
                                                            double x_left, double x_right) {
    CHECK_HANDLE(engine);
    auto& ts = to_engine(engine)->context().transects;
    CHECK_INDEX(idx >= 0 && idx < ts.count());
    const auto ui = static_cast<std::size_t>(idx);
    ts.x_left_encroachment[ui] = x_left;
    ts.x_right_encroachment[ui] = x_right;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_transect_get_encroachment_stations(SWMM_Engine engine, int idx,
                                                            double* x_left, double* x_right) {
    CHECK_HANDLE(engine);
    auto& ts = to_engine(engine)->context().transects;
    CHECK_INDEX(idx >= 0 && idx < ts.count());
    const auto ui = static_cast<std::size_t>(idx);
    if (x_left)
        *x_left = ts.x_left_encroachment[ui];
    if (x_right)
        *x_right = ts.x_right_encroachment[ui];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_transect_set_modifiers(SWMM_Engine engine, int idx, double x_factor,
                                                double y_factor, double length_factor) {
    CHECK_HANDLE(engine);
    auto& ts = to_engine(engine)->context().transects;
    CHECK_INDEX(idx >= 0 && idx < ts.count());
    const auto ui = static_cast<std::size_t>(idx);
    ts.x_factor[ui] = x_factor;
    ts.y_factor[ui] = y_factor;
    ts.length_factor[ui] = length_factor;
    openswmm::input::rebuild_transect_sections(to_engine(engine)->context(), idx);
    // The length factor sets the routing length of the transect's conduits, and so their slope
    // (#354).
    openswmm::input::refresh_transect_conduit_slopes(to_engine(engine)->context(), idx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_transect_get_modifiers(SWMM_Engine engine, int idx, double* x_factor,
                                                double* y_factor, double* length_factor) {
    CHECK_HANDLE(engine);
    auto& ts = to_engine(engine)->context().transects;
    CHECK_INDEX(idx >= 0 && idx < ts.count());
    const auto ui = static_cast<std::size_t>(idx);
    if (x_factor)
        *x_factor = ts.x_factor[ui];
    if (y_factor)
        *y_factor = ts.y_factor[ui];
    if (length_factor)
        *length_factor = ts.length_factor[ui];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_transect_set_comments(SWMM_Engine engine, int idx, const char* text) {
    CHECK_HANDLE(engine);
    auto& ts = to_engine(engine)->context().transects;
    CHECK_INDEX(idx >= 0 && idx < ts.count());
    const auto ui = static_cast<std::size_t>(idx);
    ts.comments[ui] = (text ? std::string(text) : std::string{});
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_transect_get_comments(SWMM_Engine engine, int idx, char* buf, int buflen) {
    CHECK_HANDLE(engine);
    if (!buf || buflen <= 0)
        return SWMM_ERR_BADPARAM;
    auto& ts = to_engine(engine)->context().transects;
    CHECK_INDEX(idx >= 0 && idx < ts.count());
    const auto ui = static_cast<std::size_t>(idx);
    const std::string& s = ts.comments[ui];
    const std::size_t n = std::min(s.size(), static_cast<std::size_t>(buflen - 1));
    std::memcpy(buf, s.data(), n);
    buf[n] = '\0';
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_transect_get_station_count(SWMM_Engine engine, int idx) {
    if (!engine)
        return -1;
    auto& ts = to_engine(engine)->context().transects;
    if (idx < 0 || idx >= ts.count())
        return -1;
    return static_cast<int>(ts.stations[static_cast<std::size_t>(idx)].size());
}

SWMM_ENGINE_API int swmm_transect_get_station(SWMM_Engine engine, int idx, int station_idx,
                                              double* station, double* elevation) {
    CHECK_HANDLE(engine);
    auto& ts = to_engine(engine)->context().transects;
    CHECK_INDEX(idx >= 0 && idx < ts.count());
    const auto ui = static_cast<std::size_t>(idx);
    const auto& xs = ts.stations[ui];
    const auto& ys = ts.elevations[ui];
    CHECK_INDEX(station_idx >= 0 && station_idx < static_cast<int>(xs.size()));
    const auto si = static_cast<std::size_t>(station_idx);
    if (station)
        *station = xs[si];
    if (elevation)
        *elevation = ys[si];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_transect_clear_stations(SWMM_Engine engine, int idx) {
    CHECK_HANDLE(engine);
    auto& ts = to_engine(engine)->context().transects;
    CHECK_INDEX(idx >= 0 && idx < ts.count());
    const auto ui = static_cast<std::size_t>(idx);
    ts.stations[ui].clear();
    ts.elevations[ui].clear();
    openswmm::input::rebuild_transect_sections(to_engine(engine)->context(), idx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_transect_rename(SWMM_Engine engine, int idx, const char* new_id) {
    CHECK_HANDLE(engine);
    if (!new_id || new_id[0] == '\0')
        return SWMM_ERR_BADPARAM;
    auto& ctx = to_engine(engine)->context();
    auto& ts = ctx.transects;
    CHECK_INDEX(idx >= 0 && idx < ts.count());
    const auto ui = static_cast<std::size_t>(idx);

    // Same-name (case-sensitive) is a no-op.
    if (ts.names[ui] == new_id)
        return SWMM_OK;

    // Case-insensitive collision check against every other slot.
    const std::string newName(new_id);
    for (std::size_t i = 0; i < ts.names.size(); ++i) {
        if (i == ui)
            continue;
        if (openswmm::ieq(ts.names[i], newName))
            return SWMM_ERR_BADPARAM;
    }

    const std::string prev = ts.names[ui];
    ts.names[ui] = newName;

    // As a street's, a transect is referenced by name after parsing: IRREGULAR links keep it in
    // links.pump_curve_name, which the writer saves and the section rebuild and roughness lookups
    // match. The section table the open built for it is matched by name too, by
    // swmm_link_set_xsect and swmm_transect_delete (#350).
    for (std::size_t i = 0; i < ctx.links.pump_curve_name.size(); ++i) {
        if (ctx.links.xsect_shape[i] == openswmm::XsectShape::IRREGULAR &&
            openswmm::ieq(ctx.links.pump_curve_name[i], prev))
            ctx.links.pump_curve_name[i] = newName;
    }
    if (ui < ctx.transect_tables.size() && ctx.transect_tables[ui].name == prev)
        ctx.transect_tables[ui].name = newName;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_transect_remove(SWMM_Engine engine, int idx) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    // Out-of-range is a no-op SWMM_OK (mirrors pattern mutation API).
    if (idx < 0 || idx >= ctx.transects.count())
        return SWMM_OK;
    // A transect a conduit draws stays: the conduit would name a missing transect, and the saved
    // model would not open (#350). An unused one goes as swmm_transect_delete removes it.
    if (!openswmm::edit::analyze_transect_impact(ctx, idx).entries.empty())
        return SWMM_ERR_DEPENDENCY;
    openswmm::edit::delete_transect(ctx, idx);
    return SWMM_OK;
}

// ============================================================================
// Streets
// ============================================================================

SWMM_ENGINE_API int swmm_street_add(SWMM_Engine engine, const char* id) {
    CHECK_HANDLE(engine);
    if (!id)
        return SWMM_ERR_BADPARAM;

    auto& ctx = to_engine(engine)->context();
    auto& st = ctx.streets;

    // The SWMM 5 GUI's new street (Uproject.pas DefStreet), which legacy street_readParams
    // accepts: a street no one edits is written as a row that opens again (benchmarks #10).
    st.names.push_back(id);
    st.t_crown.push_back(30.0);
    st.h_curb.push_back(0.5);
    st.sx.push_back(2.0);
    st.n_road.push_back(0.016);
    st.gutter_depres.push_back(0.0);
    st.gutter_width.push_back(0.0);
    st.sides.push_back(2);
    st.back_width.push_back(0.0);
    st.back_slope.push_back(0.0);
    st.back_n.push_back(0.0);

    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_street_rename(SWMM_Engine engine, int idx, const char* new_id) {
    CHECK_HANDLE(engine);
    if (!new_id || new_id[0] == '\0')
        return SWMM_ERR_BADPARAM;
    auto& ctx = to_engine(engine)->context();
    auto& st = ctx.streets;
    CHECK_INDEX(idx >= 0 && idx < st.count());
    const auto ui = static_cast<std::size_t>(idx);

    // Same-name (case-sensitive) is a no-op.
    if (st.names[ui] == new_id)
        return SWMM_OK;

    // Streets have no NameIndex — lookups are linear ieq scans — so do the
    // collision check the same way.
    const std::string newName(new_id);
    for (std::size_t i = 0; i < st.names.size(); ++i) {
        if (i == ui)
            continue;
        if (openswmm::ieq(st.names[i], newName))
            return SWMM_ERR_BADPARAM;
    }

    const std::string prev = st.names[ui];
    st.names[ui] = newName;

    // Unlike the other four, a street IS referenced by name after parsing:
    // STREET_XSECT links keep it in links.pump_curve_name (that field is
    // overloaded for named cross-section references). InpWriter emits it as
    // [XSECTIONS] Geom1 and swmm_link_get_xsect resolves the street back by
    // name, so skipping this fixup would write a dangling reference.
    for (std::size_t i = 0; i < ctx.links.pump_curve_name.size(); ++i) {
        if (i < ctx.links.xsect_shape.size() &&
            ctx.links.xsect_shape[i] != openswmm::XsectShape::STREET_XSECT)
            continue;
        if (openswmm::ieq(ctx.links.pump_curve_name[i], prev))
            ctx.links.pump_curve_name[i] = newName;
    }

    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_street_set_params(SWMM_Engine engine, int idx, double t_crown,
                                           double h_curb, double sx, double n_road,
                                           double gutter_depres, double gutter_width, int sides,
                                           double back_width, double back_slope, double back_n) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.streets.count());
    const auto ui = static_cast<std::size_t>(idx);

    ctx.streets.t_crown[ui] = t_crown;
    ctx.streets.h_curb[ui] = h_curb;
    ctx.streets.sx[ui] = sx;
    ctx.streets.n_road[ui] = n_road;
    ctx.streets.gutter_depres[ui] = gutter_depres;
    ctx.streets.gutter_width[ui] = gutter_width;
    ctx.streets.sides[ui] = sides;
    ctx.streets.back_width[ui] = back_width;
    ctx.streets.back_slope[ui] = back_slope;
    ctx.streets.back_n[ui] = back_n;
    // An opened model's STREET conduits take the new section at once (#319).
    openswmm::input::rebuild_street_sections(ctx, idx);

    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_street_count(SWMM_Engine engine) {
    if (!engine)
        return -1;
    return to_engine(engine)->context().streets.count();
}

SWMM_ENGINE_API int swmm_street_index(SWMM_Engine engine, const char* id) {
    if (!engine || !id)
        return -1;
    // Case-insensitive (legacy hash.c parity)
    const auto& names = to_engine(engine)->context().streets.names;
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (openswmm::ieq(names[i], id))
            return static_cast<int>(i);
    }
    return -1;
}

SWMM_ENGINE_API const char* swmm_street_id(SWMM_Engine engine, int idx) {
    if (!engine)
        return nullptr;
    const auto& names = to_engine(engine)->context().streets.names;
    if (idx < 0 || idx >= static_cast<int>(names.size()))
        return nullptr;
    return names[static_cast<std::size_t>(idx)].c_str();
}

SWMM_ENGINE_API int swmm_street_get_params(SWMM_Engine engine, int idx, double* t_crown,
                                           double* h_curb, double* sx, double* n_road,
                                           double* gutter_depres, double* gutter_width, int* sides,
                                           double* back_width, double* back_slope, double* back_n) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.streets.count());
    const auto ui = static_cast<std::size_t>(idx);

    if (t_crown)
        *t_crown = ctx.streets.t_crown[ui];
    if (h_curb)
        *h_curb = ctx.streets.h_curb[ui];
    if (sx)
        *sx = ctx.streets.sx[ui];
    if (n_road)
        *n_road = ctx.streets.n_road[ui];
    if (gutter_depres)
        *gutter_depres = ctx.streets.gutter_depres[ui];
    if (gutter_width)
        *gutter_width = ctx.streets.gutter_width[ui];
    if (sides)
        *sides = ctx.streets.sides[ui];
    if (back_width)
        *back_width = ctx.streets.back_width[ui];
    if (back_slope)
        *back_slope = ctx.streets.back_slope[ui];
    if (back_n)
        *back_n = ctx.streets.back_n[ui];

    return SWMM_OK;
}

// ============================================================================
// Inlets
// ============================================================================

SWMM_ENGINE_API int swmm_inlet_add(SWMM_Engine engine, const char* id, const char* type) {
    CHECK_HANDLE(engine);
    if (!id || !type)
        return SWMM_ERR_BADPARAM;

    // The SWMM 5 GUI's new design of each type, which legacy inlet_readDesignParams accepts: a
    // design no one edits is written as rows that open again (benchmarks #10). A CUSTOM design
    // names a curve, which has no default.
    auto& inl = to_engine(engine)->context().inlets;
    const auto u = static_cast<std::size_t>(inl.add_row(id, type));
    const bool grate = openswmm::ieq(type, "GRATE") || openswmm::ieq(type, "DROP_GRATE");
    const bool curb = openswmm::ieq(type, "CURB") || openswmm::ieq(type, "DROP_CURB");
    const bool combo = openswmm::ieq(type, "COMBO");
    if (grate || combo) {
        inl.length[u] = 2.0;
        inl.width[u] = 2.0;
        inl.grate_type[u] = "P_BAR-50";
        inl.open_area[u] = 0.8;
    }
    if (curb || combo) {
        inl.curb_length[u] = 2.0;
        inl.curb_height[u] = 0.5;
    }
    if (openswmm::ieq(type, "SLOTTED")) {
        inl.length[u] = 2.0;
        inl.width[u] = 0.2;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_inlet_rename(SWMM_Engine engine, int idx, const char* new_id) {
    CHECK_HANDLE(engine);
    if (!new_id || new_id[0] == '\0')
        return SWMM_ERR_BADPARAM;
    auto& inl = to_engine(engine)->context().inlets;
    CHECK_INDEX(idx >= 0 && idx < inl.count());
    const auto ui = static_cast<std::size_t>(idx);

    if (inl.names[ui] == new_id)
        return SWMM_OK;

    // No NameIndex for inlets — swmm_inlet_index scans with ieq, so the
    // collision check must match.
    const std::string newName(new_id);
    for (std::size_t i = 0; i < inl.names.size(); ++i) {
        if (i == ui)
            continue;
        if (openswmm::ieq(inl.names[i], newName))
            return SWMM_ERR_BADPARAM;
    }

    inl.names[ui] = newName;
    // [INLET_USAGE] rows hold inlet_usages.design_index, not a name string, so
    // there is nothing further to fix up.
    return SWMM_OK;
}

namespace {
// A curb-opening design keeps its length/height in its own columns, so the
// legacy 5-arg convenience API maps length/width onto them for CURB and
// DROP_CURB and onto the grate/slot columns for everything else.
/**
 * @brief Recognize exact persisted curb-only inlet design tokens.
 *
 * @param[in] ctx Borrowed coherent inlet design columns.
 * @param[in] ui Valid zero-based inlet design slot, unchecked.
 * @return True for CURB or DROP_CURB; COMBO is false here.
 */
bool inlet_is_curb(const openswmm::SimulationContext& ctx, std::size_t ui) {
    const std::string& t = ctx.inlets.inlet_type[ui];
    return t == "CURB" || t == "DROP_CURB";
}
} // namespace

SWMM_ENGINE_API int swmm_inlet_set_params(SWMM_Engine engine, int idx, double length, double width,
                                          const char* grate_type, double open_area,
                                          double splash_veloc) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.inlets.count());
    const auto ui = static_cast<std::size_t>(idx);

    if (inlet_is_curb(ctx, ui)) {
        ctx.inlets.curb_length[ui] = length;
        ctx.inlets.curb_height[ui] = width;
    } else {
        ctx.inlets.length[ui] = length;
        ctx.inlets.width[ui] = width;
    }
    ctx.inlets.grate_type[ui] = grate_type ? grate_type : "";
    ctx.inlets.open_area[ui] = open_area;
    ctx.inlets.splash_veloc[ui] = splash_veloc;

    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_inlet_count(SWMM_Engine engine) {
    if (!engine)
        return -1;
    return to_engine(engine)->context().inlets.count();
}

SWMM_ENGINE_API int swmm_inlet_index(SWMM_Engine engine, const char* id) {
    if (!engine || !id)
        return -1;
    // Case-insensitive (legacy hash.c parity)
    const auto& names = to_engine(engine)->context().inlets.names;
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (openswmm::ieq(names[i], id))
            return static_cast<int>(i);
    }
    return -1;
}

SWMM_ENGINE_API const char* swmm_inlet_id(SWMM_Engine engine, int idx) {
    if (!engine)
        return nullptr;
    const auto& names = to_engine(engine)->context().inlets.names;
    if (idx < 0 || idx >= static_cast<int>(names.size()))
        return nullptr;
    return names[static_cast<std::size_t>(idx)].c_str();
}

namespace {
// Copy a std::string into a caller buffer, NUL-terminated and truncated to
// buflen (mirrors swmm_transect_get_comments). Returns SWMM_ERR_BADPARAM for a
// null/empty buffer.
/**
 * @brief Copy optional text output with silent byte truncation and a terminator.
 *
 * @param[in] s Borrowed source, no overlap with destination.
 * @param[out] buf Writable buflen-byte destination.
 * @param[in] buflen Positive capacity including NUL.
 * @return SWMM_OK after copy, BADPARAM for NULL/nonpositive buffer; no writes on refusal.
 */
int copy_str(const std::string& s, char* buf, int buflen) {
    if (!buf || buflen <= 0)
        return SWMM_ERR_BADPARAM;
    const std::size_t n = std::min(s.size(), static_cast<std::size_t>(buflen - 1));
    std::memcpy(buf, s.data(), n);
    buf[n] = '\0';
    return SWMM_OK;
}
} // namespace

SWMM_ENGINE_API int swmm_inlet_get_params(SWMM_Engine engine, int idx, double* length,
                                          double* width, char* grate_type, int grate_buflen,
                                          double* open_area, double* splash_veloc) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.inlets.count());
    const auto ui = static_cast<std::size_t>(idx);
    const bool curb = inlet_is_curb(ctx, ui);
    if (length)
        *length = curb ? ctx.inlets.curb_length[ui] : ctx.inlets.length[ui];
    if (width)
        *width = curb ? ctx.inlets.curb_height[ui] : ctx.inlets.width[ui];
    if (open_area)
        *open_area = ctx.inlets.open_area[ui];
    if (splash_veloc)
        *splash_veloc = ctx.inlets.splash_veloc[ui];
    if (grate_type) {
        const int rc = copy_str(ctx.inlets.grate_type[ui], grate_type, grate_buflen);
        if (rc != SWMM_OK)
            return rc;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_inlet_get_type(SWMM_Engine engine, int idx, char* buf, int buflen) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.inlets.count());
    return copy_str(ctx.inlets.inlet_type[static_cast<std::size_t>(idx)], buf, buflen);
}

// ============================================================================
// Full inlet-design surface + inlet usage rows (2026-09-05)
// ============================================================================

namespace {

// SWMM_InletType order (== legacy InletTypeWords, with COMBO in slot 2).
const char* const kInletTypeWords[] = {"GRATE",      "CURB",      "COMBO", "SLOTTED",
                                       "DROP_GRATE", "DROP_CURB", "CUSTOM"};
// SWMM_GrateType order (== legacy GrateTypeWords).
const char* const kGrateTypeWords[] = {"P_BAR-50",    "P_BAR-50x100", "P_BAR-30",   "CURVED_VANE",
                                       "TILT_BAR-45", "TILT_BAR-30",  "RETICULINE", "GENERIC"};

/**
 * @brief Find the first ASCII-insensitive token in a borrowed word catalogue.
 *
 * @param[in] words Readable n-pointer span of non-NULL NUL-terminated words; NULL allowed only when
 *     n<=0.
 * @param[in] n Catalogue length; <=0 returns -1.
 * @param[in] w Borrowed token compared with ieq.
 * @return First zero-based matching index, otherwise -1.
 */
int word_index(const char* const* words, int n, const std::string& w) {
    for (int i = 0; i < n; ++i)
        if (openswmm::ieq(words[i], w))
            return i;
    return -1;
}

/**
 * @brief Test whether a public inlet kind includes grate capture.
 *
 * @param[in] type Public inlet type; unknown ordinals return false.
 * @return True for GRATE, DROP_GRATE or COMBO.
 */
bool is_grate_kind(int type) {
    return type == SWMM_INLET_GRATE || type == SWMM_INLET_DROP_GRATE || type == SWMM_INLET_COMBO;
}
/**
 * @brief Test whether a public inlet kind includes curb capture.
 *
 * @param[in] type Public inlet type; unknown ordinals return false.
 * @return True for CURB, DROP_CURB or COMBO.
 */
bool is_curb_kind(int type) {
    return type == SWMM_INLET_CURB || type == SWMM_INLET_DROP_CURB || type == SWMM_INLET_COMBO;
}

} // namespace

SWMM_ENGINE_API int swmm_inlet_get_design(SWMM_Engine engine, int idx, SWMM_InletDesign* out) {
    CHECK_HANDLE(engine);
    if (!out)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.inlets.count());
    const auto ui = static_cast<std::size_t>(idx);
    const auto& I = ctx.inlets;

    *out = SWMM_InletDesign{};
    out->type = word_index(kInletTypeWords, 7, I.inlet_type[ui]);
    if (out->type < 0)
        out->type = SWMM_INLET_GRATE;

    if (is_grate_kind(out->type)) {
        out->grate_length = I.length[ui];
        out->grate_width = I.width[ui];
    } else if (out->type == SWMM_INLET_SLOTTED) {
        out->slot_length = I.length[ui];
        out->slot_width = I.width[ui];
    }
    out->grate_type = word_index(kGrateTypeWords, 8, I.grate_type[ui]);
    if (out->grate_type < 0)
        out->grate_type = SWMM_GRATE_P_BAR_50;
    out->open_area = I.open_area[ui];
    out->splash_veloc = I.splash_veloc[ui];

    if (is_curb_kind(out->type)) {
        out->curb_length = I.curb_length[ui];
        out->curb_height = I.curb_height[ui];
    }
    out->throat = I.curb_throat[ui];

    copy_str(I.curve_id[ui], out->curve_id, static_cast<int>(sizeof(out->curve_id)));
    out->curve_kind = I.curve_kind[ui];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_inlet_validate_design(SWMM_Engine engine, const SWMM_InletDesign* design,
                                               SWMM_InletDesign* normalized) {
    CHECK_HANDLE(engine);
    if (!design)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    if (design->type < 0 || design->type > SWMM_INLET_CUSTOM)
        return SWMM_ERR_BADPARAM;

    // --- validate only the fields the type actually uses ---
    if (is_grate_kind(design->type)) {
        if (design->grate_length <= 0.0 || design->grate_width <= 0.0)
            return SWMM_ERR_BADPARAM;
        if (design->grate_type < 0 || design->grate_type > SWMM_GRATE_GENERIC)
            return SWMM_ERR_BADPARAM;
        if (design->grate_type == SWMM_GRATE_GENERIC &&
            (design->open_area <= 0.0 || design->open_area > 1.0))
            return SWMM_ERR_BADPARAM;
        if (design->splash_veloc < 0.0)
            return SWMM_ERR_BADPARAM;
    }
    if (is_curb_kind(design->type)) {
        if (design->curb_length <= 0.0 || design->curb_height <= 0.0)
            return SWMM_ERR_BADPARAM;
        if (design->throat < SWMM_THROAT_HORIZONTAL || design->throat > SWMM_THROAT_VERTICAL)
            return SWMM_ERR_BADPARAM;
    }
    if (design->type == SWMM_INLET_SLOTTED &&
        (design->slot_length <= 0.0 || design->slot_width <= 0.0))
        return SWMM_ERR_BADPARAM;
    // CUSTOM: the legacy [INLETS] grammar carries no kind token, so the curve's
    // own table type is the authority and PostParseResolver re-derives the kind
    // on load. Resolve it here as well when the curve already exists, so a
    // programmatically built model is complete without a reparse, and reject a
    // kind that contradicts the curve.
    int custom_curve_index = -1;
    int custom_curve_kind = SWMM_INLET_CURVE_NONE;
    if (design->type == SWMM_INLET_CUSTOM) {
        if (design->curve_id[0] == '\0')
            return SWMM_ERR_BADPARAM;
        if (design->curve_kind < SWMM_INLET_CURVE_NONE ||
            design->curve_kind > SWMM_INLET_CURVE_RATING)
            return SWMM_ERR_BADPARAM;
        custom_curve_kind = design->curve_kind;
        custom_curve_index = ctx.find_curve(design->curve_id);
        if (custom_curve_index >= 0) {
            const openswmm::TableType tt =
                ctx.tables[static_cast<std::size_t>(custom_curve_index)].type;
            const int actual = (tt == openswmm::TableType::CURVE_DIVERSION)
                                   ? SWMM_INLET_CURVE_DIVERSION
                               : (tt == openswmm::TableType::CURVE_RATING) ? SWMM_INLET_CURVE_RATING
                                                                           : SWMM_INLET_CURVE_NONE;
            if (actual == SWMM_INLET_CURVE_NONE)
                return SWMM_ERR_BADPARAM;
            if (custom_curve_kind != SWMM_INLET_CURVE_NONE && custom_curve_kind != actual)
                return SWMM_ERR_BADPARAM;
            custom_curve_kind = actual;
        }
    }

    SWMM_InletDesign result{};
    result.type = design->type;
    result.throat = SWMM_THROAT_VERTICAL;
    if (is_grate_kind(design->type)) {
        result.grate_length = design->grate_length;
        result.grate_width = design->grate_width;
        result.grate_type = design->grate_type;
        result.open_area = design->open_area;
        result.splash_veloc = design->splash_veloc;
    }
    if (is_curb_kind(design->type)) {
        result.curb_length = design->curb_length;
        result.curb_height = design->curb_height;
        result.throat = design->throat;
    }
    if (design->type == SWMM_INLET_SLOTTED) {
        result.slot_length = design->slot_length;
        result.slot_width = design->slot_width;
    }
    if (design->type == SWMM_INLET_CUSTOM) {
        copy_str(design->curve_id, result.curve_id, sizeof(result.curve_id));
        result.curve_kind = custom_curve_kind;
    }
    if (normalized)
        *normalized = result;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_inlet_set_design(SWMM_Engine engine, int idx,
                                          const SWMM_InletDesign* design) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.inlets.count());
    SWMM_InletDesign normalized{};
    const int rc = swmm_inlet_validate_design(engine, design, &normalized);
    if (rc != SWMM_OK)
        return rc;
    design = &normalized;
    const int custom_curve_index =
        design->type == SWMM_INLET_CUSTOM ? ctx.find_curve(design->curve_id) : -1;
    const int custom_curve_kind = design->curve_kind;

    const auto ui = static_cast<std::size_t>(idx);
    auto& I = ctx.inlets;
    I.inlet_type[ui] = kInletTypeWords[design->type];

    if (is_grate_kind(design->type)) {
        I.length[ui] = design->grate_length;
        I.width[ui] = design->grate_width;
        I.grate_type[ui] = kGrateTypeWords[design->grate_type];
        I.open_area[ui] = design->open_area;
        I.splash_veloc[ui] = design->splash_veloc;
    } else if (design->type == SWMM_INLET_SLOTTED) {
        I.length[ui] = design->slot_length;
        I.width[ui] = design->slot_width;
        I.grate_type[ui].clear();
        I.open_area[ui] = 0.0;
        I.splash_veloc[ui] = 0.0;
    } else {
        I.length[ui] = 0.0;
        I.width[ui] = 0.0;
        I.grate_type[ui].clear();
        I.open_area[ui] = 0.0;
        I.splash_veloc[ui] = 0.0;
    }

    if (is_curb_kind(design->type)) {
        I.curb_length[ui] = design->curb_length;
        I.curb_height[ui] = design->curb_height;
        I.curb_throat[ui] = design->throat;
    } else {
        I.curb_length[ui] = 0.0;
        I.curb_height[ui] = 0.0;
        I.curb_throat[ui] = SWMM_THROAT_VERTICAL;
    }

    if (design->type == SWMM_INLET_CUSTOM) {
        I.curve_id[ui] = design->curve_id;
        I.curve_index[ui] = custom_curve_index; // -1 until PostParseResolver
        I.curve_kind[ui] = custom_curve_kind;
    } else {
        I.curve_id[ui].clear();
        I.curve_index[ui] = -1;
        I.curve_kind[ui] = SWMM_INLET_CURVE_NONE;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_inlet_get_comment(SWMM_Engine engine, int idx, char* buf, int buflen) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.inlets.count());
    return copy_str(ctx.inlets.comments[static_cast<std::size_t>(idx)], buf, buflen);
}

SWMM_ENGINE_API int swmm_inlet_set_comment(SWMM_Engine engine, int idx, const char* text) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.inlets.count());
    ctx.inlets.comments[static_cast<std::size_t>(idx)] = text ? text : "";
    return SWMM_OK;
}

// ---------------------------------------------------------------------------
// Inlet usage rows
// ---------------------------------------------------------------------------

SWMM_ENGINE_API int swmm_inlet_usage_count(SWMM_Engine engine) {
    if (!engine)
        return -1;
    return to_engine(engine)->context().inlet_usages.count();
}

SWMM_ENGINE_API int swmm_inlet_usage_find_link(SWMM_Engine engine, int link_idx) {
    if (!engine)
        return -1;
    return to_engine(engine)->context().inlet_usages.find_by_link(link_idx);
}

SWMM_ENGINE_API int swmm_inlet_usage_find_node(SWMM_Engine engine, int node_idx) {
    if (!engine)
        return -1;
    return to_engine(engine)->context().inlet_usages.find_by_node_host(node_idx);
}

SWMM_ENGINE_API int swmm_inlet_usage_get(SWMM_Engine engine, int usage_idx, SWMM_InletUsage* out) {
    CHECK_HANDLE(engine);
    if (!out)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(usage_idx >= 0 && usage_idx < ctx.inlet_usages.count());
    const auto ur = static_cast<std::size_t>(usage_idx);
    const auto& U = ctx.inlet_usages;

    const bool node_host = U.node_host[ur] >= 0;
    out->host_kind = node_host ? SWMM_INLET_HOST_NODE : SWMM_INLET_HOST_LINK;
    out->host_idx = node_host ? U.node_host[ur] : U.link_index[ur];
    out->design_idx = U.design_index[ur];
    out->capture_node_idx = U.node_index[ur];
    out->num_inlets = U.num_inlets[ur];
    out->pct_clogged = U.pct_clogged[ur];
    out->flow_limit = U.flow_limit[ur];
    out->local_depress = U.local_depress[ur];
    out->local_width = U.local_width[ur];
    out->placement = U.placement[ur];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_inlet_usage_validate(SWMM_Engine engine, const SWMM_InletUsage* usage) {
    CHECK_HANDLE(engine);
    if (!usage)
        return SWMM_ERR_BADPARAM;
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);

    const bool node_host = (usage->host_kind == SWMM_INLET_HOST_NODE);
    if (usage->host_kind != SWMM_INLET_HOST_LINK && !node_host)
        return SWMM_ERR_BADPARAM;

    if (node_host) {
        CHECK_INDEX(usage->host_idx >= 0 && usage->host_idx < ctx.n_nodes());
        const auto uh = static_cast<std::size_t>(usage->host_idx);
        // Only a node already promoted to an inlet junction may host a row.
        if (uh >= ctx.nodes.is_inlet.size() || !ctx.nodes.is_inlet[uh])
            return SWMM_ERR_BADPARAM;
    } else {
        CHECK_INDEX(usage->host_idx >= 0 && usage->host_idx < ctx.n_links());
        if (ctx.links.type[static_cast<std::size_t>(usage->host_idx)] !=
            openswmm::LinkType::CONDUIT)
            return SWMM_ERR_BADPARAM;
    }
    CHECK_INDEX(usage->design_idx >= 0 && usage->design_idx < ctx.inlets.count());
    CHECK_INDEX(usage->capture_node_idx >= 0 && usage->capture_node_idx < ctx.n_nodes());
    if (node_host && usage->capture_node_idx == usage->host_idx)
        return SWMM_ERR_BADPARAM;
    if (ctx.nodes.is_virtual[static_cast<std::size_t>(usage->capture_node_idx)])
        return SWMM_ERR_BADPARAM;
    if (usage->num_inlets < 1)
        return SWMM_ERR_BADPARAM;
    if (!std::isfinite(usage->pct_clogged) || !std::isfinite(usage->flow_limit) ||
        !std::isfinite(usage->local_depress) || !std::isfinite(usage->local_width))
        return SWMM_ERR_BADPARAM;
    if (usage->pct_clogged < 0.0 || usage->pct_clogged > 99.0)
        return SWMM_ERR_BADPARAM;
    if (usage->flow_limit < 0.0 || usage->local_depress < 0.0 || usage->local_width < 0.0)
        return SWMM_ERR_BADPARAM;
    if (usage->placement < SWMM_INLET_AUTOMATIC || usage->placement > SWMM_INLET_ON_SAG)
        return SWMM_ERR_BADPARAM;

    // Legacy inlet_validate shape rule (inlet.c:498-505).
    const int host_link = openswmm::edit::ij_host_conduit(ctx, node_host ? 1 : 0, usage->host_idx);
    if (!openswmm::edit::ij_usage_shape_ok(ctx, usage->design_idx, host_link))
        return openswmm::ERR_INLET_USAGE_SHAPE;

    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_inlet_usage_set(SWMM_Engine engine, const SWMM_InletUsage* usage,
                                         int* usage_idx) {
    const int status = swmm_inlet_usage_validate(engine, usage);
    if (status != SWMM_OK)
        return status;
    auto& ctx = to_engine(engine)->context();
    const bool node_host = usage->host_kind == SWMM_INLET_HOST_NODE;

    // At most one row per host: replace in place, else append.
    int row = node_host ? ctx.inlet_usages.find_by_node_host(usage->host_idx)
                        : ctx.inlet_usages.find_by_link(usage->host_idx);
    if (row < 0) {
        row = ctx.inlet_usages.add_row(node_host ? -1 : usage->host_idx,
                                       node_host ? usage->host_idx : -1, usage->design_idx,
                                       usage->capture_node_idx);
    }
    const auto ur = static_cast<std::size_t>(row);
    auto& U = ctx.inlet_usages;
    U.design_index[ur] = usage->design_idx;
    U.node_index[ur] = usage->capture_node_idx;
    U.num_inlets[ur] = usage->num_inlets;
    U.placement[ur] = usage->placement;
    U.pct_clogged[ur] = usage->pct_clogged;
    U.flow_limit[ur] = usage->flow_limit;
    U.local_depress[ur] = usage->local_depress;
    U.local_width[ur] = usage->local_width;
    U.pending_design_name[ur].clear();
    U.pending_capture_name[ur].clear();
    if (usage_idx)
        *usage_idx = row;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_inlet_usage_remove(SWMM_Engine engine, int usage_idx) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    CHECK_INDEX(usage_idx >= 0 && usage_idx < ctx.inlet_usages.count());
    ctx.inlet_usages.erase_row(usage_idx);
    return SWMM_OK;
}

// ============================================================================
// LID controls
// ============================================================================

namespace {
// LID type codes match legacy SWMM 5 2-letter codes used by the .inp parser
// (HydrologyHandler [LID_CONTROLS]). Index = openswmm_infrastructure.h type
// enum (0 = BIO_CELL, 1 = RAIN_GARDEN, ...).
/**
 * @brief Translate a public LID type ordinal to its static authoring code.
 *
 * @param[in] type Ordinal0..8 for BC/RG/GR/IT/PP/RB/RD/VS/NODE.
 * @return Static code string or empty text outside range; never free.
 */
inline const char* lid_type_code(int type) {
    static const char* codes[] = {"BC", "RG", "GR", "IT", "PP", "RB", "RD", "VS", "NODE"};
    if (type < 0 || type >= static_cast<int>(sizeof(codes) / sizeof(codes[0])))
        return "";
    return codes[type];
}
// Inverse of lid_type_code: 2-letter code string -> type enum int, or -1 if
// unrecognised.
/**
 * @brief Translate an exact uppercase LID authoring code.
 *
 * @param[in] code Borrowed BC/RG/GR/IT/PP/RB/RD/VS/NODE token; no case folding.
 * @return Public0..8 type ordinal, otherwise -1.
 */
inline int lid_type_from_code(const std::string& code) {
    static const char* codes[] = {"BC", "RG", "GR", "IT", "PP", "RB", "RD", "VS", "NODE"};
    for (int i = 0; i < static_cast<int>(sizeof(codes) / sizeof(codes[0])); ++i)
        if (code == codes[i])
            return i;
    return -1;
}
} // namespace

SWMM_ENGINE_API int swmm_lid_add(SWMM_Engine engine, const char* id, int type) {
    CHECK_HANDLE(engine);
    if (!id)
        return SWMM_ERR_BADPARAM;

    auto& ctx = to_engine(engine)->context();
    if (ctx.state != openswmm::EngineState::BUILDING && ctx.state != openswmm::EngineState::OPENED)
        return SWMM_ERR_LIFECYCLE;
    // Reject duplicates (case-insensitive) BEFORE touching the backing store;
    // an unguarded NameIndex::add would throw across the C ABI.
    if (ctx.lid_names.find(id) >= 0)
        return SWMM_ERR_BADPARAM;

    if (type < 0 || type > 8 || id[0] == '\0')
        return SWMM_ERR_BADPARAM;
    auto& lid = ctx.lid_controls;
    lid.node_layers.resize(lid.names.size() + 1);
    lid.names.push_back(id);
    lid.lid_type.push_back(lid_type_code(type));
    lid.surface.push_back({});
    lid.soil.push_back({});
    lid.pavement.push_back({});
    lid.storage.push_back({});
    lid.drain.push_back({});
    lid.drainmat.push_back({});
    lid.removals.push_back({});

    ctx.lid_names.add(id);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_lid_rename(SWMM_Engine engine, int idx, const char* new_id) {
    CHECK_HANDLE(engine);
    if (!new_id || new_id[0] == '\0')
        return SWMM_ERR_BADPARAM;
    auto& ctx = to_engine(engine)->context();
    if (ctx.state != openswmm::EngineState::BUILDING && ctx.state != openswmm::EngineState::OPENED)
        return SWMM_ERR_LIFECYCLE;
    CHECK_INDEX(idx >= 0 && idx < ctx.lid_controls.count());

    // Both stores are read: lid_controls.names backs swmm_lid_id and the
    // [LID_CONTROLS] writer, the NameIndex backs swmm_lid_index and the
    // [LID_USAGE] writer. NameIndex::rename arbitrates the collision.
    if (!ctx.lid_names.rename(idx, new_id))
        return SWMM_ERR_BADPARAM;
    ctx.lid_controls.names[static_cast<std::size_t>(idx)] = new_id;

    // lid_usage rows carry lid_index, not a name string — nothing else to fix.
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_lid_validate_type(SWMM_Engine engine, int idx, int type) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    auto& controls = ctx.lid_controls;
    CHECK_INDEX(idx >= 0 && idx < controls.count());
    const char* code = lid_type_code(type);
    if (!*code)
        return SWMM_ERR_BADPARAM;
    if (controls.lid_type[idx] == code)
        return SWMM_OK;

    const auto& usages = ctx.lid_usage.lid_index;
    const auto& storages = ctx.node_subtypes.storages.lid;
    const auto& laws = ctx.reactions.lid_laws;
    if (std::find(usages.begin(), usages.end(), idx) != usages.end() ||
        std::any_of(storages.begin(), storages.end(),
                    [idx](const auto& s) { return s.control == idx; }) ||
        ctx.reactions.lid_enabled(idx) ||
        std::any_of(laws.begin(), laws.end(),
                    [idx](const auto& law) { return law.control == idx; }) ||
        (idx < static_cast<int>(controls.node_layers.size()) && !controls.node_layers[idx].empty()))
        return SWMM_ERR_BADPARAM;

    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_lid_set_type(SWMM_Engine engine, int idx, int type) {
    const int result = swmm_lid_validate_type(engine, idx, type);
    if (result != SWMM_OK)
        return result;
    to_engine(engine)->context().lid_controls.lid_type[idx] = lid_type_code(type);
    return SWMM_OK;
}

static double* lid_extra(openswmm::LidControlStore& rows, int idx, int field) {
    switch (field) {
    case SWMM_LID_SURFACE_VEGETATION:
        return &rows.surface[idx][1];
    case SWMM_LID_SURFACE_SIDE_SLOPE:
        return &rows.surface[idx][4];
    case SWMM_LID_SOIL_SUCTION:
        return &rows.soil[idx][6];
    case SWMM_LID_STORAGE_CLOGGING:
        return &rows.storage[idx][3];
    case SWMM_LID_DRAIN_DELAY:
        return &rows.drain[idx][3];
    case SWMM_LID_DRAIN_OPEN:
        return &rows.drain[idx][4];
    case SWMM_LID_DRAIN_CLOSE:
        return &rows.drain[idx][5];
    case SWMM_LID_STORAGE_COVERED:
        return &rows.storage[idx][4];
    default:
        return nullptr;
    }
}
SWMM_ENGINE_API int swmm_lid_get_extra(SWMM_Engine engine, int idx, int field, double* value) {
    CHECK_HANDLE(engine);
    auto& rows = to_engine(engine)->context().lid_controls;
    CHECK_INDEX(idx >= 0 && idx < rows.count());
    const auto* stored = lid_extra(rows, idx, field);
    if (!stored || !value)
        return SWMM_ERR_BADPARAM;
    *value = *stored;
    return SWMM_OK;
}
SWMM_ENGINE_API int swmm_lid_set_extra(SWMM_Engine engine, int idx, int field, double value) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.lid_controls.count());
    auto* stored = lid_extra(ctx.lid_controls, idx, field);
    if (!stored || ctx.lid_controls.lid_type[idx] == "NODE" || !std::isfinite(value) || value < 0 ||
        (field == SWMM_LID_SURFACE_VEGETATION && value >= 1) ||
        (field == SWMM_LID_STORAGE_COVERED && value != 0 && value != 1))
        return SWMM_ERR_BADPARAM;
    const double previous = *stored;
    *stored = value;
    if (std::any_of(ctx.node_subtypes.storages.lid.begin(), ctx.node_subtypes.storages.lid.end(),
                    [idx](const auto& cfg) { return cfg.control == idx; }) &&
        !openswmm::lidnode::validateStack(openswmm::lidnode::layers(ctx, idx)).empty()) {
        *stored = previous;
        return SWMM_ERR_BADPARAM;
    }
    openswmm::lidnode::sync(ctx, idx);
    return SWMM_OK;
}
SWMM_ENGINE_API const char* swmm_lid_get_drain_curve(SWMM_Engine engine, int idx) {
    if (!engine)
        return nullptr;
    const auto& rows = to_engine(engine)->context().lid_controls;
    if (idx < 0 || idx >= rows.count())
        return nullptr;
    return idx < static_cast<int>(rows.drain_curve.size()) ? rows.drain_curve[idx].c_str() : "";
}

// The surface/soil/storage layer parameters seed per-unit LID state at
// start() (soil moisture from wilting point/porosity, storage depth from the
// initial saturation), so mid-run mutation has no single correct meaning —
// they are pre-start-only (SWMM_ERR_LIFECYCLE while running). The drain
// parameters are pure flux coefficients evaluated each step against current
// head, so swmm_lid_set_drain is callable mid-run and refreshes the LID
// solver's per-unit parameter cache.

SWMM_ENGINE_API int swmm_lid_set_surface(SWMM_Engine engine, int idx, double storage,
                                         double roughness, double slope) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    if (ctx.state != openswmm::EngineState::BUILDING && ctx.state != openswmm::EngineState::OPENED)
        return SWMM_ERR_LIFECYCLE;
    CHECK_INDEX(idx >= 0 && idx < ctx.lid_controls.count());
    if (ctx.lid_controls.lid_type[idx] == "NODE")
        return SWMM_ERR_BADPARAM;
    if (storage < 0.0 || roughness < 0.0 || slope < 0.0)
        return SWMM_ERR_BADPARAM;
    // SURFACE layer: [0]=StorHt, [1]=VegVolFrac, [2]=Roughness, [3]=SurfSlope
    auto& p = ctx.lid_controls.surface[static_cast<std::size_t>(idx)];
    const auto previous = p;
    p[0] = storage;
    p[2] = roughness;
    p[3] = slope;
    if (std::any_of(ctx.node_subtypes.storages.lid.begin(), ctx.node_subtypes.storages.lid.end(),
                    [idx](const auto& cfg) { return cfg.control == idx; })) {
        if (!openswmm::lidnode::validateStack(openswmm::lidnode::layers(ctx, idx)).empty()) {
            p = previous;
            return SWMM_ERR_BADPARAM;
        }
    }
    openswmm::lidnode::sync(ctx, idx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_lid_set_soil(SWMM_Engine engine, int idx, double thick, double porosity,
                                      double fc, double wp, double ksat, double kslope) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    if (ctx.state != openswmm::EngineState::BUILDING && ctx.state != openswmm::EngineState::OPENED)
        return SWMM_ERR_LIFECYCLE;
    CHECK_INDEX(idx >= 0 && idx < ctx.lid_controls.count());
    if (ctx.lid_controls.lid_type[idx] == "NODE")
        return SWMM_ERR_BADPARAM;
    if (thick < 0.0 || porosity <= 0.0 || porosity > 1.0 || fc < 0.0 || fc >= porosity ||
        wp < 0.0 || wp >= fc || ksat < 0.0)
        return SWMM_ERR_BADPARAM;
    // SOIL layer: [0]=Thick, [1]=Poros, [2]=FC, [3]=WP, [4]=Ksat, [5]=Kslope
    auto& p = ctx.lid_controls.soil[static_cast<std::size_t>(idx)];
    const auto previous = p;
    p[0] = thick;
    p[1] = porosity;
    p[2] = fc;
    p[3] = wp;
    p[4] = ksat;
    p[5] = kslope;
    if (std::any_of(ctx.node_subtypes.storages.lid.begin(), ctx.node_subtypes.storages.lid.end(),
                    [idx](const auto& cfg) { return cfg.control == idx; })) {
        if (!openswmm::lidnode::validateStack(openswmm::lidnode::layers(ctx, idx)).empty()) {
            p = previous;
            return SWMM_ERR_BADPARAM;
        }
    }
    openswmm::lidnode::sync(ctx, idx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_lid_set_storage(SWMM_Engine engine, int idx, double thick,
                                         double void_frac, double ksat) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    if (ctx.state != openswmm::EngineState::BUILDING && ctx.state != openswmm::EngineState::OPENED)
        return SWMM_ERR_LIFECYCLE;
    CHECK_INDEX(idx >= 0 && idx < ctx.lid_controls.count());
    if (ctx.lid_controls.lid_type[idx] == "NODE")
        return SWMM_ERR_BADPARAM;
    if (thick < 0.0 || void_frac <= 0.0 || ksat < 0.0)
        return SWMM_ERR_BADPARAM;
    // STORAGE layer: [0]=Thick, [1]=VoidRatio, [2]=Ksat
    auto& p = ctx.lid_controls.storage[static_cast<std::size_t>(idx)];
    const auto previous = p;
    p[0] = thick;
    p[1] = void_frac;
    p[2] = ksat;
    if (std::any_of(ctx.node_subtypes.storages.lid.begin(), ctx.node_subtypes.storages.lid.end(),
                    [idx](const auto& cfg) { return cfg.control == idx; })) {
        if (!openswmm::lidnode::validateStack(openswmm::lidnode::layers(ctx, idx)).empty()) {
            p = previous;
            return SWMM_ERR_BADPARAM;
        }
    }
    openswmm::lidnode::sync(ctx, idx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_lid_set_drain(SWMM_Engine engine, int idx, double coeff, double expon,
                                       double offset) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.lid_controls.count());
    if (ctx.lid_controls.lid_type[idx] == "NODE")
        return SWMM_ERR_BADPARAM;
    if (coeff < 0.0 || expon < 0.0 || offset < 0.0)
        return SWMM_ERR_BADPARAM;
    // DRAIN layer: [0]=Coeff, [1]=Expon, [2]=Offset
    auto& p = ctx.lid_controls.drain[static_cast<std::size_t>(idx)];
    p[0] = coeff;
    p[1] = expon;
    p[2] = offset;
    // The step loop reads the LID solver's per-unit copies; refresh them so a
    // mid-run edit takes effect on the next step (no-op before start()).
    to_engine(engine)->refreshLIDDrainParams();
    return SWMM_OK;
}

// Multispecies Phase 2 open item O2: LID underdrain REMOVALS by constituent.
// A constituent below the pollutant count is a pollutant; pollutant count + m
// is reaction species m (the surface-species convention of swmm_buildup_*).
// Pollutants live in lid_controls.removals (by index), species in
// removals_by_name (by name, as the file holds them) and, once resolved, in
// the species store's lid_rmvl.
SWMM_ENGINE_API int swmm_lid_get_removal(SWMM_Engine engine, int idx, int constituent,
                                         double* percent) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.lid_controls.count());
    if (!percent)
        return SWMM_ERR_BADPARAM;
    const int np = ctx.n_pollutants();
    const int nm = ctx.reactions.configured ? ctx.reactions.n_species() : 0;
    CHECK_INDEX(constituent >= 0 && constituent < np + nm);
    const auto ui = static_cast<std::size_t>(idx);
    *percent = 0.0;
    if (constituent < np) {
        if (ui < ctx.lid_controls.removals.size())
            for (const auto& pr : ctx.lid_controls.removals[ui])
                if (pr.first == constituent)
                    *percent = pr.second * 100.0;
    } else {
        const auto& name = ctx.reactions.species_name[static_cast<std::size_t>(constituent - np)];
        if (ui < ctx.lid_controls.removals_by_name.size())
            for (const auto& pr : ctx.lid_controls.removals_by_name[ui])
                if (openswmm::ieq(pr.first, name))
                    *percent = pr.second * 100.0;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_lid_set_removal(SWMM_Engine engine, int idx, int constituent,
                                         double percent) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    if (ctx.state != openswmm::EngineState::BUILDING && ctx.state != openswmm::EngineState::OPENED)
        return SWMM_ERR_LIFECYCLE;
    CHECK_INDEX(idx >= 0 && idx < ctx.lid_controls.count());
    if (ctx.lid_controls.lid_type[idx] == "NODE")
        return SWMM_ERR_BADPARAM;
    if (!(percent >= 0.0 && percent <= 100.0))
        return SWMM_ERR_BADPARAM;
    const int np = ctx.n_pollutants();
    const int nm = ctx.reactions.configured ? ctx.reactions.n_species() : 0;
    CHECK_INDEX(constituent >= 0 && constituent < np + nm);
    const auto ui = static_cast<std::size_t>(idx);
    const double frac = percent / 100.0;
    if (constituent < np) {
        auto& all = ctx.lid_controls.removals;
        if (all.size() <= ui)
            all.resize(ui + 1);
        auto& rows = all[ui];
        bool found = false;
        for (auto it = rows.begin(); it != rows.end(); ++it)
            if (it->first == constituent) {
                if (frac == 0.0)
                    rows.erase(it);
                else
                    it->second = frac;
                found = true;
                break;
            }
        if (!found && frac != 0.0)
            rows.push_back({constituent, frac});
    } else {
        const int m = constituent - np;
        const auto& name = ctx.reactions.species_name[static_cast<std::size_t>(m)];
        auto& all = ctx.lid_controls.removals_by_name;
        if (all.size() <= ui)
            all.resize(ui + 1);
        auto& rows = all[ui];
        bool found = false;
        for (auto it = rows.begin(); it != rows.end(); ++it)
            if (openswmm::ieq(it->first, name)) {
                if (frac == 0.0)
                    rows.erase(it);
                else
                    it->second = frac;
                found = true;
                break;
            }
        if (!found && frac != 0.0)
            rows.push_back({name, frac});
        auto& rm = ctx.reactions.surface.lid_rmvl;
        const auto k = ui * static_cast<std::size_t>(nm) + static_cast<std::size_t>(m);
        if (rm.size() ==
            static_cast<std::size_t>(ctx.lid_controls.count()) * static_cast<std::size_t>(nm))
            rm[k] = frac;
    }
    return SWMM_OK;
}

static int set_pavement(SWMM_Engine engine, int idx, double thick, double void_ratio,
                        double frac_imperv, double ksat, double clog_factor, double regen_days,
                        const double* regen_degree) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    if (ctx.state != openswmm::EngineState::BUILDING && ctx.state != openswmm::EngineState::OPENED)
        return SWMM_ERR_LIFECYCLE;
    CHECK_INDEX(idx >= 0 && idx < ctx.lid_controls.count());
    if (ctx.lid_controls.lid_type[idx] == "NODE")
        return SWMM_ERR_BADPARAM;
    if (thick < 0.0 || void_ratio < 0.0 || frac_imperv < 0.0 || frac_imperv > 1.0 || ksat < 0.0 ||
        clog_factor < 0.0 || regen_days < 0.0 ||
        (regen_degree && !(*regen_degree >= 0.0 && *regen_degree <= 1.0)))
        return SWMM_ERR_BADPARAM;
    auto& p = ctx.lid_controls.pavement[static_cast<std::size_t>(idx)];
    const auto previous = p;
    p[0] = thick;
    p[1] = void_ratio;
    p[2] = frac_imperv;
    p[3] = ksat;
    p[4] = clog_factor;
    p[5] = regen_days;
    if (regen_degree)
        p[6] = *regen_degree;
    if (std::any_of(ctx.node_subtypes.storages.lid.begin(), ctx.node_subtypes.storages.lid.end(),
                    [idx](const auto& cfg) { return cfg.control == idx; })) {
        if (!openswmm::lidnode::validateStack(openswmm::lidnode::layers(ctx, idx)).empty()) {
            p = previous;
            return SWMM_ERR_BADPARAM;
        }
    }
    openswmm::lidnode::sync(ctx, idx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_lid_set_pavement(SWMM_Engine engine, int idx, double thick,
                                          double void_ratio, double frac_imperv, double ksat,
                                          double clog_factor, double regen_days) {
    return set_pavement(engine, idx, thick, void_ratio, frac_imperv, ksat, clog_factor, regen_days,
                        nullptr);
}

SWMM_ENGINE_API int swmm_lid_set_pavement_ex(SWMM_Engine engine, int idx, double thick,
                                             double void_ratio, double frac_imperv, double ksat,
                                             double clog_factor, double regen_days,
                                             double regen_degree) {
    return set_pavement(engine, idx, thick, void_ratio, frac_imperv, ksat, clog_factor, regen_days,
                        &regen_degree);
}

SWMM_ENGINE_API int swmm_lid_set_drainmat(SWMM_Engine engine, int idx, double thick,
                                          double void_frac, double roughness) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    if (ctx.state != openswmm::EngineState::BUILDING && ctx.state != openswmm::EngineState::OPENED)
        return SWMM_ERR_LIFECYCLE;
    CHECK_INDEX(idx >= 0 && idx < ctx.lid_controls.count());
    if (ctx.lid_controls.lid_type[idx] == "NODE")
        return SWMM_ERR_BADPARAM;
    if (thick < 0.0 || void_frac < 0.0 || void_frac > 1.0 || roughness < 0.0)
        return SWMM_ERR_BADPARAM;
    // DRAINMAT layer: [0]=Thick, [1]=VoidRatio, [2]=Roughness
    auto& p = ctx.lid_controls.drainmat[static_cast<std::size_t>(idx)];
    p[0] = thick;
    p[1] = void_frac;
    p[2] = roughness;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_lid_count(SWMM_Engine engine) {
    if (!engine)
        return -1;
    return to_engine(engine)->context().lid_controls.count();
}

SWMM_ENGINE_API int swmm_lid_index(SWMM_Engine engine, const char* id) {
    if (!engine || !id)
        return -1;
    // Route through the registry (case-insensitive, legacy hash.c parity)
    // instead of scanning lid_controls.names, which could disagree with it.
    return to_engine(engine)->context().lid_names.find(id);
}

SWMM_ENGINE_API const char* swmm_lid_id(SWMM_Engine engine, int idx) {
    if (!engine)
        return nullptr;
    const auto& names = to_engine(engine)->context().lid_controls.names;
    if (idx < 0 || idx >= static_cast<int>(names.size()))
        return nullptr;
    return names[static_cast<std::size_t>(idx)].c_str();
}

// ----------------------------------------------------------------------------
// LID getters (inverse of the add/set_* layer writers) — let the GUI load an
// existing LID control. Layer indices match the set_* writers above:
//   SURFACE [0]=storage [2]=roughness [3]=slope
//   SOIL    [0]=thick [1]=poros [2]=fc [3]=wp [4]=ksat [5]=kslope
//   STORAGE [0]=thick [1]=void_frac [2]=ksat
//   DRAIN   [0]=coeff [1]=expon [2]=offset
// ----------------------------------------------------------------------------

SWMM_ENGINE_API int swmm_lid_get_type(SWMM_Engine engine, int idx, int* type) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.lid_controls.count());
    if (type)
        *type = lid_type_from_code(ctx.lid_controls.lid_type[static_cast<std::size_t>(idx)]);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_lid_get_surface(SWMM_Engine engine, int idx, double* storage,
                                         double* roughness, double* slope) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.lid_controls.count());
    const auto& p = ctx.lid_controls.surface[static_cast<std::size_t>(idx)];
    if (storage)
        *storage = p[0];
    if (roughness)
        *roughness = p[2];
    if (slope)
        *slope = p[3];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_lid_get_soil(SWMM_Engine engine, int idx, double* thick, double* porosity,
                                      double* fc, double* wp, double* ksat, double* kslope) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.lid_controls.count());
    const auto& p = ctx.lid_controls.soil[static_cast<std::size_t>(idx)];
    if (thick)
        *thick = p[0];
    if (porosity)
        *porosity = p[1];
    if (fc)
        *fc = p[2];
    if (wp)
        *wp = p[3];
    if (ksat)
        *ksat = p[4];
    if (kslope)
        *kslope = p[5];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_lid_get_storage(SWMM_Engine engine, int idx, double* thick,
                                         double* void_frac, double* ksat) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.lid_controls.count());
    const auto& p = ctx.lid_controls.storage[static_cast<std::size_t>(idx)];
    if (thick)
        *thick = p[0];
    if (void_frac)
        *void_frac = p[1];
    if (ksat)
        *ksat = p[2];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_lid_get_drain(SWMM_Engine engine, int idx, double* coeff, double* expon,
                                       double* offset) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.lid_controls.count());
    const auto& p = ctx.lid_controls.drain[static_cast<std::size_t>(idx)];
    if (coeff)
        *coeff = p[0];
    if (expon)
        *expon = p[1];
    if (offset)
        *offset = p[2];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_lid_get_pavement(SWMM_Engine engine, int idx, double* thick,
                                          double* void_ratio, double* frac_imperv, double* ksat,
                                          double* clog_factor, double* regen_days) {
    return swmm_lid_get_pavement_ex(engine, idx, thick, void_ratio, frac_imperv, ksat, clog_factor,
                                    regen_days, nullptr);
}

SWMM_ENGINE_API int swmm_lid_get_pavement_ex(SWMM_Engine engine, int idx, double* thick,
                                             double* void_ratio, double* frac_imperv, double* ksat,
                                             double* clog_factor, double* regen_days,
                                             double* regen_degree) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.lid_controls.count());
    const auto& p = ctx.lid_controls.pavement[static_cast<std::size_t>(idx)];
    if (thick)
        *thick = p[0];
    if (void_ratio)
        *void_ratio = p[1];
    if (frac_imperv)
        *frac_imperv = p[2];
    if (ksat)
        *ksat = p[3];
    if (clog_factor)
        *clog_factor = p[4];
    if (regen_days)
        *regen_days = p[5];
    if (regen_degree)
        *regen_degree = p[6];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_lid_get_drainmat(SWMM_Engine engine, int idx, double* thick,
                                          double* void_frac, double* roughness) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.lid_controls.count());
    const auto& p = ctx.lid_controls.drainmat[static_cast<std::size_t>(idx)];
    if (thick)
        *thick = p[0];
    if (void_frac)
        *void_frac = p[1];
    if (roughness)
        *roughness = p[2];
    return SWMM_OK;
}

// ============================================================================
// LID usage (assign LID to subcatchment)
// ============================================================================

SWMM_ENGINE_API int swmm_lid_usage_add(SWMM_Engine engine, int subcatch_idx, int lid_idx,
                                       int number, double area, double width, double init_sat,
                                       double from_imperv) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(subcatch_idx >= 0 && subcatch_idx < ctx.n_subcatches());
    CHECK_INDEX(lid_idx >= 0 && lid_idx < ctx.lid_controls.count());
    if (ctx.lid_controls.lid_type[lid_idx] == "NODE")
        return SWMM_ERR_BADPARAM;
    auto& u = ctx.lid_usage;
    u.subcatch_index.push_back(subcatch_idx);
    u.lid_index.push_back(lid_idx);
    u.number.push_back(number);
    u.area.push_back(area);
    u.width.push_back(width);
    u.init_sat.push_back(init_sat);
    u.from_imperv.push_back(from_imperv);
    u.to_perv.push_back(0);
    u.rpt_file.emplace_back();
    u.drain_to.emplace_back();
    u.from_perv.push_back(0.0);
    u.resize_wb(u.count()); // keep water-balance vectors sized to the config rows
    return SWMM_OK;
}

// Total number of LID usage rows across all subcatchments. To enumerate the
// usages on one subcatchment, iterate [0, count) and filter on the
// subcatch_idx returned by swmm_lid_usage_get (mirrors how ext-inflows are
// filtered per node).
SWMM_ENGINE_API int swmm_lid_usage_count(SWMM_Engine engine) {
    if (!engine)
        return -1;
    return to_engine(engine)->context().lid_usage.count();
}

// Read one LID usage row by global index. Any out-param may be null.
SWMM_ENGINE_API int swmm_lid_usage_get(SWMM_Engine engine, int usage_idx, int* subcatch_idx,
                                       int* lid_idx, int* number, double* area, double* width,
                                       double* init_sat, double* from_imperv, int* to_perv,
                                       double* from_perv) {
    CHECK_HANDLE(engine);
    const auto& u = to_engine(engine)->context().lid_usage;
    CHECK_INDEX(usage_idx >= 0 && usage_idx < u.count());
    auto ui = static_cast<std::size_t>(usage_idx);
    if (subcatch_idx)
        *subcatch_idx = u.subcatch_index[ui];
    if (lid_idx)
        *lid_idx = u.lid_index[ui];
    if (number)
        *number = u.number[ui];
    if (area)
        *area = u.area[ui];
    if (width)
        *width = u.width[ui];
    if (init_sat)
        *init_sat = u.init_sat[ui];
    if (from_imperv)
        *from_imperv = u.from_imperv[ui];
    if (to_perv)
        *to_perv = u.to_perv[ui];
    if (from_perv)
        *from_perv = u.from_perv[ui];
    return SWMM_OK;
}

// Remove one LID usage row by global index (erases the row from every parallel
// vector in lockstep). Indices of later rows shift down by one.
SWMM_ENGINE_API int swmm_lid_usage_remove(SWMM_Engine engine, int usage_idx) {
    CHECK_HANDLE(engine);
    auto& u = to_engine(engine)->context().lid_usage;
    CHECK_INDEX(usage_idx >= 0 && usage_idx < u.count());
    auto ui = static_cast<std::ptrdiff_t>(usage_idx);
    u.subcatch_index.erase(u.subcatch_index.begin() + ui);
    u.lid_index.erase(u.lid_index.begin() + ui);
    u.number.erase(u.number.begin() + ui);
    u.area.erase(u.area.begin() + ui);
    u.width.erase(u.width.begin() + ui);
    u.init_sat.erase(u.init_sat.begin() + ui);
    u.from_imperv.erase(u.from_imperv.begin() + ui);
    u.to_perv.erase(u.to_perv.begin() + ui);
    u.rpt_file.erase(u.rpt_file.begin() + ui);
    u.drain_to.erase(u.drain_to.begin() + ui);
    u.from_perv.erase(u.from_perv.begin() + ui);
    u.resize_wb(u.count());
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_lid_usage_get_record(SWMM_Engine engine, int row,
                                              SWMM_LidUsageRecord* out) {
    CHECK_HANDLE(engine);
    if (!out)
        return SWMM_ERR_BADPARAM;
    const auto& u = to_engine(engine)->context().lid_usage;
    CHECK_INDEX(row >= 0 && row < u.count());
    const int status = swmm_lid_usage_get(engine, row, &out->subcatch_idx, &out->control_idx,
                                          &out->number, &out->area, &out->width, &out->init_sat,
                                          &out->from_imperv, &out->to_perv, &out->from_perv);
    if (status != SWMM_OK)
        return status;
    out->report_file = u.rpt_file[row].original.c_str();
    out->report_file_resolved = u.rpt_file[row].absolute.c_str();
    out->drain_to = u.drain_to[row].c_str();
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_lid_usage_validate_record(SWMM_Engine engine,
                                                   const SWMM_LidUsageRecord* row) {
    CHECK_HANDLE(engine);
    if (!row)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    CHECK_INDEX(row->subcatch_idx >= 0 && row->subcatch_idx < ctx.n_subcatches());
    CHECK_INDEX(row->control_idx >= 0 && row->control_idx < ctx.lid_controls.count());
    if (ctx.lid_controls.lid_type[row->control_idx] == "NODE")
        return SWMM_ERR_BADPARAM;
    for (double value : {row->area, row->width, row->init_sat, row->from_imperv, row->from_perv})
        if (!std::isfinite(value))
            return SWMM_ERR_BADPARAM;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_lid_usage_replace_subcatch(SWMM_Engine engine, int subcatch_idx,
                                                    const SWMM_LidUsageRecord* rows, int count) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    CHECK_INDEX(subcatch_idx >= 0 && subcatch_idx < ctx.n_subcatches());
    if (count < 0 || (count > 0 && !rows))
        return SWMM_ERR_BADPARAM;
    for (int i = 0; i < count; ++i) {
        if (rows[i].subcatch_idx != subcatch_idx)
            return SWMM_ERR_BADPARAM;
        const int status = swmm_lid_usage_validate_record(engine, &rows[i]);
        if (status != SWMM_OK)
            return status;
    }
    // Build separately: even strings borrowed from the current store stay live until publication.
    auto next = ctx.lid_usage;
    int position = next.count();
    for (int i = next.count() - 1; i >= 0; --i) {
        if (next.subcatch_index[i] != subcatch_idx)
            continue;
        position = i;
        const auto erase = [i](auto& v) {
            if (i < static_cast<int>(v.size()))
                v.erase(v.begin() + i);
        };
        erase(next.subcatch_index);
        erase(next.lid_index);
        erase(next.number);
        erase(next.area);
        erase(next.width);
        erase(next.init_sat);
        erase(next.from_imperv);
        erase(next.to_perv);
        erase(next.rpt_file);
        erase(next.drain_to);
        erase(next.from_perv);
        erase(next.wb_inflow);
        erase(next.wb_evap);
        erase(next.wb_infil);
        erase(next.wb_surf_flow);
        erase(next.wb_drain_flow);
        erase(next.wb_init_vol);
        erase(next.wb_final_vol);
    }
    for (auto* v : {&next.wb_inflow, &next.wb_evap, &next.wb_infil, &next.wb_surf_flow,
                    &next.wb_drain_flow, &next.wb_init_vol, &next.wb_final_vol})
        v->resize(next.count(), 0.0);
    for (int i = 0; i < count; ++i) {
        const auto& r = rows[i];
        const auto insert = [at = position + i](auto& v, auto value) {
            v.insert(v.begin() + at, std::move(value));
        };
        openswmm::FilePathPair path;
        path.original = r.report_file ? r.report_file : "";
        path.absolute = r.report_file_resolved ? r.report_file_resolved : "";
        insert(next.subcatch_index, subcatch_idx);
        insert(next.lid_index, r.control_idx);
        insert(next.number, r.number);
        insert(next.area, r.area);
        insert(next.width, r.width);
        insert(next.init_sat, r.init_sat);
        insert(next.from_imperv, r.from_imperv);
        insert(next.to_perv, r.to_perv);
        insert(next.rpt_file, std::move(path));
        insert(next.drain_to,
               std::string(r.drain_to && std::string(r.drain_to) != "*" ? r.drain_to : ""));
        insert(next.from_perv, r.from_perv);
        for (auto* v : {&next.wb_inflow, &next.wb_evap, &next.wb_infil, &next.wb_surf_flow,
                        &next.wb_drain_flow, &next.wb_init_vol, &next.wb_final_vol})
            insert(*v, 0.0);
    }
    ctx.lid_usage = std::move(next);
    return SWMM_OK;
}

} /* extern "C" */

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
 * @file      openswmm_tables_impl.cpp
 * @brief     C API implementation — tables (time series, curves) and patterns.
 *
 * @see include/openswmm/engine/openswmm_tables.h
 * @ingroup engine_api
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "openswmm_api_common.hpp"
#include "../edit/ObjectDeleter.hpp"
#include "../edit/UnitsChange.hpp"
#include "../../../include/openswmm/engine/openswmm_tables.h"
#include "StringCase.hpp"
#include "../hydraulics/XSectBoundary.hpp"
#include "../input/PostParseResolver.hpp"
#include <cmath>
#include <vector>
#include "openswmm/engine/openswmm_model.h"
#ifdef OPENSWMM_HAS_2D
#include "../2d/SurfaceRouter2D.hpp"
#endif

namespace {

// Visit every pattern-name reference site with @p fn(std::string& slot).
// Centralised so remove (clear matching) and rename (rewrite matching)
// share one walk and stay in sync with the data layout.
/**
 * @brief Visit selected authored pattern-name references in deterministic store order.
 *
 * Visits external inflow, four DWF, aquifer upper evaporation and evaporation-recovery names,
 * including empty strings. Does not cover numeric pattern slots or every component extension; no
 * automatic rebinding/validation. Callback exceptions leave a visited prefix changed.
 *
 * @param[in,out] ctx Borrowed coherent context; reference strings may be mutated by fn.
 * @param[in] fn Synchronous callable receiving mutable string references; must not resize visited
 *     stores.
 */
template <class F> void for_each_pattern_name_ref(openswmm::SimulationContext& ctx, F&& fn) {
    for (auto& s : ctx.ext_inflows.pattern_name)
        fn(s);
    for (auto& s : ctx.dwf_inflows.pat1)
        fn(s);
    for (auto& s : ctx.dwf_inflows.pat2)
        fn(s);
    for (auto& s : ctx.dwf_inflows.pat3)
        fn(s);
    for (auto& s : ctx.dwf_inflows.pat4)
        fn(s);
    for (auto& s : ctx.aquifers.upper_evap_pat)
        fn(s);
    fn(ctx.options.evap_recovery_pat);
}

// Visit every name-based reference to a timeseries (@p timeseries true) or to
// a curve (false) with @p fn(std::string& slot). Most table references are
// indices that follow a rename by themselves; these name copies are what the
// .inp writer and deferred resolution read, so a rename must rewrite them.
template <class F>
/**
 * @brief Visit selected authored curve or time-series reference strings.
 *
 * Visits applicable outfall names, climate/gage/inflow/snow series or storage/divider/link/inlet
 * curves, plus compiled2D boundary names. Does not cover every process-component or
 * deferred/numeric reference. Callback exceptions can leave partial renaming; no binding refresh
 * occurs here.
 *
 * @param[in,out] eng Borrowed engine with aligned outfall type/name vectors and live optional2D
 *     router.
 * @param[in] timeseries True selects time-series references, false curve references.
 * @param[in] fn Synchronous callable receiving mutable string references; must not resize visited
 *     stores.
 */
void for_each_table_name_ref(openswmm::SWMMEngine& eng, bool timeseries, F&& fn) {
    auto& ctx = eng.context();
    using openswmm::OutfallType;
    auto& O = ctx.node_subtypes.outfalls;
    for (int r = 0; r < O.count(); ++r) {
        const auto ur = static_cast<std::size_t>(r);
        if (ur >= O.param_name.size())
            break;
        const bool ts = O.bc_type[ur] == OutfallType::TIMESERIES;
        const bool tidal = O.bc_type[ur] == OutfallType::TIDAL;
        if ((timeseries && ts) || (!timeseries && tidal))
            fn(O.param_name[ur]);
    }
    if (timeseries) {
        for (auto& s : ctx.gages.ts_name)
            fn(s);
        for (auto& s : ctx.ext_inflows.ts_name)
            fn(s);
        fn(ctx.options.evap_ts_name);
        fn(ctx.options.temp_ts_name);
        fn(ctx.options.humidity_ts_name);
        fn(ctx.snowpacks.config.shortwave.series);
        fn(ctx.snowpacks.config.longwave.series);
    } else {
        for (auto& s : ctx.node_subtypes.storages.curve_name)
            fn(s);
        for (auto& s : ctx.node_subtypes.dividers.curve_name)
            fn(s);
        for (auto& s : ctx.links.pump_curve_name)
            fn(s);
        for (auto& s : ctx.inlets.curve_id)
            fn(s);
    }
#ifdef OPENSWMM_HAS_2D
    auto& b = eng.surfaceRouter2D().boundary();
    if (timeseries) {
        b.edge_bc_tseries_name.edit(fn);
        b.edge_bc_flow_tseries_name.edit(fn);
    } else {
        b.edge_bc_rating_curve_name.edit(fn);
    }
#endif
}

} // namespace

extern "C" {

// ============================================================================
// Identity
// ============================================================================

SWMM_ENGINE_API int swmm_table_count(SWMM_Engine engine) {
    if (!engine)
        return -1;
    return to_engine(engine)->context().n_tables();
}

SWMM_ENGINE_API int swmm_table_index(SWMM_Engine engine, const char* id) {
    if (!engine || !id)
        return -1;
    // No kind context here: timeseries searched first, then curves (a curve
    // and a timeseries may share a name, matching legacy's separate tables).
    return to_engine(engine)->context().find_table_any(id);
}

SWMM_ENGINE_API const char* swmm_table_id(SWMM_Engine engine, int idx) {
    if (!engine)
        return nullptr;
    const auto& ctx = to_engine(engine)->context();
    if (idx < 0 || idx >= ctx.n_tables())
        return nullptr;
    return ctx.tables[idx].id.c_str();
}

SWMM_ENGINE_API int swmm_table_get_type(SWMM_Engine engine, int idx, int* type) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_tables());
    if (!type)
        return SWMM_ERR_BADPARAM;
    *type = static_cast<int>(ctx.tables[idx].type);
    return SWMM_OK;
}

// ============================================================================
// Creation (BUILDING or OPENED — table refs resolve by name at initialize())
// ============================================================================

SWMM_ENGINE_API int swmm_timeseries_add(SWMM_Engine engine, const char* id) {
    CHECK_HANDLE(engine);
    if (!id)
        return SWMM_ERR_BADPARAM;

    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);

    // Duplicate check is kind-scoped: a curve may share the name (legacy
    // keeps TSERIES and CURVE in separate hash tables).
    if (ctx.find_timeseries(id) >= 0)
        return SWMM_ERR_BADPARAM;

    ctx.tables.add(id, openswmm::TableType::TIMESERIES);

    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_curve_add(SWMM_Engine engine, const char* id, int type) {
    CHECK_HANDLE(engine);
    if (!id)
        return SWMM_ERR_BADPARAM;

    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);

    // Duplicate check is kind-scoped: a timeseries may share the name
    // (legacy keeps TSERIES and CURVE in separate hash tables).
    if (ctx.find_curve(id) >= 0)
        return SWMM_ERR_BADPARAM;

    ctx.tables.add(id, static_cast<openswmm::TableType>(type));

    return SWMM_OK;
}

// ============================================================================
// Data points
// ============================================================================

SWMM_ENGINE_API int swmm_table_add_point(SWMM_Engine engine, int idx, double x, double y) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_tables());
    auto& tbl = ctx.tables[idx];
    tbl.x.push_back(x);
    tbl.y.push_back(y);
    // The bulge column rides beside x/y on an XPOLYGON curve (TableData::bulge):
    // a plain point is a vertex with a straight segment to the next.
    if (tbl.type == openswmm::TableType::CURVE_XPOLYGON)
        tbl.bulge.push_back(0.0);
    openswmm::input::rebuild_shape_curve_sections(ctx, idx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_curve_add_vertex(SWMM_Engine engine, int idx, double x, double y,
                                          double bulge) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_tables());
    auto& tbl = ctx.tables[idx];
    if (tbl.type != openswmm::TableType::CURVE_XPOLYGON)
        return SWMM_ERR_BADPARAM;
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(bulge) || std::fabs(bulge) > 1.0)
        return SWMM_ERR_BADPARAM;
    tbl.x.push_back(x);
    tbl.y.push_back(y);
    tbl.bulge.push_back(bulge);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_curve_get_vertex(SWMM_Engine engine, int idx, int pt_idx, double* x,
                                          double* y, double* bulge) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_tables());
    const auto& tbl = ctx.tables[idx];
    CHECK_INDEX(pt_idx >= 0 && pt_idx < static_cast<int>(tbl.size()));
    const auto upt = static_cast<std::size_t>(pt_idx);
    if (x)
        *x = tbl.x[upt];
    if (y)
        *y = tbl.y[upt];
    if (bulge)
        *bulge = (tbl.type == openswmm::TableType::CURVE_XPOLYGON && upt < tbl.bulge.size())
                     ? tbl.bulge[upt]
                     : 0.0;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_curve_set_vertices(SWMM_Engine engine, int idx, const double* x,
                                            const double* y, const double* bulge, int n) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_tables());
    auto& tbl = ctx.tables[idx];
    if (tbl.type != openswmm::TableType::CURVE_XPOLYGON)
        return SWMM_ERR_BADPARAM;
    if (n < 0 || (n > 0 && (!x || !y)))
        return SWMM_ERR_BADPARAM;
    // The same check the resolver applies when the model opens, run first so a
    // bad chain leaves the curve as it was.
    std::vector<openswmm::xsboundary::BElem> elems;
    if (openswmm::xsboundary::fromArcSpec(x, y, bulge, n, elems) != 0)
        return SWMM_ERR_GEOMETRY;
    const auto un = static_cast<std::size_t>(n);
    tbl.x.assign(x, x + un);
    tbl.y.assign(y, y + un);
    if (bulge)
        tbl.bulge.assign(bulge, bulge + un);
    else
        tbl.bulge.assign(un, 0.0);
    tbl.cursor.reset();
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_table_get_point_count(SWMM_Engine engine, int idx, int* count) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_tables());
    if (count)
        *count = static_cast<int>(ctx.tables[idx].size());
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_table_get_point(SWMM_Engine engine, int idx, int pt_idx, double* x,
                                         double* y) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_tables());
    const auto& tbl = ctx.tables[idx];
    CHECK_INDEX(pt_idx >= 0 && pt_idx < static_cast<int>(tbl.size()));
    const auto upt = static_cast<std::size_t>(pt_idx);
    if (x)
        *x = tbl.x[upt];
    if (y)
        *y = tbl.y[upt];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_table_clear(SWMM_Engine engine, int idx) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_tables());
    auto& tbl = ctx.tables[idx];
    tbl.x.clear();
    tbl.y.clear();
    tbl.bulge.clear();
    tbl.cursor.reset();
    // A cleared series has no authored rows left, so no time-only rows
    // either; callers that rebuild a relative series re-declare it via
    // swmm_timeseries_set_relative_info() after re-adding points.
    tbl.n_relative = 0;
    tbl.rel_anchor = 0.0;
    openswmm::input::rebuild_shape_curve_sections(ctx, idx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_table_validate_points(SWMM_Engine engine, int idx, const double* x,
                                               const double* y, int count, int relative_count,
                                               double anchor) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_tables());
    if (count < 0 || (count && (!x || !y)) || relative_count < 0 || relative_count > count ||
        !std::isfinite(anchor) ||
        (ctx.tables[idx].type != openswmm::TableType::TIMESERIES && relative_count))
        return SWMM_ERR_BADPARAM;
    // An XPOLYGON curve is a closed chain of vertices, not a function of x.
    const bool ordered = ctx.tables[idx].type != openswmm::TableType::CURVE_XPOLYGON;
    for (int i = 0; i < count; ++i)
        if (!std::isfinite(x[i]) || !std::isfinite(y[i]) || (ordered && i && x[i] <= x[i - 1]))
            return SWMM_ERR_BADPARAM;
    return SWMM_OK;
}
SWMM_ENGINE_API int swmm_table_replace_points(SWMM_Engine engine, int idx, const double* x,
                                              const double* y, int count, int relative_count,
                                              double anchor, const char* file_token) {
    const int rc = swmm_table_validate_points(engine, idx, x, y, count, relative_count, anchor);
    if (rc != SWMM_OK)
        return rc;
    auto& table = to_engine(engine)->context().tables[idx];
    if (file_token && table.type != openswmm::TableType::TIMESERIES)
        return SWMM_ERR_BADPARAM;
    std::vector<double> xx, yy;
    if (count) {
        xx.assign(x, x + count);
        yy.assign(y, y + count);
    }
    if (file_token && swmm_file_path_set(engine, SWMM_FILE_TIMESERIES_DATA, table.id.c_str(),
                                         file_token) != SWMM_OK)
        return SWMM_ERR_BADPARAM;
    if (table.file_handle) {
        std::fclose(table.file_handle);
        table.file_handle = nullptr;
    }
    table.is_file_based = false;
    table.x.swap(xx);
    table.y.swap(yy);
    if (table.type == openswmm::TableType::CURVE_XPOLYGON)
        table.bulge.assign(static_cast<std::size_t>(count), 0.0);
    else
        table.bulge.clear();
    table.cursor.reset();
    table.first_boundary = {};
    table.last_boundary = {};
    table.cache = {};
    table.row_offsets.clear();
    table.n_relative = relative_count;
    table.rel_anchor = anchor;
    // An opened model's CUSTOM conduits drawn from a SHAPE curve take the new
    // section at once (#319).
    openswmm::input::rebuild_shape_curve_sections(to_engine(engine)->context(), idx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_timeseries_get_relative_info(SWMM_Engine engine, int idx, int* n_relative,
                                                      double* anchor) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_tables());
    const auto& tbl = ctx.tables[idx];
    if (tbl.type != openswmm::TableType::TIMESERIES)
        return SWMM_ERR_BADPARAM;
    if (n_relative)
        *n_relative = tbl.n_relative;
    if (anchor)
        *anchor = tbl.rel_anchor;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_timeseries_set_relative_info(SWMM_Engine engine, int idx, int n_relative,
                                                      double anchor) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_tables());
    auto& tbl = ctx.tables[idx];
    if (tbl.type != openswmm::TableType::TIMESERIES)
        return SWMM_ERR_BADPARAM;
    if (n_relative < 0)
        return SWMM_ERR_BADPARAM;
    tbl.n_relative = std::min(n_relative, static_cast<int>(tbl.x.size()));
    tbl.rel_anchor = anchor;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_timeseries_get_quantity(SWMM_Engine engine, int idx, int* quantity) {
    CHECK_HANDLE(engine);
    auto* eng = to_engine(engine);
    CHECK_INDEX(idx >= 0 && idx < eng->context().n_tables());
    if (!quantity)
        return SWMM_ERR_BADPARAM;
    return openswmm::edit::units::seriesQuantity(*eng, idx, *quantity);
}

// ============================================================================
// Lookup (cursor-optimized)
// ============================================================================

SWMM_ENGINE_API int swmm_table_lookup(SWMM_Engine engine, int idx, double x, double* y) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.n_tables());
    if (!y)
        return SWMM_ERR_BADPARAM;
    *y = openswmm::table_lookup_cursor(ctx.tables[idx], x);
    return SWMM_OK;
}

// ============================================================================
// Patterns
// ============================================================================

SWMM_ENGINE_API int swmm_pattern_add(SWMM_Engine engine, const char* id, int type) {
    CHECK_HANDLE(engine);
    if (!id)
        return SWMM_ERR_BADPARAM;

    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);

    ctx.patterns.add(id, type, {});
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_pattern_set_factors(SWMM_Engine engine, int idx, const double* factors,
                                             int count) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.patterns.count());
    if (!factors || count <= 0)
        return SWMM_ERR_BADPARAM;
    ctx.patterns.factors[static_cast<std::size_t>(idx)].assign(factors, factors + count);
    // Propagate the edit to the inflow solver's per-step pattern cache so a
    // mid-run change takes effect on the next step (DWF/external inflow read
    // a cached copy; groundwater-evap patterns already read ctx.patterns live).
    to_engine(engine)->inflowSolver().refreshPatterns(ctx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_pattern_count(SWMM_Engine engine) {
    if (!engine)
        return -1;
    return to_engine(engine)->context().patterns.count();
}

SWMM_ENGINE_API int swmm_pattern_index(SWMM_Engine engine, const char* id) {
    if (!engine || !id)
        return -1;
    // Case-insensitive (legacy hash.c parity)
    return to_engine(engine)->context().patterns.find(id);
}

SWMM_ENGINE_API const char* swmm_pattern_id(SWMM_Engine engine, int idx) {
    if (!engine)
        return nullptr;
    const auto& names = to_engine(engine)->context().patterns.names;
    if (idx < 0 || idx >= static_cast<int>(names.size()))
        return nullptr;
    return names[static_cast<std::size_t>(idx)].c_str();
}

SWMM_ENGINE_API int swmm_pattern_get_type(SWMM_Engine engine, int idx, int* type) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.patterns.count());
    if (!type)
        return SWMM_ERR_BADPARAM;
    *type = ctx.patterns.types[static_cast<std::size_t>(idx)];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_pattern_get_factor_count(SWMM_Engine engine, int idx, int* count) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.patterns.count());
    if (!count)
        return SWMM_ERR_BADPARAM;
    *count = static_cast<int>(ctx.patterns.factors[static_cast<std::size_t>(idx)].size());
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_pattern_get_factor(SWMM_Engine engine, int idx, int i, double* v) {
    CHECK_HANDLE(engine);
    const auto& ctx = to_engine(engine)->context();
    CHECK_INDEX(idx >= 0 && idx < ctx.patterns.count());
    const auto& f = ctx.patterns.factors[static_cast<std::size_t>(idx)];
    CHECK_INDEX(i >= 0 && i < static_cast<int>(f.size()));
    if (!v)
        return SWMM_ERR_BADPARAM;
    *v = f[static_cast<std::size_t>(i)];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_pattern_remove(SWMM_Engine engine, int idx) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    // Idempotent: silently ignore stale indices so the GUI's "delete then
    // delete again on a re-resolved-too-late button" path is safe.
    if (idx < 0 || idx >= ctx.patterns.count())
        return SWMM_OK;

    // Same code path as swmm_pattern_delete, minus the impact report.
    openswmm::edit::delete_pattern(ctx, idx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_table_rename(SWMM_Engine engine, int idx, const char* newId) {
    CHECK_HANDLE(engine);
    if (!newId || newId[0] == '\0')
        return SWMM_ERR_BADPARAM;
    auto* eng = to_engine(engine);
    auto& ctx = eng->context();
    CHECK_EDITABLE(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_tables());

    const auto u = static_cast<std::size_t>(idx);
    const bool timeseries = ctx.tables.tables[u].type == openswmm::TableType::TIMESERIES;
    const std::string next = newId;
    if (ctx.tables.tables[u].id == next)
        return SWMM_OK;

    // Kind-scoped, case-insensitive uniqueness, as swmm_timeseries_add /
    // swmm_curve_add enforce (a curve and a timeseries may share a name).
    const int clash = ctx.tables.find_by_kind(next, timeseries);
    if (clash >= 0 && clash != idx)
        return SWMM_ERR_BADPARAM;

    const std::string prev = ctx.tables.tables[u].id;
    ctx.tables.tables[u].id = next;
    ctx.tables.rebuild_index();

    for_each_table_name_ref(*eng, timeseries, [&](std::string& slot) {
        if (!slot.empty() && openswmm::ieq(slot, prev))
            slot = next;
    });
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_table_set_type(SWMM_Engine engine, int idx, int type) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.n_tables());
    const auto u = static_cast<std::size_t>(idx);
    const auto ts = openswmm::TableType::TIMESERIES;
    // Curve-to-curve only: a timeseries is a different object kind, and the
    // kind-scoped name index (find_by_kind) must stay valid.
    if (ctx.tables.tables[u].type == ts || type == static_cast<int>(ts) ||
        type < static_cast<int>(openswmm::TableType::CURVE_STORAGE) ||
        type > static_cast<int>(openswmm::TableType::CURVE_XPOLYGON))
        return SWMM_ERR_BADPARAM;
    auto& tbl = ctx.tables.tables[u];
    tbl.type = static_cast<openswmm::TableType>(type);
    // The bulge column exists only on an XPOLYGON curve, parallel to x/y.
    if (tbl.type == openswmm::TableType::CURVE_XPOLYGON) {
        if (tbl.bulge.size() != tbl.x.size())
            tbl.bulge.assign(tbl.x.size(), 0.0);
    } else {
        tbl.bulge.clear();
    }
    openswmm::input::rebuild_shape_curve_sections(ctx, idx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_pattern_rename(SWMM_Engine engine, int idx, const char* newId) {
    CHECK_HANDLE(engine);
    if (!newId || newId[0] == '\0')
        return SWMM_ERR_BADPARAM;
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    CHECK_INDEX(idx >= 0 && idx < ctx.patterns.count());

    const std::string next = newId;
    const auto u = static_cast<std::size_t>(idx);
    // Renaming to the same name is a no-op (also avoids a false collision).
    if (ctx.patterns.names[u] == next)
        return SWMM_OK;

    for (std::size_t j = 0; j < ctx.patterns.names.size(); ++j) {
        // Case-insensitive collision check (a case-respelling of this same
        // pattern is allowed; any-case match with another pattern is not).
        if (j != u && openswmm::ieq(ctx.patterns.names[j], next))
            return SWMM_ERR_BADPARAM;
    }

    const std::string prev = ctx.patterns.names[u];
    ctx.patterns.names[u] = next;

    for_each_pattern_name_ref(ctx, [&](std::string& slot) {
        if (slot == prev)
            slot = next;
    });
    return SWMM_OK;
}

} /* extern "C" */

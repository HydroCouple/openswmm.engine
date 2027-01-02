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
 * @file      ObjectDeleter.cpp
 * @brief     Implementation of object deletion and cascade analysis.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ObjectDeleter.hpp"
#include "../core/NamedObjectOverrides.hpp"
#include "../2d/data/MeshData.hpp"
#include "../quality/Treatment.hpp"
#include "../data/LinkData.hpp"
#include "../data/SoaRow.hpp"
#include "../../../include/openswmm/engine/openswmm_edit.h"

#include <algorithm>
#include <cctype>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <type_traits>
#include <sstream>
#include <string_view>
#include <vector>

namespace openswmm::edit {

// ============================================================================
// Internal helpers
// ============================================================================

// Reaction configuration stores resolved node/link indices just like inflows.
// Drop rows owned by the deleted element and shift surviving identities.
/**
 * @brief Prune and renumber reaction rows owned by one erased node/link.
 *
 * Removes matching parameter overrides, wall areas, initial seeds and node-only sources; decrements
 * surviving same-kind indices above deleted. Does not recompile reaction expressions.
 *
 * @param[in,out] ctx Caller-owned editable BUILDING/OPENED context with aligned stores. Caller
 *     enforces lifecycle/index validity; no guards or solver-cache rebuild are provided here.
 * @param[in] link True selects link-owned rows; false node-owned rows and node sources.
 * @param[in] deleted Erased zero-based element index; caller ensures aligned reaction arrays.
 */
static void erase_reaction_element(SimulationContext& ctx, bool link, int deleted) {
    auto& rx = ctx.reactions;
    rx.parameter_overrides.erase(
        std::remove_if(rx.parameter_overrides.begin(), rx.parameter_overrides.end(),
                       [&](const auto& row) { return row.link == link && row.element == deleted; }),
        rx.parameter_overrides.end());
    for (auto& row : rx.parameter_overrides)
        if (row.link == link && row.element > deleted)
            --row.element;
    rx.wall_areas.erase(
        std::remove_if(rx.wall_areas.begin(), rx.wall_areas.end(),
                       [&](const auto& r) { return r.link == link && r.element == deleted; }),
        rx.wall_areas.end());
    for (auto& r : rx.wall_areas)
        if (r.link == link && r.element > deleted)
            --r.element;
    if (!link) {
        rx.sources.erase(std::remove_if(rx.sources.begin(), rx.sources.end(),
                                        [&](const auto& row) { return row.node == deleted; }),
                         rx.sources.end());
        for (auto& row : rx.sources)
            if (row.node > deleted)
                --row.node;
    }
    for (std::size_t k = rx.init_elem_idx.size(); k-- > 0;) {
        if ((rx.init_elem_is_link[k] != 0) != link)
            continue;
        if (rx.init_elem_idx[k] > deleted)
            --rx.init_elem_idx[k];
        else if (rx.init_elem_idx[k] == deleted) {
            rx.init_elem_idx.erase(rx.init_elem_idx.begin() + k);
            rx.init_elem_is_link.erase(rx.init_elem_is_link.begin() + k);
            rx.init_elem_species.erase(rx.init_elem_species.begin() + k);
            rx.init_elem_value.erase(rx.init_elem_value.begin() + k);
        }
    }
}

// Decrement all elements > deleted_idx, leaving -1 (sentinel) alone.
/**
 * @brief Decrement surviving integer references above an erased row.
 *
 * Does not validate targets or remove entries.
 *
 * @param[in,out] refs Caller-owned integer reference vector; -1 and values <=deleted_idx remain
 *     unchanged.
 * @param[in] deleted_idx Erased zero-based index; caller has already nullified or removed equal
 *     references.
 */
static void renumber_refs(std::vector<int>& refs, int deleted_idx) {
    for (auto& r : refs) {
        if (r > deleted_idx)
            --r;
    }
}

/**
 * @brief Inverse of renumber_refs: make room for a row reinserted at inserted_idx.
 *
 * @param[in,out] refs Integer reference vector; -1 and values below inserted_idx are unchanged.
 * @param[in] inserted_idx Index the row is reinserted at.
 */
static void renumber_refs_up(std::vector<int>& refs, int inserted_idx) {
    for (auto& r : refs) {
        if (r >= inserted_idx)
            ++r;
    }
}

/**
 * @brief Remove the cell at idx from an optional per-object vector, returning it if present.
 *
 * The inverse is put_cell(v, idx, cell).
 */
template <class T> static std::optional<T> take_cell(std::vector<T>& v, int idx) {
    const auto ui = static_cast<std::size_t>(idx);
    if (ui >= v.size())
        return std::nullopt;
    std::optional<T> cell(std::move(v[ui]));
    v.erase(v.begin() + static_cast<std::ptrdiff_t>(idx));
    return cell;
}

/// Reinsert a cell taken by take_cell; does nothing when there was none.
template <class T> static void put_cell(std::vector<T>& v, int idx, const std::optional<T>& cell) {
    if (cell)
        v.insert(v.begin() + static_cast<std::ptrdiff_t>(idx), *cell);
}

/**
 * @brief Record the user-flag values moveNamedOverrides is about to drop for one object.
 *
 * Covers only user flags. Node, link and subcatchment overrides also move initial quality, heat
 * overrides and surface loadings, which their recorded deletes must record separately.
 */
static void record_user_flags(const SimulationContext& ctx, const char* type,
                              const std::string& name, DeleteRecord& record) {
    std::vector<std::pair<std::string, UserFlagValue>> values;
    for (const auto& def : ctx.user_flags.all_defs())
        if (auto value = ctx.user_flags.try_get_value(type, name, def.name))
            values.emplace_back(def.name, std::move(*value));
    if (values.empty())
        return;
    record.add({}, [type = std::string(type), name, values](SimulationContext& c) {
        for (const auto& [flag, value] : values)
            c.user_flags.set(type, name, flag, value);
    });
}

/// Rows of @p v matching @p pred with their positions, ascending: what an erase is about to remove.
template <class T, class Pred>
static std::vector<std::pair<std::size_t, T>> rows_where(const std::vector<T>& v, Pred pred) {
    std::vector<std::pair<std::size_t, T>> rows;
    for (std::size_t i = 0; i < v.size(); ++i)
        if (pred(v[i]))
            rows.emplace_back(i, v[i]);
    return rows;
}

/// Reinsert rows captured by rows_where after their erase. Ascending positions restore the
/// original order; a position past the end (the table shrank since) appends.
template <class T>
static void insert_rows(std::vector<T>& v, const std::vector<std::pair<std::size_t, T>>& rows) {
    for (const auto& [pos, row] : rows)
        v.insert(v.begin() + static_cast<std::ptrdiff_t>(std::min(pos, v.size())), row);
}

/**
 * @brief Record what moveNamedOverrides(ctx, "NODE"/"LINK", index, name, {}) is about to remove:
 *        user flags, the element's initial-quality rows (and the renumbering of later ones) and
 *        its heat override rows. Call immediately before moveNamedOverrides.
 */
static void record_element_overrides(const SimulationContext& ctx, bool link, int index,
                                     const std::string& name, DeleteRecord& record) {
    record_user_flags(ctx, link ? "LINK" : "NODE", name, record);
    const auto& iq = ctx.initial_quality;
    std::vector<std::pair<int, InitialQualityData>> iq_rows;
    for (int row = 0; row < iq.count(); ++row)
        if ((iq.is_link[static_cast<std::size_t>(row)] != 0) == link &&
            iq.elem_idx[static_cast<std::size_t>(row)] == index)
            iq_rows.emplace_back(row, soa::copy_row(iq, row));
    const auto scope = link ? HeatScope::LINK : HeatScope::NODE;
    auto heat_rows = rows_where(ctx.heat_config.overrides.rows, [&](const auto& row) {
        return row.scope == scope && (CiEqual{}(row.name, name) || row.name.empty());
    });
    record.add({}, [link, index, iq_rows, heat_rows](SimulationContext& c) {
        auto& q = c.initial_quality;
        for (int row = 0; row < q.count(); ++row) {
            const auto u = static_cast<std::size_t>(row);
            if ((q.is_link[u] != 0) == link && q.elem_idx[u] >= index)
                ++q.elem_idx[u];
        }
        for (const auto& [row, cells] : iq_rows) {
            auto copy = cells;
            soa::put_row(q, std::min(row, q.count()), std::move(copy));
        }
        insert_rows(c.heat_config.overrides.rows, heat_rows);
    });
}

/**
 * @brief Record what erase_reaction_element(ctx, link, deleted) is about to remove and renumber.
 *        Call immediately before it.
 */
static void record_reaction_element(const SimulationContext& ctx, bool link, int deleted,
                                    DeleteRecord& record) {
    const auto& rx = ctx.reactions;
    auto owned = [&](const auto& row) { return row.link == link && row.element == deleted; };
    auto overrides = rows_where(rx.parameter_overrides, owned);
    auto walls = rows_where(rx.wall_areas, owned);
    decltype(rows_where(rx.sources, owned)) sources;
    if (!link)
        sources = rows_where(rx.sources, [&](const auto& row) { return row.node == deleted; });
    std::vector<std::size_t> init_pos;
    for (std::size_t k = 0; k < rx.init_elem_idx.size(); ++k)
        if ((rx.init_elem_is_link[k] != 0) == link && rx.init_elem_idx[k] == deleted)
            init_pos.push_back(k);
    std::vector<int> init_species;
    std::vector<double> init_value;
    for (std::size_t k : init_pos) {
        init_species.push_back(rx.init_elem_species[k]);
        init_value.push_back(rx.init_elem_value[k]);
    }
    if (rx.parameter_overrides.empty() && rx.wall_areas.empty() && rx.sources.empty() &&
        rx.init_elem_idx.empty())
        return; // nothing to erase or renumber
    record.add({}, [link, deleted, overrides, walls, sources, init_pos, init_species,
                    init_value](SimulationContext& c) {
        auto& r = c.reactions;
        for (auto& row : r.parameter_overrides)
            if (row.link == link && row.element >= deleted)
                ++row.element;
        for (auto& row : r.wall_areas)
            if (row.link == link && row.element >= deleted)
                ++row.element;
        if (!link)
            for (auto& row : r.sources)
                if (row.node >= deleted)
                    ++row.node;
        for (std::size_t k = 0; k < r.init_elem_idx.size(); ++k)
            if ((r.init_elem_is_link[k] != 0) == link && r.init_elem_idx[k] >= deleted)
                ++r.init_elem_idx[k];
        insert_rows(r.parameter_overrides, overrides);
        insert_rows(r.wall_areas, walls);
        insert_rows(r.sources, sources);
        for (std::size_t j = 0; j < init_pos.size(); ++j) {
            const auto at =
                static_cast<std::ptrdiff_t>(std::min(init_pos[j], r.init_elem_idx.size()));
            r.init_elem_is_link.insert(r.init_elem_is_link.begin() + at, link ? 1 : 0);
            r.init_elem_idx.insert(r.init_elem_idx.begin() + at, deleted);
            r.init_elem_species.insert(r.init_elem_species.begin() + at, init_species[j]);
            r.init_elem_value.insert(r.init_elem_value.begin() + at, init_value[j]);
        }
    });
}

// Erase all spatial arrays for a node at idx (if they exist).
// Tags are erased by NodeData::erase_at via the index-shift path;
// no name-keyed map cleanup needed.
/**
 * @brief Erase the available node coordinate/geometry row.
 *
 * Later spatial rows shift down; does not erase the object itself or change names/references.
 *
 * @param[in,out] ctx Caller-owned editable BUILDING/OPENED context with aligned stores. Caller
 *     enforces lifecycle/index validity; no guards or solver-cache rebuild are provided here.
 * @param[in] idx Zero-based row; each individual optional spatial vector is erased only if that
 *     index is present.
 */
static void erase_node_spatial(SimulationContext& ctx, int idx) {
    const auto ui = static_cast<std::size_t>(idx);
    auto e = [&](auto& v) {
        if (ui < v.size())
            v.erase(v.begin() + static_cast<std::ptrdiff_t>(idx));
    };
    e(ctx.spatial.node_x);
    e(ctx.spatial.node_y);
    e(ctx.spatial.node_has_xy); // G-X2
    e(ctx.spatial.storage_polygon_x);
    e(ctx.spatial.storage_polygon_y);
}

/**
 * @brief Erase the available link coordinate/geometry row.
 *
 * Later spatial rows shift down; does not erase the object itself or change names/references.
 *
 * @param[in,out] ctx Caller-owned editable BUILDING/OPENED context with aligned stores. Caller
 *     enforces lifecycle/index validity; no guards or solver-cache rebuild are provided here.
 * @param[in] idx Zero-based row; each individual optional spatial vector is erased only if that
 *     index is present.
 */
static void erase_link_spatial(SimulationContext& ctx, int idx) {
    const auto ui = static_cast<std::size_t>(idx);
    auto e = [&](auto& v) {
        if (ui < v.size())
            v.erase(v.begin() + static_cast<std::ptrdiff_t>(idx));
    };
    e(ctx.spatial.link_x);
    e(ctx.spatial.link_y);
    if (ui < ctx.spatial.link_vertices_x.size())
        ctx.spatial.link_vertices_x.erase(ctx.spatial.link_vertices_x.begin() +
                                          static_cast<std::ptrdiff_t>(idx));
    if (ui < ctx.spatial.link_vertices_y.size())
        ctx.spatial.link_vertices_y.erase(ctx.spatial.link_vertices_y.begin() +
                                          static_cast<std::ptrdiff_t>(idx));
}

/**
 * @brief Erase the available subcatch coordinate/geometry row.
 *
 * Later spatial rows shift down; does not erase the object itself or change names/references.
 *
 * @param[in,out] ctx Caller-owned editable BUILDING/OPENED context with aligned stores. Caller
 *     enforces lifecycle/index validity; no guards or solver-cache rebuild are provided here.
 * @param[in] idx Zero-based row; each individual optional spatial vector is erased only if that
 *     index is present.
 */
static void erase_subcatch_spatial(SimulationContext& ctx, int idx) {
    const auto ui = static_cast<std::size_t>(idx);
    auto e = [&](auto& v) {
        if (ui < v.size())
            v.erase(v.begin() + static_cast<std::ptrdiff_t>(idx));
    };
    e(ctx.spatial.subcatch_x);
    e(ctx.spatial.subcatch_y);
    if (ui < ctx.spatial.subcatch_polygon_x.size())
        ctx.spatial.subcatch_polygon_x.erase(ctx.spatial.subcatch_polygon_x.begin() +
                                             static_cast<std::ptrdiff_t>(idx));
    if (ui < ctx.spatial.subcatch_polygon_y.size())
        ctx.spatial.subcatch_polygon_y.erase(ctx.spatial.subcatch_polygon_y.begin() +
                                             static_cast<std::ptrdiff_t>(idx));
}

/**
 * @brief Erase the available gage coordinate/geometry row.
 *
 * Later spatial rows shift down; does not erase the object itself or change names/references.
 *
 * @param[in,out] ctx Caller-owned editable BUILDING/OPENED context with aligned stores. Caller
 *     enforces lifecycle/index validity; no guards or solver-cache rebuild are provided here.
 * @param[in] idx Zero-based row; each individual optional spatial vector is erased only if that
 *     index is present.
 */
static void erase_gage_spatial(SimulationContext& ctx, int idx) {
    const auto ui = static_cast<std::size_t>(idx);
    auto e = [&](auto& v) {
        if (ui < v.size())
            v.erase(v.begin() + static_cast<std::ptrdiff_t>(idx));
    };
    e(ctx.spatial.gage_x);
    e(ctx.spatial.gage_y);
}

// Erase per-subcatch pattern arrays at idx
/**
 * @brief Erase optional subcatchment pattern bindings and cached base properties.
 *
 * Shifts n-pervious, depression-storage and infiltration pattern arrays plus base roughness/storage
 * values.
 *
 * @param[in,out] ctx Caller-owned editable BUILDING/OPENED context with aligned stores. Caller
 *     enforces lifecycle/index validity; no guards or solver-cache rebuild are provided here.
 * @param[in] idx Subcatchment row; individually absent vector slots are skipped.
 */
static void erase_subcatch_patterns(SimulationContext& ctx, int idx) {
    auto e = [&](auto& v) {
        if (static_cast<std::size_t>(idx) < v.size())
            v.erase(v.begin() + static_cast<std::ptrdiff_t>(idx));
    };
    e(ctx.subcatch_n_perv_pattern);
    e(ctx.subcatch_d_store_pattern);
    e(ctx.subcatch_infil_pattern);
    e(ctx.base_n_perv);
    e(ctx.base_ds_perv);
}

// Erase lid_usage at idx (all parallel arrays in LidUsageStore)
/**
 * @brief Erase every available LID-usage configuration and water-balance column slot.
 *
 * Shifts later rows without refreshing solver groups.
 *
 * @param[in,out] ctx Caller-owned editable BUILDING/OPENED context with aligned stores. Caller
 *     enforces lifecycle/index validity; no guards or solver-cache rebuild are provided here.
 * @param[in] idx Usage-row index; each individual column is erased only if present.
 */
static void erase_lid_usage(SimulationContext& ctx, int idx) {
    (void)soa::take_row(ctx.lid_usage, idx);
}

// True when the treatment store is sized consistently for stripe erasure.
/**
 * @brief Check treatment matrix dimensions before node-stripe erasure.
 *
 * @param[in] T Borrowed treatment store.
 * @param[in] node_idx Nonnegative node row supplied by the caller; this predicate checks only the
 *     upper bound.
 * @return True when pollutant count is positive, node_idx<n_nodes and expression count equals the
 *     declared product.
 */
static bool treatment_stripe_valid(const TreatmentData& T, int node_idx) {
    return T.n_pollutants > 0 && node_idx < T.n_nodes &&
           T.expressions.size() ==
               static_cast<std::size_t>(T.n_nodes) * static_cast<std::size_t>(T.n_pollutants);
}

// Erase inlet_usage at idx (all parallel arrays in InletUsageStore)
/**
 * @brief Erase one inlet usage through its aligned-store helper.
 *
 * Delegates erase_row; later usage rows shift down.
 *
 * @param[in,out] ctx Caller-owned editable BUILDING/OPENED context with aligned stores. Caller
 *     enforces lifecycle/index validity; no guards or solver-cache rebuild are provided here.
 * @param[in] idx Existing usage-row index supplied by the caller.
 */
static void erase_inlet_usage(SimulationContext& ctx, int idx) {
    ctx.inlet_usages.erase_row(idx);
}

// ============================================================================
// Control-rule reference scan
// ============================================================================

/**
 * @brief Compare two strings using the engine ASCII-only name fold.
 *
 * @param[in] a Borrowed first byte string.
 * @param[in] b Borrowed second byte string.
 * @return ieq(a,b), including length equality and embedded NUL bytes.
 */
static bool iequals(const std::string& a, const std::string& b) {
    return ieq(a, b); // shared ASCII fold (StringCase.hpp, legacy parity)
}

std::vector<int> find_control_rule_refs(const SimulationContext& ctx,
                                        const std::string& object_name) {
    static const char* kObjectKeywords[] = {"NODE",    "LINK", "CONDUIT", "PUMP",
                                            "ORIFICE", "WEIR", "OUTLET",  "GAGE"};

    std::vector<int> hits;
    if (object_name.empty())
        return hits;

    for (int r = 0; r < ctx.control_rules.count(); ++r) {
        const std::string& text = ctx.control_rules.rule_text[static_cast<std::size_t>(r)];
        std::istringstream is(text);
        std::string tok, prev;
        bool found = false;
        while (!found && is >> tok) {
            if (!prev.empty()) {
                for (const char* kw : kObjectKeywords) {
                    if (iequals(prev, kw) && iequals(tok, object_name)) {
                        found = true;
                        break;
                    }
                }
            }
            prev = tok;
        }
        if (found)
            hits.push_back(r);
    }
    return hits;
}

// Append the rule hits for @p name to a cascade result as
// SWMM_REF_CONTROL_RULE entries (cascaded=0 — rules are never edited).
/**
 * @brief Append report-only control-rule references for a name.
 *
 * Never edits rule source text; existing report entries are retained.
 *
 * @param[in] ctx Borrowed context with aligned object/reference stores; no concurrent edits during
 *     this read.
 * @param[in] name Borrowed object name passed to the whitespace-token reference scan.
 * @param[in,out] result Owned result sink receiving SWMM_REF_CONTROL_RULE entries with
 *     field=rule_text and cascaded=false.
 */
static void add_rule_refs(const SimulationContext& ctx, const std::string& name,
                          CascadeResult& result) {
    for (int r : find_control_rule_refs(ctx, name))
        result.add(SWMM_REF_CONTROL_RULE, r, "rule_text", false);
}

// ============================================================================
// ANALYZE — node
// ============================================================================

CascadeResult analyze_node_impact(const SimulationContext& ctx, int node_idx) {
    CascadeResult result;
    const int nl = ctx.n_links();
    for (int i = 0; i < nl; ++i) {
        if (ctx.links.node1[static_cast<std::size_t>(i)] == node_idx)
            result.add(SWMM_REF_LINK, i, "node1", true);
        else if (ctx.links.node2[static_cast<std::size_t>(i)] == node_idx)
            result.add(SWMM_REF_LINK, i, "node2", true);
    }
    const int nsc = ctx.n_subcatches();
    for (int i = 0; i < nsc; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        if (ctx.subcatches.outlet_node[ui] == node_idx)
            result.add(SWMM_REF_SUBCATCH, i, "outlet_node", false);
        if (ui < ctx.subcatches.gw_node.size() && ctx.subcatches.gw_node[ui] == node_idx)
            result.add(SWMM_REF_SUBCATCH, i, "gw_node", false);
    }
    const int niu = ctx.inlet_usages.count();
    for (int i = niu - 1; i >= 0; --i) {
        const auto uu = static_cast<std::size_t>(i);
        // A node-hosted row IS the inlet junction, and a row whose capture node
        // disappears has nowhere to send its flow: both go with the node.
        if (ctx.inlet_usages.node_host[uu] == node_idx)
            result.add(SWMM_REF_INLET_USAGE, i, "node_host", true);
        else if (ctx.inlet_usages.node_index[uu] == node_idx)
            result.add(SWMM_REF_INLET_USAGE, i, "node_index", true);
    }
    for (int i = ctx.ext_inflows.count() - 1; i >= 0; --i)
        if (ctx.ext_inflows.node_idx[static_cast<std::size_t>(i)] == node_idx)
            result.add(SWMM_REF_EXT_INFLOW, i, "node_idx", true);
    for (int i = ctx.dwf_inflows.count() - 1; i >= 0; --i)
        if (ctx.dwf_inflows.node_idx[static_cast<std::size_t>(i)] == node_idx)
            result.add(SWMM_REF_DWF_INFLOW, i, "node_idx", true);
    for (int i = ctx.rdii_assigns.count() - 1; i >= 0; --i)
        if (ctx.rdii_assigns.node_idx[static_cast<std::size_t>(i)] == node_idx)
            result.add(SWMM_REF_RDII_ASSIGN, i, "node_idx", true);
    if (treatment_stripe_valid(ctx.treatment, node_idx)) {
        const int np = ctx.treatment.n_pollutants;
        const auto first = static_cast<std::size_t>(node_idx) * static_cast<std::size_t>(np);
        for (int p = 0; p < np; ++p)
            if (!ctx.treatment.expressions[first + static_cast<std::size_t>(p)].empty())
                result.add(SWMM_REF_TREATMENT, p, "expression", true);
    }
    add_rule_refs(ctx, ctx.node_names.name_of(node_idx), result);
    return result;
}

// ============================================================================
// ANALYZE — link
// ============================================================================

CascadeResult analyze_link_impact(const SimulationContext& ctx, int link_idx) {
    CascadeResult result;
    const int nn = ctx.n_nodes();
    for (int i = 0; i < nn; ++i) {
        const int r = ctx.node_subtypes.divider_row(i);
        if (r >= 0 && ctx.node_subtypes.dividers.link[static_cast<std::size_t>(r)] == link_idx)
            result.add(SWMM_REF_NODE, i, "divider_link", false);
    }
    const int niu = ctx.inlet_usages.count();
    for (int i = 0; i < niu; ++i) {
        if (ctx.inlet_usages.link_index[static_cast<std::size_t>(i)] == link_idx)
            result.add(SWMM_REF_INLET_USAGE, i, "link_index", true);
    }
    add_rule_refs(ctx, ctx.link_names.name_of(link_idx), result);
    return result;
}

// ============================================================================
// ANALYZE — subcatch
// ============================================================================

CascadeResult analyze_subcatch_impact(const SimulationContext& ctx, int sc_idx) {
    CascadeResult result;
    const int nsc = ctx.n_subcatches();
    for (int i = 0; i < nsc; ++i) {
        if (i == sc_idx)
            continue;
        if (ctx.subcatches.outlet_subcatch[static_cast<std::size_t>(i)] == sc_idx)
            result.add(SWMM_REF_SUBCATCH, i, "outlet_subcatch", false);
    }
    const int nn = ctx.n_nodes();
    for (int i = 0; i < nn; ++i) {
        const int r = ctx.node_subtypes.outfall_row(i);
        if (r >= 0 && ctx.node_subtypes.outfalls.route_to[static_cast<std::size_t>(r)] == sc_idx)
            result.add(SWMM_REF_NODE, i, "outfall_route_to", false);
    }
    for (int i = ctx.lid_usage.count() - 1; i >= 0; --i)
        if (ctx.lid_usage.subcatch_index[static_cast<std::size_t>(i)] == sc_idx)
            result.add(SWMM_REF_LID_USAGE, i, "subcatch_index", true);
    const std::string& sc_name = ctx.subcatch_names.name_of(sc_idx);
    if (!sc_name.empty()) {
        for (int i = 0; i < ctx.lid_usage.count(); ++i) {
            const auto ui = static_cast<std::size_t>(i);
            if (ctx.lid_usage.subcatch_index[ui] != sc_idx && ui < ctx.lid_usage.drain_to.size() &&
                ctx.lid_usage.drain_to[ui] == sc_name)
                result.add(SWMM_REF_LID_USAGE, i, "drain_to", false);
        }
        for (int i = 0; i < ctx.snowpacks.count(); ++i) {
            const auto ui = static_cast<std::size_t>(i);
            if (ui < ctx.snowpacks.removal_subcatch.size() &&
                ctx.snowpacks.removal_subcatch[ui] == sc_name)
                result.add(SWMM_REF_SNOWPACK, i, "removal_subcatch", false);
        }
    }
    return result;
}

// ============================================================================
// ANALYZE — gage
// ============================================================================

CascadeResult analyze_gage_impact(const SimulationContext& ctx, int gage_idx) {
    CascadeResult result;
    const int nsc = ctx.n_subcatches();
    for (int i = 0; i < nsc; ++i) {
        if (ctx.subcatches.gage[static_cast<std::size_t>(i)] == gage_idx)
            result.add(SWMM_REF_SUBCATCH, i, "gage", false);
    }
    for (std::size_t r = 0; r < ctx.rainfall_2d.size(); ++r)
        if (ctx.rainfall_2d[r].gage == gage_idx)
            result.add(SWMM_REF_RAINFALL_2D, static_cast<int>(r), "gage", true);
    const std::string& gage_name = ctx.gage_names.name_of(gage_idx);
    add_rule_refs(ctx, gage_name, result);
    if (!gage_name.empty()) {
        for (std::size_t i = 0; i < ctx.unit_hyds.gage_names.size(); ++i)
            if (ctx.unit_hyds.gage_names[i] == gage_name)
                result.add(SWMM_REF_HYDROGRAPH, static_cast<int>(i), "gage_name", false);
        for (std::size_t i = 0; i < ctx.unit_hyds.entries.size(); ++i)
            if (ctx.unit_hyds.entries[i].gage_name == gage_name)
                result.add(SWMM_REF_HYDROGRAPH, static_cast<int>(i), "uh_gage_name", false);
    }
    return result;
}

// ============================================================================
// ANALYZE — table
// ============================================================================

CascadeResult analyze_table_impact(const SimulationContext& ctx, int table_idx) {
    CascadeResult result;

    // Rain gages referencing this table as ts_index
    const int ng = ctx.n_gages();
    for (int i = 0; i < ng; ++i) {
        if (ctx.gages.ts_index[static_cast<std::size_t>(i)] == table_idx)
            result.add(SWMM_REF_GAGE, i, "ts_index", false);
    }

    // External-inflow rows referencing this timeseries by name
    {
        const std::string& t_name = ctx.tables[table_idx].id;
        if (!t_name.empty()) {
            for (int i = 0; i < ctx.ext_inflows.count(); ++i)
                if (ctx.ext_inflows.ts_name[static_cast<std::size_t>(i)] == t_name)
                    result.add(SWMM_REF_EXT_INFLOW, i, "ts_name", false);
        }
    }

    // Nodes — dispatch by type so cascade entries stay in ascending-node order.
    const auto& subs = ctx.node_subtypes;
    const int nn = ctx.n_nodes();
    for (int i = 0; i < nn; ++i) {
        switch (ctx.nodes.type[static_cast<std::size_t>(i)]) {
        case NodeType::STORAGE: {
            const int r = subs.storage_row(i);
            if (r >= 0 && subs.storages.curve[static_cast<std::size_t>(r)] == table_idx)
                result.add(SWMM_REF_NODE, i, "storage_curve", false);
            break;
        }
        case NodeType::DIVIDER: {
            const int r = subs.divider_row(i);
            if (r >= 0 && subs.dividers.curve[static_cast<std::size_t>(r)] == table_idx)
                result.add(SWMM_REF_NODE, i, "divider_curve", false);
            break;
        }
        case NodeType::OUTFALL: {
            // outfall param encodes table index as double for TIDAL/TIMESERIES
            const int r = subs.outfall_row(i);
            if (r >= 0) {
                const auto ur = static_cast<std::size_t>(r);
                if ((subs.outfalls.bc_type[ur] == OutfallType::TIDAL ||
                     subs.outfalls.bc_type[ur] == OutfallType::TIMESERIES) &&
                    static_cast<int>(subs.outfalls.param[ur]) == table_idx)
                    result.add(SWMM_REF_NODE, i, "outfall_param", false);
            }
            break;
        }
        default:
            break;
        }
    }

    // Links — pump curve (PumpData) and outlet TABULAR rating curve (OutletData).
    {
        const auto& PD = ctx.link_subtypes.pumps;
        for (int r = 0; r < PD.count(); ++r)
            if (PD.curve[static_cast<std::size_t>(r)] == table_idx)
                result.add(SWMM_REF_LINK, PD.link_idx[static_cast<std::size_t>(r)], "pump_curve",
                           false);
        const auto& OUT = ctx.link_subtypes.outlets;
        for (int r = 0; r < OUT.count(); ++r)
            if (OUT.curve[static_cast<std::size_t>(r)] == table_idx)
                result.add(SWMM_REF_LINK, OUT.link_idx[static_cast<std::size_t>(r)], "pump_curve",
                           false);
    }
    // Conduits whose section names this curve: a POLYGON section's XPOLYGON curve or a CUSTOM
    // section's SHAPE curve, both kept by NAME in pump_curve_name. links.xsect_curve is not a
    // table index (IRREGULAR holds a transect index, CUSTOM and STREET a transect_tables slot,
    // POLYGON -1), so comparing it with table_idx matched unrelated links (#325).
    {
        const std::string& c_name = ctx.tables[table_idx].id;
        const int nl = ctx.n_links();
        for (int i = 0; !c_name.empty() && i < nl; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            const XsectShape s = ctx.links.xsect_shape[ui];
            if (ctx.links.type[ui] == LinkType::CONDUIT &&
                (s == XsectShape::POLYGON || s == XsectShape::CUSTOM) &&
                iequals(ctx.links.pump_curve_name[ui], c_name))
                result.add(SWMM_REF_LINK, i, "xsect_curve", false);
        }
    }

    // Subcatchment adjustment patterns index table_names (see InpWriter tN)
    auto scan_adj = [&](const std::vector<int>& v, const char* field) {
        for (std::size_t i = 0; i < v.size(); ++i)
            if (v[i] == table_idx)
                result.add(SWMM_REF_SUBCATCH, static_cast<int>(i), field, false);
    };
    scan_adj(ctx.subcatch_n_perv_pattern, "n_perv_pattern");
    scan_adj(ctx.subcatch_d_store_pattern, "d_store_pattern");
    scan_adj(ctx.subcatch_infil_pattern, "infil_pattern");

    return result;
}

// ============================================================================
// ANALYZE — transect
// ============================================================================

/**
 * @brief True when a conduit's IRREGULAR section names the transect.
 *
 * The transect is named in pump_curve_name. xsect_curve is a section-table slot, which equals the
 * transect's index only for tables the resolver built at open; a transect assigned after open has
 * an appended slot, and CUSTOM and STREET slots never name a transect (#325).
 *
 * @param[in] ctx Borrowed context with aligned link arrays.
 * @param[in] link Zero-based link index within the link arrays.
 * @param[in] t_name The transect's name.
 * @return True for a conduit with an IRREGULAR section on that transect.
 */
static bool section_uses_transect(const SimulationContext& ctx, std::size_t link,
                                  const std::string& t_name) {
    return ctx.links.type[link] == LinkType::CONDUIT &&
           ctx.links.xsect_shape[link] == XsectShape::IRREGULAR &&
           iequals(ctx.links.pump_curve_name[link], t_name);
}

CascadeResult analyze_transect_impact(const SimulationContext& ctx, int transect_idx) {
    CascadeResult result;
    const std::string& t_name = ctx.transects.names[static_cast<std::size_t>(transect_idx)];
    const int nl = ctx.n_links();
    for (int i = 0; i < nl; ++i)
        if (section_uses_transect(ctx, static_cast<std::size_t>(i), t_name))
            result.add(SWMM_REF_LINK, i, "xsect_curve[transect]", false);
    return result;
}

// ============================================================================
// DELETE — link (forward-declared for use by delete_node)
// ============================================================================

CascadeResult delete_link(SimulationContext& ctx, int link_idx, DeleteRecord* record);

// ============================================================================
// DELETE — node
// ============================================================================

CascadeResult delete_node(SimulationContext& ctx, int node_idx, DeleteRecord* record) {
    CascadeResult result;
    const std::string node_name = ctx.node_names.name_of(node_idx);
    if (record) {
        // Added first so its undo runs last, after every row is back.
        record->add({}, [](SimulationContext& c) { refreshNamedHeatOverrides(c); });
        record_element_overrides(ctx, false, node_idx, node_name, *record);
    }
    moveNamedOverrides(ctx, "NODE", node_idx, node_name, {});
    std::vector<std::pair<int, std::string>> cleared_drains; // (LID usage row, old name)
    for (int row = 0; row < ctx.lid_usage.count(); ++row)
        if (ctx.node_names.find(ctx.lid_usage.drain_to[row]) == node_idx) {
            cleared_drains.emplace_back(row, ctx.lid_usage.drain_to[row]);
            ctx.lid_usage.drain_to[row].clear();
            result.add(SWMM_REF_LID_USAGE, row, "drain_to", false);
        }
    if (record && !cleared_drains.empty())
        record->add(
            [cleared_drains](const SimulationContext& c) {
                for (const auto& [row, name] : cleared_drains)
                    if (row >= c.lid_usage.count() ||
                        !c.lid_usage.drain_to[static_cast<std::size_t>(row)].empty())
                        return false;
                return true;
            },
            [cleared_drains](SimulationContext& c) {
                for (const auto& [row, name] : cleared_drains)
                    c.lid_usage.drain_to[static_cast<std::size_t>(row)] = name;
            });

    // --- Step 0: report (never edit) control rules referencing this node ---
    add_rule_refs(ctx, node_name, result);

    // --- Step 1: cascade-delete all links that touch this node ---
    // Collect in descending order so erasure doesn't invalidate earlier indices.
    std::vector<int> links_to_delete;
    const int nl = ctx.n_links();
    for (int i = 0; i < nl; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        if (ctx.links.node1[ui] == node_idx || ctx.links.node2[ui] == node_idx)
            links_to_delete.push_back(i);
    }
    std::sort(links_to_delete.rbegin(), links_to_delete.rend());
    for (int li : links_to_delete) {
        // Record which end referenced the node (matches analyze_node_impact's
        // field literals) before delete_link mutates the arrays.
        const char* end_field =
            ctx.links.node1[static_cast<std::size_t>(li)] == node_idx ? "node1" : "node2";
        CascadeResult lr = delete_link(ctx, li, record);
        result.add(SWMM_REF_LINK, li, end_field, true);
        for (auto& e : lr.entries)
            result.entries.push_back(e);
    }

    // --- Step 2: nullify subcatch outlet_node / gw_node references ---
    // Recorded by subcatchment name: until subcatchment deletes are recorded too, a GUI batch
    // re-adds its deleted subcatchments at the end of the table before this record restores.
    std::vector<std::string> cleared_outlets, cleared_gw;
    const int nsc = ctx.n_subcatches();
    for (int i = 0; i < nsc; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        if (ctx.subcatches.outlet_node[ui] == node_idx) {
            ctx.subcatches.outlet_node[ui] = -1;
            result.add(SWMM_REF_SUBCATCH, i, "outlet_node", false);
            cleared_outlets.push_back(ctx.subcatch_names.name_of(i));
        }
        if (ui < ctx.subcatches.gw_node.size() && ctx.subcatches.gw_node[ui] == node_idx) {
            ctx.subcatches.gw_node[ui] = -1;
            result.add(SWMM_REF_SUBCATCH, i, "gw_node", false);
            cleared_gw.push_back(ctx.subcatch_names.name_of(i));
        }
    }
    if (record && (!cleared_outlets.empty() || !cleared_gw.empty())) {
        auto cleared = [](const SimulationContext& c, const std::vector<std::string>& names,
                          const std::vector<int>& refs) {
            for (const auto& name : names) {
                const int i = c.subcatch_names.find(name);
                if (i < 0 || static_cast<std::size_t>(i) >= refs.size() ||
                    refs[static_cast<std::size_t>(i)] != -1)
                    return false;
            }
            return true;
        };
        record->add(
            [cleared, cleared_outlets, cleared_gw](const SimulationContext& c) {
                return cleared(c, cleared_outlets, c.subcatches.outlet_node) &&
                       cleared(c, cleared_gw, c.subcatches.gw_node);
            },
            [cleared_outlets, cleared_gw, node_idx](SimulationContext& c) {
                for (const auto& name : cleared_outlets)
                    c.subcatches
                        .outlet_node[static_cast<std::size_t>(c.subcatch_names.find(name))] =
                        node_idx;
                for (const auto& name : cleared_gw)
                    c.subcatches.gw_node[static_cast<std::size_t>(c.subcatch_names.find(name))] =
                        node_idx;
            });
    }

    // An outfall's route_to is a subcatchment index (delete_subcatch handles it), not a node.

    // --- Step 4 / 4b: cascade-delete the rows tied to this node ---
    // Inlet usages: a node-hosted row IS the inlet junction being deleted, and a row whose
    // capture node is deleted has nowhere to deliver captured flow (mirrors delete_link Step 2).
    // Ext-inflow / DWF / RDII rows: keyed on the node. Descending so the erase does not shift
    // rows still to be visited, and reported indices are the rows' original positions. A
    // recorded delete takes the rows; the undo reinserts them ascending.
    auto take_rows = [&](auto member, auto owned, auto report, auto erase) {
        auto& store = ctx.*member;
        using Store = std::decay_t<decltype(store)>;
        std::vector<std::pair<int, Store>> taken;
        for (int i = store.count() - 1; i >= 0; --i) {
            if (!owned(store, static_cast<std::size_t>(i)))
                continue;
            report(store, i);
            if (record)
                taken.emplace_back(i, soa::take_row(store, i));
            else
                erase(i);
        }
        if (record && !taken.empty())
            record->add({}, [member, taken](SimulationContext& c) {
                for (auto it = taken.rbegin(); it != taken.rend(); ++it) {
                    auto row = it->second;
                    soa::put_row(c.*member, std::min(it->first, (c.*member).count()),
                                 std::move(row));
                }
            });
    };
    take_rows(
        &SimulationContext::inlet_usages,
        [node_idx](const InletUsageStore& u, std::size_t i) {
            return u.node_host[i] == node_idx || u.node_index[i] == node_idx;
        },
        [&](const InletUsageStore& u, int i) {
            const bool hosted = u.node_host[static_cast<std::size_t>(i)] == node_idx;
            result.add(SWMM_REF_INLET_USAGE, i, hosted ? "node_host" : "node_index", true);
        },
        [&](int i) { erase_inlet_usage(ctx, i); });
    auto node_rows = [&](auto member, int ref_type) {
        take_rows(
            member, [node_idx](const auto& s, std::size_t i) { return s.node_idx[i] == node_idx; },
            [&result, ref_type](const auto&, int i) { result.add(ref_type, i, "node_idx", true); },
            [&ctx, member](int i) { (ctx.*member).erase(i); });
    };
    node_rows(&SimulationContext::ext_inflows, SWMM_REF_EXT_INFLOW);
    node_rows(&SimulationContext::dwf_inflows, SWMM_REF_DWF_INFLOW);
    node_rows(&SimulationContext::rdii_assigns, SWMM_REF_RDII_ASSIGN);

    // --- Step 4c: erase this node's treatment stripe ---
    // The expression array is positional [node * n_pollutants + poll]; leaving
    // the stripe in place would silently misalign every node after node_idx.
    if (treatment_stripe_valid(ctx.treatment, node_idx)) {
        auto& T = ctx.treatment;
        const int np = T.n_pollutants;
        const auto first = static_cast<std::ptrdiff_t>(node_idx) * np;
        for (int p = 0; p < np; ++p)
            if (!T.expressions[static_cast<std::size_t>(first + p)].empty())
                result.add(SWMM_REF_TREATMENT, p, "expression", true);
        auto stripe = std::make_shared<std::vector<std::string>>(
            T.expressions.begin() + first, T.expressions.begin() + first + np);
        T.expressions.erase(T.expressions.begin() + first, T.expressions.begin() + first + np);
        std::shared_ptr<std::vector<treatment::TreatExpr>> compiled;
        if (T.compiled.size() ==
            static_cast<std::size_t>(T.n_nodes) * static_cast<std::size_t>(np)) {
            compiled = std::make_shared<std::vector<treatment::TreatExpr>>(
                T.compiled.begin() + first, T.compiled.begin() + first + np);
            T.compiled.erase(T.compiled.begin() + first, T.compiled.begin() + first + np);
        }
        std::optional<bool> flag;
        if (T.has_treatment.size() == static_cast<std::size_t>(T.n_nodes)) {
            flag = T.has_treatment[static_cast<std::size_t>(node_idx)];
            T.has_treatment.erase(T.has_treatment.begin() + node_idx);
        }
        --T.n_nodes;
        if (record)
            record->add([np](const SimulationContext& c) { return c.treatment.n_pollutants == np; },
                        [node_idx, first, stripe, compiled, flag](SimulationContext& c) {
                            auto& t = c.treatment;
                            t.expressions.insert(t.expressions.begin() + first, stripe->begin(),
                                                 stripe->end());
                            if (compiled)
                                t.compiled.insert(t.compiled.begin() + first, compiled->begin(),
                                                  compiled->end());
                            if (flag)
                                t.has_treatment.insert(t.has_treatment.begin() + node_idx, *flag);
                            ++t.n_nodes;
                        });
    }

    // --- Step 5: erase SoA row (base + subtype side-table) ---
    if (record)
        record_reaction_element(ctx, false, node_idx, *record);
    erase_reaction_element(ctx, false, node_idx);
    if (record) {
        auto x = take_cell(ctx.spatial.node_x, node_idx);
        auto y = take_cell(ctx.spatial.node_y, node_idx);
        auto has_xy = take_cell(ctx.spatial.node_has_xy, node_idx);
        auto footprint_x = take_cell(ctx.spatial.storage_polygon_x, node_idx);
        auto footprint_y = take_cell(ctx.spatial.storage_polygon_y, node_idx);
        ctx.node_names.remove_at(node_idx);
        auto row = std::make_shared<NodeData>(ctx.nodes.take_row(node_idx));
        auto subtype = std::make_shared<NodeSubtypes::TakenRow>(
            ctx.node_subtypes.take_node(node_idx, ctx.nodes.count()));
        const auto coupling = ctx.node_coupling_2d.take_node(node_idx);
        const int conc_np = ctx.nodes.conc_n_pollutants;
        const int stat_np = ctx.nodes.stat_n_pollutants;
        record->add(
            [node_name, conc_np, stat_np](const SimulationContext& c) {
                return c.node_names.find(node_name) < 0 && c.nodes.conc_n_pollutants == conc_np &&
                       c.nodes.stat_n_pollutants == stat_np;
            },
            [node_idx, node_name, row, subtype, coupling, x, y, has_xy, footprint_x,
             footprint_y](SimulationContext& c) {
                c.nodes.put_row(node_idx, std::move(*row));
                c.node_names.insert_at(node_idx, node_name);
                c.node_subtypes.put_node(node_idx, std::move(*subtype), c.nodes.count());
                c.node_coupling_2d.put_node(node_idx, coupling);
                put_cell(c.spatial.storage_polygon_y, node_idx, footprint_y);
                put_cell(c.spatial.storage_polygon_x, node_idx, footprint_x);
                put_cell(c.spatial.node_has_xy, node_idx, has_xy);
                put_cell(c.spatial.node_y, node_idx, y);
                put_cell(c.spatial.node_x, node_idx, x);
            });
    } else {
        erase_node_spatial(ctx, node_idx);
        ctx.node_names.remove_at(node_idx);
        ctx.nodes.erase_at(node_idx);
        // Drop this node's subtype row and shift the side-table join keys for nodes
        // after node_idx (mirrors the base-array index shift just done above).
        ctx.node_subtypes.erase_node(node_idx, ctx.nodes.count());
        // [2D_NODE_COUPLING] row for this node, and the index shift after it.
        ctx.node_coupling_2d.erase_node(node_idx);
    }

    // --- Step 6: renumber cross-references for nodes with index > node_idx ---
    renumber_refs(ctx.links.node1, node_idx);
    renumber_refs(ctx.links.node2, node_idx);
    ++ctx.link_ends_generation;
    renumber_refs(ctx.subcatches.outlet_node, node_idx);
    renumber_refs(ctx.inlet_usages.node_index, node_idx);
    renumber_refs(ctx.inlet_usages.node_host, node_idx);
    // gw_node in subcatches also references nodes
    renumber_refs(ctx.subcatches.gw_node, node_idx);
    // inflow-row stores also key on node index (rows for node_idx already erased)
    renumber_refs(ctx.ext_inflows.node_idx, node_idx);
    renumber_refs(ctx.dwf_inflows.node_idx, node_idx);
    renumber_refs(ctx.rdii_assigns.node_idx, node_idx);
    if (record)
        record->add({}, [node_idx](SimulationContext& c) {
            renumber_refs_up(c.links.node1, node_idx);
            renumber_refs_up(c.links.node2, node_idx);
            ++c.link_ends_generation;
            renumber_refs_up(c.subcatches.outlet_node, node_idx);
            renumber_refs_up(c.inlet_usages.node_index, node_idx);
            renumber_refs_up(c.inlet_usages.node_host, node_idx);
            renumber_refs_up(c.subcatches.gw_node, node_idx);
            renumber_refs_up(c.ext_inflows.node_idx, node_idx);
            renumber_refs_up(c.dwf_inflows.node_idx, node_idx);
            renumber_refs_up(c.rdii_assigns.node_idx, node_idx);
        });

    refreshNamedHeatOverrides(ctx);
    return result;
}

// ============================================================================
// DELETE — link
// ============================================================================

CascadeResult delete_link(SimulationContext& ctx, int link_idx, DeleteRecord* record) {
    CascadeResult result;
    const std::string link_name = ctx.link_names.name_of(link_idx);
    if (record) {
        // Added first so its undo runs last, after every row is back.
        record->add({}, [](SimulationContext& c) { refreshNamedHeatOverrides(c); });
        record_element_overrides(ctx, true, link_idx, link_name, *record);
    }
    moveNamedOverrides(ctx, "LINK", link_idx, link_name, {});

    // --- Step 0: report (never edit) control rules referencing this link ---
    add_rule_refs(ctx, link_name, result);

    // --- Step 1: nullify divider_link on nodes ---
    std::vector<int> cleared_dividers; // divider table rows
    const int nn = ctx.n_nodes();
    for (int i = 0; i < nn; ++i) {
        const int r = ctx.node_subtypes.divider_row(i);
        if (r >= 0 && ctx.node_subtypes.dividers.link[static_cast<std::size_t>(r)] == link_idx) {
            ctx.node_subtypes.dividers.link[static_cast<std::size_t>(r)] = -1;
            result.add(SWMM_REF_NODE, i, "divider_link", false);
            cleared_dividers.push_back(r);
        }
    }
    // No check: in a node batch a later delete can remove or move the divider row; the undo
    // runs on the model exactly as this step left it.
    if (record && !cleared_dividers.empty())
        record->add({}, [cleared_dividers, link_idx](SimulationContext& c) {
            for (int r : cleared_dividers)
                c.node_subtypes.dividers.link[static_cast<std::size_t>(r)] = link_idx;
        });

    // --- Step 2: delete inlet_usages that reference this link ---
    // Collect in descending order to avoid index shift during erase
    std::vector<int> usages_to_delete;
    const int niu = ctx.inlet_usages.count();
    for (int i = 0; i < niu; ++i) {
        if (ctx.inlet_usages.link_index[static_cast<std::size_t>(i)] == link_idx)
            usages_to_delete.push_back(i);
    }
    std::sort(usages_to_delete.rbegin(), usages_to_delete.rend());
    std::vector<std::pair<int, InletUsageStore>> taken_usages;
    for (int ui : usages_to_delete) {
        result.add(SWMM_REF_INLET_USAGE, ui, "link_index", true);
        if (record)
            taken_usages.emplace_back(ui, soa::take_row(ctx.inlet_usages, ui));
        else
            erase_inlet_usage(ctx, ui);
    }
    if (record && !taken_usages.empty()) {
        record->add({}, [taken_usages](SimulationContext& c) {
            // Taken in descending order; reinsert ascending.
            for (auto it = taken_usages.rbegin(); it != taken_usages.rend(); ++it) {
                auto row = it->second;
                soa::put_row(c.inlet_usages, std::min(it->first, c.inlet_usages.count()),
                             std::move(row));
            }
        });
    }

    // --- Step 3: erase SoA row ---
    if (record)
        record_reaction_element(ctx, true, link_idx, *record);
    erase_reaction_element(ctx, true, link_idx);
    if (record) {
        auto lid_outlets = rows_where(ctx.lid_node_outlets,
                                      [link_idx](const auto& a) { return a.link == link_idx; });
        if (!ctx.lid_node_outlets.empty())
            record->add({}, [link_idx, lid_outlets](SimulationContext& c) {
                for (auto& a : c.lid_node_outlets)
                    if (a.link >= link_idx)
                        ++a.link;
                insert_rows(c.lid_node_outlets, lid_outlets);
            });
    }
    ctx.lid_node_outlets.erase(
        std::remove_if(ctx.lid_node_outlets.begin(), ctx.lid_node_outlets.end(),
                       [link_idx](const auto& a) { return a.link == link_idx; }),
        ctx.lid_node_outlets.end());
    for (auto& a : ctx.lid_node_outlets)
        if (a.link > link_idx)
            --a.link;
    if (record) {
        auto x = take_cell(ctx.spatial.link_x, link_idx);
        auto y = take_cell(ctx.spatial.link_y, link_idx);
        auto vx = take_cell(ctx.spatial.link_vertices_x, link_idx);
        auto vy = take_cell(ctx.spatial.link_vertices_y, link_idx);
        ctx.link_names.remove_at(link_idx);
        auto row = std::make_shared<LinkData>(ctx.links.take_row(link_idx));
        auto subtype = std::make_shared<LinkSubtypes::TakenRow>(
            ctx.link_subtypes.take_link(link_idx, ctx.links.count()));
        const int conc_np = ctx.links.conc_n_pollutants;
        const int stat_np = ctx.links.stat_n_pollutants;
        // Counts are checked once for the whole delete by seal_delete_record; a
        // subtype row position cannot be checked here because later deletes in
        // a batch shrink its table (put_link clamps instead).
        record->add(
            [link_name, conc_np, stat_np](const SimulationContext& c) {
                return c.link_names.find(link_name) < 0 && c.links.conc_n_pollutants == conc_np &&
                       c.links.stat_n_pollutants == stat_np;
            },
            [link_idx, link_name, row, subtype, x, y, vx, vy](SimulationContext& c) {
                c.links.put_row(link_idx, std::move(*row));
                ++c.link_ends_generation;
                c.link_names.insert_at(link_idx, link_name);
                c.link_subtypes.put_link(link_idx, std::move(*subtype), c.links.count());
                put_cell(c.spatial.link_vertices_y, link_idx, vy);
                put_cell(c.spatial.link_vertices_x, link_idx, vx);
                put_cell(c.spatial.link_y, link_idx, y);
                put_cell(c.spatial.link_x, link_idx, x);
            });
    } else {
        erase_link_spatial(ctx, link_idx);
        ctx.link_names.remove_at(link_idx);
        ctx.links.erase_at(link_idx);
        // Drop the subtype side-table row and renumber its join keys (mirrors
        // delete_node's erase_node). Must run after LinkData::erase_at.
        ctx.link_subtypes.erase_link(link_idx, ctx.links.count());
    }
    ++ctx.link_ends_generation;

    // --- Step 4: renumber cross-references ---
    renumber_refs(ctx.node_subtypes.dividers.link, link_idx);
    renumber_refs(ctx.inlet_usages.link_index, link_idx);
    // outfall link_idx is a cached value rebuilt at init; nullify for safety
    std::vector<std::size_t> cleared_outfalls;
    auto& outfall_links = ctx.node_subtypes.outfalls.link_idx;
    for (std::size_t k = 0; k < outfall_links.size(); ++k) {
        auto& v = outfall_links[k];
        if (v == link_idx) {
            v = -1;
            cleared_outfalls.push_back(k);
        } else if (v > link_idx)
            --v;
    }
    if (record)
        record->add({}, [link_idx, cleared_outfalls](SimulationContext& c) {
            renumber_refs_up(c.node_subtypes.dividers.link, link_idx);
            renumber_refs_up(c.inlet_usages.link_index, link_idx);
            auto& links = c.node_subtypes.outfalls.link_idx;
            renumber_refs_up(links, link_idx);
            for (std::size_t k : cleared_outfalls)
                if (k < links.size())
                    links[k] = link_idx;
        });

    refreshNamedHeatOverrides(ctx);
    return result;
}

// ============================================================================
// DELETE — subcatchment
// ============================================================================

CascadeResult delete_subcatch(SimulationContext& ctx, int sc_idx, DeleteRecord* record) {
    CascadeResult result;
    const std::string sc_name = ctx.subcatch_names.name_of(sc_idx);
    auto& surface = ctx.reactions.surface;
    if (record) {
        record_user_flags(ctx, "SUBCATCHMENT", sc_name, *record);
        // moveNamedOverrides drops this subcatchment's surface loading rows, and any row that
        // already had no subcatchment name.
        auto loadings = rows_where(surface.rows.loadings, [&](const auto& row) {
            return CiEqual{}(row.subcatch, sc_name) || row.subcatch.empty();
        });
        if (!loadings.empty())
            record->add({}, [loadings](SimulationContext& c) {
                insert_rows(c.reactions.surface.rows.loadings, loadings);
            });
    }
    moveNamedOverrides(ctx, "SUBCATCHMENT", sc_idx, sc_name, {});
    if (surface.n_species > 0 &&
        surface.init_loading.size() ==
            static_cast<std::size_t>(ctx.n_subcatches()) * surface.n_species) {
        auto chunk = soa::take_chunk(surface.init_loading, sc_idx, surface.n_species);
        if (record)
            record->add(
                [ns = surface.n_species](const SimulationContext& c) {
                    return c.reactions.surface.n_species == ns;
                },
                [sc_idx, ns = surface.n_species, chunk](SimulationContext& c) {
                    soa::put_chunk(c.reactions.surface.init_loading, sc_idx, ns, chunk);
                });
    }
    for (auto* laws : {&ctx.reactions.wet_laws, &ctx.reactions.buildup_laws}) {
        if (record) {
            const bool wet = laws == &ctx.reactions.wet_laws;
            auto owned =
                rows_where(*laws, [sc_idx](const auto& l) { return l.subcatchment == sc_idx; });
            if (!laws->empty())
                record->add({}, [wet, sc_idx, owned](SimulationContext& c) {
                    auto& v = wet ? c.reactions.wet_laws : c.reactions.buildup_laws;
                    for (auto& l : v)
                        if (l.subcatchment >= sc_idx)
                            ++l.subcatchment;
                    insert_rows(v, owned);
                });
        }
        laws->erase(std::remove_if(laws->begin(), laws->end(),
                                   [&](const auto& l) { return l.subcatchment == sc_idx; }),
                    laws->end());
        for (auto& l : *laws)
            if (l.subcatchment > sc_idx)
                --l.subcatchment;
    }

    // In a subcatchment batch a later delete can remove or move the rows the reference steps
    // below name, so they record no check; each undo runs on the model exactly as its step left
    // it.

    // --- Step 1: nullify outlet_subcatch references ---
    std::vector<int> cleared_outlets;
    const int nsc = ctx.n_subcatches();
    for (int i = 0; i < nsc; ++i) {
        if (i == sc_idx)
            continue;
        if (ctx.subcatches.outlet_subcatch[static_cast<std::size_t>(i)] == sc_idx) {
            ctx.subcatches.outlet_subcatch[static_cast<std::size_t>(i)] = -1;
            result.add(SWMM_REF_SUBCATCH, i, "outlet_subcatch", false);
            cleared_outlets.push_back(i);
        }
    }
    if (record && !cleared_outlets.empty())
        record->add({}, [cleared_outlets, sc_idx](SimulationContext& c) {
            for (int i : cleared_outlets)
                c.subcatches.outlet_subcatch[static_cast<std::size_t>(i)] = sc_idx;
        });

    // --- Step 2: nullify outfall_route_to on nodes ---
    std::vector<int> cleared_routes; // outfall table rows
    const int nn = ctx.n_nodes();
    for (int i = 0; i < nn; ++i) {
        const int r = ctx.node_subtypes.outfall_row(i);
        if (r >= 0 && ctx.node_subtypes.outfalls.route_to[static_cast<std::size_t>(r)] == sc_idx) {
            ctx.node_subtypes.outfalls.route_to[static_cast<std::size_t>(r)] = -1;
            result.add(SWMM_REF_NODE, i, "outfall_route_to", false);
            cleared_routes.push_back(r);
        }
    }
    if (record && !cleared_routes.empty())
        record->add({}, [cleared_routes, sc_idx](SimulationContext& c) {
            for (int r : cleared_routes)
                c.node_subtypes.outfalls.route_to[static_cast<std::size_t>(r)] = sc_idx;
        });

    // --- Step 2b: cascade-delete LID usage rows on this subcatchment ---
    std::vector<std::pair<int, LidUsageStore>> taken_lids;
    for (int i = ctx.lid_usage.count() - 1; i >= 0; --i) {
        if (ctx.lid_usage.subcatch_index[static_cast<std::size_t>(i)] == sc_idx) {
            result.add(SWMM_REF_LID_USAGE, i, "subcatch_index", true);
            if (record)
                taken_lids.emplace_back(i, soa::take_row(ctx.lid_usage, i));
            else
                erase_lid_usage(ctx, i);
        }
    }
    if (record && !taken_lids.empty())
        record->add({}, [taken_lids](SimulationContext& c) {
            // Taken in descending order; reinsert ascending.
            for (auto it = taken_lids.rbegin(); it != taken_lids.rend(); ++it) {
                auto row = it->second;
                soa::put_row(c.lid_usage, std::min(it->first, c.lid_usage.count()), std::move(row));
            }
        });

    // --- Step 2c: clear name-based references (LID drain_to, snowpack removal) ---
    {
        std::vector<std::pair<int, std::string>> cleared_drains, cleared_removals;
        if (!sc_name.empty()) {
            for (int i = 0; i < ctx.lid_usage.count(); ++i) {
                const auto ui = static_cast<std::size_t>(i);
                if (ui < ctx.lid_usage.drain_to.size() &&
                    ctx.node_names.find(ctx.lid_usage.drain_to[ui]) < 0 &&
                    ctx.subcatch_names.find(ctx.lid_usage.drain_to[ui]) == sc_idx) {
                    cleared_drains.emplace_back(i, ctx.lid_usage.drain_to[ui]);
                    ctx.lid_usage.drain_to[ui].clear();
                    result.add(SWMM_REF_LID_USAGE, i, "drain_to", false);
                }
            }
            for (int i = 0; i < ctx.snowpacks.count(); ++i) {
                const auto ui = static_cast<std::size_t>(i);
                if (ui < ctx.snowpacks.removal_subcatch.size() &&
                    ctx.snowpacks.removal_subcatch[ui] == sc_name) {
                    cleared_removals.emplace_back(i, ctx.snowpacks.removal_subcatch[ui]);
                    ctx.snowpacks.removal_subcatch[ui].clear();
                    result.add(SWMM_REF_SNOWPACK, i, "removal_subcatch", false);
                }
            }
        }
        if (record && (!cleared_drains.empty() || !cleared_removals.empty()))
            record->add({}, [cleared_drains, cleared_removals](SimulationContext& c) {
                for (const auto& [row, name] : cleared_drains)
                    c.lid_usage.drain_to[static_cast<std::size_t>(row)] = name;
                for (const auto& [row, name] : cleared_removals)
                    c.snowpacks.removal_subcatch[static_cast<std::size_t>(row)] = name;
            });
    }

    // --- Step 2d: cascade-delete this subcatchment's [2D_SUBCATCHMENT_CELL_MAP] rows ---
    // Rows are keyed by name; the rest keep their order. Undo puts each back at its index.
    if (auto* mesh = ctx.twod_io.mesh; mesh && !sc_name.empty()) {
        auto& rows = mesh->subcatch_cells;
        std::vector<std::pair<std::size_t, twoD::MeshData::SubcatchCellRow>> taken;
        std::size_t keep = 0;
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (CiEqual{}(rows[i].subcatch_name, sc_name)) {
                taken.emplace_back(i, std::move(rows[i]));
            } else {
                if (keep != i)
                    rows[keep] = std::move(rows[i]);
                ++keep;
            }
        }
        rows.resize(keep);
        if (record && !taken.empty())
            record->add({}, [taken](SimulationContext& c) {
                if (!c.twod_io.mesh)
                    return;
                auto& r = c.twod_io.mesh->subcatch_cells;
                for (const auto& [i, row] : taken) // ascending, so each index is exact
                    r.insert(r.begin() + static_cast<std::ptrdiff_t>(std::min(i, r.size())), row);
            });
    }

    // --- Step 3: erase SoA row ---
    if (record) {
        auto x = take_cell(ctx.spatial.subcatch_x, sc_idx);
        auto y = take_cell(ctx.spatial.subcatch_y, sc_idx);
        auto px = take_cell(ctx.spatial.subcatch_polygon_x, sc_idx);
        auto py = take_cell(ctx.spatial.subcatch_polygon_y, sc_idx);
        auto n_perv = take_cell(ctx.subcatch_n_perv_pattern, sc_idx);
        auto d_store = take_cell(ctx.subcatch_d_store_pattern, sc_idx);
        auto infil = take_cell(ctx.subcatch_infil_pattern, sc_idx);
        auto base_n = take_cell(ctx.base_n_perv, sc_idx);
        auto base_ds = take_cell(ctx.base_ds_perv, sc_idx);
        std::vector<std::pair<std::string, std::string>> gwf;
        for (const char* type : {"LATERAL", "DEEP"}) {
            const std::string key = "GWF:" + sc_name + ":" + type;
            const auto it = ctx.options.ext_options.find(key);
            if (it != ctx.options.ext_options.end()) {
                gwf.emplace_back(it->first, it->second);
                ctx.options.ext_options.erase(it);
            }
        }
        ctx.subcatch_names.remove_at(sc_idx);
        auto row = std::make_shared<SubcatchData>(ctx.subcatches.take_row(sc_idx));
        record->add(
            [sc_name, conc_np = ctx.subcatches.conc_n_pollutants,
             load_np = ctx.subcatches.total_load_n_pollutants,
             n_lu = ctx.subcatches.coverage_n_landuses](const SimulationContext& c) {
                return c.subcatch_names.find(sc_name) < 0 &&
                       c.subcatches.conc_n_pollutants == conc_np &&
                       c.subcatches.total_load_n_pollutants == load_np &&
                       c.subcatches.coverage_n_landuses == n_lu;
            },
            [sc_idx, sc_name, row, x, y, px, py, n_perv, d_store, infil, base_n, base_ds,
             gwf](SimulationContext& c) {
                c.subcatches.put_row(sc_idx, std::move(*row));
                c.subcatch_names.insert_at(sc_idx, sc_name);
                for (const auto& [key, value] : gwf)
                    c.options.ext_options[key] = value;
                put_cell(c.base_ds_perv, sc_idx, base_ds);
                put_cell(c.base_n_perv, sc_idx, base_n);
                put_cell(c.subcatch_infil_pattern, sc_idx, infil);
                put_cell(c.subcatch_d_store_pattern, sc_idx, d_store);
                put_cell(c.subcatch_n_perv_pattern, sc_idx, n_perv);
                put_cell(c.spatial.subcatch_polygon_y, sc_idx, py);
                put_cell(c.spatial.subcatch_polygon_x, sc_idx, px);
                put_cell(c.spatial.subcatch_y, sc_idx, y);
                put_cell(c.spatial.subcatch_x, sc_idx, x);
            });
    } else {
        erase_subcatch_spatial(ctx, sc_idx);
        erase_subcatch_patterns(ctx, sc_idx);
        for (const char* type : {"LATERAL", "DEEP"})
            ctx.options.ext_options.erase("GWF:" + sc_name + ":" + type);
        ctx.subcatch_names.remove_at(sc_idx);
        ctx.subcatches.erase_at(sc_idx);
    }

    // --- Step 4: renumber ---
    renumber_refs(ctx.subcatches.outlet_subcatch, sc_idx);
    renumber_refs(ctx.node_subtypes.outfalls.route_to, sc_idx);
    renumber_refs(ctx.lid_usage.subcatch_index, sc_idx);
    if (record)
        record->add({}, [sc_idx](SimulationContext& c) {
            renumber_refs_up(c.subcatches.outlet_subcatch, sc_idx);
            renumber_refs_up(c.node_subtypes.outfalls.route_to, sc_idx);
            renumber_refs_up(c.lid_usage.subcatch_index, sc_idx);
        });

    return result;
}

// ============================================================================
// DELETE — gage
// ============================================================================

CascadeResult delete_gage(SimulationContext& ctx, int gage_idx, DeleteRecord* record) {
    CascadeResult result;
    const std::string gage_name = ctx.gage_names.name_of(gage_idx);
    if (record)
        record_user_flags(ctx, "GAGE", gage_name, *record);
    moveNamedOverrides(ctx, "GAGE", gage_idx, gage_name, {});
    add_rule_refs(ctx, gage_name, result);

    // --- Step 1: nullify subcatch gage references ---
    std::vector<int> cleared_subcatches;
    const int nsc = ctx.n_subcatches();
    for (int i = 0; i < nsc; ++i) {
        if (ctx.subcatches.gage[static_cast<std::size_t>(i)] == gage_idx) {
            ctx.subcatches.gage[static_cast<std::size_t>(i)] = -1;
            result.add(SWMM_REF_SUBCATCH, i, "gage", false);
            cleared_subcatches.push_back(i);
        }
    }
    if (record && !cleared_subcatches.empty()) {
        record->add(
            [cleared_subcatches](const SimulationContext& c) {
                for (int i : cleared_subcatches)
                    if (i >= c.n_subcatches() ||
                        c.subcatches.gage[static_cast<std::size_t>(i)] != -1)
                        return false;
                return true;
            },
            [cleared_subcatches, gage_idx](SimulationContext& c) {
                for (int i : cleared_subcatches)
                    c.subcatches.gage[static_cast<std::size_t>(i)] = gage_idx;
            });
    }

    // --- Step 1b: clear hydrograph gage assignments (name-based) ---
    if (!gage_name.empty()) {
        std::vector<std::size_t> cleared_groups, cleared_entries;
        for (std::size_t i = 0; i < ctx.unit_hyds.gage_names.size(); ++i) {
            if (ctx.unit_hyds.gage_names[i] == gage_name) {
                ctx.unit_hyds.gage_names[i].clear();
                result.add(SWMM_REF_HYDROGRAPH, static_cast<int>(i), "gage_name", false);
                cleared_groups.push_back(i);
            }
        }
        for (std::size_t i = 0; i < ctx.unit_hyds.entries.size(); ++i) {
            if (ctx.unit_hyds.entries[i].gage_name == gage_name) {
                ctx.unit_hyds.entries[i].gage_name.clear();
                result.add(SWMM_REF_HYDROGRAPH, static_cast<int>(i), "uh_gage_name", false);
                cleared_entries.push_back(i);
            }
        }
        if (record && (!cleared_groups.empty() || !cleared_entries.empty())) {
            record->add(
                [cleared_groups, cleared_entries](const SimulationContext& c) {
                    for (std::size_t i : cleared_groups)
                        if (i >= c.unit_hyds.gage_names.size() ||
                            !c.unit_hyds.gage_names[i].empty())
                            return false;
                    for (std::size_t i : cleared_entries)
                        if (i >= c.unit_hyds.entries.size() ||
                            !c.unit_hyds.entries[i].gage_name.empty())
                            return false;
                    return true;
                },
                [cleared_groups, cleared_entries, gage_name](SimulationContext& c) {
                    for (std::size_t i : cleared_groups)
                        c.unit_hyds.gage_names[i] = gage_name;
                    for (std::size_t i : cleared_entries)
                        c.unit_hyds.entries[i].gage_name = gage_name;
                });
        }
    }

    // --- Step 2: erase SoA row ---
    if (record) {
        auto x = take_cell(ctx.spatial.gage_x, gage_idx);
        auto y = take_cell(ctx.spatial.gage_y, gage_idx);
        ctx.gage_names.remove_at(gage_idx);
        auto row = std::make_shared<GageData>(ctx.gages.take_row(gage_idx));
        // Counts are checked once for the whole delete by seal_delete_record.
        record->add(
            [gage_name](const SimulationContext& c) { return c.gage_names.find(gage_name) < 0; },
            [gage_idx, gage_name, row, x, y](SimulationContext& c) {
                c.gages.put_row(gage_idx, std::move(*row));
                c.gage_names.insert_at(gage_idx, gage_name);
                put_cell(c.spatial.gage_y, gage_idx, y);
                put_cell(c.spatial.gage_x, gage_idx, x);
            });
    } else {
        erase_gage_spatial(ctx, gage_idx);
        ctx.gage_names.remove_at(gage_idx);
        ctx.gages.erase_at(gage_idx);
    }

    // --- Step 3: renumber ---
    renumber_refs(ctx.subcatches.gage, gage_idx);
    if (record)
        record->add({}, [gage_idx](SimulationContext& c) {
            renumber_refs_up(c.subcatches.gage, gage_idx);
        });

    // --- Step 4: [2D_RAINFALL] rows — drop this gage's, renumber the rest ---
    if (!ctx.rainfall_2d.empty()) {
        const auto before = ctx.rainfall_2d;
        std::vector<Rainfall2DRow> after;
        for (std::size_t r = 0; r < before.size(); ++r) {
            if (before[r].gage == gage_idx) {
                result.add(SWMM_REF_RAINFALL_2D, static_cast<int>(r), "gage", true);
                continue;
            }
            after.push_back(before[r]);
            if (after.back().gage > gage_idx)
                --after.back().gage;
        }
        ctx.rainfall_2d = std::move(after);
        if (record)
            // No check: in a gage batch a later delete also changes the rows; undo runs in reverse.
            record->add({}, [before](SimulationContext& c) { c.rainfall_2d = before; });
    }

    return result;
}

// ============================================================================
// DELETE — batches (perf plan Phase A1)
// ============================================================================
// Each batch runs the per-object delete above in DESCENDING index order —
// semantics identical by construction — inside a bulk-remove scope on the
// name indexes that type can touch, so the name→index map rebuilds ONCE per
// batch instead of once per delete (the dominant K-delete cost).  The map is
// stale for the scope's duration; the delete paths are audited to perform no
// name→index lookups (name_of() reads the vector, which stays exact).

namespace {

/// Scoped begin/end_bulk_remove over the name indexes a batch touches.
class NameBulkScope {
public:
    /**
     * @brief Borrow name registries and enter deferred-removal scopes.
     *
     * Caller avoids all map-dependent lookups/mutations while these scopes are active. Allocation of
     * the pointer vector can throw before entry.
     *
     * @param[in] idxs Non-null registry pointers copied into an owned pointer vector; every registry
     *     must outlive the scope.
     */
    NameBulkScope(std::initializer_list<NameIndex*> idxs) : idxs_(idxs) {
        for (auto* n : idxs_)
            n->begin_bulk_remove();
    }
    /**
     * @brief Close each borrowed deferred-removal scope in listed order.
     *
     * Outermost closes rebuild maps. Because the destructor is implicitly noexcept, a rebuild
     * allocation exception terminates.
     */
    ~NameBulkScope() {
        for (auto* n : idxs_)
            n->end_bulk_remove();
    }
    /**
     * @brief Disallow copying deferred-removal scope ownership.
     */
    NameBulkScope(const NameBulkScope&) = delete;
    /**
     * @brief Disallow copy replacement of a deferred-removal scope.
     */
    NameBulkScope& operator=(const NameBulkScope&) = delete;

private:
    std::vector<NameIndex*> idxs_;
};

/// Dedupe + sort descending, then apply `del` per index, aggregating entries.
template <typename DeleteFn>
/**
 * @brief Deduplicate indices, sort descending and aggregate per-index deletion reports.
 *
 * No rollback if deletion or report allocation fails after earlier mutations. Does not manage
 * name-index bulk scopes itself.
 *
 * @param[in] indices Owned pre-batch indices; caller validates bounds before this helper.
 * @param[in] del Forwarding callable synchronously invoked for each unique index in descending
 *     order.
 * @return Owned concatenated impact entries in deletion order.
 */
CascadeResult delete_many_impl(std::vector<int> indices, DeleteFn&& del) {
    CascadeResult result;
    std::sort(indices.begin(), indices.end(), std::greater<int>());
    indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
    for (int idx : indices) {
        CascadeResult r = del(idx);
        for (auto& e : r.entries)
            result.entries.push_back(e);
    }
    return result;
}

} // namespace

CascadeResult delete_nodes_many(SimulationContext& ctx, std::vector<int> indices,
                                DeleteRecord* record) {
    // delete_node removes node names AND cascade-deleted link names.
    NameBulkScope scope{&ctx.node_names, &ctx.link_names};
    return delete_many_impl(std::move(indices),
                            [&ctx, record](int i) { return delete_node(ctx, i, record); });
}

CascadeResult delete_links_many(SimulationContext& ctx, std::vector<int> indices,
                                DeleteRecord* record) {
    NameBulkScope scope{&ctx.link_names};
    return delete_many_impl(std::move(indices),
                            [&ctx, record](int i) { return delete_link(ctx, i, record); });
}

CascadeResult delete_subcatches_many(SimulationContext& ctx, std::vector<int> indices,
                                     DeleteRecord* record) {
    NameBulkScope scope{&ctx.subcatch_names};
    return delete_many_impl(std::move(indices),
                            [&ctx, record](int i) { return delete_subcatch(ctx, i, record); });
}

CascadeResult delete_gages_many(SimulationContext& ctx, std::vector<int> indices,
                                DeleteRecord* record) {
    // Descending order, so undoing the steps newest first reinserts the
    // lowest index first and every later index lands where it was.
    NameBulkScope scope{&ctx.gage_names};
    return delete_many_impl(std::move(indices),
                            [&ctx, record](int i) { return delete_gage(ctx, i, record); });
}

void seal_delete_record(const SimulationContext& ctx, DeleteRecord& record) {
    record.add(
        [nodes = ctx.n_nodes(), links = ctx.n_links(), subcatches = ctx.n_subcatches(),
         gages = ctx.n_gages()](const SimulationContext& c) {
            return c.n_nodes() == nodes && c.n_links() == links && c.n_subcatches() == subcatches &&
                   c.n_gages() == gages;
        },
        {});
}

// ============================================================================
// DELETE — table/curve
// ============================================================================

CascadeResult delete_table(SimulationContext& ctx, int table_idx) {
    // --- Step 0: refuse while a curve user names the table (#325) ---
    // Conduit sections, pumps, outlets, dividers and storage units name their curve in their saved
    // rows. Clearing only the reference saved a model that did not open again (ERROR 209/119), or,
    // for a storage unit, one that turned into a zero-area FUNCTIONAL unit. Change nothing and
    // report the users instead.
    {
        CascadeResult users;
        for (const CascadeEntry& e : analyze_table_impact(ctx, table_idx).entries) {
            const std::string_view f = e.field;
            if (f == "storage_curve" || f == "divider_curve" || f == "pump_curve" ||
                f == "xsect_curve")
                users.entries.push_back(e);
        }
        if (!users.entries.empty()) {
            users.refused = true;
            return users;
        }
    }

    CascadeResult result;

    // --- Step 1: nullify the remaining cross-references ---
    const int ng = ctx.n_gages();
    for (int i = 0; i < ng; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        if (ctx.gages.ts_index[ui] == table_idx) {
            ctx.gages.ts_index[ui] = -1;
            // Clear the name-based mirror too, or the writer re-emits it.
            if (ui < ctx.gages.ts_name.size())
                ctx.gages.ts_name[ui].clear();
            result.add(SWMM_REF_GAGE, i, "ts_index", false);
        }
    }

    // External-inflow rows reference timeseries by name only.
    {
        const std::string& t_name = ctx.tables[table_idx].id;
        if (!t_name.empty()) {
            for (int i = 0; i < ctx.ext_inflows.count(); ++i) {
                const auto ui = static_cast<std::size_t>(i);
                if (ctx.ext_inflows.ts_name[ui] == t_name) {
                    ctx.ext_inflows.ts_name[ui].clear();
                    result.add(SWMM_REF_EXT_INFLOW, i, "ts_name", false);
                }
            }
        }
    }

    const int nn = ctx.n_nodes();
    for (int i = 0; i < nn; ++i) {
        switch (ctx.nodes.type[static_cast<std::size_t>(i)]) {
        case NodeType::OUTFALL: {
            // outfall param encodes table index as double for TIDAL/TIMESERIES
            const int r = ctx.node_subtypes.outfall_row(i);
            if (r >= 0) {
                const auto ur = static_cast<std::size_t>(r);
                auto& O = ctx.node_subtypes.outfalls;
                if ((O.bc_type[ur] == OutfallType::TIDAL ||
                     O.bc_type[ur] == OutfallType::TIMESERIES) &&
                    static_cast<int>(O.param[ur]) == table_idx) {
                    // -1, not 0: 0 is a valid table index and would silently
                    // re-point the outfall at whatever table is first.
                    O.param[ur] = -1.0;
                    O.param_name[ur].clear();
                    result.add(SWMM_REF_NODE, i, "outfall_param", false);
                }
            }
            break;
        }
        default:
            break;
        }
    }

    // --- Step 2: erase the table entry ---
    ctx.tables.tables.erase(ctx.tables.tables.begin() + static_cast<std::ptrdiff_t>(table_idx));
    // Every index at or past table_idx just shifted down by one, so the
    // name→index map is stale. Erase is the only non-append mutation of the
    // table store, and it is already O(n) from the renumbering below.
    ctx.tables.rebuild_index();

    // Subcatchment adjustment patterns index ctx.tables (see InpWriter tN)
    auto clear_adj = [&](std::vector<int>& v, const char* field) {
        for (std::size_t i = 0; i < v.size(); ++i) {
            if (v[i] == table_idx) {
                v[i] = -1;
                result.add(SWMM_REF_SUBCATCH, static_cast<int>(i), field, false);
            }
        }
    };
    clear_adj(ctx.subcatch_n_perv_pattern, "n_perv_pattern");
    clear_adj(ctx.subcatch_d_store_pattern, "d_store_pattern");
    clear_adj(ctx.subcatch_infil_pattern, "infil_pattern");

    // --- Step 3: renumber cross-references for indices > table_idx ---
    renumber_refs(ctx.gages.ts_index, table_idx);
    renumber_refs(ctx.node_subtypes.storages.curve, table_idx);
    renumber_refs(ctx.node_subtypes.dividers.curve, table_idx);
    renumber_refs(ctx.link_subtypes.pumps.curve, table_idx);
    renumber_refs(ctx.link_subtypes.outlets.curve, table_idx);
    renumber_refs(ctx.subcatch_n_perv_pattern, table_idx);
    renumber_refs(ctx.subcatch_d_store_pattern, table_idx);
    renumber_refs(ctx.subcatch_infil_pattern, table_idx);

    // outfall param stores table index as double for TIDAL/TIMESERIES — renumber
    {
        auto& O = ctx.node_subtypes.outfalls;
        for (int r = 0; r < O.count(); ++r) {
            const auto ur = static_cast<std::size_t>(r);
            if (O.bc_type[ur] == OutfallType::TIDAL || O.bc_type[ur] == OutfallType::TIMESERIES) {
                int ref = static_cast<int>(O.param[ur]);
                if (ref > table_idx)
                    O.param[ur] = static_cast<double>(ref - 1);
            }
        }
    }

    return result;
}

// ============================================================================
// DELETE — transect
// ============================================================================

CascadeResult delete_transect(SimulationContext& ctx, int transect_idx) {
    CascadeResult result;

    // --- Step 1: conduits whose IRREGULAR section names this transect fall back to CIRCULAR ---
    const auto ui = static_cast<std::size_t>(transect_idx);
    const std::string t_name = ctx.transects.names[ui]; // a copy: the store row is erased below
    const int nl = ctx.n_links();
    for (int i = 0; i < nl; ++i) {
        const auto li = static_cast<std::size_t>(i);
        if (section_uses_transect(ctx, li, t_name)) {
            ctx.links.xsect_curve[li] = -1;
            ctx.links.xsect_shape[li] = XsectShape::CIRCULAR;
            result.add(SWMM_REF_LINK, i, "xsect_curve[transect]", false);
        }
    }

    // --- Step 2: erase from TransectStore ---
    auto erase_ts = [&](auto& v) {
        if (ui < v.size())
            v.erase(v.begin() + static_cast<std::ptrdiff_t>(transect_idx));
    };
    // Lock-step with EVERY parallel array in TransectStore (InfraData.hpp:42)
    // — missing one here leaves every transect past the deleted index reading
    // its neighbour's value for that field (comments/encroachments/Lfactor
    // were missed once and the writer then emitted the wrong Lfactor for all
    // of them). swmm_transect_remove removes an unused transect through here too.
    erase_ts(ctx.transects.names);
    erase_ts(ctx.transects.comments);
    erase_ts(ctx.transects.n_left);
    erase_ts(ctx.transects.n_right);
    erase_ts(ctx.transects.n_channel);
    erase_ts(ctx.transects.x_left_bank);
    erase_ts(ctx.transects.x_right_bank);
    erase_ts(ctx.transects.x_left_encroachment);
    erase_ts(ctx.transects.x_right_encroachment);
    erase_ts(ctx.transects.x_factor);
    erase_ts(ctx.transects.y_factor);
    erase_ts(ctx.transects.length_factor);
    erase_ts(ctx.transects.stations);
    erase_ts(ctx.transects.elevations);

    // --- Step 3: erase the transect's built table, and move later section tables down one ---
    // The resolver builds transect_tables store-aligned at open, so slot transect_idx holds this
    // transect's table only when the names match (the test swmm_link_set_xsect uses). A transect
    // added after open has no table there: that slot is another section's, and is kept.
    if (ui < ctx.transect_tables.size() && ctx.transect_tables[ui].name == t_name) {
        ctx.transect_tables.erase(ctx.transect_tables.begin() +
                                  static_cast<std::ptrdiff_t>(transect_idx));
        // Every tabulated section past the erased slot moves down one, STREET included.
        for (int i = 0; i < nl; ++i) {
            const auto li = static_cast<std::size_t>(i);
            const XsectShape s = ctx.links.xsect_shape[li];
            if ((s == XsectShape::IRREGULAR || s == XsectShape::CUSTOM ||
                 s == XsectShape::STREET_XSECT) &&
                ctx.links.xsect_curve[li] > transect_idx)
                --ctx.links.xsect_curve[li];
        }
    }

    return result;
}

// ============================================================================
// Helpers for flat [object x pollutant] / [object x landuse] matrices
// ============================================================================

// Erase column `col` from a flat row-major [n_rows x n_cols] matrix.
// No-op unless the vector is sized exactly n_rows * n_cols.
template <class T>
/**
 * @brief Erase one column of a flat row-major matrix when its shape matches.
 *
 * Moves surviving values in place and reduces vector size. Does not update any external dimension
 * metadata.
 *
 * @param[in,out] v Owned flat vector; no-op when its size differs from n_rows*n_cols.
 * @param[in] n_rows Nonnegative row count with representable size product.
 * @param[in] n_cols Nonnegative column count; a matching <=1-column matrix is cleared by column
 *     erasure.
 * @param[in] col Valid zero-based column index; caller validates before entry.
 */
static void erase_matrix_column(std::vector<T>& v, int n_rows, int n_cols, int col) {
    if (n_cols <= 1) {
        if (static_cast<int>(v.size()) == n_rows * n_cols)
            v.clear();
        return;
    }
    if (v.size() != static_cast<std::size_t>(n_rows) * static_cast<std::size_t>(n_cols))
        return;
    std::size_t w = 0;
    for (std::size_t r = 0; r < static_cast<std::size_t>(n_rows); ++r)
        for (std::size_t c = 0; c < static_cast<std::size_t>(n_cols); ++c)
            if (c != static_cast<std::size_t>(col))
                v[w++] = std::move(v[r * static_cast<std::size_t>(n_cols) + c]);
    v.resize(w);
}

// Erase row `row` from a flat row-major [n_rows x n_cols] matrix.
template <class T>
/**
 * @brief Erase one row of a flat row-major matrix when its shape matches.
 *
 * Moves surviving values in place and reduces vector size. Does not update any external dimension
 * metadata.
 *
 * @param[in,out] v Owned flat vector; no-op when its size differs from n_rows*n_cols.
 * @param[in] n_rows Nonnegative row count with representable size product.
 * @param[in] n_cols Nonnegative column count; a matching <=1-column matrix is cleared by column
 *     erasure.
 * @param[in] row Valid zero-based row index; caller validates before entry.
 */
static void erase_matrix_row(std::vector<T>& v, int n_rows, int n_cols, int row) {
    if (v.size() != static_cast<std::size_t>(n_rows) * static_cast<std::size_t>(n_cols))
        return;
    const auto first = v.begin() + static_cast<std::ptrdiff_t>(row) * n_cols;
    v.erase(first, first + n_cols);
}

// ============================================================================
// ANALYZE / DELETE — pollutant
// ============================================================================

// Shared scan so analyze and delete report identical impact sets.
/**
 * @brief Test whether a LID treatment target or compiled expression references a pollutant.
 *
 * @param[in] ctx Borrowed context with aligned object/reference stores; no concurrent edits during
 *     this read.
 * @param[in] rule Borrowed per-layer treatment row; target name and optional expression are
 *     examined.
 * @param[in] pollutant Existing zero-based pollutant index.
 * @return True for target-name match or parsed C_POLLUT/R_POLLUT token reference; false for
 *     empty/unparseable expression with no target match.
 */
static bool layer_rule_uses_pollutant(const SimulationContext& ctx, const LidLayerTreatment& rule,
                                      int pollutant) {
    if (ctx.pollutant_names.find(rule.pollutant) == pollutant)
        return true;
    treatment::TreatExpr expr;
    if (rule.expression.empty() ||
        treatment::parse(rule.expression, expr, ctx.pollutant_names.names()) != 0)
        return false;
    return std::any_of(expr.tokens.begin(), expr.tokens.end(), [&](const auto& token) {
        return (token.var == treatment::TreatVar::C_POLLUT ||
                token.var == treatment::TreatVar::R_POLLUT) &&
               token.pollut_ref == pollutant;
    });
}

/**
 * @brief Append supported pollutant reference sites without changing model data.
 *
 * Scans buildup/washoff/treatment, LID layer/removal and co-pollutant rows plus exact-case
 * constituent inflows. Does not certify completeness of model validation or deduplicate all
 * referencing objects.
 *
 * @param[in] ctx Borrowed context with aligned object/reference stores; no concurrent edits during
 *     this read.
 * @param[in] pollut_idx Existing zero-based pollutant index supplied by the caller.
 * @param[in,out] result Owned report sink; existing entries are retained.
 */
static void scan_pollutant_refs(const SimulationContext& ctx, int pollut_idx,
                                CascadeResult& result) {
    const int np = ctx.n_pollutants();
    const std::string& pname = ctx.pollutant_names.name_of(pollut_idx);

    // Buildup / washoff functions per (landuse x pollutant)
    if (ctx.buildup.n_pollutants == np) {
        for (int lu = 0; lu < ctx.buildup.n_landuses; ++lu) {
            const auto k = static_cast<std::size_t>(lu) * np + static_cast<std::size_t>(pollut_idx);
            if (k < ctx.buildup.func_type.size() && ctx.buildup.func_type[k] != 0)
                result.add(SWMM_REF_LANDUSE, lu, "buildup", true);
        }
    }
    if (ctx.washoff.n_pollutants == np) {
        for (int lu = 0; lu < ctx.washoff.n_landuses; ++lu) {
            const auto k = static_cast<std::size_t>(lu) * np + static_cast<std::size_t>(pollut_idx);
            if (k < ctx.washoff.func_type.size() && ctx.washoff.func_type[k] != 0)
                result.add(SWMM_REF_LANDUSE, lu, "washoff", true);
        }
    }

    // Treatment expressions per (node x pollutant)
    if (ctx.treatment.n_pollutants == np) {
        for (int n = 0; n < ctx.treatment.n_nodes; ++n) {
            const auto k = static_cast<std::size_t>(n) * np + static_cast<std::size_t>(pollut_idx);
            if (k < ctx.treatment.expressions.size() && !ctx.treatment.expressions[k].empty())
                result.add(SWMM_REF_TREATMENT, n, "expression", true);
        }
    }

    for (int i = 0; i < static_cast<int>(ctx.lid_controls.node_layers.size()); ++i)
        for (const auto& layer : ctx.lid_controls.node_layers[i])
            for (const auto& rule : layer.treatment)
                if (layer_rule_uses_pollutant(ctx, rule, pollut_idx))
                    result.add(SWMM_REF_LID_CONTROL, i, "layer treatment", false);

    // Co-pollutant references
    for (int i = 0; i < np; ++i) {
        if (i == pollut_idx)
            continue;
        if (static_cast<std::size_t>(i) < ctx.pollutants.co_pollut.size() &&
            ctx.pollutants.co_pollut[static_cast<std::size_t>(i)] == pollut_idx)
            result.add(SWMM_REF_POLLUTANT, i, "co_pollut", false);
    }

    // Inflow rows keyed by constituent name
    for (int i = ctx.ext_inflows.count() - 1; i >= 0; --i)
        if (ctx.ext_inflows.constituent[static_cast<std::size_t>(i)] == pname)
            result.add(SWMM_REF_EXT_INFLOW, i, "constituent", true);
    for (int i = ctx.dwf_inflows.count() - 1; i >= 0; --i)
        if (ctx.dwf_inflows.constituent[static_cast<std::size_t>(i)] == pname)
            result.add(SWMM_REF_DWF_INFLOW, i, "constituent", true);

    // LID pollutant-removal pairs (removals is lazily sized — may be shorter
    // than count())
    for (int i = 0; i < static_cast<int>(ctx.lid_controls.removals.size()); ++i) {
        const auto& pairs = ctx.lid_controls.removals[static_cast<std::size_t>(i)];
        for (const auto& pr : pairs) {
            if (pr.first == pollut_idx) {
                result.add(SWMM_REF_LID_CONTROL, i, "removals", false);
                break;
            }
        }
    }
}

CascadeResult analyze_pollutant_impact(const SimulationContext& ctx, int pollut_idx) {
    CascadeResult result;
    scan_pollutant_refs(ctx, pollut_idx, result);
    return result;
}

CascadeResult delete_pollutant(SimulationContext& ctx, int pollut_idx) {
    CascadeResult result;
    scan_pollutant_refs(ctx, pollut_idx, result);

    const int np = ctx.n_pollutants();
    const std::string pname = ctx.pollutant_names.name_of(pollut_idx);

    for (int row = ctx.initial_quality.count() - 1; row >= 0; --row) {
        if (ctx.initial_quality.kind[row] == pollut_idx)
            ctx.initial_quality.erase(row);
        else if (ctx.initial_quality.kind[row] > pollut_idx)
            --ctx.initial_quality.kind[row];
    }

    // --- Step 1: cascade-delete inflow rows keyed by constituent name ---
    for (int i = ctx.ext_inflows.count() - 1; i >= 0; --i)
        if (ctx.ext_inflows.constituent[static_cast<std::size_t>(i)] == pname)
            ctx.ext_inflows.erase(i);
    for (int i = ctx.dwf_inflows.count() - 1; i >= 0; --i)
        if (ctx.dwf_inflows.constituent[static_cast<std::size_t>(i)] == pname)
            ctx.dwf_inflows.erase(i);

    // --- Step 2: re-pack the per-pollutant dimension of quality matrices ---
    if (ctx.buildup.n_pollutants == np) {
        auto& B = ctx.buildup;
        erase_matrix_column(B.func_type, B.n_landuses, np, pollut_idx);
        erase_matrix_column(B.coeff1, B.n_landuses, np, pollut_idx);
        erase_matrix_column(B.coeff2, B.n_landuses, np, pollut_idx);
        erase_matrix_column(B.coeff3, B.n_landuses, np, pollut_idx);
        erase_matrix_column(B.normalizer, B.n_landuses, np, pollut_idx);
        B.n_pollutants = np - 1;
    }
    if (ctx.washoff.n_pollutants == np) {
        auto& W = ctx.washoff;
        erase_matrix_column(W.func_type, W.n_landuses, np, pollut_idx);
        erase_matrix_column(W.coeff, W.n_landuses, np, pollut_idx);
        erase_matrix_column(W.expon, W.n_landuses, np, pollut_idx);
        erase_matrix_column(W.sweep_effic, W.n_landuses, np, pollut_idx);
        erase_matrix_column(W.bmp_effic, W.n_landuses, np, pollut_idx);
        W.n_pollutants = np - 1;
    }
    if (ctx.treatment.n_pollutants == np) {
        auto& T = ctx.treatment;
        erase_matrix_column(T.expressions, T.n_nodes, np, pollut_idx);
        erase_matrix_column(T.compiled, T.n_nodes, np, pollut_idx);
        if (static_cast<int>(T.cin.size()) == np)
            T.cin.erase(T.cin.begin() + pollut_idx);
        if (static_cast<int>(T.removal.size()) == np)
            T.removal.erase(T.removal.begin() + pollut_idx);
        T.n_pollutants = np - 1;
    }

    // Per-object quality state, including authored [LOADINGS] initial buildup:
    // erase columns rather than re-zeroing surviving pollutant assignments.
    if (ctx.subcatches.conc_n_pollutants == np) {
        auto& S = ctx.subcatches;
        const int n = S.count();
        erase_matrix_column(S.conc, n, np, pollut_idx);
        erase_matrix_column(S.conc_old, n, np, pollut_idx);
        erase_matrix_column(S.init_loading, n, np, pollut_idx);
        erase_matrix_column(S.ponded_qual, n, np, pollut_idx);
        erase_matrix_column(S.runon_qual_rate, n, np, pollut_idx);
        erase_matrix_column(S.lid_drain_runon_qual, n, np, pollut_idx);
        erase_matrix_column(S.outfall_runon_qual, n, np, pollut_idx);
        erase_matrix_column(S.washoff_load, n, np, pollut_idx);
        S.conc_n_pollutants = np - 1;
    }
    if (ctx.nodes.conc_n_pollutants == np) {
        auto& N = ctx.nodes;
        const int n = N.count();
        erase_matrix_column(N.conc, n, np, pollut_idx);
        erase_matrix_column(N.conc_old, n, np, pollut_idx);
        erase_matrix_column(N.user_conc_mass_flux, n, np, pollut_idx);
        erase_matrix_column(N.qual_mass_in, n, np, pollut_idx);
        erase_matrix_column(N.iface_qual_mass, n, np, pollut_idx);
        erase_matrix_column(N.lid_drain_qual_load, n, np, pollut_idx);
        N.conc_n_pollutants = np - 1;
    }
    if (ctx.links.conc_n_pollutants == np) {
        auto& L = ctx.links;
        const int n = L.count();
        erase_matrix_column(L.conc, n, np, pollut_idx);
        erase_matrix_column(L.conc_old, n, np, pollut_idx);
        L.conc_n_pollutants = np - 1;
    }

    // --- Step 3: nullify co-pollutant references, drop LID removal pairs ---
    for (std::size_t i = 0; i < ctx.pollutants.co_pollut.size(); ++i) {
        if (static_cast<int>(i) == pollut_idx)
            continue;
        if (ctx.pollutants.co_pollut[i] == pollut_idx) {
            ctx.pollutants.co_pollut[i] = -1;
            if (i < ctx.pollutants.co_frac.size())
                ctx.pollutants.co_frac[i] = 0.0;
        }
    }
    for (int i = 0; i < static_cast<int>(ctx.lid_controls.removals.size()); ++i) {
        auto& pairs = ctx.lid_controls.removals[static_cast<std::size_t>(i)];
        pairs.erase(std::remove_if(
                        pairs.begin(), pairs.end(),
                        [&](const std::pair<int, double>& pr) { return pr.first == pollut_idx; }),
                    pairs.end());
        for (auto& pr : pairs)
            if (pr.first > pollut_idx)
                --pr.first;
    }

    for (auto& stack : ctx.lid_controls.node_layers)
        for (auto& layer : stack)
            layer.treatment.erase(std::remove_if(layer.treatment.begin(), layer.treatment.end(),
                                                 [&](const auto& rule) {
                                                     return layer_rule_uses_pollutant(ctx, rule,
                                                                                      pollut_idx);
                                                 }),
                                  layer.treatment.end());
    for (auto& state : ctx.node_subtypes.storages.lid_state) {
        erase_matrix_column(state.quality_mass, static_cast<int>(state.cells.size()), np,
                            pollut_idx);
        state.quality_outlet_conc.clear();
    }

    // --- Step 4: erase the pollutant's own definition row ---
    {
        auto& P = ctx.pollutants;
        const auto ui = static_cast<std::size_t>(pollut_idx);
        auto e = [&](auto& v) {
            if (ui < v.size())
                v.erase(v.begin() + static_cast<std::ptrdiff_t>(pollut_idx));
        };
        e(P.units);
        e(P.unit_declaration_valid);
        e(P.mwt);
        e(P.k_decay);
        e(P.c_rain);
        e(P.c_gw);
        e(P.c_rdii);
        e(P.c_dwf);
        e(P.init_conc);
        e(P.co_pollut);
        e(P.co_frac);
        e(P.snow_only);
        e(P.comments);
    }
    ctx.pollutant_names.remove_at(pollut_idx);

    // --- Step 5: renumber co-pollutant references ---
    renumber_refs(ctx.pollutants.co_pollut, pollut_idx);

    return result;
}

// ============================================================================
// ANALYZE / DELETE — time pattern
// ============================================================================

// Every pattern-name reference site. Mirrors for_each_pattern_name_ref in
// openswmm_tables_impl.cpp; kept here so analyze/delete report per-site
// impact entries.
/**
 * @brief Append supported pattern reference sites without changing model data.
 *
 * Scans exact-case external/DWF/aquifer/evaporation pattern references. Does not certify
 * completeness of model validation or deduplicate all referencing objects.
 *
 * @param[in] ctx Borrowed context with aligned object/reference stores; no concurrent edits during
 *     this read.
 * @param[in] pattern_idx Existing zero-based pattern index supplied by the caller.
 * @param[in,out] result Owned report sink; existing entries are retained.
 */
static void scan_pattern_refs(const SimulationContext& ctx, int pattern_idx,
                              CascadeResult& result) {
    const std::string& name = ctx.patterns.names[static_cast<std::size_t>(pattern_idx)];
    if (name.empty())
        return;
    for (int i = 0; i < ctx.ext_inflows.count(); ++i)
        if (ctx.ext_inflows.pattern_name[static_cast<std::size_t>(i)] == name)
            result.add(SWMM_REF_EXT_INFLOW, i, "pattern_name", false);
    for (int i = 0; i < ctx.dwf_inflows.count(); ++i) {
        const auto ui = static_cast<std::size_t>(i);
        if (ctx.dwf_inflows.pat1[ui] == name)
            result.add(SWMM_REF_DWF_INFLOW, i, "pat1", false);
        if (ctx.dwf_inflows.pat2[ui] == name)
            result.add(SWMM_REF_DWF_INFLOW, i, "pat2", false);
        if (ctx.dwf_inflows.pat3[ui] == name)
            result.add(SWMM_REF_DWF_INFLOW, i, "pat3", false);
        if (ctx.dwf_inflows.pat4[ui] == name)
            result.add(SWMM_REF_DWF_INFLOW, i, "pat4", false);
    }
    for (int i = 0; i < ctx.aquifers.count(); ++i)
        if (ctx.aquifers.upper_evap_pat[static_cast<std::size_t>(i)] == name)
            result.add(SWMM_REF_AQUIFER, i, "upper_evap_pat", false);
    if (ctx.options.evap_recovery_pat == name)
        result.add(SWMM_REF_PATTERN, -1, "options.evap_recovery_pat", false);
}

CascadeResult analyze_pattern_impact(const SimulationContext& ctx, int pattern_idx) {
    CascadeResult result;
    scan_pattern_refs(ctx, pattern_idx, result);
    return result;
}

CascadeResult delete_pattern(SimulationContext& ctx, int pattern_idx) {
    CascadeResult result;
    scan_pattern_refs(ctx, pattern_idx, result);

    const std::string name = ctx.patterns.names[static_cast<std::size_t>(pattern_idx)];

    // --- Step 1: clear name-based references ---
    if (!name.empty()) {
        for (auto& s : ctx.ext_inflows.pattern_name)
            if (s == name)
                s.clear();
        for (auto& s : ctx.dwf_inflows.pat1)
            if (s == name)
                s.clear();
        for (auto& s : ctx.dwf_inflows.pat2)
            if (s == name)
                s.clear();
        for (auto& s : ctx.dwf_inflows.pat3)
            if (s == name)
                s.clear();
        for (auto& s : ctx.dwf_inflows.pat4)
            if (s == name)
                s.clear();
        for (auto& s : ctx.aquifers.upper_evap_pat)
            if (s == name)
                s.clear();
        if (ctx.options.evap_recovery_pat == name)
            ctx.options.evap_recovery_pat.clear();
    }

    // --- Step 2: erase the pattern row ---
    const auto u = static_cast<std::size_t>(pattern_idx);
    ctx.patterns.names.erase(ctx.patterns.names.begin() + static_cast<std::ptrdiff_t>(u));
    ctx.patterns.types.erase(ctx.patterns.types.begin() + static_cast<std::ptrdiff_t>(u));
    ctx.patterns.factors.erase(ctx.patterns.factors.begin() + static_cast<std::ptrdiff_t>(u));

    // Patterns are referenced by name everywhere — no index renumbering needed.
    return result;
}

// ============================================================================
// ANALYZE / DELETE — aquifer
// ============================================================================

CascadeResult analyze_aquifer_impact(const SimulationContext& ctx, int aquifer_idx) {
    CascadeResult result;
    for (std::size_t i = 0; i < ctx.subcatches.gw_aquifer.size(); ++i)
        if (ctx.subcatches.gw_aquifer[i] == aquifer_idx)
            result.add(SWMM_REF_SUBCATCH, static_cast<int>(i), "gw_aquifer", false);
    return result;
}

CascadeResult delete_aquifer(SimulationContext& ctx, int aquifer_idx) {
    CascadeResult result;

    // --- Step 1: nullify subcatchment references (drops their groundwater) ---
    for (std::size_t i = 0; i < ctx.subcatches.gw_aquifer.size(); ++i) {
        if (ctx.subcatches.gw_aquifer[i] == aquifer_idx) {
            ctx.subcatches.gw_aquifer[i] = -1;
            result.add(SWMM_REF_SUBCATCH, static_cast<int>(i), "gw_aquifer", false);
        }
    }

    // --- Step 2: erase the aquifer row ---
    {
        auto& A = ctx.aquifers;
        const auto ui = static_cast<std::size_t>(aquifer_idx);
        auto e = [&](auto& v) {
            if (ui < v.size())
                v.erase(v.begin() + static_cast<std::ptrdiff_t>(aquifer_idx));
        };
        e(A.names);
        e(A.porosity);
        e(A.wilting_point);
        e(A.field_capacity);
        e(A.conductivity);
        e(A.conduct_slope);
        e(A.tension_slope);
        e(A.upper_evap);
        e(A.lower_evap);
        e(A.lower_loss);
        e(A.bottom_elev);
        e(A.water_table_elev);
        e(A.upper_moist);
        e(A.upper_evap_pat);
    }
    ctx.aquifer_names.remove_at(aquifer_idx);

    // --- Step 3: renumber ---
    renumber_refs(ctx.subcatches.gw_aquifer, aquifer_idx);

    return result;
}

// ============================================================================
// ANALYZE / DELETE — snowpack
// ============================================================================

CascadeResult analyze_snowpack_impact(const SimulationContext& ctx, int snowpack_idx) {
    CascadeResult result;
    for (std::size_t i = 0; i < ctx.subcatches.snowpack.size(); ++i)
        if (ctx.subcatches.snowpack[i] == snowpack_idx)
            result.add(SWMM_REF_SUBCATCH, static_cast<int>(i), "snowpack", false);
    return result;
}

CascadeResult delete_snowpack(SimulationContext& ctx, int snowpack_idx) {
    CascadeResult result;

    // --- Step 1: nullify subcatchment references (index + raw-name mirror) ---
    for (std::size_t i = 0; i < ctx.subcatches.snowpack.size(); ++i) {
        if (ctx.subcatches.snowpack[i] == snowpack_idx) {
            ctx.subcatches.snowpack[i] = -1;
            if (i < ctx.subcatches.snowpack_name.size())
                ctx.subcatches.snowpack_name[i].clear();
            result.add(SWMM_REF_SUBCATCH, static_cast<int>(i), "snowpack", false);
        }
    }

    // --- Step 2: erase the snowpack row ---
    {
        auto& S = ctx.snowpacks;
        const auto ui = static_cast<std::size_t>(snowpack_idx);
        auto e = [&](auto& v) {
            if (ui < v.size())
                v.erase(v.begin() + static_cast<std::ptrdiff_t>(snowpack_idx));
        };
        e(S.names);
        e(S.plowable);
        e(S.impervious);
        e(S.pervious);
        e(S.removal);
        e(S.removal_subcatch);
    }
    ctx.snowpack_names.remove_at(snowpack_idx);

    // --- Step 3: renumber ---
    renumber_refs(ctx.subcatches.snowpack, snowpack_idx);

    return result;
}

// ============================================================================
// ANALYZE / DELETE — LID control
// ============================================================================

CascadeResult analyze_lid_impact(const SimulationContext& ctx, int lid_idx) {
    CascadeResult result;
    for (int i = ctx.lid_usage.count() - 1; i >= 0; --i)
        if (ctx.lid_usage.lid_index[static_cast<std::size_t>(i)] == lid_idx)
            result.add(SWMM_REF_LID_USAGE, i, "lid_index", true);
    const auto& st = ctx.node_subtypes.storages;
    for (int r = 0; r < st.count(); ++r)
        if (st.lid[r].control == lid_idx)
            result.add(SWMM_REF_NODE, st.node_idx[r], "lid_control", false);
    return result;
}

CascadeResult delete_lid(SimulationContext& ctx, int lid_idx) {
    CascadeResult result;

    // --- Step 1: cascade-delete usage rows referencing this control ---
    for (int i = ctx.lid_usage.count() - 1; i >= 0; --i) {
        if (ctx.lid_usage.lid_index[static_cast<std::size_t>(i)] == lid_idx) {
            result.add(SWMM_REF_LID_USAGE, i, "lid_index", true);
            erase_lid_usage(ctx, i);
        }
    }

    for (int r = 0; r < ctx.node_subtypes.storages.count(); ++r) {
        auto& st = ctx.node_subtypes.storages;
        if (st.lid[r].control != lid_idx)
            continue;
        const int n = st.node_idx[r];
        result.add(SWMM_REF_NODE, n, "lid_control", false);
        st.lid_state[r] = {};
        ctx.nodes.full_volume[n] = 0.0;
        auto& anchors = ctx.lid_node_outlets;
        anchors.erase(std::remove_if(anchors.begin(), anchors.end(),
                                     [&](const auto& a) {
                                         return ctx.links.node1[a.link] == n ||
                                                ctx.links.node2[a.link] == n;
                                     }),
                      anchors.end());
    }

    // --- Step 2: erase the LID control row ---
    {
        auto& L = ctx.lid_controls;
        const auto ui = static_cast<std::size_t>(lid_idx);
        auto e = [&](auto& v) {
            if (ui < v.size())
                v.erase(v.begin() + static_cast<std::ptrdiff_t>(lid_idx));
        };
        e(L.names);
        e(L.lid_type);
        e(L.surface);
        e(L.soil);
        e(L.pavement);
        e(L.storage);
        e(L.drain);
        e(L.drainmat);
        e(L.removals);
        e(L.removals_by_name);
        e(L.node_layers);
    }
    auto& reaction = ctx.reactions;
    reaction.lid_controls.erase(
        std::remove(reaction.lid_controls.begin(), reaction.lid_controls.end(), lid_idx),
        reaction.lid_controls.end());
    for (auto& control : reaction.lid_controls)
        if (control > lid_idx)
            --control;
    reaction.lid_laws.erase(std::remove_if(reaction.lid_laws.begin(), reaction.lid_laws.end(),
                                           [&](const auto& law) { return law.control == lid_idx; }),
                            reaction.lid_laws.end());
    for (auto& law : reaction.lid_laws)
        if (law.control > lid_idx)
            --law.control;
    ctx.lid_names.remove_at(lid_idx);

    // --- Step 3: renumber ---
    renumber_refs(ctx.lid_usage.lid_index, lid_idx);
    for (auto& cfg : ctx.node_subtypes.storages.lid) {
        if (cfg.control == lid_idx)
            cfg = LidNodeConfig{};
        else if (cfg.control > lid_idx)
            --cfg.control;
    }

    return result;
}

// ============================================================================
// ANALYZE / DELETE — street
// ============================================================================

CascadeResult analyze_street_impact(const SimulationContext& ctx, int street_idx) {
    CascadeResult result;
    for (int i = ctx.inlet_usages.count() - 1; i >= 0; --i)
        if (ctx.inlet_usages.street_index[static_cast<std::size_t>(i)] == street_idx)
            result.add(SWMM_REF_INLET_USAGE, i, "street_index", true);
    // Conduits with a STREET cross-section reference the street by name
    // (held in pump_curve_name — see PostParseResolver).
    const std::string& s_name = ctx.streets.names[static_cast<std::size_t>(street_idx)];
    if (!s_name.empty()) {
        for (int i = 0; i < ctx.n_links(); ++i) {
            const auto ui = static_cast<std::size_t>(i);
            if (ctx.links.xsect_shape[ui] == XsectShape::STREET_XSECT &&
                ui < ctx.links.pump_curve_name.size() && ctx.links.pump_curve_name[ui] == s_name)
                result.add(SWMM_REF_LINK, i, "xsect_street", false);
        }
    }
    return result;
}

CascadeResult delete_street(SimulationContext& ctx, int street_idx) {
    CascadeResult result;

    // --- Step 1: cascade-delete inlet-usage rows on this street ---
    // (consistent with link delete, which also cascades usage rows)
    for (int i = ctx.inlet_usages.count() - 1; i >= 0; --i) {
        if (ctx.inlet_usages.street_index[static_cast<std::size_t>(i)] == street_idx) {
            result.add(SWMM_REF_INLET_USAGE, i, "street_index", true);
            erase_inlet_usage(ctx, i);
        }
    }

    // --- Step 1b: reset STREET cross-sections that reference this street by
    //              name (mirrors transect delete: fall back to CIRCULAR) ---
    {
        const std::string s_name = ctx.streets.names[static_cast<std::size_t>(street_idx)];
        if (!s_name.empty()) {
            for (int i = 0; i < ctx.n_links(); ++i) {
                const auto ui = static_cast<std::size_t>(i);
                if (ctx.links.xsect_shape[ui] == XsectShape::STREET_XSECT &&
                    ui < ctx.links.pump_curve_name.size() &&
                    ctx.links.pump_curve_name[ui] == s_name) {
                    ctx.links.pump_curve_name[ui].clear();
                    ctx.links.xsect_shape[ui] = XsectShape::CIRCULAR;
                    ctx.links.xsect_curve[ui] = -1;
                    result.add(SWMM_REF_LINK, i, "xsect_street", false);
                }
            }
        }
    }

    // --- Step 2: erase the street row ---
    {
        auto& S = ctx.streets;
        const auto ui = static_cast<std::size_t>(street_idx);
        auto e = [&](auto& v) {
            if (ui < v.size())
                v.erase(v.begin() + static_cast<std::ptrdiff_t>(street_idx));
        };
        e(S.names);
        e(S.t_crown);
        e(S.h_curb);
        e(S.sx);
        e(S.n_road);
        e(S.gutter_depres);
        e(S.gutter_width);
        e(S.sides);
        e(S.back_width);
        e(S.back_slope);
        e(S.back_n);
    }

    // --- Step 3: renumber ---
    renumber_refs(ctx.inlet_usages.street_index, street_idx);

    return result;
}

// ============================================================================
// ANALYZE / DELETE — inlet design
// ============================================================================

CascadeResult analyze_inlet_impact(const SimulationContext& ctx, int inlet_idx) {
    CascadeResult result;
    for (int i = ctx.inlet_usages.count() - 1; i >= 0; --i)
        if (ctx.inlet_usages.design_index[static_cast<std::size_t>(i)] == inlet_idx)
            result.add(SWMM_REF_INLET_USAGE, i, "design_index", true);
    return result;
}

CascadeResult delete_inlet(SimulationContext& ctx, int inlet_idx) {
    CascadeResult result;

    // --- Step 1: cascade-delete usage rows referencing this design ---
    for (int i = ctx.inlet_usages.count() - 1; i >= 0; --i) {
        if (ctx.inlet_usages.design_index[static_cast<std::size_t>(i)] == inlet_idx) {
            result.add(SWMM_REF_INLET_USAGE, i, "design_index", true);
            erase_inlet_usage(ctx, i);
        }
    }

    // --- Step 2: erase the inlet-design row ---
    ctx.inlets.erase_row(inlet_idx);

    // --- Step 3: renumber ---
    renumber_refs(ctx.inlet_usages.design_index, inlet_idx);

    return result;
}

// ============================================================================
// ANALYZE / DELETE — land use
// ============================================================================

/**
 * @brief Append supported landuse reference sites without changing model data.
 *
 * Scans active buildup/washoff functions and positive coverage entries. Does not certify
 * completeness of model validation or deduplicate all referencing objects.
 *
 * @param[in] ctx Borrowed context with aligned object/reference stores; no concurrent edits during
 *     this read.
 * @param[in] landuse_idx Existing zero-based landuse index supplied by the caller.
 * @param[in,out] result Owned report sink; existing entries are retained.
 */
static void scan_landuse_refs(const SimulationContext& ctx, int landuse_idx,
                              CascadeResult& result) {
    const int np = ctx.n_pollutants();
    if (ctx.buildup.n_landuses > landuse_idx && ctx.buildup.n_pollutants == np) {
        for (int p = 0; p < np; ++p) {
            const auto k = static_cast<std::size_t>(landuse_idx) * np + static_cast<std::size_t>(p);
            if (k < ctx.buildup.func_type.size() && ctx.buildup.func_type[k] != 0)
                result.add(SWMM_REF_POLLUTANT, p, "buildup", true);
        }
    }
    if (ctx.washoff.n_landuses > landuse_idx && ctx.washoff.n_pollutants == np) {
        for (int p = 0; p < np; ++p) {
            const auto k = static_cast<std::size_t>(landuse_idx) * np + static_cast<std::size_t>(p);
            if (k < ctx.washoff.func_type.size() && ctx.washoff.func_type[k] != 0)
                result.add(SWMM_REF_POLLUTANT, p, "washoff", true);
        }
    }
    const int nlu = ctx.subcatches.coverage_n_landuses;
    if (nlu > landuse_idx) {
        for (int sc = 0; sc < ctx.n_subcatches(); ++sc) {
            const auto k =
                static_cast<std::size_t>(sc) * nlu + static_cast<std::size_t>(landuse_idx);
            if (k < ctx.subcatches.coverage.size() && ctx.subcatches.coverage[k] > 0.0)
                result.add(SWMM_REF_SUBCATCH, sc, "coverage", false);
        }
    }
}

CascadeResult analyze_landuse_impact(const SimulationContext& ctx, int landuse_idx) {
    CascadeResult result;
    scan_landuse_refs(ctx, landuse_idx, result);
    return result;
}

CascadeResult delete_landuse(SimulationContext& ctx, int landuse_idx) {
    CascadeResult result;
    scan_landuse_refs(ctx, landuse_idx, result);
    auto& laws = ctx.reactions.buildup_laws;
    laws.erase(std::remove_if(laws.begin(), laws.end(),
                              [&](const auto& l) { return l.landuse == landuse_idx; }),
               laws.end());
    for (auto& l : laws)
        if (l.landuse > landuse_idx)
            --l.landuse;

    const int np = ctx.n_pollutants();

    // --- Step 1: re-pack the per-landuse dimension of quality matrices ---
    if (ctx.buildup.n_landuses > landuse_idx && ctx.buildup.n_pollutants == np) {
        auto& B = ctx.buildup;
        erase_matrix_row(B.func_type, B.n_landuses, np, landuse_idx);
        erase_matrix_row(B.coeff1, B.n_landuses, np, landuse_idx);
        erase_matrix_row(B.coeff2, B.n_landuses, np, landuse_idx);
        erase_matrix_row(B.coeff3, B.n_landuses, np, landuse_idx);
        erase_matrix_row(B.normalizer, B.n_landuses, np, landuse_idx);
        --B.n_landuses;
    }
    if (ctx.washoff.n_landuses > landuse_idx && ctx.washoff.n_pollutants == np) {
        auto& W = ctx.washoff;
        erase_matrix_row(W.func_type, W.n_landuses, np, landuse_idx);
        erase_matrix_row(W.coeff, W.n_landuses, np, landuse_idx);
        erase_matrix_row(W.expon, W.n_landuses, np, landuse_idx);
        erase_matrix_row(W.sweep_effic, W.n_landuses, np, landuse_idx);
        erase_matrix_row(W.bmp_effic, W.n_landuses, np, landuse_idx);
        --W.n_landuses;
    }
    // BW-MSX: the reactions-component species' surface parameters share the
    // land-use dimension ([lu * n_species + m]); re-pack them the same way.
    {
        auto& M = ctx.reactions.surface;
        if (M.n_landuses > landuse_idx && M.n_species > 0) {
            const int nm = M.n_species;
            erase_matrix_row(M.bu_type, M.n_landuses, nm, landuse_idx);
            erase_matrix_row(M.bu_c1, M.n_landuses, nm, landuse_idx);
            erase_matrix_row(M.bu_c2, M.n_landuses, nm, landuse_idx);
            erase_matrix_row(M.bu_c3, M.n_landuses, nm, landuse_idx);
            erase_matrix_row(M.bu_normalizer, M.n_landuses, nm, landuse_idx);
            erase_matrix_row(M.bu_max_days, M.n_landuses, nm, landuse_idx);
            erase_matrix_row(M.wo_type, M.n_landuses, nm, landuse_idx);
            erase_matrix_row(M.wo_coeff, M.n_landuses, nm, landuse_idx);
            erase_matrix_row(M.wo_expon, M.n_landuses, nm, landuse_idx);
            erase_matrix_row(M.wo_sweep_effic, M.n_landuses, nm, landuse_idx);
            erase_matrix_row(M.wo_bmp_effic, M.n_landuses, nm, landuse_idx);
            --M.n_landuses;
        }
    }

    // --- Step 2: erase this landuse's column from subcatch coverage/sweep ---
    {
        auto& S = ctx.subcatches;
        const int nlu = S.coverage_n_landuses;
        if (nlu > landuse_idx) {
            erase_matrix_column(S.coverage, S.count(), nlu, landuse_idx);
            erase_matrix_column(S.sweep_last_swept, S.count(), nlu, landuse_idx);
            --S.coverage_n_landuses;
        }
    }

    // --- Step 3: erase the landuse row ---
    {
        auto& L = ctx.landuses;
        const auto ui = static_cast<std::size_t>(landuse_idx);
        auto e = [&](auto& v) {
            if (ui < v.size())
                v.erase(v.begin() + static_cast<std::ptrdiff_t>(landuse_idx));
        };
        e(L.sweep_interval);
        e(L.sweep_removal);
        e(L.last_swept);
        e(L.comments);
    }
    ctx.landuse_names.remove_at(landuse_idx);

    // Landuses are referenced positionally (matrix dimensions), not by stored
    // index — the re-packs above are the renumbering.
    return result;
}

// ============================================================================
// ANALYZE / DELETE — unit-hydrograph group (name-keyed)
// ============================================================================

CascadeResult analyze_hydrograph_impact(const SimulationContext& ctx, const std::string& uh_name) {
    CascadeResult result;
    for (int i = ctx.rdii_assigns.count() - 1; i >= 0; --i)
        if (ctx.rdii_assigns.uh_name[static_cast<std::size_t>(i)] == uh_name)
            result.add(SWMM_REF_RDII_ASSIGN, i, "uh_name", true);
    return result;
}

CascadeResult delete_hydrograph(SimulationContext& ctx, const std::string& uh_name) {
    CascadeResult result;

    // --- Step 1: cascade-delete RDII assignments using this group ---
    for (int i = ctx.rdii_assigns.count() - 1; i >= 0; --i) {
        if (ctx.rdii_assigns.uh_name[static_cast<std::size_t>(i)] == uh_name) {
            result.add(SWMM_REF_RDII_ASSIGN, i, "uh_name", true);
            ctx.rdii_assigns.erase(i);
        }
    }

    // --- Step 2: erase the group's own data (param lines, gage assignment,
    //             RDII-decay rows) ---
    auto& uh = ctx.unit_hyds;
    uh.entries.erase(std::remove_if(uh.entries.begin(), uh.entries.end(),
                                    [&](const UnitHydEntry& e) { return e.name == uh_name; }),
                     uh.entries.end());
    for (std::size_t i = uh.gage_assignments.size(); i-- > 0;) {
        if (uh.gage_assignments[i] == uh_name) {
            uh.gage_assignments.erase(uh.gage_assignments.begin() + static_cast<std::ptrdiff_t>(i));
            uh.gage_names.erase(uh.gage_names.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
    auto& dd = ctx.rdii_decay;
    dd.entries.erase(std::remove_if(dd.entries.begin(), dd.entries.end(),
                                    [&](const RDIIDecayEntry& e) { return e.uh_name == uh_name; }),
                     dd.entries.end());

    return result;
}

} // namespace openswmm::edit

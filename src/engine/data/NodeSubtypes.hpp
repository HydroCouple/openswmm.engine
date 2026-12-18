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
 * @file      NodeSubtypes.hpp
 * @brief     Relational (normalized) Structure-of-Arrays side-tables for node subtypes.
 *
 * @details Part of the relational node refactor (docs/relational/
 *          RELATIONAL_NODE_REFACTOR_PLAN.md). The wide `NodeData` struct
 *          (src/engine/data/NodeData.hpp) currently allocates every storage/
 *          outfall/divider field for *all* nodes, even though those fields are
 *          only valid when `type[i]` matches. This header introduces dense
 *          side-tables — one per subtype — sized to the count of that subtype,
 *          joined back to the base node by a stored `node_idx` ("foreign key").
 *          A reverse map (`subtype_row`) gives O(1) base-index → side-table-row
 *          lookup.
 *
 *          **Phase 4 (authoritative):** the side-tables are the single source of
 *          truth for subtype config. Parse/edit writers populate the rows
 *          directly (no build-from-wide, no `verify_mirror`/`ensure_fresh`
 *          mirror machinery); compute and the C-API read them. Rows are kept in
 *          ascending `node_idx` order so per-row iteration (e.g. the outfall
 *          pass) matches a base-node-ascending scan bit-for-bit. The wide
 *          subtype arrays remain on NodeData until they are deleted at the end
 *          of the cutover (Phase 4 Stage D).
 *
 *          Structural mutations go through `set_node_type` (insert/move a row on
 *          a type change), `erase_node` (drop a row + renumber join keys on a
 *          base-node delete), and `rebuild_index` (re-derive the reverse map).
 *          `subtype_row` lives here, not on NodeData.
 *
 * @see src/engine/data/NodeData.hpp — base NodeData SoA
 * @see src/engine/hydraulics/XSectBatch.hpp — XSectGroups::build (batch pattern)
 * @ingroup engine_data
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_NODE_SUBTYPES_HPP
#define OPENSWMM_ENGINE_NODE_SUBTYPES_HPP

#include "LidNodeData.hpp"
#include <algorithm>
#include <vector>
#include <cstdint>
#include <string>

#include "NodeData.hpp"
#include "SoaRow.hpp"

namespace openswmm {

// ============================================================================
// StorageData — side-table for STORAGE nodes
// ============================================================================

/**
 * @brief Dense SoA for storage-unit properties (one row per STORAGE node).
 * @details Row r corresponds to base node `node_idx[r]`. Mirrors the
 *          `storage_*` / `exfil_*` fields of NodeData.
 */
struct StorageData {
    std::vector<LidNodeConfig> lid;
    std::vector<LidNodeState> lid_state;
    /** @brief Base NodeData index this row belongs to (the join key). */
    std::vector<int> node_idx;

    /** @brief Storage curve index into TableData (-1 = not tabulated). */
    std::vector<int> curve;
    /** @brief Curve name for deferred resolution. */
    std::vector<std::string> curve_name;
    /** @brief Surface-area relation. Selects how a/b/c below are interpreted. */
    std::vector<StorageShape> shape;
    /** @brief Area coefficient A (legacy a1). FUNCTIONAL: `A·d^B`; geometric shapes:
     *  the linear term of `C + A·d + B·d²`. Derived from p1..p3 for the latter. */
    std::vector<double> a;
    /** @brief Area coefficient B (legacy a2). FUNCTIONAL: the exponent; geometric
     *  shapes: the quadratic term. */
    std::vector<double> b;
    /** @brief Area coefficient C (legacy a0). Baseline area at zero depth. */
    std::vector<double> c;
    /** @brief Raw shape parameter 1 — major axis / base length L (geometric shapes only).
     *  Kept alongside the derived a/b/c so `.inp`/`.gpkg` round-trip losslessly; legacy
     *  discards these, which is why a legacy model cannot rewrite its own shape params. */
    std::vector<double> p1;
    /** @brief Raw shape parameter 2 — minor axis / base width W. */
    std::vector<double> p2;
    /** @brief Raw shape parameter 3 — side slope Z (run/rise), or height for PARABOLOID. */
    std::vector<double> p3;
    /** @brief Seepage rate (project units/day). */
    std::vector<double> seep_rate;
    /** @brief Fraction of potential evaporation realized (0-1). */
    std::vector<double> evap_frac;
    /** @brief Evaporation loss this timestep (ft3). */
    std::vector<double> evap_loss;
    /** @brief Exfiltration loss this timestep (ft3). */
    std::vector<double> exfil_loss;
    /** @brief Raw (uncapped) exfiltration rate this timestep (cfs), written by
     *  ExfilSolver::computeAll and consumed by Router::initNodeFlows, which
     *  applies legacy's single joint evap+exfil volume cap and books the final
     *  exfil_loss volume. Kept as a rate so no dt round-trip perturbs bits. */
    std::vector<double> exfil_rate;
    /** @brief Green-Ampt suction head for exfiltration. */
    std::vector<double> exfil_suction;
    /** @brief Green-Ampt saturated conductivity for exfiltration. */
    std::vector<double> exfil_ksat;
    /** @brief Green-Ampt initial moisture deficit for exfiltration (0-1). */
    std::vector<double> exfil_imd;

    /**
     * @brief Count StorageData rows from the base-object join-key column.
     * @return node_idx.size() converted to int; other column lengths are not checked.
     */
    int count() const noexcept { return static_cast<int>(node_idx.size()); }

    /**
     * @brief Erase all StorageData rows while retaining vector capacities.
     *
     * Invalidates element references/iterators and removes owned nested state. Does not clear base
     * objects or repair the enclosing reverse map.
     */
    void clear() noexcept {
        node_idx.clear();
        curve.clear();
        curve_name.clear();
        shape.clear();
        a.clear();
        b.clear();
        c.clear();
        p1.clear();
        p2.clear();
        p3.clear();
        seep_rate.clear();
        evap_frac.clear();
        evap_loss.clear();
        exfil_loss.clear();
        exfil_rate.clear();
        exfil_suction.clear();
        exfil_ksat.clear();
        exfil_imd.clear();
        lid.clear();
        lid_state.clear();
    }

    /**
     * @brief Request capacity for each StorageData column without changing row count.
     *
     * May invalidate column references/iterators. Allocation failure can leave different reserved
     * capacities, while existing row values remain.
     *
     * @param[in] n Nonnegative anticipated row count; caller validates before conversion to size_t.
     */
    void reserve(int n) {
        const auto un = static_cast<std::size_t>(n);
        node_idx.reserve(un);
        curve.reserve(un);
        curve_name.reserve(un);
        shape.reserve(un);
        a.reserve(un);
        b.reserve(un);
        c.reserve(un);
        p1.reserve(un);
        p2.reserve(un);
        p3.reserve(un);
        seep_rate.reserve(un);
        evap_frac.reserve(un);
        evap_loss.reserve(un);
        exfil_loss.reserve(un);
        exfil_rate.reserve(un);
        exfil_suction.reserve(un);
        exfil_ksat.reserve(un);
        exfil_imd.reserve(un);
        lid.reserve(un);
        lid_state.reserve(un);
    }

    /**
     * @brief Insert a default StorageData row at the sorted base-object key position.
     *
     * Assumes ascending node_idx and aligned columns. Seeds FUNCTIONAL shape, curve=-1, zero
     * coefficients/losses and default unassigned LID state. Does not update the enclosing reverse map,
     * reject duplicate keys, enforce lifecycle or initialize solver caches. Allocation failure can
     * leave partially inserted parallel columns.
     *
     * @param[in] i Nonnegative base-object index; caller ensures it exists, is of this subtype and is
     *     absent from this table.
     * @return Inserted dense row index; later dense rows shift up.
     */
    int add_default(int i) {
        const auto p = static_cast<std::ptrdiff_t>(
            std::lower_bound(node_idx.begin(), node_idx.end(), i) - node_idx.begin());
        node_idx.insert(node_idx.begin() + p, i);
        curve.insert(curve.begin() + p, -1);
        curve_name.insert(curve_name.begin() + p, std::string{});
        // FUNCTIONAL is the historical default for a curve-less storage row: it is what
        // `curve < 0` has always meant, so existing callers see no behaviour change.
        shape.insert(shape.begin() + p, StorageShape::FUNCTIONAL);
        a.insert(a.begin() + p, 0.0);
        b.insert(b.begin() + p, 0.0);
        c.insert(c.begin() + p, 0.0);
        p1.insert(p1.begin() + p, 0.0);
        p2.insert(p2.begin() + p, 0.0);
        p3.insert(p3.begin() + p, 0.0);
        seep_rate.insert(seep_rate.begin() + p, 0.0);
        evap_frac.insert(evap_frac.begin() + p, 0.0);
        evap_loss.insert(evap_loss.begin() + p, 0.0);
        exfil_loss.insert(exfil_loss.begin() + p, 0.0);
        exfil_rate.insert(exfil_rate.begin() + p, 0.0);
        exfil_suction.insert(exfil_suction.begin() + p, 0.0);
        exfil_ksat.insert(exfil_ksat.begin() + p, 0.0);
        exfil_imd.insert(exfil_imd.begin() + p, 0.0);
        lid.insert(lid.begin() + p, LidNodeConfig{});
        lid_state.insert(lid_state.begin() + p, LidNodeState{});
        return static_cast<int>(p);
    }

    /**
     * @brief Erase dense StorageData row data and shift later dense rows down.
     *
     * Erases every defined side-table column. Does not erase a base object, renumber stored base keys
     * or rebuild the reverse map; enclosing maintenance handles those steps.
     *
     * @param[in] r Existing dense subtype-row index, NOT the base-object index; caller validates
     *     bounds/alignment.
     */
    void erase_at(int r) { (void)soa::take_row(*this, r); }

    /**
     * @brief Call @p f with a pointer to every per-row column member; the one list erase_at and
     *        the delete record share (SoaRow.hpp).
     */
    template <class F> static void for_each_column(F&& f) {
        f(&StorageData::node_idx);
        f(&StorageData::curve);
        f(&StorageData::curve_name);
        f(&StorageData::shape);
        f(&StorageData::a);
        f(&StorageData::b);
        f(&StorageData::c);
        f(&StorageData::p1);
        f(&StorageData::p2);
        f(&StorageData::p3);
        f(&StorageData::seep_rate);
        f(&StorageData::evap_frac);
        f(&StorageData::evap_loss);
        f(&StorageData::exfil_loss);
        f(&StorageData::exfil_rate);
        f(&StorageData::exfil_suction);
        f(&StorageData::exfil_ksat);
        f(&StorageData::exfil_imd);
        f(&StorageData::lid);
        f(&StorageData::lid_state);
    }
};

// ============================================================================
// OutfallData — side-table for OUTFALL nodes
// ============================================================================

/**
 * @brief Dense SoA for outfall boundary-condition properties (one row per OUTFALL).
 * @details Mirrors the `outfall_*` fields of NodeData.
 */
struct OutfallData {
    /** @brief Base NodeData index this row belongs to (the join key). */
    std::vector<int> node_idx;

    /** @brief Boundary condition type (FREE/NORMAL/FIXED/TIDAL/TIMESERIES). */
    std::vector<OutfallType> bc_type;
    /** @brief Fixed stage, or tidal/timeseries table index (per bc_type).
     *  For TIDAL/TIMESERIES an unresolved reference is -1 (never 0, which is a
     *  valid table index). */
    std::vector<double> param;
    /** @brief Stage-data table name for TIDAL/TIMESERIES, held for deferred
     *  name→index resolution in PostParseResolver (empty otherwise). */
    std::vector<std::string> param_name;
    /** @brief Flap gate present (0/1). */
    std::vector<uint8_t> has_flap_gate;
    /** @brief Subcatchment index to route discharge to (-1 = none). */
    std::vector<int> route_to;
    /** @brief Authored return destination retained until subcatchments resolve. */
    std::vector<std::string> route_to_name;
    /** @brief Cached connected-conduit index (-1 = none). */
    std::vector<int> link_idx;
    /** @brief Conduit offset at the outfall end. */
    std::vector<double> link_offset;
    /** @brief Cached 2D surface head at the coupling point (sentinel -1e30). */
    std::vector<double> head_2d;
    /** @brief Cached wet/dry ramp factor [0,1] for the 2D tailwater override
     *  (0 = dry → free discharge, 1 = wet → full tailwater); default 0. */
    std::vector<double> ramp_2d;
    /** @brief d h_outfall / d h_2d of the last tailwater override: ramp_2d when the
     *  override raised the stage this step, else 0 (L-9 outfall store reads it). */
    std::vector<double> omega_2d;

    /**
     * @brief Count OutfallData rows from the base-object join-key column.
     * @return node_idx.size() converted to int; other column lengths are not checked.
     */
    int count() const noexcept { return static_cast<int>(node_idx.size()); }

    /**
     * @brief Erase all OutfallData rows while retaining vector capacities.
     *
     * Invalidates element references/iterators and removes owned nested state. Does not clear base
     * objects or repair the enclosing reverse map.
     */
    void clear() noexcept {
        node_idx.clear();
        bc_type.clear();
        param.clear();
        param_name.clear();
        has_flap_gate.clear();
        route_to.clear();
        route_to_name.clear();
        link_idx.clear();
        link_offset.clear();
        head_2d.clear();
        ramp_2d.clear();
        omega_2d.clear();
    }

    /**
     * @brief Request capacity for each OutfallData column without changing row count.
     *
     * May invalidate column references/iterators. Allocation failure can leave different reserved
     * capacities, while existing row values remain.
     *
     * @param[in] n Nonnegative anticipated row count; caller validates before conversion to size_t.
     */
    void reserve(int n) {
        const auto un = static_cast<std::size_t>(n);
        node_idx.reserve(un);
        bc_type.reserve(un);
        param.reserve(un);
        param_name.reserve(un);
        has_flap_gate.reserve(un);
        route_to.reserve(un);
        route_to_name.reserve(un);
        link_idx.reserve(un);
        link_offset.reserve(un);
        head_2d.reserve(un);
        ramp_2d.reserve(un);
        omega_2d.reserve(un);
    }

    /**
     * @brief Insert a default OutfallData row at the sorted base-object key position.
     *
     * Assumes ascending node_idx and aligned columns. Seeds FREE boundary, no route/link references, no
     * flap gate, head_2d=-1e30 and zero ramp. Does not update the enclosing reverse map, reject
     * duplicate keys, enforce lifecycle or initialize solver caches. Allocation failure can leave
     * partially inserted parallel columns.
     *
     * @param[in] i Nonnegative base-object index; caller ensures it exists, is of this subtype and is
     *     absent from this table.
     * @return Inserted dense row index; later dense rows shift up.
     */
    int add_default(int i) {
        const auto p = static_cast<std::ptrdiff_t>(
            std::lower_bound(node_idx.begin(), node_idx.end(), i) - node_idx.begin());
        node_idx.insert(node_idx.begin() + p, i);
        bc_type.insert(bc_type.begin() + p, OutfallType::FREE);
        param.insert(param.begin() + p, 0.0);
        param_name.insert(param_name.begin() + p, std::string{});
        has_flap_gate.insert(has_flap_gate.begin() + p, uint8_t{0});
        route_to.insert(route_to.begin() + p, -1);
        route_to_name.insert(route_to_name.begin() + p, std::string{});
        link_idx.insert(link_idx.begin() + p, -1);
        link_offset.insert(link_offset.begin() + p, 0.0);
        head_2d.insert(head_2d.begin() + p, -1.0e30);
        ramp_2d.insert(ramp_2d.begin() + p, 0.0);
        omega_2d.insert(omega_2d.begin() + p, 0.0);
        return static_cast<int>(p);
    }

    /**
     * @brief Erase dense OutfallData row data and shift later dense rows down.
     *
     * Erases every defined side-table column. Does not erase a base object, renumber stored base keys
     * or rebuild the reverse map; enclosing maintenance handles those steps.
     *
     * @param[in] r Existing dense subtype-row index, NOT the base-object index; caller validates
     *     bounds/alignment.
     */
    void erase_at(int r) { (void)soa::take_row(*this, r); }

    /**
     * @brief Call @p f with a pointer to every per-row column member; the one list erase_at and
     *        the delete record share (SoaRow.hpp).
     */
    template <class F> static void for_each_column(F&& f) {
        f(&OutfallData::node_idx);
        f(&OutfallData::bc_type);
        f(&OutfallData::param);
        f(&OutfallData::param_name);
        f(&OutfallData::has_flap_gate);
        f(&OutfallData::route_to);
        f(&OutfallData::route_to_name);
        f(&OutfallData::link_idx);
        f(&OutfallData::link_offset);
        f(&OutfallData::head_2d);
        f(&OutfallData::ramp_2d);
        f(&OutfallData::omega_2d);
    }
};

// ============================================================================
// DividerData — side-table for DIVIDER nodes
// ============================================================================

/**
 * @brief Dense SoA for flow-divider properties (one row per DIVIDER node).
 * @details Mirrors the `divider_*` fields of NodeData.
 */
struct DividerData {
    /** @brief Base NodeData index this row belongs to (the join key). */
    std::vector<int> node_idx;

    /** @brief Diversion method (CUTOFF/OVERFLOW/TABULAR/WEIR). */
    std::vector<DividerType> method;
    /** @brief Cutoff flow for CUTOFF dividers. */
    std::vector<double> cutoff;
    /** @brief Weir discharge coefficient for WEIR dividers. */
    std::vector<double> cd;
    /** @brief Weir max depth for WEIR dividers. */
    std::vector<double> max_depth;
    /** @brief Diversion curve index for TABULAR dividers (-1 = none). */
    std::vector<int> curve;
    /** @brief Diversion link index (-1 = not set). */
    std::vector<int> link;
    /** @brief Diversion link name (deferred resolution). */
    std::vector<std::string> link_name;
    /** @brief Diversion curve name (deferred resolution, TABULAR only). */
    std::vector<std::string> curve_name;

    /**
     * @brief Count DividerData rows from the base-object join-key column.
     * @return node_idx.size() converted to int; other column lengths are not checked.
     */
    int count() const noexcept { return static_cast<int>(node_idx.size()); }

    /**
     * @brief Erase all DividerData rows while retaining vector capacities.
     *
     * Invalidates element references/iterators and removes owned nested state. Does not clear base
     * objects or repair the enclosing reverse map.
     */
    void clear() noexcept {
        node_idx.clear();
        method.clear();
        cutoff.clear();
        cd.clear();
        max_depth.clear();
        curve.clear();
        link.clear();
        link_name.clear();
        curve_name.clear();
    }

    /**
     * @brief Request capacity for each DividerData column without changing row count.
     *
     * May invalidate column references/iterators. Allocation failure can leave different reserved
     * capacities, while existing row values remain.
     *
     * @param[in] n Nonnegative anticipated row count; caller validates before conversion to size_t.
     */
    void reserve(int n) {
        const auto un = static_cast<std::size_t>(n);
        node_idx.reserve(un);
        method.reserve(un);
        cutoff.reserve(un);
        cd.reserve(un);
        max_depth.reserve(un);
        curve.reserve(un);
        link.reserve(un);
        link_name.reserve(un);
        curve_name.reserve(un);
    }

    /**
     * @brief Insert a default DividerData row at the sorted base-object key position.
     *
     * Assumes ascending node_idx and aligned columns. Seeds CUTOFF method, unset curve/link references
     * and zero parameters. Does not update the enclosing reverse map, reject duplicate keys, enforce
     * lifecycle or initialize solver caches. Allocation failure can leave partially inserted parallel
     * columns.
     *
     * @param[in] i Nonnegative base-object index; caller ensures it exists, is of this subtype and is
     *     absent from this table.
     * @return Inserted dense row index; later dense rows shift up.
     */
    int add_default(int i) {
        const auto p = static_cast<std::ptrdiff_t>(
            std::lower_bound(node_idx.begin(), node_idx.end(), i) - node_idx.begin());
        node_idx.insert(node_idx.begin() + p, i);
        method.insert(method.begin() + p, DividerType::CUTOFF);
        cutoff.insert(cutoff.begin() + p, 0.0);
        cd.insert(cd.begin() + p, 0.0);
        max_depth.insert(max_depth.begin() + p, 0.0);
        curve.insert(curve.begin() + p, -1);
        link.insert(link.begin() + p, -1);
        link_name.insert(link_name.begin() + p, std::string{});
        curve_name.insert(curve_name.begin() + p, std::string{});
        return static_cast<int>(p);
    }

    /**
     * @brief Erase dense DividerData row data and shift later dense rows down.
     *
     * Erases every defined side-table column. Does not erase a base object, renumber stored base keys
     * or rebuild the reverse map; enclosing maintenance handles those steps.
     *
     * @param[in] r Existing dense subtype-row index, NOT the base-object index; caller validates
     *     bounds/alignment.
     */
    void erase_at(int r) { (void)soa::take_row(*this, r); }

    /**
     * @brief Call @p f with a pointer to every per-row column member; the one list erase_at and
     *        the delete record share (SoaRow.hpp).
     */
    template <class F> static void for_each_column(F&& f) {
        f(&DividerData::node_idx);
        f(&DividerData::method);
        f(&DividerData::cutoff);
        f(&DividerData::cd);
        f(&DividerData::max_depth);
        f(&DividerData::curve);
        f(&DividerData::link);
        f(&DividerData::link_name);
        f(&DividerData::curve_name);
    }
};

// ============================================================================
// NodeSubtypes — container + reverse map + build/verify
// ============================================================================

/**
 * @brief Owns the three node subtype side-tables plus the reverse index map.
 *
 * @details `subtype_row[i]` is the row of node `i` within whichever side-table
 *          matches `nodes.type[i]` (i.e. an index into storages/outfalls/
 *          dividers), or -1 for JUNCTION nodes. Together with each side-table's
 *          `node_idx`, this provides O(1) lookup in both directions.
 */
struct NodeSubtypes {
    StorageData storages;
    OutfallData outfalls;
    DividerData dividers;

    /** @brief base node index → row in its subtype table (-1 for junctions). */
    std::vector<int> subtype_row;

    /**
     * @brief Erase all owned node subtype tables and reverse-map entries.
     *
     * Does not edit base NodeData rows; all borrowed subtype references/row indices must be
     * re-resolved.
     */
    void clear() noexcept {
        storages.clear();
        outfalls.clear();
        dividers.clear();
        subtype_row.clear();
    }

    /**
     * @brief Rebuild base node indices to dense subtype-row lookup.
     *
     * Replaces reverse map with -1 then writes each side-table row index. Does not validate
     * duplicate/type-consistency or change table data; duplicate keys are overwritten by later visited
     * tables. Invalid join keys cause unchecked indexing. Allocation exceptions propagate.
     *
     * @param[in] n_nodes Nonnegative total base-object count; every stored join key must be in
     *     [0,count).
     */
    void rebuild_index(int n_nodes) {
        subtype_row.assign(static_cast<std::size_t>(n_nodes), -1);
        for (int r = 0; r < storages.count(); ++r)
            subtype_row[static_cast<std::size_t>(storages.node_idx[static_cast<std::size_t>(r)])] =
                r;
        for (int r = 0; r < outfalls.count(); ++r)
            subtype_row[static_cast<std::size_t>(outfalls.node_idx[static_cast<std::size_t>(r)])] =
                r;
        for (int r = 0; r < dividers.count(); ++r)
            subtype_row[static_cast<std::size_t>(dividers.node_idx[static_cast<std::size_t>(r)])] =
                r;
    }

    /**
     * @brief Change one base node type and maintain its dense side-table row.
     *
     * Erases old row and inserts target defaults, preserving sorted join keys. End insertion updates
     * one reverse entry; shifted rows trigger full rebuild. Does not perform higher-level conversion
     * cleanup, topology validation, source rewiring or solver-cache refresh. Allocation failure is not
     * transactional.
     *
     * @param[in,out] nodes Caller-owned aligned base NodeData store; this function changes its type
     *     field.
     * @param[in] i Existing nonnegative base-object index; no bounds check on the base store.
     * @param[in] t Supported internal NodeType; caller validates enum and editable lifecycle.
     * @return Dense target row, or -1 for JUNCTION/unrecognized no-row types. Same-type existing row
     *     returns unchanged.
     */
    int set_node_type(NodeData& nodes, int i, NodeType t) {
        const auto ui = static_cast<std::size_t>(i);
        if (i >= static_cast<int>(subtype_row.size()))
            subtype_row.resize(static_cast<std::size_t>(i) + 1, -1);

        // Contexts sized column by column may omit storage_area; unsized means no chamber.
        if (t != NodeType::JUNCTION && ui < nodes.storage_area.size())
            nodes.storage_area[ui] = 0.0;
        const NodeType old = nodes.type[ui];
        const int existing = subtype_row[ui];
        if (old == t && existing >= 0)
            return existing; // already this subtype with a row — idempotent.

        bool shifted = false;
        if (existing >= 0) { // remove the old subtype row (real re-type/convert).
            switch (old) {
            case NodeType::STORAGE:
                storages.erase_at(existing);
                break;
            case NodeType::OUTFALL:
                outfalls.erase_at(existing);
                break;
            case NodeType::DIVIDER:
                dividers.erase_at(existing);
                break;
            default:
                break;
            }
            shifted = true;
        }

        nodes.type[ui] = t;

        int row = -1;
        switch (t) {
        case NodeType::STORAGE:
            row = storages.add_default(i);
            if (row != storages.count() - 1)
                shifted = true;
            break;
        case NodeType::OUTFALL:
            row = outfalls.add_default(i);
            if (row != outfalls.count() - 1)
                shifted = true;
            break;
        case NodeType::DIVIDER:
            row = dividers.add_default(i);
            if (row != dividers.count() - 1)
                shifted = true;
            break;
        case NodeType::JUNCTION:
        default:
            break; // no subtype row
        }

        if (shifted) {
            rebuild_index(nodes.count());
            return (t == NodeType::JUNCTION) ? -1 : subtype_row[ui];
        }
        subtype_row[ui] = row; // O(1) ascending-parse / end-insert path
        return row;
    }

    /**
     * @brief Drop a deleted base node's subtype row and renumber later join keys.
     *
     * Drops only the first matching subtype row across storages/outfalls/dividers, decrements surviving
     * keys above i and rebuilds the map. Does not perform the base erase or repair unrelated model
     * references.
     *
     * @param[in] i Erased pre-deletion base-object index; call AFTER NodeData::erase_at(i).
     * @param[in] n_after Nonnegative base count after erasure; surviving join keys must fit this count.
     */
    void erase_node(int i, int n_after) { (void)take_node(i, n_after); }

    /// A node's subtype row as take_node removed it, for put_node.
    struct TakenRow {
        int table = -1; ///< 0 storage, 1 outfall, 2 divider; -1 when none (a junction)
        int row = -1;   ///< Row index the node held in that table
        StorageData storage;
        OutfallData outfall;
        DividerData divider;
    };

    /**
     * @brief As erase_node, and return the removed subtype row so put_node can restore it.
     * @param[in] i Erased base node index.
     * @param[in] n_after Node count after the erase.
     */
    TakenRow take_node(int i, int n_after) {
        TakenRow taken;
        int table = 0;
        auto drop = [i, &taken, &table](auto& tbl, auto& out) -> bool {
            const int t = table++;
            for (int r = 0; r < tbl.count(); ++r)
                if (tbl.node_idx[static_cast<std::size_t>(r)] == i) {
                    out = soa::take_row(tbl, r);
                    taken.table = t;
                    taken.row = r;
                    return true;
                }
            return false;
        };
        drop(storages, taken.storage) || drop(outfalls, taken.outfall) ||
            drop(dividers, taken.divider);

        auto shift = [i](std::vector<int>& keys) {
            for (auto& k : keys)
                if (k > i)
                    --k;
        };
        shift(storages.node_idx);
        shift(outfalls.node_idx);
        shift(dividers.node_idx);

        rebuild_index(n_after);
        return taken;
    }

    /**
     * @brief Inverse of take_node: make room for base node i again and reinsert its subtype row.
     * @param[in] i Base node index being restored.
     * @param[in] taken Value take_node(i, ...) returned; its row is moved out.
     * @param[in] n Node count with node i restored.
     */
    void put_node(int i, TakenRow&& taken, int n) {
        auto unshift = [i](std::vector<int>& keys) {
            for (auto& k : keys)
                if (k >= i)
                    ++k;
        };
        unshift(storages.node_idx);
        unshift(outfalls.node_idx);
        unshift(dividers.node_idx);
        auto put = [&taken](auto& tbl, auto& row) {
            soa::put_row(tbl, std::min(taken.row, tbl.count()), std::move(row));
        };
        switch (taken.table) {
        case 0:
            put(storages, taken.storage);
            break;
        case 1:
            put(outfalls, taken.outfall);
            break;
        case 2:
            put(dividers, taken.divider);
            break;
        default:
            break;
        }
        rebuild_index(n);
    }

    /**
     * @brief Resolve a base node key into the storage side table.
     *
     * O(1), no allocation. Does not independently consult the base object type; correctness depends on
     * coherent table maintenance.
     *
     * @param[in] i Base-object index; invalid/unbuilt/mismatched join keys yield -1.
     * @return Dense storage row when reverse-map slot is in range and that table's stored key equals i;
     *     otherwise -1.
     */
    int storage_row(int i) const noexcept {
        if (i >= 0 && i < static_cast<int>(subtype_row.size())) {
            const int r = subtype_row[static_cast<std::size_t>(i)];
            if (r >= 0 && r < storages.count() &&
                storages.node_idx[static_cast<std::size_t>(r)] == i)
                return r;
        }
        return -1;
    }

    /**
     * @brief Resolve a base node key into the outfall side table.
     *
     * O(1), no allocation. Does not independently consult the base object type; correctness depends on
     * coherent table maintenance.
     *
     * @param[in] i Base-object index; invalid/unbuilt/mismatched join keys yield -1.
     * @return Dense outfall row when reverse-map slot is in range and that table's stored key equals i;
     *     otherwise -1.
     */
    int outfall_row(int i) const noexcept {
        if (i >= 0 && i < static_cast<int>(subtype_row.size())) {
            const int r = subtype_row[static_cast<std::size_t>(i)];
            if (r >= 0 && r < outfalls.count() &&
                outfalls.node_idx[static_cast<std::size_t>(r)] == i)
                return r;
        }
        return -1;
    }

    /**
     * @brief Resolve a base node key into the divider side table.
     *
     * O(1), no allocation. Does not independently consult the base object type; correctness depends on
     * coherent table maintenance.
     *
     * @param[in] i Base-object index; invalid/unbuilt/mismatched join keys yield -1.
     * @return Dense divider row when reverse-map slot is in range and that table's stored key equals i;
     *     otherwise -1.
     */
    int divider_row(int i) const noexcept {
        if (i >= 0 && i < static_cast<int>(subtype_row.size())) {
            const int r = subtype_row[static_cast<std::size_t>(i)];
            if (r >= 0 && r < dividers.count() &&
                dividers.node_idx[static_cast<std::size_t>(r)] == i)
                return r;
        }
        return -1;
    }
};

} // namespace openswmm

#endif // OPENSWMM_ENGINE_NODE_SUBTYPES_HPP

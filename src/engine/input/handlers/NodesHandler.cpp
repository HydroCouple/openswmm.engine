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
 * @file      NodesHandler.cpp
 * @brief     Section handlers for [JUNCTIONS], [OUTFALLS], [DIVIDERS], [STORAGE], [COORDINATES].
 *
 * ### [JUNCTIONS] format (legacy SWMM 5.x)
 * ```
 * ;; Name      Elev   MaxDepth  InitDepth  SurDepth  Aponded
 * J1           0.0    5.0       0.0        0.0       0.0
 * ```
 *
 * ### [VIRTUAL_JUNCTIONS] format (refactored engine only)
 * ```
 * ;; Name      Elev   [MaxDepth]
 * VJ1          9.0
 * VJ2          9.0    4.5
 * ```
 * MaxDepth is optional and RENDERING ONLY — it is the rim/ground depth a
 * viewer draws the surface at. The solver always uses the derived pipe crown.
 *
 * ### [OUTFALLS] format
 * ```
 * ;; Name      Elev   Type      Stage/Tseries  Gated  RouteTo
 * Out1         0.0    FREE
 * Out2         0.0    FIXED     1.5
 * Out3         0.0    TIMESERIES TSERIES1
 * ```
 *
 * ### [STORAGE] format
 * ```
 * ;; Name      Elev   MaxDepth  InitDepth  Shape   Curve/A1  A2  A0  SurDepth  Fevap  Seep
 * Pond1        0.0    10.0      0.0        TABULAR POND_CURVE
 * Pond2        0.0    5.0       0.0        FUNCTIONAL 100  0  50
 * ```
 *
 * @see Legacy reference: src/solver/input.c — readNode(), readOutfall(), readStorage()
 * @ingroup engine_input
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "NodesHandler.hpp"

#include "../Tokenizer.hpp"
#include "../SectionParser.hpp"
#include "../../core/ErrorCodes.hpp"
#include "../../core/SimulationContext.hpp"
#include "../../data/NodeData.hpp"
#include "../../data/StorageGeometry.hpp"

#include "../InputParseUtils.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <charconv>
#include <string>
#include <string_view>

namespace openswmm::input {

// Ensure NodeData arrays are large enough for index `idx`
/**
 * @brief Grow base-node arrays through a registered index without resetting prefixes.
 *
 * Delegates grow_to(idx+1); quality/load matrices require separate sizing. Allocation can interrupt
 * column extension.
 *
 * @param[in,out] ctx Context whose NodeData is extended; registry/subtype/spatial stores are not
 *     resized here.
 * @param[in] idx Nonnegative registered node index <INT_MAX so idx+1 is representable.
 */
static void ensure_node_capacity(SimulationContext& ctx, int idx) {
    ctx.nodes.grow_to(idx + 1);
}

// Ensure spatial arrays are large enough
/**
 * @brief Extend only node X/Y coordinate columns to an expected count.
 *
 * Preserves existing values; does not grow node_has_xy or node/base-name stores. Independent vector
 * allocation can fail.
 *
 * @param[in,out] ctx Context whose spatial.node_x/node_y receive zero-filled new entries.
 * @param[in] n_nodes Nonnegative node count; unchecked size_t conversion.
 */
static void ensure_spatial_capacity(SimulationContext& ctx, int n_nodes) {
    const auto un = static_cast<std::size_t>(n_nodes);
    if (ctx.spatial.node_x.size() < un)
        ctx.spatial.node_x.resize(un, 0.0);
    if (ctx.spatial.node_y.size() < un)
        ctx.spatial.node_y.resize(un, 0.0);
}

// ============================================================================
// handle_junctions()
// ============================================================================

/**
 * @brief Parse ordinary junction definitions and retained object comments.
 *
 * A row with fewer items than legacy requires appends ERR_ITEMS; duplicate IDs append ERR_DUP_NAME
 * through add_unique and retain the earlier object. New rows and partial field writes are not
 * rolled back on later refusal/allocation. Registers the name before any check, as legacy's
 * counting pass does, so a refused row leaves a default registered junction. Invert may be
 * negative. A word in a numeric field appends ERR_NUMBER naming it.
 * Stores JUNCTION type, elevations/depths and ponded area without a finite check; post-parse
 * supplies topology/solver initialization.
 *
 * @param[in,out] ctx Model context receiving authored definitions and errors; caller supplies a
 *     coherent BUILDING/input phase and serializes edits.
 * @param[in] lines Borrowed section rows, copied/tokenized synchronously; lengths/areas/flows
 *     remain project display units until post-parse conversion.
 */
void handle_junctions(SimulationContext& ctx, const std::vector<std::string>& lines) {
    // Pre-reserve from the section's row count (an upper bound: some rows
    // are comments or duplicates). Capacity only — see reserve_to().
    ctx.nodes.reserve_to(ctx.nodes.count() + static_cast<int>(lines.size()));
    ctx.node_names.reserve(static_cast<std::size_t>(ctx.node_names.size()) + lines.size());
    for (const auto& pl : parse_section(lines)) {
        ctx.input_row(pl.row);
        auto tok = Tokenizer::tokenize(pl.data);
        if (tok.empty())
            continue;

        // Legacy registers every row's name in its counting pass, before it reads any of the
        // row, so a row refused below still defines its node: later rows naming it find it
        // instead of adding ERROR 209 there. A second definition (any case spelling) is ERR 207.
        const std::string& name = tok[0];
        int idx = add_unique(ctx.node_names, name, ctx.errors);
        if (idx < 0)
            continue; // duplicate ID (ERR 207, legacy input.c parity)

        ensure_node_capacity(ctx, idx);

        // Legacy junc_readParams (node.c:611): a name without an elevation is
        // ERROR 203. It used to be skipped without a word.
        if (tok.size() < 2) {
            ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
            continue;
        }

        // Legacy junc_readParams then reads the elevation, depths and ponded area with getDouble:
        // a word in any is ERROR 211 naming it, where v6 read it as 0 (benchmarks #10).
        if (!numbers_ok(ctx.errors, tok, {1, 2, 3, 4, 5}))
            continue;

        // legacy junc_readParams (node.c): the INVERT ELEVATION may be
        // negative, but max depth, initial depth, surcharge depth and ponded
        // area may not — "check for non-negative values (except for invert
        // elev.)" — and a negative one is ERROR 211 naming the offending token,
        // tested in column order once the row is read.
        //
        // Accepting them is not a lenient no-op. A negative max depth drives a
        // pathological run: 1218-nodes carries maxDepth = -612 on six junctions
        // and v6 simulated 21 days straight past the 1,800 s harness cap, where
        // legacy refuses the deck in 24 ms. 960-nodes is the same rule at
        // -0.100000.
        bool negative_param = false;
        for (std::size_t i = 2; i < tok.size() && i <= 5; ++i) {
            if (to_double(tok[i]) < 0.0) {
                ctx.errors.push_back(format_error(ERR_NUMBER, tok[i]));
                negative_param = true;
                break;
            }
        }
        if (negative_param)
            continue;

        double area = 0.0;
        if (tok.size() > 6) {
            char* end = nullptr;
            area = std::strtod(tok[6].c_str(), &end);
            if (end == tok[6].c_str() || *end != '\0' || !std::isfinite(area) || area < 0.0) {
                ctx.errors.push_back(format_error(ERR_NUMBER, tok[6]));
                continue;
            }
        }
        ctx.nodes.storage_area[idx] = area;
        ctx.node_subtypes.set_node_type(ctx.nodes, idx, NodeType::JUNCTION);
        ctx.nodes.invert_elev[idx] = to_double(tok[1]); // Elev
        if (tok.size() > 2)
            ctx.nodes.full_depth[idx] = to_double(tok[2]); // MaxDepth
        if (tok.size() > 3)
            ctx.nodes.init_depth[idx] = to_double(tok[3]); // InitDepth
        if (tok.size() > 4)
            ctx.nodes.sur_depth[idx] = to_double(tok[4]); // SurDepth
        if (tok.size() > 5)
            ctx.nodes.ponded_area[idx] = to_double(tok[5]); // Aponded
        if (!pl.comment.empty())
            ctx.nodes.comments[static_cast<std::size_t>(idx)] = pl.comment;
    }
}

// ============================================================================
// handle_virtual_junctions()
// ============================================================================

/**
 * @brief Parse virtual-junction authoring flags and optional drawing rim depth.
 *
 * A bare name appends ERR_ITEMS; duplicate IDs append ERR_DUP_NAME through add_unique and retain
 * the earlier object. New rows and partial field writes are not rolled back on later
 * refusal/allocation. Accepts NAME INVERT [RIM_DEPTH]; >3 tokens appends ERR_VJ_EXTRA_TOKENS before registration.
 * Creates JUNCTION type with is_virtual=1. Rim depth is max(0,to_double), used for rendering;
 * hydraulic properties derive from attached conduits later. No topology/coupling validation here.
 *
 * @param[in,out] ctx Model context receiving authored definitions and errors; caller supplies a
 *     coherent BUILDING/input phase and serializes edits.
 * @param[in] lines Borrowed section rows, copied/tokenized synchronously; lengths/areas/flows
 *     remain project display units until post-parse conversion.
 */
void handle_virtual_junctions(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& pl : parse_section(lines)) {
        ctx.input_row(pl.row);
        auto tok = Tokenizer::tokenize(pl.data);
        if (tok.empty())
            continue;
        // A bare name used to be skipped without a word, so the deck failed
        // later with "undefined object" at the first conduit that named it.
        if (tok.size() < 2) {
            ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
            continue;
        }

        const std::string& name = tok[0];

        // Name, invert elevation and an OPTIONAL rendering-only max depth.
        // Everything the solver uses is derived from the two attached
        // conduits, so a fourth token is still an error (keeps the format
        // extensible without ambiguity).
        if (tok.size() > 3) {
            ctx.errors.push_back(format_error(ERR_VJ_EXTRA_TOKENS, name));
            continue;
        }

        int idx = add_unique(ctx.node_names, name, ctx.errors);
        if (idx < 0)
            continue; // duplicate ID (ERR 207, legacy input.c parity)

        ensure_node_capacity(ctx, idx);

        ctx.node_subtypes.set_node_type(ctx.nodes, idx, NodeType::JUNCTION);
        ctx.nodes.is_virtual[static_cast<std::size_t>(idx)] = 1;
        // Registered first, as the legacy node sections are, so a conduit naming a refused row is
        // not ERROR 209 as well. A word in either number is ERROR 211 (benchmarks #10; it read 0).
        if (!numbers_ok(ctx.errors, tok, {1, 2}))
            continue;
        ctx.nodes.invert_elev[idx] = to_double(tok[1]);
        // MaxDepth: rim/ground elevation for drawings only — never read by the
        // solver, which uses the derived pipe crown (NodeData::rim_depth).
        // A negative collapses to 0 = unset.
        if (tok.size() > 2)
            ctx.nodes.rim_depth[static_cast<std::size_t>(idx)] = std::max(0.0, to_double(tok[2]));
        if (!pl.comment.empty())
            ctx.nodes.comments[static_cast<std::size_t>(idx)] = pl.comment;
    }
}

// ============================================================================
// handle_outfalls()
// ============================================================================

/**
 * @brief Parse outfall boundary type, stage/reference and optional gate/route target.
 *
 * A row with fewer items than legacy requires appends ERR_ITEMS; duplicate IDs append ERR_DUP_NAME
 * through add_unique and retain the earlier object. New rows and partial field writes are not
 * rolled back on later refusal/allocation. Creates OUTFALL subtype before any check, as legacy's
 * counting pass registers the name; an unknown boundary type appends ERR_KEYWORD. FIXED stores
 * project-length stage; TIDAL/TIMESERIES retain the boundary table name with unresolved -1.
 * FREE/NORMAL may include a * stage placeholder before gate.
 * As in legacy, the gate is read only when it ends the row and the route-to subcatchment only
 * when that does, so an outfall with a route-to has no gate. Route-to is looked up immediately
 * and may stay -1; no target creation or full boundary validation.
 *
 * @param[in,out] ctx Model context receiving authored definitions and errors; caller supplies a
 *     coherent BUILDING/input phase and serializes edits.
 * @param[in] lines Borrowed section rows, copied/tokenized synchronously; lengths/areas/flows
 *     remain project display units until post-parse conversion.
 */
void handle_outfalls(SimulationContext& ctx, const std::vector<std::string>& lines) {
    // Pre-reserve from the section's row count (an upper bound: some rows
    // are comments or duplicates). Capacity only — see reserve_to().
    ctx.nodes.reserve_to(ctx.nodes.count() + static_cast<int>(lines.size()));
    ctx.node_names.reserve(static_cast<std::size_t>(ctx.node_names.size()) + lines.size());
    for (const auto& pl : parse_section(lines)) {
        ctx.input_row(pl.row);
        auto tok = Tokenizer::tokenize(pl.data);
        if (tok.empty())
            continue;

        // Registered first, as in legacy's counting pass (see handle_junctions), and as an
        // outfall even when the row is refused below.
        const std::string& name = tok[0];
        int idx = add_unique(ctx.node_names, name, ctx.errors);
        if (idx < 0)
            continue; // duplicate ID (ERR 207, legacy input.c parity)

        ensure_node_capacity(ctx, idx);
        const auto orow = static_cast<std::size_t>(
            ctx.node_subtypes.set_node_type(ctx.nodes, idx, NodeType::OUTFALL));

        // Legacy outfall_readParams (node.c:1359-1379), in its order: three items, an invert that
        // is a number (else ERROR 211, benchmarks #10), an outfall type it knows (else
        // ERROR 205), a fourth item for the stage data of a FIXED, TIDAL or TIMESERIES outfall,
        // and a FIXED stage that is a number; fewer items is ERROR 203. Such rows used to be
        // skipped, taken with a zero stage, or (an unknown type) run as FREE, without a word.
        if (tok.size() < 3) {
            ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
            continue;
        }
        if (!numbers_ok(ctx.errors, tok, {1}))
            continue;
        // Legacy OutfallTypeWords, read with findmatch (FIXED_STAGE is FIXED).
        const int otype =
            legacy_findmatch(tok[2], {"FREE", "NORMAL", "FIXED", "TIDAL", "TIMESERIES"});
        if (otype < 0) {
            ctx.errors.push_back(format_error(ERR_KEYWORD, tok[2]));
            continue;
        }
        if (otype >= 2 && tok.size() < 4) {
            ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
            continue;
        }
        if (otype == 2 && !numbers_ok(ctx.errors, tok, {3}))
            continue;

        auto& O = ctx.node_subtypes.outfalls;
        ctx.nodes.invert_elev[idx] = to_double(tok[1]); // Elev

        // Type: FREE, NORMAL, FIXED, TIDAL, TIMESERIES
        static constexpr OutfallType kOutfallTypes[] = {OutfallType::FREE, OutfallType::NORMAL,
                                                        OutfallType::FIXED, OutfallType::TIDAL,
                                                        OutfallType::TIMESERIES};
        O.bc_type[orow] = kOutfallTypes[otype];

        // Canonical column layout (legacy outfall_readParams):
        //   name elev FIXED      stage    (gated) (routeTo)
        //   name elev TIDAL      curveID  (gated) (routeTo)
        //   name elev TIMESERIES tseriesID (gated) (routeTo)
        //   name elev FREE|NORMAL         (gated) (routeTo)
        // FREE/NORMAL carry no stage-data field, so the gate/routeTo columns
        // shift left by one for those types.
        const bool has_stage_field =
            (O.bc_type[orow] == OutfallType::FIXED || O.bc_type[orow] == OutfallType::TIDAL ||
             O.bc_type[orow] == OutfallType::TIMESERIES);
        std::size_t next = 3;

        // FREE/NORMAL have no stage data, but the EPA GUI still emits the column
        // as a "*" placeholder (e.g. "OUT1 98.0 FREE * NO"). Skip it so the gate
        // and route-to columns stay aligned for both layouts.
        if (!has_stage_field && tok.size() > next && tok[next] == "*")
            ++next;

        if (has_stage_field && tok.size() > next) {
            if (O.bc_type[orow] == OutfallType::FIXED) {
                O.param[orow] = to_double(tok[next]);
            } else {
                // TIDAL / TIMESERIES: keep the name; PostParseResolver turns it
                // into a table index once [CURVES]/[TIMESERIES] have been read.
                // -1 (not 0) marks "unresolved" — 0 is a valid table index.
                O.param_name[orow] = tok[next];
                O.param[orow] = -1.0;
            }
            ++next;
        }

        // Legacy outfall_readParams reads the gate (YES/NO, else ERROR 205) only when it is the
        // row's last token, and the route-to subcatchment only when that is: an outfall with a
        // route-to has no flap gate, whatever its gate column says, in 5.2.4 as in 5.3.0. v6
        // read both and ran the gate (owner 2026-12-06: no gate, as legacy).
        if (tok.size() == next + 1) {
            const int gated = legacy_no_yes(tok[next]);
            if (gated < 0) {
                ctx.errors.push_back(format_error(ERR_KEYWORD, tok[next]));
                continue;
            }
            O.has_flap_gate[orow] = gated == 1;
        }
        if (tok.size() == next + 2 && tok[next + 1] != "*") {
            int sc = ctx.subcatch_names.find(tok[next + 1]);
            O.route_to[orow] = sc; // may be -1 if not yet parsed
            O.route_to_name[orow] = tok[next + 1];
        }
        if (!pl.comment.empty())
            ctx.nodes.comments[static_cast<std::size_t>(idx)] = pl.comment;
    }
}

// ============================================================================
// handle_dividers()
// ============================================================================

/**
 * @brief Parse divider methods, deferred references and type-specific hydraulic fields.
 *
 * A row with fewer items than legacy requires appends ERR_ITEMS; duplicate IDs append ERR_DUP_NAME
 * through add_unique and retain the earlier object. New rows and partial field writes are not
 * rolled back on later refusal/allocation; the DIVIDER subtype is created before any check, as
 * legacy's counting pass registers the name. Retains diversion-link name and optional TABULAR curve
 * for post-parse resolution. CUTOFF/TABULAR use one method parameter, WEIR uses
 * qMin/dhMax/coefficient, OVERFLOW none; optional depth/initial/surcharge/ponded fields follow that
 * method-dependent tail. An unknown method appends ERR_KEYWORD and a word in a numeric field
 * ERR_NUMBER naming it, without full range/topology validation.
 *
 * @param[in,out] ctx Model context receiving authored definitions and errors; caller supplies a
 *     coherent BUILDING/input phase and serializes edits.
 * @param[in] lines Borrowed section rows, copied/tokenized synchronously; lengths/areas/flows
 *     remain project display units until post-parse conversion.
 */
void handle_dividers(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& pl : parse_section(lines)) {
        ctx.input_row(pl.row);
        auto tok = Tokenizer::tokenize(pl.data);
        if (tok.empty())
            continue;

        // Registered first, as in legacy's counting pass (see handle_junctions), and as a divider
        // even when the row is refused below.
        const std::string& name = tok[0];
        int idx = add_unique(ctx.node_names, name, ctx.errors);
        if (idx < 0)
            continue; // duplicate ID (ERR 207, legacy input.c parity)

        ensure_node_capacity(ctx, idx);
        auto ui = static_cast<std::size_t>(idx);
        const auto drow = static_cast<std::size_t>(
            ctx.node_subtypes.set_node_type(ctx.nodes, idx, NodeType::DIVIDER));

        // Legacy divider_readParams (node.c:1139-1195), in its order: four items, an invert that
        // is a number (else ERROR 211, benchmarks #10), a divider type it knows (else
        // ERROR 205), five items for a TABULAR or CUTOFF divider and seven for a WEIR, and a
        // CUTOFF flow or WEIR parameters that are numbers; fewer items is ERROR 203. Such rows
        // used to be skipped, taken with zero parameters, or (an unknown type) run with the
        // default method, without a word. The diversion link and a TABULAR curve, names, are
        // resolved after reading (PostParseResolver).
        if (tok.size() < 4) {
            ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
            continue;
        }
        if (!numbers_ok(ctx.errors, tok, {1}))
            continue;
        // Legacy DividerTypeWords, read with findmatch: 0 CUTOFF, 1 TABULAR, 2 WEIR, 3 OVERFLOW.
        const int dkind = legacy_findmatch(tok[3], {"CUTOFF", "TABULAR", "WEIR", "OVERFLOW"});
        if (dkind < 0) {
            ctx.errors.push_back(format_error(ERR_KEYWORD, tok[3]));
            continue;
        }
        if (tok.size() < (dkind == 2 ? 7u : dkind == 3 ? 4u : 5u)) {
            ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
            continue;
        }
        if ((dkind == 0 && !numbers_ok(ctx.errors, tok, {4})) ||
            (dkind == 2 && !numbers_ok(ctx.errors, tok, {4, 5, 6})))
            continue;

        auto& D = ctx.node_subtypes.dividers;
        ctx.nodes.invert_elev[ui] = to_double(tok[1]);

        // tok[2] = diversion link name (resolved in post-parse)
        // Store link name for deferred resolution
        const std::string& div_link_name = tok[2];
        D.link_name[drow] = div_link_name;
        int dl = ctx.link_names.find(div_link_name);
        D.link[drow] = dl; // may be -1 if not yet parsed

        // tok[3] = divider type
        if (dkind == 0) {
            D.method[drow] = DividerType::CUTOFF;
            if (tok.size() > 4)
                D.cutoff[drow] = to_double(tok[4]);
        } else if (dkind == 3) {
            D.method[drow] = DividerType::OVERFLOW_DIV;
        } else if (dkind == 1) {
            D.method[drow] = DividerType::TABULAR;
            // tok[4] = curve name (deferred)
            if (tok.size() > 4) {
                D.curve_name[drow] = tok[4];
                int ci = ctx.find_curve(tok[4]);
                D.curve[drow] = ci; // may be -1
            }
        } else if (dkind == 2) {
            D.method[drow] = DividerType::WEIR;
            // Legacy column order (node.c:1112): qMin dhMax cWeir — dhMax is
            // token 5 and the discharge coefficient token 6 (was swapped).
            if (tok.size() > 4)
                D.cutoff[drow] = to_double(tok[4]);
            if (tok.size() > 5)
                D.max_depth[drow] = to_double(tok[5]);
            if (tok.size() > 6)
                D.cd[drow] = to_double(tok[6]);
        }

        // The optional tail is "maxDepth initDepth surDepth aPond", read from
        // the first token AFTER the type-specific parameters — legacy's `n`
        // (node.c divider_readParams, into x[7..10]).  OVERFLOW takes NO type
        // parameter, so its tail starts at token 4; CUTOFF (qCutoff) and
        // TABULAR (curve name) take one, WEIR (qMin dhMax cWeir) takes three.
        //
        // Two defects lived here: OVERFLOW used 5, so MaxDepth was read from
        // the InitDepth column; and initDepth/surDepth/aPond were never read
        // at all, so every divider silently lost them on load — not just on
        // save, since the live model carried the zeros into the simulation.
        int tail = 5;   // CUTOFF, TABULAR
        if (dkind == 3) // OVERFLOW
            tail = 4;
        else if (dkind == 2) // WEIR
            tail = 7;
        const int ntoks = static_cast<int>(tok.size());
        // Legacy reads the tail with getDouble too: a word is ERROR 211 (benchmarks #10).
        const auto t = static_cast<std::size_t>(tail);
        if (!numbers_ok(ctx.errors, tok, {t, t + 1, t + 2, t + 3}))
            continue;
        if (ntoks > tail)
            ctx.nodes.full_depth[ui] = to_double(tok[tail]);
        if (ntoks > tail + 1)
            ctx.nodes.init_depth[ui] = to_double(tok[tail + 1]);
        if (ntoks > tail + 2)
            ctx.nodes.sur_depth[ui] = to_double(tok[tail + 2]);
        if (ntoks > tail + 3)
            ctx.nodes.ponded_area[ui] = to_double(tok[tail + 3]);
        if (!pl.comment.empty())
            ctx.nodes.comments[ui] = pl.comment;
    }
}

// ============================================================================
// handle_storage()
// ============================================================================

/**
 * @brief Parse storage geometry, raw shape parameters and optional exfiltration.
 *
 * A row with fewer items than legacy requires appends ERR_ITEMS; duplicate IDs append ERR_DUP_NAME
 * through add_unique and retain the earlier object. New rows and partial field writes are not
 * rolled back on later refusal/allocation; the STORAGE subtype is created before any check, as
 * legacy's counting pass registers the name. Registers STORAGE with elevation/max/initial depth,
 * then TABULAR curve name, FUNCTIONAL coefficients or geometric p1/p2/p3 with derived quadratic
 * coefficients when valid. An unknown shape appends ERR_KEYWORD; invalid geometric derivation
 * leaves default coefficients. Tail supplies surcharge, evaporation fraction, then bare Ksat or
 * suction/Ksat/IMD. Keeps raw project-unit dimensions/comments; no final geometry/table/finite
 * validation or exfiltration state initialization.
 *
 * @param[in,out] ctx Model context receiving authored definitions and errors; caller supplies a
 *     coherent BUILDING/input phase and serializes edits.
 * @param[in] lines Borrowed section rows, copied/tokenized synchronously; lengths/areas/flows
 *     remain project display units until post-parse conversion.
 */
void handle_storage(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& pl : parse_section(lines)) {
        ctx.input_row(pl.row);
        auto tok = Tokenizer::tokenize(pl.data);
        if (tok.empty())
            continue;

        // Registered first, as in legacy's counting pass (see handle_junctions), and as a
        // storage unit even when the row is refused below.
        const std::string& name = tok[0];
        int idx = add_unique(ctx.node_names, name, ctx.errors);
        if (idx < 0)
            continue; // duplicate ID (ERR 207, legacy input.c parity)

        ensure_node_capacity(ctx, idx);
        const auto srow = static_cast<std::size_t>(
            ctx.node_subtypes.set_node_type(ctx.nodes, idx, NodeType::STORAGE));

        // Legacy storage_readParams (node.c:672-708), in its order: six items, an invert and two
        // depths that are numbers (else ERROR 211, benchmarks #10), a shape it knows (else
        // ERROR 205), and for every shape but TABULAR eight items and three shape parameters
        // that are numbers; fewer items is ERROR 203. Rows of four or five items used to be
        // taken as FUNCTIONAL with zero coefficients, shorter ones skipped, and an unknown shape
        // run as FUNCTIONAL, without a word.
        if (tok.size() < 6) {
            ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
            continue;
        }
        if (!numbers_ok(ctx.errors, tok, {1, 2, 3}))
            continue;
        // The shape word as written first (this engine also writes PARABOLOID), then legacy
        // RelationWords read with findmatch (TABULARZ is TABULAR).
        StorageShape sshape = StorageShape::FUNCTIONAL;
        if (!storage_shape_from_keyword(Tokenizer::to_upper(tok[4]), sshape)) {
            static constexpr StorageShape kRelationShapes[] = {
                StorageShape::TABULAR, StorageShape::FUNCTIONAL, StorageShape::CYLINDRICAL,
                StorageShape::CONICAL, StorageShape::PARABOLOID, StorageShape::PYRAMIDAL};
            const int k = legacy_findmatch(tok[4], {"TABULAR", "FUNCTIONAL", "CYLINDRICAL",
                                                    "CONICAL", "PARABOLIC", "PYRAMIDAL"});
            if (k < 0) {
                ctx.errors.push_back(format_error(ERR_KEYWORD, tok[4]));
                continue;
            }
            sshape = kRelationShapes[k];
        }
        if (sshape != StorageShape::TABULAR && tok.size() < 8) {
            ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
            continue;
        }
        if (sshape != StorageShape::TABULAR && !numbers_ok(ctx.errors, tok, {5, 6, 7}))
            continue;
        // Legacy's ranges for the shape parameters (node.c:721-743): a FUNCTIONAL constant below
        // zero, a shape's length or width that is not positive, its third parameter below zero,
        // and a paraboloid of no height are ERROR 211 naming the parameter.
        if (sshape != StorageShape::TABULAR) {
            const double y0 = to_double(tok[5]);
            const double y1 = to_double(tok[6]);
            const double y2 = to_double(tok[7]);
            std::size_t bad = 0;
            if (sshape == StorageShape::FUNCTIONAL)
                bad = y2 < 0.0 ? 7 : 0;
            else if (y0 <= 0.0)
                bad = 5;
            else if (y1 <= 0.0)
                bad = 6;
            else if (y2 < 0.0 || (sshape == StorageShape::PARABOLOID && y2 == 0.0))
                bad = 7;
            if (bad != 0) {
                ctx.errors.push_back(format_error(ERR_NUMBER, tok[bad]));
                continue;
            }
        }
        // Legacy finds a TABULAR shape's curve before it reads the fields after it, so a curve
        // never defined is the row's error even when such a field is bad too (benchmarks #10).
        const auto curve_defined =
            [curve = sshape == StorageShape::TABULAR ? tok[5] : std::string()](
                const SimulationContext& c) { return curve.empty() || c.find_curve(curve) >= 0; };

        auto& S = ctx.node_subtypes.storages;
        ctx.nodes.invert_elev[idx] = to_double(tok[1]); // Elev
        ctx.nodes.full_depth[idx] = to_double(tok[2]);  // MaxDepth
        ctx.nodes.init_depth[idx] = to_double(tok[3]);  // InitDepth
        S.shape[srow] = sshape;

        if (sshape == StorageShape::TABULAR) {
            // Next token is curve name — resolve to index in post-parse pass
            S.curve[srow] = -1;
            if (tok.size() > 5)
                S.curve_name[srow] = tok[5];
        } else if (sshape == StorageShape::FUNCTIONAL) {
            // A1, A2, A0
            if (tok.size() > 5)
                S.a[srow] = to_double(tok[5]);
            if (tok.size() > 6)
                S.b[srow] = to_double(tok[6]);
            if (tok.size() > 7)
                S.c[srow] = to_double(tok[7]);
        } else {
            // CYLINDRICAL / CONICAL / PARABOLIC / PYRAMIDAL — three raw dimensions
            // (L, W, Z). Keep them verbatim for lossless round-trip AND derive the
            // quadratic area coefficients the solver evaluates (legacy discards the
            // raw values at this point; we don't).
            if (tok.size() > 5)
                S.p1[srow] = to_double(tok[5]);
            if (tok.size() > 6)
                S.p2[srow] = to_double(tok[6]);
            if (tok.size() > 7)
                S.p3[srow] = to_double(tok[7]);
            double a = 0.0, b = 0.0, c = 0.0;
            if (storage_shape_coeffs(sshape, S.p1[srow], S.p2[srow], S.p3[srow], a, b, c)) {
                S.a[srow] = a;
                S.b[srow] = b;
                S.c[srow] = c;
            }
            S.curve[srow] = -1;
        }

        // Optional: SurDepth, Fevap, then the exfiltration parameters —
        // TABULAR consumes one token for the curve name, every other shape
        // three numeric params (legacy storage_readParams n = 6 / 8).
        // legacy exfil_readStorageParams: ONE remaining token is a bare Ksat
        // (suction and IMD 0 → a constant Ks rate), otherwise three tokens
        // Psi Ksat IMD (Green-Ampt); Ksat 0 = no exfiltration. The third
        // token used to land in the dead `seep_rate` slot and the
        // Green-Ampt columns were never read, so every .inp storage
        // exfiltration (36 corpus decks) was silently ignored.
        const int param_offset = (sshape == StorageShape::TABULAR) ? 6 : 8;
        // Legacy reads these with getDouble too (exfil_readStorageParams for the last three): a
        // word is ERROR 211 (benchmarks #10). Two exfiltration items are ERROR 203, and a Ksat
        // that is not 0 with parameters Green-Ampt refuses (grnampt_setParams) ERROR 211 naming
        // no token.
        const auto po = static_cast<std::size_t>(param_offset);
        std::vector<std::string> fault;
        if (!numbers_ok(fault, tok, {po, po + 1, po + 2, po + 3, po + 4})) {
            ctx.row_error_after_names(std::move(fault.front()), curve_defined);
            continue;
        }
        if (const std::size_t ex = po + 2; tok.size() == ex + 2) {
            ctx.row_error_after_names(format_error(ERR_ITEMS, tok[0]), curve_defined);
            continue;
        } else if (tok.size() >= ex + 3) {
            const double suction = to_double(tok[ex]);
            const double ksat = to_double(tok[ex + 1]);
            const double imd = to_double(tok[ex + 2]);
            if (ksat != 0.0 && (suction < 0.0 || ksat <= 0.0 || imd < 0.0 || imd > 1.0)) {
                ctx.row_error_after_names(format_error(ERR_NUMBER, ""), curve_defined);
                continue;
            }
        } else if (tok.size() == ex + 1 && to_double(tok[ex]) < 0.0) {
            ctx.row_error_after_names(format_error(ERR_NUMBER, ""), curve_defined);
            continue;
        }
        if (static_cast<int>(tok.size()) > param_offset)
            ctx.nodes.sur_depth[idx] = to_double(tok[param_offset]);
        if (static_cast<int>(tok.size()) > param_offset + 1)
            S.evap_frac[srow] = to_double(tok[param_offset + 1]);
        {
            const int n = param_offset + 2;
            const int ntoks = static_cast<int>(tok.size());
            if (ntoks == n + 1) {
                S.exfil_suction[srow] = 0.0;
                S.exfil_ksat[srow] = to_double(tok[n]);
                S.exfil_imd[srow] = 0.0;
            } else if (ntoks >= n + 3) {
                S.exfil_suction[srow] = to_double(tok[n]);
                S.exfil_ksat[srow] = to_double(tok[n + 1]);
                S.exfil_imd[srow] = to_double(tok[n + 2]);
            }
        }
        if (!pl.comment.empty())
            ctx.nodes.comments[static_cast<std::size_t>(idx)] = pl.comment;
    }
}

// ============================================================================
// handle_coordinates()
// ============================================================================

/**
 * @brief Assign node map coordinates and mark explicit coordinate presence.
 *
 * Known node IDs overwrite X/Y (last duplicate wins) and set node_has_xy=1; short/unknown rows skip
 * silently. Grows coordinate/mask arrays as needed, preserving other nodes. Permissive numeric
 * parsing can write fallback values; no finite/range validation or node creation.
 *
 * @param[in,out] ctx Model context receiving authored definitions and errors; caller supplies a
 *     coherent BUILDING/input phase and serializes edits.
 * @param[in] lines Borrowed NODE X Y rows in authored map units, without CRS transformation.
 */
void handle_coordinates(SimulationContext& ctx, const std::vector<std::string>& lines) {
    ensure_spatial_capacity(ctx, ctx.node_names.size());

    // One row per node — hoist the token buffer so the loop allocates nothing
    // after the first row. Quoted node names fall back to the owned tokenizer,
    // which tokenize_views_into cannot handle; same result, more allocation.
    std::vector<std::string_view> tok;
    std::vector<std::string> quoted;

    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        if (line.find('"') == std::string::npos) {
            Tokenizer::tokenize_views_into(line, tok);
        } else {
            quoted = Tokenizer::tokenize(line);
            tok.assign(quoted.begin(), quoted.end());
        }
        if (tok.size() < 3)
            continue;

        const int idx = ctx.node_names.find(tok[0]);
        if (idx < 0)
            continue; // unknown node — silently skip

        ensure_spatial_capacity(ctx, idx + 1);

        ctx.spatial.node_x[idx] = to_double(tok[1]);
        ctx.spatial.node_y[idx] = to_double(tok[2]);
        if (ctx.spatial.node_has_xy.size() < ctx.spatial.node_x.size())
            ctx.spatial.node_has_xy.resize(ctx.spatial.node_x.size(), 0);
        ctx.spatial.node_has_xy[static_cast<std::size_t>(idx)] = 1; // G-X2
    }
}

} /* namespace openswmm::input */

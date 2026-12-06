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
 * @file      LinksHandler.cpp
 * @brief     Section handlers for [CONDUITS], [PUMPS], [ORIFICES], [WEIRS], [OUTLETS], [XSECTIONS], [LOSSES], [TRANSECTS].
 *
 * ### [CONDUITS] format
 * ```
 * ;; Name   Node1   Node2   Length  Roughness  InOffset  OutOffset  InitFlow  MaxFlow
 * C1        J1      J2      100.0   0.013      0.0       0.0        0.0       0.0
 * ```
 *
 * ### [XSECTIONS] format
 * ```
 * ;; Link   Shape       Geom1  Geom2  Geom3  Geom4  Barrels
 * C1        CIRCULAR    1.0    0.0    0.0    0.0    1
 * ```
 *
 * @see Legacy reference: src/solver/input.c — readLink(), readXsect()
 * @ingroup engine_input
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "LinksHandler.hpp"

#include "../Tokenizer.hpp"
#include "../SectionParser.hpp"
#include "../../core/SimulationContext.hpp"
#include "../../core/ErrorCodes.hpp"
#include "../../core/Constants.hpp"
#include "../../data/LinkData.hpp"
#include "../../data/InfraData.hpp"

#include "../InputParseUtils.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

namespace openswmm::input {

/**
 * @brief Extend base-link arrays through a registered index.
 *
 * Preserves existing prefixes; does not size flattened pollutant matrices. Allocation failures may
 * interrupt column extension.
 *
 * @param[in,out] ctx Model whose LinkData receives default new rows; separate
 *     names/subtypes/spatial data unchanged.
 * @param[in] idx Nonnegative registered index <INT_MAX so idx+1 fits.
 */
static void ensure_link_capacity(SimulationContext& ctx, int idx) {
    ctx.links.grow_to(idx + 1);
}

// Resolve a link's end nodes and record the raw names for deferred
// re-resolution. Legacy parsing is order-independent, so a link section may
// precede [JUNCTIONS]/[OUTFALLS]/etc.; without the deferred pass the link is
// loaded silently orphaned (node1/node2 == -1) and the .inp writer then emits
// '*' in the FromNode/ToNode columns.
/**
 * @brief Resolve link end-node names now and retain them for post-parse replay.
 *
 * Assigns current name-index results (possibly -1) before appending the deferred mapping. Does not
 * create nodes or enforce endpoint uniqueness/topology; allocation failure can follow endpoint
 * assignment.
 *
 * @param[in,out] ctx Coherent context with pending_link_nodes receiving an owned copy of both
 *     names.
 * @param[in] idx Existing link index with node1/node2 columns allocated.
 * @param[in] n1 Borrowed upstream/authored from-node name.
 * @param[in] n2 Borrowed downstream/authored to-node name.
 */
static void set_link_nodes(SimulationContext& ctx, int idx, const std::string& n1,
                           const std::string& n2) {
    ctx.links.node1[idx] = ctx.node_names.find(n1);
    ctx.links.node2[idx] = ctx.node_names.find(n2);
    ctx.pending_link_nodes.emplace_back(idx, std::make_pair(n1, n2));
}

namespace {

// legacy link.c: under LINK_OFFSETS ELEVATION a '*' offset token means "this
// end sits at the node invert" and is stored as MISSING (conduit_readParams
// :966/969, orifice :1672, weir :2079, outlet :2591); getOffsetHeight then
// turns MISSING into a zero offset. Reading it as 0.0 instead makes the offset
// an ELEVATION of zero — on driveway's ditch (invert -0.75) that lifted the
// conduit 0.75 ft off the node and cut its flow depth from 1.75 ft to 1.0.
/**
 * @brief Interpret an authored link offset or elevation sentinel.
 *
 * Does not subtract node invert, convert units or clamp negative depths; caller/post-parse handles
 * those policies.
 *
 * @param[in] ctx Borrowed options specifying DEPTH (0) or ELEVATION (1) convention.
 * @param[in] tok Borrowed offset token; leading * under ELEVATION means missing-at-invert.
 * @return constants::MISSING for the elevation sentinel, otherwise permissive to_double result in
 *     project length units.
 */
double offsetToken(const SimulationContext& ctx, const std::string& tok) {
    if (ctx.options.link_offsets == 1 && !tok.empty() && tok[0] == '*')
        return constants::MISSING;
    return to_double(tok);
}

/**
 * @brief numbers_ok for one field that legacy does not read when it starts with '*'.
 *
 * Legacy skips such a field for an offset under LINK_OFFSETS ELEVATION (@p star from
 * ctx.options.link_offsets == 1) and for a weir's optional fields (@p star true); any other token
 * in it is read with getDouble, so a word is ERROR 211 naming it (benchmarks #10).
 *
 * @param[in,out] errors Sink receiving the ERR_NUMBER of a bad field.
 * @param[in] tok The row's tokens.
 * @param[in] i Token index; a field past the row's end is not checked.
 * @param[in] star True where a leading '*' means "not given".
 * @return True when the field is absent, starred (where allowed) or a whole number.
 */
bool number_or_star_ok(std::vector<std::string>& errors, const std::vector<std::string>& tok,
                       std::size_t i, bool star) {
    if (star && i < tok.size() && !tok[i].empty() && tok[i][0] == '*')
        return true;
    return numbers_ok(errors, tok, {i});
}

} // namespace

// ============================================================================
// handle_conduits()
// ============================================================================

/**
 * @brief Parse conduit length/roughness, offsets and optional initial/limited flow.
 *
 * Every row registers its link and subtype first, as legacy's counting pass registers the name;
 * duplicate link IDs append ERR_DUP_NAME and preserve the earlier row. A row with fewer items than
 * legacy requires appends ERR_ITEMS, and a word in a field legacy reads as a number ERR_NUMBER.
 * Accepted rows retain comments and record both endpoint names for later resolution; full
 * hydraulic/topology validation occurs later. Requires NAME N1 N2 LENGTH ROUGHNESS OFFSET1 OFFSET2.
 * Offset * is preserved as missing under elevation convention. Does not calculate slope, full flow,
 * geometry or apply filled-circular sediment offsets.
 *
 * @param[in,out] ctx Context with coherent authored link/base/subtype stores; caller serializes
 *     input-phase mutation.
 * @param[in] lines Borrowed section rows, tokenized/copied synchronously; geometry/flow values
 *     remain project display units pending resolution.
 */
void handle_conduits(SimulationContext& ctx, const std::vector<std::string>& lines) {
    // Pre-reserve from the section's row count (an upper bound: some rows
    // are comments or duplicates). Capacity only — see reserve_to().
    ctx.links.reserve_to(ctx.links.count() + static_cast<int>(lines.size()));
    ctx.link_names.reserve(static_cast<std::size_t>(ctx.link_names.size()) + lines.size());
    for (const auto& pl : parse_section(lines)) {
        ctx.input_row(pl.row);
        auto tok = Tokenizer::tokenize(pl.data);
        if (tok.empty())
            continue;

        // Legacy registers every row's name in its counting pass, before it reads any of the
        // row, so a row refused below still defines its link: the [XSECTIONS] and [LOSSES] rows
        // naming it find it instead of adding ERROR 209 there. A second definition (any case
        // spelling) is ERR 207.
        const std::string& name = tok[0];
        int idx = add_unique(ctx.link_names, name, ctx.errors);
        if (idx < 0)
            continue; // duplicate ID (ERR 207, legacy input.c parity)

        ensure_link_capacity(ctx, idx);

        const int cr = ctx.link_subtypes.set_link_type(ctx.links, idx, LinkType::CONDUIT);
        const auto ucr = static_cast<std::size_t>(cr);

        // Legacy conduit_readParams: Name Node1 Node2 Length Roughness In Out are required,
        // else ERROR 203. v6 skipped such a row without a word.
        if (tok.size() < 7) {
            ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
            continue;
        }

        set_link_nodes(ctx, idx, tok[1], tok[2]);
        // Legacy reads the length, roughness, offsets, initial and maximum flow with getDouble:
        // a word in any is ERROR 211 naming it, where v6 read it as 0 (benchmarks #10).
        const bool elev = ctx.options.link_offsets == 1;
        if (!numbers_ok(ctx.errors, tok, {3, 4}) || !number_or_star_ok(ctx.errors, tok, 5, elev) ||
            !number_or_star_ok(ctx.errors, tok, 6, elev) || !numbers_ok(ctx.errors, tok, {7, 8}))
            continue;
        ctx.link_subtypes.conduits.length[ucr] = to_double(tok[3]);
        ctx.link_subtypes.conduits.roughness[ucr] = to_double(tok[4]);
        ctx.links.offset1[idx] = offsetToken(ctx, tok[5]);
        ctx.links.offset2[idx] = offsetToken(ctx, tok[6]);
        if (tok.size() > 7)
            ctx.links.q0[idx] = to_double(tok[7]);
        if (tok.size() > 8)
            ctx.links.q_limit[idx] = to_double(tok[8]);
        if (!pl.comment.empty())
            ctx.links.comments[static_cast<std::size_t>(idx)] = pl.comment;
    }
}

// ============================================================================
// handle_pumps()
// ============================================================================

/**
 * @brief Parse pump curves, initial status and start/shutoff depths.
 *
 * Every row registers its link and subtype first, as legacy's counting pass registers the name;
 * duplicate link IDs append ERR_DUP_NAME and preserve the earlier row. A row with fewer items than
 * legacy requires appends ERR_ITEMS, and a word in a field legacy reads as a number ERR_NUMBER.
 * Accepted rows retain comments and record both endpoint names for later resolution; full
 * hydraulic/topology validation occurs later. Curve * leaves unresolved -1 for an ideal pump; other
 * names are retained and looked up as curves. Optional status is ON only for that exact folded
 * token, otherwise OFF; writes setting and target. Does not validate curve type or startup versus
 * shutoff ordering.
 *
 * @param[in,out] ctx Context with coherent authored link/base/subtype stores; caller serializes
 *     input-phase mutation.
 * @param[in] lines Borrowed section rows, tokenized/copied synchronously; geometry/flow values
 *     remain project display units pending resolution.
 */
void handle_pumps(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& pl : parse_section(lines)) {
        ctx.input_row(pl.row);
        auto tok = Tokenizer::tokenize(pl.data);
        if (tok.empty())
            continue;

        // Registered before any check, as in handle_conduits.
        const std::string& name = tok[0];
        int idx = add_unique(ctx.link_names, name, ctx.errors);
        if (idx < 0)
            continue; // duplicate ID (ERR 207, legacy input.c parity)

        ensure_link_capacity(ctx, idx);

        const int pr = ctx.link_subtypes.set_link_type(ctx.links, idx, LinkType::PUMP);
        const auto upr = static_cast<std::size_t>(pr);
        // Legacy pump_readParams: a row without both end nodes is ERROR 203.
        if (tok.size() < 3) {
            ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
            continue;
        }
        set_link_nodes(ctx, idx, tok[1], tok[2]);
        // tok[3]: pump curve name — store for deferred resolution.
        // "*" is the ideal-pump placeholder (legacy pump_readParams,
        // link.c:1437), not a curve name: leave curve at -1 so the pump is
        // typed IDEAL (curve_type 6) instead of raising ERR_NAME on a lookup
        // of "*". The .inp writer emits "*" for an unset curve, so rejecting
        // it here broke the save/re-open round-trip for ideal pumps.
        if (tok.size() > 3 && tok[3] != "*") {
            ctx.links.pump_curve_name[idx] = tok[3];
            ctx.link_subtypes.pumps.curve[upr] = ctx.find_curve(tok[3]);
        }
        // tok[4]: init status (legacy link.c pump_readParams: findmatch over OffOnWords,
        // ERROR 205 when the word begins with neither OFF nor ON)
        if (tok.size() > 4) {
            const int state = legacy_findmatch(tok[4], {"OFF", "ON"});
            if (state < 0) {
                ctx.errors.push_back(format_error(ERR_KEYWORD, tok[4]));
                continue;
            }
            const bool on = state == 1;
            ctx.link_subtypes.pumps.init_state[upr] = on ? uint8_t{1} : uint8_t{0};
            double init_val = on ? 1.0 : 0.0;
            ctx.links.setting[idx] = init_val;
            ctx.links.target_setting[idx] = init_val;
        }
        // tok[5]: startup depth, tok[6]: shutoff depth (legacy getDouble: a word is ERROR 211)
        if (!numbers_ok(ctx.errors, tok, {5, 6}))
            continue;
        if (tok.size() > 5)
            ctx.link_subtypes.pumps.startup[upr] = to_double(tok[5]);
        if (tok.size() > 6)
            ctx.link_subtypes.pumps.shutoff[upr] = to_double(tok[6]);
        if (!pl.comment.empty())
            ctx.links.comments[static_cast<std::size_t>(idx)] = pl.comment;
    }
}

// ============================================================================
// handle_orifices()
// ============================================================================

/**
 * @brief Parse orifice orientation, offset, discharge coefficient and gate timing.
 *
 * Every row registers its link and subtype first, as legacy's counting pass registers the name;
 * duplicate link IDs append ERR_DUP_NAME and preserve the earlier row. A row with fewer items than
 * legacy requires appends ERR_ITEMS, and a word in a field legacy reads as a number ERR_NUMBER.
 * Accepted rows retain comments and record both endpoint names for later resolution; full
 * hydraulic/topology validation occurs later. SIDE maps to1, every other supplied orientation token
 * to BOTTOM0. Offset follows DEPTH/ELEVATION sentinel policy; gate uses tokenizer boolean parsing.
 * Open/close rate is stored as its raw authored scalar; no timing conversion or solver state update
 * here.
 *
 * @param[in,out] ctx Context with coherent authored link/base/subtype stores; caller serializes
 *     input-phase mutation.
 * @param[in] lines Borrowed section rows, tokenized/copied synchronously; geometry/flow values
 *     remain project display units pending resolution.
 */
void handle_orifices(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& pl : parse_section(lines)) {
        ctx.input_row(pl.row);
        auto tok = Tokenizer::tokenize(pl.data);
        if (tok.empty())
            continue;

        // Registered before any check, as in handle_conduits.
        const std::string& name = tok[0];
        int idx = add_unique(ctx.link_names, name, ctx.errors);
        if (idx < 0)
            continue; // duplicate ID (ERR 207, legacy input.c parity)

        ensure_link_capacity(ctx, idx);

        const int orr = ctx.link_subtypes.set_link_type(ctx.links, idx, LinkType::ORIFICE);
        const auto uorr = static_cast<std::size_t>(orr);
        // Legacy orifice_readParams: Name Node1 Node2 Type Offset Cd are required, else
        // ERROR 203. v6 skipped a row of fewer than 3 and read the rest as defaults.
        if (tok.size() < 6) {
            ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
            continue;
        }
        set_link_nodes(ctx, idx, tok[1], tok[2]);
        // tok[3]: SIDE or BOTTOM → orifice_type (0=BOTTOM, 1=SIDE); legacy
        // orifice_readParams reads OrificeTypeWords with findmatch, ERROR 205 otherwise
        if (tok.size() > 3) {
            const int otype = legacy_findmatch(tok[3], {"SIDE", "BOTTOM"});
            if (otype < 0) {
                ctx.errors.push_back(format_error(ERR_KEYWORD, tok[3]));
                continue;
            }
            ctx.link_subtypes.orifices.orifice_type[uorr] = otype == 0 ? 1.0 : 0.0;
        }
        // Legacy reads the offset and discharge coefficient with getDouble: a word is ERROR 211
        // (benchmarks #10).
        if (!number_or_star_ok(ctx.errors, tok, 4, ctx.options.link_offsets == 1) ||
            !numbers_ok(ctx.errors, tok, {5}))
            continue;
        // tok[4]: offset (height above invert)
        if (tok.size() > 4)
            ctx.links.offset1[idx] = offsetToken(ctx, tok[4]);
        // tok[5]: discharge coefficient
        if (tok.size() > 5)
            ctx.link_subtypes.orifices.cd[uorr] = to_double(tok[5]);
        // tok[6]: flap gate (YES/NO; legacy findmatch, ERROR 205 otherwise)
        if (tok.size() > 6) {
            const int gated = legacy_no_yes(tok[6]);
            if (gated < 0) {
                ctx.errors.push_back(format_error(ERR_KEYWORD, tok[6]));
                continue;
            }
            ctx.links.has_flap_gate[idx] = gated == 1;
        }
        // tok[7]: open/close time (seconds; legacy getDouble, a word is ERROR 211)
        if (!numbers_ok(ctx.errors, tok, {7}))
            continue;
        if (tok.size() > 7)
            ctx.link_subtypes.orifices.orate[uorr] = to_double(tok[7]);
        if (!pl.comment.empty())
            ctx.links.comments[static_cast<std::size_t>(idx)] = pl.comment;
    }
}

// ============================================================================
// handle_weirs()
// ============================================================================

/**
 * @brief Parse weir type, crest/coefficient, surcharge and roadway authoring.
 *
 * Every row registers its link and subtype first, as legacy's counting pass registers the name;
 * duplicate link IDs append ERR_DUP_NAME and preserve the earlier row. A row with fewer items than
 * legacy requires appends ERR_ITEMS, and a word in a field legacy reads as a number ERR_NUMBER.
 * Accepted rows retain comments and record both endpoint names for later resolution; full
 * hydraulic/topology validation occurs later. Unknown type defaults TRANSVERSE; supports
 * SIDEFLOW/V-NOTCH/TRAPEZOIDAL/ROADWAY. Retains optional coefficient curve name for later binding.
 * * preserves defaults for secondary coefficient/surcharge; roadway fields apply only to ROADWAY.
 * No unit conversion or complete type/range validation.
 *
 * @param[in,out] ctx Context with coherent authored link/base/subtype stores; caller serializes
 *     input-phase mutation.
 * @param[in] lines Borrowed section rows, tokenized/copied synchronously; geometry/flow values
 *     remain project display units pending resolution.
 */
void handle_weirs(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& pl : parse_section(lines)) {
        ctx.input_row(pl.row);
        auto tok = Tokenizer::tokenize(pl.data);
        if (tok.empty())
            continue;

        // Registered before any check, as in handle_conduits.
        const std::string& name = tok[0];
        int idx = add_unique(ctx.link_names, name, ctx.errors);
        if (idx < 0)
            continue; // duplicate ID (ERR 207, legacy input.c parity)

        ensure_link_capacity(ctx, idx);

        const int wr = ctx.link_subtypes.set_link_type(ctx.links, idx, LinkType::WEIR);
        const auto uwr = static_cast<std::size_t>(wr);
        // Legacy weir_readParams: Name Node1 Node2 Type Height Cd are required, else ERROR 203.
        // v6 skipped a row of fewer than 3 and read the rest as defaults.
        if (tok.size() < 6) {
            ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
            continue;
        }
        set_link_nodes(ctx, idx, tok[1], tok[2]);
        // tok[3]: weir type (TRANSVERSE=0, SIDEFLOW=1, V-NOTCH=2, TRAPEZOIDAL=3,
        // ROADWAY=4 — legacy WeirTypeWords order, read with findmatch in
        // weir_readParams; ERROR 205 when none matches)
        double wt = 0.0;
        if (tok.size() > 3) {
            const int wtype = legacy_findmatch(
                tok[3], {"TRANSVERSE", "SIDEFLOW", "V-NOTCH", "TRAPEZOIDAL", "ROADWAY"});
            if (wtype < 0) {
                ctx.errors.push_back(format_error(ERR_KEYWORD, tok[3]));
                continue;
            }
            wt = wtype;
            ctx.link_subtypes.weirs.weir_type[uwr] = wt;
        }
        // Legacy reads the crest height and discharge coefficient with getDouble: a word is
        // ERROR 211 (benchmarks #10).
        if (!number_or_star_ok(ctx.errors, tok, 4, ctx.options.link_offsets == 1) ||
            !numbers_ok(ctx.errors, tok, {5}))
            continue;
        // tok[4]: crest height (above invert)
        if (tok.size() > 4)
            ctx.link_subtypes.weirs.crest_height[uwr] = offsetToken(ctx, tok[4]);
        // tok[5]: discharge coefficient
        if (tok.size() > 5)
            ctx.link_subtypes.weirs.cd[uwr] = to_double(tok[5]);
        // tok[6]: flap gate (YES/NO; legacy findmatch, ERROR 205 otherwise; '*' keeps NO)
        if (tok.size() > 6 && tok[6] != "*") {
            const int gated = legacy_no_yes(tok[6]);
            if (gated < 0) {
                ctx.errors.push_back(format_error(ERR_KEYWORD, tok[6]));
                continue;
            }
            ctx.links.has_flap_gate[idx] = gated == 1;
        }
        // Legacy reads the end contractions and the end-section coefficient with getDouble
        // unless they start with '*': a word is ERROR 211.
        if (!number_or_star_ok(ctx.errors, tok, 7, true) ||
            !number_or_star_ok(ctx.errors, tok, 8, true))
            continue;
        // tok[7]: end contractions
        if (tok.size() > 7)
            ctx.link_subtypes.weirs.end_contractions[uwr] = to_double(tok[7]);
        // tok[8]: end-section discharge coeff (legacy cDisch2, link.c weir_readParams x[5])
        if (tok.size() > 8 && tok[8] != "*")
            ctx.link_subtypes.weirs.cd2[uwr] = to_double(tok[8]);
        // tok[9]: can-surcharge flag (legacy x[6], default YES)
        if (tok.size() > 9 && tok[9] != "*") {
            const int surcharge = legacy_no_yes(tok[9]);
            if (surcharge < 0) {
                ctx.errors.push_back(format_error(ERR_KEYWORD, tok[9]));
                continue;
            }
            ctx.link_subtypes.weirs.can_surcharge[uwr] = static_cast<uint8_t>(surcharge);
        }
        // tok[10] road width, tok[11] road surface (legacy weir_readParams
        // x[7], x[8]: read for a ROADWAY weir only; an unknown surface word
        // leaves 0 = no surface → the user's Cd is used as is)
        if (wt == 4.0) {
            if (!numbers_ok(ctx.errors, tok, {10})) // legacy getDouble: a word is ERROR 211
                continue;
            if (tok.size() > 10)
                ctx.link_subtypes.weirs.road_width[uwr] = to_double(tok[10]);
            if (tok.size() > 11) {
                const std::string surf = Tokenizer::to_upper(tok[11]);
                ctx.link_subtypes.weirs.road_surface[uwr] = surf == "PAVED"    ? int8_t{1}
                                                            : surf == "GRAVEL" ? int8_t{2}
                                                                               : int8_t{0};
            }
        }
        // tok[12]: discharge-coefficient curve (legacy x[9], any weir type);
        // the name is kept on the link's curve-name slot and resolved to a
        // table index once every [CURVES] entry is read.
        if (tok.size() > 12 && tok[12] != "*") {
            const auto uidx = static_cast<std::size_t>(idx);
            if (uidx < ctx.links.pump_curve_name.size())
                ctx.links.pump_curve_name[uidx] = tok[12];
        }
        if (!pl.comment.empty())
            ctx.links.comments[static_cast<std::size_t>(idx)] = pl.comment;
    }
}

// ============================================================================
// handle_outlets()
// ============================================================================

/**
 * @brief Parse functional/tabular outlet ratings and optional flap gate.
 *
 * Every row registers its link and subtype first, as legacy's counting pass registers the name;
 * duplicate link IDs append ERR_DUP_NAME and preserve the earlier row. A row with fewer items than
 * legacy requires appends ERR_ITEMS, and a word in a field legacy reads as a number ERR_NUMBER.
 * Accepted rows retain comments and record both endpoint names for later resolution; full
 * hydraulic/topology validation occurs later. Crest uses offset sentinel policy and negative DEPTH
 * crests clamp to zero. Rating type detects uppercase TABULAR/DEPTH substrings case-sensitively;
 * other strings imply functional head. Tabular stores a curve name; functional stores
 * coefficient/exponent. Gate position follows rating arity; no rating-curve validation or hydraulic
 * computation.
 *
 * @param[in,out] ctx Context with coherent authored link/base/subtype stores; caller serializes
 *     input-phase mutation.
 * @param[in] lines Borrowed section rows, tokenized/copied synchronously; geometry/flow values
 *     remain project display units pending resolution.
 */
void handle_outlets(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& pl : parse_section(lines)) {
        ctx.input_row(pl.row);
        auto tok = Tokenizer::tokenize(pl.data);
        if (tok.empty())
            continue;

        // Registered before any check, as in handle_conduits.
        const std::string& name = tok[0];
        int idx = add_unique(ctx.link_names, name, ctx.errors);
        if (idx < 0)
            continue; // duplicate ID (ERR 207, legacy input.c parity)

        ensure_link_capacity(ctx, idx);

        const int olr = ctx.link_subtypes.set_link_type(ctx.links, idx, LinkType::OUTLET);
        const auto uolr = static_cast<std::size_t>(olr);
        // Legacy outlet_readParams: Name Node1 Node2 Offset Type and a curve or coefficient are
        // required, else ERROR 203. v6 skipped a row of fewer than 3 and read the rest as
        // defaults.
        if (tok.size() < 6) {
            ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
            continue;
        }
        set_link_nodes(ctx, idx, tok[1], tok[2]);
        // Legacy reads the offset with getDouble: a word is ERROR 211 (benchmarks #10).
        if (!number_or_star_ok(ctx.errors, tok, 3, ctx.options.link_offsets == 1))
            continue;
        if (tok.size() > 3) {
            double crest = offsetToken(ctx, tok[3]);
            // legacy outlet_readParams (link.c:2594) zeroes a negative crest
            // under LINK_OFFSETS DEPTH as it reads it, so the mirrored offset2
            // and the regulator raise both see 0, not the authored value.
            if (ctx.options.link_offsets == 0 && crest < 0.0)
                crest = 0.0;
            ctx.link_subtypes.outlets.crest_height[uolr] = crest;
        }
        // tok[4]: type string (TABULAR/HEAD, TABULAR/DEPTH, FUNCTIONAL/HEAD, FUNCTIONAL/DEPTH)
        // tok[5]: curve name (TABULAR) or C1 coefficient (FUNCTIONAL)
        // tok[6]: C2 exponent (FUNCTIONAL only)
        // outlet_type: 0=FUNCTIONAL_HEAD, 1=FUNCTIONAL_DEPTH,
        //              2=TABULAR_HEAD,     3=TABULAR_DEPTH
        // Legacy outlet_readParams: findmatch over RelationWords picks the rating, FUNCTIONAL
        // or (any other relation word) a curve, and ERROR 205 when none matches; the rating
        // is head-based only when the word after '/' is HEAD (any case, whole word).
        if (tok.size() > 4) {
            const std::string_view type_str = tok[4];
            const int rel = legacy_findmatch(type_str, {"TABULAR", "FUNCTIONAL", "CYLINDRICAL",
                                                        "CONICAL", "PARABOLIC", "PYRAMIDAL"});
            if (rel < 0) {
                ctx.errors.push_back(format_error(ERR_KEYWORD, tok[4]));
                continue;
            }
            std::string_view qualifier;
            if (const auto slash = type_str.find('/'); slash != std::string_view::npos) {
                qualifier = type_str.substr(slash);
                qualifier.remove_prefix(
                    std::min(qualifier.find_first_not_of('/'), qualifier.size()));
                qualifier = qualifier.substr(0, qualifier.find('/'));
            }
            const bool is_tabular = rel != 1;
            const bool is_head_based = legacy_strcomp(qualifier, "HEAD");
            ctx.link_subtypes.outlets.outlet_type[uolr] =
                is_tabular ? (is_head_based ? 2.0 : 3.0) : (is_head_based ? 0.0 : 1.0);
        }
        int outlet_type = static_cast<int>(ctx.link_subtypes.outlets.outlet_type[uolr]);
        bool is_tabular = (outlet_type >= 2);
        // Legacy: a FUNCTIONAL rating needs both its coefficient and exponent (ERROR 203) and
        // reads them with getDouble (a word is ERROR 211).
        if (!is_tabular) {
            if (tok.size() < 7) {
                ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
                continue;
            }
            if (!numbers_ok(ctx.errors, tok, {5, 6}))
                continue;
        }
        if (tok.size() > 5) {
            if (is_tabular) {
                // Store curve name in pump_curve_name for PostParseResolver
                auto uidx = static_cast<size_t>(idx);
                if (uidx < ctx.links.pump_curve_name.size())
                    ctx.links.pump_curve_name[uidx] = tok[5];
            } else {
                ctx.link_subtypes.outlets.coeff[uolr] = to_double(tok[5]);
            }
        }
        if (tok.size() > 6 && !is_tabular)
            ctx.link_subtypes.outlets.expon[uolr] = to_double(tok[6]);
        // Trailing optional Gated column (legacy link.c:395, x[4]). Its index
        // depends on the rating type, because FUNCTIONAL carries two rating
        // columns (C1, C2) where TABULAR carries one (the curve name):
        //   TABULAR/*    : Name N1 N2 Offset Type Curve  [Gated]  -> tok[6]
        //   FUNCTIONAL/* : Name N1 N2 Offset Type C1 C2  [Gated]  -> tok[7]
        const std::size_t gate_tok = is_tabular ? 6u : 7u;
        if (tok.size() > gate_tok) {
            const int gated = legacy_no_yes(tok[gate_tok]);
            if (gated < 0) {
                ctx.errors.push_back(format_error(ERR_KEYWORD, tok[gate_tok]));
                continue;
            }
            ctx.links.has_flap_gate[idx] = gated == 1;
        }
        if (!pl.comment.empty())
            ctx.links.comments[static_cast<std::size_t>(idx)] = pl.comment;
    }
}

// ============================================================================
// handle_xsections()
// ============================================================================

// Shape keywords in legacy's XsectTypeWords order (keywords.c:160-184). The
// order is part of the semantics: legacy resolves the shape with
// findmatch(), which returns the FIRST entry that is a PREFIX of the token
// (input.c:791-823), not an exact match, so "DUMMY_2" reads as DUMMY.
static const std::pair<std::string_view, XsectShape> SHAPE_WORDS[] = {
    {"DUMMY", XsectShape::DUMMY},
    {"CIRCULAR", XsectShape::CIRCULAR},
    {"FILLED_CIRCULAR", XsectShape::FILLED_CIRCULAR},
    {"RECT_CLOSED", XsectShape::RECT_CLOSED},
    {"RECT_OPEN", XsectShape::RECT_OPEN},
    {"TRAPEZOIDAL", XsectShape::TRAPEZOIDAL},
    {"TRIANGULAR", XsectShape::TRIANGULAR},
    {"PARABOLIC", XsectShape::PARABOLIC},
    {"POWER", XsectShape::POWER},
    {"RECT_TRIANGULAR", XsectShape::RECT_TRIANG},
    {"RECT_ROUND", XsectShape::RECT_ROUND},
    {"MODBASKETHANDLE", XsectShape::MODBASKETHANDLE},
    {"HORIZ_ELLIPSE", XsectShape::HORIZ_ELLIPSE},
    {"VERT_ELLIPSE", XsectShape::VERT_ELLIPSE},
    {"ARCH", XsectShape::ARCH},
    {"EGG", XsectShape::EGGSHAPED},
    {"HORSESHOE", XsectShape::HORSESHOE},
    {"GOTHIC", XsectShape::GOTHIC},
    {"CATENARY", XsectShape::CATENARY},
    {"SEMIELLIPTICAL", XsectShape::SEMIELLIPTICAL},
    {"BASKETHANDLE", XsectShape::BASKETHANDLE},
    {"SEMICIRCULAR", XsectShape::SEMICIRCULAR},
    {"IRREGULAR", XsectShape::IRREGULAR},
    {"CUSTOM", XsectShape::CUSTOM},
    {"FORCE_MAIN", XsectShape::FORCE_MAIN},
    {"STREET", XsectShape::STREET_XSECT},
    {"POLYGON", XsectShape::POLYGON},
};

// Legacy findmatch(tok[1], XsectTypeWords): first keyword that prefixes the
// (already upper-cased) token, or -1.
/**
 * @brief Find the first legacy cross-section keyword prefix.
 *
 * Order is legacy keyword order, independent of XsectShape enum ordinals.
 *
 * @param[in] s Borrowed already-uppercase shape token.
 * @return Index into SHAPE_WORDS or -1; keywords must be complete prefixes, suffixes are accepted.
 */
static int find_shape_word(std::string_view s) {
    int i = 0;
    for (const auto& [word, shape] : SHAPE_WORDS) {
        if (s.compare(0, word.size(), word) == 0)
            return i;
        ++i;
    }
    return -1;
}

/**
 * @brief Assign raw link cross-sections and defer unresolved referenced names.
 *
 * Unknown links defer the complete row for replay; <3 tokens append ERR_ITEMS, unknown shape
 * ERR_KEYWORD, a word in Geom1..Geom4 ERR_NUMBER. Shape is written before further item/positive
 * Geom1 checks, so later refusal can leave partial changes. IRREGULAR/STREET retain transect/street
 * name, CUSTOM retains shape-curve name and depth. Raw Geom1..4 persist for round trips; optional
 * positive barrel/culvert tokens cast from double and require finite int-representable input.
 * Derived geometry and references resolve later.
 *
 * @param[in,out] ctx Context with coherent authored link/base/subtype stores; caller serializes
 *     input-phase mutation.
 * @param[in] lines Borrowed section rows, tokenized/copied synchronously; geometry/flow values
 *     remain project display units pending resolution.
 */
void handle_xsections(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;
        // Legacy link.c:182 rejects a row with fewer than 3 items; skipping
        // it ran the link on its default cross-section.
        if (tok.size() < 3) {
            ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
            continue;
        }

        const int idx = ctx.link_names.find(tok[0]);
        if (idx < 0) {
            // The link is declared in a section further down the file. Stash the
            // row for InputReader to re-dispatch once everything is parsed; a
            // silent drop here left the link with zero area and zero flow.
            ctx.deferred_section_rows.emplace_back("XSECTIONS", line);
            continue;
        }

        ensure_link_capacity(ctx, idx);

        const std::string shape_str = Tokenizer::to_upper(tok[1]);
        const int shape_word = find_shape_word(shape_str);
        if (shape_word < 0) {
            // Legacy link.c:190 rejects an unmatched shape keyword outright.
            // v6 used to leave the link on its default shape and then parse the
            // geometry columns into it, so a deck naming a shape SWMM does not
            // have — "SEMI_ELLIPTICAL" for w_SEMIELLIPTICAL, or the literal
            // "UNKNOWN" an InfoWorks export writes when it cannot map a shape —
            // ran to completion against the wrong cross-section and reported
            // success.
            ctx.errors.push_back(format_error(ERR_KEYWORD, tok[1]));
            continue;
        }
        ctx.links.xsect_shape[idx] = SHAPE_WORDS[shape_word].second;

        // Legacy link.c:221: every shape but IRREGULAR and STREET needs its
        // four geometry items.
        if (ctx.links.xsect_shape[idx] != XsectShape::IRREGULAR &&
            ctx.links.xsect_shape[idx] != XsectShape::STREET_XSECT && tok.size() < 6) {
            ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
            continue;
        }
        // Legacy link.c reads Geom1..Geom4 with getDouble (a CUSTOM shape only
        // Geom1, then its shape curve), so a token that is not a number is
        // ERROR 211 naming it (benchmarks #10); v6's message also names the
        // column and the link, after the " in [" the reports compare up to.
        // xsect_setParams (xsect.c:233) then refuses Geom1 <= 0 for every
        // shape but DUMMY, and link.c:250 reports that as ERR_XSECT naming
        // the link (code review IO-13). (CUSTOM's own Geom1 test is
        // link.c:226.)
        // POLYGON's Geom1 is a Scale, not a full height; 0/blank is
        // documented as "no scale given" and resolves to 1.0
        // (PostParseResolver: `if (scale <= 0.0) scale = 1.0`), so the
        // > 0 test would reject a legal deck.
        if (ctx.links.xsect_shape[idx] != XsectShape::IRREGULAR &&
            ctx.links.xsect_shape[idx] != XsectShape::STREET_XSECT) {
            const std::size_t last = ctx.links.xsect_shape[idx] == XsectShape::CUSTOM ? 2 : 5;
            std::size_t bad = 0;
            for (std::size_t i = 2; i <= last && bad == 0; ++i) {
                double v = 0.0;
                if (!parse_double_strict(tok[i], v))
                    bad = i;
            }
            if (bad != 0) {
                ctx.errors.push_back(format_error(
                    ERR_NUMBER, tok[bad],
                    "in [XSECTIONS] for Geom" + std::to_string(bad - 1) + " of link " + tok[0]));
                continue;
            }
        }
        if (ctx.links.xsect_shape[idx] != XsectShape::IRREGULAR &&
            ctx.links.xsect_shape[idx] != XsectShape::STREET_XSECT &&
            ctx.links.xsect_shape[idx] != XsectShape::CUSTOM &&
            ctx.links.xsect_shape[idx] != XsectShape::DUMMY &&
            ctx.links.xsect_shape[idx] != XsectShape::POLYGON && !(to_double(tok[2]) > 0.0)) {
            ctx.errors.push_back(format_error(ERR_XSECT, tok[0],
                                              "(Geom1 " + tok[2] + " in [XSECTIONS] must be > 0)"));
            continue;
        }

        // IRREGULAR shapes: tok[2] is transect name, not a dimension.
        // STREET shapes:    tok[2] is street name, not a dimension.
        // CUSTOM shapes:    tok[2] = y_full, tok[3] = shape curve name.
        // POLYGON shapes:   tok[2] = scale, tok[3] = open-flag (both genuine
        //                   numbers, captured by the raw Geom1-4 block below);
        //                   curve name follows Barrels at tok[7], not tok[3]
        //                   like CUSTOM, since tok[3] here is real geometry.
        // All need deferred resolution (TRANSECTS/STREETS/CURVES may not be
        // parsed yet).
        if (ctx.links.xsect_shape[idx] == XsectShape::IRREGULAR ||
            ctx.links.xsect_shape[idx] == XsectShape::STREET_XSECT) {
            if (tok.size() > 2) {
                ctx.links.pump_curve_name[idx] = tok[2]; // Reuse field for transect/street name
                ctx.links.xsect_curve[idx] = -1;
            }
        } else if (ctx.links.xsect_shape[idx] == XsectShape::CUSTOM) {
            if (tok.size() > 2)
                ctx.links.xsect_y_full[idx] = to_double(tok[2]);
            if (tok.size() > 3) {
                ctx.links.pump_curve_name[idx] = tok[3]; // Shape curve name
                ctx.links.xsect_curve[idx] = -1;
            }
        } else if (ctx.links.xsect_shape[idx] == XsectShape::POLYGON) {
            // y_full/w_max come from PostParseResolver's compile() of the
            // boundary curve, not from these tokens — leave them at their
            // zero default rather than transiently holding scale/open-flag.
            if (tok.size() > 7) {
                ctx.links.pump_curve_name[idx] = tok[7]; // Boundary curve name
                ctx.links.xsect_cheb_idx[idx] = -1;
            } else {
                // A row short of tok[7] (e.g. Barrels omitted, which is
                // optional for every other shape) leaves pump_curve_name
                // empty; PostParseResolver's POLYGON block silently skips an
                // empty curve name, so without this the link would fall
                // through to a much later, harder-to-place "no usable
                // cross-section" error instead of pointing at the actual
                // malformed [XSECTIONS] row.
                ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
                continue;
            }
        } else {
            // Geom1 = full depth (diameter for circular, etc.)
            if (tok.size() > 2)
                ctx.links.xsect_y_full[idx] = to_double(tok[2]);
        }

        // Geom2 = width or second parameter (shape-dependent, skip for CUSTOM/POLYGON)
        if (ctx.links.xsect_shape[idx] != XsectShape::CUSTOM &&
            ctx.links.xsect_shape[idx] != XsectShape::POLYGON) {
            if (tok.size() > 3)
                ctx.links.xsect_w_max[idx] = to_double(tok[3]);
        }

        // Geom3 = third shape parameter (triangle depth, side slope, etc.)
        if (tok.size() > 4)
            ctx.links.xsect_y_bot[idx] = to_double(tok[4]);

        // Geom4 = fourth shape parameter (rBot, etc.)
        if (tok.size() > 5)
            ctx.links.xsect_r_bot[idx] = to_double(tok[5]);

        // Retain raw Geom1–Geom4 (display units) for lossless serialization —
        // the fields above are overwritten with derived geometry during init,
        // discarding e.g. a trapezoid's bottom width / side slopes.  Mirrors
        // swmm_link_set_xsect.  See LinkData::xsect_geom1.
        if (ctx.links.xsect_shape[idx] != XsectShape::IRREGULAR &&
            ctx.links.xsect_shape[idx] != XsectShape::STREET_XSECT) {
            if (tok.size() > 2)
                ctx.links.xsect_geom1[idx] = to_double(tok[2]);
            if (tok.size() > 3)
                ctx.links.xsect_geom2[idx] = to_double(tok[3]);
            if (tok.size() > 4)
                ctx.links.xsect_geom3[idx] = to_double(tok[4]);
            if (tok.size() > 5)
                ctx.links.xsect_geom4[idx] = to_double(tok[5]);
        }

        // Barrels (number of identical conduits, default 1). Cross-cutting
        // section: dual-write the conduit side-table row if it exists (the
        // [CONDUITS] handler created it); no-op for non-conduit links.
        const int cr = ctx.link_subtypes.conduit_row(idx);
        // Legacy link.c reads the count with atoi and stops with ERR_NUMBER when it
        // is not positive (0, -3, "abc", 0.5); v6 used to keep the default 1
        // without a message. Legacy never reads the item for IRREGULAR and STREET,
        // so there a bad value keeps the default as before. The range test also
        // keeps NaN, inf and values past INT_MAX away from the int conversion.
        if (tok.size() > 6 && cr >= 0) {
            const double barrels = to_double(tok[6]);
            if (barrels >= 1.0 && barrels <= std::numeric_limits<int>::max()) {
                ctx.link_subtypes.conduits.barrels[static_cast<std::size_t>(cr)] =
                    static_cast<int>(barrels);
            } else if (ctx.links.xsect_shape[idx] != XsectShape::IRREGULAR &&
                       ctx.links.xsect_shape[idx] != XsectShape::STREET_XSECT) {
                ctx.errors.push_back(format_error(ERR_NUMBER, tok[6],
                                                  "in [XSECTIONS] for Barrels of link " + tok[0] +
                                                      " (must be >= 1)"));
                continue;
            }
        }

        // Culvert code (optional, token 7). Not for POLYGON — token 7 there
        // is the boundary curve name, not a number.
        if (tok.size() > 7 && cr >= 0 && ctx.links.xsect_shape[idx] != XsectShape::POLYGON) {
            int cc = static_cast<int>(to_double(tok[7]));
            if (cc > 0)
                ctx.link_subtypes.conduits.culvert_code[static_cast<std::size_t>(cr)] = cc;
        }
    }
}

// ============================================================================
// handle_losses()
// ============================================================================

/**
 * @brief Assign conduit loss/seepage parameters and a shared link flap flag.
 *
 * Requires link and three loss coefficients (else ERR_ITEMS); unknown links defer the row. A word
 * in a coefficient or the seepage rate appends ERR_NUMBER. For a conduit writes available
 * inlet/outlet/average loss and seepage (authored rain-rate units); all link classes may receive
 * flap flag. No range/finite validation, sign normalization, unit conversion or resetting of
 * omitted parameters.
 *
 * @param[in,out] ctx Context with coherent authored link/base/subtype stores; caller serializes
 *     input-phase mutation.
 * @param[in] lines Borrowed section rows, tokenized/copied synchronously; geometry/flow values
 *     remain project display units pending resolution.
 */
void handle_losses(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;
        // Legacy link_readLossParams: Link Kentry Kexit Kavg are required, else ERROR 203. v6
        // skipped a row of fewer than 2 and read the rest as defaults.
        if (tok.size() < 4) {
            ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
            continue;
        }

        const int idx = ctx.link_names.find(tok[0]);
        if (idx < 0) {
            // Same deferral as [XSECTIONS] — the link may be declared later.
            ctx.deferred_section_rows.emplace_back("LOSSES", line);
            continue;
        }

        ensure_link_capacity(ctx, idx);

        // Legacy then reads the three coefficients with getDouble, the flap gate, and the
        // seepage rate with getDouble, in that order: a word in a number is ERROR 211 naming it
        // (benchmarks #10), and a gate word that is neither YES nor NO ERROR 205.
        if (!numbers_ok(ctx.errors, tok, {1, 2, 3}))
            continue;
        int gated = 0;
        if (tok.size() > 4) {
            gated = legacy_no_yes(tok[4]);
            if (gated < 0) {
                ctx.errors.push_back(format_error(ERR_KEYWORD, tok[4]));
                continue;
            }
        }
        if (!numbers_ok(ctx.errors, tok, {5}))
            continue;

        const int cr = ctx.link_subtypes.conduit_row(idx);
        const auto ucr = static_cast<std::size_t>(cr);
        if (cr >= 0) {
            if (tok.size() > 1)
                ctx.link_subtypes.conduits.loss_inlet[ucr] = to_double(tok[1]);
            if (tok.size() > 2)
                ctx.link_subtypes.conduits.loss_outlet[ucr] = to_double(tok[2]);
            if (tok.size() > 3)
                ctx.link_subtypes.conduits.loss_avg[ucr] = to_double(tok[3]);
            if (tok.size() > 5)
                ctx.link_subtypes.conduits.seep_rate[ucr] = to_double(tok[5]);
        }
        if (tok.size() > 4)
            ctx.links.has_flap_gate[idx] = gated == 1;
    }
}

// ============================================================================
// handle_transects()
// ============================================================================

/**
 * @brief Append transects from stateful NC, X1 and GR authoring records.
 *
 * NC tracks active roughness: positive values replace, zero inherits and negatives append
 * ERR_NUMBER. X1 appends a row even after a duplicate-name diagnostic, using active roughness, raw
 * station/elevation modifiers and zero encroachment/comments; zero length/width factors default
 * one. NC rows of fewer than 4 items, X1 of fewer than 10 and GR with an unpaired value append
 * ERR_ITEMS (an X1 row's transect is stored first), and a word in a number ERR_NUMBER. GR appends
 * elevation/station pairs to the most recent stored transect. No declared station-count, ordering,
 * bank or cross-section validation here; allocations can interrupt column alignment.
 *
 * @param[in,out] ctx Context with coherent authored link/base/subtype stores; caller serializes
 *     input-phase mutation.
 * @param[in] lines Borrowed section rows, tokenized/copied synchronously; geometry/flow values
 *     remain project display units pending resolution.
 */
void handle_transects(SimulationContext& ctx, const std::vector<std::string>& lines) {
    // Transect section uses 3-line blocks: NC, X1, GR
    // NC sets Manning's n values for the next transect.
    // X1 starts a new transect definition.
    // GR adds station-elevation pairs to the current transect.

    double nc_left = 0.0;
    double nc_right = 0.0;
    double nc_channel = 0.0;

    std::string pendingComment;
    for (const auto& pl : parse_section(lines)) {
        ctx.input_row(pl.row);
        if (!pl.comment.empty())
            pendingComment = pl.comment;
        auto tok = Tokenizer::tokenize(pl.data);
        if (tok.empty())
            continue;

        // Legacy transect_readParams reads TransectKeyWords with findmatch, ERROR 205 otherwise.
        const int key = legacy_findmatch(tok[0], {"NC", "X1", "GR"});
        if (key < 0) {
            ctx.errors.push_back(format_error(ERR_KEYWORD, tok[0]));
            continue;
        }
        const std::string keyword = key == 0 ? "NC" : key == 1 ? "X1" : "GR";

        if (keyword == "NC") {
            // NC  nLeft  nRight  nChannel
            //
            // A zero component means "unchanged from the preceding NC
            // record" (EPA SWMM 5.2.4; legacy transect.c::setManning), so
            // only positive values overwrite the active roughness. Zeroing
            // the stored values here wiped a previously declared channel
            // roughness and tripped ERR_TRANSECT_MANNING (227) during
            // validation for input EPA SWMM accepts.
            //
            // Legacy transect_readParams needs all three values (ERROR 203) and reads them with
            // getDouble (a word is ERROR 211, benchmarks #10).
            if (tok.size() < 4) {
                ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
                continue;
            }
            if (!numbers_ok(ctx.errors, tok, {1, 2, 3}))
                continue;
            const double n_left = (tok.size() > 1) ? to_double(tok[1]) : 0.0;
            const double n_right = (tok.size() > 2) ? to_double(tok[2]) : 0.0;
            const double n_channel = (tok.size() > 3) ? to_double(tok[3]) : 0.0;
            // A negative component is invalid input, not an inheritance
            // request (legacy setManning returns ERR_NUMBER for it).
            if (n_left < 0.0) {
                ctx.errors.push_back(format_error(ERR_NUMBER, tok[1]));
                continue;
            }
            if (n_right < 0.0) {
                ctx.errors.push_back(format_error(ERR_NUMBER, tok[2]));
                continue;
            }
            if (n_channel < 0.0) {
                ctx.errors.push_back(format_error(ERR_NUMBER, tok[3]));
                continue;
            }
            if (n_left > 0.0)
                nc_left = n_left;
            if (n_right > 0.0)
                nc_right = n_right;
            if (n_channel > 0.0)
                nc_channel = n_channel;
            // overbank roughness defaults to the channel value, as in legacy
            if (nc_left == 0.0)
                nc_left = nc_channel;
            if (nc_right == 0.0)
                nc_right = nc_channel;
        } else if (keyword == "X1") {
            // Per EPA SWMM 5 (transect.c::setParams) the X1 layout is:
            //   X1  Name  Nsta  Xleft  Xright  0  0  Lfactor  Xfactor  Yfactor
            // Tokens:  1     2     3      4    5  6    7         8         9
            // (Only two placeholder zeros sit between Xright and Lfactor —
            // NOT three; the SWMM 5 user-manual line "0 0 0 Lfactor Wfactor
            // Eoff" misled an earlier read of this code.)
            //
            // SWMM also treats Lfactor==0 / Xfactor==0 as "use 1.0" — both
            // are multiplicative modifiers, and EPA SWMM-generated files
            // routinely emit zero placeholders here. Without the same
            // default-to-one fallback the chart collapses every station to
            // x*0 = 0 (the "vertical line" cross-section bug).
            if (tok.size() < 2) {
                ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
                continue;
            }

            const std::string& name = tok[1];

            // A second X1 with the same name (any case spelling) is a
            // duplicate ID in legacy (ERR 207). Record the error but keep
            // parsing so the GR/NC lines that follow stay attached to a
            // consistent transect slot; the open fails on ctx.errors anyway.
            for (const auto& existing : ctx.transects.names) {
                if (ieq(existing, name)) {
                    ctx.errors.push_back(format_error(ERR_DUP_NAME, name));
                    break;
                }
            }

            ctx.transects.names.push_back(name);
            // All parallel arrays in TransectStore must be kept in lock-step
            // with `names` — count() reports names.size() and downstream
            // accessors (swmm_transect_get_comments / _encroachment /
            // _modifiers) index every array by the same `ui`. Missing a
            // push_back here lets a subsequent get_*() read past end of an
            // empty vector and crash. INP doesn't supply comments /
            // encroachment, so default them at parse time.
            ctx.transects.comments.push_back(pendingComment);
            pendingComment.clear();
            ctx.transects.n_left.push_back(nc_left);
            ctx.transects.n_right.push_back(nc_right);
            ctx.transects.n_channel.push_back(nc_channel);
            ctx.transects.x_left_bank.push_back((tok.size() > 3) ? to_double(tok[3]) : 0.0);
            ctx.transects.x_right_bank.push_back((tok.size() > 4) ? to_double(tok[4]) : 0.0);
            ctx.transects.x_left_encroachment.push_back(tok.size() > 5 ? to_double(tok[5]) : 0.0);
            ctx.transects.x_right_encroachment.push_back(tok.size() > 6 ? to_double(tok[6]) : 0.0);

            // The layout given in the manual has a third placeholder zero
            // (11 items); its factors start one item later.
            const std::size_t f = (tok.size() > 10) ? 8 : 7;
            double lFactor = (tok.size() > f) ? to_double(tok[f]) : 1.0;
            double xFactor = (tok.size() > f + 1) ? to_double(tok[f + 1]) : 1.0;
            double yFactor = (tok.size() > f + 2) ? to_double(tok[f + 2]) : 0.0;
            if (lFactor == 0.0)
                lFactor = 1.0;
            if (xFactor == 0.0)
                xFactor = 1.0;
            ctx.transects.length_factor.push_back(lFactor);
            ctx.transects.x_factor.push_back(xFactor);
            ctx.transects.y_factor.push_back(yFactor);

            ctx.transects.stations.emplace_back();
            ctx.transects.elevations.emplace_back();

            // Legacy registers the transect's name in its counting pass, so it is defined above
            // whatever follows, and the [XSECTIONS] rows naming it find it. transect_readParams
            // then needs 10 items (ERROR 203) and reads items 2-9, and 8-10 in the 11-item
            // layout, with getDouble (a word is ERROR 211, benchmarks #10). v6 read a row of
            // 3 to 9 items with defaults and skipped a shorter one without a word.
            if (tok.size() < 10) {
                ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
                continue;
            }
            if (!numbers_ok(ctx.errors, tok, {2, 3, 4, 5, 6, 7, 8, 9, 10}))
                continue;
        } else if (keyword == "GR") {
            // GR  elev  station  elev  station ... (pairs)
            //
            // Legacy transect_readParams refuses a value without its pair (ERROR 203), then
            // reads each value with getDouble (a word is ERROR 211, benchmarks #10). v6 dropped
            // the unpaired value and read a word as 0.
            if ((tok.size() - 1) % 2 != 0) {
                ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
                continue;
            }
            bool all_numbers = true;
            for (std::size_t i = 1; i < tok.size() && all_numbers; ++i)
                all_numbers = numbers_ok(ctx.errors, tok, {i});
            if (!all_numbers)
                continue;
            if (ctx.transects.names.empty())
                continue; // No active transect

            auto& sta = ctx.transects.stations.back();
            auto& elev = ctx.transects.elevations.back();

            // Pairs start at tok[1]: elev station elev station ...
            for (std::size_t i = 1; i + 1 < tok.size(); i += 2) {
                elev.push_back(to_double(tok[i]));
                sta.push_back(to_double(tok[i + 1]));
            }
        }
    }
}

} /* namespace openswmm::input */

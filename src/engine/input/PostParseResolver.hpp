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
 * @file      PostParseResolver.hpp
 * @brief     Post-parse cross-reference resolution for the input system.
 *
 * @details After all sections are parsed, some object references that
 *          appear forward (e.g., a subcatchment referencing a gage that
 *          appears later in the file) need to be resolved. This module
 *          performs a single sweep to fix up all -1 indices.
 *
 * Resolutions performed:
 * - `subcatch.gage[i]`     — re-look up by gage name
 * - `subcatch.outlet_node` — re-look up outlet by name
 * - `gages.ts_index`       — re-look up time series by name
 * - `nodes.outfall_param`  for TIDAL/TIMESERIES outfalls — resolve curve index
 * - `links.pump_curve`     — resolve pump curve by name
 *
 * @see InputReader.hpp — calls resolve() after all sections are dispatched
 * @ingroup engine_input
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_POST_PARSE_RESOLVER_HPP
#define OPENSWMM_ENGINE_POST_PARSE_RESOLVER_HPP

#include <span>
#include <string>

namespace openswmm {
struct SimulationContext;
enum class XsectGeometryMode : int; // SimulationOptions.hpp
namespace transect {
struct TransectData; // Transect.hpp
}
} // namespace openswmm

namespace openswmm::input {

/**
 * @brief Resolve all cross-references in ctx after all sections are parsed.
 *
 * @details This is a best-effort pass: references that still can't be
 *          resolved after the full file is read are left as -1 and a
 *          warning is stored in `ctx.warning_code`.
 *
 * @param ctx  Simulation context (mutated in place).
 */
void resolve_cross_references(SimulationContext& ctx);

/**
 * @brief Seed each DYNWAVE virtual junction's initial head from the surface interpolated
 *        between the nearest non-virtual nodes along its chain of conduits.
 *
 * Distance-weighted linear interpolation; requires at least one wet endpoint and leaves a
 * virtual junction dry when the interpolated surface sits below its invert. Writes init_depth,
 * depth, old_depth and head. Decks without virtual junctions, and FV models, are untouched.
 * Called at post-parse and again from SWMMEngine::initialize after the outfall stages are set,
 * so a chain ending at an outfall is seeded to its stage, not its invert (#227).
 *
 * @param[in,out] ctx Fully parsed simulation context with node depths and heads populated.
 */
void seed_virtual_junction_heads(SimulationContext& ctx);

/**
 * @brief (Re)load every FILE-source rain gage's data from disk.
 *
 * @details Runs as part of resolve_cross_references() during open(). Exposed
 *          separately so an editing host can pick up a changed file path,
 *          station, or units without reopening the model — nothing else
 *          re-runs it, so `swmm_file_path_set` on a rain gage would otherwise
 *          have no effect until the next open and callers would silently keep
 *          reading the previous file's data.
 *
 *          Rebuilds `ctx.gages.rain_series` and the rainfall-file summary
 *          statistics, independent of the [OPTIONS] simulation dates.
 */
void load_external_rain_files(SimulationContext& ctx);

/**
 * @brief Convert the input fields the reader scaled to internal units back to
 *        display units (matching @c ctx.options.flow_units).
 *
 * @details Exact inverse of the file-local @c convert_inputs_to_internal that
 *          @ref resolve_cross_references applies at parse time: it multiplies
 *          the same node/link/subcatchment length-, area-, flow-, and
 *          rainfall-dimensioned fields by the forward UCF instead of its
 *          reciprocal. The .inp writer needs display units, but the engine
 *          stores everything internally in feet/cfs, so a save must undo the
 *          parse-time conversion or each save→reopen cycle compounds the
 *          factor (the m→ft "exploding model" bug). US-unit models are a
 *          no-op (factor 1.0).
 *
 *          MUST stay field-for-field in sync with @c convert_inputs_to_internal
 *          in PostParseResolver.cpp — editing one without the other reintroduces
 *          the asymmetry.
 *
 * @param ctx  Simulation context (mutated in place).
 */
void convert_internal_to_display(SimulationContext& ctx);

/**
 * @brief True when the context holds parse-time normalisations that the .inp
 *        writer must undo: LINK_OFFSETS=ELEVATION (offsets stored as depths),
 *        any conduit reversed for adverse slope (direction == -1), or a node
 *        full depth raised to a link's crown (NodeData::full_depth_authored).
 */
bool needs_authored_conversion(const SimulationContext& ctx);

/**
 * @brief Undo the parse-time adverse-slope reversal on every conduit with
 *        direction == -1 (node1/node2, offset1/offset2, q0 sign, inlet/outlet
 *        losses, slope sign) and reset direction to +1.
 * @returns Number of conduits restored.
 */
int restore_authored_orientation(SimulationContext& ctx);

/**
 * @brief Reverse every conduit the open would reverse for an adverse slope: under DYNWAVE or FV,
 *        each non-DUMMY conduit whose stored slope is negative (#358).
 *
 * @details The open reverses such a conduit (node1/node2, offset1/offset2, q0 sign, inlet/outlet
 *          losses, slope sign, direction). An edit in an opened model keeps the conduit's ends
 *          and changes the sign of its slope only, and restore_authored_orientation() undoes the
 *          open's reversal, so a model edited in place can hold negative slopes the open of the
 *          saved model would reverse. Called when a run initializes, so the run routes each
 *          conduit as the saved model would. Does nothing on a model as opened.
 * @returns Number of conduits reversed.
 */
int reverse_adverse_conduits(SimulationContext& ctx);

/**
 * @brief Restore authored link data for writing: un-reverse adverse-slope
 *        conduits (node1/node2, offset1/offset2, q0 sign, inlet/outlet losses)
 *        and, in ELEVATION offset mode, re-add each node's invert to the
 *        depth-normalised offsets and weir/outlet crests.
 *
 * @details Exact inverse of the reversal and ELEV_OFFSET passes inside
 *          @ref resolve_cross_references. Operate on a copy — the live engine
 *          state must keep its canonical (depth, positive-slope) form.
 *          Vertices are untouched (the reversal never reorders them).
 */
void convert_internal_to_authored(SimulationContext& ctx);

/**
 * @brief Slice IO-3: Resolve every external-file slot's `.original` token
 *        against an anchor directory and populate `.absolute`.
 *
 * @details Walks `ctx.files` (rainfall/runoff/rdii/inflows/outflows/hotstart),
 *          `ctx.gages.file_path[]`, `ctx.options.temp_file`, and every
 *          timeseries `Table::file_path`. For each non-empty slot,
 *          assigns `slot.absolute = io::resolveRelative(slot.original,
 *          anchor_dir)`. Empty slots get an empty `.absolute`.
 *
 *          Called as part of `resolve_cross_references` after all
 *          handlers have run. Exposed here so unit tests can exercise the
 *          resolution pass without building a complete simulation
 *          context.
 *
 *          The `original` token is left untouched — `InpWriter` continues
 *          to consume it verbatim until Slice IO-4 wires the
 *          rebase-on-write step.
 *
 * @param ctx          Simulation context whose external-file slots are
 *                     resolved in place.
 * @param anchor_dir   Directory the `.original` tokens were authored
 *                     against; typically `io::parentDir(ctx.inp_file_path)`.
 *                     Empty means "no anchor" — relative tokens are left
 *                     lexically normalised against an empty base.
 */
void resolve_external_file_slots(SimulationContext& ctx, const std::string& anchor_dir);

/**
 * @brief Recompute a single conduit's derived dynamic-wave flow properties.
 *
 * @details Recomputes the routing coefficients the dynamic-wave solver
 *          consumes — @c rough_factor, @c beta, @c q_full, @c q_max,
 *          @c volume (and the force-main roughness factor) — from the
 *          conduit's current @c roughness, @c slope, and full-section
 *          geometry. This is the per-conduit body shared by
 *          @ref resolve_cross_references (parse time) and the runtime
 *          geometry setters, so an edit to a conduit's roughness after
 *          @c open() propagates into the simulation instead of leaving
 *          stale parse-time coefficients in place.
 *
 *          Non-conduit links, and conduits with non-positive roughness or
 *          full area, are left untouched.
 *
 * @param ctx  Simulation context (mutated in place).
 * @param j    Link index.
 */
void recompute_conduit_flow_properties(SimulationContext& ctx, int j);

/**
 * @brief Compile the POLYGON section a link references and install it.
 *
 * @details Reads the link's XPOLYGON curve name (@c pump_curve_name), its
 *          Geom1 scale (display length units, 0 meaning 1) and Geom2 open
 *          flag, scales the curve's vertices to feet, compiles the boundary
 *          to a piecewise-Chebyshev section, appends it to
 *          @c ctx.cheb_sections / @c ctx.cheb_boundaries and copies its
 *          full-flow values onto the link. This is the per-link body shared
 *          by @ref resolve_cross_references (parse time) and
 *          swmm_link_set_xsect on an opened model, so a section assigned
 *          through the API routes exactly like one read from the deck.
 *
 * @param ctx    Simulation context (mutated in place).
 * @param j      Link index; must already carry XsectShape::POLYGON.
 * @param error  Receives the detail of the refusal, parenthesized; may be null.
 * @returns 0 installed; 1 the row's reference cannot be used (no curve, an
 *          unknown curve, one of another type, fewer than 3 vertices), with
 *          @p error the detail of an ERR_XSECT message naming the link; 2 the
 *          curve's boundary or its compile was refused, with @p error naming
 *          the link and the reason for an ERR_CURVE_SEQUENCE message naming
 *          the curve. The link keeps a_full 0 in both failure cases.
 */
int resolve_polygon_section(SimulationContext& ctx, int j, std::string* error);

/**
 * @brief Recompute a CIRCULAR or FORCE_MAIN conduit's, orifice's or weir's section on an opened
 *        model the way the deck open computes it.
 *
 * @details The link leaves the circle it was compiled to, if any; its section is computed from
 *          its raw Geom1-4 by the resolver's own body (xsect::setParams, and under
 *          XSECT_GEOMETRY EXACT a compiled circle whose full values replace the table's); the
 *          full values are written onto the link and a conduit's flow scalars recomputed. Used
 *          by swmm_link_set_xsect on an opened model, so a resized circle routes as if the deck
 *          had that size.
 *
 * @param ctx  Simulation context (mutated in place; the section pools may grow).
 * @param j    Link index.
 * @returns 0 recomputed; 1 the link is not such a link, or its Geom1-4 describe no section:
 *          its full values are left as they were and it holds no compiled circle.
 */
int resolve_circle_link(SimulationContext& ctx, int j);

/**
 * @brief Build a CUSTOM link's section on an opened model the way the deck open builds it.
 *
 * @details Tabulates the link's SHAPE curve (@c pump_curve_name) at its full depth
 *          (@c xsect_y_full, feet) with the resolver's own table builder, appends the table to
 *          @c ctx.transect_tables, writes the full values onto the link and recomputes a
 *          conduit's flow scalars. Used by swmm_link_set_xsect on an opened model, so a CUSTOM
 *          section assigned through the API routes exactly like one read from the deck.
 *
 * @param ctx  Simulation context (mutated in place; the table pool grows by one).
 * @param j    Link index; must already carry XsectShape::CUSTOM.
 * @returns 0 built; 1 the curve is unknown or has fewer than 2 points, or the depth is not
 *          positive: the link is left as it was.
 */
int resolve_custom_link(SimulationContext& ctx, int j);

/**
 * @brief Tabulate street @p s into @p td as the deck open does (lengths divided by UCF).
 *
 * @param ctx  Simulation context (borrowed).
 * @param s    Street index into @c ctx.streets.
 * @param td   Filled with the street's section; its name is left to the caller.
 */
void build_street_table(const SimulationContext& ctx, int s, transect::TransectData& td);

/**
 * @brief Set a CUSTOM, IRREGULAR or STREET link's full values from the section table it points
 *        at, as the deck open sets them, and recompute a conduit's flow scalars.
 *
 * @param ctx  Simulation context (mutated in place).
 * @param j    Link index; a link without a table in @c ctx.transect_tables is left alone.
 */
void refresh_tabulated_link(SimulationContext& ctx, int j);

/**
 * @brief Rebuild, on an opened model, the sections drawn from one SHAPE curve, street or
 *        transect after an edit to it (#319).
 *
 * @details Each table of @c ctx.transect_tables that a link of the matching shape draws from
 *          the source is rebuilt in place from the source's current data, and every such link
 *          gets its full values and flow scalars again (@ref refresh_tabulated_link). A table
 *          the new data cannot build (an unfinished edit: too few points or stations, no
 *          channel roughness, a curve that is no longer a SHAPE curve) is kept as it was. No
 *          table is appended. Only while the model is OPENED: initialize caches pointers into
 *          the tables, so from then on an edit is stored for the next open only.
 *
 * @param ctx     Simulation context (mutated in place).
 * @param source  Table index (shape curve), street index or transect index.
 * @returns The number of links whose section was rebuilt.
 */
int rebuild_shape_curve_sections(SimulationContext& ctx, int source);
/// @copydoc rebuild_shape_curve_sections
int rebuild_street_sections(SimulationContext& ctx, int source);
/// @copydoc rebuild_shape_curve_sections
int rebuild_transect_sections(SimulationContext& ctx, int source);

/**
 * @brief Switch an opened model between XSECT_GEOMETRY LEGACY and EXACT.
 *
 * @details Sets the option and recomputes every CIRCULAR and FORCE_MAIN conduit, orifice and
 *          weir as @ref resolve_circle_link does: going to EXACT compiles their circles (every
 *          distinct circle once, in parallel, as the open does), going to LEGACY releases them,
 *          so the model then runs exactly as a deck naming @p mode. Only before the model is
 *          initialized: the batch groups and the solver take the sections from then on. A
 *          circle that cannot be compiled keeps its tables with WARNING 111, as at open.
 *
 * @param ctx   Simulation context of an opened model (mutated in place).
 * @param mode  The new mode; the current one is a no-op.
 */
void apply_xsect_geometry(SimulationContext& ctx, XsectGeometryMode mode);

/**
 * @brief A slot of @c ctx.cheb_sections / @c ctx.cheb_boundaries that link
 *        @p j may fill with a compiled section.
 *
 * @details The link's own slot when it has one that no other link points at
 *          and @p reuse_own is set; otherwise the slot released most recently
 *          (@c ctx.cheb_free_slots), and only when none is free a new one
 *          appended to both pools. The caller writes the section and its
 *          boundary into the slot and points the link at it. Pass
 *          @p reuse_own false while the solver runs: its reconciliation reads
 *          the link's OLD section through the mesh's pointer into the pool,
 *          so that slot must stay intact until the refresh is done
 *          (release it afterwards with @ref release_cheb_slot).
 *
 * @param ctx        Simulation context (pools may grow).
 * @param j          Link index.
 * @param reuse_own  Whether the link's current slot may be overwritten.
 * @returns The slot index; valid in both pools.
 */
int take_cheb_slot(SimulationContext& ctx, int j, bool reuse_own);

/**
 * @brief Give a slot of @c ctx.cheb_sections back for reuse once no link
 *        points at it any more.
 *
 * @details A no-op for a negative or out-of-range slot and for one some link
 *          still evaluates through (the resolver shares one section between
 *          links with the same curve, scale and open flag). The slot's
 *          contents stay until @ref take_cheb_slot hands it out again, so
 *          stale mesh entries that still name it are never read.
 *
 * @param ctx   Simulation context.
 * @param slot  The slot a link just left.
 */
void release_cheb_slot(SimulationContext& ctx, int slot);

/**
 * @brief The transect an IRREGULAR conduit draws, found by the name it holds.
 *
 * @details The conduit names its transect in @c links.pump_curve_name;
 *          @c links.xsect_curve is the index of its section table, which is
 *          the transect's index for every table the open built, so it is
 *          tried first. A transect added, removed or renamed after open is
 *          found by name (#350). A conduit holding no name keeps its table
 *          index.
 *
 * @param ctx Simulation context.
 * @param j   Existing link index.
 * @return The index in @c ctx.transects, or -1 for a link that is not
 *         IRREGULAR or whose transect is not in the store.
 */
int conduit_transect(const SimulationContext& ctx, int j);

/**
 * @brief The Manning's n a conduit actually routes with, before any Courant
 *        lengthening adjustment — legacy conduit_validate's @c roughness.
 *
 * @details Starts from the [CONDUITS] value and applies, in legacy's order:
 *          an IRREGULAR conduit takes its transect's main-channel n
 *          (link.c:1024); a force main under dynamic-wave routing takes its
 *          equivalent Manning n (link.c:1093-1096); an IRREGULAR conduit is
 *          then scaled by the square root of its transect's meander length
 *          factor (link.c:1101-1105). The stored @c roughness is never
 *          overwritten — it is the authored value the writers persist.
 *
 * @return The effective n, or 0 for a non-conduit / missing conduit row.
 */
double conduit_manning_n(const SimulationContext& ctx, int j);

/**
 * @brief The length a conduit actually routes with — legacy
 *        @c conduit_getLength (link.c:1198-1216).
 *
 * @details For every section but IRREGULAR this is the authored [CONDUITS]
 *          length. For an IRREGULAR one the authored number is the MAIN
 *          CHANNEL's length (what a FEMA study reports) while the routing
 *          length is the whole flood plain's, @c length / @c
 *          Transect.lengthFactor. The slope, the Courant lengthening ratio,
 *          the conduit's stored volume, the dq6 friction divisor, the
 *          evaporation / seepage loss rate and the variable-step scale all
 *          use it; the .inp writer, the report's length column and
 *          modLength's parse-time default keep the authored value.
 *
 * @return The routing length (ft), or 0 for a non-conduit / missing row.
 */
double conduit_true_length(const SimulationContext& ctx, int j);

/**
 * @brief The slope legacy conduit_getSlope gives a conduit over its routing length.
 *
 * Reads the stored offsets (depths, any sediment bump included) and the end nodes' inverts. The
 * drop is at least MIN_DELTA_Z; a drop at least as long as the conduit gives drop / length;
 * MIN_SLOPE (percent) is the floor; an adverse conduit's slope is negative unless KINWAVE or
 * STEADY routing raised it to MIN_SLOPE. Converts, bumps and reverses nothing, so the open and an
 * edit in an opened model get the same slope from the same ends (#354).
 *
 * @param[in,out] ctx Model; WARNING 04, 08 and 05 go to ctx.warnings when @p warn is set.
 * @param[in] j Conduit index whose two end nodes exist.
 * @param[in] length Positive routing length (ft): conduit_true_length.
 * @param[in] warn Push the open's warnings; an edit passes false.
 * @return The slope (ft/ft), negative for an adverse conduit.
 */
double conduit_slope(SimulationContext& ctx, int j, double length, bool warn);

/**
 * @brief Give a conduit of an opened model the slope and flow scalars of its current ends and
 *        routing length, after an edit (#354).
 *
 * Does nothing unless the model is OPENED (a BUILDING model gets its slopes at finalize) or for a
 * link that is not a connected conduit with a positive length, as the open skips those. An
 * adverse result keeps the conduit's ends: only a model opened again reverses it.
 *
 * @param[in,out] ctx Model.
 * @param[in] j Link index; any value.
 */
void refresh_conduit_slope(SimulationContext& ctx, int j);

/**
 * @brief The links ending at @p node, in increasing index, from ctx.node_link_index.
 *
 * Rebuilds the index first when an edit has changed the links' ends or the node or link count
 * since it was built. The view lasts until the next call or edit.
 *
 * @param[in,out] ctx Model.
 * @param[in] node Node index; any value (none for one outside the table).
 */
std::span<const int> node_links(SimulationContext& ctx, int node);

/// refresh_conduit_slope for every link ending at @p node; nothing unless OPENED.
void refresh_node_conduit_slopes(SimulationContext& ctx, int node);

/// refresh_conduit_slope for every IRREGULAR conduit on transect @p transect; nothing unless OPENED.
void refresh_transect_conduit_slopes(SimulationContext& ctx, int transect);

} /* namespace openswmm::input */

#endif /* OPENSWMM_ENGINE_POST_PARSE_RESOLVER_HPP */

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
 * @file      ReactionArdBinding.cpp
 * @brief     Phase E4/R6 body — Eulerian ARD engine reaction stage.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ReactionArdBinding.hpp"
#include "ReactionLegacyBinding.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "../../../core/SimulationContext.hpp"
#include "../../../quality/QualityRouting.hpp"
#include "ReactionIntegrator.hpp"
#include "ReactionGeometry.hpp"

namespace openswmm::transport {

namespace {

/// One workspace + gather blocks per thread of execution; the stage runs on
/// the routing thread only, so a function-local static suffices (the R4
/// BindingScratch pattern). Re-inited when the species count changes.
struct ArdScratch {
    RxWorkspace ws;
    std::vector<double> coefficients;
    std::vector<double> msx;    ///< [n_msx] gathered MSX block
    std::vector<double> pollut; ///< [n_pollut] gathered pollutant block
    std::vector<double> before; ///< [n_msx] block before the step (attached path)
    std::vector<double> added;  ///< [n_msx] clamp additions (attached path)
    std::vector<double> scales; ///< [n_msx] WALL active/reference scales
    int sized_terms = -1;
    int sized_species = -1;
    int sized_pollut = -1;
    /**
     * @brief Resize shared ARD kinetics workspace for species/term/pollutant dimensions.
     * @param[in] rx Stable compiled reaction dimensions.
     * @param[in] np Nonnegative pollutant count, allocates at least one dummy pollutant entry.
     * @note Does not detect changed same-sized laws. Allocation can partially reset workspace;
     * process-static binding requires serialization across all ARD contexts.
     */
    void ensure(const ReactionData& rx, int np) {
        if (sized_species != rx.n_species() ||
            sized_terms != static_cast<int>(rx.term_name.size())) {
            sized_terms = static_cast<int>(rx.term_name.size());
            ws.init(rx);
            msx.assign(static_cast<std::size_t>(rx.n_species()), 0.0);
            added.assign(static_cast<std::size_t>(rx.n_species()), 0.0);
            sized_species = rx.n_species();
        }
        if (sized_pollut != np) {
            pollut.assign(static_cast<std::size_t>(np > 0 ? np : 1), 0.0);
            sized_pollut = np;
        }
    }
};

/**
 * @brief Borrow the thread-local ARD reaction workspace.
 * @return Static nonowned ArdScratch reference, thread lifetime. Mutable use is confined to the calling thread.
 */
ArdScratch& scratch() {
    static thread_local ArdScratch s;
    return s;
}

/**
 * @brief Emit at most one context-wide ARD native reaction failure warning.
 * @param[in,out] ctx Reaction failure latch set before warning append.
 * @param[in] what Nonnull null-terminated element category.
 * @param[in] index Zero-based internal element identity for diagnostic only.
 * @param[in] error Integrator error text copied synchronously.
 * @note Does not restore anything itself; caller isolates failed local solve before publishing.
 * May allocate/throw after latch set, no water/clock advance; exclusive context diagnostics.
 */
void containFailure(SimulationContext& ctx, const char* what, int index, const std::string& error) {
    if (ctx.reactions.warned_react_failure)
        return;
    ctx.reactions.warned_react_failure = true;
    ctx.warnings.push_back(std::string("Reaction step failed at ARD ") + what + " index " +
                           std::to_string(index) + " (element state left unchanged): " + error);
}

} // namespace

/**
 * @brief Test configured/compiled native reaction flags for ARD binding.
 * @param[in] ctx Stable reaction metadata.
 * @return configured and compiled, without species/quality/profile/shape validation or mutation.
 */
bool ardReactionsActive(const SimulationContext& ctx) {
    return ctx.reactions.configured && ctx.reactions.compiled;
}

/**
 * @brief Test whether any configured reaction species is marked WALL.
 * @param[in] ctx Stable species_is_wall vector.
 * @return True for any nonzero flag, independent of configured/compiled/active state. Pure/no
 * allocation.
 */
bool ardHasWallSpecies(const SimulationContext& ctx) {
    for (const auto w : ctx.reactions.species_is_wall)
        if (w != 0)
            return true;
    return false;
}

/**
 * @brief Decay pollutant rows and integrate native reaction rows in ARD cell/node stores.
 * @param[in,out] ctx Compiled reaction metadata/coefficients and node HRT/geometry, pollutant
 * decay and reacted ledger plus once-only native reaction diagnostics. No hydraulic or engine
 * clock advance.
 * @param[in] dt Positive finite accepted stage duration s; nonpositive returns (NaN not
 * explicitly rejected).
 * @param[in,out] cell_phi Species-major [row*n_cells+cell] concentrations, writable
 * n_cells*ns_total.
 * @param[in] cell_a Per-cell water area ft2.
 * @param[in] cell_dx Per-cell length ft, product with area yields represented native volume.
 * @param[in] n_cells Nonnegative cell count.
 * @param[in,out] node_mass Node-major [node*ns_total+row] concentration*ft3 inventories.
 * @param[in] node_vol Per-node retained native ft3, n_nodes entries.
 * @param[in] n_nodes Matching native node count, nonnegative.
 * @param[in] n_pollut Number of leading pollutant rows, matching ctx pollutant decay arrays.
 * @param[in] ns_total Total flattened row count; native n_species follow pollutant rows for this
 * binding.
 * @param[in] min_store_vol Native ft3 threshold below/equal which node native kinetics skip.
 * @param[in] temp_row Optional valid thermal row, negative uses default reaction degC.
 * @param[in] cell_conduit Optional n_cells conduit indices, must be valid with conduit_link.
 * @param[in] conduit_link Optional conduit->native-link IDs; both mapping pointers required for
 * geometry/overrides.
 * @param[in] cell_hydraulics Optional n_cells * kReactionHydraulicVars values, cell-major in
 * RxHydVar order D..FF, then RAIN (project units); null derives them from each cell's conduit.
 * @param[in] cell_av Optional n_cells contact areas per litre of water, AREA_UNITS/L, read only
 * under WALL_GEOMETRY YES; null takes AV from each cell's conduit.
 * @param[in,out] cell_attached Optional n_species * n_cells attached densities, species-major;
 * selects the network WALL rules (header). Requires the two conduit mappings and node_attached.
 * @param[in,out] node_attached Attached densities, node-major [node*n_species+species].
 * @note Exact pollutant decay occurs even when native reactions inactive, books signed
 * concentration-volume loss and floors negatives. Native solve uses private scratch; failure
 * preserves that cell/node's native tuple and warns, accepted RATE negatives floor0. Native
 * reacted/clamped mass is booked for the 1D network only, the caller that maps cells to
 * conduits. Requires valid compiled
 * spans/extents and stable row layout. Static
 * scratch makes cross-model calls nonconcurrent. Allocation and diagnostics may leave earlier
 * stages/elements changed; no global rollback.
 */
void reactArdStage(SimulationContext& ctx, double dt, double* cell_phi, const double* cell_a,
                   const double* cell_dx, int n_cells, double* node_mass, const double* node_vol,
                   int n_nodes, int n_pollut, int ns_total, double min_store_vol, int temp_row,
                   const int* cell_conduit, const int* conduit_link, const double* cell_hydraulics,
                   const double* cell_av, double* cell_attached, double* node_attached) {
    if (dt <= 0.0)
        return;

    const auto unc = static_cast<std::size_t>(n_cells);
    const auto uns = static_cast<std::size_t>(ns_total);

    // ---- 1. Pollutant kdecay: exact exponential (closed form of the
    //         first-order implicit RATE; plan E4 "kdecay-as-RATE"). Applied
    //         to cell CONCENTRATIONS and store MASSES — both scale by the
    //         same factor, so store concentration follows. E5b: the removed
    //         mass books into the qual_routing_reacted ledger row (cells:
    //         a·dx·Δconc; stores: Δmass), closing the continuity gap the
    //         report would otherwise show as unexplained loss. ------------
    for (int p = 0; p < n_pollut; ++p) {
        const double k = ctx.pollutants.k_decay[static_cast<std::size_t>(p)];
        if (k == 0.0)
            continue;
        const double f = std::exp(-k * dt);
        const double loss_frac = 1.0 - f;
        double removed = 0.0;
        const auto row = static_cast<std::size_t>(p) * unc;
        for (int c = 0; c < n_cells; ++c) {
            const auto uc = row + static_cast<std::size_t>(c);
            const auto ucc = static_cast<std::size_t>(c);
            if (cell_phi[uc] > 0.0)
                removed += cell_a[ucc] * cell_dx[ucc] * cell_phi[uc] * loss_frac;
            cell_phi[uc] *= f;
            if (cell_phi[uc] < 0.0)
                cell_phi[uc] = 0.0;
        }
        for (int nd = 0; nd < n_nodes; ++nd) {
            const auto ui = static_cast<std::size_t>(nd) * uns + static_cast<std::size_t>(p);
            if (node_mass[ui] > 0.0)
                removed += node_mass[ui] * loss_frac;
            node_mass[ui] *= f;
            if (node_mass[ui] < 0.0)
                node_mass[ui] = 0.0;
        }
        if (static_cast<std::size_t>(p) < ctx.mass_balance.qual_routing_reacted.size())
            ctx.mass_balance.qual_routing_reacted[static_cast<std::size_t>(p)] += removed;
    }

    // ---- 2. MSX species: per-cell pipe scope, per-store tank scope. -----
    if (!ardReactionsActive(ctx))
        return;
    auto& rx = ctx.reactions;
    const int nm = rx.n_species();
    // A1a: ns_total may exceed np + nm by the reserved __WATER_AGE__ row
    // (which reacts with nothing) — the MSX block still occupies rows
    // [np, np + nm). The old equality guard would have SILENTLY skipped
    // every reaction the moment the age row appeared (the lesson-14 shape:
    // a consistency check about one layout blocking another).
    if (nm == 0 || ns_total < n_pollut + nm)
        return;

    auto& sc = scratch();
    sc.ensure(rx, n_pollut);
    double hydvar[static_cast<int>(RxHydVar::COUNT_)] = {};
    const bool hydraulics = reactionUsesHydraulics(rx);

    // Attached (WALL) species of the 1D network follow the LEGACY binding's
    // rules (reactElements). `before` holds the block as gathered, for the
    // network's species ledger; the 2D mesh keeps its own.
    const auto is_wall = [&](int m) {
        return rx.species_is_wall[static_cast<std::size_t>(m)] != 0;
    };
    auto& led = rx.msx_ledger;
    const bool book = cell_conduit && conduit_link && led.armed &&
                      led.reacted.size() == static_cast<std::size_t>(nm);
    // `volume` (ft3) and `area` (reference wall, AREA_UNITS) are what the block stands for.
    const auto clamp_and_book = [&](bool tank, double volume, double area, const char* where) {
        for (int m = 0; book && m < nm; ++m) {
            const auto um = static_cast<std::size_t>(m);
            const double lost = sc.before[um] - sc.msx[um];
            if (!is_wall(m))
                led.reacted[um] += lost * volume;
            else
                led.wall_reacted[um] += lost * area;
        }
        if (clampRateSpecies(rx, tank, sc.msx.data(), sc.added.data()) > 0.0)
            noteNegativeClamp(ctx, where);
        for (int m = 0; book && m < nm; ++m) {
            const auto um = static_cast<std::size_t>(m);
            if (!is_wall(m))
                led.clamped[um] += sc.added[um] * volume;
            else
                led.wall_clamped[um] += sc.added[um] * area;
        }
    };
    int wall_conduit = -1;       // conduit the four values below belong to
    double wall_length = 0.0;    // ft, sum of its cells
    double wall_active = 0.0;    // AREA_UNITS, wetted wall of the whole conduit
    double wall_reference = 0.0; // AREA_UNITS, wall its densities refer to
    bool wall_wet = false;       // it holds more than one litre

    // Cells (pipe scope). HRT is a node concept — zero here, matching R4's
    // link treatment; the fuller hydraulic-variable population is E5 work.
    for (int c = 0; c < n_cells; ++c) {
        const auto ucell = static_cast<std::size_t>(c);
        for (int m = 0; m < nm; ++m)
            sc.msx[static_cast<std::size_t>(m)] =
                cell_phi[static_cast<std::size_t>(n_pollut + m) * unc + ucell];
        for (int p = 0; p < n_pollut; ++p)
            sc.pollut[static_cast<std::size_t>(p)] =
                cell_phi[static_cast<std::size_t>(p) * unc + ucell];
        hydvar[static_cast<int>(RxHydVar::HRT)] = 0.0;
        const int link = cell_conduit && conduit_link ? conduit_link[cell_conduit[c]] : -1;
        double attached_volume = 0.0; // ft3 the cell's BULK species react in; 0 when it is dry
        double attached_area = 0.0;   // AREA_UNITS, the cell's share of the reference wall
        if (cell_attached) {
            if (cell_conduit[c] != wall_conduit) { // a conduit's cells are contiguous
                wall_conduit = cell_conduit[c];
                wall_length = 0.0;
                for (int i = c; i < n_cells && cell_conduit[i] == wall_conduit; ++i)
                    wall_length += cell_dx[i];
                wall_wet = ctx.links.volume[link] > quality::ZERO_VOLUME;
                wall_reference = reactionWallArea(ctx, true, link, true);
                if (rx.wall_geometry) {
                    wall_active = reactionWallArea(ctx, true, link);
                    reactionWallScales(ctx, true, link, ctx.links.volume[link], sc.scales);
                }
            }
            const double share = cell_dx[ucell] / wall_length;
            attached_area = wall_reference * share;
            const double volume = cell_a[ucell] * cell_dx[ucell];
            if (wall_wet && volume > quality::ZERO_VOLUME * share)
                attached_volume = volume;
            else if (rx.wall_geometry)
                continue; // no water: the density is held
            hydvar[static_cast<int>(RxHydVar::AV)] =
                rx.wall_geometry ? wall_active * share / (volume * ucf::FT3_TO_L) : 0.0;
            for (int m = 0; m < nm; ++m) {
                const auto um = static_cast<std::size_t>(m);
                if (is_wall(m))
                    sc.msx[um] = cell_attached[um * unc + ucell];
                else if (attached_volume == 0.0)
                    sc.msx[um] = 0.0;
            }
            if (attached_volume == 0.0) // a dry conduit's concentrations, as LEGACY holds them
                std::fill(sc.pollut.begin(), sc.pollut.end(), 0.0);
            sc.before = sc.msx;
        } else {
            if (book)
                sc.before = sc.msx;
            hydvar[static_cast<int>(RxHydVar::AV)] =
                rx.wall_geometry && link >= 0
                    ? reactionAreaVolume(ctx, true, link, ctx.links.volume[link])
                    : 0;
        }
        if (cell_av && rx.wall_geometry) // the caller's own contact area (2D mesh bed)
            hydvar[static_cast<int>(RxHydVar::AV)] = cell_av[ucell];
        // D, Q, U, RE, US, FF, RH: the caller's own per-cell values (2D mesh), else
        // the cell's conduit (every cell of a conduit reads the same values).
        if (cell_hydraulics) {
            const double* cell = cell_hydraulics + ucell * kReactionHydraulicVars;
            for (int h = 0; h <= static_cast<int>(RxHydVar::FF); ++h)
                hydvar[h] = cell[h];
            hydvar[static_cast<int>(RxHydVar::RH)] = cell[kReactionHydraulicVars - 2];
            hydvar[static_cast<int>(RxHydVar::RAIN)] = cell[kReactionHydraulicVars - 1];
        } else if (hydraulics)
            reactionHydraulics(ctx, true, link, hydvar);
        // TEMP: the cell's own heat-transport temperature row when the mesh
        // carries one, else the [REACTION_OPTIONS] TEMPERATURE constant.
        hydvar[static_cast<int>(RxHydVar::TEMP)] =
            (temp_row >= 0) ? cell_phi[static_cast<std::size_t>(temp_row) * unc + ucell]
                            : rx.default_temp_c;

        const auto rep = ReactionIntegrator::step(
            rx, rx.pipe_form, rx.pipe_expr, dt, sc.msx.data(), hydvar, sc.ws,
            (n_pollut > 0) ? sc.pollut.data() : nullptr,
            cell_attached && rx.wall_geometry ? sc.scales.data() : nullptr,
            rx.coefficients(true, cell_conduit && conduit_link ? conduit_link[cell_conduit[c]] : -1,
                            sc.coefficients));
        if (rep.ok && cell_attached) {
            clamp_and_book(false, attached_volume, attached_area, "a transport cell");
            for (int m = 0; m < nm; ++m) {
                const auto um = static_cast<std::size_t>(m);
                if (is_wall(m))
                    cell_attached[um * unc + ucell] = sc.msx[um];
                else if (attached_volume > 0.0)
                    cell_phi[static_cast<std::size_t>(n_pollut + m) * unc + ucell] = sc.msx[um];
            }
        } else if (rep.ok) {
            clamp_and_book(false, cell_a[ucell] * cell_dx[ucell], 0.0, "a transport cell");
            for (int m = 0; m < nm; ++m)
                cell_phi[static_cast<std::size_t>(n_pollut + m) * unc + ucell] =
                    sc.msx[static_cast<std::size_t>(m)];
        } else {
            containFailure(ctx, "cell", c, rep.error);
        }
    }

    // Node stores (tank scope): integrate CONCENTRATIONS, write back MASS.
    for (int nd = 0; nd < n_nodes; ++nd) {
        const auto und = static_cast<std::size_t>(nd);
        const double vol = node_vol[und];
        if (vol <= min_store_vol)
            continue; // no meaningful concentration
        // A virtual junction's water is its cells'; a flow-through junction
        // is no reactor under LEGACY and holds its density.
        if (node_attached && (ctx.nodes.is_virtual[und] || !quality::nodeIsReactor(ctx, nd) ||
                              vol <= quality::ZERO_VOLUME))
            continue;
        if (node_attached && rx.wall_geometry)
            reactionWallScales(ctx, false, nd, vol, sc.scales);
        hydvar[static_cast<int>(RxHydVar::AV)] =
            rx.wall_geometry ? reactionAreaVolume(ctx, false, nd, vol) : 0.;
        if (hydraulics)
            reactionHydraulics(ctx, false, nd, hydvar);
        for (int m = 0; m < nm; ++m)
            sc.msx[static_cast<std::size_t>(m)] =
                node_attached && is_wall(m)
                    ? node_attached[und * static_cast<std::size_t>(nm) +
                                    static_cast<std::size_t>(m)]
                    : node_mass[und * uns + static_cast<std::size_t>(n_pollut + m)] / vol;
        if (node_attached || book)
            sc.before = sc.msx;
        for (int p = 0; p < n_pollut; ++p)
            sc.pollut[static_cast<std::size_t>(p)] =
                node_mass[und * uns + static_cast<std::size_t>(p)] / vol;
        hydvar[static_cast<int>(RxHydVar::HRT)] =
            (und < ctx.nodes.hrt.size()) ? ctx.nodes.hrt[und] : 0.0;
        // TEMP: node stores carry temperature-volume (degC·ft³) on the
        // temperature row, so concentration-form division recovers degC.
        hydvar[static_cast<int>(RxHydVar::TEMP)] =
            (temp_row >= 0) ? node_mass[und * uns + static_cast<std::size_t>(temp_row)] / vol
                            : rx.default_temp_c;

        const auto rep =
            ReactionIntegrator::step(rx, rx.tank_form, rx.tank_expr, dt, sc.msx.data(), hydvar,
                                     sc.ws, (n_pollut > 0) ? sc.pollut.data() : nullptr,
                                     node_attached && rx.wall_geometry ? sc.scales.data() : nullptr,
                                     rx.coefficients(false, nd, sc.coefficients));
        if (rep.ok && node_attached) {
            clamp_and_book(true, vol, reactionWallArea(ctx, false, nd, true), "a node store");
            for (int m = 0; m < nm; ++m) {
                const auto um = static_cast<std::size_t>(m);
                if (is_wall(m))
                    node_attached[und * static_cast<std::size_t>(nm) + um] = sc.msx[um];
                else
                    node_mass[und * uns + static_cast<std::size_t>(n_pollut + m)] =
                        sc.msx[um] * vol;
            }
        } else if (rep.ok) {
            // A virtual junction's water is its cells'; its store is no inventory.
            clamp_and_book(true, ctx.nodes.is_virtual[und] ? 0.0 : vol, 0.0, "a node store");
            for (int m = 0; m < nm; ++m)
                node_mass[und * uns + static_cast<std::size_t>(n_pollut + m)] =
                    sc.msx[static_cast<std::size_t>(m)] * vol;
        } else {
            containFailure(ctx, "node store", nd, rep.error);
        }
    }
}

} // namespace openswmm::transport

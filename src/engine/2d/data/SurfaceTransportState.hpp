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
 * @file      SurfaceTransportState.hpp
 * @brief     Overland transport S1 — per-cell species MASS on the 2D surface.
 *
 * @details Species are carried as **mass**, not concentration (D-2DT1). The
 *          2D solver's integrated state is `SurfaceStateData::volume`, with
 *          depth and head *reconstructed* from it each step; a concentration
 *          state would have to be reconstructed against a volume that itself
 *          moves, and the two would disagree at every wet/dry transition.
 *          Mass is what the flux form conserves, and it makes drying
 *          trivial: a cell that empties keeps what it held.
 *
 *          Layout is SPECIES-MAJOR, `[s * n_cells + c]`, matching
 *          `ArdEngine`'s `cell_phi` so the two engines' kernels read alike.
 *
 * @par What S1 carries, and what it does not
 *      S1 rows are the `[POLLUTANTS]` species only, `[0, np)`. Water age,
 *      temperature and MSX rows arrive with S4 and take the same row
 *      convention the 1D engines use (pollutants, MSX, age, temperature).
 *      `n_species` is therefore whatever the router sizes it to, and no code
 *      in the marcher knows what a row MEANS — it moves mass.
 *
 * @par Sources in S1
 *      Water arriving through rainfall, a boundary inflow, or the 1D→2D
 *      coupling arrives at **zero concentration** in S1. Water LEAVING
 *      through infiltration, a boundary outflow, or the 2D→1D drain leaves
 *      **at the cell's concentration** and its mass is booked to a ledger,
 *      so nothing is destroyed silently. Evaporation removes volume and no
 *      mass — the concentration rises — which is the up-concentration the
 *      1D path gets wrong (KD1's open residual) and the 2D path gets right
 *      from the start. Source concentrations (rain concentration, boundary
 *      species, the coupling tuple) are S2/S3; the ledger rows below are
 *      what those phases will consume.
 *
 * @see plans/transport/OVERLAND_TRANSPORT_HEAT_MSX_PLAN_2026-09-01.md
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_2D_SURFACE_TRANSPORT_STATE_HPP
#define OPENSWMM_ENGINE_2D_SURFACE_TRANSPORT_STATE_HPP

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>
#include <map>

namespace openswmm {
struct ReactionData;
}

namespace openswmm::twoD {

/**
 * @brief The Lie-split stage after a surface advance (aging, first-order decay, reactions), as a
 * request a solver may serve on its own state.
 *
 * @details The router fills the request before each advance. A solver that holds the rows on a
 * device may run the stage there at the end of the advance and set @c done; the router then
 * only books the results. A solver that leaves @c done false gets the host stage, so a solver
 * that knows nothing of this struct stays correct.
 */
struct SurfaceReactionStage {
    bool requested = false;    ///< router: run the stage after this advance if you can
    bool done = false;         ///< solver: the stage ran; the host must not repeat it
    double dt = 0.0;           ///< stage interval, seconds
    double volume_to_1d = 1.0; ///< m3 to the 1D volume unit the reacted ledger uses
    double dry_depth = 0.0;    ///< cells at or below this depth do not react, m
    /// [n_pollut] exp(-k dt) and whether the pollutant decays (k != 0).
    std::vector<double> decay_factor;
    std::vector<unsigned char> decays;
    /// Compiled reaction system whose species occupy the rows after the pollutants, or null.
    const ReactionData* reactions = nullptr;
    // ---- results, valid when done ------------------------------------------------------
    std::vector<double> removed; ///< [n_pollut] decayed mass in 1D units, summed in cell order
    long failed_cells = 0;       ///< wet cells whose reaction step failed (left unchanged)
    int first_failed_cell = -1;
    int first_failed_status = 0; ///< transport::rxk::Status of that cell
    long clamped_cells = 0;      ///< wet cells where a negative RATE species was floored
};

struct SurfaceTransportState {
    int n_species = 0; ///< rows carried; 0 ⇒ transport is off everywhere
    int n_cells = 0;

    // ---- S4 row layout — the 1D engines' convention, verbatim -------------
    // rows [0, n_pollut) pollutants; [n_pollut, n_pollut + n_msx) MSX species
    // in ReactionData order; then the reserved __WATER_AGE__ row; then the
    // reserved __TEMPERATURE__ row LAST (H1 fixed the reported column order
    // so adding heat to an age model never moves the age column). Set by the
    // router after resize(); -1 ⇒ the row is not carried.
    int n_pollut = 0;
    int n_msx = 0;
    int age_row = -1;
    int temp_row = -1;
    /// Row names in row order (pollutant ids, MSX ids, `__WATER_AGE__`,
    /// `__TEMPERATURE__`) — what the HDF5 species attribute and the
    /// [2D_INITIAL_QUALITY]/[2D_BOUNDARY_QUALITY] resolvers key on.
    std::vector<std::string> row_names;
    // ---- Attached (WALL) species: a bed inventory, never a row ------------
    // A WALL species of the reaction system sits on the cell's plan area. It is
    // not in cell_mass, so no flux, source or exchange in the marcher or the
    // coupling can move it; only the reaction stage changes it, and a dry cell
    // keeps it. All empty unless the mesh carries WALL species.
    /// [n_msx] reaction-species index of row n_pollut + m; empty means m itself.
    std::vector<int> msx_species;
    std::vector<int> attached_species;       ///< [a] reaction-species index
    std::vector<std::string> attached_names; ///< [a]
    /// [a * n_cells + c] species mass per [REACTION_OPTIONS] AREA_UNITS of the
    /// cell's plan area (the density a WALL species holds in the network).
    std::vector<double> attached_density;
    /// [a] net gain from the reaction stage and the particle rules, m³·conc, cumulative.
    std::vector<double> attached_gained;
    /// [s] net loss of each row to the reaction stage (kinetics and pollutant
    /// decay), m³·conc, cumulative. Booked only beside an attached inventory,
    /// whose gains are its counterpart.
    std::vector<double> reacted;
    /// m³·conc held per m² of cell at unit density: AREA_UNITS per m² over the
    /// 1000 litres of a cubic metre.
    double attached_factor = 0.0;
    // ---- Particle rules, [REACTION_PARTICLES]: all empty without the section ----
    /// [s] attached species a row's particles settle to, or -1 for a row that is no particle.
    std::vector<int> particle_bed;
    /// [s * n_cells + c] particles that infiltrating water left behind since the last advance,
    /// m³·conc. The marcher fills it; the router empties it onto the bed after the advance.
    std::vector<double> infiltration_left;
    /// [c] the cell held more than DRY_DEPTH when the particle rules last looked.
    std::vector<unsigned char> particle_wet;
    /// [s] mass of each row the particle rules moved to the bed, m³·conc, cumulative.
    std::vector<double> settled;
    /**
     * @brief Map a reaction-species row to its species.
     * @param[in] m Offset in [0, n_msx) from the first reaction-species row.
     * @return Index into the reaction system's species arrays. No bounds check beyond the map's
     * own extent; no allocation.
     */
    int reactionSpecies(int m) const noexcept {
        const auto um = static_cast<std::size_t>(m);
        return um < msx_species.size() ? msx_species[um] : m;
    }
    /**
     * @brief Resolve an exact attached species name.
     * @param[in] name Borrowed name view, used only during this call.
     * @return Index into attached_species, or -1 when absent. No allocation.
     */
    int attachedIndex(std::string_view name) const noexcept {
        for (std::size_t i = 0; i < attached_names.size(); ++i)
            if (attached_names[i] == name)
                return static_cast<int>(i);
        return -1;
    }
    /**
     * @brief Total attached inventory of one species, in the rows' mass units.
     * @param[in] a Valid attached species index, unchecked.
     * @param[in] cell_area Cell plan areas, m², n_cells entries.
     * @return Sum of density * area over the cells, m³·conc, comparable to a sum of cell_mass.
     */
    double attachedTotal(int a, const std::vector<double>& cell_area) const noexcept {
        double m = 0.0;
        for (int c = 0; c < n_cells; ++c)
            m += attached_density[idx(a, c)] * cell_area[static_cast<std::size_t>(c)];
        return m * attached_factor;
    }

    /**
     * @brief The temperature row is SIGNED (°C below zero is a state, not an error): every "mass
     * ≥ 0" guard in the marcher and the queue must skip it. Age and every concentration row are
     * non-negative.
     *
     * @note Test whether a transport row uses signed inventory.
     * @param[in] s Valid zero-based species row; caller excludes the -1 unset sentinel.
     * @return True exactly when s == temp_row; false otherwise. No bounds validation, allocation
     * or state mutation.
     */
    bool signedRow(int s) const noexcept { return s == temp_row; }
    /**
     * @brief Resolve an exact species name in the current transport layout.
     * @param[in] name Borrowed non-owning name view, used only during this call.
     * @return First exact case-sensitive row index, or -1 when absent. Read-only linear scan; no
     * allocation or retained string view.
     */
    int rowIndex(std::string_view name) const noexcept {
        for (std::size_t i = 0; i < row_names.size(); ++i)
            if (row_names[i] == name)
                return static_cast<int>(i);
        return -1;
    }

    /// [s * n_cells + c] species mass in the cell's water, in the species'
    /// own mass units (concentration units × m³, so a report divides by the
    /// SI cell volume and needs no further conversion).
    std::vector<double> cell_mass;

    // ---- Ledgers (per species), m³·conc, cumulative over the run. ----------
    // These are what S3's coupling tuple and the continuity table will read;
    // in S1 they are the record that mass left the surface and where.
    std::vector<double> lost_infiltration; ///< left through the bed
    std::vector<double> lost_boundary;     ///< left through an open edge
    std::vector<double> gained_external, lost_external;
    std::vector<double>
        gained_bed; ///< signed finite-bed -> surface exchange; empty in compatibility mode
    std::vector<double> lost_coupling; ///< left through the 1D↔2D exchange
    /// [k * n_species + s] species mass drained through coupling point k this
    /// advance (m³·conc, + = 2D→1D). Reset with `exch_` per advance; S3's
    /// tuple reads it into the node's `qual_mass_in`.
    std::vector<double> exch_mass;
    /// [k] spill VOLUME (m³, 1D→2D side only) through coupling point k this
    /// advance. Volume, not mass — it exists for the mass bookkeeping: the
    /// volume queue NETS a window's flip-flop while `exch_mass` holds the
    /// drain GROSS, and the router pairs `min(spill, drain)` of the spill
    /// against the queued mass at the node's concentration so a mixed-sign
    /// window hands the node mass and water in the same ratio. The
    /// net-negative remainder is the part the node's own volume drop removes
    /// at the mixed concentration (the plan's §2.1 argument, now scoped to
    /// exactly that remainder). Reset with `exch_mass`.
    std::vector<double> exch_spill;

    // ---- S2 source concentrations (species units) -------------------------
    /// [s] concentration carried by rainfall — `[POLLUTANTS]` rain
    /// concentration, set by the router. Empty ⇒ rain arrives clean (S1).
    std::vector<double> rain_conc;
    /// [bc_slot * n_species + s] concentration carried by INFLOW through a
    /// non-WALL boundary edge, from `[2D_BOUNDARY_QUALITY]`. Sized by the
    /// solver to its own `bc_cell_` list at initialize; empty ⇒ inflow
    /// arrives clean. Outflow always leaves at the cell's concentration.
    std::vector<double> bc_conc;
    std::map<int, std::vector<double>> runtime_bc_conc;
    /// Raw `[2D_BOUNDARY_QUALITY]` rows, resolved by the solver against its
    /// boundary-edge list: (flat mesh edge slot tri*3+e, species, conc).
    struct BoundaryQualityRow {
        int slot = -1;
        int species = -1;
        double conc = 0.0;
    };
    std::vector<BoundaryQualityRow> bc_quality_rows;

    // ---- S2 dispersion limiter telemetry ----------------------------------
    /// Times the explicit dispersive exchange on a face was capped to keep the
    /// pair from crossing (the max-principle limiter). Nonzero means the
    /// dispersion is under-resolved at the marcher's dt on that face — a
    /// modelling signal, not an error, and the reason it is counted rather
    /// than hidden.
    long dispersion_limiter_binds = 0;

    /// Source ledgers (per species, m³·conc, cumulative) so the continuity
    /// statement can close: what came in through rain and boundaries.
    std::vector<double> gained_rainfall;
    std::vector<double> gained_boundary;
    /// S3: what came in through the 1D→2D coupling (junction spill at the
    /// node's published concentration, outfall discharge at the outfall's).
    std::vector<double> gained_coupling;
    /// T7.1: mass the two-zone aquifer handed back up with its saturation
    /// excess. The twin of `lost_infiltration`, which is what went down.
    std::vector<double> gained_exfiltration;
    std::vector<double>
        generated_age; ///< RK2 age-volume production; empty in first-order compatibility mode
    /// S7: [s] species mass washed off the cells' land-use surfaces into the
    /// rows (cell buildup → water), m³·conc. Sized by the router when
    /// `[2D_COVERAGES]` resolves; empty otherwise.
    std::vector<double> gained_washoff;
    /// S7: [c] the cell's NET runoff volume (m³, signed) since the last
    /// runoff step: + what left across its faces, open boundary edges and
    /// drains to nodes, − what arrived across faces, from node spills,
    /// outfall discharge, prescribed inflow and inflow boundaries. Rainfall
    /// and groundwater return are generation, not inflow, so they are not
    /// subtracted: the positive part is the runoff the cell itself produced
    /// (rain excess plus storage release, the subcatchment step's `q·A`) —
    /// D-A22 as revised 2026-09-19. Accumulated by the marcher only while
    /// non-empty (sized by the router with the coverages); read, clamped at
    /// zero and zeroed by SurfaceQuality2D::step.
    std::vector<double> cell_runoff_vol;

    // ---- S3 outfall-discharge species source ------------------------------
    /// [s * n_cells + c] species mass-rate DENSITY (conc · m/s) riding the
    /// positive `coupling_flux` an outfall scatters onto its cells, so a cell
    /// gains `coupling_src · area · dt` beside the volume `coupling_flux ·
    /// area · dt`. Sized by the router when transport is active and outfall
    /// points exist; empty ⇒ outfall discharge arrives clean. The junction
    /// spill does NOT use this — it is booked live in the marcher from the
    /// node's concentration.
    std::vector<double> coupling_src;

    /// The reaction stage request and its results (see SurfaceReactionStage).
    SurfaceReactionStage stage;

    /**
     * @brief Test whether cell transport arrays have a nonempty layout.
     * @return True when both n_species and n_cells are positive; this does not verify vector
     * extents or process activation. Read-only and allocation-free.
     */
    bool active() const noexcept { return n_species > 0 && n_cells > 0; }

    /**
     * @brief Reset core transport inventory and ledgers to a new tuple/cell layout.
     * @param[in] n_spec Requested species count; nonpositive clamps to zero.
     * @param[in] n_tri Requested mixed-cell count; nonpositive clamps to zero.
     * @param[in] n_coupling_points Requested coupling-point count; nonpositive clamps to zero.
     * @post Sets a provisional pollutant-only layout with age/temp unset, zeroes core
     * cell/ledger/exchange arrays and clears source/boundary caches. The router refines row
     * names/layout after this call.
     * @note Existing gained_washoff and cell_runoff_vol vectors are not reset here; their
     * quality owner manages them. Allocations may throw after partial reset. Requires exclusive
     * access; indices/references may be invalidated.
     */
    void resize(int n_spec, int n_tri, int n_coupling_points) {
        n_species = (n_spec > 0) ? n_spec : 0;
        n_cells = (n_tri > 0) ? n_tri : 0;
        n_pollut = n_species;
        n_msx = 0;
        age_row = -1;
        temp_row = -1; // S4: router refines

        row_names.clear();
        msx_species.clear();
        attached_species.clear();
        attached_names.clear();
        attached_density.clear();
        attached_gained.clear();
        reacted.clear();
        attached_factor = 0.0;
        particle_bed.clear();
        infiltration_left.clear();
        particle_wet.clear();
        settled.clear();
        const auto ns = static_cast<std::size_t>(n_species);
        cell_mass.assign(ns * static_cast<std::size_t>(n_cells), 0.0);
        lost_infiltration.assign(ns, 0.0);
        lost_boundary.assign(ns, 0.0);
        gained_external.assign(ns, 0.0);
        lost_external.assign(ns, 0.0);
        gained_bed.clear();
        lost_coupling.assign(ns, 0.0);
        exch_mass.assign(
            ns * static_cast<std::size_t>(n_coupling_points > 0 ? n_coupling_points : 0), 0.0);
        exch_spill.assign(static_cast<std::size_t>(n_coupling_points > 0 ? n_coupling_points : 0),
                          0.0);
        rain_conc.clear(); // S2: router fills when pollutants carry one
        runtime_bc_conc.clear();
        bc_conc.clear(); // S2: solver sizes at initialize
        bc_quality_rows.clear();
        dispersion_limiter_binds = 0;
        gained_rainfall.assign(ns, 0.0);
        gained_boundary.assign(ns, 0.0);
        gained_coupling.assign(ns, 0.0);
        gained_exfiltration.assign(ns, 0.0); // T7.1
        generated_age.clear();
        coupling_src.clear(); // S3: router sizes when outfalls exist
    }

    /**
     * @brief Replace the complete surface transport state with empty defaults.
     * @post Clears all inventories, ledgers, source caches and row layout, including optional
     * quality stores. Previously borrowed references/indices are invalidated; requires exclusive
     * access.
     */
    void clear() { *this = SurfaceTransportState{}; }

    /**
     * @brief Map a species/cell pair into species-major storage.
     * @param[in] s Valid nonnegative species row in [0,n_species).
     * @param[in] c Valid nonnegative mixed-cell index in [0,n_cells).
     * @return size_t offset s*n_cells+c; no bounds or overflow checking. No allocation or
     * mutation.
     */
    std::size_t idx(int s, int c) const noexcept {
        return static_cast<std::size_t>(s) * static_cast<std::size_t>(n_cells) +
               static_cast<std::size_t>(c);
    }

    /**
     * @brief Reported concentration — derived, never stored. `dry_volume_m3` is the hydraulics'
     * own dry threshold expressed as a volume; below it the cell holds its mass and reports 0
     * rather than dividing by a vanishing volume (the 2D analogue of the 1D dryness guard).
     *
     * @param[in] s Valid zero-based species index, unchecked.
     * @param[in] c Valid zero-based cell index, unchecked.
     * @param[in] volume_m3 Current SI water volume, m3.
     * @param[in] dry_volume_m3 Nonnegative dry threshold, m3.
     * @return Native concentration, age seconds or temperature degrees Celsius; zero when
     * volume_m3 is not strictly greater than dry_volume_m3, including NaN volume.
     * @note Does not consume/clip stored mass or validate nonfinite inventory. Requires
     * coherently sized, stable mass storage; no allocation.
     */
    double concentration(int s, int c, double volume_m3, double dry_volume_m3) const noexcept {
        if (!(volume_m3 > dry_volume_m3))
            return 0.0;
        return cell_mass[idx(s, c)] / volume_m3;
    }

    /**
     * @brief Total mass of one species over the surface + every ledger — the quantity the S1
     * conservation gate asserts is invariant.
     *
     * @param[in] s Valid zero-based species row with all mandatory ledger arrays sized,
     * unchecked.
     * @return Sum of stored inventory plus infiltration/boundary/coupling/external losses (and
     * the net kinetic loss, where attached species make the router book it, and the particles
     * settled to the bed) minus
     * external/rain/boundary/coupling/washoff/exfiltration/age-production gains, in native
     * concentration*m3.
     * @note Optional missing gain arrays contribute zero. gained_bed is not included by this
     * helper, so callers using finite-bed exchange must account for that separate ledger in
     * their conservation statement. No allocation or state mutation; read only accepted stable
     * state.
     */
    double totalIncludingLedgers(int s) const noexcept {
        double m = 0.0;
        const auto base = static_cast<std::size_t>(s) * static_cast<std::size_t>(n_cells);
        for (int c = 0; c < n_cells; ++c)
            m += cell_mass[base + static_cast<std::size_t>(c)];
        const auto us = static_cast<std::size_t>(s);
        // Sources are SUBTRACTED so the quantity is "what was there at t=0":
        // surface + everything that left − everything that arrived.
        return m + lost_infiltration[us] + lost_boundary[us] + lost_coupling[us] +
               lost_external[us] + (us < reacted.size() ? reacted[us] : 0.0) +
               (us < settled.size() ? settled[us] : 0.0) - gained_external[us] -
               (us < gained_rainfall.size() ? gained_rainfall[us] : 0.0) -
               (us < gained_boundary.size() ? gained_boundary[us] : 0.0) -
               (us < gained_coupling.size() ? gained_coupling[us] : 0.0) -
               (us < gained_washoff.size() ? gained_washoff[us] : 0.0) -
               (us < gained_exfiltration.size() ? gained_exfiltration[us] : 0.0) -
               (us < generated_age.size() ? generated_age[us] : 0.0);
    }
};

} // namespace openswmm::twoD

#endif // OPENSWMM_ENGINE_2D_SURFACE_TRANSPORT_STATE_HPP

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
 * @file      SigmaColumn.hpp
 * @brief     G-steps 4 and 5 — closure B: the σ-coordinate unsaturated column with a
 *        moving lower boundary (the water table).
 *
 * @section sigma_layout Coordinate and state
 *
 * The column occupies `z ∈ [0, L]` measured DOWNWARD from the ground
 * surface, `L = z_s − h_g`. Map to `σ = z/L ∈ [0,1]` with a **fixed** layer
 * count `m`; layer `j` owns `σ ∈ [j/m, (j+1)/m]`, `Δσ = 1/m`. Layers
 * stretch and compress as the table moves — no regridding, no variable layer
 * counts, fixed SoA stride.
 *
 * The conserved quantity is **water depth per layer**, `w_j = θ_j·L·Δσ`
 * (metres of water). Evolving `w` and deriving `θ = w/(L·Δσ)` from the NEW
 * `L` is what makes the compression exact: a column whose faces move but
 * whose fluxes vanish keeps every `w_j` unchanged, so total water is
 * invariant to machine precision. That is plan gate 5, and it holds by
 * construction here rather than by cancellation.
 *
 * @section sigma_fluxes Fluxes
 *
 * ```
 * w_j ← w_j + Δt·( F_{j−1/2} − F_{j+1/2} )          [downward-positive]
 *
 * F_{j+1/2} = K(θ_up)                                  CAPILLARY_DIFF NO: gravity, upwind
 *           | K̄_{j+1/2}·(1 + (ψ_{j+1} − ψ_j)/Δz)       CAPILLARY_DIFF YES: Darcy on suction
 *           − θ_donor·σ_{j+1/2}·L̇                      grid motion (ALE)
 * ```
 *
 * - **Kinematic column (`CAPILLARY_DIFF NO`)**: explicit; gravity is
 *   downward, so the advective donor is always the layer above.
 * - **Capillary column (`CAPILLARY_DIFF YES`, the default; S2 2026-11-19)**:
 *   the Darcy fluxes advance by backward Euler in mixed form (Celia,
 *   Bouloutas & Zarba 1990), K̄ the arithmetic mean of the two layers (graded
 *   layers: the integral mean over suction, plus a share of the upper layer's K
 *   on the gravity term where it is the wetter). Every
 *   face, the table face included, vanishes on a hydrostatic profile, so a
 *   column at rest stays there; there is no stability bound.
 * - The grid term is upwinded on its own sign and explicit in both: with
 *   `L̇ > 0` (table falling, column growing) the faces sweep downward and the
 *   donor is the layer below; with `L̇ < 0` it is the layer above. Graded layers take the
 *   content interpolated to the face instead, which is second order.
 *
 * @section sigma_bc Boundaries and the handover
 *
 * - **Top (σ=0):** `F_top = q⁺ − q_ET`, with the top layer's acceptance
 *   capping `q⁺` — the excess is *rejected* and returned to the caller for
 *   the surface state (Hortonian / saturation rejection). The kinematic
 *   column accepts what the top layer has room for; the capillary column
 *   accepts the offered rate until the ground saturates, then the Darcy rate
 *   from ψ = 0 at the ground (a Signorini condition).
 * - **Bottom (σ=1):** `F_bot = q₀ − θ_bot·L̇`. The first term is the
 *   physical flux across the table (kinematic: the caller's free drainage
 *   `q0_phys`; capillary: Darcy to ψ = 0 at the table, solved with the
 *   column and reported as `table_flux`); the second is the **handover** —
 *   the water swept across the moving boundary. Both together are what the
 *   saturated zone gains. `SubsurfaceSolver` settles the table using the
 *   actual bounded `F_bot`, compression surplus and residual support from
 *   the same sweep. Its physical recharge diagnostic remains `q₀_phys`;
 *   boundary handover is internal and is excluded from external continuity.
 *
 * @note **Specific yield.** `θ_s − θ_bot` gives the table predictor. The
 *       final SIGMA bracket pairs saturated storage `θ_s·h_g` with the
 *       actual column transfer rather than correcting the table after a
 *       column has collapsed to a zero-yield saturated profile.
 *
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_2D_SIGMA_COLUMN_HPP
#define OPENSWMM_ENGINE_2D_SIGMA_COLUMN_HPP

#include "SoilCharacteristic.hpp"
#include <vector>

namespace openswmm::twoD::sigma {

/// Accepted water depths, positive downward at each of m+1 faces. The
/// nonlinear table solver requests these only for its final accepted sweep.
/// Separate phase records retain redistribution through compression/support;
/// transport never reconstructs gravity or replays rejected table trials.
/// Layer geometry as fractions of the column, layer 0 at the ground. Each of the first layers is
/// `growth` times as thick as the one above it, for eight steps; the rest are as thick as the last
/// of those, but thin again toward the table. 1 gives equal layers (`SIGMA_LAYERS EQUAL`).
struct Grid {
    bool equal = true;
    std::vector<double> d, c, e; ///< thickness, centre, upper edge (m+1)
};
/// The geometry of an m-layer column. The reference is to a per-thread value that the next call
/// with other arguments overwrites. No validation: m > 0, growth >= 1, edges rising to 1.
const Grid& grid(int m, const Layers& layers);
/// Top layer's share of the column.
inline double topLayer(int m, const Layers& layers) {
    return layers.edge ? layers.edge[0] : grid(m, layers).d[0];
}
/// The growth ratio that makes the top layer `top_fraction` of an m-layer column, or 1 (equal
/// layers) when equal layers are already that thin (`top_fraction * m >= 1`) or the fraction is
/// not positive.
double layerGrowth(int m, double top_fraction) noexcept;

struct ColumnTransfers {
    double old_length = 0, new_length = 0, infiltration = 0, evaporation = 0;
    std::vector<double> old_water, new_water, faces, compression, support, grid, contacts;
};

/// What one column sweep needs and what it reports back.
struct ColumnStep {
    // ---- in ----
    double L_old = 1.0;             ///< column thickness before the table moved (m)
    double L_new = 1.0;             ///< …and after (m). Default `L̇ = (L_new − L_old)/dt`.
    double dt = 1.0;                ///< the cell's tier step (s)
    bool forward_euler = false;     ///< hold the old-state ALE velocity in an RK stage
    double grid_rate = 0.0;         ///< supplied Ldot for forward_euler; geometry still uses L_new
    double q_in = 0.0;              ///< infiltration offered at the top (m/s, ≥ 0)
    double wilting_suction = 150.0; ///< SI suction magnitude; one top-boundary stress evaluation
    double et_stress = 0.0;
    double q_et = 0.0; ///< ET demand at the top (m/s, ≥ 0)
    double handover_theta =
        -1.0;             ///< <0: actual bottom layer; otherwise paired table storage coefficient
    double q0_phys = 0.0; ///< kinematic column: physical flux across the table (m/s)
    /// Capillary column: lower bound on the solved table flux (m/s): what the table can supply
    /// upward (0 for an empty table), under every GW_ET mode.
    double q0_min = -1.0e300;
    Layers layers; ///< how the column is divided; equal layers by default
    /// Capillary column, >= 0: water depth on the ground (m). The solve then finds the intake:
    /// all of `q_in`, or what the ground takes at the pond's end-of-step pressure if that is
    /// less; the rest is `rejected`. < 0 keeps the fixed-flux top boundary.
    double pond = -1.0;
    /// With `pond`: >= 0 holds the intake (m/s) at this value and the ground is not solved. A
    /// caller that solves the same step again for another table height passes back the first
    /// solve's `f_top`, so its trials differ only through the table.
    double fixed_intake = -1.0;
    /// With `pond`, in and out: the step halving the solve starts at, and whether every piece
    /// uses the lagged-conductivity solve. Passed back like `fixed_intake`, so later trials
    /// follow the first one's path.
    int start_level = 0;
    bool force_lag = false;
    double ground_rate =
        -1.0;               ///< out, with `pond`: intake (m/s) when the soil limited it, else < 0
    bool capillary = false; ///< CAPILLARY_DIFF: the implicit capillary (Darcy) column
    /// false leaves `dt_limit` at its default: the bound costs 2m retention inverses, a third
    /// of a firing on Bellinge, and the cell kernel does not read it.
    bool courant_bound = true;

    const std::vector<double>* layer_inflow =
        nullptr;                          ///< accepted internal contact water depths (m)
    ColumnTransfers* transfers = nullptr; ///< optional accepted-sweep receipt

    /// Moving layers: the water the saturated zone gains falls by `table_pull` (1/s) times the
    /// height of the table (m of saturated soil, at the end of each piece) over `table_ref`.
    double table_pull = 0.0, table_ref = 0.0;
    /// Moving layers: a table that rises has to fill the soil it rises into (GW_SOLVER IMPLICIT).
    /// Without it a small rise can be taken for a third of a metre; the clock is as released.
    bool rise_fills = false;
    double external = 0.0; ///< out, moving layers: water (m) gained that way over the step
    // ---- out ----
    double f_top = 0.0;     ///< accepted top flux (m/s) — `q_in` after rejection
    double rejected = 0.0;  ///< `q_in − f_top` (m/s, ≥ 0) back to the surface
    double f_bot = 0.0;     ///< total bottom flux incl. handover (m/s)
    double et_taken = 0.0;  ///< ET actually removed (m/s, ≤ `q_et`)
    double theta_bot = 0.0; ///< bottom-layer θ after the sweep (specific yield)
    /// The kinematic Courant bound (s): the explicit column's stability bound, the capillary
    /// column's accuracy bound.
    double dt_limit = 1.0e30;
    double table_flux = 0.0;   ///< physical flux across the table the step used (m/s, + down)
    int implicit_solves = 0;   ///< capillary column: backward-Euler solves (1 unless sub-stepped)
    int newton_iterations = 0; ///< capillary column: Newton iterations over those solves
    /// Water (m/s) the compressed column could not hold, delivered DOWN to
    /// the saturated zone in this same firing. A rising table saturates the
    /// column from below; clamping this away is the ALE failure plan gate 5
    /// exists to catch, so it is routed and the solver must apply it.
    double overflow_to_sat = 0.0;
    /// …and the mirror: water (m/s) drawn UP from the table to hold layers
    /// at residual when the column stretches faster than the fluxes fill it.
    double deficit_from_sat = 0.0;
};

/**
 * @brief Advance one σ column by `st.dt`.
 *
 * @param[in] p      the cell's soil law and parameters
 * @param[in,out] theta  `m` layer water contents, layer 0 at the surface. Read and written in
 * place; stride is the caller's (the SoA is layer-major, so the caller passes a
 * gathered/scattered buffer or a strided view — see `stride`).
 * @param[in] m      layer count
 * @param[in] stride distance between consecutive layers in @p theta (1 for a packed buffer,
 * `n_cells` for the layer-major SoA)
 * @param[in,out] st     step inputs and outputs
 *
 * Kinematic column: positivity is enforced per face by an availability share, the same idiom as
 * the surface solver's volume share: a face may not take more water than its donor layer holds
 * above `θ_r`, and the shares are scaled together when a layer's outgoing faces over-subscribe
 * it. First-order upwind in v1 (D-N4); MUSCL is a recorded follow-up. Capillary column: the
 * implicit solve keeps every layer within [θ_r, θ_s] by construction (Newton with a line search,
 * halving the step inside the call if it does not converge); the new water is taken from the
 * final fluxes, so water is conserved to roundoff either way.
 *
 * @pre For an advancing step, theta points to at least 1+(m-1)*stride doubles, stride > 0, and p
 * contains validated SI soil parameters. Optional layer_inflow has at least m water-depth
 * entries and does not alias outputs.
 * @post Updates strided volumetric theta and st's accepted/rejected fluxes in m/s, stability
 * bound in s, and optional transfer water depths in m. Actual table/surface storage updates
 * remain the caller's responsibility.
 * @note m <= 0 or nonpositive/NaN dt returns immediately without resetting outputs. Uses
 * per-thread reusable vectors; distinct input/output buffers permit separate-thread calls.
 * Vector/receipt allocation occurs inside noexcept, so allocation failure terminates rather than
 * returning a status. No caller pointers are retained.
 */
void advanceColumn(const soil::Params& p, double* theta, int m, int stride,
                   ColumnStep& st) noexcept;

/// Soil evaluations shared by trials of the same old column. Reprepare after any change to
/// soil, old theta, layer count, L_old, capillary, forward_euler, or Euler grid velocity.
/// No serialized state.
struct ColumnPreparation {
    std::vector<double> psi, conductivity, celerity;
    bool fixed_velocity = false;
    double dt_limit = 1.0e30;
};

/// Prepare reusable trial invariants. Same input preconditions as advanceColumn; m > 0.
void prepareColumn(const soil::Params& p, const double* theta, int m, int stride,
                   const ColumnStep& st, ColumnPreparation& prepared) noexcept;

/// Advance using invariants prepared from exactly this old column and step inputs. L_new,
/// boundary rates, layer inflows and capture receipts may differ between trials.
void advanceColumn(const soil::Params& p, double* theta, int m, int stride, ColumnStep& st,
                   const ColumnPreparation& prepared) noexcept;

/**
 * @brief The kinematic Courant bound of a column, without advancing it (§2.3): `Δt_u ≤
 * C_col·min_j[ L·Δσ / ( c(θ_j) + |σ_j·L̇| ) ]` with celerity `c(θ) = dK/dθ`. The stability
 * bound of the kinematic column and the accuracy bound of the capillary one, which, being
 * implicit, has no stability bound.
 *
 * @param[in] p Borrowed validated SI soil-law parameters.
 * @param[in] theta Required strided layer water-content array, dimensionless; at least
 * 1+(m-1)*stride readable doubles.
 * @param[in] m Strictly positive layer count.
 * @param[in] stride Strictly positive distance in doubles between layers; 1 packed or n_cells
 * for a layer-major SoA.
 * @param[in] L Finite column thickness in m.
 * @param[in] Ldot Finite column-thickness rate in m/s, positive for a falling table.
 * @param[in] c_col Finite Courant factor, numerically floored at 1e-6.
 * @param[in] layers How the column is divided; equal layers by default.
 * @return Interval in s, with L floored at 1e-3 m; a near-zero total celerity
 * leaves the large 1e30 s sentinel scaled by c_col.
 * @note No bounds/physical validation, allocation, state advancement or stored references.
 */
double columnDtLimit(const soil::Params& p, const double* theta, int m, int stride, double L,
                     double Ldot, double c_col, const Layers& layers = {}) noexcept;

/**
 * @brief Physical flux across the water table, `q₀_phys` (m/s, positive down).
 *
 * The capillary column's table face at the column's current state: Darcy from the bottom layer
 * center, half a layer above the table, to `ψ = 0`,
 * `q = ½(K(ψ_bot) + K_s)·(1 − ψ_bot/(Δz/2))` (the integral mean of K with graded layers), zero on
 * a hydrostatic profile. The column solves this face implicitly; this explicit value is the
 * estimate the caller's availability caps and clock use before the solve. The kinematic column
 * (gravity only) carries information downward only, and its consistent outflow is free drainage
 * `K(ψ_bot)`; a `ψ = 0` condition there piles water onto the bottom layer until the specific
 * yield vanishes and the table oscillates.
 *
 * @param[in] p Borrowed validated SI soil-law parameters.
 * @param[in] theta Required strided layer water contents, layer 0 at the ground; at least
 * 1+(m-1)*stride readable doubles.
 * @param[in] m Strictly positive layer count.
 * @param[in] stride Strictly positive distance in doubles between layers.
 * @param[in] L Column thickness, m.
 * @param[in] capillary Whether the column carries capillary diffusion (`CAPILLARY_DIFF`).
 * @param[in] layers How the column is divided; equal layers by default.
 * @return Flux in m/s, before the caller's availability caps. No allocation or stored state.
 */
double tableFlux(const soil::Params& p, const double* theta, int m, int stride, double L,
                 bool capillary, const Layers& layers = {}) noexcept;

/**
 * @brief Seed a column to hydrostatic equilibrium above a table at depth `L`.
 *
 * @param[in] p Borrowed validated SI soil-law parameters.
 * @param[out] theta Required strided layer water-content array, dimensionless; at least
 * 1+(m-1)*stride writable doubles.
 * @param[in] m Strictly positive layer count.
 * @param[in] stride Strictly positive distance in doubles between layers; 1 packed or n_cells
 * for a layer-major SoA.
 * @param[in] L Finite column thickness in m.
 * @param[in] layers How the column is divided; equal layers by default.
 * @post Sets each layer's center water content using its height above the table; negative L
 * clamps to zero. Caller owns the array; no allocation or validation, and no other state is
 * updated.
 */
void seedHydrostatic(const soil::Params& p, double* theta, int m, int stride, double L,
                     const Layers& layers = {}) noexcept;

/**
 * @brief Total water in the column (m of water) — `Σ θ_j·L·Δσ`.
 *
 * @param[in] theta Required borrowed dimensionless layer water contents, at least 1+(m-1)*stride
 * doubles.
 * @param[in] m Strictly positive layer count.
 * @param[in] stride Strictly positive distance in doubles between layers.
 * @param[in] L Finite column thickness, m; negative thickness clamps to zero.
 * @param[in] layers How the column is divided; equal layers by default.
 * @return Summed water storage in metres of water. Read-only, no allocation/validation; contents
 * are not clamped to residual/saturation here.
 */
double columnStorage(const double* theta, int m, int stride, double L,
                     const Layers& layers = {}) noexcept;

} // namespace openswmm::twoD::sigma

#endif // OPENSWMM_ENGINE_2D_SIGMA_COLUMN_HPP

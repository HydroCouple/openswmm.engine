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
 * @file      SoilCharacteristic.hpp
 * @brief     G-steps 2 and 13 — the four production soil-characteristic laws and
 *        the closure-A quasi-steady recharge `q₀(hᵤ, h_g)`.
 *
 * @section soilchar_forms The laws
 *
 * Each law supplies effective saturation `Se(ψ)`, water content `θ(ψ)` and
 * relative conductivity `Kr(ψ)`, with suction head `ψ ≥ 0` measured upward
 * from the water table (so `ψ = 0` at the table and `ψ = L` at the surface):
 *
 * | Law | `Kr(ψ)` |
 * |---|---|
 * | Gardner (1958)       | `e^(−αψ)` |
 * | Russo (1988)         | `e^(−αψ)` (Gardner's; his retention curve differs) |
 * | Brooks–Corey (1964)  | `1` for `ψ ≤ ψ_b`, else `(ψ_b/ψ)^(2+3λ)` |
 * | van Genuchten (1980) | `Se^L·[1 − (1 − Se^(1/m))^m]²`, `Se = [1+(αψ)^n]^(−m)` |
 *
 * @section soilchar_q0 How q₀ is computed — read this before trusting a number
 *
 * The closed-form recharge is a relaxation of the column's stored water toward its
 * hydrostatic equilibrium,
 *
 * ```
 * q₀ = C(L) · [ hᵤ − hᵤ*(L) ] ,   L = z_s − h_g ,   hᵤ*(L) = θ_r L + (θ_s − θ_r)·∫₀ᴸ Se(ψ) dψ
 * ```
 *
 * (`hᵤ` and `hᵤ*` in metres of water; `hᵤ > hᵤ*` ⇒ `q₀ > 0`, gravity drainage to the table;
 * `hᵤ < hᵤ*` ⇒ capillary rise). The **equilibrium** `hᵤ*` is each law's own: the saturation
 * integral is closed form for Gardner — `(1 − e^(−αL))/α`, exactly Qu & Duffy's (2007) eq. 39,
 * the enslaved form — and for Brooks–Corey, Gauss–Legendre for Russo and van Genuchten. Until
 * 2026-11-18 the code carried the opposite sign, which drove the column away from equilibrium;
 * see plans/workplans/CLOSED_FORM_RECHARGE_SIGN_PROGRAM_2026-11-18.md.
 *
 * The **rate** `C(L)` (1/s) is, since 2026-11-29, the zeroth-moment rate of Richards' equation
 * linearized about hydrostatic rest. With `z` up from the table and the rest suction `ψ₀ = z`,
 * a perturbation `δh` obeys `c₀(z) ∂δh/∂t = ∂/∂z (K₀(z) ∂δh/∂z)`, `K₀ = K(z)`,
 * `c₀ = −dθ/dψ` at `z`, with `δh = 0` at the table and no flux at the top (the gravity term's
 * perturbation vanishes at rest). The one first-order rate that reproduces the time integral of a
 * uniform excess exactly is
 *
 * ```
 * C(L) = L / ∫₀ᴸ (L − s) · [θ(s) − θ(L)] / K(s) ds
 * ```
 *
 * — Gardner in closed form, `C = Ks / ((θ_s − θ_r)·L·g(αL))`, `g(x) = 1/2 + e^(−x)/x − (1 −
 * e^(−x))/x²` (`3Ks/((θ_s−θ_r)αL²)`, the constant-diffusivity limit, for a thin column;
 * `2Ks/((θ_s−θ_r)L)` for a thick one); the other laws by the 4-point rule the equilibrium uses,
 * Brooks–Corey's saturated foot integrated exactly. See SoilCharacteristic.cpp
 * `relaxation()` for the cap, `100·Ks/((θ_s − θ_r)·L)`, that thin near-saturated columns (capillary
 * fringe, where the linearized capacity vanishes) reach, and for the shared quadrature and the
 * per-thread memo that keep the rate's cost at the old law's.
 *
 * Before 2026-11-29 the rate was, for Gardner, a misreading of Qu & Duffy's eq. 22 as
 * `Ks/((θ_s−θ_r)L(1 − e^(−αL)))` — their eq. 22 has the difference αL − (1 − e^(−αL)) where this
 * had a product — and `K(L/2)/u*(L)` on the saturation scale for the other laws — the engine's own
 * guess. (Qu & Duffy write eq. 20 with depth positive downward and eq. 22 with elevation positive
 * upward on the same page, so the exponent's sign follows the convention in use; the sign error
 * fixed on 2026-11-18 came from mixing the two.) Against
 * the engine's Richards column (the SIGMA closure, the reference) both relaxed far too slowly on
 * the closure ladder (plans/workplans/GW2D_CLOSED_FORM_RATE_TWO_WAY_2026-11-29.md §6): for a
 * column wetter than rest or wetted at the top the old rates reached 90 % of the table's change
 * 2–19x later than the column over the AUTO range (αL < 5), the new one 0.8–1.7x; for a column
 * drier than rest the new rate is within 1.8x for Brooks–Corey and van Genuchten and 2–14x slow
 * for Gardner and Russo, whose Richards columns refill as a wetting front from the table within
 * a minute (was 3–64x). The misread form is 3.2x below the linearized rate at αL = 4. Eq. 22's
 * equilibrium is kept exactly; its rate is not.
 *
 * @warning The rate is a derivation for small departures from rest with a uniform excess, not a
 *          published closed form, and the lumped column has no profile: a real column wetted
 *          from the top drains later than a uniformly wetted one, and a column drier than rest
 *          wets from below first. Where recession timing or a wetting front matters prefer
 *          closure B (the σ column, which integrates the real Richards flux and needs none of
 *          this). The closure ladder's numbers are in the plan memo above.
 *
 * @note A water table rising under a column at rest is the closed form's largest departure from
 *       the σ column, accepted as a limitation on 2026-11-30. Its peak rise is 9–28 % lower than
 *       the 32-layer column's (Gardner, Russo, van Genuchten; L = 2 m), and it reaches 90 % of its
 *       change up to 1.8x later. The σ column's capillary fringe yields little water per meter of
 *       rise (Gillham 1984), while the bulk store's yield is θ_s − θ_bot. ENSLAVED, this closure at
 *       an infinite rate, rises less still, so no rate law closes the gap. Use CLOSURE SIGMA where
 *       a rising table's peak or timing matters (Hydrology manual §9.3).
 *
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_2D_SOIL_CHARACTERISTIC_HPP
#define OPENSWMM_ENGINE_2D_SOIL_CHARACTERISTIC_HPP

#include "SubsurfaceData.hpp"

namespace openswmm::twoD::soil {

/// Existing recharge-rate regularization length; it is not extra column storage.
inline constexpr double kRechargeLengthFloor = 1.0e-3;

/// The parameters one cell's law needs, gathered so the kernels take one
/// argument and the SoA gather happens once per firing.
struct Params {
    SoilChar law = SoilChar::RUSSO;
    double Ks = 1.0e-5;
    double theta_s = 0.45;
    double theta_r = 0.10;
    double alpha = 2.0;
    double psi_b = 0.20;
    double lambda = 0.40;
    double vg_n = 1.6;
    double vg_L = 0.5;
};

/**
 * @brief Effective saturation at suction head @p psi (m, ≥ 0). `Se ∈ (0, 1]`.
 *
 * @param[in] p Borrowed validated SI soil law: Ks m/s, alpha 1/m, psi_b m, 0 <= theta_r <
 * theta_s <= 1, lambda > 0, vg_n > 1 and admissible dimensionless vg_L.
 * @note Pure scalar calculation with no allocation or retained references. Physical parameter
 * validity is established upstream; numerical floors do not replace model validation.
 * @param[in] psi Finite suction magnitude in m; nonpositive suction is treated as saturated by
 * retention/conductivity.
 * @return Dimensionless effective saturation in [1e-8,1] for validated finite inputs; saturated
 * for psi <= 1e-12 m.
 */
double effectiveSaturation(const Params& p, double psi) noexcept;

/**
 * @brief Water content θ(ψ) = θ_r + Se·(θ_s − θ_r).
 *
 * @param[in] p Borrowed validated SI soil law: Ks m/s, alpha 1/m, psi_b m, 0 <= theta_r <
 * theta_s <= 1, lambda > 0, vg_n > 1 and admissible dimensionless vg_L.
 * @note Pure scalar calculation with no allocation or retained references. Physical parameter
 * validity is established upstream; numerical floors do not replace model validation.
 * @param[in] psi Finite suction magnitude in m; nonpositive suction is treated as saturated by
 * retention/conductivity.
 * @return Dimensionless volumetric water content theta_r + Se*(theta_s-theta_r).
 */
double waterContent(const Params& p, double psi) noexcept;

/**
 * @brief Relative conductivity `Kr(ψ) ∈ [0, 1]`.
 *
 * @param[in] p Borrowed validated SI soil law: Ks m/s, alpha 1/m, psi_b m, 0 <= theta_r <
 * theta_s <= 1, lambda > 0, vg_n > 1 and admissible dimensionless vg_L.
 * @note Pure scalar calculation with no allocation or retained references. Physical parameter
 * validity is established upstream; numerical floors do not replace model validation.
 * @param[in] psi Finite suction magnitude in m; nonpositive suction is treated as saturated by
 * retention/conductivity.
 * @return Dimensionless relative conductivity in [0,1]; underflow may produce exactly zero.
 */
double relativeConductivity(const Params& p, double psi) noexcept;

/**
 * @brief Unsaturated conductivity `K(ψ) = Ks·Kr(ψ)` (m/s).
 *
 * @param[in] p Borrowed validated SI soil law: Ks m/s, alpha 1/m, psi_b m, 0 <= theta_r <
 * theta_s <= 1, lambda > 0, vg_n > 1 and admissible dimensionless vg_L.
 * @note Pure scalar calculation with no allocation or retained references. Physical parameter
 * validity is established upstream; numerical floors do not replace model validation.
 * @param[in] psi Finite suction magnitude in m; nonpositive suction is treated as saturated by
 * retention/conductivity.
 * @return Unsaturated hydraulic conductivity in m/s, Ks times the relative conductivity.
 */
double conductivity(const Params& p, double psi) noexcept;

/**
 * @brief Retention and relative conductivity at one suction, with their suction derivatives, from
 * one pass of the law's transcendental functions (Track 4B, 2026-11-26).
 *
 * `Se` and `Kr` are the values effectiveSaturation() and relativeConductivity() return — the same
 * expressions for Gardner, Russo and Brooks–Corey; van Genuchten's `Kr` through the identity
 * `Se^(1/m) = 1/(1 + (αψ)^n)`, which agrees to roundoff and saves two `pow` calls. `dSe` = dSe/dψ
 * and `dKr` = dKr/dψ (both ≤ 0, 1/m) are the analytic derivatives, zero where the value sits on a
 * clamp. Two conventions serve the σ column's Newton matrix: at Brooks–Corey's air-entry kink
 * (ψ exactly ψ_b, where a saturated layer starts) the slopes are the dry side's one-sided
 * derivatives, and for van Genuchten with n < 2, whose slope is unbounded at ψ → 0, `dKr` is
 * bounded below by the chord to saturation `(Kr − 1)/ψ`.
 */
struct Curve {
    double Se = 1.0, dSe = 0.0, Kr = 1.0, dKr = 0.0;
};

/**
 * @brief Evaluate the law's Curve at suction @p psi (m); saturated (all derivatives zero) for
 * psi <= 1e-12 m.
 *
 * @param[in] p Borrowed validated SI soil law: Ks m/s, alpha 1/m, psi_b m, 0 <= theta_r <
 * theta_s <= 1, lambda > 0, vg_n > 1 and admissible dimensionless vg_L.
 * @param[in] psi Finite suction magnitude in m.
 * @return Values and suction derivatives; pure scalar calculation, no allocation.
 */
Curve curve(const Params& p, double psi) noexcept;

/**
 * @brief curve() for @p n suctions at once, one transcendental function per pass over the array.
 *
 * A σ column evaluates its layers' curves together, and each layer's `exp` feeds its `pow`: run
 * layer by layer the pair costs ~50 ns, the dependent chain hiding the pipeline, while eight
 * independent calls of one function pipeline at 2.6 ns (`exp`) and 8 ns (`pow`) each
 * (2026-11-26, Apple M1 Max). curve() is this with n = 1, so the two agree bit for bit.
 *
 * @param[in] p Borrowed validated SI soil law, as for curve().
 * @param[in] psi n finite suction magnitudes (m).
 * @param[in] n Number of elements in @p psi and @p out.
 * @param[out] out n curves. No allocation.
 */
void curveBatch(const Params& p, const double* psi, int n, Curve* out) noexcept;

/**
 * @brief Flux potential: the integral of the relative conductivity from 0 to @p psi (m).
 *
 * Closed form for Gardner, Russo and Brooks–Corey. Van Genuchten's is read from a table of the
 * dimensionless law (one per `vg_n`, `vg_L` and thread) by cubic interpolation in `log(αψ)` with
 * exact slopes. Below saturation (ψ < 0) the conductivity is Ks and the potential is ψ itself.
 */
double fluxPotential(const Params& p, double psi);

/**
 * @brief Suction head at a given effective saturation — the retention inverse, needed to give
 * the σ column a ψ from its θ. Returns 0 at `Se ≥ 1`.
 *
 * @param[in] p Borrowed validated SI soil law: Ks m/s, alpha 1/m, psi_b m, 0 <= theta_r <
 * theta_s <= 1, lambda > 0, vg_n > 1 and admissible dimensionless vg_L.
 * @note Pure scalar calculation with no allocation or retained references. Physical parameter
 * validity is established upstream; numerical floors do not replace model validation.
 * @param[in] Se Finite dimensionless effective saturation, numerically clamped to [1e-8,1].
 * @return Suction in m; zero near saturation. Russo uses at most six Newton iterations and
 * returns the final estimate without a convergence status.
 */
double suctionAtSaturation(const Params& p, double Se) noexcept;

/**
 * @brief suctionAtSaturation() for @p n saturations at once: the closed forms as one pass per
 * transcendental function, Russo's Halley iteration with its steps interleaved across the
 * elements so the `log1p` calls are independent. Same per-element iterates and results as the
 * scalar form, which is this with n = 1.
 *
 * @param[in] p Borrowed validated SI soil law, as for suctionAtSaturation().
 * @param[in] Se n finite saturations.
 * @param[in] n Number of elements in @p Se and @p psi.
 * @param[out] psi n suctions (m). No allocation.
 */
void suctionAtSaturationBatch(const Params& p, const double* Se, int n, double* psi) noexcept;

/**
 * @brief Soil-moisture diffusivity `D(θ) = K(ψ)/|dθ/dψ|` (m²/s) at suction @p psi. Evaluated
 * from a centered finite difference of the retention curve. Callers decide whether the capillary
 * term is enabled.
 *
 * @param[in] p Borrowed validated SI soil law: Ks m/s, alpha 1/m, psi_b m, 0 <= theta_r <
 * theta_s <= 1, lambda > 0, vg_n > 1 and admissible dimensionless vg_L.
 * @note Pure scalar calculation with no allocation or retained references. Physical parameter
 * validity is established upstream; numerical floors do not replace model validation.
 * @param[in] psi Finite suction magnitude in m; nonpositive suction is treated as saturated by
 * retention/conductivity.
 * @return Nonnegative capillary diffusivity in m2/s; zero when the finite-difference moisture
 * slope magnitude is below 1e-12. It does not inspect a capillary-enable flag.
 */
double diffusivity(const Params& p, double psi) noexcept;

/**
 * @brief Hydrostatic-equilibrium storage of a column of thickness @p L (m of water): `∫₀ᴸ θ(ψ)
 * dψ`. Gardner and Brooks–Corey are closed form; Russo and van Genuchten use fixed-order
 * Gauss–Legendre.
 *
 * @param[in] p Borrowed validated SI soil law: Ks m/s, alpha 1/m, psi_b m, 0 <= theta_r <
 * theta_s <= 1, lambda > 0, vg_n > 1 and admissible dimensionless vg_L.
 * @note Pure scalar calculation with no allocation or retained references. Physical parameter
 * validity is established upstream; numerical floors do not replace model validation.
 * @param[in] L Finite unsaturated column thickness in m; storage clamps negative L to zero,
 * alphaL uses a 1e-3 m thickness floor.
 * @return Hydrostatic column storage in metres of WATER, including residual water, with
 * four-point quadrature for Russo/van Genuchten.
 */
double equilibriumStorage(const Params& p, double L) noexcept;

/**
 * @brief Closure-A quasi-steady recharge (m/s). `+` down, `−` capillary rise:
 * `rechargeRate(p, L)·(hu − equilibriumStorage(p, L))`, see the file header.
 * @param[in] L  unsaturated column thickness `z_s − h_g` (m)
 * @param[in] hu bulk unsaturated storage as an equivalent water depth (m)
 *
 * @param[in] p Borrowed validated SI soil law: Ks m/s, alpha 1/m, psi_b m, 0 <= theta_r <
 * theta_s <= 1, lambda > 0, vg_n > 1 and admissible dimensionless vg_L.
 * @note Pure scalar calculation with no allocation or retained references. Physical parameter
 * validity is established upstream; numerical floors do not replace model validation.
 * @return Water flux in m/s, positive downward and negative capillary rise. Uses a 1e-3 m
 * thickness floor, converts water storage to saturation scale internally, and returns zero for
 * singular/nonfinite computed rates.
 */
double rechargeQ0(const Params& p, double L, double hu) noexcept;

/**
 * @brief Recharge with actual column storage and the existing bounded rate coefficient.
 * @param[in] p Validated retention/conductivity parameters in SI.
 * @param[in] L Actual nonnegative column thickness, m.
 * @param[in] hu Actual bulk water depth in that column, m.
 * @return Signed water flux m/s. For L below kRechargeLengthFloor, only the
 * rate coefficient uses the floor; residual water and equilibrium use L.
 * Zero for a collapsed column. At/above the floor this is bit-identical to
 * rechargeQ0(). Both clocks use this law; only recharge extension backends still
 * evaluate rechargeQ0() itself, and only at or above the floor.
 */
double rechargeQ0AtLength(const Params& p, double L, double hu) noexcept;

/**
 * @brief The recharge law's rate `C = ∂q₀/∂hᵤ` (1/s): the relaxation rate of the closed-form
 * column, shared by rechargeQ0() and rechargeQ0AtLength().
 * @param[in] p Validated retention/conductivity parameters in SI.
 * @param[in] L Column thickness, m; the rate uses `max(L, kRechargeLengthFloor)` as both laws do.
 * @return The zeroth-moment rate of the linearized column (the file header's @ref soilchar_q0):
 * Gardner `Ks / ((θ_s − θ_r)·L·g(αL))`, the other laws by quadrature; zero for a collapsed
 * column. The closed form is linear in `hᵤ`, so this is exact, not a tangent.
 */
double rechargeRate(const Params& p, double L) noexcept;

/**
 * @brief The ENSLAVED reduction: `hᵤ` algebraic in `h_g` — the storage at which `rechargeQ0`
 * vanishes. For Gardner this is Qu & Duffy's eq. 39.
 *
 * @param[in] p Borrowed validated SI soil law: Ks m/s, alpha 1/m, psi_b m, 0 <= theta_r <
 * theta_s <= 1, lambda > 0, vg_n > 1 and admissible dimensionless vg_L.
 * @note Pure scalar calculation with no allocation or retained references. Physical parameter
 * validity is established upstream; numerical floors do not replace model validation.
 * @param[in] L Finite unsaturated column thickness in m; storage clamps negative L to zero,
 * alphaL uses a 1e-3 m thickness floor.
 * @return Hydrostatic water storage in m, exactly equilibriumStorage(p,L).
 */
double enslavedStorage(const Params& p, double L) noexcept;

/**
 * @brief `αL`, the dimensionless group the AUTO closure selection reads. For Brooks–Corey and
 * van Genuchten the law's own inverse length replaces α (`1/ψ_b`, and the van Genuchten `α`), so
 * the thresholds mean the same thing across laws.
 *
 * @param[in] p Borrowed validated SI soil law: Ks m/s, alpha 1/m, psi_b m, 0 <= theta_r <
 * theta_s <= 1, lambda > 0, vg_n > 1 and admissible dimensionless vg_L.
 * @note Pure scalar calculation with no allocation or retained references. Physical parameter
 * validity is established upstream; numerical floors do not replace model validation.
 * @param[in] L Finite unsaturated column thickness in m; storage clamps negative L to zero,
 * alphaL uses a 1e-3 m thickness floor.
 * @return Dimensionless capillary-thickness group: L/psi_b for Brooks-Corey, alpha*L otherwise.
 */
double alphaL(const Params& p, double L) noexcept;

/**
 * @brief Feddes-style smooth stress multiplier on potential ET, from the column's mean suction.
 * 1 in the readily-available range, falling smoothly to 0 at the wilting point — no `if (infil
 * <= 0)` gate, which is the behaviour §7 retires. @p psi_w wilting suction (m).
 *
 * @param[in] psi Finite suction in m; <= 0 receives no water-stress reduction.
 * @param[in] psi_w Finite wilting suction in m, numerically floored at 1e-6 m.
 * @return Dimensionless multiplier [0,1]: 1 at nonpositive psi, 0 at/above the floored wilting
 * suction, smoothstep between. No allocation/state mutation.
 */
double feddesStress(double psi, double psi_w) noexcept;

} // namespace openswmm::twoD::soil

#endif // OPENSWMM_ENGINE_2D_SOIL_CHARACTERISTIC_HPP

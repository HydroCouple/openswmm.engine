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
 * @file      Infiltration.cpp
 * @brief     Infiltration models — numerically identical to legacy infil.c.
 * @ingroup new_engine
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "Infiltration.hpp"
#include "../core/Constants.hpp"
#include "../core/RunoffProfile.hpp"
#include "../core/UnitConversion.hpp"
#include "../core/SimulationOptions.hpp"
#include <cmath>
#include <algorithm>

namespace openswmm {
namespace infil {

static constexpr double TINY = 1.0e-10; // Matches legacy ZERO = 1.E-10 (consts.h)

// ============================================================================
// Horton
// ============================================================================

void horton_init(HortonState& state, double f0, double fmin, double decay, double regen,
                 double Fmax, const SimulationOptions& opts) {
    // Convert from project rain units (in/hr or mm/hr) to ft/sec via UCF
    double ucf_rain = ucf::UCF(ucf::RAINFALL, opts);
    double ucf_depth = ucf::UCF(ucf::RAINDEPTH, opts);
    state.f0 = f0 / ucf_rain;
    state.fmin = fmin / ucf_rain;
    state.decay = decay / 3600.0; // 1/hr → 1/sec (time-only, unit-system independent)
    // regen parameter is drying time in days (matching legacy infil.c line 350)
    // Legacy: regen = -log(1.0 - 0.98) / p[3] / SECperDAY
    state.regen = (regen > 0.0) ? -std::log(1.0 - 0.98) / regen / constants::SEC_PER_DAY : 0.0;
    state.Fmax = (Fmax > 0.0) ? Fmax / ucf_depth : 0.0; // in/mm → ft (0 = unlimited)
    state.tp = 0.0;
    state.Fe = 0.0;
}

double horton_getInfil(HortonState& state, double precip, double depth, double dt) {
    double ia = precip + depth / dt; // available water rate (ft/sec)

    // Matching legacy infil.c horton_getInfil() exactly — including the dry
    // case, which legacy handles in the regeneration branch below (after the
    // special cases), where it also recovers the cumulative infiltration Fe
    // toward Fmax. An early dry-period exit here regenerated tp only, so a
    // Horton deck with MaxInfil > 0 kept Fe frozen through every dry spell
    // and capped the next storm's infiltration too early.
    double f0 = state.f0;     // InfilFactor applied at call-site when monthly patterns are resolved
    double fmin = state.fmin; // InfilFactor applied at call-site when monthly patterns are resolved
    double df = f0 - fmin;
    double kd = state.decay;
    double Fmax = state.Fmax;
    double tp = state.tp;
    double kr =
        state.regen; // Recovery factor applied at call-site via ClimateState.recovery_factor

    // Special cases: no infiltration or constant infiltration
    if (df < 0.0 || kd < 0.0 || kr < 0.0) {
        OPENSWMM_RUNOFF_PROFILE_COUNT(infil_horton_special);
        return 0.0;
    }
    if (df == 0.0 || kd == 0.0) {
        OPENSWMM_RUNOFF_PROFILE_COUNT(infil_horton_special);
        double fp = f0;
        fp = std::min(fp, ia);
        return std::max(0.0, fp);
    }

    double fp = 0.0;
    double tlim = 16.0 / kd;

    if (ia > TINY) {
        OPENSWMM_RUNOFF_PROFILE_COUNT(infil_horton_wet);
        // Compute average infiltration rate over timestep
        double t1 = tp + dt;
        double Fp, F1;
        if (tp >= tlim) {
            Fp = fmin * tp + df / kd;
            F1 = Fp + fmin * dt;
        } else {
            Fp = fmin * tp + df / kd * (1.0 - std::exp(-kd * tp));
            F1 = fmin * t1 + df / kd * (1.0 - std::exp(-kd * t1));
        }
        fp = (F1 - Fp) / dt;
        // Legacy MAX(fp, fmin) selects fmin when the Newton iteration's
        // cumulative time has become NaN. std::max retains the NaN and
        // contaminates runoff and groundwater on subsequent wet steps.
        fp = fp >= fmin ? fp : fmin;

        // Limit infiltration rate to available water
        fp = std::min(fp, ia);

        // Update cumulative time tp
        if (t1 > tlim) {
            tp = t1;
        } else if (fp < ia) {
            // Infiltration capacity not exhausted
            tp = t1;
        } else {
            // Infiltration limited by available water — Newton-Raphson
            // to find tp where F(tp) matches actual infiltrated volume
            OPENSWMM_RUNOFF_PROFILE_COUNT(infil_horton_newton);
            F1 = Fp + fp * dt;
            tp = tp + dt / 2.0;
            for (int iter = 0; iter < 20; ++iter) {
                OPENSWMM_RUNOFF_PROFILE_COUNT(infil_horton_newton_iter);
                double kt = 60.0 <= kd * tp ? 60.0 : kd * tp;
                double ex = std::exp(-kt);
                double FF = fmin * tp + df / kd * (1.0 - ex) - F1;
                double FF1 = fmin + df * ex;
                double r = FF / FF1;
                tp -= r;
                if (std::fabs(r) <= 0.001 * dt)
                    break;
            }
        }

        // Limit cumulative infiltration to Fmax
        if (Fmax > 0.0) {
            if (state.Fe + fp * dt > Fmax)
                fp = (Fmax - state.Fe) / dt;
            fp = std::max(fp, 0.0);
            state.Fe += fp * dt;
        }
    }
    // Dry period with regeneration
    else if (kr > 0.0) {
        OPENSWMM_RUNOFF_PROFILE_COUNT(infil_horton_dry);
        double r = std::exp(-kr * dt);
        tp = 1.0 - std::exp(-kd * tp);
        tp = -std::log(1.0 - r * tp) / kd;

        if (Fmax > 0.0) {
            state.Fe = fmin * tp + (df / kd) * (1.0 - std::exp(-kd * tp));
        }
    }

    state.tp = tp;
    return fp;
}

// ============================================================================
// Modified Horton — linear decay: fp = f0 - kd * Fe
// Matching legacy infil.c modHorton_getInfil() exactly
// ============================================================================

double modHorton_getInfil(HortonState& state, double precip, double depth, double dt) {
    double f = 0.0;
    double f0 = state.f0;
    double fmin = state.fmin;
    double df = f0 - fmin;
    double kd = state.decay;
    double kr = state.regen;

    // Special cases: no infiltration or constant infiltration
    if (df < 0.0 || kd < 0.0 || kr < 0.0) {
        OPENSWMM_RUNOFF_PROFILE_COUNT(infil_modhorton_special);
        return 0.0;
    }
    if (df == 0.0 || kd == 0.0) {
        OPENSWMM_RUNOFF_PROFILE_COUNT(infil_modhorton_special);
        double fp = f0;
        double fa = precip + depth / dt;
        fp = std::min(fp, fa);
        return std::max(0.0, fp);
    }

    // Available water rate (ft/sec)
    double fa = precip + depth / dt;

    if (fa > TINY) {
        OPENSWMM_RUNOFF_PROFILE_COUNT(infil_modhorton_wet);
        // Saturated condition check
        if (state.Fmax > 0.0 && state.Fe >= state.Fmax)
            return 0.0;

        // Modified Horton potential infiltration: linear decay
        double fp = f0 - kd * state.Fe;
        fp = std::max(fp, fmin);

        // Actual infiltration limited by available water
        f = std::min(fa, fp);

        // Limit cumulative infiltration to Fmax
        if (state.Fmax > 0.0) {
            if (state.Fmh + f * dt > state.Fmax)
                f = (state.Fmax - state.Fmh) / dt;
            f = std::max(f, 0.0);
            state.Fmh += f * dt;
        }

        // Update cumulative excess infiltration (above fmin)
        state.Fe += std::max(f - fmin, 0.0) * dt;
        if (state.Fmax > 0.0)
            state.Fe = std::min(state.Fe, state.Fmax);
    }
    // Dry period — exponential recovery
    else if (kr > 0.0) {
        OPENSWMM_RUNOFF_PROFILE_COUNT(infil_modhorton_dry);
        double decay_factor = std::exp(-kr * dt);
        state.Fe *= decay_factor;
        state.Fe = std::max(state.Fe, 0.0);
        state.Fmh *= decay_factor;
        state.Fmh = std::max(state.Fmh, 0.0);
    }

    return f;
}

// ============================================================================
// Green-Ampt
// ============================================================================

void grnampt_init(GreenAmptState& state, double S, double Ks, double IMD,
                  const SimulationOptions& opts) {
    double ucf_rain = ucf::UCF(ucf::RAINFALL, opts);
    double ucf_depth = ucf::UCF(ucf::RAINDEPTH, opts);
    state.S = S / ucf_depth;  // in/mm → ft
    state.Ks = Ks / ucf_rain; // in/hr or mm/hr → ft/sec
    state.IMDmax = IMD;
    state.IMD = IMD;
    state.F = 0.0;
    // Legacy grnampt_setParams (infil.c) derives the upper-zone depth from Ks
    // expressed in in/hr WHATEVER the project's unit system:
    //   ksat = Ks * 12. * 3600.;  Lu = 4.0 * sqrt(ksat) / 12.;
    // (Mein's equation). Keep the two multiplications so the rounding matches.
    double ksat = state.Ks * 12. * 3600.;
    state.Lu = 4.0 * std::sqrt(ksat) / 12.;
    state.Fumax = state.IMDmax * state.Lu;
    state.Fu = 0.0; // Legacy: starts dry (empty upper zone = max storage)
    state.saturated = false;
}

// ---------------------------------------------------------------------------
// Green-Ampt: op-for-op transliteration of legacy infil.c (grnampt_getInfil,
// grnampt_getUnsatInfil, grnampt_getSatInfil, grnampt_getF2). The parity
// corpus exercises the saturation transition inside a step, the Newton
// start point and floor of the F2 solve, and the dry-branch resets, so the
// control flow and the arithmetic below follow legacy statement by
// statement. `ks`, `lu` and `Fumax` are the factor-scaled locals legacy
// computes per call from the unscaled state.
// ---------------------------------------------------------------------------

/** @brief Solve cumulative saturated infiltration after a finite duration.
 * @param f1 Initial nonnegative cumulative depth feet.
 * @param c1 Nonnegative suction-plus-ponding times moisture deficit, in feet;
 * f1+c1 and logarithm/derivative arguments must be valid in the Newton branch.
 * @param ks Nonnegative scaled conductivity ft/s.
 * @param ts Nonnegative duration seconds.
 * @return Updated depth feet, lower bounded by f1+ks*ts for valid finite inputs.
 * Zero c1 uses that bound directly; small steps with f1>0.01*c1 use an explicit
 * increment. Otherwise tries twenty Newton iterations, accepting 1e-5 ft correction;
 * iteration exhaustion returns the minimum. Does not mutate state or report failure. */
static double grnampt_getF2(double f1, double c1, double ks, double ts) {
    double f2 = f1;
    double f2min = f1 + ks * ts;

    // --- special case of no capillary suction / no moisture deficit
    if (c1 == 0.0)
        return f2min;

    // --- use explicit form of G-A equation for small time steps
    //     and when initial cum. infil. is > 0.01 * c1
    if (ts < 10.0 && f1 > 0.01 * c1) {
        OPENSWMM_RUNOFF_PROFILE_COUNT(infil_ga_f2_explicit);
        f2 = f1 + ks * (1.0 + c1 / f1) * ts;
        return std::max(f2, f2min);
    }

    // --- use Newton-Raphson method to solve integrated G-A equation
    OPENSWMM_RUNOFF_PROFILE_COUNT(infil_ga_f2_newton);
    double c2 = c1 * std::log(f1 + c1) - ks * ts;
    for (int i = 1; i <= 20; ++i) {
        OPENSWMM_RUNOFF_PROFILE_COUNT(infil_ga_f2_newton_iter);
        double df2 = (f2 - f1 - c1 * std::log(f2 + c1) + c2) / (1.0 - c1 / (f2 + c1));
        if (std::fabs(df2) < 0.00001)
            return std::max(f2, f2min);
        f2 -= df2;
    }
    OPENSWMM_RUNOFF_PROFILE_COUNT(infil_ga_f2_exhausted);
    return f2min;
}

/** @brief Advance one already saturated Green-Ampt interval.
 * @param[in,out] s Valid Green-Ampt history; updates event timer, F/Fu, and may clear
 * saturated when available water cannot meet the calculated potential depth.
 * @param tstep Finite positive seconds.
 * @param irate Finite nonnegative incoming rainfall/runon ft/s.
 * @param depth Finite nonnegative ponded feet.
 * @param ks Scaled saturated conductivity ft/s.
 * @param lu Positive scaled upper-zone depth feet, used as a divisor.
 * @param Fumax Nonnegative scaled upper-zone capacity feet.
 * @param recovery_factor Positive finite timer/recovery multiplier; zero is not guarded.
 * @return Infiltration ft/s, zero without available water above TINY. Resets T to
 * 5400/lu/recovery_factor when wet, bounds Fu by Fumax, and supplies no rollback/status. */
static double grnampt_getSatInfil(GreenAmptState& s, double tstep, double irate, double depth,
                                  double ks, double lu, double Fumax, double recovery_factor) {
    // --- total available inflow rate (rain + ponded depth)
    double ia = irate + depth / tstep;
    OPENSWMM_RUNOFF_PROFILE_COUNT(infil_ga_sat);
    if (ia < TINY)
        return 0.0;

    // --- reset time to drain upper zone
    s.T = 5400.0 / lu / recovery_factor;

    // --- find new cumulative infiltration volume (F2) over the time step
    double c1 = (s.S + depth) * s.IMD;
    double F2 = grnampt_getF2(s.F, c1, ks, tstep);
    double dF = F2 - s.F;

    // --- if potential infil. exceeds supply, then surface becomes unsaturated
    if (dF > ia * tstep) {
        dF = ia * tstep;
        s.saturated = false;
    }

    // --- update cumulative infiltration volumes and return infil. rate
    s.F += dF;
    s.Fu += dF;
    s.Fu = std::min(s.Fu, Fumax);
    return dF / tstep;
}

/** @brief Advance an initially unsaturated Green-Ampt interval, including transition.
 * @param[in,out] s Valid history; updates F/Fu/IMD/T/saturated as the branch requires.
 * @param tstep Finite positive seconds.
 * @param irate Finite nonnegative rainfall/runon ft/s.
 * @param depth Finite nonnegative ponded feet.
 * @param model_type GREEN_AMPT enables the low-rain inter-event F reset; other
 * values skip it. Dry upper-zone emptying/reset applies to all model values.
 * @param ks Nonnegative factor-scaled conductivity ft/s.
 * @param lu Positive scaled upper-zone feet, used in drainage/timer divisions.
 * @param Fumax Nonnegative scaled upper-zone capacity feet.
 * @param recovery_factor Finite nonnegative dry-recovery factor; positive needed
 * for a finite wet timer, no zero-factor division guard.
 * @return Actual infiltration ft/s, zero while dry (which can still regenerate state).
 * Can split a wet step at saturation and call the saturated cumulative solve. No
 * parameter/finite validation, error status or state rollback is performed. */
static double grnampt_getUnsatInfil(GreenAmptState& s, double tstep, double irate, double depth,
                                    InfilModel model_type, double ks, double lu, double Fumax,
                                    double recovery_factor) {
    // --- get available infiltration rate (rainfall + ponded water)
    double ia = irate + depth / tstep;
    if (ia < TINY)
        ia = 0.0;

    // --- no rainfall so recover upper zone moisture
    if (ia == 0.0) {
        OPENSWMM_RUNOFF_PROFILE_COUNT(infil_ga_unsat_dry);
        if (s.Fu <= 0.0)
            return 0.0;
        double kr = lu / 90000.0 * recovery_factor;
        double dF = kr * Fumax * tstep;
        s.F -= dF;
        s.Fu -= dF;
        if (s.Fu <= 0.0) {
            s.Fu = 0.0;
            s.F = 0.0;
            s.IMD = s.IMDmax;
            return 0.0;
        }

        // --- if a previous wet period exists, then adjust IMD & reset F
        if (s.T <= 0.0) {
            s.IMD = (Fumax - s.Fu) / lu;
            s.F = 0.0;
        }
        return 0.0;
    }

    // --- rainfall does not exceed Ksat
    if (ia <= ks) {
        OPENSWMM_RUNOFF_PROFILE_COUNT(infil_ga_unsat_lowrain);
        double dF = ia * tstep;
        s.F += dF;
        s.Fu += dF;
        s.Fu = std::min(s.Fu, Fumax);
        if (model_type == InfilModel::GREEN_AMPT && s.T <= 0.0) {
            s.IMD = (Fumax - s.Fu) / lu;
            s.F = 0.0;
        }
        return ia;
    }

    // --- rainfall exceeds Ksat; renew time to drain upper zone
    OPENSWMM_RUNOFF_PROFILE_COUNT(infil_ga_unsat_wet);
    s.T = 5400.0 / lu / recovery_factor;

    // --- find volume needed to saturate surface
    double Fs = ks * (s.S + depth) * s.IMD / (ia - ks);

    // --- surface is already saturated
    if (s.F > Fs) {
        s.saturated = true;
        return grnampt_getSatInfil(s, tstep, irate, depth, ks, lu, Fumax, recovery_factor);
    }

    // --- surface remains unsaturated
    if (s.F + ia * tstep < Fs) {
        double dF = ia * tstep;
        s.F += dF;
        s.Fu += dF;
        s.Fu = std::min(s.Fu, Fumax);
        return ia;
    }

    // --- surface becomes saturated during time step;
    //     compute time needed to saturate surface
    double ts = tstep - (Fs - s.F) / ia;
    if (ts <= 0.0)
        ts = 0.0;

    // --- compute new total volume infiltrated
    double c1 = (s.S + depth) * s.IMD;
    double F2 = grnampt_getF2(Fs, c1, ks, ts);
    if (F2 > Fs + ia * ts)
        F2 = Fs + ia * ts;

    // --- compute infiltration rate
    double dF = F2 - s.F;
    s.F = F2;
    s.Fu += dF;
    s.Fu = std::min(s.Fu, Fumax);
    s.saturated = true;
    return dF / tstep;
}

double grnampt_getInfil(GreenAmptState& state, double precip, double depth, double dt,
                        InfilModel model_type, double infil_factor, double recovery_factor) {
    // Legacy grnampt_getInfil: the factor-scaled locals, then dispatch on
    // the saturation flag. lu = 0 cannot happen for validated input (legacy
    // rejects Ks <= 0 at parse), so the divisions below are legacy's own.
    const double sqrt_if = std::sqrt(infil_factor);
    const double Fumax = state.IMDmax * state.Lu * sqrt_if;
    const double ks = state.Ks * infil_factor;
    const double lu = state.Lu * sqrt_if;
    state.T -= dt;
    if (state.saturated)
        return grnampt_getSatInfil(state, dt, precip, depth, ks, lu, Fumax, recovery_factor);
    return grnampt_getUnsatInfil(state, dt, precip, depth, model_type, ks, lu, Fumax,
                                 recovery_factor);
}

// ============================================================================
// SCS Curve Number
// ============================================================================

void curvenum_init(CurveNumState& state, double CN, double regen_days) {
    // SCS formula: S in inches, then convert to feet (always /12)
    // Legacy: infil->Smax = (1000.0/CN - 10.0) / 12.0
    CN = std::max(CN, 10.0);
    CN = std::min(CN, 99.0);
    state.Smax = (1000.0 / CN - 10.0) / 12.0; // inches → feet (hardcoded /12)
    state.S = state.Smax;
    state.Se = state.Smax;
    state.P = 0.0;
    state.F = 0.0;
    state.f = 0.0;
    // Legacy: regen = 1.0 / (dryingTime_days * SECperDAY)
    state.regen = (regen_days > 0.0) ? 1.0 / (regen_days * constants::SEC_PER_DAY) : 0.0;
    state.T = 0.0;
    state.Tmax = (state.regen > 0.0) ? 0.06 / state.regen : 1.0e10;
}

double curvenum_getInfil(CurveNumState& state, double precip, double depth, double dt,
                         double recovery_factor) {
    // Matches legacy infil.c::curvenum_getInfil() exactly. MIN_TOTAL_DEPTH is
    // legacy consts.h's 0.05 in (a former 0.0001 ft here kept the ponded
    // water of a drying pervious area infiltrating long after legacy had
    // stopped — 77-h-h-elements SB1).
    constexpr double MIN_TOTAL_DEPTH = 0.004167; // ft
    double fa = precip + depth / dt;             // max available rate
    double f1 = 0.0;

    // --- Case where there is rainfall ---
    if (precip > TINY) {
        OPENSWMM_RUNOFF_PROFILE_COUNT(infil_cn_rain);
        // Check if new rain event
        if (state.T >= state.Tmax) {
            state.P = 0.0;
            state.F = 0.0;
            state.f = 0.0;
            state.Se = state.S; // Use CURRENT S (not Smax) as event start retention
        }
        state.T = 0.0;

        // Update cumulative precip
        state.P += precip * dt;

        // Find potential new cumulative infiltration
        double F1 = state.P * (1.0 - state.P / (state.P + state.Se));

        // Compute potential infiltration rate
        f1 = (F1 - state.F) / dt;
        if (f1 < 0.0 || state.S <= 0.0)
            f1 = 0.0;
    }
    // --- Case of no rainfall ---
    else {
        // Ponded water keeps infiltrating at the last rate, within the
        // remaining storage ...
        if (depth > MIN_TOTAL_DEPTH && state.f > 0.0) {
            OPENSWMM_RUNOFF_PROFILE_COUNT(infil_cn_pond);
            f1 = state.f;
            if (f1 * dt > state.S)
                f1 = state.S / dt;
        } else {
            OPENSWMM_RUNOFF_PROFILE_COUNT(infil_cn_dry);
        }
        // ... and the inter-event time advances in every period without
        // rainfall (Hydrology Reference 4.5.3, step 2). SWMM 5 advanced it
        // only with no pond, so a catchment whose storage filled and whose
        // depression storage stayed ponded never began a new event and
        // infiltrated nothing in the next storm (#7, EPA SWMM #206).
        state.T += dt;
    }

    // --- If there is some infiltration ---
    if (f1 > 0.0) {
        // Limit to max available rate
        f1 = std::min(f1, fa);
        f1 = std::max(f1, 0.0);

        // Update actual cumulative infiltration
        state.F += f1 * dt;

        // Deplete retention capacity S (legacy line 1014)
        if (state.regen > 0.0) {
            state.S -= f1 * dt;
            state.S = std::max(state.S, 0.0);
        }
    }
    // --- Otherwise regenerate capacity ---
    else {
        // Legacy: S += regen * Smax * tstep * Evap.recoveryFactor, in that
        // order (the factor was folded into `regen` by the caller, a
        // different rounding).
        state.S += state.regen * state.Smax * dt * recovery_factor;
        state.S = std::min(state.S, state.Smax);
    }

    state.f = f1;
    return f1;
}

// ============================================================================
// Constant rate — 2D only (plan §5.5.1); no legacy infil.c counterpart
// ============================================================================

double constant_getInfil(double rate_ftsec, double precip, double depth, double dt) {
    double ia = precip + depth / dt; // available water rate (ft/sec)
    return std::max(0.0, std::min(rate_ftsec, ia));
}

} // namespace infil
} // namespace openswmm

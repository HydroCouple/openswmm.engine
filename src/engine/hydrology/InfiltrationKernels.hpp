/**
 * @file InfiltrationKernels.hpp
 * @brief The infiltration kernels as header functions, shared by the host and the device.
 * @details The bodies of Infiltration.cpp, moved here unchanged so the 2D surface solver's device
 * backends advance the same expressions the host does. The host entry points of Infiltration.hpp
 * call them. Kernels read and write one entry's state and allocate nothing.
 * @ingroup new_engine
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */
#ifndef OPENSWMM_INFILTRATION_KERNELS_HPP
#define OPENSWMM_INFILTRATION_KERNELS_HPP

#include "Infiltration.hpp"

#include <cmath>
#include <vector>

// Same convention as XSectKernels.hpp: a device build defines this before including.
#ifndef OPENSWMM_KERNEL_FN
#define OPENSWMM_KERNEL_FN inline
#endif

// The branch counters of a profiling build are host atomics; a Kokkos translation unit has none.
#if defined(KOKKOS_CORE_HPP)
#define OPENSWMM_INFIL_COUNT(counter) ((void)0)
#else
#include "../core/RunoffProfile.hpp"
#define OPENSWMM_INFIL_COUNT(counter) OPENSWMM_RUNOFF_PROFILE_COUNT(counter)
#endif

namespace openswmm::infil::kernel {

inline constexpr double kTiny = 1.0e-10; // legacy ZERO = 1.E-10 (consts.h)

/// std::max and std::min, argument order and NaN behavior included, callable on a device.
OPENSWMM_KERNEL_FN double kmax(double a, double b) {
    return a < b ? b : a;
}
OPENSWMM_KERNEL_FN double kmin(double a, double b) {
    return b < a ? b : a;
}

OPENSWMM_KERNEL_FN double horton(HortonState& state, double precip, double depth, double dt) {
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
        OPENSWMM_INFIL_COUNT(infil_horton_special);
        return 0.0;
    }
    if (df == 0.0 || kd == 0.0) {
        OPENSWMM_INFIL_COUNT(infil_horton_special);
        double fp = f0;
        fp = kmin(fp, ia);
        return kmax(0.0, fp);
    }

    double fp = 0.0;
    double tlim = 16.0 / kd;

    if (ia > kTiny) {
        OPENSWMM_INFIL_COUNT(infil_horton_wet);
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
        fp = kmin(fp, ia);

        // Update cumulative time tp
        if (t1 > tlim) {
            tp = t1;
        } else if (fp < ia) {
            // Infiltration capacity not exhausted
            tp = t1;
        } else {
            // Infiltration limited by available water — Newton-Raphson
            // to find tp where F(tp) matches actual infiltrated volume
            OPENSWMM_INFIL_COUNT(infil_horton_newton);
            F1 = Fp + fp * dt;
            tp = tp + dt / 2.0;
            for (int iter = 0; iter < 20; ++iter) {
                OPENSWMM_INFIL_COUNT(infil_horton_newton_iter);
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
            fp = kmax(fp, 0.0);
            state.Fe += fp * dt;
        }
    }
    // Dry period with regeneration
    else if (kr > 0.0) {
        OPENSWMM_INFIL_COUNT(infil_horton_dry);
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

OPENSWMM_KERNEL_FN double modHorton(HortonState& state, double precip, double depth, double dt) {
    double f = 0.0;
    double f0 = state.f0;
    double fmin = state.fmin;
    double df = f0 - fmin;
    double kd = state.decay;
    double kr = state.regen;

    // Special cases: no infiltration or constant infiltration
    if (df < 0.0 || kd < 0.0 || kr < 0.0) {
        OPENSWMM_INFIL_COUNT(infil_modhorton_special);
        return 0.0;
    }
    if (df == 0.0 || kd == 0.0) {
        OPENSWMM_INFIL_COUNT(infil_modhorton_special);
        double fp = f0;
        double fa = precip + depth / dt;
        fp = kmin(fp, fa);
        return kmax(0.0, fp);
    }

    // Available water rate (ft/sec)
    double fa = precip + depth / dt;

    if (fa > kTiny) {
        OPENSWMM_INFIL_COUNT(infil_modhorton_wet);
        // Saturated condition check
        if (state.Fmax > 0.0 && state.Fe >= state.Fmax)
            return 0.0;

        // Modified Horton potential infiltration: linear decay
        double fp = f0 - kd * state.Fe;
        fp = kmax(fp, fmin);

        // Actual infiltration limited by available water
        f = kmin(fa, fp);

        // Limit cumulative infiltration to Fmax
        if (state.Fmax > 0.0) {
            if (state.Fmh + f * dt > state.Fmax)
                f = (state.Fmax - state.Fmh) / dt;
            f = kmax(f, 0.0);
            state.Fmh += f * dt;
        }

        // Update cumulative excess infiltration (above fmin)
        state.Fe += kmax(f - fmin, 0.0) * dt;
        if (state.Fmax > 0.0)
            state.Fe = kmin(state.Fe, state.Fmax);
    }
    // Dry period — exponential recovery
    else if (kr > 0.0) {
        OPENSWMM_INFIL_COUNT(infil_modhorton_dry);
        double decay_factor = std::exp(-kr * dt);
        state.Fe *= decay_factor;
        state.Fe = kmax(state.Fe, 0.0);
        state.Fmh *= decay_factor;
        state.Fmh = kmax(state.Fmh, 0.0);
    }

    return f;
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
OPENSWMM_KERNEL_FN double grnampt_getF2(double f1, double c1, double ks, double ts) {
    double f2 = f1;
    double f2min = f1 + ks * ts;

    // --- special case of no capillary suction / no moisture deficit
    if (c1 == 0.0)
        return f2min;

    // --- use explicit form of G-A equation for small time steps
    //     and when initial cum. infil. is > 0.01 * c1
    if (ts < 10.0 && f1 > 0.01 * c1) {
        OPENSWMM_INFIL_COUNT(infil_ga_f2_explicit);
        f2 = f1 + ks * (1.0 + c1 / f1) * ts;
        return kmax(f2, f2min);
    }

    // --- use Newton-Raphson method to solve integrated G-A equation
    OPENSWMM_INFIL_COUNT(infil_ga_f2_newton);
    double c2 = c1 * std::log(f1 + c1) - ks * ts;
    for (int i = 1; i <= 20; ++i) {
        OPENSWMM_INFIL_COUNT(infil_ga_f2_newton_iter);
        double df2 = (f2 - f1 - c1 * std::log(f2 + c1) + c2) / (1.0 - c1 / (f2 + c1));
        if (std::fabs(df2) < 0.00001)
            return kmax(f2, f2min);
        f2 -= df2;
    }
    OPENSWMM_INFIL_COUNT(infil_ga_f2_exhausted);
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
 * @return Infiltration ft/s, zero without available water above kTiny. Resets T to
 * 5400/lu/recovery_factor when wet, bounds Fu by Fumax, and supplies no rollback/status. */
OPENSWMM_KERNEL_FN double grnampt_getSatInfil(GreenAmptState& s, double tstep, double irate,
                                              double depth, double ks, double lu, double Fumax,
                                              double recovery_factor) {
    // --- total available inflow rate (rain + ponded depth)
    double ia = irate + depth / tstep;
    OPENSWMM_INFIL_COUNT(infil_ga_sat);
    if (ia < kTiny)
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
    s.Fu = kmin(s.Fu, Fumax);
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
OPENSWMM_KERNEL_FN double grnampt_getUnsatInfil(GreenAmptState& s, double tstep, double irate,
                                                double depth, InfilModel model_type, double ks,
                                                double lu, double Fumax, double recovery_factor) {
    // --- get available infiltration rate (rainfall + ponded water)
    double ia = irate + depth / tstep;
    if (ia < kTiny)
        ia = 0.0;

    // --- no rainfall so recover upper zone moisture
    if (ia == 0.0) {
        OPENSWMM_INFIL_COUNT(infil_ga_unsat_dry);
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
        OPENSWMM_INFIL_COUNT(infil_ga_unsat_lowrain);
        double dF = ia * tstep;
        s.F += dF;
        s.Fu += dF;
        s.Fu = kmin(s.Fu, Fumax);
        if (model_type == InfilModel::GREEN_AMPT && s.T <= 0.0) {
            s.IMD = (Fumax - s.Fu) / lu;
            s.F = 0.0;
        }
        return ia;
    }

    // --- rainfall exceeds Ksat; renew time to drain upper zone
    OPENSWMM_INFIL_COUNT(infil_ga_unsat_wet);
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
        s.Fu = kmin(s.Fu, Fumax);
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
    s.Fu = kmin(s.Fu, Fumax);
    s.saturated = true;
    return dF / tstep;
}

OPENSWMM_KERNEL_FN double greenAmpt(GreenAmptState& state, double precip, double depth, double dt,
                                    InfilModel model_type, double infil_factor,
                                    double recovery_factor) {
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

OPENSWMM_KERNEL_FN double curveNumber(CurveNumState& state, double precip, double depth, double dt,
                                      double recovery_factor) {
    // Matches legacy infil.c::curvenum_getInfil() exactly. MIN_TOTAL_DEPTH is
    // legacy consts.h's 0.05 in (a former 0.0001 ft here kept the ponded
    // water of a drying pervious area infiltrating long after legacy had
    // stopped — 77-h-h-elements SB1).
    constexpr double MIN_TOTAL_DEPTH = 0.004167; // ft
    double fa = precip + depth / dt;             // max available rate
    double f1 = 0.0;

    // --- Case where there is rainfall ---
    if (precip > kTiny) {
        OPENSWMM_INFIL_COUNT(infil_cn_rain);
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
            OPENSWMM_INFIL_COUNT(infil_cn_pond);
            f1 = state.f;
            if (f1 * dt > state.S)
                f1 = state.S / dt;
        } else {
            OPENSWMM_INFIL_COUNT(infil_cn_dry);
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
        f1 = kmin(f1, fa);
        f1 = kmax(f1, 0.0);

        // Update actual cumulative infiltration
        state.F += f1 * dt;

        // Deplete retention capacity S (legacy line 1014)
        if (state.regen > 0.0) {
            state.S -= f1 * dt;
            state.S = kmax(state.S, 0.0);
        }
    }
    // --- Otherwise regenerate capacity ---
    else {
        // Legacy: S += regen * Smax * tstep * Evap.recoveryFactor, in that
        // order (the factor was folded into `regen` by the caller, a
        // different rounding).
        state.S += state.regen * state.Smax * dt * recovery_factor;
        state.S = kmin(state.S, state.Smax);
    }

    state.f = f1;
    return f1;
}

OPENSWMM_KERNEL_FN double constantRate(double rate_ftsec, double precip, double depth, double dt) {
    double ia = precip + depth / dt; // available water rate (ft/sec)
    return kmax(0.0, kmin(rate_ftsec, ia));
}

/** @brief Horton or Modified Horton with the pattern factors applied for this call only.
 * @note InfilFactor scales f0 and fmin, the recovery factor scales regen; the state keeps the
 * unscaled values. Runon counts as rainfall. */
OPENSWMM_KERNEL_FN double hortonStep(HortonState& hs, bool modified, double precip, double runon,
                                     double depth, double dt, double infil_factor,
                                     double recovery_factor) {
    const double save_f0 = hs.f0, save_fmin = hs.fmin, save_regen = hs.regen;
    hs.f0 *= infil_factor;
    hs.fmin *= infil_factor;
    hs.regen *= recovery_factor;
    const double f =
        modified ? modHorton(hs, precip + runon, depth, dt) : horton(hs, precip + runon, depth, dt);
    hs.f0 = save_f0;
    hs.fmin = save_fmin;
    hs.regen = save_regen;
    return f;
}

} // namespace openswmm::infil::kernel

namespace openswmm {

/// The parameters and histories of a set of entries as rows of plain arrays (entry i of row r is
/// at r * n + i): what a device backend copies when it takes the histories over. Units are the
/// kernels' own (feet, seconds). Rows by method:
///   Horton      f0 fmin decay regen Fmax | tp Fe Fmh
///   Green-Ampt  S Ks IMDmax Lu -         | IMD F Fu T saturated
///   Curve No.   Smax regen Tmax - -      | S Se P F f T
///   Constant    rate - - - -             | (none)
struct InfiltrationHistory {
    static constexpr int kParams = 5;
    int n = 0;
    int slots = 0;                  ///< state rows, the most any present method needs
    std::vector<int> method;        ///< InfilModel, or -1 for an entry without a kernel of its own
    std::vector<double> params;     ///< kParams rows
    std::vector<double> state;      ///< `slots` rows
    std::vector<double> cumulative; ///< infiltrated depth (m)
    std::vector<double> saved;      ///< `slots` + 1 rows: the snapshot before the last offer
    std::vector<int> saved_valid;   ///< the snapshot was taken and not consumed
};

} // namespace openswmm

#endif // OPENSWMM_INFILTRATION_KERNELS_HPP

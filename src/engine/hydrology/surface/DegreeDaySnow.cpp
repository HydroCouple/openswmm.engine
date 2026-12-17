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
 * @file      DegreeDaySnow.cpp
 * @brief     Snowmelt — batch-oriented, vectorisable kernels.
 * @ingroup new_engine
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "../../core/Constants.hpp"
#include "core/ProcessPerf.hpp"
#include "DegreeDaySnow.hpp"
#include "../../core/SimulationContext.hpp"
#include "../../core/UnitConversion.hpp"
#include <cmath>
#include <vector>
#include <algorithm>

namespace openswmm {
namespace snow {

void SnowSoA::resize(int n) {
    n_subcatch = n;
    enabled.assign(static_cast<std::size_t>(n), 1);
    external.assign(static_cast<std::size_t>(n), false);
    auto total = static_cast<std::size_t>(n * N_SUBAREAS);
    external_net.assign(total, 0);
    ueb_transfer_energy.assign(total, 0);
    auto un = static_cast<std::size_t>(n);

    wsnow.assign(total, 0.0);
    fw.assign(total, 0.0);
    coldc.assign(total, 0.0);
    ati.assign(total, constants::F_AT_0C);
    // 1.0, matching legacy `snow_initSnowpack` (snow.c:199). The new-snow
    // ADC index starts ABOVE any real pack, so `awesi < awe` sends the first
    // depleting step to the regular curve. Initialising it to 0 makes
    // `awesi >= awe` true instead and `getArealDepletion` returns full cover
    // forever — which was invisible while `si` was pinned to the initial pack
    // depth, because the `wsnow >= si` branch then fired on step 1 and set
    // `awe = 1.0` itself. Reading SD100 (F6) is what exposes it: a pack that
    // starts BELOW its SD100 never takes that branch.
    awe.assign(total, 1.0);
    imelt.assign(total, 0.0);
    tbase.assign(total, constants::F_AT_0C);
    dhm.assign(total, 0.0);
    dhmin.assign(total, 0.0);
    dhmax.assign(total, 0.0);
    fwfrac.assign(total, 0.1);
    fArea.assign(total, 0.0);
    age.assign(total, 0.0);
    out_age.assign(total, 0.0);
    si.assign(total, 0.0);
    sba.assign(total, 0.0);
    sbws.assign(total, 0.0);
    asc.assign(total, 1.0);
    snn.assign(un, 0.0);
    weplow.assign(un, 0.0);
    sfrac.assign(static_cast<std::size_t>(n * 5), 0.0);
    to_subcatch.assign(un, -1);
}

void DegreeDaySnow::init(int n_subcatch) {
    soa_.resize(n_subcatch);
}

// ============================================================================
// Areal depletion curve interpolation (matching legacy getArealSnowCover)
// ============================================================================

// ============================================================================
// S2b — complete-mix age arithmetic
// ============================================================================

/** @brief Mix incoming water age into a complete snow/free-water pool.
 * @param v_have Existing nonnegative water amount in any consistent depth/volume units.
 * @param a_have Existing mean age seconds.
 * @param v_in Incoming nonnegative amount in the same units.
 * @param a_in Incoming mean age seconds.
 * @return Volume-weighted age, zero if total is not positive. Does not independently
 * validate finite inputs, mutate stores or age time; removing water at pool age
 * needs no remixture. Caller supplies meaningful qualified water/age values. */
static inline double mixAge(double v_have, double a_have, double v_in, double a_in) noexcept {
    const double v = v_have + v_in;
    if (!(v > 0.0))
        return 0.0;
    return (v_have * a_have + v_in * a_in) / v;
}

// Legacy getArealSnowCover (snow.c:691): the ADC plots the covered fraction
// at 10 equal awesi increments; the last interval interpolates to 1.0.
/** @brief Interpolate the legacy ten-point areal depletion curve.
 * @param adc Readable ten finite fraction ordinates for relative SWE 0 through0.9;
 * implicit endpoint at one is1. Caller validates curve monotonicity/range.
 * @param awesi Finite SWE/100%-coverage depth ratio.
 * @return Zero at <= 0, one at >= 0.9999, otherwise linearly interpolated fraction with
 * legacy index rounding. No ordinate/output clamp, bounds check or state mutation. */
static double getArealSnowCover(const double* adc, double awesi) {
    if (awesi <= 0.0)
        return 0.0;
    if (awesi >= 0.9999)
        return 1.0;
    int m = static_cast<int>(awesi * 10.0 + 0.00001);
    double asc1 = adc[m];
    double asc2 = (m >= 9) ? 1.0 : adc[m + 1];
    return asc1 + (asc2 - asc1) / 0.1 * (awesi - 0.1 * static_cast<float>(m));
}

// ============================================================================
// Areal depletion with new-snow ADC transition — legacy getArealDepletion
// (snow.c:610), statement for statement. `wsnow` already carries this
// step's snowfall (snow_plowSnow ran first), which is why the new-snow
// branch subtracts it back out to find the pre-snow index.
// ============================================================================

/** @brief Update ordinary/new-snow depletion history and return current coverage.
 * @param[in,out] soa Qualified native arrays; changes awe/sba/sbws at ui.
 * @param ui Valid flat index with nonnegative SWE and physical SI/ADC data.
 * @param subarea Native code; plowable always full cover, pervious selects its curve,
 * other ordinary surface uses impervious curve.
 * @param snowfall Nonnegative ft/s already added to wsnow this interval.
 * @param dt Positive finite seconds.
 * @return Coverage fraction for valid qualified curves/history. Zero SI or SWE above
 * SI returns full cover; a new-snow event records a temporary transition and returns
 * full cover. No general finite/index/output clamp or water mutation. */
static double getArealDepletion(SnowSoA& soa, std::size_t ui, int subarea, double snowfall,
                                double dt) {
    // Plowable sub-area not subject to areal depletion.
    if (subarea == SNOW_PLOWABLE)
        return 1.0;

    const double si = soa.si[ui];

    // No depletion if depth zero or above SI.
    if (si == 0.0 || soa.wsnow[ui] >= si) {
        soa.awe[ui] = 1.0;
        return 1.0;
    }
    if (soa.wsnow[ui] == 0.0) {
        soa.awe[ui] = 1.0;
        return 0.0;
    }

    const double* adc = (subarea == SNOW_PERV) ? soa.adc_perv : soa.adc_imperv;

    // Case of new snowfall.
    if (snowfall > 0.0) {
        double awe = (soa.wsnow[ui] - snowfall * dt) / si;
        awe = std::max(awe, 0.0);
        double sba = getArealSnowCover(adc, awe);
        double sbws = awe + (0.75 * snowfall * dt) / si;
        sbws = std::min(sbws, 1.0);
        soa.awe[ui] = awe;
        soa.sba[ui] = sba;
        soa.sbws[ui] = sbws;
        return 1.0;
    }

    // Case of no new snow.
    const double awe = soa.awe[ui];
    const double sba = soa.sba[ui];
    const double sbws = soa.sbws[ui];
    const double awesi = soa.wsnow[ui] / si;
    double asc;
    if (awesi < soa.awe[ui]) {
        // relative snow depth is below start of new snow ADC
        soa.awe[ui] = 1.0;
        asc = getArealSnowCover(adc, awesi);
    } else if (awesi >= soa.sbws[ui]) {
        // relative snow depth is above end of new snow ADC
        asc = 1.0;
    } else {
        // relative snow depth is on new snow ADC
        asc = sba + (1.0 - sba) / (sbws - awe) * (awesi - awe);
    }
    return asc;
}

// ============================================================================
// Rain-on-snow melt rate — legacy getRainmelt (snow.c:775). Returns the raw
// value (it can be NEGATIVE below 32 F); the caller applies legacy's
// `rmelt > 0` test.
// ============================================================================

double DegreeDaySnow::rainMeltRate(double temp, double wind, double gamma, double ea,
                                   double rainfall) {
    rainfall = rainfall * 43200.0; // convert rain to in/hr
    if (rainfall > 0.02) {
        double uadj = 0.006 * wind;
        double t1 = temp - constants::F_AT_0C;
        double t2 = 7.5 * gamma * uadj;
        double t3 = 8.5 * uadj * (ea - 0.18);
        double smelt = t1 * (0.001167 + t2 + 0.007 * rainfall) + t3;
        return smelt / 43200.0;
    }
    return 0.0;
}

// ============================================================================
// Execute — scalar convenience overload (broadcast to all subcatchments)
// ============================================================================

void DegreeDaySnow::execute(SimulationContext& ctx, double dt, double temp, double wind,
                            double rainfall, double snowfall, double gamma, double ea) {
    perf::ProcessTimer process_timer(perf::ProcessPhase::subcatch_snow);
    int n = soa_.n_subcatch;
    if (n == 0)
        return;
    std::vector<double> rain(static_cast<std::size_t>(n), rainfall);
    std::vector<double> snow(static_cast<std::size_t>(n), snowfall);
    execute(ctx, dt, temp, wind, rain.data(), snow.data(), gamma, ea);
}

// ============================================================================
// Execute — legacy snow_getSnowMelt (snow.c:510) for every subcatchment,
// each snow sub-area in legacy's order and with legacy's arithmetic:
// getArealDepletion -> meltSnowpack (getRainmelt / degree-day /
// updateColdContent, reduceColdContent) -> routeSnowmelt. The result per
// surface is `imelt` = the liquid melt rate leaving the pack (legacy's
// `smelt + snowpack->imelt`, the second being the plowed/instant melt), and
// `asc`, from which the engine forms legacy's netPrecip.
// ============================================================================

namespace {

// legacy updateColdContent (snow.c:801)
/** @brief Advance antecedent temperature and equivalent cold-content storage.
 * @param[in,out] soa Qualified global tipm/rnm and local ATI/base/SWE/dhm/cold arrays.
 * @param ui Valid flat index.
 * @param temp Air Fahrenheit.
 * @param asc Physical snow-covered fraction [0,1].
 * @param snowfall Nonnegative snow ft/s; above 0.02 in/hr resets ATI to air temperature.
 * @param dt Finite positive seconds.
 * Otherwise adjusts ATI on the six-hour weighting timescale, caps it at base melt
 * temperature, and bounds cold content by available pack/sensible heat. Does not
 * validate parameters, alter water or advance an external clock. */
inline void updateColdContent(SnowSoA& soa, std::size_t ui, double temp, double asc,
                              double snowfall, double dt) {
    double ati = soa.ati[ui];
    double cc = soa.coldc[ui];
    // if snowing, ATI = snow (air) temperature
    if (snowfall * 43200.0 > 0.02)
        ati = temp;
    else {
        // convert ATI weighting factor from 6-hr to tStep time basis
        double tipm = 1.0 - std::pow(1.0 - soa.tipm, dt / (6.0 * 3600.0));
        ati += tipm * (temp - ati);
    }
    // ATI cannot exceed snow melt base temperature
    ati = std::min(ati, soa.tbase[ui]);
    // update cold content
    cc += soa.rnm * soa.dhm[ui] * (ati - temp) * dt * asc;
    cc = std::max(cc, 0.0);
    // maximum cold content based on assumed specific heat of snow
    double ccMax = soa.wsnow[ui] * 0.007 / 12.0 * (soa.tbase[ui] - ati);
    cc = std::min(cc, ccMax);
    soa.coldc[ui] = cc;
    soa.ati[ui] = ati;
}

// legacy reduceColdContent (snow.c:854)
/** @brief Spend positive melt potential on cold content before releasing melt.
 * @param[in,out] soa Qualified coldc array, changed at ui.
 * @param ui Valid flat index.
 * @param smelt Nonnegative finite melt potential ft/s.
 * @param ccFactor Finite nonnegative seconds-based cold/melt conversion; zero leaves
 * positive cold content intact and returns zero under normal valid state.
 * @return Remaining melt ft/s after equivalent cold demand, with updated coldc.
 * No index/finite validation; caller supplies physical nonnegative cold state. */
inline double reduceColdContent(SnowSoA& soa, std::size_t ui, double smelt, double ccFactor) {
    double cc = soa.coldc[ui];
    if (smelt * ccFactor > cc) {
        smelt -= cc / ccFactor;
        cc = 0.0;
    } else {
        cc -= smelt * ccFactor;
        smelt = 0.0;
    }
    soa.coldc[ui] = cc;
    return smelt;
}

// legacy meltSnowpack (snow.c:729)
/** @brief Select rain/degree-day melt or accumulate cold for one native pack.
 * @param[in,out] soa Qualified water/material/depletion and ATI/cold arrays.
 * @param ui Valid flat index.
 * @param temp Air Fahrenheit.
 * @param rmelt Raw rain-on-snow ft/s; positive takes priority over degree-day factor.
 * @param asc Snow-covered fraction [0,1].
 * @param snowfall Nonnegative snow ft/s, used in cold-history update.
 * @param dt Finite positive seconds.
 * @return Potential melt ft/s after coverage and cold demand; cold conditions return
 * zero. Updates coldc/ati but leaves actual solid/free-water routing to meltElement;
 * no validation, bounds check, accepted-store publication or rollback. */
inline double meltSnowpack(SnowSoA& soa, std::size_t ui, double temp, double rmelt, double asc,
                           double snowfall, double dt) {
    double smelt;
    if (rmelt > 0.0)
        smelt = rmelt;
    else if (temp >= soa.tbase[ui])
        smelt = soa.dhm[ui] * (temp - soa.tbase[ui]);
    else {
        updateColdContent(soa, ui, temp, asc, snowfall, dt);
        return 0.0;
    }
    // adjust snowmelt for area of snow cover
    smelt *= asc;
    // reduce cold content of melting pack
    double ccFactor = dt * soa.rnm * asc;
    smelt = reduceColdContent(soa, ui, smelt, ccFactor);
    soa.ati[ui] = soa.tbase[ui];
    return smelt;
}

} // namespace

namespace {
// The three native subareas have independent stores. Resolve the unchanged
// source ownership mask before entering this all-thin pack kernel.
template <bool TrackAge> void meltThinPack(SnowSoA& soa, std::size_t first, double dt) {
    auto* wsnow = soa.wsnow.data() + first;
    auto* free_water = soa.fw.data() + first;
    auto* cold = soa.coldc.data() + first;
    auto* coverage = soa.asc.data() + first;
    auto* melt = soa.imelt.data() + first;
    auto* age = soa.age.data();
    auto* out_age = soa.out_age.data();
    // SIMD requires OpenMP 4.0; classic MSVC /openmp only supports 2.0.
#if defined(_OPENMP) && _OPENMP >= 201307
#pragma omp simd simdlen(2)
#endif
    for (int i = 0; i < N_SUBAREAS; ++i) {
        double imelt = melt[i];
        imelt += (wsnow[i] + free_water[i]) / dt;
        if constexpr (TrackAge) {
            out_age[first + i] = age[first + i];
            age[first + i] = 0.0;
        }
        wsnow[i] = 0.0;
        free_water[i] = 0.0;
        cold[i] = 0.0;
        coverage[i] = 0.0;
        melt[i] = 0.0 + imelt;
        if constexpr (TrackAge)
            if (!(melt[i] > 0.0))
                out_age[first + i] = 0.0;
    }
}
} // namespace

void DegreeDaySnow::execute(SimulationContext& /*ctx*/, double dt, double temp, double wind,
                            const double* rainfall, const double* snowfall, double gamma,
                            double ea) {
    perf::ProcessTimer process_timer(perf::ProcessPhase::subcatch_snow);
    int n = soa_.n_subcatch;
    if (n == 0)
        return;

    for (int j = 0; j < n; ++j) {
        if (!soa_.enabled[j] || (j < int(soa_.external.size()) && soa_.external[j]))
            continue;
        auto uj = static_cast<std::size_t>(j);
        const double rain = rainfall[uj];
        const double snow = snowfall[uj];

        // compute snowmelt over entire subcatchment when rain falling
        const double rmelt = rainMeltRate(temp, wind, gamma, ea, rain);

        const auto first = static_cast<std::size_t>(j * N_SUBAREAS);
        if (soa_.wsnow[first] <= 0.001 / 12.0 && soa_.wsnow[first + 1] <= 0.001 / 12.0 &&
            soa_.wsnow[first + 2] <= 0.001 / 12.0) {
            if (soa_.track_age)
                meltThinPack<true>(soa_, first, dt);
            else
                meltThinPack<false>(soa_, first, dt);
            continue;
        }
        for (int i = SNOW_PLOWABLE; i <= SNOW_PERV; ++i) {
            auto ui = static_cast<std::size_t>(j * N_SUBAREAS + i);
            meltElement(ui, i, dt, temp, rain, snow, rmelt);
        }
    }
}

void DegreeDaySnow::meltElement(std::size_t ui, int i, double dt, double temp, double rain,
                                double snow, double rmelt) {
    double asc, smelt;
    // `imelt` holds the plowed melt from snow_plowSnow (legacy
    // snowpack->imelt); the instant melt of a thin pack adds to it.
    double imelt = soa_.imelt[ui];

    // completely melt pack if its depth is < 0.001 inch
    if (soa_.wsnow[ui] <= 0.001 / 12.0) {
        asc = 0.0;
        smelt = 0.0;
        imelt += (soa_.wsnow[ui] + soa_.fw[ui]) / dt;
        // S2b — the water leaves at the age the pack HAD.
        if (soa_.track_age) {
            soa_.out_age[ui] = soa_.age[ui];
            soa_.age[ui] = 0.0;
        }
        soa_.wsnow[ui] = 0.0;
        soa_.fw[ui] = 0.0;
        soa_.coldc[ui] = 0.0;
    }
    // otherwise compute areal depletion, find snow melt and route it
    // through pack (legacy routeSnowmelt, snow.c:883)
    else {
        asc = getArealDepletion(soa_, ui, i, snow, dt);
        smelt = meltSnowpack(soa_, ui, temp, rmelt, asc, snow, dt);

        double vmelt = smelt * dt;
        vmelt = std::min(vmelt, soa_.wsnow[ui]);
        soa_.wsnow[ui] -= vmelt;
        const double rain_on_snow = rain * dt * asc;
        // S2b — melt moves wsnow -> fw INSIDE the pool (no age
        // change); the rain arrives from outside and mixes against
        // the pool as it is when it lands.
        if (soa_.track_age && rain_on_snow > 0.0) {
            soa_.age[ui] =
                mixAge(soa_.wsnow[ui] + soa_.fw[ui], soa_.age[ui], rain_on_snow, soa_.precip_age);
        }
        soa_.fw[ui] += vmelt + rain_on_snow;
        vmelt = soa_.fw[ui] - soa_.fwfrac[ui] * soa_.wsnow[ui];
        vmelt = std::max(vmelt, 0.0);
        soa_.fw[ui] -= vmelt;
        smelt = vmelt / dt;
        // S2b — water draining out of a complete-mix pool leaves at
        // the pool's age.
        if (soa_.track_age)
            soa_.out_age[ui] = soa_.age[ui];
    }

    soa_.asc[ui] = asc;
    soa_.imelt[ui] = smelt + imelt;
    if (soa_.track_age && !(soa_.imelt[ui] > 0.0))
        soa_.out_age[ui] = 0.0;
}

void DegreeDaySnow::step(int e, const surface::SnowInputs& input, surface::SnowOutputs& output) {
    output = {};
    if (e < 0 || static_cast<std::size_t>(e) >= soa_.wsnow.size() || input.dt_s <= 0)
        return;
    const auto ui = static_cast<std::size_t>(e);
    const double dt = input.dt_s;
    const double rain = input.rain_m / ucf::FT_TO_M / dt;
    const double snow = input.snow_m / ucf::FT_TO_M / dt;
    const double temp = input.Ta_C * constants::F_PER_C + constants::F_AT_0C;
    const double wind = input.wind_ms / 0.44704;
    // Point-element accumulation: batch plowing remains the subcatchment
    // driver's responsibility. step() includes snowfall exactly once.
    soa_.imelt[ui] = 0.0;
    const double added = snow * dt;
    if (soa_.track_age) {
        const double have = soa_.wsnow[ui] + soa_.fw[ui];
        if (have > 0.0)
            soa_.age[ui] += dt;
        if (added > 0.0)
            soa_.age[ui] = mixAge(have, soa_.age[ui], added, soa_.precip_age);
    }
    soa_.wsnow[ui] += added;
    meltElement(ui, e % N_SUBAREAS, dt, temp, rain, snow,
                rainMeltRate(temp, wind, input.gamma, input.ea, rain));
    output.melt_m = soa_.imelt[ui] * dt * ucf::FT_TO_M;
    output.throughfall_m = input.rain_m * (1.0 - soa_.asc[ui]);
    output.swe_m = (soa_.wsnow[ui] + soa_.fw[ui]) * ucf::FT_TO_M;
    output.cover_frac = soa_.asc[ui];
}

void DegreeDaySnow::pack(int e, double* out) const {
    const std::vector<double>* fields[] = {&soa_.wsnow, &soa_.fw,    &soa_.coldc, &soa_.ati,
                                           &soa_.awe,   &soa_.imelt, &soa_.si,    &soa_.sba,
                                           &soa_.sbws,  &soa_.asc,   &soa_.age,   &soa_.out_age};
    for (int i = 0; i < stateSize(); ++i)
        out[i] = (*fields[i])[e];
}
void DegreeDaySnow::unpack(int e, const double* in) {
    std::vector<double>* fields[] = {&soa_.wsnow, &soa_.fw,    &soa_.coldc, &soa_.ati,
                                     &soa_.awe,   &soa_.imelt, &soa_.si,    &soa_.sba,
                                     &soa_.sbws,  &soa_.asc,   &soa_.age,   &soa_.out_age};
    for (int i = 0; i < stateSize(); ++i)
        (*fields[i])[e] = in[i];
}

// ============================================================================
// Seasonal melt coefficient interpolation
// (matching legacy snow.c snow_setMeltCoeffs)
// ============================================================================

void DegreeDaySnow::setMeltCoeffs(int day_of_year) {
    // Compute seasonal factor: -1.0 at winter solstice (Dec 21, day ~355),
    // +1.0 at summer solstice (Jun 21, day ~172).
    // season = sin(0.0172615 * (day - 81))   — legacy `climate.c:1176`.
    //
    // The constant is NOT a mis-divided year, and it was retracted from the
    // divergence register once that was checked. It gives a period of
    // exactly 364.000 days, and with the day-81 phase offset (the vernal
    // equinox) the sine peaks at day 172.000 — the summer solstice, June 21.
    // 364 = 4 x 91 is what makes the equinox-to-solstice quarter a whole
    // number of days. Substituting 2*pi/365 moves the seasonal melt peak to
    // day 172.25, off the solstice, and buys nothing.
    constexpr double kSeasonRad = 0.0172615; // rad/day; period 364.000 d
    double season = std::sin(kSeasonRad * (day_of_year - 81.0));
    soa_.season = season; // Store for reporting (matching legacy Snow.season)

    int total = soa_.n_subcatch * N_SUBAREAS;
    for (int i = 0; i < total; ++i) {
        auto ui = static_cast<std::size_t>(i);
        // dhm = 0.5 * (dhmax * (1 + season) + dhmin * (1 - season))
        // (matching legacy snow.c line 382-383)
        soa_.dhm[ui] = 0.5 * (soa_.dhmax[ui] * (1.0 + season) + soa_.dhmin[ui] * (1.0 - season));
    }
}

// ============================================================================
// Snow plowing — redistribute excess snow between subareas
// (matching legacy snow.c snow_plowSnow)
// ============================================================================

void DegreeDaySnow::plowSnow(SimulationContext& ctx, double dt, double snowfall) {
    int n = soa_.n_subcatch;
    if (n == 0)
        return;
    std::vector<double> snow(static_cast<std::size_t>(n), snowfall);
    plowSnow(ctx, dt, snow.data());
}

void DegreeDaySnow::plowSnow(SimulationContext& ctx, double dt, const double* snowfall) {
    int n = soa_.n_subcatch;
    if (n == 0)
        return;

    for (int j = 0; j < n; ++j) {
        if (!soa_.enabled[j] || (j < int(soa_.external.size()) && soa_.external[j]))
            continue;
        auto uj = static_cast<std::size_t>(j);

        // Add this subcatchment's snowfall to all subareas
        for (int k = SNOW_PLOWABLE; k <= SNOW_PERV; ++k) {
            auto idx = static_cast<std::size_t>(j * N_SUBAREAS + k);
            if (soa_.fArea[idx] > 0.0) {
                const double add = snowfall[uj] * dt;
                // S2b — age, THEN mix, and both before the store moves.
                //
                // This is the step's first snow call (SWMMEngine.cpp:1596
                // calls plowSnow immediately before execute, matching legacy
                // runoff.c:254), so it is where the pack ages. Ageing here
                // rather than in `execute` means new snow is mixed in at its
                // source age and is aged from the NEXT step, which is the
                // A3/A4 convention: arriving water is not older than the
                // instant it arrived.
                if (soa_.track_age) {
                    const double have = soa_.wsnow[idx] + soa_.fw[idx];
                    if (have > 0.0)
                        soa_.age[idx] += dt;
                    if (add > 0.0)
                        soa_.age[idx] = mixAge(have, soa_.age[idx], add, soa_.precip_age);
                }
                soa_.wsnow[idx] += add;
                soa_.imelt[idx] = 0.0;
            }
        }
    }

    // S2b — ageing is a SEPARATE PASS over every subcatchment, completed
    // before any plowing starts. Interleaving the two ages water twice when
    // it is plowed into a subcatchment the loop has not reached yet, and not
    // at all when it goes to one already passed: the answer then depends on
    // subcatchment ORDER, which nothing else in this model does. Measured on
    // the two-subcatchment transfer gate: age-volume gained exactly
    // `dt * moved`, 60 against a 40180 baseline.
    for (int j = 0; j < n; ++j) {
        if (!soa_.enabled[j] || (j < int(soa_.external.size()) && soa_.external[j]))
            continue;
        auto uj = static_cast<std::size_t>(j);

        // Check if plowable area has excess snow
        auto plow_idx = static_cast<std::size_t>(j * N_SUBAREAS + SNOW_PLOWABLE);
        if (soa_.fArea[plow_idx] <= 0.0)
            continue;
        // legacy snow.c:454: `if (wsnow >= weplow)` — an SDplow of 0 plows
        // every step (there was a `weplow <= 0` skip here).
        if (soa_.wsnow[plow_idx] < soa_.weplow[uj])
            continue;

        double exc = soa_.wsnow[plow_idx];
        auto sf = static_cast<std::size_t>(j * 5); // sfrac base index
        double sfracTotal = 0.0;
        // S2b — the donor's age, read ONCE before any transfer moves water.
        //
        // Every receiving surface below takes water from this same pool, so
        // they must all mix against the age the pool had at the start of the
        // transfer, not against a value that the previous transfer moved.
        // Plowing does not touch `fw`, and removing water from a complete-mix
        // pool at the pool's own age leaves that age unchanged — so the
        // plowable surface's own age needs no update here at all.
        const double donor_age = soa_.track_age ? soa_.age[plow_idx] : 0.0;

        // Plow out of system (sfrac[0])
        // Accumulate removed volume: depth (ft) * plowable area fraction * non-LID area (ft2)
        // Gap #60: exclude LID area from plow volume (matches legacy snow.c Build 5.2.0).
        if (soa_.sfrac[sf + 0] > 0.0) {
            double lid_ft2 = (uj < ctx.subcatches.total_lid_area_ft2.size())
                                 ? ctx.subcatches.total_lid_area_ft2[uj]
                                 : 0.0;
            // F9 — this read `* 43560.0` with the comment "acres -> ft2".
            // `subcatches.area` is in PROJECT land-area units, which are
            // acres only in US; in SI they are hectares, and the plough
            // volume came out **2.471x too small** — the identical defect
            // SWMMEngine.cpp's rainfall-volume site carries a comment about
            // having already fixed once.
            //
            // Fixed HERE, in the ledger round rather than its own, and the
            // reason is specific: `runoff_snowremov` had no writer until this
            // round, so this number reached nobody. Wiring it up is what
            // makes the error visible, and shipping a newly-visible wrong
            // number is worse than shipping no number at all.
            double area_ft2 =
                ctx.subcatches.area[uj] / ucf::UCF(ucf::LANDAREA, ctx.options) - lid_ft2;
            if (area_ft2 < 0.0)
                area_ft2 = 0.0;
            soa_.removed += soa_.sfrac[sf + 0] * exc * soa_.fArea[plow_idx] * area_ft2;
        }
        sfracTotal += soa_.sfrac[sf + 0];

        // Plow onto non-plowable impervious area (sfrac[1])
        auto imperv_idx = static_cast<std::size_t>(j * N_SUBAREAS + SNOW_IMPERV);
        if (soa_.fArea[imperv_idx] > 0.0) {
            double f = soa_.fArea[plow_idx] / soa_.fArea[imperv_idx];
            const double moved = soa_.sfrac[sf + 1] * exc * f;
            if (soa_.track_age && moved > 0.0) {
                soa_.age[imperv_idx] = mixAge(soa_.wsnow[imperv_idx] + soa_.fw[imperv_idx],
                                              soa_.age[imperv_idx], moved, donor_age);
            }
            soa_.wsnow[imperv_idx] += moved;
            sfracTotal += soa_.sfrac[sf + 1];
        }

        // Plow onto pervious area (sfrac[2])
        auto perv_idx = static_cast<std::size_t>(j * N_SUBAREAS + SNOW_PERV);
        if (soa_.fArea[perv_idx] > 0.0) {
            double f = soa_.fArea[plow_idx] / soa_.fArea[perv_idx];
            const double moved = soa_.sfrac[sf + 2] * exc * f;
            if (soa_.track_age && moved > 0.0) {
                soa_.age[perv_idx] = mixAge(soa_.wsnow[perv_idx] + soa_.fw[perv_idx],
                                            soa_.age[perv_idx], moved, donor_age);
            }
            soa_.wsnow[perv_idx] += moved;
            sfracTotal += soa_.sfrac[sf + 2];
        }

        // Convert to immediate melt (sfrac[3])
        if (dt > 0.0) {
            soa_.imelt[plow_idx] = soa_.sfrac[sf + 3] * exc / dt;
            // S2b — plough-melt leaves the pack at the pack's age. `execute`
            // runs next and will overwrite both `imelt` and `out_age` for
            // this surface (step 4 assigns `imelt`), so this write is not
            // what a caller reads; it is here so that the pair is never
            // inconsistent at any point in the step, which is the invariant
            // that makes the pair safe to read from anywhere later.
            if (soa_.track_age)
                soa_.out_age[plow_idx] = donor_age;
        }
        sfracTotal += soa_.sfrac[sf + 3];

        // Send to another subcatchment (sfrac[4])
        if (soa_.sfrac[sf + 4] > 0.0 && soa_.to_subcatch[uj] >= 0) {
            int m = soa_.to_subcatch[uj];
            if (m < n) {
                auto target_perv = static_cast<std::size_t>(m * N_SUBAREAS + SNOW_PERV);
                if (soa_.fArea[target_perv] > 0.0) {
                    double f = soa_.fArea[plow_idx] / soa_.fArea[target_perv];
                    // The snow moves as a depth, so the donor/receiver area ratio
                    // is part of the conversion for every receiver (#286; EPA
                    // SWMM 5.2.4 scales only by the subarea fractions, which
                    // creates or loses water when the two subcatchments differ
                    // in size).
                    {
                        const auto actualArea = [&](int sc) {
                            const double lid = sc < int(ctx.subcatches.total_lid_area_ft2.size())
                                                   ? ctx.subcatches.total_lid_area_ft2[sc]
                                                   : 0;
                            return std::max(0., ctx.subcatches.area[sc] /
                                                        ucf::UCF(ucf::LANDAREA, ctx.options) -
                                                    lid);
                        };
                        const double target_area = actualArea(m);
                        f *= target_area > 0 ? actualArea(j) / target_area : 0;
                    }
                    const double moved = soa_.sfrac[sf + 4] * exc * f;
                    // S2b — the CROSS-SUBCATCHMENT transfer, and the reason
                    // the age has to live in this solver. An update running
                    // after `execute` sees only that subcatchment `m` gained
                    // snow; it cannot know it came from `j`, nor at what age.
                    if (soa_.track_age && moved > 0.0) {
                        soa_.age[target_perv] =
                            mixAge(soa_.wsnow[target_perv] + soa_.fw[target_perv],
                                   soa_.age[target_perv], moved, donor_age);
                    }
                    if (soa_.external[m] && moved > 0 && exc > 0) {
                        const double cold = soa_.coldc[plow_idx] * soa_.sfrac[sf + 4];
                        soa_.ueb_transfer_energy[target_perv] -= cold * f * 333500 * .3048;
                        soa_.coldc[plow_idx] -= cold;
                    }
                    soa_.wsnow[target_perv] += moved;
                    if (f > 0)
                        sfracTotal += soa_.sfrac[sf + 4];
                }
            }
        }

        // Reduce plowable snow by total fraction plowed
        sfracTotal = std::min(sfracTotal, 1.0);
        soa_.wsnow[plow_idx] = exc * (1.0 - sfracTotal);
        // S2b — a surface plowed clean has no water, so it has no age.
        // Leaving the old value would let it survive as the mixing partner
        // for the next snowfall, which would make new snow arrive old.
        if (soa_.track_age && !(soa_.wsnow[plow_idx] + soa_.fw[plow_idx] > 0.0)) {
            soa_.age[plow_idx] = 0.0;
        }
    }
}

} // namespace snow
} // namespace openswmm

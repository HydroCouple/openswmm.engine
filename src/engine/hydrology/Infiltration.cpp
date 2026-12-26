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
#include "InfiltrationKernels.hpp"
#include "../core/Constants.hpp"
#include "../core/UnitConversion.hpp"
#include "../core/SimulationOptions.hpp"
#include <cmath>
#include <algorithm>

namespace openswmm {
namespace infil {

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
    return kernel::horton(state, precip, depth, dt);
}

// ============================================================================
// Modified Horton — linear decay: fp = f0 - kd * Fe
// Matching legacy infil.c modHorton_getInfil() exactly
// ============================================================================

double modHorton_getInfil(HortonState& state, double precip, double depth, double dt) {
    return kernel::modHorton(state, precip, depth, dt);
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

double grnampt_getInfil(GreenAmptState& state, double precip, double depth, double dt,
                        InfilModel model_type, double infil_factor, double recovery_factor) {
    return kernel::greenAmpt(state, precip, depth, dt, model_type, infil_factor, recovery_factor);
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
    return kernel::curveNumber(state, precip, depth, dt, recovery_factor);
}

// ============================================================================
// Constant rate — 2D only (plan §5.5.1); no legacy infil.c counterpart
// ============================================================================

double constant_getInfil(double rate_ftsec, double precip, double depth, double dt) {
    return kernel::constantRate(rate_ftsec, precip, depth, dt);
}

} // namespace infil
} // namespace openswmm

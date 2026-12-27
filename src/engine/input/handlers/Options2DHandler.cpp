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
 * @file      Options2DHandler.cpp
 * @brief     The [2D_OPTIONS] key table and line parser, built with or without the 2D module.
 *
 * @see Options2DHandler.hpp
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "Options2DHandler.hpp"
#include "Options2DTokens.hpp"

#include "../InputParseUtils.hpp"
#include "../../2d/data/Report2DVars.hpp"
#include "../../core/ErrorCodes.hpp"
#include "../../core/NodeCoupling2D.hpp"
#include "../../core/UnitConversion.hpp"

#include <cmath>
#include <span>
#include <string>
#include <vector>

namespace openswmm::twoD {

namespace {

using detail::iequals;
using detail::tryParseDouble;
using detail::tryParseInt;

/// Hard-error suffix for [2D_OPTIONS] keys retired with the CVODE/ARKODE
/// stack (D2, 2026-07-29).
const std::string RETIRED_SUFFIX =
    " was retired with the CVODE/ARKODE 2D solvers: the explicit "
    "local-inertial marcher is the only 2D integrator. Remove the line; "
    "marcher settings are MOMENTUM_EQUATION, THETA, CFL_NUMBER, LTS_TIERS, "
    "H_MOVE, FROUDE_MAX, RECONSTRUCTION_ORDER, MAX_TIMESTEP, COUPLING_AREA.";

/**
 * @brief Retired [2D_OPTIONS] material: warn-and-ignore when a warnings sink is available (the
 * file-load path — legacy models must still open), hard error otherwise (the programmatic set
 * path).
 *
 * @details Apply legacy-file warning or programmatic rejection policy for a retired option.
 * @param[in] what Human-readable retired key/value diagnostic context.
 * @param[in,out] warnings Optional borrowed output sink; nonnull appends formatted WARNING104.
 * @return Empty after warning when sink exists, otherwise owned hard-error text.
 * @note Does not change solver options or physics. Allocation can throw; caller serializes sink.
 */
std::string retiredOption(const std::string& what, std::vector<std::string>* warnings) {
    if (warnings) {
        warnings->push_back(openswmm::format_warning(openswmm::WARN_2D_OPTION_RETIRED, what));
        return {};
    }
    return what + RETIRED_SUFFIX;
}

/// A [2D_OPTIONS] value's error naming it with legacy's @p code (benchmarks #10 P9b): @p what
/// names the key and, where it helps, the values it takes.
std::string optionError(int code, const std::string& val, const std::string& what) {
    return input::token_error(code, val, "[2D_OPTIONS] " + what);
}

} // anonymous namespace

/**
 * @details Recognizes authoring
 * process/backend/momentum/closure/coupling/report/heat/infiltration policy; options carry their
 * documented SI solver units (s, m, m2/s, dimensionless coefficients).
 * REPORT_2D_VARIABLES/SPECIES consume all value tokens; most other keys use first value and
 * ignore surplus. Enum values/ranges are checked per key, but numeric parsing is not uniformly
 * finite: DISPERSION and report/infil duration explicitly enforce finiteness, while several
 * legacy scalars can retain NaN/Inf or unbounded values for later validation. A refused value
 * leaves its option as it was. A diagnostic names the refused token with legacy's code (205 key or
 * word, 211 number, 213 duration, 203 short row; benchmarks #10 P9b). Retired
 * keys/INTEGRATOR values append warning and return success only with a nonnull warning sink;
 * otherwise diagnostic failure. No physical owner rebuild or clock advance; allocations can
 * throw after partial options/warnings changes.
 */
std::string parse2DOptionsLine(const std::vector<std::string>& tokens, SolverOptions2D& opts,
                               std::vector<std::string>* warnings) {
    if (tokens.size() < 2)
        return input::token_error(ERR_ITEMS, "", "[2D_OPTIONS] expects PARAMETER VALUE");

    const auto& key = tokens[0];
    const auto& val = tokens[1];
    bool ok = false;

    // Surface wind stress (Chapter 9, section 9.2.5). Each key returns here.
    if (iequals(key, "WIND_STRESS")) {
        if (iequals(val, "YES") || iequals(val, "ON"))
            opts.wind_stress = true;
        else if (iequals(val, "NO") || iequals(val, "OFF"))
            opts.wind_stress = false;
        else
            return optionError(ERR_KEYWORD, val, "WIND_STRESS (YES|NO)");
        return {};
    }
    if (iequals(key, "WIND_SPEED_SERIES")) {
        opts.wind_speed_series = val;
        return {};
    }
    if (iequals(key, "WIND_DIRECTION_SERIES")) {
        opts.wind_direction_series = val;
        return {};
    }
    if (iequals(key, "WIND_DRAG")) {
        if (iequals(val, "WU1982") || iequals(val, "WU"))
            opts.wind_drag = WindDrag2D::WU1982;
        else if (iequals(val, "CONSTANT"))
            opts.wind_drag = WindDrag2D::CONSTANT;
        else
            return optionError(ERR_KEYWORD, val, "WIND_DRAG (WU1982|CONSTANT)");
        return {};
    }
    if (iequals(key, "WIND_SPEED_UNITS")) {
        static const struct {
            const char* name;
            double factor;
        } kUnits[] = {{"MPS", 1.0},
                      {"KNOTS", 1852.0 / 3600.0},
                      {"MPH", 0.44704},
                      {"FPS", ucf::FT_TO_M},
                      {"KPH", 1.0 / 3.6}};
        for (const auto& u : kUnits)
            if (iequals(val, u.name)) {
                opts.wind_speed_factor = u.factor;
                opts.wind_speed_units = u.name;
                return {};
            }
        return optionError(ERR_KEYWORD, val, "WIND_SPEED_UNITS (MPS|KNOTS|MPH|FPS|KPH)");
    }
    if (iequals(key, "WIND_CD") || iequals(key, "WIND_CD_MAX") || iequals(key, "WIND_MIN_DEPTH") ||
        iequals(key, "WIND_AIR_DENSITY") || iequals(key, "WIND_WATER_DENSITY")) {
        const double x = tryParseDouble(val, ok);
        const bool positive_only = iequals(key, "WIND_WATER_DENSITY");
        if (!ok || !std::isfinite(x) || x < 0.0 || (positive_only && x <= 0.0))
            return optionError(ERR_NUMBER, val, key + (positive_only ? " (> 0)" : " (>= 0)"));
        if (iequals(key, "WIND_CD"))
            opts.wind_cd = x;
        else if (iequals(key, "WIND_CD_MAX"))
            opts.wind_cd_max = x;
        else if (iequals(key, "WIND_MIN_DEPTH"))
            opts.wind_min_depth = x;
        else if (iequals(key, "WIND_AIR_DENSITY"))
            opts.wind_air_density = x;
        else
            opts.wind_water_density = x;
        return {};
    }

    if (iequals(key, "MAX_TIMESTEP")) {
        const double x = tryParseDouble(val, ok);
        if (!ok)
            return optionError(ERR_NUMBER, val, "MAX_TIMESTEP");
        opts.max_timestep = x;
    } else if (iequals(key, "DRY_DEPTH")) {
        const double x = tryParseDouble(val, ok);
        if (!ok)
            return optionError(ERR_NUMBER, val, "DRY_DEPTH");
        opts.dry_depth = x;
    } else if (iequals(key, "COUPLING_CD")) {
        const double x = tryParseDouble(val, ok);
        if (!ok)
            return optionError(ERR_NUMBER, val, "COUPLING_CD");
        opts.coupling_cd = x;
    } else if (iequals(key, "DISPERSION")) {
        // S2: isotropic species dispersion, m2/s. Refused negative, not
        // clamped (the 1D [TRANSPORT_OPTIONS] DISPERSION convention).
        const double x = tryParseDouble(val, ok);
        if (!ok || !std::isfinite(x) || x < 0.0)
            return optionError(ERR_NUMBER, val, "DISPERSION (m2/s, finite and >= 0)");
        opts.dispersion = x;
    } else if (iequals(key, "COUPLING_SYNC")) {
        const double x = tryParseDouble(val, ok);
        if (!ok || x < 0.0)
            return optionError(ERR_NUMBER, val, "COUPLING_SYNC (seconds, >= 0)");
        opts.coupling_sync = x;
    } else if (iequals(key, "LIMITER_EPSILON")) {
        const double x = tryParseDouble(val, ok);
        if (!ok)
            return optionError(ERR_NUMBER, val, "LIMITER_EPSILON");
        opts.limiter_epsilon = x;
    } else if (iequals(key, "FLUX_DH_EPS")) {
        const double x = tryParseDouble(val, ok);
        if (!ok)
            return optionError(ERR_NUMBER, val, "FLUX_DH_EPS");
        opts.flux_dh_eps = x;
    } else if (iequals(key, "CELL_CLOSURE")) {
        if (iequals(val, "FLAT"))
            opts.cell_closure = CellClosure2D::FLAT;
        else if (iequals(val, "VFR"))
            opts.cell_closure = CellClosure2D::VFR;
        else
            return optionError(ERR_KEYWORD, val, "CELL_CLOSURE (FLAT or VFR)");
    } else if (iequals(key, "FACE_RECONSTRUCTION")) {
        if (iequals(val, "MEAN"))
            opts.face_reconstruction = FaceDepth2D::MEAN;
        else if (iequals(val, "VFR_FACE"))
            opts.face_reconstruction = FaceDepth2D::VFR_FACE;
        else
            return optionError(ERR_KEYWORD, val, "FACE_RECONSTRUCTION (MEAN or VFR_FACE)");
    } else if (iequals(key, "VFR_MIN_WET_FRAC")) {
        const double frac = tryParseDouble(val, ok);
        if (!ok || frac <= 0.0 || frac > 0.5)
            return optionError(ERR_NUMBER, val, "VFR_MIN_WET_FRAC (expected (0, 0.5])");
        opts.vfr_min_wet_frac = frac;
    } else if (iequals(key, "RAINFALL_MODE")) {
        if (iequals(val, "NATURAL_NEIGHBOUR") || iequals(val, "NATURAL_NEIGHBOR"))
            opts.rainfall_mode = RainfallMode::NATURAL_NEIGHBOUR;
        else if (iequals(val, "NEAREST_NEIGHBOUR") || iequals(val, "NEAREST_NEIGHBOR"))
            opts.rainfall_mode = RainfallMode::NEAREST_NEIGHBOUR;
        else if (iequals(val, "SYSTEM"))
            opts.rainfall_mode = RainfallMode::SYSTEM;
        else if (iequals(val, "NONE"))
            opts.rainfall_mode = RainfallMode::NONE;
        else
            return optionError(
                ERR_KEYWORD, val,
                "RAINFALL_MODE (NATURAL_NEIGHBOUR, NEAREST_NEIGHBOUR, SYSTEM or NONE)");
    } else if (iequals(key, "REPORT_2D")) {
        if (iequals(val, "YES") || val == "1")
            opts.report_2d = true;
        else if (iequals(val, "NO") || val == "0")
            opts.report_2d = false;
        else
            return optionError(ERR_KEYWORD, val, "REPORT_2D (YES/NO)");
    } else if (iequals(key, "OUTPUT_FILE")) {
        // Stored as the raw token; resolved against the .inp directory in
        // SWMMEngine::open when the Default2DOutputPlugin is instantiated.
        opts.output_file = val;
    } else if (iequals(key, "INTEGRATOR")) {
        // The explicit marcher is the only integrator (D2 retirement,
        // 2026-07-29). EXPLICIT is accepted (and the default); the retired
        // CVODE/ARKODE selections warn on file load (the model opens and
        // runs the marcher — not silent, WARNING 104 names the substitution)
        // and hard-error on the programmatic set path. Any other word was
        // never an integrator: 205 (benchmarks #10 P9b).
        if (iequals(val, "CVODE") || iequals(val, "ARKODE"))
            return retiredOption("INTEGRATOR " + val, warnings);
        if (!iequals(val, "EXPLICIT"))
            return optionError(ERR_KEYWORD, val, "INTEGRATOR (EXPLICIT)");
    } else if (iequals(key, "MOMENTUM_EQUATION")) {
        if (iequals(val, "LOCAL_INERTIAL") || iequals(val, "LI"))
            opts.momentum = Momentum2D::LOCAL_INERTIAL;
        else if (iequals(val, "FULL_SWE") || iequals(val, "SWE") || iequals(val, "FULL"))
            opts.momentum = Momentum2D::FULL_SWE;
        else if (iequals(val, "DIFFUSIVE_WAVE") || iequals(val, "DW") || iequals(val, "DIFFUSIVE"))
            opts.momentum = Momentum2D::DIFFUSIVE_WAVE;
        else
            return optionError(
                ERR_KEYWORD, val,
                "MOMENTUM_EQUATION (expected LOCAL_INERTIAL|FULL_SWE|DIFFUSIVE_WAVE)");
    } else if (iequals(key, "CORIOLIS")) {
        if (iequals(val, "OFF"))
            opts.coriolis = Coriolis2D::OFF;
        else if (iequals(val, "LATITUDE"))
            opts.coriolis = Coriolis2D::LATITUDE;
        else if (iequals(val, "CONSTANT_F"))
            opts.coriolis = Coriolis2D::CONSTANT_F;
        else
            return optionError(ERR_KEYWORD, val, "CORIOLIS (OFF|LATITUDE|CONSTANT_F)");
    } else if (iequals(key, "CORIOLIS_LATITUDE") || iequals(key, "CORIOLIS_F") ||
               iequals(key, "SMAGORINSKY_CS") || iequals(key, "EDDY_VISCOSITY_BACKGROUND") ||
               iequals(key, "MIXING_LENGTH_COEFFICIENT")) {
        if (iequals(val, "UNSET") &&
            (iequals(key, "CORIOLIS_LATITUDE") || iequals(key, "CORIOLIS_F"))) {
            if (iequals(key, "CORIOLIS_LATITUDE"))
                opts.coriolis_latitude_set = false;
            else
                opts.coriolis_f_set = false;
            return {};
        }
        const double x = tryParseDouble(val, ok);
        if (!ok || !std::isfinite(x))
            return optionError(ERR_NUMBER, val, key + " (finite)");
        if (iequals(key, "CORIOLIS_LATITUDE")) {
            if (x < -90 || x > 90)
                return optionError(ERR_NUMBER, val,
                                   "CORIOLIS_LATITUDE (degrees north in [-90, 90])");
            opts.coriolis_latitude = x;
            opts.coriolis_latitude_set = true;
        } else if (iequals(key, "CORIOLIS_F")) {
            opts.coriolis_f = x;
            opts.coriolis_f_set = true;
        } else if (iequals(key, "SMAGORINSKY_CS")) {
            if (x < 0)
                return optionError(ERR_NUMBER, val, "SMAGORINSKY_CS (>= 0)");
            opts.smagorinsky_cs = x;
        } else if (iequals(key, "EDDY_VISCOSITY_BACKGROUND")) {
            if (x < 0)
                return optionError(ERR_NUMBER, val, "EDDY_VISCOSITY_BACKGROUND (>= 0)");
            opts.eddy_viscosity_background = x;
        } else {
            if (x < 0)
                return optionError(ERR_NUMBER, val, "MIXING_LENGTH_COEFFICIENT (>= 0)");
            opts.mixing_length_coefficient = x;
        }
    } else if (iequals(key, "TURBULENCE_MODEL")) {
        if (iequals(val, "NONE"))
            opts.turbulence = Turbulence2D::NONE;
        else if (iequals(val, "SMAGORINSKY"))
            opts.turbulence = Turbulence2D::SMAGORINSKY;
        else if (iequals(val, "MIXING_LENGTH"))
            opts.turbulence = Turbulence2D::MIXING_LENGTH;
        else
            return optionError(ERR_KEYWORD, val,
                               "TURBULENCE_MODEL (NONE|SMAGORINSKY|MIXING_LENGTH)");
    } else if (iequals(key, "FRONT_REBUILD")) {
        if (iequals(val, "AUTO"))
            opts.front_rebuild = -1;
        else if (iequals(val, "YES") || iequals(val, "ON"))
            opts.front_rebuild = 1;
        else if (iequals(val, "NO") || iequals(val, "OFF"))
            opts.front_rebuild = 0;
        else
            return optionError(ERR_KEYWORD, val, "FRONT_REBUILD (expected AUTO|YES|NO)");
    } else if (iequals(key, "INFIL_MEMORY")) {
        if (iequals(val, "OFFER"))
            opts.infil_memory = 0;
        else if (iequals(val, "APPLIED"))
            opts.infil_memory = 1;
        else
            return optionError(ERR_KEYWORD, val, "INFIL_MEMORY (expected OFFER|APPLIED)");
    } else if (iequals(key, "LAZY_SOURCE_LANDING")) {
        if (iequals(val, "STEP"))
            opts.lazy_source_landing = 0;
        else if (iequals(val, "REBUILD"))
            opts.lazy_source_landing = 1;
        else
            return optionError(ERR_KEYWORD, val, "LAZY_SOURCE_LANDING (expected STEP|REBUILD)");
    } else if (iequals(key, "RECONSTRUCTION_ORDER")) {
        const int k = tryParseInt(val, ok);
        if (!ok || (k != 1 && k != 2))
            return optionError(ERR_NUMBER, val, "RECONSTRUCTION_ORDER (expected 1|2)");
        opts.reconstruction_order = k;
    } else if (iequals(key, "ORDER2_TIME_SCHEME")) {
        if (iequals(val, "RK2"))
            opts.order2_time_scheme = 0;
        else if (iequals(val, "HANCOCK"))
            opts.order2_time_scheme = 1;
        else
            return "Unknown ORDER2_TIME_SCHEME: " + val + " (expected RK2|HANCOCK)";
    } else if (iequals(key, "ORDER2_STENCIL")) {
        if (iequals(val, "FACE"))
            opts.order2_stencil = 0;
        else if (iequals(val, "VERTEX"))
            opts.order2_stencil = 1;
        else
            return optionError(ERR_KEYWORD, val, "ORDER2_STENCIL (expected FACE|VERTEX)");
    } else if (iequals(key, "LTS_WINDOW_ALIGN")) {
        if (iequals(val, "YES") || iequals(val, "ON"))
            opts.lts_window_align = 1;
        else if (iequals(val, "NO") || iequals(val, "OFF"))
            opts.lts_window_align = 0;
        else
            return "Unknown LTS_WINDOW_ALIGN: " + val + " (expected NO|YES)";
    } else if (iequals(key, "FLUX_PRECISION")) {
        if (iequals(val, "DOUBLE"))
            opts.flux_precision = 0;
        else if (iequals(val, "SINGLE"))
            opts.flux_precision = 1;
        else
            return "Unknown FLUX_PRECISION: " + val + " (expected DOUBLE|SINGLE)";
    } else if (iequals(key, "AMR")) {
        if (iequals(val, "OFF"))
            opts.amr = 0;
        else if (iequals(val, "DYNAMIC"))
            opts.amr = 1;
        else
            return optionError(ERR_KEYWORD, val, "AMR (expected OFF|DYNAMIC)");
    } else if (iequals(key, "AMR_TERRAIN_TOL")) {
        const double x = tryParseDouble(val, ok);
        if (!ok || !std::isfinite(x) || x < 0.0)
            return optionError(ERR_NUMBER, val, "AMR_TERRAIN_TOL (expected meters >= 0)");
        opts.amr_terrain_tol = x;
    } else if (iequals(key, "AMR_TERRAIN_RATIO")) {
        const double x = tryParseDouble(val, ok);
        if (!ok || !std::isfinite(x) || x < 0.0)
            return optionError(ERR_NUMBER, val, "AMR_TERRAIN_RATIO (expected >= 0)");
        opts.amr_terrain_ratio = x;
    } else if (iequals(key, "AMR_SURFACE_TOL")) {
        const double x = tryParseDouble(val, ok);
        if (!ok || !std::isfinite(x) || x < 0.0)
            return optionError(ERR_NUMBER, val, "AMR_SURFACE_TOL (expected meters >= 0)");
        opts.amr_surface_tol = x;
    } else if (iequals(key, "AMR_INTERVAL")) {
        const int k = tryParseInt(val, ok);
        if (!ok || k < 1)
            return optionError(ERR_NUMBER, val, "AMR_INTERVAL (expected an integer >= 1)");
        opts.amr_interval = k;
    } else if (iequals(key, "AMR_MIN_LEVEL")) {
        const int k = tryParseInt(val, ok);
        if (!ok || k < 0)
            return optionError(ERR_NUMBER, val, "AMR_MIN_LEVEL (expected an integer >= 0)");
        opts.amr_min_level = k;
    } else if (iequals(key, "THETA")) {
        const double th = tryParseDouble(val, ok);
        if (!ok || !std::isfinite(th) || th <= 0.0 || th > 1.0)
            return optionError(ERR_NUMBER, val, "THETA (expected (0, 1])");
        opts.theta = th;
    } else if (iequals(key, "THETA_REFERENCE_STEP")) {
        const double step = tryParseDouble(val, ok);
        if (!ok || !std::isfinite(step) || step < 0.0)
            return optionError(ERR_NUMBER, val,
                               "THETA_REFERENCE_STEP (expected finite seconds >= 0)");
        opts.theta_reference_step = step;
    } else if (iequals(key, "CFL_NUMBER")) {
        const double c = tryParseDouble(val, ok);
        if (!ok || c <= 0.0 || c > 1.0)
            return optionError(ERR_NUMBER, val, "CFL_NUMBER (expected (0, 1])");
        opts.cfl_number = c;
    } else if (iequals(key, "H_MOVE")) {
        const double h = tryParseDouble(val, ok);
        if (!ok || h < 0.0)
            return optionError(ERR_NUMBER, val, "H_MOVE (expected metres >= 0)");
        opts.h_move = h;
    } else if (iequals(key, "LTS_TIERS")) {
        const int k = tryParseInt(val, ok);
        if (!ok || k < 1 || k > 8)
            return optionError(ERR_NUMBER, val, "LTS_TIERS (expected 1..8)");
        opts.lts_tiers = k;
    } else if (iequals(key, "FROUDE_MAX")) {
        const double f = tryParseDouble(val, ok);
        if (!ok || f <= 0.0)
            return optionError(ERR_NUMBER, val, "FROUDE_MAX (expected > 0)");
        opts.froude_max = f;
    } else if (iequals(key, "ADVECTION")) {
        // DEPRECATED (2026-09-06): the LI + staggered-advection experiment is
        // superseded by MOMENTUM_EQUATION FULL_SWE. Still honoured so an old
        // deck keeps its physics, but a file load names the replacement.
        if (warnings && (iequals(val, "YES") || iequals(val, "ON") || iequals(val, "TRUE")))
            warnings->push_back("[2D_OPTIONS] ADVECTION YES is deprecated — use "
                                "MOMENTUM_EQUATION FULL_SWE for a conservative convective "
                                "term with shock capturing.");
        if (iequals(val, "YES") || iequals(val, "ON") || iequals(val, "TRUE"))
            opts.advection = true;
        else if (iequals(val, "NO") || iequals(val, "OFF") || iequals(val, "FALSE"))
            opts.advection = false;
        else
            return optionError(ERR_KEYWORD, val, "ADVECTION (expected YES|NO)");
    } else if (iequals(key, "COUPLING_IN_FLOODING")) {
        if (iequals(val, "YES") || iequals(val, "TRUE"))
            opts.coupling_in_flooding = true;
        else if (iequals(val, "NO") || iequals(val, "FALSE"))
            opts.coupling_in_flooding = false;
        else
            return optionError(ERR_KEYWORD, val, "COUPLING_IN_FLOODING (expected YES|NO)");
    } else if (iequals(key, "COUPLING_LAW")) {
        if (iequals(val, "ORIFICE"))
            opts.coupling_law = CouplingLaw2D::ORIFICE;
        else if (iequals(val, "WEIR_ORIFICE"))
            opts.coupling_law = CouplingLaw2D::WEIR_ORIFICE;
        else
            return optionError(ERR_KEYWORD, val, "COUPLING_LAW (expected ORIFICE|WEIR_ORIFICE)");
    } else if (iequals(key, "COUPLING_HEAD")) {
        if (iequals(val, "CELL"))
            opts.coupling_head = CouplingHead2D::CELL;
        else if (iequals(val, "VERTEX"))
            opts.coupling_head = CouplingHead2D::VERTEX;
        else if (iequals(val, "STENCIL_WET_MEAN"))
            opts.coupling_head = CouplingHead2D::STENCIL_WET_MEAN;
        else
            return optionError(ERR_KEYWORD, val,
                               "COUPLING_HEAD (expected CELL|VERTEX|STENCIL_WET_MEAN)");
    } else if (iequals(key, "COUPLING_POND_MODE")) {
        if (iequals(val, "FOOTPRINT"))
            opts.coupling_pond_mode = CouplingPondMode2D::FOOTPRINT;
        else if (iequals(val, "CHAMBER"))
            opts.coupling_pond_mode = CouplingPondMode2D::CHAMBER;
        else if (iequals(val, "TRACKING"))
            opts.coupling_pond_mode = CouplingPondMode2D::TRACKING;
        else
            return optionError(ERR_KEYWORD, val,
                               "COUPLING_POND_MODE (expected FOOTPRINT|CHAMBER|TRACKING)");
    } else if (iequals(key, "COUPLING_POND_RELAX")) {
        const double v = tryParseDouble(val, ok);
        if (!ok || v < 0.0)
            return optionError(ERR_NUMBER, val, "COUPLING_POND_RELAX (expected seconds >= 0)");
        opts.coupling_pond_relax = v;
    } else if (iequals(key, "COUPLING_RIM_BAND")) {
        if (iequals(val, "DEFAULT")) {
            opts.coupling_rim_band = -1.0;
            return {};
        }
        const double v = tryParseDouble(val, ok);
        if (!ok || v < 0.0)
            return optionError(ERR_NUMBER, val, "COUPLING_RIM_BAND (expected metres >= 0)");
        opts.coupling_rim_band = v;
    } else if (iequals(key, "COUPLING_EQUALIZE")) {
        if (iequals(val, "YES"))
            opts.coupling_equalize = 1;
        else if (iequals(val, "NO"))
            opts.coupling_equalize = 0;
        else if (iequals(val, "DEFAULT"))
            opts.coupling_equalize = -1;
        else
            return optionError(ERR_KEYWORD, val, "COUPLING_EQUALIZE (expected YES|NO|DEFAULT)");
    } else if (iequals(key, "COUPLING_BLOWOUT_DURATION")) {
        double sec = 0.0;
        const std::string err =
            nodecoupling2d::parseValue(NodeCoupling2DKey::BLOWOUT_DURATION, val, sec);
        if (!err.empty()) // parseValue's text follows the code, as in [2D_NODE_COUPLING]
            return optionError(ERR_DATETIME, val, "COUPLING_" + err);
        opts.coupling_blowout_duration = sec;
    } else if (iequals(key, "COUPLING_COEFFS")) {
        double preset = 0.0;
        const std::string err = nodecoupling2d::parseValue(NodeCoupling2DKey::COEFFS, val, preset);
        if (!err.empty())
            return optionError(ERR_KEYWORD, val, "COUPLING_" + err);
        opts.coupling_coeffs = static_cast<int>(preset);
    } else if (iequals(key, "COUPLING_AREA")) {
        if (iequals(val, "AUTO"))
            opts.coupling_area_auto = true;
        else if (iequals(val, "DEFAULT"))
            opts.coupling_area_auto = false;
        else
            return optionError(ERR_KEYWORD, val, "COUPLING_AREA (expected AUTO|DEFAULT)");
    } else if (iequals(key, "BACKEND")) {
        // Same token set as [OPTIONS] FV_BACKEND; unknown tokens are rejected
        // so a typo surfaces as a failed set instead of a silent AUTO.
        if (iequals(val, "AUTO"))
            opts.backend = Backend2D::AUTO;
        else if (iequals(val, "CPU"))
            opts.backend = Backend2D::CPU;
        else if (iequals(val, "OMP"))
            opts.backend = Backend2D::OMP;
        else if (iequals(val, "CUDA"))
            opts.backend = Backend2D::CUDA;
        else if (iequals(val, "HIP"))
            opts.backend = Backend2D::HIP;
        else if (iequals(val, "SYCL"))
            opts.backend = Backend2D::SYCL;
        else if (iequals(val, "METAL"))
            opts.backend = Backend2D::METAL;
        else if (iequals(val, "WEBGPU"))
            opts.backend = Backend2D::WEBGPU;
        else
            return optionError(ERR_KEYWORD, val,
                               "BACKEND (expected AUTO|CPU|OMP|CUDA|HIP|SYCL|METAL|WEBGPU)");
    } else if (iequals(key, "OUTPUT_PRECISION")) {
        if (iequals(val, "FLOAT32") || iequals(val, "F32") || iequals(val, "SINGLE"))
            opts.output_precision = OutputPrecision2D::FLOAT32;
        else if (iequals(val, "FLOAT64") || iequals(val, "F64") || iequals(val, "DOUBLE"))
            opts.output_precision = OutputPrecision2D::FLOAT64;
        else
            return optionError(ERR_KEYWORD, val, "OUTPUT_PRECISION (expected FLOAT32|FLOAT64)");
    } else if (iequals(key, "OUTPUT_COMPRESSION")) {
        const int lvl = tryParseInt(val, ok);
        if (!ok || lvl < 0 || lvl > 9)
            return optionError(ERR_NUMBER, val, "OUTPUT_COMPRESSION (expected 0..9)");
        opts.output_compression = lvl;
    } else if (iequals(key, "REPORT_2D_VARIABLES")) {
        // The value may span several tokens on a file line
        // ("REPORT_2D_VARIABLES DEPTH VELOCITY") or arrive as one
        // space/comma-separated string from the C API; join then split.
        std::string joined;
        for (std::size_t i = 1; i < tokens.size(); ++i) {
            if (i > 1)
                joined += ' ';
            joined += tokens[i];
        }
        unsigned mask = 0;
        const std::string err = parseReport2DVars(joined, mask);
        if (!err.empty()) {
            // Name the first value token the list refuses.
            std::size_t bad = 1;
            for (unsigned m = 0;
                 bad + 1 < tokens.size() && parseReport2DVars(tokens[bad], m).empty();)
                ++bad;
            return optionError(ERR_KEYWORD, tokens[bad], err);
        }
        opts.report_2d_vars = mask;
    } else if (iequals(key, "REPORT_2D_SPECIES")) {
        std::string joined;
        for (std::size_t i = 1; i < tokens.size(); ++i) {
            if (i > 1)
                joined += ' ';
            joined += tokens[i];
        }
        opts.report_2d_species = report2d::parseSpecies(joined); // ALL → empty
    } else if (iequals(key, "REPORT_2D_STEP")) {
        // HH:MM:SS, HH:MM or plain seconds — the [OPTIONS] *_STEP spelling.
        const double sec = openswmm::input::parse_time_seconds(val);
        if (!openswmm::input::is_legacy_time(val) || !(sec >= 0.0) || !std::isfinite(sec))
            return optionError(ERR_DATETIME, val, "REPORT_2D_STEP (HH:MM:SS or seconds >= 0)");
        opts.report_2d_step = sec;
    } else if (iequals(key, "INFILTRATION")) {
        // E2 process enable. AUTO restores the pre-E2 rule (on iff rows).
        if (iequals(val, "YES") || iequals(val, "ON"))
            opts.infiltration = 1;
        else if (iequals(val, "NO") || iequals(val, "OFF"))
            opts.infiltration = 0;
        else if (iequals(val, "AUTO"))
            opts.infiltration = -1;
        else
            return optionError(ERR_KEYWORD, val, "INFILTRATION (expected YES|NO|AUTO)");
    } else if (iequals(key, "INFIL_STEP")) {
        // Alias of [2D_INFILTRATION_OPTIONS] INFIL_STEP; same duration grammar
        // as WET_STEP / DRY_STEP. 0 = unset.
        const double secs = openswmm::input::parse_time_seconds(val);
        if (!openswmm::input::is_legacy_time(val) || !(secs >= 0.0) || !std::isfinite(secs))
            return optionError(ERR_DATETIME, val, "INFIL_STEP (hh:mm:ss or seconds >= 0)");
        opts.infil_step = secs;
    } else if (iequals(key, "INFIL_DEFAULT_METHOD")) {
        static const char* kMethods[] = {
            "NONE",           "HORTON",       "MOD_HORTON", "GREEN_AMPT",
            "MOD_GREEN_AMPT", "CURVE_NUMBER", "CONSTANT",
        };
        bool known = false;
        for (const char* m : kMethods) {
            if (iequals(val, m)) {
                opts.infil_default_method = m;
                known = true;
                break;
            }
        }
        // Legacy [INFILTRATION] spellings of the same methods.
        if (!known && iequals(val, "MODIFIED_HORTON")) {
            opts.infil_default_method = "MOD_HORTON";
            known = true;
        }
        if (!known && iequals(val, "MODIFIED_GREEN_AMPT")) {
            opts.infil_default_method = "MOD_GREEN_AMPT";
            known = true;
        }
        if (!known && iequals(val, "CURVE_NUM")) {
            opts.infil_default_method = "CURVE_NUMBER";
            known = true;
        }
        if (!known)
            return optionError(ERR_KEYWORD, val,
                               "INFIL_DEFAULT_METHOD (expected NONE|HORTON|MOD_HORTON|GREEN_AMPT|"
                               "MOD_GREEN_AMPT|CURVE_NUMBER|CONSTANT)");
    } else if (iequals(key, "INFIL_DESTINATION")) {
        if (iequals(val, "LOST"))
            opts.infil_destination = "LOST";
        else if (iequals(val, "SUBCATCH_AQUIFER"))
            opts.infil_destination = "SUBCATCH_AQUIFER";
        else if (iequals(val, "AQUIFER_2D"))
            opts.infil_destination = "AQUIFER_2D";
        else
            return optionError(ERR_KEYWORD, val,
                               "INFIL_DESTINATION (expected LOST|SUBCATCH_AQUIFER|AQUIFER_2D)");
    } else if (iequals(key, "HEAT_MODEL")) {
        if (iequals(val, "COUPLED"))
            opts.coupled_heat = true;
        else if (iequals(val, "TRANSPORT_ONLY"))
            opts.coupled_heat = false;
        else
            return optionError(ERR_KEYWORD, val, "HEAT_MODEL (TRANSPORT_ONLY or COUPLED)");
        opts.heat_model_authored = true;
    } else if (iequals(key, "HEAT_SURFACE_EXCHANGE") || iequals(key, "HEAT_RADIATIVE_EXCHANGE")) {
        int mode = -1;
        if (iequals(val, "YES"))
            mode = 1;
        else if (iequals(val, "NO"))
            mode = 0;
        else if (!iequals(val, "AUTO"))
            return optionError(ERR_KEYWORD, val, key + " (AUTO, YES or NO)");
        (iequals(key, "HEAT_SURFACE_EXCHANGE") ? opts.heat_surface : opts.heat_radiative) = mode;
        (iequals(key, "HEAT_SURFACE_EXCHANGE") ? opts.heat_surface_authored
                                               : opts.heat_radiative_authored) = true;
    } else if (iequals(key, "BED_HEAT_MODEL")) {
        if (iequals(val, "NONE"))
            opts.bed_heat_model = 0;
        else if (iequals(val, "LOCAL_STORAGE"))
            opts.bed_heat_model = 1;
        else if (iequals(val, "GROUND_COLUMN"))
            opts.bed_heat_model = 2;
        else
            return optionError(ERR_KEYWORD, val,
                               "BED_HEAT_MODEL (NONE, LOCAL_STORAGE or GROUND_COLUMN)");
        opts.bed_heat_authored = true;
    } else if (iequals(key, "EVAPORATION")) {
        if (iequals(val, "YES") || iequals(val, "ON") || iequals(val, "FORCING"))
            opts.evaporation = 1;
        else if (iequals(val, "NO") || iequals(val, "OFF"))
            opts.evaporation = 0;
        else if (iequals(val, "CLIMATE"))
            opts.evaporation = 2;
        else
            return optionError(ERR_KEYWORD, val, "EVAPORATION (expected NO|YES|CLIMATE)");
    } else if (iequals(key, "TRANSPORT_POLLUTANTS") || iequals(key, "TRANSPORT_MSX") ||
               iequals(key, "TRANSPORT_AGE") || iequals(key, "TRANSPORT_TEMPERATURE")) {
        bool on = false;
        if (iequals(val, "YES") || iequals(val, "ON"))
            on = true;
        else if (iequals(val, "NO") || iequals(val, "OFF"))
            on = false;
        else
            return optionError(ERR_KEYWORD, val, key + " (expected YES|NO)");
        if (iequals(key, "TRANSPORT_POLLUTANTS"))
            opts.transport_pollutants = on;
        else if (iequals(key, "TRANSPORT_MSX"))
            opts.transport_msx = on;
        else if (iequals(key, "TRANSPORT_AGE"))
            opts.transport_age = on;
        else
            opts.transport_temperature = on;
    } else if (iequals(key, "GROUNDWATER")) {
        // Process enable for the integrated 2D subsurface (G1 kernel).
        // AUTO restores the pre-key rule (on iff [2D_AQUIFER*] rows).
        if (iequals(val, "ON") || iequals(val, "YES"))
            opts.groundwater = 1;
        else if (iequals(val, "OFF") || iequals(val, "NO"))
            opts.groundwater = 0;
        else if (iequals(val, "AUTO"))
            opts.groundwater = -1;
        else
            return optionError(ERR_KEYWORD, val, "GROUNDWATER (expected YES|NO|AUTO)");
    } else if (iequals(key, "GW_ET")) {
        static const char* kEt[] = {"AUTO", "NONE", "CAPILLARY_RISE", "BOUNDARY_ET", "BOTH"};
        bool known = false;
        for (const char* e : kEt)
            if (iequals(val, e)) {
                opts.gw_et = e;
                known = true;
                break;
            }
        if (!known)
            return optionError(ERR_KEYWORD, val,
                               "GW_ET (expected NONE|CAPILLARY_RISE|BOUNDARY_ET|BOTH)");
    } else if (is2DRetiredOptionKey(key)) {
        // These keys configured the deleted CVODE/ARKODE stack. On file load
        // they are ignored with a WARNING 104 (legacy models must still
        // open); on the programmatic set path they stay hard errors.
        return retiredOption(key, warnings);
    } else {
        return input::token_error(ERR_KEYWORD, key, "[2D_OPTIONS] key");
    }

    return {};
}

/**
 * @param[in] key Whole option key, byte case-insensitive.
 * @return True only for recognized retired CVODE/ARKODE keys; no warning or parse side effect.
 * @note Allocation-free lookup, no runtime validation or clock change.
 */
bool is2DRetiredOptionKey(const std::string& key) {
    static const char* kRetired[] = {
        "MIN_TIMESTEP",    "REL_TOLERANCE",     "ABS_TOLERANCE",   "MAX_CVODE_STEPS",
        "MAX_KRYLOV_DIM",  "LINEAR_SOLVER",     "PRECONDITIONER",  "JACOBIAN",
        "ATOL_AREA_REF",   "COUPLING_INTERVAL", "COUPLING_WINDOW", "ACTIVE_SET",
        "ACTIVE_SET_HALO", "MOMENTUM",
    };
    for (const char* k : kRetired) {
        if (iequals(key, k))
            return true;
    }
    return false;
}

/**
 * @param[in] key Whole current option key, byte case-insensitive.
 * @return True for recognized current 2D option key, excluding retired-key list.
 * @note Does not validate an option value or its runtime availability; no allocation/mutation.
 */
bool is2DOptionKey(const std::string& key) {
    for (const char* k : current2DOptionKeys()) {
        if (iequals(key, k))
            return true;
    }
    return false;
}

/**
 * @return Every current 2D option key in documentation order; process-owned, never empty.
 */
std::span<const char* const> current2DOptionKeys() {
    static const char* const kKeys[] = {
        "MAX_TIMESTEP",
        "DRY_DEPTH",
        "COUPLING_CD",
        "COUPLING_SYNC",
        "DISPERSION",
        "LIMITER_EPSILON",
        "FLUX_DH_EPS",
        "RAINFALL_MODE",
        "REPORT_2D",
        "CELL_CLOSURE",
        "FACE_RECONSTRUCTION",
        "VFR_MIN_WET_FRAC",
        "OUTPUT_FILE",
        "INTEGRATOR",
        "MOMENTUM_EQUATION",
        "CORIOLIS",
        "CORIOLIS_LATITUDE",
        "CORIOLIS_F",
        "WIND_STRESS",
        "WIND_SPEED_SERIES",
        "WIND_DIRECTION_SERIES",
        "WIND_SPEED_UNITS",
        "WIND_DRAG",
        "WIND_CD",
        "WIND_CD_MAX",
        "WIND_MIN_DEPTH",
        "WIND_AIR_DENSITY",
        "WIND_WATER_DENSITY",
        "TURBULENCE_MODEL",
        "SMAGORINSKY_CS",
        "EDDY_VISCOSITY_BACKGROUND",
        "MIXING_LENGTH_COEFFICIENT",
        "FLUX_PRECISION",
        "ORDER2_STENCIL",
        "RECONSTRUCTION_ORDER",
        "ORDER2_TIME_SCHEME",
        "LTS_WINDOW_ALIGN",
        "AMR",
        "AMR_TERRAIN_TOL",
        "AMR_TERRAIN_RATIO",
        "AMR_SURFACE_TOL",
        "AMR_INTERVAL",
        "AMR_MIN_LEVEL",
        "FRONT_REBUILD",
        "LAZY_SOURCE_LANDING",
        "INFIL_MEMORY",
        "THETA",
        "THETA_REFERENCE_STEP",
        "CFL_NUMBER",
        "H_MOVE",
        "LTS_TIERS",
        "FROUDE_MAX",
        "ADVECTION",
        "COUPLING_AREA",
        "COUPLING_IN_FLOODING",
        "COUPLING_LAW",
        "COUPLING_HEAD",
        "COUPLING_COEFFS",
        "COUPLING_POND_MODE",
        "COUPLING_POND_RELAX",
        "COUPLING_RIM_BAND",
        "COUPLING_EQUALIZE",
        "COUPLING_BLOWOUT_DURATION",
        "BACKEND",
        "OUTPUT_PRECISION",
        "OUTPUT_COMPRESSION",
        "REPORT_2D_VARIABLES",
        "REPORT_2D_SPECIES",
        "REPORT_2D_STEP",
        "INFILTRATION",
        "INFIL_STEP",
        "INFIL_DEFAULT_METHOD",
        "INFIL_DESTINATION",
        "EVAPORATION",
        "TRANSPORT_POLLUTANTS",
        "TRANSPORT_MSX",
        "TRANSPORT_AGE",
        "TRANSPORT_TEMPERATURE",
        "GROUNDWATER",
        "GW_ET",
        "HEAT_MODEL",
        "HEAT_SURFACE_EXCHANGE",
        "HEAT_RADIATIVE_EXCHANGE",
        "BED_HEAT_MODEL",
    };
    return kKeys;
}

/**
 * @brief Borrow canonical report-group keyword tokens in defined bit order.
 * @return Process-owned const vector from report2d::tokens; caller must not mutate. No model
 * effect; first construction may allocate, later reads require no owner synchronization.
 */
const std::vector<std::string>& report2DVarTokens() {
    return report2d::tokens();
}

/**
 * @brief Parse report-group keyword list/preset through the shared mask grammar.
 * @param[in] text Whole whitespace/comma-separated group list or DEFAULT|MINIMAL|ALL preset.
 * @param[out] mask Parsed bitmask on success; delegated parseMask failure contract applies.
 * @return Empty on success, otherwise unknown-token diagnostic; no model/options mutation.
 * @note Delegates canonical parser, may allocate; caller explicitly adopts successful mask.
 */
std::string parseReport2DVars(const std::string& text, unsigned& mask) {
    return report2d::parseMask(text, mask);
}

/**
 * @brief Format a report bitmask using canonical presets or ordered keyword list.
 * @param[in] mask Requested report-group bits.
 * @return Owned canonical preset/list string from formatMask. No model mutation, may allocate.
 */
std::string formatReport2DVars(unsigned mask) {
    return report2d::formatMask(mask);
}

} // namespace openswmm::twoD

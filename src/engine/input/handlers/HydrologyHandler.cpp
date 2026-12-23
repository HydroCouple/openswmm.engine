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
 * @file      HydrologyHandler.cpp
 * @brief     Section handlers for [EVAPORATION], [TEMPERATURE], [SNOWPACKS],
 *        [AQUIFERS], [GROUNDWATER], [GWF], [LID_CONTROLS], and [LID_USAGE].
 *
 * ### [EVAPORATION] format
 * ```
 * CONSTANT  0.0
 * MONTHLY   0.1  0.1  0.2  0.3  0.4  0.5  0.5  0.4  0.3  0.2  0.1  0.1
 * TIMESERIES  EvapTS
 * TEMPERATURE
 * FILE
 * RECOVERY  patternName
 * DRY_ONLY  NO
 * ```
 *
 * ### [TEMPERATURE] format
 * ```
 * TIMESERIES  TempTS
 * FILE  "filename"  StartDate
 * WINDSPEED  MONTHLY  1.0 1.0 ... (12 values)
 * WINDSPEED  FILE
 * HUMIDITY  [DEWPOINT]  value | MONTHLY h1 ... h12 | TIMESERIES name
 * SNOWMELT  divT  ATIwt  nrgRatio  lat  minMelt  maxMelt
 * ADC  IMPERVIOUS  frac1  frac2  ... frac10
 * ADC  PERVIOUS    frac1  frac2  ... frac10
 * ```
 *
 * ### [SNOWPACKS] format
 * ```
 * SP1  PLOWABLE    cmin cmax tbase fwfrac sd0 fw0 snn0
 * SP1  IMPERVIOUS  cmin cmax tbase fwfrac sd0 fw0 snn0
 * SP1  PERVIOUS    cmin cmax tbase fwfrac sd0 fw0 snn0
 * SP1  REMOVAL     dSnow fOut fImp fPerv fImelt fToSubcatch SubcatchName
 * ```
 *
 * ### [AQUIFERS] format
 * ```
 * Name  Por WP FC Ksat Kslope Tslope ETu ETs Seep Ebot Egw Umc [ETupat]
 * ```
 *
 * ### [GROUNDWATER] format
 * ```
 * Subcatch  Aquifer  Node  SurfEl  A1  B1  A2  B2  A3  Dsw  [Egwt  Ebot  Wgw  Umc]
 * ```
 *
 * ### [LID_CONTROLS] format (multi-line per LID)
 * ```
 * LID1  BC
 * LID1  SURFACE   ...
 * LID1  SOIL      ...
 * LID1  STORAGE   ...
 * LID1  DRAIN     ...
 * ```
 *
 * ### [LID_USAGE] format
 * ```
 * Subcatch LID Number Area Width InitSat FromImp ToPerv [RptFile] [DrainTo] [FromPerv]
 * ```
 *
 * @see Legacy reference: src/solver/input.c
 * @ingroup engine_input
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "HydrologyHandler.hpp"
#include <cmath>
#include <cstdlib>

#include "../Tokenizer.hpp"
#include "../../core/Constants.hpp"
#include "../../core/SimulationContext.hpp"
#include "../../data/SubcatchData.hpp"
#include "../../data/HydrologyData.hpp"
#include "../../hydrology/Groundwater.hpp"

#include "../InputParseUtils.hpp"

#include <charconv>
#include <string>
#include <algorithm>
#include <array>

namespace openswmm::input {

/**
 * @brief Extend snowpack parameter columns through a registered index.
 *
 * Zero-fills new plowable/impervious/pervious/removal arrays and empty removal target names; does
 * not grow names, runtime snow or configuration overrides. Allocation can interrupt independent
 * resizes without rollback.
 *
 * @param[in,out] sp Owned store whose existing column prefixes are preserved.
 * @param[in] idx Nonnegative registered row index <INT_MAX, so idx+1 fits.
 */
static void ensure_snowpack_capacity(SnowpackStore& sp, int idx) {
    const auto n = static_cast<std::size_t>(idx + 1);
    if (sp.plowable.size() < n)
        sp.plowable.resize(n, {0, 0, 0, 0, 0, 0, 0});
    if (sp.impervious.size() < n)
        sp.impervious.resize(n, {0, 0, 0, 0, 0, 0, 0});
    if (sp.pervious.size() < n)
        sp.pervious.resize(n, {0, 0, 0, 0, 0, 0, 0});
    if (sp.removal.size() < n)
        sp.removal.resize(n, {0, 0, 0, 0, 0, 0});
    if (sp.removal_subcatch.size() < n)
        sp.removal_subcatch.resize(n, std::string{});
}

/**
 * @brief Extend aquifer parameter columns through a registered index.
 *
 * Extends numeric columns with aquifer authoring defaults and empty evaporation-pattern names; does
 * not grow names or model/runtime aquifer state. Allocation can interrupt independent resizes
 * without rollback.
 *
 * @param[in,out] aq Owned store whose existing column prefixes are preserved.
 * @param[in] idx Nonnegative registered row index <INT_MAX, so idx+1 fits.
 */
static void ensure_aquifer_capacity(AquiferStore& aq, int idx) {
    const auto n = static_cast<std::size_t>(idx + 1);
    auto grow = [&](auto& vec, auto def) {
        if (vec.size() < n)
            vec.resize(n, def);
    };
    grow(aq.porosity, 0.5);
    grow(aq.wilting_point, 0.15);
    grow(aq.field_capacity, 0.30);
    grow(aq.conductivity, 0.1);
    grow(aq.conduct_slope, 10.0);
    grow(aq.tension_slope, 15.0);
    grow(aq.upper_evap, 0.35);
    grow(aq.lower_evap, 14.0);
    grow(aq.lower_loss, 0.002);
    grow(aq.bottom_elev, 0.0);
    grow(aq.water_table_elev, 0.0);
    grow(aq.upper_moist, 0.30);
    grow(aq.upper_evap_pat, std::string{});
}

/**
 * @brief Extend LID-control parameter columns through a registered index.
 *
 * Extends zeroed conventional layers, empty NODE layer lists/type tokens; removal/name columns are
 * sized elsewhere. Allocation can interrupt independent resizes without rollback.
 *
 * @param[in,out] lc Owned store whose existing column prefixes are preserved.
 * @param[in] idx Nonnegative registered row index <INT_MAX, so idx+1 fits.
 */
static void ensure_lid_capacity(LidControlStore& lc, int idx) {
    const auto n = static_cast<std::size_t>(idx + 1);
    if (lc.node_layers.size() < n)
        lc.node_layers.resize(n);
    if (lc.lid_type.size() < n)
        lc.lid_type.resize(n, std::string{});
    if (lc.surface.size() < n)
        lc.surface.resize(n, {0, 0, 0, 0, 0});
    if (lc.soil.size() < n)
        lc.soil.resize(n, {0, 0, 0, 0, 0, 0, 0});
    if (lc.pavement.size() < n)
        lc.pavement.resize(n);
    if (lc.storage.size() < n)
        lc.storage.resize(n);
    if (lc.drain.size() < n)
        lc.drain.resize(n, {0, 0, 0, 0, 0, 0});
    if (lc.drainmat.size() < n)
        lc.drainmat.resize(n, {0, 0, 0});
}

/**
 * @brief Extend authored subcatchment groundwater columns through a registered index.
 *
 * Defaults unresolved aquifer/node, zero coefficients and constants::MISSING optional overrides.
 * Does not grow base catchment, names or solver zone state; allocation can leave partially extended
 * columns.
 *
 * @param[in,out] ctx Context whose groundwater reference/parameter columns receive defaults.
 * @param[in] idx Nonnegative registered subcatchment index <INT_MAX.
 */
static void ensure_subcatch_gw_capacity(SimulationContext& ctx, int idx) {
    const auto n = static_cast<std::size_t>(idx + 1);
    auto grow = [&](auto& vec, auto def) {
        if (vec.size() < n)
            vec.resize(n, def);
    };
    grow(ctx.subcatches.gw_aquifer, -1);
    grow(ctx.subcatches.gw_node, -1);
    grow(ctx.subcatches.gw_surf_elev, 0.0);
    grow(ctx.subcatches.gw_a1, 0.0);
    grow(ctx.subcatches.gw_b1, 0.0);
    grow(ctx.subcatches.gw_a2, 0.0);
    grow(ctx.subcatches.gw_b2, 0.0);
    grow(ctx.subcatches.gw_a3, 0.0);
    grow(ctx.subcatches.gw_tw, 0.0);
    grow(ctx.subcatches.gw_hstar, constants::MISSING);
    grow(ctx.subcatches.gw_bot_elev, constants::MISSING);
    grow(ctx.subcatches.gw_wt_elev, constants::MISSING);
    grow(ctx.subcatches.gw_upper_moist, constants::MISSING);
}

// ============================================================================
// handle_evaporation()
// ============================================================================

/**
 * @brief Update evaporation source/options, monthly values and recovery flags.
 *
 * Recognizes CONSTANT/MONTHLY/TIMESERIES/TEMPERATURE/FILE/RECOVERY/DRY_ONLY; missing required
 * tokens and unknown keys skip. Constant/monthly rates stay project evaporation units (in/day or
 * mm/day), FILE may store twelve pan factors, names defer. Does not load climate/table files,
 * resolve patterns, validate full numeric ranges or compute PET.
 *
 * @param[in,out] ctx Context receiving authored hydrology configuration/deferred references/errors;
 *     caller serializes parsing with coherent current stores.
 * @param[in] lines Borrowed section data rows, tokenized/copied synchronously; units remain project
 *     authoring units except the stated conversions.
 */
void handle_evaporation(SimulationContext& ctx, const std::vector<std::string>& lines) {
    // Legacy EvapTypeWords, in legacy order; climate_readEvapParams reads them with findmatch.
    static constexpr std::string_view kEvapWords[] = {
        "CONSTANT", "MONTHLY", "TIMESERIES", "TEMPERATURE", "FILE", "RECOVERY", "DRY_ONLY"};
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;

        const int k = legacy_findmatch(tok[0], kEvapWords);
        if (k < 0) {
            ctx.errors.push_back(format_error(ERR_KEYWORD, tok[0]));
            continue;
        }
        const std::string_view key = kEvapWords[k];

        // Legacy refuses a row with no value but TEMPERATURE, even a bare FILE (climate.c:684);
        // twelve monthly values or pan coefficients are ERROR 203 when fewer, ERROR 211 when one
        // is not a number. A series or pattern name never defined is ERROR 209, found when every
        // section is read (PostParseResolver).
        if (key != "TEMPERATURE" && tok.size() < 2) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }
        if ((key == "MONTHLY" || key == "FILE") && tok.size() < 13) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }
        if ((key == "CONSTANT" && !numbers_ok(ctx.errors, tok, {1})) ||
            ((key == "MONTHLY" || key == "FILE") &&
             !numbers_ok(ctx.errors, tok, {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12})))
            continue;

        if (key == "CONSTANT") {
            ctx.options.evap_type = 0;
            double val = to_double(tok[1]);
            for (int i = 0; i < 12; ++i)
                ctx.options.evap_values[i] = val;
        } else if (key == "MONTHLY") {
            ctx.options.evap_type = 1;
            for (int i = 0; i < 12; ++i)
                ctx.options.evap_values[i] = to_double(tok[1 + i]);
        } else if (key == "TIMESERIES") {
            ctx.options.evap_type = 2;
            ctx.options.evap_ts_name = tok[1];
        } else if (key == "TEMPERATURE") {
            ctx.options.evap_type = 3;
        } else if (key == "FILE") {
            ctx.options.evap_type = 4;
            // Pan coefficients: FILE pc1 pc2 ... pc12
            for (int i = 0; i < 12; ++i)
                ctx.options.pan_coeff[i] = to_double(tok[static_cast<std::size_t>(1 + i)]);
        } else if (key == "RECOVERY") {
            ctx.options.evap_recovery_pat = tok[1];
        } else if (key == "DRY_ONLY") {
            // Legacy compares whole words here (strcomp), so NOZ is ERROR 205.
            if (legacy_strcomp(tok[1], "NO"))
                ctx.options.evap_dry_only = false;
            else if (legacy_strcomp(tok[1], "YES"))
                ctx.options.evap_dry_only = true;
            else
                ctx.errors.push_back(format_error(ERR_KEYWORD, tok[1]));
        }
    }
}

// ============================================================================
// handle_temperature()
// ============================================================================

/**
 * @brief Update climate/snow forcing source and environmental authoring options.
 *
 * Parses temperature series/file (optional OADate filter and C10/C/F units), monthly/file wind,
 * humidity/dewpoint constant/monthly/series, legacy SNOWMELT/ADC and delegated snow
 * SITE/model/step/met/radiation keys. Snow helper/date refusals append errors; most other numeric
 * reads are permissive. Snow elevation/temperature and meteorology retain project units, DTLong
 * minutes. Does not load files, resolve names, apply climate adjustments or advance weather state.
 *
 * @param[in,out] ctx Context receiving authored hydrology configuration/deferred references/errors;
 *     caller serializes parsing with coherent current stores.
 * @param[in] lines Borrowed section data rows, tokenized/copied synchronously; units remain project
 *     authoring units except the stated conversions.
 */
void handle_temperature(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;

        // This engine's own keys are taken as written (SNOWMELT_MODEL begins with the legacy
        // SNOWMELT); any other key is read as legacy climate_readParams reads TempKeyWords,
        // with findmatch, and is ERROR 205 when it begins with none of them.
        static constexpr std::string_view kTempWords[] = {"TIMESERIES", "FILE", "WINDSPEED",
                                                          "SNOWMELT", "ADC"};
        std::string key = Tokenizer::to_upper(tok[0]);
        const bool own_key = key == "SITE" || key == "SNOWMELT_MODEL" || key == "SNOW_STEP" ||
                             key == "MET_FILE" || key == "SHORTWAVE" || key == "LONGWAVE" ||
                             key == "HUMIDITY";
        if (!own_key) {
            const int k = legacy_findmatch(tok[0], kTempWords);
            if (k < 0) {
                ctx.errors.push_back(format_error(ERR_KEYWORD, tok[0]));
                continue;
            }
            key = kTempWords[k];
        }

        if (key == "SITE" || key == "SNOWMELT_MODEL" || key == "SNOW_STEP" || key == "MET_FILE" ||
            key == "SHORTWAVE" || key == "LONGWAVE") {
            const auto error = surface::setSnowTemperature(ctx.snowpacks.config, tok);
            if (!error.empty())
                ctx.errors.push_back(section_error("TEMPERATURE", error));
            continue;
        }

        // Legacy climate_readParams: each key's items (203), then its values (211). A series
        // never defined is ERROR 209, found when every section is read (PostParseResolver).
        const std::size_t items = key == "TIMESERIES" || key == "FILE" ? 2
                                  : key == "SNOWMELT"                  ? 7
                                  : key == "ADC"                       ? 12
                                                                       : 0;
        if (tok.size() < items) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }
        if (key == "SNOWMELT" && !numbers_ok(ctx.errors, tok, {1, 2, 3, 4, 5, 6}))
            continue;

        if (key == "TIMESERIES") {
            ctx.options.temp_source = 1;
            ctx.options.temp_ts_name = tok[1];
        } else if (key == "FILE") {
            ctx.options.temp_source = 2;
            ctx.options.temp_file = tok[1];
            // Optional start date (legacy climate.c:565-570): a token whose
            // FIRST character is `*` means none; anything else must be a date
            // or it is ERROR 213. It was read with to_double, which stops at
            // the first '/', so every date became 1.0.
            ctx.options.temp_file_start = 0.0;
            if (tok.size() >= 3 && !tok[2].empty() && tok[2][0] != '*') {
                const double start = parse_date(tok[2]);
                if (start > 0.0)
                    ctx.options.temp_file_start = start;
                else
                    ctx.errors.push_back(format_error(ERR_DATETIME, tok[2]));
            }
            // Optional climate-file temperature units keyword (legacy tok[3]):
            //   C10 = tenths degC, C = degC, F = degF.
            // Legacy reads it with findmatch over {C10, C, F}: ERROR 205 otherwise.
            if (tok.size() >= 4) {
                const int units = legacy_findmatch(tok[3], {"C10", "C", "F"});
                if (units < 0) {
                    ctx.errors.push_back(format_error(ERR_KEYWORD, tok[3]));
                    continue;
                }
                ctx.options.temp_units = units;
            }
        } else if (key == "WINDSPEED" && tok.size() >= 2) {
            // Legacy: FILE compared as a whole word (strcomp); any other word is the monthly
            // form, whose word legacy does not check, and which needs twelve values.
            if (legacy_strcomp(tok[1], "FILE")) {
                ctx.options.wind_type = 1;
            } else if (tok.size() < 14) {
                ctx.errors.push_back(format_error(ERR_ITEMS, tok[0]));
            } else if (numbers_ok(ctx.errors, tok, {2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13})) {
                ctx.options.wind_type = 0;
                for (int i = 0; i < 12; ++i)
                    ctx.options.wind_speed[i] = to_double(tok[2 + i]);
            }
        }
        // H2: relative humidity, % — the met input SurfaceExchange needs and
        // the first thing ever to write ClimateState::humidity, which has
        // carried a 50 % default with no writer. Forms:
        //   HUMIDITY [DEWPOINT] <value>
        //   HUMIDITY [DEWPOINT] MONTHLY h1 ... h12
        //   HUMIDITY [DEWPOINT] TIMESERIES <name>
        // A bare value is CONSTANT and fills all twelve months. DEWPOINT
        // stores dew-point temperature (project temperature units) that the
        // engine converts to RH each step.
        else if (key == "HUMIDITY" && tok.size() >= 2) {
            std::size_t p = 1;
            ctx.options.humidity_var = 0;
            if (Tokenizer::to_upper(tok[p]) == "DEWPOINT") {
                ctx.options.humidity_var = 1;
                ++p;
            }
            if (p >= tok.size())
                continue;
            const std::string htype = Tokenizer::to_upper(tok[p]);
            if (htype == "MONTHLY" && tok.size() >= p + 13) {
                ctx.options.humidity_type = 1;
                for (int i = 0; i < 12; ++i)
                    ctx.options.humidity[i] = to_double(tok[p + 1 + static_cast<std::size_t>(i)]);
            } else if (htype == "TIMESERIES" && tok.size() >= p + 2) {
                ctx.options.humidity_type = 2;
                ctx.options.humidity_ts_name = tok[p + 1];
            } else if (htype != "MONTHLY" && htype != "TIMESERIES") {
                ctx.options.humidity_type = 0;
                const double h = to_double(tok[p]);
                for (int i = 0; i < 12; ++i)
                    ctx.options.humidity[i] = h;
            }
        } else if (key == "SNOWMELT") {
            // Legacy [TEMPERATURE] SNOWMELT line (climate.c case 3):
            //   SNOWMELT Stemp ATIwt RNM Elev Lat DTLong
            // Stemp and Elev stay in the deck's units here (degC / m on an
            // SI deck) and are converted at init like legacy's.
            // A previous reading took a 7-token line as a v6-only
            // "divT ATIwt nrgRatio lat minMelt maxMelt" form, so every
            // standard deck had its elevation read as the latitude and no
            // elevation at all (psychrometric constant at sea level).
            // Tokens 7-8, when present, are the v6-only minMelt/maxMelt
            // (unused by the solver; legacy ignores extra tokens).
            ctx.options.snow_divt = to_double(tok[1]);
            ctx.options.snow_ati_wt = to_double(tok[2]);
            ctx.options.snow_nrg_ratio = to_double(tok[3]);
            ctx.options.snow_elev = to_double(tok[4]);
            ctx.options.snow_lat = to_double(tok[5]);
            // tok[6] = longitude/solar-time correction (minutes); stored
            // verbatim and converted to hours at init (legacy climate.c).
            ctx.options.snow_dtlong = to_double(tok[6]);
            if (tok.size() >= 9) {
                ctx.options.snow_min_melt = to_double(tok[7]);
                ctx.options.snow_max_melt = to_double(tok[8]);
            }
        } else if (key == "ADC") {
            // Legacy match()es IMPERV, then PERV (ERROR 205 otherwise), then reads ten fractions
            // of 0 to 1 (ERROR 211 otherwise).
            double* adc = legacy_match(tok[1], "IMPERV") ? ctx.options.adc_imperv
                          : legacy_match(tok[1], "PERV") ? ctx.options.adc_perv
                                                         : nullptr;
            if (adc == nullptr) {
                ctx.errors.push_back(format_error(ERR_KEYWORD, tok[1]));
                continue;
            }
            if (!values_ok(ctx.errors, tok, {2, 3, 4, 5, 6, 7, 8, 9, 10, 11},
                           [](double x) { return x >= 0.0 && x <= 1.0; }))
                continue;
            for (int i = 0; i < 10; ++i)
                adc[i] = to_double(tok[2 + i]);
        }
    }
}

// ============================================================================
// handle_snowpacks()
// ============================================================================

/**
 * @brief Merge snowpack surface/removal rows or delegate UEB authoring.
 *
 * Reuses existing pack name or appends one, ensuring conventional parameter columns even for UEB.
 * Seven surface values and six removal values remain authored units, optional removal target name
 * retained. UEB helper refusal appends contextual error; unknown/short surface records otherwise
 * leave a registered default pack. No runtime state initialization, unit conversion or full
 * snowpack validation.
 *
 * @param[in,out] ctx Context receiving authored hydrology configuration/deferred references/errors;
 *     caller serializes parsing with coherent current stores.
 * @param[in] lines Borrowed section data rows, tokenized/copied synchronously; units remain project
 *     authoring units except the stated conversions.
 */
void handle_snowpacks(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;

        const std::string& name = tok[0];
        int idx = ctx.snowpack_names.find(name);
        if (idx < 0) {
            idx = ctx.snowpack_names.add(name);
            ctx.snowpacks.names.push_back(name);
        }

        ensure_snowpack_capacity(ctx.snowpacks, idx);

        // Legacy snow_readMeltParams wants 8 items before it reads the keyword (ERROR 203).
        if (tok.size() < 8 && (tok.size() < 2 || Tokenizer::to_upper(tok[1]) != "UEB")) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }

        // UEB is this engine's own, taken as written; otherwise legacy snow_readMeltParams reads
        // SnowmeltWords {PLOWABLE, IMPERV, PERV, REMOVAL} with findmatch, ERROR 205 when none
        // matches.
        static constexpr std::string_view kSnowWords[] = {"PLOWABLE", "IMPERV", "PERV", "REMOVAL"};
        static constexpr std::string_view kSnowSurfaces[] = {"PLOWABLE", "IMPERVIOUS", "PERVIOUS",
                                                             "REMOVAL"};
        std::string_view surface = "UEB";
        if (Tokenizer::to_upper(tok[1]) != "UEB") {
            const int k = legacy_findmatch(tok[1], kSnowWords);
            if (k < 0) {
                ctx.errors.push_back(format_error(ERR_KEYWORD, tok[1]));
                continue;
            }
            surface = kSnowSurfaces[k];
        }

        if (surface == "UEB") {
            const auto error = openswmm::surface::setSnowpackUeb(
                ctx.snowpacks.config, idx, std::vector<std::string>(tok.begin() + 2, tok.end()));
            if (!error.empty())
                ctx.errors.push_back(is_coded_error(error) ? error
                                                           : "[SNOWPACKS] " + name + ": " + error);
            continue;
        }

        // Then seven values for a surface, six for REMOVAL (ERROR 203 when fewer, 211 when one
        // is not a number). A REMOVAL row's subcatchment never defined is ERROR 209, found when
        // every section is read (PostParseResolver).
        if (surface != "REMOVAL" && tok.size() < 9) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }
        if (!numbers_ok(ctx.errors, tok, {2, 3, 4, 5, 6, 7}) ||
            (surface != "REMOVAL" && !numbers_ok(ctx.errors, tok, {8})))
            continue;

        if (surface == "PLOWABLE") {
            for (int i = 0; i < 7; ++i)
                ctx.snowpacks.plowable[idx][i] = to_double(tok[2 + i]);
        } else if (surface == "IMPERVIOUS") {
            for (int i = 0; i < 7; ++i)
                ctx.snowpacks.impervious[idx][i] = to_double(tok[2 + i]);
        } else if (surface == "PERVIOUS") {
            for (int i = 0; i < 7; ++i)
                ctx.snowpacks.pervious[idx][i] = to_double(tok[2 + i]);
        } else if (surface == "REMOVAL") {
            for (int i = 0; i < 6; ++i)
                ctx.snowpacks.removal[idx][i] = to_double(tok[2 + i]);
            if (tok.size() >= 9)
                ctx.snowpacks.removal_subcatch[idx] = tok[8];
        }
    }
}

// ============================================================================
// handle_aquifers()
// ============================================================================

/**
 * @brief Apply authored UEB option rows to snow configuration.
 *
 * Skips token-empty rows, delegates setUebOption with its file-row policy flag false and appends
 * contextual helper diagnostics. Preserves prior configuration except assigned keys; does not
 * instantiate/step UEB or set context error_code.
 *
 * @param[in,out] ctx Context receiving authored hydrology configuration/deferred references/errors;
 *     caller serializes parsing with coherent current stores.
 * @param[in] lines Borrowed section data rows, tokenized/copied synchronously; units remain project
 *     authoring units except the stated conversions.
 */
void handle_ueb_options(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        const auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;
        const auto error = surface::setUebOption(ctx.snowpacks.config, tok, false);
        if (!error.empty())
            ctx.errors.push_back(section_error("UEB_OPTIONS", error));
    }
}

namespace {
/**
 * @brief Dispatch one mesh-snow authoring section to its config parsers.
 *
 * Skips empty rows, delegates setMeshSnowOption/setMeshSnowRow and appends their errors, v6's text
 * after the section's tag. Does not clear existing rows, resolve mesh assignments or initialize the
 * snow solver.
 *
 * @param[in,out] ctx Context receiving authored hydrology configuration/deferred references/errors;
 *     caller serializes parsing with coherent current stores.
 * @param[in] lines Borrowed section data rows, tokenized/copied synchronously; units remain project
 *     authoring units except the stated conversions.
 * @param[in] section 0 selects options, 2 selects explicit cell rows, all other values select
 *     defaults rows.
 */
void meshSnowRows(SimulationContext& ctx, const std::vector<std::string>& lines, int section) {
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        const auto tokens = Tokenizer::tokenize(line);
        if (tokens.empty())
            continue;
        const auto error = section == 0
                               ? surface::setMeshSnowOption(ctx.snowpacks.mesh_config, tokens)
                               : surface::setMeshSnowRow(ctx.snowpacks.mesh_config, tokens,
                                                         section == 2, ctx.input_row_line());
        if (!error.empty())
            ctx.errors.push_back(section_error(section == 0   ? "2D_SNOW_OPTIONS"
                                               : section == 2 ? "2D_SNOW"
                                                              : "2D_SNOW_DEFAULTS",
                                               error));
    }
}
}
/**
 * @brief Parse mesh-snow option rows through the shared dispatch.
 *
 * Calls meshSnowRows section0; helper errors append to ctx.errors and accepted keys modify
 * configuration incrementally. No mesh allocation or runtime step.
 *
 * @param[in,out] ctx Context receiving authored hydrology configuration/deferred references/errors;
 *     caller serializes parsing with coherent current stores.
 * @param[in] lines Borrowed section data rows, tokenized/copied synchronously; units remain project
 *     authoring units except the stated conversions.
 */
void handle_mesh_snow_options(SimulationContext& ctx, const std::vector<std::string>& lines) {
    meshSnowRows(ctx, lines, 0);
}
/**
 * @brief Parse mesh-snow default/tag rows through the shared dispatch.
 *
 * Calls meshSnowRows section1; keeps authored rows for later precedence/mesh resolution and appends
 * helper errors. No runtime state mutation.
 *
 * @param[in,out] ctx Context receiving authored hydrology configuration/deferred references/errors;
 *     caller serializes parsing with coherent current stores.
 * @param[in] lines Borrowed section data rows, tokenized/copied synchronously; units remain project
 *     authoring units except the stated conversions.
 */
void handle_mesh_snow_defaults(SimulationContext& ctx, const std::vector<std::string>& lines) {
    meshSnowRows(ctx, lines, 1);
}
/**
 * @brief Parse explicit mesh-snow cell rows through the shared dispatch.
 *
 * Calls meshSnowRows section2; accepted authored assignments remain to be resolved against a mesh.
 * Appends helper errors; no model-wide rollback.
 *
 * @param[in,out] ctx Context receiving authored hydrology configuration/deferred references/errors;
 *     caller serializes parsing with coherent current stores.
 * @param[in] lines Borrowed section data rows, tokenized/copied synchronously; units remain project
 *     authoring units except the stated conversions.
 */
void handle_mesh_snow_cells(SimulationContext& ctx, const std::vector<std::string>& lines) {
    meshSnowRows(ctx, lines, 2);
}

/**
 * @brief Append named legacy aquifer parameter sets and optional evaporation pattern.
 *
 * Requires >=13 tokens; duplicates append ERR_DUP_NAME and skip. Stores porosity/moisture
 * fractions, conductivity/rate and elevation parameters in authored project units, optional pattern
 * by name. Numeric conversion is permissive; no layer physical-consistency, finite-value or pattern
 * validation, zone-state creation or unit conversion.
 *
 * @param[in,out] ctx Context receiving authored hydrology configuration/deferred references/errors;
 *     caller serializes parsing with coherent current stores.
 * @param[in] lines Borrowed section data rows, tokenized/copied synchronously; units remain project
 *     authoring units except the stated conversions.
 */
void handle_aquifers(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;
        // Name Por WP FC Ksat Kslope Tslope ETu ETs Seep Ebot Egw Umc [ETupat]

        const std::string& name = tok[0];
        // Legacy does NOT exempt [AQUIFERS] from duplicate-ID rejection
        // (one definition line per aquifer, input.c s_AQUIFER).
        int idx = add_unique(ctx.aquifer_names, name, ctx.errors);
        if (idx < 0)
            continue; // duplicate ID (ERR 207)
        ctx.aquifers.names.push_back(name);

        ensure_aquifer_capacity(ctx.aquifers, idx);

        // Legacy gwater_readAquiferParams: 13 items (ERROR 203), twelve numbers (ERROR 211). A
        // pattern never defined is ERROR 209, found when every section is read
        // (PostParseResolver); values out of range are ERROR 109 (SWMMEngine::validate_project).
        if (tok.size() < 13) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }
        if (!numbers_ok(ctx.errors, tok, {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12}))
            continue;

        ctx.aquifers.porosity[idx] = to_double(tok[1]);
        ctx.aquifers.wilting_point[idx] = to_double(tok[2]);
        ctx.aquifers.field_capacity[idx] = to_double(tok[3]);
        ctx.aquifers.conductivity[idx] = to_double(tok[4]);
        ctx.aquifers.conduct_slope[idx] = to_double(tok[5]);
        ctx.aquifers.tension_slope[idx] = to_double(tok[6]);
        ctx.aquifers.upper_evap[idx] = to_double(tok[7]);
        ctx.aquifers.lower_evap[idx] = to_double(tok[8]);
        ctx.aquifers.lower_loss[idx] = to_double(tok[9]);
        ctx.aquifers.bottom_elev[idx] = to_double(tok[10]);
        ctx.aquifers.water_table_elev[idx] = to_double(tok[11]);
        ctx.aquifers.upper_moist[idx] = to_double(tok[12]);

        if (tok.size() >= 14)
            ctx.aquifers.upper_evap_pat[idx] = tok[13];
    }
}

// ============================================================================
// handle_groundwater()
// ============================================================================

/**
 * @brief Assign subcatchment groundwater exchange coefficients and optional overrides.
 *
 * Nonempty rows require >=11 tokens, otherwise ERR_ITEMS. Unknown subcatchment defers row;
 * required/optional numeric tokens use complete parsing with ERR_NUMBER, while absent/leading-*
 * optional values are MISSING. Retains unresolved aquifer/node references for post-parse. Writes
 * raw surface/threshold/elevation/initial-zone coefficients without final physical/topology/unit
 * validation; no solver step.
 *
 * @param[in,out] ctx Context receiving authored hydrology configuration/deferred references/errors;
 *     caller serializes parsing with coherent current stores.
 * @param[in] lines Borrowed section data rows, tokenized/copied synchronously; units remain project
 *     authoring units except the stated conversions.
 */
void handle_groundwater(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;
        // Subcatch  Aquifer  Node  SurfEl  A1  B1  A2  B2  A3  Dsw  [Egwt  Ebot  Wgw  Umc]
        // Legacy gwater.c gwater_readGroundwaterParams requires 3 tokens, finds the
        // subcatchment, then requires 11; fewer is ERR_ITEMS (too few items). v6
        // formerly skipped short rows silently, so a truncated row ran instead of
        // being rejected.
        if (tok.size() < 3) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }

        // Legacy registers every object before reading any row, so a
        // [GROUNDWATER] row placed ahead of [SUBCATCHMENTS] still resolves.
        // Defer it; the replay reports a name that is still undefined as
        // ERROR 209 (legacy gwater.c:217). Skipping it silently dropped the
        // subcatchment's groundwater from the run.
        const int idx = ctx.subcatch_names.find(tok[0]);
        if (idx < 0) {
            ctx.defer_row("GROUNDWATER", line);
            continue;
        }
        if (tok.size() < 11) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }

        ensure_subcatch_gw_capacity(ctx, idx);

        // Aquifer and node may also be defined further down; resolve them in
        // PostParseResolver, which raises ERROR 209 naming the token.
        ctx.subcatches.gw_aquifer[idx] = ctx.aquifer_names.find(tok[1]);
        if (ctx.subcatches.gw_aquifer[idx] < 0)
            ctx.pending_gw_aquifers.emplace_back(idx, tok[1]);
        ctx.subcatches.gw_node[idx] = ctx.node_names.find(tok[2]);
        ctx.pending_gw_nodes.emplace_back(idx, tok[2]);

        // Required numerics (legacy x[0..6]): a token getDouble() rejects is
        // ERROR 211, not a silent 0.0.
        double req[7];
        std::size_t bad = 0;
        for (std::size_t k = 0; k < 7 && bad == 0; ++k)
            if (!parse_double_strict(tok[k + 3], req[k]))
                bad = k + 3;
        // Optional Egwt Ebot Wgw Umc (legacy x[7..10]): absent, or a token
        // whose FIRST character is `*` (gwater.c:240), is MISSING — the
        // receiving node's invert for Egwt, the aquifer's values for the
        // other three (legacy gwater_validate). Any other value is literal:
        // -99 is an elevation of -99, not a sentinel.
        double opt[4];
        for (std::size_t k = 0; k < 4 && bad == 0; ++k) {
            const std::size_t t = k + 10;
            opt[k] = constants::MISSING;
            if (tok.size() > t && (tok[t].empty() || tok[t][0] != '*') &&
                !parse_double_strict(tok[t], opt[k]))
                bad = t;
        }
        if (bad != 0) {
            // Legacy finds the aquifer and the node before it reads the numbers.
            ctx.row_error_after_names(
                format_error(ERR_NUMBER, tok[bad]),
                [aquifer = tok[1], node = tok[2]](const SimulationContext& c) {
                    return c.aquifer_names.find(aquifer) >= 0 && c.node_names.find(node) >= 0;
                });
            continue;
        }

        // Stored in the deck's units; the engine converts at init.
        ctx.subcatches.gw_surf_elev[idx] = req[0];
        ctx.subcatches.gw_a1[idx] = req[1];
        ctx.subcatches.gw_b1[idx] = req[2];
        ctx.subcatches.gw_a2[idx] = req[3];
        ctx.subcatches.gw_b2[idx] = req[4];
        ctx.subcatches.gw_a3[idx] = req[5];
        ctx.subcatches.gw_tw[idx] = req[6];
        ctx.subcatches.gw_hstar[idx] = opt[0];
        ctx.subcatches.gw_bot_elev[idx] = opt[1];
        ctx.subcatches.gw_wt_elev[idx] = opt[2];
        ctx.subcatches.gw_upper_moist[idx] = opt[3];
    }
}

// ============================================================================
// handle_gwf()
// ============================================================================

/**
 * @brief Validate and retain custom LATERAL/DEEP groundwater flow expressions.
 *
 * Unknown subcatchment defers the row; known name is canonicalized for ext_options key. LAT-prefix
 * selects LATERAL, exact DEEP selects DEEP; unknown type reports ERR_KEYWORD. Preserves expression
 * commas from comment-stripped raw text and rejects gwf_validate errors with ERR_MATH_EXPR.
 * Repeated keys replace text; no compiled solver installation or expression execution.
 *
 * @param[in,out] ctx Context receiving authored hydrology configuration/deferred references/errors;
 *     caller serializes parsing with coherent current stores.
 * @param[in] lines Borrowed section data rows, tokenized/copied synchronously; units remain project
 *     authoring units except the stated conversions.
 */
void handle_gwf(SimulationContext& ctx, const std::vector<std::string>& lines) {
    // [GWF] contains custom groundwater flow expressions.
    // Format: Subcatch  LATERAL/DEEP  expression...
    // For now, store as extension options keyed by "GWF:<subcatch>:<type>".
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.size() < 3)
            continue;

        // Key on the [SUBCATCHMENTS] spelling so a mixed-case name in [GWF]
        // still matches the lookup at start() and the writer (both use the
        // registry name). A name not defined yet is deferred like a
        // [GROUNDWATER] row; one never defined is ERROR 209, as legacy
        // gwater_readFlowExpression raises it (gwater.c:299).
        const std::string* canon = ctx.subcatch_names.canonical(tok[0]);
        if (!canon) {
            ctx.defer_row("GWF", line);
            continue;
        }
        const std::string& subcatch = *canon;

        // Legacy gwater.c match()es LAT, then DEEP: any "LAT..." spelling is LATERAL and any
        // "DEEP..." spelling DEEP.
        std::string type;
        if (legacy_match(tok[1], "LAT"))
            type = "LATERAL";
        else if (legacy_match(tok[1], "DEEP"))
            type = "DEEP";
        else {
            ctx.errors.push_back(format_error(ERR_KEYWORD, tok[1]));
            continue;
        }

        // The expression is free text — take it verbatim from the line.
        // Re-joining the tokenizer's output would drop the ',' between
        // min/max arguments (the tokenizer treats a comma as a column
        // separator), turning "MIN(HGW, HCB)" into "MIN(HGW HCB)".
        std::string_view rest = Tokenizer::strip_comment(line);
        for (int col = 0; col < 2; ++col) { // skip Subcatch, Type
            std::size_t i = 0;
            while (i < rest.size() && (rest[i] == ' ' || rest[i] == '\t'))
                ++i;
            if (i < rest.size() && rest[i] == '"') {
                ++i;
                while (i < rest.size() && rest[i] != '"')
                    ++i;
                if (i < rest.size())
                    ++i;
            } else {
                while (i < rest.size() && rest[i] != ' ' && rest[i] != '\t' && rest[i] != ',')
                    ++i;
            }
            while (i < rest.size() && (rest[i] == ' ' || rest[i] == '\t'))
                ++i;
            if (i < rest.size() && rest[i] == ',')
                ++i; // optional CSV comma
            rest.remove_prefix(i);
        }
        std::string expr(Tokenizer::trim(rest));

        // mathexpr::parse is lenient (unknown identifiers evaluate to 0.0),
        // so reject malformed expressions here like legacy ERR_MATH_EXPR.
        std::string msg;
        int col = -1;
        if (groundwater::gwf_validate(expr, msg, col) != 0) {
            ctx.errors.push_back(
                format_error(ERR_MATH_EXPR, "",
                             "in [GWF] " + type + " for Subcatchment " + subcatch + ": " + msg));
            continue;
        }

        std::string key = "GWF:" + subcatch + ":" + type;
        ctx.options.ext_options[key] = expr;
    }
}

namespace {
/**
 * @brief True when each of @p names is a pollutant or a reactions-component species, as a
 *     [LID_CONTROLS] REMOVALS name may be. The component is applied after the read, so this is
 *     decided when resolve_cross_references reports the held row errors.
 */
bool removal_names_known(const SimulationContext& c, const std::vector<std::string>& names) {
    return std::all_of(names.begin(), names.end(), [&c](const std::string& n) {
        return c.pollutant_names.find(n) >= 0 ||
               (c.reactions.configured && c.reactions.find_species(n) >= 0);
    });
}
} // namespace

// ============================================================================
// handle_lid_controls()
// ============================================================================

/**
 * @brief Merge conventional or NODE LID type/layer/removal authoring.
 *
 * Reuses control names; two tokens set the type. Conventional layers fill available raw parameter
 * slots permissively; unknown layer tokens become the type. NODE layers require recognized kind,
 * exact arity and complete finite strtod values, otherwise errors. REMOVALS clamp percent/100
 * to[0,1], appending known pollutant pairs or deferred constituent names; a name that is neither a
 * pollutant nor a reactions species is ERROR 209 at its row, held until resolve. Does not build
 * runtime units, convert geometry/rates or enforce all material/range/layer-order rules.
 *
 * @param[in,out] ctx Context receiving authored hydrology configuration/deferred references/errors;
 *     caller serializes parsing with coherent current stores.
 * @param[in] lines Borrowed section data rows, tokenized/copied synchronously; units remain project
 *     authoring units except the stated conversions.
 */
void handle_lid_controls(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;

        const std::string& name = tok[0];
        int idx = ctx.lid_names.find(name);
        if (idx < 0) {
            idx = ctx.lid_names.add(name);
            ctx.lid_controls.names.push_back(name);
        }

        ensure_lid_capacity(ctx.lid_controls, idx);

        // Legacy lid_readProcParams wants 2 items (ERROR 203).
        if (tok.size() < 2) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }

        const std::string layer = Tokenizer::to_upper(tok[1]);

        // The LID's type. NODE is this engine's own, taken as written; otherwise legacy
        // readLidControl reads tok[1] with findmatch over LidTypeWords first (BCZ is BC), on a
        // row of any length, and only then over the layer words.
        static constexpr std::string_view kLidTypes[] = {"BC", "RG", "GR", "IT",
                                                         "PP", "RB", "RD", "VS"};
        if (tok.size() == 2 && layer == "NODE") {
            ctx.lid_controls.lid_type[idx] = layer;
            continue;
        }
        if (const int t = legacy_findmatch(tok[1], kLidTypes); t >= 0) {
            ctx.lid_controls.lid_type[idx] = std::string(kLidTypes[t]);
            continue;
        }

        if (ctx.lid_controls.lid_type[idx] == "NODE") {
            LidNodeLayer row;
            int count = 0;
            if (layer == "SURFACE") {
                row.kind = LidNodeLayerKind::Surface;
                count = 2;
            } else if (layer == "MEDIA") {
                row.kind = LidNodeLayerKind::Media;
                count = 7;
            } else if (layer == "AGGREGATE") {
                row.kind = LidNodeLayerKind::Aggregate;
                count = 3;
            } else if (layer == "BOTTOM") {
                row.kind = LidNodeLayerKind::Bottom;
                count = 2;
            } else {
                ctx.errors.push_back("Unknown NODE LID layer: " + layer);
                continue;
            }
            bool valid = tok.size() == static_cast<std::size_t>(count + 2);
            for (int k = 0; valid && k < count; ++k) {
                char* end = nullptr;
                row.params[k] = std::strtod(tok[k + 2].c_str(), &end);
                valid = end != tok[k + 2].c_str() && *end == '\0' && std::isfinite(row.params[k]);
            }
            if (!valid)
                ctx.errors.push_back("Invalid NODE LID layer: " + line);
            else
                ctx.lid_controls.node_layers[idx].push_back(row);
            continue;
        }

        // Layer rows: legacy LidLayerWords read with findmatch (DRAINMAT is listed before
        // DRAIN), ERROR 205 when none matches.
        static constexpr std::string_view kLidLayers[] = {
            "SURFACE", "SOIL", "STORAGE", "PAVEMENT", "DRAINMAT", "DRAIN", "REMOVALS"};
        const int lw = legacy_findmatch(tok[1], kLidLayers);
        if (lw < 0) {
            ctx.errors.push_back(format_error(ERR_KEYWORD, tok[1]));
            continue;
        }
        const std::string_view layer_word = kLidLayers[lw];

        // Legacy's layer readers (lid.c readSurfaceData ... readRemovalsData): the layer's items
        // (ERROR 203), then each value, which is ERROR 211 when it is not a number or is below
        // zero. A drain curve or REMOVALS pollutant never defined is ERROR 209, found when every
        // section is read; values that do not make a layer are ERROR 184 or 185
        // (SWMMEngine::validate_project).
        const std::size_t items = layer_word == "SURFACE" || layer_word == "PAVEMENT" ? 7
                                  : layer_word == "SOIL"                              ? 9
                                  : layer_word == "STORAGE" || layer_word == "DRAIN"  ? 6
                                  : layer_word == "DRAINMAT"                          ? 5
                                                                                      : 4;
        if (tok.size() < items) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }
        const auto not_negative = [](double x) { return x >= 0.0; };
        std::vector<std::string>& errs = ctx.errors;
        bool values = true;
        if (layer_word == "SURFACE") {
            // Vegetation volume fraction below 1.
            values = values_ok(errs, tok, {2, 3, 4, 5, 6}, not_negative) &&
                     values_ok(errs, tok, {3}, [](double x) { return x < 1.0; });
        } else if (layer_word == "SOIL") {
            values = values_ok(errs, tok, {2, 3, 4, 5, 6, 7, 8}, not_negative);
        } else if (layer_word == "PAVEMENT") {
            // Optional regeneration days, and a regeneration degree of 0 to 1.
            values = values_ok(errs, tok, {2, 3, 4, 5, 6, 7}, not_negative) &&
                     values_ok(errs, tok, {8}, [](double x) { return x >= 0.0 && x <= 1.0; });
        } else if (layer_word == "STORAGE") {
            values = values_ok(errs, tok, {2, 3, 4, 5}, not_negative);
        } else if (layer_word == "DRAIN") {
            values = values_ok(errs, tok, {2, 3, 4, 5, 6, 7}, not_negative);
        } else if (layer_word == "DRAINMAT") {
            // Legacy reads a drainage mat only for a green roof, and ignores it otherwise.
            values = ctx.lid_controls.lid_type[idx] != "GR" ||
                     values_ok(errs, tok, {2, 3, 4}, not_negative);
        } else if (layer_word == "REMOVALS") {
            // Pairs of a pollutant and its removal, a percent of 0 to 100, in legacy
            // readRemovalsData's order: each pair's name (ERROR 209), then its number. A name that
            // is no pollutant read so far may be one declared further down or a reactions-component
            // species, both known only once every section is read, so its 209, and every error
            // after it in the row, is held until then (benchmarks #10).
            std::vector<std::string> held;
            for (std::size_t i = 3; values && i <= tok.size(); i += 2) {
                const std::string& pollutant = tok[i - 1];
                if (ctx.pollutant_names.find(pollutant) < 0) {
                    ctx.hold_row_error(format_error(ERR_NAME, pollutant),
                                       [held, pollutant](const SimulationContext& c) {
                                           return removal_names_known(c, held) &&
                                                  !removal_names_known(c, {pollutant});
                                       });
                    held.push_back(pollutant);
                }
                std::vector<std::string> err;
                if (i == tok.size())
                    err.push_back(format_error(ERR_ITEMS, ""));
                else
                    values_ok(err, tok, {i}, [](double x) { return x >= 0.0 && x <= 100.0; });
                if (err.empty())
                    continue;
                values = false;
                ctx.row_error_after_names(
                    std::move(err.front()),
                    [held](const SimulationContext& c) { return removal_names_known(c, held); });
            }
        }
        if (!values)
            continue;

        // Subsequent lines define layer parameters
        if (layer_word == "SURFACE") {
            for (std::size_t i = 0; i < 5 && (i + 2) < tok.size(); ++i)
                ctx.lid_controls.surface[idx][i] = to_double(tok[2 + i]);
        } else if (layer_word == "SOIL") {
            for (std::size_t i = 0; i < 7 && (i + 2) < tok.size(); ++i)
                ctx.lid_controls.soil[idx][i] = to_double(tok[2 + i]);
        } else if (layer_word == "PAVEMENT") {
            const double degree = tok.size() > 8 ? to_double(tok[8]) : 0.0;
            auto& pavement = ctx.lid_controls.pavement[idx];
            for (std::size_t i = 0; i < 6 && (i + 2) < tok.size(); ++i)
                pavement[i] = to_double(tok[2 + i]);
            pavement[6] = degree;
        } else if (layer_word == "STORAGE") {
            auto& storage = ctx.lid_controls.storage[idx];
            for (std::size_t i = 0; i < 4 && (i + 2) < tok.size(); ++i)
                storage[i] = to_double(tok[2 + i]);
            // Legacy readStorageData: covered only when the optional token matches YES.
            storage[4] =
                tok.size() > 6 && Tokenizer::to_upper(tok[6]).starts_with("YES") ? 1.0 : 0.0;
        } else if (layer_word == "DRAIN") {
            for (std::size_t i = 0; i < 6 && (i + 2) < tok.size(); ++i)
                ctx.lid_controls.drain[idx][i] = to_double(tok[2 + i]);
            ctx.lid_controls.drain_curve.resize(ctx.lid_controls.names.size());
            if (tok.size() > 8)
                ctx.lid_controls.drain_curve[idx] = tok[8];
        } else if (layer_word == "DRAINMAT" && ctx.lid_controls.lid_type[idx] == "GR") {
            for (std::size_t i = 0; i < 3 && (i + 2) < tok.size(); ++i)
                ctx.lid_controls.drainmat[idx][i] = to_double(tok[2 + i]);
        } else if (layer_word == "REMOVALS") {
            // Format: LID_ID REMOVALS  PollutName1  %Removal1  PollutName2  %Removal2 ...
            auto uidx = static_cast<std::size_t>(idx);
            if (ctx.lid_controls.removals.size() <= uidx)
                ctx.lid_controls.removals.resize(uidx + 1);
            for (std::size_t i = 2; i + 1 < tok.size(); i += 2) {
                int pi = ctx.pollutant_names.find(tok[i]);
                double frac = to_double(tok[i + 1]) / 100.0;
                frac = std::max(0.0, std::min(1.0, frac));
                if (pi >= 0) {
                    ctx.lid_controls.removals[uidx].push_back({pi, frac});
                } else {
                    // Multispecies Phase 2: a reaction species (or a pollutant
                    // declared later), bound once the names are final.
                    auto& byname = ctx.lid_controls.removals_by_name;
                    if (byname.size() <= uidx)
                        byname.resize(uidx + 1);
                    byname[uidx].push_back({tok[i], frac});
                }
            }
        }
    }
}

// ============================================================================
// handle_lid_usage()
// ============================================================================

/**
 * @brief Append conventional LID deployment rows for known subcatchment/control names.
 *
 * Requires >=8 tokens and known references; unknown names skip silently. NODE controls report an
 * error requiring LID_NODES. Negative replicate count reports ERR_NUMBER, zero skips; positive
 * count appends raw project area/width and authored saturation/routing percentages. Report * maps
 * empty, optional drain target stays by name. A row deferred to the replay is put back at its
 * place in the file (SimulationContext::lid_usage_input_lines). Independent appends can fail
 * without rollback;
 * runtime groups, water balance and final validation are separate.
 *
 * @param[in,out] ctx Context receiving authored hydrology configuration/deferred references/errors;
 *     caller serializes parsing with coherent current stores.
 * @param[in] lines Borrowed section data rows, tokenized/copied synchronously; units remain project
 *     authoring units except the stated conversions.
 */
void handle_lid_usage(SimulationContext& ctx, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        ctx.input_row(lines, line);
        auto tok = Tokenizer::tokenize(line);
        if (tok.empty())
            continue;
        // Subcatch LID Number Area Width InitSat FromImp ToPerv [RptFile] [DrainTo] [FromPerv]

        // Legacy lid_readGroupParams: 8 items (ERROR 203), the subcatchment and the LID (ERROR
        // 209), the count, five values of at least zero with percents of at most 100 (ERROR
        // 211), the drain outlet (ERROR 209), then the pervious percent (ERROR 211). Legacy
        // knows every name before it reads a row; a name not defined yet defers the row to the
        // replay after every section, which reports it as ERROR 209 if it is still undefined.
        if (tok.size() < 8) {
            ctx.errors.push_back(format_error(ERR_ITEMS, ""));
            continue;
        }
        const int sc_idx = ctx.subcatch_names.find(tok[0]);
        const int lid_idx = ctx.lid_names.find(tok[1]);
        if (sc_idx < 0 || lid_idx < 0) {
            ctx.defer_row("LID_USAGE", line, sc_idx < 0 ? 0 : 1);
            continue;
        }

        if (ctx.lid_controls.lid_type[lid_idx] == "NODE") {
            ctx.errors.push_back("NODE LID controls require [LID_NODES], not [LID_USAGE]: " +
                                 tok[1]);
            continue;
        }

        // legacy lid_readGroupParams (lid.c:460-462) atoi()s the count: a
        // negative one is ERROR 211 and zero adds no unit at all.
        const int number = to_int(tok[2], 0);
        if (number < 0) {
            ctx.errors.push_back(format_error(ERR_NUMBER, tok[2]));
            continue;
        }
        if (number == 0)
            continue;

        const auto percent = [](double x) { return x <= 100.0; };
        if (!values_ok(ctx.errors, tok, {3, 4, 5, 6, 7}, [](double x) { return x >= 0.0; }) ||
            !values_ok(ctx.errors, tok, {5, 6}, percent))
            continue;
        if (tok.size() > 9 && tok[9] != "*" && ctx.subcatch_names.find(tok[9]) < 0 &&
            ctx.node_names.find(tok[9]) < 0) {
            ctx.defer_row("LID_USAGE", line, 9);
            continue;
        }
        if (!values_ok(ctx.errors, tok, {10}, [](double x) { return x >= 0.0 && x <= 100.0; }))
            continue;

        ctx.lid_usage.subcatch_index.push_back(sc_idx);
        ctx.lid_usage.lid_index.push_back(lid_idx);
        ctx.lid_usage.number.push_back(number);
        ctx.lid_usage.area.push_back(to_double(tok[3]));
        ctx.lid_usage.width.push_back(to_double(tok[4]));
        ctx.lid_usage.init_sat.push_back(to_double(tok[5]));
        ctx.lid_usage.from_imperv.push_back(to_double(tok[6]));
        // Legacy reads ToPerv as a number and routes to the pervious area when it is above zero
        // (lid.c:556), so 0.5 and 2 both mean yes.
        ctx.lid_usage.to_perv.push_back(to_double(tok[7]) > 0.0 ? 1 : 0);

        // RptFile `*` is legacy's "no report file" (lid.c:475). Kept as a path
        // it resolved to <inp dir>/* and the run wrote a file named `*`.
        ctx.lid_usage.rpt_file.push_back(tok.size() > 8 && tok[8] != "*" ? tok[8] : std::string{});
        ctx.lid_usage.drain_to.push_back(tok.size() > 9 && tok[9] != "*" ? tok[9] : std::string{});
        ctx.lid_usage.from_perv.push_back(tok.size() > 10 ? to_double(tok[10]) : 0.0);

        // A row the replay brings back (its DrainTo node is further down the file) goes before
        // the rows that follow it in the file, so the store, a save and a subcatchment's units
        // keep legacy's file order. A row whose line is not known stays appended.
        auto& row_lines = ctx.lid_usage_input_lines;
        const int row_line = ctx.input_row_line();
        const int last = ctx.lid_usage.count() - 1;
        if (row_line > 0 && static_cast<int>(row_lines.size()) == last) {
            const auto at = std::upper_bound(row_lines.begin(), row_lines.end(), row_line);
            const int pos = static_cast<int>(at - row_lines.begin());
            row_lines.insert(at, row_line);
            if (pos < last)
                soa::put_row(ctx.lid_usage, pos, soa::take_row(ctx.lid_usage, last));
        }
    }
}

} /* namespace openswmm::input */

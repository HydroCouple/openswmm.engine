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
 * @file      openswmm_heat_impl.cpp
 * @brief     Heat-configuration C API (phase H6a).
 *
 * @details Every setter here enforces the SAME range rule the `model.heat`
 *          parser does, and enforces it the same way: **refuse, do not
 *          clamp**. Two entry points into one configuration that disagree
 *          about what is legal is how a deck and a GUI come to describe
 *          different models, and the parser's rule is the older one.
 *
 * @see include/openswmm/engine/openswmm_heat.h
 * @see plans/transport/HEAT_TRANSPORT_PLAN.md §2.5, §5
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "openswmm_api_common.hpp"

#include <cmath>
#include <charconv>
#include <array>
#include <optional>
#include <utility>
#ifdef OPENSWMM_HAS_2D
#include "../2d/data/MeshData.hpp"
#include "../2d/data/SolverOptions2D.hpp"
#include "../2d/gw/GwTransportData.hpp"
#include "../2d/subsurface/SubsurfaceData.hpp"
#endif
#include <string>
#include <vector>
#include "../../../include/openswmm/engine/openswmm_heat.h"
#include "../transport/components/HeatModule/HeatComponent.hpp"
#include "../transport/components/HeatFluxModules/HeatOverrides.hpp"

namespace {

using openswmm::HeatConfigData;
using openswmm::HeatSource;
using openswmm::ShortwaveMode;

// Authoring only: no runtime thermal state is captured or restored here.
// Keeping the owning objects in place preserves the context's non-owning views.
struct Thermal2DAuthoring {
#ifdef OPENSWMM_HAS_2D
    std::optional<openswmm::twoD::SolverOptions2D> options;
    std::optional<openswmm::twoD::GwTransportData> transport;
    std::optional<openswmm::twoD::SubsurfaceConfig> aquifer;
    std::optional<std::vector<std::string>> nodes, links;
    std::optional<std::vector<openswmm::twoD::PendingInitialBedQualityRow>> initial_bed_quality;
#endif
    /**
     * @brief Copy attached2D thermal authoring configuration for later restoration.
     *
     * Does not capture solver/runtime thermal state or own context attachment objects. Without
     * compiled2D, stores no configuration; copy allocation can throw.
     *
     * @param[in] ctx Borrowed context; live optional2D options, transport, aquifer, anchor names and
     *     initial-bed rows are copied.
     */
    explicit Thermal2DAuthoring(const openswmm::SimulationContext& ctx) {
#ifdef OPENSWMM_HAS_2D
        if (ctx.twod_io.options)
            options = *ctx.twod_io.options;
        if (ctx.twod_io.gw)
            transport = *ctx.twod_io.gw;
        if (ctx.twod_io.aquifer)
            aquifer = *ctx.twod_io.aquifer;
        if (ctx.twod_io.aquifer_nodes)
            nodes = *ctx.twod_io.aquifer_nodes;
        if (ctx.twod_io.aquifer_links)
            links = *ctx.twod_io.aquifer_links;
        if (ctx.twod_io.pending_ibq)
            initial_bed_quality = *ctx.twod_io.pending_ibq;
#else
        (void)ctx;
#endif
    }
    /**
     * @brief Move saved2D authoring values back into still-attached owning objects.
     *
     * Preserves attachment object addresses and non-owning views to those objects; references into
     * their moved contents may invalidate. Consumes saved optionals by move, so repeated restores need
     * not reproduce the original contents. No runtime reset, topology validation or exception rollback.
     *
     * @param[in,out] ctx Borrowed context; restores only pairs whose saved optional and current
     *     attachment are both present.
     */
    void restore(openswmm::SimulationContext& ctx) {
#ifdef OPENSWMM_HAS_2D
        if (options && ctx.twod_io.options)
            *ctx.twod_io.options = std::move(*options);
        if (transport && ctx.twod_io.gw)
            *ctx.twod_io.gw = std::move(*transport);
        if (aquifer && ctx.twod_io.aquifer)
            *ctx.twod_io.aquifer = std::move(*aquifer);
        if (nodes && ctx.twod_io.aquifer_nodes)
            *ctx.twod_io.aquifer_nodes = std::move(*nodes);
        if (links && ctx.twod_io.aquifer_links)
            *ctx.twod_io.aquifer_links = std::move(*links);
        if (initial_bed_quality && ctx.twod_io.pending_ibq)
            *ctx.twod_io.pending_ibq = std::move(*initial_bed_quality);
#else
        (void)ctx;
#endif
    }
};

/// The parser's own range (`HeatComponent.cpp` kMinTemp/kMaxTemp, used by
/// `parse_celsius`). Duplicated as a literal here rather than shared,
/// because the constants are file-local to the component and hoisting them
/// into a header is a wider change than this round earns — but they MUST
/// agree: a value the deck refuses and the API accepts is exactly the
/// deck/API disagreement the refuse-don't-clamp rule exists to prevent.
/// A gate pins the two together.
constexpr double kApiMinTempC = -50.0;
constexpr double kApiMaxTempC = 100.0;

/**
 * @brief Check the inclusive API source-temperature range in Celsius.
 *
 * @param[in] c Candidate degrees Celsius; NaN/infinity fail comparisons.
 * @return True for -50<=c<=100.
 */
bool temp_ok(double c) {
    return c >= kApiMinTempC && c <= kApiMaxTempC;
}

/**
 * @brief Copy a bound table name into a truncated NUL-terminated output buffer.
 *
 * Copies at most buflen-1 bytes, potentially splitting UTF-8; no required-length/status return.
 * Allocation can throw when copying the name.
 *
 * @param[in] ctx Borrowed coherent table store; no table-type requirement.
 * @param[in] ts_index Zero-based table index; invalid index emits empty text.
 * @param[out] buf Non-NULL writable buflen-byte destination; source must not overlap.
 * @param[in] buflen Strictly positive capacity already validated by caller.
 */
void ts_name_out(const openswmm::SimulationContext& ctx, int ts_index, char* buf, int buflen) {
    std::string name;
    if (ts_index >= 0 && ts_index < static_cast<int>(ctx.tables.count()))
        name = ctx.tables[ts_index].id;
    const auto n = std::min(static_cast<std::size_t>(buflen - 1), name.size());
    std::memcpy(buf, name.data(), n);
    buf[n] = '\0';
}

/**
 * @brief Identify heat sources permitting a node-scope override.
 *
 * @param[in] src HeatSource ordinal; unknown codes fail.
 * @return True only for DWF and EXTERNAL_INFLOW.
 */
bool node_scope_ok(int src) {
    return src == static_cast<int>(HeatSource::DWF) ||
           src == static_cast<int>(HeatSource::EXTERNAL_INFLOW);
}

/**
 * @brief Check the contiguous HeatSource ordinal range.
 *
 * @param[in] src Candidate source code.
 * @return True for0<=src<COUNT_; does not validate a specific source temperature/binding.
 */
bool source_ok(int src) {
    return src >= 0 && src < static_cast<int>(HeatSource::COUNT_);
}

/**
 * @brief Check a dimensionless fraction against inclusive0..1.
 *
 * @param[in] v Candidate fraction; NaN/infinity fail.
 * @return True for0<=v<=1, including signed zero.
 */
bool frac_ok(double v) {
    return v >= 0.0 && v <= 1.0;
}
std::vector<std::string> reresolve(openswmm::SimulationContext& ctx);

} // namespace

// ===========================================================================
// Toggles
// ===========================================================================

SWMM_ENGINE_API int swmm_heat_get_enabled(SWMM_Engine engine, int* enabled) {
    CHECK_HANDLE(engine);
    if (enabled == nullptr)
        return SWMM_ERR_BADPARAM;
    *enabled = to_engine(engine)->context().options.heat_transport ? 1 : 0;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_get_module(SWMM_Engine engine, int module, int* on) {
    CHECK_HANDLE(engine);
    if (on == nullptr)
        return SWMM_ERR_BADPARAM;
    const auto& cfg = to_engine(engine)->context().heat_config;
    switch (module) {
    case SWMM_HEAT_SURFACE_EXCHANGE:
        *on = cfg.surface_exchange ? 1 : 0;
        return SWMM_OK;
    case SWMM_HEAT_RADIATIVE_EXCHANGE:
        *on = cfg.radiative_exchange ? 1 : 0;
        return SWMM_OK;
    case SWMM_HEAT_SEDIMENT_EXCHANGE:
        *on = cfg.sediment_exchange ? 1 : 0;
        return SWMM_OK;
    case SWMM_HEAT_LAYER_CONDUCTION:
        *on = cfg.layer_conduction ? 1 : 0;
        return SWMM_OK;
    default:
        return SWMM_ERR_BADINDEX;
    }
}

SWMM_ENGINE_API int swmm_heat_set_module(SWMM_Engine engine, int module, int on) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    auto& cfg = ctx.heat_config;
    const bool b = (on != 0);
    if (module == SWMM_HEAT_SEDIMENT_EXCHANGE && b && !cfg.sediment_exchange &&
        ctx.options.heat_transport && ctx.heat_state.mesh_contact_link.empty()) {
        bool mesh = cfg.sediment.mesh_ground;
        for (const auto& row : cfg.overrides.rows)
            if (row.attr == openswmm::HeatAttr::SED_GROUND_SOURCE && row.value == 1)
                mesh = true;
        if (mesh) {
            CHECK_EDITABLE(ctx);
        }
    }
    switch (module) {
    case SWMM_HEAT_SURFACE_EXCHANGE:
        cfg.surface_exchange = b;
        break;
    case SWMM_HEAT_RADIATIVE_EXCHANGE:
        cfg.radiative_exchange = b;
        break;
    case SWMM_HEAT_LAYER_CONDUCTION:
        cfg.layer_conduction = b;
        break;
    case SWMM_HEAT_SEDIMENT_EXCHANGE:
        cfg.sediment_exchange = b;
        break;
    default:
        return SWMM_ERR_BADINDEX;
    }
    cfg.configured = true;
    return SWMM_OK;
}

// ===========================================================================
// [RADIATIVE_FLUXES]
// ===========================================================================

SWMM_ENGINE_API int swmm_heat_get_radiative(SWMM_Engine engine, int param, double* value) {
    CHECK_HANDLE(engine);
    if (value == nullptr)
        return SWMM_ERR_BADPARAM;
    const auto& rc = to_engine(engine)->context().heat_config.radiative;
    switch (param) {
    case SWMM_HEAT_RAD_SHORTWAVE:
        *value = rc.shortwave_wm2;
        break;
    case SWMM_HEAT_RAD_ALBEDO:
        *value = rc.albedo;
        break;
    case SWMM_HEAT_RAD_SHADE_FACTOR:
        *value = rc.shade_factor;
        break;
    case SWMM_HEAT_RAD_SKY_VIEW:
        *value = rc.sky_view;
        break;
    case SWMM_HEAT_RAD_EMISS_WATER:
        *value = rc.emiss_water;
        break;
    case SWMM_HEAT_RAD_EMISS_LANDCOVER:
        *value = rc.emiss_landcover;
        break;
    case SWMM_HEAT_RAD_ATM_EMISS_COEFF:
        *value = rc.atm_emiss_coeff;
        break;
    case SWMM_HEAT_RAD_LW_REFLECTION:
        *value = rc.lw_reflection;
        break;
    case SWMM_HEAT_RAD_LANDCOVER_TEMPERATURE:
        *value = rc.landcover_temp;
        break;
    default:
        return SWMM_ERR_BADINDEX;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_set_radiative(SWMM_Engine engine, int param, double value) {
    CHECK_HANDLE(engine);
    auto& cfg = to_engine(engine)->context().heat_config;
    const auto before = cfg;
    auto& rc = cfg.radiative;
    switch (param) {
    case SWMM_HEAT_RAD_SHORTWAVE:
        if (value < 0.0)
            return SWMM_ERR_BADPARAM;
        // A constant only means anything in CONSTANT mode. Silently
        // accepting it under TIMESERIES/COMPUTED would store a number
        // nothing reads — the bypass lessons 10/20 name.
        //
        // BOTH checks run BEFORE the assignment. Written the other way
        // round this refused the call and kept the write, which is the
        // half-apply `applyHeatSections` guards against at the end of
        // every parse — an API that errors and mutates anyway is worse
        // than one that only errors.
        if (rc.sw_mode != ShortwaveMode::CONSTANT)
            return SWMM_ERR_BADPARAM;
        rc.shortwave_wm2 = value;
        break;
    case SWMM_HEAT_RAD_ALBEDO:
        if (!frac_ok(value))
            return SWMM_ERR_BADPARAM;
        rc.albedo = value;
        break;
    case SWMM_HEAT_RAD_SHADE_FACTOR:
        if (!frac_ok(value))
            return SWMM_ERR_BADPARAM;
        rc.shade_factor = value;
        break;
    case SWMM_HEAT_RAD_SKY_VIEW:
        if (!frac_ok(value))
            return SWMM_ERR_BADPARAM;
        rc.sky_view = value;
        break;
    case SWMM_HEAT_RAD_EMISS_WATER:
        if (!frac_ok(value))
            return SWMM_ERR_BADPARAM;
        rc.emiss_water = value;
        break;
    case SWMM_HEAT_RAD_EMISS_LANDCOVER:
        if (!frac_ok(value))
            return SWMM_ERR_BADPARAM;
        rc.emiss_landcover = value;
        break;
    case SWMM_HEAT_RAD_ATM_EMISS_COEFF:
        if (!frac_ok(value))
            return SWMM_ERR_BADPARAM;
        rc.atm_emiss_coeff = value;
        break;
    case SWMM_HEAT_RAD_LW_REFLECTION:
        if (!frac_ok(value))
            return SWMM_ERR_BADPARAM;
        rc.lw_reflection = value;
        break;
    case SWMM_HEAT_RAD_LANDCOVER_TEMPERATURE:
        if (std::isinf(value))
            return SWMM_ERR_BADPARAM;
        rc.landcover_temp = value;
        break;
    default:
        return SWMM_ERR_BADINDEX;
    }
    cfg.configured = true;
    if (!cfg.overrides.rows.empty() && !reresolve(to_engine(engine)->context()).empty()) {
        cfg = before;
        return SWMM_ERR_BADPARAM;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_get_shortwave_mode(SWMM_Engine engine, int* mode) {
    CHECK_HANDLE(engine);
    if (mode == nullptr)
        return SWMM_ERR_BADPARAM;
    *mode = static_cast<int>(to_engine(engine)->context().heat_config.radiative.sw_mode);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_set_shortwave_mode(SWMM_Engine engine, int mode) {
    CHECK_HANDLE(engine);
    auto& cfg = to_engine(engine)->context().heat_config;
    switch (mode) {
    case SWMM_HEAT_SW_CONSTANT:
        cfg.radiative.sw_mode = ShortwaveMode::CONSTANT;
        break;
    case SWMM_HEAT_SW_TIMESERIES:
        // Refuse a mode with nothing behind it. Accepting it would leave
        // the model reading 0 W/m2 forever and looking configured.
        if (cfg.radiative.sw_ts_index < 0)
            return SWMM_ERR_BADPARAM;
        cfg.radiative.sw_mode = ShortwaveMode::TIMESERIES;
        break;
    case SWMM_HEAT_SW_COMPUTED:
        // The §2.5 trap, enforced at the API exactly as at the parser:
        // no coordinates, no COMPUTED. Never fall back on the SNOWMELT
        // latitude — it defaults to 0 and would model equatorial noon.
        if (!cfg.solar.has_latitude || !cfg.solar.has_longitude)
            return SWMM_ERR_BADPARAM;
        cfg.radiative.sw_mode = ShortwaveMode::COMPUTED;
        break;
    default:
        return SWMM_ERR_BADINDEX;
    }
    cfg.configured = true;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_set_shortwave_timeseries(SWMM_Engine engine, const char* name) {
    CHECK_HANDLE(engine);
    if (name == nullptr || *name == '\0')
        return SWMM_ERR_BADPARAM;
    auto& ctx = to_engine(engine)->context();
    // BADPARAM, not BADINDEX: this is a NAME that did not resolve, and the
    // sibling convention reserves BADINDEX for out-of-range integers
    // (openswmm_gages_impl.cpp:121, openswmm_api_common.hpp:74).
    const int ts = ctx.find_timeseries(name);
    if (ts < 0)
        return SWMM_ERR_BADPARAM;
    ctx.heat_config.radiative.sw_ts_index = ts;
    ctx.heat_config.radiative.sw_mode = ShortwaveMode::TIMESERIES;
    ctx.heat_config.configured = true;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_get_shortwave_timeseries(SWMM_Engine engine, char* buf, int buflen) {
    CHECK_HANDLE(engine);
    if (buf == nullptr || buflen <= 0)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    ts_name_out(ctx, ctx.heat_config.radiative.sw_ts_index, buf, buflen);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_get_current_shortwave(SWMM_Engine engine, double* wm2) {
    CHECK_HANDLE(engine);
    if (wm2 == nullptr)
        return SWMM_ERR_BADPARAM;
    // `shortwave_now` carries a NEGATIVE "not yet resolved" sentinel
    // internally (HeatData.hpp). The documented API contract is 0 before
    // the first step, so the sentinel is folded here rather than leaking a
    // magic number to callers.
    const double sw = to_engine(engine)->context().heat_state.shortwave_now;
    *wm2 = (sw < 0.0) ? 0.0 : sw;
    return SWMM_OK;
}

// ===========================================================================
// [SOLAR_RADIATION]
// ===========================================================================

SWMM_ENGINE_API int swmm_heat_get_solar(SWMM_Engine engine, int param, double* value) {
    CHECK_HANDLE(engine);
    if (value == nullptr)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    const auto& sc = ctx.heat_config.solar;
    if (ctx.snowpacks.config.site) {
        const auto& site = *ctx.snowpacks.config.site;
        if (param == SWMM_HEAT_SOLAR_LATITUDE) {
            *value = site.latitude;
            return SWMM_OK;
        }
        if (param == SWMM_HEAT_SOLAR_LONGITUDE) {
            *value = site.longitude;
            return SWMM_OK;
        }
        if (param == SWMM_HEAT_SOLAR_TIMEZONE) {
            *value = site.timezone;
            return SWMM_OK;
        }
        if (param == SWMM_HEAT_SOLAR_ELEVATION) {
            *value = site.elevation;
            return SWMM_OK;
        }
    }
    switch (param) {
    case SWMM_HEAT_SOLAR_LATITUDE:
        *value = sc.latitude_deg;
        break;
    case SWMM_HEAT_SOLAR_LONGITUDE:
        *value = sc.longitude_deg;
        break;
    case SWMM_HEAT_SOLAR_TIMEZONE:
        *value = sc.timezone_hours;
        break;
    case SWMM_HEAT_SOLAR_ELEVATION:
        *value = sc.elevation_m;
        break;
    case SWMM_HEAT_SOLAR_TURBIDITY_380:
        *value = sc.aod380;
        break;
    case SWMM_HEAT_SOLAR_TURBIDITY_500:
        *value = sc.aod500;
        break;
    case SWMM_HEAT_SOLAR_PRECIP_WATER:
        *value = sc.precip_water_cm;
        break;
    case SWMM_HEAT_SOLAR_OZONE:
        *value = sc.ozone_cm;
        break;
    case SWMM_HEAT_SOLAR_GROUND_ALBEDO:
        *value = sc.ground_albedo;
        break;
    default:
        return SWMM_ERR_BADINDEX;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_set_solar(SWMM_Engine engine, int param, double value) {
    CHECK_HANDLE(engine);
    if (!std::isfinite(value))
        return SWMM_ERR_BADPARAM;
    auto& cfg = to_engine(engine)->context().heat_config;
    auto& sc = cfg.solar;
    switch (param) {
    case SWMM_HEAT_SOLAR_LATITUDE:
        if (value < -90.0 || value > 90.0)
            return SWMM_ERR_BADPARAM;
        sc.latitude_deg = value;
        sc.has_latitude = true; // what COMPUTED checks for
        break;
    case SWMM_HEAT_SOLAR_LONGITUDE:
        if (value < -180.0 || value > 180.0)
            return SWMM_ERR_BADPARAM;
        sc.longitude_deg = value;
        sc.has_longitude = true;
        break;
    case SWMM_HEAT_SOLAR_TIMEZONE:
        if (value < -14.0 || value > 14.0)
            return SWMM_ERR_BADPARAM;
        sc.timezone_hours = value;
        sc.has_timezone = true;
        break;
    case SWMM_HEAT_SOLAR_ELEVATION:
        // The SAME band the parser enforces. This used to refuse only
        // absurd positives, on the theory that a negative was the
        // "use climate elev" sentinel — but that sentinel is gone
        // (SolarConfig::has_elevation), and the divergence contradicted
        // this file's own docblock.
        if (value < -500.0 || value > 9000.0)
            return SWMM_ERR_BADPARAM;
        sc.elevation_m = value;
        sc.has_elevation = true;
        break;
    case SWMM_HEAT_SOLAR_TURBIDITY_380:
        if (value < 0.0)
            return SWMM_ERR_BADPARAM;
        sc.aod380 = value;
        break;
    case SWMM_HEAT_SOLAR_TURBIDITY_500:
        if (value < 0.0)
            return SWMM_ERR_BADPARAM;
        sc.aod500 = value;
        break;
    case SWMM_HEAT_SOLAR_PRECIP_WATER:
        if (value < 0.0)
            return SWMM_ERR_BADPARAM;
        sc.precip_water_cm = value;
        break;
    case SWMM_HEAT_SOLAR_OZONE:
        if (value < 0.0)
            return SWMM_ERR_BADPARAM;
        sc.ozone_cm = value;
        break;
    case SWMM_HEAT_SOLAR_GROUND_ALBEDO:
        if (!frac_ok(value))
            return SWMM_ERR_BADPARAM;
        sc.ground_albedo = value;
        break;
    default:
        return SWMM_ERR_BADINDEX;
    }
    auto& site = to_engine(engine)->context().snowpacks.config.site;
    if (site) {
        if (param == SWMM_HEAT_SOLAR_LATITUDE)
            site->latitude = value;
        if (param == SWMM_HEAT_SOLAR_LONGITUDE)
            site->longitude = value;
        if (param == SWMM_HEAT_SOLAR_TIMEZONE)
            site->timezone = value;
        if (param == SWMM_HEAT_SOLAR_ELEVATION)
            site->elevation = value;
    }
    cfg.configured = true;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_get_solar_sited(SWMM_Engine engine, int* sited) {
    CHECK_HANDLE(engine);
    if (sited == nullptr)
        return SWMM_ERR_BADPARAM;
    const auto& sc = to_engine(engine)->context().heat_config.solar;
    *sited = (to_engine(engine)->context().snowpacks.config.site ||
              (sc.has_latitude && sc.has_longitude))
                 ? 1
                 : 0;
    return SWMM_OK;
}

// ===========================================================================
// [CLOUD_COVER]
// ===========================================================================

SWMM_ENGINE_API int swmm_heat_get_cloud_configured(SWMM_Engine engine, int* configured) {
    CHECK_HANDLE(engine);
    if (configured == nullptr)
        return SWMM_ERR_BADPARAM;
    *configured = to_engine(engine)->context().heat_config.cloud.configured ? 1 : 0;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_get_cloud(SWMM_Engine engine, int param, double* value) {
    CHECK_HANDLE(engine);
    if (value == nullptr)
        return SWMM_ERR_BADPARAM;
    const auto& cc = to_engine(engine)->context().heat_config.cloud;
    switch (param) {
    case SWMM_HEAT_CLOUD_FRACTION:
        *value = cc.fraction;
        break;
    case SWMM_HEAT_CLOUD_SW_ATTEN_K:
        *value = cc.sw_atten_k;
        break;
    case SWMM_HEAT_CLOUD_SW_ATTEN_N:
        *value = cc.sw_atten_n;
        break;
    case SWMM_HEAT_CLOUD_LW_CLOUD_K:
        *value = cc.lw_cloud_k;
        break;
    default:
        return SWMM_ERR_BADINDEX;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_set_cloud(SWMM_Engine engine, int param, double value) {
    CHECK_HANDLE(engine);
    auto& cfg = to_engine(engine)->context().heat_config;
    auto& cc = cfg.cloud;
    switch (param) {
    case SWMM_HEAT_CLOUD_FRACTION:
        // Refused, not clamped: a 75 meant as 75% must not quietly
        // become an overcast sky that looks deliberate.
        if (!frac_ok(value))
            return SWMM_ERR_BADPARAM;
        cc.fraction = value;
        cc.use_timeseries = false;
        break;
    case SWMM_HEAT_CLOUD_SW_ATTEN_K:
        if (value < 0.0)
            return SWMM_ERR_BADPARAM;
        cc.sw_atten_k = value;
        break;
    case SWMM_HEAT_CLOUD_SW_ATTEN_N:
        if (value < 0.0)
            return SWMM_ERR_BADPARAM;
        cc.sw_atten_n = value;
        break;
    case SWMM_HEAT_CLOUD_LW_CLOUD_K:
        if (value < 0.0)
            return SWMM_ERR_BADPARAM;
        cc.lw_cloud_k = value;
        break;
    default:
        return SWMM_ERR_BADINDEX;
    }
    cc.configured = true;
    cfg.configured = true;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_set_cloud_timeseries(SWMM_Engine engine, const char* name) {
    CHECK_HANDLE(engine);
    if (name == nullptr || *name == '\0')
        return SWMM_ERR_BADPARAM;
    auto& ctx = to_engine(engine)->context();
    const int ts = ctx.find_timeseries(name); // BADPARAM: see above
    if (ts < 0)
        return SWMM_ERR_BADPARAM;
    auto& cc = ctx.heat_config.cloud;
    cc.ts_index = ts;
    cc.use_timeseries = true;
    cc.configured = true;
    ctx.heat_config.configured = true;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_get_cloud_timeseries(SWMM_Engine engine, char* buf, int buflen) {
    CHECK_HANDLE(engine);
    if (buf == nullptr || buflen <= 0)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    ts_name_out(ctx, ctx.heat_config.cloud.ts_index, buf, buflen);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_clear_cloud(SWMM_Engine engine) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    // Whole-struct reset, not field-by-field: the coefficients go back to
    // their documented defaults along with the fraction, so "clear" means
    // the same thing as "no [CLOUD_COVER] section" rather than "the
    // section, with the last k you happened to type".
    ctx.heat_config.cloud = openswmm::CloudConfig{};
    ctx.heat_state.cloud_now = 0.0;
    // Back to unresolved, not to the last CLOUDED value: the cached
    // shortwave was attenuated by the cloud cover just removed, and a
    // reader between now and the next step should not see it.
    ctx.heat_state.shortwave_now = -1.0;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_get_current_cloud(SWMM_Engine engine, double* fraction) {
    CHECK_HANDLE(engine);
    if (fraction == nullptr)
        return SWMM_ERR_BADPARAM;
    *fraction = to_engine(engine)->context().heat_state.cloud_now;
    return SWMM_OK;
}

/* -------------------------------------------------------- [HEAT_SOURCES]
 *
 * Every refusal mirrors HeatComponent.cpp's parser, so the deck and the API
 * agree about what a model may contain. Values are refused, never clamped,
 * and a refused call does not mutate — the half-apply the radiative setter's
 * comment names.
 */

SWMM_ENGINE_API int swmm_heat_source_count(SWMM_Engine engine, int* count) {
    CHECK_HANDLE(engine);
    if (count == nullptr)
        return SWMM_ERR_BADPARAM;
    // A fixed enum extent, not a parsed list: this answers on a model with
    // no heat configured, which is the MCP's first call on most models.
    *count = static_cast<int>(HeatSource::COUNT_);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_get_source_temp(SWMM_Engine engine, int source, double* temp_c) {
    CHECK_HANDLE(engine);
    if (temp_c == nullptr)
        return SWMM_ERR_BADPARAM;
    if (!source_ok(source))
        return SWMM_ERR_BADINDEX;
    *temp_c =
        to_engine(engine)->context().heat_config.global_temp[static_cast<std::size_t>(source)];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_set_source_temp(SWMM_Engine engine, int source, double temp_c) {
    CHECK_HANDLE(engine);
    if (!source_ok(source))
        return SWMM_ERR_BADINDEX;
    if (!temp_ok(temp_c))
        return SWMM_ERR_BADPARAM;
    auto& cfg = to_engine(engine)->context().heat_config;
    const auto us = static_cast<std::size_t>(source);
    cfg.global_temp[us] = temp_c;
    cfg.configured_source[us] = true;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_get_source_configured(SWMM_Engine engine, int source,
                                                    int* configured) {
    CHECK_HANDLE(engine);
    if (configured == nullptr)
        return SWMM_ERR_BADPARAM;
    if (!source_ok(source))
        return SWMM_ERR_BADINDEX;
    *configured =
        to_engine(engine)->context().heat_config.configured_source[static_cast<std::size_t>(source)]
            ? 1
            : 0;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_clear_source_temp(SWMM_Engine engine, int source) {
    CHECK_HANDLE(engine);
    if (!source_ok(source))
        return SWMM_ERR_BADINDEX;
    auto& cfg = to_engine(engine)->context().heat_config;
    const auto us = static_cast<std::size_t>(source);
    cfg.global_temp[us] = HeatConfigData::kDefaultTemp;
    cfg.configured_source[us] = false;
    // NODE overrides are deliberately untouched: they are separate rows, and
    // removing model the caller did not name is the data-loss shape this
    // program has already paid for once (the embedded-section round).
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_node_override_count(SWMM_Engine engine, int* count) {
    CHECK_HANDLE(engine);
    if (count == nullptr)
        return SWMM_ERR_BADPARAM;
    *count = static_cast<int>(to_engine(engine)->context().heat_config.node_over_source.size());
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_get_node_override(SWMM_Engine engine, int index, int* source,
                                                int* node, double* temp_c) {
    CHECK_HANDLE(engine);
    const auto& cfg = to_engine(engine)->context().heat_config;
    if (index < 0 || static_cast<std::size_t>(index) >= cfg.node_over_source.size())
        return SWMM_ERR_BADINDEX;
    const auto ui = static_cast<std::size_t>(index);
    if (source)
        *source = cfg.node_over_source[ui];
    if (node)
        *node = cfg.node_over_node[ui];
    if (temp_c)
        *temp_c = cfg.node_over_temp[ui];
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_set_node_override(SWMM_Engine engine, int source, int node,
                                                double temp_c) {
    CHECK_HANDLE(engine);
    if (!source_ok(source))
        return SWMM_ERR_BADINDEX;
    // H1 scope, refused rather than deferred silently — the same answer the
    // deck gets from HeatComponent.cpp ("NODE scope applies to DWF and
    // EXTERNAL_INFLOW in H1").
    if (!node_scope_ok(source))
        return SWMM_ERR_BADPARAM;
    if (!temp_ok(temp_c))
        return SWMM_ERR_BADPARAM;
    auto& ctx = to_engine(engine)->context();
    if (node < 0 || node >= ctx.n_nodes())
        return SWMM_ERR_BADINDEX;
    auto& cfg = ctx.heat_config;
    // ALL checks precede any mutation. Written the other way round this
    // would refuse the call and keep the write.
    for (std::size_t i = 0; i < cfg.node_over_source.size(); ++i)
        if (cfg.node_over_source[i] == source && cfg.node_over_node[i] == node) {
            // Update, not refuse. The parser refuses a duplicate ROW because
            // one deck cannot mean two temperatures; an API caller setting
            // the same pair twice is editing, and refusing would leave the
            // editor unable to change a value it had just written. The
            // invariant — one row per (source, node) — is identical.
            cfg.node_over_temp[i] = temp_c;
            return SWMM_OK;
        }
    cfg.node_over_source.push_back(source);
    cfg.node_over_node.push_back(node);
    cfg.node_over_temp.push_back(temp_c);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_remove_node_override(SWMM_Engine engine, int index) {
    CHECK_HANDLE(engine);
    auto& cfg = to_engine(engine)->context().heat_config;
    if (index < 0 || static_cast<std::size_t>(index) >= cfg.node_over_source.size())
        return SWMM_ERR_BADINDEX;
    const auto ui = static_cast<std::ptrdiff_t>(index);
    cfg.node_over_source.erase(cfg.node_over_source.begin() + ui);
    cfg.node_over_node.erase(cfg.node_over_node.begin() + ui);
    cfg.node_over_temp.erase(cfg.node_over_temp.begin() + ui);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_get_effective_source_temp(SWMM_Engine engine, int source, int node,
                                                        double* temp_c) {
    CHECK_HANDLE(engine);
    if (temp_c == nullptr)
        return SWMM_ERR_BADPARAM;
    if (!source_ok(source))
        return SWMM_ERR_BADINDEX;
    auto& ctx = to_engine(engine)->context();
    if (node < 0 || node >= ctx.n_nodes())
        return SWMM_ERR_BADINDEX;
    // Delegate to the engine's own resolver rather than re-deriving the
    // override-beats-global precedence here: two copies of a precedence rule
    // drift, and the API's copy would drift silently.
    *temp_c = ctx.heat_config.source_temp(static_cast<HeatSource>(source), node);
    return SWMM_OK;
}

// ---------------------------------------------------------------------------
// [SEDIMENT_EXCHANGE] and per-element overrides
// ---------------------------------------------------------------------------

namespace {

using openswmm::HeatAttr;
using openswmm::HeatScope;

static_assert(
    SWMM_HEAT_ATTR_SEDIMENT_SPECIFIC_HEAT == static_cast<int>(HeatAttr::SED_SPECIFIC_HEAT) &&
        SWMM_HEAT_ATTR_THERMAL_DIFFUSIVITY == static_cast<int>(HeatAttr::SED_THERMAL_DIFFUSIVITY) &&
        SWMM_HEAT_ATTR_LANDCOVER_TEMPERATURE == static_cast<int>(HeatAttr::LANDCOVER_TEMP) &&
        SWMM_HEAT_ATTR_MESH_POROSITY == static_cast<int>(HeatAttr::SED_MESH_POROSITY) &&
        SWMM_HEAT_ATTR_GROUND_SOURCE == static_cast<int>(HeatAttr::SED_GROUND_SOURCE) &&
        SWMM_HEAT_ATTR_GROUND_SOURCE + 1 == static_cast<int>(HeatAttr::COUNT_),
    "SWMM_HeatAttr must mirror openswmm::HeatAttr");
static_assert(SWMM_HEAT_SCOPE_TAG == static_cast<int>(HeatScope::TAG) &&
                  SWMM_HEAT_SCOPE_NODE == static_cast<int>(HeatScope::NODE) &&
                  SWMM_HEAT_SCOPE_LINK == static_cast<int>(HeatScope::LINK) &&
                  SWMM_HEAT_SCOPE_CELL2D == static_cast<int>(HeatScope::CELL2D) &&
                  SWMM_HEAT_SCOPE_MESH_TAG == static_cast<int>(HeatScope::MESH_TAG),
              "SWMM_HeatOverrideScope must mirror openswmm::HeatScope");

/**
 * @brief Map a global sediment parameter to its shared override attribute.
 *
 * @param[in] param Public SWMM_HEAT_SED_* parameter ordinal.
 * @return Matching HeatAttr integer, or -1 when no shared attribute exists (including temperature
 *     parameters).
 */
int sediment_attr(int param) {
    switch (param) {
    case SWMM_HEAT_SED_THERMAL_DIFFUSIVITY:
        return static_cast<int>(HeatAttr::SED_THERMAL_DIFFUSIVITY);
    case SWMM_HEAT_SED_SOLUTE_DIFFUSIVITY:
        return static_cast<int>(HeatAttr::SED_SOLUTE_DIFFUSIVITY);
    case SWMM_HEAT_SED_BED_THICKNESS:
        return static_cast<int>(HeatAttr::SED_BED_THICKNESS);
    case SWMM_HEAT_SED_GROUND_DEPTH:
        return static_cast<int>(HeatAttr::SED_GROUND_DEPTH);
    case SWMM_HEAT_SED_HYPORHEIC_VELOCITY:
        return static_cast<int>(HeatAttr::SED_HYPORHEIC_VELOCITY);
    case SWMM_HEAT_SED_DENSITY:
        return static_cast<int>(HeatAttr::SED_DENSITY);
    case SWMM_HEAT_SED_SPECIFIC_HEAT:
        return static_cast<int>(HeatAttr::SED_SPECIFIC_HEAT);
    case SWMM_HEAT_SED_MESH_POROSITY:
        return static_cast<int>(HeatAttr::SED_MESH_POROSITY);
    case SWMM_HEAT_SED_GROUND_SOURCE:
        return static_cast<int>(HeatAttr::SED_GROUND_SOURCE);
    default:
        return -1;
    }
}

/**
 * @brief Clear resolved heat override caches and rebuild them from authored rows.
 *
 * Clears all five caches before resolution, including when authored rows are empty. Does not itself
 * roll back a failed resolution or append diagnostics to ctx; allocation/resolver exceptions
 * propagate.
 *
 * @param[in,out] ctx Borrowed context with coherent registries/2D attachments; resolved per-element
 *     arrays are replaced.
 * @return Owned diagnostics returned by resolveHeatOverrides.
 */
std::vector<std::string> reresolve(openswmm::SimulationContext& ctx) {
    auto& ov = ctx.heat_config.overrides;
    ov.rad_link.clear();
    ov.rad_node.clear();
    ov.sed_link.clear();
    ov.rad_cell.clear();
    ov.sed_cell.clear();
    return openswmm::transport::heat::resolveHeatOverrides(ctx);
}

} // namespace

SWMM_ENGINE_API int swmm_heat_ground_source_configured(SWMM_Engine engine, int* configured) {
    CHECK_HANDLE(engine);
    if (!configured)
        return SWMM_ERR_BADPARAM;
    *configured = to_engine(engine)->context().heat_config.sediment.ground_source_configured;
    return SWMM_OK;
}
SWMM_ENGINE_API int swmm_heat_clear_ground_source(SWMM_Engine engine) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    try {
        auto before = ctx.heat_config;
        try {
            ctx.heat_config.sediment.mesh_ground = false;
            ctx.heat_config.sediment.ground_source_configured = false;
            if (reresolve(ctx).empty())
                return SWMM_OK;
            ctx.heat_config = std::move(before);
            return SWMM_ERR_BADPARAM;
        } catch (...) {
            ctx.heat_config = std::move(before);
            throw;
        }
    } catch (const std::bad_alloc&) {
        return SWMM_ERR_NOMEM;
    } catch (...) {
        return SWMM_ERR_INTERNAL;
    }
}

SWMM_ENGINE_API int swmm_heat_get_sediment(SWMM_Engine engine, int param, double* value) {
    CHECK_HANDLE(engine);
    if (value == nullptr)
        return SWMM_ERR_BADPARAM;
    const auto& sd = to_engine(engine)->context().heat_config.sediment;
    switch (param) {
    case SWMM_HEAT_SED_THERMAL_DIFFUSIVITY:
        *value = sd.thermal_diffusivity;
        break;
    case SWMM_HEAT_SED_SOLUTE_DIFFUSIVITY:
        *value = sd.solute_diffusivity;
        break;
    case SWMM_HEAT_SED_BED_THICKNESS:
        *value = sd.bed_thickness;
        break;
    case SWMM_HEAT_SED_GROUND_DEPTH:
        *value = sd.ground_depth;
        break;
    case SWMM_HEAT_SED_GROUND_TEMPERATURE:
        *value = sd.ground_temp;
        break;
    case SWMM_HEAT_SED_HYPORHEIC_VELOCITY:
        *value = sd.hyporheic_velocity;
        break;
    case SWMM_HEAT_SED_DENSITY:
        *value = sd.sed_density;
        break;
    case SWMM_HEAT_SED_SPECIFIC_HEAT:
        *value = sd.sed_specific_heat;
        break;
    case SWMM_HEAT_SED_INITIAL_TEMPERATURE:
        *value = sd.initial_temp;
        break;
    case SWMM_HEAT_SED_MESH_POROSITY:
        *value = sd.mesh_porosity;
        break;
    case SWMM_HEAT_SED_GROUND_SOURCE:
        *value = sd.mesh_ground ? 1 : 0;
        break;
    default:
        return SWMM_ERR_BADINDEX;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_set_sediment(SWMM_Engine engine, int param, double value) {
    CHECK_HANDLE(engine);
    if (param < SWMM_HEAT_SED_THERMAL_DIFFUSIVITY || param > SWMM_HEAT_SED_GROUND_SOURCE)
        return SWMM_ERR_BADINDEX;
    if (!std::isfinite(value))
        return SWMM_ERR_BADPARAM;
    const int attr = sediment_attr(param);
    // ALL checks precede the mutation (the half-apply rule of this file).
    if (attr >= 0 && !openswmm::transport::heatAttrValueOk(static_cast<HeatAttr>(attr), value))
        return SWMM_ERR_BADPARAM;
    auto& ctx = to_engine(engine)->context();
    if (param == SWMM_HEAT_SED_GROUND_SOURCE) {
        CHECK_EDITABLE(ctx);
    }
    if (param == SWMM_HEAT_SED_BED_THICKNESS && !ctx.heat_state.mesh_contact_link.empty()) {
        CHECK_EDITABLE(ctx);
    }
#ifdef OPENSWMM_HAS_2D
    if (ctx.twod_io.options && ctx.twod_io.options->coupled_heat &&
        ctx.twod_io.options->bed_heat_model > 0 &&
        (param == SWMM_HEAT_SED_BED_THICKNESS || param == SWMM_HEAT_SED_DENSITY ||
         param == SWMM_HEAT_SED_SPECIFIC_HEAT || param == SWMM_HEAT_SED_MESH_POROSITY ||
         param == SWMM_HEAT_SED_INITIAL_TEMPERATURE ||
         (ctx.twod_io.options->bed_heat_model == 2 &&
          (param == SWMM_HEAT_SED_GROUND_DEPTH || param == SWMM_HEAT_SED_THERMAL_DIFFUSIVITY)))) {
        CHECK_EDITABLE(ctx);
    }
#endif
    auto& sd = ctx.heat_config.sediment;
    switch (param) {
    case SWMM_HEAT_SED_THERMAL_DIFFUSIVITY:
        sd.thermal_diffusivity = value;
        break;
    case SWMM_HEAT_SED_SOLUTE_DIFFUSIVITY:
        sd.solute_diffusivity = value;
        break;
    case SWMM_HEAT_SED_BED_THICKNESS:
        sd.bed_thickness = value;
        break;
    case SWMM_HEAT_SED_GROUND_DEPTH:
        sd.ground_depth = value;
        break;
    case SWMM_HEAT_SED_GROUND_TEMPERATURE:
        sd.ground_temp = value;
        sd.ground_ts_index = -1; // the constant spelling replaces a series
        sd.has_ground_temp = true;
        break;
    case SWMM_HEAT_SED_HYPORHEIC_VELOCITY:
        sd.hyporheic_velocity = value;
        break;
    case SWMM_HEAT_SED_DENSITY:
        sd.sed_density = value;
        break;
    case SWMM_HEAT_SED_SPECIFIC_HEAT:
        sd.sed_specific_heat = value;
        break;
    case SWMM_HEAT_SED_MESH_POROSITY:
        sd.mesh_porosity = value;
        break;
    case SWMM_HEAT_SED_GROUND_SOURCE:
        sd.mesh_ground = value != 0;
        sd.ground_source_configured = true;
        break;
    case SWMM_HEAT_SED_INITIAL_TEMPERATURE:
        sd.initial_temp = value;
        sd.has_initial_temp = true;
        break;
    default:
        break;
    }
    ctx.heat_config.configured = true;
    // Per-link sediment configs are copies of the GLOBAL base taken at
    // resolution; refresh them so an overridden link keeps the new base for
    // every attribute it does not override.
    if (!ctx.heat_config.overrides.rows.empty())
        reresolve(ctx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_get_sediment_ground_timeseries(SWMM_Engine engine, char* buf,
                                                             int buflen) {
    CHECK_HANDLE(engine);
    if (buf == nullptr || buflen <= 0)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    ts_name_out(ctx, ctx.heat_config.sediment.ground_ts_index, buf, buflen);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_set_sediment_ground_timeseries(SWMM_Engine engine, const char* name) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    auto& sd = ctx.heat_config.sediment;
    if (name == nullptr || *name == '\0') {
        sd.ground_ts_index = -1;
        return SWMM_OK;
    }
    const int ts = ctx.find_timeseries(name);
    if (ts < 0)
        return SWMM_ERR_BADPARAM;
    sd.ground_ts_index = ts;
    sd.has_ground_temp = true;
    ctx.heat_config.configured = true;
    if (!ctx.heat_config.overrides.rows.empty())
        reresolve(ctx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_element_override_count(SWMM_Engine engine, int* count) {
    CHECK_HANDLE(engine);
    if (count == nullptr)
        return SWMM_ERR_BADPARAM;
    *count = static_cast<int>(to_engine(engine)->context().heat_config.overrides.rows.size());
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_get_element_override(SWMM_Engine engine, int index, int* attr,
                                                   int* scope, char* name, int name_len,
                                                   double* value) {
    CHECK_HANDLE(engine);
    const auto& rows = to_engine(engine)->context().heat_config.overrides.rows;
    if (index < 0 || index >= static_cast<int>(rows.size()))
        return SWMM_ERR_BADINDEX;
    const auto& r = rows[static_cast<std::size_t>(index)];
    if (attr)
        *attr = static_cast<int>(r.attr);
    if (scope)
        *scope = static_cast<int>(r.scope);
    if (value)
        *value = r.value;
    if (name && name_len > 0) {
        const auto n = std::min(static_cast<std::size_t>(name_len - 1), r.name.size());
        std::memcpy(name, r.name.data(), n);
        name[n] = '\0';
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_set_element_override(SWMM_Engine engine, int attr, int scope,
                                                   const char* name, double value) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    if (attr < 0 || attr >= static_cast<int>(HeatAttr::COUNT_))
        return SWMM_ERR_BADINDEX;
    if (scope != SWMM_HEAT_SCOPE_TAG && scope != SWMM_HEAT_SCOPE_NODE &&
        scope != SWMM_HEAT_SCOPE_LINK && scope != SWMM_HEAT_SCOPE_CELL2D &&
        scope != SWMM_HEAT_SCOPE_MESH_TAG)
        return SWMM_ERR_BADPARAM;
    if (name == nullptr || *name == '\0')
        return SWMM_ERR_BADPARAM;
    const auto a = static_cast<HeatAttr>(attr);
    // The bed zone exists beneath conduits only (parser rule).
    if (openswmm::isSedimentAttr(a) && scope == SWMM_HEAT_SCOPE_NODE)
        return SWMM_ERR_BADPARAM;
    if (a == HeatAttr::SED_GROUND_SOURCE && scope != SWMM_HEAT_SCOPE_TAG &&
        scope != SWMM_HEAT_SCOPE_LINK)
        return SWMM_ERR_BADPARAM;
    if (!openswmm::transport::heatAttrValueOk(a, value))
        return SWMM_ERR_BADPARAM;

    auto& cfg = ctx.heat_config;
    const auto before = cfg;
    const auto sc = static_cast<HeatScope>(scope);
    bool updated = false;
    for (auto& r : cfg.overrides.rows)
        if (r.attr == a && r.scope == sc && r.name == name) {
            r.value = value; // an edit, not the duplicate the parser refuses
            updated = true;
            break;
        }
    if (!updated)
        cfg.overrides.rows.push_back(openswmm::HeatOverrideRow{a, sc, name, value});
    cfg.configured = true;
    if (!reresolve(ctx).empty()) { // unknown element or tag: leave no trace
        cfg = before;
        return SWMM_ERR_BADPARAM;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_remove_element_override(SWMM_Engine engine, int index) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    auto& rows = ctx.heat_config.overrides.rows;
    if (index < 0 || index >= static_cast<int>(rows.size()))
        return SWMM_ERR_BADINDEX;
    rows.erase(rows.begin() + index);
    reresolve(ctx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_get_effective_element(SWMM_Engine engine, int attr, int scope,
                                                    const char* name, double* value, int* source,
                                                    char* source_name, int source_name_len) {
    CHECK_HANDLE(engine);
    if (!name || !value || !source || attr < 0 || attr > SWMM_HEAT_ATTR_GROUND_SOURCE ||
        (scope != SWMM_HEAT_SCOPE_NODE && scope != SWMM_HEAT_SCOPE_LINK &&
         scope != SWMM_HEAT_SCOPE_CELL2D) ||
        (scope == SWMM_HEAT_SCOPE_NODE && attr >= SWMM_HEAT_ATTR_THERMAL_DIFFUSIVITY))
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    const bool link = scope == SWMM_HEAT_SCOPE_LINK;
    const bool cell = scope == SWMM_HEAT_SCOPE_CELL2D;
    int index = link ? ctx.link_names.find(name) : ctx.node_names.find(name);
    std::string tag;
    if (cell) {
#ifdef OPENSWMM_HAS_2D
        int id = 0;
        const std::string text(name);
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), id);
        const auto* mesh = ctx.twod_io.mesh;
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || !mesh ||
            id < 1 || id > mesh->n_cells())
            return SWMM_ERR_BADINDEX;
        index = id - 1;
        tag = std::size_t(index) < mesh->tri_tag.size() ? mesh->tri_tag[index] : "";
#else
        return SWMM_ERR_PLUGIN;
#endif
    }
    if (index < 0)
        return SWMM_ERR_BADINDEX;
    const auto& tags = link ? ctx.links.tags : ctx.nodes.tags;
    if (!cell)
        tag = std::size_t(index) < tags.size() ? tags[std::size_t(index)] : "";
    int rc = SWMM_OK;
    if (attr <= SWMM_HEAT_ATTR_EMISS_LANDCOVER)
        rc = swmm_heat_get_radiative(engine, attr + 1, value);
    else if (attr == SWMM_HEAT_ATTR_LANDCOVER_TEMPERATURE)
        rc = swmm_heat_get_radiative(engine, SWMM_HEAT_RAD_LANDCOVER_TEMPERATURE, value);
    else {
        const int params[] = {SWMM_HEAT_SED_THERMAL_DIFFUSIVITY,
                              SWMM_HEAT_SED_SOLUTE_DIFFUSIVITY,
                              SWMM_HEAT_SED_BED_THICKNESS,
                              SWMM_HEAT_SED_GROUND_DEPTH,
                              SWMM_HEAT_SED_GROUND_TEMPERATURE,
                              SWMM_HEAT_SED_HYPORHEIC_VELOCITY,
                              SWMM_HEAT_SED_DENSITY,
                              SWMM_HEAT_SED_SPECIFIC_HEAT,
                              SWMM_HEAT_SED_MESH_POROSITY,
                              SWMM_HEAT_SED_GROUND_SOURCE};
        rc = swmm_heat_get_sediment(engine, params[attr - SWMM_HEAT_ATTR_THERMAL_DIFFUSIVITY],
                                    value);
    }
    if (rc != SWMM_OK)
        return rc;
    *source = 0;
    std::string origin = "Global";
    for (int pass = 0; pass < 2; ++pass)
        for (const auto& row : ctx.heat_config.overrides.rows) {
            if (static_cast<int>(row.attr) != attr)
                continue;
            if ((pass == 0 && row.scope == (cell ? HeatScope::MESH_TAG : HeatScope::TAG) &&
                 row.name == tag) ||
                (pass == 1 && static_cast<int>(row.scope) == scope && row.name == name)) {
                *value = row.value;
                *source = static_cast<int>(row.scope);
                origin = row.name;
            }
        }
    if (attr == SWMM_HEAT_ATTR_LANDCOVER_TEMPERATURE && std::isnan(*value)) {
        *source = 4;
        origin = "Air temperature";
    }
    if (attr == SWMM_HEAT_ATTR_GROUND_TEMPERATURE) {
        char series[512]{};
        if (swmm_heat_get_sediment_ground_timeseries(engine, series, sizeof series) == SWMM_OK &&
            series[0]) {
            *value = std::numeric_limits<double>::quiet_NaN();
            *source = 5;
            origin = series;
        }
    }
    if (source_name && source_name_len > 0) {
        const auto n = std::min(origin.size(), std::size_t(source_name_len - 1));
        std::memcpy(source_name, origin.data(), n);
        source_name[n] = '\0';
    }
    return SWMM_OK;
}

// Configuration transactions are restricted to the pre-run authoring state.
SWMM_ENGINE_API int swmm_hydrothermal_edit_atomic(SWMM_Engine engine, SWMM_HydrothermalEdit edit,
                                                  void* user) {
    CHECK_HANDLE(engine);
    if (!edit)
        return SWMM_ERR_BADPARAM;
    static thread_local bool active = false;
    if (active)
        return SWMM_ERR_LIFECYCLE;
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    try {
        Thermal2DAuthoring thermal_2d(ctx);
        double adjustments[4][12];
        double* adjustmentFields[] = {ctx.adjust_temp, ctx.adjust_evap, ctx.adjust_rain,
                                      ctx.adjust_hydcon};
        for (int i = 0; i < 4; ++i)
            std::copy_n(adjustmentFields[i], 12, adjustments[i]);
        auto options = ctx.options;
        auto climate = ctx.climate_state;
        auto snow = ctx.snowpacks.config;
        auto met = ctx.snowpacks.meteorology;
        auto heat = ctx.heat_config;
        auto components = ctx.process_component_specs;
        auto ard = ctx.ard_config; // ARD transport settings ([TRANSPORT_OPTIONS] and rows)
        const double shortwave = ctx.heat_state.shortwave_now;
        const double cloud = ctx.heat_state.cloud_now;
        struct Guard {
            bool& active;
            explicit Guard(bool& value) : active(value) { active = true; }
            ~Guard() { active = false; }
        } guard(active);
        int result = SWMM_ERR_BADPARAM;
        try {
            result = edit(engine, user);
        } catch (...) {
            result = SWMM_ERR_BADPARAM;
        }
        if (result != SWMM_OK) {
            thermal_2d.restore(ctx);
            for (int i = 0; i < 4; ++i)
                std::copy_n(adjustments[i], 12, adjustmentFields[i]);
            ctx.options = std::move(options);
            ctx.climate_state = std::move(climate);
            ctx.snowpacks.config = std::move(snow);
            ctx.snowpacks.meteorology = std::move(met);
            ctx.heat_config = std::move(heat);
            ctx.process_component_specs = std::move(components);
            ctx.ard_config = std::move(ard);
            ctx.heat_state.shortwave_now = shortwave;
            ctx.heat_state.cloud_now = cloud;
        }
        return result;
    } catch (const std::bad_alloc&) {
        return SWMM_ERR_NOMEM;
    } catch (...) {
        return SWMM_ERR_BADPARAM;
    }
}
SWMM_ENGINE_API int swmm_heat_get_dry_policy(SWMM_Engine engine, int* policy) {
    CHECK_HANDLE(engine);
    if (!policy)
        return SWMM_ERR_BADPARAM;
    *policy = static_cast<int>(to_engine(engine)->context().heat_config.dry_temp_policy);
    return SWMM_OK;
}
SWMM_ENGINE_API int swmm_heat_set_dry_policy(SWMM_Engine engine, int policy) {
    CHECK_HANDLE(engine);
    if (policy < 0 || policy > 2)
        return SWMM_ERR_BADPARAM;
    auto& cfg = to_engine(engine)->context().heat_config;
    cfg.dry_temp_policy = static_cast<openswmm::DryTempPolicy>(policy);
    cfg.configured = true;
    return SWMM_OK;
}
SWMM_ENGINE_API int swmm_heat_sediment_temperature_configured(SWMM_Engine engine, int param,
                                                              int* configured) {
    CHECK_HANDLE(engine);
    if (!configured)
        return SWMM_ERR_BADPARAM;
    const auto& sd = to_engine(engine)->context().heat_config.sediment;
    if (param == SWMM_HEAT_SED_GROUND_TEMPERATURE)
        *configured = sd.has_ground_temp;
    else if (param == SWMM_HEAT_SED_INITIAL_TEMPERATURE)
        *configured = sd.has_initial_temp;
    else
        return SWMM_ERR_BADINDEX;
    return SWMM_OK;
}
SWMM_ENGINE_API int swmm_heat_clear_sediment_temperature(SWMM_Engine engine, int param) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
#ifdef OPENSWMM_HAS_2D
    if (param == SWMM_HEAT_SED_INITIAL_TEMPERATURE && ctx.twod_io.options &&
        ctx.twod_io.options->coupled_heat && ctx.twod_io.options->bed_heat_model > 0) {
        CHECK_EDITABLE(ctx);
    }
#endif
    auto& cfg = ctx.heat_config;
    if (param == SWMM_HEAT_SED_GROUND_TEMPERATURE) {
        cfg.sediment.has_ground_temp = false;
        cfg.sediment.ground_temp = openswmm::SedimentConfig{}.ground_temp;
        cfg.sediment.ground_ts_index = -1;
    } else if (param == SWMM_HEAT_SED_INITIAL_TEMPERATURE) {
        cfg.sediment.has_initial_temp = false;
        cfg.sediment.initial_temp = openswmm::SedimentConfig{}.initial_temp;
    } else
        return SWMM_ERR_BADINDEX;
    cfg.overrides.sed_link.clear();
    openswmm::transport::heat::resolveHeatOverrides(ctx);
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_heat_get_lid_material(SWMM_Engine engine, double values[4]) {
    CHECK_HANDLE(engine);
    if (!values)
        return SWMM_ERR_BADPARAM;
    const auto& c = to_engine(engine)->context().heat_config.conduction;
    values[0] = c.water_conductivity;
    values[1] = c.sed_conductivity;
    values[2] = c.sed_density;
    values[3] = c.sed_specific_heat;
    return SWMM_OK;
}
SWMM_ENGINE_API int swmm_heat_clear_solar_site(SWMM_Engine engine) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    if (ctx.heat_config.radiative.sw_mode == ShortwaveMode::COMPUTED)
        return SWMM_ERR_BADPARAM;
    ctx.snowpacks.config.site.reset();
    auto& solar = ctx.heat_config.solar;
    solar.has_latitude = solar.has_longitude = solar.has_timezone = solar.has_elevation = false;
    return SWMM_OK;
}

namespace {
struct HeatSnapshot {
    SWMM_Engine owner;
    openswmm::HeatConfigData config;
    decltype(openswmm::surface::SnowConfig{}.site) site;
    std::vector<openswmm::ProcessComponentSpec> components;
    bool enabled;
    double shortwave, cloud;
    Thermal2DAuthoring thermal_2d;
};

using EngineContext = openswmm::SimulationContext;
struct ConfigurationSnapshot {
    SWMM_Engine owner = nullptr;
    decltype(std::declval<EngineContext>().options) options;
    decltype(std::declval<EngineContext>().climate_state) climate;
    decltype(std::declval<EngineContext>().snowpacks.config) snow;
    decltype(std::declval<EngineContext>().snowpacks.meteorology) meteorology;
    openswmm::HeatConfigData heat;
    decltype(std::declval<EngineContext>().process_component_specs) components;
    decltype(std::declval<EngineContext>().ard_config) ard; ///< ARD transport settings and rows
    decltype(std::declval<EngineContext>().rainfall_2d) rainfall_2d; ///< [2D_RAINFALL] rows
    std::array<std::array<double, 12>, 4> monthly_adjustments{};
    double shortwave_now = 0.0, cloud_now = 0.0;
    Thermal2DAuthoring thermal_2d;

    /**
     * @brief Copy configuration and selected current forcing values for same-engine restoration.
     *
     * Stores all four12-value climate adjustment arrays and shortwave/cloud forcing. Does not capture a
     * full runtime checkpoint, compiled components or attachment ownership. Owner must remain live for
     * subsequent restore; allocation can throw during construction.
     *
     * @param[in] engine Borrowed owner identity copied without validation or ownership transfer.
     * @param[in] ctx Borrowed model whose options/climate/snow/heat/components, ARD transport
     *     settings, monthly arrays and2D authoring are copied.
     */
    ConfigurationSnapshot(SWMM_Engine engine, const EngineContext& ctx)
        : owner(engine), options(ctx.options), climate(ctx.climate_state),
          snow(ctx.snowpacks.config), meteorology(ctx.snowpacks.meteorology), heat(ctx.heat_config),
          components(ctx.process_component_specs), ard(ctx.ard_config),
          rainfall_2d(ctx.rainfall_2d), shortwave_now(ctx.heat_state.shortwave_now),
          cloud_now(ctx.heat_state.cloud_now), thermal_2d(ctx) {
        const double* source[] = {ctx.adjust_temp, ctx.adjust_evap, ctx.adjust_rain,
                                  ctx.adjust_hydcon};
        for (int row = 0; row < 4; ++row)
            std::copy_n(source[row], 12, monthly_adjustments[row].begin());
    }
};
}
SWMM_ENGINE_API SWMM_HeatSnapshot swmm_heat_snapshot_create(SWMM_Engine engine) {
    if (!engine)
        return nullptr;
    const auto& ctx = to_engine(engine)->context();
    if (ctx.state != openswmm::EngineState::BUILDING && ctx.state != openswmm::EngineState::OPENED)
        return nullptr;
    try {
        return new HeatSnapshot{engine,
                                ctx.heat_config,
                                ctx.snowpacks.config.site,
                                ctx.process_component_specs,
                                ctx.options.heat_transport,
                                ctx.heat_state.shortwave_now,
                                ctx.heat_state.cloud_now,
                                Thermal2DAuthoring(ctx)};
    } catch (...) {
        return nullptr;
    }
}
SWMM_ENGINE_API int swmm_heat_snapshot_restore(SWMM_Engine engine, SWMM_HeatSnapshot snapshot) {
    CHECK_HANDLE(engine);
    if (!snapshot)
        return SWMM_ERR_BADPARAM;
    const auto& saved = *static_cast<HeatSnapshot*>(snapshot);
    if (saved.owner != engine)
        return SWMM_ERR_BADPARAM;
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    // Copy before publishing: allocation refusal leaves the live model intact.
    try {
        auto config = saved.config;
        auto site = saved.site;
        auto components = saved.components;
        auto thermal_2d = saved.thermal_2d;
        thermal_2d.restore(ctx);
        ctx.heat_config = std::move(config);
        ctx.snowpacks.config.site = std::move(site);
        ctx.process_component_specs = std::move(components);
        ctx.options.heat_transport = saved.enabled;
        ctx.heat_state.shortwave_now = saved.shortwave;
        ctx.heat_state.cloud_now = saved.cloud;
    } catch (...) {
        return SWMM_ERR_BADPARAM;
    }
    return SWMM_OK;
}
SWMM_ENGINE_API void swmm_heat_snapshot_destroy(SWMM_HeatSnapshot snapshot) {
    delete static_cast<HeatSnapshot*>(snapshot);
}

SWMM_ENGINE_API SWMM_ConfigSnapshot swmm_config_snapshot_create(SWMM_Engine engine) {
    if (!engine)
        return nullptr;
    const auto& ctx = to_engine(engine)->context();
    if (ctx.state != openswmm::EngineState::BUILDING && ctx.state != openswmm::EngineState::OPENED)
        return nullptr;
    try {
        return new ConfigurationSnapshot(engine, ctx);
    } catch (...) {
        return nullptr;
    }
}

SWMM_ENGINE_API int swmm_config_snapshot_restore(SWMM_Engine engine, SWMM_ConfigSnapshot opaque) {
    CHECK_HANDLE(engine);
    if (!opaque)
        return SWMM_ERR_BADPARAM;
    const auto& saved = *static_cast<ConfigurationSnapshot*>(opaque);
    if (saved.owner != engine)
        return SWMM_ERR_BADPARAM;
    struct RestoreContext {
        const ConfigurationSnapshot* saved;
    } restore{&saved};
    return swmm_hydrothermal_edit_atomic(
        engine,
        [](SWMM_Engine target, void* user) -> int {
            const auto& source = *static_cast<RestoreContext*>(user)->saved;
            auto& ctx = to_engine(target)->context();
            // Prepare every potentially allocating copy before publishing. The
            // enclosing transaction restores its own draft if any copy fails.
            auto options = source.options;
            auto climate = source.climate;
            auto snow = source.snow;
            auto meteorology = source.meteorology;
            auto heat = source.heat;
            auto components = source.components;
            auto ard = source.ard;
            auto rainfall_2d = source.rainfall_2d;
            auto thermal2d = source.thermal_2d;
            ctx.rainfall_2d = std::move(rainfall_2d);
            ctx.options = std::move(options);
            ctx.climate_state = std::move(climate);
            ctx.snowpacks.config = std::move(snow);
            ctx.snowpacks.meteorology = std::move(meteorology);
            ctx.heat_config = std::move(heat);
            ctx.process_component_specs = std::move(components);
            ctx.ard_config = std::move(ard);
            double* destination[] = {ctx.adjust_temp, ctx.adjust_evap, ctx.adjust_rain,
                                     ctx.adjust_hydcon};
            for (int row = 0; row < 4; ++row)
                std::copy(source.monthly_adjustments[row].begin(),
                          source.monthly_adjustments[row].end(), destination[row]);
            ctx.heat_state.shortwave_now = source.shortwave_now;
            ctx.heat_state.cloud_now = source.cloud_now;
            thermal2d.restore(ctx);
            return SWMM_OK;
        },
        &restore);
}

SWMM_ENGINE_API void swmm_config_snapshot_destroy(SWMM_ConfigSnapshot snapshot) {
    delete static_cast<ConfigurationSnapshot*>(snapshot);
}

SWMM_ENGINE_API int swmm_heat_get_authoring_flags(SWMM_Engine engine, unsigned* flags) {
    CHECK_HANDLE(engine);
    if (!flags)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    const auto& c = ctx.heat_config;
    *flags = (c.configured ? 1u : 0u) | (ctx.snowpacks.config.site ? 2u : 0u) |
             (c.solar.has_latitude ? 4u : 0u) | (c.solar.has_longitude ? 8u : 0u) |
             (c.solar.has_timezone ? 16u : 0u) | (c.solar.has_elevation ? 32u : 0u);
    return SWMM_OK;
}

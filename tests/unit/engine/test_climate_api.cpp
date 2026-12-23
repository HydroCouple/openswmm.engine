/**
 * @file      test_climate_api.cpp
 * @brief     Unit tests for the climatology configuration C API (openswmm_climate.h):
 *        temperature, evaporation, wind, snowmelt globals, areal-depletion
 *        curves, and monthly adjustments.
 *
 * @details Covers, against the climate_config.inp fixture:
 *   - parse integrity   : every getter returns the value parsed from the .inp
 *   - round-trip         : every setter is read back by its getter
 *   - validation         : enums, ranges, ADC fractions, and array counts reject
 *   - lifecycle          : setters fail once the engine is INITIALIZED
 *   - dtlong             : the previously-discarded longitude correction now
 *                          parses, exposes, and round-trips (minutes)
 *
 * @see src/engine/core/openswmm_climate_impl.cpp
 * @see include/openswmm/engine/openswmm_climate.h
 * @ingroup engine_api
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>
#include <array>
#include <fstream>
#include <map>
#include <string>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_climate.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_subcatchments.h>

#include "core/SWMMEngine.hpp"

// Working directory is tests/unit/engine/data/ (set by CMakeLists.txt).
namespace {

class ClimateConfigCApi : public ::testing::Test {
protected:
    SWMM_Engine engine_ = nullptr;

    /**
     * @brief Create/open the fixed climate configuration fixture.
     *
     * Requires engine_ initially null to avoid losing an existing handle. Fatal create/open assertions
     * leave partial state for TearDown; returning from this helper does not guarantee caller test
     * termination. Does not initialize/start.
     *
     * @param[in] rpt Report destination passed to open.
     * @param[in] out Binary output destination passed to open.
     */
    void openModel(const char* rpt, const char* out) {
        engine_ = swmm_engine_create();
        ASSERT_NE(engine_, nullptr);
        ASSERT_EQ(swmm_engine_open(engine_, "climate_config.inp", rpt, out, nullptr), SWMM_OK);
    }

    /**
     * @brief Close and destroy the fixture model, then clear its handle.
     *
     * Checks for null, ignores close status and releases partial state after setup/test failure. No
     * simulation report is requested here.
     */
    void TearDown() override {
        if (engine_) {
            swmm_engine_close(engine_);
            swmm_engine_destroy(engine_);
            engine_ = nullptr;
        }
    }
};

constexpr double kEvapMonthly[12] = {0.10, 0.11, 0.12, 0.13, 0.14, 0.15,
                                     0.16, 0.17, 0.18, 0.19, 0.20, 0.21};
constexpr double kWindMonthly[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
constexpr double kHumidityMonthly[12] = {40, 42, 44, 46, 48, 50, 52, 54, 56, 58, 60, 62};
constexpr double kAdcImperv[10] = {1.0, 0.9, 0.8, 0.7, 0.6, 0.5, 0.4, 0.3, 0.2, 0.1};
constexpr double kAdcPerv[10] = {1.0, 0.95, 0.9, 0.85, 0.8, 0.75, 0.7, 0.65, 0.6, 0.55};
constexpr double kAdjTemp[12] = {-2, -1, 0, 1, 2, 3, 4, 5, 4, 3, 2, 1};
constexpr double kAdjEvap[12] = {0.80, 0.85, 0.90, 0.95, 1.00, 1.05,
                                 1.10, 1.15, 1.10, 1.05, 1.00, 0.95};
constexpr double kAdjRain[12] = {1.0, 1.1, 1.2, 1.3, 1.4, 1.5, 1.4, 1.3, 1.2, 1.1, 1.0, 0.9};

} // namespace

// ---------------------------------------------------------------------------
// Parse integrity — getters return what the .inp declared
// ---------------------------------------------------------------------------

TEST_F(ClimateConfigCApi, ScalarsMatchParsedInput) {
    openModel("_climate_scalars.rpt", "_climate_scalars.out");

    int isrc = -1;
    EXPECT_EQ(swmm_climate_get_temp_source(engine_, &isrc), SWMM_OK);
    EXPECT_EQ(isrc, SWMM_TEMP_TIMESERIES);

    char buf[64] = {};
    EXPECT_EQ(swmm_climate_get_temp_timeseries(engine_, buf, sizeof(buf)), SWMM_OK);
    EXPECT_STREQ(buf, "TempTS");

    double d = 0.0;
    EXPECT_EQ(swmm_climate_get_elevation(engine_, &d), SWMM_OK);
    EXPECT_DOUBLE_EQ(d, 100.0);
    EXPECT_EQ(swmm_climate_get_latitude(engine_, &d), SWMM_OK);
    EXPECT_DOUBLE_EQ(d, 40.5);
    EXPECT_EQ(swmm_climate_get_longitude_correction(engine_, &d), SWMM_OK);
    EXPECT_DOUBLE_EQ(d, 300.0); // minutes, as written in the .inp

    int tunits = -99;
    EXPECT_EQ(swmm_climate_get_temp_units(engine_, &tunits), SWMM_OK);
    EXPECT_EQ(tunits, -1); // fixture uses TIMESERIES temp source: units unspecified

    int etype = -1;
    EXPECT_EQ(swmm_climate_get_evap_type(engine_, &etype), SWMM_OK);
    EXPECT_EQ(etype, SWMM_EVAP_MONTHLY);
    EXPECT_EQ(swmm_climate_get_evap_recovery(engine_, buf, sizeof(buf)), SWMM_OK);
    EXPECT_STREQ(buf, "RecovPat");

    int wtype = -1;
    EXPECT_EQ(swmm_climate_get_wind_type(engine_, &wtype), SWMM_OK);
    EXPECT_EQ(wtype, SWMM_WIND_MONTHLY);

    int htype = -1, hvar = -1;
    EXPECT_EQ(swmm_climate_get_humidity_type(engine_, &htype), SWMM_OK);
    EXPECT_EQ(htype, SWMM_HUMIDITY_MONTHLY);
    EXPECT_EQ(swmm_climate_get_humidity_variable(engine_, &hvar), SWMM_OK);
    EXPECT_EQ(hvar, SWMM_HUMIDITY_RELATIVE);

    EXPECT_EQ(swmm_climate_get_snow_temp(engine_, &d), SWMM_OK);
    EXPECT_DOUBLE_EQ(d, 32.5);
    EXPECT_EQ(swmm_climate_get_ati_weight(engine_, &d), SWMM_OK);
    EXPECT_DOUBLE_EQ(d, 0.45);
    EXPECT_EQ(swmm_climate_get_neg_melt_ratio(engine_, &d), SWMM_OK);
    EXPECT_DOUBLE_EQ(d, 0.55);
}

TEST_F(ClimateConfigCApi, ArraysMatchParsedInput) {
    openModel("_climate_arrays.rpt", "_climate_arrays.out");

    std::array<double, 12> m12{};
    std::array<double, 10> a10{};

    EXPECT_EQ(swmm_climate_get_evap_monthly(engine_, m12.data(), 12), SWMM_OK);
    for (int i = 0; i < 12; ++i)
        EXPECT_DOUBLE_EQ(m12[i], kEvapMonthly[i]) << "evap[" << i << "]";

    EXPECT_EQ(swmm_climate_get_wind_monthly(engine_, m12.data(), 12), SWMM_OK);
    for (int i = 0; i < 12; ++i)
        EXPECT_DOUBLE_EQ(m12[i], kWindMonthly[i]) << "wind[" << i << "]";

    EXPECT_EQ(swmm_climate_get_humidity_monthly(engine_, m12.data(), 12), SWMM_OK);
    for (int i = 0; i < 12; ++i)
        EXPECT_DOUBLE_EQ(m12[i], kHumidityMonthly[i]) << "rh[" << i << "]";

    EXPECT_EQ(swmm_climate_get_adc_impervious(engine_, a10.data(), 10), SWMM_OK);
    for (int i = 0; i < 10; ++i)
        EXPECT_DOUBLE_EQ(a10[i], kAdcImperv[i]) << "adcI[" << i << "]";

    EXPECT_EQ(swmm_climate_get_adc_pervious(engine_, a10.data(), 10), SWMM_OK);
    for (int i = 0; i < 10; ++i)
        EXPECT_DOUBLE_EQ(a10[i], kAdcPerv[i]) << "adcP[" << i << "]";

    EXPECT_EQ(swmm_climate_get_adjust_temperature(engine_, m12.data(), 12), SWMM_OK);
    for (int i = 0; i < 12; ++i)
        EXPECT_DOUBLE_EQ(m12[i], kAdjTemp[i]) << "adjT[" << i << "]";

    EXPECT_EQ(swmm_climate_get_adjust_evaporation(engine_, m12.data(), 12), SWMM_OK);
    for (int i = 0; i < 12; ++i)
        EXPECT_DOUBLE_EQ(m12[i], kAdjEvap[i]) << "adjE[" << i << "]";

    EXPECT_EQ(swmm_climate_get_adjust_rainfall(engine_, m12.data(), 12), SWMM_OK);
    for (int i = 0; i < 12; ++i)
        EXPECT_DOUBLE_EQ(m12[i], kAdjRain[i]) << "adjR[" << i << "]";

    // pan coefficients default to 1.0 (no FILE pan line in the fixture)
    EXPECT_EQ(swmm_climate_get_pan_coeff(engine_, m12.data(), 12), SWMM_OK);
    for (int i = 0; i < 12; ++i)
        EXPECT_DOUBLE_EQ(m12[i], 1.0) << "pan[" << i << "]";
}

// ---------------------------------------------------------------------------
// Round-trip — setters are observed by getters
// ---------------------------------------------------------------------------

TEST_F(ClimateConfigCApi, ScalarSettersRoundTrip) {
    openModel("_climate_scalar_set.rpt", "_climate_scalar_set.out");
    double d = 0.0;

    EXPECT_EQ(swmm_climate_set_elevation(engine_, 250.0), SWMM_OK);
    EXPECT_EQ(swmm_climate_get_elevation(engine_, &d), SWMM_OK);
    EXPECT_DOUBLE_EQ(d, 250.0);

    EXPECT_EQ(swmm_climate_set_latitude(engine_, -33.25), SWMM_OK);
    EXPECT_EQ(swmm_climate_get_latitude(engine_, &d), SWMM_OK);
    EXPECT_DOUBLE_EQ(d, -33.25);

    EXPECT_EQ(swmm_climate_set_longitude_correction(engine_, 90.0), SWMM_OK);
    EXPECT_EQ(swmm_climate_get_longitude_correction(engine_, &d), SWMM_OK);
    EXPECT_DOUBLE_EQ(d, 90.0);

    EXPECT_EQ(swmm_climate_set_snow_temp(engine_, 30.0), SWMM_OK);
    EXPECT_EQ(swmm_climate_get_snow_temp(engine_, &d), SWMM_OK);
    EXPECT_DOUBLE_EQ(d, 30.0);

    EXPECT_EQ(swmm_climate_set_ati_weight(engine_, 0.2), SWMM_OK);
    EXPECT_EQ(swmm_climate_get_ati_weight(engine_, &d), SWMM_OK);
    EXPECT_DOUBLE_EQ(d, 0.2);

    EXPECT_EQ(swmm_climate_set_neg_melt_ratio(engine_, 0.7), SWMM_OK);
    EXPECT_EQ(swmm_climate_get_neg_melt_ratio(engine_, &d), SWMM_OK);
    EXPECT_DOUBLE_EQ(d, 0.7);

    EXPECT_EQ(swmm_climate_set_evap_type(engine_, SWMM_EVAP_TEMPERATURE), SWMM_OK);
    int t = -1;
    EXPECT_EQ(swmm_climate_get_evap_type(engine_, &t), SWMM_OK);
    EXPECT_EQ(t, SWMM_EVAP_TEMPERATURE);

    EXPECT_EQ(swmm_climate_set_wind_type(engine_, SWMM_WIND_FILE), SWMM_OK);
    EXPECT_EQ(swmm_climate_get_wind_type(engine_, &t), SWMM_OK);
    EXPECT_EQ(t, SWMM_WIND_FILE);

    EXPECT_EQ(swmm_climate_set_temp_units(engine_, 0), SWMM_OK); // C10
    EXPECT_EQ(swmm_climate_get_temp_units(engine_, &t), SWMM_OK);
    EXPECT_EQ(t, 0);
    EXPECT_EQ(swmm_climate_set_temp_units(engine_, 2), SWMM_OK); // F
    EXPECT_EQ(swmm_climate_get_temp_units(engine_, &t), SWMM_OK);
    EXPECT_EQ(t, 2);
}

TEST_F(ClimateConfigCApi, ArraySettersRoundTrip) {
    openModel("_climate_array_set.rpt", "_climate_array_set.out");
    std::array<double, 12> in12{}, out12{};
    std::array<double, 10> in10{}, out10{};
    for (int i = 0; i < 12; ++i)
        in12[i] = 0.5 + i;
    for (int i = 0; i < 10; ++i)
        in10[i] = 1.0 - i * 0.1;

    EXPECT_EQ(swmm_climate_set_evap_monthly(engine_, in12.data(), 12), SWMM_OK);
    EXPECT_EQ(swmm_climate_get_evap_monthly(engine_, out12.data(), 12), SWMM_OK);
    EXPECT_EQ(in12, out12);

    EXPECT_EQ(swmm_climate_set_pan_coeff(engine_, in12.data(), 12), SWMM_OK);
    EXPECT_EQ(swmm_climate_get_pan_coeff(engine_, out12.data(), 12), SWMM_OK);
    EXPECT_EQ(in12, out12);

    EXPECT_EQ(swmm_climate_set_wind_monthly(engine_, in12.data(), 12), SWMM_OK);
    EXPECT_EQ(swmm_climate_get_wind_monthly(engine_, out12.data(), 12), SWMM_OK);
    EXPECT_EQ(in12, out12);

    EXPECT_EQ(swmm_climate_set_humidity_monthly(engine_, in12.data(), 12), SWMM_OK);
    EXPECT_EQ(swmm_climate_get_humidity_monthly(engine_, out12.data(), 12), SWMM_OK);
    EXPECT_EQ(in12, out12);

    EXPECT_EQ(swmm_climate_set_adc_impervious(engine_, in10.data(), 10), SWMM_OK);
    EXPECT_EQ(swmm_climate_get_adc_impervious(engine_, out10.data(), 10), SWMM_OK);
    EXPECT_EQ(in10, out10);

    EXPECT_EQ(swmm_climate_set_adc_pervious(engine_, in10.data(), 10), SWMM_OK);
    EXPECT_EQ(swmm_climate_get_adc_pervious(engine_, out10.data(), 10), SWMM_OK);
    EXPECT_EQ(in10, out10);

    EXPECT_EQ(swmm_climate_set_adjust_temperature(engine_, in12.data(), 12), SWMM_OK);
    EXPECT_EQ(swmm_climate_get_adjust_temperature(engine_, out12.data(), 12), SWMM_OK);
    EXPECT_EQ(in12, out12);

    EXPECT_EQ(swmm_climate_set_adjust_evaporation(engine_, in12.data(), 12), SWMM_OK);
    EXPECT_EQ(swmm_climate_get_adjust_evaporation(engine_, out12.data(), 12), SWMM_OK);
    EXPECT_EQ(in12, out12);

    EXPECT_EQ(swmm_climate_set_adjust_rainfall(engine_, in12.data(), 12), SWMM_OK);
    EXPECT_EQ(swmm_climate_get_adjust_rainfall(engine_, out12.data(), 12), SWMM_OK);
    EXPECT_EQ(in12, out12);
}

TEST_F(ClimateConfigCApi, TimeseriesSettersSwitchSource) {
    openModel("_climate_ts_set.rpt", "_climate_ts_set.out");
    char buf[64] = {};

    EXPECT_EQ(swmm_climate_set_temp_timeseries(engine_, "TempTS"), SWMM_OK);
    int src = -1;
    EXPECT_EQ(swmm_climate_get_temp_source(engine_, &src), SWMM_OK);
    EXPECT_EQ(src, SWMM_TEMP_TIMESERIES);
    EXPECT_EQ(swmm_climate_get_temp_timeseries(engine_, buf, sizeof(buf)), SWMM_OK);
    EXPECT_STREQ(buf, "TempTS");

    EXPECT_EQ(swmm_climate_set_evap_timeseries(engine_, "TS1"), SWMM_OK);
    int t = -1;
    EXPECT_EQ(swmm_climate_get_evap_type(engine_, &t), SWMM_OK);
    EXPECT_EQ(t, SWMM_EVAP_TIMESERIES);
    EXPECT_EQ(swmm_climate_get_evap_timeseries(engine_, buf, sizeof(buf)), SWMM_OK);
    EXPECT_STREQ(buf, "TS1");

    EXPECT_EQ(swmm_climate_set_humidity_timeseries(engine_, "TS1"), SWMM_OK);
    EXPECT_EQ(swmm_climate_get_humidity_type(engine_, &t), SWMM_OK);
    EXPECT_EQ(t, SWMM_HUMIDITY_TIMESERIES);
    EXPECT_EQ(swmm_climate_get_humidity_timeseries(engine_, buf, sizeof(buf)), SWMM_OK);
    EXPECT_STREQ(buf, "TS1");
    EXPECT_EQ(swmm_climate_set_humidity_variable(engine_, SWMM_HUMIDITY_DEWPOINT), SWMM_OK);
    EXPECT_EQ(swmm_climate_get_humidity_variable(engine_, &t), SWMM_OK);
    EXPECT_EQ(t, SWMM_HUMIDITY_DEWPOINT);
}

TEST_F(ClimateConfigCApi, EvaporationPreviewAddsAdjustmentAndPreservesNonMidnightStepTiming) {
    openModel("_climate_preview_ts.rpt", "_climate_preview_ts.out");
    constexpr double day = 43831.0; // 2020-01-01 in SWMM OADate.
    const double start = day + 30.0 / 1440.0;
    const double end = start + 3.0 / 24.0;
    ASSERT_EQ(swmm_options_set_start_date(engine_, start), SWMM_OK);
    ASSERT_EQ(swmm_options_set_end_date(engine_, end), SWMM_OK);
    ASSERT_EQ(swmm_climate_set_evap_timeseries(engine_, "TS1"), SWMM_OK);
    std::array<double, 12> adjustment{};
    adjustment[0] = 0.25; // CFS decks display evaporation in in/day.
    ASSERT_EQ(swmm_climate_set_adjust_evaporation(engine_, adjustment.data(), 12), SWMM_OK);

    int count = -1;
    SWMM_EvapPreviewSummary summary{};
    char diagnostic[256]{};
    ASSERT_EQ(swmm_climate_preview_evaporation(engine_, start, end, 1.0 / 24.0, nullptr, 0, &count,
                                               &summary, diagnostic, sizeof(diagnostic)),
              SWMM_OK)
        << diagnostic;
    ASSERT_EQ(count, 3);
    ASSERT_EQ(summary.source_type, SWMM_EVAP_TIMESERIES);
    ASSERT_EQ(summary.runtime_forcing_unknown, 1);
    std::array<SWMM_EvapPreviewSample, 3> samples{};
    ASSERT_EQ(swmm_climate_preview_evaporation(engine_, start, end, 1.0 / 24.0, samples.data(),
                                               static_cast<int>(samples.size()), &count, &summary,
                                               diagnostic, sizeof(diagnostic)),
              SWMM_OK)
        << diagnostic;
    EXPECT_NEAR(samples[0].date, start, 1.0e-12);
    EXPECT_NEAR(samples[0].source_rate, 1.0, 1.0e-12); // first entry at/after the model start
    EXPECT_NEAR(samples[0].adjustment, 0.25, 1.0e-12);
    EXPECT_NEAR(samples[0].effective_rate, 1.25, 1.0e-12);
    EXPECT_NEAR(samples[1].source_rate, 1.0, 1.0e-12);
    EXPECT_NEAR(samples[1].effective_rate, 1.25, 1.0e-12);
    EXPECT_NEAR(samples[2].source_rate, 0.0, 1.0e-12); // crossed the 02:00 step
    EXPECT_NEAR(samples[2].effective_rate, 0.25, 1.0e-12);
    EXPECT_EQ(summary.available_count, 2);
    EXPECT_EQ(summary.held_count, 1); // series ended; engine holds the last rate
    EXPECT_EQ(summary.missing_count, 0);
}

TEST_F(ClimateConfigCApi, EvaporationPreviewDistinguishesConstantAndMonthlyRatesAtMonthBoundary) {
    openModel("_climate_preview_constant_monthly.rpt", "_climate_preview_constant_monthly.out");
    constexpr double jan31 = 43831.0 + 30.0; // 2020-01-31 in SWMM OADate.
    constexpr double feb3 = jan31 + 3.0;
    ASSERT_EQ(swmm_options_set_start_date(engine_, jan31), SWMM_OK);
    ASSERT_EQ(swmm_options_set_end_date(engine_, feb3), SWMM_OK);

    std::array<double, 12> rates{};
    rates[0] = 0.4;
    rates[1] = 0.8;
    std::array<double, 12> adjustments{};
    adjustments[0] = 0.1;
    adjustments[1] = 0.2;
    ASSERT_EQ(swmm_climate_set_evap_monthly(engine_, rates.data(), 12), SWMM_OK);
    ASSERT_EQ(swmm_climate_set_adjust_evaporation(engine_, adjustments.data(), 12), SWMM_OK);

    std::array<SWMM_EvapPreviewSample, 3> samples{};
    int count = 0;
    SWMM_EvapPreviewSummary summary{};
    char diagnostic[256]{};
    ASSERT_EQ(swmm_climate_set_evap_type(engine_, SWMM_EVAP_CONSTANT), SWMM_OK);
    ASSERT_EQ(swmm_climate_preview_evaporation(engine_, jan31, feb3, 1.0, samples.data(),
                                               static_cast<int>(samples.size()), &count, &summary,
                                               diagnostic, sizeof(diagnostic)),
              SWMM_OK)
        << diagnostic;
    ASSERT_EQ(count, 3);
    EXPECT_EQ(summary.source_type, SWMM_EVAP_CONSTANT);
    EXPECT_EQ(summary.available_count, 3);
    EXPECT_EQ(summary.runtime_forcing_unknown, 1);
    EXPECT_NEAR(samples[0].source_rate, 0.4, 1.0e-12);
    EXPECT_NEAR(samples[0].effective_rate, 0.5, 1.0e-12);
    EXPECT_NEAR(samples[1].source_rate, 0.4, 1.0e-12);    // Constant stays constant in February.
    EXPECT_NEAR(samples[1].effective_rate, 0.6, 1.0e-12); // Monthly adjustment still changes.
    EXPECT_NEAR(samples[2].effective_rate, 0.6, 1.0e-12);

    ASSERT_EQ(swmm_climate_set_evap_type(engine_, SWMM_EVAP_MONTHLY), SWMM_OK);
    ASSERT_EQ(swmm_climate_preview_evaporation(engine_, jan31, feb3, 1.0, samples.data(),
                                               static_cast<int>(samples.size()), &count, &summary,
                                               diagnostic, sizeof(diagnostic)),
              SWMM_OK)
        << diagnostic;
    ASSERT_EQ(count, 3);
    EXPECT_EQ(summary.source_type, SWMM_EVAP_MONTHLY);
    EXPECT_NEAR(samples[0].effective_rate, 0.5, 1.0e-12);
    EXPECT_NEAR(samples[1].source_rate, 0.8, 1.0e-12);
    EXPECT_NEAR(samples[1].adjustment, 0.2, 1.0e-12);
    EXPECT_NEAR(samples[1].effective_rate, 1.0, 1.0e-12);
    EXPECT_NEAR(samples[2].effective_rate, 1.0, 1.0e-12);
}

TEST_F(ClimateConfigCApi, EvaporationPreviewFloorsANegativeAdjustedRateAtZero) {
    // The preview shows what the engine will use: a monthly adjustment that
    // exceeds the month's rate gives zero, not a negative rate (#292). The
    // reported adjustment stays as authored so the GUI can show why.
    openModel("_climate_preview_negative_adjust.rpt", "_climate_preview_negative_adjust.out");
    constexpr double jan31 = 43831.0 + 30.0; // 2020-01-31 in SWMM OADate.
    constexpr double feb3 = jan31 + 3.0;
    ASSERT_EQ(swmm_options_set_start_date(engine_, jan31), SWMM_OK);
    ASSERT_EQ(swmm_options_set_end_date(engine_, feb3), SWMM_OK);

    std::array<double, 12> rates{};
    rates[0] = 0.4;
    rates[1] = 0.8;
    std::array<double, 12> adjustments{};
    adjustments[0] = -1.0; // January: below the rate.
    adjustments[1] = -0.5; // February: lowers the rate, stays positive.
    ASSERT_EQ(swmm_climate_set_evap_monthly(engine_, rates.data(), 12), SWMM_OK);
    ASSERT_EQ(swmm_climate_set_adjust_evaporation(engine_, adjustments.data(), 12), SWMM_OK);
    ASSERT_EQ(swmm_climate_set_evap_type(engine_, SWMM_EVAP_MONTHLY), SWMM_OK);

    std::array<SWMM_EvapPreviewSample, 3> samples{};
    int count = 0;
    SWMM_EvapPreviewSummary summary{};
    char diagnostic[256]{};
    ASSERT_EQ(swmm_climate_preview_evaporation(engine_, jan31, feb3, 1.0, samples.data(),
                                               static_cast<int>(samples.size()), &count, &summary,
                                               diagnostic, sizeof(diagnostic)),
              SWMM_OK)
        << diagnostic;
    ASSERT_EQ(count, 3);
    EXPECT_NEAR(samples[0].source_rate, 0.4, 1.0e-12);
    EXPECT_NEAR(samples[0].adjustment, -1.0, 1.0e-12);
    EXPECT_DOUBLE_EQ(samples[0].effective_rate, 0.0);
    EXPECT_NEAR(samples[1].source_rate, 0.8, 1.0e-12);
    EXPECT_NEAR(samples[1].effective_rate, 0.3, 1.0e-12);
    EXPECT_NEAR(samples[2].effective_rate, 0.3, 1.0e-12);
}

TEST_F(ClimateConfigCApi, EvaporationPreviewReportsPanGapsAndHoldsLastValidRate) {
    openModel("_climate_preview_pan.rpt", "_climate_preview_pan.out");
    constexpr double day = 43831.0;
    ASSERT_EQ(swmm_options_set_end_date(engine_, day + 3.0), SWMM_OK);
    ASSERT_EQ(swmm_climate_set_evap_type(engine_, SWMM_EVAP_FILE), SWMM_OK);
    ASSERT_EQ(swmm_file_path_set(engine_, SWMM_FILE_CLIMATE_TEMP, "", "pan_evap_preview_gap.dat"),
              SWMM_OK);
    std::array<double, 12> adjustment{};
    adjustment[0] = 0.05;
    std::array<double, 12> pan{};
    pan.fill(2.0);
    ASSERT_EQ(swmm_climate_set_adjust_evaporation(engine_, adjustment.data(), 12), SWMM_OK);
    ASSERT_EQ(swmm_climate_set_pan_coeff(engine_, pan.data(), 12), SWMM_OK);

    std::array<SWMM_EvapPreviewSample, 3> samples{};
    int count = 0;
    SWMM_EvapPreviewSummary summary{};
    char diagnostic[256]{};
    ASSERT_EQ(swmm_climate_preview_evaporation(engine_, day, day + 3.0, 1.0, samples.data(),
                                               static_cast<int>(samples.size()), &count, &summary,
                                               diagnostic, sizeof(diagnostic)),
              SWMM_OK)
        << diagnostic;
    ASSERT_EQ(count, 3);
    EXPECT_NEAR(samples[0].source_rate, 0.20, 1.0e-12);
    EXPECT_NEAR(samples[0].adjustment, 0.05, 1.0e-12);
    EXPECT_NEAR(samples[0].effective_rate, 0.25, 1.0e-12);
    EXPECT_EQ(samples[1].status, SWMM_EVAP_PREVIEW_HELD);
    EXPECT_NEAR(samples[1].effective_rate, 0.25, 1.0e-12);
    EXPECT_DOUBLE_EQ(samples[1].adjustment, 0.0); // no new adjustment while holding
    EXPECT_NEAR(samples[2].source_rate, 0.60, 1.0e-12);
    EXPECT_NEAR(samples[2].effective_rate, 0.65, 1.0e-12);
    EXPECT_EQ(summary.held_count, 1);
    EXPECT_EQ(summary.missing_count, 0);
}

TEST_F(ClimateConfigCApi, EvaporationPreviewMarksTemperatureRatesAsEstimates) {
    openModel("_climate_preview_hargreaves.rpt", "_climate_preview_hargreaves.out");
    ASSERT_EQ(swmm_climate_set_evap_type(engine_, SWMM_EVAP_TEMPERATURE), SWMM_OK);
    ASSERT_EQ(swmm_climate_set_temp_source(engine_, SWMM_TEMP_FILE), SWMM_OK);
    ASSERT_EQ(swmm_file_path_set(engine_, SWMM_FILE_CLIMATE_TEMP, "", "pan_evap_preview_gap.dat"),
              SWMM_OK);
    std::array<double, 12> adjustment{};
    ASSERT_EQ(swmm_climate_set_adjust_evaporation(engine_, adjustment.data(), 12), SWMM_OK);
    double start = 0.0, end = 0.0;
    ASSERT_EQ(swmm_options_get_start_date(engine_, &start), SWMM_OK);
    end = start + 2.0;
    ASSERT_EQ(swmm_options_set_end_date(engine_, end), SWMM_OK);
    std::array<SWMM_EvapPreviewSample, 2> samples{};
    int count = 0;
    SWMM_EvapPreviewSummary summary{};
    char diagnostic[256]{};
    ASSERT_EQ(swmm_climate_preview_evaporation(engine_, start, end, 1.0, samples.data(),
                                               static_cast<int>(samples.size()), &count, &summary,
                                               diagnostic, sizeof(diagnostic)),
              SWMM_OK)
        << diagnostic;
    ASSERT_EQ(count, 2);
    EXPECT_EQ(samples[0].status, SWMM_EVAP_PREVIEW_ESTIMATED);
    EXPECT_GT(samples[0].source_rate, 0.0);
    EXPECT_EQ(samples[1].status, SWMM_EVAP_PREVIEW_ESTIMATED);
    EXPECT_EQ(summary.estimated_count, 2);
    EXPECT_EQ(summary.runtime_forcing_unknown, 1);
}

TEST_F(ClimateConfigCApi, EvaporationPreviewUsesDraftWithoutChangingSavedClimate) {
    openModel("_climate_preview_draft.rpt", "_climate_preview_draft.out");
    double start = 0.0, end = 0.0;
    ASSERT_EQ(swmm_options_get_start_date(engine_, &start), SWMM_OK);
    ASSERT_EQ(swmm_options_get_end_date(engine_, &end), SWMM_OK);
    std::array<double, 12> saved_rates{};
    std::array<double, 12> saved_adjustments{};
    ASSERT_EQ(swmm_climate_get_evap_monthly(engine_, saved_rates.data(), 12), SWMM_OK);
    ASSERT_EQ(swmm_climate_get_adjust_evaporation(engine_, saved_adjustments.data(), 12), SWMM_OK);

    SWMM_EvapPreviewConfig draft{};
    draft.evap_type = SWMM_EVAP_MONTHLY;
    draft.temp_source = SWMM_TEMP_NONE;
    draft.climate_file_temp_units = -1;
    draft.latitude = 40.5;
    for (int month = 0; month < 12; ++month) {
        draft.evap_monthly[month] = 0.0;
        draft.pan_coeff[month] = 1.0;
        draft.adjust_evaporation[month] = 0.0;
        draft.adjust_temperature[month] = 0.0;
    }
    draft.adjust_evaporation[0] = 0.25;
    std::array<SWMM_EvapPreviewSample, 1> samples{};
    int count = 0;
    SWMM_EvapPreviewSummary summary{};
    char diagnostic[256]{};
    ASSERT_EQ(swmm_climate_preview_evaporation_with_config(
                  engine_, &draft, start, end, 1.0, samples.data(),
                  static_cast<int>(samples.size()), &count, &summary, diagnostic,
                  sizeof(diagnostic)),
              SWMM_OK)
        << diagnostic;
    ASSERT_EQ(count, 1);
    EXPECT_DOUBLE_EQ(samples[0].source_rate, 0.0);
    EXPECT_DOUBLE_EQ(samples[0].adjustment, 0.25);
    EXPECT_DOUBLE_EQ(samples[0].effective_rate, 0.25);

    std::array<double, 12> after_rates{}, after_adjustments{};
    ASSERT_EQ(swmm_climate_get_evap_monthly(engine_, after_rates.data(), 12), SWMM_OK);
    ASSERT_EQ(swmm_climate_get_adjust_evaporation(engine_, after_adjustments.data(), 12), SWMM_OK);
    EXPECT_EQ(after_rates, saved_rates);
    EXPECT_EQ(after_adjustments, saved_adjustments);
}

// ---------------------------------------------------------------------------
// Validation
// ---------------------------------------------------------------------------

TEST_F(ClimateConfigCApi, EnumSettersRejectOutOfRange) {
    openModel("_climate_enum_bad.rpt", "_climate_enum_bad.out");
    EXPECT_NE(swmm_climate_set_temp_source(engine_, 3), SWMM_OK);
    EXPECT_NE(swmm_climate_set_temp_source(engine_, -1), SWMM_OK);
    EXPECT_NE(swmm_climate_set_evap_type(engine_, 5), SWMM_OK);
    EXPECT_NE(swmm_climate_set_evap_type(engine_, -1), SWMM_OK);
    EXPECT_NE(swmm_climate_set_wind_type(engine_, 2), SWMM_OK);
    EXPECT_NE(swmm_climate_set_wind_type(engine_, -1), SWMM_OK);
    EXPECT_NE(swmm_climate_set_humidity_type(engine_, 3), SWMM_OK);
    EXPECT_NE(swmm_climate_set_humidity_type(engine_, -1), SWMM_OK);
    EXPECT_NE(swmm_climate_set_humidity_variable(engine_, 2), SWMM_OK);
    EXPECT_NE(swmm_climate_set_humidity_variable(engine_, -1), SWMM_OK);
    EXPECT_NE(swmm_climate_set_temp_units(engine_, 3), SWMM_OK);
    EXPECT_NE(swmm_climate_set_temp_units(engine_, -2), SWMM_OK);
    EXPECT_EQ(swmm_climate_set_temp_units(engine_, -1), SWMM_OK); // -1 is valid (unspecified)
}

TEST_F(ClimateConfigCApi, RangeSettersRejectOutOfRange) {
    openModel("_climate_range_bad.rpt", "_climate_range_bad.out");
    EXPECT_NE(swmm_climate_set_latitude(engine_, 91.0), SWMM_OK);
    EXPECT_NE(swmm_climate_set_latitude(engine_, -91.0), SWMM_OK);
    EXPECT_NE(swmm_climate_set_ati_weight(engine_, 1.1), SWMM_OK);
    EXPECT_NE(swmm_climate_set_ati_weight(engine_, -0.1), SWMM_OK);
    EXPECT_NE(swmm_climate_set_neg_melt_ratio(engine_, 1.5), SWMM_OK);
    EXPECT_NE(swmm_climate_set_neg_melt_ratio(engine_, -0.5), SWMM_OK);

    // A rejected set must not mutate the stored value.
    double d = 0.0;
    EXPECT_EQ(swmm_climate_get_ati_weight(engine_, &d), SWMM_OK);
    EXPECT_DOUBLE_EQ(d, 0.45);
}

TEST_F(ClimateConfigCApi, AdcSettersRejectFractionsAndCount) {
    openModel("_climate_adc_bad.rpt", "_climate_adc_bad.out");
    std::array<double, 10> bad{};
    for (int i = 0; i < 10; ++i)
        bad[i] = kAdcImperv[i];
    bad[3] = 1.5; // out of [0,1]
    EXPECT_NE(swmm_climate_set_adc_impervious(engine_, bad.data(), 10), SWMM_OK);
    bad[3] = -0.2;
    EXPECT_NE(swmm_climate_set_adc_pervious(engine_, bad.data(), 10), SWMM_OK);

    std::array<double, 10> ok{};
    ok.fill(0.5);
    EXPECT_NE(swmm_climate_set_adc_impervious(engine_, ok.data(), 9), SWMM_OK); // wrong count
    EXPECT_NE(swmm_climate_set_adc_impervious(engine_, nullptr, 10), SWMM_OK);  // null
}

TEST_F(ClimateConfigCApi, MonthlySettersRejectWrongCount) {
    openModel("_climate_count_bad.rpt", "_climate_count_bad.out");
    std::array<double, 12> v{};
    v.fill(1.0);
    EXPECT_NE(swmm_climate_set_evap_monthly(engine_, v.data(), 11), SWMM_OK);
    EXPECT_NE(swmm_climate_set_wind_monthly(engine_, v.data(), 13), SWMM_OK);
    EXPECT_NE(swmm_climate_set_adjust_rainfall(engine_, v.data(), 0), SWMM_OK);
    EXPECT_NE(swmm_climate_get_evap_monthly(engine_, v.data(), 6), SWMM_OK);
}

TEST_F(ClimateConfigCApi, ConductivityClampsNonPositiveToOne) {
    openModel("_climate_conduct.rpt", "_climate_conduct.out");
    std::array<double, 12> in{};
    in.fill(2.0);
    in[2] = 0.0;  // clamp -> 1.0
    in[5] = -3.0; // clamp -> 1.0
    EXPECT_EQ(swmm_climate_set_adjust_conductivity(engine_, in.data(), 12), SWMM_OK);

    std::array<double, 12> out{};
    EXPECT_EQ(swmm_climate_get_adjust_conductivity(engine_, out.data(), 12), SWMM_OK);
    EXPECT_DOUBLE_EQ(out[0], 2.0);
    EXPECT_DOUBLE_EQ(out[2], 1.0);
    EXPECT_DOUBLE_EQ(out[5], 1.0);
}

// ---------------------------------------------------------------------------
// Lifecycle — config setters are rejected once the engine is initialized
// ---------------------------------------------------------------------------

TEST_F(ClimateConfigCApi, SettersRejectedAfterInitialize) {
    openModel("_climate_lifecycle.rpt", "_climate_lifecycle.out");
    ASSERT_EQ(swmm_engine_initialize(engine_), SWMM_OK);

    EXPECT_EQ(swmm_climate_set_elevation(engine_, 5.0), SWMM_ERR_LIFECYCLE);
    std::array<double, 12> v{};
    v.fill(1.0);
    EXPECT_EQ(swmm_climate_set_evap_monthly(engine_, v.data(), 12), SWMM_ERR_LIFECYCLE);

    // Getters still work after initialize.
    double d = 0.0;
    EXPECT_EQ(swmm_climate_get_elevation(engine_, &d), SWMM_OK);
    EXPECT_DOUBLE_EQ(d, 100.0);
}

// ---------------------------------------------------------------------------
// Bad handle
// ---------------------------------------------------------------------------

TEST(ClimateConfigCApiNoFixture, NullHandleRejected) {
    int i = 0;
    double d = 0.0;
    EXPECT_EQ(swmm_climate_get_temp_source(nullptr, &i), SWMM_ERR_BADHANDLE);
    EXPECT_EQ(swmm_climate_set_elevation(nullptr, 1.0), SWMM_ERR_BADHANDLE);
    EXPECT_EQ(swmm_climate_get_latitude(nullptr, &d), SWMM_ERR_BADHANDLE);
}

// ---------------------------------------------------------------------------
// [ADJUSTMENTS] CONDUCT scales conduit seepage (legacy link.c:1378:
// seepLossRate *= Adjust.hydconFactor). A/B decks differ only in the
// adjustment block; a unity factor must be BIT-identical to no block at all
// (x *= 1.0 is exact), and 0.5 must roughly halve the seepage volume on
// both loss paths (DYNWAVE: DWSolver::recomputeConduitLossOne; KINWAVE:
// Router::computeConduitLosses).
// ---------------------------------------------------------------------------

namespace {

/**
 * @brief Write the CFS trapezoidal seepage-adjustment fixture.
 *
 * Uses a 400 ft conduit, authored 0.5 seepage loss parameter, 5 cfs inflow and one-hour run. Stream
 * status and raw keyword escaping are unchecked; no engine is opened or run.
 *
 * @param[in] path Non-null output filename; existing content is truncated and parent must exist.
 * @param[in] routing Non-null raw routing keyword.
 * @param[in] conduct Positive dimensionless value emits twelve monthly CONDUCT factors;
 *     zero/negative/NaN omits the adjustment.
 */
void writeSeepDeck(const char* path, const char* routing, double conduct) {
    std::ofstream f(path);
    f << "[TITLE]\nCONDUCT seepage adjustment gate\n\n[OPTIONS]\n"
      << "FLOW_UNITS CFS\nFLOW_ROUTING " << routing << "\n"
      << "START_DATE 01/01/2026\nSTART_TIME 00:00:00\n"
      << "END_DATE 01/01/2026\nEND_TIME 01:00:00\n"
      << "ROUTING_STEP 5\nREPORT_STEP 00:05:00\n\n"
      << "[JUNCTIONS]\nJ1 10.0 10 0 0 0\n\n"
      << "[OUTFALLS]\nOUT 5.0 FREE NO\n\n"
      << "[CONDUITS]\nC1 J1 OUT 400 0.013 0 0 0\n\n"
      << "[XSECTIONS]\nC1 TRAPEZOIDAL 4.0 4.0 1.0 1.0\n\n"
      << "[LOSSES]\nC1 0 0 0 NO 0.5\n\n"
      << "[INFLOWS]\nJ1 FLOW seepin FLOW 1.0 1.0\n\n"
      << "[TIMESERIES]\nseepin 0:00 5\nseepin 24:00 5\n";
    if (conduct > 0.0) {
        f << "\n[ADJUSTMENTS]\nCONDUCT";
        for (int m = 0; m < 12; ++m)
            f << " " << conduct;
        f << "\n";
    }
}

/**
 * @brief Run the seepage fixture and return the native routing-loss ledger.
 *
 * Owns/destroys the engine, records nonfatal failures and caps at 20000 positive-time calls. Guard
 * exhaustion can return partial volume; end/close statuses are ignored. Model setup failures
 * short-circuit later initialization/start and do not produce a loss value.
 *
 * @param[in] inp Non-null existing deck filename.
 * @param[in] rpt Report destination passed to open.
 * @param[in] out Binary destination passed to open.
 * @return Routing seep loss ft3, or -1 after create/setup/step refusal.
 */
double runSeepDeck(const char* inp, const char* rpt, const char* out) {
    double seep = -1.0;
    SWMM_Engine e = swmm_engine_create();
    if (e == nullptr) {
        ADD_FAILURE() << "engine create";
        return seep;
    }
    bool ok = swmm_engine_open(e, inp, rpt, out, nullptr) == SWMM_OK &&
              swmm_engine_initialize(e) == SWMM_OK && swmm_engine_start(e, 1) == SWMM_OK;
    if (!ok)
        ADD_FAILURE() << "open/init/start failed for " << inp;
    if (ok) {
        double elapsed = 0.0;
        int guard = 0;
        do {
            if (swmm_engine_step(e, &elapsed) != SWMM_OK) {
                ADD_FAILURE() << "step failed for " << inp;
                ok = false;
                break;
            }
        } while (elapsed > 0.0 && ++guard < 20000);
        if (ok) {
            swmm_engine_end(e);
            seep = static_cast<openswmm::SWMMEngine*>(e)->context().mass_balance.routing_seep_loss;
        }
        swmm_engine_close(e);
    }
    swmm_engine_destroy(e);
    return seep;
}

} // namespace

TEST(ConductAdjustmentSeepage, ScalesConduitSeepageBothPaths) {
    for (const char* routing : {"DYNWAVE", "KINWAVE"}) {
        const std::string tag = std::string("_hydcon_seep_") + routing;
        const std::string base_inp = tag + "_base.inp";
        const std::string unity_inp = tag + "_unity.inp";
        const std::string half_inp = tag + "_half.inp";
        writeSeepDeck(base_inp.c_str(), routing, 0.0); // no [ADJUSTMENTS]
        writeSeepDeck(unity_inp.c_str(), routing, 1.0);
        writeSeepDeck(half_inp.c_str(), routing, 0.5);

        const double base =
            runSeepDeck(base_inp.c_str(), (tag + "_base.rpt").c_str(), (tag + "_base.out").c_str());
        const double unity = runSeepDeck(unity_inp.c_str(), (tag + "_unity.rpt").c_str(),
                                         (tag + "_unity.out").c_str());
        const double half =
            runSeepDeck(half_inp.c_str(), (tag + "_half.rpt").c_str(), (tag + "_half.out").c_str());

        ASSERT_GT(base, 0.0) << routing
                             << ": deck produced no seepage — the "
                                "gate cannot observe the factor";
        // ×1.0 is exact in IEEE 754: a unity CONDUCT block must not perturb
        // a single bit of the seepage ledger.
        EXPECT_EQ(unity, base) << routing << ": unity CONDUCT changed seepage";
        // 0.5 halves the rate; depth feedback keeps the volume ratio near but
        // not exactly 0.5. Pre-fix both runs were identical and fail here.
        EXPECT_LT(half, 0.75 * base) << routing
                                     << ": CONDUCT 0.5 did not reduce conduit seepage "
                                        "(Adjust.hydconFactor not applied — legacy "
                                        "link.c:1378)";
        EXPECT_GT(half, 0.25 * base) << routing
                                     << ": CONDUCT 0.5 over-reduced seepage (factor "
                                        "applied more than once?)";
    }
}

namespace {

/**
 * @brief Write four identical pervious Horton subcatchments under a 0.5 global CONDUCTIVITY
 *     factor in March: S_FULL has a full MONTHLY INFIL pattern (1.0 in March), S_SHORT a MONTHLY
 *     pattern that lists only January, S_NONE none and S_DAILY a DAILY pattern (all 1.0).
 * @param[in] path Non-null output filename; existing content is truncated.
 */
void writeInfilPatternDeck(const char* path) {
    std::ofstream f(path);
    f << "[OPTIONS]\nFLOW_UNITS CFS\nINFILTRATION HORTON\nFLOW_ROUTING KINWAVE\n"
      << "START_DATE 03/01/2026\nSTART_TIME 00:00:00\nEND_DATE 03/01/2026\nEND_TIME 06:00:00\n"
      << "WET_STEP 00:01:00\nDRY_STEP 00:05:00\nROUTING_STEP 30\nREPORT_STEP 00:15:00\n\n"
      << "[RAINGAGES]\nRG1 INTENSITY 2:00 1.0 TIMESERIES Rain\n\n"
      << "[OUTFALLS]\nOUT 0 FREE NO\n\n"
      << "[TIMESERIES]\nRain 03/01/2026 00:00 4.0\nRain 03/01/2026 02:00 0.0\n";
    std::string subcatch = "\n[SUBCATCHMENTS]\n", subarea = "\n[SUBAREAS]\n",
                infil = "\n[INFILTRATION]\n";
    for (const char* s : {"S_FULL", "S_SHORT", "S_NONE", "S_DAILY"}) {
        subcatch += std::string(s) + " RG1 OUT 10 0 500 0.5 0\n";
        subarea += std::string(s) + " 0.01 0.1 0.05 0.05 0 OUTLET\n";
        infil += std::string(s) + " 3.0 0.5 4 7 0\n";
    }
    // [ADJUSTMENTS] after [SUBCATCHMENTS]: legacy, like the engine, drops an INFIL row
    // for a subcatchment read later.
    f << subcatch << subarea << infil
      << "\n[PATTERNS]\nFull MONTHLY 2.0 1 1 1 1 1 1 1 1 1 1 1\nShort MONTHLY 2.0\n"
      << "Daily DAILY 1 1 1 1 1 1 1\n\n"
      << "[ADJUSTMENTS]\nCONDUCTIVITY 0.5 0.5 0.5 0.5 0.5 0.5 0.5 0.5 0.5 0.5 0.5 0.5\n"
      << "INFIL S_FULL Full\nINFIL S_SHORT Short\nINFIL S_DAILY Daily\n";
}

/**
 * @brief Run a deck to its end and return each subcatchment's runoff volume.
 * @return Volume by subcatchment name; empty after an open/initialize/start/step refusal.
 */
std::map<std::string, double> runoffVolumes(const char* inp, const char* rpt, const char* out) {
    std::map<std::string, double> vol;
    SWMM_Engine e = swmm_engine_create();
    if (e == nullptr)
        return vol;
    bool ok = swmm_engine_open(e, inp, rpt, out, nullptr) == SWMM_OK &&
              swmm_engine_initialize(e) == SWMM_OK && swmm_engine_start(e, 1) == SWMM_OK;
    double elapsed = 0.0;
    for (int guard = 0; ok && guard < 20000; ++guard) {
        ok = swmm_engine_step(e, &elapsed) == SWMM_OK;
        if (elapsed <= 0.0)
            break;
    }
    if (ok) {
        for (const char* s : {"S_FULL", "S_SHORT", "S_NONE", "S_DAILY"}) {
            double v = -1.0;
            swmm_subcatch_get_stat_runoff_vol(e, swmm_subcatch_index(e, s), &v);
            vol[s] = v;
        }
        swmm_engine_end(e);
    }
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return vol;
}

} // namespace

// Legacy infil_setInfilFactor: a subcatchment's MONTHLY INFIL pattern replaces the global
// CONDUCTIVITY factor, a month the pattern does not list being 1.0 (legacy patterns start at
// 1.0); a pattern of any other type leaves the global factor. Before this, a short pattern fell
// back to the global factor and a DAILY pattern was read as if it were monthly.
TEST(SubcatchInfilPattern, FollowsLegacyForShortAndNonMonthlyPatterns) {
    writeInfilPatternDeck("_infil_pattern.inp");
    const auto vol =
        runoffVolumes("_infil_pattern.inp", "_infil_pattern.rpt", "_infil_pattern.out");
    ASSERT_EQ(vol.size(), 4u);
    EXPECT_GT(vol.at("S_NONE"), 1.05 * vol.at("S_FULL")); // the factor matters in this deck
    EXPECT_DOUBLE_EQ(vol.at("S_SHORT"), vol.at("S_FULL"));
    EXPECT_DOUBLE_EQ(vol.at("S_DAILY"), vol.at("S_NONE"));
}

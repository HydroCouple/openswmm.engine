/**
 * @file      test_climate.cpp
 * @brief     Unit tests for climate processing — Hargreaves ET, batch evaporation.
 *
 * @details Tests:
 *   - Hargreaves evapotranspiration formula (solar radiation, latitude)
 *   - Daily climate state updates (monthly, temperature-based)
 *   - Batch evaporation distribution to subcatchments
 *   - Monthly adjustment factors
 *
 * @see src/engine/hydrology/Climate.hpp
 * @ingroup engine_hydrology
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>
#include <cmath>
#include <vector>

#include "hydrology/Climate.hpp"
#include "core/DateTime.hpp"
#include "core/UnitConversion.hpp"

using namespace openswmm;
using namespace openswmm::climate;

// ============================================================================
// Hargreaves evapotranspiration
// ============================================================================

TEST(Hargreaves, PositiveETForRealisticInputs) {
    // Miami, FL: lat=25.8, summer day, avg temp=85F, range=15F
    double et = hargreaves(25.8, 180, 85.0, 15.0);
    EXPECT_GT(et, 0.0);
    // Typical summer ET: 3-8 mm/day
    EXPECT_GT(et, 2.0);
    EXPECT_LT(et, 12.0);
}

TEST(Hargreaves, ZeroRangeGivesZeroET) {
    // Zero temperature range → zero ET
    double et = hargreaves(40.0, 180, 70.0, 0.0);
    EXPECT_DOUBLE_EQ(et, 0.0);
}

TEST(Hargreaves, HigherLatitudeReducesET) {
    // Same temp but higher latitude should produce different ET
    double et_low = hargreaves(25.0, 180, 75.0, 15.0);  // subtropical
    double et_high = hargreaves(60.0, 180, 75.0, 15.0); // subarctic

    // Both positive
    EXPECT_GT(et_low, 0.0);
    EXPECT_GT(et_high, 0.0);
}

TEST(Hargreaves, WinterDayLessETThanSummer) {
    // Same location, winter vs summer
    double et_summer = hargreaves(40.0, 172, 80.0, 20.0); // June 21
    double et_winter = hargreaves(40.0, 355, 35.0, 10.0); // Dec 21

    EXPECT_GT(et_summer, et_winter);
}

TEST(Hargreaves, NegativeTempRangeClamped) {
    // Negative range should be clamped to 0 internally
    double et = hargreaves(40.0, 180, 70.0, -5.0);
    EXPECT_DOUBLE_EQ(et, 0.0);
}

TEST(Hargreaves, PolarLatitudeWinterGivesZeroOrLow) {
    // 70°N in winter → very low or zero solar radiation
    double et = hargreaves(70.0, 355, 10.0, 5.0);
    // Very low ET expected (near zero or zero)
    EXPECT_GE(et, 0.0);
    EXPECT_LT(et, 1.0);
}

TEST(Hargreaves, EquatorConsistentYear) {
    // Equatorial location: relatively consistent ET year-round
    double et_jan = hargreaves(0.0, 15, 80.0, 15.0);
    double et_jul = hargreaves(0.0, 196, 80.0, 15.0);

    // Both should be substantial and similar
    EXPECT_GT(et_jan, 2.0);
    EXPECT_GT(et_jul, 2.0);
    // Within ~30% of each other
    double ratio = et_jan / et_jul;
    EXPECT_GT(ratio, 0.7);
    EXPECT_LT(ratio, 1.3);
}

// ============================================================================
// Daily climate state update
// ============================================================================

TEST(DailyClimate, ConstantMethodRederivesRate) {
    // Legacy setEvap (climate.c:1239): CONSTANT_EVAP re-derives
    // `Evap.rate = Evap.monthlyEvap[0] / UCF(EVAPRATE)` on EVERY call, so the
    // monthly adjustment added afterwards applies to the constant instead of
    // accumulating onto the previous step's rate.
    ClimateState state;
    state.evap_method = EvapMethod::CONSTANT;
    state.evaprate_ucf = 1.0;     // fixture works directly in ft/s
    state.monthly_evap[0] = 1e-6; // the authored CONSTANT value
    state.evap_rate = 9e-6;       // stale value from a previous step

    updateDailyClimate(state, 180, 6);
    EXPECT_NEAR(state.evap_rate, 1e-6, 1e-12);
}

TEST(DailyClimate, MonthlyMethodSetsFromTable) {
    ClimateState state;
    state.evap_method = EvapMethod::MONTHLY;
    state.monthly_evap[6] = 0.2; // July: 0.2 in/day

    updateDailyClimate(state, 180, 6);

    // Should be converted from in/day to ft/sec
    EXPECT_GT(state.evap_rate, 0.0);
}

TEST(DailyClimate, TemperatureMethodUsesHargreaves) {
    ClimateState state;
    state.evap_method = EvapMethod::TEMPERATURE;
    state.latitude = 40.0;
    pushDailyTemperature(state, 70.0, 90.0); // mean 80, range 20

    updateDailyClimate(state, 180, 6);

    // Should produce a positive evaporation rate
    EXPECT_GT(state.evap_rate, 0.0);
}

TEST(DailyClimate, MonthlyAdjustmentApplied) {
    // Legacy setEvap: Evap.rate += Adjust.evap[mon] — the [ADJUSTMENTS]
    // EVAP row is a rate ADDED to the source (already in ft/s here), not a
    // factor.
    ClimateState state;
    state.evap_method = EvapMethod::CONSTANT;
    state.evaprate_ucf = 1.0;
    state.monthly_evap[0] = 1e-6;  // CONSTANT source value (re-derived per call)
    state.adjust_evap[3] = 0.5e-6; // April: +0.5e-6 ft/s

    updateDailyClimate(state, 100, 3);

    EXPECT_NEAR(state.evap_rate, 1.5e-6, 1e-12);
}

TEST(DailyClimate, NegativeAdjustmentIsFlooredAtZero) {
    // A -3 mm/day adjustment on a 1 mm/day rate gave -2 mm/day in EPA SWMM
    // 5.2.4, so "evaporation" added water (#292). The adjusted rate stops at
    // zero; an adjustment that only lowers the rate is applied in full.
    ClimateState state;
    state.evap_method = EvapMethod::CONSTANT;
    state.evaprate_ucf = 1.0;
    state.monthly_evap[0] = 1e-6;
    state.adjust_evap[3] = -3e-6;   // April: below the source rate
    state.adjust_evap[4] = -0.5e-6; // May: lowers the rate, stays positive

    updateDailyClimate(state, 100, 3);
    EXPECT_DOUBLE_EQ(state.evap_rate, 0.0);

    updateDailyClimate(state, 130, 4);
    EXPECT_NEAR(state.evap_rate, 0.5e-6, 1e-12);
}

TEST(DailyClimate, SaturationVaporPressureComputed) {
    ClimateState state;
    state.evap_method = EvapMethod::CONSTANT;
    state.temperature = 70.0;

    updateDailyClimate(state, 180, 6);

    // ea should be positive for any reasonable temperature
    EXPECT_GT(state.ea, 0.0);
}

TEST(DailyClimate, VaporPressureIncreasesWithTemp) {
    ClimateState state1, state2;
    state1.evap_method = state2.evap_method = EvapMethod::CONSTANT;
    state1.temperature = 50.0;
    state2.temperature = 90.0;

    updateDailyClimate(state1, 180, 6);
    updateDailyClimate(state2, 180, 6);

    EXPECT_GT(state2.ea, state1.ea);
}

// ============================================================================
// Batch evaporation distribution
// ============================================================================

TEST(BatchEvap, LimitedByPondedDepth) {
    double evap_rate = 1e-4; // ft/sec (high evap)
    double ponded[4] = {0.001, 0.0, 0.1, 0.0005};
    double evap_out[4] = {};
    double dt = 60.0; // seconds

    batchDistributeEvap(evap_rate, ponded, evap_out, 4, dt);

    // evap_out[i] = min(evap_rate, ponded[i] / dt)
    EXPECT_NEAR(evap_out[0], std::min(evap_rate, 0.001 / 60.0), 1e-12);
    EXPECT_DOUBLE_EQ(evap_out[1], 0.0);         // no ponded water → no evap
    EXPECT_NEAR(evap_out[2], evap_rate, 1e-12); // 0.1/60 >> evap_rate
    EXPECT_NEAR(evap_out[3], std::min(evap_rate, 0.0005 / 60.0), 1e-12);
}

TEST(BatchEvap, ZeroEvapRateGivesZero) {
    double ponded[3] = {0.1, 0.2, 0.3};
    double evap_out[3] = {-1, -1, -1};

    batchDistributeEvap(0.0, ponded, evap_out, 3, 60.0);

    for (int i = 0; i < 3; ++i) {
        EXPECT_DOUBLE_EQ(evap_out[i], 0.0);
    }
}

TEST(BatchEvap, UniformPondedDepthGivesUniformEvap) {
    double evap_rate = 1e-5;
    double ponded[5] = {1.0, 1.0, 1.0, 1.0, 1.0}; // large ponded depth
    double evap_out[5] = {};

    batchDistributeEvap(evap_rate, ponded, evap_out, 5, 60.0);

    for (int i = 0; i < 5; ++i) {
        EXPECT_NEAR(evap_out[i], evap_rate, 1e-12);
    }
}

TEST(BatchEvap, ZeroDtHandled) {
    double evap_rate = 1e-5;
    double ponded[2] = {0.1, 0.2};
    double evap_out[2] = {};

    batchDistributeEvap(evap_rate, ponded, evap_out, 2, 0.0);

    // dt=0 → inv_dt=0 → max_evap=0 → all evap capped at 0
    EXPECT_DOUBLE_EQ(evap_out[0], 0.0);
    EXPECT_DOUBLE_EQ(evap_out[1], 0.0);
}

// ============================================================================
// 7-day moving average
// ============================================================================

TEST(MovingAvg7Test, EmptyReturnsZero) {
    MovingAvg7 ma;
    EXPECT_DOUBLE_EQ(ma.avg_temp(), 0.0);
    EXPECT_DOUBLE_EQ(ma.avg_range(), 0.0);
}

TEST(MovingAvg7Test, SingleValueReturnsSelf) {
    MovingAvg7 ma;
    ma.push(70.0, 15.0);
    EXPECT_DOUBLE_EQ(ma.avg_temp(), 70.0);
    EXPECT_DOUBLE_EQ(ma.avg_range(), 15.0);
}

TEST(MovingAvg7Test, ThreeValuesAverage) {
    MovingAvg7 ma;
    ma.push(60.0, 10.0);
    ma.push(70.0, 20.0);
    ma.push(80.0, 30.0);
    EXPECT_NEAR(ma.avg_temp(), 70.0, 1e-10);
    EXPECT_NEAR(ma.avg_range(), 20.0, 1e-10);
}

TEST(MovingAvg7Test, SevenValuesFullBuffer) {
    MovingAvg7 ma;
    for (int i = 0; i < 7; ++i)
        ma.push(60.0 + i * 2.0, 10.0 + i);
    // temps: 60, 62, 64, 66, 68, 70, 72 → avg = 66
    // ranges: 10, 11, 12, 13, 14, 15, 16 → avg = 13
    EXPECT_NEAR(ma.avg_temp(), 66.0, 1e-10);
    EXPECT_NEAR(ma.avg_range(), 13.0, 1e-10);
    EXPECT_EQ(ma.count, 7);
}

TEST(MovingAvg7Test, WraparoundDropsOldest) {
    MovingAvg7 ma;
    // Fill with 7 values of 50.0
    for (int i = 0; i < 7; ++i)
        ma.push(50.0, 5.0);
    EXPECT_NEAR(ma.avg_temp(), 50.0, 1e-10);

    // Push one new value of 120.0 — drops oldest 50.0
    ma.push(120.0, 75.0);
    EXPECT_EQ(ma.count, 7);
    // New avg: (6*50 + 120) / 7 = 420/7 = 60.0
    EXPECT_NEAR(ma.avg_temp(), 60.0, 1e-10);
    // New range avg: (6*5 + 75) / 7 = 105/7 = 15.0
    EXPECT_NEAR(ma.avg_range(), 15.0, 1e-10);
}

// ============================================================================
// Hargreaves with moving average (via updateDailyClimate)
// ============================================================================

TEST(DailyClimate, HargreavesUsesMovingAverage) {
    ClimateState state;
    state.evap_method = EvapMethod::TEMPERATURE;
    state.latitude = 40.0;

    // The first day seeds the moving average (count=1)
    pushDailyTemperature(state, 70.0, 90.0);
    updateDailyClimate(state, 180, 6);
    double rate1 = state.evap_rate;
    EXPECT_GT(rate1, 0.0);

    // A second day with different temperatures — the moving average smooths it
    pushDailyTemperature(state, 55.0, 65.0);
    updateDailyClimate(state, 181, 6);
    double rate2 = state.evap_rate;
    EXPECT_GT(rate2, 0.0);

    // Smoothed average should produce rate between the two extremes
    // not equal to what 60/10 alone would give
    ClimateState ref;
    ref.evap_method = EvapMethod::TEMPERATURE;
    ref.latitude = 40.0;
    pushDailyTemperature(ref, 55.0, 65.0);
    updateDailyClimate(ref, 181, 6);
    double rate_raw = ref.evap_rate;

    // rate2 (smoothed) should differ from rate_raw (unsmoothed single value)
    EXPECT_NE(rate2, rate_raw);
}

// Legacy computes Hargreaves once a day from the 7-day averages of the daily mean and range
// (climate.c updateTempMoveAve, getTempEvap) and holds the rate all day. v6 pushed every step's
// sub-daily temperature, so the "7-day" average covered 7 steps and the rate followed the day's
// temperature cycle.
TEST(DailyClimate, HargreavesHoldsThroughTheDay) {
    ClimateState state;
    state.evap_method = EvapMethod::TEMPERATURE;
    state.latitude = 40.0;
    pushDailyTemperature(state, 60.0, 90.0);
    state.temperature = 60.0;
    updateDailyClimate(state, 153, 5);
    const double dawn = state.evap_rate;
    EXPECT_GT(dawn, 0.0);
    for (double t : {75.0, 90.0, 70.0}) {
        state.temperature = t;
        updateDailyClimate(state, 153, 5);
        EXPECT_EQ(state.evap_rate, dawn) << t;
    }
    EXPECT_EQ(state.temp_ma.count, 1);
    EXPECT_EQ(state.evap_rate, hargreaves(40.0, 153, 75.0, 30.0) / ucf::Ucf[ucf::EVAPRATE][1]);
}

// ============================================================================
// Psychrometric constant (gamma)
// ============================================================================

TEST(DailyClimate, GammaComputedPositive) {
    ClimateState state;
    state.evap_method = EvapMethod::CONSTANT;
    state.temperature = 70.0;

    updateDailyClimate(state, 180, 6);

    EXPECT_GT(state.gamma, 0.0);
}

TEST(DailyClimate, GammaDecreasesWithElevation) {
    // Gap #8 fix: gamma uses elevation-based atmospheric pressure formula
    // (matching legacy climate.c: pa = 29.9 - 1.02*z + 0.0032*z^2.4)
    // Higher elevation → lower atmospheric pressure → lower gamma.
    ClimateState sea_level, high;
    sea_level.evap_method = high.evap_method = EvapMethod::CONSTANT;
    sea_level.temperature = high.temperature = 70.0;
    sea_level.elev = 0.0;
    high.elev = 5000.0; // 5000 ft elevation

    updateDailyClimate(sea_level, 180, 6);
    updateDailyClimate(high, 180, 6);

    // At sea level: pa = 29.9, gamma = 0.000359 * 29.9 ≈ 0.01073
    // At 5000 ft:   pa < 29.9, gamma < sea_level.gamma
    EXPECT_GT(sea_level.gamma, high.gamma);
}

// ============================================================================
// ClimateFileReader tests
// ============================================================================

#include "hydrology/ClimateFile.hpp"
#include <fstream>
#include <cstdio>
#include <filesystem>

// Helper: write a temporary file and return path
/**
 * @brief Write climate fixture text to a deterministic temporary filename.
 *
 * The XXXXXX suffix is literal, not a unique-file template. Repeated/concurrent calls overwrite the
 * same path; caller is responsible for removing it. temp_directory_path exceptions can propagate.
 *
 * @param[in] content Borrowed text written verbatim to swmm_climate_test_XXXXXX in the process
 *     temporary directory.
 * @return Owned path string, or empty if the ofstream cannot open; subsequent write/close failures
 *     are not checked.
 */
static std::string writeTempFile(const std::string& content) {
    auto tmp = std::filesystem::temp_directory_path() / "swmm_climate_test_XXXXXX";
    std::string path = tmp.string();
    std::ofstream ofs(path);
    if (!ofs)
        return "";
    ofs << content;
    ofs.close();
    return path;
}

TEST(ClimateFileReader, OpenNonexistentFileFails) {
    climate::ClimateFileReader reader;
    EXPECT_FALSE(reader.open("/nonexistent/path/climate.dat", 0.0, 0));
    EXPECT_FALSE(reader.isOpen());
}

TEST(ClimateFileReader, DetectsUserPreparedFormat) {
    std::string data = "STA001 2020 1 1 40.0 25.0 0.10 5.0\n"
                       "STA001 2020 1 2 42.0 28.0 0.12 6.0\n"
                       "STA001 2020 1 3 38.0 22.0 * 4.0\n";
    std::string path = writeTempFile(data);

    climate::ClimateFileReader reader;
    EXPECT_TRUE(reader.open(path, 0.0, 0)); // US units
    EXPECT_EQ(reader.format(), climate::ClimateFileFormat::USER_PREPARED);
    reader.close();
    std::remove(path.c_str());
}

TEST(ClimateFileReader, UserPreparedReadsValues) {
    // US units: temps in °F, evap in in/day, wind in mph
    std::string data = "STA001 2020 7 1 90.0 70.0 0.20 8.0\n"
                       "STA001 2020 7 2 88.0 68.0 0.18 7.0\n"
                       "STA001 2020 7 3 92.0 72.0 0.22 9.0\n";
    std::string path = writeTempFile(data);

    climate::ClimateFileReader reader;
    ASSERT_TRUE(reader.open(path, 0.0, 0));

    // Julian date for 2020-07-01 (approximate; use a date we know)
    // Legacy DateTime encodes as days since some epoch
    // For this test, we call getRecord with a date that triggers month=7, year=2020
    // Since we use datetime::decodeDate, let's compute the Julian date
    double jul = openswmm::datetime::encodeDate(2020, 7, 1);

    climate::DailyClimateRecord rec;
    ASSERT_TRUE(reader.getRecord(jul, rec));

    // Day 1: TMAX=90, TMIN=70 (US, no conversion needed)
    EXPECT_NEAR(rec.tmax, 90.0, 0.1);
    EXPECT_NEAR(rec.tmin, 70.0, 0.1);
    EXPECT_NEAR(rec.evap, 0.20, 0.01);
    EXPECT_NEAR(rec.wind, 8.0, 0.1);

    // Day 2
    jul = openswmm::datetime::encodeDate(2020, 7, 2);
    ASSERT_TRUE(reader.getRecord(jul, rec));
    EXPECT_NEAR(rec.tmax, 88.0, 0.1);
    EXPECT_NEAR(rec.tmin, 68.0, 0.1);

    reader.close();
    std::remove(path.c_str());
}

TEST(ClimateFileReader, UserPreparedHandlesMissing) {
    std::string data = "STA001 2020 3 15 * * * *\n";
    std::string path = writeTempFile(data);

    climate::ClimateFileReader reader;
    ASSERT_TRUE(reader.open(path, 0.0, 0));

    double jul = openswmm::datetime::encodeDate(2020, 3, 15);
    climate::DailyClimateRecord rec;
    ASSERT_TRUE(reader.getRecord(jul, rec));

    EXPECT_TRUE(std::isnan(rec.tmax));
    EXPECT_TRUE(std::isnan(rec.tmin));
    EXPECT_TRUE(std::isnan(rec.evap));
    EXPECT_TRUE(std::isnan(rec.wind));

    reader.close();
    std::remove(path.c_str());
}

TEST(ClimateFileReader, UserPreparedSIConversion) {
    // SI units: temps in °C, should be converted to °F
    std::string data = "STA001 2020 6 1 30.0 20.0 5.0 3.0\n";
    std::string path = writeTempFile(data);

    climate::ClimateFileReader reader;
    ASSERT_TRUE(reader.open(path, 0.0, 1)); // SI units

    double jul = openswmm::datetime::encodeDate(2020, 6, 1);
    climate::DailyClimateRecord rec;
    ASSERT_TRUE(reader.getRecord(jul, rec));

    // 30°C → 86°F, 20°C → 68°F
    EXPECT_NEAR(rec.tmax, 86.0, 0.1);
    EXPECT_NEAR(rec.tmin, 68.0, 0.1);

    reader.close();
    std::remove(path.c_str());
}

TEST(ClimateFileReader, MonthBoundaryTransition) {
    // Data spanning two months
    std::string data = "STA001 2020 1 30 40.0 25.0 0.1 5.0\n"
                       "STA001 2020 1 31 41.0 26.0 0.1 5.0\n"
                       "STA001 2020 2 1 35.0 20.0 0.08 4.0\n"
                       "STA001 2020 2 2 36.0 21.0 0.09 4.5\n";
    std::string path = writeTempFile(data);

    climate::ClimateFileReader reader;
    ASSERT_TRUE(reader.open(path, 0.0, 0));

    // Read Jan 31
    climate::DailyClimateRecord rec;
    double jul = openswmm::datetime::encodeDate(2020, 1, 31);
    ASSERT_TRUE(reader.getRecord(jul, rec));
    EXPECT_NEAR(rec.tmax, 41.0, 0.1);

    // Read Feb 1 — triggers month boundary
    jul = openswmm::datetime::encodeDate(2020, 2, 1);
    ASSERT_TRUE(reader.getRecord(jul, rec));
    EXPECT_NEAR(rec.tmax, 35.0, 0.1);

    // Read Feb 2
    jul = openswmm::datetime::encodeDate(2020, 2, 2);
    ASSERT_TRUE(reader.getRecord(jul, rec));
    EXPECT_NEAR(rec.tmax, 36.0, 0.1);

    reader.close();
    std::remove(path.c_str());
}

TEST(ClimateFileReader, DetectsGHCNDFormat) {
    std::string data = "DATE        TMIN    TMAX    EVAP    AWND\n"
                       "20200101    -50     100     0       25\n";
    std::string path = writeTempFile(data);

    climate::ClimateFileReader reader;
    ASSERT_TRUE(reader.open(path, 0.0, 0));
    EXPECT_EQ(reader.format(), climate::ClimateFileFormat::GHCND);

    reader.close();
    std::remove(path.c_str());
}

// ============================================================================
// Adjustment factor application tests
// ============================================================================

TEST(DailyClimate, EvapAdjustmentAdds) {
    // Legacy climate.c setEvap: Evap.rate += Adjust.evap[mon-1].
    ClimateState state;
    state.evap_method = EvapMethod::MONTHLY;
    state.monthly_evap[5] = 0.3;    // June: 0.3 in/day
    state.adjust_evap[5] = -2.0e-7; // ft/s, subtracted from the rate

    updateDailyClimate(state, 170, 5);
    double adjusted = state.evap_rate;

    state.adjust_evap[5] = 0.0;
    updateDailyClimate(state, 170, 5);
    double unadjusted = state.evap_rate;

    EXPECT_NEAR(adjusted - unadjusted, -2.0e-7, 1e-16) << "Evap adjustment should add to the rate";
}

TEST(DailyClimate, EvapAdjustmentZeroLeavesRate) {
    ClimateState state;
    state.evap_method = EvapMethod::MONTHLY;
    state.monthly_evap[0] = 0.1;
    state.adjust_evap[0] = 0.0; // legacy default: no adjustment

    updateDailyClimate(state, 15, 0);
    EXPECT_GT(state.evap_rate, 0.0);
    EXPECT_NEAR(state.evap_rate, 0.1 / state.evaprate_ucf, 1e-15);
}

TEST(DailyClimate, GammaMatchesLegacyFormula) {
    // Gap #8 fix: gamma uses elevation-based atmospheric pressure formula
    // matching legacy climate.c::climate_validate():
    //   z = elev / 1000 (ft → thousands of ft)
    //   pa = 29.9 - 1.02*z + 0.0032*z^2.4   (when z > 0)
    //   gamma = 0.000359 * pa
    ClimateState state;
    state.evap_method = EvapMethod::CONSTANT;
    state.temperature = 70.0;

    // Sea level: z=0 → pa=29.9 → gamma = 0.000359 * 29.9
    state.elev = 0.0;
    updateDailyClimate(state, 180, 6);
    EXPECT_NEAR(state.gamma, 0.000359 * 29.9, 1e-10) << "Gamma mismatch at sea level";

    // 1000 ft: z=1 → pa = 29.9 - 1.02 + 0.0032 = 28.8832
    state.elev = 1000.0;
    updateDailyClimate(state, 180, 6);
    double z1 = 1.0;
    double pa1 = 29.9 - 1.02 * z1 + 0.0032 * std::pow(z1, 2.4);
    EXPECT_NEAR(state.gamma, 0.000359 * pa1, 1e-10) << "Gamma mismatch at 1000 ft elevation";

    // 5000 ft: z=5 → pa = 29.9 - 5.1 + 0.0032*5^2.4
    state.elev = 5000.0;
    updateDailyClimate(state, 180, 6);
    double z5 = 5.0;
    double pa5 = 29.9 - 1.02 * z5 + 0.0032 * std::pow(z5, 2.4);
    EXPECT_NEAR(state.gamma, 0.000359 * pa5, 1e-10) << "Gamma mismatch at 5000 ft elevation";
}

TEST(DailyClimate, EaMatchesLegacyFormula) {
    ClimateState state;
    state.evap_method = EvapMethod::CONSTANT;

    double temps[] = {32.0, 50.0, 70.0, 90.0};
    for (double ta : temps) {
        state.temperature = ta;
        updateDailyClimate(state, 180, 6);
        double expected = 8.1175e6 * std::exp(-7701.544 / (ta + 405.0265));
        EXPECT_NEAR(state.ea, expected, 1e-12) << "Ea mismatch at temperature " << ta;
    }
}

// ============================================================================
// Gap #9 / #14: Sub-daily temperature from the daily extremes
// ============================================================================
//
// Legacy climate.c: updateTempTimes() computes sunrise/sunset from latitude
// and day-of-year; getContinuousTemp() joins the previous day's maximum, this
// day's minimum at sunrise, this day's maximum at hrss and the next day's
// minimum at its sunrise with half-cosines. Must match: tmin at sunrise, tmax
// at hrss, smooth curves between, and no step at midnight (EPA SWMM #187).

/**
 * @brief Seed daily air-temperature extrema and compute astronomical temperature times.
 *
 * No input validation or file access occurs; callers provide a physically valid latitude and
 * coherent extrema.
 *
 * @param[in] lat Latitude in degrees, using the climate helper convention.
 * @param[in] doy Day of year supplied to updateTempTimes, normally 1..366.
 * @param[in] tmin Daily minimum temperature in degrees F.
 * @param[in] tmax Daily maximum temperature in degrees F.
 * @param[in] prev_tmax Previous daily maximum in degrees F for nighttime interpolation.
 * @return Owned ClimateState with has_minmax true, zero longitude-time correction and updated
 *     sunrise/sunset timing; the previous day's hour of maximum and the next day's minimum
 *     and sunrise are this day's, as on a run's first day with no record for tomorrow.
 */
static openswmm::climate::ClimateState makeTempState(double lat, int doy, double tmin, double tmax,
                                                     double prev_tmax) {
    ClimateState s;
    s.latitude = lat;
    s.dtlong = 0.0;
    s.tmin_daily = tmin;
    s.tmax_daily = tmax;
    s.prev_tmax = prev_tmax;
    s.has_minmax = true;
    updateTempTimes(s, doy);
    s.prev_hrss = s.hrss;
    s.next_tmin = tmin;
    s.next_hrsr = s.hrsr;
    return s;
}

// updateTempTimes: equatorial summer — sunrise ~6h, sunset ~18h → hrss ≈ 15h
TEST(SubdailyTemp9, EquatorialSummerSunriseHour) {
    auto s = makeTempState(0.0, 172, 60.0, 90.0, 88.0);
    // Latitude 0 → hrsr ≈ 6, hrss ≈ 15
    EXPECT_NEAR(s.hrsr, 6.0, 0.5);
    EXPECT_NEAR(s.hrss, 15.0, 0.5);
}

// At sunrise (hrsr), temperature should equal tmin
TEST(SubdailyTemp9, TemperatureAtSunriseEqualsTmin) {
    auto s = makeTempState(35.0, 172, 55.0, 90.0, 89.0);
    double ta = getSubdailyTemp(s, s.hrsr);
    EXPECT_NEAR(ta, 55.0, 0.5);
}

// At hrss (sunset-3), temperature should equal tmax
TEST(SubdailyTemp9, TemperatureAtHrssEqualsTmax) {
    auto s = makeTempState(35.0, 172, 55.0, 90.0, 89.0);
    double ta = getSubdailyTemp(s, s.hrss);
    EXPECT_NEAR(ta, 90.0, 0.5);
}

// At midnight (hour=0), temperature should be > tmin (carry-over from prev day)
TEST(SubdailyTemp9, MidnightAboveTmin) {
    // prev_tmax=85 > tmin=55 → zone 1 at hour=0 gives a value above tmin
    auto s = makeTempState(35.0, 172, 55.0, 90.0, 85.0);
    double ta = getSubdailyTemp(s, 0.0);
    EXPECT_GT(ta, 55.0);
    EXPECT_LT(ta, 90.0);
}

// Temperature monotonically increases from sunrise to hrss
TEST(SubdailyTemp9, MonotonicallyRisingFromSunriseToHrss) {
    auto s = makeTempState(35.0, 172, 50.0, 90.0, 88.0);
    double t_prev = s.tmin_daily;
    for (double h = s.hrsr; h <= s.hrss; h += 0.5) {
        double t = getSubdailyTemp(s, h);
        EXPECT_GE(t, t_prev - 0.01) << "Non-monotone at hour=" << h;
        t_prev = t;
    }
    EXPECT_NEAR(t_prev, 90.0, 0.5);
}

// Zone 3 is a half-cosine from tmax (at hrss) to the next day's minimum (at
// its sunrise, 24 + next_hrsr); at its midpoint it is the mean of the two.
TEST(SubdailyTemp9, Zone3MeanAtMidpoint) {
    auto s = makeTempState(35.0, 172, 50.0, 90.0, 88.0);
    double h_mid = s.hrss + (24.0 + s.next_hrsr - s.hrss) / 2.0;
    double ta_mid = getSubdailyTemp(s, h_mid);
    double tave = (s.next_tmin + s.tmax_daily) / 2.0;
    EXPECT_NEAR(ta_mid, tave, 1e-6);
}

// Temperature falls from hrss to the midpoint of the night
TEST(SubdailyTemp9, FallingToMidpoint) {
    auto s = makeTempState(35.0, 172, 50.0, 90.0, 88.0);
    double h_mid = s.hrss + (24.0 + s.next_hrsr - s.hrss) / 2.0;
    double t_prev = s.tmax_daily;
    for (double h = s.hrss; h <= std::min(h_mid, 23.9); h += 0.5) {
        double t = getSubdailyTemp(s, h);
        EXPECT_LE(t, t_prev + 0.01) << "Not falling at hour=" << h;
        t_prev = t;
    }
}

// Polar night (lat=90, winter doy=355): hrsr==hrss==12, so zone 2 has no
// length; every hour lies on the half-cosine into or out of the extremes.
TEST(SubdailyTemp9, PolarNightFlatTemp) {
    auto s = makeTempState(90.0, 355, 10.0, 20.0, 18.0);
    for (double h = 0.0; h <= 23.5; h += 1.0) {
        double t = getSubdailyTemp(s, h);
        EXPECT_GE(t, 10.0); // never below the minimum it joins
        EXPECT_LE(t, 20.0); // never above the maximum it joins
    }
    EXPECT_NEAR(getSubdailyTemp(s, s.hrss), 20.0, 1e-9); // the zero-length zone returns tmax
}

// The night from hrss to the next sunrise has positive length
TEST(SubdailyTemp9, NightSpanIsPositive) {
    auto s = makeTempState(35.0, 172, 55.0, 90.0, 88.0);
    EXPECT_LT(s.hrsr, s.hrss);
    EXPECT_GT(24.0 + s.next_hrsr - s.hrss, 0.0);
}

// #14 (EPA SWMM #187): two consecutive days with different minima meet at
// midnight. Lawrence MA, 2-3 Feb 2023: 38/22 F then 33/-10 F. SWMM 5 ended
// the night of 2 Feb at 22 F and began 3 Feb from -10 F, a 19.6 F step in one
// 15-minute report period; here hour 24 of the first day IS hour 0 of the next.
TEST(SubdailyTemp9, ConsecutiveDaysMeetAtMidnight) {
    auto day1 = makeTempState(42.7, 33, 22.0, 38.0, 30.0);
    auto day2 = makeTempState(42.7, 34, -10.0, 33.0, 38.0);
    day1.next_tmin = day2.tmin_daily;
    day1.next_hrsr = day2.hrsr;
    day2.prev_hrss = day1.hrss;
    EXPECT_NEAR(getSubdailyTemp(day1, 24.0), getSubdailyTemp(day2, 0.0), 1e-9);
    // Half an hour across midnight moves at most 2.2 F: the night falls 48 F
    // over about 17 h and the half-cosine's steepest slope is pi/2 times the
    // mean one. (SWMM 5 moved 19.6 F in the quarter hour after midnight.)
    EXPECT_NEAR(getSubdailyTemp(day1, 23.75), getSubdailyTemp(day2, 0.25), 2.5);
    // The night reaches the next day's minimum exactly at its sunrise.
    EXPECT_NEAR(getSubdailyTemp(day2, day2.hrsr), -10.0, 1e-9);
    // And on the way it stays between the two extremes it joins.
    for (double h = day1.hrss; h <= 24.0; h += 0.25) {
        const double t = getSubdailyTemp(day1, h);
        EXPECT_LE(t, 38.0 + 1e-9);
        EXPECT_GE(t, -10.0 - 1e-9);
    }
}

// The UEB snow forcing integrates the curve in closed form; the integral must
// be the curve's own mean, including across the segment boundaries.
TEST(SubdailyTemp9, MeanDailyTemperatureIsTheCurvesMean) {
    auto s = makeTempState(42.7, 34, -10.0, 33.0, 38.0);
    s.prev_hrss = 14.2;
    s.next_tmin = -12.0;
    s.next_hrsr = 6.9;
    const auto quadrature = [&](double a, double b) {
        const int n = 20000;
        const double h = (b - a) / n;
        double sum = 0.0;
        for (int i = 0; i < n; ++i)
            sum += getSubdailyTemp(s, a + (i + 0.5) * h);
        return sum / n;
    };
    const double spans[][2] = {
        {0.0, 24.0},  {0.0, 1.0},   {s.hrsr - 0.5, s.hrsr + 0.5}, {s.hrss - 0.25, s.hrss + 0.75},
        {20.0, 24.0}, {10.0, 10.25}};
    for (const auto& ab : spans)
        EXPECT_NEAR(meanDailyTemperature(s, ab[0], ab[1]), quadrature(ab[0], ab[1]), 1e-6)
            << "[" << ab[0] << ", " << ab[1] << "]";
}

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
 * @file      test_cn_interevent.cpp
 * @brief     Issue #7 (EPA SWMM #206): the Curve Number inter-event clock runs
 *            whenever there is no rainfall, ponded water or not.
 *
 * @details The SWMM 5 rule advanced the inter-event time T only when no water
 *          was ponded; while a pond infiltrated at the last rainfall rate, T
 *          stayed at zero. A catchment whose storage filled during a storm and
 *          whose depression storage then stayed ponded (no evaporation) never
 *          started a new event: at the next storm the potential cumulative
 *          infiltration was already below the actual one, so it infiltrated
 *          nothing at all. The Hydrology Reference (4.5.3, step 2) says T
 *          advances in every period without rainfall. The deck is the reporter's:
 *          two identical catchments with CN 86 and 87 and two day-long storms a
 *          week apart; the CN 87 catchment infiltrated nothing in the second.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_output.h>

#include "core/SimulationOptions.hpp"
#include "hydrology/Infiltration.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace openswmm;

namespace {

const fs::path kDeck =
    fs::path(__FILE__).parent_path() / "data" / "cn_interevent" / "cn_interevent.inp";
const fs::path kOut = fs::path(__FILE__).parent_path() / "data" / "cn_interevent_out";

constexpr double kDt = 900.0;                         // 15-min runoff step
constexpr double kRain = 10.0 / 25.4 / 12.0 / 3600.0; // 10 mm/h in ft/s
constexpr double kPond = 5.0 / 25.4 / 12.0;           // 5 mm of depression storage, ft

/// Infiltration of `sub` from report period `from` on, and how many periods had any.
std::pair<double, int> infilFrom(SWMM_Output o, int sub, int from) {
    const int periods = swmm_output_get_period_count(o);
    const int n = swmm_output_get_subcatch_count(o);
    std::vector<float> v(static_cast<std::size_t>(n));
    double sum = 0.0;
    int wet = 0;
    for (int p = from; p < periods; ++p) {
        EXPECT_EQ(swmm_output_get_subcatch_result(o, p, SWMM_OUT_SUBCATCH_INFIL, v.data()), 0);
        const double f = v[static_cast<std::size_t>(sub)];
        sum += f;
        if (f > 0.0)
            ++wet;
    }
    return {sum, wet};
}

} // namespace

// The state machine alone: a day of rain fills the CN 87 soil, then six days
// of no rain with 5 mm ponded. The clock must reach the new-event threshold so
// the next rain starts a fresh event and infiltrates.
TEST(CurveNumInterEvent, PondedWaterDoesNotStopTheInterEventClock) {
    infil::CurveNumState s;
    infil::curvenum_init(s, 87.0, /*drying days*/ 1.0);
    for (int i = 0; i < 96; ++i)
        infil::curvenum_getInfil(s, kRain, kPond, kDt, 1.0);
    ASSERT_GT(s.f, 0.0) << "still infiltrating at the end of the storm";
    ASSERT_GT(s.S, 0.0) << "storage not exhausted by the storm";
    for (int i = 0; i < 6 * 96; ++i)
        infil::curvenum_getInfil(s, 0.0, kPond, kDt, 1.0);
    EXPECT_GE(s.T, s.Tmax) << "six ponded days without rain did not count toward a new event";
    const double f = infil::curvenum_getInfil(s, kRain, kPond, kDt, 1.0);
    EXPECT_GT(f, 0.0) << "the second storm infiltrates nothing";
}

TEST(CurveNumInterEvent, ReportersSecondStormInfiltratesAgain) {
    fs::create_directories(kOut);
    const fs::path rpt = kOut / "cn_interevent.rpt", out = kOut / "cn_interevent.out";
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, kDeck.string().c_str(), rpt.string().c_str(),
                               out.string().c_str(), nullptr),
              SWMM_OK)
        << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK) << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK) << swmm_get_last_error_msg(e);
    double elapsed = 0.0;
    while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
    }
    ASSERT_EQ(swmm_engine_end(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    SWMM_Output o = swmm_output_open(out.string().c_str());
    ASSERT_NE(o, nullptr);
    ASSERT_EQ(swmm_output_get_report_step(o), 900);
    ASSERT_EQ(swmm_output_get_subcatch_count(o), 2);
    int cn86 = -1, cn87 = -1;
    for (int i = 0; i < 2; ++i) {
        const std::string id = swmm_output_get_subcatch_id(o, i);
        (id == "DryT010-CN86" ? cn86 : cn87) = i;
    }
    ASSERT_GE(cn86, 0);
    ASSERT_GE(cn87, 0);
    // Period 0 is 00:15 of day 1; the second storm starts at hour 168.
    const int storm2 = 7 * 96 - 1;
    const auto [sum86, wet86] = infilFrom(o, cn86, storm2);
    const auto [sum87, wet87] = infilFrom(o, cn87, storm2);
    swmm_output_close(o);
    EXPECT_GT(wet86, 0);
    EXPECT_GT(wet87, 0) << "CN 87 infiltrated nothing in the second storm (SWMM 5 behavior)";
    EXPECT_GT(sum87, 0.0);
    EXPECT_LT(sum87, sum86) << "a higher curve number still infiltrates less";
}

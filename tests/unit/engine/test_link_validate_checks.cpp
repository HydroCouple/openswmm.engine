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
 * @file      test_link_validate_checks.cpp
 * @brief     Two legacy link_validate checks v6 lacked: ERROR 119 for a force main whose Geom2
 *            (C-factor or roughness height) is 0, and ERROR 122 for a pump whose startup depth is
 *            not above its shutoff depth.
 *
 * @details Both engines must refuse the deck with both errors, in link order (the force main is
 *          link 1, the pump link 2). Reports are written beside the deck in
 *          data/link_validate_checks/ with the `_` prefix that .gitignore excludes.
 */

#include <gtest/gtest.h>

#include <fstream>
#include <string>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/legacy/engine/openswmm_solver.h>

namespace {

constexpr const char* kDeck = "link_validate_checks/fm_roughness_pump_limits.inp";

std::string slurp(const char* path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void expectBothInLinkOrder(const std::string& rpt) {
    const auto fm = rpt.find("ERROR 119: invalid cross section for Link FM1");
    const auto pump =
        rpt.find("ERROR 122: startup depth not higher than shutoff depth for Pump P1");
    ASSERT_NE(fm, std::string::npos) << rpt;
    ASSERT_NE(pump, std::string::npos) << rpt;
    EXPECT_LT(fm, pump);
}

} // namespace

TEST(LinkValidateChecks, LegacyRefusesForceMainAndPumpLimits) {
    const int rc =
        swmm_open(kDeck, "link_validate_checks/_legacy.rpt", "link_validate_checks/_legacy.out");
    swmm_close();
    EXPECT_NE(rc, 0);
    expectBothInLinkOrder(slurp("link_validate_checks/_legacy.rpt"));
}

TEST(LinkValidateChecks, V6RefusesForceMainAndPumpLimits) {
    SWMM_Engine e = swmm_engine_create();
    EXPECT_NE(swmm_engine_open(e, kDeck, "link_validate_checks/_v6.rpt", "", nullptr), SWMM_OK);
    swmm_engine_destroy(e);
    expectBothInLinkOrder(slurp("link_validate_checks/_v6.rpt"));
}

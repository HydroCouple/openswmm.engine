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
 * @file      test_curve_one_token_row.cpp
 * @brief     A [CURVES] row with nothing after the curve name is ERROR 203 on both engines
 *            (engine issue #233).
 *
 * @details Legacy 5.3.0 counted SHAPE curves in input_countObjects by passing the token after a
 *          new curve's name to findmatch, so a one-token row (NULL) segfaulted it before any error
 *          was reported; EPA 5.2.4 has the same lines and stays as it is. v6 registered the curve
 *          and said nothing. Both now reach legacy's table_readCurve rule: fewer than two tokens is
 *          ERR_ITEMS. Reports are written beside the deck in data/curve_one_token/ with the `_`
 *          prefix that .gitignore excludes.
 */

#include <gtest/gtest.h>

#include <fstream>
#include <string>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/legacy/engine/openswmm_solver.h>

namespace {

constexpr const char* kDeck = "curve_one_token/one_token_curve.inp";

std::string slurp(const char* path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

} // namespace

TEST(CurveOneTokenRow, LegacyReportsTooFewItemsInsteadOfCrashing) {
    const int rc = swmm_open(kDeck, "curve_one_token/_legacy.rpt", "curve_one_token/_legacy.out");
    swmm_close();
    EXPECT_NE(rc, 0) << "the deck must be rejected";
    EXPECT_NE(slurp("curve_one_token/_legacy.rpt").find("ERROR 203: too few items"),
              std::string::npos);
}

TEST(CurveOneTokenRow, V6ReportsTooFewItems) {
    SWMM_Engine e = swmm_engine_create();
    EXPECT_NE(swmm_engine_open(e, kDeck, "curve_one_token/_v6.rpt", "", nullptr), SWMM_OK);
    const std::string msg = swmm_get_last_error_msg(e);
    EXPECT_NE(msg.find("ERROR 203: too few items"), std::string::npos) << msg;
    swmm_engine_destroy(e);
}

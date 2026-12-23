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
 * @file      test_rdii_chunks.cpp
 * @brief     Issue #279: RDII rain chunks book the rain that fell over them, in
 *            their own month, on a grid that tiles every wet step.
 *
 * @details Each deck rains on 100 acres with R = 1 (one response), so the RDII
 *          volume by hand is rain depth x 100 / 12 acre-ft. Before the fix:
 *          - grid: a 600 s rain interval against a 900 s WET_STEP drifted
 *            against the steps and gave 4.180 (hand 5.000);
 *          - control: the same storm on a dividing interval gave 5.000;
 *          - straddle: a chunk from 00:30 to 00:45 took the 00:30 rate for all
 *            15 minutes of a gage record that ends at 00:40, 7.500 (hand 6.667);
 *          - month: the chunk that ends at midnight on the 1st took the new
 *            month's R, 5.208 (hand 6.250);
 *          - shared: a gage drops from 1.2 to 0.6 in/hr inside a step and a
 *            second unit hydrograph (no node) also reads it, 6.250 (hand
 *            5.000); legacy's first chunk fix gave 4.167 there, the second
 *            group's earlier reads zeroing the gage rate the first one used.
 *          - cursor_1899 (#344): an hour of rain from 01:00 on a run's second
 *            day, the run starting on 12/31/1899; the chunk cursor compared
 *            dates rounded two ways and took the 01:00 chunk a tick early, which
 *            6.0 booked at the rate before it, 7.500 (hand 10.000); legacy, which
 *            read the gage there, gave 10.312. cursor_2026, the same storm from
 *            01/01/2026, gave 10.000 in both.
 *          Legacy gave the same numbers; tests/unit/legacy/engine/
 *          test_solver_rdii_chunks.cpp pins it on the same decks.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <openswmm/engine/openswmm_engine.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

namespace {

const fs::path kDecks = fs::path(__FILE__).parent_path() / "data" / "rdii_chunks";
const fs::path kOut = fs::path(__FILE__).parent_path() / "data" / "rdii_chunks_out";

std::string errors(SWMM_Engine e) {
    std::string s;
    if (const char* m = swmm_get_last_error_msg(e); m && *m)
        s += m;
    const int n = swmm_get_error_count(e);
    for (int i = 0; i < n; ++i)
        if (const char* m = swmm_get_error_at(e, i); m && *m)
            s += std::string("\n") + m;
    return s;
}

/// Run `inp` to completion through the C API, writing `rpt` and `out`.
void runDeck(const fs::path& inp, const fs::path& rpt, const fs::path& out) {
    SWMM_Engine e = swmm_engine_create();
    ASSERT_NE(e, nullptr);
    ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                               nullptr),
              SWMM_OK)
        << errors(e);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK) << errors(e);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK) << errors(e);
    double elapsed = 0.0;
    int rc;
    while ((rc = swmm_engine_step(e, &elapsed)) == SWMM_OK && elapsed > 0.0) {
    }
    ASSERT_EQ(rc, SWMM_OK) << errors(e);
    ASSERT_EQ(swmm_engine_end(e), SWMM_OK) << errors(e);
    ASSERT_EQ(swmm_engine_report(e), SWMM_OK) << errors(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

/// The routing continuity's RDII Inflow volume (acre-ft), or -1 if absent.
double rdiiInflow(const fs::path& rpt) {
    std::ifstream in(rpt);
    std::string line;
    while (std::getline(in, line)) {
        const auto at = line.find("RDII Inflow");
        if (at == std::string::npos)
            continue;
        // Skip the label's dot leader; the first number after it is the volume.
        std::istringstream rest(line.substr(line.find_first_not_of(". ", at + 11)));
        double volume = -1.0;
        rest >> volume;
        return volume;
    }
    return -1.0;
}

double runAndRead(const char* name) {
    fs::create_directories(kOut);
    const fs::path rpt = kOut / (std::string(name) + ".rpt");
    runDeck(kDecks / (std::string(name) + ".inp"), rpt, kOut / (std::string(name) + ".out"));
    return rdiiInflow(rpt);
}

} // namespace

TEST(RdiiChunks, IntervalThatDoesNotDivideTheWetStepKeepsTheVolume) {
    EXPECT_NEAR(runAndRead("grid"), 5.000, 0.002);
}

TEST(RdiiChunks, DividingIntervalIsUnchanged) {
    EXPECT_NEAR(runAndRead("control"), 5.000, 0.002);
}

TEST(RdiiChunks, ChunkStraddlingAGageRecordBooksTheRainThatFell) {
    EXPECT_NEAR(runAndRead("straddle"), 6.667, 0.002);
}

TEST(RdiiChunks, ChunkEndingAtMonthBoundaryUsesItsOwnMonth) {
    EXPECT_NEAR(runAndRead("month"), 6.250, 0.002);
}

TEST(RdiiChunks, SecondUnitHydrographOnTheGageKeepsTheFirstOnesRain) {
    EXPECT_NEAR(runAndRead("shared"), 5.000, 0.002);
}

TEST(RdiiChunks, StormFromAStartOn18991231KeepsTheVolume) {
    EXPECT_NEAR(runAndRead("cursor_1899"), 10.000, 0.002);
}

TEST(RdiiChunks, StormFromAStartOn20260101KeepsTheVolume) {
    EXPECT_NEAR(runAndRead("cursor_2026"), 10.000, 0.002);
}

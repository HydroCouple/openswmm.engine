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
 * @file      test_rdii_cursor_parity.cpp
 * @brief     Issues #220 and #344: the RDII chunk cursor takes one chunk per tick
 *            across the 8192nd elapsed day of a run, in both engines.
 *
 * @details Legacy createRdiiFile() forms each tick's date as `StartDateTime +
 *          elapsedTime / SECperDAY` and advances each rain chunk's date with
 *          datetime_addSeconds(), which re-quantizes to whole seconds. Its cursor
 *          compared the two: once the elapsed days passed 2^13 the quotient's rounding
 *          error could tip the tick date past the chunk date, and legacy then processed
 *          two rain chunks on every third 900-s tick and none on the next, and the RDII
 *          row generated on such a tick was really the following row's. #220 made 6.0
 *          do the same; since #344 both engines compare the cursor with the tick in
 *          exact elapsed seconds, so every tick takes the one chunk ending at it. The
 *          deck starts on 05/01/1948 like the 1000-year corpus case and carries only
 *          that case's 3-4 Oct 1970 storm, so the recession runs across 05 Oct 1970
 *          00:00, the 8192nd elapsed day. The pins are openswmm-legacy 5.3.0's reported
 *          lateral inflows on this deck after #344 (float32 as written to its .out; 6.0
 *          writes the same). A report at time t carries the routing step that started
 *          at t - 15 min, i.e. the row generated at that tick. Before #344 every third
 *          row from 00:30 on was the next row's (0.00276 at 00:45 instead of the
 *          recession's 0.00278).
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_output.h>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

const fs::path kDeck =
    fs::path(__FILE__).parent_path() / "data" / "rdii_cursor_parity" / "model.inp";
const fs::path kOut = fs::path(__FILE__).parent_path() / "data" / "rdii_cursor_parity_out";

/// One legacy report on 1970-10-05: node Sewer lateral inflow (cfs, float32).
struct LegacyPin {
    int hour;
    int minute;
    float lateral_inflow;
    const char* note;
};

const LegacyPin kPins[] = {
    {0, 15, 0.00282946345f, "row 00:00: smooth, before the day's first tipped tick"},
    {0, 30, 0.00280682649f, "row 00:15: smooth"},
    {0, 45, 0.00278418977f, "row 00:30: one chunk (two before #344, the row was 00:45's)"},
    {1, 0, 0.00276155281f, "row 00:45: one chunk (none before #344)"},
    {1, 30, 0.00271627912f, "row 01:15: one chunk (two before #344)"},
    {2, 15, 0.00264836848f, "row 02:00: one chunk (two before #344)"},
    {3, 0, 0.00258045783f, "row 02:45: one chunk (the first divergent hourly report of #220)"},
};

constexpr double kOct5_1970 = 25846.0; ///< SWMM DateTime of 1970-10-05 00:00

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

} // namespace

TEST(RdiiCursorParity, OneChunkPerTickAcrossDay8192) {
    fs::create_directories(kOut);
    const fs::path rpt = kOut / "model.rpt", out = kOut / "model.out";
    runDeck(kDeck, rpt, out);
    if (HasFatalFailure())
        return;

    SWMM_Output o = swmm_output_open(out.string().c_str());
    ASSERT_NE(o, nullptr);
    const int periods = swmm_output_get_period_count(o);
    const int n_nodes = swmm_output_get_node_count(o);
    const int step = swmm_output_get_report_step(o);
    ASSERT_EQ(step, 900);
    // Period 0 is the deck's REPORT_START_DATE 10/04/1970 00:00 (the file's
    // start-date field holds the simulation start). The two smooth pins
    // would catch any misalignment.
    const double report_start = kOct5_1970 - 1.0;
    ASSERT_EQ(n_nodes, 2);
    int sewer = -1;
    for (int i = 0; i < n_nodes; ++i)
        if (std::string(swmm_output_get_node_id(o, i)) == "Sewer")
            sewer = i;
    ASSERT_GE(sewer, 0);

    std::vector<float> values(static_cast<std::size_t>(n_nodes));
    for (const auto& pin : kPins) {
        const double date = kOct5_1970 + (pin.hour * 3600 + pin.minute * 60) / 86400.0;
        const int period = static_cast<int>(std::lround((date - report_start) * 86400.0 / step));
        ASSERT_GE(period, 0) << pin.note;
        ASSERT_LT(period, periods) << pin.note;
        ASSERT_EQ(
            swmm_output_get_node_result(o, period, SWMM_OUT_NODE_LATERAL_INFLOW, values.data()), 0)
            << pin.note;
        EXPECT_FLOAT_EQ(values[static_cast<std::size_t>(sewer)], pin.lateral_inflow)
            << "1970-10-05 " << pin.hour << ":" << pin.minute << " " << pin.note;
    }
    swmm_output_close(o);
}

// Legacy createRdiiFile() saves one record per RdiiStep tick with RDII at or
// above 0.0001 cfs: the tick's date (currentDate) and the flows generated on
// that tick (saveRdiiFlows). Before the fix the engine wrote one record per
// runoff substep, dated at the substep's start, carrying the newest tick's
// flows: 6-hour gaps in dry weather, zero-flow records, and every wet-weather
// record labeled one tick early.
TEST(RdiiCursorParity, SaveRdiiFileMatchesLegacyRecords) {
    fs::create_directories(kOut);
    const fs::path deck = kOut / "model_save_rdii.inp", rdii = kOut / "model.rdii";
    {
        std::ifstream in(kDeck);
        std::ofstream o(deck);
        o << in.rdbuf() << "\n[FILES]\nSAVE RDII \"" << rdii.generic_string() << "\"\n";
    }
    runDeck(deck, kOut / "model_save_rdii.rpt", kOut / "model_save_rdii.out");
    if (HasFatalFailure())
        return;

    // Legacy's records after #344, dumped from its interface file with exact
    // round-trip precision (6.0's file is byte-identical).
    std::vector<std::pair<double, float>> expected;
    {
        std::ifstream csv(kDeck.parent_path() / "legacy_rdii_records.csv");
        ASSERT_TRUE(csv.is_open());
        std::string line;
        while (std::getline(csv, line)) {
            if (line.empty() || line[0] == ';' || line.rfind("date,", 0) == 0)
                continue;
            const std::size_t comma = line.find(',');
            ASSERT_NE(comma, std::string::npos) << line;
            expected.emplace_back(std::strtod(line.c_str(), nullptr),
                                  std::strtof(line.c_str() + comma + 1, nullptr));
        }
    }
    ASSERT_EQ(expected.size(), 208u);

    // The engine's file: legacy openNewRdiiFile()/saveRdiiFlows() layout.
    std::ifstream f(rdii, std::ios::binary);
    ASSERT_TRUE(f.is_open()) << rdii;
    char stamp[10];
    f.read(stamp, sizeof stamp);
    ASSERT_EQ(std::string(stamp, sizeof stamp), "SWMM5-RDII");
    std::int32_t step = 0, n_nodes = 0, node_index = -1;
    f.read(reinterpret_cast<char*>(&step), sizeof step);
    f.read(reinterpret_cast<char*>(&n_nodes), sizeof n_nodes);
    ASSERT_EQ(step, 900);
    ASSERT_EQ(n_nodes, 1);
    f.read(reinterpret_cast<char*>(&node_index), sizeof node_index);
    EXPECT_EQ(node_index, 0) << "Sewer is the deck's first node";

    std::vector<std::pair<double, float>> records;
    for (;;) {
        double date = 0.0;
        float flow = 0.0f;
        f.read(reinterpret_cast<char*>(&date), sizeof date);
        f.read(reinterpret_cast<char*>(&flow), sizeof flow);
        if (!f)
            break;
        records.emplace_back(date, flow);
    }
    ASSERT_EQ(records.size(), expected.size())
        << "one record per 900-s tick with RDII, 1970-10-03 20:15 .. 1970-10-06 00:00";
    for (std::size_t i = 0; i < records.size(); ++i) {
        EXPECT_EQ(records[i].first, expected[i].first) << "record " << i << " date";
        EXPECT_FLOAT_EQ(records[i].second, expected[i].second) << "record " << i << " flow";
    }
}

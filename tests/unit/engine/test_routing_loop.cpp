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
 * @file      test_routing_loop.cpp
 * @brief     A closed loop under kinematic-wave or steady routing is ERROR 131, listed as legacy
 *            lists it, ahead of the tree-layout checks (benchmarks issue #5).
 *
 * @details v6 sorted the links, found the loop, and ran anyway: the loop message it set carried no
 *          error code and never stopped the run. Legacy stops when routing opens and prints each
 *          cycle's links. Reports are written beside the decks in data/routing_loop/ with the `_`
 *          prefix that .gitignore excludes.
 */

#include <gtest/gtest.h>

#include <fstream>
#include <string>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/legacy/engine/openswmm_solver.h>

namespace {

std::string slurp(const std::string& path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string deck(const char* name) {
    return std::string("routing_loop/") + name + ".inp";
}

/** Legacy runs the deck (open, start, end) and returns its report. */
std::string legacyReport(const char* name) {
    const std::string rpt = std::string("routing_loop/_") + name + "_loop_legacy.rpt";
    const std::string out = std::string("routing_loop/_") + name + "_loop_legacy.out";
    EXPECT_NE(swmm_run(deck(name).c_str(), rpt.c_str(), out.c_str()), 0) << name;
    return slurp(rpt);
}

/** v6 opens the deck, whose start must fail, and returns its report. */
std::string v6Report(const char* name) {
    const std::string rpt = std::string("routing_loop/_") + name + "_loop_v6.rpt";
    const std::string out = std::string("routing_loop/_") + name + "_loop_v6.out";
    SWMM_Engine e = swmm_engine_create();
    EXPECT_EQ(swmm_engine_open(e, deck(name).c_str(), rpt.c_str(), out.c_str(), nullptr), SWMM_OK)
        << name;
    EXPECT_NE(swmm_engine_initialize(e), SWMM_OK) << name;
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return slurp(rpt);
}

/** The ERROR 131 line and the loop listing under it, up to the next blank line. */
std::string loopBlock(const std::string& rpt) {
    const auto begin = rpt.find("ERROR 131");
    if (begin == std::string::npos)
        return {};
    auto end = rpt.find('\n', begin);
    while (end != std::string::npos) {
        const auto next = rpt.find('\n', end + 1);
        const std::string line =
            rpt.substr(end + 1, next == std::string::npos ? next : next - end - 1);
        if (line.find_first_not_of(" \r") == std::string::npos)
            break;
        end = next;
    }
    return rpt.substr(begin, end == std::string::npos ? end : end - begin);
}

} // namespace

TEST(RoutingLoop, KinematicWaveLoopIsListedAsLegacyListsIt) {
    const std::string legacy = loopBlock(legacyReport("kw_loop"));
    const std::string v6 = loopBlock(v6Report("kw_loop"));
    EXPECT_EQ(legacy, "ERROR 131: the following links form cyclic loops in the drainage system:\n"
                      "  C2  -->  C3  -->  C1");
    EXPECT_EQ(v6, legacy);
}

TEST(RoutingLoop, LoopIsReportedInsteadOfTheTreeLayoutChecks) {
    for (const std::string& rpt :
         {legacyReport("kw_loop_two_outlets"), v6Report("kw_loop_two_outlets")}) {
        EXPECT_NE(rpt.find("ERROR 131: the following links form cyclic loops"), std::string::npos)
            << rpt;
        EXPECT_EQ(rpt.find("ERROR 133"), std::string::npos) << rpt;
    }
}

TEST(RoutingLoop, SteadyFlowLoopListingWrapsAfterFiveLinks) {
    const std::string legacy = loopBlock(legacyReport("steady_six_link_loop"));
    EXPECT_NE(legacy.find("C6  -->\n  C1"), std::string::npos) << legacy;
    EXPECT_EQ(loopBlock(v6Report("steady_six_link_loop")), legacy);
}

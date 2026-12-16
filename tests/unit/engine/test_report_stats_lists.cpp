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
 * @file      test_report_stats_lists.cpp
 * @brief     Issue #41 (EPA SWMM #32): the routing accuracy lists and tables report every element.
 *
 * @details SWMM 5 lists the five worst elements in Highest Continuity Errors, Time-Step Critical
 *          Elements, Highest Flow Instability Indexes and Most Frequent Nonconverging Nodes, too few
 *          to debug a large unstable model. [REPORT] STATS_COUNT n | ALL now caps the lists, ALL by
 *          default; the thresholds and the ranking stay SWMM 5's. Each continuity line also gives
 *          the error as a volume, the Node Inflow Summary gains the flow balance error volume and
 *          the time-step-critical share of every node, and the Link Flow Summary the time-step-
 *          critical share and the flow instability index of every link. On fixed_step.inp and
 *          chain.inp both engines print the same lists and tables (openswmm-legacy runs in the
 *          same process, as in the report parity tests); chain.inp's variable step matches since
 *          6.0 stopped scaling a FLOW inflow by its Mfactor (test_dw_variable_step_parity.cpp).
 *          The working directory is tests/unit/engine/data.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/legacy/engine/openswmm_solver.h>

#include <algorithm>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::string readFile(const std::string& path) {
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

/// A copy of `deck` with `[REPORT] STATS_COUNT value`; returns its path.
std::string withStatsCount(const std::string& deck, const std::string& value) {
    std::string text = readFile("stats_lists/" + deck + ".inp");
    const std::string head = "[REPORT]\n";
    const auto at = text.find(head);
    text.insert(at + head.size(), "STATS_COUNT          " + value + "\n");
    const std::string path = "stats_lists/_stats_count_" + value + "_" + deck + ".inp";
    std::ofstream(path) << text;
    return path;
}

std::string runLegacy(const std::string& inp, const std::string& tag) {
    const std::string rpt = "stats_lists/_" + tag + "_sl41_legacy.rpt",
                      out = "stats_lists/_" + tag + "_sl41_legacy.out";
    EXPECT_EQ(swmm_run(inp.c_str(), rpt.c_str(), out.c_str()), 0) << inp;
    return readFile(rpt);
}

std::string runCurrent(const std::string& inp, const std::string& tag) {
    const std::string rpt = "stats_lists/_" + tag + "_sl41_v6.rpt",
                      out = "stats_lists/_" + tag + "_sl41_v6.out";
    SWMM_Engine e = swmm_engine_create();
    EXPECT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), SWMM_OK)
        << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK) << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_start(e, 1), SWMM_OK) << swmm_get_last_error_msg(e);
    double elapsed = 0.0;
    while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
    }
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return readFile(rpt);
}

/// The "Node ..." / "Link ..." entries of the list titled `title`, whitespace-normalized.
std::vector<std::string> listEntries(const std::string& rpt, const std::string& title) {
    std::vector<std::string> out;
    const auto at = rpt.find(title);
    if (at == std::string::npos)
        return out;
    std::istringstream lines(rpt.substr(at));
    std::string line;
    std::getline(lines, line); // the title
    std::getline(lines, line); // its asterisks
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string w, norm;
        while (words >> w)
            norm += (norm.empty() ? "" : " ") + w;
        if (norm.rfind("Node ", 0) == 0 || norm.rfind("Link ", 0) == 0)
            out.push_back(norm);
        else if (!norm.empty() || !out.empty())
            break;
    }
    return out;
}

/// Tokens of each data row of the table titled `title`, keyed by the row's first token.
std::map<std::string, std::vector<std::string>> tableRows(const std::string& rpt,
                                                          const std::string& title) {
    std::map<std::string, std::vector<std::string>> rows;
    const auto at = rpt.find(title);
    if (at == std::string::npos)
        return rows;
    std::istringstream lines(rpt.substr(at));
    std::string line;
    int dashes = 0;
    while (std::getline(lines, line)) {
        if (line.find("-------") != std::string::npos) {
            if (++dashes == 2)
                break;
        }
    }
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::vector<std::string> tok;
        for (std::string w; words >> w;)
            tok.push_back(w);
        if (tok.empty())
            break;
        rows[tok[0]] = tok;
    }
    return rows;
}

const char* kTitles[] = {"Highest Continuity Errors", "Time-Step Critical Elements",
                         "Highest Flow Instability Indexes", "Most Frequent Nonconverging Nodes"};

} // namespace

TEST(ReportStatsLists, AllIsTheDefaultAndBothEnginesListTheSame) {
    const std::string chain_l = runLegacy("stats_lists/chain.inp", "chain");
    const std::string chain_c = runCurrent("stats_lists/chain.inp", "chain");
    const std::string fixed_l = runLegacy("stats_lists/fixed_step.inp", "fixed");
    const std::string fixed_c = runCurrent("stats_lists/fixed_step.inp", "fixed");
    for (const char* t : kTitles) {
        EXPECT_EQ(listEntries(fixed_l, t), listEntries(fixed_c, t)) << t;
        EXPECT_EQ(listEntries(chain_l, t), listEntries(chain_c, t)) << t;
    }
    // More than SWMM 5's five wherever the deck has them.
    EXPECT_EQ(listEntries(chain_l, "Time-Step Critical Elements").size(), 7u) << chain_l;
    EXPECT_EQ(listEntries(chain_l, "Highest Flow Instability Indexes").size(), 10u);
    EXPECT_EQ(listEntries(fixed_c, "Highest Flow Instability Indexes").size(), 11u) << fixed_c;
    EXPECT_EQ(listEntries(fixed_c, "Most Frequent Nonconverging Nodes").size(), 8u);
    // Continuity errors: every node above 1 %, each with its error volume.
    const auto cont = listEntries(fixed_c, "Highest Continuity Errors");
    ASSERT_EQ(cont.size(), 5u) << fixed_c;
    EXPECT_EQ(cont[0], "Node J4 (-592.00%, -0.96 10^6 gal)");
    for (const auto& e : cont)
        EXPECT_NE(e.find(" 10^6 gal)"), std::string::npos) << e;
    // The two widened tables agree too.
    for (const char* t : {"Node Inflow Summary", "Link Flow Summary"}) {
        EXPECT_EQ(tableRows(fixed_l, t), tableRows(fixed_c, t)) << t;
        EXPECT_EQ(tableRows(chain_l, t), tableRows(chain_c, t)) << t;
    }
}

TEST(ReportStatsLists, StatsCountCapsEveryListInBothEngines) {
    for (const std::string deck : {"chain", "fixed_step"}) {
        const std::string inp = withStatsCount(deck, "2");
        const std::string all_c = runCurrent("stats_lists/" + deck + ".inp", deck + "_all");
        const std::string all_l = runLegacy("stats_lists/" + deck + ".inp", deck + "_all");
        const std::string l = runLegacy(inp, deck + "_two"), c = runCurrent(inp, deck + "_two");
        for (const char* t : kTitles) {
            for (const auto& [all, two_rpt] : {std::pair{all_c, c}, std::pair{all_l, l}}) {
                const auto full = listEntries(all, t), two = listEntries(two_rpt, t);
                EXPECT_EQ(two.size(), std::min<std::size_t>(full.size(), 2)) << deck << " " << t;
                for (std::size_t i = 0; i < two.size(); ++i)
                    EXPECT_EQ(two[i], full[i]) << deck << " " << t;
            }
            if (deck == "fixed_step")
                EXPECT_EQ(listEntries(c, t), listEntries(l, t)) << t;
        }
    }
    // STATS_COUNT ALL is the default.
    const std::string inp = withStatsCount("chain", "ALL");
    for (const char* t : kTitles)
        EXPECT_EQ(listEntries(runCurrent(inp, "chain_all_kw"), t),
                  listEntries(runCurrent("stats_lists/chain.inp", "chain_default"), t))
            << t;
}

TEST(ReportStatsLists, TablesCarryTheListedValuesForEveryElement) {
    const std::string rpt = runCurrent("stats_lists/chain.inp", "chain_tables");
    const auto links = tableRows(rpt, "Link Flow Summary");
    ASSERT_EQ(links.size(), 12u);
    for (const auto& [name, tok] : links)
        EXPECT_EQ(tok.size(), 10u) << name; // name, type, 6 classic cells, 2 new
    // "Link C12 (45.31%)": the table's Time-Step Critical column reads 45.31.
    for (const auto& e : listEntries(rpt, "Time-Step Critical Elements")) {
        const auto open = e.find(" ("), pct = e.find("%)");
        const std::string name = e.substr(5, open - 5), value = e.substr(open + 2, pct - open - 2);
        ASSERT_TRUE(links.count(name)) << name;
        EXPECT_EQ(links.at(name)[8], value) << e;
    }
    // ALL: every link the table shows above 1 % is listed, largest first.
    const auto tsc = listEntries(rpt, "Time-Step Critical Elements");
    double prev = 1.0e300;
    for (const auto& e : tsc) {
        const double v = std::stod(e.substr(e.find(" (") + 2));
        EXPECT_LE(v, prev) << e;
        prev = v;
    }
    for (const auto& [name, tok] : links)
        if (std::stod(tok[8]) > 1.01)
            EXPECT_NE(std::find_if(tsc.begin(), tsc.end(),
                                   [&](const std::string& e) {
                                       return e.rfind("Link " + name + " (", 0) == 0;
                                   }),
                      tsc.end())
                << name;
    // "Link C3 (4)": the table's Flow Instability Index column reads 4.
    for (const auto& e : listEntries(rpt, "Highest Flow Instability Indexes")) {
        const auto open = e.find(" (");
        const std::string name = e.substr(5, open - 5),
                          value = e.substr(open + 2, e.size() - open - 3);
        ASSERT_TRUE(links.count(name)) << name;
        EXPECT_EQ(links.at(name)[9], value) << e;
    }
    const auto nodes = tableRows(rpt, "Node Inflow Summary");
    ASSERT_EQ(nodes.size(), 13u);
    for (const auto& [name, tok] : nodes)
        EXPECT_GE(tok.size(), 11u) << name; // name, type, 7 classic cells, 2 new
}

TEST(ReportStatsLists, StatsCountIsAReportOptionInBothEngines) {
    // Read and set through the option API, written back by the model writer.
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, "stats_lists/chain.inp", "stats_lists/_api.rpt",
                               "stats_lists/_api.out", nullptr),
              SWMM_OK);
    char buf[32] = {};
    EXPECT_EQ(swmm_options_get(e, "RPT_STATS_COUNT", buf, sizeof buf), SWMM_OK);
    EXPECT_STREQ(buf, "ALL");
    EXPECT_EQ(swmm_options_set(e, "RPT_STATS_COUNT", "0"), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_options_set(e, "RPT_STATS_COUNT", "3"), SWMM_OK);
    ASSERT_EQ(swmm_model_write(e, "stats_lists/_api_written.inp"), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    EXPECT_NE(readFile("stats_lists/_api_written.inp").find("STATS_COUNT          3"),
              std::string::npos);
    // A count below 1 is ERROR 211 in both engines.
    const std::string bad = withStatsCount("chain", "0");
    SWMM_Engine b = swmm_engine_create();
    EXPECT_NE(
        swmm_engine_open(b, bad.c_str(), "stats_lists/_bad.rpt", "stats_lists/_bad.out", nullptr),
        SWMM_OK);
    const std::string msg = swmm_get_last_error_msg(b) ? swmm_get_last_error_msg(b) : "";
    EXPECT_NE(msg.find("211"), std::string::npos) << msg;
    swmm_engine_close(b);
    swmm_engine_destroy(b);
    EXPECT_NE(swmm_run(bad.c_str(), "stats_lists/_bad_legacy.rpt", "stats_lists/_bad_legacy.out"),
              0);
    EXPECT_NE(readFile("stats_lists/_bad_legacy.rpt").find("ERROR 211"), std::string::npos);
}

/*
 *   test_solver_report_stats_lists.cpp
 *
 *   The routing accuracy lists report every element (issue #41, USEPA #32).
 *
 *   SWMM 5 lists the five worst elements in Highest Continuity Errors,
 *   Time-Step Critical Elements, Highest Flow Instability Indexes and Most
 *   Frequent Nonconverging Nodes. [REPORT] STATS_COUNT n | ALL now caps them,
 *   ALL by default, with SWMM 5's thresholds and ranking; each continuity line
 *   also gives the error volume. OpenSWMM 6.0 runs the same decks, and checks
 *   that both engines print the same lists and tables, in
 *   test_report_stats_lists.cpp.
 *
 *   Working directory is tests/unit/legacy/engine/data.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "openswmm_solver.h"

#define ED "../../../engine/data/"

namespace {

std::string readFile(const std::string& path) {
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::string run(const std::string& inp, const std::string& tag, int expect_rc = 0) {
    const std::string rpt = std::string(ED) + "_stats_lists_" + tag + ".rpt",
                      out = std::string(ED) + "_stats_lists_" + tag + ".out";
    const int rc = swmm_run(inp.c_str(), rpt.c_str(), out.c_str());
    if (expect_rc == 0)
        EXPECT_EQ(rc, 0) << inp;
    else
        EXPECT_NE(rc, 0) << inp;
    return readFile(rpt);
}

std::string withStatsCount(const std::string& deck, const std::string& value) {
    std::string text = readFile(std::string(ED) + "stats_lists/" + deck + ".inp");
    const std::string head = "[REPORT]\n";
    text.insert(text.find(head) + head.size(), "STATS_COUNT          " + value + "\n");
    const std::string path = std::string(ED) + "_stats_lists_count_" + value + "_" + deck + ".inp";
    std::ofstream(path) << text;
    return path;
}

std::vector<std::string> listEntries(const std::string& rpt, const std::string& title) {
    std::vector<std::string> out;
    const auto at = rpt.find(title);
    if (at == std::string::npos)
        return out;
    std::istringstream lines(rpt.substr(at));
    std::string line;
    std::getline(lines, line);
    std::getline(lines, line);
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

} // namespace

TEST(SolverReportStatsLists, AllIsTheDefault) {
    const std::string chain = run(ED "stats_lists/chain.inp", "chain");
    EXPECT_EQ(listEntries(chain, "Time-Step Critical Elements").size(), 7u) << chain;
    EXPECT_EQ(listEntries(chain, "Highest Flow Instability Indexes").size(), 10u);
    const std::string fixed = run(ED "stats_lists/fixed_step.inp", "fixed");
    EXPECT_EQ(listEntries(fixed, "Highest Flow Instability Indexes").size(), 11u) << fixed;
    EXPECT_EQ(listEntries(fixed, "Most Frequent Nonconverging Nodes").size(), 8u);
    const auto cont = listEntries(fixed, "Highest Continuity Errors");
    ASSERT_EQ(cont.size(), 5u);
    EXPECT_EQ(cont[0], "Node J4 (-592.00%, -0.96 10^6 gal)");
}

TEST(SolverReportStatsLists, StatsCountCapsEveryList) {
    const std::string full = run(ED "stats_lists/fixed_step.inp", "fixed_full");
    const std::string two = run(withStatsCount("fixed_step", "2"), "fixed_two");
    for (const char* t : {"Highest Continuity Errors", "Highest Flow Instability Indexes",
                          "Most Frequent Nonconverging Nodes"}) {
        const auto a = listEntries(full, t), b = listEntries(two, t);
        ASSERT_EQ(b.size(), std::min<std::size_t>(a.size(), 2)) << t;
        for (std::size_t i = 0; i < b.size(); ++i)
            EXPECT_EQ(b[i], a[i]) << t;
    }
}

TEST(SolverReportStatsLists, CountBelowOneIsError211) {
    const std::string rpt = run(withStatsCount("chain", "0"), "bad", 1);
    EXPECT_NE(rpt.find("ERROR 211"), std::string::npos) << rpt;
}

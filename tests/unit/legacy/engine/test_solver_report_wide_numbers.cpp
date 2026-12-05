/*
 *   test_solver_report_wide_numbers.cpp
 *
 *   Report columns never run together (issue #35, USEPA #109).
 *
 *   The summary tables print flows with "%9.2f" and volumes/loads with
 *   "%12.3f" / "%14.3f"; a value wider than its column fused with the one
 *   before it ("321741.00321741.00" in a Node Inflow Summary), unreadable
 *   for people and parsers alike. writeFixed() keeps the fixed form while it
 *   fits and switches to the exponent form in the same width otherwise, so a
 *   report that fit before is byte-identical and a wide one stays in columns.
 *   OpenSWMM 6.0 runs the same deck in test_report_wide_numbers.cpp.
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

std::string runAndReadReport() {
    const std::string inp = ED "report_wide_numbers/wide.inp";
    const std::string rpt = std::string(ED) + "_report_wide_numbers.rpt",
                      out = std::string(ED) + "_report_wide_numbers.out";
    EXPECT_EQ(swmm_run(inp.c_str(), rpt.c_str(), out.c_str()), 0);
    std::ifstream in(rpt);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

/// The first row of table `title` that starts with `name`, split on whitespace.
std::vector<std::string> rowTokens(const std::string& rpt, const std::string& title,
                                   const std::string& name) {
    const auto t = rpt.find(title);
    if (t == std::string::npos)
        return {};
    const auto r = rpt.find("\n  " + name + " ", t);
    if (r == std::string::npos)
        return {};
    const auto e = rpt.find('\n', r + 1);
    std::stringstream ss(rpt.substr(r, e - r));
    std::vector<std::string> tok;
    for (std::string w; ss >> w;)
        tok.push_back(w);
    return tok;
}

bool oneNumberEach(const std::vector<std::string>& tok) {
    for (const auto& w : tok)
        if (std::count(w.begin(), w.end(), '.') > 1)
            return false;
    return true;
}

} // namespace

TEST(SolverReportWideNumbers, WideFlowsAndVolumesStayInTheirColumns) {
    const std::string rpt = runAndReadReport();
    ASSERT_FALSE(rpt.empty());
    // Node Inflow Summary: J1 JUNCTION maxLat maxTotal days hh:mm latVol totVol error
    const auto node = rowTokens(rpt, "Node Inflow Summary", "J1");
    ASSERT_GE(node.size(), 8u) << rpt;
    EXPECT_TRUE(oneNumberEach(node)) << "fused columns: " << rpt;
    EXPECT_EQ(node[2], "2.5e+06"); // 2,500,000.00 does not fit nine characters
    EXPECT_EQ(node[3], "2.5e+06");
    // Link Flow Summary: C1 CONDUIT maxFlow days hh:mm ...
    const auto link = rowTokens(rpt, "Link Flow Summary", "C1");
    ASSERT_GE(link.size(), 5u) << rpt;
    EXPECT_TRUE(oneNumberEach(link));
    // The 100-ft conduit passes its kinematic-wave capacity, 1.58e+06 cfs, still too wide.
    EXPECT_NE(link[2].find("e+06"), std::string::npos) << link[2];
    // Outfall Loading Summary: O1 freq avgFlow maxFlow totalVol TSS
    const auto outfall = rowTokens(rpt, "Outfall Loading Summary", "O1");
    ASSERT_GE(outfall.size(), 6u) << rpt;
    EXPECT_TRUE(oneNumberEach(outfall));
    EXPECT_NE(outfall[3].find("e+06"), std::string::npos) << outfall[3];
}

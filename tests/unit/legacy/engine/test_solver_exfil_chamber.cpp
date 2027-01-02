/*
 *   test_solver_exfil_chamber.cpp
 *
 *   Storage seepage keeps its widest bank area above the depth where the
 *   storage curve stops widening (issue #23, USEPA #167).
 *
 *   exfil_getLoss took the bank area as MIN(area, bankMaxArea) - btmArea. For
 *   a curve that narrows again above bankMaxDepth, such as an underground
 *   chamber, the bank area and the seepage shrank as the unit filled, although
 *   the walls below the widest point stay wet. The deck's chamber widens from
 *   100 ft2 at the bottom to 500 ft2 at 2 ft and narrows to 100 ft2 at 4 ft;
 *   its seepage is a constant 1e-4 ft/s, so above 2 ft it loses
 *   1e-4 * 500 = 0.05 cfs, less than the 0.06 cfs it receives. Over two days
 *   it fills to its overflow and loses 0.191 acre-ft; with the shrinking bank
 *   area it lost 0.080 acre-ft. OpenSWMM 6.0 applies the same rule
 *   (StorageExfilGeometry.ChamberBankAreaStaysAtItsWidestAboveThePeak).
 *
 *   Working directory is tests/unit/legacy/engine/data.
 */

#include <gtest/gtest.h>

#include <fstream>
#include <regex>
#include <sstream>
#include <string>

#include "openswmm_solver.h"

#define ED "../../../engine/data/"

TEST(SolverExfilChamber, BankAreaStaysAtItsWidestAboveThePeak) {
    ASSERT_EQ(swmm_run(ED "exfil_chamber.inp", ED "_exfil_chamber_legacy.rpt",
                       ED "_exfil_chamber_legacy.out"),
              0);

    std::ifstream rpt(ED "_exfil_chamber_legacy.rpt");
    std::stringstream ss;
    ss << rpt.rdbuf();
    const std::string text = ss.str();
    std::smatch m;
    ASSERT_TRUE(std::regex_search(text, m, std::regex(R"(Exfiltration Loss \.+\s+(\S+))"))) << text;
    EXPECT_EQ(m[1].str(), "0.191") << "acre-ft; 0.080 with the bank area shrinking\n" << text;
}

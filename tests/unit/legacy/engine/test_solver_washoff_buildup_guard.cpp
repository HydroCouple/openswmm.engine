/*
 *   test_solver_washoff_buildup_guard.cpp
 *
 *   A land use with a buildup function washes off what is on the ground
 *   (issue #330, USEPA #249).
 *
 *   landuse_getWashoffQual returns 0 when a land use has a buildup function
 *   and no current buildup. b91f3107 wrote that test `buildup >= 0.0`;
 *   buildup is never negative, so every land use with a buildup function
 *   washed off nothing, whatever its washoff function. The test now reads
 *   `buildup <= 0.0`, which agrees with EPA SWMM 5.2.4's `buildup == 0.0`.
 *   The deck gives one land use three pollutants with SAT buildup, washing
 *   off by EXP, RATING and EMC, and the expected masses are EPA SWMM 5.2.4's
 *   Runoff Quality Continuity for it.
 *
 *   Working directory is tests/unit/legacy/engine/data.
 */

#include <gtest/gtest.h>

#include <array>
#include <fstream>
#include <sstream>
#include <string>

#include "openswmm_solver.h"

#define ED "../../../engine/data/"

namespace {

// The three pollutant columns of a Runoff Quality Continuity row; -1 when
// the row is missing.
std::array<double, 3> qualityRow(const std::string& rpt, const std::string& label) {
    std::array<double, 3> v{-1.0, -1.0, -1.0};
    const auto block = rpt.find("Runoff Quality Continuity");
    if (block == std::string::npos)
        return v;
    const auto at = rpt.find(label, block);
    if (at == std::string::npos)
        return v;
    auto pos = at + label.size();
    while (pos < rpt.size() && (rpt[pos] == ' ' || rpt[pos] == '.'))
        ++pos;
    std::istringstream row(rpt.substr(pos, rpt.find('\n', pos) - pos));
    row >> v[0] >> v[1] >> v[2];
    return v;
}

} // namespace

TEST(SolverWashoffBuildupGuard, EveryWashoffFunctionWashesOffAsIn524) {
    const std::string rpt = std::string(ED) + "_washoff_buildup_guard.rpt",
                      out = std::string(ED) + "_washoff_buildup_guard.out";
    ASSERT_EQ(
        swmm_run(ED "washoff_buildup_guard/washoff_buildup_guard.inp", rpt.c_str(), out.c_str()),
        0);
    std::ifstream in(rpt);
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();

    // EPA SWMM 5.2.4 on this deck, lbs. Under `buildup >= 0.0` Surface Runoff
    // reads 0.000 in every column and the whole store stays on the ground.
    // The subcatchment's runoff here differs from 5.2.4's by up to 0.4 % in a
    // report period, which moves these masses by up to 0.013 %, so they are
    // compared to 0.1 % and one printed unit.
    const std::array<double, 3> runoff{62.745, 1.226, 26.109};
    const std::array<double, 3> remaining{307.041, 35.252, 14.021};
    const char* name[3] = {"TSS (EXP)", "RC (RATING)", "EMC (EMC)"};
    const auto r = qualityRow(text, "Surface Runoff");
    const auto b = qualityRow(text, "Remaining Buildup");
    for (int p = 0; p < 3; ++p) {
        EXPECT_NEAR(r[p], runoff[p], 1e-3 * runoff[p] + 1e-3) << name[p] << " Surface Runoff";
        EXPECT_NEAR(b[p], remaining[p], 1e-3 * remaining[p] + 1e-3)
            << name[p] << " Remaining Buildup";
    }
}

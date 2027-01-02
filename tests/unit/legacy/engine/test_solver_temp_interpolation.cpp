/*
 *   test_solver_temp_interpolation.cpp
 *
 *   Sub-daily temperatures from a climate file's daily extremes (issue #14,
 *   USEPA #187).
 *
 *   The SWMM 5 sinusoids in setTemp() ended each night at the current day's
 *   minimum and restarted at midnight from the next day's, so Lawrence MA's
 *   3 Feb 2023 (max 33 F, min -10 F after a day with min 22 F) dropped 19.6 F
 *   in one 15-minute step. getContinuousTemp() now runs the night to the next
 *   day's minimum at its sunrise; the file read-ahead that needs crosses the
 *   month boundary in lawrence.dat (31 Jan -> 1 Feb). OpenSWMM 6.0 runs the
 *   same deck in test_temp_interpolation.cpp and pins the same values. The
 *   INTERPOLATION row that briefly selected between the two schemes is gone
 *   and reads as an unknown keyword.
 *
 *   Working directory is tests/unit/legacy/engine/data. The deck is shared
 *   with the 6.0 test; legacy resolves a climate file against the working
 *   directory, so the deck is rewritten here with the file's absolute path.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "openswmm_output.h"
#include "openswmm_solver.h"

#define ED "../../../engine/data/"

namespace {

/// The shared deck with the climate file's absolute path, plus `extra_row`
/// after the FILE line; returns the path of the rewritten deck.
std::string writeDeck(const char* name, const std::string& extra_row) {
    const std::string dir = ED "temp_interpolation/";
    std::ifstream in(dir + "lawrence.inp");
    std::stringstream ss;
    ss << in.rdbuf();
    std::string text = ss.str();
    const std::string from = "\"lawrence.dat\"\n";
    const auto at = text.find(from);
    if (at == std::string::npos) {
        ADD_FAILURE() << "deck has no climate file line";
        return {};
    }
    text.replace(at, from.size(),
                 "\"" + std::filesystem::absolute(dir + "lawrence.dat").generic_string() + "\"\n" +
                     extra_row);
    const std::string inp = std::string(ED) + "_temp_interp_" + name + ".inp";
    std::ofstream(inp) << text;
    return inp;
}

std::vector<float> runTemperature() {
    const std::string inp = writeDeck("lawrence", "");
    const std::string rpt = inp + ".rpt", out = inp + ".out";

    std::vector<float> t;
    if (swmm_run(inp.c_str(), rpt.c_str(), out.c_str()) != 0) {
        ADD_FAILURE() << "swmm_run failed for " << inp;
        return t;
    }
    SMO_Handle o = nullptr;
    if (SMO_init(&o) != 0 || SMO_open(o, out.c_str()) != 0) {
        ADD_FAILURE() << "cannot open " << out;
        return t;
    }
    int periods = 0;
    SMO_getTimes(o, SMO_numPeriods, &periods);
    float* series = nullptr;
    int len = 0;
    if (SMO_getSystemSeries(o, SMO_air_temp, 0, periods, &series, &len) == 0 && series) {
        t.assign(series, series + len);
        SMO_free(reinterpret_cast<void**>(&series));
    }
    SMO_close(&o);
    return t;
}

std::size_t period(int feb_day, int hh, int mm) {
    return static_cast<std::size_t>(((feb_day * 24 + hh) * 60 + mm) / 15 - 1);
}

double largestStep(const std::vector<float>& t) {
    double worst = 0.0;
    for (std::size_t i = 1; i < t.size(); ++i)
        worst = std::max(worst, std::fabs(static_cast<double>(t[i]) - t[i - 1]));
    return worst;
}

} // namespace

TEST(SolverClimateFileTemperature, NightRunsToTheNextDaysMinimum) {
    const auto t = runTemperature();
    ASSERT_EQ(t.size(), 7u * 96u);
    EXPECT_LT(largestStep(t), 2.5) << "largest 15-min step";
    const auto [lo, hi] = std::minmax_element(t.begin(), t.end());
    EXPECT_GE(*lo, -12.0f);
    EXPECT_LE(*hi, 51.0f);
    EXPECT_LT(t[period(3, 0, 0)], 20.0f);
    EXPECT_GT(t[period(3, 0, 0)], -10.0f);
    EXPECT_LT(t[period(1, 5, 0)], 20.0f); // 31 Jan's night ends at 1 Feb's 16 F
}

TEST(SolverClimateFileTemperature, PinnedValuesAreOpenSwmm60sToo) {
    // The same numbers are pinned in test_temp_interpolation.cpp (6.0).
    const auto t = runTemperature();
    ASSERT_EQ(t.size(), 7u * 96u);
    EXPECT_NEAR(t[period(1, 5, 0)], 16.232, 2e-3);
    EXPECT_NEAR(t[period(3, 0, 0)], 3.622, 2e-3);
    EXPECT_NEAR(t[period(3, 0, 15)], 2.644, 2e-3);
    EXPECT_NEAR(t[period(5, 0, 0)], 16.000, 2e-3);
    EXPECT_NEAR(t[period(5, 12, 0)], 49.155, 2e-3);
}

TEST(SolverClimateFileTemperature, InterpolationRowIsAnUnknownKeyword) {
    // The INTERPOLATION LEGACY | CONTINUOUS row of swmm6_rel 29a5ccee is gone;
    // like any other unknown [TEMPERATURE] word it is ERROR 205.
    const std::string inp = writeDeck("interpolation_row", "INTERPOLATION CONTINUOUS\n");
    const std::string rpt = inp + ".rpt", out = inp + ".out";
    EXPECT_NE(swmm_run(inp.c_str(), rpt.c_str(), out.c_str()), 0);
    std::ifstream in(rpt);
    std::stringstream ss;
    ss << in.rdbuf();
    EXPECT_NE(ss.str().find("ERROR 205"), std::string::npos) << ss.str();
}

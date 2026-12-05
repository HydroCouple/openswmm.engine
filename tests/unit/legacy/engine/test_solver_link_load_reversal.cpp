/*
 *   test_solver_link_load_reversal.cpp
 *
 *   The Link Pollutant Load Summary is the net load carried in the link's
 *   direction (issue #20, USEPA #173).
 *
 *   qualrout.c summed |Q| C dt into Link.totalLoad, so mass that sloshed back
 *   and forth through a reversing link was counted each way. The deck's conduit
 *   C1 carries an hour of 2 cfs backwards, then fills its dead-end junction
 *   forwards and drains it backwards again; its reported load must be the
 *   signed sum of flow times concentration over the run, negative here, not
 *   the absolute sum. OpenSWMM 6.0 runs the same deck in
 *   test_link_load_reversal.cpp.
 *
 *   Working directory is tests/unit/legacy/engine/data.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <fstream>
#include <sstream>
#include <string>

#include "openswmm_output.h"
#include "openswmm_solver.h"

#define ED "../../../engine/data/"

namespace {

constexpr double kLbPerCfsMgLs = 28.3168 * 1e-6 * 2.20462;

double reportedLoad(const char* rpt) {
    std::ifstream f(rpt);
    std::string line;
    bool in_table = false;
    while (std::getline(f, line)) {
        if (line.find("Link Pollutant Load Summary") != std::string::npos)
            in_table = true;
        if (!in_table)
            continue;
        std::istringstream ss(line);
        std::string id;
        double value = 0.0;
        if (ss >> id >> value && id == "C1")
            return value;
    }
    ADD_FAILURE() << "no C1 row in the Link Pollutant Load Summary";
    return 0.0;
}

} // namespace

TEST(SolverLinkLoadReversal, ReportedLoadIsTheSignedSumOverTheRun) {
    ASSERT_EQ(swmm_run(ED "link_load_reversal/reversal.inp", ED "_link_load_reversal_legacy.rpt",
                       ED "_link_load_reversal_legacy.out"),
              0);
    SMO_Handle o = nullptr;
    ASSERT_EQ(SMO_init(&o), 0);
    ASSERT_EQ(SMO_open(o, ED "_link_load_reversal_legacy.out"), 0);
    int periods = 0;
    ASSERT_EQ(SMO_getTimes(o, SMO_numPeriods, &periods), 0);
    int step = 0;
    ASSERT_EQ(SMO_getTimes(o, SMO_reportStep, &step), 0);
    ASSERT_EQ(step, 5);
    float *q = nullptr, *c = nullptr;
    int nq = 0, nc = 0;
    ASSERT_EQ(SMO_getLinkSeries(o, 0, SMO_flow_rate_link, 0, periods, &q, &nq), 0);
    ASSERT_EQ(SMO_getLinkSeries(o, 0, SMO_pollutant_conc_link, 0, periods, &c, &nc), 0);
    ASSERT_EQ(nq, nc);
    double signed_sum = 0.0, absolute_sum = 0.0;
    int reversed = 0;
    for (int i = 0; i < nq; ++i) {
        signed_sum += q[i] * c[i] * step * kLbPerCfsMgLs;
        absolute_sum += std::fabs(q[i]) * c[i] * step * kLbPerCfsMgLs;
        if (q[i] < 0.0f)
            ++reversed;
    }
    SMO_free(reinterpret_cast<void**>(&q));
    SMO_free(reinterpret_cast<void**>(&c));
    SMO_close(&o);
    ASSERT_GT(reversed, nq / 4) << "the deck no longer reverses C1";
    ASSERT_LT(signed_sum, -0.5 * absolute_sum) << "the net load should be strongly negative";

    const double reported = reportedLoad(ED "_link_load_reversal_legacy.rpt");
    EXPECT_LT(reported, 0.0) << "SWMM 5 reported the absolute sum, " << absolute_sum << " lb";
    EXPECT_NEAR(reported, signed_sum, 0.05 * std::fabs(signed_sum));
}

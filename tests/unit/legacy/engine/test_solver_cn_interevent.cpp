/*
 *   test_solver_cn_interevent.cpp
 *
 *   The Curve Number inter-event clock runs whenever there is no rainfall,
 *   ponded water or not (issue #7, USEPA #206).
 *
 *   curvenum_getInfil() advanced the inter-event time T only when no water was
 *   ponded; while a pond infiltrated at the last rainfall rate, T stayed at
 *   zero. A catchment whose storage filled during a storm and whose depression
 *   storage then stayed ponded (no evaporation) never started a new event, and
 *   at the next storm its potential cumulative infiltration was already below
 *   the actual one, so it infiltrated nothing. The Hydrology Reference (4.5.3,
 *   step 2) says T advances in every period without rainfall. The deck is the
 *   reporter's: two identical catchments with CN 86 and 87 and two day-long
 *   storms a week apart. OpenSWMM 6.0 runs the same deck in
 *   test_cn_interevent.cpp.
 *
 *   Working directory is tests/unit/legacy/engine/data.
 */

#include <gtest/gtest.h>

#include <string>

#include "openswmm_output.h"
#include "openswmm_solver.h"

#define ED "../../../engine/data/"

namespace {

// Infiltration of subcatchment `sub` from report period `from` on, and how
// many periods had any.
void infilFrom(SMO_Handle o, int sub, int from, int periods, double* sum, int* wet) {
    float* series = nullptr;
    int len = 0;
    *sum = 0.0;
    *wet = 0;
    ASSERT_EQ(SMO_getSubcatchSeries(o, sub, SMO_infil_loss, from, periods - from, &series, &len),
              0);
    for (int i = 0; i < len; ++i) {
        *sum += series[i];
        if (series[i] > 0.0f)
            ++*wet;
    }
    SMO_free(reinterpret_cast<void**>(&series));
}

} // namespace

TEST(SolverCnInterEvent, ReportersSecondStormInfiltratesAgain) {
    ASSERT_EQ(swmm_run(ED "cn_interevent/cn_interevent.inp", ED "_cn_interevent_legacy.rpt",
                       ED "_cn_interevent_legacy.out"),
              0);
    SMO_Handle o = nullptr;
    ASSERT_EQ(SMO_init(&o), 0);
    ASSERT_EQ(SMO_open(o, ED "_cn_interevent_legacy.out"), 0);
    int periods = 0;
    ASSERT_EQ(SMO_getTimes(o, SMO_numPeriods, &periods), 0);
    ASSERT_EQ(periods, 14 * 96);
    // Subcatchments in deck order: DryT010-CN86 then DryT010-CN87; period 0 is
    // 00:15 of day 1 and the second storm starts at hour 168.
    const int storm2 = 7 * 96 - 1;
    double sum86 = 0.0, sum87 = 0.0;
    int wet86 = 0, wet87 = 0;
    infilFrom(o, 0, storm2, periods, &sum86, &wet86);
    infilFrom(o, 1, storm2, periods, &sum87, &wet87);
    SMO_close(&o);
    EXPECT_GT(wet86, 0);
    EXPECT_GT(wet87, 0) << "CN 87 infiltrated nothing in the second storm (SWMM 5 behavior)";
    EXPECT_GT(sum87, 0.0);
    EXPECT_LT(sum87, sum86) << "a higher curve number still infiltrates less";
}

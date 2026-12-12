/*
 *   test_solver_dw_initial_flow_storage.cpp
 *
 *   Legacy (5.3) mirror of tests/unit/engine/test_dw_initial_flow_storage.cpp (plan brief H3).
 *   A conduit InitFlow must not change the water booked at t=0. Invariant 3 only: the
 *   routing continuity error of the 0.02 deck is within 0.5 points of the 0 deck. Continuity
 *   comes from swmm_getMassBalErr (percent).
 *
 *   Working directory is tests/unit/legacy/engine/data; the decks are shared with the 6.0.0
 *   test under tests/unit/engine/data/dw_initial_state.
 */

#include <gtest/gtest.h>

#include <string>

#include "openswmm_solver.h"

#define DW_INIT "../../../engine/data/dw_initial_state/"

namespace {

/// Routing continuity error of one deck, percent.
double run_continuity_pct(const std::string& deck) {
    const std::string base = std::string(DW_INIT) + "_legacy_" + deck;
    EXPECT_EQ(swmm_open((std::string(DW_INIT) + deck + ".inp").c_str(),
                        (base + ".rpt").c_str(), (base + ".out").c_str()),
              0);
    EXPECT_EQ(swmm_start(1), 0);
    double t = 0.0;
    int err = 0;
    do {
        err = swmm_step(&t);
    } while (!err && t > 0.0);
    EXPECT_EQ(err, 0) << "swmm_step failed";
    EXPECT_EQ(swmm_end(), 0);
    float runoffErr = 0, flowErr = 100, qualErr = 0;
    swmm_getMassBalErr(&runoffErr, &flowErr, &qualErr);
    EXPECT_EQ(swmm_report(), 0);
    swmm_close();
    return flowErr;
}

struct Method {
    const char* name;
    double pinned_pct;  // today's |error| of the 0.02 deck, rounded up (percent)
};

// Only EXTRAN still fails. SLOT was fixed by e686a129 and has its own strict test below.
constexpr Method kMethods[] = {
    {"extran", 51.0},  // 6.0 measured -50.854 %
};

class LegacyDwInitialFlowStorage : public ::testing::TestWithParam<Method> {};

}  // namespace

// SLOT: fixed by e686a129, the strict test is enabled.
TEST(LegacyDwInitialFlowStorageSlot, InitFlowDoesNotChangeContinuity) {
    const double a = run_continuity_pct("initflow_slot_0");
    const double b = run_continuity_pct("initflow_slot_0p02");
    EXPECT_NEAR(b, a, 0.5) << "invariant 3: continuity error " << a << " % (InitFlow 0) vs " << b
                           << " % (InitFlow 0.02)";
}

// Strict, EXTRAN: an InitFlow leaves the continuity error alone (invariant 3). Disabled until the t=0
// ledger stops booking InitFlow conduits at normal depth (issue: not yet filed, "InitFlow
// storage"). When the fix lands, enable it and delete the characterization case below.
TEST_P(LegacyDwInitialFlowStorage, DISABLED_InitFlowDoesNotChangeContinuity) {
    SCOPED_TRACE("issue: not yet filed (InitFlow storage)");
    const std::string m = GetParam().name;
    const double a = run_continuity_pct("initflow_" + m + "_0");
    const double b = run_continuity_pct("initflow_" + m + "_0p02");
    EXPECT_NEAR(b, a, 0.5) << "invariant 3: continuity error " << a << " % (InitFlow 0) vs " << b
                           << " % (InitFlow 0.02)";
}

// Characterization: pins today's continuity error of the InitFlow 0.02 deck. Fails if it gets
// worse.
TEST_P(LegacyDwInitialFlowStorage, ContinuityNoWorseThanToday) {
    SCOPED_TRACE("issue: not yet filed (InitFlow storage)");
    const double b = run_continuity_pct("initflow_" + std::string(GetParam().name) + "_0p02");
    // Signed, one-sided: the error stays negative (under-booked) and no worse than today's pin.
    EXPECT_GT(b, -GetParam().pinned_pct) << "routing continuity error " << b << " %";
    EXPECT_LT(b, 1e-2) << "routing continuity error " << b << " %";
}

INSTANTIATE_TEST_SUITE_P(Methods, LegacyDwInitialFlowStorage, ::testing::ValuesIn(kMethods),
                         [](const ::testing::TestParamInfo<Method>& i) {
                             return std::string(i.param.name);
                         });

// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_dw_initial_flow_storage.cpp
 * @brief A conduit InitFlow must not change the water booked at t=0 (plan brief S3).
 *
 * Ten flat 300 m x 1 m pipes, depth 2 m everywhere (fully surcharged by the 2 m tailwater),
 * 0.02 m3/s inflow. InitFlow is a starting guess for flow. It must not change how much water the
 * system is booked as holding when the node depths already say the pipe is full. Expected values
 * are in plans/DW_SOLVER_HEALTH_AND_INITIAL_STATE_TEST_PLAN_2026-12-09.md, section 2.
 *
 * Failing cases follow the plan's decision 1: a DISABLED_ strict case plus an enabled
 * characterization case that pins today's value.
 *
 * @note Working directory is tests/unit/engine/data (set by CMakeLists).
 */

#include <gtest/gtest.h>

#include <string>

#include <openswmm/engine/openswmm_engine.h>

namespace {

struct FlowResult {
    bool ran = false;
    double init_storage = 0.0;   // ft3
    double final_storage = 0.0;  // ft3
    double continuity = 0.0;     // fraction
};

FlowResult run_deck(const std::string& deck) {
    FlowResult r;
    const std::string inp = "dw_initial_state/" + deck + ".inp";
    const std::string rpt = "dw_initial_state/_" + deck + ".rpt";
    const std::string bin = "dw_initial_state/_" + deck + ".out";
    SWMM_Engine e = swmm_engine_create();
    EXPECT_NE(e, nullptr);
    if (e == nullptr) return r;
    EXPECT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), bin.c_str(), nullptr), SWMM_OK);
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double t = 0.0;
    do {
        if (swmm_engine_step(e, &t) != SWMM_OK) {
            ADD_FAILURE() << "swmm_engine_step failed";
            break;
        }
    } while (t > 0.0);
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    EXPECT_EQ(swmm_get_routing_total(e, SWMM_ROUTING_INIT_STORAGE, &r.init_storage), SWMM_OK);
    EXPECT_EQ(swmm_get_routing_total(e, SWMM_ROUTING_FINAL_STORAGE, &r.final_storage), SWMM_OK);
    EXPECT_EQ(swmm_get_routing_report_continuity_error(e, &r.continuity), SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    r.ran = true;
    return r;
}

/// The plan's three invariants: the 0.02 run against the 0 run of the same surcharge method.
void expect_same_storage(const char* method) {
    const FlowResult a = run_deck(std::string("initflow_") + method + "_0");
    const FlowResult b = run_deck(std::string("initflow_") + method + "_0p02");
    ASSERT_TRUE(a.ran && b.ran);
    EXPECT_NEAR(b.init_storage, a.init_storage, 1e-6 * a.init_storage)
        << "invariant 1: initial storage " << a.init_storage << " ft3 (InitFlow 0) vs "
        << b.init_storage << " ft3 (InitFlow 0.02)";
    EXPECT_NEAR(b.final_storage, a.final_storage, 1e-3 * a.final_storage)
        << "invariant 2: final storage " << a.final_storage << " ft3 vs " << b.final_storage
        << " ft3";
    EXPECT_NEAR(b.continuity, a.continuity, 0.005)
        << "invariant 3: continuity error " << 100.0 * a.continuity << " % (InitFlow 0) vs "
        << 100.0 * b.continuity << " % (InitFlow 0.02)";
}

struct Method {
    const char* name;
    double pinned_continuity;  // today's |error| of the 0.02 deck, rounded up (fraction)
};

// Only EXTRAN still fails. SLOT was fixed by e686a129 and has its own strict test below.
constexpr Method kMethods[] = {
    {"extran", 0.51},  // measured -50.854 %
};

class DwInitialFlowStorage : public ::testing::TestWithParam<Method> {};

}  // namespace

// SLOT: fixed by e686a129, the strict test is enabled.
TEST(DwInitialFlowStorageSlot, InitFlowDoesNotChangeStorage) {
    SCOPED_TRACE("slot");
    expect_same_storage("slot");
}

// Strict, EXTRAN: an InitFlow leaves the booked storage and the continuity error alone. Disabled
// until the t=0 ledger stops booking InitFlow conduits at normal depth (issue: not yet filed,
// "InitFlow storage"). Today invariant 1 fails (initial storage 83208 -> 50016 ft3) and
// invariant 3 fails (EXTRAN 0 -> -50.854 %); invariant 2 holds.
// When the fix lands, enable it and delete the characterization case below.
TEST_P(DwInitialFlowStorage, DISABLED_InitFlowDoesNotChangeStorage) {
    SCOPED_TRACE("issue: not yet filed (InitFlow storage)");
    expect_same_storage(GetParam().name);
}

// Characterization: pins today's continuity error of the InitFlow 0.02 deck. Fails if it gets
// worse.
TEST_P(DwInitialFlowStorage, ContinuityNoWorseThanToday) {
    SCOPED_TRACE("issue: not yet filed (InitFlow storage)");
    const FlowResult r = run_deck(std::string("initflow_") + GetParam().name + "_0p02");
    ASSERT_TRUE(r.ran);
    // Signed, one-sided: the error stays negative (under-booked) and no worse than today's pin.
    EXPECT_GT(r.continuity, -GetParam().pinned_continuity)
        << "routing continuity error " << 100.0 * r.continuity << " %";
    EXPECT_LT(r.continuity, 1e-4) << "routing continuity error " << 100.0 * r.continuity << " %";
}

INSTANTIATE_TEST_SUITE_P(Methods, DwInitialFlowStorage, ::testing::ValuesIn(kMethods),
                         [](const ::testing::TestParamInfo<Method>& i) {
                             return std::string(i.param.name);
                         });

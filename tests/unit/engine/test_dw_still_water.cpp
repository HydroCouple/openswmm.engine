// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_dw_still_water.cpp
 * @brief Still water must stay still and stay booked (plan brief S2).
 *
 * Three flat 300 m x 1 m pipes with every node and the fixed tailwater at one head, no inflow.
 * Nothing should move, so flows stay zero, heads stay put, the storage ledger is unchanged and
 * the routing continuity error is zero. Expected values are in
 * plans/DW_SOLVER_HEALTH_AND_INITIAL_STATE_TEST_PLAN_2026-12-09.md, section 2.
 *
 * Failing decks follow the plan's decision 1: a DISABLED_ strict case plus an enabled
 * characterization case that pins today's value.
 *
 * @note Working directory is tests/unit/engine/data (set by CMakeLists).
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>

namespace {

// Volume getters return m3 (FLOW_UNITS CMS) converted with the engine's SWMM 5 factor of
// 0.02832 m3 per ft3 (UnitConversion.hpp), not the exact 0.0283168. Undo it the same way.
constexpr double kM3ToFt3 = 1.0 / 0.02832;

struct StillResult {
    bool ran = false;
    double max_flow = 0.0;         // m3/s, over all links and all steps
    double max_head_drift = 0.0;   // m, over all nodes and all steps
    double init_storage = 0.0;     // ft3
    double final_storage = 0.0;    // ft3
    double continuity = 0.0;       // fraction
    double first_step_volume = 0.0;  // ft3, nodes + links after the first step
};

StillResult run_still(const std::string& deck) {
    StillResult r;
    const std::string inp = "dw_initial_state/" + deck + ".inp";
    const std::string rpt = "dw_initial_state/_" + deck + ".rpt";
    const std::string bin = "dw_initial_state/_" + deck + ".out";
    SWMM_Engine e = swmm_engine_create();
    EXPECT_NE(e, nullptr);
    if (e == nullptr) return r;
    EXPECT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), bin.c_str(), nullptr), SWMM_OK);
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_start(e, 1), SWMM_OK);

    const int nn = swmm_node_count(e);
    const int nl = swmm_link_count(e);
    std::vector<double> head0(nn, 0.0);
    for (int i = 0; i < nn; ++i) swmm_node_get_head(e, i, &head0[i]);

    double t = 0.0;
    bool first = true;
    do {
        if (swmm_engine_step(e, &t) != SWMM_OK) {
            ADD_FAILURE() << "swmm_engine_step failed";
            break;
        }
        for (int i = 0; i < nl; ++i) {
            double q = 0.0;
            swmm_link_get_flow(e, i, &q);
            r.max_flow = std::max(r.max_flow, std::fabs(q));
        }
        for (int i = 0; i < nn; ++i) {
            double h = 0.0;
            swmm_node_get_head(e, i, &h);
            r.max_head_drift = std::max(r.max_head_drift, std::fabs(h - head0[i]));
        }
        if (first) {
            first = false;
            double sum = 0.0;
            for (int i = 0; i < nn; ++i) {
                double v = 0.0;
                swmm_node_get_volume(e, i, &v);
                sum += v;
            }
            for (int i = 0; i < nl; ++i) {
                double v = 0.0;
                swmm_link_get_volume(e, i, &v);
                sum += v;
            }
            r.first_step_volume = sum * kM3ToFt3;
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

/// Invariants 1 and 2: nothing moves.
void expect_nothing_moves(const StillResult& r) {
    EXPECT_LT(r.max_flow, 1e-6) << "invariant 1: max link flow " << r.max_flow << " m3/s";
    EXPECT_LT(r.max_head_drift, 1e-6) << "invariant 2: max node head change " << r.max_head_drift
                                      << " m";
}

/// All five invariants of the plan's brief S2.
void expect_all_invariants(const StillResult& r) {
    ASSERT_TRUE(r.ran);
    expect_nothing_moves(r);
    EXPECT_NEAR(r.final_storage, r.init_storage, 1e-6 * r.init_storage)
        << "invariant 3: initial " << r.init_storage << " ft3, final " << r.final_storage << " ft3";
    EXPECT_LT(std::fabs(r.continuity), 1e-4)
        << "invariant 4: routing continuity error " << 100.0 * r.continuity << " %";
    EXPECT_NEAR(r.first_step_volume, r.init_storage, 1e-6 * r.init_storage)
        << "invariant 5: nodes+links after step 1 " << r.first_step_volume
        << " ft3, booked initial " << r.init_storage << " ft3";
}

// A failing deck: the deck name, today's measured (negative) continuity error magnitude rounded up with a small
// tolerance (fraction), and the issue it belongs to.
struct KnownBad {
    const char* deck;
    double pinned_continuity;
    const char* issue;
};

// Measured at this tip: slot -7.757 %, dynamic_slot -14.147 %, tpa -0.098 %. In all three the
// storage after step 1 already equals the final storage, so the t=0 ledger is what is short.
constexpr KnownBad kKnownBad[] = {
    {"still_slot_2p0", 0.0780, "issue #249"},
    {"still_dynamic_slot_2p0", 0.1420, "issue: not yet filed"},
    {"still_tpa_2p0", 0.0011, "issue: not yet filed"},
};

class DwStillWater : public ::testing::TestWithParam<const char*> {};
class DwStillWaterKnownBad : public ::testing::TestWithParam<KnownBad> {};

}  // namespace

// Controls (nothing is surcharged) and EXTRAN at 2.0 m: all five invariants hold.
TEST_P(DwStillWater, AllInvariants) { expect_all_invariants(run_still(GetParam())); }

INSTANTIATE_TEST_SUITE_P(Decks, DwStillWater,
                         ::testing::Values("still_extran_0p5", "still_slot_0p5",
                                           "still_dynamic_slot_0p5", "still_tpa_0p5",
                                           "still_extran_2p0"));

// Strict: a surcharged still-water deck keeps all five invariants. Disabled until the t=0
// ledger books the slot water (SLOT: issue #249; DYNAMIC_SLOT and TPA: issue: not yet filed).
// The three decks have different issues, so do not enable this test as a whole. When a deck's
// fix lands, move that deck from kKnownBad into the DwStillWater list (the characterization
// case for it then goes with it); enable this test only when kKnownBad is empty. For TPA the
// "slot water" is the t=0 ledger gap (24.5 ft3 booked too little), not slot geometry.
TEST_P(DwStillWaterKnownBad, DISABLED_AllInvariants) {
    SCOPED_TRACE(GetParam().issue);
    expect_all_invariants(run_still(GetParam().deck));
}

// Characterization: pins today's value. Fails if the continuity error gets worse or if the
// water starts to move.
TEST_P(DwStillWaterKnownBad, ContinuityNoWorseThanToday) {
    SCOPED_TRACE(GetParam().issue);
    const StillResult r = run_still(GetParam().deck);
    ASSERT_TRUE(r.ran);
    expect_nothing_moves(r);
    // Signed, one-sided: the error stays negative (under-booked) and no worse than today's pin.
    EXPECT_GT(r.continuity, -GetParam().pinned_continuity)
        << "routing continuity error " << 100.0 * r.continuity << " %";
    EXPECT_LT(r.continuity, 1e-4) << "routing continuity error " << 100.0 * r.continuity << " %";
}

INSTANTIATE_TEST_SUITE_P(Decks, DwStillWaterKnownBad, ::testing::ValuesIn(kKnownBad),
                         [](const ::testing::TestParamInfo<KnownBad>& i) {
                             return std::string(i.param.deck);
                         });

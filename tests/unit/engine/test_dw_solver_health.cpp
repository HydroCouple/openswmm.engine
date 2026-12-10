// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_dw_solver_health.cpp
 * @brief Canary checks that the "% of Steps Not Converging" statistic works (plan brief S1).
 *
 * The corpus-wide per-case gate lives in the benchmarks harness. This file keeps three fast
 * pull-request checks on the EPA #247 three-pipe SLOT deck: a known-good run stays under the
 * ceiling, a known-bad run is seen as bad, and a variable-step EXTRAN run stays healthy.
 * Ceilings and the 3.27 % EXTRAN threshold (measured 2.77 % + 0.5 point) are in
 * results/dw-health/policy.md, decisions 1 and 10.
 *
 * @note Working directory is tests/unit/engine/data (set by CMakeLists).
 */

#include <gtest/gtest.h>

#include <cstdio>
#include <string>

#include <openswmm/engine/openswmm_engine.h>

namespace {

constexpr double kNotConvergingCeilingPct = 1.0;  // policy.md, decision 1
constexpr double kExtranVariableStepCeilingPct = 3.27;  // policy.md, decision 10

struct RunStats {
    double pct_non_converged = -1.0;
    int n_steps = 0;
    double avg_step = -1.0;  // seconds
    double max_step = -1.0;  // seconds
    double min_step = -1.0;  // seconds
};

/// Run the three-pipe deck to its end with the given option overrides and read the statistics.
RunStats run_slot3(const char* tag, const char* surcharge, const char* routing_step,
                   const char* variable_step) {
    RunStats out;
    const std::string rpt = std::string("dw_solver_health/_") + tag + ".rpt";
    const std::string bin = std::string("dw_solver_health/_") + tag + ".out";
    SWMM_Engine e = swmm_engine_create();
    EXPECT_NE(e, nullptr);
    if (e == nullptr) return out;
    EXPECT_EQ(swmm_engine_open(e, "dw_solver_health/slot3_fixed.inp", rpt.c_str(), bin.c_str(),
                               nullptr),
              SWMM_OK);
    EXPECT_EQ(swmm_options_set(e, "SURCHARGE_METHOD", surcharge), SWMM_OK);
    EXPECT_EQ(swmm_options_set(e, "ROUTING_STEP", routing_step), SWMM_OK);
    EXPECT_EQ(swmm_options_set(e, "VARIABLE_STEP", variable_step), SWMM_OK);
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
    EXPECT_EQ(swmm_get_routing_stats(e, &out.avg_step, &out.min_step, &out.max_step, &out.n_steps,
                                     &out.pct_non_converged, nullptr, nullptr),
              SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return out;
}

}  // namespace

// Known good: the 5 s step is well inside the iteration's stability limit.
TEST(DwSolverHealth, SlotFixed5sConverges) {
    const RunStats s = run_slot3("slot_5s", "SLOT", "5", "0");
    EXPECT_NEAR(s.max_step, 5.0, 0.01) << "ROUTING_STEP 5 was not applied";
    EXPECT_GT(s.n_steps, 100);
    EXPECT_LT(s.pct_non_converged, kNotConvergingCeilingPct)
        << "non-converging steps " << s.pct_non_converged << " %";
}

// Known bad, to prove the statistic can see a failure. This encodes the iteration's stability
// limit (about 23.6 s for this deck, so 23 s fails and 22 s does not). It is not a defect
// expectation: a larger step is expected to fail here.
TEST(DwSolverHealth, SlotFixed23sIsSeenAsNonConverging) {
    const RunStats s = run_slot3("slot_23s", "SLOT", "23", "0");
    EXPECT_NEAR(s.max_step, 23.0, 0.01) << "ROUTING_STEP 23 was not applied";
    EXPECT_GT(s.n_steps, 100);
    EXPECT_GT(s.pct_non_converged, 90.0) << "non-converging steps " << s.pct_non_converged << " %";
}

// Known good: EXTRAN with a 30 s maximum step and VARIABLE_STEP 0.75 (measured 2.77 %).
TEST(DwSolverHealth, ExtranVariableStepConverges) {
    const RunStats s = run_slot3("extran_var", "EXTRAN", "30", "0.75");
    // Prove the overrides took effect: the step never exceeds 30 s, and it shrinks (measured
    // minimum 7.1 s, average 29.9 s). A fixed 30 s run would have min == avg == max == 30 s.
    EXPECT_LE(s.max_step, 30.0 + 0.01) << "ROUTING_STEP 30 was not applied";
    EXPECT_LT(s.avg_step, s.max_step) << "VARIABLE_STEP 0.75 was not applied";
    EXPECT_LT(s.min_step, 0.5 * s.max_step) << "VARIABLE_STEP 0.75 was not applied";
    EXPECT_GT(s.n_steps, 100);
    EXPECT_LT(s.pct_non_converged, kExtranVariableStepCeilingPct)
        << "non-converging steps " << s.pct_non_converged << " %";
}

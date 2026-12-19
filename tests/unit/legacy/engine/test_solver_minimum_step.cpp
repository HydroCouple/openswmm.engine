/*
 *   test_solver_minimum_step.cpp
 *
 *   MINIMUM_STEP is honored as written (issue #283, SWMM 5 Lean finding 7).
 *   Routing steps are rounded down to whole milliseconds, so a minimum between
 *   two milliseconds (0.0015 s) was honored on the first step and then cut to
 *   0.001 s on every later one (4994 of 4995 steps on a Courant-limited deck),
 *   and a whole millisecond typed as 1.001 s was cut to 1.000 s whenever
 *   1000 * 1.001 landed an ulp below 1001 (58 of 59). dynwave_validate now
 *   rounds the minimum up to a whole millisecond and the floor tolerates an
 *   ulp. The step that ends the simulation reports an elapsed time of zero and
 *   is not counted.
 *
 *   Working directory is tests/unit/legacy/engine/data; the decks are shared
 *   with the 6.0 tests under tests/unit/engine/data.
 */

#include <gtest/gtest.h>

#include <algorithm>

#include "openswmm_solver.h"

#define D "../../../engine/data/"

namespace {

struct StepSweep {
    long steps = 0;
    long below = 0;
    double shortest = 1e9;
};

StepSweep sweep_steps(const char* inp, const char* rpt, const char* out, double min_step) {
    StepSweep s;
    if (swmm_open(inp, rpt, out) != 0 || swmm_start(1) != 0)
        return s;
    double elapsed = 0.0, prev = 0.0;
    while (swmm_step(&elapsed) == 0 && elapsed > 0.0) {
        const double dt = (elapsed - prev) * 86400.0;
        prev = elapsed;
        ++s.steps;
        s.shortest = std::min(s.shortest, dt);
        if (dt < min_step - 1e-9)
            ++s.below;
    }
    swmm_end();
    swmm_close();
    return s;
}

} // namespace

TEST(SolverMinimumStep, MinimumBetweenMillisecondsIsRoundedUpAndHonored) {
    const StepSweep s =
        sweep_steps(D "sentinel_minimum_step_ms.inp", D "_sentinel_minimum_step_ms_legacy.rpt",
                    D "_sentinel_minimum_step_ms_legacy.out", 0.0015);
    ASSERT_GT(s.steps, 1000);
    EXPECT_EQ(s.below, 0);
    EXPECT_NEAR(s.shortest, 0.002, 1e-9);
}

TEST(SolverMinimumStep, WholeMillisecondMinimumIsNotCutByTheFloor) {
    const StepSweep s =
        sweep_steps(D "sentinel_minimum_step_1001.inp", D "_sentinel_minimum_step_1001_legacy.rpt",
                    D "_sentinel_minimum_step_1001_legacy.out", 1.001);
    ASSERT_GT(s.steps, 50);
    EXPECT_EQ(s.below, 0);
    EXPECT_NEAR(s.shortest, 1.001, 1e-9);
}

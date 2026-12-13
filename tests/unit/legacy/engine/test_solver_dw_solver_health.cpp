/*
 *   test_solver_dw_solver_health.cpp
 *
 *   Legacy (5.3) mirror of tests/unit/engine/test_dw_solver_health.cpp (plan brief H3).
 *   Canary checks that "% of Steps Not Converging" works on the EPA #247 three-pipe deck.
 *   The legacy API has no option setter for ROUTING_STEP before start, so the 23 s case
 *   uses swmm_setValue(swmm_ROUTESTEP) after swmm_open. VARIABLE_STEP has no legacy setter,
 *   so the EXTRAN variable-step case writes a sibling deck next to the 6.0 deck (underscore
 *   prefix, gitignored) with SURCHARGE_METHOD, ROUTING_STEP and VARIABLE_STEP changed.
 *
 *   Working directory is tests/unit/legacy/engine/data; the deck is shared with the 6.0.0 test
 *   under tests/unit/engine/data/dw_solver_health.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <string>

#include "openswmm_solver.h"

#define DW_HEALTH "../../../engine/data/dw_solver_health/"

namespace {

constexpr double kNotConvergingCeilingPct = 1.0;       // policy.md, decision 1
constexpr double kExtranVariableStepCeilingPct = 3.27; // policy.md, decision 10

struct RunStats {
    double pct_non_converged = std::numeric_limits<double>::quiet_NaN();
    int n_steps = 0;
    double avg_step = std::numeric_limits<double>::quiet_NaN(); // seconds, from the report
    double max_step = std::numeric_limits<double>::quiet_NaN(); // seconds, from the report
    double min_step = std::numeric_limits<double>::quiet_NaN(); // seconds, from the report
};

/// Value after a report label, e.g. "% of Steps Not Converging   :    0.00". NaN if absent.
double report_number(const std::string& path, const char* label) {
    std::ifstream in(path);
    std::string line;
    const std::string key(label);
    while (std::getline(in, line)) {
        const std::size_t pos = line.find(key);
        if (pos == std::string::npos)
            continue;
        std::size_t p = pos + key.size();
        while (p < line.size() && (line[p] == ' ' || line[p] == '.' || line[p] == ':'))
            ++p;
        return std::strtod(line.c_str() + p, nullptr);
    }
    ADD_FAILURE() << "report line not found: '" << label << "' in " << path;
    return std::numeric_limits<double>::quiet_NaN();
}

/// Copy the deck, replacing the three option lines the variable-step case needs.
void write_extran_variable_deck(const std::string& src, const std::string& dst) {
    std::ifstream in(src);
    ASSERT_TRUE(in.is_open()) << src;
    std::ofstream out(dst);
    ASSERT_TRUE(out.is_open()) << dst;
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("SURCHARGE_METHOD", 0) == 0) {
            line = "SURCHARGE_METHOD     EXTRAN";
        } else if (line.rfind("ROUTING_STEP", 0) == 0) {
            line = "ROUTING_STEP         30";
        } else if (line.rfind("VARIABLE_STEP", 0) == 0) {
            line = "VARIABLE_STEP        0.75";
        }
        out << line << "\n";
    }
}

/// Run a deck to its end. routing_step > 0 overrides ROUTING_STEP through the legacy API.
RunStats run_deck(const std::string& inp, const std::string& tag, double routing_step) {
    RunStats out;
    const std::string base = std::string(DW_HEALTH) + "_legacy_" + tag;
    EXPECT_EQ(swmm_open(inp.c_str(), (base + ".rpt").c_str(), (base + ".out").c_str()), 0);
    if (routing_step > 0.0) {
        EXPECT_EQ(swmm_setValue(swmm_ROUTESTEP, 0, routing_step), 0);
    }
    EXPECT_EQ(swmm_start(1), 0);
    double t = 0.0;
    int err = 0;
    do {
        err = swmm_step(&t);
        if (!err)
            ++out.n_steps;
    } while (!err && t > 0.0);
    EXPECT_EQ(err, 0) << "swmm_step failed";
    EXPECT_EQ(swmm_end(), 0);
    EXPECT_EQ(swmm_report(), 0);
    swmm_close(); // flushes the report file, so read it only after this
    out.pct_non_converged = report_number(base + ".rpt", "% of Steps Not Converging");
    out.avg_step = report_number(base + ".rpt", "Average Time Step");
    out.max_step = report_number(base + ".rpt", "Maximum Time Step");
    out.min_step = report_number(base + ".rpt", "Minimum Time Step");
    return out;
}

} // namespace

// Known good: the 5 s step is well inside the iteration's stability limit.
TEST(SolverDwSolverHealth, SlotFixed5sConverges) {
    const RunStats s = run_deck(DW_HEALTH "slot3_fixed.inp", "slot_5s", 0.0);
    EXPECT_NEAR(s.max_step, 5.0, 0.01) << "ROUTING_STEP 5 was not applied";
    EXPECT_GT(s.n_steps, 100);
    EXPECT_LT(s.pct_non_converged, kNotConvergingCeilingPct)
        << "non-converging steps " << s.pct_non_converged << " %";
}

// Known bad, to prove the statistic can see a failure (stability limit about 23.6 s for this
// deck). Not a defect expectation: a larger step is expected to fail here.
TEST(SolverDwSolverHealth, SlotFixed23sIsSeenAsNonConverging) {
    const RunStats s = run_deck(DW_HEALTH "slot3_fixed.inp", "slot_23s", 23.0);
    EXPECT_NEAR(s.max_step, 23.0, 0.01) << "ROUTING_STEP 23 was not applied";
    EXPECT_GT(s.n_steps, 100);
    EXPECT_GT(s.pct_non_converged, 90.0) << "non-converging steps " << s.pct_non_converged << " %";
}

// Known good: EXTRAN with a 30 s maximum step and VARIABLE_STEP 0.75 (measured 2.77 % in 6.0).
TEST(SolverDwSolverHealth, ExtranVariableStepConverges) {
    const std::string src = DW_HEALTH "slot3_fixed.inp";
    const std::string dst = DW_HEALTH "_legacy_extran_var.inp";
    write_extran_variable_deck(src, dst);
    const RunStats s = run_deck(dst, "extran_var", 0.0);
    // Prove the deck's overrides took effect: the step never exceeds 30 s, and it shrinks
    // (measured minimum 7.14 s, average 29.92 s). A fixed 30 s run would have min == avg == max.
    EXPECT_LE(s.max_step, 30.0 + 0.01) << "ROUTING_STEP 30 was not applied";
    EXPECT_LT(s.avg_step, s.max_step) << "VARIABLE_STEP 0.75 was not applied";
    EXPECT_LT(s.min_step, 0.5 * s.max_step) << "VARIABLE_STEP 0.75 was not applied";
    EXPECT_GT(s.n_steps, 100);
    EXPECT_LT(s.pct_non_converged, kExtranVariableStepCeilingPct)
        << "non-converging steps " << s.pct_non_converged << " %";
}

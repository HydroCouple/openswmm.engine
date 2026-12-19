/**
 * @file      test_fv_junction_root.cpp
 * @brief     The algebraic junction's head root find: how well the head it
 *            returns balances the junction, and how many flux-balance
 *            evaluations one solve costs.
 *
 * @details The junction head is the root of the monotone flux balance R(h)
 *          (ExplicitFvSolver::solveAlgebraicNode), and each evaluation of R
 *          re-solves every incident face. On a surcharged network that solve is
 *          about half of the solver's run time, so its evaluation count is a
 *          first-order cost. The count is read from the engine's own
 *          `[PERF-FV]` line (printed at close when OPENSWMM_PERF is set, which
 *          CMakeLists.txt does for this test): the counters themselves are
 *          header-inline variables, so a test linked against the shared
 *          library sees its own copy, not the solver's.
 *
 * @ingroup engine_fv
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>

#include "fv_test_support.hpp"

using namespace fvtest;
namespace k = openswmm::fv::kernels;

namespace {

/// Largest unbalanced junction volume a converged solve may leave after an advance, ft3.
constexpr double kCarryBound = 5.0e-5;

/// What one swinging-inflow run of the junction fixture measured.
struct JunctionRun {
    double worst_carry = 0.0;   ///< Largest |unbalanced volume| left after any advance, ft3.
    double after_spike = 0.0;   ///< Largest |carry| right after an advance above kCarryBound, ft3.
    double head_min = 0.0;      ///< Lowest junction head, ft.
    double head_max = 0.0;      ///< Highest junction head, ft.
    double deepest_cell = 0.0;  ///< Deepest pipe cell after any advance, ft.
    double crown = 0.0;         ///< Pipe full depth, ft.
    double inflow = 0.0;        ///< Lateral volume fed in, ft3.
    double worst_closure = 0.0; ///< Largest |cells + carry + outflow - start - inflow|, ft3.
};

/**
 * @brief Drive one junction feeding a 1000 ft, 3 ft circular pipe with a swinging inflow.
 *
 * Node 0 is a plain (algebraic) junction with the lateral inflow, node 1 a fixed stage. The inflow
 * swings between q_low and q_high with a 60 s period, so the junction head has to be found afresh
 * at every substep. 300 one-second advances.
 *
 * @param[in] stage Fixed downstream head in feet above the flat invert; above 3 the pipe is
 *     pressurized, below it flows with a free surface.
 * @param[in] q_low Smallest inflow, cfs.
 * @param[in] q_high Largest inflow, cfs.
 * @param[in] lts Local time stepping (FvOptions::lts); false runs the global path.
 * @return The run's carry, head range, deepest cell and balance closure.
 */
JunctionRun runSwingingJunction(double stage, double q_low, double q_high, bool lts = true) {
    Channel ch = makeNodedChannel(circular(3.0), 40, 25.0, [](double) { return 0.0; }, 0.013);
    for (int i = 0; i < ch.n; ++i)
        ch.state.cell_a[static_cast<std::size_t>(i)] = k::areaOfDepth(ch.mesh.geom[0], stage);
    ch.state.node_head[0] = stage;
    ch.state.node_head[1] = stage;

    FvOptions o = defaultOptions();
    o.lts = lts;
    ExplicitFvSolver s;
    s.initialize(ch.mesh, ch.state, o);
    std::vector<double> lateral = {0.0, 0.0};
    std::vector<double> fixed = {std::numeric_limits<double>::quiet_NaN(), stage};
    FvStepForcing f;
    f.node_lateral = lateral.data();
    f.node_fixed_head = fixed.data();
    f.n_nodes = 2;

    JunctionRun r;
    r.crown = ch.mesh.geom[0].y_full;
    r.head_min = r.head_max = stage;
    const double v0 = totalVolume(ch);
    const double q_mean = 0.5 * (q_low + q_high), q_amp = 0.5 * (q_high - q_low);
    double outflow = 0.0, previous = 0.0;
    for (double t = 0.0; t < 300.0; t += 1.0) {
        lateral[0] = q_mean + q_amp * std::sin(2.0 * 3.14159265358979323846 * t / 60.0);
        s.advance(t, t + 1.0, f);
        r.inflow += lateral[0] * 1.0;
        outflow += s.node_exchange()[1]; // this advance's volume into the fixed stage
        const double carry = s.node_continuity_carry()[0];
        r.worst_carry = std::max(r.worst_carry, std::fabs(carry));
        if (std::fabs(previous) > kCarryBound)
            r.after_spike = std::max(r.after_spike, std::fabs(carry));
        previous = carry;
        r.head_min = std::min(r.head_min, ch.state.node_head[0]);
        r.head_max = std::max(r.head_max, ch.state.node_head[0]);
        for (int i = 0; i < ch.n; ++i)
            r.deepest_cell = std::max(r.deepest_cell, ch.state.cell_h[static_cast<std::size_t>(i)]);
        r.worst_closure =
            std::max(r.worst_closure, std::fabs(totalVolume(ch) + carry + outflow - v0 - r.inflow));
    }
    s.finalize();
    return r;
}

const char* kOutDir = "fv_junction_root_out";

/**
 * @brief One junction, one 300 ft 3 ft circular pipe, the outfall stage fixed 12 ft above the
 *        crown, fed by an inflow that swings between 5 and 45 cfs every 10 minutes for an hour.
 * @return Owned CFS deck text.
 */
std::string swingingPressurizedDeck() {
    return "[OPTIONS]\n"
           "FLOW_UNITS           CFS\n"
           "FLOW_ROUTING         FV\n"
           "START_DATE           01/01/2026\n"
           "START_TIME           00:00:00\n"
           "END_DATE             01/01/2026\n"
           "END_TIME             01:00:00\n"
           "REPORT_STEP          00:05:00\n"
           "ROUTING_STEP         0.5\n"
           "LENGTHENING_STEP     0\n"
           "\n"
           "[JUNCTIONS]\n"
           ";;Name Elev MaxDepth InitDepth SurDepth Aponded\n"
           "J0     100.0 40.0 15.0 0 0\n"
           "\n"
           "[OUTFALLS]\n"
           ";;Name Elev Type StageData Gated\n"
           "OF     100.0 FIXED 115.0 NO\n"
           "\n"
           "[CONDUITS]\n"
           ";;Name From To Length N Zin Zout Q0\n"
           "C1     J0   OF 300 0.013 0 0 0\n"
           "\n"
           "[XSECTIONS]\n"
           ";;Link Shape G1 G2 G3 G4\n"
           "C1     CIRCULAR 3 0 0 0 1\n"
           "\n"
           "[INFLOWS]\n"
           ";;Node Constituent TimeSeries Type Mfactor Sfactor Baseline\n"
           "J0     FLOW SWING FLOW 1.0 1.0 0\n"
           "\n"
           "[TIMESERIES]\n"
           ";;Name Date Time Value\n"
           "SWING  0:00 5\n"
           "SWING  0:05 45\n"
           "SWING  0:10 5\n"
           "SWING  0:15 45\n"
           "SWING  0:20 5\n"
           "SWING  0:25 45\n"
           "SWING  0:30 5\n"
           "SWING  0:35 45\n"
           "SWING  0:40 5\n"
           "SWING  0:45 45\n"
           "SWING  0:50 5\n"
           "SWING  0:55 45\n"
           "SWING  1:00 5\n"
           "\n"
           "[REPORT]\n"
           "CONTINUITY YES\n";
}

/**
 * @brief Pull one `key=value` number out of the engine's `[PERF-FV]` line.
 * @param[in] text Captured stderr.
 * @param[in] key Key with its trailing '=', e.g. "algresid_per_solve=".
 * @return The number, or NaN when the key is not there.
 */
double perfValue(const std::string& text, const std::string& key) {
    const auto line = text.find("[PERF-FV]");
    if (line == std::string::npos)
        return std::numeric_limits<double>::quiet_NaN();
    const auto pos = text.find(key, line);
    if (pos == std::string::npos)
        return std::numeric_limits<double>::quiet_NaN();
    return std::atof(text.c_str() + pos + key.size());
}

} // namespace

// The head the solve returns balances the junction: what it leaves unbalanced
// is the 1e-6 ft head tolerance times the junction's conductance, per substep.
// Measured 4e-6 ft3 (pressurized) and 7e-6 ft3 (free surface) with the secant
// form; the quasi-Newton loop it replaced ran out its 16-step budget on the
// pressurized fixture and on the crown-crossing one below and left 1.4e-4 and
// 4e-3 ft3.
TEST(FvJunctionRoot, TheAcceptedHeadBalancesThePressurizedJunction) {
    const JunctionRun r = runSwingingJunction(8.0, 5.0, 45.0);
    ASSERT_GT(r.head_max - r.head_min, 1.0) << "the junction head never moved: nothing was solved";
    std::printf("[fv-junction-root] pressurized: worst carry %.3g ft3, head swing %.2f ft\n",
                r.worst_carry, r.head_max - r.head_min);
    EXPECT_LT(r.worst_carry, kCarryBound);
}

// Free surface for the whole run: 5 to 25 cfs into the pipe held at 1 ft peaks
// the junction head at 2.6 ft, under the 3 ft crown. (Until 2026-11-30 this
// test ran 5 to 45 cfs at 2 ft, which drove the head through the crown every
// swing; that run is the crown-arrival test below.)
TEST(FvJunctionRoot, TheAcceptedHeadBalancesTheFreeSurfaceJunction) {
    const JunctionRun r = runSwingingJunction(1.0, 5.0, 25.0);
    ASSERT_GT(r.head_max - r.head_min, 0.2) << "the junction head never moved: nothing was solved";
    ASSERT_LT(r.head_max, r.crown) << "the junction head reached the crown: not a free surface";
    ASSERT_LT(r.deepest_cell, r.crown) << "a pipe cell reached the crown: not a free surface";
    std::printf("[fv-junction-root] free surface: worst carry %.3g ft3, head %.2f to %.2f ft\n",
                r.worst_carry, r.head_min, r.head_max);
    EXPECT_LT(r.worst_carry, kCarryBound);
}

// The crown arrival: 5 to 45 cfs into the pipe held at 2 ft swings the junction
// head between 1.9 and 9 ft, through the 3 ft crown every 60 s. On the advance
// where the head arrives at the crown the flux balance's slope jumps (the
// slot), and the |dh| <= 1e-6 ft stop no longer bounds what the accepted head
// leaves: measured 1e-8 to 1.6e-4 ft3 there, set by where the last iterate
// lands against the kink (worst per run 8.1e-6 local time stepping,
// 6.2e-5 with FV_LTS_CROWN_TIER, 1.56e-4 with FV_LTS NO). What holds:
// - the carry is water booked at the junction and bled back by the next solve:
//   a carry above kCarryBound is gone the advance after (measured <= 2.5e-9
//   ft3), and the run's balance closes to 1e-12 of the inflow (measured
//   2.7e-15);
// - the carry stays below 1e-3 ft3, six times the largest measured and under
//   the 4e-3 ft3 the quasi-Newton loop the secant replaced left here. That is a
//   measured ceiling, not a property of the stop rule: tightening the root find
//   at the kink is separate work.
TEST(FvJunctionRoot, TheCrownArrivalCarryIsBledBackByTheNextSolve) {
    constexpr double kCrownArrivalCarryBound = 1.0e-3;
    for (const bool lts : {true, false}) {
        const JunctionRun r = runSwingingJunction(2.0, 5.0, 45.0, lts);
        ASSERT_LT(r.head_min, r.crown) << "the junction head never left the slot";
        ASSERT_GT(r.head_max, r.crown) << "the junction head never reached the crown";
        std::printf("[fv-junction-root] crown arrival, FV_LTS %s: worst carry %.3g ft3, next "
                    "advance %.3g ft3, balance %.3g of the inflow\n",
                    lts ? "YES" : "NO", r.worst_carry, r.after_spike, r.worst_closure / r.inflow);
        EXPECT_LT(r.worst_carry, kCrownArrivalCarryBound) << "FV_LTS " << lts;
        EXPECT_LT(r.after_spike, kCarryBound)
            << "FV_LTS " << lts << ": the carry was not bled back";
        EXPECT_LT(r.worst_closure, 1.0e-12 * r.inflow) << "FV_LTS " << lts;
    }
}

// A pressurized ghost is where a step on the estimated slope sum(sqrt(g A T))
// converged only linearly: the estimate is off by a constant factor there, and
// the solve cost 8 to 13 residual evaluations on a surcharged sewer network
// and 17.3 on this deck. The secant through the residuals already evaluated
// needs no slope: 4.0 here.
TEST(FvJunctionRoot, APressurizedJunctionIsSolvedInAFewResidualEvaluations) {
    ASSERT_NE(std::getenv("OPENSWMM_PERF"), nullptr)
        << "run with OPENSWMM_PERF=1 (ctest sets it): the count comes from the [PERF-FV] line";
    std::filesystem::create_directories(kOutDir);
    const std::string inp = std::string(kOutDir) + "/swinging_pressurized.inp";
    const std::string rpt = std::string(kOutDir) + "/swinging_pressurized.rpt";
    const std::string out = std::string(kOutDir) + "/swinging_pressurized.out";
    {
        std::ofstream f(inp);
        f << swingingPressurizedDeck();
    }

    testing::internal::CaptureStderr();
    SWMM_Engine e = swmm_engine_create();
    const int opened = swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr);
    int ran = -1;
    if (opened == 0 && swmm_engine_initialize(e) == 0 && swmm_engine_start(e, 0) == 0) {
        double elapsed = 0.0;
        do {
            ran = swmm_engine_step(e, &elapsed);
        } while (ran == 0 && elapsed > 0.0);
        swmm_engine_end(e);
        swmm_engine_report(e);
    }
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    const std::string err = testing::internal::GetCapturedStderr();
    ASSERT_EQ(opened, 0) << err;
    ASSERT_EQ(ran, 0) << err;

    const double solves = perfValue(err, "n.algsolve=");
    const double per_solve = perfValue(err, "algresid_per_solve=");
    ASSERT_FALSE(std::isnan(per_solve)) << "no [PERF-FV] line in:\n" << err;
    ASSERT_GT(solves, 1000.0) << "the deck never reached the junction solve";
    std::printf("[fv-junction-root] %g junction solves, %.2f residual evaluations per solve\n",
                solves, per_solve);
    EXPECT_LT(per_solve, 5.0) << "the junction root find is converging linearly again";
}

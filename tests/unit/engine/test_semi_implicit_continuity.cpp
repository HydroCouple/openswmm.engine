/**
 * @file      test_semi_implicit_continuity.cpp
 * @brief     Converged SEMI_IMPLICIT node depths satisfy the same continuity equation as EXPLICIT.
 *
 * @details At a free-surface junction the routing step solves
 *          A * (y - y_old) = dV, with dV the trapezoidal net inflow volume. NODE_CONTINUITY
 *          EXPLICIT iterates y = y_old + dV / A; SEMI_IMPLICIT adds the head response of the
 *          connected links to the denominator so the iteration converges faster. That is a
 *          change of path, not of destination: when both iterations are run to convergence
 *          they must land on the same depths.
 *
 *          The net inflow is evaluated at the latest iterate, so the head-response term has to
 *          multiply the change from that iterate. Multiplying the change from the old depth
 *          instead counts the response twice and converges to a different, damped answer, as
 *          if every node carried extra surface area 0.5 * dt * sum(dQ/dH). This test fails on
 *          that form.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "core/SWMMEngine.hpp"

namespace {

const std::filesystem::path out = std::filesystem::path(SEMI_IMPLICIT_OUT_DIR);

/**
 * @brief Build a one-hour free-surface fixture: three junctions in series to a free outfall.
 *
 * A ramped inflow (0 to 8 cfs in 30 minutes) keeps the 2 ft pipes part full, so no node
 * surcharges and both continuity options solve the same equation. The step is fixed at 10 s and
 * the iteration is allowed 500 trials at a 1e-10 ft tolerance. Normal-flow limiting is off and
 * inertial terms are fully damped: with them on, about a quarter of the steps settle into a
 * switching cycle that never meets the tolerance under either option, and an unconverged step
 * has no single answer to compare.
 *
 * @param[in] continuity "EXPLICIT" or "SEMI_IMPLICIT".
 * @return Deck text.
 */
std::string deck(const std::string& continuity) {
    std::ostringstream f;
    f << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING DYNWAVE\nLINK_OFFSETS DEPTH\n"
      << "START_DATE 01/01/2026\nEND_DATE 01/01/2026\nEND_TIME 01:00:00\n"
      << "REPORT_STEP 00:05:00\nROUTING_STEP 10\nVARIABLE_STEP 0\nLENGTHENING_STEP 0\n"
      << "INERTIAL_DAMPING FULL\nNORMAL_FLOW_LIMITED NONE\n"
      << "MAX_TRIALS 500\nHEAD_TOLERANCE 1e-10\nTHREADS 1\n"
      << "NODE_CONTINUITY " << continuity << "\n"
      << "[JUNCTIONS]\nJ1 3 10 0 0 0\nJ2 2 10 0 0 0\nJ3 1 10 0 0 0\n"
      << "[OUTFALLS]\nO1 0 FREE NO\n"
      << "[CONDUITS]\nC1 J1 J2 200 0.013 0 0 0\nC2 J2 J3 200 0.013 0 0 0\n"
      << "C3 J3 O1 200 0.013 0 0 0\n"
      << "[XSECTIONS]\nC1 CIRCULAR 2 0 0 0\nC2 CIRCULAR 2 0 0 0\nC3 CIRCULAR 2 0 0 0\n"
      << "[INFLOWS]\nJ1 FLOW ramp FLOW 1.0 1.0\n"
      << "[TIMESERIES]\nramp 0:00 0\nramp 0:30 8\nramp 1:00 8\n"
      << "[REPORT]\nINPUT NO\n";
    return f.str();
}

struct Trace {
    std::vector<double> depth; ///< J1, J2, J3 depth after every routing step (ft)
    long steps = 0;
    long non_converged = 0;
    double max_depth = 0.0;
};

/**
 * @brief Run the fixture and record the three junction depths after every routing step.
 *
 * @param[in] continuity "EXPLICIT" or "SEMI_IMPLICIT".
 * @return Depth trace and convergence counts.
 */
Trace run(const std::string& continuity) {
    Trace t;
    std::filesystem::create_directories(out);
    const auto path = (out / (continuity + ".inp")).string();
    std::ofstream(path) << deck(continuity);
    openswmm::SWMMEngine engine;
    EXPECT_EQ(engine.open(path.c_str(), (path + ".rpt").c_str(), ""), 0);
    EXPECT_EQ(engine.initialize(), 0);
    EXPECT_EQ(engine.start(0), 0);
    const auto& ctx = engine.context();
    double elapsed = 0.0;
    do {
        EXPECT_EQ(engine.step(&elapsed), 0);
        for (std::size_t i = 0; i < 3; ++i) {
            t.depth.push_back(ctx.nodes.depth[i]);
            t.max_depth = std::max(t.max_depth, ctx.nodes.depth[i]);
        }
        ++t.steps;
    } while (elapsed > 0.0);
    t.non_converged = ctx.routing_stats.n_non_converged;
    EXPECT_EQ(engine.end(), 0);
    return t;
}

TEST(SemiImplicitContinuity, ConvergedDepthsMatchExplicitOnFreeSurface) {
    const Trace ex = run("EXPLICIT");
    const Trace si = run("SEMI_IMPLICIT");

    // The fixture does what it claims: both runs converge on every step, the pipes carry
    // water, and nothing reaches the 2 ft crown.
    EXPECT_EQ(ex.non_converged, 0);
    EXPECT_EQ(si.non_converged, 0);
    ASSERT_EQ(ex.steps, si.steps);
    ASSERT_EQ(ex.depth.size(), si.depth.size());
    EXPECT_GT(ex.max_depth, 0.5);
    EXPECT_LT(ex.max_depth, 1.9);

    double worst = 0.0;
    for (std::size_t i = 0; i < ex.depth.size(); ++i)
        worst = std::max(worst, std::fabs(ex.depth[i] - si.depth[i]));
    // Same equation, two iteration paths, both converged to 1e-10 ft per step. The
    // double-counted form differs by hundredths of a foot on this fixture.
    EXPECT_LT(worst, 1e-6);
}

/**
 * @brief Run the chain with its inflow above pipe capacity, so the junctions surcharge.
 *
 * @param[in] continuity "EXPLICIT" or "SEMI_IMPLICIT".
 * @param[out] error Routing continuity error (fraction) at the end of the run.
 * @param[out] held Summed junction held surcharge water at the end of the run (ft3).
 * @param[out] volume Summed junction volume, legacy convention, at the end of the run (ft3).
 * @param[out] surcharged Junctions above their crown at the end of the run.
 */
void runSurcharged(const std::string& continuity, double& error, double& held, double& volume,
                   int& surcharged) {
    std::filesystem::create_directories(out);
    std::string text = deck(continuity);
    for (const auto& [from, to] : {std::pair<std::string, std::string>{
                                       "ramp 0:30 8\nramp 1:00 8", "ramp 0:30 30\nramp 1:00 30"},
                                   {"J1 3 10 0 0 0\nJ2 2 10 0 0 0\nJ3 1 10 0 0 0",
                                    "J1 3 20 0 0 0\nJ2 2 20 0 0 0\nJ3 1 20 0 0 0"}}) {
        const auto at = text.find(from);
        ASSERT_NE(at, std::string::npos) << from;
        text.replace(at, from.size(), to);
    }
    const auto path = (out / ("surcharged_" + continuity + ".inp")).string();
    std::ofstream(path) << text;
    openswmm::SWMMEngine engine;
    ASSERT_EQ(engine.open(path.c_str(), (path + ".rpt").c_str(), ""), 0);
    ASSERT_EQ(engine.initialize(), 0);
    ASSERT_EQ(engine.start(0), 0);
    const auto& ctx = engine.context();
    double elapsed = 0.0;
    do
        ASSERT_EQ(engine.step(&elapsed), 0);
    while (elapsed > 0.0);
    held = volume = 0.0;
    surcharged = 0;
    for (std::size_t i = 0; i < 3; ++i) {
        held += ctx.nodes.held_volume[i];
        volume += ctx.nodes.volume[i];
        surcharged += ctx.nodes.depth[i] + ctx.nodes.invert_elev[i] > ctx.nodes.crown_elev[i];
    }
    ASSERT_EQ(engine.end(), 0);
    error = ctx.mass_balance.routing_error();
}

// SEMI_IMPLICIT stores water above a surcharged junction's crown over the conduits' crown-cutoff
// surface area (Eq. 3-45). The junction books it beside its legacy volume (NodeData::held_volume);
// without that the continuity table lost it, and the routing continuity error read the held water
// as a loss until it drained.
TEST(SemiImplicitContinuity, SurchargedJunctionBooksTheWaterItHolds) {
    double ex_error = 0.0, si_error = 0.0, ex_held = 0.0, si_held = 0.0, ex_volume = 0.0,
           si_volume = 0.0;
    int ex_surcharged = 0, si_surcharged = 0;
    ASSERT_NO_FATAL_FAILURE(runSurcharged("EXPLICIT", ex_error, ex_held, ex_volume, ex_surcharged));
    ASSERT_NO_FATAL_FAILURE(
        runSurcharged("SEMI_IMPLICIT", si_error, si_held, si_volume, si_surcharged));
    ASSERT_GT(ex_surcharged, 0) << "nothing surcharged; deck defect";
    ASSERT_GT(si_surcharged, 0) << "nothing surcharged; deck defect";
    EXPECT_EQ(ex_held, 0.0) << "an EXPLICIT junction holds no surcharge water";
    // The volume hydraulic readers see keeps the SWMM 5 convention under both options.
    EXPECT_EQ(ex_volume, 0.0);
    EXPECT_EQ(si_volume, 0.0);
    EXPECT_GT(si_held, 0.0) << "the surcharged junctions hold no water";
    // Here the held water is about 2 % of the inflow (1686 ft3 at the end); unbooked it put the
    // SEMI_IMPLICIT continuity that far from the EXPLICIT run's (-0.35 %).
    EXPECT_NEAR(si_error, ex_error, 1e-3)
        << "SEMI_IMPLICIT continuity " << si_error * 100 << " % vs EXPLICIT " << ex_error * 100
        << " %; held " << si_held << " ft3";
}

/**
 * @brief Build a one-hour fixture whose first junction ponds: a 40 cfs pulse into 2 ft pipes.
 *
 * J1 has a 4 ft rim over a 2 ft crown and a 2000 ft2 ponded area under ALLOW_PONDING. The pulse
 * (0 to 40 cfs over one minute, held 19 minutes, then cut) lifts J1 from its free surface past
 * its rim within a routing step or two and later lets the pond drain back below the rim. Trials
 * and tolerance are the engine defaults a model carries (20, 0.005 ft).
 *
 * @param[in] continuity "EXPLICIT" or "SEMI_IMPLICIT".
 * @return Deck text.
 */
std::string pondDeck(const std::string& continuity) {
    std::ostringstream f;
    f << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING DYNWAVE\nLINK_OFFSETS DEPTH\nALLOW_PONDING YES\n"
      << "START_DATE 01/01/2026\nEND_DATE 01/01/2026\nEND_TIME 01:00:00\n"
      << "REPORT_STEP 00:05:00\nROUTING_STEP 10\nVARIABLE_STEP 0\nLENGTHENING_STEP 0\n"
      << "INERTIAL_DAMPING PARTIAL\nNORMAL_FLOW_LIMITED BOTH\nTHREADS 1\n"
      << "NODE_CONTINUITY " << continuity << "\n"
      << "[JUNCTIONS]\nJ1 3 4 0 0 2000\nJ2 2 4 0 0 2000\nJ3 1 4 0 0 2000\n"
      << "[OUTFALLS]\nO1 0 FREE NO\n"
      << "[CONDUITS]\nC1 J1 J2 200 0.013 0 0 0\nC2 J2 J3 200 0.013 0 0 0\n"
      << "C3 J3 O1 200 0.013 0 0 0\n"
      << "[XSECTIONS]\nC1 CIRCULAR 2 0 0 0\nC2 CIRCULAR 2 0 0 0\nC3 CIRCULAR 2 0 0 0\n"
      << "[INFLOWS]\nJ1 FLOW pulse FLOW 1.0 1.0\n"
      << "[TIMESERIES]\npulse 0:10 0\npulse 0:11 40\npulse 0:30 40\npulse 0:31 0\npulse 1:00 0\n"
      << "[REPORT]\nINPUT NO\n";
    return f.str();
}

struct PondTrace {
    double worst_excess = 0.0;  ///< max over steps of (depth - rim) - volume / ponded area (ft)
    double max_above_rim = 0.0; ///< max depth above the rim (ft)
    int steps_above_rim = 0;    ///< routing steps J1 ended above its rim
    int steps_below_after = 0;  ///< steps J1 ended at or below its rim after having ponded
    double error = 0.0;         ///< routing continuity error (fraction)
};

/**
 * @brief Run the ponding fixture and check J1's head against its booked pond after every step.
 *
 * A junction above its rim holds its water on the ponded area (legacy max(oldVolume + dV,
 * fullVolume) with fullVolume 0), so its depth above the rim can exceed volume / ponded area only
 * by the step it just took. An excess of feet means the head was extrapolated over the area the
 * node had below its rim and the pond the ledger booked is not the one the head describes.
 *
 * @param[in] continuity "EXPLICIT" or "SEMI_IMPLICIT".
 * @return The trace.
 */
PondTrace runPonding(const std::string& continuity) {
    PondTrace t;
    std::filesystem::create_directories(out);
    const auto path = (out / ("ponding_" + continuity + ".inp")).string();
    std::ofstream(path) << pondDeck(continuity);
    openswmm::SWMMEngine engine;
    EXPECT_EQ(engine.open(path.c_str(), (path + ".rpt").c_str(), ""), 0);
    EXPECT_EQ(engine.initialize(), 0);
    EXPECT_EQ(engine.start(0), 0);
    const auto& ctx = engine.context();
    const double rim = ctx.nodes.full_depth[0];
    const double area = ctx.nodes.ponded_area[0];
    EXPECT_GT(area, 0.0);
    double elapsed = 0.0;
    bool ponded = false;
    do {
        EXPECT_EQ(engine.step(&elapsed), 0);
        const double above = ctx.nodes.depth[0] - rim;
        if (above > 0.0) {
            ponded = true;
            ++t.steps_above_rim;
            t.max_above_rim = std::max(t.max_above_rim, above);
            t.worst_excess = std::max(t.worst_excess, above - ctx.nodes.volume[0] / area);
        } else if (ponded) {
            ++t.steps_below_after;
        }
    } while (elapsed > 0.0);
    EXPECT_EQ(engine.end(), 0);
    t.error = ctx.mass_balance.routing_error();
    return t;
}

// A pondable junction that reaches its rim within a step was extrapolated over the area it had
// below the rim (the links' ends, MIN_SURFAREA, a TPA slot), not over its pond: the head landed
// feet above the rim while the commit booked only the step's net inflow as pond volume. From
// there the links (and a 2D coupling spill) drained a head the ledger had never filled, and the
// pond's volume floor made the water: on the Bellinge x30 storm a trunk manhole went from 3.2 m
// below its rim to 2.6 m above in one 10 s step and then fed the mesh 4.5 m3/s for six minutes
// from an empty node (-43 % routing continuity). Legacy's surcharge branch caps a newly ponded
// node at its rim; the unified SEMI_IMPLICIT update now does the same.
TEST(SemiImplicitContinuity, PondableJunctionReachingItsRimKeepsItsHeadOnItsPond) {
    const PondTrace si = runPonding("SEMI_IMPLICIT");
    ASSERT_GT(si.steps_above_rim, 10) << "J1 never ponded; deck defect";
    ASSERT_GT(si.steps_below_after, 10) << "J1 never drained back; deck defect";
    EXPECT_GT(si.max_above_rim, 0.5) << "the pond stayed shallow; the crossing is not exercised";
    // One step's inflow over the pond: 40 cfs * 10 s / 2000 ft2 = 0.2 ft.
    EXPECT_LT(si.worst_excess, 0.25)
        << "J1's head stood " << si.worst_excess << " ft above the pond its volume describes";
    EXPECT_LT(std::fabs(si.error), 0.01)
        << "SEMI_IMPLICIT routing continuity " << si.error * 100 << " %";
    // EXPLICIT takes legacy's surcharge branch to the rim and is bit-identical to SWMM 5.
    const PondTrace ex = runPonding("EXPLICIT");
    EXPECT_LT(std::fabs(ex.error), 0.01)
        << "EXPLICIT routing continuity " << ex.error * 100 << " %";
}

} // namespace

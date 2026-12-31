/**
 * @file      test_massbalance.cpp
 * @brief     Deterministic continuity-fixture tests for the public mass-balance API.
 *
 * @details These tests exercise the C API accessors against a fresh engine
 *          context populated with known bookkeeping totals. They provide a
 *          closed-system verification surface for runoff, routing, and quality
 *          continuity without depending on a full simulation.
 *
 *          Also contains end-to-end forced-lateral-inflow continuity tests
 *          (issue #113): model inputs/outputs land under ./massbalance_out/
 *          (working dir is tests/unit/engine/data) for review — no temp
 *          files (project convention, CLAUDE.md §4.1).
 *
 * @see include/openswmm/engine/openswmm_massbalance.h
 * @see src/engine/core/openswmm_massbalance_impl.cpp
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <cstdlib>
#include <sstream>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_forcing.h>
#include <openswmm/engine/openswmm_massbalance.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_nodes.h>
#include <openswmm/legacy/engine/openswmm_solver.h> // swmm_run: legacy SWMM 5.3

#include "core/SWMMEngine.hpp"

namespace {

/**
 * @brief Borrow the concrete engine behind an opaque test handle.
 *
 * Performs an unchecked static_cast/dereference; does not transfer ownership, retain the handle or
 * validate lifecycle.
 *
 * @param[in] engine Live non-null handle produced by the new engine; must actually reference
 *     SWMMEngine.
 * @return Mutable engine reference, valid only while the caller keeps the handle alive.
 */
static openswmm::SWMMEngine& as_cpp_engine(SWMM_Engine engine) {
    return *static_cast<openswmm::SWMMEngine*>(engine);
}

class MassBalanceApiTest : public ::testing::Test {
protected:
    /**
     * @brief Allocate the per-test engine handle and assert allocation succeeded.
     *
     * Leaves the handle unopen for API-default/lifecycle tests; fixture teardown owns destruction.
     */
    void SetUp() override {
        engine_ = swmm_engine_create();
        ASSERT_NE(engine_, nullptr);
    }

    /**
     * @brief Destroy the per-test handle when present and clear the fixture slot.
     *
     * Engine destruction supplies remaining model cleanup; safe after an earlier setup assertion left a
     * null handle.
     */
    void TearDown() override {
        if (engine_ != nullptr) {
            swmm_engine_destroy(engine_);
            engine_ = nullptr;
        }
    }

    /**
     * @brief Borrow the fixture engine internal mass-balance accumulators.
     *
     * Requires a live concrete fixture handle; performs no lifecycle checks.
     * @return Mutable context-owned ledger reference, invalidated by handle destruction or context
     *     replacement.
     */
    openswmm::SimulationContext::MassBalance& mb() {
        return as_cpp_engine(engine_).context().mass_balance;
    }

    SWMM_Engine engine_ = nullptr;
};

} // namespace

TEST_F(MassBalanceApiTest, RunoffClosedSystemReportsZeroError) {
    auto& mass_balance = mb();
    mass_balance.runoff_rainfall = 100.0;
    mass_balance.runoff_init_store = 20.0;
    mass_balance.runoff_evap = 10.0;
    mass_balance.runoff_infil = 15.0;
    mass_balance.runoff_runoff = 70.0;
    mass_balance.runoff_final_store = 25.0;

    double error = -1.0;
    ASSERT_EQ(swmm_get_runoff_continuity_error(engine_, &error), SWMM_OK);
    EXPECT_NEAR(error, 0.0, 1e-12);
}

TEST_F(MassBalanceApiTest, RoutingClosedSystemReportsZeroError) {
    auto& mass_balance = mb();
    mass_balance.routing_dry_weather = 20.0;
    mass_balance.routing_wet_weather = 30.0;
    mass_balance.routing_gw_inflow = 10.0;
    mass_balance.routing_rdii = 5.0;
    mass_balance.routing_external = 15.0;
    mass_balance.routing_init_storage = 20.0;

    mass_balance.routing_flooding = 8.0;
    mass_balance.routing_outflow = 60.0;
    mass_balance.routing_evap_loss = 4.0;
    mass_balance.routing_seep_loss = 3.0;
    mass_balance.routing_final_storage = 25.0;

    double error = -1.0;
    ASSERT_EQ(swmm_get_routing_continuity_error(engine_, &error), SWMM_OK);
    EXPECT_NEAR(error, 0.0, 1e-12);
}

TEST_F(MassBalanceApiTest, QualityClosedSystemReportsZeroError) {
    auto& mass_balance = mb();
    mass_balance.resize_quality(1);
    mass_balance.qual_routing_gw_in[0] = 10.0;
    mass_balance.qual_routing_ex_in[0] = 30.0;
    mass_balance.qual_routing_wet[0] = 40.0;
    mass_balance.qual_routing_ii_in[0] = 20.0;
    mass_balance.qual_routing_init[0] = 5.0;

    mass_balance.qual_routing_outflow[0] = 58.0;
    mass_balance.qual_routing_seep[0] = 12.0;
    mass_balance.qual_routing_flood[0] = 20.0;
    mass_balance.qual_routing_reacted[0] = 10.0;
    mass_balance.qual_routing_final[0] = 5.0;

    double error = -1.0;
    ASSERT_EQ(swmm_get_quality_continuity_error(engine_, 0, &error), SWMM_OK);
    EXPECT_NEAR(error, 0.0, 1e-12);
}

TEST_F(MassBalanceApiTest, RunoffKnownImbalanceMatchesExpected) {
    auto& mass_balance = mb();
    mass_balance.runoff_rainfall = 100.0;
    mass_balance.runoff_init_store = 20.0;
    mass_balance.runoff_evap = 10.0;
    mass_balance.runoff_infil = 20.0;
    mass_balance.runoff_runoff = 70.0;
    mass_balance.runoff_final_store = 15.0;

    const double expected = 5.0 / 120.0;
    double error = -1.0;
    ASSERT_EQ(swmm_get_runoff_continuity_error(engine_, &error), SWMM_OK);
    EXPECT_NEAR(error, expected, 1e-12);
}

TEST_F(MassBalanceApiTest, RoutingKnownImbalanceMatchesExpected) {
    auto& mass_balance = mb();
    mass_balance.routing_dry_weather = 20.0;
    mass_balance.routing_wet_weather = 30.0;
    mass_balance.routing_gw_inflow = 10.0;
    mass_balance.routing_rdii = 5.0;
    mass_balance.routing_external = 15.0;
    mass_balance.routing_init_storage = 20.0;

    mass_balance.routing_flooding = 8.0;
    mass_balance.routing_outflow = 60.0;
    mass_balance.routing_evap_loss = 4.0;
    mass_balance.routing_seep_loss = 3.0;
    mass_balance.routing_final_storage = 20.0;

    const double expected = 5.0 / 100.0;
    double error = -1.0;
    ASSERT_EQ(swmm_get_routing_continuity_error(engine_, &error), SWMM_OK);
    EXPECT_NEAR(error, expected, 1e-12);
}

TEST_F(MassBalanceApiTest, QualityKnownImbalanceMatchesExpected) {
    auto& mass_balance = mb();
    mass_balance.resize_quality(1);
    mass_balance.qual_routing_gw_in[0] = 10.0;
    mass_balance.qual_routing_ex_in[0] = 30.0;
    mass_balance.qual_routing_wet[0] = 40.0;
    mass_balance.qual_routing_ii_in[0] = 20.0;
    mass_balance.qual_routing_init[0] = 5.0;

    mass_balance.qual_routing_outflow[0] = 56.0;
    mass_balance.qual_routing_seep[0] = 12.0;
    mass_balance.qual_routing_flood[0] = 20.0;
    mass_balance.qual_routing_reacted[0] = 10.0;
    mass_balance.qual_routing_final[0] = 5.0;

    // The denominator is total inflow INCLUDING initial storage, and the
    // outflow side includes final storage -- legacy massbal.c:888-898, and
    // what runoff_error() and routing_error() have always done here
    // (SimulationContext.hpp:1178, 1190). This expectation used to read
    // 2.0/100.0, which divided by inflow alone while still subtracting final
    // storage in the numerator: the one continuity error of the three that
    // did not follow its siblings or legacy. The 2026-08-23 three-branch fix
    // brought it into line and this number moved with it.
    //   in  = 10 + 30 + 40 + 20 + 5(init) = 105
    //   out = 56 + 12 + 20 + 10 + 5(final) = 103
    const double expected = 2.0 / 105.0;
    double error = -1.0;
    ASSERT_EQ(swmm_get_quality_continuity_error(engine_, 0, &error), SWMM_OK);
    EXPECT_NEAR(error, expected, 1e-12);
}

TEST_F(MassBalanceApiTest, QualityZeroFluxStillReportsZero) {
    auto& mass_balance = mb();
    mass_balance.resize_quality(2);

    double error = -1.0;
    ASSERT_EQ(swmm_get_quality_continuity_error(engine_, 1, &error), SWMM_OK);
    EXPECT_NEAR(error, 0.0, 1e-12);
}
// ============================================================================
// End-to-end forced lateral inflow continuity — issue #113.
//
// Inflow injected via swmm_node_set_lateral_inflow (or a ForcingData lateral
// forcing) is routed and discharged, so it must be booked as external inflow
// (legacy: apiExtInflow → EXTERNAL_INFLOW) for routing continuity to close.
// ForcingData lateral forcings are per-step overlays on the persistent
// runtime-API value: RESET lasts exactly one step, PERSIST+ADD contributes a
// steady (non-compounding) rate, and neither mutates user_lat_flow.
// ============================================================================

namespace {

const char* kForcedOutDir = "massbalance_out";

/**
 * @brief Create the massbalance_out directory and construct an artifact filename.
 *
 * Creates directories with the throwing filesystem overload. Names are reused by matching tests and
 * are not sanitized or made unique.
 *
 * @param[in] name Relative artifact filename appended to the fixed directory.
 * @return Owned relative artifact path.
 */
std::string forcedOutPath(const std::string& name) {
    std::filesystem::create_directories(kForcedOutDir);
    return (std::filesystem::path(kForcedOutDir) / name).string();
}

// J_IN (invert 10) → 200 ft of 1-ft circular pipe → free outfall O_OUT
// (invert 8). No DWF, runoff, or [INFLOWS]: the ONLY inflow is the runtime
// forced lateral inflow, so SWMM_ROUTING_EXTERNAL isolates its booking.
const char* kForcedInp = "[OPTIONS]\n"
                         "FLOW_UNITS           CFS\n"
                         "FLOW_ROUTING         DYNWAVE\n"
                         "START_DATE           01/01/2026\n"
                         "START_TIME           00:00:00\n"
                         "END_DATE             01/01/2026\n"
                         "END_TIME             00:10:00\n"
                         "REPORT_STEP          00:01:00\n"
                         "ROUTING_STEP         1\n"
                         "ALLOW_PONDING        NO\n"
                         "\n"
                         "[JUNCTIONS]\n"
                         ";;Name  Elev  MaxDepth\n"
                         "J_IN    10.0  5.0\n"
                         "\n"
                         "[OUTFALLS]\n"
                         ";;Name  Elev  Type  Gated\n"
                         "O_OUT   8.0   FREE  NO\n"
                         "\n"
                         "[CONDUITS]\n"
                         ";;Name    From   To     Length  N      Z1  Z2\n"
                         "C_MAIN    J_IN   O_OUT  200.0   0.013  0   0\n"
                         "\n"
                         "[XSECTIONS]\n"
                         ";;Link    Shape     G1   G2  G3  G4  Barrels\n"
                         "C_MAIN    CIRCULAR  1.0  0   0   0   1\n"
                         "\n"
                         "[COORDINATES]\n"
                         ";;Node  X    Y\n"
                         "J_IN    0.0    0.0\n"
                         "O_OUT   200.0  0.0\n";

class ForcedInflowMassBalanceTest : public ::testing::Test {
protected:
    /**
     * @brief Close/destroy the forced-inflow fixture handle and reset its slot.
     *
     * Checks for null before cleanup; close status is ignored. Releases a partially opened model after
     * an earlier fatal assertion.
     */
    void TearDown() override {
        if (engine_ != nullptr) {
            swmm_engine_close(engine_);
            swmm_engine_destroy(engine_);
            engine_ = nullptr;
        }
    }

    /**
     * @brief Write, open, initialize and start the forced-inflow model fixture.
     *
     * Overwrites the fixed deck, allocates its owned fixture handle and asserts lifecycle success, then
     * resolves J_IN into node_. Starts with binary saving disabled. Fatal assertions return from this
     * helper; TearDown later releases the stored handle. File write/close outcomes are not checked.
     *
     * @param[in] base Artifact basename under massbalance_out for .inp/.rpt/.out files.
     */
    void openModel(const std::string& base) {
        const std::string inp = forcedOutPath(base + ".inp");
        std::ofstream(inp) << kForcedInp;
        engine_ = swmm_engine_create();
        ASSERT_NE(engine_, nullptr);
        ASSERT_EQ(swmm_engine_open(engine_, inp.c_str(), forcedOutPath(base + ".rpt").c_str(),
                                   forcedOutPath(base + ".out").c_str(), nullptr),
                  0)
            << swmm_get_last_error_msg(engine_);
        ASSERT_EQ(swmm_engine_initialize(engine_), 0) << swmm_get_last_error_msg(engine_);
        ASSERT_EQ(swmm_engine_start(engine_, 0), 0) << swmm_get_last_error_msg(engine_);
        node_ = swmm_node_index(engine_, "J_IN");
        ASSERT_GE(node_, 0);
    }

    /**
     * @brief Advance one forced-inflow fixture step and assert the engine status.
     *
     * Requires openModel to have started a live engine. Updates elapsed_ in days; this helper neither
     * loops to completion nor checks for positive elapsed time.
     */
    void step() {
        ASSERT_EQ(swmm_engine_step(engine_, &elapsed_), 0) << swmm_get_last_error_msg(engine_);
    }

    /**
     * @brief Read a routing-continuity ledger term from the active fixture.
     *
     * Records a nonfatal EXPECT_EQ on status and continues; does not finalize/recompute the model
     * itself.
     *
     * @param[in] component SWMM_ROUTING_* component accepted by swmm_get_routing_total.
     * @return Requested ledger volume in ft3, or the initialized -1 sentinel if the API fails without
     *     writing it.
     */
    double routingTotal(int component) {
        double v = -1.0;
        EXPECT_EQ(swmm_get_routing_total(engine_, component, &v), SWMM_OK);
        return v;
    }

    /**
     * @brief Read the forced node current lateral inflow.
     *
     * Records API status with a nonfatal expectation; requires a valid node_ resolved by openModel.
     * @return J_IN lateral inflow in cfs, or the initialized -1 sentinel if the API fails without
     *     writing it.
     */
    double lateralInflow() {
        double q = -1.0;
        EXPECT_EQ(swmm_node_get_lateral_inflow(engine_, node_, &q), SWMM_OK);
        return q;
    }

    SWMM_Engine engine_ = nullptr;
    int node_ = -1;
    double elapsed_ = 0.0;
};

} // namespace

// Issue #113 regression: 1 cfs injected via the runtime API for the whole
// 600 s run is fully discharged out the outfall. The injected volume must
// appear under SWMM_ROUTING_EXTERNAL (with SWMM_ROUTING_FORCING_INFLOW as
// its subset diagnostic) and continuity must close. Before the fix the
// volume was only in total_out and the error grew unboundedly negative
// (≈ -4e3 on this fixture).
TEST_F(ForcedInflowMassBalanceTest, ApiForcedInflowBooksAsExternalAndCloses) {
    openModel("api_forced_inflow");
    ASSERT_EQ(swmm_node_set_lateral_inflow(engine_, node_, 1.0), SWMM_OK);

    int guard = 0;
    do {
        step();
    } while (elapsed_ > 0.0 && ++guard < 100000);
    ASSERT_EQ(swmm_engine_end(engine_), 0) << swmm_get_last_error_msg(engine_);

    const double forcing = routingTotal(SWMM_ROUTING_FORCING_INFLOW);
    const double external = routingTotal(SWMM_ROUTING_EXTERNAL);

    EXPECT_NEAR(forcing, 600.0, 6.0);               // 1 cfs × 600 s, ft3
    EXPECT_NEAR(external, forcing, 1e-9 * forcing); // subset == whole here

    // Residual ≈ -0.044 is this fixture's inherent dynwave filling-transient
    // error — a DWF-driven run of the identical model reports exactly the
    // same value, so the forced-inflow booking adds no error of its own.
    double error = -1.0;
    ASSERT_EQ(swmm_get_routing_continuity_error(engine_, &error), SWMM_OK);
    EXPECT_NEAR(error, 0.0, 0.05);
}

// A RESET (transient) ADD forcing overlays exactly one routing step and
// never mutates the persistent runtime-API value.
TEST_F(ForcedInflowMassBalanceTest, TransientAddForcingLastsExactlyOneStep) {
    openModel("transient_add_forcing");
    ASSERT_EQ(swmm_node_set_lateral_inflow(engine_, node_, 1.0), SWMM_OK);
    step(); // baseline: API value only
    EXPECT_NEAR(lateralInflow(), 1.0, 1e-9);

    ASSERT_EQ(
        swmm_forcing_node_lat_inflow(engine_, node_, 2.0, SWMM_FORCING_ADD, SWMM_FORCING_RESET),
        SWMM_OK);
    step(); // overlay active this step
    EXPECT_NEAR(lateralInflow(), 3.0, 1e-9);

    const double forcing_after_overlay = routingTotal(SWMM_ROUTING_FORCING_INFLOW);

    step();                                  // transient expired
    EXPECT_NEAR(lateralInflow(), 1.0, 1e-9); // API value survives

    // Cumulative forcing volume grows only by the API rate once the
    // transient is gone (the pre-fix += path kept the extra 2 cfs forever).
    const double dt_growth = routingTotal(SWMM_ROUTING_FORCING_INFLOW) - forcing_after_overlay;
    EXPECT_NEAR(dt_growth, 1.0, 1e-6); // 1 cfs × 1 s routing step

    ASSERT_EQ(swmm_engine_end(engine_), 0);
}

// A PERSIST ADD forcing contributes a steady rate every step — it must not
// compound (the pre-fix += path yielded 2, 4, 6, ... cfs on successive
// steps and quadratic cumulative volume).
TEST_F(ForcedInflowMassBalanceTest, PersistentAddForcingDoesNotCompound) {
    openModel("persistent_add_forcing");
    ASSERT_EQ(
        swmm_forcing_node_lat_inflow(engine_, node_, 2.0, SWMM_FORCING_ADD, SWMM_FORCING_PERSIST),
        SWMM_OK);

    for (int i = 0; i < 5; ++i)
        step();
    EXPECT_NEAR(lateralInflow(), 2.0, 1e-9); // steady, not 10.0

    // Equal step windows must accrue equal forcing volume (the first routing
    // step can be shorter than ROUTING_STEP, so windows start after step 5).
    // The pre-fix += path compounded the rate: window 2 would accrue ≈ 1.6×
    // window 1 here.
    const double after5 = routingTotal(SWMM_ROUTING_FORCING_INFLOW);
    for (int i = 0; i < 5; ++i)
        step();
    const double after10 = routingTotal(SWMM_ROUTING_FORCING_INFLOW);
    for (int i = 0; i < 5; ++i)
        step();
    const double after15 = routingTotal(SWMM_ROUTING_FORCING_INFLOW);

    const double window1 = after10 - after5;
    const double window2 = after15 - after10;
    EXPECT_GT(window1, 0.0);
    EXPECT_NEAR(window2, window1, 1e-6 * window1);

    ASSERT_EQ(swmm_engine_end(engine_), 0);
}

// ---------------------------------------------------------------------------
// Cascaded run-on must not be booked as a system output.
//
// Found 2026-08-22 by tests/parity/transport/age_legacy.inp on its FIRST run,
// the first corpus deck ever to route a subcatchment onto another
// subcatchment: runoff continuity read -23.667 % against legacy 5.x's
// -0.271 % on the same hydrology, precipitation and infiltration agreeing to
// the digit and only Surface Runoff differing -- by exactly the donor's own
// 1.628 in. S1's water was counted once when S1 shed it and again when S2
// discharged it.
//
// Legacy guards it at subcatch.c:761-765 (`outNode == -1 && outSubcatch !=
// subcatchIndex` zeroes vOutflow before massbal_updateRunoffTotals).
//
// This gate is deliberately a CASCADE-vs-DIRECT comparison rather than an
// absolute number. An absolute expectation would pin whatever this build
// produces; the invariant is that moving a subcatchment's outlet from a node
// to a peer must REMOVE its contribution from the runoff ledger and change
// nothing else about the water.
namespace {

const char* kCascadeOptions =
    "[OPTIONS]\n"
    "FLOW_UNITS           CFS\n"
    "FLOW_ROUTING         KINWAVE\n"
    "INFILTRATION         HORTON\n"
    "START_DATE           01/01/2026\n"
    "START_TIME           00:00:00\n"
    "END_DATE             01/01/2026\n"
    "END_TIME             06:00:00\n"
    "WET_STEP             00:15:00\n"
    "DRY_STEP             00:15:00\n"
    "ROUTING_STEP         60\n"
    "REPORT_STEP          00:15:00\n"
    "ALLOW_PONDING        NO\n"
    // Antecedent dry days, so the land use has buildup on the ground when
    // the rain starts. Legacy accumulates buildup ONLY while a subcatchment
    // is dry (runoff.c:280), and this deck rains from t=0, so without a dry
    // period there is nothing to wash off and the fixture measures nothing.
    "DRY_DAYS             5\n"
    "\n"
    "[EVAPORATION]\n"
    "CONSTANT             0.0\n"
    "DRY_ONLY             NO\n"
    "\n"
    "[RAINGAGES]\n"
    "RG1     INTENSITY  1:00  1.0  TIMESERIES rain_ts\n"
    "\n"
    "[TIMESERIES]\n"
    "rain_ts  01/01/2026 00:00  0.50\n"
    "rain_ts  01/01/2026 01:00  0.50\n"
    "rain_ts  01/01/2026 02:00  0.00\n"
    "rain_ts  01/01/2026 06:00  0.00\n"
    "\n";

const char* kCascadeTail = "\n[SUBAREAS]\n"
                           "SA      0.01  0.10  0.02  0.05  25  OUTLET\n"
                           "SB      0.01  0.10  0.05  0.10  25  OUTLET\n"
                           "\n[INFILTRATION]\n"
                           "SA      3.0  0.5  4  7  0\n"
                           "SB      3.0  0.5  4  7  0\n"
                           "\n[JUNCTIONS]\n"
                           "JN      10.0  10.0  0  0  0\n"
                           "\n[OUTFALLS]\n"
                           "OF      9.0   FREE  NO\n"
                           "\n[CONDUITS]\n"
                           "CN      JN    OF    400.0  0.013  0  0\n"
                           "\n[XSECTIONS]\n"
                           "CN      CIRCULAR  3.0  0  0  0  1\n"
                           "\n[COORDINATES]\n"
                           "JN      0.0    0.0\n"
                           "OF      400.0  0.0\n";

// `sa_outlet` is the only thing that differs between the two fixtures.
/**
 * @brief Build a two-subcatchment cascade fixture with selectable SA destination.
 *
 * No validation/escaping or file IO occurs; callers supply a single valid outlet token.
 *
 * @param[in] sa_outlet Non-null authored outlet token inserted directly into the SA row, normally
 *     SB or JN.
 * @return Owned deck text using common CFS options and fixed SA/SB geometries.
 */
std::string cascadeDeck(const char* sa_outlet) {
    return std::string(kCascadeOptions) +
           "[SUBCATCHMENTS]\n"
           ";;Name  Gage  Outlet  Area  %Imperv  Width  Slope  CurbLen\n"
           "SA      RG1   " +
           sa_outlet +
           "      5.0   70.0     500.0  1.0    0\n"
           "SB      RG1   JN      5.0   30.0     300.0  0.5    0\n" +
           kCascadeTail;
}

/**
 * @brief Run a cascade model and return its surface-runoff ledger volume.
 *
 * Writes the deck, owns a raw engine handle and records lifecycle statuses using nonfatal
 * expectations, stepping up to a 100000 guard without a distinct guard-failure assertion. Ends,
 * queries totals, closes/destroys on the normal path. Failed nonfatal setup does not prevent later
 * calls; requires the fixture model to be valid for meaningful results.
 *
 * @param[in] base Artifact basename under massbalance_out.
 * @param[in] sa_outlet Non-null authored SA outlet token for cascadeDeck.
 * @param[out] rainfall_out Optional writable total-rainfall volume slot in ft3; copied after end.
 * @return SWMM_RUNOFF_RUNOFF volume in ft3, or initialized -1 if its API read fails.
 */
double runOnceAndGetRunoffTotal(const std::string& base, const char* sa_outlet,
                                double* rainfall_out) {
    const std::string inp = forcedOutPath(base + ".inp");
    std::ofstream(inp) << cascadeDeck(sa_outlet);

    SWMM_Engine e = swmm_engine_create();
    EXPECT_NE(e, nullptr);
    EXPECT_EQ(swmm_engine_open(e, inp.c_str(), forcedOutPath(base + ".rpt").c_str(),
                               forcedOutPath(base + ".out").c_str(), nullptr),
              0)
        << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_initialize(e), 0) << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_start(e, 1), 0) << swmm_get_last_error_msg(e);
    double elapsed = 0.0;
    int guard = 0;
    do {
        EXPECT_EQ(swmm_engine_step(e, &elapsed), 0) << swmm_get_last_error_msg(e);
    } while (elapsed > 0.0 && ++guard < 100000);
    EXPECT_EQ(swmm_engine_end(e), 0) << swmm_get_last_error_msg(e);

    double runoff = -1.0, rain = -1.0;
    EXPECT_EQ(swmm_get_runoff_total(e, SWMM_RUNOFF_RUNOFF, &runoff), SWMM_OK);
    EXPECT_EQ(swmm_get_runoff_total(e, SWMM_RUNOFF_RAINFALL, &rain), SWMM_OK);
    if (rainfall_out != nullptr)
        *rainfall_out = rain;

    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return runoff;
}

} // namespace

namespace {

/// One 1 ha pervious subcatchment under 5 mm/day of evaporation: 10 mm of rain
/// over two hours, then three dry days while the pond drains by infiltration
/// (Green-Ampt) and evaporation together (#285).
const char* kDryingPondDeck = "[OPTIONS]\n"
                              "FLOW_UNITS LPS\n"
                              "INFILTRATION GREEN_AMPT\n"
                              "FLOW_ROUTING KINWAVE\n"
                              "START_DATE 06/01/2020\nSTART_TIME 00:00:00\n"
                              "REPORT_START_DATE 06/01/2020\nREPORT_START_TIME 00:00:00\n"
                              "END_DATE 06/04/2020\nEND_TIME 00:00:00\n"
                              "REPORT_STEP 00:15:00\nWET_STEP 00:05:00\nDRY_STEP 00:15:00\n"
                              "ROUTING_STEP 0:00:30\nALLOW_PONDING NO\n"
                              "[EVAPORATION]\nCONSTANT 5\nDRY_ONLY NO\n"
                              "[RAINGAGES]\nG1 VOLUME 1:00 1.0 TIMESERIES R1\n"
                              "[SUBCATCHMENTS]\nS1 G1 O1 1 0 100 0.5 0\n"
                              "[SUBAREAS]\nS1 0.01 0.2 1.5 10 25 OUTLET\n"
                              "[INFILTRATION]\nS1 90 1 0.3\n"
                              "[OUTFALLS]\nO1 0 FREE NO\n"
                              "[TIMESERIES]\nR1 06/01/2020 00:00 5\nR1 06/01/2020 01:00 5\n"
                              "R1 06/01/2020 02:00 0\n"
                              "[REPORT]\nINPUT NO\nCONTINUITY YES\n";

} // namespace

TEST(RunoffLedgerDryingPondTest, EvaporationAndInfiltrationDoNotChargeTheSameWater) {
    // Surface evaporation is limited to the ponded depth; infiltration then
    // capped itself at the rainfall plus the FULL ponded depth, so as the pond
    // drained the same last water was booked twice. EPA SWMM 5.2.4 and the
    // engine before #285 closed this deck at -0.52 % runoff continuity.
    const std::string inp = forcedOutPath("drying_pond_285.inp");
    std::ofstream(inp) << kDryingPondDeck;

    SWMM_Engine e = swmm_engine_create();
    ASSERT_NE(e, nullptr);
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), forcedOutPath("drying_pond_285.rpt").c_str(),
                               forcedOutPath("drying_pond_285.out").c_str(), nullptr),
              0)
        << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_initialize(e), 0) << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_start(e, 1), 0) << swmm_get_last_error_msg(e);
    double elapsed = 0.0;
    int guard = 0;
    do {
        ASSERT_EQ(swmm_engine_step(e, &elapsed), 0) << swmm_get_last_error_msg(e);
    } while (elapsed > 0.0 && ++guard < 100000);
    ASSERT_EQ(swmm_engine_end(e), 0) << swmm_get_last_error_msg(e);

    double error = 1.0, rain = 0.0, infil = 0.0, evap = 0.0;
    EXPECT_EQ(swmm_get_runoff_continuity_error(e, &error), SWMM_OK);
    EXPECT_EQ(swmm_get_runoff_total(e, SWMM_RUNOFF_RAINFALL, &rain), SWMM_OK);
    EXPECT_EQ(swmm_get_runoff_total(e, SWMM_RUNOFF_INFIL, &infil), SWMM_OK);
    EXPECT_EQ(swmm_get_runoff_total(e, SWMM_RUNOFF_EVAP, &evap), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    ASSERT_GT(rain, 0.0) << "the deck produced no rainfall at all";
    EXPECT_GT(infil, 0.0);
    EXPECT_GT(evap, 0.0);
    // Both losses act on the draining pond, and together they must not exceed
    // what fell: the ledger closes to the printed precision (fraction, not %).
    EXPECT_LT(std::fabs(error), 1.0e-4) << "runoff continuity error " << error * 100.0 << " %";
}

namespace {

/// One 10 ac pervious subcatchment over a thin aquifer (3 ft to the surface,
/// water table at 1.5 ft) under 0.5 in/day of evaporation and a lateral
/// groundwater flow to J1: sixty dry days at a 1 h dry step (#274).
const char* kThinAquiferDeck = "[OPTIONS]\n"
                               "FLOW_UNITS CFS\n"
                               "INFILTRATION HORTON\n"
                               "FLOW_ROUTING KINWAVE\n"
                               "LINK_OFFSETS DEPTH\n"
                               "MIN_SLOPE 0\n"
                               "ALLOW_PONDING NO\n"
                               "SKIP_STEADY_STATE NO\n"
                               "START_DATE 01/01/2020\n"
                               "START_TIME 00:00:00\n"
                               "REPORT_START_DATE 01/01/2020\n"
                               "REPORT_START_TIME 00:00:00\n"
                               "END_DATE 03/01/2020\n"
                               "END_TIME 00:00:00\n"
                               "SWEEP_START 01/01\n"
                               "SWEEP_END 12/31\n"
                               "DRY_DAYS 0\n"
                               "REPORT_STEP 01:00:00\n"
                               "WET_STEP 00:05:00\n"
                               "DRY_STEP 01:00:00\n"
                               "ROUTING_STEP 60\n"
                               "RULE_STEP 00:00:00\n"
                               "IGNORE_SNOWMELT YES\n"
                               "IGNORE_QUALITY YES\n"
                               "[EVAPORATION]\n"
                               "CONSTANT 0.5\n"
                               "DRY_ONLY NO\n"
                               "[RAINGAGES]\n"
                               "RG1 INTENSITY 1:00 1.0 TIMESERIES TS1\n"
                               "[SUBCATCHMENTS]\n"
                               "S1 RG1 J1 10 0 1000 0.5 0\n"
                               "[SUBAREAS]\n"
                               "S1 0.01 0.1 0.05 0.05 25 OUTLET\n"
                               "[INFILTRATION]\n"
                               "S1 3.0 0.5 4 7 0\n"
                               "[AQUIFERS]\n"
                               "A1 0.5 0.15 0.30 5.0 10 15 0.35 2.5 0.002 0 1.5 0.30\n"
                               "[GROUNDWATER]\n"
                               "S1 A1 J1 3 0.02 1.5 0 0 0 0 * * * *\n"
                               "[JUNCTIONS]\n"
                               "J1 0.5 10 0 0 0\n"
                               "[OUTFALLS]\n"
                               "O1 0 FREE NO\n"
                               "[CONDUITS]\n"
                               "C1 J1 O1 400 0.01 0 0 0\n"
                               "[XSECTIONS]\n"
                               "C1 CIRCULAR 1 0 0 0 1\n"
                               "[TIMESERIES]\n"
                               "TS1 01/01/2020 00:00 0.0\n"
                               "TS1 03/01/2020 00:00 0.0\n"
                               "[REPORT]\n"
                               "INPUT NO\n"
                               "CONTROLS NO\n"
                               "SUBCATCHMENTS ALL\n"
                               "NODES ALL\n"
                               "LINKS ALL\n";

/// The "Continuity Error (%)" line of the report's Groundwater Continuity block.
double groundwaterContinuityErrorPercent(const std::string& rpt_path) {
    std::ifstream in(rpt_path);
    std::string line;
    bool in_block = false;
    while (std::getline(in, line)) {
        if (line.find("Groundwater Continuity") != std::string::npos)
            in_block = true;
        if (in_block && line.find("Continuity Error") != std::string::npos) {
            return std::stod(line.substr(line.find_last_of(' ') + 1));
        }
    }
    return 1.0e9;
}

} // namespace

TEST(GroundwaterLedgerTest, BooksTheFluxesTheStepIntegrated) {
    // EPA SWMM 5.2.4 charged the groundwater ledger with the END-of-step
    // evaporation and deep-loss rates and the trapezoid of the old and new
    // lateral flow, not what the adaptive integration removed: this deck
    // closed at 0.107 % with a 1 h dry step (0.008 % at 1 min). The ledger
    // now books the integrals carried as passive ODE components.
    const std::string inp = forcedOutPath("thin_aquifer_274.inp");
    const std::string rpt = forcedOutPath("thin_aquifer_274.rpt");
    std::ofstream(inp) << kThinAquiferDeck;

    SWMM_Engine e = swmm_engine_create();
    ASSERT_NE(e, nullptr);
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(),
                               forcedOutPath("thin_aquifer_274.out").c_str(), nullptr),
              0)
        << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_initialize(e), 0) << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_start(e, 1), 0) << swmm_get_last_error_msg(e);
    double elapsed = 0.0;
    int guard = 0;
    do {
        ASSERT_EQ(swmm_engine_step(e, &elapsed), 0) << swmm_get_last_error_msg(e);
    } while (elapsed > 0.0 && ++guard < 100000);
    ASSERT_EQ(swmm_engine_end(e), 0) << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_report(e), 0) << swmm_get_last_error_msg(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    const double error_pct = groundwaterContinuityErrorPercent(rpt);
    ASSERT_LT(std::fabs(error_pct), 1.0e8) << "no Groundwater Continuity block in " << rpt;
    EXPECT_LT(std::fabs(error_pct), 0.02) << "groundwater continuity error " << error_pct << " %";
}

TEST(RunoffLedgerCascadeTest, RunOnIsNotBookedAsASystemOutput) {
    double rain_direct = -1.0, rain_cascade = -1.0;
    // SA -> JN: both subcatchments discharge to the drainage system.
    const double direct = runOnceAndGetRunoffTotal("cascade_direct", "JN", &rain_direct);
    // SA -> SB: SA's water reaches the system only via SB.
    const double cascade = runOnceAndGetRunoffTotal("cascade_runon", "SB", &rain_cascade);

    ASSERT_GT(direct, 0.0) << "the direct fixture produced no runoff at all — "
                              "the deck, not the ledger, is the problem";

    // Same rain on the same two subcatchments either way. If this moves, the
    // two fixtures differ by more than SA's outlet and nothing below counts.
    EXPECT_NEAR(rain_cascade, rain_direct, rain_direct * 1e-9)
        << "the outlet change altered PRECIPITATION, so the fixtures are not "
           "comparable";

    // The invariant. Cascading SA must remove SA's own shed volume from the
    // ledger — so the cascade total is strictly smaller. Before the fix the
    // two were EQUAL, because the ledger added every subcatchment
    // unconditionally.
    EXPECT_LT(cascade, direct) << "cascaded run-on is still being booked as a system output: "
                                  "direct="
                               << direct << " cascade=" << cascade;

    // And it must remove SA's contribution, not something else. SA is the
    // 70 %-impervious half, so the drop is a large fraction of the total —
    // a token difference would mean the guard fired on the wrong term.
    EXPECT_LT(cascade, direct * 0.75)
        << "the ledger dropped something, but far too little to be SA's "
           "runoff: direct="
        << direct << " cascade=" << cascade;
}

// ---------------------------------------------------------------------------
// A self-routed subcatchment must not feed its own runoff back to itself.
//
// Found 2026-08-22 while writing the falsifier fixture for the CASCADE gate
// above: `selfroute` booked 2.328 in against legacy 5.x's 0.417 -- 5.6x, with
// -265 % continuity -- while direct, 2-deep, 3-deep and all-direct cascades
// all agreed with legacy to the digit. The ledger guard added in 421e95c2 was
// correct and could not help: the divergence is one layer up, in assembleRunon,
// where the water genuinely recirculates.
//
// Legacy carries `!= subcatchIndex` in THREE places -- run-on distribution
// (subcatch.c:546-548), the ledger (763), and washoff (surfqual.c:363). 421e95c2
// matched only the second. That is lesson 142: porting one site is not porting
// the invariant.
//
// The gate compares SELF-ROUTED against DIRECT on two fixtures differing only
// in one outlet. A self-route is a no-op in legacy's model -- the subcatchment
// discharges to the system exactly as if the outlet named a node -- so the two
// must agree, and that equality is a far stronger statement than "smaller than
// the broken value".
TEST(RunoffLedgerCascadeTest, SelfRoutedSubcatchmentDoesNotRecirculate) {
    double rain_direct = -1.0, rain_self = -1.0;
    const double direct = runOnceAndGetRunoffTotal("selfroute_direct", "JN", &rain_direct);
    // SA -> SA. Legacy treats the self-reference as no outlet subcatchment at
    // all, so this must behave exactly like the line above.
    const double self = runOnceAndGetRunoffTotal("selfroute_self", "SA", &rain_self);

    ASSERT_GT(direct, 0.0) << "the direct fixture produced no runoff at all — "
                              "the deck, not the guard";
    EXPECT_NEAR(rain_self, rain_direct, rain_direct * 1e-9)
        << "the outlet change altered PRECIPITATION, so the fixtures are not "
           "comparable and nothing below counts";

    // The invariant. Before the fix `self` was several times `direct`, because
    // SA's runoff re-entered SA as run-on every step.
    EXPECT_NEAR(self, direct, direct * 1e-6)
        << "a self-routed subcatchment is not behaving like a directly "
           "connected one: direct="
        << direct << " self=" << self << ". Ratio " << (direct > 0.0 ? self / direct : 0.0)
        << " — greater than 1 means its runoff is recirculating.";
}

// ---------------------------------------------------------------------------
// The quality half of the same guard.
//
// The two gates above are VOLUMETRIC and are blind to the washoff site: with
// the run-on guard in place and the washoff guard removed, both still pass
// while `qual_runoff_load` on a cascaded deck reads 1.522 lbs against the
// directly-connected deck's 1.369 -- MORE load reaching the system than if
// every subcatchment discharged straight to a node, which cannot happen.
// That measurement is why this gate exists; without it the changeset's third
// site is unasserted.
//
// Legacy is not usable as the control here. On this fixture EPA 5.x reports
// Surface Buildup 0.885 lbs and Surface Runoff 0.000 against our 2.500 and
// 1.369: the buildup/washoff functions themselves diverge, so a
// cross-engine number would be measuring that gap rather than this guard.
// The invariants below are internal differentials on one engine, which the
// falsifier sweep showed do discriminate.
namespace {

// The cascade deck plus one pollutant on one land use. POW buildup with a
// six-hour antecedent period gives a load large enough to be unambiguous,
// and EXP washoff makes it depend on runoff rate rather than volume alone.
/**
 * @brief Extend the cascade fixture with TSS/landuse buildup and washoff.
 *
 * No model parsing or file access occurs here; the fixed antecedent-period options come from the
 * cascade deck.
 *
 * @param[in] sa_outlet Non-null authored SA destination passed through to cascadeDeck.
 * @return Owned deck text with TSS MG/L, full RESID coverage, POW buildup and EXP washoff.
 */
std::string qualityDeck(const char* sa_outlet) {
    return cascadeDeck(sa_outlet) + "\n[POLLUTANTS]\n"
                                    "TSS     MG/L   0.0    0.0  0.0  0.0  NO  *  0.0  0.0  0.0\n"
                                    "\n[LANDUSES]\n"
                                    "RESID   0  0  0\n"
                                    "\n[COVERAGES]\n"
                                    "SA      RESID  100\n"
                                    "SB      RESID  100\n"
                                    "\n[BUILDUP]\n"
                                    "RESID   TSS  POW  100.0  1.0  1.0  AREA\n"
                                    "\n[WASHOFF]\n"
                                    "RESID   TSS  EXP  2.0  1.5  0  0\n";
}

// Returns the qual_runoff_load LEDGER term; `sa_total_out` receives SA's own
// cumulative washoff, which is the other side of the split at :2886.
/**
 * @brief Run a pollutant cascade and expose its system and SA washoff totals.
 *
 * Writes/runs/ends the model using nonfatal lifecycle expectations and a 100000-step guard, reads
 * internal ledgers, then closes/destroys its handle. Does not perform display-unit conversion or
 * assert guard completion; the caller must compare quantities in compatible native units.
 *
 * @param[in] base Artifact basename under massbalance_out.
 * @param[in] sa_outlet Non-null SA outlet token used by qualityDeck.
 * @param[out] sa_total_out Optional writable slot receiving subcatchment-zero/pollutant-zero
 *     cumulative load, or -1 if unavailable.
 * @return Pollutant-zero qual_runoff_load ledger in native engine mass accounting units, or -1 when
 *     absent.
 */
double runQualityDeck(const std::string& base, const char* sa_outlet, double* sa_total_out) {
    const std::string inp = forcedOutPath(base + ".inp");
    std::ofstream(inp) << qualityDeck(sa_outlet);

    SWMM_Engine e = swmm_engine_create();
    EXPECT_NE(e, nullptr);
    EXPECT_EQ(swmm_engine_open(e, inp.c_str(), forcedOutPath(base + ".rpt").c_str(),
                               forcedOutPath(base + ".out").c_str(), nullptr),
              0)
        << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_initialize(e), 0) << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_start(e, 1), 0) << swmm_get_last_error_msg(e);
    double elapsed = 0.0;
    int guard = 0;
    do {
        EXPECT_EQ(swmm_engine_step(e, &elapsed), 0) << swmm_get_last_error_msg(e);
    } while (elapsed > 0.0 && ++guard < 100000);
    EXPECT_EQ(swmm_engine_end(e), 0) << swmm_get_last_error_msg(e);

    const auto& ctx = as_cpp_engine(e).context();
    const double load =
        ctx.mass_balance.qual_runoff_load.empty() ? -1.0 : ctx.mass_balance.qual_runoff_load[0];
    // SA is subcatchment 0 and TSS is pollutant 0, so total_load[0] is SA's.
    if (sa_total_out != nullptr)
        *sa_total_out = ctx.subcatches.total_load.empty() ? -1.0 : ctx.subcatches.total_load[0];

    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return load;
}

} // namespace

TEST(RunoffLedgerCascadeTest, WashoffLoadIsBookedOnlyWhenItReachesTheSystem) {
    double sa_direct = -1.0, sa_cascade = -1.0, sa_self = -1.0;
    const double direct = runQualityDeck("qual_direct", "JN", &sa_direct);
    const double cascade = runQualityDeck("qual_cascade", "SB", &sa_cascade);
    const double self = runQualityDeck("qual_self", "SA", &sa_self);

    ASSERT_GT(direct, 0.0) << "the direct fixture washed nothing off at all — "
                              "the deck, not the guard";

    // Same statement as the volumetric gate, in the quality ledger: a
    // self-route is a no-op, so it must book exactly what a node outlet does.
    EXPECT_NEAR(self, direct, direct * 1e-6)
        << "a self-routed subcatchment's washoff load is not what a directly "
           "connected one books: direct="
        << direct << " self=" << self;

    // Cascading SA must REMOVE SA's load from the ledger; the receiver books
    // it when it discharges. Without the guard this rose ABOVE `direct`,
    // which is the impossible signature.
    EXPECT_LT(cascade, direct)
        << "cascaded washoff load is still booked as reaching the system: "
           "direct="
        << direct << " cascade=" << cascade
        << (cascade > direct ? " — and it EXCEEDS the directly-connected deck, so the same "
                               "mass is being counted twice"
                             : "");

    // The other side of the split. `subcatches.total_load` is what the
    // subcatchment washed off, not what the system received, so cascading
    // must NOT zero it — legacy keeps its equivalent above its own guard
    // (surfqual.c:356). Making this conditional too drove SA's total to 0.
    EXPECT_GT(sa_cascade, 0.0) << "SA's own washoff total was zeroed by the ledger guard: the "
                                  "per-subcatchment total and the ledger term are different "
                                  "questions and only the ledger term is conditional";
    EXPECT_NEAR(sa_cascade, sa_direct, sa_direct * 1e-6)
        << "SA washed off a different amount depending on where it drains, "
           "which the per-subcatchment total should not see: direct="
        << sa_direct << " cascade=" << sa_cascade;
}

// ---------------------------------------------------------------------------
// THE SEAM: what the conveyance receives must equal what the surface shed.
//
// Finding 4, 2026-08-22. The node injection fed each outlet node
// `q_runoff + q_runon`, but run-on is already inside `runoff[]` --
// assembleRunon sums every contributor into runon_inflow[] and Runoff.cpp:333
// consumes that array wholesale as an inflow rate. Legacy's
// subcatch_getWtdOutflow returns runoff alone. Measured: cascade 0.511
// acre-feet against legacy's 0.218, three-deep 0.536 against 0.318, with the
// excess equal to the donor's own runoff.
//
// It survived because NEITHER continuity check could see it. The runoff
// balance closed. The routing balance closed. Each was self-consistent on its
// own side of a seam across which 2.3x more water arrived than departed
// (lesson 147).
//
// So this gate is deliberately not another one-sided balance. It asserts
// CORRESPONDENCE: on a deck where every subcatchment drains to one junction
// and nothing is lost between surface and node, the routing wet-weather
// inflow must equal the runoff ledger's surface runoff. That equality is the
// thing no existing check in this file makes.
namespace {

struct SeamTotals {
    double runoff_out = -1.0; // SWMM_RUNOFF_RUNOFF -- left the surface
    double wet_in = -1.0;     // SWMM_ROUTING_WET_WEATHER -- reached the pipes
};

/**
 * @brief Run a cascade and read both sides of the runoff-to-routing transfer.
 *
 * Records nonfatal setup/step/end/read expectations and caps the step loop at 100000 without a
 * distinct completion assertion. Owns/closes/destroys the local handle and leaves generated
 * artifacts for review.
 *
 * @param[in] base Artifact basename under massbalance_out.
 * @param[in] sa_outlet Non-null SA destination token.
 * @return Owned runoff_out and wet_in volumes in ft3, each initially -1 if its read fails.
 */
SeamTotals runAndReadSeam(const std::string& base, const char* sa_outlet) {
    const std::string inp = forcedOutPath(base + ".inp");
    std::ofstream(inp) << cascadeDeck(sa_outlet);

    SeamTotals t;
    SWMM_Engine e = swmm_engine_create();
    EXPECT_NE(e, nullptr);
    EXPECT_EQ(swmm_engine_open(e, inp.c_str(), forcedOutPath(base + ".rpt").c_str(),
                               forcedOutPath(base + ".out").c_str(), nullptr),
              0)
        << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_initialize(e), 0) << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_start(e, 1), 0) << swmm_get_last_error_msg(e);
    double elapsed = 0.0;
    int guard = 0;
    do {
        EXPECT_EQ(swmm_engine_step(e, &elapsed), 0) << swmm_get_last_error_msg(e);
    } while (elapsed > 0.0 && ++guard < 100000);
    EXPECT_EQ(swmm_engine_end(e), 0) << swmm_get_last_error_msg(e);

    EXPECT_EQ(swmm_get_runoff_total(e, SWMM_RUNOFF_RUNOFF, &t.runoff_out), SWMM_OK);
    EXPECT_EQ(swmm_get_routing_total(e, SWMM_ROUTING_WET_WEATHER, &t.wet_in), SWMM_OK);

    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return t;
}

} // namespace

TEST(RunoffLedgerCascadeTest, ConveyanceReceivesWhatTheSurfaceShed) {
    // Both fixtures matter. `direct` is the control: with no cascade there is
    // no run-on to double-count, so it must have been correct before the fix
    // AND after it. If the control moves, the fix broke the ordinary case.
    const SeamTotals direct = runAndReadSeam("seam_direct", "JN");
    const SeamTotals cascade = runAndReadSeam("seam_cascade", "SB");

    ASSERT_GT(direct.runoff_out, 0.0)
        << "the control fixture shed no runoff — the deck, not the seam";
    ASSERT_GT(cascade.runoff_out, 0.0)
        << "the cascade fixture shed no runoff — the deck, not the seam";

    // Every subcatchment on these decks drains (directly or via SB) to JN,
    // and there is nothing between the surface and the node to lose water in.
    //
    // The two totals cannot be compared to machine precision, and the bar
    // here is set from measurement rather than taste. The runoff ledger
    // integrates runoff[] on the RUNOFF clock; the routing total integrates
    // the interpolated q on the ROUTING clock. That is a quadrature
    // difference, and it shrinks with the wet step -- measured on this deck,
    // relative gap 5.1e-5 at WET_STEP 15 min, 2.0e-5 at 5 min, 6.6e-6 at
    // 1 min, 2.2e-6 at 20 s, converging to zero. A leak would not converge.
    // So 1e-3: twenty times above the floor this fixture can reach, and
    // three orders below the defect, which was 1.35.
    constexpr double kSeam = 1e-3;
    EXPECT_NEAR(direct.wet_in, direct.runoff_out, direct.runoff_out * kSeam)
        << "CONTROL: the node received " << direct.wet_in << " while the surface shed "
        << direct.runoff_out << ". With no cascade these cannot legitimately differ.";

    EXPECT_NEAR(cascade.wet_in, cascade.runoff_out, cascade.runoff_out * kSeam)
        << "the node received " << cascade.wet_in << " while the surface shed "
        << cascade.runoff_out << " (ratio "
        << (cascade.runoff_out > 0.0 ? cascade.wet_in / cascade.runoff_out : 0.0)
        << "). Run-on is already inside runoff[]; adding it again at the node "
           "books the same water twice. Both continuity checks still close — "
           "that is the point of comparing ACROSS the seam.";

    // The statement that does not rot with the tolerance. The control
    // measures what quadrature agreement this engine and this timestep can
    // actually reach; cascading must not degrade it. Measured: 1.5x with the
    // fix, 26000x without it.
    const double err_direct = std::fabs(direct.wet_in / direct.runoff_out - 1.0);
    const double err_cascade = std::fabs(cascade.wet_in / cascade.runoff_out - 1.0);
    EXPECT_LE(err_cascade, std::max(10.0 * err_direct, 1e-9))
        << "cascading degraded the surface-to-node correspondence by "
        << (err_direct > 0.0 ? err_cascade / err_direct : 0.0) << "x: the control closes to "
        << err_direct << " and the cascade to " << err_cascade
        << " on the same engine and the same clock.";
}

// ---------------------------------------------------------------------------
// THE QUALITY SEAM: the Washoff Summary and the continuity ledger print the
// SAME MASS, and both must carry the known mass the deck put in.
//
// Findings 5/8/10, fixed 2026-08-23. Before the fix the washoff accumulator
// mixed three unit systems (EMC in mg/L·ft³/s, EXPON in user-mass/s, RATING
// in mg/s), the ledger row printed the raw accumulator (16057x legacy on a
// 100 mg/L EMC deck), the Washoff Summary divided the same variable by
// 453592 (1/28.3 of the true pounds), and the quality continuity error was
// computed only against total INFLOW -- so 1.8M units of mass leaving a
// system that received none printed an error of exactly 0.000.
//
// This gate is the acceptance test the audit named: a KNOWN-MASS deck (EMC
// washoff only, no buildup) where the true load is C x V x LperFT3 x
// UCF(MASS) and nothing else can contribute. It reads the FINISHED .rpt --
// both printed numbers, not the context -- because the defect lived between
// the accumulator and the printer, where a context-level gate cannot see
// (lesson 139's family: only reading what the user reads is evidence).
namespace {

// One subcatchment straight to a junction; EMC 100 mg/L on TSS; 2 hours of
// 0.5 in/hr rain in a 6-hour run so the surface wets, washes and dries.
const char* kSeamQualInp = "[OPTIONS]\n"
                           "FLOW_UNITS           CFS\n"
                           "FLOW_ROUTING         KINWAVE\n"
                           "INFILTRATION         HORTON\n"
                           "START_DATE           01/01/2026\n"
                           "START_TIME           00:00:00\n"
                           "END_DATE             01/01/2026\n"
                           "END_TIME             06:00:00\n"
                           "WET_STEP             00:15:00\n"
                           "DRY_STEP             00:15:00\n"
                           "ROUTING_STEP         60\n"
                           "REPORT_STEP          00:15:00\n"
                           "\n[EVAPORATION]\nCONSTANT 0.0\nDRY_ONLY NO\n"
                           "\n[RAINGAGES]\nRG1 INTENSITY 1:00 1.0 TIMESERIES rain_ts\n"
                           "\n[TIMESERIES]\n"
                           "rain_ts  01/01/2026 00:00  0.50\n"
                           "rain_ts  01/01/2026 01:00  0.50\n"
                           "rain_ts  01/01/2026 02:00  0.00\n"
                           "rain_ts  01/01/2026 06:00  0.00\n"
                           "\n[SUBCATCHMENTS]\nSA RG1 JN 5.0 70.0 500.0 1.0 0\n"
                           "\n[SUBAREAS]\nSA 0.01 0.10 0.02 0.05 25 OUTLET\n"
                           "\n[INFILTRATION]\nSA 3.0 0.5 4 7 0\n"
                           "\n[JUNCTIONS]\nJN 10.0 10.0 0 0 0\n"
                           "\n[OUTFALLS]\nOF 9.0 FREE NO\n"
                           "\n[CONDUITS]\nCN JN OF 400.0 0.013 0 0\n"
                           "\n[XSECTIONS]\nCN CIRCULAR 3.0 0 0 0 1\n"
                           "\n[POLLUTANTS]\n"
                           ";;Name  Units  Crain  Cgw  Crdii  Kdecay\n"
                           "TSS     MG/L   0.0    0.0  0.0    0.0\n"
                           "\n[LANDUSES]\nRES\n"
                           "\n[COVERAGES]\nSA RES 100.0\n"
                           "\n[WASHOFF]\n"
                           ";;Landuse  Pollutant  Type  Coeff  Expon  SweepEffic  BmpEffic\n"
                           "RES        TSS        EMC   100.0  0.0    0.0         0.0\n"
                           "\n[REPORT]\nINPUT NO\nCONTINUITY YES\nSUBCATCHMENTS ALL\n"
                           "\n[COORDINATES]\nJN 0.0 0.0\nOF 400.0 0.0\n";

// Pull the first number following `label` out of the report text.
/**
 * @brief Parse the first report number after an exact label.
 *
 * Numeric syntax is not validated and parse failure is indistinguishable from numeric zero once
 * found is true. Text is not modified.
 *
 * @param[in] rpt Borrowed report text.
 * @param[in] label Borrowed case-sensitive label matched at its first occurrence.
 * @param[out] found Non-null writable flag: false only when label is absent, true once found even
 *     if no valid number follows.
 * @return atof result after skipping dot/space/tab leaders, or zero when label is missing.
 */
double rptValueAfter(const std::string& rpt, const std::string& label, bool* found) {
    std::size_t at = rpt.find(label);
    if (at == std::string::npos) {
        *found = false;
        return 0.0;
    }
    at += label.size();
    // skip dots, spaces, and the "....." leader the report uses
    while (at < rpt.size() && (rpt[at] == '.' || rpt[at] == ' ' || rpt[at] == '\t'))
        ++at;
    *found = true;
    return std::atof(rpt.c_str() + at);
}

} // namespace

// The report prints its routing continuity error from half-step totals with
// the SWMM 5 rules; swmm_get_routing_report_continuity_error returns that
// number, which is not the exact ledger's residual on this filling transient.
TEST_F(ForcedInflowMassBalanceTest, ReportContinuityApiMatchesThePrintedValue) {
    openModel("report_continuity");
    ASSERT_EQ(swmm_node_set_lateral_inflow(engine_, node_, 1.0), SWMM_OK);
    int guard = 0;
    do {
        step();
    } while (elapsed_ > 0.0 && ++guard < 100000);
    ASSERT_EQ(swmm_engine_end(engine_), 0) << swmm_get_last_error_msg(engine_);

    double exact = 0.0, reported = 0.0;
    ASSERT_EQ(swmm_get_routing_continuity_error(engine_, &exact), SWMM_OK);
    ASSERT_EQ(swmm_get_routing_report_continuity_error(engine_, &reported), SWMM_OK);
    ASSERT_EQ(swmm_engine_report(engine_), 0) << swmm_get_last_error_msg(engine_);
    swmm_engine_close(engine_);
    swmm_engine_destroy(engine_);
    engine_ = nullptr;

    std::ifstream fin(forcedOutPath("report_continuity.rpt"));
    ASSERT_TRUE(fin.good()) << "no report was written";
    std::stringstream ss;
    ss << fin.rdbuf();
    const std::string text = ss.str();
    const std::size_t block = text.find("Flow Routing Continuity");
    ASSERT_NE(block, std::string::npos);
    bool found = false;
    const double printed = rptValueAfter(text.substr(block), "Continuity Error (%)", &found);
    ASSERT_TRUE(found);

    char want[32];
    std::snprintf(want, sizeof(want), "%.3f", 100.0 * reported);
    EXPECT_DOUBLE_EQ(printed, std::atof(want)) << "API " << 100.0 * reported << " %";
    // Fixture check: the two quantities differ here by more than the printed precision.
    EXPECT_GT(std::fabs(100.0 * (reported - exact)), 0.001)
        << "exact " << 100.0 * exact << " %, report " << 100.0 * reported << " %";
}

TEST(QualityLedgerSeamTest, SummaryAndLedgerAgreeAndCarryTheKnownMass) {
    const std::string inp = forcedOutPath("qual_seam.inp");
    const std::string rpt = forcedOutPath("qual_seam.rpt");
    std::ofstream(inp) << kSeamQualInp;

    SWMM_Engine e = swmm_engine_create();
    ASSERT_NE(e, nullptr);
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), forcedOutPath("qual_seam.out").c_str(),
                               nullptr),
              0)
        << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_initialize(e), 0) << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_start(e, 1), 0) << swmm_get_last_error_msg(e);
    double elapsed = 0.0;
    int guard = 0;
    do {
        ASSERT_EQ(swmm_engine_step(e, &elapsed), 0) << swmm_get_last_error_msg(e);
    } while (elapsed > 0.0 && ++guard < 100000);
    ASSERT_EQ(swmm_engine_end(e), 0) << swmm_get_last_error_msg(e);

    // The independently-known truth: mass = C x V, converted once.
    //   C = 100 mg/L, V = the run's own surface runoff (ft^3),
    //   x 28.317 L/ft^3 -> mg, x 2.203e-6 lb/mg -> lbs.
    double runoff_ft3 = -1.0;
    ASSERT_EQ(swmm_get_runoff_total(e, SWMM_RUNOFF_RUNOFF, &runoff_ft3), SWMM_OK);
    ASSERT_GT(runoff_ft3, 0.0) << "the deck shed no runoff — deck, not seam";
    const double expected_lbs = 100.0 * runoff_ft3 * 28.317 * 2.203e-6;

    ASSERT_EQ(swmm_engine_report(e), 0) << swmm_get_last_error_msg(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    std::ifstream fin(rpt);
    ASSERT_TRUE(fin.good()) << "no report was written";
    std::stringstream ss;
    ss << fin.rdbuf();
    const std::string text = ss.str();

    // Leg 1: the continuity ledger's Surface Runoff row (user mass since the
    // fix; was the raw mg/L·ft^3 accumulator, 16057x legacy).
    //
    // "Surface Runoff ..........." appears in BOTH the water-quantity block
    // and the quality block, and a bare find() lands on the water one — a
    // defect this gate shipped with in draft and would have made it compare
    // acre-feet against pounds. Anchor on the QUALITY block first.
    std::size_t qblock = text.find("Runoff Quality Continuity");
    ASSERT_NE(qblock, std::string::npos) << "no Runoff Quality Continuity block in the report";
    bool have_ledger = false;
    const double ledger =
        rptValueAfter(text.substr(qblock), "Surface Runoff ...........", &have_ledger);
    ASSERT_TRUE(have_ledger) << "the Runoff Quality Continuity block has no Surface Runoff row";

    // Leg 2: the Washoff Summary System row (printed raw user mass since the
    // fix; was the same accumulator divided by 453592).
    std::size_t ws = text.find("Subcatchment Washoff Summary");
    ASSERT_NE(ws, std::string::npos) << "no Washoff Summary in the report";
    std::size_t sys = text.find("System", ws);
    ASSERT_NE(sys, std::string::npos) << "no System row in the Washoff Summary";
    const double summary = std::atof(text.c_str() + sys + 6);

    // The seam: same mass by construction, so they must agree...
    EXPECT_NEAR(ledger, summary, std::max(summary * 1e-3, 1e-6))
        << "the ledger row (" << ledger << ") and the Washoff Summary (" << summary
        << ") print the same booked mass and disagree — a unit "
           "conversion is applied on one side of the seam and not the other";

    // ...and both must carry the KNOWN mass, or they merely agree on a wrong
    // number — which is exactly what booking both in mg would produce.
    EXPECT_NEAR(ledger, expected_lbs, expected_lbs * 0.02)
        << "ledger " << ledger << " lbs against C·V = " << expected_lbs << " lbs (ratio "
        << (expected_lbs > 0 ? ledger / expected_lbs : 0)
        << "): 16057 means the mg/L·ft³ accumulator is back; 28.25 under 1 "
           "means the summary-side conversion leaked into the booking";
    EXPECT_NEAR(summary, expected_lbs, expected_lbs * 0.02);

    // Leg 3: the ledger BALANCES. This deck has no buildup function, so
    // legacy books the washoff as BUILDUP_LOAD to keep the runoff-quality
    // balance closed (landuse.c:585-593) and its Surface Buildup row equals
    // its Surface Runoff row exactly — 113.082 against 113.082. Without that
    // fallback ours reads 0.000 against 113.269: mass discharged by a system
    // that received none, and with the report's three-branch error live that
    // prints a continuity error of -100.000 %. Measured both ways.
    bool have_bu = false;
    const double buildup_row =
        rptValueAfter(text.substr(qblock), "Surface Buildup ..........", &have_bu);
    ASSERT_TRUE(have_bu) << "the Runoff Quality Continuity block has no Surface Buildup row";
    EXPECT_NEAR(buildup_row, ledger, std::max(ledger * 1e-3, 1e-6))
        << "Surface Buildup " << buildup_row << " against Surface Runoff " << ledger
        << ": with no buildup function these are the same mass by "
           "construction, and a gap means the BUILDUP_LOAD fallback is not "
           "booking — the ledger then reports mass leaving a system that "
           "received none.";
}

// The load summaries follow legacy statsrpt.c: kg for SI, lbs for US, LogN
// (log10 of the count) for a count pollutant. The Link Pollutant Load Summary
// printed "lbs" values for SI runs and raw counts under "#", and the Washoff
// Summary said "lbs" over kg values. The deck's only conduit carries all of
// its load to the outfall, so the link row must equal the Outfall Loading
// Summary, whose conversion was already the legacy one.
TEST(QualityLedgerSeamTest, SiLoadSummariesUseKgAndLogN) {
    std::string deck = kSeamQualInp;
    const auto swap = [&deck](const std::string& from, const std::string& to) {
        const auto at = deck.find(from);
        ASSERT_NE(at, std::string::npos) << from;
        deck.replace(at, from.size(), to);
    };
    swap("FLOW_UNITS           CFS", "FLOW_UNITS           CMS");
    swap("TSS     MG/L   0.0    0.0  0.0    0.0\n",
         "TSS     MG/L   0.0    0.0  0.0    0.0\nFC      #/L    0.0    0.0  0.0    0.0\n");
    swap("RES        TSS        EMC   100.0  0.0    0.0         0.0\n",
         "RES        TSS        EMC   100.0  0.0    0.0         0.0\n"
         "RES        FC         EMC   1000.0 0.0    0.0         0.0\n");
    const std::string inp = forcedOutPath("qual_seam_si.inp");
    const std::string rpt = forcedOutPath("qual_seam_si.rpt");
    std::ofstream(inp) << deck;
    SWMM_Engine e = swmm_engine_create();
    ASSERT_NE(e, nullptr);
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(),
                               forcedOutPath("qual_seam_si.out").c_str(), nullptr),
              0)
        << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_initialize(e), 0) << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_start(e, 1), 0) << swmm_get_last_error_msg(e);
    double elapsed = 0.0;
    int guard = 0;
    do {
        ASSERT_EQ(swmm_engine_step(e, &elapsed), 0) << swmm_get_last_error_msg(e);
    } while (elapsed > 0.0 && ++guard < 100000);
    ASSERT_EQ(swmm_engine_end(e), 0) << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_report(e), 0) << swmm_get_last_error_msg(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    std::ifstream fin(rpt);
    std::stringstream ss;
    ss << fin.rdbuf();
    const std::string text = ss.str();

    // The whitespace-separated tokens of the first line in `block` starting with `lead`.
    const auto row = [&text](const std::string& block, const std::string& lead) {
        std::vector<std::string> tokens;
        const auto at = text.find(block);
        if (at == std::string::npos)
            return tokens;
        std::istringstream in(text.substr(at + block.size())); // past the title line
        std::string line;
        while (std::getline(in, line)) {
            std::istringstream words(line);
            std::string first;
            words >> first;
            if (first != lead)
                continue;
            tokens.push_back(first);
            for (std::string w; words >> w;)
                tokens.push_back(w);
            break;
        }
        return tokens;
    };
    const std::vector<std::string> units{"Subcatchment", "kg", "LogN"};
    EXPECT_EQ(row("Subcatchment Washoff Summary", "Subcatchment"), units);
    EXPECT_EQ(row("Link Pollutant Load Summary", "Link"),
              (std::vector<std::string>{"Link", "kg", "LogN"}));

    const auto link = row("Link Pollutant Load Summary", "CN");
    const auto outfall = row("Outfall Loading Summary", "OF");
    ASSERT_EQ(link.size(), 3u);
    ASSERT_GE(outfall.size(), 7u);
    const double tss_link = std::atof(link[1].c_str()), fc_link = std::atof(link[2].c_str());
    const double tss_out = std::atof(outfall[outfall.size() - 2].c_str());
    const double fc_out = std::atof(outfall.back().c_str());
    ASSERT_GT(tss_out, 0.0) << "the deck shed no TSS — deck, not report";
    EXPECT_NEAR(tss_link, tss_out, 0.01 * tss_out) << "link kg vs outfall kg";
    EXPECT_NEAR(fc_link, fc_out, 0.01) << "link LogN vs outfall LogN";
    EXPECT_LT(fc_link, 30.0) << "a count load is printed as log10, not the raw count";
}

namespace {
/**
 * @brief Start/run/end a fixed terminal-outflow or flood pollutant fixture.
 *
 * Writes fixed quality_terminal/quality_flood artifacts, disables saved binary results, and asserts
 * each lifecycle/step status plus a strict <10000 step count. Fatal assertions return with the
 * handle at its current lifecycle state. Does not report, close or destroy the caller handle.
 *
 * @param[in,out] engine Live caller-owned engine handle; opened/started/ended in place, left for
 *     caller cleanup.
 * @param[in] terminal True builds a kinematic-wave terminal-junction case; false builds a
 *     dynamic-wave flooding case with an outfall.
 */
void runQualityOutflowCase(SWMM_Engine engine, bool terminal) {
    const std::string name = terminal ? "quality_terminal" : "quality_flood";
    const std::string inp = forcedOutPath(name + ".inp");
    std::ofstream f(inp);
    f << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING " << (terminal ? "KINWAVE" : "DYNWAVE")
      << "\nSTART_DATE 01/01/2026\nEND_DATE 01/01/2026\nEND_TIME 02:00:00\n"
      << "ROUTING_STEP 5\nVARIABLE_STEP 0\nREPORT_STEP 00:05:00\n"
      << "[JUNCTIONS]\nJ1 10 1 0 0 0\n"
      << (terminal ? "J2 0 1 0 0 0\n" : "[OUTFALLS]\nJ2 0 FREE\n")
      << "[CONDUITS]\nC1 J1 J2 1000 0.013 0 0\n"
      << "[XSECTIONS]\nC1 CIRCULAR " << (terminal ? 2 : 1) << " 0 0 0\n"
      << "[POLLUTANTS]\nTSS MG/L 0 0 0 0\n"
      << "[DWF]\nJ1 FLOW " << (terminal ? 1 : 20) << "\nJ1 TSS 10\n";
    f.close();
    ASSERT_EQ(swmm_engine_open(engine, inp.c_str(), forcedOutPath(name + ".rpt").c_str(),
                               forcedOutPath(name + ".out").c_str(), nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(engine), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(engine, 0), SWMM_OK);
    double elapsed = 0.0;
    int steps = 0;
    do {
        ASSERT_EQ(swmm_engine_step(engine, &elapsed), SWMM_OK);
        ASSERT_LT(++steps, 10000);
    } while (elapsed > 0.0);
    ASSERT_EQ(swmm_engine_end(engine), SWMM_OK);
}
} // namespace

TEST_F(MassBalanceApiTest, KinematicTerminalJunctionExportsPollutantMass) {
    runQualityOutflowCase(engine_, true);
    ASSERT_FALSE(::testing::Test::HasFatalFailure());
    ASSERT_GT(mb().qual_routing_outflow[0], 0.0);
    double error = 0.0;
    ASSERT_EQ(swmm_get_quality_continuity_error(engine_, 0, &error), SWMM_OK);
    EXPECT_LT(std::fabs(error), 0.02) << "terminal-junction export must close the quality ledger";
}

TEST_F(MassBalanceApiTest, FloodedWaterCarriesItsMixedPollutantConcentration) {
    runQualityOutflowCase(engine_, false);
    ASSERT_FALSE(::testing::Test::HasFatalFailure());
    ASSERT_GT(mb().routing_flooding, 0.0);
    EXPECT_NEAR(mb().qual_routing_flood[0], 10.0 * mb().routing_flooding,
                1e-8 * mb().routing_flooding);
}

// ---------------------------------------------------------------------------
// Issues #4 / #47 (USEPA #210): a closed storage unit drained only by a throttled
// outlet under the EXTRAN surcharge method. EPA 5.2.4 froze the head at the rim
// (the surcharge update has no dq/dh from an outlet) and lost the inflow: -221%
// routing continuity on the reporter's deck. The fork's legacy 5.3.0 and 6.0
// engines let the head rise above the rim and drain the tank back to the outlet
// crest, and the two agree with each other.
// ---------------------------------------------------------------------------
namespace {

struct ClosedStorageSummary {
    double continuity_pct = 0.0, avg_depth = 0.0, max_depth = 0.0;
    double flood_volume = 0.0, outfall_volume = 0.0;
    bool found_depth = false, found_outfall = false;
};

ClosedStorageSummary summarizeClosedStorage(const std::string& rpt_path) {
    ClosedStorageSummary r;
    std::ifstream in(rpt_path);
    std::string line, section;
    while (std::getline(in, line)) {
        if (line.find("Flow Routing Continuity") != std::string::npos)
            section = "routing";
        else if (line.find("Node Depth Summary") != std::string::npos)
            section = "depth";
        else if (line.find("Node Flooding Summary") != std::string::npos)
            section = "flood";
        else if (line.find("Outfall Loading Summary") != std::string::npos)
            section = "outfall";
        else if (line.find("Summary") != std::string::npos ||
                 line.find("Continuity") != std::string::npos)
            section.clear();
        std::istringstream ss(line);
        std::string name;
        ss >> name;
        if (section == "routing" && line.find("Continuity Error (%)") != std::string::npos) {
            r.continuity_pct = std::stod(line.substr(line.rfind(' ') + 1));
        } else if (section == "depth" && name == "TR0") {
            std::string type;
            ss >> type >> r.avg_depth >> r.max_depth;
            r.found_depth = true;
        } else if (section == "flood" && name == "TR0") {
            double hours = 0.0, max_rate = 0.0;
            std::string day, time;
            ss >> hours >> max_rate >> day >> time >> r.flood_volume;
        } else if (section == "outfall" && name == "OF1") {
            double freq = 0.0, avg = 0.0, max = 0.0;
            ss >> freq >> avg >> max >> r.outfall_volume;
            r.found_outfall = true;
        }
    }
    return r;
}

} // namespace

TEST(ClosedStorageOutletTest, ExtranHeadIsNotFrozenAndTheTankDrains) {
    std::filesystem::create_directories("massbalance_out");
    const std::string inp = "massbalance_out/closed_storage_outlet.inp";
    {
        // 0.55 m3/s for an hour into a 0.6 m deep tank (8.2 m2, surcharge depth
        // 100 m) whose outlet passes at most 0.4 m3/s: 0.15 m3/s has to go up
        // the band and come back down once the inflow stops.
        std::ofstream f(inp, std::ios::trunc);
        f << "[OPTIONS]\nFLOW_UNITS CMS\nINFILTRATION HORTON\nFLOW_ROUTING DYNWAVE\n"
             "LINK_OFFSETS DEPTH\nSTART_DATE 01/01/2010\nSTART_TIME 00:00:00\n"
             "REPORT_START_DATE 01/01/2010\nREPORT_START_TIME 00:00:00\nEND_DATE 01/01/2010\n"
             "END_TIME 06:00:00\nREPORT_STEP 00:01:00\nWET_STEP 00:05:00\nDRY_STEP 01:00:00\n"
             "ROUTING_STEP 1\nSURCHARGE_METHOD EXTRAN\nMIN_SURFAREA 1.167\nMAX_TRIALS 8\n"
             "HEAD_TOLERANCE 0.0015\n\n"
             "[OUTFALLS]\nOF1 2.0 FREE NO\n\n"
             "[STORAGE]\nTR0 2.0 0.6 0 TABULAR TR0_StorageCurve 100 0\n\n"
             "[OUTLETS]\nOUT1 TR0 OF1 0.5 TABULAR/DEPTH OutletRating NO\n\n"
             "[INFLOWS]\nTR0 FLOW INFLOW FLOW 1.0 1.0 0\n\n"
             "[CURVES]\nOutletRating Rating 0.0 0.0\nOutletRating 0.1 0.4\nOutletRating 0.7 0.4\n"
             "TR0_StorageCurve Storage 0.0 8.21238333\nTR0_StorageCurve 10 8.21238333\n\n"
             "[TIMESERIES]\nINFLOW 0:00 0.55\nINFLOW 0:59 0.55\nINFLOW 1:00 0.0\nINFLOW 6:00 0.0\n\n"
             "[REPORT]\nINPUT NO\nCONTINUITY YES\nFLOWSTATS YES\nNODES ALL\nLINKS ALL\n";
    }
    // Inflow time series are interpolated: 0.55 for 59 min, then a one-minute ramp.
    const double inflow_mltr = (0.55 * 59.0 * 60.0 + 0.5 * 0.55 * 60.0) / 1000.0;

    // Legacy 5.3.0 engine.
    ASSERT_EQ(swmm_run(inp.c_str(), "massbalance_out/closed_storage_outlet.legacy.rpt",
                       "massbalance_out/closed_storage_outlet.legacy.out"),
              0);
    const auto legacy = summarizeClosedStorage("massbalance_out/closed_storage_outlet.legacy.rpt");

    // 6.0 engine.
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), "massbalance_out/closed_storage_outlet.rpt",
                               "massbalance_out/closed_storage_outlet.out", nullptr),
              SWMM_OK)
        << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double elapsed = 0.0;
    do {
        ASSERT_EQ(swmm_engine_step(e, &elapsed), SWMM_OK);
    } while (elapsed > 0.0);
    double api_continuity = 0.0;
    ASSERT_EQ(swmm_get_routing_continuity_error(e, &api_continuity), SWMM_OK);
    swmm_engine_end(e);
    swmm_engine_report(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    const auto v6 = summarizeClosedStorage("massbalance_out/closed_storage_outlet.rpt");

    for (const auto* pair : {&legacy, &v6}) {
        const auto& r = *pair;
        SCOPED_TRACE(pair == &legacy ? "legacy 5.3.0" : "6.0");
        ASSERT_TRUE(r.found_depth && r.found_outfall);
        EXPECT_LT(std::fabs(r.continuity_pct), 1.0) << "continuity " << r.continuity_pct;
        EXPECT_GT(r.max_depth, 0.6) << "the tank must pressurize above its rim";
        EXPECT_LE(r.max_depth, 100.6 + 1e-6) << "never above full depth + surcharge depth";
        EXPECT_LT(r.avg_depth, 0.5 * r.max_depth) << "a frozen head keeps avg == max";
        // Whatever the band does not hold must leave by the outlet or as flooding.
        EXPECT_NEAR(r.outfall_volume + r.flood_volume, inflow_mltr, 0.02 * inflow_mltr);
    }
    EXPECT_NEAR(v6.max_depth, legacy.max_depth, 0.01 * legacy.max_depth);
    EXPECT_NEAR(v6.outfall_volume, legacy.outfall_volume, 0.01 * legacy.outfall_volume);
    EXPECT_NEAR(api_continuity * 100.0, v6.continuity_pct, 0.01);
}

// ---------------------------------------------------------------------------
// Code review CON-01: a closed storage unit (surcharge depth > 0) has no free
// surface above its full depth. Its volume is capped at the full volume there,
// and giving it the curve area as a free surface stored A x SurDepth of water the
// ledger never booked: +13.9% routing continuity filling the review's tank,
// -36.0% draining it (legacy; +9.4% in 6.0, which also booked the curve volume
// of a tank starting above its rim), +7.0% for a SLOT tank between pipes. The
// decks are the review's, run through both engines.
// ---------------------------------------------------------------------------
namespace {

struct RoutingLedger {
    double continuity_pct = 0.0, flooding_acft = 0.0, initial_acft = 0.0, final_acft = 0.0;
    bool found = false;
};

RoutingLedger readRoutingLedger(const std::string& rpt_path) {
    RoutingLedger r;
    std::ifstream in(rpt_path);
    std::string line;
    bool routing = false;
    auto first_number = [](const std::string& l) {
        const auto dots = l.rfind("....");
        std::istringstream ss(l.substr(dots == std::string::npos ? 0 : dots + 4));
        double v = 0.0;
        ss >> v;
        return v;
    };
    while (std::getline(in, line)) {
        if (line.find("Flow Routing Continuity") != std::string::npos) {
            routing = true;
            r.found = true;
            continue;
        }
        if (!routing)
            continue;
        if (line.find("Flooding Loss") != std::string::npos)
            r.flooding_acft = first_number(line);
        else if (line.find("Initial Stored Volume") != std::string::npos)
            r.initial_acft = first_number(line);
        else if (line.find("Final Stored Volume") != std::string::npos)
            r.final_acft = first_number(line);
        else if (line.find("Continuity Error (%)") != std::string::npos) {
            r.continuity_pct = std::stod(line.substr(line.rfind(' ') + 1));
            break;
        }
    }
    return r;
}

struct EnginePair {
    RoutingLedger legacy, v6;
};

EnginePair runBothEngines(const std::string& deck, const std::string& tag) {
    std::filesystem::create_directories("massbalance_out");
    const std::string base = "massbalance_out/" + tag;
    EnginePair out;
    if (swmm_run(deck.c_str(), (base + ".legacy.rpt").c_str(), (base + ".legacy.out").c_str()) == 0)
        out.legacy = readRoutingLedger(base + ".legacy.rpt");
    SWMM_Engine e = swmm_engine_create();
    if (swmm_engine_open(e, deck.c_str(), (base + ".rpt").c_str(), (base + ".out").c_str(),
                         nullptr) == SWMM_OK &&
        swmm_engine_initialize(e) == SWMM_OK && swmm_engine_start(e, 1) == SWMM_OK) {
        double elapsed = 0.0;
        do {
            if (swmm_engine_step(e, &elapsed) != SWMM_OK)
                break;
        } while (elapsed > 0.0);
        swmm_engine_end(e);
        swmm_engine_report(e);
        swmm_engine_close(e);
        out.v6 = readRoutingLedger(base + ".rpt");
    }
    swmm_engine_destroy(e);
    return out;
}

constexpr double kAcreFt = 43560.0; // ft3

} // namespace

// A 1,000 ft2 tank, 10 ft full plus 5 ft of surcharge, takes 10 cfs for an hour:
// full after 1,000 s, so 26,000 ft3 of the 36,000 ft3 must flood.
TEST(ClosedStorageBandTest, FillingTankFloodsWhatItCannotHold) {
    const auto r = runBothEngines("con01/closed_tank_fill.inp", "con01_fill");
    for (const auto* led : {&r.legacy, &r.v6}) {
        SCOPED_TRACE(led == &r.legacy ? "legacy 5.3.0" : "6.0");
        ASSERT_TRUE(led->found);
        EXPECT_LT(std::fabs(led->continuity_pct), 1.0) << led->continuity_pct;
        EXPECT_NEAR(led->flooding_acft, 26000.0 / kAcreFt, 0.02);
        EXPECT_NEAR(led->final_acft, 10000.0 / kAcreFt, 0.002);
    }
    EXPECT_NEAR(r.v6.continuity_pct, r.legacy.continuity_pct, 0.05);
}

// The same tank starts at 15 ft, full at 10,000 ft3, and loses 1 cfs for an hour:
// it books the full volume at the start and ends at 6,400 ft3.
TEST(ClosedStorageBandTest, DrainingTankStartsFullAndKeepsWhatWasNotWithdrawn) {
    const auto r = runBothEngines("con01/closed_tank_drain.inp", "con01_drain");
    for (const auto* led : {&r.legacy, &r.v6}) {
        SCOPED_TRACE(led == &r.legacy ? "legacy 5.3.0" : "6.0");
        ASSERT_TRUE(led->found);
        EXPECT_LT(std::fabs(led->continuity_pct), 1.0) << led->continuity_pct;
        EXPECT_NEAR(led->initial_acft, 10000.0 / kAcreFt, 0.002);
        EXPECT_NEAR(led->final_acft, 6400.0 / kAcreFt, 0.002);
    }
    EXPECT_NEAR(r.v6.continuity_pct, r.legacy.continuity_pct, 0.05);
}

// A 2,000 ft2 closed tank between a 2 ft inflow pipe and a 1 ft outlet pipe under
// SURCHARGE_METHOD SLOT: the band used to hold 10,000 ft3 (+7% continuity).
TEST(ClosedStorageBandTest, SlotTankBetweenPipesConservesWater) {
    const auto r = runBothEngines("con01/slot_tank.inp", "con01_slot");
    for (const auto* led : {&r.legacy, &r.v6}) {
        SCOPED_TRACE(led == &r.legacy ? "legacy 5.3.0" : "6.0");
        ASSERT_TRUE(led->found);
        EXPECT_LT(std::fabs(led->continuity_pct), 1.0) << led->continuity_pct;
        EXPECT_GT(led->flooding_acft, 1.2);
    }
    EXPECT_NEAR(r.v6.continuity_pct, r.legacy.continuity_pct, 0.05);
}

// ---------------------------------------------------------------------------
// Issue #271 (SWMM5 Lean finding 6). The pump limiter capped each pump on its
// own. At a storage wet well every pump could take the well's whole inflow plus
// its stored volume; at a junction wet well the pump that would run the well dry
// took the node's whole inflow. Two pumps on one well pumped out twice what came
// in: -99.95 % routing continuity at a junction, -55.7 % at a storage unit, in
// both engines; kinematic wave did the same at a storage unit (-100 %). A pump
// now gets what the well still holds after the links before it, so the result
// no longer depends on pump order.
// ---------------------------------------------------------------------------
namespace {

// 0.05 m3/s flows from IN into wet well WW, a 5 m junction or a 10 m2 storage
// unit. Always-on pumps run from WW to J_OUT, with TYPE4 curves flat in depth at
// the flows in `pumps_cms`, listed in that order. Together they can move more
// than the inflow, so the well runs dry and the limiter decides every step.
// Kinematic wave allows a junction one outlet only, so it takes storage wells.
std::string pumpWellDeck(bool storage, const std::vector<double>& pumps_cms, bool kinwave = false) {
    std::ostringstream s;
    s << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING " << (kinwave ? "KINWAVE" : "DYNWAVE")
      << "\nSTART_DATE 01/01/2020\n"
         "END_DATE 01/01/2020\nEND_TIME 06:00:00\nREPORT_STEP 00:05:00\nROUTING_STEP 5\n"
         "VARIABLE_STEP 0\n\n[JUNCTIONS]\nIN     10  2\nJ_OUT  12  2\n";
    if (!storage)
        s << "WW     0   5\n";
    s << "\n[OUTFALLS]\nOF  11  FREE\n\n";
    if (storage)
        s << "[STORAGE]\nWW  0  5  0  FUNCTIONAL  0  0  10\n\n";
    s << "[CONDUITS]\nC1  IN     WW  100  0.013  0  0\nC2  J_OUT  OF  100  0.013  0  0\n\n"
         "[PUMPS]\n";
    for (std::size_t i = 1; i <= pumps_cms.size(); ++i)
        s << "P" << i << "  WW  J_OUT  K" << i << "  ON  0  0\n";
    s << "\n[XSECTIONS]\nC1  CIRCULAR  0.5  0  0  0\nC2  CIRCULAR  0.5  0  0  0\n\n"
         "[INFLOWS]\nIN  FLOW  \"\"  FLOW  1.0  1.0  0.05\n\n[CURVES]\n";
    for (std::size_t i = 1; i <= pumps_cms.size(); ++i)
        s << "K" << i << "  Pump4  0  " << pumps_cms[i - 1] << "\nK" << i << "  5  "
          << pumps_cms[i - 1] << "\n";
    return s.str();
}

} // namespace

TEST(PumpWetWellTest, PumpsSharingAWetWellPumpOnlyWhatComesIn) {
    std::filesystem::create_directories("massbalance_out");
    const struct {
        const char* tag;
        bool storage;
        std::vector<double> pumps;
    } cases[] = {
        {"pumps271_junction_one", false, {0.08}},
        {"pumps271_junction_two", false, {0.08, 0.08}},
        {"pumps271_junction_three", false, {0.08, 0.08, 0.08}},
        {"pumps271_junction_big_first", false, {0.08, 0.02}},
        {"pumps271_junction_small_first", false, {0.02, 0.08}},
        {"pumps271_storage_one", true, {0.08}},
        {"pumps271_storage_two", true, {0.08, 0.08}},
        {"pumps271_storage_three", true, {0.08, 0.08, 0.08}},
        {"pumps271_storage_big_first", true, {0.08, 0.02}},
        {"pumps271_storage_small_first", true, {0.02, 0.08}},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.tag);
        const std::string deck = std::string("massbalance_out/") + c.tag + ".inp";
        std::ofstream(deck) << pumpWellDeck(c.storage, c.pumps);
        const auto r = runBothEngines(deck, c.tag);
        for (const auto* led : {&r.legacy, &r.v6}) {
            SCOPED_TRACE(led == &r.legacy ? "legacy 5.3.0" : "6.0");
            ASSERT_TRUE(led->found);
            EXPECT_LT(std::fabs(led->continuity_pct), 1.0) << led->continuity_pct;
        }
        EXPECT_NEAR(r.v6.continuity_pct, r.legacy.continuity_pct, 0.05);
    }
}

TEST(PumpWetWellTest, KinematicWaveStorageWellPumpsOnlyWhatComesIn) {
    std::filesystem::create_directories("massbalance_out");
    const struct {
        const char* tag;
        std::vector<double> pumps;
    } cases[] = {
        {"pumps271_kw_storage_one", {0.08}},
        {"pumps271_kw_storage_two", {0.08, 0.08}},
        {"pumps271_kw_storage_three", {0.08, 0.08, 0.08}},
        {"pumps271_kw_storage_big_first", {0.08, 0.02}},
        {"pumps271_kw_storage_small_first", {0.02, 0.08}},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.tag);
        const std::string deck = std::string("massbalance_out/") + c.tag + ".inp";
        std::ofstream(deck) << pumpWellDeck(true, c.pumps, true);
        const auto r = runBothEngines(deck, c.tag);
        for (const auto* led : {&r.legacy, &r.v6}) {
            SCOPED_TRACE(led == &r.legacy ? "legacy 5.3.0" : "6.0");
            ASSERT_TRUE(led->found);
            EXPECT_LT(std::fabs(led->continuity_pct), 1.0) << led->continuity_pct;
        }
        EXPECT_NEAR(r.v6.continuity_pct, r.legacy.continuity_pct, 0.05);
    }
}

// Two isolated junctions that pond 1 cfs each for an hour (issue #239): J1 has MaxDepth 0, so no
// link sets its full depth from a crown and it stays 0; J3 has MaxDepth 1. v6 computed J1's depth
// but reported its volume as 0, so its pond left Final Stored Volume and read as a 50 % error.
TEST(PondedJunctionVolumeTest, ZeroDepthJunctionKeepsItsPondInFinalStorage) {
    std::filesystem::create_directories("massbalance_out");
    const std::string inp = "massbalance_out/ponded_zero_depth.inp";
    {
        std::ofstream f(inp, std::ios::trunc);
        f << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING DYNWAVE\nALLOW_PONDING YES\n"
             "START_DATE 01/01/2026\nSTART_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 01:00:00\n"
             "REPORT_STEP 00:15:00\nROUTING_STEP 0:00:30\n\n"
             "[JUNCTIONS]\nJ1 10 0 0 0 1000\nJ2 10 5 0 0 0\nJ3 10 1 0 0 1000\n\n"
             "[OUTFALLS]\nO1 0 FREE\n\n"
             "[CONDUITS]\nC1 J2 O1 100 0.013 0 0 0 0\n\n"
             "[XSECTIONS]\nC1 CIRCULAR 1 0 0 0 1\n\n"
             "[DWF]\nJ1 FLOW 1.0\nJ3 FLOW 1.0\n\n"
             "[REPORT]\nINPUT NO\nCONTINUITY YES\n";
    }
    const auto r = runBothEngines(inp, "ponded_zero_depth");
    for (const auto* led : {&r.legacy, &r.v6}) {
        SCOPED_TRACE(led == &r.legacy ? "legacy 5.3.0" : "6.0");
        ASSERT_TRUE(led->found);
        EXPECT_LT(std::fabs(led->continuity_pct), 0.1) << led->continuity_pct;
        EXPECT_NEAR(led->final_acft, 7200.0 / kAcreFt, 0.002); // both ponds, 2 x 3,600 ft3
    }
}

// ---------------------------------------------------------------------------
// Steady Flow routing closes both ledgers without its conduits (benchmarks #11).
// Legacy massbal_getStorage leaves link volume out of the final stored volume under SF, though
// massbal_open counts it in the initial one; massbal_getStoredMass leaves link mass out of both
// stored masses. 6.0 counted the conduits at the close, so their water read as lost: -2.765 %
// against legacy's -0.179 % on benchmarks lew-chi-swmm5-2/control-rules-test.
// ---------------------------------------------------------------------------
namespace {

struct QualityLedger {
    double final_mass = 0.0, continuity_pct = 0.0;
    bool found = false;
};

// The Quality Routing Continuity table of a report whose deck has one pollutant.
QualityLedger readQualityLedger(const std::string& rpt_path) {
    QualityLedger r;
    std::ifstream in(rpt_path);
    std::string line;
    auto last_number = [](const std::string& l) { return std::stod(l.substr(l.rfind(' ') + 1)); };
    while (std::getline(in, line)) {
        if (line.find("Quality Routing Continuity") != std::string::npos)
            r.found = true;
        else if (!r.found)
            continue;
        else if (line.find("Final Stored Mass") != std::string::npos)
            r.final_mass = last_number(line);
        else if (line.find("Continuity Error (%)") != std::string::npos) {
            r.continuity_pct = last_number(line);
            break;
        }
    }
    return r;
}

} // namespace

// 20 cfs at 100 mg/L through two 5,000 ft, 4 ft pipes (about 0.99 ac-ft and 268 lbs of conduit
// contents at the close) for 3 h (4.96 ac-ft in).
TEST(SteadyFlowLedgerTest, ConduitsAreNotInTheFinalStorage) {
    std::filesystem::create_directories("massbalance_out");
    const std::string inp = "massbalance_out/steady_final_storage.inp";
    std::ofstream(inp, std::ios::trunc)
        << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING STEADY\n"
           "START_DATE 01/01/2026\nSTART_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 03:00:00\n"
           "REPORT_STEP 00:15:00\nROUTING_STEP 0:00:30\n\n"
           "[JUNCTIONS]\nJ1 100 6\nJ2 90 6\n\n[OUTFALLS]\nO1 80 FREE\n\n"
           "[CONDUITS]\nC1 J1 J2 5000 0.013 0 0\nC2 J2 O1 5000 0.013 0 0\n\n"
           "[XSECTIONS]\nC1 CIRCULAR 4 0 0 0\nC2 CIRCULAR 4 0 0 0\n\n"
           "[POLLUTANTS]\nTSS MG/L 0 0 0 0\n\n"
           "[INFLOWS]\nJ1 FLOW \"\" FLOW 1.0 1.0 20\nJ1 TSS \"\" CONCEN 1.0 1.0 100\n\n"
           "[REPORT]\nINPUT NO\nCONTINUITY YES\n";
    const auto r = runBothEngines(inp, "steady_final_storage");
    const auto ql = readQualityLedger("massbalance_out/steady_final_storage.legacy.rpt");
    const auto qv = readQualityLedger("massbalance_out/steady_final_storage.rpt");
    ASSERT_TRUE(r.legacy.found && r.v6.found && ql.found && qv.found);
    for (const auto* led : {&r.legacy, &r.v6}) {
        SCOPED_TRACE(led == &r.legacy ? "legacy 5.3.0" : "6.0");
        EXPECT_LT(led->final_acft, 0.01) << led->final_acft;
        EXPECT_LT(std::fabs(led->continuity_pct), 0.1) << led->continuity_pct;
    }
    // The quality ledger reads 0.556 % in legacy here (1345.587 lbs in, 1338.101 out); the bar is
    // that 6.0 reads the same, where 268 lbs of conduit mass at the close would read about 20 %.
    for (const auto* led : {&ql, &qv}) {
        SCOPED_TRACE(led == &ql ? "legacy 5.3.0" : "6.0");
        EXPECT_LT(led->final_mass, 1.0) << led->final_mass;
        EXPECT_LT(std::fabs(led->continuity_pct), 1.0) << led->continuity_pct;
    }
    EXPECT_NEAR(r.v6.continuity_pct, r.legacy.continuity_pct, 0.01);
    EXPECT_NEAR(qv.continuity_pct, ql.continuity_pct, 0.01);
}

// The C function is the report's error. It left out seepage and groundwater inflow, and added the
// surface's rain and runoff loads to the pipes' inflow: they are that inflow once more, in lbs, kg
// or counts instead of concentration x ft3 (+96.5 % for a pollutant in counts on a deck that
// prints -1.956 %).
TEST_F(MassBalanceApiTest, QualityErrorIsTheOneTheReportPrints) {
    const std::string inp = forcedOutPath("quality_error_as_printed.inp");
    const std::string rpt = forcedOutPath("quality_error_as_printed.rpt");
    std::ofstream(inp, std::ios::trunc)
        << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING DYNWAVE\n"
           "START_DATE 01/01/2026\nEND_DATE 01/01/2026\nEND_TIME 03:00:00\n"
           "REPORT_STEP 00:15:00\nWET_STEP 00:05:00\nDRY_STEP 01:00:00\nROUTING_STEP 5\n\n"
           "[RAINGAGES]\nRG1 INTENSITY 1:00 1.0 TIMESERIES RAIN\n\n"
           "[TIMESERIES]\nRAIN 0:00 1.0\nRAIN 1:00 0.0\n\n"
           "[SUBCATCHMENTS]\nS1 RG1 ST1 5 100 500 1 0\n\n"
           "[SUBAREAS]\nS1 0.013 0.1 0.05 0.05 25 OUTLET\n\n"
           "[INFILTRATION]\nS1 3 0.5 4 7 0\n\n"
           "[STORAGE]\nST1 0 10 0 FUNCTIONAL 0 0 2000 0 0 3.5 5.0 0.3\n\n"
           "[OUTFALLS]\nO1 -1 FREE\n\n"
           "[CONDUITS]\nC1 ST1 O1 200 0.013 0 0\n\n"
           "[XSECTIONS]\nC1 CIRCULAR 1 0 0 0\n\n"
           "[POLLUTANTS]\nBACT #/L 100 0 0 0\n\n"
           "[REPORT]\nINPUT NO\nCONTINUITY YES\n";
    ASSERT_EQ(swmm_engine_open(engine_, inp.c_str(), rpt.c_str(),
                               forcedOutPath("quality_error_as_printed.out").c_str(), nullptr),
              SWMM_OK)
        << swmm_get_last_error_msg(engine_);
    ASSERT_EQ(swmm_engine_initialize(engine_), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(engine_, 1), SWMM_OK);
    double elapsed = 0.0;
    do {
        ASSERT_EQ(swmm_engine_step(engine_, &elapsed), SWMM_OK);
    } while (elapsed > 0.0);
    ASSERT_EQ(swmm_engine_end(engine_), SWMM_OK);
    double error = 0.0;
    ASSERT_EQ(swmm_get_quality_continuity_error(engine_, 0, &error), SWMM_OK);
    ASSERT_GT(mb().qual_wet_deposition[0], 0.0);
    ASSERT_GT(mb().qual_runoff_load[0], 0.0);
    ASSERT_GT(mb().qual_routing_seep[0], 0.05 * mb().qual_routing_wet[0]);
    ASSERT_EQ(swmm_engine_report(engine_), SWMM_OK);
    ASSERT_EQ(swmm_engine_close(engine_), SWMM_OK);
    const auto printed = readQualityLedger(rpt);
    ASSERT_TRUE(printed.found);
    EXPECT_NEAR(100.0 * error, printed.continuity_pct, 6.0e-4);
}

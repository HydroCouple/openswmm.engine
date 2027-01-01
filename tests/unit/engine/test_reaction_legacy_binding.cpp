// SPDX-License-Identifier: Apache-2.0
//
// Copyright 2026 Caleb Buahin
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/**
 * @file      test_reaction_legacy_binding.cpp
 * @brief     R4 gates: LEGACY quality engine reaction binding
 *        (plans/transport/MULTISPECIES_REACTIONS_MSX_PLAN.md §5 R4).
 *
 * @details Falsifiers, each unique to the defense under test. Measured
 *          separations are in
 *          tests/output/r4_validation_2026-08-16/r4_probe3.log.
 *          - ExactExponential: node decay over N steps must track
 *            exp(−k·N·dt) AND exceed the legacy linearized (1−k·dt)^N by a
 *            wide margin. kdecay is 0.03, not 0.01: at 0.01 the exponential
 *            and the linear product differ by only 3.15%, which left the
 *            discrimination floor 0.15% below the true value — a check with
 *            no headroom. At 0.03 they differ by 35%.
 *          - LinkDecayIsNotDoubleApplied is the ONLY gate on the in-mix
 *            `k = 0.0` zeroing in updateLinkQuality. The node gates cannot
 *            see it: J0 is upstream of C1, so link concentration never
 *            reaches the node. Falsifying the zeroing drives the link/legacy
 *            ratio from 1.215 to 0.197; dropping reactLegacyLinks entirely
 *            drives it to 26.4. The gate brackets both.
 *          - MsxPipeScopeFormulaTracksLinkPollutant covers [REACTION_PIPES]
 *            (tank scope alone leaves half the binding unexercised) and is
 *            falsified by dropping reactLegacyLinks: msx_link_conc stays 0
 *            while 3*links.conc is 16.0.
 *          - MsxFormulaReadsPollutant is falsified by removing PUSH_POLLUT
 *            resolution — the config then fails to open with
 *            "undefined identifier 'TSS'".
 *          - PollutantKineticsRowErrors asserts the R4-specific wording
 *            ("pollutant kinetics"), produced nowhere else.
 *          - ParityGuardWhenNoConfig asserts the LINEAR product — proving
 *            the legacy path is untouched without a reactions component
 *            (the validator's deck-level sha256 is the bitwise version).
 *          - The three bypass gates cover configurations in which NO engine
 *            runs the component. Each was a silent no-reaction run before
 *            R4 validation: MSX-only decks were gated out by the step
 *            loop's `n_pollutants() > 0`, and EULERIAN_ARD / IGNORE_QUALITY
 *            route around QualitySolver::execute() without saying so.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>

#include <openswmm/engine/openswmm_engine.h>

#include "core/SWMMEngine.hpp"
#include "hydraulics/Link.hpp"
#include "hydraulics/XSectBatch.hpp"
#include "hydraulics/fv/FvKernels.hpp"

namespace {

constexpr double kC0 = 10.0; ///< initial TSS at the node (Cinit)
/// kdecay (1/s). Sized so exp(−k·dt) and the legacy (1−k·dt) product
/// separate by 35% over the horizon — see the file comment.
constexpr double kK = 0.03;
constexpr double kDt = 5.0; ///< ROUTING_STEP (s)

/**
 * @brief Borrow the concrete engine behind an opaque test handle.
 *
 * This exact helper performs only an unchecked static_cast and dereference. It does not validate
 * lifecycle, retain the handle or transfer ownership; fixture code may use the reference to inspect
 * or seed internal state.
 *
 * @param[in] engine Live non-null new-engine handle whose concrete allocation is SWMMEngine; caller
 *     keeps ownership.
 * @return Mutable engine reference that remains valid until handle destruction or replacement.
 */
openswmm::SWMMEngine& as_cpp_engine(SWMM_Engine engine) {
    return *static_cast<openswmm::SWMMEngine*>(engine);
}

/**
 * @brief Write the two-minute wet-storage legacy-reaction binding fixture.
 *
 * Uses explicit 1000 ft2 storage so real node water exists for decay/mixing, unlike a zero-storage
 * junction. Component configuration remains caller supplied. Uses a local ofstream and requires
 * existing parent directories. Open/write/close failures are unchecked; owned input strings are not
 * retained and raw tokens/config paths are not escaped. Optional sidecar files are also overwritten
 * when described.
 *
 * @param[in] path Borrowed destination filename; character pointers must be non-null.
 *     Opens/truncates this file for the generated deck.
 * @param[in] pc_lines Raw PROCESS_COMPONENTS rows, emitted as a section only when nonempty; copied
 *     without escaping or validation.
 * @param[in] extra_options Raw extra OPTIONS rows inserted verbatim; caller supplies valid line
 *     boundaries.
 * @param[in] pollutants Emit fixed kC0 initial TSS mg/L and kK decay (converted from 1/s to 1/day)
 *     when true.
 */
void write_deck(const char* path, const std::string& pc_lines,
                const std::string& extra_options = "", bool pollutants = true) {
    std::ofstream f(path);
    f << "[TITLE]\nR4 legacy binding gate deck\n\n[OPTIONS]\n"
      << "FLOW_UNITS CFS\nFLOW_ROUTING DYNWAVE\n"
      << "START_DATE 01/01/2026\nSTART_TIME 00:00:00\n"
      << "END_DATE 01/01/2026\nEND_TIME 00:02:00\n"
      << "ROUTING_STEP 5\nREPORT_STEP 00:01:00\n"
      << extra_options
      << "\n"
      // J0 is a STORAGE unit, not a junction: legacy routes a node's
      // quality through findStorageQual (mix + decay) only for STORAGE or
      // a node holding volume, and a junction holds none below its rim
      // (Node.fullVolume = 0), so legacy findNodeQual keeps a junction's
      // concentration unchanged — the legacy engine reports 10.0 at a
      // no-inflow junction for the whole run. The 1000 ft2 constant area
      // keeps the node wet over the 2-minute horizon as the old junction did.
      << "[STORAGE]\nJ0 10.0 10 0.5 FUNCTIONAL 0 0 1000 0 0\n\n"
      << "[OUTFALLS]\nOUT 7.0 FREE  NO\n\n"
      << "[CONDUITS]\nC1 J0 OUT 400 0.013 0 0 0\n\n"
      << "[XSECTIONS]\nC1 CIRCULAR 1.5 0 0 0\n\n";
    if (pollutants)
        f << "[POLLUTANTS]\n"
          << ";;Name Units Crain Cgw Crdii Kdecay SnowOnly CoPollut CoFrac Cdwf Cinit\n"
          << "TSS    MG/L  0     0   0     " << (kK * 86400.0) // 1/day column (KD1)
          << "    NO       *        0      0    " << kC0 << "\n\n";
    if (!pc_lines.empty())
        f << "[PROCESS_COMPONENTS]\n" << pc_lines << "\n\n";
    f << "[REPORT]\nINPUT NO\n";
}

/**
 * @brief Overwrite a caller-named reaction sidecar with raw config text.
 *
 * Uses a local truncating ofstream and does not inspect open/write/close success. Does not
 * parse/validate the config or retain caller storage.
 *
 * @param[in] path Non-null destination filename; parent directory must exist.
 * @param[in] body Borrowed config text written verbatim, without appending a newline.
 */
void write_rxn(const char* path, const std::string& body) {
    std::ofstream c(path);
    c << body;
}

class ReactionLegacyBindingTest : public ::testing::Test {
protected:
    /**
     * @brief Allocate the per-test engine handle and assert allocation succeeded.
     *
     * Leaves the handle unopen for this fixture; its teardown owns destruction. A fatal allocation
     * assertion stops setup.
     */
    void SetUp() override {
        engine_ = swmm_engine_create();
        ASSERT_NE(engine_, nullptr);
    }
    /**
     * @brief Destroy a non-null fixture handle and clear its member slot.
     *
     * Engine destruction supplies remaining model cleanup; safe after setup failed before allocation.
     */
    void TearDown() override {
        if (engine_) {
            swmm_engine_destroy(engine_);
            engine_ = nullptr;
        }
    }
    /**
     * @brief Open, initialize, run and end a reaction fixture on the stored handle.
     *
     * Each lifecycle/step status uses a fatal assertion so this helper stops immediately on rejection.
     * Steps until completion or a 10000-step guard, then asserts end; guard exhaustion has no separate
     * failure assertion. The fixture retains engine_ for concentration/diagnostic checks and owns
     * teardown. A fatal return may leave a partial lifecycle; callers must not assume populated arrays
     * after a helper failure.
     *
     * @param[in] inp Non-null input deck filename, borrowed during the call.
     * @param[in] rpt Report destination passed to engine open; may overwrite matching output.
     * @param[in] out Binary-result destination passed to engine open; start requests saved results.
     */
    void run_deck(const char* inp, const char* rpt, const char* out) {
        ASSERT_EQ(swmm_engine_open(engine_, inp, rpt, out, nullptr), SWMM_OK);
        ASSERT_EQ(swmm_engine_initialize(engine_), SWMM_OK);
        ASSERT_EQ(swmm_engine_start(engine_, 1), SWMM_OK);
        double elapsed = 0.0;
        int guard = 0;
        do {
            ASSERT_EQ(swmm_engine_step(engine_, &elapsed), SWMM_OK);
        } while (elapsed > 0.0 && ++guard < 10000);
        ASSERT_EQ(swmm_engine_end(engine_), SWMM_OK);
    }
    /**
     * @brief Read the first node first pollutant concentration from fixture state.
     *
     * Requires a live fixture handle and the intended J0/TSS ordering; does not validate pollutant/node
     * identities or finalization itself.
     * @return Native TSS concentration (mg/L for these decks), or -1 when the node concentration vector
     *     is empty.
     */
    double node_conc() const {
        const auto& c = as_cpp_engine(engine_).context().nodes.conc;
        return c.empty() ? -1.0 : c[0];
    }
    /**
     * @brief Read the first link first pollutant concentration from fixture state.
     *
     * Requires the intended C1/TSS ordering on a live fixture engine; no model-state change occurs.
     * @return Native TSS concentration (mg/L in these decks), or -1 when its vector is empty.
     */
    double link_conc() const {
        const auto& c = as_cpp_engine(engine_).context().links.conc;
        return c.empty() ? -1.0 : c[0];
    }
    /**
     * @brief Search fixture warnings for a case-sensitive expected fragment.
     *
     * @param[in] ctx Borrowed context whose warnings vector is scanned without mutation.
     * @param[in] needle Borrowed substring; empty matches any existing entry.
     * @return True when an entry contains needle, otherwise false.
     */
    static bool warned(const openswmm::SimulationContext& ctx, const std::string& needle) {
        for (const auto& w : ctx.warnings)
            if (w.find(needle) != std::string::npos)
                return true;
        return false;
    }
    /**
     * @brief Search fixture errors for a case-sensitive expected fragment.
     *
     * @param[in] ctx Borrowed context whose errors vector is scanned without mutation.
     * @param[in] needle Borrowed substring; empty matches any existing entry.
     * @return True when an entry contains needle, otherwise false.
     */
    static bool errored(const openswmm::SimulationContext& ctx, const std::string& needle) {
        for (const auto& e : ctx.errors)
            if (e.find(needle) != std::string::npos)
                return true;
        return false;
    }
    /**
     * @brief Run a separate comparison engine and copy its first link concentration.
     *
     * Owns/destroys a separate handle so two fixture scenarios can be compared independently.
     * Allocation, initialize/start/step/end statuses are not fully checked; it steps at most 10000
     * guard iterations and may return partial state. Does not validate completion or write a full
     * report.
     *
     * @param[in] inp Non-null input filename; .rpt/.out suffixes are appended for artifact paths.
     * @return First link/TSS concentration in native mg/L for this fixture, or -1 when open fails or no
     *     concentration entry exists.
     */
    static double link_conc_of(const char* inp) {
        SWMM_Engine e = swmm_engine_create();
        const std::string rpt = std::string(inp) + ".rpt";
        const std::string out = std::string(inp) + ".out";
        double v = -1.0;
        if (swmm_engine_open(e, inp, rpt.c_str(), out.c_str(), nullptr) == SWMM_OK) {
            swmm_engine_initialize(e);
            swmm_engine_start(e, 1);
            double elapsed = 0.0;
            int guard = 0;
            do {
                swmm_engine_step(e, &elapsed);
            } while (elapsed > 0.0 && ++guard < 10000);
            swmm_engine_end(e);
            const auto& c = as_cpp_engine(e).context().links.conc;
            if (!c.empty())
                v = c[0];
        }
        swmm_engine_destroy(e);
        return v;
    }
    SWMM_Engine engine_ = nullptr;
};

// Steps over the 2-minute horizon.
constexpr int kSteps = static_cast<int>(120.0 / kDt);
const double kLinear = std::pow(1.0 - kK * kDt, kSteps); // legacy product
const double kExp = std::exp(-kK * kDt * kSteps);        // exact

// ---------------------------------------------------------------------------
// Gate 1 — parity guard: WITHOUT a reactions component the node decays by
// the legacy linear product (proves the untouched path; validator sha256
// is the bitwise version of this claim).
// ---------------------------------------------------------------------------
TEST_F(ReactionLegacyBindingTest, ParityGuardWhenNoConfig) {
    write_deck("_r4_plain.inp", "");
    ASSERT_NO_FATAL_FAILURE(run_deck("_r4_plain.inp", "_r4_plain.rpt", "_r4_plain.out"));
    EXPECT_NEAR(node_conc(), kC0 * kLinear, 0.01 * kC0 * kLinear)
        << "legacy linear-decay path must be untouched without reactions";
    std::remove("_r4_plain.inp");
}

// ---------------------------------------------------------------------------
// Gate 2 — with a reactions component, decay is the exact exponential —
// and NOT the linear product, and NOT the double-decayed value.
// ---------------------------------------------------------------------------
TEST_F(ReactionLegacyBindingTest, ExactExponentialReplacesLinearDecay) {
    write_rxn("_r4_inert.rxn", "[REACTION_SPECIES]\nBULK X MG\n"
                               "[REACTION_TANKS]\nFORMULA X 0.0 * TSS\n");
    write_deck("_r4_exp.inp", "org.hydrocouple.openswmm.reactions  config=\"_r4_inert.rxn\"");
    ASSERT_NO_FATAL_FAILURE(run_deck("_r4_exp.inp", "_r4_exp.rpt", "_r4_exp.out"));
    const double c = node_conc();
    EXPECT_NEAR(c, kC0 * kExp, 0.01 * kC0 * kExp);
    // exp/linear = 1.3505 at this kdecay, so the 1.10 floor leaves 18%
    // headroom. (At the kdecay this deck originally used the two products
    // were 3.15% apart and the floor sat 0.15% under the true value — a
    // check that would flip on any small numerical drift.)
    EXPECT_GT(c, kC0 * kLinear * 1.10)
        << "conc matches the LINEAR product — binding did not engage";
    std::remove("_r4_exp.inp");
    std::remove("_r4_inert.rxn");
}

// ---------------------------------------------------------------------------
// Gate 3 — MSX FORMULA species reads the element's pollutant (PUSH_POLLUT).
// ---------------------------------------------------------------------------
TEST_F(ReactionLegacyBindingTest, MsxFormulaReadsPollutant) {
    write_rxn("_r4_form.rxn", "[REACTION_SPECIES]\nBULK X MG\n"
                              "[REACTION_TANKS]\nFORMULA X 2.0 * TSS\n");
    write_deck("_r4_form.inp", "org.hydrocouple.openswmm.reactions  config=\"_r4_form.rxn\"");
    ASSERT_NO_FATAL_FAILURE(run_deck("_r4_form.inp", "_r4_form.rpt", "_r4_form.out"));
    const double c = node_conc();
    const auto& ctx = as_cpp_engine(engine_).context();
    ASSERT_FALSE(ctx.reactions.msx_node_conc.empty());
    // X at node 0 == 2 * TSS at node 0, at end of run.
    EXPECT_NEAR(ctx.reactions.msx_node_conc[0], 2.0 * c, 1e-9)
        << "FORMULA over a pollutant reference must track the element value";
    std::remove("_r4_form.inp");
    std::remove("_r4_form.rxn");
}

// ---------------------------------------------------------------------------
// Gate 4 — pollutant kinetics rows are a defined R4b deferral error.
// ---------------------------------------------------------------------------
TEST_F(ReactionLegacyBindingTest, PollutantKineticsRowErrors) {
    write_rxn("_r4_pk.rxn", "[REACTION_SPECIES]\nBULK X MG\n"
                            "[REACTION_TANKS]\nRATE TSS -0.5 * TSS\n");
    write_deck("_r4_pk.inp", "org.hydrocouple.openswmm.reactions  config=\"_r4_pk.rxn\"");
    EXPECT_NE(swmm_engine_open(engine_, "_r4_pk.inp", "_r4_pk.rpt", "_r4_pk.out", nullptr),
              SWMM_OK);
    EXPECT_TRUE(errored(as_cpp_engine(engine_).context(), "pollutant kinetics"));
    std::remove("_r4_pk.inp");
    std::remove("_r4_pk.rxn");
}

// ---------------------------------------------------------------------------
// Gate 5 — RATE MSX species evolve locally, with the R4b transport warning;
// their kinetics may reference pollutants.
// ---------------------------------------------------------------------------
TEST_F(ReactionLegacyBindingTest, RateMsxEvolvesLocallyWithWarning) {
    // R4b (2026-09-01) retired the "not yet transported" warning WITH its
    // condition — routeLegacyMsx advects the element state — so this gate
    // flips: the species still accumulates, and the warning must be GONE
    // (a deleted warning with unchanged behaviour is the failure mode the
    // closeout gates exist for; the transport itself is observed by
    // MsxSpeciesAdvectUnderLegacy in test_quality_closeout_bindings).
    write_rxn("_r4_rate.rxn", "[REACTION_OPTIONS]\nRATE_UNITS SEC\n"
                              "[REACTION_SPECIES]\nBULK X MG\n"
                              "[REACTION_TANKS]\nRATE X 0.001 * TSS\n");
    write_deck("_r4_rate.inp", "org.hydrocouple.openswmm.reactions  config=\"_r4_rate.rxn\"");
    ASSERT_NO_FATAL_FAILURE(run_deck("_r4_rate.inp", "_r4_rate.rpt", "_r4_rate.out"));
    const auto& ctx = as_cpp_engine(engine_).context();
    EXPECT_FALSE(warned(ctx, "not yet transported between elements"))
        << "the R4b deferral warning is back — its condition was retired "
           "2026-09-01";
    ASSERT_FALSE(ctx.reactions.msx_node_conc.empty());
    EXPECT_GT(ctx.reactions.msx_node_conc[0], 0.0)
        << "X accumulates from the TSS-driven source at the node";
    std::remove("_r4_rate.inp");
    std::remove("_r4_rate.rxn");
}

// ---------------------------------------------------------------------------
// Gate 6 — integration failure is loud, actionable, and non-fatal.
// ---------------------------------------------------------------------------
TEST_F(ReactionLegacyBindingTest, FailureIsLoudActionableAndNonFatal) {
    write_rxn("_r4_stiff.rxn",
              "[REACTION_OPTIONS]\nRATE_UNITS SEC\n" // default solver: RK5
              "[REACTION_SPECIES]\nBULK X MG\n"
              "[REACTION_QUALITY]\nGLOBAL X 1.0\n"
              "[REACTION_TANKS]\nRATE X -1000000.0 * X\n");
    write_deck("_r4_stiff.inp", "org.hydrocouple.openswmm.reactions  config=\"_r4_stiff.rxn\"");
    ASSERT_NO_FATAL_FAILURE(run_deck("_r4_stiff.inp", "_r4_stiff.rpt", "_r4_stiff.out"));
    const auto& ctx = as_cpp_engine(engine_).context();
    EXPECT_TRUE(warned(ctx, "SOLVER to ROS2 or BDF2"))
        << "the failure warning must carry the integrator's remedy text";
    ASSERT_FALSE(ctx.reactions.msx_node_conc.empty());
    EXPECT_DOUBLE_EQ(ctx.reactions.msx_node_conc[0], 1.0)
        << "failed element must be left at its prior state, not corrupted";
    std::remove("_r4_stiff.inp");
    std::remove("_r4_stiff.rxn");
}

// ---------------------------------------------------------------------------
// Gate 7 — the in-mix linear decay in updateLinkQuality is zeroed exactly
// once when reactions are active. No node gate can see this: J0 is UPSTREAM
// of C1, so link concentration never feeds back into nodes.conc, and the
// handoff's own falsifier (i) left every delivered gate green.
//
// The claim is bracketed rather than pinned to a magic number: reacting
// links must land ABOVE the legacy run (mix-then-exponential is gentler than
// decay-then-mix) but nowhere near the undecayed value.
//   measured  correct 1.215x legacy | double-decay 0.197x | no decay 26.4x
// ---------------------------------------------------------------------------
TEST_F(ReactionLegacyBindingTest, LinkDecayIsNotDoubleApplied) {
    write_rxn("_r4_lnk.rxn", "[REACTION_SPECIES]\nBULK X MG\n"
                             "[REACTION_PIPES]\nFORMULA X 0.0 * TSS\n");
    write_deck("_r4_lnk_plain.inp", "");
    write_deck("_r4_lnk_rxn.inp", "org.hydrocouple.openswmm.reactions  config=\"_r4_lnk.rxn\"");
    const double legacy = link_conc_of("_r4_lnk_plain.inp");
    const double rxn = link_conc_of("_r4_lnk_rxn.inp");
    ASSERT_GT(legacy, 0.0);
    ASSERT_GT(rxn, 0.0);
    EXPECT_GT(rxn, legacy * 1.10)
        << "link decayed twice — the in-mix k was not zeroed (rxn/legacy = " << rxn / legacy << ")";
    EXPECT_LT(rxn, legacy * 1.50)
        << "link never decayed — reactLegacyLinks did not run (rxn/legacy = " << rxn / legacy
        << ")";
    std::remove("_r4_lnk_plain.inp");
    std::remove("_r4_lnk_rxn.inp");
    std::remove("_r4_lnk.rxn");
}

// ---------------------------------------------------------------------------
// Gate 8 — pipe scope. Gates 2-6 are all [REACTION_TANKS]; without this one
// reactLegacyLinks' MSX half, msx_link_conc and the tank=false integrator
// path are never executed.
// ---------------------------------------------------------------------------
TEST_F(ReactionLegacyBindingTest, MsxPipeScopeFormulaTracksLinkPollutant) {
    write_rxn("_r4_pipe.rxn", "[REACTION_SPECIES]\nBULK X MG\n"
                              "[REACTION_PIPES]\nFORMULA X 3.0 * TSS\n"
                              "[REACTION_TANKS]\nFORMULA X 2.0 * TSS\n");
    write_deck("_r4_pipe.inp", "org.hydrocouple.openswmm.reactions  config=\"_r4_pipe.rxn\"");
    ASSERT_NO_FATAL_FAILURE(run_deck("_r4_pipe.inp", "_r4_pipe.rpt", "_r4_pipe.out"));
    const auto& ctx = as_cpp_engine(engine_).context();
    ASSERT_FALSE(ctx.reactions.msx_link_conc.empty());
    ASSERT_FALSE(ctx.reactions.msx_node_conc.empty());
    // Pipe scope uses the LINK coefficient, tank scope the NODE one — a
    // scope mix-up would make one of these track the wrong element.
    EXPECT_NEAR(ctx.reactions.msx_link_conc[0], 3.0 * link_conc(), 1e-9);
    EXPECT_NEAR(ctx.reactions.msx_node_conc[0], 2.0 * node_conc(), 1e-9);
    std::remove("_r4_pipe.inp");
    std::remove("_r4_pipe.rxn");
}

// ---------------------------------------------------------------------------
// Hydraulic variables — a FORMULA that returns D, Q, U, RE, US, FF or RH must
// equal the conduit's own hydraulics under every network engine, and the
// tank scope's D the node depth. The section values are recomputed here from
// the circular-segment closed form, so the engine's lookup is checked too.
// ---------------------------------------------------------------------------
// Under the finite volume solver with FV_FRICTION DARCY_WEISBACH, FF and US are that law's, with
// the roughness length derived from the conduit's Manning n; under the default they stay Manning's.
TEST_F(ReactionLegacyBindingTest, FrictionVariablesFollowTheFiniteVolumeFrictionLaw) {
    write_rxn("_r4_fvfric.rxn", "[REACTION_SPECIES]\nBULK XU MG\nBULK XUS MG\nBULK XFF MG\n"
                                "BULK XRH MG\n"
                                "[REACTION_PIPES]\nFORMULA XU U\nFORMULA XUS US\nFORMULA XFF FF\n"
                                "FORMULA XRH RH\n");
    const double n = 0.013, g = 32.2, phi = 1.486, r_full = 1.5 / 4.0;
    const double rough_factor = g * (n / phi) * (n / phi);
    for (const bool darcy : {false, true}) {
        SCOPED_TRACE(darcy ? "DARCY_WEISBACH" : "MANNING");
        const std::string inp = std::string("_r4_fvfric_") + (darcy ? "dw" : "mn") + ".inp";
        write_deck(inp.c_str(), "org.hydrocouple.openswmm.reactions  config=\"_r4_fvfric.rxn\"",
                   std::string("FLOW_ROUTING FV\n") +
                       (darcy ? "FV_FRICTION DARCY_WEISBACH\n" : ""));
        SWMM_Engine e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(e, inp.c_str(), (inp + ".rpt").c_str(), (inp + ".out").c_str(),
                                   nullptr),
                  SWMM_OK);
        ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
        ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
        double elapsed = 0.0;
        int guard = 0;
        do {
            ASSERT_EQ(swmm_engine_step(e, &elapsed), SWMM_OK);
        } while (elapsed > 0.0 && ++guard < 10000);
        const auto& x = as_cpp_engine(e).context().reactions.msx_link_conc;
        ASSERT_GE(x.size(), 4u);
        const double u = x[0], radius = x[3];
        ASSERT_GT(u, 0.0);
        ASSERT_GT(radius, 0.0);
        const double f_manning = 8.0 * rough_factor / std::cbrt(radius);
        const double f_darcy = openswmm::fv::kernels::frictionFactorDW(
            u, radius, openswmm::fv::kernels::roughnessLengthOfManning(rough_factor, r_full));
        const double ff = darcy ? f_darcy : f_manning;
        EXPECT_NEAR(x[2], ff, 1e-9 * ff);
        EXPECT_NEAR(x[1], u * std::sqrt(ff / 8.0), 1e-9 * x[1]);
        EXPECT_GT(std::fabs(f_darcy - f_manning), 0.001 * f_manning);
        swmm_engine_end(e);
        swmm_engine_destroy(e);
    }
}

TEST_F(ReactionLegacyBindingTest, HydraulicVariablesEqualTheConduitHydraulics) {
    // XUSG is the grain shear velocity of the closure library: the Swamee-Jain friction factor
    // for a roughness length KSG (0.001 ft) at the conduit's RH and RE, in place of Manning's.
    write_rxn("_r4_hyd.rxn", "[REACTION_SPECIES]\nBULK XD MG\nBULK XQ MG\nBULK XU MG\n"
                             "BULK XRE MG\nBULK XUS MG\nBULK XFF MG\nBULK XRH MG\nBULK XUSG MG\n"
                             "[REACTION_COEFFICIENTS]\nCONSTANT KSG 0.001\n"
                             "[REACTION_TERMS]\n"
                             "FFG 0.25 / LOG10(KSG / (14.8 * RH) + 5.74 / RE^0.9)^2\n"
                             "[REACTION_PIPES]\nFORMULA XD D\nFORMULA XQ Q\nFORMULA XU U\n"
                             "FORMULA XRE RE\nFORMULA XUS US\nFORMULA XFF FF\nFORMULA XRH RH\n"
                             "FORMULA XUSG U * SQRT(FFG / 8)\n"
                             "[REACTION_TANKS]\nFORMULA XD D\n");
    for (const char* solver : {"LEGACY", "EULERIAN_ARD", "LAGRANGIAN"}) {
        SCOPED_TRACE(solver);
        const std::string inp = std::string("_r4_hyd_") + solver + ".inp";
        write_deck(inp.c_str(), "org.hydrocouple.openswmm.reactions  config=\"_r4_hyd.rxn\"",
                   std::string("QUALITY_SOLVER ") + solver + "\n");
        SWMM_Engine e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(e, inp.c_str(), (inp + ".rpt").c_str(), (inp + ".out").c_str(),
                                   nullptr),
                  SWMM_OK);
        ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
        ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
        double elapsed = 0.0;
        int guard = 0;
        do {
            ASSERT_EQ(swmm_engine_step(e, &elapsed), SWMM_OK);
        } while (elapsed > 0.0 && ++guard < 10000);
        const auto& ctx = as_cpp_engine(e).context();
        const double y = ctx.links.depth[0], q = std::abs(ctx.links.flow[0]);
        ASSERT_GT(y, 0.0);
        ASSERT_GT(q, 0.0);
        const double dia = 1.5, n = 0.013, g = 32.2, phi = 1.486, nu = 1.1e-5;
        const double theta = 2.0 * std::acos(1.0 - 2.0 * y / dia);
        const double area = dia * dia / 8.0 * (theta - std::sin(theta));
        const double radius = area / (dia * theta / 2.0);
        const double u = q / area;
        const double us = u * n * std::sqrt(g) / (phi * std::pow(radius, 1.0 / 6.0));
        const auto& x = ctx.reactions.msx_link_conc;
        ASSERT_GE(x.size(), 6u);
        EXPECT_NEAR(x[0], y, 1e-12);
        EXPECT_NEAR(x[1], q, 1e-12);
        // The engine reads the tabulated circular section: 1 % covers the table.
        EXPECT_NEAR(x[2], u, 0.01 * u);
        EXPECT_NEAR(x[3], 4.0 * radius * u / nu, 0.01 * x[3]);
        EXPECT_NEAR(x[4], us, 0.01 * us);
        EXPECT_NEAR(x[5], 8.0 * us * us / (u * u), 0.01 * x[5]);
        // Uniform-flow identity: US = sqrt(g R S_f) with the Manning friction slope.
        const double sf = n * n * x[2] * x[2] / (phi * phi * std::pow(radius, 4.0 / 3.0));
        EXPECT_NEAR(x[4], std::sqrt(g * radius * sf), 0.01 * us);
        ASSERT_GE(x.size(), 8u);
        EXPECT_NEAR(x[6], radius, 0.01 * radius);
        EXPECT_NEAR(x[6], x[3] * nu / (4.0 * x[2]), 1e-9 * x[6]); // RE = 4 RH U / nu
        const double lg = std::log10(0.001 / (14.8 * x[6]) + 5.74 / std::pow(x[3], 0.9));
        EXPECT_NEAR(x[7], x[2] * std::sqrt(0.25 / (lg * lg) / 8.0), 1e-9 * x[7]);
        // A grain roughness smoother than the pipe carries less shear than Manning's total.
        EXPECT_LT(x[7], x[4]);
        EXPECT_GT(x[7], 0.0);
        ASSERT_FALSE(ctx.reactions.msx_node_conc.empty());
        EXPECT_NEAR(ctx.reactions.msx_node_conc[0], ctx.nodes.depth[0], 1e-12);
        swmm_engine_end(e);
        swmm_engine_destroy(e);
    }
}

// The same variables in a metric project are in metres and CMS, as treatment expressions are.
TEST_F(ReactionLegacyBindingTest, HydraulicVariablesAreInProjectUnits) {
    write_rxn("_r4_hyd_si.rxn", "[REACTION_SPECIES]\nBULK XD MG\nBULK XQ MG\nBULK XU MG\n"
                                "BULK XRE MG\nBULK XUS MG\nBULK XFF MG\nBULK XRH MG\n"
                                "[REACTION_PIPES]\nFORMULA XD D\nFORMULA XQ Q\nFORMULA XU U\n"
                                "FORMULA XRE RE\nFORMULA XUS US\nFORMULA XFF FF\n"
                                "FORMULA XRH RH\n"
                                "[REACTION_TANKS]\nFORMULA XD D\n");
    write_deck("_r4_hyd_si.inp", "org.hydrocouple.openswmm.reactions  config=\"_r4_hyd_si.rxn\"",
               "FLOW_UNITS CMS\n");
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, "_r4_hyd_si.inp", "_r4_hyd_si.rpt", "_r4_hyd_si.out", nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double elapsed = 0.0;
    int guard = 0;
    do {
        ASSERT_EQ(swmm_engine_step(e, &elapsed), SWMM_OK);
    } while (elapsed > 0.0 && ++guard < 10000);
    const auto& ctx = as_cpp_engine(e).context();
    const double ft = 0.3048; // m; internal state is ft and cfs
    const double y = ctx.links.depth[0], q = std::abs(ctx.links.flow[0]);
    ASSERT_GT(y, 0.0);
    ASSERT_GT(q, 0.0);
    const auto& x = ctx.reactions.msx_link_conc;
    ASSERT_GE(x.size(), 6u);
    EXPECT_NEAR(x[0], y * ft, 1e-12);
    EXPECT_NEAR(x[1], q * 0.02832, 1e-12); // the engine's cfs-to-CMS factor
    ASSERT_GT(x[2], 0.0);
    // The dimensionless pair is unit-free: FF = 8 (US / U)^2 and RE = 4 R U / nu in ft.
    EXPECT_NEAR(x[5], 8.0 * x[4] * x[4] / (x[2] * x[2]), 1e-9 * x[5]);
    const auto xs =
        openswmm::link::buildXSectParams(ctx.links, 0, &ctx.transect_tables, &ctx.cheb_sections);
    EXPECT_NEAR(x[2], q / openswmm::xsect::getAofY(xs, y) * ft, 1e-9 * x[2]);
    EXPECT_NEAR(x[3], 4.0 * openswmm::xsect::getRofY(xs, y) * (x[2] / ft) / 1.1e-5, 1e-9 * x[3]);
    ASSERT_GE(x.size(), 7u);
    EXPECT_NEAR(x[6], openswmm::xsect::getRofY(xs, y) * ft, 1e-12);
    ASSERT_FALSE(ctx.reactions.msx_node_conc.empty());
    EXPECT_NEAR(ctx.reactions.msx_node_conc[0], ctx.nodes.depth[0] * ft, 1e-12);
    swmm_engine_end(e);
    swmm_engine_destroy(e);
}

// ---------------------------------------------------------------------------
// Gate 9 — an MSX-only model (no [POLLUTANTS]) still reacts. The step loop
// gated the whole quality stage on `n_pollutants() > 0`, so before R4
// validation such a deck ran to completion with nothing reacted and nothing
// reported.
// ---------------------------------------------------------------------------
TEST_F(ReactionLegacyBindingTest, MsxOnlyModelWithoutPollutantsStillReacts) {
    write_rxn("_r4_only.rxn", "[REACTION_OPTIONS]\nRATE_UNITS SEC\n"
                              "[REACTION_SPECIES]\nBULK X MG\n"
                              "[REACTION_QUALITY]\nGLOBAL X 1.0\n"
                              "[REACTION_TANKS]\nRATE X 0.001 * X\n");
    write_deck("_r4_only.inp", "org.hydrocouple.openswmm.reactions  config=\"_r4_only.rxn\"", "",
               /*pollutants=*/false);
    ASSERT_NO_FATAL_FAILURE(run_deck("_r4_only.inp", "_r4_only.rpt", "_r4_only.out"));
    const auto& ctx = as_cpp_engine(engine_).context();
    ASSERT_EQ(ctx.n_pollutants(), 0);
    ASSERT_FALSE(ctx.reactions.msx_node_conc.empty())
        << "MSX state was never even sized — the quality stage never ran";
    // X' = +0.001*X over 120 s from 1.0 ⇒ exp(0.12) = 1.1275.
    EXPECT_NEAR(ctx.reactions.msx_node_conc[0], std::exp(0.12), 1e-4);
    std::remove("_r4_only.inp");
    std::remove("_r4_only.rxn");
}

// ---------------------------------------------------------------------------
// Gate 10 — configurations in which NO engine runs the component say so.
// Both were silent before R4 validation: the user writes a .rxn file, the
// run completes, and nothing reacted.
// ---------------------------------------------------------------------------
TEST_F(ReactionLegacyBindingTest, BypassedBindingIsAnnounced) {
    write_rxn("_r4_byp.rxn", "[REACTION_OPTIONS]\nRATE_UNITS SEC\n"
                             "[REACTION_SPECIES]\nBULK X MG\n"
                             "[REACTION_TANKS]\nRATE X 0.001 * TSS\n");
    const std::string pc = "org.hydrocouple.openswmm.reactions  config=\"_r4_byp.rxn\"";

    write_deck("_r4_byp_ard.inp", pc, "QUALITY_SOLVER EULERIAN_ARD\n");
    ASSERT_EQ(
        swmm_engine_open(engine_, "_r4_byp_ard.inp", "_r4_byp_ard.rpt", "_r4_byp_ard.out", nullptr),
        SWMM_OK);
    // E4/R6: EULERIAN_ARD is no longer a bypass — the ARD engine runs its
    // own reaction binding with MSX species transported on the mesh, so the
    // R4-era "does not yet run reactions" warning must be GONE. The
    // positive coverage (reactions actually running under ARD) lives in
    // test_reaction_ard_binding.cpp.
    EXPECT_FALSE(warned(as_cpp_engine(engine_).context(), "does not yet run reactions"))
        << "the retired R4-era EULERIAN_ARD bypass warning still fires";

    // A second engine — the fixture's is already open on the ARD deck.
    SWMM_Engine e2 = swmm_engine_create();
    write_deck("_r4_byp_ign.inp", pc, "IGNORE_QUALITY YES\n");
    ASSERT_EQ(
        swmm_engine_open(e2, "_r4_byp_ign.inp", "_r4_byp_ign.rpt", "_r4_byp_ign.out", nullptr),
        SWMM_OK);
    EXPECT_TRUE(warned(as_cpp_engine(e2).context(), "IGNORE_QUALITY is YES"));
    swmm_engine_destroy(e2);

    std::remove("_r4_byp_ard.inp");
    std::remove("_r4_byp_ign.inp");
    std::remove("_r4_byp.rxn");
}

// ---------------------------------------------------------------------------
// Tank fill-and-drain continuity: a storage unit filling from empty and
// draining again through a head-dependent outlet, with a first-order RATE
// law in tank scope. The species ledger must close: inflow = outflow +
// reacted + stored. Decks, .rxn files and reports stay in the test data
// directory (_r4_tank_*) for review.
//
// The tank is 0.4 m2, below DYNWAVE's default 1.167 m2 (12.566 ft2)
// MIN_SURFAREA. With the default, the depth update uses the floor while
// nodes.volume comes from the 0.4 m2 storage curve, so the tank holds
// ~2.9x the water its curve reports and nothing that weights by that
// volume closes (14.6% at k = 2/h; legacy EPA SWMM reports the same 14.655%
// for a Kdecay pollutant in this tank). The closure gate therefore sets
// MIN_SURFAREA to the tank area; the second gate pins the cause.
// ---------------------------------------------------------------------------
void write_tank_deck(const std::string& stem, double k_per_hour, const std::string& options) {
    std::ofstream f(stem + ".inp");
    f << "[TITLE]\nReaction tank fill-and-drain continuity\n\n[OPTIONS]\n"
      << "FLOW_UNITS LPS\nFLOW_ROUTING DYNWAVE\nQUALITY_SOLVER LEGACY\n"
      << "START_DATE 01/01/2026\nSTART_TIME 00:00:00\n"
      << "END_DATE 01/01/2026\nEND_TIME 06:00:00\n"
      << "ROUTING_STEP 10\nREPORT_STEP 00:05:00\n"
      << options << "\n"
      << "[STORAGE]\nTank 10 2 0 FUNCTIONAL 0 0 0.4 0 0\n\n"
      << "[OUTFALLS]\nOut 9 FREE NO\n\n"
      << "[OUTLETS]\nO1 Tank Out 0 FUNCTIONAL/DEPTH 0.143 0.5 NO\n\n"
      << "[INFLOWS]\nTank FLOW qin FLOW 1.0 1.0\n\n"
      << "[TIMESERIES]\nqin 0:00 0.0927\nqin 2:30 0.0927\nqin 2:31 0\nqin 6:00 0\n\n"
      << "[PROCESS_COMPONENTS]\norg.hydrocouple.openswmm.reactions config=\"" << stem
      << ".rxn\"\n\n[REPORT]\nINPUT NO\nNODES ALL\nLINKS ALL\n";
    std::ofstream c(stem + ".rxn");
    c << "[REACTION_OPTIONS]\nRATE_UNITS HR\n"
      << "[REACTION_SPECIES]\nBULK TSS MG\n"
      << "[REACTION_COEFFICIENTS]\nCONSTANT k " << k_per_hour << "\n"
      << "[REACTION_TANKS]\nRATE TSS -k*TSS\n"
      << "[REACTION_SOURCES]\nCONC Tank TSS 186\n";
}

TEST_F(ReactionLegacyBindingTest, TankFillAndDrainConservesReactingSpecies) {
    for (const int k : {0, 2, 20, 200}) {
        TearDown();
        SetUp();
        const std::string stem = "_r4_tank_k" + std::to_string(k);
        write_tank_deck(stem, k, "MIN_SURFAREA 0.4\n");
        ASSERT_NO_FATAL_FAILURE(
            run_deck((stem + ".inp").c_str(), (stem + ".rpt").c_str(), (stem + ".out").c_str()));
        const auto& ctx = as_cpp_engine(engine_).context();
        const auto& rx = ctx.reactions;
        const auto& led = rx.msx_ledger;
        ASSERT_TRUE(led.armed);
        ASSERT_EQ(rx.n_species(), 1);
        EXPECT_FALSE(warned(ctx, "is below MIN_SURFAREA"));
        // Node 0 is the tank; the outlet holds no water.
        const double stored = led.final_dry[0] + rx.msx_node_conc[0] * ctx.nodes.volume[0];
        const double inflow = led.inflow[0] + led.init[0] + led.clamped[0];
        ASSERT_GT(inflow, 0.0);
        const double out = led.outflow[0] + led.flooding[0] + led.seepage[0];
        // First order in the routing step (the outlet carries the tank's
        // previous-step concentration): 0.13% at 10 s, 0.01% at 1 s.
        EXPECT_NEAR(out + led.reacted[0] + stored, inflow, 0.0025 * inflow)
            << "k = " << k << "/h: outflow " << out << " reacted " << led.reacted[0] << " stored "
            << stored;
        if (k == 0)
            EXPECT_EQ(led.reacted[0], 0.0);
        else
            EXPECT_GT(led.reacted[0], 0.25 * inflow) << "k = " << k << "/h";
    }
}

TEST_F(ReactionLegacyBindingTest, TankBelowMinSurfAreaHoldsMoreWaterThanItsCurve) {
    // Default MIN_SURFAREA: the limitation Chapter 8 §8.5.1 states. At the
    // end of the inflow the water the tank holds (inflow - outflow) exceeds
    // the storage-curve volume the quality step uses by MIN_SURFAREA / area.
    const std::string stem = "_r4_tank_minsurf";
    write_tank_deck(stem, 2, "");
    ASSERT_EQ(swmm_engine_open(engine_, (stem + ".inp").c_str(), (stem + ".rpt").c_str(),
                               (stem + ".out").c_str(), nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(engine_), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(engine_, 1), SWMM_OK);
    const auto& ctx = as_cpp_engine(engine_).context();
    EXPECT_TRUE(warned(ctx, "Storage unit Tank: surface area at full depth (0.4 m2) is below "
                            "MIN_SURFAREA (1.167 m2)"));
    double elapsed = 0.0, ratio = 0.0;
    do {
        ASSERT_EQ(swmm_engine_step(engine_, &elapsed), SWMM_OK);
        if (ratio == 0.0 && elapsed >= 2.5 / 24.0)
            ratio = (ctx.mass_balance.routing_external - ctx.mass_balance.routing_outflow) /
                    ctx.nodes.volume[0];
    } while (elapsed > 0.0);
    ASSERT_EQ(swmm_engine_end(engine_), SWMM_OK);
    const double floor_m2 = 12.566 * 0.3048 * 0.3048; // constants::MIN_SURFAREA
    EXPECT_NEAR(ratio, floor_m2 / 0.4, 0.02 * floor_m2 / 0.4);

    const auto& led = ctx.reactions.msx_ledger;
    const double stored = led.final_dry[0] + ctx.reactions.msx_node_conc[0] * ctx.nodes.volume[0];
    const double residual = 1.0 - (led.outflow[0] + led.reacted[0] + stored) / led.inflow[0];
    EXPECT_GT(residual, 0.10) << "the species ledger closed below MIN_SURFAREA: "
                                 "update §8.5.1 and the closure gate above";
}

} // namespace

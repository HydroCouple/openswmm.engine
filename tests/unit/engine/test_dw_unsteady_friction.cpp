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
 * @file      test_dw_unsteady_friction.cpp
 * @brief     Gates for the dynamic wave unsteady-friction terms (issue #156 P3).
 *
 * @details Valve-closure fixture under DYNWAVE (post-closure mass-oscillation
 *          damping — DW resolves the oscillation, not the acoustic front):
 *          bit-inertness of NONE, damping with k3 > 0 under SLOT and
 *          engagement + boundedness under EXTRAN (the two celerity arms),
 *          k3-monotonicity, stability at the
 *          paper's sweep ceiling, discrete-rest bit-identity, and Picard
 *          health (trials do not degrade — the dqdh consistency gate U-G6).
 *          Plan: plans/MIXED_FLOW_CLOSURES_TPA_UF_PLAN_2026-08-29.md §3.4/§3.5.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_nodes.h>
#include <openswmm/engine/openswmm_links.h>

namespace fs = std::filesystem;

namespace {

const char* kOutDir = "dw_uf_out";

/**
 * @brief Create the fixture output directory and form one artifact filename.
 *
 * Creates missing output-root directories and propagates filesystem errors. Does not
 * create/truncate the artifact, sanitize name or create arbitrary nested parents; no
 * current-directory change occurs.
 *
 * @param[in] name Raw filename/path appended below kOutDir; caller chooses a safe fixture
 *     destination.
 * @return Owned native path string.
 */
std::string outPath(const std::string& name) {
    fs::create_directories(kOutDir);
    return (fs::path(kOutDir) / name).string();
}

// Reservoir (FIXED 15 ft) -> 200 ft of 1-ft pipe -> surcharged junction ->
// orifice valve -> free outfall; valve slams shut at t = 60 s. JV rides at
// 13 ft on a 1-ft pipe, so the EXTRAN dQ/dH (or slot) surcharge machinery is
// exercised on every step — dqdh consistency is structural to this fixture.
/**
 * @brief Construct a pressurized four-pipe chain of 12.566 ft2 manholes with a rapidly closing
 *        downstream valve.
 *
 * Seeds heads/flows and multiple pipe segments to expose cross-link velocity gradients; text
 * construction does not run hydraulics or validate overrides.
 *
 * @param[in] surcharge Raw SURCHARGE_METHOD token, normally EXTRAN or SLOT.
 * @param[in] extra Raw additional option lines inserted after MAX_TRIALS; caller provides newline
 *     delimiters.
 * @param[in] reverse_c3 Declare C_3 in reverse node order with negative initial flow when true.
 * @return Owned ten-minute CFS/DYNWAVE deck with 15 ft upstream fixed stage, quarter-second routing
 *     and a valve closing near 60 s.
 */
std::string valveModel(const std::string& surcharge, const std::string& extra,
                       bool reverse_c3 = false) {
    std::ostringstream ss;
    ss << "[OPTIONS]\n"
          "FLOW_UNITS           CFS\n"
          "FLOW_ROUTING         DYNWAVE\n"
          "SURCHARGE_METHOD     "
       << surcharge << "\n"
       << "START_DATE           01/01/2026\n"
          "START_TIME           00:00:00\n"
          "END_DATE             01/01/2026\n"
          "END_TIME             00:10:00\n"
          "REPORT_STEP          0.5\n"
          "ROUTING_STEP         0.25\n"
          "RULE_STEP            0\n"
          "INERTIAL_DAMPING     NONE\n"
          "NORMAL_FLOW_LIMITED  NEITHER\n"
          "MAX_TRIALS           8\n"
       << extra
       << "\n[STORAGE]\n;;Name Elev MaxDepth InitDepth Shape      A1 A2 A0     SurDepth Fevap\n"
          // The pipe is split into 4 conduits through degree-2 manholes so
          // the cross-link ∂V/∂x stencil is live — a single full conduit has
          // no internal velocity gradient and UF would be pure added inertia
          // (the measured anti-damping case). Each manhole declares the
          // 12.566 ft2 chamber (a 4 ft shaft) that the MIN_SURFAREA floor
          // once lent a simple junction: since the Newton step for
          // slot-sealed junctions (#264) a bare junction is rigid under
          // SLOT, and the chain's compliance that k3 damps must be real.
          "J1     0.0  40.0     13.5      FUNCTIONAL 0  0  12.566 0        0\n"
          "J2     0.0  40.0     13.3      FUNCTIONAL 0  0  12.566 0        0\n"
          "J3     0.0  40.0     13.1      FUNCTIONAL 0  0  12.566 0        0\n"
          "JV     0.0  40.0     13.0      FUNCTIONAL 0  0  12.566 0        0\n"
          "\n[OUTFALLS]\n;;Name Elev Type  StageData Gated\n"
          "UP     0.0  FIXED 15.0      NO\n"
          "DN     0.0  FREE            NO\n"
          "\n[CONDUITS]\n;;Name From To Length N     Z1 Z2 Q0\n"
          "C_1    UP   J1 50.0   0.013 0  0  2.4\n"
          "C_2    J1   J2 50.0   0.013 0  0  2.4\n"
       // Mirror-symmetry probe (task 5): C_3 declared node-reversed (node2
       // upstream) carries q < 0 for the same physical flow, so the stencil
       // sign tables must map it back into its neighbours' frames (and
       // theirs into its own) for the cross-link ∂V/∂x to survive.
       << (reverse_c3 ? "C_3    J3   J2 50.0   0.013 0  0  -2.4\n"
                      : "C_3    J2   J3 50.0   0.013 0  0  2.4\n")
       << "C_P    J3   JV 50.0   0.013 0  0  2.4\n"
          "\n[ORIFICES]\n;;Name From To Type Offset Cd   Gated CloseTime\n"
          "VALVE  JV   DN SIDE 0.0    0.62 NO    0\n"
          "\n[XSECTIONS]\n;;Link Shape    G1   G2 G3 G4 Barrels\n"
          "C_1    CIRCULAR 1.0  0  0  0  1\n"
          "C_2    CIRCULAR 1.0  0  0  0  1\n"
          "C_3    CIRCULAR 1.0  0  0  0  1\n"
          "C_P    CIRCULAR 1.0  0  0  0  1\n"
          "VALVE  CIRCULAR 0.41 0  0  0  1\n"
          "\n[CONTROLS]\n"
          "RULE VCLOSE\nIF SIMULATION TIME >= 0.016667\n"
          "THEN ORIFICE VALVE SETTING = 0\n";
    return ss.str();
}

// Discretely-at-rest DW deck (flat, uniform level, junctions only).
/**
 * @brief Construct a uniform-level pressurized-at-rest DYNWAVE deck.
 *
 * Builds text only; the high weir satisfies the outfall topology requirement without intended
 * initial overflow. No no-flow property is computed here.
 *
 * @param[in] extra Raw extra option text inserted before junction declarations.
 * @return Owned ten-minute CFS/SLOT deck with two nodes at13 ft depth, 200 ft three-foot pipe and a
 *     high overflow weir.
 */
std::string restModel(const std::string& extra) {
    std::ostringstream ss;
    ss << "[OPTIONS]\n"
          "FLOW_UNITS           CFS\n"
          "FLOW_ROUTING         DYNWAVE\n"
          "SURCHARGE_METHOD     SLOT\n"
          "START_DATE           01/01/2026\n"
          "START_TIME           00:00:00\n"
          "END_DATE             01/01/2026\n"
          "END_TIME             00:10:00\n"
          "REPORT_STEP          5\n"
          "ROUTING_STEP         1\n"
       << extra
       << "\n[JUNCTIONS]\n;;Name Elev MaxDepth InitDepth\n"
          "TA     0.0  40.0     13.0\n"
          "TB     0.0  40.0     13.0\n"
          "\n[OUTFALLS]\n;;Name Elev Type Gated\nO_OUT  0.0  FREE NO\n"
          "\n[WEIRS]\n;;Name From To    Type       CrestHt Cd\n"
          "W_OVF  TB   O_OUT TRANSVERSE 39.5    3.33\n"
          "\n[CONDUITS]\n;;Name From To Length N     Z1 Z2\n"
          "C_P    TA   TB 200.0  0.013 0  0\n"
          "\n[XSECTIONS]\n;;Link Shape     G1  G2 G3 G4 Barrels\n"
          "C_P    CIRCULAR  3.0 0  0  0  1\n"
          "W_OVF  RECT_OPEN 2.0 1.0 0 0\n";
    return ss.str();
}

struct RunResult {
    double late_amp = 0.0; ///< max |head_JV − final| over the last 3 min
    double max_q = 0.0;
    bool ok = false;
};

/**
 * @brief Write/run an unsteady-friction deck and measure peak flow and late depth amplitude.
 *
 * Open failure records failure, destroys handle and returns ok=false. Initialize/start/index checks
 * are nonfatal; step failure records failure and breaks. After end/destruction, any nonempty
 * partial trace sets ok=true, so ok alone does not prove full completion. Getter/end statuses are
 * ignored; elapsed days are converted to seconds for late-window sampling.
 *
 * @param[in] base Artifact basename passed to outPath for .inp/.rpt/.out, overwritten.
 * @param[in] deck Complete input text, copied through an unchecked stream.
 * @param[in] probe_node Non-null existing node whose depth is sampled in feet.
 * @param[in] probe_link Non-null existing link whose signed flow is sampled in CFS.
 * @return Owned result: max absolute flow CFS, maximum depth difference from final sample for
 *     recorded times>=420 s, and ok flag.
 */
RunResult runDeck(const std::string& base, const std::string& deck, const char* probe_node,
                  const char* probe_link) {
    RunResult r;
    const std::string inp = outPath(base + ".inp");
    {
        std::ofstream f(inp);
        f << deck;
    }
    SWMM_Engine e = swmm_engine_create();
    if (swmm_engine_open(e, inp.c_str(), outPath(base + ".rpt").c_str(),
                         outPath(base + ".out").c_str(), nullptr) != 0) {
        ADD_FAILURE() << "open failed: " << swmm_get_last_error_msg(e);
        swmm_engine_destroy(e);
        return r;
    }
    EXPECT_EQ(swmm_engine_initialize(e), 0);
    EXPECT_EQ(swmm_engine_start(e, 1), 0);
    const int nd = swmm_node_index(e, probe_node);
    const int lk = swmm_link_index(e, probe_link);
    EXPECT_GE(nd, 0);
    EXPECT_GE(lk, 0);
    std::vector<std::pair<double, double>> trace;
    double elapsed = 0.0;
    do {
        if (swmm_engine_step(e, &elapsed) != 0) {
            ADD_FAILURE() << "step failed: " << swmm_get_last_error_msg(e);
            break;
        }
        double d = 0.0, q = 0.0;
        swmm_node_get_depth(e, nd, &d);
        swmm_link_get_flow(e, lk, &q);
        r.max_q = std::max(r.max_q, std::fabs(q));
        trace.emplace_back(elapsed * 86400.0, d);
    } while (elapsed > 0.0);
    swmm_engine_end(e);
    swmm_engine_destroy(e);
    if (trace.empty())
        return r;
    const double fin = trace.back().second;
    for (const auto& [t, d] : trace)
        if (t >= 420.0)
            r.late_amp = std::max(r.late_amp, std::fabs(d - fin));
    r.ok = true;
    return r;
}

/**
 * @brief Read a binary artifact into an owned comparison string.
 *
 * No explicit stream status checks; allocation errors propagate.
 *
 * @param[in] p Input file path, unchanged.
 * @return All available bytes, including zero characters; empty can mean empty/unreadable file and
 *     partial reads lack separate status.
 */
std::string fileBytes(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

const char* kUfOn = "UNSTEADY_FRICTION    VITKOVSKY\n"
                    "UF_K3                0.020\n";

class ForcedDwThreads {
    bool had_;
    std::string saved_;

public:
    /**
     * @brief Temporarily force the DYNWAVE worker-count environment override.
     *
     * Captures original SWMM_DW_THREADS presence/value and installs the override. Process-global
     * environment mutation is unsynchronized; caller excludes competitors and does not copy this
     * restoration owner.
     *
     * @param[in] threads Intended supported positive thread count, converted to decimal text without
     *     validation.
     */
    explicit ForcedDwThreads(int threads) {
        const char* old = std::getenv("SWMM_DW_THREADS");
        had_ = old != nullptr;
        if (old)
            saved_ = old;
        set(std::to_string(threads).c_str());
    }
    /**
     * @brief Restore the previous DYNWAVE thread override or its absence.
     *
     * Delegates to set, ignoring platform environment-call statuses; process environment access must be
     * externally serialized.
     */
    ~ForcedDwThreads() { set(had_ ? saved_.c_str() : nullptr); }

private:
    /**
     * @brief Set or remove the process DYNWAVE thread override.
     *
     * Uses _putenv_s on Windows and setenv/unsetenv elsewhere, ignoring return status. No thread
     * synchronization or value validation occurs.
     *
     * @param[in] value Non-null decimal/other override text to install; null removes it (empty value
     *     through _putenv_s on Windows).
     */
    static void set(const char* value) {
#ifdef _WIN32
        _putenv_s("SWMM_DW_THREADS", value ? value : "");
#else
        if (value)
            setenv("SWMM_DW_THREADS", value, 1);
        else
            unsetenv("SWMM_DW_THREADS");
#endif
    }
};

// Compare binary64 API state every routing step, including the valve closure.
// The force override deliberately crosses worker boundaries on this small
// fixture; the ordinary model-size policy would keep it serial.
/**
 * @brief Run a forced-thread valve case and record binary64 API state at every step.
 *
 * Enables unsteady friction, writes THREADS1 while forcing the environment override, shortens deck
 * to2 min, then steps at most 10000 calls with no binary output. Failures record GoogleTest
 * diagnostics; creation/open/init/start failure returns empty, while later errors can return a
 * partial trace. Checks elapsed completion/finiteness, ends/destroys engine and restores the
 * process override.
 *
 * @param[in] name Artifact basename under outPath; input/report files are overwritten.
 * @param[in] surcharge Raw surcharge method forwarded to valveModel.
 * @param[in] threads Requested SWMM_DW_THREADS override, restored by scope exit.
 * @return Owned flattened records: elapsed days, six node depths ft in J1/J2/J3/JV/UP/DN order,
 *     then five flows CFS in C_1/C_2/C_3/C_P/VALVE order.
 */
std::vector<double> threadedTrace(const std::string& name, const std::string& surcharge,
                                  int threads) {
    ForcedDwThreads force(threads);
    std::string deck = valveModel(surcharge, std::string(kUfOn) + "THREADS 1\n");
    const auto pos = deck.find("00:10:00");
    EXPECT_NE(pos, std::string::npos);
    if (pos == std::string::npos)
        return {};
    deck.replace(pos, 8, "00:02:00");
    const std::string inp = outPath(name + ".inp");
    {
        std::ofstream f(inp);
        f << deck;
    }
    SWMM_Engine e = swmm_engine_create();
    if (!e) {
        ADD_FAILURE() << "engine creation failed";
        return {};
    }
    if (swmm_engine_open(e, inp.c_str(), outPath(name + ".rpt").c_str(), nullptr, nullptr) != 0 ||
        swmm_engine_initialize(e) != 0 || swmm_engine_start(e, 0) != 0) {
        ADD_FAILURE() << swmm_get_last_error_msg(e);
        swmm_engine_destroy(e);
        return {};
    }
    std::vector<int> nodes, links;
    for (const char* id : {"J1", "J2", "J3", "JV", "UP", "DN"})
        nodes.push_back(swmm_node_index(e, id));
    for (const char* id : {"C_1", "C_2", "C_3", "C_P", "VALVE"})
        links.push_back(swmm_link_index(e, id));
    std::vector<double> trace;
    double elapsed = 0.0;
    for (int step = 0; step < 10000; ++step) {
        const int rc = swmm_engine_step(e, &elapsed);
        EXPECT_EQ(rc, 0) << swmm_get_last_error_msg(e);
        if (rc != 0)
            break;
        trace.push_back(elapsed);
        for (int n : nodes) {
            double value = 0.0;
            EXPECT_EQ(swmm_node_get_depth(e, n, &value), 0);
            EXPECT_TRUE(std::isfinite(value));
            trace.push_back(value);
        }
        for (int l : links) {
            double value = 0.0;
            EXPECT_EQ(swmm_link_get_flow(e, l, &value), 0);
            EXPECT_TRUE(std::isfinite(value));
            trace.push_back(value);
        }
        if (elapsed == 0.0)
            break;
    }
    EXPECT_EQ(elapsed, 0.0);
    EXPECT_EQ(swmm_engine_end(e), 0);
    swmm_engine_destroy(e);
    return trace;
}

} // namespace

TEST(DwUnsteadyFriction, ThreadedStencilMatchesSerialBits) {
    SWMM_ThreadInfo info{};
    ASSERT_EQ(swmm_get_thread_info(&info), 0);
    if (!info.omp_available)
        GTEST_SKIP() << "requires an OpenMP build";
    for (const std::string closure : {"SLOT", "EXTRAN"}) {
        const auto reference = threadedTrace("uf_threads_" + closure + "_serial", closure, 1);
        ASSERT_GT(reference.size(), 12u);
        for (int threads : {2, 4}) {
            for (int repeat = 0; repeat < 2; ++repeat) {
                SCOPED_TRACE(closure + " threads=" + std::to_string(threads) +
                             " repeat=" + std::to_string(repeat));
                const auto candidate =
                    threadedTrace("uf_threads_" + closure + "_" + std::to_string(threads) + "_" +
                                      std::to_string(repeat),
                                  closure, threads);
                ASSERT_EQ(reference.size(), candidate.size());
                EXPECT_EQ(std::memcmp(reference.data(), candidate.data(),
                                      reference.size() * sizeof(double)),
                          0);
            }
        }
    }
}

TEST(DwUnsteadyFriction, NoneIsBitIdenticalToAbsent) {
    const auto a = runDeck("dw_absent", valveModel("SLOT", ""), "JV", "C_P");
    const auto b = runDeck("dw_none",
                           valveModel("SLOT", "UNSTEADY_FRICTION    NONE\n"
                                              "UF_K3                0.02\n"),
                           "JV", "C_P");
    ASSERT_TRUE(a.ok && b.ok);
    EXPECT_EQ(fileBytes(outPath("dw_absent.out")), fileBytes(outPath("dw_none.out")))
        << "UNSTEADY_FRICTION NONE must be bit-inert under DYNWAVE (U-G7)";
}

TEST(DwUnsteadyFriction, DiscreteRestIsBitIdentical) {
    const auto a = runDeck("dw_rest_base", restModel(""), "TA", "C_P");
    const auto b = runDeck("dw_rest_on", restModel(kUfOn), "TA", "C_P");
    ASSERT_TRUE(a.ok && b.ok);
    EXPECT_EQ(fileBytes(outPath("dw_rest_base.out")), fileBytes(outPath("dw_rest_on.out")));
}

TEST(DwUnsteadyFriction, ValveClosureK3DampsUnderSlot) {
    const auto base = runDeck("dw_slot_k0", valveModel("SLOT", ""), "JV", "C_P");
    const auto damped = runDeck("dw_slot_k20", valveModel("SLOT", kUfOn), "JV", "C_P");
    ASSERT_TRUE(base.ok && damped.ok);
    ASSERT_GT(base.late_amp, 1e-4) << "fixture must still be oscillating in the late window";
    EXPECT_LT(damped.late_amp, base.late_amp)
        << "k3=0.02 must damp the post-closure oscillation (SLOT celerity arm)";
}

TEST(DwUnsteadyFriction, ValveClosureK3EngagesAndStaysBoundedUnderExtran) {
    // No damping-order gate under EXTRAN: a surcharged EXTRAN node has no
    // storage, so this fixture has no post-closure mass oscillation. Every
    // conduit is under the UF dead band from t ~ 66 s and JV's ringing decays
    // to ~1e-9 ft by 300 s; the 420 s+ window holds only legacy's sign-flip
    // under-relaxation kick (q = +/-0.001 cfs, dwflow.c) at a phase-random
    // time, so damped-vs-base late_amp is a coin toss (it inverted when
    // 259a0ed made the bit-exact kernels the default). What EXTRAN can
    // promise: k3 engages during the surge and stays bounded.
    const auto base = runDeck("dw_ext_k0", valveModel("EXTRAN", ""), "JV", "C_P");
    const auto damped = runDeck("dw_ext_k20", valveModel("EXTRAN", kUfOn), "JV", "C_P");
    ASSERT_TRUE(base.ok && damped.ok);
    EXPECT_NE(fileBytes(outPath("dw_ext_k0.out")), fileBytes(outPath("dw_ext_k20.out")))
        << "k3=0.02 must engage the EXTRAN (frozen-width) celerity arm";
    EXPECT_TRUE(std::isfinite(damped.late_amp));
    EXPECT_LT(damped.max_q, 500.0) << "no blowup under EXTRAN";
    // With bare junctions the sign-flip restarts measured <= 0.026 ft across
    // k3 in {0, 0.005..0.045} and ROUTING_STEP {0.2, 0.25, 0.3}. The 12.566 ft2
    // chambers give the chain real compliance under EXTRAN too: late_amp is
    // 0.123 ft (k3 0) and 0.119 ft (k3 0.02) on a 13 ft head; 0.2 ft still
    // catches sustained growth.
    EXPECT_LT(damped.late_amp, 0.2) << "base=" << base.late_amp << " damped=" << damped.late_amp;
}

TEST(DwUnsteadyFriction, DampingMonotoneInK3) {
    const auto k5 = runDeck("dw_slot_k05",
                            valveModel("SLOT", "UNSTEADY_FRICTION    VITKOVSKY\n"
                                               "UF_K3                0.005\n"),
                            "JV", "C_P");
    const auto k20 = runDeck("dw_slot_k20b", valveModel("SLOT", kUfOn), "JV", "C_P");
    ASSERT_TRUE(k5.ok && k20.ok);
    EXPECT_LE(k20.late_amp, k5.late_amp * 1.001);
}

TEST(DwUnsteadyFriction, StableAtPaperMaxK3) {
    const auto r = runDeck("dw_slot_k45",
                           valveModel("SLOT", "UNSTEADY_FRICTION    VITKOVSKY\n"
                                              "UF_K3                0.045\n"),
                           "JV", "C_P");
    ASSERT_TRUE(r.ok);
    EXPECT_TRUE(std::isfinite(r.late_amp));
    EXPECT_LT(r.max_q, 500.0) << "no blowup at k3=0.045 (U-G5)";
}

TEST(DwUnsteadyFriction, SemiImplicitNodeContinuityComposes) {
    // U-G6 flavor: the k3-widened denominator feeds dqdh_, which feeds the
    // SEMI_IMPLICIT node update — the pairing must run clean and damp the
    // same direction.
    const auto base = runDeck(
        "dw_semi_k0", valveModel("SLOT", "NODE_CONTINUITY      SEMI_IMPLICIT\n"), "JV", "C_P");
    const auto damped = runDeck("dw_semi_k20",
                                valveModel("SLOT", "NODE_CONTINUITY      SEMI_IMPLICIT\n"
                                                   "UNSTEADY_FRICTION    VITKOVSKY\n"
                                                   "UF_K3                0.020\n"),
                                "JV", "C_P");
    ASSERT_TRUE(base.ok && damped.ok);
    EXPECT_LE(damped.late_amp, base.late_amp * 1.001);
}

TEST(DwUnsteadyFriction, MirrorSymmetryOnReversedConduit) {
    // Task-5 gate (P3 verification): declaring C_3 node-reversed (node2
    // upstream, q < 0 for the same physical flow) must leave the UF damping
    // intact and equal to the aligned deck within tolerance — this is the
    // behavioral gate on the uf_sg_up_/uf_sg_dn_ sign tables. A flipped sign
    // table reads the neighbour velocity with the wrong sense, manufactures a
    // spurious |∂V/∂x| ≈ 2|v| gradient, and moves late_amp far outside the
    // band (falsifier 7b).
    const auto al_base = runDeck("dw_mir_al_k0", valveModel("SLOT", ""), "JV", "C_P");
    const auto al_damp = runDeck("dw_mir_al_k20", valveModel("SLOT", kUfOn), "JV", "C_P");
    const auto rv_base = runDeck("dw_mir_rv_k0", valveModel("SLOT", "", true), "JV", "C_P");
    const auto rv_damp = runDeck("dw_mir_rv_k20", valveModel("SLOT", kUfOn, true), "JV", "C_P");
    ASSERT_TRUE(al_base.ok && al_damp.ok && rv_base.ok && rv_damp.ok);
    // Damping must still occur on the reversed deck…
    ASSERT_GT(rv_base.late_amp, 1e-4);
    EXPECT_LT(rv_damp.late_amp, rv_base.late_amp)
        << "k3=0.02 must damp with a node-reversed conduit in the chain";
    // …and must agree with the aligned deck. Measured (P3 verification,
    // certified build): the fully-surcharged fixture is EXACTLY antisymmetric
    // under reversal — al_damp = rv_damp = 0.1010545191678851 bit-for-bit
    // (sig = 0 when closed-full, so every momentum term flips sign cleanly,
    // and the sign-mapped stencil preserves that). 1e-6 relative keeps the
    // gate robust to benign FP reshuffles while a flipped sign table (which
    // manufactures a spurious ~2|v| gradient) fails it by orders of
    // magnitude (falsifier 7b).
    EXPECT_NEAR(rv_damp.late_amp, al_damp.late_amp, 1e-6 * al_damp.late_amp + 1e-12)
        << "aligned damped=" << al_damp.late_amp << " reversed damped=" << rv_damp.late_amp
        << " (aligned base=" << al_base.late_amp << " reversed base=" << rv_base.late_amp << ")";
}

TEST(DwUnsteadyFriction, SingleLinkGetsNoStencilAndNoDamping) {
    // Plan §3.4 amendment (a), pinned: a single full conduit has equal end
    // areas, the within-link |v2−v1| estimator is structurally zero, and both
    // stencil sides are -1 (UP is an outfall; JV carries the orifice, and any
    // non-conduit attachment disqualifies the node) — so UF is added inertia
    // only and must NOT produce the cross-link damping. This is also the
    // death-free behavioural assertion that an orifice-bearing junction maps
    // to -1: were JV misclassified as a simple conduit junction, the gather
    // would index the conduit tile with the orifice's (invalid) slot.
    std::string base_deck = valveModel("SLOT", "");
    std::string uf_deck = valveModel("SLOT", kUfOn);
    auto singleLink = [](std::string d) {
        // Collapse the 4-conduit chain to one 200 ft conduit UP -> JV.
        auto cut = [&d](const std::string& from, const std::string& to) {
            const auto b = d.find(from);
            ASSERT_NE(b, std::string::npos) << from;
            const auto e = d.find(to, b);
            ASSERT_NE(e, std::string::npos) << to;
            d.erase(b, e - b);
        };
        cut("J1     0.0", "JV     0.0");
        cut("C_1    UP   J1", "C_P    J3   JV");
        d.replace(d.find("C_P    J3   JV 50.0"), std::string("C_P    J3   JV 50.0").size(),
                  "C_P    UP   JV 200.");
        cut("C_1    CIRCULAR", "C_P    CIRCULAR");
        return d;
    };
    std::string sl_base, sl_uf;
    {
        SCOPED_TRACE("base");
        sl_base = singleLink(base_deck);
    }
    {
        SCOPED_TRACE("uf");
        sl_uf = singleLink(uf_deck);
    }
    const auto b = runDeck("dw_single_k0", sl_base, "JV", "C_P");
    const auto u = runDeck("dw_single_k20", sl_uf, "JV", "C_P");
    ASSERT_TRUE(b.ok && u.ok);
    ASSERT_GT(b.late_amp, 1e-4);
    // No damping benefit without a live stencil (measured: slight ANTI-
    // damping from the added inertia — see plan §3.4 amendment (a)).
    EXPECT_GT(u.late_amp, b.late_amp * 0.90)
        << "single-link UF must not show cross-link damping: base=" << b.late_amp
        << " uf=" << u.late_amp;
}

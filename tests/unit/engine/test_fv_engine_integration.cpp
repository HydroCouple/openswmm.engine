/**
 * @file      test_fv_engine_integration.cpp
 * @brief     Engine-level gates for FLOW_ROUTING FV (plan §6.7).
 *
 * @details Runs the reference drainage model end to end under FV and compares
 *          against the DYNWAVE run of the same file. FV is deliberately NOT
 *          under the legacy bit-parity contract — it is a different
 *          discretization — so the gates here are:
 *
 *            1. routing continuity, where a conservative scheme should BEAT the
 *               implicit solver rather than merely match it;
 *            2. total routed volume, which must agree closely because it is a
 *               property of the network and the forcing, not the scheme;
 *            3. peak flows, at a tolerance that reflects the mesh resolution
 *               actually requested — COARSE mode (one cell per conduit) is
 *               first-order and genuinely diffusive, which is the trade plan
 *               §2.1 states outright;
 *            4. mesh refinement CONVERGENCE toward the DW answer, which is the
 *               gate that would catch a scheme that is merely stable rather
 *               than consistent;
 *            5. `.inp` round-trip of every FV_* key.
 *
 *          All artefacts land in tests/output/fv_engine (CLAUDE.md §4.1).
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
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "../../../src/engine/core/FvOptionRows.hpp"
#include "core/SWMMEngine.hpp"
#include "openswmm/engine/openswmm_engine.h"
#include "openswmm/engine/openswmm_model.h"

namespace fs = std::filesystem;

namespace {

const char* kDataDir = OPENSWMM_FV_TEST_DATA_DIR;

/// The unit-test data tree, which is where the purpose-built process-coverage
/// models live (kDataDir is the shared regression corpus).
const char* kUnitDataDir = OPENSWMM_FV_UNIT_DATA_DIR;

/**
 * @brief Create the configured finite-volume integration artifact directory if needed.
 *
 * Uses the error-code filesystem overload and deliberately ignores directory creation failures;
 * later streams/run assertions expose unusable paths. Existing files are retained.
 * @return OPENSWMM_FV_TEST_OUT_DIR/fv_engine as an owned path string.
 */
std::string outDir() {
    // Absolute: CTest runs this from tests/unit/engine/data, and artefacts must
    // land somewhere a reviewer looks (CLAUDE.md §4.1), not nested under the
    // test-data tree.
    const std::string d = std::string(OPENSWMM_FV_TEST_OUT_DIR) + "/fv_engine";
    std::error_code ec;
    fs::create_directories(d, ec);
    return d;
}

/**
 * @brief Rewrite the Example1 deck with routing/options and a shortened storm window.
 *
 * Records a nonfatal expectation if Example1 cannot open, then continues. Replaces column-zero
 * END_DATE/END_TIME by 01/01/1998 13:30:00. Other lines are copied; missing target lines are not
 * synthesized. Truncates the destination input file and returns its path even when stream
 * creation/write fails; does not run the model or check output stream status. Numeric deck
 * quantities use CFS/feet conventions.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir(); callers choose distinct
 *     filesystem-safe names.
 * @param[in] routing Routing token inserted verbatim into FLOW_ROUTING; intended FV or DYNWAVE,
 *     non-null for pointer arguments.
 * @param[in] extra Option lines inserted after each column-zero FLOW_ROUTING line; may be empty,
 *     with no automatic section insertion.
 * @return Owned path to the generated name.inp in outDir().
 */
std::string writeVariant(const std::string& name, const std::string& routing,
                         const std::vector<std::string>& extra) {
    std::ifstream in(std::string(kDataDir) + "/Example1.inp");
    EXPECT_TRUE(in.good()) << "cannot open the reference model";
    const std::string path = outDir() + "/" + name + ".inp";
    std::ofstream os(path);
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("FLOW_ROUTING", 0) == 0) {
            os << "FLOW_ROUTING         " << routing << "\n";
            for (const auto& e : extra)
                os << e << "\n";
        } else if (line.rfind("END_DATE", 0) == 0) {
            // Truncate to just past the storm peak (12:05). FINE-mode cost
            // scales with 1/dx per unit sim time, so the full 30 h run at the
            // resolutions this test needs would dominate the whole suite; the
            // window kept here still contains the rising limb, the peak and the
            // start of recession, which is what the gates measure.
            os << "END_DATE             01/01/1998\n";
        } else if (line.rfind("END_TIME", 0) == 0) {
            os << "END_TIME             13:30:00\n";
        } else {
            os << line << "\n";
        }
    }
    return path;
}

struct RunResult {
    double continuity_pct = 0.0; ///< routing continuity error (%)
    double outflow_volume =
        0.0; ///< external outflow, penultimate numeric routing-report column (acre-ft for these CFS decks)
    std::map<std::string, double> peak_flow; ///< link → max |flow|
    std::map<std::string, double> max_depth; ///< node → max depth (ft)
    std::map<std::string, double> avg_depth; ///< node → average depth (ft)
    bool parsed = false;
};

/**
 * @brief Extract all fully numeric whitespace tokens from a report line.
 *
 * Uses stod with complete-token consumption; ignores failed/out-of-range conversions. Does not
 * enforce finiteness or limit extraction to a trailing run of tokens.
 *
 * @param[in] line Readable report text; no fixed padding/decimal assumptions are required.
 * @return Owned vector of successfully parsed doubles in token order, including numeric tokens
 *     before the end of the line.
 */
std::vector<double> trailingNumbers(const std::string& line) {
    std::vector<double> v;
    std::istringstream ss(line);
    std::string tok;
    while (ss >> tok) {
        try {
            std::size_t used = 0;
            const double d = std::stod(tok, &used);
            if (used == tok.size())
                v.push_back(d);
        } catch (...) { /* not a number — skip */
        }
    }
    return v;
}

/**
 * @brief Extract routing continuity, external outflow and node/link summary metrics.
 *
 * Unreadable/missing reports return default fields and parsed=false. Uses table headers and two
 * dashed rules to locate data; missing/malformed rows leave defaults or absent map entries. For
 * fixture CFS decks, node depths are feet, peak flows CFS and the penultimate External Outflow
 * numeric column is acre-feet. No complete-report validation or unit conversion occurs.
 *
 * @param[in] rpt Path to the readable textual SWMM report, expected in the fixture report layout.
 * @return Owned RunResult; parsed becomes true when a numeric routing-continuity error is found,
 *     independently of other metric availability.
 */
RunResult parseReport(const std::string& rpt) {
    RunResult r;
    std::ifstream in(rpt);
    if (!in.good())
        return r;
    std::string line;
    bool in_flow_summary = false;
    bool in_depth_summary = false;
    bool in_routing_block = false;
    int header_rows = 0;
    while (std::getline(in, line)) {
        if (line.find("Flow Routing Continuity") != std::string::npos) {
            in_routing_block = true;
        } else if (line.find("Node Depth Summary") != std::string::npos) {
            in_depth_summary = true;
            header_rows = 0;
        } else if (in_depth_summary) {
            if (line.find("---") != std::string::npos) {
                ++header_rows;
                continue;
            }
            if (header_rows < 2)
                continue;
            if (line.empty() || line.find("****") != std::string::npos) {
                in_depth_summary = false;
                continue;
            }
            std::istringstream ss(line);
            std::string name, type;
            double avg = 0.0, mx = 0.0;
            if (ss >> name >> type >> avg >> mx) {
                r.max_depth[name] = mx;
                r.avg_depth[name] = avg;
            }
        } else if (in_routing_block && line.find("External Outflow") != std::string::npos) {
            const auto n = trailingNumbers(line);
            if (n.size() >= 2)
                r.outflow_volume = n[n.size() - 2]; // acre-feet
        } else if (in_routing_block && line.find("Continuity Error (%)") != std::string::npos) {
            // The FIRST continuity block in a SWMM report is RUNOFF quantity,
            // not flow routing — gating on the section header is what makes
            // this read the right number.
            const auto n = trailingNumbers(line);
            if (!n.empty()) {
                r.continuity_pct = n.back();
                r.parsed = true;
            }
            in_routing_block = false;
        } else if (line.find("Link Flow Summary") != std::string::npos) {
            in_flow_summary = true;
            header_rows = 0;
        } else if (in_flow_summary) {
            if (line.find("---") != std::string::npos) {
                ++header_rows;
                continue;
            }
            if (header_rows < 2)
                continue;
            if (line.empty() || line.find("****") != std::string::npos) {
                in_flow_summary = false;
                continue;
            }
            std::istringstream ss(line);
            std::string name, type;
            double flow = 0.0;
            if (ss >> name >> type >> flow)
                r.peak_flow[name] = flow;
        }
    }
    return r;
}

/**
 * @brief Write and run an Example1 routing variant, preserving report/output artifacts.
 *
 * Records a nonfatal engine-status expectation and still attempts report parsing when the run
 * fails. Overwrites name.inp/.rpt/.out beneath outDir(); uses no progress callback.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir(); callers choose distinct
 *     filesystem-safe names.
 * @param[in] routing Routing token inserted verbatim into FLOW_ROUTING; intended FV or DYNWAVE,
 *     non-null for pointer arguments.
 * @param[in] extra Additional option lines passed unchanged to writeVariant().
 * @return Metrics from parsing the generated report, including default/partial fields on report
 *     failure.
 */
RunResult run(const std::string& name, const std::string& routing,
              const std::vector<std::string>& extra) {
    const std::string inp = writeVariant(name, routing, extra);
    const std::string rpt = outDir() + "/" + name + ".rpt";
    const std::string out = outDir() + "/" + name + ".out";
    const int err = swmm_engine_run(inp.c_str(), rpt.c_str(), out.c_str(), nullptr);
    EXPECT_EQ(err, 0) << name << " run failed with code " << err;
    return parseReport(rpt);
}

} // namespace

// ---------------------------------------------------------------------------
// §6.7 — engine-level regression against DYNWAVE
// ---------------------------------------------------------------------------

TEST(FvEngine, RunsTheReferenceModelAndBeatsDynwaveOnContinuity) {
    const RunResult dw = run("example1_dw", "DYNWAVE", {});
    const RunResult fv = run("example1_fv_fine", "FV", {"FV_CELL_LENGTH       20"});

    ASSERT_TRUE(dw.parsed);
    ASSERT_TRUE(fv.parsed);

    // The headline capability claim: a conservative scheme conserves. DW's own
    // error on this model is ~0.03 %; FV must not be worse.
    EXPECT_LE(std::fabs(fv.continuity_pct), std::max(0.05, std::fabs(dw.continuity_pct)))
        << "FV routing continuity " << fv.continuity_pct << " % vs DW " << dw.continuity_pct
        << " %";

    // Total routed volume is a property of the network and the forcing, not of
    // the scheme, so the two must agree closely.
    ASSERT_GT(dw.outflow_volume, 0.0);
    EXPECT_NEAR(fv.outflow_volume, dw.outflow_volume, 0.02 * dw.outflow_volume)
        << "routed volume " << fv.outflow_volume << " vs " << dw.outflow_volume;
}

TEST(FvEngine, RefiningTheMeshConvergesTowardTheDynwaveHydrograph) {
    // The consistency gate. A scheme can be stable and conservative and still
    // be wrong; what distinguishes a consistent discretization is that the
    // answer MOVES toward a limit as Δx shrinks. COARSE mode is first-order on
    // one cell per conduit and is expected to be markedly diffusive — that is
    // the trade plan §2.1 states, not a defect — so the assertion is on the
    // trend, not on the coarse value.
    //
    // Two references, two claims (re-based 2026-09-11, closure-kernel
    // program):
    //   1. CONSISTENCY is measured against FV's OWN finest answer (dx = 10):
    //      refining from COARSE to dx = 20 must move the peaks toward it.
    //      It used to be measured against DYNWAVE, which is a different
    //      discretization on the legacy 51-row section tables; once FV took
    //      its cross sections from exact geometry it sat CLOSER to DW at every
    //      resolution (0.030 / 0.035 / 0.032 against the tables' 0.053 /
    //      0.055 / 0.039) and the strict coarse→fine trend against DW became
    //      a 2e-3 coin toss — DW cannot be the limit FV converges to.
    //   2. AGREEMENT with DW stays a floor at every resolution: the peaks must
    //      be genuinely close to the solver that has always routed Example1.
    const RunResult dw = run("example1_dw", "DYNWAVE", {});
    const RunResult coarse = run("example1_fv_coarse", "FV", {});
    const RunResult mid = run("example1_fv_dx50", "FV", {"FV_CELL_LENGTH       50"});
    const RunResult fine = run("example1_fv_dx20", "FV", {"FV_CELL_LENGTH       20"});
    const RunResult finest = run("example1_fv_dx10", "FV", {"FV_CELL_LENGTH       10"});

    ASSERT_FALSE(dw.peak_flow.empty());
    ASSERT_FALSE(finest.peak_flow.empty());

    auto meanRelError = [&](const RunResult& r, const RunResult& ref) {
        double sum = 0.0;
        int n = 0;
        for (const auto& [name, q] : ref.peak_flow) {
            auto it = r.peak_flow.find(name);
            if (it == r.peak_flow.end() || q <= 0.1)
                continue;
            sum += std::fabs(it->second - q) / q;
            ++n;
        }
        return (n > 0) ? sum / n : 0.0;
    };

    const double e_coarse = meanRelError(coarse, dw);
    const double e_mid = meanRelError(mid, dw);
    const double e_fine = meanRelError(fine, dw);
    const double s_coarse = meanRelError(coarse, finest);
    const double s_mid = meanRelError(mid, finest);
    const double s_fine = meanRelError(fine, finest);

    std::ofstream os(outDir() + "/refinement_convergence.csv");
    os << "cell_length_ft,mean_rel_peak_flow_error_vs_dw,mean_rel_peak_flow_error_vs_dx10\n"
       << "coarse(1 cell/conduit)," << e_coarse << "," << s_coarse << "\n"
       << "50," << e_mid << "," << s_mid << "\n"
       << "20," << e_fine << "," << s_fine << "\n";

    constexpr double kNoiseFloor = 0.05;
    constexpr double kNoiseBand = 0.01; // ~4x the observed coarse/dx=50 spread

    // 1. Consistency: the full-span refinement moves toward FV's own limit,
    //    and no intermediate resolution degrades beyond the noise band.
    EXPECT_LT(s_fine, s_coarse)
        << "refining from COARSE to dx=20 did not move the peaks toward the "
        << "dx=10 answer (" << s_coarse << " -> " << s_fine << ")";
    EXPECT_LT(s_mid, s_coarse + kNoiseBand)
        << "dx=50 degraded beyond the noise band vs COARSE (" << s_coarse << " -> " << s_mid << ")";
    // 2. Agreement: every resolution stays within the floor of DW, and the
    //    finest is not worse than the coarsest beyond the band.
    EXPECT_LT(e_coarse, kNoiseFloor) << "COARSE vs DW " << e_coarse;
    EXPECT_LT(e_mid, kNoiseFloor) << "dx=50 vs DW " << e_mid;
    EXPECT_LT(e_fine, kNoiseFloor) << "dx=20 vs DW " << e_fine;
    EXPECT_LT(e_fine, e_coarse + kNoiseBand)
        << "dx=20 drifted from DW beyond the noise band vs COARSE (" << e_coarse << " -> " << e_fine
        << ")";
}

TEST(FvEngine, ConservesVolumeAtEveryMeshResolution) {
    // Conservation is a property of the FORM, not of the resolution — it must
    // not depend on how finely the conduits are cut.
    for (const char* dx : {"0", "60"}) {
        const RunResult r = run(std::string("example1_fv_cons_") + dx, "FV",
                                {std::string("FV_CELL_LENGTH       ") + dx});
        ASSERT_TRUE(r.parsed) << "no continuity block at FV_CELL_LENGTH " << dx;
        EXPECT_LE(std::fabs(r.continuity_pct), 0.05)
            << "continuity " << r.continuity_pct << " % at FV_CELL_LENGTH " << dx;
    }
}

// ---------------------------------------------------------------------------
// .inp round-trip of the FV_* keys
// ---------------------------------------------------------------------------

TEST(FvEngine, FvOptionsSurviveAnInpRoundTrip) {
    const std::vector<std::string> extra = {
        "FV_CELL_LENGTH       12.5",     "FV_MIN_CELLS         3",
        "FV_CFL               0.35",     "FV_RIEMANN           HLL",
        "FV_LIMITER           SUPERBEE", "FV_SCALAR_SCHEME     QUICKEST_ULTIMATE",
        "FV_SLOT_CELERITY     250",      "FV_BACKEND           CPU",
        "FV_MIN_PARALLEL_CELLS 12345",
    };
    const std::string inp = writeVariant("example1_fv_roundtrip", "FV", extra);
    const std::string rpt = outDir() + "/example1_fv_roundtrip.rpt";
    const std::string out = outDir() + "/example1_fv_roundtrip.out";
    const std::string re_inp = outDir() + "/example1_fv_roundtrip_out.inp";

    SWMM_Engine e = swmm_engine_create();
    ASSERT_NE(e, nullptr);
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), 0);
    ASSERT_EQ(swmm_model_write(e, re_inp.c_str()), 0);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    std::ifstream in(re_inp);
    ASSERT_TRUE(in.good());
    std::map<std::string, std::string> got;
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ss(line);
        std::string k, v;
        if (ss >> k >> v && (k.rfind("FV_", 0) == 0 || k == "FLOW_ROUTING"))
            got[k] = v;
    }

    EXPECT_EQ(got["FLOW_ROUTING"], "FV");
    EXPECT_EQ(got["FV_CELL_LENGTH"], "12.5");
    EXPECT_EQ(got["FV_MIN_CELLS"], "3");
    EXPECT_DOUBLE_EQ(std::stod(got.at("FV_CFL")), 0.35);
    EXPECT_EQ(got["FV_RIEMANN"], "HLL");
    EXPECT_EQ(got["FV_LIMITER"], "SUPERBEE");
    EXPECT_EQ(got["FV_SCALAR_SCHEME"], "QUICKEST_ULTIMATE");
    EXPECT_EQ(got["FV_SLOT_CELERITY"], "250");
    EXPECT_EQ(got["FV_BACKEND"], "CPU");
    EXPECT_EQ(got["FV_MIN_PARALLEL_CELLS"], "12345");
}

TEST(FvEngine, FvOptionsAreReadableAndWritableThroughTheCApi) {
    // The C API is what the Python bindings, the MCP server and the GUI all
    // go through, and it rejects unrecognized option keys outright — so an
    // FV_* key that only the [OPTIONS] parser knows about would be invisible
    // to every one of them.
    const std::string inp = writeVariant("example1_capi", "DYNWAVE", {});
    const std::string rpt = outDir() + "/example1_capi.rpt";
    const std::string out = outDir() + "/example1_capi.out";

    SWMM_Engine e = swmm_engine_create();
    ASSERT_NE(e, nullptr);
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), 0);

    char buf[128];
    // Defaults are readable even though this model is DYNWAVE — the keys are
    // inert, not rejected.
    ASSERT_EQ(swmm_options_get(e, "FV_RIEMANN", buf, sizeof buf), 0);
    EXPECT_STREQ(buf, "HLLC");
    ASSERT_EQ(swmm_options_get(e, "FV_LIMITER", buf, sizeof buf), 0);
    EXPECT_STREQ(buf, "MINMOD");

    struct {
        const char* k;
        const char* v;
    } sets[] = {
        {"FLOW_ROUTING", "FV"},
        {"FV_CELL_LENGTH", "12.5"},
        {"FV_MIN_CELLS", "3"},
        {"FV_CFL", "0.35"},
        {"FV_RIEMANN", "HLL"},
        {"FV_ORDER", "2"},
        {"FV_LIMITER", "SUPERBEE"},
        {"FV_SCALAR_SCHEME", "QUICKEST_ULTIMATE"},
        {"FV_TIME_INTEGRATION", "RK2"},
        {"FV_SLOT_CELERITY", "250"},
        {"FV_DISPERSION", "4"},
        {"FV_STRUCTURE_COUPLING", "ROUTING_STEP"},
        {"FV_COMPACTION", "NO"},
        {"FV_BACKEND", "CPU"},
        {"FV_MIN_PARALLEL_CELLS", "12345"},
    };
    for (const auto& kv : sets)
        ASSERT_EQ(swmm_options_set(e, kv.k, kv.v), 0) << "set " << kv.k;

    // Every value must read back as written.
    for (const auto& kv : sets) {
        ASSERT_EQ(swmm_options_get(e, kv.k, buf, sizeof buf), 0) << "get " << kv.k;
        const std::string got(buf);
        if (std::string(kv.k) == "FV_CELL_LENGTH" || std::string(kv.k) == "FV_CFL" ||
            std::string(kv.k) == "FV_SLOT_CELERITY" || std::string(kv.k) == "FV_DISPERSION")
            EXPECT_NEAR(std::stod(got), std::stod(kv.v), 1e-9) << kv.k;
        else
            EXPECT_EQ(got, std::string(kv.v)) << kv.k;
    }

    // A bad enum value is rejected rather than silently ignored.
    EXPECT_NE(swmm_options_set(e, "FV_RIEMANN", "ROE"), 0);
    EXPECT_NE(swmm_options_set(e, "FV_LIMITER", "NONESUCH"), 0);

    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

TEST(FvEngine, FvKeysAreInertUnderOtherRoutingModels) {
    // Plan §4.2: an FV_* key under FLOW_ROUTING DYNWAVE must be accepted and
    // ignored, so switching routing models never invalidates a file.
    const RunResult plain = run("example1_dw_plain", "DYNWAVE", {});
    const RunResult withfv =
        run("example1_dw_with_fv_keys", "DYNWAVE",
            {"FV_CELL_LENGTH       5", "FV_RIEMANN           HLL", "FV_CFL               0.25"});
    ASSERT_TRUE(plain.parsed);
    ASSERT_TRUE(withfv.parsed);
    EXPECT_DOUBLE_EQ(withfv.continuity_pct, plain.continuity_pct);
    EXPECT_DOUBLE_EQ(withfv.outflow_volume, plain.outflow_volume);
}

// ===========================================================================
// §6.7 — junction accounting must stay clean at scale
// ===========================================================================

// Any per-junction accounting defect is invisible on a twelve-node model and
// PROPORTIONAL TO JUNCTION COUNT, so the gate has to be a many-junction
// chain. Two generations of that defect have lived here: the bucket-era
// balance EXCLUDED the buckets' real MIN_SURFAREA·depth storage (0.00082
// acre-feet per junction), and after junctions became algebraic interfaces
// the reporting kept crediting that same relation for water that now stands
// in the cells — re-counting it at −0.005 % per junction. Both ways the
// symptom is the same: routing continuity drifting linearly with node count.
TEST(FvEngine, JunctionStorageIsCountedInTheRoutingBalance) {
    constexpr int kJunctions = 120;
    const std::string dir = outDir();
    const std::string inp = dir + "/junction_storage_chain.inp";

    {
        std::ofstream os(inp);
        os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         FV\n"
              "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
              "END_DATE             01/01/2026\nEND_TIME             04:00:00\n"
              "REPORT_STEP          00:05:00\nROUTING_STEP         5\n"
              "ALLOW_PONDING        NO\n\n[JUNCTIONS]\n";
        double z = 40.0;
        for (int i = 0; i < kJunctions; ++i) {
            os << "J" << i << "  " << z << "  12.0  0  0  0\n";
            z -= 0.002 * 200.0;
        }
        os << "\n[OUTFALLS]\nO1  " << z << "  FREE  NO\n\n[CONDUITS]\n";
        for (int i = 0; i < kJunctions; ++i)
            os << "C" << i << "  J" << i << "  "
               << (i + 1 < kJunctions ? "J" + std::to_string(i + 1) : "O1")
               << "  200.0  0.013  0  0  0\n";
        os << "\n[XSECTIONS]\n";
        for (int i = 0; i < kJunctions; ++i)
            os << "C" << i << "  CIRCULAR  4.0  0  0  0  1\n";
        os << "\n[INFLOWS]\nJ0  FLOW  \"\"  FLOW  1.0  1.0  40.0\n"
              "\n[TIMESERIES]\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    }

    const std::string rpt = dir + "/junction_storage_chain.rpt";
    const std::string out = dir + "/junction_storage_chain.out";
    ASSERT_EQ(swmm_engine_run(inp.c_str(), rpt.c_str(), out.c_str(), nullptr), 0)
        << "the chain model failed to run";

    const RunResult r = parseReport(rpt);
    ASSERT_TRUE(r.parsed) << "could not parse " << rpt;
    EXPECT_LT(std::fabs(r.continuity_pct), 0.01)
        << "routing continuity " << r.continuity_pct << " % on " << kJunctions
        << " junctions — junction storage is missing from the balance";
}

// ===========================================================================
// Conduit seepage must be unit-converted in US units too
// ===========================================================================

// [LOSSES] seepage arrives in in/hr in BOTH unit systems while the solver
// consumes ft/s, so UCF(RAINFALL) is 43200 for US, not 1. The input conversion
// pass short-circuits for US on the grounds that "input is already internal" —
// true for lengths, areas and flows, false for this. The rate was therefore
// used 43200x too large and the loss saturated at the availability cap.
//
// A rectangular OPEN section makes the answer exact rather than approximate:
// its top width is w_max at every depth, so the seepage rate is
//   (r / 43200) * w * L  cfs
// independent of how the flow settles. At 1 in/hr over 4 ft x 1000 ft that is
// 0.0926 cfs, or 0.0153 acre-feet over two hours. Unconverted it would be
// 4000 cfs, capped at the 20 cfs inflow — two orders of magnitude apart, so
// this gate cannot be satisfied by a near miss.
TEST(FvEngine, ConduitSeepageIsUnitConvertedUnderUsUnits) {
    const std::string dir = outDir();
    const std::string inp = dir + "/conduit_seepage.inp";
    {
        std::ofstream os(inp);
        os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         FV\n"
              "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
              "END_DATE             01/01/2026\nEND_TIME             02:00:00\n"
              "REPORT_STEP          00:05:00\nROUTING_STEP         5\n"
              "ALLOW_PONDING        NO\n\n"
              "[JUNCTIONS]\nJA  100.0  10.0  0  0  0\n\n"
              "[OUTFALLS]\nOF   98.0  FREE  NO\n\n"
              "[CONDUITS]\nC1  JA  OF  1000  0.013  0  0  0  0\n\n"
              "[XSECTIONS]\nC1  RECT_OPEN  6.0  4.0  0  0  1\n\n"
              "[LOSSES]\nC1  0  0  0  NO  1.0\n\n"
              "[INFLOWS]\nJA  FLOW  \"\"  FLOW  1.0  1.0  20.0\n\n"
              "[TIMESERIES]\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    }
    const std::string rpt = dir + "/conduit_seepage.rpt";
    const std::string out = dir + "/conduit_seepage.out";
    ASSERT_EQ(swmm_engine_run(inp.c_str(), rpt.c_str(), out.c_str(), nullptr), 0);

    std::ifstream in(rpt);
    ASSERT_TRUE(in.good());
    std::string line, block;
    double exfil = -1.0;
    bool in_routing = false;
    while (std::getline(in, line)) {
        if (line.find("Flow Routing Continuity") != std::string::npos)
            in_routing = true;
        if (!in_routing)
            continue;
        if (line.find("Exfiltration Loss") != std::string::npos) {
            const auto v = trailingNumbers(line);
            if (!v.empty()) {
                exfil = v.front();
                break;
            }
        }
    }
    ASSERT_GE(exfil, 0.0) << "no Exfiltration Loss line in " << rpt;

    // (1 in/hr / 43200) * 4 ft * 1000 ft * 7200 s = 666.7 ft^3 = 0.0153 acre-ft.
    EXPECT_NEAR(exfil, 0.0153, 0.002)
        << "seepage " << exfil << " acre-ft; unconverted would saturate near 3.3";

    const RunResult r = parseReport(rpt);
    ASSERT_TRUE(r.parsed);
    EXPECT_LT(std::fabs(r.continuity_pct), 0.05)
        << "routing continuity " << r.continuity_pct << " %";
}

// ---------------------------------------------------------------------------
// The same conduit under DYNWAVE must lose the same water.
//
// DW recomputes the loss per Picard iteration through its own buildXSP, which
// never populated yw_max. The seepage clamp then read `if (d >= ywMax) d = ywMax`
// against 0 and drove the wetted width to 0, so DYNWAVE conduit seepage was
// identically zero for every cross-section shape — the loss silently existed
// only under KINWAVE/STEADY/FV, which build their params elsewhere.
// ---------------------------------------------------------------------------

TEST(FvEngine, ConduitSeepageAppliesUnderDynamicWaveToo) {
    const std::string dir = outDir();
    const std::string inp = dir + "/conduit_seepage_dw.inp";
    {
        std::ofstream os(inp);
        os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         DYNWAVE\n"
              "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
              "END_DATE             01/01/2026\nEND_TIME             02:00:00\n"
              "REPORT_STEP          00:05:00\nROUTING_STEP         5\n"
              "ALLOW_PONDING        NO\n\n"
              "[JUNCTIONS]\nJA  100.0  10.0  0  0  0\n\n"
              "[OUTFALLS]\nOF   98.0  FREE  NO\n\n"
              "[CONDUITS]\nC1  JA  OF  1000  0.013  0  0  0  0\n\n"
              "[XSECTIONS]\nC1  RECT_OPEN  6.0  4.0  0  0  1\n\n"
              "[LOSSES]\nC1  0  0  0  NO  1.0\n\n"
              "[INFLOWS]\nJA  FLOW  \"\"  FLOW  1.0  1.0  20.0\n\n"
              "[TIMESERIES]\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    }
    const std::string rpt = dir + "/conduit_seepage_dw.rpt";
    const std::string out = dir + "/conduit_seepage_dw.out";
    ASSERT_EQ(swmm_engine_run(inp.c_str(), rpt.c_str(), out.c_str(), nullptr), 0);

    std::ifstream in(rpt);
    ASSERT_TRUE(in.good());
    std::string line;
    double exfil = -1.0;
    bool in_routing = false;
    while (std::getline(in, line)) {
        if (line.find("Flow Routing Continuity") != std::string::npos)
            in_routing = true;
        if (!in_routing)
            continue;
        if (line.find("Exfiltration Loss") != std::string::npos) {
            const auto v = trailingNumbers(line);
            if (!v.empty()) {
                exfil = v.front();
                break;
            }
        }
    }
    ASSERT_GE(exfil, 0.0) << "no Exfiltration Loss line in " << rpt;

    // Same 4 ft wetted width over 1000 ft at 1 in/hr as the FV case above.
    EXPECT_NEAR(exfil, 0.0153, 0.002)
        << "DYNWAVE seepage " << exfil << " acre-ft; zero means yw_max is unset again";
}

// ===========================================================================
// Node capacity: ALLOW_PONDING, SURCHARGE_DEPTH, ponded flooding rate
// ===========================================================================

namespace {

/**
 * @brief Write an undersized-outlet junction fixture for surcharge and ponding tests.
 *
 * Builds a two-hour model with a 0.5 ft circular outlet and 10 CFS inflow. Truncates the
 * destination input file and returns its path even when stream creation/write fails; does not run
 * the model or check output stream status. Numeric deck quantities use CFS/feet conventions.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir(); callers choose distinct
 *     filesystem-safe names.
 * @param[in] routing Routing token inserted verbatim into FLOW_ROUTING; intended FV or DYNWAVE,
 *     non-null for pointer arguments.
 * @param[in] allow_ponding Non-null option text, normally YES or NO, copied verbatim.
 * @param[in] sur Junction surcharge depth in feet, inserted without validation.
 * @param[in] pond Junction ponded area in ft2, inserted without validation.
 * @param[in] extra_options Non-null raw option text inserted before ALLOW_PONDING; must include any
 *     required trailing newline, default empty.
 * @return Owned generated input path.
 */
std::string writeCapacityModel(const std::string& name, const char* routing,
                               const char* allow_ponding, double sur, double pond,
                               const char* extra_options = "") {
    const std::string path = outDir() + "/" + name + ".inp";
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         " << routing
       << "\nSTART_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             02:00:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         5\n"
       << extra_options << "ALLOW_PONDING        " << allow_ponding
       << "\n\n"
          "[JUNCTIONS]\nJA  100.0  4.0  0  "
       << sur << "  " << pond
       << "\n\n"
          "[OUTFALLS]\nOF   90.0  FREE  NO\n\n"
          "[CONDUITS]\nC1  JA  OF  200  0.013  0  0  0  0\n\n"
          "[XSECTIONS]\nC1  CIRCULAR  0.5  0  0  0  1\n\n"
          "[INFLOWS]\nJA  FLOW  \"\"  FLOW  1.0  1.0  10.0\n\n"
          "[TIMESERIES]\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
    return path;
}

/**
 * @brief Find the first numeric value in a labelled routing-continuity row.
 *
 * Once the routing header is found the search continues to EOF, without an explicit section-end
 * guard. Does not convert units or distinguish a genuine -1 result from the missing-row sentinel.
 *
 * @param[in] rpt Report path; open failure records a nonfatal expectation.
 * @param[in] label Substring identifying the desired row after Flow Routing Continuity; may match
 *     more than one line.
 * @return First numeric token of the first matching row containing a number, or -1 if none is read;
 *     intended acre-feet for fixture volume rows.
 */
double routingRow(const std::string& rpt, const std::string& label) {
    std::ifstream in(rpt);
    EXPECT_TRUE(in.good()) << rpt;
    std::string line;
    bool in_routing = false;
    while (std::getline(in, line)) {
        if (line.find("Flow Routing Continuity") != std::string::npos)
            in_routing = true;
        if (!in_routing)
            continue;
        if (line.find(label) != std::string::npos) {
            const auto v = trailingNumbers(line);
            if (!v.empty())
                return v.front();
        }
    }
    return -1.0;
}

/**
 * @brief Look for an exact node identifier in the Node Flooding Summary.
 *
 * Stops at the first blank/unparseable row after the table opens. Tests presence only; does not
 * parse or threshold a flooding rate.
 *
 * @param[in] rpt Report path; open failure records a nonfatal expectation.
 * @param[in] node Exact first-column node identifier to find.
 * @return True when listed after the second dashed table rule; false when absent, unreadable or
 *     malformed.
 */
bool nodeIsListedAsFlooded(const std::string& rpt, const std::string& node) {
    std::ifstream in(rpt);
    EXPECT_TRUE(in.good()) << rpt;
    std::string line;
    bool in_summary = false;
    int rules = 0; // the table opens after its second dashed rule
    while (std::getline(in, line)) {
        if (line.find("Node Flooding Summary") != std::string::npos) {
            in_summary = true;
            continue;
        }
        if (!in_summary)
            continue;
        if (line.find("---") != std::string::npos) {
            ++rules;
            continue;
        }
        if (rules < 2)
            continue;
        std::istringstream ss(line);
        std::string first;
        if (!(ss >> first))
            break; // blank line ends the table
        if (first == node)
            return true;
    }
    return false;
}

/**
 * @brief Run an existing input deck and parse a same-stem report.
 *
 * Overwrites sibling .rpt/.out files and records a nonfatal expectation for nonzero engine status;
 * does not abort before parsing.
 *
 * @param[in] path Input path ending in a four-character extension such as .inp; the last four
 *     characters are removed unconditionally.
 * @return Parsed report metrics; incomplete/default values are possible even after a recorded run
 *     failure.
 */
RunResult runModel(const std::string& path) {
    const std::string rpt = path.substr(0, path.size() - 4) + ".rpt";
    const std::string out = path.substr(0, path.size() - 4) + ".out";
    EXPECT_EQ(swmm_engine_run(path.c_str(), rpt.c_str(), out.c_str(), nullptr), 0);
    return parseReport(rpt);
}

} // namespace

// ALLOW_PONDING NO with a PONDED_AREA still set: the area must be ignored and
// the node must flood. FV ponded on PONDED_AREA alone and never read the
// option, so this model silently retained every drop it should have lost.
TEST(FvEngine, PondingIsGatedOnTheAllowPondingOption) {
    const std::string path = writeCapacityModel("pond_off", "FV", "NO", 0.0, 5000.0);
    const RunResult r = runModel(path);
    ASSERT_TRUE(r.parsed);
    const std::string rpt = outDir() + "/pond_off.rpt";

    EXPECT_GT(routingRow(rpt, "Flooding Loss"), 0.05) << "ALLOW_PONDING NO must flood, not pond";
    EXPECT_LT(routingRow(rpt, "Final Stored Volume"), 0.02)
        << "water was retained above the rim despite ALLOW_PONDING NO";
    EXPECT_LT(std::fabs(r.continuity_pct), 0.5)
        << "routing continuity " << r.continuity_pct << " %";
}

// The same model with ponding ON: the water stays (it is storage, not a loss),
// but the rate crossing the rim is still a flooding rate and the node must
// appear in the Node Flooding Summary. The ponding branch never touched
// flood_vol_, so that table came out empty however deep the pond got.
TEST(FvEngine, PondedNodeStillReportsItsFloodingRate) {
    const std::string path = writeCapacityModel("pond_on", "FV", "YES", 0.0, 5000.0);
    const RunResult r = runModel(path);
    ASSERT_TRUE(r.parsed);
    const std::string rpt = outDir() + "/pond_on.rpt";

    EXPECT_GT(routingRow(rpt, "Final Stored Volume"), 0.05)
        << "ponded water should be held as storage";
    EXPECT_TRUE(nodeIsListedAsFlooded(rpt, "JA")) << "a ponding node reported no flooding at all";
    EXPECT_LT(std::fabs(r.continuity_pct), 0.5)
        << "routing continuity " << r.continuity_pct << " %";
}

// SURCHARGE_DEPTH raises the level a sealed node reaches before it spills.
// FV flooded at the rim regardless, so a bolted manhole lost water it should
// have held.
//
// Use the implicit pressurized update and resolve this severely overloaded
// 0.5 ft pipe with 32 cells. The default four-cell mesh makes the flooding
// comparison sensitive to startup and roundoff (it reverses with the time
// step or CFL). At CFL 0.5, refinement to 32/64 cells approaches the 4/10 ft
// flooding ceilings and preserves the expected flooded-volume ordering.
TEST(FvEngine, SurchargeDepthDelaysFlooding) {
    const char* imp = "FV_PRESSURIZED_IMPLICIT YES\nFV_MIN_CELLS 32\nFV_CFL 0.5\n";
    const RunResult flush = runModel(writeCapacityModel("sur_none", "FV", "NO", 0.0, 0.0, imp));
    const RunResult sealed = runModel(writeCapacityModel("sur_deep", "FV", "NO", 6.0, 0.0, imp));
    ASSERT_TRUE(flush.parsed);
    ASSERT_TRUE(sealed.parsed);
    ASSERT_TRUE(flush.avg_depth.count("JA") && sealed.avg_depth.count("JA"));

    // The sealed node must actually use its column: its level stands well
    // above the 4 ft rim (rim + 6 ft = 10 ft is the ceiling), and the flush
    // node cannot follow it there. Use the average depth so a startup peak
    // cannot satisfy the sealed-column check on its own.
    const double d0 = flush.avg_depth.at("JA");
    const double d6 = sealed.avg_depth.at("JA");
    EXPECT_GT(d6, 4.0 + 0.5 * 6.0)
        << "sealed node averaged " << d6 << " ft — the column is being ignored";
    EXPECT_LT(d0, d6 - 2.0) << "flush node averaged " << d0 << " ft against the sealed node's "
                            << d6;

    const double f0 = routingRow(outDir() + "/sur_none.rpt", "Flooding Loss");
    const double f6 = routingRow(outDir() + "/sur_deep.rpt", "Flooding Loss");
    ASSERT_GT(f0, 0.0) << "fixture never flooded";
    ASSERT_GT(f6, 0.0) << "sealed fixture never flooded";
    EXPECT_LT(f6, f0) << "SURCHARGE_DEPTH 6 ft flooded as much as 0 ft — the "
                         "column is being ignored";
    EXPECT_LT(std::fabs(flush.continuity_pct), 0.5)
        << "flush routing continuity " << flush.continuity_pct << " %";
    EXPECT_LT(std::fabs(sealed.continuity_pct), 0.5)
        << "routing continuity " << sealed.continuity_pct << " %";
}

// ---------------------------------------------------------------------------
// A pass-through junction must have a rim.
//
// A clean degree-2 junction keeps the direct splice and its lateral inflow is
// diverted into the two incident cells. Nothing capped that injection: once
// the pipe was full, every ft³ the outlet could not convey went into the
// Preissmann slot, whose storage is t_slot·L ≈ 0.01 ft² per pipe, so a few
// ft³ of excess became hundreds of feet of head and the divergence guard fired
// within a routing step of the first overload (Bellinge, 2026-09-05: junction
// depths of 90–200 m alternating with 0.1 m as the 2D drain toggled sign, then
// ERROR 14 at 3,346 m). The injection now stops at the junction rim and the
// remainder is booked as flooding, as at a solved junction and under DW.
// ---------------------------------------------------------------------------

namespace {

/**
 * @brief Write a 20 CFS overloaded degree-two junction between one-foot pipes.
 *
 * Uses a two-hour CFS deck with no ponding and JM as the inflow/rim observation junction. Truncates
 * the destination input file and returns its path even when stream creation/write fails; does not
 * run the model or check output stream status. Numeric deck quantities use CFS/feet conventions.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir(); callers choose distinct
 *     filesystem-safe names.
 * @param[in] routing Routing token inserted verbatim into FLOW_ROUTING; intended FV or DYNWAVE,
 *     non-null for pointer arguments.
 * @return Owned generated input path.
 */
std::string writeOverloadedPassThroughModel(const std::string& name, const char* routing) {
    const std::string path = outDir() + "/" + name + ".inp";
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         " << routing
       << "\nSTART_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             02:00:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         5\n"
          "ALLOW_PONDING        NO\n\n"
          "[JUNCTIONS]\nJU  100.0  6.0  0  0  0\nJM   99.0  5.0  0  0  0\n\n"
          "[OUTFALLS]\nOF   97.0  FREE  NO\n\n"
          "[CONDUITS]\nC1  JU  JM  100  0.013  0  0  0  0\n"
          "C2  JM  OF  100  0.013  0  0  0  0\n\n"
          "[XSECTIONS]\nC1  CIRCULAR  1.0  0  0  0  1\nC2  CIRCULAR  1.0  0  0  0  1\n\n"
          "[INFLOWS]\nJM  FLOW  \"\"  FLOW  1.0  1.0  20.0\n\n"
          "[TIMESERIES]\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
    return path;
}

/**
 * @brief Read one node's average and maximum depth from the report table.
 *
 * Searches after the second dashed rule in Node Depth Summary and stops at a blank row. Outputs are
 * not initialized/reset on failure; caller must use them only after success.
 *
 * @param[in] rpt Report path; open failure records a nonfatal expectation.
 * @param[in] node Exact first-column node identifier to find.
 * @param[out] avg Average depth in report units (feet for these fixtures); may be partially
 *     modified if parsing a matching row fails.
 * @param[out] max Maximum depth in the same units; may be modified by a partial failed extraction.
 * @return True if the matching row supplies both depths; false for missing/unreadable/malformed
 *     data.
 */
bool nodeDepthSummary(const std::string& rpt, const std::string& node, double& avg, double& max) {
    std::ifstream in(rpt);
    EXPECT_TRUE(in.good()) << rpt;
    std::string line;
    bool in_summary = false;
    int rules = 0;
    while (std::getline(in, line)) {
        if (line.find("Node Depth Summary") != std::string::npos) {
            in_summary = true;
            continue;
        }
        if (!in_summary)
            continue;
        if (line.find("---") != std::string::npos) {
            ++rules;
            continue;
        }
        if (rules < 2)
            continue;
        std::istringstream ss(line);
        std::string first, type;
        if (!(ss >> first))
            break;
        if (first == node && (ss >> type >> avg >> max))
            return true;
    }
    return false;
}

} // namespace

TEST(FvEngine, AnOverloadedPassThroughJunctionFloodsAtItsRim) {
    const RunResult fv = runModel(writeOverloadedPassThroughModel("passthru_overload_fv", "FV"));
    ASSERT_TRUE(fv.parsed) << "the FV run did not finish";
    const std::string rpt = outDir() + "/passthru_overload_fv.rpt";

    // JM is 5 ft deep and DW holds it at 5.0 ft for the whole run. Measured
    // on this fixture: the unrimmed splice averaged 27.6 ft (39 ft peak),
    // capping the injection alone averaged 8.3 ft (an on/off relief valve on
    // an acoustic line, 34 ft peak), and the solved-path fallback averages
    // 4.8 ft. The maximum is only bounded loosely: switching 20 cfs into an
    // empty 1 ft pipe raises a Joukowsky surge of order c·Δv/g ≈ 40 ft at
    // the 100 ft/s slot celerity in the first minute, which is the slot
    // model's transient, not the defect.
    double davg = 0.0, dmax = 0.0;
    ASSERT_TRUE(nodeDepthSummary(rpt, "JM", davg, dmax))
        << "JM missing from the Node Depth Summary";
    EXPECT_NEAR(davg, 5.0, 0.75) << "JM average depth " << davg
                                 << " ft is not held at its 5 ft rim";
    EXPECT_LT(dmax, 50.0) << "JM max depth " << dmax << " ft: runaway";
    EXPECT_TRUE(nodeIsListedAsFlooded(rpt, "JM"))
        << "the excess inflow was not booked as flooding at JM";
    const double flood_fv = routingRow(rpt, "Flooding Loss");
    EXPECT_GT(flood_fv, 1.0) << "flooding loss " << flood_fv
                             << " acre-ft (15 cfs of excess for 2 h is ~2.5)";
    EXPECT_LT(std::fabs(fv.continuity_pct), 0.5)
        << "routing continuity " << fv.continuity_pct << " %";

    // Dynamic wave has always flooded this junction at its rim; the two
    // solvers must lose comparable water.
    const RunResult dw =
        runModel(writeOverloadedPassThroughModel("passthru_overload_dw", "DYNWAVE"));
    ASSERT_TRUE(dw.parsed);
    const double flood_dw = routingRow(outDir() + "/passthru_overload_dw.rpt", "Flooding Loss");
    ASSERT_GT(flood_dw, 0.0) << "the DW control never flooded";
    EXPECT_NEAR(flood_fv, flood_dw, 0.3 * flood_dw)
        << "FV flooded " << flood_fv << " acre-ft against DW's " << flood_dw;
}

// ---------------------------------------------------------------------------
// Multi-barrel conduits.
//
// Two defects met here. The per-length conduit loss was divided by the barrel
// count while the mass balance charged rate x barrels, so the solver shed a
// fraction of what it was billed for. Underneath that, the mesh marched ONE
// barrel and publishFv multiplied its flow and volume by the count — but the
// node exchanges through a single boundary face, so the modelled barrel took
// the node's whole lateral inflow and the run reported water it never conveyed
// (a two-barrel conduit created 3.4 % of the routed volume out of nothing).
// A cell is now the aggregate section of all the barrels, so every face flux
// stays conservative and nothing is scaled at reporting.
// ---------------------------------------------------------------------------

TEST(FvEngine, TwoBarrelSeepageScalesWithTheBarrelCount) {
    auto run_barrels = [](const char* tag, int barrels, const char* routing = "FV") {
        const std::string dir = outDir();
        const std::string inp = dir + "/seep_barrels_" + tag + ".inp";
        {
            std::ofstream os(inp);
            os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         " << routing
               << "\n"
                  "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
                  "END_DATE             01/01/2026\nEND_TIME             02:00:00\n"
                  "REPORT_STEP          00:05:00\nROUTING_STEP         5\n"
                  "ALLOW_PONDING        NO\n\n"
                  "[JUNCTIONS]\nJA  100.0  10.0  0  0  0\n\n"
                  "[OUTFALLS]\nOF   98.0  FREE  NO\n\n"
                  "[CONDUITS]\nC1  JA  OF  1000  0.013  0  0  0  0\n\n"
                  "[XSECTIONS]\nC1  RECT_OPEN  6.0  4.0  0  0  "
               << barrels
               << "\n\n"
                  "[LOSSES]\nC1  0  0  0  NO  1.0\n\n"
                  "[INFLOWS]\nJA  FLOW  \"\"  FLOW  1.0  1.0  20.0\n\n"
                  "[TIMESERIES]\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
        }
        const std::string rpt = dir + "/seep_barrels_" + tag + ".rpt";
        const std::string out = dir + "/seep_barrels_" + tag + ".out";
        EXPECT_EQ(swmm_engine_run(inp.c_str(), rpt.c_str(), out.c_str(), nullptr), 0);
        return std::make_pair(routingRow(rpt, "Exfiltration Loss"), parseReport(rpt));
    };

    const auto one = run_barrels("1", 1);
    const auto two = run_barrels("2", 2);
    ASSERT_GT(one.first, 0.0) << "fixture produced no seepage";

    EXPECT_NEAR(two.first, 2.0 * one.first, 0.1 * one.first)
        << "two barrels shed " << two.first << " acre-ft against one barrel's " << one.first
        << " — the barrel count is being divided out";

    // Continuity is the test that catches the aggregation bug: reporting
    // barrels x a single marched barrel balanced at -3.4 %.
    EXPECT_LT(std::fabs(two.second.continuity_pct), 0.5)
        << "routing continuity " << two.second.continuity_pct << " %";

    // And the conveyance itself has to match the solver that has always
    // modelled all the barrels.
    const auto dw = run_barrels("2_dw", 2, "DYNWAVE");
    EXPECT_NEAR(two.first, dw.first, 0.1 * dw.first)
        << "FV shed " << two.first << " acre-ft against DW's " << dw.first;
    EXPECT_NEAR(two.second.outflow_volume, dw.second.outflow_volume,
                0.05 * dw.second.outflow_volume)
        << "FV discharged " << two.second.outflow_volume << " acre-ft against DW's "
        << dw.second.outflow_volume;
}

// ---------------------------------------------------------------------------
// Culvert inlet control (FHWA HEC-5).
//
// batchComputeInletControl overwrote links.flow AFTER publishFv had booked the
// node ledger from the face fluxes, so the reported flow and the continuity
// balance described different runs. FV now applies the same closure as a cap on
// the flux crossing the culvert's upstream face.
// ---------------------------------------------------------------------------

namespace {

/**
 * @brief Write the culvert inlet-cap fixture with implicit pressurized FV coupling.
 *
 * Builds a two-hour 120 CFS inflow through a 3 ft circular culvert, requests 5 ft FV cells and
 * FV_PRESSURIZED_IMPLICIT YES. Truncates the destination input file and returns its path even when
 * stream creation/write fails; does not run the model or check output stream status. Numeric deck
 * quantities use CFS/feet conventions.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir(); callers choose distinct
 *     filesystem-safe names.
 * @param[in] routing Routing token inserted verbatim into FLOW_ROUTING; intended FV or DYNWAVE,
 *     non-null for pointer arguments.
 * @param[in] code Culvert entrance code inserted in the CV XSECTIONS row; zero disables that
 *     entrance code in intended comparisons.
 * @return Owned generated input path.
 */
std::string writeCulvertModel(const std::string& name, const char* routing, int code) {
    const std::string path = outDir() + "/" + name + ".inp";
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         " << routing
       << "\nSTART_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             02:00:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         5\n"
          "FV_CELL_LENGTH       5\n"
          "FV_PRESSURIZED_IMPLICIT YES\n"
          "ALLOW_PONDING        NO\n\n"
          "[JUNCTIONS]\nJA  100.0  12.0  0  0  0\n\n"
          "[OUTFALLS]\nOF   90.0  FREE  NO\n\n"
          "[CONDUITS]\nCV  JA  OF  200  0.013  0  0  0  0\n\n"
          "[XSECTIONS]\nCV  CIRCULAR  3.0  0  0  0  1  "
       << code
       << "\n\n"
          "[INFLOWS]\nJA  FLOW  \"\"  FLOW  1.0  1.0  120.0\n\n"
          "[TIMESERIES]\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
    return path;
}

} // namespace

TEST(FvEngine, CulvertInletControlCapsTheFlowAndStillBalances) {
    const std::string plain_inp = writeCulvertModel("culv_none", "FV", 0);
    const std::string culv_inp = writeCulvertModel("culv_code1", "FV", 1);
    const RunResult plain = runModel(plain_inp);
    const RunResult culv = runModel(culv_inp);
    ASSERT_TRUE(plain.parsed && culv.parsed);
    ASSERT_GT(plain.peak_flow.at("CV"), 0.0) << "fixture routed nothing";

    // The barrel can pass the whole 120 cfs; the INLET cannot. So the signature
    // of inlet control here is the junction backing up and flooding, which the
    // same model without a culvert code does not do. Peak flow is the wrong
    // observable — both runs spike on the same startup transient.
    const double f_plain = routingRow(outDir() + "/culv_none.rpt", "Flooding Loss");
    const double f_culv = routingRow(outDir() + "/culv_code1.rpt", "Flooding Loss");
    EXPECT_LT(f_plain, 0.01) << "the uncontrolled conduit should pass the inflow";
    EXPECT_GT(f_culv, 0.5) << "culvert flooded " << f_culv << " acre-ft — the code is inert";

    // ~8 cfs of the 120 exceeds what the inlet admits at the 12 ft rim head,
    // which over two hours is 1.32 acre-ft. Within 25 % of that is the check
    // that the CAP itself, not just some throttling, is what floods the node.
    EXPECT_NEAR(f_culv, 1.32, 0.33)
        << "flooded volume " << f_culv << " acre-ft does not match the excess "
        << "over the HEC-5 inlet capacity";

    // The point of moving the cap in-solver: the reported flow and the mass
    // balance now come from the same fluxes.
    EXPECT_LT(std::fabs(culv.continuity_pct), 0.5)
        << "routing continuity " << culv.continuity_pct << " %";

    // Peak discharge stays within engineering distance of DW, which has always
    // applied HEC-5. (DW does NOT back the junction up — it rewrites the
    // reported flow after the node ledger is booked, so its flooding stays near
    // zero. That difference is the defect this change exists to remove.)
    const RunResult dw = runModel(writeCulvertModel("culv_code1_dw", "DYNWAVE", 1));
    ASSERT_TRUE(dw.parsed);
    EXPECT_NEAR(culv.peak_flow.at("CV"), dw.peak_flow.at("CV"), 0.25 * dw.peak_flow.at("CV"))
        << "FV " << culv.peak_flow.at("CV") << " cfs vs DW " << dw.peak_flow.at("CV") << " cfs";
}

// ===========================================================================
// Flap gates on conduits and outfalls
// ===========================================================================

namespace {

/**
 * @brief Write a dry junction exposed to an outfall fixed eight feet above its invert.
 *
 * Uses a one-hour unforced 2 ft pipe model so reverse seawater flow depends on the selected gates.
 * Truncates the destination input file and returns its path even when stream creation/write fails;
 * does not run the model or check output stream status. Numeric deck quantities use CFS/feet
 * conventions.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir(); callers choose distinct
 *     filesystem-safe names.
 * @param[in] routing Routing token inserted verbatim into FLOW_ROUTING; intended FV or DYNWAVE,
 *     non-null for pointer arguments.
 * @param[in] conduit_gate Non-null [LOSSES] flap-gate token inserted verbatim.
 * @param[in] outfall_gate Non-null [OUTFALLS] gate token inserted verbatim.
 * @return Owned generated input path.
 */
std::string writeBackflowModel(const std::string& name, const char* routing,
                               const char* conduit_gate, const char* outfall_gate) {
    const std::string path = outDir() + "/" + name + ".inp";
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         " << routing
       << "\nSTART_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             01:00:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         5\n"
          "ALLOW_PONDING        NO\n\n"
          "[JUNCTIONS]\nJA  100.0  10.0  0  0  0\n\n"
          "[OUTFALLS]\nOF  100.0  FIXED  108.0  "
       << outfall_gate
       << "\n\n"
          "[CONDUITS]\nC1  JA  OF  200  0.013  0  0  0  0\n\n"
          "[XSECTIONS]\nC1  CIRCULAR  2.0  0  0  0  1\n\n"
          "[LOSSES]\nC1  0  0  0  "
       << conduit_gate
       << "  0\n\n"
          "[TIMESERIES]\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
    return path;
}

} // namespace

// A gate on the conduit and a gate on the outfall must each stop the backflow
// that an ungated model admits. Neither flag existed anywhere under fv/, so FV
// filled the network from the sea whatever the .inp said.
TEST(FvEngine, FlapGatesBlockBackflow) {
    const struct {
        const char* tag;
        const char* cond;
        const char* outf;
        bool open;
    } cases[] = {
        {"open", "NO", "NO", true},
        {"cond_gate", "YES", "NO", false},
        {"outf_gate", "NO", "YES", false},
    };

    double open_flow = 0.0;
    for (const auto& c : cases) {
        const RunResult r =
            runModel(writeBackflowModel(std::string("flap_") + c.tag, "FV", c.cond, c.outf));
        ASSERT_TRUE(r.parsed) << c.tag;
        const auto it = r.peak_flow.find("C1");
        ASSERT_NE(it, r.peak_flow.end()) << c.tag << ": no C1 row in the flow summary";

        if (c.open) {
            open_flow = it->second;
            EXPECT_GT(open_flow, 1.0)
                << "fixture admitted no backflow, so the gate cases prove nothing";
        } else {
            EXPECT_LT(it->second, 0.01 * open_flow)
                << c.tag << ": peak flow " << it->second << " cfs against " << open_flow
                << " cfs ungated — the gate is open";
        }
    }
}

// The same three cases under DYNWAVE, which has always honoured both gates.
// FV has to agree with it, not merely with itself.
TEST(FvEngine, FlapGatesMatchDynamicWave) {
    for (const char* tag : {"cond_gate", "outf_gate"}) {
        const char* cond = (std::string(tag) == "cond_gate") ? "YES" : "NO";
        const char* outf = (std::string(tag) == "cond_gate") ? "NO" : "YES";
        const RunResult dw =
            runModel(writeBackflowModel(std::string("flap_dw_") + tag, "DYNWAVE", cond, outf));
        const RunResult fv =
            runModel(writeBackflowModel(std::string("flap_fv_") + tag, "FV", cond, outf));
        ASSERT_TRUE(dw.parsed && fv.parsed) << tag;
        EXPECT_NEAR(fv.peak_flow.at("C1"), dw.peak_flow.at("C1"), 0.05)
            << tag << ": FV " << fv.peak_flow.at("C1") << " cfs vs DW " << dw.peak_flow.at("C1")
            << " cfs";
    }
}

// ===========================================================================
// The same two gates on STRUCTURE links (orifice / weir / outlet)
//
// Legacy applies ONE predicate, link_setFlapGate (link.c:646), to conduits and
// structures alike, and it has two halves: the link's own gate, and a gated
// OUTFALL on the inflow end. The structure kernels in HydStructures.cpp
// implemented only the first half, so a tide gate modelled the ordinary way —
// a gated outfall with an orifice or weir on it — admitted the sea. FV routes
// its structure links through the same code (Routing.cpp stepFv ->
// non_conduit_fn), so both solvers failed identically.
// ===========================================================================

namespace {

/**
 * @brief Write a structure backflow fixture with an otherwise unforced mesh conduit.
 *
 * The dead-end JU-to-JA conduit supplies an FV mesh; the tested S1 structure connects JA to the
 * elevated outfall. Uses one-hour CFS units. Truncates the destination input file and returns its
 * path even when stream creation/write fails; does not run the model or check output stream status.
 * Numeric deck quantities use CFS/feet conventions.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir(); callers choose distinct
 *     filesystem-safe names.
 * @param[in] routing Routing token inserted verbatim into FLOW_ROUTING; intended FV or DYNWAVE,
 *     non-null for pointer arguments.
 * @param[in] kind "orifice" builds a side orifice; "weir" a transverse weir; every other value
 *     selects a functional/head outlet.
 * @param[in] link_gate Non-null gate token inserted into the selected structure row.
 * @param[in] outfall_gate Non-null outfall gate token inserted at the fixed 108 ft stage.
 * @return Owned generated input path.
 */
std::string writeStructBackflowModel(const std::string& name, const char* routing,
                                     const std::string& kind, const char* link_gate,
                                     const char* outfall_gate) {
    const std::string path = outDir() + "/" + name + ".inp";
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         " << routing
       << "\nSTART_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             01:00:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         5\n"
          "ALLOW_PONDING        NO\n\n"
          "[JUNCTIONS]\nJU  100.0  10.0  0  0  0\nJA  100.0  10.0  0  0  0\n\n"
          "[OUTFALLS]\nOF  100.0  FIXED  108.0  "
       << outfall_gate
       << "\n\n"
          "[CONDUITS]\nC0  JU  JA  200  0.013  0  0  0  0\n\n";

    if (kind == "orifice") {
        os << "[ORIFICES]\nS1  JA  OF  SIDE  0  0.65  " << link_gate << "  0\n\n";
    } else if (kind == "weir") {
        os << "[WEIRS]\nS1  JA  OF  TRANSVERSE  0  3.33  " << link_gate << "  0  0  YES\n\n";
    } else { // outlet
        os << "[OUTLETS]\nS1  JA  OF  0  FUNCTIONAL/HEAD  10.0  0.5  " << link_gate << "\n\n";
    }

    os << "[XSECTIONS]\nC0  CIRCULAR  2.0  0  0  0  1\n";
    if (kind == "orifice")
        os << "S1  RECT_CLOSED  2.0  2.0  0  0\n";
    else if (kind == "weir")
        os << "S1  RECT_OPEN    2.0  4.0  0  0\n";
    os << "\n[TIMESERIES]\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\n"
          "NODES ALL\nLINKS ALL\n";
    return path;
}

} // namespace

// Each structure, each gate. The ungated run must admit real backflow or the
// gated runs prove nothing, so that is asserted rather than assumed.
TEST(FvEngine, StructureFlapGatesBlockBackflow) {
    for (const char* routing : {"DYNWAVE", "FV"}) {
        for (const char* kind : {"orifice", "weir", "outlet"}) {
            const std::string stem = std::string("sflap_") + routing + "_" + kind + "_";

            const RunResult open =
                runModel(writeStructBackflowModel(stem + "open", routing, kind, "NO", "NO"));
            ASSERT_TRUE(open.parsed) << stem << "open";
            const auto oit = open.peak_flow.find("S1");
            ASSERT_NE(oit, open.peak_flow.end()) << stem << "open: no S1 row in the flow summary";
            const double open_flow = oit->second;
            ASSERT_GT(open_flow, 0.1) << stem << ": the ungated fixture admitted no backflow ("
                                      << open_flow << " cfs), so the gated cases prove nothing";

            // "link" is the structure's own Gated column; "outfall" is the
            // [OUTFALLS] Gated column, which the structure kernels ignored.
            const struct {
                const char* tag;
                const char* lg;
                const char* og;
            } gated[] = {{"link", "YES", "NO"}, {"outfall", "NO", "YES"}};

            for (const auto& c : gated) {
                const RunResult r =
                    runModel(writeStructBackflowModel(stem + c.tag, routing, kind, c.lg, c.og));
                ASSERT_TRUE(r.parsed) << stem << c.tag;
                const auto it = r.peak_flow.find("S1");
                ASSERT_NE(it, r.peak_flow.end()) << stem << c.tag;
                EXPECT_LT(it->second, 0.01 * open_flow)
                    << stem << c.tag << ": peak flow " << it->second << " cfs against " << open_flow
                    << " cfs ungated — the gate is open";
            }
        }
    }
}

// FV has to agree with DW on the gated answer, not merely be closed itself.
TEST(FvEngine, StructureFlapGatesMatchDynamicWave) {
    for (const char* kind : {"orifice", "weir", "outlet"}) {
        const struct {
            const char* tag;
            const char* lg;
            const char* og;
        } gated[] = {{"link", "YES", "NO"}, {"outfall", "NO", "YES"}};
        for (const auto& c : gated) {
            const std::string stem = std::string("sflapcmp_") + kind + "_" + c.tag + "_";
            const RunResult dw =
                runModel(writeStructBackflowModel(stem + "dw", "DYNWAVE", kind, c.lg, c.og));
            const RunResult fv =
                runModel(writeStructBackflowModel(stem + "fv", "FV", kind, c.lg, c.og));
            ASSERT_TRUE(dw.parsed && fv.parsed) << stem;
            EXPECT_NEAR(fv.peak_flow.at("S1"), dw.peak_flow.at("S1"), 0.05)
                << stem << ": FV " << fv.peak_flow.at("S1") << " cfs vs DW "
                << dw.peak_flow.at("S1") << " cfs";
        }
    }
}

// ===========================================================================
// Stage 2 — force-main friction, structure coupling, inert-option warnings
// ===========================================================================

namespace {

/**
 * @brief Write a dry-start Hazen-Williams force-main fixture under 25 CFS inflow.
 *
 * Uses a 2 ft FORCE_MAIN with C=120 and a fixed 95 ft outfall, two-hour duration, and H-W friction
 * option. Truncates the destination input file and returns its path even when stream creation/write
 * fails; does not run the model or check output stream status. Numeric deck quantities use CFS/feet
 * conventions.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir(); callers choose distinct
 *     filesystem-safe names.
 * @param[in] routing Routing token inserted verbatim into FLOW_ROUTING; intended FV or DYNWAVE,
 *     non-null for pointer arguments.
 * @return Owned generated input path.
 */
std::string writeForceMainModel(const std::string& name, const char* routing) {
    const std::string path = outDir() + "/" + name + ".inp";
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         " << routing
       << "\nFORCE_MAIN_EQUATION  H-W\n"
          "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             02:00:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         5\n"
          "ALLOW_PONDING        NO\n\n"
          // JA starts DRY: a 20 ft initial head column slamming the main is a
          // genuine surge (reported peak 51 cfs now that link flow is the
          // face flux), and the observable here is the steady H-W friction
          // law, not the fixture's initial condition. The main still
          // pressurizes fully at the steady 25 cfs (6.9x full depth).
          "[JUNCTIONS]\nJA  100.0  30.0  0  0  0\n\n"
          "[OUTFALLS]\nOF   90.0  FIXED  95.0  NO\n\n"
          "[CONDUITS]\nFM  JA  OF  1000  0.01  0  0  0  0\n\n"
          "[XSECTIONS]\nFM  FORCE_MAIN  2.0  120  0  0  1\n\n"
          "[INFLOWS]\nJA  FLOW  \"\"  FLOW  1.0  1.0  25.0\n\n"
          "[TIMESERIES]\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
    return path;
}

} // namespace

// A pressurized force main obeys Hazen-Williams, not the equivalent Manning n
// the parser substitutes so its free-surface reaches still march. DW switches
// laws once the main is full; FV used Manning at all depths, so the surcharge
// head loss — the whole point of a force main — was wrong.
TEST(FvEngine, ForceMainUsesItsPressurizedFrictionLaw) {
    const RunResult fv = runModel(writeForceMainModel("fmain_fv", "FV"));
    const RunResult dw = runModel(writeForceMainModel("fmain_dw", "DYNWAVE"));
    ASSERT_TRUE(fv.parsed && dw.parsed);
    ASSERT_GT(dw.peak_flow.at("FM"), 1.0) << "fixture never pressurized";

    EXPECT_NEAR(fv.peak_flow.at("FM"), dw.peak_flow.at("FM"), 0.20 * dw.peak_flow.at("FM"))
        << "FV " << fv.peak_flow.at("FM") << " cfs vs DW " << dw.peak_flow.at("FM")
        << " cfs — Manning is still being used full";
    EXPECT_LT(std::fabs(fv.continuity_pct), 0.5)
        << "routing continuity " << fv.continuity_pct << " %";
}

// FV_STRUCTURE_COUPLING was parsed, written, C-API exposed and read nowhere.
// A routing step spans many substeps, across which a weir's head difference
// moves while a frozen discharge does not.
TEST(FvEngine, StructureCouplingSubstepTracksTheMovingHead) {
    auto run_coupling = [](const char* tag, const char* routing, const char* mode) {
        std::ifstream in(std::string(kUnitDataDir) + "/fv_structures.inp");
        EXPECT_TRUE(in.good()) << "cannot open fv_structures.inp";
        const std::string path = outDir() + "/coupling_" + tag + ".inp";
        {
            std::ofstream os(path);
            std::string line;
            while (std::getline(in, line)) {
                if (line.rfind("FLOW_ROUTING", 0) == 0) {
                    os << "FLOW_ROUTING         " << routing << "\n";
                    if (mode)
                        os << "FV_STRUCTURE_COUPLING " << mode << "\n";
                } else {
                    os << line << "\n";
                }
            }
        }
        const std::string rpt = outDir() + "/coupling_" + tag + ".rpt";
        const std::string out = outDir() + "/coupling_" + tag + ".out";
        EXPECT_EQ(swmm_engine_run(path.c_str(), rpt.c_str(), out.c_str(), nullptr), 0);
        return parseReport(rpt);
    };

    const RunResult frozen = run_coupling("frozen", "FV", "ROUTING_STEP");
    const RunResult substep = run_coupling("substep", "FV", "SUBSTEP");
    const RunResult dw = run_coupling("dw", "DYNWAVE", nullptr);
    ASSERT_TRUE(frozen.parsed && substep.parsed && dw.parsed);

    // A junction at a structure holds real storage, so its head is integrated
    // and a frozen weir keeps spending a head difference that has already gone.
    // Until 2026-12-20 the frozen weir peaked at 22.8 cfs (SUBSTEP 11.5, DW 3.9)
    // in the first minutes: under local stepping the junctions at its ends
    // stepped past their storage limit at the end of every routing step. With
    // that limit kept, as global stepping always kept it, both modes peak at
    // 5.3 cfs here and the peak no longer separates them: SUBSTEP must be no
    // farther from DW than frozen, and the two runs must differ.
    ASSERT_TRUE(frozen.peak_flow.count("W1") && substep.peak_flow.count("W1") &&
                dw.peak_flow.count("W1"));
    const double dw_peak = dw.peak_flow.at("W1");
    EXPECT_LE(std::fabs(substep.peak_flow.at("W1") - dw_peak),
              std::fabs(frozen.peak_flow.at("W1") - dw_peak))
        << "weir peak " << substep.peak_flow.at("W1") << " cfs under SUBSTEP, "
        << frozen.peak_flow.at("W1") << " frozen, " << dw_peak << " DW";
    auto bytes = [](const char* tag) {
        std::ifstream in(outDir() + "/coupling_" + tag + ".out", std::ios::binary);
        std::stringstream ss;
        ss << in.rdbuf();
        return ss.str();
    };
    EXPECT_NE(bytes("substep"), bytes("frozen")) << "FV_STRUCTURE_COUPLING is not read";
    EXPECT_LT(std::fabs(substep.continuity_pct), 0.5)
        << "routing continuity " << substep.continuity_pct << " %";
    EXPECT_LT(std::fabs(frozen.continuity_pct), 0.5)
        << "routing continuity " << frozen.continuity_pct << " %";
}

// ===========================================================================
// Stage 3 — the report has to describe the run that actually happened
// ===========================================================================

namespace {

/**
 * @brief Search report lines for a literal substring.
 *
 * Performs no case folding, section restriction or parsing; leaves the file unchanged.
 *
 * @param[in] rpt Readable report path; open failure records a nonfatal expectation.
 * @param[in] needle Substring to match; an empty string matches the first line read.
 * @return True on the first matching line; false if no line matches or the report cannot be read.
 */
bool reportHas(const std::string& rpt, const std::string& needle) {
    std::ifstream in(rpt);
    EXPECT_TRUE(in.good()) << rpt;
    std::string line;
    while (std::getline(in, line))
        if (line.find(needle) != std::string::npos)
            return true;
    return false;
}

/**
 * @brief Return an exact first-column row from a named report summary table.
 *
 * Stops at a blank row once the table opens; does not parse values or enforce a schema beyond
 * first-column matching.
 *
 * @param[in] rpt Report path; open failure records a nonfatal expectation.
 * @param[in] table Substring identifying the table header; a new match resets dashed-rule counting.
 * @param[in] name Exact first-column row identifier after two dashed rules.
 * @return Owned complete original matching line, or an empty string if absent/unreadable.
 */
std::string tableRow(const std::string& rpt, const std::string& table, const std::string& name) {
    std::ifstream in(rpt);
    EXPECT_TRUE(in.good()) << rpt;
    std::string line;
    bool ins = false;
    int rules = 0;
    while (std::getline(in, line)) {
        if (line.find(table) != std::string::npos) {
            ins = true;
            rules = 0;
            continue;
        }
        if (!ins)
            continue;
        if (line.find("---") != std::string::npos) {
            ++rules;
            continue;
        }
        if (rules < 2)
            continue;
        std::istringstream ss(line);
        std::string first;
        if (!(ss >> first))
            break;
        if (first == name)
            return line;
    }
    return {};
}

} // namespace

// ---------------------------------------------------------------------------
// A flooding pass-through junction (see AnOverloadedPassThroughJunctionFloodsAtItsRim).
//
// Once the injection cap filled a splice's cells to the rim, the junction went
// to the solved path, which held its head at the rim and booked the surplus as
// flooding. Booking it left no carry, and the carry was the only thing keeping
// the junction solved, so the next refresh read it as clean, spliced it again,
// and the cap refilled the cells: it flipped every substep (looped-fm junction
// 50, 2026-12-21: 19,212 switches in 30,546 refreshes). While spliced, the pipe
// from the dead end behind it drained straight into the outlet pipe, so the
// dead end never flooded and the junction's own balance broke.
// ---------------------------------------------------------------------------

namespace {

/**
 * @brief Write an overloaded degree-two junction with an equally rimmed dead end behind it.
 *
 * JU is a dead end with 2 CFS and JM takes 20 CFS; both are 5 ft deep on the same invert, so once
 * JM floods at its rim JU cannot push its inflow through C1 and floods too (as under DW). Two-hour
 * CFS deck, no ponding. Truncates the destination and returns its path without checking the write.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir().
 * @param[in] routing Routing token inserted verbatim into FLOW_ROUTING (FV or DYNWAVE).
 * @return Owned generated input path.
 */
std::string writeFloodedSpliceModel(const std::string& name, const char* routing) {
    const std::string path = outDir() + "/" + name + ".inp";
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         " << routing
       << "\nSTART_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             02:00:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         5\n"
          "ALLOW_PONDING        NO\n\n"
          "[JUNCTIONS]\nJU  100.0  5.0  0  0  0\nJM  100.0  5.0  0  0  0\n\n"
          "[OUTFALLS]\nOF   97.0  FREE  NO\n\n"
          "[CONDUITS]\nC1  JU  JM  100  0.013  0  0  0  0\n"
          "C2  JM  OF  100  0.013  0  0  0  0\n\n"
          "[XSECTIONS]\nC1  CIRCULAR  1.0  0  0  0  1\nC2  CIRCULAR  1.0  0  0  0  1\n\n"
          "[INFLOWS]\nJU  FLOW  \"\"  FLOW  1.0  1.0  2.0\nJM  FLOW  \"\"  FLOW  1.0  1.0  20.0\n\n"
          "[TIMESERIES]\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
    return path;
}

/**
 * @brief Read one whitespace-separated field of a node's row in a report summary table.
 *
 * @param[in] rpt Report path.
 * @param[in] table Table header substring, as tableRow takes it.
 * @param[in] node Exact first-column node identifier.
 * @param[in] field Zero-based field index, the node name being field 0.
 * @return The field as a number, or NaN if the row or field is missing.
 */
double tableField(const std::string& rpt, const std::string& table, const std::string& node,
                  int field) {
    std::istringstream ss(tableRow(rpt, table, node));
    std::string tok;
    for (int i = 0; ss >> tok; ++i)
        if (i == field)
            return std::stod(tok);
    return std::nan("");
}

} // namespace

TEST(FvEngine, AFloodingPassThroughJunctionKeepsItsHeadSoTheDeadEndBehindItFloods) {
    const RunResult fv = runModel(writeFloodedSpliceModel("splice_flood_fv", "FV"));
    ASSERT_TRUE(fv.parsed) << "the FV run did not finish";
    const RunResult dw = runModel(writeFloodedSpliceModel("splice_flood_dw", "DYNWAVE"));
    ASSERT_TRUE(dw.parsed) << "the DW run did not finish";
    const std::string rpt_fv = outDir() + "/splice_flood_fv.rpt";
    const std::string rpt_dw = outDir() + "/splice_flood_dw.rpt";

    // Node Flooding Summary: name, hours, max rate, days, hr:min, volume (10^6 gal), ponded.
    const double ju_dw = tableField(rpt_dw, "Node Flooding Summary", "JU", 5);
    ASSERT_GT(ju_dw, 0.1) << "the DW control did not flood JU's inflow";
    // Measured before the fix: 0.000 against DW's 0.110 (all of JU's 2 cfs for 2 h).
    const double ju_fv = tableField(rpt_fv, "Node Flooding Summary", "JU", 5);
    EXPECT_NEAR(ju_fv, ju_dw, 0.1 * ju_dw)
        << "JU flooded " << ju_fv << " 10^6 gal against DW's " << ju_dw
        << ": its inflow drained through the junction's splice";

    // Before the fix JM averaged 3.66 ft; DW holds it at 4.99.
    double davg = 0.0, dmax = 0.0;
    ASSERT_TRUE(nodeDepthSummary(rpt_fv, "JM", davg, dmax));
    EXPECT_NEAR(davg, 5.0, 0.2) << "JM average depth " << davg << " ft is not held at its rim";

    // Node Inflow Summary: name, type, max lateral, max total, days, hr:min, lateral volume,
    // total volume, flow balance error %. Before the fix: -22.5 % (DW 0.06 %).
    const double jm_err = tableField(rpt_fv, "Node Inflow Summary", "JM", 8);
    EXPECT_LT(std::fabs(jm_err), 1.0) << "JM flow balance error " << jm_err << " %";
    EXPECT_LT(std::fabs(fv.continuity_pct), 0.5)
        << "routing continuity " << fv.continuity_pct << " %";
}

// Under FV the report said "STEADY", classified every conduit as 100 % dry,
// left the Conduit Surcharge Summary permanently empty, and printed the
// explicit substep count under "Average Iterations per Step" — where values in
// the hundreds read as catastrophic non-convergence of a loop FV does not have.
TEST(FvEngine, ReportDescribesTheRunItActuallyMade) {
    std::ifstream in(std::string(kUnitDataDir) + "/fv_structures.inp");
    ASSERT_TRUE(in.good());
    const std::string inp = outDir() + "/report_fv.inp";
    {
        std::ofstream os(inp);
        std::string line;
        while (std::getline(in, line))
            os << (line.rfind("FLOW_ROUTING", 0) == 0 ? "FLOW_ROUTING         FV" : line) << "\n";
    }
    const std::string rpt = outDir() + "/report_fv.rpt";
    const std::string out = outDir() + "/report_fv.out";
    ASSERT_EQ(swmm_engine_run(inp.c_str(), rpt.c_str(), out.c_str(), nullptr), 0);

    EXPECT_TRUE(reportHas(rpt, "Flow Routing Method ...... FV"))
        << "the routing method is misreported";

    // The substep count is relabelled, and the convergence percentage of a
    // scheme that never iterates is n/a rather than a plausible 0.00.
    EXPECT_TRUE(reportHas(rpt, "Average Substeps per Step"));
    EXPECT_FALSE(reportHas(rpt, "Average Iterations per Step"));
    EXPECT_TRUE(reportHas(rpt, "% of Steps Not Converging   :      n/a"));

    // Flow classification: at least one conduit must be classified as flowing.
    // C2 runs full-length subcritical on this model.
    const std::string cls = tableRow(rpt, "Flow Classification Summary", "C2");
    ASSERT_FALSE(cls.empty()) << "C2 missing from the classification table";
    {
        const auto v = trailingNumbers(cls);
        ASSERT_GE(v.size(), 10u) << cls;
        // v[0] is the length ratio; v[1..3] are Dry / Up Dry / Down Dry.
        EXPECT_LT(v[1] + v[2] + v[3], 0.5) << "C2 reported as mostly dry: " << cls;
        EXPECT_GT(v[4] + v[5], 0.5) << "C2 never classified as flowing: " << cls;
    }

    // Conduit Surcharge Summary: CB runs full on this model, so the table must
    // list it rather than saying nothing surcharged.
    EXPECT_FALSE(reportHas(rpt, "No conduits were surcharged")) << "CB surcharges on this model";
    EXPECT_FALSE(tableRow(rpt, "Conduit Surcharge Summary", "CB").empty())
        << "CB missing from the surcharge table";
}

// FV_TIME_INTEGRATION RK2 takes the tiered path away for the whole run
// (ExplicitFvSolver::ltsEligible), and nothing said so: a Bellinge run on RK2
// stepped every cell at the smallest stable step and stalled at its first
// storm while FV_LTS still read YES. The warning names FV_LTS only when local
// time stepping was asked for and is lost.
TEST(FvEngine, Rk2WarnsThatLocalTimeSteppingIsOff) {
    auto run_with = [](const char* tag, const char* extra) {
        std::ifstream in(std::string(kUnitDataDir) + "/fv_structures.inp");
        EXPECT_TRUE(in.good()) << "cannot open fv_structures.inp";
        const std::string inp = outDir() + "/lts_rk2_" + tag + ".inp";
        {
            std::ofstream os(inp);
            std::string line;
            while (std::getline(in, line)) {
                if (line.rfind("FLOW_ROUTING", 0) == 0)
                    os << "FLOW_ROUTING         FV\n" << extra;
                else
                    os << line << "\n";
            }
        }
        const std::string rpt = outDir() + "/lts_rk2_" + tag + ".rpt";
        const std::string out = outDir() + "/lts_rk2_" + tag + ".out";
        EXPECT_EQ(swmm_engine_run(inp.c_str(), rpt.c_str(), out.c_str(), nullptr), 0);
        return rpt;
    };
    const std::string warning = "WARNING 105: FV_LTS";

    EXPECT_TRUE(reportHas(run_with("rk2", "FV_TIME_INTEGRATION  RK2\n"), warning))
        << "RK2 turned local time stepping off without a warning";
    EXPECT_FALSE(reportHas(run_with("euler", "FV_TIME_INTEGRATION  EULER\n"), warning))
        << "EULER keeps local time stepping, so there is nothing to warn about";
    EXPECT_FALSE(
        reportHas(run_with("rk2_nolts", "FV_TIME_INTEGRATION  RK2\nFV_LTS  NO\n"), warning))
        << "FV_LTS NO asked for no tiers, so RK2 takes nothing away";
}

// ===========================================================================
// Stage 4 — the corpus that would have caught all of it
// ===========================================================================

namespace {

/**
 * @brief Run the process-coverage structures model under the selected routing method.
 *
 * Copies fv_structures.inp from the unit data directory, replaces column-zero FLOW_ROUTING, and
 * overwrites tagged .inp/.rpt/.out artifacts. Input-open/run errors use nonfatal expectations;
 * output streams are not checked and parsing still follows.
 *
 * @param[in] tag Filesystem-safe artifact tag appended to structures_ beneath outDir().
 * @param[in] routing Routing token inserted verbatim into FLOW_ROUTING; intended FV or DYNWAVE,
 *     non-null for pointer arguments.
 * @return Parsed report metrics, which may be default/partial after a failure.
 */
RunResult runStructures(const std::string& tag, const char* routing) {
    std::ifstream in(std::string(kUnitDataDir) + "/fv_structures.inp");
    EXPECT_TRUE(in.good()) << "cannot open fv_structures.inp";
    const std::string inp = outDir() + "/structures_" + tag + ".inp";
    {
        std::ofstream os(inp);
        std::string line;
        while (std::getline(in, line))
            os << (line.rfind("FLOW_ROUTING", 0) == 0
                       ? std::string("FLOW_ROUTING         ") + routing
                       : line)
               << "\n";
    }
    const std::string rpt = outDir() + "/structures_" + tag + ".rpt";
    const std::string out = outDir() + "/structures_" + tag + ".out";
    EXPECT_EQ(swmm_engine_run(inp.c_str(), rpt.c_str(), out.c_str(), nullptr), 0);
    return parseReport(rpt);
}

} // namespace

// The gate that fails if forcing.structure_flow is dropped. Before this model
// existed, deleting that field entirely would have passed all 57 FV tests — it
// was nullptr in every one of them. A pump, an orifice, a weir and an outlet
// must each carry water.
TEST(FvEngine, EveryStructureTypeCarriesFlowUnderFv) {
    const RunResult fv = runStructures("fv", "FV");
    ASSERT_TRUE(fv.parsed);

    for (const char* link : {"P1", "OR1", "W1", "OL1"}) {
        ASSERT_TRUE(fv.peak_flow.count(link)) << link << " missing from the report";
        EXPECT_GT(fv.peak_flow.at(link), 0.1)
            << link << " carried " << fv.peak_flow.at(link)
            << " cfs — the structure callback is not reaching the solver";
    }
    EXPECT_LT(std::fabs(fv.continuity_pct), 0.5)
        << "routing continuity " << fv.continuity_pct << " %";
}

// The same network under both solvers. Routed volume is a property of the
// network and the forcing rather than the scheme, so it must agree closely;
// the structures agree to engineering tolerance, the weir excepted — see below.
TEST(FvEngine, StructuresModelAgreesWithDynamicWave) {
    const RunResult fv = runStructures("fv", "FV");
    const RunResult dw = runStructures("dw", "DYNWAVE");
    ASSERT_TRUE(fv.parsed && dw.parsed);

    EXPECT_LT(std::fabs(fv.continuity_pct), 0.5) << "FV continuity";
    EXPECT_LT(std::fabs(dw.continuity_pct), 1.0) << "DW continuity";

    EXPECT_NEAR(fv.outflow_volume, dw.outflow_volume, 0.15 * dw.outflow_volume)
        << "FV routed " << fv.outflow_volume << " acre-ft against DW's " << dw.outflow_volume;

    // Pump, orifice and outlet converge smoothly toward DW as the mesh refines
    // (P1 5.50→5.60 against 6.26 over min_cells 4→16), so a 30 % band holds at
    // the default resolution.
    for (const char* link : {"P1", "OR1", "OL1"}) {
        EXPECT_NEAR(fv.peak_flow.at(link), dw.peak_flow.at(link), 0.30 * dw.peak_flow.at(link))
            << link << ": FV " << fv.peak_flow.at(link) << " vs DW " << dw.peak_flow.at(link);
    }

    // The WEIR is held to a looser bound, and the reason is worth stating
    // because it is NOT a defect in the weir.
    //
    // Its peak scatters with refinement (5.71 / 7.32 / 6.38 cfs at min_cells
    // 4 / 8 / 16, against DW's 3.89) while the head driving it converges
    // cleanly: J2's mean depth settles at 1.47 ft and its MAX falls
    // monotonically 1.84 → 1.66 → 1.58 toward DW's 1.38. Two things stack on
    // that head. Q ∝ h^1.5 turns the residual ~7 % head offset — the same
    // mesh-convergence gap that has the pump reading 5.50 against 6.26 — into
    // ~34 % of discharge. And "peak" here is a routing-step MEAN sampled at
    // the worst step, of a transient whose duration is itself shrinking with
    // refinement, which is a noisy statistic by construction.
    //
    // So the bound is loose because the statistic is noisy, not because
    // something is unexplained. Publishing the step-mean discharge rather than
    // the last substep's sample already removed the genuine defect here: it
    // brought these from 12.1 / 14.3 / 7.4.
    EXPECT_LT(fv.peak_flow.at("W1"), 3.0 * dw.peak_flow.at("W1"))
        << "weir " << fv.peak_flow.at("W1") << " vs DW " << dw.peak_flow.at("W1");
}

// ===========================================================================
// A CSO weir spilling into a small junction (Bellinge chambers, 2026-11-03)
// ===========================================================================

namespace {

/**
 * @brief Write a CSO chamber fixture: a throttled chamber spilling over a weir into a junction.
 *
 * Copy of Bellinge's G60F60Y chamber in CMS/metres: 1.2 m3/s for 1.5 h into chamber CH, whose
 * tabular outlet passes at most 0.08 m3/s on to OUT1; the rest crosses transverse weir W_CSO into
 * plain junction OV, which drains by a 0.8 m pipe to OUT2. Truncates the destination input file and
 * returns its path even when stream creation/write fails; does not run the model.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir().
 * @param[in] routing Routing token inserted verbatim into FLOW_ROUTING; FV or DYNWAVE.
 * @param[in] lts False writes FV_LTS NO; true leaves local time stepping at its default.
 * @return Owned generated input path.
 */
std::string writeCsoChamberModel(const std::string& name, const char* routing, bool lts) {
    const std::string path = outDir() + "/" + name + ".inp";
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CMS\nFLOW_ROUTING         " << routing
       << "\nLINK_OFFSETS         DEPTH\n"
          "START_DATE           06/29/2012\nSTART_TIME           00:00:00\n"
          "END_DATE             06/29/2012\nEND_TIME             04:00:00\n"
          "REPORT_STEP          00:00:30\nROUTING_STEP         10\nMIN_SURFAREA         1.167\n"
       << (lts ? "" : "FV_LTS               NO\n")
       << "\n[JUNCTIONS]\nJ_UP   12.959  2.46  0 0 0\nCH     11.989  2.33  0 0 0\n"
          "J_THR  11.269  2.58  0 0 0\nOV     11.989  2.33  0 0 0\n\n"
          "[OUTFALLS]\nOUT1   11.000  FREE NO\nOUT2   11.199  FREE NO\n\n"
          "[CONDUITS]\nC_IN   J_UP   CH    59.1  0.013 0 0.06 0 0\n"
          "C_THR  J_THR  OUT1  20.0  0.013 0 0    0 0\nC_OV   OV     OUT2  33.9  0.013 0 0    0 0\n\n"
          "[OUTLETS]\nO_THR  CH  J_THR  0  TABULAR/HEAD  THRCURVE  NO\n\n"
          "[WEIRS]\nW_CSO  CH  OV  TRANSVERSE  1.38  1.77  NO  0  0  NO\n\n"
          "[XSECTIONS]\nC_IN   CIRCULAR  0.70 0 0 0 1\nC_THR  CIRCULAR  0.30 0 0 0 1\n"
          "C_OV   CIRCULAR  0.80 0 0 0 1\nW_CSO  RECT_OPEN 0.95 2 0 0 1\n\n"
          "[CURVES]\nTHRCURVE RATING 0 0\nTHRCURVE 0.57 0.0712\nTHRCURVE 0.78 0.08\n"
          "THRCURVE 1.0 0.0676\nTHRCURVE 1.3 0.0741\nTHRCURVE 1.4 0.08\nTHRCURVE 7.93 0.08\n\n"
          "[TIMESERIES]\nHYD 06/29/2012 00:00 0.0\nHYD 06/29/2012 00:30 1.2\n"
          "HYD 06/29/2012 02:00 1.2\nHYD 06/29/2012 02:30 0.0\nHYD 06/29/2012 04:00 0.0\n\n"
          "[INFLOWS]\nJ_UP  FLOW  HYD  FLOW  1.0  1.0  0\n\n"
          "[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
    return path;
}

/**
 * @brief Write a CSO chain fixture: a weir into a manhole that must fill to push water uphill.
 *
 * Copy of Bellinge's G80F66 chain in CMS/metres: 1.2 m3/s for 1.5 h into basin CY spills over W_Y
 * into plain junction JX, whose only way on is 0.8 m pipe C_UP, climbing 0.54 m into basin CB; CB
 * spills over W_B into JO, which drains by C_OUT to OUT. Truncates the destination input file and
 * returns its path even when stream creation/write fails; does not run the model.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir().
 * @return Owned generated input path.
 */
std::string writeCsoChainModel(const std::string& name) {
    const std::string path = outDir() + "/" + name + ".inp";
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CMS\nFLOW_ROUTING         FV\n"
          "LINK_OFFSETS         DEPTH\n"
          "START_DATE           06/29/2012\nSTART_TIME           00:00:00\n"
          "END_DATE             06/29/2012\nEND_TIME             04:00:00\n"
          "REPORT_STEP          00:00:30\nROUTING_STEP         10\nMIN_SURFAREA         1.167\n\n"
          "[JUNCTIONS]\nJX  34.319  3.08  0 0 0\nJO  35.669  0.95  0 0 0\n\n"
          "[STORAGE]\nCY  34.169  3.231  0  TABULAR  YBAS  0 0\n"
          "CB  34.860  2.46   0  TABULAR  BBAS  0 0\n\n"
          "[OUTFALLS]\nOUT  34.630  FREE  NO\n\n"
          "[CONDUITS]\nC_UP   CB  JX   14.82  0.013 0 0 0 0\nC_OUT  JO  OUT  14.91  0.013 0 0 0 0\n\n"
          "[WEIRS]\nW_Y  CY  JX  TRANSVERSE  1.26  1.77  NO   0 0 YES\n"
          "W_B  CB  JO  TRANSVERSE  1.10  1.77  YES  0 0 NO\n\n"
          "[XSECTIONS]\nC_UP   CIRCULAR   0.80 0 0 0 1\nC_OUT  CIRCULAR   0.80 0 0 0 1\n"
          "W_Y    RECT_OPEN  5.00 3.15 0 0 1\nW_B    RECT_OPEN  2.46 7.00 0 0 1\n\n"
          "[CURVES]\nYBAS STORAGE 0 2.4\nYBAS 0.4 4.95\nYBAS 3.23 4.95\n"
          "BBAS STORAGE 0 0\nBBAS 0.14 12\nBBAS 0.33 100\nBBAS 0.53 240\nBBAS 0.74 344\n"
          "BBAS 1.13 478\nBBAS 1.80 617\n\n"
          "[TIMESERIES]\nHYD 06/29/2012 00:00 0.0\nHYD 06/29/2012 00:30 1.2\n"
          "HYD 06/29/2012 02:00 1.2\nHYD 06/29/2012 02:30 0.0\nHYD 06/29/2012 04:00 0.0\n\n"
          "[INFLOWS]\nCY  FLOW  HYD  FLOW  1.0  1.0  0\n\n"
          "[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
    return path;
}

/**
 * @brief Write a throttle fixture: a small steep pipe below a chamber that spills over a weir.
 *
 * Copy of Bellinge's G75F65Y chamber in CMS/metres: up to 0.2 m3/s into chamber JY, whose 104 mm
 * throttle C_THR falls 8 % to OUT1 and runs full; the rest crosses transverse weir W_CSO into
 * junction JX, which drains by a 0.3 m pipe to OUT2. FV_PRESSURE_CLOSURE is TPA. Truncates the
 * destination input file and returns its path even when stream creation/write fails; does not run
 * the model.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir().
 * @param[in] lts False writes FV_LTS NO; true leaves local time stepping at its default.
 * @return Owned generated input path.
 */
std::string writeThrottleBelowWeirModel(const std::string& name, bool lts) {
    const std::string path = outDir() + "/" + name + ".inp";
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CMS\nFLOW_ROUTING         FV\n"
          "LINK_OFFSETS         DEPTH\n"
          "START_DATE           06/29/2012\nSTART_TIME           00:00:00\n"
          "END_DATE             06/29/2012\nEND_TIME             03:00:00\n"
          "REPORT_STEP          00:00:30\nROUTING_STEP         10\nMIN_SURFAREA         1.167\n"
          "FV_PRESSURE_CLOSURE  TPA\n"
       << (lts ? "" : "FV_LTS               NO\n")
       << "\n[JUNCTIONS]\nJY  30.700  1.269  0 0 0\nJX  30.579  1.390  0 0 0\n\n"
          "[OUTFALLS]\nOUT1  29.919  FREE NO\nOUT2  30.419  FREE NO\n\n"
          "[CONDUITS]\nC_THR  JY  OUT1  9.449  0.013 0 0 0 0\n"
          "C_OV   JX  OUT2  8.384  0.013 0 0 0 0\n\n"
          "[WEIRS]\nW_CSO  JY  JX  TRANSVERSE  0.249  1.77  NO  0  0  NO\n\n"
          "[XSECTIONS]\nC_THR  CIRCULAR  0.104 0 0 0 1\nC_OV   CIRCULAR  0.30  0 0 0 1\n"
          "W_CSO  RECT_OPEN 1.01 2.8 0 0 1\n\n"
          "[TIMESERIES]\nHYD 06/29/2012 00:00 0.0\nHYD 06/29/2012 00:30 0.2\n"
          "HYD 06/29/2012 01:30 0.2\nHYD 06/29/2012 02:00 0.0\nHYD 06/29/2012 03:00 0.0\n\n"
          "[INFLOWS]\nJY  FLOW  HYD  FLOW  1.0  1.0  0\n\n"
          "[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
    return path;
}

/**
 * @brief Write a pumped force main fixture: a wet well lifted 60 ft through two 656 ft pipes.
 *
 * The small-pump-fm model of the extran set in GPM/feet: a pump switched by the wet well's depth
 * feeds sealed junctions J1 and J2 (4 in. H-W mains C1, C2) and a free outfall at the top, where
 * C2 runs part full between pump cycles. FV_PRESSURE_CLOSURE is TPA. Truncates the destination
 * input file and returns its path even when stream creation/write fails; does not run the model.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir().
 * @param[in] lts FV_LTS YES or NO.
 * @param[in] cfl FV_CFL value.
 * @return Owned generated input path.
 */
std::string writePumpedForceMainModel(const std::string& name, bool lts, double cfl) {
    const std::string path = outDir() + "/" + name + ".inp";
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           GPM\nFLOW_ROUTING         FV\n"
       << "FV_PRESSURE_CLOSURE  TPA\nFV_LTS               " << (lts ? "YES" : "NO")
       << "\nFV_CFL               " << cfl
       << "\nLINK_OFFSETS         DEPTH\nFORCE_MAIN_EQUATION  H-W\nALLOW_PONDING        YES\n"
          "START_DATE           01/03/2019\nSTART_TIME           00:00:00\n"
          "END_DATE             01/03/2019\nEND_TIME             05:00:00\n"
          "REPORT_STEP          00:01:00\nROUTING_STEP         10\nMIN_SURFAREA         12.557\n\n"
          "[JUNCTIONS]\nJ1  20  0  0  3277.559055  0\nJ2  20  0  0  3277.559055  0\n\n"
          "[OUTFALLS]\nTOP  80  FREE  NO\n\n"
          "[STORAGE]\nWELL  0  10  0  FUNCTIONAL  12.6  0  0  0  0\n\n"
          "[CONDUITS]\nC1  J1  J2   656.167979  0.0123    0 0 0 0\n"
          "C2  J2  TOP  656.167979  0.009364  0 0 0 0\n\n"
          "[PUMPS]\nP1  WELL  J1  LIFT  ON  4  2\n\n"
          "[XSECTIONS]\nC1  FORCE_MAIN  0.333333  120 0 0 1\nC2  FORCE_MAIN  0.333333  120 0 0 1\n\n"
          "[CONTROLS]\nRULE P1_ON\nIF NODE WELL HEAD >= 4\nTHEN PUMP P1 STATUS = ON\n"
          "RULE P1_OFF\nIF NODE WELL HEAD <= 2\nTHEN PUMP P1 STATUS = OFF\n\n"
          "[DWF]\nWELL  FLOW  30\n\n"
          "[CURVES]\nLIFT  PUMP3  20 1000\nLIFT  40 800\nLIFT  60 600\nLIFT  80 400\nLIFT  100 200\n\n"
          "[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
    return path;
}

/**
 * @brief Write an overloaded network fixture: the extran1 layout with every pipe a 1 ft egg.
 *
 * 40 to 50 cfs enter three manholes whose pipes carry a few cfs, so the whole network fills,
 * floods and chatters between the part-full and pressurized regimes within minutes. CFS/feet,
 * FV_PRESSURE_CLOSURE TPA, 40 minutes. Truncates the destination input file and returns its path
 * even when stream creation/write fails; does not run the model.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir().
 * @param[in] lts FV_LTS YES or NO.
 * @param[in] cfl FV_CFL value.
 * @return Owned generated input path.
 */
std::string writeOverloadedEggNetworkModel(const std::string& name, bool lts, double cfl) {
    const std::string path = outDir() + "/" + name + ".inp";
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         FV\n"
       << "FV_PRESSURE_CLOSURE  TPA\nFV_LTS               " << (lts ? "YES" : "NO")
       << "\nFV_CFL               " << cfl
       << "\nLINK_OFFSETS         DEPTH\nALLOW_PONDING        NO\n"
          "START_DATE           01/01/2002\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2002\nEND_TIME             00:40:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         20\nVARIABLE_STEP        0\n"
          "MIN_SURFAREA         12.557\n\n"
          "[JUNCTIONS]\n80408  124.6  13.4  0 0 0\n80608  118.3  16.7  0 0 0\n"
          "81009  128.2   8.8  0 0 0\n81309  117.5  12.5  0 0 0\n82309  112.3  42.7  0 0 0\n"
          "10309  101.6   9.4  0 0 0\n15009  111.5  13.5  0 0 0\n16009  102.0  18.0  0 0 0\n"
          "16109  102.8  22.2  0 0 0\n\n"
          "[OUTFALLS]\n10208  89.9  FREE  NO\n\n"
          "[CONDUITS]\n8040  80408  80608  1800  0.015   0  0    0 0\n"
          "8060  80608  82309  2075  0.015   0  2.2  0 0\n"
          "8100  81009  81309  5100  0.015   0  0    0 0\n"
          "8130  81309  15009  3500  0.015   0  0    0 0\n"
          "1030  10309  10208  4500  0.016   0  0    0 0\n"
          "1570  15009  16009  5000  0.0154  0  0    0 0\n"
          "1600  16109  16009   500  0.015   0  0    0 0\n"
          "1630  16009  10309   300  0.015   0  0    0 0\n"
          "1602  82309  16109  5000  0.034   0  0    0 0\n\n[XSECTIONS]\n";
    for (const char* pipe :
         {"8040", "8060", "8100", "8130", "1030", "1570", "1600", "1630", "1602"})
        os << pipe << "  EGG  1 0 0 0 1\n";
    os << "\n[INFLOWS]\n80408  FLOW  Q1  FLOW  1.0  1.0\n81009  FLOW  Q2  FLOW  1.0  1.0\n"
          "82309  FLOW  Q3  FLOW  1.0  1.0\n\n"
          "[TIMESERIES]\nQ1  0  0\nQ1  0.25  45\nQ1  3  45\nQ2  0  0\nQ2  0.25  50\nQ2  3  50\n"
          "Q3  0  0\nQ3  0.25  40\nQ3  3  40\n\n"
          "[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
    return path;
}

/**
 * @brief Write a regulator fixture: a box conduit into a small storage drained by an orifice.
 *
 * A cut-down owa-extran tunnelmh: 500 cfs for half an hour down a 3000 ft 10 ft box into a
 * 10 ft2 storage, whose step limit is far below the conduit cells' own, drained by a side orifice
 * to a free outfall. CFS/feet, FV_PRESSURE_CLOSURE SLOT, fixed 5 s routing steps, one hour.
 * Truncates the destination input file and returns its path even when stream creation/write
 * fails; does not run the model.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir().
 * @param[in] lts_lines Option lines choosing the stepping, each ending in a newline.
 * @return Owned generated input path.
 */
std::string writeRegulatorModel(const std::string& name, const char* lts_lines) {
    const std::string path = outDir() + "/" + name + ".inp";
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         FV\n"
       << "FV_PRESSURE_CLOSURE  SLOT\n"
       << lts_lines
       << "LINK_OFFSETS         DEPTH\nALLOW_PONDING        NO\n"
          "START_DATE           01/01/2020\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2020\nEND_TIME             01:00:00\n"
          "REPORT_STEP          00:00:30\nROUTING_STEP         5\nVARIABLE_STEP        0\n"
          "MIN_SURFAREA         0\n\n[JUNCTIONS]\nLoadNode  -32  50  0  0  0\n\n"
          "[OUTFALLS]\nToTunnel  -50  FREE  NO\n\n"
          "[STORAGE]\nRegulator  -34  50  0  FUNCTIONAL  10  0  0  0  0\n\n"
          "[CONDUITS]\nStoragePipe  LoadNode  Regulator  3000  0.013  0  0  0  0\n\n"
          "[ORIFICES]\nGate  Regulator  ToTunnel  SIDE  0  0.9  NO  0.17\n\n"
          "[XSECTIONS]\nStoragePipe  RECT_CLOSED  10  10  0  0  1  0\n"
          "Gate  RECT_CLOSED  10  10  0  0\n\n"
          "[INFLOWS]\nLoadNode  FLOW  FlowIn  FLOW  1.0  500  0\n\n"
          "[TIMESERIES]\nFlowIn  0  1\nFlowIn  0.5  1\nFlowIn  0.6  0\nFlowIn  24  0\n\n"
          "[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
    return path;
}

/**
 * @brief Write a flooding storage fixture: a small chamber that fills and spills 1 cm above its
 * outfall.
 *
 * Copy of Bellinge's G71F320 in CMS/metres: 14 m3/s for an hour down an 86 m, 2.2 m pipe into
 * storage S (3.98 m2, 3.64 m deep), which drains by a 59 m, 2.25 m pipe with a 1.6 m inlet offset
 * to an outfall held 1 cm below S's rim, so nearly all of the inflow floods. A 3 m side pipe sets
 * a base step well below S's own, which LTS gives S a coarser tier than. FV_PRESSURE_CLOSURE
 * SLOT, two hours. Truncates the destination input file and returns its path even when stream
 * creation/write fails; does not run the model.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir().
 * @param[in] option_lines Option lines choosing the stepping, each ending in a newline.
 * @return Owned generated input path.
 */
std::string writeFloodingStorageModel(const std::string& name, const char* option_lines) {
    const std::string path = outDir() + "/" + name + ".inp";
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CMS\nFLOW_ROUTING         FV\n"
       << "FV_PRESSURE_CLOSURE  SLOT\n"
       << option_lines
       << "LINK_OFFSETS         DEPTH\nALLOW_PONDING        NO\n"
          "START_DATE           06/29/2012\nSTART_TIME           00:00:00\n"
          "END_DATE             06/29/2012\nEND_TIME             02:00:00\n"
          "REPORT_STEP          00:01:00\nROUTING_STEP         10\nMIN_SURFAREA         1.167\n\n"
          "[JUNCTIONS]\nJ_UP    12.70  5.0  0  0  0\nJ_SIDE  12.75  5.0  0  0  0\n\n"
          "[STORAGE]\nS  12.46  3.64  0  FUNCTIONAL  0  0  3.98  0  0\n\n"
          "[OUTFALLS]\nOUT  10.84  FIXED  16.09  NO\n\n"
          "[CONDUITS]\nC_IN    J_UP    S     86.4  0.013  0    0  0  0\n"
          "C_OUT   S       OUT   59.4  0.013  1.6  0  0  0\n"
          "C_SIDE  J_SIDE  J_UP  3     0.013  0    0  0  0\n\n"
          "[XSECTIONS]\nC_IN    CIRCULAR  2.2   0  0  0  1\nC_OUT   CIRCULAR  2.25  0  0  0  1\n"
          "C_SIDE  CIRCULAR  0.3   0  0  0  1\n\n"
          "[TIMESERIES]\nHYD  06/29/2012  00:00  0.0\nHYD  06/29/2012  00:15  14.0\n"
          "HYD  06/29/2012  01:15  14.0\nHYD  06/29/2012  01:30  0.0\n"
          "HYD  06/29/2012  02:00  0.0\n\n"
          "[INFLOWS]\nJ_UP    FLOW  HYD  FLOW  1.0  1.0  0\n"
          "J_SIDE  FLOW  \"\"   FLOW  1.0  1.0  0.05\n\n"
          "[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
    return path;
}

/**
 * @brief Write an empty storage drained by a steep pipe into a fixed-stage outfall, under TPA.
 *
 * C_OUT leaves S 1.6 m above its invert, so its crown at S (16.31 m) stands above S's rim
 * (16.10 m) and above any stage up to the rim, while the outfall end is deeply submerged.
 *
 * @param[in] name Base file name in outDir().
 * @param[in] stage Outfall stage in m.
 * @param[in] lts Whether the run uses local time stepping.
 * @return Owned generated input path.
 */
std::string writeStorageBelowOutfallModel(const std::string& name, double stage, bool lts) {
    const std::string path = outDir() + "/" + name + ".inp";
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CMS\nFLOW_ROUTING         FV\n"
       << "FV_PRESSURE_CLOSURE  TPA\nFV_LTS               " << (lts ? "YES" : "NO")
       << "\nFV_CFL               0.50\n"
          "LINK_OFFSETS         DEPTH\nALLOW_PONDING        NO\n"
          "START_DATE           06/29/2012\nSTART_TIME           00:00:00\n"
          "END_DATE             06/29/2012\nEND_TIME             01:00:00\n"
          "REPORT_STEP          00:01:00\nROUTING_STEP         10\nMIN_SURFAREA         1.167\n\n"
          "[STORAGE]\nS  12.46  3.64  0  FUNCTIONAL  0  0  3.98  0  0\n\n"
          "[OUTFALLS]\nOUT  10.84  FIXED  "
       << stage
       << "  NO\n\n"
          "[CONDUITS]\nC_OUT  S  OUT  59.4  0.013  1.6  0  0  0\n\n"
          "[XSECTIONS]\nC_OUT  CIRCULAR  2.25  0  0  0  1\n\n"
          "[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
    return path;
}

} // namespace

// The weir's discharge is evaluated from the node heads and held across the
// substeps it spans. Into a zero-storage junction nothing buffered it: the
// solved head flipped between empty and the rim, and 2.2-2.5 ML of the 8.6 ML
// spill booked as flooding under global stepping and LTS alike. The junction
// now keeps DW's storage; under LTS the weir is also re-evaluated inside each
// macro cycle, without which a cycle-long frozen discharge still overfilled it.
TEST(FvEngine, ACsoWeirIntoASmallJunctionDeliversItsSpillLikeDynamicWave) {
    const std::string dw_inp = writeCsoChamberModel("cso_chamber_dw", "DYNWAVE", true);
    ASSERT_TRUE(runModel(dw_inp).parsed);
    const double dw_out = routingRow(outDir() + "/cso_chamber_dw.rpt", "External Outflow");
    ASSERT_GT(dw_out, 0.0);

    for (const bool lts : {false, true}) {
        const std::string tag = lts ? "cso_chamber_fv_lts" : "cso_chamber_fv_global";
        const RunResult fv = runModel(writeCsoChamberModel(tag, "FV", lts));
        ASSERT_TRUE(fv.parsed) << tag;
        const std::string rpt = outDir() + "/" + tag + ".rpt";
        // hectare-m: DW floods nothing; 0.001 ha-m is 0.1 % of the spill.
        EXPECT_LT(routingRow(rpt, "Flooding Loss"), 0.001) << tag << ": the spill flooded OV";
        EXPECT_NEAR(routingRow(rpt, "External Outflow"), dw_out, 0.01 * dw_out) << tag;
        EXPECT_LT(std::fabs(fv.continuity_pct), 0.1) << tag;
        if (lts) {
            std::ifstream in(rpt);
            std::string line;
            double cycles = -1.0;
            while (std::getline(in, line)) {
                const auto v = trailingNumbers(line);
                if (line.find("LTS Macro Cycles Fired") != std::string::npos && !v.empty())
                    cycles = v.back();
            }
            EXPECT_GT(cycles, 0.0) << "LTS never ran a macro cycle, so this variant tests nothing";
        }
    }
}

// JX has to fill to 1.7 m before anything climbs C_UP. With W_Y's discharge held
// for a whole macro cycle, JX flipped between empty and its rim every cycle, C_UP
// never saw a steady head and all 8.6 ML flooded with nothing delivered, storage
// or no storage (Bellinge G80U03F, 2026-11-03). DW is no reference on this
// stripped-down deck (-28 % continuity), so the water balance is asserted directly:
// the spill goes out through OUT, less what CB holds below its crest.
TEST(FvEngine, AManholeBelowACsoWeirFillsAndPushesTheSpillUphill) {
    const RunResult fv = runModel(writeCsoChainModel("cso_chain"));
    ASSERT_TRUE(fv.parsed);
    const std::string rpt = outDir() + "/cso_chain.rpt";
    const double inflow = routingRow(rpt, "External Inflow");
    ASSERT_GT(inflow, 0.0);
    EXPECT_LT(routingRow(rpt, "Flooding Loss"), 0.001 * inflow) << "the spill flooded JX";
    EXPECT_GT(routingRow(rpt, "External Outflow"), 0.95 * inflow);
    EXPECT_LT(std::fabs(fv.continuity_pct), 0.1);
}

// A TPA cell that falls below the column-separation floor leaves the pressurized
// regime in the substep that crosses it. Inside a macro cycle nothing did that:
// the flag was held to the next cycle, C_THR's top cell drained against a line
// depth of -285 ft until its area was zero, and the cell update divided by it
// (Bellinge G75F65Y_G75S541_l1, ERROR 14 "non-finite state nan", 2026-12-19).
// With the division alone guarded the run finished 22 % over the peak that
// global stepping gives, so the peak is asserted too.
TEST(FvEngine, ATpaCellBelowTheColumnSeparationFloorLeavesTheRegimeInsideAMacroCycle) {
    const RunResult global = runModel(writeThrottleBelowWeirModel("throttle_tpa_global", false));
    ASSERT_TRUE(global.parsed);
    const double peak = global.peak_flow.at("C_THR");
    ASSERT_GT(peak, 0.0);

    const RunResult lts = runModel(writeThrottleBelowWeirModel("throttle_tpa_lts", true));
    ASSERT_TRUE(lts.parsed) << "the run under local time stepping wrote no routing balance";
    EXPECT_LT(std::fabs(lts.continuity_pct), 0.1);
    EXPECT_NEAR(lts.peak_flow.at("C_THR"), peak, 0.1 * peak);

    std::ifstream in(outDir() + "/throttle_tpa_lts.rpt");
    std::string line;
    double cycles = -1.0;
    while (std::getline(in, line)) {
        const auto v = trailingNumbers(line);
        if (line.find("LTS Macro Cycles Fired") != std::string::npos && !v.empty())
            cycles = v.back();
    }
    EXPECT_GT(cycles, 0.0) << "LTS never ran a macro cycle, so this variant tests nothing";
}

// A part-full cell beside a TPA-flagged one took its own free-surface tier, one
// level above the flagged cell's: it received the bore's inflow over twice the step
// and overshot its crown by as much, and every pump stroke peaked C2 a third over
// global stepping (49.7 gpm) at every FV_CFL (small-pump-fm, 2026-12-20). Since the
// force main's top cell shows its free-surface section at the free outfall
// (faceSide, 2026-12-21), C2 peaks near the slot closure (64 gpm against 63-77) and one
// run moves by +-3 % with the step under either stepping, so the means over six
// FV_CFL limits are compared, as in ATpaRegimeChangesInsideAMacroCycle.
TEST(FvEngine, APartFullCellBesideAPressurizedOneStepsWithIt) {
    double global = 0.0, lts = 0.0;
    for (const int pct : {50, 48, 46, 44, 42, 40}) {
        const double cfl = 0.01 * pct;
        const std::string tag = "pumped_main_tpa_" + std::to_string(pct);
        const RunResult g = runModel(writePumpedForceMainModel(tag + "_global", false, cfl));
        const RunResult l = runModel(writePumpedForceMainModel(tag + "_lts", true, cfl));
        ASSERT_TRUE(g.parsed && l.parsed) << tag;
        EXPECT_LT(std::fabs(l.continuity_pct), 0.1) << tag;
        global += g.peak_flow.at("C2") / 6.0;
        lts += l.peak_flow.at("C2") / 6.0;
    }
    ASSERT_GT(global, 0.0);
    EXPECT_NEAR(lts, global, 0.05 * global) << "mean C2 peak over six FV_CFL limits, gpm";
}

// The regime flag is re-evaluated after each step a cell takes. Held for a whole
// macro cycle, a cell past its crown kept the free-surface closure and a vented one
// its seal, and the surges in 8100 and 8130 peaked 23 % over global stepping. These
// pipes chatter and one run's peak moves by +-10 % with the step, so the means over
// six FV_CFL limits are compared, not single runs.
TEST(FvEngine, ATpaRegimeChangesInsideAMacroCycle) {
    double global = 0.0, lts = 0.0;
    for (const int pct : {50, 48, 46, 44, 42, 40}) {
        const std::string tag = "egg_network_tpa_" + std::to_string(pct);
        const RunResult g =
            runModel(writeOverloadedEggNetworkModel(tag + "_global", false, 0.01 * pct));
        const RunResult l =
            runModel(writeOverloadedEggNetworkModel(tag + "_lts", true, 0.01 * pct));
        ASSERT_TRUE(g.parsed && l.parsed) << tag;
        EXPECT_LT(std::fabs(l.continuity_pct), 0.1) << tag;
        global += (g.peak_flow.at("8100") + g.peak_flow.at("8130")) / 6.0;
        lts += (l.peak_flow.at("8100") + l.peak_flow.at("8130")) / 6.0;
    }
    ASSERT_GT(global, 0.0);
    EXPECT_NEAR(lts, global, 0.12 * global);
}

// One local-stepping tier is global stepping to the last bit, nodes included
// (FvLts.ASingleTierReproducesGlobalSteppingBitForBit checks a reach without
// nodes). The census used to drop the node's step limit whenever tiering was
// eligible, although with one tier no node has a tier of its own to step on:
// the 10 ft2 regulator stepped past its limit and its depth came up to 1.4 ft
// off global stepping (tunnelmh: 115 % in peak flow).
TEST(FvEngine, ASingleLtsTierKeepsTheNodeStepLimit) {
    std::string bytes[2];
    for (const bool one_tier : {false, true}) {
        const std::string name = one_tier ? "regulator_one_tier" : "regulator_global";
        const char* lts = one_tier ? "FV_LTS               YES\nFV_LTS_MAX_TIERS     1\n"
                                   : "FV_LTS               NO\n";
        runModel(writeRegulatorModel(name, lts));
        std::ifstream in(outDir() + "/" + name + ".out", std::ios::binary);
        std::stringstream ss;
        ss << in.rdbuf();
        bytes[one_tier ? 1 : 0] = ss.str();
    }
    ASSERT_FALSE(bytes[0].empty());
    EXPECT_TRUE(bytes[1] == bytes[0]) << "the one-tier output differs from global stepping";
}

// With several tiers, the substeps that end a routing step where a whole macro
// cycle no longer fits are global substeps too, and they dropped the node's
// limit the same way: the regulator took an oversized step before each routing
// step ended and its depth came 0.047 ft off global stepping, 0.008 ft with the
// limit kept. The same tails rang the pid-extran structure junctions.
TEST(FvEngine, TheTailOfALtsRoutingStepKeepsTheNodeStepLimit) {
    std::vector<double> depth[2];
    for (const bool lts : {false, true}) {
        const std::string name = lts ? "regulator_lts" : "regulator_global_steps";
        const std::string inp = writeRegulatorModel(name, lts ? "FV_LTS               YES\n"
                                                              : "FV_LTS               NO\n");
        const std::string rpt = outDir() + "/" + name + ".rpt";
        const std::string out = outDir() + "/" + name + ".out";
        SWMM_Engine e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), 0);
        ASSERT_EQ(swmm_engine_initialize(e), 0);
        ASSERT_EQ(swmm_engine_start(e, 1), 0);
        const int node = swmm_node_index(e, "Regulator");
        ASSERT_GE(node, 0);
        double elapsed = 0.0;
        while (swmm_engine_step(e, &elapsed) == 0 && elapsed > 0.0) {
            double d = 0.0;
            swmm_node_get_depth(e, node, &d);
            depth[lts ? 1 : 0].push_back(d);
        }
        swmm_engine_end(e);
        swmm_engine_destroy(e);
    }
    ASSERT_EQ(depth[1].size(), depth[0].size());
    ASSERT_FALSE(depth[0].empty());
    double worst = 0.0;
    for (std::size_t i = 0; i < depth[0].size(); ++i)
        worst = std::max(worst, std::fabs(depth[1][i] - depth[0][i]));
    EXPECT_LT(worst, 0.02) << "largest regulator depth difference from global stepping, ft";
}

// A storage that floods holds its head at the rim and spills the surplus. The
// node's semi-implicit correction raised the head the faces saw above the rim
// by a step-sized amount, which pushed part of the surplus out through the
// outlet instead: S flooded 47.1 ML at FV_CFL 0.5, 50.5 ML at 0.25 and 26.4 ML
// under LTS, whose coarse node tier takes the longer step. Capped at the
// ceiling, all three flood 56.17 ML.
TEST(FvEngine, AFloodingStorageSpillsTheSameVolumeAtAnyStep) {
    const char* runs[3][2] = {
        {"flooding_storage_global", "FV_LTS               NO\n"},
        {"flooding_storage_half_cfl", "FV_LTS               NO\nFV_CFL               0.25\n"},
        {"flooding_storage_lts", "FV_LTS               YES\n"}};
    double flooded[3] = {0.0, 0.0, 0.0};
    for (int i = 0; i < 3; ++i) {
        const std::string name = runs[i][0];
        const std::string inp = writeFloodingStorageModel(name, runs[i][1]);
        const std::string rpt = outDir() + "/" + name + ".rpt";
        const std::string out = outDir() + "/" + name + ".out";
        SWMM_Engine e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), 0);
        ASSERT_EQ(swmm_engine_initialize(e), 0);
        ASSERT_EQ(swmm_engine_start(e, 1), 0);
        double elapsed = 0.0;
        while (swmm_engine_step(e, &elapsed) == 0 && elapsed > 0.0) {
        }
        const int node = swmm_node_index(e, "S");
        ASSERT_GE(node, 0);
        ASSERT_EQ(swmm_node_get_stat_vol_flooded(e, node, &flooded[i]), 0);
        swmm_engine_end(e);
        swmm_engine_destroy(e);
    }
    ASSERT_GT(flooded[0], 0.0);
    EXPECT_NEAR(flooded[1], flooded[0], 0.01 * flooded[0]) << "S's flood volume at half the CFL";
    EXPECT_NEAR(flooded[2], flooded[0], 0.01 * flooded[0]) << "S's flood volume under LTS";
}

// A storage curve with no area at any depth (EPA edsyphon, K4.3) has no depth for a
// volume: the first water to reach NS put its head at the rim plus the surcharge
// depth. All of it flooded and OUT got nothing under either closure; edsyphon, with
// a surcharge depth of 13591 m, stopped with ERROR 14. Such a node is a junction.
TEST(FvEngine, AStorageNodeWithNoAreaRoutesLikeAJunction) {
    for (const std::string variant : {"SLOT_lts", "SLOT_global", "TPA_lts", "TPA_global"}) {
        const std::string closure = variant.substr(0, variant.find('_'));
        const bool lts = variant.find("_lts") != std::string::npos;
        RunResult run[2];
        for (const bool storage : {false, true}) {
            const std::string name = "no_area_" + variant + (storage ? "_storage" : "_junction");
            const std::string path = outDir() + "/" + name + ".inp";
            {
                std::ofstream os(path);
                os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         FV\n"
                   << "FV_PRESSURE_CLOSURE  " << closure << "\n"
                   << "FV_LTS               " << (lts ? "YES" : "NO") << "\n"
                   << "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
                      "END_DATE             01/01/2026\nEND_TIME             01:00:00\n"
                      "REPORT_STEP          00:01:00\nROUTING_STEP         5\n\n"
                      "[JUNCTIONS]\nJU  12  20  0  0  0\n"
                   << (storage ? "\n[STORAGE]\nNS  0  25  0  TABULAR  NOAREA  100  0\n\n"
                                 "[CURVES]\nNOAREA  STORAGE  0  0\nNOAREA  1  0\n"
                               : "NS  0  25  0  100  0\n")
                   << "\n[OUTFALLS]\nOUT  0  FREE  NO\n\n"
                      "[CONDUITS]\nC1  JU  NS   400  0.013  0  0  0  0\n"
                      "C2  NS  OUT  400  0.013  0  0  0  0\n\n"
                      "[XSECTIONS]\nC1  CIRCULAR  2.5   0  0  0  1\n"
                      "C2  CIRCULAR  1.25  0  0  0  1\n\n"
                      "[TIMESERIES]\nHYD  0:00  0\nHYD  0:10  8\nHYD  1:00  8\n\n"
                      "[INFLOWS]\nJU  FLOW  HYD  FLOW  1.0  1.0  0\n\n"
                      "[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
            }
            run[storage] = runModel(path);
            ASSERT_TRUE(run[storage].parsed) << name;
            EXPECT_LT(std::fabs(run[storage].continuity_pct), 0.1) << name;
        }
        ASSERT_GT(run[0].outflow_volume, 0.0) << variant;
        EXPECT_NEAR(run[1].outflow_volume, run[0].outflow_volume, 0.01 * run[0].outflow_volume)
            << variant;
        EXPECT_NEAR(run[1].peak_flow.at("C2"), run[0].peak_flow.at("C2"),
                    0.01 * run[0].peak_flow.at("C2"))
            << variant;
        EXPECT_NEAR(run[1].max_depth.at("NS"), run[0].max_depth.at("NS"), 0.1) << variant;
    }
}

// A storage's SurDepth is a pressure allowance above its rim, not more shaft.
// The depth-volume table spread its samples over rim + SurDepth while the volume
// stopped at the rim, so the first water above the rim put the head at the limit,
// and a deep allowance left no samples to describe the storage below the rim.
TEST(FvEngine, AStorageNodesSurchargeDepthIsNotShaftHeight) {
    const auto run = [](const std::string& name, const std::string& options,
                        const std::string& node, double peak, double outlet) {
        const std::string path = outDir() + "/" + name + ".inp";
        {
            std::ofstream os(path);
            os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         FV\n"
               << options
               << "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
                  "END_DATE             01/01/2026\nEND_TIME             02:00:00\n"
                  "REPORT_STEP          00:01:00\nROUTING_STEP         5\n\n"
                  "[JUNCTIONS]\nJU  12  20  0  100  0\n"
               << node
               << "\n[OUTFALLS]\nOUT  0  FREE  NO\n\n"
                  "[CONDUITS]\nC1  JU  NS   400  0.013  0  0  0  0\n"
                  "C2  NS  OUT  400  0.013  0  0  0  0\n\n"
                  "[XSECTIONS]\nC1  CIRCULAR  2.5   0  0  0  1\n"
               << "C2  CIRCULAR  " << outlet << "  0  0  0  1\n\n"
               << "[TIMESERIES]\nHYD  0:00  0\nHYD  0:30  " << peak << "\nHYD  2:00  " << peak
               << "\n\n[INFLOWS]\nJU  FLOW  HYD  FLOW  1.0  1.0  0\n\n"
                  "[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
        }
        const RunResult r = runModel(path);
        EXPECT_TRUE(r.parsed) << name;
        EXPECT_LT(std::fabs(r.continuity_pct), 0.1) << name;
        return r;
    };

    // Filled past its rim, the storage rises as the same node without storage does.
    for (const std::string closure : {"SLOT", "TPA"})
        for (const std::string lts : {"YES", "NO"}) {
            const std::string name = "sealed_storage_" + closure + "_lts_" + lts;
            const std::string options =
                "FV_PRESSURE_CLOSURE  " + closure + "\nFV_LTS               " + lts + "\n";
            const RunResult junction =
                run(name + "_junction", options, "NS  0  10  0  100  0\n", 12.0, 1.0);
            const RunResult storage =
                run(name + "_storage", options,
                    "\n[STORAGE]\nNS  0  10  0  FUNCTIONAL  0  0  100  100  0\n", 12.0, 1.0);
            EXPECT_GT(junction.max_depth.at("NS"), 40.0) << name;
            EXPECT_NEAR(storage.max_depth.at("NS"), junction.max_depth.at("NS"), 5.0) << name;
            EXPECT_NEAR(storage.avg_depth.at("NS"), junction.avg_depth.at("NS"), 2.0) << name;
            EXPECT_NEAR(storage.outflow_volume, junction.outflow_volume,
                        0.05 * junction.outflow_volume)
                << name;
        }

    // Water that stays below the rim does not know how large the allowance is.
    const RunResult modest =
        run("storage_below_rim_sur100", "",
            "\n[STORAGE]\nNS  0  10  0  FUNCTIONAL  0  0  1000  100  0\n", 5.0, 1.25);
    const RunResult huge =
        run("storage_below_rim_sur10000", "",
            "\n[STORAGE]\nNS  0  10  0  FUNCTIONAL  0  0  1000  10000  0\n", 5.0, 1.25);
    EXPECT_LT(modest.max_depth.at("NS"), 10.0);
    EXPECT_NEAR(huge.avg_depth.at("NS"), modest.avg_depth.at("NS"), 0.01);
    EXPECT_NEAR(huge.outflow_volume, modest.outflow_volume, 0.001 * modest.outflow_volume);
}

// A channel entering a storage that stands above the channel's upper end is backed up by it. The
// ghost at the storage face took the storage's depth and the channel cell's velocity: beside a thin
// jet that made it supercritical, so no wave crossed the face and 80 cfs ran at 22 ft/s into a
// storage 3 ft above the channel's upper invert while the junction above stayed dry. The same
// inflow arriving after the storage had filled ran backed up (many-isolated-nodes, UAL1(01) into
// S005401, where the jet ended in a surge that flooded the junction).
TEST(FvEngine, AChannelIntoADeepStorageIsBackedUpByItsHead) {
    for (const std::string closure : {"SLOT", "TPA"})
        for (const std::string lts : {"YES", "NO"}) {
            const std::string name = "channel_jet_" + closure + "_lts_" + lts;
            const std::string inp = outDir() + "/" + name + ".inp";
            {
                std::ofstream os(inp);
                os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         FV\n"
                   << "FV_PRESSURE_CLOSURE  " << closure << "\nFV_LTS               " << lts
                   << "\nSTART_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
                      "END_DATE             01/01/2026\nEND_TIME             01:30:00\n"
                      "REPORT_STEP          00:01:00\nROUTING_STEP         10\n\n"
                      "[JUNCTIONS]\nJU  728.4  6.1  0  0  0\n\n"
                      "[OUTFALLS]\nOUT  700  FREE  NO\n\n"
                      "[STORAGE]\nST  723.8  10.2  0  TABULAR  ST_CURVE  0  0\n\n"
                      "[CONDUITS]\nC1  JU  ST   10   0.013  0  0  0  0\n"
                      "C2  ST  OUT  200  0.013  0  0  0  0\n\n"
                      "[XSECTIONS]\nC1  TRAPEZOIDAL  5.8  6  1  1  1\n"
                      "C2  CIRCULAR     1.0  0  0  0  1\n\n"
                      "[CURVES]\nST_CURVE  STORAGE  0  435.6\nST_CURVE  2.2  3972.67\n"
                      "ST_CURVE  4.2  129460\nST_CURVE  6.2  219630\nST_CURVE  8.2  619205\n"
                      "ST_CURVE  10.2  952614\n\n"
                      "[TIMESERIES]\nTS_JU  0:00  0\nTS_JU  0:10  80\nTS_JU  1:30  80\n"
                      "TS_ST  0:00  0\nTS_ST  0:10  300\nTS_ST  0:50  300\nTS_ST  1:00  0\n\n"
                      "[INFLOWS]\nJU  FLOW  TS_JU\nST  FLOW  TS_ST\n\n"
                      "[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
            }
            const std::string rpt = outDir() + "/" + name + ".rpt";
            const std::string out = outDir() + "/" + name + ".out";
            SWMM_Engine e = swmm_engine_create();
            ASSERT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), 0);
            ASSERT_EQ(swmm_engine_initialize(e), 0);
            ASSERT_EQ(swmm_engine_start(e, 1), 0);
            const int ju = swmm_node_index(e, "JU");
            const int st = swmm_node_index(e, "ST");
            const int c1 = swmm_link_index(e, "C1");
            ASSERT_GE(ju, 0);
            ASSERT_GE(st, 0);
            ASSERT_GE(c1, 0);
            // From 1 h the storage stands about 3 ft above JU's invert, filled by its own inflow,
            // and C1 carries a steady 80 cfs into it.
            double elapsed = 0.0, worst_drop = -1.0e9, fastest = 0.0;
            int samples = 0;
            while (swmm_engine_step(e, &elapsed) == 0 && elapsed > 0.0) {
                if (elapsed * 24.0 < 1.0)
                    continue;
                double h_ju = 0.0, h_st = 0.0, v = 0.0;
                swmm_node_get_head(e, ju, &h_ju);
                swmm_node_get_head(e, st, &h_st);
                swmm_link_get_velocity(e, c1, &v);
                worst_drop = std::max(worst_drop, h_st - h_ju);
                fastest = std::max(fastest, std::fabs(v));
                ++samples;
            }
            swmm_engine_end(e);
            swmm_engine_destroy(e);
            ASSERT_GT(samples, 0) << name;
            // Water does not run 3 ft uphill: JU stands at the storage's level, give or take the
            // channel's own losses, and the channel runs deep and slow.
            EXPECT_LT(worst_drop, 0.5) << name;
            EXPECT_LT(fastest, 5.0) << name;
        }
}

// A pipe whose bed falls more per cell than the pipe is deep runs no faster than friction allows.
// With four cells a 1 ft pipe falling 23.8 ft over 200 ft from a storage standing 7 ft deep ran at
// 33 cfs (Manning gives 13.8 with the whole head spent on friction), its cells alternating between
// full and nearly empty: every face was a free overfall whose flux followed the slot's acoustic
// celerity. The 0.5 ft pipe of writeCapacityModel, falling 10 ft, carried four times DYNWAVE's
// flow.
TEST(FvEngine, ASteepPipeRunningFullIsHeldToItsFrictionLimit) {
    auto storageDeck = [](const std::string& name, const char* routing,
                          const std::string& options) {
        const std::string path = outDir() + "/" + name + ".inp";
        std::ofstream os(path);
        os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         " << routing << "\n"
           << options
           << "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
              "END_DATE             01/01/2026\nEND_TIME             00:30:00\n"
              "REPORT_STEP          00:01:00\nROUTING_STEP         5\n\n"
              "[OUTFALLS]\nOUT  76.2  FREE  NO\n\n"
              "[STORAGE]\nST  100  20  7  FUNCTIONAL  0  0  1000000  0  0\n\n"
              "[CONDUITS]\nC2  ST  OUT  200  0.013  0  0  0  0\n\n"
              "[XSECTIONS]\nC2  CIRCULAR  1.0  0  0  0  1\n\n"
              "[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
        return path;
    };
    // Mean outflow (cfs) over the run, from the routing report's external outflow (acre-ft).
    auto meanFlow = [](const RunResult& r, double seconds) {
        return r.outflow_volume * 43560.0 / seconds;
    };

    const RunResult dw_storage = runModel(storageDeck("steep_full_dw", "DYNWAVE", ""));
    const RunResult dw_capacity =
        runModel(writeCapacityModel("steep_capacity_dw", "DYNWAVE", "NO", 0.0, 0.0));
    ASSERT_TRUE(dw_storage.parsed && dw_capacity.parsed);
    const double q_dw = meanFlow(dw_storage, 1800.0);
    const double q_dw_capacity = meanFlow(dw_capacity, 7200.0);
    // Manning full flow with all 30.8 ft of head spent on friction over 200 ft.
    const double q_manning =
        0.25 * 3.14159265 * (1.486 / 0.013) * std::pow(0.25, 2.0 / 3.0) * std::sqrt(29.8 / 200.0);
    EXPECT_NEAR(q_dw, q_manning, 0.1 * q_manning) << "the DYNWAVE control moved";

    for (const std::string closure : {"SLOT", "TPA"})
        for (const std::string lts : {"YES", "NO"}) {
            const std::string name = "steep_full_" + closure + "_lts_" + lts;
            const std::string options =
                "FV_PRESSURE_CLOSURE  " + closure + "\nFV_LTS               " + lts + "\n";
            const RunResult fv = runModel(storageDeck(name, "FV", options));
            const RunResult cap =
                runModel(writeCapacityModel("steep_capacity_" + closure + "_lts_" + lts, "FV", "NO",
                                            0.0, 0.0, options.c_str()));
            ASSERT_TRUE(fv.parsed && cap.parsed) << name;
            const double q_fv = meanFlow(fv, 1800.0);
            EXPECT_LT(q_fv, 1.1 * q_manning) << name << ": " << q_fv << " cfs";
            EXPECT_NEAR(q_fv, q_dw, 0.15 * q_dw) << name << ": " << q_fv << " cfs";
            const double q_cap = meanFlow(cap, 7200.0);
            EXPECT_NEAR(q_cap, q_dw_capacity, 0.15 * q_dw_capacity)
                << name << ": " << q_cap << " cfs";
            EXPECT_LT(std::fabs(fv.continuity_pct), 0.5) << name;
        }
}

// C_OUT's first cell is pressurized while its face at S, higher up the slope, stands below the
// crown. TPA presented that face as a full pipe beside S's part-full ghost at the same head,
// and the Riemann solver carried the area jump as a standing flux: with the outfall 1 cm below
// S's rim, 6.8 m3/s climbed from the outfall into S and flooded 2.4 ha-m in an hour. Inside the
// pipe the same jump, between the part-full top cell and the pressurized one below it, held S
// 1.1 mm under the outfall at rest (10 cm on 8 cells). A cell full at its centre now shows its
// free-surface section at a face whose crown stands above its head there, beside a part-full
// side, and a vented ghost above the crown shows the slot line.
TEST(FvEngine, ATpaPipeDrawsNoWaterUphillIntoAStorage) {
    for (const bool lts : {false, true}) {
        const std::string tag = lts ? "storage_below_outfall_lts" : "storage_below_outfall_global";
        // Stage 1 cm below the rim: S fills to the stage and spills only the overshoot (the slot
        // closure floods 0.032 ha-m here, the fix 0.031).
        const RunResult full = runModel(writeStorageBelowOutfallModel(tag, 16.09, lts));
        ASSERT_TRUE(full.parsed) << tag;
        EXPECT_LT(routingRow(outDir() + "/" + tag + ".rpt", "Flooding Loss"), 0.05)
            << tag << ": water climbed from the outfall into the full storage, ha-m";

        // Stage 26 cm below the rim: S comes to rest at the stage.
        const std::string rest = tag + "_rest";
        const std::string inp = writeStorageBelowOutfallModel(rest, 15.80, lts);
        const std::string rpt = outDir() + "/" + rest + ".rpt";
        const std::string out = outDir() + "/" + rest + ".out";
        SWMM_Engine e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), 0);
        ASSERT_EQ(swmm_engine_initialize(e), 0);
        ASSERT_EQ(swmm_engine_start(e, 1), 0);
        double elapsed = 0.0;
        while (swmm_engine_step(e, &elapsed) == 0 && elapsed > 0.0) {
        }
        const int node = swmm_node_index(e, "S");
        ASSERT_GE(node, 0);
        double depth = 0.0;
        ASSERT_EQ(swmm_node_get_depth(e, node, &depth), 0);
        EXPECT_NEAR(depth, 15.80 - 12.46, 1.0e-4) << rest << ": S's resting depth, m";
        swmm_engine_end(e);
        swmm_engine_destroy(e);
    }
}

// A structure's published flow is the routing-step mean of the water it moved.
// Refreshed inside macro cycles, a discharge the router banked for itself would
// hold each cycle's last sample over the whole cycle and keep what a rejected
// cycle had booked. W_B is JO's only inflow and C_OUT its only outflow, so over
// the storm the two volumes must close.
TEST(FvEngine, APublishedWeirFlowIsTheWaterItMoved) {
    const std::string inp = writeCsoChainModel("cso_chain_ledger");
    const std::string rpt = outDir() + "/cso_chain_ledger.rpt";
    const std::string out = outDir() + "/cso_chain_ledger.out";
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), 0);
    ASSERT_EQ(swmm_engine_initialize(e), 0);
    ASSERT_EQ(swmm_engine_start(e, 1), 0);
    const int weir = swmm_link_index(e, "W_B");
    const int pipe = swmm_link_index(e, "C_OUT");
    ASSERT_GE(weir, 0);
    ASSERT_GE(pipe, 0);
    double elapsed = 0.0, previous = 0.0, weir_volume = 0.0, pipe_volume = 0.0;
    while (swmm_engine_step(e, &elapsed) == 0 && elapsed > 0.0) {
        double q_weir = 0.0, q_pipe = 0.0;
        swmm_link_get_flow(e, weir, &q_weir);
        swmm_link_get_flow(e, pipe, &q_pipe);
        const double dt = (elapsed - previous) * 86400.0;
        weir_volume += q_weir * dt;
        pipe_volume += q_pipe * dt;
        previous = elapsed;
    }
    swmm_engine_end(e);
    swmm_engine_destroy(e);
    ASSERT_GT(pipe_volume, 0.0);
    EXPECT_NEAR(weir_volume, pipe_volume, 0.002 * pipe_volume);
}

// A pump asking for more than its wet well holds moves what arrives. The router's
// own integral of the requested 5 cfs would report five times the water it moved.
TEST(FvEngine, APumpOutrunningItsWetWellReportsTheWaterItMoved) {
    const std::string inp = outDir() + "/pump_outruns_well.inp";
    {
        std::ofstream os(inp);
        os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         FV\n"
              "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
              "END_DATE             01/01/2026\nEND_TIME             01:00:00\n"
              "REPORT_STEP          00:01:00\nROUTING_STEP         5\n\n"
              "[JUNCTIONS]\nJU  10.0  5.0  0 0 0\nWW   9.0  6.0  0 0 0\n\n"
              "[OUTFALLS]\nOUT  9.0  FREE  NO\n\n"
              "[CONDUITS]\nC1  JU  WW  100  0.013  0 0 0 0\n\n"
              "[PUMPS]\nP1  WW  OUT  CP1  ON  0  0\n\n"
              "[XSECTIONS]\nC1  CIRCULAR  1.0 0 0 0 1\n\n"
              "[CURVES]\nCP1  PUMP4  0 5\nCP1  10 5\n\n"
              "[INFLOWS]\nJU  FLOW  \"\"  FLOW  1.0  1.0  1.0\n\n"
              "[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    }
    const std::string rpt = outDir() + "/pump_outruns_well.rpt";
    const std::string out = outDir() + "/pump_outruns_well.out";
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), 0);
    ASSERT_EQ(swmm_engine_initialize(e), 0);
    ASSERT_EQ(swmm_engine_start(e, 1), 0);
    const int pump = swmm_link_index(e, "P1");
    const int pipe = swmm_link_index(e, "C1");
    ASSERT_GE(pump, 0);
    ASSERT_GE(pipe, 0);
    double elapsed = 0.0, previous = 0.0, pump_volume = 0.0, pipe_volume = 0.0;
    while (swmm_engine_step(e, &elapsed) == 0 && elapsed > 0.0) {
        double q_pump = 0.0, q_pipe = 0.0;
        swmm_link_get_flow(e, pump, &q_pump);
        swmm_link_get_flow(e, pipe, &q_pipe);
        const double dt = (elapsed - previous) * 86400.0;
        pump_volume += q_pump * dt;
        pipe_volume += q_pipe * dt;
        previous = elapsed;
    }
    swmm_engine_end(e);
    swmm_engine_destroy(e);
    ASSERT_GT(pipe_volume, 0.0);
    EXPECT_NEAR(pump_volume, pipe_volume, 0.02 * pipe_volume);
}

// Two depth-curve pumps share a junction wet well that takes in more than both can lift, so
// each runs on its curve. Under FV each pump ran the dynamic wave's dry-well test at every
// substep against an outflow that gathered every pass's draw: the test fired and handed each
// pump the well's whole inflow. Bellinge's G70F11Pp1 and G70F11Pp2 lifted 0.52 m3/s each on
// curves of 0.021 and 0.011.
TEST(FvEngine, PumpsSharingAWetWellKeepToTheirCurves) {
    const std::string inp = outDir() + "/pumps_share_well.inp";
    {
        std::ofstream os(inp);
        os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         FV\n"
              "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
              "END_DATE             01/01/2026\nEND_TIME             01:00:00\n"
              "REPORT_STEP          00:01:00\nROUTING_STEP         5\n\n"
              "[JUNCTIONS]\nJU  10.0  5.0  0 0 0\nWW   9.0  6.0  0 0 0\n\n"
              "[OUTFALLS]\nOUT  9.0  FREE  NO\n\n"
              "[CONDUITS]\nC1  JU  WW  100  0.013  0 0 0 0\n\n"
              "[PUMPS]\nP1  WW  OUT  CP1  ON  0  0\nP2  WW  OUT  CP2  ON  0  0\n\n"
              "[XSECTIONS]\nC1  CIRCULAR  1.0 0 0 0 1\n\n"
              "[CURVES]\nCP1  PUMP4  0 2\nCP1  10 2\nCP2  PUMP4  0 1\nCP2  10 1\n\n"
              "[INFLOWS]\nJU  FLOW  \"\"  FLOW  1.0  1.0  1.0\n"
              "WW  FLOW  \"\"  FLOW  1.0  1.0  4.0\n\n"
              "[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    }
    const std::string rpt = outDir() + "/pumps_share_well.rpt";
    const std::string out = outDir() + "/pumps_share_well.out";
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), 0);
    ASSERT_EQ(swmm_engine_initialize(e), 0);
    ASSERT_EQ(swmm_engine_start(e, 1), 0);
    const int p1 = swmm_link_index(e, "P1");
    const int p2 = swmm_link_index(e, "P2");
    ASSERT_GE(p1, 0);
    ASSERT_GE(p2, 0);
    double elapsed = 0.0, previous = 0.0, v1 = 0.0, v2 = 0.0, peak1 = 0.0, peak2 = 0.0;
    while (swmm_engine_step(e, &elapsed) == 0 && elapsed > 0.0) {
        double q1 = 0.0, q2 = 0.0;
        swmm_link_get_flow(e, p1, &q1);
        swmm_link_get_flow(e, p2, &q2);
        const double dt = (elapsed - previous) * 86400.0;
        v1 += q1 * dt;
        v2 += q2 * dt;
        peak1 = std::max(peak1, q1);
        peak2 = std::max(peak2, q2);
        previous = elapsed;
    }
    swmm_engine_end(e);
    swmm_engine_destroy(e);
    EXPECT_LE(peak1, 2.0 * (1.0 + 1e-9));
    EXPECT_LE(peak2, 1.0 * (1.0 + 1e-9));
    EXPECT_NEAR(v1, 2.0 * 3600.0, 0.01 * 2.0 * 3600.0);
    EXPECT_NEAR(v2, 1.0 * 3600.0, 0.01 * 1.0 * 3600.0);
}

// Slot-program fixture (d): 40 cfs through a 1500 ft main and an orifice into a
// 112 ft outfall, slammed shut at 1 h. As a zero-storage interface J1 settled into
// a false steady state before the valve ever closed: 150 cfs drawn from the
// outfall and 304 cfs reported through the valve, against DW's 119 and a true 40.
// J1's water then has to reach the balance: 1 005 ft3 at its rim is 0.34 %.
TEST(FvEngine, AValveAtAJunctionMatchesDynamicWaveAndBalances) {
    auto run_valve = [](const std::string& tag, const char* routing) {
        const std::string inp = outDir() + "/" + tag + ".inp";
        {
            std::ofstream os(inp);
            os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         " << routing
               << "\nSTART_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
                  "END_DATE             01/01/2026\nEND_TIME             02:00:00\n"
                  "REPORT_STEP          00:00:30\nROUTING_STEP         0.25\n"
                  "FV_SLOT_CELERITY     100\nLENGTHENING_STEP     0\n\n"
                  "[JUNCTIONS]\nJ0  100.0  80.0  0 0 0\nJ1  100.0  80.0  0 0 0\n\n"
                  "[OUTFALLS]\nOF  100.0  FIXED  112.0  NO\n\n"
                  "[CONDUITS]\nC1  J0  J1  1500  0.013  0 0 0\n\n"
                  "[ORIFICES]\nV1  J1  OF  SIDE  0.0  0.65  NO  0\n\n"
                  "[XSECTIONS]\nC1  CIRCULAR  3 0 0 0 1\nV1  CIRCULAR  3 0 0 0 1\n\n"
                  "[INFLOWS]\nJ0  FLOW  \"\"  FLOW  1.0  1.0  40.0\n\n"
                  "[CONTROLS]\nRULE SLAM\nIF SIMULATION TIME > 1.0\n"
                  "THEN ORIFICE V1 SETTING = 0.0\n\n"
                  "[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
        }
        return runModel(inp);
    };
    const RunResult dw = run_valve("valve_junction_dw", "DYNWAVE");
    const RunResult fv = run_valve("valve_junction_fv", "FV");
    ASSERT_TRUE(dw.parsed && fv.parsed);
    ASSERT_TRUE(dw.peak_flow.count("V1") && fv.peak_flow.count("V1"));
    EXPECT_NEAR(fv.peak_flow.at("V1"), dw.peak_flow.at("V1"), 0.05 * dw.peak_flow.at("V1"));
    EXPECT_NEAR(fv.outflow_volume, dw.outflow_volume, 0.02 * dw.outflow_volume);
    EXPECT_LT(std::fabs(fv.continuity_pct), 0.05) << "J1's water is missing from the balance";
}

// ===========================================================================
// A section step is averaged only while the node splices the two conduits
// ===========================================================================

namespace {

/**
 * @brief Write a two-hour model with a diameter step at degree-2 node, 0 to q m3/s to q and back.
 *
 * Truncates the destination input file and returns its path even when stream creation/write fails;
 * does not run the model. The extra option text is copied verbatim into [OPTIONS].
 *
 * @param[in] name Artifact basename, without extension, beneath outDir().
 * @param[in] routing Routing token inserted verbatim into FLOW_ROUTING; FV or DYNWAVE.
 * @param[in] q Plateau inflow at JU in m3/s.
 * @param[in] network Raw node, link and section text in CMS/metres; must define node JU.
 * @param[in] extra Raw option lines, each newline-terminated; default none.
 * @return Owned generated input path.
 */
std::string writeSectionStepModel(const std::string& name, const char* routing, double q,
                                  const std::string& network, const char* extra = "") {
    const std::string path = outDir() + "/" + name + ".inp";
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CMS\nFLOW_ROUTING         " << routing
       << "\nLINK_OFFSETS         DEPTH\n"
          "START_DATE           06/29/2012\nSTART_TIME           00:00:00\n"
          "END_DATE             06/29/2012\nEND_TIME             02:00:00\n"
          "REPORT_STEP          00:00:30\nROUTING_STEP         5\nMIN_SURFAREA         1.167\n"
       << extra << "\n"
       << network << "\n[TIMESERIES]\nHYD 06/29/2012 00:00 0\nHYD 06/29/2012 00:30 " << q
       << "\nHYD 06/29/2012 01:30 " << q
       << "\nHYD 06/29/2012 02:00 0\n\n[INFLOWS]\nJU  FLOW  HYD  FLOW  1.0  1.0  0\n\n"
          "[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
    return path;
}

/// A 0.7 m pipe into a chamber with a 0.191 m throttle and a CSO weir: Bellinge's G70F62Y.
const char* kThrottledChamber =
    "[JUNCTIONS]\nJU  13.669  2.24  0 0 0\nCH  13.589  1.99  0 0 0\nOV  14.099  1.48  0 0 0\n\n"
    "[OUTFALLS]\nOT  10.919  FREE  NO\nOC  13.479  FREE  NO\n\n"
    "[CONDUITS]\nC_IN  JU  CH  10    0.013  0 0    0 0\nC_TH  CH  OT  10    0.013  0 2.62 0 0\n"
    "C_OV  OV  OC  6.18  0.013  0 0    0 0\n\n"
    "[WEIRS]\nW  CH  OV  TRANSVERSE  0.98  1.77  NO  0 0 NO\n\n"
    "[XSECTIONS]\nC_IN  CIRCULAR  0.70 0 0 0 1\nC_TH  CIRCULAR  0.191 0 0 0 1\n"
    "C_OV  CIRCULAR  0.70 0 0 0 1\nW  RECT_OPEN  1.01 2.0 0 0 1\n";

/// No structure: a 0.6 m pipe into a 0.2 m one, overloaded so the junction surcharges.
const char* kOverloadedStep =
    "[JUNCTIONS]\nJU  10.3  8  0 0 0\nJM  10.0  8  0 0 0\n\n[OUTFALLS]\nOUT  9.5  FREE  NO\n\n"
    "[CONDUITS]\nC_BIG  JU  JM   40  0.013  0 0 0 0\nC_SML  JM  OUT  30  0.013  0 0 0 0\n\n"
    "[XSECTIONS]\nC_BIG  CIRCULAR  0.60 0 0 0 1\nC_SML  CIRCULAR  0.20 0 0 0 1\n";

/// Free surface through a clean degree-2 step, never surcharged.
const char* kCleanStep =
    "[JUNCTIONS]\nJU  10.4  3  0 0 0\nJM  10.2  3  0 0 0\n\n[OUTFALLS]\nOUT  10.0  FREE  NO\n\n"
    "[CONDUITS]\nC_BIG  JU  JM   40  0.013  0 0 0 0\nC_SML  JM  OUT  40  0.013  0 0 0 0\n\n"
    "[XSECTIONS]\nC_BIG  CIRCULAR  0.70 0 0 0 1\nC_SML  CIRCULAR  0.45 0 0 0 1\n";

} // namespace

// Both conduits at CH shared a 0.446 m section: the 0.7 m pipe drained through
// 40 % of its area at its own velocity and held 0.04 m3/s against 1.2 m of head,
// flooding 96 % of the inflow at JU, while the throttle drew through a face 5.5x
// its own at 100 ft/s. CH has a head of its own, so each face keeps its section.
TEST(FvEngine, AChamberWithASectionStepDeliversItsSpillLikeDynamicWave) {
    const RunResult dw =
        runModel(writeSectionStepModel("step_chamber_dw", "DYNWAVE", 1.2, kThrottledChamber));
    const RunResult fv =
        runModel(writeSectionStepModel("step_chamber_fv", "FV", 1.2, kThrottledChamber));
    ASSERT_TRUE(dw.parsed && fv.parsed);
    const std::string rpt = outDir() + "/step_chamber_fv.rpt";
    const double inflow = routingRow(rpt, "External Inflow");
    ASSERT_GT(inflow, 0.0);
    EXPECT_LT(routingRow(rpt, "Flooding Loss"), 0.001 * inflow) << "the inflow flooded at JU";
    EXPECT_NEAR(routingRow(rpt, "External Outflow"),
                routingRow(outDir() + "/step_chamber_dw.rpt", "External Outflow"), 0.01 * inflow);
    ASSERT_TRUE(dw.peak_flow.count("C_TH") && fv.peak_flow.count("C_TH"));
    EXPECT_NEAR(fv.peak_flow.at("C_TH"), dw.peak_flow.at("C_TH"), 0.1 * dw.peak_flow.at("C_TH"))
        << "the throttle is not carrying what its head drives";
}

// The same blockage without a structure: a plain junction loses the splice as
// soon as it surcharges, and then sat 4.1 m deep on average against DW's 0.93 m,
// flooding half the inflow. The implicit pressurized path's junction depth spikes
// on this 0.2 m pipe with or without the step, so only its water balance is held
// to DW; test_fv_pressure_candidate_adapter holds its conveyance to the rule.
TEST(FvEngine, AnOverloadedSectionStepKeepsItsConveyance) {
    const RunResult dw =
        runModel(writeSectionStepModel("step_overload_dw", "DYNWAVE", 0.08, kOverloadedStep));
    ASSERT_TRUE(dw.parsed);
    for (const bool implicit : {false, true}) {
        const std::string tag = implicit ? "step_overload_imp" : "step_overload_exp";
        const RunResult fv = runModel(writeSectionStepModel(
            tag, "FV", 0.08, kOverloadedStep, implicit ? "FV_PRESSURIZED_IMPLICIT YES\n" : ""));
        ASSERT_TRUE(fv.parsed) << tag;
        const std::string rpt = outDir() + "/" + tag + ".rpt";
        EXPECT_LT(routingRow(rpt, "Flooding Loss"), 0.001 * routingRow(rpt, "External Inflow"))
            << tag;
        if (implicit)
            continue;
        ASSERT_TRUE(fv.avg_depth.count("JM") && dw.avg_depth.count("JM"));
        EXPECT_NEAR(fv.avg_depth.at("JM"), dw.avg_depth.at("JM"), 0.25 * dw.avg_depth.at("JM"));
    }
}

// The other half of the rule: while the node does splice its two conduits, its
// faces solve one interface and keep the shared section. Solved twice in two
// geometries, the same step opens a 23 % continuity error at the junction.
TEST(FvEngine, ACleanSectionStepStaysOneInterface) {
    ASSERT_TRUE(runModel(writeSectionStepModel("step_clean", "FV", 0.05, kCleanStep)).parsed);
    EXPECT_FALSE(reportHas(outDir() + "/step_clean.rpt", "Node JM ("))
        << "the splice is no longer conservative at the step";
}

// ===========================================================================
// A mesh the FV solver cannot build must FAIL, not run unrouted
// ===========================================================================

// initFv bails on a mesh-build error leaving fv_solver_ == nullptr, and stepFv
// then returns 0 for every step. Before the diagnostics were surfaced, such a
// model ran to completion, exited clean, and reported a network through which
// no water had ever moved. Silence is the failure mode this guards.
//
// The trigger is a zero-diameter CIRCULAR conduit, which nothing upstream
// rejects: legacy's conduit_validate raised ERROR 119 on aFull <= 0
// (link.c:1050-1056) but that check was never ported, and PostParseResolver
// silently stores y_full = a_full = 0 for it. The FV mesh builder is currently
// the only thing in the engine that notices.
//
// It used to be a DUMMY conduit. That is no longer unmeshable — a dummy is
// legitimate connectivity, routed as a pass-through the way DW routes it — and
// the tests below cover it as a supported case instead.
TEST(FvEngine, AnUnmeshableModelFailsInsteadOfRunningUnrouted) {
    const std::string dir = outDir();
    const std::string inp = dir + "/unmeshable.inp";
    {
        std::ofstream os(inp);
        os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         FV\n"
              "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
              "END_DATE             01/01/2026\nEND_TIME             00:30:00\n"
              "REPORT_STEP          00:05:00\nROUTING_STEP         5\n\n"
              "[JUNCTIONS]\nJA  100.0  10.0  0  0  0\nJB   99.0  10.0  0  0  0\n\n"
              "[OUTFALLS]\nOF   98.0  FREE  NO\n\n"
              "[CONDUITS]\nC1  JA  JB  400  0.013  0  0  0  0\n"
              "C2  JB  OF  400  0.013  0  0  0  0\n\n"
              "[XSECTIONS]\nC1  CIRCULAR  0  0  0  0  1\n"
              "C2  CIRCULAR  3.0  0  0  0  1\n\n"
              "[INFLOWS]\nJA  FLOW  \"\"  FLOW  1.0  1.0  15.0\n\n"
              "[TIMESERIES]\n\n[REPORT]\nINPUT  NO\n";
    }
    const std::string rpt = dir + "/unmeshable.rpt";
    const std::string out = dir + "/unmeshable.out";
    EXPECT_NE(swmm_engine_run(inp.c_str(), rpt.c_str(), out.c_str(), nullptr), 0)
        << "a conduit with no usable cross-section ran without error — the "
           "solver was never constructed, so nothing was routed";
}

// ===========================================================================
// DUMMY links: connectivity without a channel
// ===========================================================================

/// JA --C1(dummy)--> JB --C2--> OF, with a steady inflow at JA.
///
/// C1 declares that whatever reaches JA leaves immediately for JB. Under DW
/// that is findNonConduitFlow's Q = inflow + overflow (dynwave.c:418-449);
/// under FV it is the same statement written as a drain condition on JA.
namespace {

/**
 * @brief Write a dummy pass-through conduit feeding one physical outlet pipe.
 *
 * Builds a two-hour 5 CFS JA-to-JB dummy link followed by a 3 ft circular outlet. Emits mandatory
 * dummy geometry placeholders for parser compatibility. Truncates the destination input file and
 * returns its path even when stream creation/write fails; does not run the model or check output
 * stream status. Numeric deck quantities use CFS/feet conventions.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir(); callers choose distinct
 *     filesystem-safe names.
 * @param[in] routing Routing token inserted verbatim into FLOW_ROUTING; intended FV or DYNWAVE,
 *     non-null for pointer arguments.
 * @return Owned generated input path.
 */
std::string writeDummyModel(const std::string& name, const std::string& routing) {
    const std::string path = outDir() + "/" + name + ".inp";
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         " << routing
       << "\n"
          "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             02:00:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         5\n\n"
          "[JUNCTIONS]\nJA  100.0  10.0  0  0  0\nJB   99.0  10.0  0  0  0\n\n"
          "[OUTFALLS]\nOF   98.0  FREE  NO\n\n"
          "[CONDUITS]\nC1  JA  JB  400  0.013  0  0  0  0\n"
          "C2  JB  OF  400  0.013  0  0  0  0\n\n"
          // The geometry columns are required even though a dummy has no
          // geometry: handle_xsections drops any row with fewer than three
          // tokens (LinksHandler.cpp:333), and a bare "C1 DUMMY" is then
          // silently read as a zero-area CIRCULAR.
          "[XSECTIONS]\nC1  DUMMY  0  0  0  0\n"
          "C2  CIRCULAR  3.0  0  0  0  1\n\n"
          "[INFLOWS]\nJA  FLOW  \"\"  FLOW  1.0  1.0  5.0\n\n"
          "[TIMESERIES]\n\n[REPORT]\nINPUT  NO\n";
    return path;
}

/**
 * @brief Run a supplied input using an independent report/output artifact basename.
 *
 * Overwrites name.rpt/.out beneath outDir(); records a nonfatal expectation on nonzero status and
 * still parses the report. Input file itself is unchanged.
 *
 * @param[in] inp Readable input-deck path passed to swmm_engine_run().
 * @param[in] name Artifact basename, without extension, beneath outDir(); callers choose distinct
 *     filesystem-safe names.
 * @return Parsed metrics from name.rpt, possibly default/partial after a run or report failure.
 */
RunResult runFile(const std::string& inp, const std::string& name) {
    const std::string rpt = outDir() + "/" + name + ".rpt";
    const std::string out = outDir() + "/" + name + ".out";
    const int err = swmm_engine_run(inp.c_str(), rpt.c_str(), out.c_str(), nullptr);
    EXPECT_EQ(err, 0) << name << " failed with code " << err;
    return parseReport(rpt);
}

} // namespace

// The bug this whole change exists for: FV rejected the model outright.
TEST(FvEngine, ADummyConduitRunsAndCarriesTheUpstreamInflow) {
    const RunResult fv = runFile(writeDummyModel("dummy_fv", "FV"), "dummy_fv");
    ASSERT_TRUE(fv.parsed) << "FV refused a model with a DUMMY conduit";

    ASSERT_TRUE(fv.peak_flow.count("C1"));
    // 5 cfs in at JA has nowhere else to go. The number that matters is that it
    // is the INFLOW and not merely nonzero: a drain fed from ctx.nodes.inflow
    // instead of the solver's own fluxes reports a small fraction of this.
    EXPECT_NEAR(fv.peak_flow.at("C1"), 5.0, 0.5)
        << "dummy carried " << fv.peak_flow.at("C1")
        << " cfs against 5 cfs of inflow — the pass-through is not seeing what "
           "actually arrives at JA";
    EXPECT_LT(std::fabs(fv.continuity_pct), 1.0)
        << "routing continuity " << fv.continuity_pct
        << " % — the pass-through is creating or destroying water";
}

TEST(FvEngine, DummyPassThroughAgreesWithDynamicWave) {
    const RunResult fv = runFile(writeDummyModel("dummy_fv2", "FV"), "dummy_fv2");
    const RunResult dw = runFile(writeDummyModel("dummy_dw", "DYNWAVE"), "dummy_dw");
    ASSERT_TRUE(fv.parsed && dw.parsed);

    ASSERT_GT(dw.peak_flow.at("C1"), 0.1);
    EXPECT_NEAR(fv.peak_flow.at("C1"), dw.peak_flow.at("C1"), 0.10 * dw.peak_flow.at("C1"))
        << "FV " << fv.peak_flow.at("C1") << " vs DW " << dw.peak_flow.at("C1");
    ASSERT_GT(dw.outflow_volume, 0.0);
    EXPECT_NEAR(fv.outflow_volume, dw.outflow_volume, 0.05 * dw.outflow_volume)
        << "routed volume " << fv.outflow_volume << " vs " << dw.outflow_volume;
}

// ===========================================================================
// ERROR 134 — illegal DUMMY connections (legacy checkDummyLinks)
// ===========================================================================

/// A dummy's discharge is defined as everything arriving at its upstream node,
/// so it must be that node's only outlet. With a second outlet both links claim
/// the whole inflow and the model creates water. Legacy rejects it
/// (flowrout.c:301-313); the C++ engine never did until now.
TEST(FvEngine, ADummyThatIsNotTheOnlyOutletIsRejected) {
    const std::string dir = outDir();
    const std::string inp = dir + "/dummy_two_outlets.inp";
    {
        std::ofstream os(inp);
        os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         FV\n"
              "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
              "END_DATE             01/01/2026\nEND_TIME             00:30:00\n"
              "REPORT_STEP          00:05:00\nROUTING_STEP         5\n\n"
              "[JUNCTIONS]\nJA  100.0  10.0  0  0  0\nJB   99.0  10.0  0  0  0\n\n"
              "[OUTFALLS]\nOF   98.0  FREE  NO\n\n"
              // C1 is a dummy out of JA, C3 is a second outlet out of JA.
              "[CONDUITS]\nC1  JA  JB  400  0.013  0  0  0  0\n"
              "C3  JA  OF  400  0.013  0  0  0  0\n"
              "C2  JB  OF  400  0.013  0  0  0  0\n\n"
              "[XSECTIONS]\nC1  DUMMY  0  0  0  0\n"
              "C2  CIRCULAR  3.0  0  0  0  1\n"
              "C3  CIRCULAR  3.0  0  0  0  1\n\n"
              "[INFLOWS]\nJA  FLOW  \"\"  FLOW  1.0  1.0  5.0\n\n"
              "[TIMESERIES]\n\n[REPORT]\nINPUT  NO\n";
    }
    EXPECT_NE(swmm_engine_run(inp.c_str(), (dir + "/dummy_two_outlets.rpt").c_str(),
                              (dir + "/dummy_two_outlets.out").c_str(), nullptr),
              0)
        << "a dummy sharing its upstream node with a second outlet was accepted";
}

/// Two dummies in series: JA passes through to JB, which passes through to OF.
/// Neither arrival rate is defined without the other. Legacy checkDummyLinks
/// (toposort.c:480-528) rejects a node with both an incoming and an outgoing
/// pass-through; this is the same model under both DW and FV.
TEST(FvEngine, ChainedDummyLinksAreRejectedUnderBothModels) {
    for (const char* routing : {"FV", "DYNWAVE"}) {
        const std::string dir = outDir();
        const std::string name = std::string("dummy_chain_") + routing;
        const std::string inp = dir + "/" + name + ".inp";
        {
            std::ofstream os(inp);
            os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         " << routing
               << "\n"
                  "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
                  "END_DATE             01/01/2026\nEND_TIME             00:30:00\n"
                  "REPORT_STEP          00:05:00\nROUTING_STEP         5\n\n"
                  "[JUNCTIONS]\nJA  100.0  10.0  0  0  0\n"
                  "JB   99.0  10.0  0  0  0\n\n"
                  "[OUTFALLS]\nOF   98.0  FREE  NO\n\n"
                  "[CONDUITS]\nC1  JA  JB  400  0.013  0  0  0  0\n"
                  "C2  JB  OF  400  0.013  0  0  0  0\n\n"
                  // A DUMMY row still needs its geometry columns: handle_xsections
                  // drops any [XSECTIONS] line with fewer than three tokens
                  // (LinksHandler.cpp:333), so a bare "C1 DUMMY" is silently
                  // read as a zero-area CIRCULAR instead.
                  "[XSECTIONS]\nC1  DUMMY  0  0  0  0\n"
                  "C2  DUMMY  0  0  0  0\n\n"
                  "[INFLOWS]\nJA  FLOW  \"\"  FLOW  1.0  1.0  5.0\n\n"
                  "[TIMESERIES]\n\n[REPORT]\nINPUT  NO\n";
        }
        EXPECT_NE(swmm_engine_run(inp.c_str(), (dir + "/" + name + ".rpt").c_str(),
                                  (dir + "/" + name + ".out").c_str(), nullptr),
                  0)
            << routing
            << ": chained dummy links were accepted — JB has both an "
               "incoming and an outgoing pass-through";
    }
}

// ===========================================================================
// Storage-node losses must leave the water, not just the ledger
// ===========================================================================

// nodes.losses (storage evaporation + Green-Ampt exfiltration) is computed by
// the shared Router::initNodeFlows and reported as node outflow, but was never
// subtracted from the FV node's volume — the mass balance was charged for water
// the solver still held.
TEST(FvEngine, StorageNodeLossesLeaveTheWater) {
    const std::string dir = outDir();
    const std::string inp = dir + "/storage_evap.inp";
    {
        std::ofstream os(inp);
        os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         FV\n"
              "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
              "END_DATE             01/01/2026\nEND_TIME             04:00:00\n"
              "REPORT_STEP          00:05:00\nROUTING_STEP         5\n\n"
              "[EVAPORATION]\nCONSTANT             2.0\nDRY_ONLY             NO\n\n"
              "[JUNCTIONS]\nJA  100.0  10.0  0  0  0\n\n"
              "[STORAGE]\nST1  95.0  12.0  4.0  FUNCTIONAL  20000  0  0  0  1.0\n\n"
              "[OUTFALLS]\nOF   90.0  FREE  NO\n\n"
              "[CONDUITS]\nC1  JA   ST1  400  0.013  0  0  0  0\n"
              "C2  ST1  OF   400  0.013  0  0  0  0\n\n"
              "[XSECTIONS]\nC1  CIRCULAR  3.0  0  0  0  1\n"
              "C2  CIRCULAR  1.5  0  0  0  1\n\n"
              "[INFLOWS]\nJA  FLOW  \"\"  FLOW  1.0  1.0  8.0\n\n"
              "[TIMESERIES]\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    }
    const std::string rpt = dir + "/storage_evap.rpt";
    const std::string out = dir + "/storage_evap.out";
    ASSERT_EQ(swmm_engine_run(inp.c_str(), rpt.c_str(), out.c_str(), nullptr), 0);

    const RunResult r = parseReport(rpt);
    ASSERT_TRUE(r.parsed);
    // The evaporated volume is ~0.5 % of the routed volume here, so an
    // undrained loss shows up plainly rather than in the rounding. The gate
    // sits above this deck's own ledger error: with evaporation switched off
    // it balances at −0.04 % under either cross-section closure (functional
    // storage curve + two pipes), and the table closure's −0.014 % with
    // evaporation on was that error partly cancelling — the exact-geometry
    // closure reads −0.055 % (closure-kernel program, 2026-09-11).
    EXPECT_LT(std::fabs(r.continuity_pct), 0.2) << "routing continuity " << r.continuity_pct
                                                << " % — storage losses charged but not removed";
}

// ---------------------------------------------------------------------------
// FV_NODE_COUPLING / FV_NODE_DT / FV_NODE_PICARD are RETIRED (2026-08-29).
//
// Each hardwires what was already its default: storage-node coupling is
// semi-implicit, the node accuracy bound is armed, the correction is a single
// sweep. Plain junctions never used any of them (algebraic interfaces), so
// the fixture is the storage-node network the Picard gates used to run — the
// only configuration where the retired knobs ever changed a result (the
// pre-removal evidence record, openswmm.gui/test_artifacts/
// eastboston_fv_node_options/EVIDENCE.md, has EXPLICIT and PICARD 6 live on
// it). Three claims, and the last is what keeps the warning honest:
//   1. a deck asking for the retired behaviour still opens and runs
//      BIT-IDENTICALLY to the defaults — inert, not merely similar;
//   2. it is told so: one WARNING per key, naming the key, in the .rpt;
//   3. a deck spelling out the former DEFAULTS is not warned at all — a
//      notice that fires on every FV deck is one users learn to ignore.
// ---------------------------------------------------------------------------
namespace {
/**
 * @brief Write the FV storage-node fixture for retired-option compatibility checks.
 *
 * Builds a two-hour 120 CFS junction-storage-outfall chain with 12.5 ft2 functional storage and
 * open rectangular conduits. Truncates the destination input file and returns its path even when
 * stream creation/write fails; does not run the model or check output stream status. Numeric deck
 * quantities use CFS/feet conventions.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir(); callers choose distinct
 *     filesystem-safe names.
 * @param[in] extra_options Raw option lines inserted after ROUTING_STEP, before the junction
 *     section; may be empty.
 * @return Owned generated input path.
 */
std::string writeStorageNodeModel(const std::string& name, const std::string& extra_options) {
    const std::string inp = outDir() + "/" + name + ".inp";
    std::ofstream os(inp);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         FV\n"
          "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             02:00:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         5\n"
       << extra_options
       << "\n[JUNCTIONS]\nJ1  100.0  8.0  0  0  0\n\n"
          "[STORAGE]\nJ2  99.0  8.0  0  FUNCTIONAL  0  0  12.5\n\n"
          "[OUTFALLS]\nOF   98.0  FREE  NO\n\n"
          "[CONDUITS]\nC1  J1  J2  300  0.02  0  0  0  0\n"
          "C2  J2  OF  300  0.02  0  0  0  0\n\n"
          "[XSECTIONS]\nC1  RECT_OPEN  6.0  40.0  0  0  1\n"
          "C2  RECT_OPEN  6.0  40.0  0  0  1\n\n"
          "[INFLOWS]\nJ1  FLOW  \"\"  FLOW  1.0  1.0  120.0\n\n"
          "[TIMESERIES]\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    return inp;
}

struct RetiredRun {
    RunResult result;
    std::string report; // the whole .rpt, for the warning lines
};

/**
 * @brief Write/run a storage fixture and retain both metrics and complete report text.
 *
 * Overwrites named input/report/output artifacts. Nonzero engine status records a nonfatal
 * expectation; report reads and parsing still proceed without complete-I/O validation.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir(); callers choose distinct
 *     filesystem-safe names.
 * @param[in] extra_options Raw FV option lines forwarded unchanged to writeStorageNodeModel().
 * @return Owned RetiredRun with parsed metrics and full available report text; missing reports
 *     yield empty text/default metrics.
 */
RetiredRun runStorageNodeModel(const std::string& name, const std::string& extra_options) {
    const std::string inp = writeStorageNodeModel(name, extra_options);
    const std::string rpt = outDir() + "/" + name + ".rpt";
    const std::string out = outDir() + "/" + name + ".out";
    const int err = swmm_engine_run(inp.c_str(), rpt.c_str(), out.c_str(), nullptr);
    EXPECT_EQ(err, 0) << name << " run failed with code " << err;
    RetiredRun rr;
    rr.result = parseReport(rpt);
    std::ifstream in(rpt);
    std::stringstream ss;
    ss << in.rdbuf();
    rr.report = ss.str();
    return rr;
}
} // namespace

// A lateral inflow at a degree-2 junction whose pipes are DRY (a tunnel
// filling from the far end, a sewer at the start of a storm). The junction
// takes the pass-through shortcut, so its lateral is credited into the two
// adjacent cells (refreshStructFlows) and the node marks it delivered; but
// under FV_COMPACTION those dry cells were inactive and updateCells — the only
// place the credit lands — skipped them. The ledger booked the inflow, no cell
// ever took it: 100 % of the lateral vanished until a wetting front from
// elsewhere activated the cells (Klaver Example_02, 7 km tunnel, 2026-09-13:
// 4.7 % of the run's inflow). The neighbours are VIRTUAL junctions, as in a
// finely cut tunnel: with real junctions either side the node-face rule of the
// rebuild happened to activate the cells and the loss did not show. Here the
// junction is the ONLY source, so every drop must be in the pipes or at the
// outfall; measured before the fix: continuity 100 %, outflow 0.
TEST(FvEngine, LateralIntoADryPassThroughJunctionIsNotLost) {
    const std::string dir = outDir();
    const std::string inp = dir + "/dry_lateral.inp";
    {
        std::ofstream os(inp);
        os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         FV\n"
              "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
              "END_DATE             01/01/2026\nEND_TIME             01:00:00\n"
              "REPORT_STEP          00:01:00\nROUTING_STEP         5\n"
              "FV_CELL_LENGTH       20\n\n"
              "[JUNCTIONS]\nJA  100.0  10.0  0  0  0\nJB  98.0  10.0  0  0  0\n\n"
              "[VIRTUAL_JUNCTIONS]\nV1  99.0  10.0\nV2  97.0  10.0\n\n"
              "[OUTFALLS]\nOF   96.0  FREE  NO\n\n"
              "[CONDUITS]\nC1  JA  V1  200  0.013  0  0  0  0\n"
              "C2  V1  JB  200  0.013  0  0  0  0\n"
              "C3  JB  V2  200  0.013  0  0  0  0\n"
              "C4  V2  OF  200  0.013  0  0  0  0\n\n"
              "[XSECTIONS]\nC1  CIRCULAR  3.0  0  0  0  1\nC2  CIRCULAR  3.0  0  0  0  1\n"
              "C3  CIRCULAR  3.0  0  0  0  1\nC4  CIRCULAR  3.0  0  0  0  1\n\n"
              "[INFLOWS]\nJB  FLOW  \"\"  FLOW  1.0  1.0  2.0\n\n"
              "[TIMESERIES]\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\nNODES ALL\nLINKS ALL\n";
    }
    const std::string rpt = dir + "/dry_lateral.rpt";
    const std::string out = dir + "/dry_lateral.out";
    ASSERT_EQ(swmm_engine_run(inp.c_str(), rpt.c_str(), out.c_str(), nullptr), 0);
    const RunResult r = parseReport(rpt);
    ASSERT_TRUE(r.parsed);
    // 2 cfs for an hour = 0.165 acre-ft, drained to the outfall by the pipes
    // below JB.
    EXPECT_LT(std::fabs(r.continuity_pct), 0.5)
        << "routing continuity " << r.continuity_pct
        << " % — the lateral into the dry junction was lost";
    EXPECT_GT(r.outflow_volume, 0.10)
        << "outflow " << r.outflow_volume << " acre-ft: the lateral never reached the outfall";
}

TEST(FvEngine, RetiredNodeOptionsAreInertAndWarn) {
    const RetiredRun base = runStorageNodeModel("retired_node_base", "");
    const RetiredRun asks =
        runStorageNodeModel("retired_node_asks", "FV_NODE_COUPLING     EXPLICIT\n"
                                                 "FV_NODE_DT           NONE\n"
                                                 "FV_NODE_PICARD       3\n");
    const RetiredRun spells =
        runStorageNodeModel("retired_node_defaults", "FV_NODE_COUPLING     SEMI_IMPLICIT\n"
                                                     "FV_NODE_DT           STABILITY\n"
                                                     "FV_NODE_PICARD       1\n");
    ASSERT_TRUE(base.result.parsed && asks.result.parsed && spells.result.parsed);
    ASSERT_GT(base.result.peak_flow.at("C2"), 0.0) << "fixture never routed";

    // 1. Inert: bit-equality, not a tolerance — the retired keys select no
    //    code path any more.
    EXPECT_EQ(asks.result.peak_flow.at("C2"), base.result.peak_flow.at("C2"))
        << "a retired node option still changes the answer";
    EXPECT_EQ(asks.result.continuity_pct, base.result.continuity_pct);
    EXPECT_EQ(spells.result.peak_flow.at("C2"), base.result.peak_flow.at("C2"));

    // 2. Warned, one line per key, naming the key and the value asked for.
    for (const char* key : {"FV_NODE_COUPLING EXPLICIT is retired", "FV_NODE_DT NONE is retired",
                            "FV_NODE_PICARD 3 is retired"}) {
        EXPECT_NE(asks.report.find(key), std::string::npos) << "the .rpt does not carry: " << key;
    }

    // 3. Spelling out the former defaults asks for nothing that was retired —
    //    no warning.
    EXPECT_EQ(base.report.find("is retired"), std::string::npos);
    EXPECT_EQ(spells.report.find("is retired"), std::string::npos)
        << "the retirement warning fires on a deck that asked for nothing";
}

// ---------------------------------------------------------------------------
// MIN_SURFAREA is a project option, and FV could not see it.
//
// Legacy keeps no junction storage at all; this engine books it (plan §7B.6)
// at MIN_SURFAREA * fullDepth, but read the 12.566 ft² COMPILE-TIME constant
// instead of the option. The dynamic wave honoured the option in its
// surface-area floor, so the asymmetry hid: DW output moved with the setting
// and FV output was byte-identical across 0.0001, 0.01 and 12.566.
//
// It matters most where nodes are an artifact of discretizing a channel rather
// than real manholes — on the SWASHES 1D chains, which ask for 0.01, every
// node carried 1257x the intended storage, and the Ritter dam-break front
// lagged the analytic solution by 47 cells.
// ---------------------------------------------------------------------------
namespace {
/**
 * @brief Write a junction chain to compare minimum-surface-area option effects.
 *
 * Uses one hour of 15 CFS inflow through two 3 ft circular pipes with one-minute reporting.
 * Truncates the destination input file and returns its path even when stream creation/write fails;
 * does not run the model or check output stream status. Numeric deck quantities use CFS/feet
 * conventions.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir(); callers choose distinct
 *     filesystem-safe names.
 * @param[in] msa Non-null numeric MIN_SURFAREA text in ft2, inserted without parsing or validation.
 * @param[in] routing Routing token inserted verbatim into FLOW_ROUTING; intended FV or DYNWAVE,
 *     non-null for pointer arguments.
 * @return Owned generated input path.
 */
std::string writeMinSurfAreaModel(const std::string& name, const char* msa, const char* routing) {
    const std::string dir = outDir();
    const std::string inp = dir + "/" + name + ".inp";
    std::ofstream os(inp);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         " << routing
       << "\nSTART_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             01:00:00\n"
          "REPORT_STEP          00:01:00\nROUTING_STEP         5\n"
          "MIN_SURFAREA         "
       << msa
       << "\n\n"
          "[JUNCTIONS]\nJ1  100.0  10.0  0  0  0\nJ2   99.0  10.0  0  0  0\n\n"
          "[OUTFALLS]\nOF   98.0  FREE  NO\n\n"
          "[CONDUITS]\nC1  J1  J2  200  0.014  0  0  0  0\n"
          "C2  J2  OF  200  0.014  0  0  0  0\n\n"
          "[XSECTIONS]\nC1  CIRCULAR  3.0  0  0  0  1\n"
          "C2  CIRCULAR  3.0  0  0  0  1\n\n"
          "[INFLOWS]\nJ1  FLOW  \"\"  FLOW  1.0  1.0  15.0\n\n"
          "[TIMESERIES]\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    return inp;
}
} // namespace

TEST(FvEngine, MinSurfAreaDoesNotShapeFvJunctions) {
    const RunResult small = runModel(writeMinSurfAreaModel("msa_small_fv", "0.01", "FV"));
    const RunResult big = runModel(writeMinSurfAreaModel("msa_big_fv", "12.566", "FV"));
    ASSERT_TRUE(small.parsed && big.parsed);
    ASSERT_GT(small.peak_flow.at("C2"), 0.0) << "fixture never routed";

    // Junctions are algebraic interfaces with NO storage of their own — the
    // convention legacy DW also keeps (its node_getSurfArea is zero for
    // non-storage nodes; MIN_SURFAREA is a solution-method floor there, not
    // physics). So a 1257x change in MIN_SURFAREA must leave FV's junction
    // routing essentially untouched; sensitivity here would mean a spurious
    // storage bucket is back at the junctions.
    const double dpk = std::fabs(small.peak_flow.at("C2") - big.peak_flow.at("C2"));
    EXPECT_LT(dpk, 0.001 * big.peak_flow.at("C2"))
        << "FV peak moved " << dpk << " cfs across the MIN_SURFAREA change";

    EXPECT_LT(std::fabs(big.continuity_pct), 0.05) << big.continuity_pct;
    EXPECT_LT(std::fabs(small.continuity_pct), 0.05) << small.continuity_pct;
}

// ---------------------------------------------------------------------------
// A lake at rest astride an EMERGED bank must not start moving.
//
// FvState is seeded one depth per conduit from LinkData, and LinkData's initial
// depth is the average of the two end-node DEPTHS. Across a bed step those two
// depths are measured from different inverts, so their average is a free
// surface that stands above the wet bank: water perched on dry ground. It then
// slumps, and in a pool with no outlet the excess never leaves — the lake
// simply sits high for the rest of the run.
//
// Measured on the SWASHES emerged lake-at-rest (a 0.1 m lake split by a bank at
// 0.15-0.20 m): the ramp conduit was seeded 25 mm above the lake and the closed
// pool settled at 0.102747 m against an analytic 0.1, which is (0.8 + 0.009 +
// 0.05 + 0.075)/9.09 to six figures — the whole error, accounted for.
//
// This is an initial-condition defect, not a scheme one: the pool it produces
// is perfectly flat and perfectly well balanced, just at the wrong elevation.
// So the gate is the C-property in its plainest form — start a lake at rest and
// require that nothing moves.
// ---------------------------------------------------------------------------
namespace {
/**
 * @brief Write two initially resting pools separated by an emerged three-foot bank.
 *
 * Sets pool stage to 1 ft with the bank crest at 3 ft, open rectangular pipes and a matching fixed
 * downstream stage. The ten-minute CFS deck tests shoreline well-balancing without forcing.
 * Truncates the destination input file and returns its path even when stream creation/write fails;
 * does not run the model or check output stream status. Numeric deck quantities use CFS/feet
 * conventions.
 *
 * @param[in] name Artifact basename, without extension, beneath outDir(); callers choose distinct
 *     filesystem-safe names.
 * @param[in] routing Routing token inserted verbatim into FLOW_ROUTING; intended FV or DYNWAVE,
 *     non-null for pointer arguments.
 * @return Owned generated input path.
 */
std::string writeEmergedLakeModel(const std::string& name, const char* routing) {
    const std::string dir = outDir();
    const std::string inp = dir + "/" + name + ".inp";
    std::ofstream os(inp);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         " << routing
       << "\nSTART_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             00:10:00\n"
          "REPORT_STEP          00:01:00\nROUTING_STEP         5\n\n"
          // Two pools at elevation 1.0, separated by a bank whose crest stands
          // at 3.0 — two full feet clear of the water, so the pools are
          // hydraulically disconnected and each one's volume is fixed forever.
          // J1/J2 are the closed pool; J4/J5 drain to a stage held at the same
          // 1.0, so that side is at rest too.
          "[JUNCTIONS]\nJ1  0.0  5.0  1.0  0  0\nJ2  0.0  5.0  1.0  0  0\n"
          "J3  3.0  5.0  0.0  0  0\nJ4  0.0  5.0  1.0  0  0\n"
          "J5  0.0  5.0  1.0  0  0\n\n"
          "[OUTFALLS]\nOF  0.0  FIXED  1.0  NO\n\n"
          // C2 and C3 are the shoreline ramps: each spans a 3 ft bed step, so
          // each is where the averaged depth manufactures a perched surface.
          "[CONDUITS]\nC1  J1  J2  100  0.014  0  0  0  0\n"
          "C2  J2  J3  100  0.014  0  0  0  0\n"
          "C3  J3  J4  100  0.014  0  0  0  0\n"
          "C4  J4  J5  100  0.014  0  0  0  0\n"
          "C5  J5  OF  100  0.014  0  0  0  0\n\n"
          "[XSECTIONS]\nC1  RECT_OPEN  5.0  10.0  0  0  1\n"
          "C2  RECT_OPEN  5.0  10.0  0  0  1\n"
          "C3  RECT_OPEN  5.0  10.0  0  0  1\n"
          "C4  RECT_OPEN  5.0  10.0  0  0  1\n"
          "C5  RECT_OPEN  5.0  10.0  0  0  1\n\n"
          "[TIMESERIES]\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    return inp;
}
} // namespace

TEST(FvEngine, ALakeAtRestOverAnEmergedBankStaysAtRest) {
    const RunResult fv = runModel(writeEmergedLakeModel("emerged_lake_fv", "FV"));
    const RunResult dw = runModel(writeEmergedLakeModel("emerged_lake_dw", "DYNWAVE"));
    ASSERT_TRUE(fv.parsed && dw.parsed);

    // The dynamic wave holds this deck still, which is what makes the fixture
    // evidence about FV's seeding rather than about the deck.
    for (const char* c : {"C1", "C4"})
        EXPECT_LT(dw.peak_flow.at(c), 0.05) << "fixture is not at rest under DYNWAVE either: " << c;

    // C1 sits inside the CLOSED pool. Nothing forces it, nothing drains it, and
    // no water can cross the bank, so any flow at all is water that was seeded
    // where it did not belong.
    EXPECT_LT(fv.peak_flow.at("C1"), 0.05)
        << "closed pool started moving: peak " << fv.peak_flow.at("C1")
        << " cfs in C1 — the shoreline ramp was seeded above the lake";
    EXPECT_LT(fv.peak_flow.at("C4"), 0.05) << "peak " << fv.peak_flow.at("C4") << " cfs in C4";

    EXPECT_LT(std::fabs(fv.continuity_pct), 0.05) << fv.continuity_pct;
}

// FV rates published at a routing boundary are means over the accepted window.
// With changing sources and unequal windows, a second trapezoid invents a
// reporting imbalance even when accepted source minus discharge equals storage.
TEST(FvEngine, ReportedVolumesUseAcceptedWindows) {
    const auto base = outDir() + "/accepted_window_totals";
    std::ofstream file(base + ".inp");
    file << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING FV\n"
            "START_DATE 01/01/2026\nSTART_TIME 00:00:00\n"
            "END_DATE 01/01/2026\nEND_TIME 00:03:00\n"
            "REPORT_STEP 00:00:07\nROUTING_STEP 7\nVARIABLE_STEP 0\n"
            "FV_MIN_CELLS 4\nFV_TIME_INTEGRATION EULER\nFV_LTS NO\n"
            "[STORAGE]\nS 0 10 0 FUNCTIONAL 0 0 100\n"
            "[OUTFALLS]\nO 0 FREE YES\n"
            "[CONDUITS]\nC1 S O 100 0.013 0 0\n"
            "[XSECTIONS]\nC1 RECT_OPEN 10 2 0 0\n"
            "[INFLOWS]\nS FLOW P FLOW 1 1\n"
            "[TIMESERIES]\nP 0:00 2\nP 0:01 10\nP 0:02 1\nP 0:03 7\n"
            "[REPORT]\nNODES ALL\nLINKS ALL\n";
    file.close();
    openswmm::SWMMEngine engine;
    ASSERT_EQ(
        engine.open((base + ".inp").c_str(), (base + ".rpt").c_str(), (base + ".out").c_str()), 0);
    ASSERT_EQ(engine.initialize(), 0);
    ASSERT_EQ(engine.start(1), 0);
    auto& ctx = engine.context();
    const int source = ctx.node_names.find("S");
    ASSERT_GE(source, 0);
    double supplied = 0.0, discharged = 0.0;
    double received = ctx.nodes.volume[source];
    double elapsed = 0.0;
    int windows = 0;
    do {
        ctx.options.routing_step = (++windows % 2) ? 3.0 : 7.0;
        const double before = ctx.current_time;
        ASSERT_EQ(engine.step(&elapsed), 0);
        const double dt = ctx.current_time - before;
        supplied += ctx.nodes.lat_flow[source] * dt;
        received += ctx.nodes.inflow[source] * dt;
        discharged += ctx.nodes.outflow[source] * dt;
        EXPECT_NEAR(ctx.mass_balance.routing_report[5], supplied, 1e-8);
        EXPECT_NEAR(ctx.nodes.stat_total_inflow_vol[source], received, 1e-8);
        EXPECT_NEAR(ctx.nodes.stat_total_outflow_vol[source], discharged, 1e-8);
        // The source storage is an independently integrated control volume.
        EXPECT_NEAR(received - discharged, ctx.nodes.volume[source], 1e-7);
    } while (elapsed > 0.0);
    ASSERT_GT(windows, 10);
    ASSERT_GT(supplied, 100.0);
    ASSERT_GT(discharged, 0.0);
    ASSERT_EQ(engine.end(), 0);
    EXPECT_NEAR(ctx.mass_balance.routing_report[8], ctx.mass_balance.routing_outflow, 1e-8);
    ASSERT_EQ(engine.report(), 0);
}

TEST(FvEngine, VirtualJunctionTotalsUseTheSplicedFace) {
    for (const std::string mode : {"EULER", "RK2", "LTS"}) {
        const auto base = outDir() + "/virtual_face_totals_" + mode;
        std::ofstream file(base + ".inp");
        file << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING FV\n"
                "START_DATE 01/01/2026\nSTART_TIME 00:00:00\n"
                "END_DATE 01/01/2026\nEND_TIME 00:01:00\n"
                "REPORT_STEP 00:00:03\nROUTING_STEP 3\nVARIABLE_STEP 0\n"
                "FV_MIN_CELLS 4\nFV_TIME_INTEGRATION "
             << (mode == "RK2" ? "RK2" : "EULER") << "\nFV_LTS " << (mode == "LTS" ? "YES" : "NO")
             << "\n"
                "[STORAGE]\nS 0 10 2 FUNCTIONAL 0 0 100\n"
                "D 0 10 0.2 FUNCTIONAL 0 0 100\n"
                "[OUTFALLS]\nO 0 FREE YES\n"
                "[VIRTUAL_JUNCTIONS]\nV 0 10\n"
                "[CONDUITS]\nC1 S V 100 0.013 0 0\nC2 V D 100 0.013 0 0\n"
                "[XSECTIONS]\nC1 RECT_OPEN 10 2 0 0\nC2 RECT_OPEN 10 2 0 0\n"
                "[REPORT]\nNODES ALL\nLINKS ALL\n";
        file.close();
        openswmm::SWMMEngine engine;
        ASSERT_EQ(
            engine.open((base + ".inp").c_str(), (base + ".rpt").c_str(), (base + ".out").c_str()),
            0);
        ASSERT_EQ(engine.initialize(), 0);
        ASSERT_EQ(engine.start(1), 0);
        auto& ctx = engine.context();
        const int vj = ctx.node_names.find("V");
        const int downstream = ctx.node_names.find("D");
        const int pipe = ctx.link_names.find("C2");
        ASSERT_GE(vj, 0);
        ASSERT_GE(downstream, 0);
        ASSERT_GE(pipe, 0);
        // O satisfies the model's outfall requirement but is disconnected;
        // S--V--D is a closed system with an independent storage balance.
        const double initial = ctx.nodes.volume[downstream] + ctx.links.volume[pipe];
        double elapsed = 0.0;
        do {
            ASSERT_EQ(engine.step(&elapsed), 0);
            EXPECT_DOUBLE_EQ(ctx.nodes.inflow[vj], ctx.nodes.outflow[vj]) << mode;
            EXPECT_DOUBLE_EQ(ctx.nodes.volume[vj], 0.0);
        } while (elapsed > 0.0);
        const double transferred = ctx.nodes.stat_total_inflow_vol[vj];
        const double gain = ctx.nodes.volume[downstream] + ctx.links.volume[pipe] - initial;
        EXPECT_GT(gain, 1.0) << mode;
        EXPECT_GE(transferred + 1e-7, std::fabs(gain)) << mode;
        EXPECT_DOUBLE_EQ(transferred, ctx.nodes.stat_total_outflow_vol[vj]) << mode;
        ASSERT_EQ(engine.end(), 0);
        EXPECT_NEAR(ctx.mass_balance.routing_error(), 0.0, 1e-10) << mode;
        ASSERT_EQ(engine.report(), 0);
    }
}

TEST(FvEngine, ReversingStageOutfallBalancesAcceptedWater) {
    // A rising downstream stage reverses a boundary within a routing window.
    // FV integrates both directions; dropping the reverse receipt when the
    // forward receipt is also nonzero used to lose up to 1.25 ft3 here.
    for (const std::string mode : {"EULER", "RK2", "LTS"}) {
        const auto base = outDir() + "/stage_reversal_balance_" + mode;
        std::ofstream file(base + ".inp");
        file.precision(17);
        file << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING FV\n"
                "START_DATE 01/01/2026\nSTART_TIME 00:00:00\n"
                "END_DATE 01/01/2026\nEND_TIME 00:02:00\n"
                "REPORT_STEP 00:00:01\nROUTING_STEP 0.25\nVARIABLE_STEP 0\n"
                "FV_MIN_CELLS 4\nFV_CFL 0.09375\nFV_ORDER 1\n"
                "FV_SLOT_CELERITY 25\nFV_PRESSURIZED_IMPLICIT NO\n"
                "FV_TIME_INTEGRATION "
             << (mode == "RK2" ? "RK2" : "EULER") << "\nFV_LTS " << (mode == "LTS" ? "YES" : "NO")
             << "\n"
                "[OUTFALLS]\nN0 25.50384 FIXED 29.50384 NO\n"
                "N24 0 TIMESERIES LEVEL NO\n[VIRTUAL_JUNCTIONS]\n";
        const double lengths[] = {39.5, 40.0, 39.9};
        double distance = 0.0;
        for (int i = 1; i < 24; ++i) {
            distance += lengths[(i - 1) % 3];
            file << 'N' << i << ' ' << 25.50384 - distance * 0.0267 << " 9\n";
        }
        file << "[CONDUITS]\n";
        for (int i = 0; i < 24; ++i)
            file << 'C' << i << " N" << i << " N" << i + 1 << ' ' << lengths[i % 3]
                 << " 0.012857 0 0\n";
        file << "[XSECTIONS]\n";
        for (int i = 0; i < 24; ++i)
            file << 'C' << i << " CIRCULAR 9 0 0 0 1\n";
        file << "[TIMESERIES]\nLEVEL 0:00 0\nLEVEL 0:02 35\n"
                "[REPORT]\nNODES ALL\nLINKS ALL\n";
        file.close();
        openswmm::SWMMEngine engine;
        ASSERT_EQ(
            engine.open((base + ".inp").c_str(), (base + ".rpt").c_str(), (base + ".out").c_str()),
            0);
        ASSERT_EQ(engine.initialize(), 0);
        ASSERT_EQ(engine.start(0), 0);
        auto& ctx = engine.context();
        double initial = 0.0;
        for (double v : ctx.links.volume)
            initial += v;
        double elapsed = 0.0;
        std::vector<double> accepted_reverse(ctx.n_nodes(), 0.0);
        do {
            const double before = ctx.current_time;
            ASSERT_EQ(engine.step(&elapsed), 0) << engine.last_error_message();
            const double dt = ctx.current_time - before;
            for (int n = 0; n < ctx.n_nodes(); ++n)
                if (ctx.nodes.type[n] == openswmm::NodeType::OUTFALL)
                    accepted_reverse[n] += ctx.nodes.outflow[n] * dt * 0.028316846592;
        } while (elapsed > 0.0);
        ASSERT_EQ(engine.end(), 0);
        double final = 0.0;
        for (double v : ctx.links.volume)
            final += v;
        EXPECT_NEAR(final - initial,
                    ctx.mass_balance.routing_external - ctx.mass_balance.routing_outflow, 1e-7)
            << mode;
        EXPECT_NEAR(ctx.mass_balance.routing_error(), 0.0, 1e-9) << mode;
        bool reversed = false;
        for (int n = 0; n < ctx.n_nodes(); ++n) {
            EXPECT_NEAR(ctx.outfall_exports.reverse_m3[n], accepted_reverse[n], 1e-9)
                << mode << " node " << n;
            reversed |=
                ctx.outfall_exports.water_m3[n] > 0.0 && ctx.outfall_exports.reverse_m3[n] > 0.0;
        }
        EXPECT_TRUE(reversed) << "fixture must exercise a reversing boundary: " << mode;
        ASSERT_EQ(engine.report(), 0);
    }
}

// ---------------------------------------------------------------------------
// Dry-bed dam break on a junction chain: FV is the engine's answer.
//
// The Ritter strip of tests/benchmarks/manufactured/dw-ritter-drybed-strip
// (50 conduits of 5 ft, 5 ft wide, a 1 ft reservoir held upstream of a dry
// bed), run through the whole engine. Dynamic wave reproduces SWMM 5.2.4 on it,
// lagging front and cell-to-cell oscillation included; the finite-volume
// routing follows the exact solution: front within 3 cells of the exact 0.01 ft
// depth contour and mean wet-depth error under 2 % of the reservoir depth.
//
// The dam is a sharp step: the conduit that starts at the dam is 0.1 ft long.
// A conduit starts at the mean of its end nodes' depths, so with every
// conduit 5 ft the first one below the dam started half full, 12.6 ft3 of
// water the Ritter problem does not have; the dam station then read 0.64 ft
// at 2 s and 0.51 ft at 8 s against 4/9 ft, an excess that grew with conduit
// length (0.73 ft at 2 s with 25 ft conduits) and not with cell size or
// order. With the sharp step it reads 0.546 ft at 2 s falling to 0.473 ft at
// 8 s, the first-order smearing of the sonic point.
// ---------------------------------------------------------------------------
TEST(FvEngine, RitterDryBedFrontOnAJunctionChain) {
    const int n = 50, k_dam = 25; // conduit C25 starts at the dam (J25)
    const double g = 32.2, h0 = 1.0, dx = 5.0, x_dam = 125.0, wet = 0.01, step = 0.1;
    const double c0 = std::sqrt(g * h0);
    std::vector<double> len(static_cast<std::size_t>(n), dx),
        x(static_cast<std::size_t>(n + 1), 0.0);
    len[k_dam] = step;
    for (int i = 0; i < n; ++i)
        x[static_cast<std::size_t>(i + 1)] =
            x[static_cast<std::size_t>(i)] + len[static_cast<std::size_t>(i)];
    const std::string base = outDir() + "/ritter_strip_fv";
    {
        std::ofstream os(base + ".inp");
        os << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING FV\nSTART_DATE 01/01/2026\n"
              "END_DATE 01/01/2026\nEND_TIME 00:00:08\nREPORT_STEP 0:00:01\nROUTING_STEP 0.5\n"
              "VARIABLE_STEP 0\nMIN_SURFAREA 0.01\nMIN_SLOPE 0\nTHREADS 1\n[JUNCTIONS]\n";
        for (int i = 1; i < n; ++i)
            os << "J" << i << " 0 100 " << (x[static_cast<std::size_t>(i)] <= x_dam ? h0 : 0.0)
               << " 0 0\n";
        os << "[OUTFALLS]\nUP 0 FIXED " << h0 << " NO\nDN 0 FREE NO\n[CONDUITS]\n";
        for (int i = 0; i < n; ++i)
            os << "C" << i << " " << (i == 0 ? "UP" : "J" + std::to_string(i)) << " "
               << (i == n - 1 ? "DN" : "J" + std::to_string(i + 1)) << " "
               << len[static_cast<std::size_t>(i)] << " 0.0001 0 0\n";
        os << "[XSECTIONS]\n";
        for (int i = 0; i < n; ++i)
            os << "C" << i << " RECT_OPEN 4 5 0 0 1\n";
    }
    openswmm::SWMMEngine engine;
    ASSERT_EQ(
        engine.open((base + ".inp").c_str(), (base + ".rpt").c_str(), (base + ".out").c_str()), 0);
    ASSERT_EQ(engine.initialize(), 0);
    ASSERT_EQ(engine.start(0), 0);
    auto& ctx = engine.context();
    std::vector<int> node(static_cast<std::size_t>(n + 1));
    for (int i = 0; i <= n; ++i) {
        node[static_cast<std::size_t>(i)] = ctx.node_names.find(i == 0   ? "UP"
                                                                : i == n ? "DN"
                                                                         : "J" + std::to_string(i));
        ASSERT_GE(node[static_cast<std::size_t>(i)], 0);
    }
    auto exact = [&](double xs, double t) {
        const double xi = xs - x_dam;
        if (xi <= -c0 * t)
            return h0;
        if (xi >= 2.0 * c0 * t)
            return 0.0;
        const double r = 2.0 * c0 - xi / t;
        return r * r / (9.0 * g);
    };
    std::ofstream csv(base + "_metrics.csv");
    csv << "t_s,front_ft,front_exact_ft,l1_depth_ft,dam_depth_ft\n";
    double elapsed = 0.0, next = 2.0;
    int checked = 0;
    do {
        ASSERT_EQ(engine.step(&elapsed), 0) << engine.last_error_message();
        const double t = ctx.current_time;
        if (t < next - 1e-6)
            continue;
        double front = 0.0, l1 = 0.0;
        int wet_nodes = 0;
        for (int i = 0; i <= n; ++i) {
            const double h = ctx.nodes.depth[node[static_cast<std::size_t>(i)]];
            const auto ui = static_cast<std::size_t>(i);
            if (h > wet)
                front = i < n ? 0.5 * (x[ui] + x[ui + 1]) : x[ui];
            const double want = exact(x[ui], t);
            if (want > wet) {
                l1 += std::fabs(h - want);
                ++wet_nodes;
            }
        }
        ASSERT_GT(wet_nodes, 0);
        l1 /= wet_nodes;
        const double front_exact = x_dam + (2.0 * c0 - 3.0 * std::sqrt(g * wet)) * t;
        const double dam = ctx.nodes.depth[node[k_dam]];
        csv << t << "," << front << "," << front_exact << "," << l1 << "," << dam << "\n";
        EXPECT_NEAR(front, front_exact, 3.0 * dx) << "front at " << t << " s";
        EXPECT_LT(l1, 0.02 * h0) << "mean wet-depth error at " << t << " s";
        EXPECT_NEAR(dam, 4.0 * h0 / 9.0, 0.12) << "dam-station depth at " << t << " s";
        ++checked;
        next += 2.0;
    } while (elapsed > 0.0);
    ASSERT_EQ(engine.end(), 0);
    EXPECT_EQ(checked, 4);
}

/**
 * @brief A conduit between two dry nodes starts dry, and the bed ahead of a dam break stays dry.
 *
 * Legacy initLinkDepths floors every dry conduit at FUDGE (1e-4 ft), which the
 * dynamic wave carries harmlessly. The finite-volume cells were seeded from that
 * depth, so every dry cell started with 1e-4 ft of water: on the SWASHES Ritter
 * deck every node ahead of the front read 3.048e-5 m out to the wall, and the
 * benchmark front landed 84 cells ahead (#226). Here 0.1 ft is held upstream of
 * a dry level bed; the front cannot travel past x = 30 ft in 1 s, so every
 * conduit and node from x = 50 ft on must read exactly zero, at the start and
 * after 1 s. Pre-fix they read 1e-4 ft.
 */
TEST(FvEngine, DryConduitsStartDryAheadOfADamBreak) {
    const int n = 20, wet_nodes = 6, first_dry_link = 10;
    const std::string base = outDir() + "/dry_seed_dam_break_fv";
    {
        std::ofstream os(base + ".inp");
        os << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING FV\nSTART_DATE 01/01/2026\n"
              "END_DATE 01/01/2026\nEND_TIME 00:00:01\nREPORT_STEP 0:00:01\nROUTING_STEP 0.1\n"
              "VARIABLE_STEP 0\nMIN_SURFAREA 0.01\nMIN_SLOPE 0\nTHREADS 1\n[JUNCTIONS]\n";
        for (int i = 0; i < n; ++i)
            os << "J" << i << " 0 10 " << (i < wet_nodes ? 0.1 : 0.0) << " 0 0\n";
        os << "[OUTFALLS]\nDN 0 FREE NO\n[CONDUITS]\n";
        for (int i = 0; i < n; ++i)
            os << "C" << i << " J" << i << " " << (i == n - 1 ? "DN" : "J" + std::to_string(i + 1))
               << " 5 0.0001 0 0\n";
        os << "[XSECTIONS]\n";
        for (int i = 0; i < n; ++i)
            os << "C" << i << " RECT_OPEN 1 5 0 0 1\n";
    }
    openswmm::SWMMEngine engine;
    ASSERT_EQ(
        engine.open((base + ".inp").c_str(), (base + ".rpt").c_str(), (base + ".out").c_str()), 0);
    ASSERT_EQ(engine.initialize(), 0);
    ASSERT_EQ(engine.start(0), 0);
    auto& ctx = engine.context();
    auto expectDryAhead = [&](const char* when) {
        for (int i = first_dry_link; i < n; ++i) {
            const int j = ctx.link_names.find("C" + std::to_string(i));
            ASSERT_GE(j, 0);
            EXPECT_EQ(ctx.links.depth[static_cast<std::size_t>(j)], 0.0) << "C" << i << " " << when;
            EXPECT_EQ(ctx.links.volume[static_cast<std::size_t>(j)], 0.0)
                << "C" << i << " " << when;
            if (i == first_dry_link)
                continue;
            const int nd = ctx.node_names.find("J" + std::to_string(i));
            ASSERT_GE(nd, 0);
            EXPECT_EQ(ctx.nodes.depth[static_cast<std::size_t>(nd)], 0.0)
                << "J" << i << " " << when;
        }
    };
    expectDryAhead("at the start");
    double elapsed = 0.0;
    do {
        ASSERT_EQ(engine.step(&elapsed), 0) << engine.last_error_message();
    } while (elapsed > 0.0);
    expectDryAhead("after 1 s");
    // The dam break itself ran: water left the reservoir.
    const int dam = ctx.node_names.find("J" + std::to_string(wet_nodes));
    ASSERT_GE(dam, 0);
    EXPECT_GT(ctx.nodes.depth[static_cast<std::size_t>(dam)], 0.01);
    ASSERT_EQ(engine.end(), 0);
}

namespace {

/**
 * @brief Run a deck from the fv_order2 data folder through swmm_engine_run.
 *
 * The deck is copied into the test output folder first so its report and binary output land
 * there. A run that stops (ERROR 14, a diverged FV step) fails runModel's return-code check.
 *
 * @param[in] deck File name under tests/unit/engine/data/fv_order2.
 * @param[in] tag Output basename under the test output folder.
 * @return Parsed report of the run.
 */
RunResult runOrder2Deck(const std::string& deck, const std::string& tag) {
    const std::string src = std::string(OPENSWMM_FV_UNIT_DATA_DIR) + "/fv_order2/" + deck;
    const std::string inp = outDir() + "/" + tag + ".inp";
    {
        std::ifstream is(src, std::ios::binary);
        std::ofstream os(inp, std::ios::binary);
        os << is.rdbuf();
    }
    return runModel(inp);
}

std::string fileBytes(const std::string& path) {
    std::ifstream is(path, std::ios::binary);
    std::ostringstream ss;
    ss << is.rdbuf();
    return ss.str();
}

} // namespace

/**
 * @brief The SWASHES Thacker bowl runs to its end at FV_ORDER 2 on a one-cell-per-conduit chain.
 *
 * 200 conduits of 2 cm over a parabolic bed, a planar surface at rest, 10 s. When ordinary
 * junctions ended the reconstruction no cell had a stencil; kept on the second-order face path
 * with zeroed slopes, the thin film beside the moving front took a bed source its faces did not
 * balance and the run stopped with ERROR 14 at step 145, -1409 ft/s in C0174 (#229). Cells
 * without a stencil, those beside a dry one among them, are first order, and the run completes.
 */
TEST(FvEngine, Order2ThackerBowlRunsToTheEnd) {
    const RunResult r = runOrder2Deck("thacker_planar_1d_order2.inp", "order2_thacker");
    ASSERT_TRUE(r.parsed) << "the run did not reach its report";
    EXPECT_LT(std::fabs(r.continuity_pct), 0.5)
        << "flow routing continuity " << r.continuity_pct << " %";
}

/**
 * @brief FV_ORDER 2 sharpens the transcritical bump at one cell per conduit.
 *
 * 25 conduits of 1 m joined by ordinary junctions. These junctions ended the reconstruction until
 * 2026-12-24, so no cell had a stencil and order 2 was order 1 bit for bit; before #229 it was
 * worse than order 1 (l1 17.8 % against 5.2 %). Now a plain junction between like conduits is
 * crossed, and the upstream level the crest controls must come out closer to the exact one: total head
 * E = z + h + q^2 / (2 g h^2) over a bed 0.2 m high with q = 1.53 m2/s.
 */
TEST(FvEngine, Order2SharpensTheBumpAtOneCellPerConduit) {
    const double q = 1.53, grav = 9.81;
    const double hc = std::cbrt(q * q / grav), head = 0.2 + 1.5 * hc;
    double h = head;
    for (int i = 0; i < 100; ++i)
        h = head - q * q / (2.0 * grav * h * h);
    auto upstreamError = [&](const char* deck, const char* tag) {
        const std::string inp = outDir() + "/" + tag + ".inp";
        EXPECT_TRUE(runOrder2Deck(deck, tag).parsed);
        openswmm::SWMMEngine engine;
        EXPECT_EQ(engine.open(inp.c_str(), (outDir() + "/" + tag + "_s.rpt").c_str(),
                              (outDir() + "/" + tag + "_s.out").c_str()),
                  0);
        EXPECT_EQ(engine.initialize(), 0);
        EXPECT_EQ(engine.start(0), 0);
        double elapsed = 0.0;
        do {
            EXPECT_EQ(engine.step(&elapsed), 0);
        } while (elapsed > 0.0);
        const int n = engine.context().node_names.find("N0004");
        const double d = engine.context().nodes.depth[static_cast<std::size_t>(n)] * 0.3048;
        EXPECT_EQ(engine.end(), 0);
        return std::fabs(d - h);
    };
    const double e1 = upstreamError("bump_transcritical_order1.inp", "order2_bump_o1");
    const double e2 = upstreamError("bump_transcritical_order2.inp", "order2_bump_o2");
    EXPECT_LT(e2, 0.5 * e1) << "order 1 " << e1 << " m, order 2 " << e2 << " m";
}

/**
 * @brief FV_ORDER 2 brings RK2 unless the model names an integrator, in either line order.
 *
 * The saved model names the integrator only when the model did, so that a model saved at order 1 and
 * switched to order 2 later still gets RK2.
 */
TEST(FvEngine, Order2DefaultsToRk2UnlessTheModelNamesAnIntegrator) {
    using openswmm::fv::TimeIntegration;
    openswmm::fv::FvOptions a;
    EXPECT_EQ(a.time_integration, TimeIntegration::EULER);
    a.setOrder(2);
    EXPECT_EQ(a.time_integration, TimeIntegration::RK2);
    a.setOrder(1);
    EXPECT_EQ(a.time_integration, TimeIntegration::EULER);

    auto rows = [](const openswmm::fv::FvOptions& fv) {
        openswmm::SimulationOptions o;
        o.fv = fv;
        std::string s;
        for (const auto& [key, value] : openswmm::fvOptionRows(o))
            if (key == "FV_TIME_INTEGRATION")
                s = value;
        return s;
    };
    EXPECT_EQ(rows(a), "") << "a default was saved as a choice";
    a.setOrder(2);
    EXPECT_EQ(rows(a), "");

    openswmm::fv::FvOptions before, after;
    before.setTimeIntegration(TimeIntegration::EULER);
    before.setOrder(2);
    after.setOrder(2);
    after.setTimeIntegration(TimeIntegration::EULER);
    for (const auto& o : {before, after}) {
        EXPECT_EQ(o.time_integration, TimeIntegration::EULER);
        EXPECT_EQ(rows(o), "EULER");
    }
}

/**
 * @brief A frictionless lake over a submerged bump stays at rest at FV_ORDER 2.
 *
 * The SWASHES submersed lake, 25 conduits of 1 m with four cells each, 0.5 m deep, for ten minutes. The
 * depths are given to six decimals, so the water starts with a small slosh. Under forward Euler
 * second order fed it until the flow reached 0.1 m3/s; it must die away.
 */
TEST(FvEngine, Order2LakeAtRestSettles) {
    const std::string base = outDir() + "/order2_lake_at_rest";
    const int n = 25;
    {
        std::ofstream os(base + ".inp");
        auto z = [](int i) { return std::max(0.0, 0.2 - 0.05 * (i - 10) * (i - 10)); };
        os << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING FV\nSTART_DATE 01/01/2026\nSTART_TIME 00:00:00\n"
              "END_DATE 01/01/2026\nEND_TIME 00:10:00\nREPORT_STEP 00:01:00\nROUTING_STEP 0.05\n"
              "VARIABLE_STEP 0\nMIN_SURFAREA 0.01\nMIN_SLOPE 0\nFV_MIN_CELLS 4\nFV_ORDER 2\n"
              "[JUNCTIONS]\n";
        for (int i = 0; i < n; ++i)
            os << "N" << i << " " << z(i) << " 2 " << 0.5 - z(i) << " 0 0\n";
        os << "[OUTFALLS]\nN" << n << " 0 FIXED 0.5 NO\n[CONDUITS]\n";
        for (int i = 0; i < n; ++i)
            os << "C" << i << " N" << i << " N" << i + 1 << " 1 1e-8 0 0 0 0\n";
        os << "[XSECTIONS]\n";
        for (int i = 0; i < n; ++i)
            os << "C" << i << " RECT_OPEN 2 1 0 0 1\n";
    }
    openswmm::SWMMEngine engine;
    ASSERT_EQ(
        engine.open((base + ".inp").c_str(), (base + ".rpt").c_str(), (base + ".out").c_str()), 0);
    ASSERT_EQ(engine.initialize(), 0);
    ASSERT_EQ(engine.start(0), 0);
    double elapsed = 0.0;
    do {
        ASSERT_EQ(engine.step(&elapsed), 0) << engine.last_error_message();
    } while (elapsed > 0.0);
    double q = 0.0;
    for (double v : engine.context().links.flow)
        q = std::max(q, std::fabs(v) * 0.0283168);
    EXPECT_LT(q, 0.01) << "the lake is moving at " << q << " m3/s after ten minutes";
    ASSERT_EQ(engine.end(), 0);
}

/**
 * @brief Second order does not see how a channel is cut into conduits.
 *
 * One 600 ft channel over a bump, filling from dry for ten minutes at FV_ORDER 2 with two cells per
 * conduit, cut by ordinary junctions, by virtual junctions, and by either with every other
 * conduit, or all of them, drawn against the flow. A plain junction between like conduits is an interface and
 * a virtual one is an interior face, so the conduits must carry the same water. The reconstruction
 * stopped at ordinary junctions, and took its slopes with the wrong sign in a chain walked
 * from its downstream end or crossing a reversed conduit (2026-12-24).
 */
TEST(FvEngine, Order2IsTheSameHoweverTheChannelIsCut) {
    const int n = 12;
    auto run = [&](bool vj, int reversed,
                   const std::string& tag) { // reversed: 0 none, 1 odd, 2 all
        const std::string inp = outDir() + "/" + tag + ".inp";
        {
            std::ofstream os(inp);
            auto z = [](double x) {
                return 5.0 - 0.004 * x + std::exp(-std::pow((x - 300.0) / 60.0, 2));
            };
            os << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING FV\nSTART_DATE 01/01/2026\n"
                  "START_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 00:10:00\n"
                  "REPORT_STEP 00:01:00\nROUTING_STEP 0.5\nVARIABLE_STEP 0\nFV_MIN_CELLS 2\n"
                  "FV_ORDER 2\n[JUNCTIONS]\n";
            os.precision(12);
            for (int i = 0; i < n; ++i)
                if (i == 0 || !vj)
                    os << "N" << i << " " << z(50.0 * i) << " 20 0 0 0\n";
            if (vj) {
                os << "[VIRTUAL_JUNCTIONS]\n";
                for (int i = 1; i < n; ++i)
                    os << "N" << i << " " << z(50.0 * i) << "\n";
            }
            os << "[OUTFALLS]\nN" << n << " " << z(50.0 * n) << " FREE NO\n[CONDUITS]\n";
            for (int i = 0; i < n; ++i) {
                const bool r = reversed == 2 || (reversed == 1 && i % 2 == 1);
                os << "C" << i << " N" << (r ? i + 1 : i) << " N" << (r ? i : i + 1)
                   << " 50 0.02 0 0 0 0\n";
            }
            os << "[XSECTIONS]\n";
            for (int i = 0; i < n; ++i)
                os << "C" << i << " RECT_OPEN 20 10 0 0 1\n";
            os << "[INFLOWS]\nN0 FLOW \"\" FLOW 1 1 60\n[REPORT]\nLINKS ALL\n";
        }
        openswmm::SWMMEngine engine;
        EXPECT_EQ(engine.open(inp.c_str(), (outDir() + "/" + tag + ".rpt").c_str(),
                              (outDir() + "/" + tag + ".out").c_str()),
                  0);
        EXPECT_EQ(engine.initialize(), 0);
        EXPECT_EQ(engine.start(0), 0);
        double elapsed = 0.0;
        do {
            EXPECT_EQ(engine.step(&elapsed), 0);
        } while (elapsed > 0.0);
        std::vector<double> v;
        for (int i = 0; i < n; ++i) {
            const int l = engine.context().link_names.find("C" + std::to_string(i));
            v.push_back(engine.context().links.volume[static_cast<std::size_t>(l)]);
        }
        EXPECT_EQ(engine.end(), 0);
        return v;
    };
    const std::vector<double> ref = run(true, 0, "order2_cut_vj");
    ASSERT_GT(ref[0], 100.0) << "the channel did not fill";
    struct Case {
        bool vj;
        int reversed;
        const char* tag;
    };
    for (const Case& c :
         {Case{false, 0, "order2_cut_ordinary"}, Case{false, 1, "order2_cut_ordinary_odd"},
          Case{false, 2, "order2_cut_ordinary_all"}, Case{true, 1, "order2_cut_vj_odd"},
          Case{true, 2, "order2_cut_vj_all"}}) {
        const std::vector<double> v = run(c.vj, c.reversed, c.tag);
        for (int i = 0; i < n; ++i)
            EXPECT_NEAR(v[static_cast<std::size_t>(i)] / ref[static_cast<std::size_t>(i)], 1.0,
                        1e-4)
                << c.tag << ", conduit " << i;
    }
}

/**
 * @brief A pressurized column behind a sealed dead end starts, and stays, at rest.
 *
 * Router::initFv seeded every conduit from links.depth, which legacy
 * initLinkDepths clamps to the full depth. The dynamic wave is served by
 * that (its nodes carry the pressure); the finite-volume cells carry it
 * themselves, so a conduit between two pressurized nodes was seeded at the
 * crown while its nodes stood on the slot line. On the mixed-flow study's
 * Soares water-hammer deck the first node solve then walked the sealed dead
 * end 148 ft down to its crown-seeded cells, and a reservoir at 148 ft drove
 * a 90 m water hammer through a column in which nothing should have moved.
 * This gate is that deck with the flow removed: 148 ft of head at both ends,
 * no discharge, one second. Pre-fix the dead end reads 1.0 ft after the first
 * step and the conduit carries 0.1 cfs; fixed, both stay at zero change.
 */
TEST(FvEngine, PressurizedDeadEndSeedsAtRest) {
    const std::string inp = outDir() + "/dead_end_at_rest.inp";
    {
        std::ofstream os(inp);
        os << "[OPTIONS]\n"
              "FLOW_UNITS           CFS\n"
              "FLOW_ROUTING         FV\n"
              "START_DATE           01/01/2026\n"
              "START_TIME           00:00:00\n"
              "END_DATE             01/01/2026\n"
              "END_TIME             00:00:01\n"
              "REPORT_STEP          0:00:00.01\n"
              "ROUTING_STEP         0.002\n"
              "FV_CELL_LENGTH       5.0\n"
              "FV_MIN_CELLS         4\n"
              "FV_SLOT_CELERITY     1000\n"
              "REPORT_SIGNED_HEADS  YES\n"
              "\n[STORAGE]\n;;Name Elev MaxDepth InitDepth Shape      A1 A2 A0\n"
              "RES    0.0  300.0    148.0     FUNCTIONAL 0  0  100000\n"
              "\n[JUNCTIONS]\n;;Name Elev MaxDepth InitDepth SurDepth\n"
              "JV     0.0  1.0      148.0     500\n"
              "\n[OUTFALLS]\n;;Name Elev Type Gated\nOUT    0.0  FREE NO\n"
              "\n[WEIRS]\n;;Name From To  Type       CrestHt Cd\n"
              "OVF    RES  OUT TRANSVERSE 299.0   3.33\n"
              "\n[CONDUITS]\n;;Name From To Length N     Z1 Z2 Q0\n"
              "P1     RES  JV 50.0   0.012 0  0  0\n"
              "\n[XSECTIONS]\n;;Link Shape     G1   G2  G3 G4 Barrels\n"
              "P1     CIRCULAR  1.0  0   0  0  1\n"
              "OVF    RECT_OPEN 10.0 1.0 0  0\n";
    }
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), (outDir() + "/dead_end_at_rest.rpt").c_str(),
                               (outDir() + "/dead_end_at_rest.out").c_str(), nullptr),
              0)
        << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_initialize(e), 0) << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_start(e, 1), 0) << swmm_get_last_error_msg(e);
    const int jv = swmm_node_index(e, "JV");
    const int p1 = swmm_link_index(e, "P1");
    ASSERT_GE(jv, 0);
    ASSERT_GE(p1, 0);
    double worst_head = 0.0, worst_flow = 0.0, elapsed = 0.0;
    int steps = 0;
    do {
        ASSERT_EQ(swmm_engine_step(e, &elapsed), 0) << swmm_get_last_error_msg(e);
        double head = 0.0, flow = 0.0;
        ASSERT_EQ(swmm_node_get_head(e, jv, &head), 0);
        ASSERT_EQ(swmm_link_get_flow(e, p1, &flow), 0);
        worst_head = std::max(worst_head, std::fabs(head - 148.0));
        worst_flow = std::max(worst_flow, std::fabs(flow));
        ++steps;
    } while (elapsed > 0.0 && steps < 100000);
    swmm_engine_end(e);
    swmm_engine_destroy(e);
    EXPECT_GT(steps, 100);
    // Pre-fix: worst_head 147.0 ft (the dead end at its crown), worst_flow ~0.1 cfs.
    EXPECT_LT(worst_head, 0.01) << "the sealed dead end left its 148 ft resting head";
    EXPECT_LT(worst_flow, 1e-6) << "a column at rest moved";
}

/**
 * @brief A report instant that the routing clock has left behind reports a state the step held.
 *
 * One report is emitted per routing step, so a REPORT_STEP shorter than the
 * ROUTING_STEP leaves the report grid behind the routing clock and the legacy
 * interpolation weight f = (report - old) / (new - old) goes negative: on the
 * mixed-flow study's water-hammer deck f reached -20 and the binary output
 * carried 770 m of head where the solution peaked at 99.5 m. A deck written that
 * way is refused at initialization (ERROR 195, legacy parity), but a report step
 * lowered through the API after initialization still puts the grid behind, so
 * the weight is clamped to [0, 1] and every reported value lies between the
 * step's start and end states. This gate is that deck in feet: a 148 ft column
 * carrying 0.33 cfs stopped against a sealed dead end (Joukowsky rise
 * aV/g = 52 ft), written with equal steps and switched to two reports per
 * routing step after initialize(); the Node Depth Summary's reported maximum
 * must not exceed the routing-step maximum the same summary prints.
 */
TEST(FvEngine, LaggingReportsStayWithinTheRoutingStep) {
    const std::string base = outDir() + "/lagging_reports";
    {
        std::ofstream os(base + ".inp");
        os << "[OPTIONS]\n"
              "FLOW_UNITS           CFS\n"
              "FLOW_ROUTING         FV\n"
              "START_DATE           01/01/2026\n"
              "START_TIME           00:00:00\n"
              "END_DATE             01/01/2026\n"
              "END_TIME             00:00:01\n"
              "REPORT_STEP          0:00:00.002\n"
              "ROUTING_STEP         0.002\n"
              "VARIABLE_STEP        0\n"
              "FV_CELL_LENGTH       5.0\n"
              "FV_MIN_CELLS         4\n"
              "FV_CFL               0.9\n"
              "FV_SLOT_CELERITY     4000\n"
              "FV_PRESSURE_CLOSURE  TPA\n"
              "REPORT_SIGNED_HEADS  YES\n"
              "\n[STORAGE]\n;;Name Elev MaxDepth InitDepth Shape      A1 A2 A0\n"
              "RES    0.0  300.0    148.8     FUNCTIONAL 0  0  100000\n"
              "\n[JUNCTIONS]\n;;Name Elev MaxDepth InitDepth SurDepth\n"
              "JV     0.0  1.0      148.0     1000\n"
              "\n[OUTFALLS]\n;;Name Elev Type Gated\nOUT    0.0  FREE NO\n"
              "\n[WEIRS]\n;;Name From To  Type       CrestHt Cd\n"
              "OVF    RES  OUT TRANSVERSE 299.0   3.33\n"
              "\n[CONDUITS]\n;;Name From To Length N     Z1 Z2 Q0\n"
              "P1     RES  JV 50.0   0.012 0  0  0.33\n"
              "\n[XSECTIONS]\n;;Link Shape     G1   G2  G3 G4 Barrels\n"
              "P1     CIRCULAR  1.0  0   0  0  1\n"
              "OVF    RECT_OPEN 10.0 1.0 0  0\n"
              "\n[REPORT]\nNODES ALL\nLINKS ALL\n";
    }
    {
        openswmm::SWMMEngine engine;
        ASSERT_EQ(
            engine.open((base + ".inp").c_str(), (base + ".rpt").c_str(), (base + ".out").c_str()),
            0);
        ASSERT_EQ(engine.initialize(), 0);
        engine.context().options.report_step = 0.001; // two reports per routing step
        ASSERT_EQ(engine.start(1), 0);
        double elapsed = 0.0;
        do {
            ASSERT_EQ(engine.step(&elapsed), 0);
        } while (elapsed > 0.0);
        ASSERT_EQ(engine.end(), 0);
        ASSERT_EQ(engine.report(), 0);
    }
    // Node Depth Summary row: name type avg max maxHGL day time reportedMax
    std::ifstream in(base + ".rpt");
    std::string line;
    double max_depth = -1.0, reported_max = -1.0;
    bool in_summary = false;
    while (std::getline(in, line)) {
        if (line.find("Node Depth Summary") != std::string::npos)
            in_summary = true;
        if (!in_summary)
            continue;
        std::istringstream ls(line);
        std::string name, type;
        ls >> name >> type;
        if (name != "JV")
            continue;
        std::vector<double> v;
        double x = 0.0;
        std::string tok;
        while (ls >> tok) {
            try {
                x = std::stod(tok);
                v.push_back(x);
            } catch (...) {
            }
        }
        // avg, max, maxHGL, day, (time parsed as a number fails), reportedMax
        ASSERT_GE(v.size(), 5u) << line;
        max_depth = v[1];
        reported_max = v.back();
        break;
    }
    ASSERT_GT(max_depth, 190.0) << "the water hammer did not form (148 ft + aV/g = 200 ft)";
    EXPECT_LE(reported_max, max_depth * 1.001 + 0.01)
        << "a lagging report extrapolated past the step: reported " << reported_max
        << " ft against a routing-step maximum of " << max_depth << " ft";
}

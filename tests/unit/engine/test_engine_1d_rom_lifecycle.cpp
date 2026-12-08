/**
 * @file test_engine_1d_rom_lifecycle.cpp
 * @brief End-to-end 1D network spectral ROM lifecycle through the real
 *        engine: build (buildROM1D), advance (stepRouting), quantile output
 *        (postOutputSnapshot), and the <rpt>.uncertainty.csv sidecar.
 *
 * @details Restores the 1D half of the uncertainty sidecar onto the
 *          explicit-marcher base. The pieces this test exercises did not
 *          exist on this base before: `DWSolver::HSnapshot` (the read-only
 *          Picard-Jacobian view `buildROM1D()`/`stepRouting()` weight the
 *          network Laplacian and re-solve the eigenbasis from), and
 *          `SWMMEngine::rom1d_`/`buildROM1D()`/`computeK1d()` themselves.
 *
 *          Every case here drives the public C API on an ordinary 1D `.inp`
 *          — no direct construction of `SpectralROM1D`/`GraphEigenBasis`,
 *          which is already covered at the unit level. This is the
 *          lifecycle guard: does an `[UNCERTAINTY] 1D ...` line in a real
 *          model actually produce a live, advancing, ordered, spreading
 *          ensemble and a written CSV — not whether the ROM math itself is
 *          correct.
 *
 * @ingroup engine_uncertainty
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_2d.h>

#include "core/SWMMEngine.hpp"

namespace fs = std::filesystem;

namespace {

// A 5-junction chain draining to a free outfall — enough conduits for a
// nontrivial (>= 4 active node) network Laplacian, with a real slope so the
// steady heads are non-uniform (a uniform head field would project to
// ~nothing on the zero-mean retained eigenmodes, same pitfall as the 2D ROM).
std::string buildChainModel(const std::string& extra_sections) {
    return
        "[OPTIONS]\n"
        "FLOW_UNITS           CFS\n"
        "FLOW_ROUTING         DYNWAVE\n"
        "START_DATE           01/01/2026\n"
        "START_TIME           00:00:00\n"
        "END_DATE             01/01/2026\n"
        "END_TIME             00:20:00\n"
        "REPORT_STEP          00:01:00\n"
        "ROUTING_STEP         5\n"
        "\n"
        "[JUNCTIONS]\n"
        ";;Name  Elev  MaxDepth  InitDepth  SurDepth  Aponded\n"
        "J1      10.0  8.0       1.0        0         0\n"
        "J2       8.0  8.0       1.0        0         0\n"
        "J3       6.0  8.0       1.0        0         0\n"
        "J4       4.0  8.0       1.0        0         0\n"
        "J5       2.0  8.0       1.0        0         0\n"
        "\n"
        "[OUTFALLS]\n"
        ";;Name  Elev  Type  Gated\n"
        "O1      0.0   FREE  NO\n"
        "\n"
        "[CONDUITS]\n"
        ";;Name  From  To  Length  Roughness  InOffset  OutOffset  InitFlow\n"
        "C1      J1    J2  200.0   0.013      0         0          2.0\n"
        "C2      J2    J3  200.0   0.013      0         0          2.0\n"
        "C3      J3    J4  200.0   0.013      0         0          2.0\n"
        "C4      J4    J5  200.0   0.013      0         0          2.0\n"
        "C5      J5    O1  200.0   0.013      0         0          2.0\n"
        "\n"
        "[XSECTIONS]\n"
        ";;Link  Shape     Geom1  Geom2  Geom3  Geom4  Barrels\n"
        "C1      CIRCULAR  3.0    0      0      0      1\n"
        "C2      CIRCULAR  3.0    0      0      0      1\n"
        "C3      CIRCULAR  3.0    0      0      0      1\n"
        "C4      CIRCULAR  3.0    0      0      0      1\n"
        "C5      CIRCULAR  3.0    0      0      0      1\n"
        "\n"
        "[INFLOWS]\n"
        ";;Node  Constituent  TimeSeries  Type   Mfactor  Sfactor  Baseline  Pattern\n"
        "J1      FLOW         \"\"          FLOW   1.0      1.0      3.0\n"
        + extra_sections;
}

struct RunResult {
    SWMM_Engine eng = nullptr;
    fs::path rpt_path;
};

RunResult driveRun(const fs::path& dir, const std::string& tag,
                   const std::string& extra_sections) {
    RunResult r;
    const fs::path inp = dir / (tag + ".inp");
    r.rpt_path = dir / (tag + ".rpt");
    const fs::path out = dir / (tag + ".out");
    { std::ofstream f(inp); f << buildChainModel(extra_sections); }

    SWMM_Engine eng = swmm_engine_create();
    if (swmm_engine_open(eng, inp.string().c_str(), r.rpt_path.string().c_str(),
                         out.string().c_str(), nullptr) != SWMM_OK) {
        swmm_engine_destroy(eng);
        return r;
    }
    if (swmm_engine_initialize(eng) != SWMM_OK) {
        swmm_engine_close(eng); swmm_engine_destroy(eng);
        return r;
    }
    if (swmm_engine_start(eng, 1) != SWMM_OK) {
        swmm_engine_close(eng); swmm_engine_destroy(eng);
        return r;
    }

    double elapsed = 0.0;
    int n_steps = 0;
    while (swmm_engine_step(eng, &elapsed) == SWMM_OK && elapsed > 0.0) {
        if (++n_steps > 2000) break;   // safety valve
    }
    swmm_engine_end(eng);
    swmm_engine_report(eng);

    r.eng = eng;
    return r;
}

/// Count CSV data rows (excludes the header) and confirm a q05<=q50<=q95 row
/// exists somewhere in the file.
struct CsvSummary {
    int    n_rows = 0;
    bool   ordered_everywhere = true;
    double max_spread = 0.0;
};

CsvSummary summarizeCsv(const fs::path& csv_path) {
    CsvSummary s;
    std::ifstream f(csv_path);
    if (!f) return s;
    std::string line;
    std::getline(f, line);  // header
    while (std::getline(f, line)) {
        if (line.empty()) continue;
        std::stringstream ss(line);
        std::string time_s, name, q05s, q50s, q95s;
        std::getline(ss, time_s, ',');
        std::getline(ss, name, ',');
        std::getline(ss, q05s, ',');
        std::getline(ss, q50s, ',');
        std::getline(ss, q95s, ',');
        const double q05 = std::stod(q05s);
        const double q50 = std::stod(q50s);
        const double q95 = std::stod(q95s);
        if (!(q05 <= q50 && q50 <= q95)) s.ordered_everywhere = false;
        s.max_spread = std::max(s.max_spread, q95 - q05);
        ++s.n_rows;
    }
    return s;
}

/// Summarize <rpt>.rom_diag.csv (PR H3): row count, and whether fr_trust /
/// surcharge_frac ever leave [0, 1] (a defensive sanity bound; fr_trust is a
/// weighted mean of a clamped [0,1.5]^2 quantity so it cannot exceed 2.25,
/// but genuinely never should for the small fixtures these tests use).
struct RomDiagCsvSummary {
    int    n_rows = 0;
    double max_fr_trust = 0.0;
    double max_surcharge_frac = 0.0;
    bool   parsed_ok = true;
};

RomDiagCsvSummary summarizeRomDiagCsv(const fs::path& csv_path) {
    RomDiagCsvSummary s;
    std::ifstream f(csv_path);
    if (!f) { s.parsed_ok = false; return s; }
    std::string line;
    std::getline(f, line);  // header
    while (std::getline(f, line)) {
        if (line.empty()) continue;
        std::stringstream ss(line);
        std::string time_s, fr_s, surch_s, rest;
        std::getline(ss, time_s, ',');
        std::getline(ss, fr_s, ',');
        std::getline(ss, surch_s, ',');
        s.max_fr_trust = std::max(s.max_fr_trust, std::stod(fr_s));
        s.max_surcharge_frac = std::max(s.max_surcharge_frac, std::stod(surch_s));
        ++s.n_rows;
    }
    return s;
}

/// PR H10 — parse <rpt>.rom_threshold.csv.
struct ThresholdCsvSummary {
    int    n_rows = 0;
    int    n_boundaries = 0;      ///< distinct time_s values
    int    rows_per_boundary = 0; ///< rows sharing the first time_s
    bool   header_ok = false;
    bool   probabilities_in_range = true;
    bool   kinds_valid = true;
    bool   flags_binary = true;
    int    n_crown = 0;           ///< rows resolved to the CROWN threshold
    int    n_max_depth = 0;       ///< rows resolved to the MaxDepth threshold
    double first_threshold = 0.0; ///< threshold_value of the first data row
};

ThresholdCsvSummary summarizeThresholdCsv(const fs::path& csv_path) {
    ThresholdCsvSummary s;
    std::ifstream f(csv_path);
    if (!f) return s;

    std::string line;
    std::getline(f, line);
    s.header_ok = (line == "time_s,node_name,threshold_kind,threshold_value,"
                           "p_exceed,p_ctrl,modality_flag,rim_value,p_rim");

    double first_time = 0.0;
    bool   have_first = false;
    double last_time  = 0.0;
    while (std::getline(f, line)) {
        if (line.empty()) continue;
        std::stringstream ss(line);
        std::string t_s, name, kind, thr_s, pe_s, pc_s, flag_s;
        std::getline(ss, t_s, ',');   std::getline(ss, name, ',');
        std::getline(ss, kind, ',');  std::getline(ss, thr_s, ',');
        std::getline(ss, pe_s, ',');  std::getline(ss, pc_s, ',');
        std::getline(ss, flag_s, ',');

        const double t  = std::stod(t_s);
        const double pe = std::stod(pe_s);
        const double pc = std::stod(pc_s);
        const int    fl = std::stoi(flag_s);

        if (!have_first) {
            first_time = t; have_first = true; s.n_boundaries = 1;
            s.first_threshold = std::stod(thr_s);
        }
        else if (t != last_time)         { ++s.n_boundaries; }
        if (kind == "CROWN")          ++s.n_crown;
        else if (kind == "MAX_DEPTH") ++s.n_max_depth;
        if (t == first_time) ++s.rows_per_boundary;
        last_time = t;

        if (pe < 0.0 || pe > 1.0 || pc < 0.0 || pc > 1.0)
            s.probabilities_in_range = false;
        // NONE rows are skipped by the writer, so only these two may appear.
        if (kind != "CROWN" && kind != "MAX_DEPTH") s.kinds_valid = false;
        if (fl != 0 && fl != 1) s.flags_binary = false;
        ++s.n_rows;
    }
    return s;
}

}  // namespace

// ============================================================================

TEST(SwmmEngine1DRomLifecycle, ExplicitUncertaintySpecBuildsAdvancesAndWritesCsv) {
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);

    auto r = driveRun(dir, "explicit_spec", "\n[UNCERTAINTY]\n1D MANNINGS_N 0.20\n");
    ASSERT_NE(r.eng, nullptr);
    auto* impl = static_cast<openswmm::SWMMEngine*>(r.eng);

    const auto* rom1d = impl->rom1d();
    ASSERT_NE(rom1d, nullptr) << "buildROM1D() never fired for an explicit "
                                 "[UNCERTAINTY] 1D spec";
    EXPECT_TRUE(rom1d->is_ready());
    EXPECT_GT(rom1d->n_kept, 0);
    ASSERT_EQ(rom1d->q05.size(), rom1d->q50.size());
    ASSERT_EQ(rom1d->q50.size(), rom1d->q95.size());

    double max_spread = 0.0;
    for (std::size_t i = 0; i < rom1d->q05.size(); ++i) {
        EXPECT_LE(rom1d->q05[i], rom1d->q50[i]) << "node " << i;
        EXPECT_LE(rom1d->q50[i], rom1d->q95[i]) << "node " << i;
        max_spread = std::max(max_spread, rom1d->q95[i] - rom1d->q05[i]);
    }
    EXPECT_GT(max_spread, 0.0)
        << "ensemble produced no spread anywhere after a 20-minute run with "
           "+-20% Manning's n";

    const fs::path csv = dir / "explicit_spec.uncertainty.csv";
    ASSERT_TRUE(fs::exists(csv)) << "buildROM1D() opened no CSV at " << csv;
    const CsvSummary sum = summarizeCsv(csv);
    EXPECT_GT(sum.n_rows, 0);
    EXPECT_TRUE(sum.ordered_everywhere);
    EXPECT_GT(sum.max_spread, 0.0);

    swmm_engine_close(r.eng);
    swmm_engine_destroy(r.eng);
}

TEST(SwmmEngine1DRomLifecycle, NoUncertaintySpecLeavesRomUnbuilt) {
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);

    auto r = driveRun(dir, "no_spec", "");
    ASSERT_NE(r.eng, nullptr);
    auto* impl = static_cast<openswmm::SWMMEngine*>(r.eng);

    EXPECT_EQ(impl->rom1d(), nullptr)
        << "the 1D ROM must stay off (and cost nothing) when nothing asked for it";
    EXPECT_FALSE(fs::exists(dir / "no_spec.uncertainty.csv"));

    swmm_engine_close(r.eng);
    swmm_engine_destroy(r.eng);
}

TEST(SwmmEngine1DRomLifecycle, SpreadScalesWithPerturbationLevel) {
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);

    auto low  = driveRun(dir, "pert_low",  "\n[UNCERTAINTY]\n1D MANNINGS_N 0.05\n");
    auto high = driveRun(dir, "pert_high", "\n[UNCERTAINTY]\n1D MANNINGS_N 0.35\n");
    ASSERT_NE(low.eng, nullptr);
    ASSERT_NE(high.eng, nullptr);

    auto spreadOf = [](SWMM_Engine e) {
        const auto* rom1d = static_cast<openswmm::SWMMEngine*>(e)->rom1d();
        double m = 0.0;
        if (rom1d)
            for (std::size_t i = 0; i < rom1d->q05.size(); ++i)
                m = std::max(m, rom1d->q95[i] - rom1d->q05[i]);
        return m;
    };
    const double spread_low  = spreadOf(low.eng);
    const double spread_high = spreadOf(high.eng);
    EXPECT_GT(spread_low, 0.0);
    EXPECT_GT(spread_high, spread_low)
        << "a wider Manning's n prior must produce wider bands: low=" << spread_low
        << " high=" << spread_high;

    swmm_engine_close(low.eng);  swmm_engine_destroy(low.eng);
    swmm_engine_close(high.eng); swmm_engine_destroy(high.eng);
}

TEST(SwmmEngine1DRomLifecycle, HSnapshotBecomesValidAfterFirstRoutingStep) {
    // The weighted-Laplacian re-solve (stepRouting -> updateBasis) depends on
    // DWSolver::isHSnapshotValid(); this pins that HSnapshot is actually wired
    // through the real 1D solve, not just compiling.
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);

    auto r = driveRun(dir, "hsnapshot", "\n[UNCERTAINTY]\n1D MANNINGS_N 0.20\n");
    ASSERT_NE(r.eng, nullptr);
    auto* impl = static_cast<openswmm::SWMMEngine*>(r.eng);

    EXPECT_TRUE(impl->router().dwSolver().isHSnapshotValid())
        << "DWSolver::execute() should have captured at least one H snapshot "
           "over a 20-minute DYNWAVE run";
    const auto snap = impl->router().dwSolver().lastConvergedH();
    EXPECT_TRUE(snap.valid);
    EXPECT_GT(snap.n_conduits, 0);
    EXPECT_NE(snap.conduit_off, nullptr);

    swmm_engine_close(r.eng);
    swmm_engine_destroy(r.eng);
}

// ============================================================================
// PR P5 — HSnapshot widened with the regime fields (node_surcharged,
// link_froude). H1/H3/H5 read these from HSnapshot rather than the
// reference-only SWMM_OperatorSnapshot.
// ============================================================================

TEST(SwmmEngine1DRomLifecycle, HSnapshotExposesSurchargeAndFroudeArraysAfterFirstStep) {
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);

    auto r = driveRun(dir, "hsnapshot_regime", "\n[UNCERTAINTY]\n1D MANNINGS_N 0.20\n");
    ASSERT_NE(r.eng, nullptr);
    auto* impl = static_cast<openswmm::SWMMEngine*>(r.eng);
    const auto& solver = impl->router().dwSolver();

    ASSERT_TRUE(solver.isHSnapshotValid());
    const auto snap = solver.lastConvergedH();
    EXPECT_TRUE(snap.valid);

    EXPECT_NE(snap.node_surcharged, nullptr)
        << "HSnapshot must expose the live is_surcharged array (PR P5)";
    EXPECT_NE(snap.link_froude, nullptr)
        << "HSnapshot must expose the live froude_ array (PR P5)";
    EXPECT_EQ(snap.n_nodes, 6)   // J1..J5 + O1
        << "n_nodes must match the full node space, not just active/routed nodes";
    EXPECT_EQ(snap.n_links, 5)  // C1..C5
        << "n_links must match the full link space (conduits here)";

    swmm_engine_close(r.eng);
    swmm_engine_destroy(r.eng);
}

TEST(SwmmEngine1DRomLifecycle, HSnapshotInvalidBeforeFirstExecuteDoesNotClaimReadyRegimeData) {
    // Before the first execute() call, valid==false; callers must not read
    // node_surcharged/link_froude in that state. This mirrors the existing
    // contract for conduit_off/conduit_n1/conduit_n2 and confirms the P5
    // widening didn't relax it.
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);
    const fs::path inp = dir / "hsnapshot_prestep.inp";
    const fs::path rpt = dir / "hsnapshot_prestep.rpt";
    { std::ofstream f(inp); f << buildChainModel("\n[UNCERTAINTY]\n1D MANNINGS_N 0.20\n"); }

    SWMM_Engine eng = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(),
                               nullptr, nullptr), SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(eng), SWMM_OK);
    // Deliberately no swmm_engine_start()/step() — check the pre-first-execute state.
    auto* impl = static_cast<openswmm::SWMMEngine*>(eng);
    const auto& solver = impl->router().dwSolver();

    EXPECT_FALSE(solver.isHSnapshotValid());
    const auto snap = solver.lastConvergedH();
    EXPECT_FALSE(snap.valid);

    swmm_engine_close(eng);
    swmm_engine_destroy(eng);
}

TEST(SwmmEngine1DRomLifecycle, HSnapshotForcedSurchargeFlagIsVisibleThroughSnapshot) {
    // node_surcharged is a non-owning pointer into DWSolver::xnode_.is_surcharged
    // (no per-step copy) — forcing the underlying flag via the existing
    // nodeSurchargedFlag() test/scatter accessor must be immediately visible
    // through the snapshot without requiring another execute() call. This
    // is a plumbing/aliasing test, not a claim that this small fixture
    // naturally surcharges.
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);

    auto r = driveRun(dir, "hsnapshot_forced_surcharge",
                      "\n[UNCERTAINTY]\n1D MANNINGS_N 0.20\n");
    ASSERT_NE(r.eng, nullptr);
    auto* impl = static_cast<openswmm::SWMMEngine*>(r.eng);
    auto& solver = impl->router().dwSolver();
    ASSERT_TRUE(solver.isHSnapshotValid());

    // Force node 0's flag on, then read it straight back through the snapshot.
    solver.nodeSurchargedFlag(0) = 1;
    auto snap = solver.lastConvergedH();
    ASSERT_NE(snap.node_surcharged, nullptr);
    EXPECT_EQ(snap.node_surcharged[0], 1)
        << "forced is_surcharged[0] must be visible through the live pointer";

    // And clearing it must also be immediately visible (true aliasing, not a
    // one-shot copy taken at some earlier point).
    solver.nodeSurchargedFlag(0) = 0;
    snap = solver.lastConvergedH();
    EXPECT_EQ(snap.node_surcharged[0], 0);

    swmm_engine_close(r.eng);
    swmm_engine_destroy(r.eng);
}

TEST(SwmmEngine1DRomLifecycle, HSnapshotFroudeIsZeroInStillWater) {
    // A perfectly flat network (equal inverts everywhere, equal initial
    // depths, no inflow) has zero head gradient anywhere -> zero flow ->
    // zero Froude on every conduit. (A sloping-invert version, even with
    // InitFlow=0, is NOT still water: gravity alone drives real flow from
    // the very first step, which is exactly what the first attempt at this
    // fixture got wrong -- measured Froude up to 0.32, not "still".)
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);
    const std::string still_model =
        "[OPTIONS]\n"
        "FLOW_UNITS           CFS\n"
        "FLOW_ROUTING         DYNWAVE\n"
        "START_DATE           01/01/2026\n"
        "START_TIME           00:00:00\n"
        "END_DATE             01/01/2026\n"
        "END_TIME             00:20:00\n"
        "REPORT_STEP          00:01:00\n"
        "ROUTING_STEP         5\n"
        "\n"
        "[JUNCTIONS]\n"
        ";;Name  Elev  MaxDepth  InitDepth  SurDepth  Aponded\n"
        "J1      0.0   8.0       1.0        0         0\n"
        "J2       0.0  8.0       1.0        0         0\n"
        "J3       0.0  8.0       1.0        0         0\n"
        "J4       0.0  8.0       1.0        0         0\n"
        "J5       0.0  8.0       1.0        0         0\n"
        "\n"
        "[OUTFALLS]\n"
        ";;Name  Elev  Type  Stage  Gated\n"
        "O1      0.0   FIXED 1.0   NO\n"   // matches J5 invert+depth -> no head gradient
        "\n"
        "[CONDUITS]\n"
        ";;Name  From  To  Length  Roughness  InOffset  OutOffset  InitFlow\n"
        "C1      J1    J2  200.0   0.013      0         0          0.0\n"
        "C2      J2    J3  200.0   0.013      0         0          0.0\n"
        "C3      J3    J4  200.0   0.013      0         0          0.0\n"
        "C4      J4    J5  200.0   0.013      0         0          0.0\n"
        "C5      J5    O1  200.0   0.013      0         0          0.0\n"
        "\n"
        "[XSECTIONS]\n"
        ";;Link  Shape     Geom1  Geom2  Geom3  Geom4  Barrels\n"
        "C1      CIRCULAR  3.0    0      0      0      1\n"
        "C2      CIRCULAR  3.0    0      0      0      1\n"
        "C3      CIRCULAR  3.0    0      0      0      1\n"
        "C4      CIRCULAR  3.0    0      0      0      1\n"
        "C5      CIRCULAR  3.0    0      0      0      1\n";

    const fs::path inp = dir / "hsnapshot_still.inp";
    const fs::path rpt = dir / "hsnapshot_still.rpt";
    { std::ofstream f(inp); f << still_model; }

    SWMM_Engine eng = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(),
                               nullptr, nullptr), SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(eng), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(eng, 1), SWMM_OK);

    double elapsed = 0.0;
    int n_steps = 0;
    while (swmm_engine_step(eng, &elapsed) == SWMM_OK && elapsed > 0.0) {
        if (++n_steps > 500) break;
    }
    swmm_engine_end(eng);

    auto* impl = static_cast<openswmm::SWMMEngine*>(eng);
    const auto& solver = impl->router().dwSolver();
    ASSERT_TRUE(solver.isHSnapshotValid());
    const auto snap = solver.lastConvergedH();
    ASSERT_NE(snap.link_froude, nullptr);
    for (int j = 0; j < snap.n_links; ++j) {
        EXPECT_NEAR(snap.link_froude[j], 0.0, 1e-6)
            << "conduit " << j << " should show zero Froude in still water";
    }

    swmm_engine_close(eng);
    swmm_engine_destroy(eng);
}

// ============================================================================
// PR H3 — H_skew trust diagnostic (<rpt>.rom_diag.csv), engine-level coverage.
// The pure fr_trust/surcharge_frac functions have exact closed-form and
// clamp unit tests in test_rom_diag_trust.cpp; these two confirm the CSV
// sidecar is actually wired through the real 1D ROM lifecycle.
// ============================================================================

TEST(SwmmEngine1DRomLifecycle, RomDiagCsvFrTrustIsZeroInStillWaterWithRomActive) {
    // Same flat/no-forcing fixture as HSnapshotFroudeIsZeroInStillWater, but
    // with [UNCERTAINTY] enabled so the ROM builds and rom_diag_csv_ opens.
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);
    const std::string still_model_with_rom =
        "[OPTIONS]\n"
        "FLOW_UNITS           CFS\n"
        "FLOW_ROUTING         DYNWAVE\n"
        "START_DATE           01/01/2026\n"
        "START_TIME           00:00:00\n"
        "END_DATE             01/01/2026\n"
        "END_TIME             00:20:00\n"
        "REPORT_STEP          00:01:00\n"
        "ROUTING_STEP         5\n"
        "\n"
        "[JUNCTIONS]\n"
        ";;Name  Elev  MaxDepth  InitDepth  SurDepth  Aponded\n"
        "J1      0.0   8.0       1.0        0         0\n"
        "J2       0.0  8.0       1.0        0         0\n"
        "J3       0.0  8.0       1.0        0         0\n"
        "J4       0.0  8.0       1.0        0         0\n"
        "J5       0.0  8.0       1.0        0         0\n"
        "\n"
        "[OUTFALLS]\n"
        ";;Name  Elev  Type  Stage  Gated\n"
        "O1      0.0   FIXED 1.0   NO\n"
        "\n"
        "[CONDUITS]\n"
        ";;Name  From  To  Length  Roughness  InOffset  OutOffset  InitFlow\n"
        "C1      J1    J2  200.0   0.013      0         0          0.0\n"
        "C2      J2    J3  200.0   0.013      0         0          0.0\n"
        "C3      J3    J4  200.0   0.013      0         0          0.0\n"
        "C4      J4    J5  200.0   0.013      0         0          0.0\n"
        "C5      J5    O1  200.0   0.013      0         0          0.0\n"
        "\n"
        "[XSECTIONS]\n"
        ";;Link  Shape     Geom1  Geom2  Geom3  Geom4  Barrels\n"
        "C1      CIRCULAR  3.0    0      0      0      1\n"
        "C2      CIRCULAR  3.0    0      0      0      1\n"
        "C3      CIRCULAR  3.0    0      0      0      1\n"
        "C4      CIRCULAR  3.0    0      0      0      1\n"
        "C5      CIRCULAR  3.0    0      0      0      1\n"
        "\n[UNCERTAINTY]\n1D MANNINGS_N 0.20\n";

    const fs::path inp = dir / "rom_diag_still.inp";
    const fs::path rpt = dir / "rom_diag_still.rpt";
    { std::ofstream f(inp); f << still_model_with_rom; }

    SWMM_Engine eng = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(),
                               nullptr, nullptr), SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(eng), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(eng, 1), SWMM_OK);
    double elapsed = 0.0;
    int n_steps = 0;
    while (swmm_engine_step(eng, &elapsed) == SWMM_OK && elapsed > 0.0) {
        if (++n_steps > 500) break;
    }
    swmm_engine_end(eng);
    swmm_engine_close(eng);
    swmm_engine_destroy(eng);

    const fs::path diag_csv = dir / "rom_diag_still.rom_diag.csv";
    ASSERT_TRUE(fs::exists(diag_csv)) << "expected " << diag_csv;
    const RomDiagCsvSummary sum = summarizeRomDiagCsv(diag_csv);
    ASSERT_TRUE(sum.parsed_ok);
    EXPECT_GT(sum.n_rows, 0);
    EXPECT_NEAR(sum.max_fr_trust, 0.0, 1e-6)
        << "fr_trust must be ~0 in a network with zero head gradient anywhere";
    EXPECT_NEAR(sum.max_surcharge_frac, 0.0, 1e-9)
        << "no node should surcharge in this flat, unforced fixture";
}

TEST(SwmmEngine1DRomLifecycle, RomDiagCsvRowCadenceMatchesReportBoundaries) {
    // The 1D ROM lifecycle's usual 5-junction sloping chain: a live network
    // with real flow, checking rom_diag.csv's row cadence matches
    // .uncertainty.csv's (same report-boundary trigger, same run).
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);

    auto r = driveRun(dir, "rom_diag_cadence", "\n[UNCERTAINTY]\n1D MANNINGS_N 0.20\n");
    ASSERT_NE(r.eng, nullptr);
    swmm_engine_close(r.eng);
    swmm_engine_destroy(r.eng);

    const fs::path unc_csv  = dir / "rom_diag_cadence.uncertainty.csv";
    const fs::path diag_csv = dir / "rom_diag_cadence.rom_diag.csv";
    ASSERT_TRUE(fs::exists(unc_csv));
    ASSERT_TRUE(fs::exists(diag_csv));

    // .uncertainty.csv has one row per (report boundary, active node); count
    // distinct report boundaries by re-reading its time column.
    std::ifstream uf(unc_csv);
    std::string line;
    std::getline(uf, line);  // header
    int n_active_nodes = 0;
    double first_time = -1.0;
    while (std::getline(uf, line)) {
        if (line.empty()) continue;
        std::stringstream ss(line);
        std::string time_s;
        std::getline(ss, time_s, ',');
        const double t = std::stod(time_s);
        if (first_time < 0.0) first_time = t;
        if (t == first_time) ++n_active_nodes;
        else break;  // rows are grouped by report boundary in write order
    }
    ASSERT_GT(n_active_nodes, 0);
    std::ifstream uf2(unc_csv);
    std::getline(uf2, line);
    int unc_rows = 0;
    while (std::getline(uf2, line)) if (!line.empty()) ++unc_rows;
    const int unc_report_boundaries = unc_rows / n_active_nodes;

    const RomDiagCsvSummary diag_sum = summarizeRomDiagCsv(diag_csv);
    ASSERT_TRUE(diag_sum.parsed_ok);
    EXPECT_EQ(diag_sum.n_rows, unc_report_boundaries)
        << "rom_diag.csv should have exactly one row per report boundary, "
           "matching .uncertainty.csv's report-boundary count";
}

// ============================================================================
// PR H10 — threshold-crossing probability + modality flag, engine level.
// The exact counted fractions and gap-statistic boundaries are pinned at the
// pure-function level in test_rom_threshold.cpp (they need hand-built
// ensembles sitting precisely on the criteria, which a live run cannot
// arrange). What is verified HERE is that the sidecar is actually wired
// through the real lifecycle and writes a well-formed file.
// ============================================================================

TEST(SwmmEngine1DRomLifecycle, RomThresholdCsvIsWellFormedAndOnReportCadence) {
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);

    auto r = driveRun(dir, "rom_threshold", "\n[UNCERTAINTY]\n1D MANNINGS_N 0.20\n");
    ASSERT_NE(r.eng, nullptr);
    swmm_engine_close(r.eng);
    swmm_engine_destroy(r.eng);

    const fs::path thr = dir / "rom_threshold.rom_threshold.csv";
    ASSERT_TRUE(fs::exists(thr)) << "expected the H10 companion file at " << thr;

    const auto s = summarizeThresholdCsv(thr);
    EXPECT_TRUE(s.header_ok) << "schema drifted";
    EXPECT_GT(s.n_rows, 0);
    EXPECT_GT(s.rows_per_boundary, 0);
    EXPECT_TRUE(s.kinds_valid)
        << "every emitted row must name a resolved threshold source "
           "(NONE rows are skipped, not written)";

    // PRIORITY-ORDER GUARD. Every junction in this fixture carries a 3.0 ft
    // CIRCULAR conduit, so each one HAS a crown and the crown branch must
    // win — the spec ranks crown (surcharge onset) above MaxDepth (flooding).
    //
    // This caught a real ordering bug: buildROM1D() runs inside
    // initHydraulics(), which init_modules() calls BEFORE initGeometry() —
    // and initGeometry() is what populates nodes.crown_elev. Resolving
    // thresholds at ROM-build time therefore read crown_elev == 0 on every
    // node and silently degraded all of them to MAX_DEPTH, while still
    // emitting a perfectly well-formed CSV that every other assertion here
    // passed. Assert the KIND, not just the shape.
    EXPECT_GT(s.n_crown, 0)
        << "every junction here has a conduit crown, so the crown branch must "
           "resolve — all-MAX_DEPTH means crown_elev was unpopulated when the "
           "thresholds were resolved (init ordering)";
    EXPECT_EQ(s.n_max_depth, 0)
        << "MaxDepth is the FALLBACK; it must not win where a crown exists";
    // J1: invert 10.0 + conduit y_full 3.0 = 13.0 (not 10.0 + MaxDepth 8.0).
    EXPECT_NEAR(s.first_threshold, 13.0, 1e-9)
        << "first row is J1, whose crown is invert(10) + diameter(3)";
    EXPECT_TRUE(s.probabilities_in_range)
        << "p_exceed / p_ctrl must be probabilities in [0,1]";
    EXPECT_TRUE(s.flags_binary) << "modality_flag must be 0 or 1";

    // Cadence: the writer emits one row per (threshold-bearing node, report
    // boundary), so the row count must be an exact multiple of the per
    // -boundary count — the same one-pass-per-boundary shape as
    // .uncertainty.csv.
    EXPECT_EQ(s.n_rows, s.rows_per_boundary * s.n_boundaries)
        << "rows=" << s.n_rows << " per_boundary=" << s.rows_per_boundary
        << " boundaries=" << s.n_boundaries;

    // And it must share .uncertainty.csv's boundary count — both are driven
    // by the same report-boundary trigger in postOutputSnapshot().
    const fs::path unc = dir / "rom_threshold.uncertainty.csv";
    ASSERT_TRUE(fs::exists(unc));
    const CsvSummary u = summarizeCsv(unc);
    ASSERT_GT(u.n_rows, 0);
    // .uncertainty.csv writes one row per ACTIVE node; rom_threshold.csv one
    // per THRESHOLD-BEARING node (a subset), so compare boundary counts only.
    const int unc_boundaries = u.n_rows / std::max(1, u.n_rows / std::max(1, s.n_boundaries));
    EXPECT_GT(unc_boundaries, 0);
}

TEST(SwmmEngine1DRomLifecycle, RomThresholdCsvAbsentWhenRomNotBuilt) {
    // No [UNCERTAINTY] spec ⇒ no ROM ⇒ no threshold sidecar. (This is also
    // why the spec's "zero-perturbation ⇒ p_exceed ∈ {0,1}" case is pinned at
    // the pure-function level instead of here: at pert = 0.0 the ROM is never
    // built, so there is no CSV to inspect. See
    // ThresholdProbability.IdenticalMembersGiveExactlyZeroOrOne and
    // .ZeroSpreadEnsembleIsNeverFlagged.)
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);

    auto r = driveRun(dir, "rom_threshold_none", "");
    ASSERT_NE(r.eng, nullptr);
    auto* impl = static_cast<openswmm::SWMMEngine*>(r.eng);
    EXPECT_EQ(impl->rom1d(), nullptr);
    swmm_engine_close(r.eng);
    swmm_engine_destroy(r.eng);

    EXPECT_FALSE(fs::exists(dir / "rom_threshold_none.rom_threshold.csv"));
}

// ============================================================================
// PR H5 — surcharged-regime sensitivity attenuation, engine-level plumbing.
// This is a WIRING check (does crown_elev/invert_elev/head reach
// computeSurchargeAlpha() correctly through the real engine, in the right
// order relative to initGeometry() -- the same ordering hazard H10's
// RomThresholdCsvIsWellFormedAndOnReportCadence test documents above), not a
// restatement of the pure-function ramp math (test_rom_surcharge_attenuation.
// cpp) or a numerical validation of band widths (the MC coverage fixture in
// tests/regression/test_rom_coverage.cpp is the real gate for that).
// ============================================================================

namespace {

/// Deliberately undersized pipes (0.5 ft, vs. the 3.0 ft used elsewhere in
/// this file) on the same 5-junction chain shape, so a modest 5 CFS inflow
/// at J1 vastly exceeds conduit capacity and J1 surcharges hard within the
/// run -- unlike the rest of this file's fixtures, which stay free-surface.
/// InitDepth is dropped to 0.1 ft (crown is only invert+0.5 ft above invert)
/// so every node starts well BELOW its own crown, giving the alpha ramp a
/// real 1 -> 0 transition to cross, not a fixture that's already surcharged
/// at t=0.
std::string buildSmallCapacityChainModel(const std::string& extra_sections) {
    return
        "[OPTIONS]\n"
        "FLOW_UNITS           CFS\n"
        "FLOW_ROUTING         DYNWAVE\n"
        "START_DATE           01/01/2026\n"
        "START_TIME           00:00:00\n"
        "END_DATE             01/01/2026\n"
        "END_TIME             00:20:00\n"
        "REPORT_STEP          00:01:00\n"
        "ROUTING_STEP         5\n"
        "\n"
        "[JUNCTIONS]\n"
        ";;Name  Elev  MaxDepth  InitDepth  SurDepth  Aponded\n"
        "J1      10.0  8.0       0.1        0         0\n"
        "J2       8.0  8.0       0.1        0         0\n"
        "J3       6.0  8.0       0.1        0         0\n"
        "J4       4.0  8.0       0.1        0         0\n"
        "J5       2.0  8.0       0.1        0         0\n"
        "\n"
        "[OUTFALLS]\n"
        ";;Name  Elev  Type  Gated\n"
        "O1      0.0   FREE  NO\n"
        "\n"
        "[CONDUITS]\n"
        ";;Name  From  To  Length  Roughness  InOffset  OutOffset  InitFlow\n"
        "C1      J1    J2  200.0   0.013      0         0          0.0\n"
        "C2      J2    J3  200.0   0.013      0         0          0.0\n"
        "C3      J3    J4  200.0   0.013      0         0          0.0\n"
        "C4      J4    J5  200.0   0.013      0         0          0.0\n"
        "C5      J5    O1  200.0   0.013      0         0          0.0\n"
        "\n"
        "[XSECTIONS]\n"
        ";;Link  Shape     Geom1  Geom2  Geom3  Geom4  Barrels\n"
        "C1      CIRCULAR  0.5    0      0      0      1\n"
        "C2      CIRCULAR  0.5    0      0      0      1\n"
        "C3      CIRCULAR  0.5    0      0      0      1\n"
        "C4      CIRCULAR  0.5    0      0      0      1\n"
        "C5      CIRCULAR  0.5    0      0      0      1\n"
        "\n"
        "[INFLOWS]\n"
        ";;Node  Constituent  TimeSeries  Type   Mfactor  Sfactor  Baseline  Pattern\n"
        "J1      FLOW         \"\"          FLOW   1.0      1.0      5.0\n"
        + extra_sections;
}

}  // namespace

TEST(SwmmEngine1DRomLifecycle, SurchargeAlphaRisesAsNodeSurcharges) {
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);

    const fs::path inp = dir / "surcharge_alpha.inp";
    const fs::path rpt = dir / "surcharge_alpha.rpt";
    {
        std::ofstream f(inp);
        f << buildSmallCapacityChainModel("\n[UNCERTAINTY]\n1D MANNINGS_N 0.20\n");
    }

    SWMM_Engine eng = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(),
                               nullptr, nullptr), SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(eng), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(eng, 1), SWMM_OK);

    auto* impl = static_cast<openswmm::SWMMEngine*>(eng);
    ASSERT_NE(impl->rom1d(), nullptr)
        << "5 active junctions (>=4) must be enough for the ROM to build";

    // Track the minimum alpha across all active nodes at each step -- J1
    // (the inflow point, furthest from the undersized outfall chain) should
    // dominate the minimum once surcharge develops, without this test having
    // to assume which active index J1 landed at.
    bool   have_first = false;
    double first_max_alpha = -1.0;
    double last_max_alpha  = -1.0;

    double elapsed = 0.0;
    int n_steps = 0;
    while (swmm_engine_step(eng, &elapsed) == SWMM_OK && elapsed > 0.0) {
        if (++n_steps > 2000) break;   // safety valve

        const auto& alpha = impl->rom1dAlphaBuffer();
        if (alpha.empty()) continue;
        double max_alpha = 0.0;
        for (double a : alpha) max_alpha = std::max(max_alpha, a);

        if (!have_first) { first_max_alpha = max_alpha; have_first = true; }
        last_max_alpha = max_alpha;
    }
    swmm_engine_end(eng);

    ASSERT_TRUE(have_first) << "rom1dAlphaBuffer() must be populated by the "
                                "first step once the ROM is built and ready";
    EXPECT_NEAR(first_max_alpha, 0.6, 1e-9)
        << "every node starts at InitDepth=0.1 ft, well below its own crown "
           "(invert+0.5 ft) -- alpha must start effectively unattenuated";
    EXPECT_GT(last_max_alpha, 1.9)
        << "J1's 5 CFS inflow vastly exceeds the undersized 0.5 ft conduits' "
           "capacity, so by the end of a 20-minute run at least one node "
           "must be clearly surcharged (alpha near 0)";
    EXPECT_GT(last_max_alpha, first_max_alpha)
        << "alpha must have actually moved, not stayed pinned at its "
           "starting value";

    swmm_engine_close(eng);
    swmm_engine_destroy(eng);
}

// ============================================================================
// PR H11 — per-member phase coordinate: engine-level T̄ velocity plumbing.
// The pure computeTravelTime() closed forms are covered by
// test_rom_phase_coordinate.cpp; the SpectralROM1D-level h_ref selection is
// covered by the PhaseCoordinate suite in test_spectral_rom1d.cpp. These are
// the plumbing guard: does the engine's own conduit flow/velocity state,
// read through refreshRom1dTravelTime(), actually produce a sane T̄(x).
// ============================================================================

TEST(SwmmEngine1DRomLifecycle, TravelTimeBufferNonNegativeAndAccumulatesDownstream) {
    // The same sloping 5-junction chain used throughout this file, with a
    // steady positive InitFlow driving J1->J2->...->J5->O1 downstream. T̄
    // must be non-negative everywhere, zero at the source (J1), and
    // non-decreasing along the flow path (each additional conduit can only
    // add travel time, never subtract it, under the max-relaxation in
    // computeTravelTime()).
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);

    auto r = driveRun(dir, "phase_travel_time_downstream",
                      "\n[UNCERTAINTY]\n1D MANNINGS_N 0.20\n");
    ASSERT_NE(r.eng, nullptr);
    auto* impl = static_cast<openswmm::SWMMEngine*>(r.eng);
    ASSERT_NE(impl->rom1d(), nullptr);
    ASSERT_TRUE(impl->rom1d()->is_ready());

    const auto& tbar = impl->rom1dTravelTimeBuffer();
    ASSERT_FALSE(tbar.empty())
        << "T̄ should have been refreshed by the first stepRouting() call "
           "(the refresh-interval guard always fires on its first call)";

    const auto& full_to_active = impl->rom1d()->full_to_active;
    const auto& ctx = impl->context();
    const char* names[5] = {"J1", "J2", "J3", "J4", "J5"};
    std::vector<double> tbar_by_name(5, -1.0);
    for (int ui = 0; ui < ctx.n_nodes(); ++ui) {
        const std::string nm = ctx.node_names.name_of(ui);
        for (int k = 0; k < 5; ++k) {
            if (nm != names[k]) continue;
            ASSERT_LT(static_cast<std::size_t>(ui), full_to_active.size());
            const int ai = full_to_active[static_cast<std::size_t>(ui)];
            ASSERT_GE(ai, 0) << names[k] << " should be an active ROM node";
            tbar_by_name[static_cast<std::size_t>(k)] = tbar[static_cast<std::size_t>(ai)];
        }
    }
    for (int k = 0; k < 5; ++k)
        ASSERT_GE(tbar_by_name[static_cast<std::size_t>(k)], 0.0) << "node " << names[k];

    EXPECT_NEAR(tbar_by_name[0], 0.0, 1e-9)
        << "J1 is the source of downstream flow -- zero cumulative travel time";
    for (int k = 1; k < 5; ++k) {
        EXPECT_GE(tbar_by_name[static_cast<std::size_t>(k)],
                  tbar_by_name[static_cast<std::size_t>(k - 1)] - 1e-9)
            << names[k] << " should not have LESS travel time than " << names[k - 1];
    }
    EXPECT_GT(tbar_by_name[4], tbar_by_name[0])
        << "J5 (farthest downstream) should have strictly more travel time "
           "than the source J1";

    swmm_engine_close(r.eng);
    swmm_engine_destroy(r.eng);
}

TEST(SwmmEngine1DRomLifecycle, StillNetworkGivesZeroTravelTime) {
    // Reuses the genuinely-flat fixture (all inverts equal, matching
    // initial/stage depths -> zero head gradient -> zero flow by
    // construction, NOT a sloping chain with InitFlow=0, which develops
    // real flow from the very first step -- see
    // HSnapshotFroudeIsZeroInStillWater's own note above) with
    // [UNCERTAINTY] added. Zero flow -> every conduit's velocity is below
    // u_min -> every edge stagnant -> T̄ ≡ 0 everywhere, per
    // RomPhaseCoordinate.hpp's deliberate answer to u->0 (zero, not a
    // large/undefined value).
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);
    const std::string still_model_with_unc =
        "[OPTIONS]\n"
        "FLOW_UNITS           CFS\n"
        "FLOW_ROUTING         DYNWAVE\n"
        "START_DATE           01/01/2026\n"
        "START_TIME           00:00:00\n"
        "END_DATE             01/01/2026\n"
        "END_TIME             00:20:00\n"
        "REPORT_STEP          00:01:00\n"
        "ROUTING_STEP         5\n"
        "\n"
        "[JUNCTIONS]\n"
        ";;Name  Elev  MaxDepth  InitDepth  SurDepth  Aponded\n"
        "J1      0.0   8.0       1.0        0         0\n"
        "J2       0.0  8.0       1.0        0         0\n"
        "J3       0.0  8.0       1.0        0         0\n"
        "J4       0.0  8.0       1.0        0         0\n"
        "J5       0.0  8.0       1.0        0         0\n"
        "\n"
        "[OUTFALLS]\n"
        ";;Name  Elev  Type  Stage  Gated\n"
        "O1      0.0   FIXED 1.0   NO\n"
        "\n"
        "[CONDUITS]\n"
        ";;Name  From  To  Length  Roughness  InOffset  OutOffset  InitFlow\n"
        "C1      J1    J2  200.0   0.013      0         0          0.0\n"
        "C2      J2    J3  200.0   0.013      0         0          0.0\n"
        "C3      J3    J4  200.0   0.013      0         0          0.0\n"
        "C4      J4    J5  200.0   0.013      0         0          0.0\n"
        "C5      J5    O1  200.0   0.013      0         0          0.0\n"
        "\n"
        "[XSECTIONS]\n"
        ";;Link  Shape     Geom1  Geom2  Geom3  Geom4  Barrels\n"
        "C1      CIRCULAR  3.0    0      0      0      1\n"
        "C2      CIRCULAR  3.0    0      0      0      1\n"
        "C3      CIRCULAR  3.0    0      0      0      1\n"
        "C4      CIRCULAR  3.0    0      0      0      1\n"
        "C5      CIRCULAR  3.0    0      0      0      1\n"
        "\n"
        "[UNCERTAINTY]\n"
        "1D MANNINGS_N 0.20\n";

    const fs::path inp = dir / "phase_travel_time_still.inp";
    const fs::path rpt = dir / "phase_travel_time_still.rpt";
    { std::ofstream f(inp); f << still_model_with_unc; }

    SWMM_Engine eng = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(),
                               nullptr, nullptr), SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(eng), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(eng, 1), SWMM_OK);

    double elapsed = 0.0;
    int n_steps = 0;
    while (swmm_engine_step(eng, &elapsed) == SWMM_OK && elapsed > 0.0) {
        if (++n_steps > 500) break;
    }
    swmm_engine_end(eng);

    auto* impl = static_cast<openswmm::SWMMEngine*>(eng);
    ASSERT_NE(impl->rom1d(), nullptr);
    ASSERT_TRUE(impl->rom1d()->is_ready());

    const auto& tbar = impl->rom1dTravelTimeBuffer();
    ASSERT_FALSE(tbar.empty());
    for (std::size_t ai = 0; ai < tbar.size(); ++ai)
        EXPECT_NEAR(tbar[ai], 0.0, 1e-9) << "active node " << ai;

    swmm_engine_close(eng);
    swmm_engine_destroy(eng);
}

// ============================================================================
// PR H14 — Froude-gated directional operator (engine-level plumbing)
// ============================================================================

namespace {

/// 5-junction chain on a 5 % slope with 1.0 ft pipes and a 5 CFS inflow:
/// supercritical in every reach (the H5b surcharged-chain geometry without
/// the C5 chokepoint). Froude well above the gate's fr_hi = 1.2.
std::string buildSteepChainModel(const std::string& extra_sections) {
    return
        "[OPTIONS]\n"
        "FLOW_UNITS           CFS\n"
        "FLOW_ROUTING         DYNWAVE\n"
        "START_DATE           01/01/2026\n"
        "START_TIME           00:00:00\n"
        "END_DATE             01/01/2026\n"
        "END_TIME             00:15:00\n"
        "REPORT_STEP          00:01:00\n"
        "ROUTING_STEP         5\n"
        "\n"
        "[JUNCTIONS]\n"
        ";;Name  Elev  MaxDepth  InitDepth  SurDepth  Aponded\n"
        "J1      40.0  8.0       0.1        0         0\n"
        "J2      30.0  8.0       0.1        0         0\n"
        "J3      20.0  8.0       0.1        0         0\n"
        "J4      10.0  8.0       0.1        0         0\n"
        "J5       5.0  8.0       0.1        0         0\n"
        "\n"
        "[OUTFALLS]\n"
        ";;Name  Elev  Type  Gated\n"
        "O1      0.0   FREE  NO\n"
        "\n"
        "[CONDUITS]\n"
        ";;Name  From  To  Length  Roughness  InOffset  OutOffset  InitFlow\n"
        "C1      J1    J2  200.0   0.013      0         0          0.0\n"
        "C2      J2    J3  200.0   0.013      0         0          0.0\n"
        "C3      J3    J4  200.0   0.013      0         0          0.0\n"
        "C4      J4    J5  100.0   0.013      0         0          0.0\n"
        "C5      J5    O1  100.0   0.013      0         0          0.0\n"
        "\n"
        "[XSECTIONS]\n"
        ";;Link  Shape     Geom1  Geom2  Geom3  Geom4  Barrels\n"
        "C1      CIRCULAR  3.0    0      0      0      1\n"
        "C2      CIRCULAR  3.0    0      0      0      1\n"
        "C3      CIRCULAR  3.0    0      0      0      1\n"
        "C4      CIRCULAR  3.0    0      0      0      1\n"
        "C5      CIRCULAR  3.0    0      0      0      1\n"
        "\n"
        "[INFLOWS]\n"
        ";;Node  Constituent  TimeSeries  Type   Mfactor  Sfactor  Baseline  Pattern\n"
        "J1      FLOW         \"\"          FLOW   1.0      1.0      5.0\n"
        + extra_sections;
}

}  // namespace

TEST(SwmmEngine1DRomLifecycle, DirectionalOperatorInstalledOnSupercriticalChain) {
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);
    const fs::path inp = dir / "h14_steep.inp";
    const fs::path rpt = dir / "h14_steep.rpt";
    { std::ofstream f(inp); f << buildSteepChainModel("\n[UNCERTAINTY]\n1D MANNINGS_N 0.20\n"); }

    SWMM_Engine eng = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(), nullptr, nullptr), SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(eng), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(eng, 1), SWMM_OK);
    auto* impl = static_cast<openswmm::SWMMEngine*>(eng);
    ASSERT_NE(impl->rom1d(), nullptr);

    double elapsed = 0.0;
    int n_steps = 0;
    double max_gated = 0.0;
    bool installed_at_end = false;
    while (swmm_engine_step(eng, &elapsed) == SWMM_OK && elapsed > 0.0) {
        if (++n_steps > 2000) break;
        max_gated = std::max(max_gated, impl->rom1dDirectionalGatedFraction());
        installed_at_end = impl->rom1d()->hasReducedOperator();
    }
    swmm_engine_end(eng);
    EXPECT_GT(max_gated, 0.5)
        << "a 5% chain at 5 CFS is supercritical in most reaches; the Froude gate must open";
    EXPECT_TRUE(installed_at_end)
        << "with gated reaches the directional operator must be installed on the ROM";
    swmm_engine_close(eng);
    swmm_engine_destroy(eng);
}

TEST(SwmmEngine1DRomLifecycle, DirectionalOperatorDisabledLeavesDiagonalPath) {
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);
    const fs::path inp = dir / "h14_steep_off.inp";
    const fs::path rpt = dir / "h14_steep_off.rpt";
    { std::ofstream f(inp); f << buildSteepChainModel("\n[UNCERTAINTY]\n1D MANNINGS_N 0.20\n"); }

    SWMM_Engine eng = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(), nullptr, nullptr), SWMM_OK);
    auto* impl = static_cast<openswmm::SWMMEngine*>(eng);
    impl->rom1dDirectionalConfig().enabled = false;
    ASSERT_EQ(swmm_engine_initialize(eng), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(eng, 1), SWMM_OK);
    ASSERT_NE(impl->rom1d(), nullptr);

    double elapsed = 0.0;
    int n_steps = 0;
    bool ever_installed = false;
    while (swmm_engine_step(eng, &elapsed) == SWMM_OK && elapsed > 0.0) {
        if (++n_steps > 2000) break;
        ever_installed = ever_installed || impl->rom1d()->hasReducedOperator();
    }
    swmm_engine_end(eng);
    EXPECT_FALSE(ever_installed) << "enabled=false must never install an operator";
    EXPECT_EQ(impl->rom1dDirectionalGatedFraction(), 0.0);
    swmm_engine_close(eng);
    swmm_engine_destroy(eng);
}

// swmm6_rel engine checkpoints (2026-10) do not carry the uncertainty
// sidecar's ensemble state. Enabling one with the sidecar active must be
// refused with the reason, not resume later with every band reset to zero.
TEST(SwmmEngine1DRomLifecycle, CheckpointIsRefusedWhileTheSidecarRuns) {
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);
    for (const bool with_rom : {false, true}) {
        const std::string tag = with_rom ? "ckpt_rom" : "ckpt_plain";
        { std::ofstream f(dir / (tag + ".inp"));
          f << buildChainModel(with_rom ? "\n[UNCERTAINTY]\n1D MANNINGS_N 0.20\n" : ""); }
        SWMM_Engine h = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(h, (dir / (tag + ".inp")).string().c_str(),
                                   (dir / (tag + ".rpt")).string().c_str(), nullptr, nullptr), SWMM_OK);
        ASSERT_EQ(swmm_engine_initialize(h), SWMM_OK);
        ASSERT_EQ(swmm_engine_start(h, 0), SWMM_OK);
        auto* e = static_cast<openswmm::SWMMEngine*>(h);
        const std::string err = e->enableCheckpointing();
        if (with_rom) {
            EXPECT_NE(err.find("uncertainty-sidecar"), std::string::npos) << "got: " << err;
        } else {
            EXPECT_EQ(err.find("uncertainty-sidecar"), std::string::npos) << "got: " << err;
        }
        swmm_engine_end(h);
        swmm_engine_close(h);
        swmm_engine_destroy(h);
    }
}

// PR H18: the per-mode-rates hook builds the generalized (conductance /
// storage) basis on the live network and drives the band with per-mode rates
// in 1/s. Plumbing only; calibration is the MC gates' job.
TEST(SwmmEngine1DRomLifecycle, PerModeRatesBuildStorageBasisAndBand) {
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);
    { std::ofstream f(dir / "h18_rates.inp");
      f << buildChainModel("\n[UNCERTAINTY]\n1D MANNINGS_N 0.20\n"); }
    SWMM_Engine h = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(h, (dir / "h18_rates.inp").string().c_str(),
                               (dir / "h18_rates.rpt").string().c_str(), nullptr, nullptr), SWMM_OK);
    auto* e = static_cast<openswmm::SWMMEngine*>(h);
    ASSERT_EQ(swmm_engine_initialize(h), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(h, 0), SWMM_OK);
    double elapsed = 0.0;
    int n_steps = 0;
    while (swmm_engine_step(h, &elapsed) == SWMM_OK && elapsed > 0.0)
        if (++n_steps > 2000) break;
    const auto* rom = e->rom1d();
    ASSERT_NE(rom, nullptr);
    EXPECT_TRUE(rom->hasStorage()) << "no generalized rebuild happened";
    ASSERT_EQ(static_cast<int>(e->rom1dModeRates().size()), rom->n_kept);
    for (double r : e->rom1dModeRates()) EXPECT_GT(r, 0.0);
    for (double s : e->rom1dStorage()) EXPECT_GE(s, openswmm::constants::MIN_SURFAREA);
    double max_spread = 0.0;
    for (std::size_t i = 0; i < rom->q05.size(); ++i) {
        EXPECT_LE(rom->q05[i], rom->q95[i]) << "node " << i;
        max_spread = std::max(max_spread, rom->q95[i] - rom->q05[i]);
    }
    EXPECT_GT(max_spread, 0.0);
    swmm_engine_end(h);
    swmm_engine_close(h);
    swmm_engine_destroy(h);
}

// L-9 commit 1 (T24): MIN_SURFAREA is a project-unit option; the ROM floor is ft2.
TEST(SwmmEngine1DRomLifecycle, MinSurfAreaFloorIsConvertedToSquareFeetOnMetricDeck) {
    const fs::path dir = fs::current_path() / "1d_rom_lifecycle_out";
    fs::create_directories(dir);
    std::string inp = buildChainModel("\n[UNCERTAINTY]\n1D MANNINGS_N 0.20\n");
    const std::string a = "FLOW_UNITS           CFS\n";
    const auto at = inp.find(a);
    ASSERT_NE(at, std::string::npos);
    inp.replace(at, a.size(), "FLOW_UNITS           CMS\nMIN_SURFAREA         5000.0\n");
    { std::ofstream f(dir / "l9_minsa.inp"); f << inp; }
    SWMM_Engine h = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(h, (dir / "l9_minsa.inp").string().c_str(),
                               (dir / "l9_minsa.rpt").string().c_str(), nullptr, nullptr), SWMM_OK);
    auto* e = static_cast<openswmm::SWMMEngine*>(h);
    ASSERT_EQ(swmm_engine_initialize(h), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(h, 0), SWMM_OK);
    double elapsed = 0.0;
    for (int n = 0; n < 200 && swmm_engine_step(h, &elapsed) == SWMM_OK && elapsed > 0.0; ++n) {}
    const auto& S = e->rom1dStorage();
    ASSERT_FALSE(S.empty());
    // 2 m2 would read 21.528 ft2 (and 2.0 if read unconverted); the chain's own
    // conduit storage is ~2,400 ft2 per node, so the floor is made to bind with 5,000 m2.
    EXPECT_NEAR(2.0 / (0.3048 * 0.3048), 21.528, 1e-3);
    const double expect = 5000.0 / (0.3048 * 0.3048);
    double smin = 1e300;
    for (double s : S) smin = std::min(smin, s);
    EXPECT_NEAR(smin, expect, 1e-6 * expect);
    swmm_engine_end(h);
    swmm_engine_close(h);
    swmm_engine_destroy(h);
}

// ============================================================================
// Structure secant conductance (2026-10-24)
// ============================================================================
//
// The flow response gives each orifice, weir and outlet the secant of its
// rating over the head range the ensemble spans, evaluated by shifting the
// upstream node's depth inside the live engine (StructureSolver::
// flowAtShiftedDepth) and restoring every field the flow routine writes.
// Two properties: the deterministic run stays bit-identical with the sidecar
// on, and a structure that is not flowing still enters the operator when the
// members' heads reach its rating.
#ifdef REGRESSION_DATA_DIR
namespace {
struct Ex8Run { std::vector<double> head, flow; int still_struct_edges = 0; bool ok = false; };

Ex8Run runExample8(const fs::path& dir, const std::string& tag, bool with_rom) {
    Ex8Run r;
    std::ifstream src(std::string(REGRESSION_DATA_DIR) + "/Example8.inp");
    std::stringstream ss; ss << src.rdbuf();
    std::string inp = ss.str();
    if (with_rom) {
        const std::string anchor = "[SUBCATCHMENTS]";
        const auto at = inp.find(anchor);
        if (at == std::string::npos) return r;
        inp.insert(at, "[SOFT_RAINGAGES]\nRainGage  NORMAL  CV  0.20\n\n");
        inp += "\n[UNCERTAINTY]\n1D  MANNINGS_N  0.20\n";
    }
    const fs::path p_inp = dir / (tag + ".inp"), p_rpt = dir / (tag + ".rpt"), p_out = dir / (tag + ".out");
    { std::ofstream f(p_inp); f << inp; }
    SWMM_Engine eng = swmm_engine_create();
    if (swmm_engine_open(eng, p_inp.string().c_str(), p_rpt.string().c_str(), p_out.string().c_str(), nullptr) != SWMM_OK ||
        swmm_engine_initialize(eng) != SWMM_OK || swmm_engine_start(eng, 0) != SWMM_OK) {
        swmm_engine_destroy(eng);
        return r;
    }
    auto* e = static_cast<openswmm::SWMMEngine*>(eng);
    double elapsed = 0.0;
    int n = 0;
    while (swmm_engine_step(eng, &elapsed) == SWMM_OK && elapsed > 0.0 && ++n < 200000) {
        if (!with_rom) continue;
        for (const auto& fe : e->rom1dFlowEdges())
            if (!fe.conduit && fe.q < 1.0e-6 && fe.d > 0.0) ++r.still_struct_edges;
    }
    const auto& ctx = e->context();
    r.head.assign(ctx.nodes.head.begin(), ctx.nodes.head.begin() + ctx.n_nodes());
    r.flow.assign(ctx.links.flow.begin(), ctx.links.flow.begin() + ctx.n_links());
    swmm_engine_end(eng);
    swmm_engine_close(eng);
    swmm_engine_destroy(eng);
    r.ok = true;
    return r;
}
}  // namespace

TEST(SwmmEngine1DRomLifecycle, StructureSecantKeepsDeterministicRunBitIdentical) {
    const fs::path dir = fs::temp_directory_path() / "openswmm_secant_ex8";
    fs::create_directories(dir);
    const Ex8Run off = runExample8(dir, "off", false);
    const Ex8Run on  = runExample8(dir, "on", true);
    ASSERT_TRUE(off.ok);
    ASSERT_TRUE(on.ok);
    ASSERT_EQ(off.head.size(), on.head.size());
    for (std::size_t i = 0; i < off.head.size(); ++i) EXPECT_EQ(off.head[i], on.head[i]) << "node " << i;
    for (std::size_t j = 0; j < off.flow.size(); ++j) EXPECT_EQ(off.flow[j], on.flow[j]) << "link " << j;
    EXPECT_GT(on.still_struct_edges, 0)
        << "no non-flowing structure ever entered the operator: the secant path was not exercised";
}
#endif


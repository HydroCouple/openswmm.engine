/**
 * @file      test_2d_outfall_coupling.cpp
 * @brief     End-to-end regression for two-way 1D↔2D OUTFALL coupling.
 *
 * @details A terminal outfall's pipe discharge accumulates into the node's
 *          `inflow` accumulator (water arriving from the connecting conduit),
 *          NOT its `outflow` accumulator (which stays ~0 except on backflow).
 *          The pre-fix `transferOutfallDischarges` read `nodes.outflow`, so the
 *          normal discharge was silently dropped — it never reached the 2D mesh
 *          and the coupled 1D+2D mass balance leaked it every step.
 *
 *          This test builds a 1D junction fed by a steady inflow, draining
 *          through a conduit to a FREE outfall that is coupled to a small 2D
 *          mesh. With the fix the outfall discharge is injected as a source into
 *          the coupled cell(s): the mesh wets, the 2D mass balance records the
 *          discharge under `outfall_in`, and BOTH the 2D surface continuity and
 *          the 1D routing continuity close. On the pre-fix code the mesh stays
 *          dry (peak depth ~0) and `outfall_in` ~0, so the assertions below fail.
 *
 *          Tailwater feedback (updateOutfallBoundaries → setAllOutfallDepths)
 *          throttles the discharge as the 2D cell fills, so the depth
 *          equilibrates rather than growing unbounded — the two-way coupling.
 *
 *          Needs the full 2D module (OPENSWMM_BUILD_2D); runs the real coupled
 *          engine through the public C API. Inputs and a mass-balance summary
 *          are written to ./outfall_coupling_out/ (the test's working dir is the
 *          repo's tests/unit/engine/data), so a reviewer can inspect them — no
 *          temp files (project convention).
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_gw2d.h>
#include <openswmm/engine/openswmm_massbalance.h>
#include <openswmm/engine/openswmm_nodes.h>

namespace fs = std::filesystem;

namespace {

/**
 * @brief Construct the baseline SI outfall-to-surface deck.
 *
 * Coupling uses vertex zero with coefficient 0.7 and authored area 2.5 m2; no file writing, model
 * validation or run occurs.
 * @return Owned CMS/DYNWAVE half-hour deck with 0.05 m3/s inflow, 50 m pipe and two-triangle 20 m
 *     square pan mapped at O1.
 */
std::string build_outfall_model() {
    return "[OPTIONS]\n"
           "FLOW_UNITS           CMS\n"
           "FLOW_ROUTING         DYNWAVE\n"
           "START_DATE           01/01/2026\n"
           "START_TIME           00:00:00\n"
           "END_DATE             01/01/2026\n"
           "END_TIME             00:30:00\n"
           "REPORT_STEP          00:01:00\n"
           "ROUTING_STEP         2\n"
           "\n"
           "[JUNCTIONS]\n"
           ";;Name  Elev  MaxDepth  InitDepth  SurDepth  Aponded\n"
           "J1      1.0   5.0       0          0         0\n"
           "\n"
           "[OUTFALLS]\n"
           ";;Name  Elev  Type  Gated\n"
           "O1      0.0   FREE  NO\n"
           "\n"
           "[CONDUITS]\n"
           ";;Name  From  To  Length  Roughness  InOffset  OutOffset  InitFlow\n"
           "C1      J1    O1  50.0    0.013      0         0          0\n"
           "\n"
           "[XSECTIONS]\n"
           ";;Link  Shape     Geom1  Geom2  Geom3  Geom4  Barrels\n"
           "C1      CIRCULAR  0.5    0      0      0      1\n"
           "\n"
           "[INFLOWS]\n"
           ";;Node  Constituent  Tseries  Type  Mfactor  Sfactor  Baseline\n"
           "J1      FLOW         \"\"       FLOW  1.0      1.0      0.05\n"
           "\n"
           "[2D_OPTIONS]\n"
           "MAX_TIMESTEP     2\n"
           "DRY_DEPTH        0.002\n"
           "COUPLING_CD      0.7\n"
           "REPORT_2D        NO\n"
           "\n"
           "[2D_VERTICES]\n"
           ";;X      Y      Z\n"
           " 0.0    0.0   0.0\n" // v0 — coupled cell vertex
           "20.0    0.0   0.0\n" // v1
           "20.0   20.0   0.0\n" // v2
           " 0.0   20.0   0.0\n" // v3
           "\n"
           "[2D_TRIANGLES]\n"
           ";;V1  V2  V3  MANNINGS_N\n"
           "0     1   2   0.03\n"
           "0     2   3   0.03\n"
           "\n"
           "[2D_VERTEX_NODE_MAP]\n"
           ";;Vertex  Node  Cd   Area\n"
           "0         O1    0.7  2.5\n";
}

struct RunResult {
    bool ok = false;
    std::vector<std::string> warnings;
    int n_tri = 0;
    double peak_depth = 0.0;         // max per-cell 2D depth over the run (m)
    double cont_2d = 0.0;            // 2D surface continuity error (fraction)
    double cont_routing = 0.0;       // 1D routing continuity error (fraction)
    double outfall_in = 0.0;         // 2D ledger: 1D→2D outfall discharge (m³)
    double outfall_out = 0.0;        // 2D ledger: 2D→pipe withdrawal (m³, ~0 here)
    double gw_cont = 0.0;            // aquifer continuity error (fraction)
    double gw_infil = 0.0;           // aquifer ledger: infiltration received (m³)
    double gw_storage = 0.0;         // aquifer ledger: final storage (m³)
    double final_surface = 0.0;      // 2D ledger: final surface storage (m³)
    double to_2d = 0.0;              // 2D ledger: junction spill onto the mesh (m³)
    double to_1d = 0.0;              // 2D ledger: mesh drain into junctions (m³)
    double gw_node = 0.0;            // aquifer ledger: net to 1D nodes through their beds (m³)
    double routing_outflow_m3 = 0.0; // 1D ledger: cumulative outfall discharge (m³)
    double tracked_depth = 0.0;      // peak depth (m) of the node named to run_outfall_model
    double peak_conc = 0.0;          // peak cell concentration of species 0 (native units)
    double low_conc = 0.0;           // lowest wet-cell concentration of species 0 (0: never wet)
};

/**
 * @brief Run a retained outfall fixture and collect peak depth and continuity ledgers.
 *
 * Owns/destroys engine and loops without a guard. Samples positive-time peak depth meters, copies
 * warnings after initialization, then reads dimensionless continuity fractions and outfall exchange
 * volumes m3. Write/getter/end/report/close statuses are unchecked; terminal-step peak may not be
 * sampled. Files remain for review.
 *
 * @param[in] dir Existing writable artifact directory; this helper does not create it.
 * @param[in] model Complete model text, default build_outfall_model; overwrites fixed
 *     outfall_coupling artifacts.
 * @param[in] tracked_node Optional node ID whose peak depth over the run is returned in
 *     tracked_depth; an unknown ID is ignored.
 * @return Owned result; ok=false on open/init/inactive/start refusal, otherwise true even after a
 *     step error.
 */
RunResult run_outfall_model(const fs::path& dir, const std::string& model = build_outfall_model(),
                            const char* tracked_node = nullptr) {
    RunResult r;
    const fs::path inp = dir / "outfall_coupling.inp";
    const fs::path rpt = dir / "outfall_coupling.rpt";
    const fs::path out = dir / "outfall_coupling.out";
    {
        std::ofstream f(inp);
        f << model;
    }

    SWMM_Engine eng = swmm_engine_create();
    if (swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                         nullptr) != SWMM_OK) {
        swmm_engine_destroy(eng);
        return r;
    }
    if (swmm_engine_initialize(eng) != SWMM_OK) {
        swmm_engine_close(eng);
        swmm_engine_destroy(eng);
        return r;
    }
    for (int i = 0; i < swmm_get_warning_count(eng); ++i)
        r.warnings.emplace_back(swmm_get_warning_at(eng, i));
    int active = 0;
    swmm_2d_is_active(eng, &active);
    if (!active) {
        swmm_engine_close(eng);
        swmm_engine_destroy(eng);
        return r;
    }
    swmm_2d_triangle_count(eng, &r.n_tri);

    if (swmm_engine_start(eng, 1) != SWMM_OK) {
        swmm_engine_close(eng);
        swmm_engine_destroy(eng);
        return r;
    }

    std::vector<double> depths(static_cast<std::size_t>(r.n_tri));
    const int tracked = tracked_node ? swmm_node_index(eng, tracked_node) : -1;
    int n_species = 0;
    swmm_2d_species_count(eng, &n_species);
    std::vector<double> conc(static_cast<std::size_t>(n_species > 0 ? r.n_tri : 0));
    double elapsed = 0.0;
    bool step_failed = false;
    while (true) {
        if (swmm_engine_step(eng, &elapsed) != SWMM_OK) {
            step_failed = true;
            break;
        }
        if (elapsed <= 0.0)
            break;
        if (swmm_2d_get_depths_bulk(eng, depths.data()) == SWMM_OK) {
            for (double d : depths)
                r.peak_depth = std::max(r.peak_depth, d);
        }
        if (tracked >= 0) {
            double d = 0.0;
            if (swmm_node_get_depth(eng, tracked, &d) == SWMM_OK)
                r.tracked_depth = std::max(r.tracked_depth, d);
        }
        if (n_species > 0 &&
            swmm_2d_get_cell_conc(eng, 0, conc.data(), r.n_tri, nullptr) == SWMM_OK) {
            for (double c : conc) {
                r.peak_conc = std::max(r.peak_conc, c);
                // A cell at or below the dry depth reports 0.
                if (c > 0.0)
                    r.low_conc = r.low_conc > 0.0 ? std::min(r.low_conc, c) : c;
            }
        }
    }

    swmm_engine_end(eng);
    swmm_2d_get_continuity_error(eng, &r.cont_2d);
    swmm_get_routing_continuity_error(eng, &r.cont_routing);
    {
        double ft3 = 0.0; // the routing ledger is kept in ft3 whatever the project units
        swmm_get_routing_total(eng, SWMM_ROUTING_OUTFLOW, &ft3);
        r.routing_outflow_m3 = ft3 * 0.028316846592;
    }

    // 2D ledger terms (outfall_in proves the discharge actually reached 2D).
    double init_s = 0, final_s = 0, rain = 0, c12 = 0, c21 = 0, ofin = 0, ofout = 0, bin = 0,
           bout = 0, evap = 0;
    swmm_2d_get_mass_balance(eng, &init_s, &final_s, &rain, &c12, &c21, &ofin, &ofout, &bin, &bout,
                             &evap);
    r.outfall_in = ofin;
    r.outfall_out = ofout;
    r.final_surface = final_s;
    r.to_2d = c12;
    r.to_1d = c21;
    swmm_gw2d_get_continuity_error(eng, &r.gw_cont);
    swmm_gw2d_get_ledger(eng, SWMM_GW2D_LED_INFIL_IN, &r.gw_infil);
    swmm_gw2d_get_ledger(eng, SWMM_GW2D_LED_STORAGE, &r.gw_storage);
    swmm_gw2d_get_ledger(eng, SWMM_GW2D_LED_NODE, &r.gw_node);

    swmm_engine_report(eng);
    swmm_engine_close(eng);
    swmm_engine_destroy(eng);
    r.ok = !step_failed;
    return r;
}

/**
 * @brief Deck for an outfall with no incident hydraulic link.
 *
 * Starts from build_outfall_model: J1-C1-O1 stays as the network's outlet but receives no inflow
 * and O1 is not mapped; outfall O2 has no link, is mapped at the centroid of triangle 1 and is fed
 * by an [INFLOWS] baseline and, optionally, a 1 ha impervious subcatchment under 36 mm/h.
 *
 * @param[in] routing FLOW_ROUTING value (DYNWAVE or FV).
 * @param[in] o2_baseline [INFLOWS] baseline at O2 (m3/s); negative is a withdrawal at the boundary.
 * @param[in] with_subcatchment Add the rain gage, time series and subcatchment draining to O2.
 * @param[in] initial_depth Initial depth (m) of both mesh cells; 0 leaves them dry.
 * @param[in] tss_mg_l Positive: declare pollutant TSS and give the O2 baseline this
 *     concentration (mg/L); 0 declares no pollutant.
 * @return Owned deck text.
 * @throws std::runtime_error A base-deck fragment it rewrites is missing.
 */
std::string build_linkless_outfall_model(const std::string& routing, double o2_baseline,
                                         bool with_subcatchment, double initial_depth,
                                         double tss_mg_l = 0.0) {
    std::string model = build_outfall_model();
    auto replace_once = [&model](const std::string& from, const std::string& to) {
        const auto at = model.find(from);
        if (at == std::string::npos)
            throw std::runtime_error("base outfall deck lacks: " + from);
        model.replace(at, from.size(), to);
    };
    replace_once("FLOW_ROUTING         DYNWAVE", "FLOW_ROUTING         " + routing);
    replace_once("O1      0.0   FREE  NO\n", "O1      0.0   FREE  NO\nO2      0.0   FREE  NO\n");
    {
        std::ostringstream row;
        row << "O2      FLOW         \"\"       FLOW  1.0      1.0      " << std::setprecision(6)
            << o2_baseline << "\n";
        if (tss_mg_l > 0.0)
            row << "O2      TSS          \"\"       CONCEN  1.0    1.0      " << tss_mg_l << "\n";
        replace_once("J1      FLOW         \"\"       FLOW  1.0      1.0      0.05\n", row.str());
    }
    if (tss_mg_l > 0.0)
        replace_once(
            "[INFLOWS]\n",
            "[POLLUTANTS]\n"
            ";;Name  Units  Crain  Cgw  Crdii  Kdecay  SnowOnly  CoPollut  CoFrac  Cdwf  Cinit\n"
            "TSS     MG/L   0      0    0      0       NO        *         0       0     0\n"
            "\n[INFLOWS]\n");
    replace_once("[2D_VERTEX_NODE_MAP]\n;;Vertex  Node  Cd   Area\n0         O1    0.7  2.5\n",
                 "[2D_TRIANGLE_NODE_MAP]\n;;Tri  Node  Cd   Area\n1      O2    0.7  2.5\n");
    if (initial_depth > 0.0) {
        std::ostringstream rows;
        rows << "0     1   2   0.03  " << initial_depth << "\n0     2   3   0.03  " << initial_depth
             << "\n";
        replace_once("0     1   2   0.03\n0     2   3   0.03\n", rows.str());
    }
    if (with_subcatchment)
        model += "\n[RAINGAGES]\n"
                 ";;Name  Format     Interval  SCF  Source\n"
                 "RG      INTENSITY  1:00      1.0  TIMESERIES TS\n"
                 "\n[TIMESERIES]\n"
                 "TS  0:00  36\n"
                 "TS  2:00  36\n"
                 "\n[SUBCATCHMENTS]\n"
                 ";;Name  Gage  Outlet  Area  %Imperv  Width  Slope  CurbLen\n"
                 "S1      RG    O2      1     100      100    1      0\n"
                 "\n[SUBAREAS]\n"
                 "S1  0.01  0.1  0  0  0  OUTLET\n"
                 "\n[INFILTRATION]\n"
                 "S1  3  0.5  4  7  0\n";
    return model;
}

/**
 * @brief Find an outfall's row in a report's 2D Outfall Tailwater Summary.
 *
 * @param[in] rpt Report file written by swmm_engine_report.
 * @param[in] node Outfall name as it leads the row.
 * @return The row text, or an empty string when the report, the summary or the row is missing.
 */
std::string tailwater_summary_row(const fs::path& rpt, const std::string& node) {
    std::ifstream in(rpt);
    std::string line;
    bool in_summary = false;
    int rules = 0; // the title's underline, then the next section's first line
    while (std::getline(in, line)) {
        if (line.find("2D Outfall Tailwater Summary") != std::string::npos) {
            in_summary = true;
            continue;
        }
        if (!in_summary)
            continue;
        if (line.find("****") != std::string::npos && ++rules > 1)
            break;
        if (line.rfind("  " + node + " ", 0) == 0)
            return line;
    }
    return {};
}

} // namespace

class OutfallCoupling2DTest : public ::testing::Test {
protected:
    fs::path dir_;
    /**
     * @brief Create the reviewable outfall_coupling_out artifact directory.
     *
     * Sets dir_ relative to the test working directory and creates missing directories with the
     * throwing filesystem overload. Existing files are retained; no engine or input file is created
     * here.
     */
    void SetUp() override {
        // User-visible output dir (working dir is tests/unit/engine/data).
        dir_ = fs::path("outfall_coupling_out");
        fs::create_directories(dir_);
    }
};

// Disconnected outfalls may remain in imported models and auto-generated maps.
// They stay coupled one way (discharge only), with one named warning per node;
// an unfed one exchanges nothing, so it neither dilutes a valid outfall's donor
// reservation nor changes its hydraulic run.
TEST_F(OutfallCoupling2DTest, DisconnectedOutfallMappingsWarnOnceAndDoNotChangeValidExchange) {
    const auto baseline = run_outfall_model(dir_);
    ASSERT_TRUE(baseline.ok);
    for (const std::string mapping : {"vertex", "cell", "both", "only_disconnected"}) {
        SCOPED_TRACE(mapping);
        auto model = build_outfall_model();
        const auto section = model.find("[OUTFALLS]\n") + std::string("[OUTFALLS]\n").size();
        model.insert(section, "UNCONNECTED 0 FREE NO\n");
        if (mapping == "vertex" || mapping == "both")
            model += "1 UNCONNECTED 0.65 1\n2 UNCONNECTED 0.65 1\n";
        if (mapping == "cell" || mapping == "both")
            model += "[2D_TRIANGLE_NODE_MAP]\n0 UNCONNECTED 0.65 1\n";
        if (mapping == "only_disconnected") {
            const auto row = model.find("0         O1    0.7  2.5");
            ASSERT_NE(row, std::string::npos);
            model.replace(row, std::string("0         O1    0.7  2.5").size(),
                          "0 UNCONNECTED 0.65 1");
        }
        const auto case_dir = dir_ / ("disconnected_" + mapping);
        fs::create_directories(case_dir);
        const auto result = run_outfall_model(case_dir, model);
        ASSERT_TRUE(result.ok) << "disconnected coupling must not abort initialization/run";
        ASSERT_EQ(result.n_tri, baseline.n_tri);
        int warnings = 0;
        for (const auto& warning : result.warnings) {
            if (warning.find("outfall 'UNCONNECTED' has no incident hydraulic link") ==
                std::string::npos)
                continue;
            ++warnings;
            EXPECT_NE(warning.find("one-way"), std::string::npos);
            EXPECT_EQ(warning.find("ignored"), std::string::npos);
        }
        EXPECT_EQ(warnings, 1);
        if (mapping == "only_disconnected") {
            EXPECT_DOUBLE_EQ(result.peak_depth, 0.0);
            EXPECT_DOUBLE_EQ(result.outfall_in, 0.0);
            EXPECT_DOUBLE_EQ(result.outfall_out, 0.0);
        } else {
            EXPECT_DOUBLE_EQ(result.peak_depth, baseline.peak_depth);
            EXPECT_DOUBLE_EQ(result.outfall_in, baseline.outfall_in);
            EXPECT_DOUBLE_EQ(result.outfall_out, baseline.outfall_out);
            EXPECT_DOUBLE_EQ(result.cont_2d, baseline.cont_2d);
            EXPECT_DOUBLE_EQ(result.cont_routing, baseline.cont_routing);
        }
    }
}

// An outfall with no incident link, fed by a subcatchment and an [INFLOWS] baseline,
// delivers that inflow onto its mapped cell: the 2D ledger's outfall_in equals the
// 1D routing outflow, nothing is withdrawn, both ledgers close, and the one warning
// names a one-way coupling. Before 2026-12 the mapping was ignored and the runoff
// left the model as 1D external outflow without ever reaching the mesh.
TEST_F(OutfallCoupling2DTest, LinklessOutfallDischargesItsInflowOntoTheMesh) {
    for (const std::string routing : {"DYNWAVE", "FV"}) {
        SCOPED_TRACE(routing);
        const auto case_dir = dir_ / ("linkless_" + routing);
        fs::create_directories(case_dir);
        const auto r = run_outfall_model(
            case_dir, build_linkless_outfall_model(routing, 0.02, true, 0.0), "O2");
        ASSERT_TRUE(r.ok) << "a linkless coupled outfall must not abort the run";
        int one_way = 0;
        for (const auto& warning : r.warnings) {
            EXPECT_EQ(warning.find("coupling ignored for outfall"), std::string::npos) << warning;
            if (warning.find("outfall 'O2' has no incident hydraulic link") != std::string::npos)
                ++one_way;
        }
        EXPECT_EQ(one_way, 1);
        // 0.02 m3/s for 1800 s plus about 24.7 m3 of runoff: all of it on the mesh.
        EXPECT_GT(r.outfall_in, 50.0) << "the outfall's inflow did not reach the mesh";
        EXPECT_NEAR(r.outfall_in, r.routing_outflow_m3, 1e-6 * r.routing_outflow_m3)
            << "the mesh received a different volume from what the 1D booked at the outfall";
        EXPECT_DOUBLE_EQ(r.outfall_out, 0.0);
        EXPECT_GT(r.peak_depth, 0.05);
        EXPECT_LT(std::abs(r.cont_2d), 0.05) << "2D continuity: " << r.cont_2d;
        EXPECT_LT(std::abs(r.cont_routing), 0.05) << "routing continuity: " << r.cont_routing;
    }
}

// The surface is not a linkless outfall's tailwater and cannot drain into it: with a
// metre of water standing on its cell the outfall still reports a zero depth, still
// delivers its inflow, and the withdrawal ledger stays at zero.
TEST_F(OutfallCoupling2DTest, LinklessOutfallTakesNoTailwaterAndNeverWithdraws) {
    for (const std::string routing : {"DYNWAVE", "FV"}) {
        SCOPED_TRACE(routing);
        const auto case_dir = dir_ / ("linkless_wet_" + routing);
        fs::create_directories(case_dir);
        const auto r = run_outfall_model(
            case_dir, build_linkless_outfall_model(routing, 0.02, false, 1.0), "O2");
        ASSERT_TRUE(r.ok);
        EXPECT_GT(r.peak_depth, 0.9);
        EXPECT_LT(r.tracked_depth, 1e-9) << "the wet mesh became the linkless outfall's tailwater";
        EXPECT_GT(r.outfall_in, 30.0);
        EXPECT_NEAR(r.outfall_in, r.routing_outflow_m3, 1e-6 * r.routing_outflow_m3);
        EXPECT_DOUBLE_EQ(r.outfall_out, 0.0);
        EXPECT_LT(std::abs(r.cont_2d), 0.05) << "2D continuity: " << r.cont_2d;
        // Its zero tailwater hours are by design, and the report says so (owner, 2026-12-26).
        const auto row = tailwater_summary_row(case_dir / "outfall_coupling.rpt", "O2");
        ASSERT_FALSE(row.empty()) << "O2 missing from the 2D Outfall Tailwater Summary";
        EXPECT_NE(row.find("discharge only"), std::string::npos) << row;
    }
}

// A negative inflow at a linkless coupled outfall has no link to carry mesh water into
// the network: it is not drawn from the mesh, and the run does not abort.
TEST_F(OutfallCoupling2DTest, LinklessOutfallNegativeInflowIsNotDrawnFromTheMesh) {
    for (const std::string routing : {"DYNWAVE", "FV"}) {
        SCOPED_TRACE(routing);
        const auto case_dir = dir_ / ("linkless_negative_" + routing);
        fs::create_directories(case_dir);
        const auto r = run_outfall_model(
            case_dir, build_linkless_outfall_model(routing, -0.01, false, 1.0), "O2");
        ASSERT_TRUE(r.ok) << "a negative lateral at a discharge-only outfall must not abort";
        EXPECT_DOUBLE_EQ(r.outfall_in, 0.0);
        EXPECT_DOUBLE_EQ(r.outfall_out, 0.0);
        EXPECT_LT(std::abs(r.cont_2d), 0.05) << "2D continuity: " << r.cont_2d;
    }
}

// The delivered water carries the outfall's mixed concentration, as a pipe discharge
// does: a 100 mg/L baseline at a linkless outfall puts water of about 100 mg/L on its
// cell (the cell readout runs about 2% high in both routings while the cell fills).
TEST_F(OutfallCoupling2DTest, LinklessOutfallCarriesItsPollutantOntoTheMesh) {
    for (const std::string routing : {"DYNWAVE", "FV"}) {
        SCOPED_TRACE(routing);
        const auto case_dir = dir_ / ("linkless_tss_" + routing);
        fs::create_directories(case_dir);
        const auto r = run_outfall_model(
            case_dir, build_linkless_outfall_model(routing, 0.02, false, 0.0, 100.0), "O2");
        ASSERT_TRUE(r.ok);
        EXPECT_GT(r.outfall_in, 30.0);
        EXPECT_NEAR(r.peak_conc, 100.0, 0.1) << "the outfall's pollutant did not reach its cell";
        EXPECT_LT(std::abs(r.cont_2d), 0.05) << "2D continuity: " << r.cont_2d;
    }
}

// A constant 100 mg/L discharge must leave every wet cell at 100 mg/L: water a cell passes on
// carries the concentration the cell holds. The discharge's water reaches its cell before the 1D
// quality step; when its species waited for that step while the surface advanced, the cell sent
// water short of its species to its neighbour and kept the excess (102.1 and 95.2 mg/L).
TEST_F(OutfallCoupling2DTest, OutfallPollutantStaysUniformAcrossTheMesh) {
    for (const std::string routing : {"DYNWAVE", "FV"}) {
        SCOPED_TRACE(routing);
        const auto case_dir = dir_ / ("uniform_tss_" + routing);
        fs::create_directories(case_dir);
        const auto r = run_outfall_model(
            case_dir, build_linkless_outfall_model(routing, 0.02, false, 0.0, 100.0), "O2");
        ASSERT_TRUE(r.ok);
        EXPECT_NEAR(r.peak_conc, 100.0, 0.1) << "a cell held more than the discharge carried";
        EXPECT_NEAR(r.low_conc, 100.0, 0.1) << "a cell held less than the discharge carried";
    }
}

// The bug regression: a coupled outfall's pipe discharge must reach the 2D mesh.
// Pre-fix (read of nodes.outflow≈0) leaves the mesh dry and outfall_in at 0.
TEST_F(OutfallCoupling2DTest, OutfallDischargeReaches2DAndContinuityCloses) {
    RunResult r = run_outfall_model(dir_);

    ASSERT_TRUE(r.ok) << "coupled outfall run failed";
    ASSERT_EQ(r.n_tri, 2);
    // A piped outfall takes its tailwater from the surface: no discharge-only label.
    const auto row = tailwater_summary_row(dir_ / "outfall_coupling.rpt", "O1");
    ASSERT_FALSE(row.empty()) << "O1 missing from the 2D Outfall Tailwater Summary";
    EXPECT_EQ(row.find("discharge only"), std::string::npos) << row;

    // (1) The discharge wetted the 2D mesh. Pre-fix: ~0.
    EXPECT_GT(r.peak_depth, 0.1) << "outfall discharge did not reach the 2D mesh (peak depth "
                                 << r.peak_depth
                                 << " m) — the transferOutfallDischarges bug is back";

    // (2) The 2D ledger recorded the discharge under outfall_in. Pre-fix: ~0.
    EXPECT_GT(r.outfall_in, 0.0) << "2D mass balance recorded no outfall inflow";

    // Pure discharge run: no surface→pipe withdrawal expected.
    EXPECT_NEAR(r.outfall_out, 0.0, 1e-6 * std::max(r.outfall_in, 1.0))
        << "unexpected outfall withdrawal: " << r.outfall_out;

    // (3) Both continuity ledgers close. The new outfall_in/outfall_out terms +
    //     the legacy-faithful 1D backflow booking keep each side conservative.
    EXPECT_LT(std::abs(r.cont_2d), 0.05) << "2D surface continuity error too large: " << r.cont_2d;
    EXPECT_LT(std::abs(r.cont_routing), 0.05)
        << "1D routing continuity error too large: " << r.cont_routing;

    // Persist a human-readable summary for review (no temp files).
    std::ofstream csv(dir_ / "outfall_coupling_massbalance.csv");
    csv << "metric,value\n"
        << "n_triangles," << r.n_tri << "\n"
        << "peak_2d_depth_m," << r.peak_depth << "\n"
        << "outfall_in_m3," << r.outfall_in << "\n"
        << "outfall_out_m3," << r.outfall_out << "\n"
        << "continuity_2d_frac," << r.cont_2d << "\n"
        << "continuity_routing_frac," << r.cont_routing << "\n";
}

// A 2D aquifer under the pan at second order with the two-stage RK2 scheme: the outfall operator
// runs between the marcher's two-stage advances, so the discharge reaches the surface and the
// aquifer and every ledger closes. (HANCOCK, the default, couples in one stage; the node-bed test
// below runs it.)
TEST_F(OutfallCoupling2DTest, SecondOrderAquiferAcceptsOutfallDischargeAndClosesEveryLedger) {
    auto model = [](int order) {
        auto text = build_outfall_model();
        const std::string at = "[2D_OPTIONS]\n";
        text.insert(text.find(at) + at.size(),
                    "MOMENTUM_EQUATION FULL_SWE\nLTS_TIERS 1\nRECONSTRUCTION_ORDER " +
                        std::to_string(order) + (order == 2 ? "\nORDER2_TIME_SCHEME RK2\n" : "\n"));
        return text + "\n[2D_INFILTRATION_DEFAULTS]\n*  CONSTANT  40.0  -  -  -  -\n\n"
                      "[2D_AQUIFER_OPTIONS]\nCLOSURE CLOSED_FORM\nNODE_ENROLMENT ROWS\n"
                      "LINK_SEEPAGE NONE\n\n"
                      "[2D_AQUIFER]\n*  36.0  1.0  0.45  0.10  2.0  HG0 0.3\n";
    };
    const RunResult second = run_outfall_model(dir_, model(2));
    const RunResult first = run_outfall_model(dir_, model(1));
    ASSERT_TRUE(second.ok) << "second-order aquifer run with a coupled outfall failed";
    ASSERT_TRUE(first.ok);
    EXPECT_TRUE(std::any_of(second.warnings.begin(), second.warnings.end(), [](const auto& w) {
        return w.find("Coupled groundwater SSP-RK2") != std::string::npos;
    }));
    EXPECT_GT(second.outfall_in, 1.0);
    EXPECT_GT(second.gw_infil, 0.1);
    EXPECT_LT(std::abs(second.cont_2d), 1e-6) << second.cont_2d;
    EXPECT_LT(std::abs(second.gw_cont), 1e-6) << second.gw_cont;
    EXPECT_LT(std::abs(second.cont_routing), 0.05) << second.cont_routing;
    // The same deck at first order: the two orders agree on where the water went.
    EXPECT_NEAR(second.outfall_in, first.outfall_in, 0.02 * first.outfall_in);
    EXPECT_NEAR(second.gw_infil, first.gw_infil, 0.05 * first.gw_infil);
    EXPECT_NEAR(second.final_surface, first.final_surface, 0.05 * first.final_surface + 1e-3);
    std::ofstream csv(dir_ / "outfall_aquifer_order2.csv");
    csv << std::setprecision(17) << "metric,order2,order1\n"
        << "outfall_in_m3," << second.outfall_in << ',' << first.outfall_in << "\n"
        << "aquifer_infiltration_m3," << second.gw_infil << ',' << first.gw_infil << "\n"
        << "aquifer_storage_m3," << second.gw_storage << ',' << first.gw_storage << "\n"
        << "final_surface_m3," << second.final_surface << ',' << first.final_surface << "\n"
        << "continuity_2d_frac," << second.cont_2d << ',' << first.cont_2d << "\n"
        << "continuity_aquifer_frac," << second.gw_cont << ',' << first.gw_cont << "\n"
        << "continuity_routing_frac," << second.cont_routing << ',' << first.cont_routing << "\n";
}

// The same aquifer with the pan mapped to the junction, under RK2: the junction exchange fires in
// both stages of every step and is averaged with it. A ponded pan drains into the junction, and a
// surcharged junction spills onto a dry pan.
TEST_F(OutfallCoupling2DTest, SecondOrderAquiferJunctionDrainAndSpillCloseEveryLedger) {
    auto model = [](int order, bool spill, bool aquifer = true) {
        auto text = build_outfall_model();
        auto replace = [&](const std::string& a, const std::string& b) {
            const auto at = text.find(a);
            ASSERT_NE(at, std::string::npos) << a;
            text.replace(at, a.size(), b);
        };
        replace("0         O1    0.7  2.5\n", "0         J1    0.7  0.2\n");
        replace("[2D_OPTIONS]\n", "[2D_OPTIONS]\nMOMENTUM_EQUATION FULL_SWE\nLTS_TIERS 1\n"
                                  "RECONSTRUCTION_ORDER " +
                                      std::to_string(order) +
                                      (order == 2 ? "\nORDER2_TIME_SCHEME RK2\n" : "\n"));
        if (spill) { // rim at the pan level, a pipe too small for the inflow
            replace("J1      1.0   5.0       0          0         0\n",
                    "J1      -2.0  2.0       0          0         0\n");
            replace("O1      0.0   FREE  NO\n", "O1      -2.5  FREE  NO\n");
            replace("C1      CIRCULAR  0.5 ", "C1      CIRCULAR  0.15");
            replace("1.0      1.0      0.05\n", "1.0      1.0      0.2\n");
        } else { // ponded pan above a low junction, no inflow
            replace("J1      1.0   5.0       0          0         0\n",
                    "J1      -2.0  2.0       0          0         0\n");
            replace("O1      0.0   FREE  NO\n", "O1      -2.5  FREE  NO\n");
            replace("1.0      1.0      0.05\n", "1.0      1.0      0.0\n");
            replace("0     1   2   0.03\n0     2   3   0.03\n",
                    "0     1   2   0.03  0.3\n0     2   3   0.03  0.3\n");
        }
        if (!aquifer)
            return text;
        return text + "\n[2D_INFILTRATION_DEFAULTS]\n*  CONSTANT  40.0  -  -  -  -\n\n"
                      "[2D_AQUIFER_OPTIONS]\nCLOSURE CLOSED_FORM\nNODE_ENROLMENT ROWS\n"
                      "LINK_SEEPAGE NONE\n\n"
                      "[2D_AQUIFER]\n*  36.0  1.0  0.45  0.10  2.0  HG0 0.3\n";
    };
    std::ofstream csv(dir_ / "junction_aquifer_order2.csv");
    csv << std::setprecision(17)
        << "case,order,to_1d_m3,to_2d_m3,aquifer_infiltration_m3,final_surface_m3,"
           "continuity_2d,continuity_aquifer,continuity_routing\n";
    for (bool spill : {false, true}) {
        RunResult runs[2];
        for (int order : {2, 1}) {
            auto& r = runs[2 - order];
            ASSERT_NO_FATAL_FAILURE(r = run_outfall_model(dir_, model(order, spill)));
            ASSERT_TRUE(r.ok) << (spill ? "spill" : "drain") << " order " << order;
            csv << (spill ? "spill," : "drain,") << order << ',' << r.to_1d << ',' << r.to_2d << ','
                << r.gw_infil << ',' << r.final_surface << ',' << r.cont_2d << ',' << r.gw_cont
                << ',' << r.cont_routing << "\n";
        }
        const auto& second = runs[0];
        const auto& first = runs[1];
        const RunResult surface = run_outfall_model(dir_, model(2, spill, false));
        ASSERT_TRUE(surface.ok);
        csv << (spill ? "spill" : "drain") << "-no-aquifer,2," << surface.to_1d << ','
            << surface.to_2d << ",0," << surface.final_surface << ',' << surface.cont_2d << ",0,"
            << surface.cont_routing << "\n";
        EXPECT_TRUE(std::any_of(second.warnings.begin(), second.warnings.end(), [](const auto& w) {
            return w.find("Coupled groundwater SSP-RK2") != std::string::npos;
        }));
        EXPECT_LT(std::abs(second.cont_2d), 1e-6) << second.cont_2d;
        EXPECT_LT(std::abs(second.gw_cont), 1e-6) << second.gw_cont;
        // The 1D side is the same solver at both orders; the fast drain floods the small
        // junction and strains its continuity alike in the runs (-0.017 and -0.033 % in the
        // drain case, equal to six digits in the spill case).
        EXPECT_NEAR(second.cont_routing, first.cont_routing, 0.02);
        EXPECT_GT(second.gw_infil, 0.1);
        const double moved = spill ? second.to_2d : second.to_1d;
        const double reference = spill ? first.to_2d : first.to_1d;
        EXPECT_GT(moved, 1.0) << (spill ? "spill" : "drain");
        EXPECT_NEAR(moved, reference, 0.05 * reference) << (spill ? "spill" : "drain");
        // The pan empties within a few steps in the drain case, so the share that infiltrates
        // first is sensitive to the time integration; the total leaving the surface is not.
        EXPECT_NEAR(second.gw_infil, first.gw_infil, (spill ? 0.05 : 0.25) * first.gw_infil);
        if (!spill)
            EXPECT_NEAR(second.to_1d + second.gw_infil, first.to_1d + first.gw_infil,
                        1e-3 * first.to_1d);
    }
}

// G4: a junction enrolled in [2D_AQUIFER_NODE] also exchanges with the aquifer through its
// bed. Each stage samples that exchange from the table it starts from, and the
// step averages it with everything else.
TEST_F(OutfallCoupling2DTest, SecondOrderAquiferNodeBedClosesEveryLedger) {
    auto model = [](int order) {
        auto text = build_outfall_model();
        auto replace = [&](const std::string& a, const std::string& b) {
            const auto at = text.find(a);
            ASSERT_NE(at, std::string::npos) << a;
            text.replace(at, a.size(), b);
        };
        replace("0         O1    0.7  2.5\n", "0         J1    0.7  0.2\n");
        replace("[2D_OPTIONS]\n", "[2D_OPTIONS]\nMOMENTUM_EQUATION FULL_SWE\nLTS_TIERS 1\n"
                                  "RECONSTRUCTION_ORDER " +
                                      std::to_string(order) + "\n");
        // A low, nearly empty junction under a dry pan with a high water table: the aquifer
        // drains through the junction's bed and the pipe carries it away. (A ponded pan would
        // flood this small junction and reverse the bed flow part of the time, which makes the
        // net volume a poor quantity to compare between orders.)
        replace("J1      1.0   5.0       0          0         0\n",
                "J1      -2.0  2.0       0          0         0\n");
        replace("O1      0.0   FREE  NO\n", "O1      -2.5  FREE  NO\n");
        replace("1.0      1.0      0.05\n", "1.0      1.0      0.0\n");
        return text + "\n[2D_AQUIFER_OPTIONS]\nCLOSURE CLOSED_FORM\nNODE_ENROLMENT ROWS\n"
                      "LINK_SEEPAGE NONE\n\n"
                      "[2D_AQUIFER]\n*  36.0  3.0  0.45  0.10  2.0  HG0 2.5\n\n"
                      "[2D_AQUIFER_NODE]\nJ1  1\n";
    };
    std::ofstream csv(dir_ / "node_bed_aquifer_order2.csv");
    csv << std::setprecision(17)
        << "order,to_1d_m3,aquifer_infiltration_m3,aquifer_to_nodes_m3,final_surface_m3,"
           "continuity_2d,continuity_aquifer,continuity_routing\n";
    RunResult runs[2];
    for (int order : {2, 1}) {
        auto& r = runs[2 - order];
        ASSERT_NO_FATAL_FAILURE(r = run_outfall_model(dir_, model(order)));
        ASSERT_TRUE(r.ok) << "order " << order;
        csv << order << ',' << r.to_1d << ',' << r.gw_infil << ',' << r.gw_node << ','
            << r.final_surface << ',' << r.cont_2d << ',' << r.gw_cont << ',' << r.cont_routing
            << "\n";
    }
    const auto& second = runs[0];
    const auto& first = runs[1];
    EXPECT_NE(first.gw_node, 0) << "the deck does not exercise the node bed";
    EXPECT_NE(second.gw_node, 0);
    EXPECT_LT(std::abs(second.cont_2d), 1e-6) << second.cont_2d;
    EXPECT_LT(std::abs(second.gw_cont), 1e-6) << second.gw_cont;
    // The 1D side is the same solver at both orders and shows the same residual on this deck.
    EXPECT_NEAR(second.cont_routing, first.cont_routing, 1e-3);
    EXPECT_GT(second.gw_node, 0.1); // the aquifer drained into the junction
    EXPECT_NEAR(second.gw_node, first.gw_node, 0.02 * std::abs(first.gw_node));
}

// ============================================================================
// Buried-outfall drain-recovery regression (the dry-threshold deadlock).
// ============================================================================
//
// The model above sits on a FLAT mesh at Z=0 matching the outfall invert, so
// bed_z == z_inv and the wet/dry-gate bug never fires. The real failure needs a
// BURIED outfall: the 2D cell bed (ground surface) is ABOVE the outfall invert
// because the pipe daylights at the surface (the common physical case). Here the
// patch sits at Z=3.0 m while O1's invert is 0.0 m.
//
// Pre-fix, updateOutfallBoundaries gated the 2D tailwater override on a private
// 0.1 mm threshold — smaller than the 2D solver's own dry_depth. After the storm
// the patch drains to a residual film at/just below dry_depth that the surface
// solver treats as immovable (dry), yet the coupling still read it as wet and
// cached h_2d = bed_z + film ≈ 3 m as the outfall tailwater. That phantom 3 m
// stage pinned the downstream BC, so the upstream junction J1 could not drain
// below ~2 m (head 3 m − invert 1 m) — a deadlock, even though the surface is
// effectively dry.
//
// The fix shares the solver's dry_depth and ramps the override to zero at/below
// it (free discharge when dry), so once the patch drains the outfall frees and
// J1 empties. A two-phase inflow wets the patch, then stops so it drains; the
// NORMAL_FLOW outflow edges let the ponded water leave the domain.
/**
 * @brief Construct the elevated-pan transient buried-outfall regression deck.
 *
 * Builds text only; the model must still be written, opened and run to exercise dry-film tailwater
 * release.
 * @return Owned one-hour CMS model with the mapped pan bed at 3 m, a ramped 0.05 m3/s initial
 *     inflow and later shutoff.
 */
std::string build_buried_outfall_model() {
    return "[OPTIONS]\n"
           "FLOW_UNITS           CMS\n"
           "FLOW_ROUTING         DYNWAVE\n"
           "START_DATE           01/01/2026\n"
           "START_TIME           00:00:00\n"
           "END_DATE             01/01/2026\n"
           "END_TIME             01:00:00\n"
           "REPORT_STEP          00:01:00\n"
           "ROUTING_STEP         2\n"
           "\n"
           "[JUNCTIONS]\n"
           ";;Name  Elev  MaxDepth  InitDepth  SurDepth  Aponded\n"
           "J1      1.0   5.0       0          0         0\n"
           "\n"
           "[OUTFALLS]\n"
           ";;Name  Elev  Type  Gated\n"
           "O1      0.0   FREE  NO\n"
           "\n"
           "[CONDUITS]\n"
           ";;Name  From  To  Length  Roughness  InOffset  OutOffset  InitFlow\n"
           "C1      J1    O1  50.0    0.013      0         0          0\n"
           "\n"
           "[XSECTIONS]\n"
           ";;Link  Shape     Geom1  Geom2  Geom3  Geom4  Barrels\n"
           "C1      CIRCULAR  0.5    0      0      0      1\n"
           "\n"
           "[INFLOWS]\n"
           ";;Node  Constituent  Tseries  Type  Mfactor  Sfactor  Baseline\n"
           "J1      FLOW         IN_TS    FLOW  1.0      1.0\n"
           "\n"
           "[TIMESERIES]\n"
           ";;Name  Time   Value      (0.05 CMS for 10 min, then off so the patch drains)\n"
           "IN_TS   0:00   0.05\n"
           "IN_TS   0:10   0.05\n"
           "IN_TS   0:11   0.0\n"
           "IN_TS   1:00   0.0\n"
           "\n"
           "[2D_OPTIONS]\n"
           "MAX_TIMESTEP     2\n"
           "DRY_DEPTH        0.002\n"
           "COUPLING_CD      0.7\n"
           "REPORT_2D        NO\n"
           "\n"
           "[2D_VERTICES]\n"
           ";;X      Y      Z   (flat patch elevated 3 m above the outfall invert)\n"
           " 0.0    0.0   3.0\n" // v0 — coupled cell vertex (bed_z = 3 m > z_inv = 0)
           "20.0    0.0   3.0\n" // v1
           "20.0   20.0   3.0\n" // v2
           " 0.0   20.0   3.0\n" // v3
           "\n"
           "[2D_TRIANGLES]\n"
           ";;V1  V2  V3  MANNINGS_N\n"
           "0     1   2   0.03\n" // T0
           "0     2   3   0.03\n" // T1
           "\n"
           "[2D_BOUNDARY_CONDITIONS]\n"
           ";;TRI  EDGE  TYPE         SLOPE   (open edges away from v0 so the patch drains)\n"
           "0      0     NORMAL_FLOW  0.05\n" // T0 edge0 = v1-v2 (right, x=20)
           "1      0     NORMAL_FLOW  0.05\n" // T1 edge0 = v2-v3 (top,   y=20)
           "\n"
           "[2D_VERTEX_NODE_MAP]\n"
           ";;Vertex  Node  Cd   Area\n"
           "0         O1    0.7  2.5\n";
}

struct BuriedRunResult {
    bool ok = false;
    double peak_depth = 0.0;       // max per-cell 2D depth over the run (m)
    double final_j1_depth = 0.0;   // upstream junction depth at the last step (m)
    double final_o1_depth = 0.0;   // outfall node depth at the last step (m)
    double final_cell_depth = 0.0; // coupled-cell 2D depth at the last step (m)
    double cont_2d = 0.0;
    double cont_routing = 0.0;
};

/**
 * @brief Run the buried-outfall regression and snapshot final depths.
 *
 * Requires a nonempty active triangle mesh and J1/O1. Steps without a guard, remembers
 * triangle-zero depth after positive successful calls, then gets final J1/O1 project depths (meters
 * for this CMS deck). Owns/destroys the engine; stream/getter/end/report/close failures are not
 * separately surfaced and artifacts remain.
 *
 * @param[in] dir Existing writable artifact directory for overwritten fixed buried_outfall
 *     .inp/.rpt/.out files.
 * @return Owned peak/final depth meters and continuity fractions; ok=false on setup/lookup refusal,
 *     otherwise true even after a step error.
 */
BuriedRunResult run_buried_outfall_model(const fs::path& dir) {
    BuriedRunResult r;
    const fs::path inp = dir / "buried_outfall.inp";
    const fs::path rpt = dir / "buried_outfall.rpt";
    const fs::path out = dir / "buried_outfall.out";
    {
        std::ofstream f(inp);
        f << build_buried_outfall_model();
    }

    SWMM_Engine eng = swmm_engine_create();
    if (swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                         nullptr) != SWMM_OK) {
        swmm_engine_destroy(eng);
        return r;
    }
    if (swmm_engine_initialize(eng) != SWMM_OK) {
        swmm_engine_close(eng);
        swmm_engine_destroy(eng);
        return r;
    }
    int active = 0;
    swmm_2d_is_active(eng, &active);
    if (!active) {
        swmm_engine_close(eng);
        swmm_engine_destroy(eng);
        return r;
    }
    int n_tri = 0;
    swmm_2d_triangle_count(eng, &n_tri);
    const int j1 = swmm_node_index(eng, "J1");
    const int o1 = swmm_node_index(eng, "O1");
    if (j1 < 0 || o1 < 0) {
        swmm_engine_close(eng);
        swmm_engine_destroy(eng);
        return r;
    }

    if (swmm_engine_start(eng, 1) != SWMM_OK) {
        swmm_engine_close(eng);
        swmm_engine_destroy(eng);
        return r;
    }

    std::vector<double> depths(static_cast<std::size_t>(n_tri));
    double elapsed = 0.0;
    while (true) {
        if (swmm_engine_step(eng, &elapsed) != SWMM_OK || elapsed <= 0.0)
            break;
        if (swmm_2d_get_depths_bulk(eng, depths.data()) == SWMM_OK) {
            for (double d : depths)
                r.peak_depth = std::max(r.peak_depth, d);
            r.final_cell_depth = depths[0]; // T0 contains coupled vertex v0
        }
    }
    swmm_node_get_depth(eng, j1, &r.final_j1_depth);
    swmm_node_get_depth(eng, o1, &r.final_o1_depth);

    swmm_engine_end(eng);
    swmm_2d_get_continuity_error(eng, &r.cont_2d);
    swmm_get_routing_continuity_error(eng, &r.cont_routing);
    swmm_engine_report(eng);
    swmm_engine_close(eng);
    swmm_engine_destroy(eng);
    r.ok = true;
    return r;
}

// Pre-fix this deadlocks: the residual film pins the outfall at the ~3 m bed
// elevation and J1 cannot drain below ~2 m. Post-fix the outfall frees once the
// surface dries and J1 empties.
TEST_F(OutfallCoupling2DTest, BuriedOutfallFreesAndJunctionDrainsWhenSurfaceDries) {
    BuriedRunResult r = run_buried_outfall_model(dir_);

    ASSERT_TRUE(r.ok) << "buried-outfall coupled run failed";

    // (1) The storm wetted the patch above the dry threshold.
    EXPECT_GT(r.peak_depth, 0.002)
        << "outfall discharge never wetted the patch (peak depth " << r.peak_depth << " m)";

    // (2) After the inflow stops the patch drains to a near-dry film.
    EXPECT_LT(r.final_cell_depth, 0.05)
        << "coupled cell never drained (final depth " << r.final_cell_depth
        << " m) — cannot exercise the dry-gate path";

    // (3) THE BUG: with the surface dry the outfall must use free discharge,
    //     NOT the phantom ~3 m bed tailwater, so the upstream junction drains.
    //     Pre-fix J1 is pinned at ~2 m (head 3 m − invert 1 m).
    constexpr double bed_above_invert = 3.0; // bed_z (3 m) − z_inv (0 m)
    EXPECT_LT(r.final_j1_depth, 0.5)
        << "upstream junction did not drain (J1 depth " << r.final_j1_depth
        << " m) — the outfall is pinned by a phantom dry-film tailwater";
    EXPECT_LT(r.final_o1_depth, 0.5 * bed_above_invert)
        << "outfall stage pinned near bed elevation (O1 depth " << r.final_o1_depth
        << " m) instead of free discharge";

    // (4) Both continuity ledgers still close.
    EXPECT_LT(std::abs(r.cont_2d), 0.05) << "2D surface continuity error too large: " << r.cont_2d;
    EXPECT_LT(std::abs(r.cont_routing), 0.05)
        << "1D routing continuity error too large: " << r.cont_routing;

    std::ofstream csv(dir_ / "buried_outfall_massbalance.csv");
    csv << "metric,value\n"
        << "peak_2d_depth_m," << r.peak_depth << "\n"
        << "final_cell_depth_m," << r.final_cell_depth << "\n"
        << "final_j1_depth_m," << r.final_j1_depth << "\n"
        << "final_o1_depth_m," << r.final_o1_depth << "\n"
        << "continuity_2d_frac," << r.cont_2d << "\n"
        << "continuity_routing_frac," << r.cont_routing << "\n";
}

// ---------------------------------------------------------------------------
// Carved-vertex phantom-tailwater regression (Bellinge in miniature).
//
// GUI-written meshes place the outfall's coupling vertex at the pipe INVERT,
// below the surrounding terrain vertices. The pseudo-Laplacian vert_head
// averages neighbour CELL heads and ignores the vertex's own z, so on a
// bone-dry mesh the carved vertex reads vert_head ≈ terrain → phantom depth
// equal to the bed relief → updateOutfallBoundaries reported the outfall as
// wet (ramp_2d = 1) and pinned its stage at terrain level with ZERO water
// anywhere. Every outfall in the model then chokes/reverses from the first
// step, the network floods, and the 1D routing step collapses to its floor.
//
// The model here has NO inflow at all: everything must stay dry, and the
// outfall must keep its FREE (zero-depth) boundary. Pre-fix, O1's depth reads
// the bed relief (~1.33 m = mean neighbour-cell head above the carved vertex)
// the whole run, and the phantom tailwater drives backflow that withdraws
// water from an empty mesh (negative 2D storage).
TEST_F(OutfallCoupling2DTest, CarvedOutfallVertexStaysDryOnDryMesh) {
    const fs::path inp = dir_ / "carved_outfall.inp";
    const fs::path rpt = dir_ / "carved_outfall.rpt";
    {
        std::ofstream f(inp);
        f << "[OPTIONS]\n"
             "FLOW_UNITS           CMS\n"
             "FLOW_ROUTING         DYNWAVE\n"
             "START_DATE           01/01/2026\n"
             "START_TIME           00:00:00\n"
             "END_DATE             01/01/2026\n"
             "END_TIME             00:10:00\n"
             "REPORT_STEP          00:01:00\n"
             "ROUTING_STEP         2\n"
             "\n"
             "[JUNCTIONS]\n"
             ";;Name  Elev  MaxDepth  InitDepth  SurDepth  Aponded\n"
             "J1      1.0   5.0       0          0         0\n"
             "\n"
             "[OUTFALLS]\n"
             ";;Name  Elev  Type  Gated\n"
             "O1      0.0   FREE  NO\n"
             "\n"
             "[CONDUITS]\n"
             ";;Name  From  To  Length  Roughness  InOffset  OutOffset  InitFlow\n"
             "C1      J1    O1  50.0    0.013      0         0          0\n"
             "\n"
             "[XSECTIONS]\n"
             ";;Link  Shape     Geom1  Geom2  Geom3  Geom4  Barrels\n"
             "C1      CIRCULAR  0.5    0      0      0      1\n"
             "\n"
             "[2D_OPTIONS]\n"
             "MAX_TIMESTEP     2\n"
             "DRY_DEPTH        0.002\n"
             "COUPLING_CD      0.7\n"
             "REPORT_2D        NO\n"
             "\n"
             // v0 is the outfall vertex, carved 2 m below the surrounding terrain
             // (mimics a GUI mesh that stamps the pipe invert into the vertex).
             "[2D_VERTICES]\n"
             ";;X      Y      Z\n"
             " 0.0    0.0   0.0\n"
             "20.0    0.0   2.0\n"
             "20.0   20.0   2.0\n"
             " 0.0   20.0   2.0\n"
             "\n"
             "[2D_TRIANGLES]\n"
             ";;V1  V2  V3  MANNINGS_N\n"
             "0     1   2   0.03\n"
             "0     2   3   0.03\n"
             "\n"
             "[2D_VERTEX_NODE_MAP]\n"
             ";;Vertex  Node  Cd   Area\n"
             "0         O1    0.7  2.5\n";
    }

    SWMM_Engine eng = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(), nullptr, nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(eng), SWMM_OK);
    int active = 0;
    swmm_2d_is_active(eng, &active);
    ASSERT_TRUE(active);
    ASSERT_EQ(swmm_engine_start(eng, 1), SWMM_OK);

    const int o1 = swmm_node_index(eng, "O1");
    ASSERT_GE(o1, 0);

    double max_o1_depth = 0.0;
    double elapsed = 0.0;
    while (swmm_engine_step(eng, &elapsed) == SWMM_OK && elapsed > 0.0) {
        double d = 0.0;
        if (swmm_node_get_depth(eng, o1, &d) == SWMM_OK)
            max_o1_depth = std::max(max_o1_depth, d);
    }
    swmm_engine_end(eng);

    double init_s = 0, final_s = 0, rain = 0, c12 = 0, c21 = 0, ofin = 0, ofout = 0, bin = 0,
           bout = 0, evap = 0;
    swmm_2d_get_mass_balance(eng, &init_s, &final_s, &rain, &c12, &c21, &ofin, &ofout, &bin, &bout,
                             &evap);
    swmm_engine_close(eng);
    swmm_engine_destroy(eng);

    // THE BUG: with zero water anywhere, the outfall stage must stay at its
    // free (dry) condition. Pre-fix it is pinned at the phantom bed-relief
    // tailwater (~1.33 m here) for the entire run.
    EXPECT_LT(max_o1_depth, 0.02) << "outfall depth " << max_o1_depth << " m on a bone-dry model — "
                                  << "phantom tailwater from the carved coupling vertex";

    // No exchange in either direction, and the (empty) surface must not have
    // been drawn negative by phantom backflow.
    EXPECT_NEAR(ofin, 0.0, 1e-6);
    EXPECT_NEAR(ofout, 0.0, 1e-6);
    EXPECT_GE(final_s, -1e-6) << "2D storage went negative on a dry mesh (withdrawal from nothing)";
}

// Surface reservations are checked independently of the 1D hydraulic law.
#include "2d/coupling/OutfallExchange.hpp"
#include "2d/mesh/MeshBuilder.hpp"
#include "2d/mesh/VertexReconstruction.hpp"
#include "2d/solver/ExplicitInertialSolver.hpp"
#include "hydraulics/SurfaceExchange.hpp"
#include "core/CompletedSourceArchive.hpp"
#include <cstdlib>

TEST(OutfallExchangeBudget, SpreadReceiversRefreshAfterWetChangesFailureAndReinitialization) {
    using namespace openswmm;
    using namespace openswmm::twoD;
    MeshData mesh;
    mesh.resize_vertices(5);
    mesh.vx = {0, 1, 0, 1, 2};
    mesh.vy = {0, 0, 1, 1, 0};
    mesh.vz = {0, 0, 0, 3, 3};
    mesh.resize_triangles(3);
    mesh.set_triangle(0, 0, 1, 2);
    mesh.set_triangle(1, 1, 3, 2);
    mesh.set_triangle(2, 1, 4, 3);
    buildMeshTopology(mesh);
    buildVertexStencils(mesh);
    SimulationContext ctx;
    ctx.nodes.resize(3);
    ctx.links.resize(2);
    ctx.links.node1 = {2, 2};
    ctx.links.node2 = {0, 1};
    for (int i = 0; i < 2; ++i)
        ctx.link_names.add("L" + std::to_string(i));
    for (int i = 0; i < 3; ++i)
        ctx.node_names.add("N" + std::to_string(i));
    CouplingPoint a{};
    a.vertex_idx = -1;
    a.cell_idx = 0;
    a.node_idx = 0;
    a.is_outfall = true;
    a.spread = 10.;
    auto b = a;
    b.cell_idx = 2;
    b.node_idx = 1;
    b.spread = 0.;
    std::vector<CouplingPoint> points{a, b};
    SolverOptions2D options;
    options.flow_1d_to_2d = 1.;
    OutfallExchange exchange;
    detail::CompletedSourceArchive history;
    for (int pass = 0; pass < 2; ++pass) {
        if (pass)
            points[0].spread = 0.;
        exchange.initialize(mesh, points, ctx);
        for (int step = 0; step < 6; ++step) {
            SurfaceStateData state;
            state.resize(3, 5);
            state.volume.assign(3, 1.);
            state.depth.assign(3, step % 2 ? .1 : 0.);
            state.transport.resize(1, 3, 0);
            state.transport.cell_mass.assign(3, 2.);
            exchange.prepare(mesh, state, options, ctx, 1.);
            ctx.nodes.inflow = {.3, step == 0 ? 0. : .1, 0.};
            ctx.nodes.outflow = {0., step == 2 ? 100. : 0., 0.};
            std::vector<double> accumulated(2, 0.), cell_accumulated(3, 0.), conc(3, 3.);
            if (step == 2)
                EXPECT_THROW(exchange.apply(mesh, state, options, ctx, 1., accumulated, &conc,
                                            &cell_accumulated),
                             std::runtime_error);
            else {
                ASSERT_TRUE(exchange.apply(mesh, state, options, ctx, 1., accumulated, &conc,
                                           &cell_accumulated));
                if (!pass && step == 0) {
                    EXPECT_DOUBLE_EQ(state.volume[1], 1.);
                    EXPECT_DOUBLE_EQ(state.volume[2], 1.);
                }
                if (!pass && step == 1)
                    EXPECT_GT(state.volume[1], 1.);
                if (pass)
                    EXPECT_DOUBLE_EQ(state.volume[1], 1.);
            }
            history(state.volume, state.head, state.depth, state.coupling_applied,
                    state.transport.cell_mass, state.transport.gained_coupling, accumulated,
                    cell_accumulated, ctx.mass_balance_2d.outfall_in,
                    ctx.mass_balance_2d.outfall_out, ctx.mass_balance_2d.final_storage);
        }
    }
    if (const char* output = std::getenv("OPENSWMM_OUTFALL_SCRATCH_TEST_OUT")) {
        fs::create_directories(output);
        const auto bytes = history.bytes();
        std::ofstream(fs::path(output) / "spread.bin", std::ios::binary)
            .write(bytes.data(), bytes.size());
    }
}

TEST(OutfallExchangeBudget, UnevenDonorsOverlappingOutfallsAndParallelLinks) {
    using namespace openswmm;
    using namespace openswmm::twoD;
    for (int threads : {1, 4}) {
        MeshData m;
        m.resize_vertices(5);
        m.vx = {0, 1, 0, -1, 0};
        m.vy = {0, 0, 1, 0, -1};
        m.resize_triangles(2);
        m.set_triangle(0, 0, 1, 2);
        m.set_triangle(1, 0, 3, 4);
        buildMeshTopology(m);
        buildVertexStencils(m);
        SurfaceStateData s;
        s.resize(2, 5);
        s.volume = {.1, 1.};
        s.transport.resize(1, 2, 0);
        s.transport.cell_mass = {.2, 2.};
        SolverOptions2D o;
        o.num_threads = threads;
        o.max_timestep = 1;
        SimulationContext ctx;
        ctx.nodes.resize(3);
        ctx.links.resize(3);
        for (int j = 0; j < 3; ++j) {
            ctx.node_names.add("N" + std::to_string(j));
            ctx.link_names.add("L" + std::to_string(j));
        }
        ctx.links.node1 = {2, 2, 2};
        ctx.links.node2 = {0, 0, 1};
        CouplingPoint a{};
        a.vertex_idx = 0;
        a.cell_idx = 0;
        a.node_idx = 0;
        a.is_outfall = true;
        auto b = a;
        b.node_idx = 1;
        std::vector<CouplingPoint> points{a, b};
        ctx.mass_balance_2d.init_storage = ctx.mass_balance_2d.final_storage = 1.1;
        OutfallExchange exchange;
        exchange.initialize(m, points, ctx);
        const double ft3 = .3048 * .3048 * .3048;
        o.flow_1d_to_2d = ft3;
        exchange.prepare(m, s, o, ctx, 1);
        EXPECT_NEAR(ctx.surface_outfall_link_limit[0] * ft3, .275, 1e-14);
        EXPECT_NEAR(ctx.surface_outfall_link_limit[1] * ft3, .55, 1e-14);
        const double q0 = boundSurfaceOutfallFlow(ctx, 0, -1000);
        const double q1 = boundSurfaceOutfallFlow(ctx, 1, -1000);
        const double q2 = boundSurfaceOutfallFlow(ctx, 2, -1000);
        ctx.nodes.outflow[0] = -q0 - q1;
        ctx.nodes.outflow[1] = -q2;
        EXPECT_DOUBLE_EQ(boundSurfaceOutfallFlow(ctx, 0, 1000), 1000);
        std::swap(ctx.links.node1[0], ctx.links.node2[0]);
        EXPECT_NEAR(boundSurfaceOutfallFlow(ctx, 0, 1000) * ft3, .275, 1e-14);
        std::swap(ctx.links.node1[0], ctx.links.node2[0]);
        o.flow_1d_to_2d = ft3;
        std::vector<double> ledger(2, 0);
        ASSERT_TRUE(exchange.apply(m, s, o, ctx, 1, ledger));
        EXPECT_NEAR(ledger[0] + ledger[1], -1.1, 1e-14);
        EXPECT_NEAR(s.volume[0] + s.volume[1], 0, 1e-14);
        EXPECT_NEAR(s.transport.lost_coupling[0], 2.2, 1e-14);
        EXPECT_GE(s.volume[0], 0);
        EXPECT_GE(s.volume[1], 0);
        exchange.prepare(m, s, o, ctx, 1);
        EXPECT_NEAR(boundSurfaceOutfallFlow(ctx, 0, -1000), 0, 1e-14);
        // Reverse direction refills the surface. The next reservation sees
        // the actual refill, not an estimated or stale source rate.
        ctx.nodes.outflow[0] = ctx.nodes.outflow[1] = 0;
        ctx.nodes.inflow[0] = .4 / ft3;
        std::vector<double> conc{3, 3, 3};
        ASSERT_TRUE(exchange.apply(m, s, o, ctx, 1, ledger, &conc));
        EXPECT_NEAR(s.volume[0] + s.volume[1], .4, 1e-14);
        EXPECT_NEAR(s.transport.gained_coupling[0], 1.2, 1e-14);
        EXPECT_NEAR(ctx.mass_balance_2d.outfall_out, 1.1, 1e-14);
        EXPECT_NEAR(ctx.mass_balance_2d.outfall_in, .4, 1e-14);
        EXPECT_NEAR(ctx.mass_balance_2d.final_storage, .4, 1e-14);
        EXPECT_NEAR(ctx.mass_balance_2d.error(), 0, 1e-14);
        exchange.prepare(m, s, o, ctx, 1);
        EXPECT_NEAR(ctx.surface_outfall_link_limit[0] * ft3, .1, 1e-14);
        // Surface fluxes/sinks only see water left after the accepted debit.
        s.infil_rate = {1., 1.};
        s.evap_rate = {1., 1.};
        ExplicitInertialSolver solver;
        solver.initialize(m, s, o);
        solver.advance(0, 1);
        const double removed = (s.infil_applied[0] + s.infil_applied[1]) * .5 + s.evap_loss_total;
        EXPECT_NEAR(s.volume[0] + s.volume[1] + removed, .4, 1e-12);
    }
}

TEST_F(OutfallCoupling2DTest, ReverseFlowClosesSurfaceLedgerWithBatchedSteps) {
    for (const std::string routing : {"DYNWAVE", "FV"})
        for (int sync : {0, 6})
            for (bool pressure : {false, true}) {
                if (pressure && routing != "FV")
                    continue;
                const auto tag = "reverse_" + routing + "_" + std::to_string(sync) +
                                 (pressure ? "_pressure" : "");
                const auto inp = dir_ / (tag + ".inp");
                const auto rpt = dir_ / (tag + ".rpt");
                // The outfall sits above the receiving storage. Uneven initial cell
                // depths expose the former stencil-total cap followed by a different
                // slope-weighted scatter. Two barrels also exercise aggregate limits.
                std::ofstream f(inp);
                f << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING " << routing
                  << "\nFV_PRESSURIZED_IMPLICIT " << (pressure ? "YES" : "NO")
                  << "\nSTART_DATE 01/01/2026\nSTART_TIME 00:00:00\n"
                     "END_DATE 01/01/2026\nEND_TIME 00:01:00\nREPORT_STEP 00:00:10\n"
                     "ROUTING_STEP 2\nVARIABLE_STEP 0\nTHREADS 1\n"
                     "[STORAGE]\nJ -2 10 0 FUNCTIONAL 10 0 0\n"
                     "[OUTFALLS]\nO 0 FREE NO\n"
                     "[CONDUITS]\nC J O 5 0.013 0 0\n"
                     "[XSECTIONS]\nC CIRCULAR 1 0 0 0 2\n"
                     "[2D_OPTIONS]\nBACKEND CPU\nREPORT_2D NO\nMAX_TIMESTEP 1\nLTS_TIERS 4\n"
                     "COUPLING_SYNC "
                  << sync
                  << "\n"
                     "[2D_VERTICES]\n0 0 0\n1 0 0\n0 1 0\n-1 0 0\n0 -1 0\n"
                     "[2D_TRIANGLES]\n0 1 2 .03 .2\n0 3 4 .03 2\n"
                     "[2D_VERTEX_NODE_MAP]\n0 O .7 1\n";
                f.close();
                auto eng = swmm_engine_create();
                ASSERT_EQ(swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(), nullptr,
                                           nullptr),
                          SWMM_OK);
                ASSERT_EQ(swmm_engine_initialize(eng), SWMM_OK);
                ASSERT_EQ(swmm_engine_start(eng, 0), SWMM_OK);
                double elapsed = 0;
                do {
                    ASSERT_EQ(swmm_engine_step(eng, &elapsed), SWMM_OK);
                } while (elapsed > 0);
                ASSERT_EQ(swmm_engine_end(eng), SWMM_OK);
                double initial = 0, stored = 0, in = 0, out = 0, err = 0;
                swmm_2d_get_mass_balance(eng, &initial, &stored, nullptr, nullptr, nullptr, &in,
                                         &out, nullptr, nullptr, nullptr);
                swmm_2d_get_continuity_error(eng, &err);
                EXPECT_GT(out, .01) << tag;
                EXPECT_GE(stored, 0) << tag;
                EXPECT_NEAR(initial + in - out - stored, 0, 1e-10) << tag;
                EXPECT_NEAR(err, 0, 1e-10) << tag;
                double received_1d = 0, emitted_1d = 0, err_1d = 0;
                swmm_get_routing_total(eng, SWMM_ROUTING_EXTERNAL, &received_1d);
                swmm_get_routing_total(eng, SWMM_ROUTING_OUTFLOW, &emitted_1d);
                constexpr double ft3_to_m3 = .3048 * .3048 * .3048;
                EXPECT_NEAR(received_1d * ft3_to_m3, out, 1e-10) << tag;
                EXPECT_NEAR(emitted_1d * ft3_to_m3, in, 1e-10) << tag;
                if (routing == "FV") {
                    swmm_get_routing_continuity_error(eng, &err_1d);
                    EXPECT_NEAR(err_1d, 0, 1e-10) << tag;
                }
                swmm_engine_report(eng);
                swmm_engine_close(eng);
                swmm_engine_destroy(eng);
            }
}

// A flap gate on a mesh-coupled outfall keeps the surface water out of the pipe network: the
// reverse-flow deck above (2 m of water on one cell, the outfall above an empty storage) with the
// outfall gated must withdraw nothing from the mesh, deliver nothing to the 1D network, and still
// close both ledgers. The coupling caches the raw 2D head for gated outfalls too; only the 1D
// solver's flap-gate check stops the reverse flow, so this holds that check in place.
TEST_F(OutfallCoupling2DTest, FlapGateHoldsHigh2DTailwaterOutOfThePipe) {
    for (const std::string routing : {"DYNWAVE", "FV"})
        for (int sync : {0, 6})
            for (bool pressure : {false, true}) {
                if (pressure && routing != "FV")
                    continue;
                const auto tag = "flapgate_" + routing + "_" + std::to_string(sync) +
                                 (pressure ? "_pressure" : "");
                const auto inp = dir_ / (tag + ".inp");
                const auto rpt = dir_ / (tag + ".rpt");
                std::ofstream f(inp);
                f << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING " << routing
                  << "\nFV_PRESSURIZED_IMPLICIT " << (pressure ? "YES" : "NO")
                  << "\nSTART_DATE 01/01/2026\nSTART_TIME 00:00:00\n"
                     "END_DATE 01/01/2026\nEND_TIME 00:01:00\nREPORT_STEP 00:00:10\n"
                     "ROUTING_STEP 2\nVARIABLE_STEP 0\nTHREADS 1\n"
                     "[STORAGE]\nJ -2 10 0 FUNCTIONAL 10 0 0\n"
                     "[OUTFALLS]\nO 0 FREE YES\n"
                     "[CONDUITS]\nC J O 5 0.013 0 0\n"
                     "[XSECTIONS]\nC CIRCULAR 1 0 0 0 2\n"
                     "[2D_OPTIONS]\nBACKEND CPU\nREPORT_2D NO\nMAX_TIMESTEP 1\nLTS_TIERS 4\n"
                     "COUPLING_SYNC "
                  << sync
                  << "\n"
                     "[2D_VERTICES]\n0 0 0\n1 0 0\n0 1 0\n-1 0 0\n0 -1 0\n"
                     "[2D_TRIANGLES]\n0 1 2 .03 .2\n0 3 4 .03 2\n"
                     "[2D_VERTEX_NODE_MAP]\n0 O .7 1\n";
                f.close();
                auto eng = swmm_engine_create();
                ASSERT_EQ(swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(), nullptr,
                                           nullptr),
                          SWMM_OK);
                ASSERT_EQ(swmm_engine_initialize(eng), SWMM_OK);
                ASSERT_EQ(swmm_engine_start(eng, 0), SWMM_OK);
                double elapsed = 0;
                do {
                    ASSERT_EQ(swmm_engine_step(eng, &elapsed), SWMM_OK);
                } while (elapsed > 0);
                ASSERT_EQ(swmm_engine_end(eng), SWMM_OK);
                double initial = 0, stored = 0, in = 0, out = 0, err = 0;
                swmm_2d_get_mass_balance(eng, &initial, &stored, nullptr, nullptr, nullptr, &in,
                                         &out, nullptr, nullptr, nullptr);
                swmm_2d_get_continuity_error(eng, &err);
                EXPECT_GT(initial, 1.) << tag;
                EXPECT_NEAR(out, 0, 1e-12) << tag;
                EXPECT_NEAR(in, 0, 1e-12) << tag;
                EXPECT_NEAR(stored, initial, 1e-10) << tag;
                EXPECT_NEAR(err, 0, 1e-10) << tag;
                double received_1d = 0, emitted_1d = 0;
                swmm_get_routing_total(eng, SWMM_ROUTING_EXTERNAL, &received_1d);
                swmm_get_routing_total(eng, SWMM_ROUTING_OUTFLOW, &emitted_1d);
                EXPECT_NEAR(received_1d, 0, 1e-12) << tag;
                EXPECT_NEAR(emitted_1d, 0, 1e-12) << tag;
                swmm_engine_report(eng);
                swmm_engine_close(eng);
                swmm_engine_destroy(eng);
            }
}

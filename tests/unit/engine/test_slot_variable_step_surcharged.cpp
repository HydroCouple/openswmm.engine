// SPDX-License-Identifier: Apache-2.0
/**
 * @file      test_slot_variable_step_surcharged.cpp
 * @brief     Pressure-step stability limiter for surcharged SLOT nodes under VARIABLE_STEP.
 *
 * @details Under SURCHARGE_METHOD SLOT with VARIABLE_STEP enabled, the conduit Courant step
 *          uses gravity-wave celerity (capped at full-pipe depth) and the node step skips
 *          nodes at or above crown elevation. When a closed conduit network surcharges under
 *          SLOT, neither check sees the Preissmann-slot stiffness, so variable stepping can
 *          pick a step where the explicit Picard iteration diverges.
 *
 *          These tests exercise both the legacy C engine and the refactored C++ engine across:
 *            - Surcharged 3-pipe SLOT chains at 30 s and 60 s routing steps (EXPLICIT and
 *              SEMI_IMPLICIT node continuity)
 *            - High roughness (n = 0.03, 0.10) and high CourantFactor (1.0, 2.0) to confirm
 *              the effective safety-factor cap alpha = min(CourantFactor, 0.75)
 *            - A surcharged node adjoining a submerged orifice to confirm dt-independent
 *              regulator dqdh is not divided by LastStep
 *            - EXTRAN mode and unsurcharged free-surface SLOT runs remaining untouched
 *
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/legacy/engine/openswmm_solver.h>

namespace {

struct RunMetrics {
    std::vector<double> step_days;
    std::vector<char> out_bytes;
    double continuity_err_pct = std::nan("");
    double min_step_sec = std::nan("");
    double avg_step_sec = std::nan("");
    double max_step_sec = std::nan("");
    double non_conv_pct = std::nan("");
    std::string rpt_text;
};

struct TempDir {
    std::filesystem::path dir;
    explicit TempDir(const std::string& name)
        : dir(std::filesystem::temp_directory_path() / ("openswmm_slot_varstep_" + name)) {
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

std::string readTextFile(const std::filesystem::path& path) {
    std::ifstream in(path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::vector<char> readBinaryFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<char>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

double parseMetricAfter(const std::string& text, const std::string& section,
                        const std::string& label) {
    const auto sec_pos = text.find(section);
    if (sec_pos == std::string::npos)
        return std::nan("");
    const auto lbl_pos = text.find(label, sec_pos);
    if (lbl_pos == std::string::npos)
        return std::nan("");
    const auto val_pos = text.find_first_of("0123456789-+", lbl_pos + label.size());
    if (val_pos == std::string::npos)
        return std::nan("");
    std::istringstream iss(text.substr(val_pos));
    double v = std::nan("");
    iss >> v;
    return v;
}

void parseReportMetrics(RunMetrics& m, const std::filesystem::path& rpt,
                        const std::filesystem::path& out) {
    m.rpt_text = readTextFile(rpt);
    m.out_bytes = readBinaryFile(out);
    m.continuity_err_pct =
        parseMetricAfter(m.rpt_text, "Flow Routing Continuity", "Continuity Error (%)");
    m.min_step_sec =
        parseMetricAfter(m.rpt_text, "Routing Time Step Summary", "Minimum Time Step");
    m.avg_step_sec =
        parseMetricAfter(m.rpt_text, "Routing Time Step Summary", "Average Time Step");
    m.max_step_sec =
        parseMetricAfter(m.rpt_text, "Routing Time Step Summary", "Maximum Time Step");
    m.non_conv_pct =
        parseMetricAfter(m.rpt_text, "Routing Time Step Summary", "% of Steps Not Converging");
}

RunMetrics runLegacy(const std::filesystem::path& dir, const std::string& tag,
                     const std::string& deck) {
    const auto inp = dir / (tag + "_svs_leg.inp");
    const auto rpt = dir / (tag + "_svs_leg.rpt");
    const auto out = dir / (tag + "_svs_leg.out");
    {
        std::ofstream f(inp);
        f << deck;
    }

    RunMetrics m;
    EXPECT_EQ(swmm_open(inp.string().c_str(), rpt.string().c_str(), out.string().c_str()), 0)
        << tag;
    EXPECT_EQ(swmm_start(1), 0) << tag;
    double elapsed = 0.0;
    while (swmm_step(&elapsed) == 0 && elapsed > 0.0)
        m.step_days.push_back(elapsed);
    EXPECT_EQ(swmm_end(), 0) << tag;
    EXPECT_EQ(swmm_report(), 0) << tag;
    EXPECT_EQ(swmm_close(), 0) << tag;
    parseReportMetrics(m, rpt, out);
    return m;
}

RunMetrics runV6(const std::filesystem::path& dir, const std::string& tag,
                 const std::string& deck) {
    const auto inp = dir / (tag + "_svs_v6.inp");
    const auto rpt = dir / (tag + "_svs_v6.rpt");
    const auto out = dir / (tag + "_svs_v6.out");
    {
        std::ofstream f(inp);
        f << deck;
    }

    RunMetrics m;
    SWMM_Engine e = swmm_engine_create();
    EXPECT_NE(e, nullptr);
    EXPECT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                               nullptr),
              SWMM_OK)
        << tag;
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK) << tag;
    EXPECT_EQ(swmm_engine_start(e, 1), SWMM_OK) << tag;
    double elapsed = 0.0;
    while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0)
        m.step_days.push_back(elapsed);
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK) << tag;
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK) << tag;
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    parseReportMetrics(m, rpt, out);
    return m;
}

void expectSameRoutingSteps(const RunMetrics& legacy, const RunMetrics& v6, double end_sec) {
    // Legacy swmm_step returns elapsed=0 on the terminal step, whereas swmm_engine_step
    // returns the terminal elapsed time and then 0 on the subsequent call.
    ASSERT_EQ(v6.step_days.size(), legacy.step_days.size() + 1)
        << "legacy steps=" << legacy.step_days.size() << " v6 steps=" << v6.step_days.size();
    for (std::size_t k = 0; k < legacy.step_days.size(); ++k) {
        ASSERT_NEAR(v6.step_days[k] * 86400.0, legacy.step_days[k] * 86400.0, 1.0e-3)
            << "step " << (k + 1) << " diverged";
    }
    EXPECT_NEAR(v6.step_days.back() * 86400.0, end_sec, 1.0e-3);
}

std::string threePipeSurchargedDeck(const std::string& surcharge_method, double routing_step_sec,
                                    double variable_step, double manning_n, int max_trials = 8,
                                    const std::string& node_continuity = "") {
    std::ostringstream f;
    f << std::fixed << std::setprecision(4);
    f << "[OPTIONS]\n"
      << "FLOW_UNITS           CMS\n"
      << "FLOW_ROUTING         DYNWAVE\n"
      << "LINK_OFFSETS         DEPTH\n"
      << "SURCHARGE_METHOD     " << surcharge_method << "\n"
      << "START_DATE           01/01/2020\n"
      << "START_TIME           00:00:00\n"
      << "END_DATE             01/01/2020\n"
      << "END_TIME             06:00:00\n"
      << "REPORT_STEP          00:05:00\n"
      << "ROUTING_STEP         " << routing_step_sec << "\n"
      << "VARIABLE_STEP        " << variable_step << "\n"
      << "LENGTHENING_STEP     0\n"
      << "MAX_TRIALS           " << max_trials << "\n";
    if (!node_continuity.empty())
        f << "NODE_CONTINUITY      " << node_continuity << "\n";
    f << "\n[JUNCTIONS]\n"
      << "J1      0     50        2.0\n"
      << "J2      0     50        2.0\n"
      << "J3      0     50        2.0\n"
      << "\n[OUTFALLS]\n"
      << "O1      0     FIXED     2.0\n"
      << "\n[CONDUITS]\n"
      << "C1      J1    J2  300   " << manning_n << "  0  0\n"
      << "C2      J2    J3  300   " << manning_n << "  0  0\n"
      << "C3      J3    O1  300   " << manning_n << "  0  0\n"
      << "\n[XSECTIONS]\n"
      << "C1      CIRCULAR  1.0  0  0  0\n"
      << "C2      CIRCULAR  1.0  0  0  0\n"
      << "C3      CIRCULAR  1.0  0  0  0\n"
      << "\n[INFLOWS]\n"
      << "J1      FLOW      QIN\n"
      << "\n[TIMESERIES]\n"
      << "QIN     0:00      0.05\n"
      << "QIN     0:10      0.05\n"
      << "QIN     0:11      0.10\n"
      << "QIN     6:00      0.10\n"
      << "\n[REPORT]\n"
      << "NODES ALL\n"
      << "LINKS ALL\n";
    return f.str();
}

std::string surchargedOrificeDeck() {
    return "[OPTIONS]\n"
           "FLOW_UNITS           CMS\n"
           "FLOW_ROUTING         DYNWAVE\n"
           "LINK_OFFSETS         DEPTH\n"
           "SURCHARGE_METHOD     SLOT\n"
           "START_DATE           01/01/2020\n"
           "START_TIME           00:00:00\n"
           "END_DATE             01/01/2020\n"
           "END_TIME             06:00:00\n"
           "REPORT_STEP          00:05:00\n"
           "ROUTING_STEP         60\n"
           "VARIABLE_STEP        0.75\n"
           "LENGTHENING_STEP     0\n"
           "MAX_TRIALS           8\n"
           "HEAD_TOLERANCE       0.0015\n"
           "\n[JUNCTIONS]\n"
           "J1     0.0 50.0 2.5 0 0\n"
           "J2     0.0 50.0 2.5 0 0\n"
           "J3     0.0 50.0 2.0 0 0\n"
           "\n[OUTFALLS]\n"
           "O1     0.0 FIXED 2.0 NO\n"
           "\n[CONDUITS]\n"
           "C1     J1   J2   300 0.013 0 0 0 0\n"
           "C2     J3   O1   300 0.013 0 0 0 0\n"
           "\n[ORIFICES]\n"
           "OR1    J2   J3   SIDE 0.0 0.65 NO 0\n"
           "\n[XSECTIONS]\n"
           "C1     CIRCULAR 1.0 0 0 0 1\n"
           "C2     CIRCULAR 1.0 0 0 0 1\n"
           "OR1    CIRCULAR 0.8 0 0 0 1\n"
           "\n[INFLOWS]\n"
           "J1     FLOW QIN 1 1 1\n"
           "\n[TIMESERIES]\n"
           "QIN    0:00 0.05\n"
           "QIN    0:10 0.05\n"
           "QIN    0:11 0.25\n"
           "QIN    6:00 0.25\n"
           "\n[REPORT]\n"
           "NODES ALL\n"
           "LINKS ALL\n";
}

std::string freeSurfaceUnsurchargedDeck(const std::string& surcharge_method) {
    std::ostringstream f;
    f << "[OPTIONS]\n"
      << "FLOW_UNITS           CMS\n"
      << "FLOW_ROUTING         DYNWAVE\n"
      << "LINK_OFFSETS         DEPTH\n"
      << "SURCHARGE_METHOD     " << surcharge_method << "\n"
      << "START_DATE           01/01/2020\n"
      << "START_TIME           00:00:00\n"
      << "END_DATE             01/01/2020\n"
      << "END_TIME             02:00:00\n"
      << "REPORT_STEP          00:05:00\n"
      << "ROUTING_STEP         30\n"
      << "VARIABLE_STEP        0.75\n"
      << "LENGTHENING_STEP     0\n"
      << "MAX_TRIALS           8\n"
      << "\n[JUNCTIONS]\n"
      << "J1      3.0   10.0   0.0\n"
      << "J2      2.0   10.0   0.0\n"
      << "J3      1.0   10.0   0.0\n"
      << "\n[OUTFALLS]\n"
      << "O1      0.0   FREE\n"
      << "\n[CONDUITS]\n"
      << "C1      J1    J2  200  0.013  0  0\n"
      << "C2      J2    J3  200  0.013  0  0\n"
      << "C3      J3    O1  200  0.013  0  0\n"
      << "\n[XSECTIONS]\n"
      << "C1      CIRCULAR  1.5  0  0  0\n"
      << "C2      CIRCULAR  1.5  0  0  0\n"
      << "C3      CIRCULAR  1.5  0  0  0\n"
      << "\n[INFLOWS]\n"
      << "J1      FLOW      QIN\n"
      << "\n[TIMESERIES]\n"
      << "QIN     0:00      0.05\n"
      << "QIN     0:30      0.20\n"
      << "QIN     2:00      0.20\n"
      << "\n[REPORT]\n"
      << "NODES ALL\n"
      << "LINKS ALL\n";
    return f.str();
}

} // namespace

TEST(SlotVariableStepSurcharged, ThreePipe30sAnd60sLegacyAndV6Explicit) {
    TempDir tmp("3pipe_explicit");

    // Converged fixed-step SLOT reference (dt = 5 s, VARIABLE_STEP = 0).
    // Note: integrated slot storage (#186) introduces a ~-1.93% initial-fill offset on this
    // initially-surcharged deck even at fixed dt = 5 s; variable-step runs must match this
    // converged reference closely rather than blowing up (+69.9% at 30 s, -8062.5% at 60 s).
    const std::string ref_deck = threePipeSurchargedDeck("SLOT", 5.0, 0.0, 0.01, 8);
    const RunMetrics ref_leg = runLegacy(tmp.dir, "ref5", ref_deck);
    const RunMetrics ref_v6 = runV6(tmp.dir, "ref5", ref_deck);
    ASSERT_DOUBLE_EQ(ref_leg.non_conv_pct, 0.0);
    ASSERT_DOUBLE_EQ(ref_v6.non_conv_pct, 0.0);

    for (const double dt : {30.0, 60.0}) {
        SCOPED_TRACE("ROUTING_STEP=" + std::to_string(dt));
        const std::string tag = "dt" + std::to_string(static_cast<int>(dt));
        const std::string deck = threePipeSurchargedDeck("SLOT", dt, 0.75, 0.01, 8);

        const RunMetrics leg = runLegacy(tmp.dir, tag, deck);
        const RunMetrics v6 = runV6(tmp.dir, tag, deck);

        ASSERT_FALSE(std::isnan(leg.continuity_err_pct));
        ASSERT_FALSE(std::isnan(leg.non_conv_pct));
        EXPECT_LT(std::fabs(leg.continuity_err_pct - ref_leg.continuity_err_pct), 0.25)
            << "legacy cont=" << leg.continuity_err_pct
            << "% vs ref=" << ref_leg.continuity_err_pct << "% NC=" << leg.non_conv_pct
            << "% dt_avg=" << leg.avg_step_sec;
        EXPECT_LT(leg.non_conv_pct, 1.0)
            << "legacy cont=" << leg.continuity_err_pct << "% NC=" << leg.non_conv_pct
            << "% dt_avg=" << leg.avg_step_sec;
        EXPECT_LT(leg.avg_step_sec, 25.0) << "pressure-step limiter did not engage in legacy";

        ASSERT_FALSE(std::isnan(v6.continuity_err_pct));
        ASSERT_FALSE(std::isnan(v6.non_conv_pct));
        EXPECT_LT(std::fabs(v6.continuity_err_pct - ref_v6.continuity_err_pct), 0.25)
            << "v6 EXPLICIT cont=" << v6.continuity_err_pct
            << "% vs ref=" << ref_v6.continuity_err_pct << "% NC=" << v6.non_conv_pct
            << "% dt_avg=" << v6.avg_step_sec;
        EXPECT_LT(v6.non_conv_pct, 1.0)
            << "v6 EXPLICIT cont=" << v6.continuity_err_pct << "% NC=" << v6.non_conv_pct
            << "% dt_avg=" << v6.avg_step_sec;
        EXPECT_LT(v6.avg_step_sec, 25.0) << "pressure-step limiter did not engage in v6 EXPLICIT";

        expectSameRoutingSteps(leg, v6, 6.0 * 3600.0);
    }
}

TEST(SlotVariableStepSurcharged, ThreePipe30sAnd60sV6SemiImplicit) {
    TempDir tmp("3pipe_semi_implicit");
    const RunMetrics ref_si = runV6(
        tmp.dir, "ref5_si", threePipeSurchargedDeck("SLOT", 5.0, 0.0, 0.01, 8, "SEMI_IMPLICIT"));

    for (const double dt : {30.0, 60.0}) {
        SCOPED_TRACE("SEMI_IMPLICIT ROUTING_STEP=" + std::to_string(dt));
        const std::string tag = "si_dt" + std::to_string(static_cast<int>(dt));
        const std::string deck =
            threePipeSurchargedDeck("SLOT", dt, 0.75, 0.01, 8, "SEMI_IMPLICIT");

        const RunMetrics v6 = runV6(tmp.dir, tag, deck);
        ASSERT_FALSE(std::isnan(v6.continuity_err_pct));
        ASSERT_FALSE(std::isnan(v6.non_conv_pct));
        EXPECT_LT(std::fabs(v6.continuity_err_pct - ref_si.continuity_err_pct), 0.25)
            << "v6 SEMI_IMPLICIT cont=" << v6.continuity_err_pct
            << "% vs ref=" << ref_si.continuity_err_pct << "% NC=" << v6.non_conv_pct
            << "% dt_avg=" << v6.avg_step_sec;
        EXPECT_LT(v6.non_conv_pct, 1.0)
            << "v6 SEMI_IMPLICIT cont=" << v6.continuity_err_pct << "% NC=" << v6.non_conv_pct
            << "% dt_avg=" << v6.avg_step_sec;
        EXPECT_LT(v6.avg_step_sec, 25.0)
            << "pressure-step limiter did not engage in v6 SEMI_IMPLICIT";
    }
}

TEST(SlotVariableStepSurcharged, HighRoughnessAndHighCourantFactorCap) {
    TempDir tmp("high_n_high_cf");

    for (const double n : {0.03, 0.10}) {
        const std::string n_tag = "n" + std::to_string(static_cast<int>(n * 1000));
        const RunMetrics ref =
            runLegacy(tmp.dir, n_tag + "_ref5", threePipeSurchargedDeck("SLOT", 5.0, 0.0, n, 8));
        ASSERT_DOUBLE_EQ(ref.non_conv_pct, 0.0);

        std::vector<double> leg_avg_steps;
        std::vector<double> v6_avg_steps;
        for (const double cf : {1.0, 2.0}) {
            SCOPED_TRACE("n=" + std::to_string(n) + " CF=" + std::to_string(cf));
            const std::string tag = n_tag + "_cf" + std::to_string(static_cast<int>(cf * 10));
            const std::string deck = threePipeSurchargedDeck("SLOT", 60.0, cf, n, 8);

            const RunMetrics leg = runLegacy(tmp.dir, tag, deck);
            const RunMetrics v6 = runV6(tmp.dir, tag, deck);

            EXPECT_LT(std::fabs(leg.continuity_err_pct - ref.continuity_err_pct), 0.25)
                << "legacy cont=" << leg.continuity_err_pct
                << "% vs ref=" << ref.continuity_err_pct << "% NC=" << leg.non_conv_pct;
            EXPECT_LT(leg.non_conv_pct, 1.0)
                << "legacy cont=" << leg.continuity_err_pct << "% NC=" << leg.non_conv_pct;

            EXPECT_LT(std::fabs(v6.continuity_err_pct - ref.continuity_err_pct), 0.25)
                << "v6 cont=" << v6.continuity_err_pct << "% vs ref=" << ref.continuity_err_pct
                << "% NC=" << v6.non_conv_pct;
            EXPECT_LT(v6.non_conv_pct, 1.0)
                << "v6 cont=" << v6.continuity_err_pct << "% NC=" << v6.non_conv_pct;

            expectSameRoutingSteps(leg, v6, 6.0 * 3600.0);
            leg_avg_steps.push_back(leg.avg_step_sec);
            v6_avg_steps.push_back(v6.avg_step_sec);
        }
        // alpha = min(CourantFactor, 0.75) caps CF = 1.0 and CF = 2.0 identically.
        EXPECT_NEAR(leg_avg_steps[0], leg_avg_steps[1], 1.0e-2)
            << "legacy CF=1.0 vs CF=2.0 should hit the same 0.75 cap";
        EXPECT_NEAR(v6_avg_steps[0], v6_avg_steps[1], 1.0e-2)
            << "v6 CF=1.0 vs CF=2.0 should hit the same 0.75 cap";
    }
}

TEST(SlotVariableStepSurcharged, SurchargedOrificeRegulatorDqdhUnscaled) {
    TempDir tmp("surcharged_orifice");
    const std::string deck = surchargedOrificeDeck();

    const RunMetrics leg = runLegacy(tmp.dir, "orifice", deck);
    const RunMetrics v6 = runV6(tmp.dir, "orifice", deck);

    ASSERT_FALSE(std::isnan(leg.continuity_err_pct));
    ASSERT_FALSE(std::isnan(leg.non_conv_pct));
    EXPECT_LT(std::fabs(leg.continuity_err_pct), 1.0)
        << "legacy orifice cont=" << leg.continuity_err_pct << "% NC=" << leg.non_conv_pct
        << "% dt_avg=" << leg.avg_step_sec;
    EXPECT_LT(leg.non_conv_pct, 5.0)
        << "legacy orifice cont=" << leg.continuity_err_pct << "% NC=" << leg.non_conv_pct
        << "% dt_avg=" << leg.avg_step_sec;
    EXPECT_LT(leg.avg_step_sec, 5.0)
        << "dt-independent orifice dqdh should limit avg step below 5 s";

    ASSERT_FALSE(std::isnan(v6.continuity_err_pct));
    ASSERT_FALSE(std::isnan(v6.non_conv_pct));
    EXPECT_LT(std::fabs(v6.continuity_err_pct), 1.0)
        << "v6 orifice cont=" << v6.continuity_err_pct << "% NC=" << v6.non_conv_pct
        << "% dt_avg=" << v6.avg_step_sec;
    EXPECT_LT(v6.non_conv_pct, 5.0)
        << "v6 orifice cont=" << v6.continuity_err_pct << "% NC=" << v6.non_conv_pct
        << "% dt_avg=" << v6.avg_step_sec;
    EXPECT_LT(v6.avg_step_sec, 5.0)
        << "dt-independent orifice dqdh should limit avg step below 5 s in v6";

    expectSameRoutingSteps(leg, v6, 6.0 * 3600.0);
}

TEST(SlotVariableStepSurcharged, ExtranModeUntouched) {
    TempDir tmp("extran_untouched");
    const std::string deck = threePipeSurchargedDeck("EXTRAN", 60.0, 0.75, 0.01, 8);

    const RunMetrics leg = runLegacy(tmp.dir, "extran", deck);
    const RunMetrics v6 = runV6(tmp.dir, "extran", deck);

    // Baseline EXTRAN on this surcharged 60 s deck is untouched by the SLOT pressure-step limiter.
    EXPECT_NEAR(leg.continuity_err_pct, -4.136, 1.0e-3);
    EXPECT_NEAR(leg.non_conv_pct, 3.88, 1.0e-2);
    EXPECT_GT(leg.avg_step_sec, 55.0)
        << "EXTRAN must not be throttled by the SLOT pressure-step limiter";

    EXPECT_NEAR(v6.continuity_err_pct, leg.continuity_err_pct, 1.0e-6);
    EXPECT_NEAR(v6.non_conv_pct, leg.non_conv_pct, 1.0e-6);
    EXPECT_NEAR(v6.avg_step_sec, leg.avg_step_sec, 1.0e-6);

    expectSameRoutingSteps(leg, v6, 6.0 * 3600.0);
    // Bytes 4..7 of a SWMM .out file store the engine version (53000 vs 60000);
    // compare the entire payload after the 8-byte magic+version header.
    ASSERT_GT(leg.out_bytes.size(), 8u);
    ASSERT_EQ(v6.out_bytes.size(), leg.out_bytes.size());
    EXPECT_TRUE(std::equal(leg.out_bytes.begin() + 8, leg.out_bytes.end(),
                           v6.out_bytes.begin() + 8))
        << "EXTRAN binary output payload diverged between legacy and v6";
}

TEST(SlotVariableStepSurcharged, UnsurchargedFreeSurfaceSlotUntouched) {
    TempDir tmp("free_surface_slot");
    const std::string slot_deck = freeSurfaceUnsurchargedDeck("SLOT");
    const std::string extran_deck = freeSurfaceUnsurchargedDeck("EXTRAN");

    const RunMetrics leg_slot = runLegacy(tmp.dir, "fs_slot", slot_deck);
    const RunMetrics leg_extran = runLegacy(tmp.dir, "fs_extran", extran_deck);
    const RunMetrics v6_slot = runV6(tmp.dir, "fs_slot", slot_deck);
    const RunMetrics v6_extran = runV6(tmp.dir, "fs_extran", extran_deck);

    // Strictly below crown (all depths < 0.96 * yFull), SLOT and EXTRAN are identical
    // and the pressure-step limiter must be a complete no-op.
    EXPECT_EQ(leg_slot.step_days, leg_extran.step_days);
    EXPECT_EQ(leg_slot.out_bytes, leg_extran.out_bytes);
    EXPECT_EQ(v6_slot.step_days, v6_extran.step_days);
    EXPECT_EQ(v6_slot.out_bytes, v6_extran.out_bytes);
    expectSameRoutingSteps(leg_slot, v6_slot, 2.0 * 3600.0);
}

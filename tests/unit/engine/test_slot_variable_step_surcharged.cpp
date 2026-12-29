// SPDX-License-Identifier: Apache-2.0
/**
 * @file      test_slot_variable_step_surcharged.cpp
 * @brief     Pressure-step stability limiter for surcharged explicit dynamic-wave runs under
 *            VARIABLE_STEP, plus TPA semi-implicit surcharge convergence and checkpoint restore.
 *
 * @details Under SURCHARGE_METHOD SLOT / DYNAMIC_SLOT / TPA with VARIABLE_STEP enabled, the
 *          conduit Courant step uses gravity-wave celerity (capped at full-pipe depth) and
 *          getNodeStep() skips nodes at or above crown elevation. Under NODE_CONTINUITY EXPLICIT,
 *          neither check sees the Preissmann-slot or head-coupled exchange stiffness, so variable
 *          stepping can pick a step where the explicit Picard iteration diverges.
 *
 *          These tests exercise both the legacy C engine and the refactored C++ engine across:
 *            - Surcharged 3-pipe SLOT chains at 30 s and 60 s routing steps (EXPLICIT), compared
 *              against fixed-step EXTRAN and TPA references (flagging the pre-existing SLOT t=0
 *              storage offset) and verifying the "(xx.xx%, pressure)" report label
 *            - NODE_CONTINUITY SEMI_IMPLICIT at 30 s converging without the limiter
 *            - Physical-chamber junctions (storageArea > 0) skipped by the limiter in both engines
 *            - Fixed stiffness budget decoupled from VARIABLE_STEP (0.50, 0.75, 1.00, 2.00) and
 *              converging across n in [0.01, 0.10]
 *            - Surcharged node adjoining a submerged orifice (dt-independent regulator dqdh)
 *            - A chain of slot-sealed junctions taking the Newton step together (#387)
 *            - Street-inlet head-driven exchange (InletTest and Example7-Inlets at 30 s SLOT)
 *            - 2D coupling conductance feeding sumdqdh_reg (when built with 2D support)
 *            - SURCHARGE_METHOD DYNAMIC_SLOT pure-conduit runs staying unshortened
 *            - SURCHARGE_METHOD TPA at 0.5 s, 30 s, and 60 s (SEMI_IMPLICIT) and 30 s/60 s
 *              (EXPLICIT)
 *            - Checkpoint save/restore mid-run rebuilding pressure-step state identically (3-pipe,
 *              orifice, 3-way junction, TPA, and 2D-coupled)
 *            - EXTRAN mode and unsurcharged free-surface SLOT runs remaining untouched
 *
 *          All test fixtures and reports are written under SLOT_VARSTEP_TEST_OUT_DIR in the build
 *          tree so outputs remain reviewable after the test run.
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
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_checkpoint.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_forcing.h>
#include <openswmm/engine/openswmm_nodes.h>
#ifdef SLOT_VARSTEP_HAS_2D
#include <openswmm/engine/openswmm_2d.h>
#endif
#include <openswmm/legacy/engine/openswmm_solver.h>

namespace {

namespace fs = std::filesystem;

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

struct CaseDir {
    fs::path dir;
    explicit CaseDir(const std::string& name) : dir(fs::path(SLOT_VARSTEP_TEST_OUT_DIR) / name) {
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir);
    }
};

std::string readTextFile(const fs::path& path) {
    std::ifstream in(path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::vector<char> readBinaryFile(const fs::path& path) {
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

std::string extractSection(const std::string& text, const std::string& heading) {
    const auto pos = text.find(heading);
    if (pos == std::string::npos)
        return {};
    auto body = text.find('\n', pos + heading.size());
    if (body != std::string::npos) {
        // Skip the underline row ("  ***************************") immediately beneath heading.
        body = text.find('\n', body + 1);
    }
    const auto search_from = (body != std::string::npos) ? body : (pos + heading.size());
    const auto next = text.find("\n  ****", search_from);
    return text.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
}

void parseReportMetrics(RunMetrics& m, const fs::path& rpt, const fs::path& out) {
    m.rpt_text = readTextFile(rpt);
    m.out_bytes = readBinaryFile(out);
    m.continuity_err_pct =
        parseMetricAfter(m.rpt_text, "Flow Routing Continuity", "Continuity Error (%)");
    m.min_step_sec = parseMetricAfter(m.rpt_text, "Routing Time Step Summary", "Minimum Time Step");
    m.avg_step_sec = parseMetricAfter(m.rpt_text, "Routing Time Step Summary", "Average Time Step");
    m.max_step_sec = parseMetricAfter(m.rpt_text, "Routing Time Step Summary", "Maximum Time Step");
    m.non_conv_pct =
        parseMetricAfter(m.rpt_text, "Routing Time Step Summary", "% of Steps Not Converging");
}

RunMetrics runLegacy(const fs::path& dir, const std::string& tag, const std::string& deck) {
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

RunMetrics runV6(const fs::path& dir, const std::string& tag, const std::string& deck) {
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
        << tag << ": " << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK) << tag << ": " << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_start(e, 1), SWMM_OK) << tag << ": " << swmm_get_last_error_msg(e);
    double elapsed = 0.0;
    while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0)
        m.step_days.push_back(elapsed);
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK) << tag << ": " << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK) << tag << ": " << swmm_get_last_error_msg(e);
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

std::string patchOption(const std::string& text, const std::string& key, const std::string& val) {
    const std::regex pat("(^|\n)([ \t]*" + key + "[ \t]+)[^\r\n]*", std::regex::icase);
    if (std::regex_search(text, pat))
        return std::regex_replace(text, pat, "$01$02" + val);
    const std::regex opt_pat("(\\[OPTIONS\\][^\n]*\n)", std::regex::icase);
    return std::regex_replace(text, opt_pat, "$01" + key + " " + val + "\n",
                              std::regex_constants::format_first_only);
}

std::string threePipeSurchargedDeck(const std::string& surcharge_method, double routing_step_sec,
                                    double variable_step, double manning_n, int max_trials = 8,
                                    const std::string& node_continuity = "",
                                    double storage_area = 0.0, double head_tol = 0.0,
                                    bool zero_inflow = false) {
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
    if (head_tol > 0.0)
        f << std::setprecision(7) << "HEAD_TOLERANCE       " << head_tol << "\n"
          << std::setprecision(4);
    if (!node_continuity.empty())
        f << "NODE_CONTINUITY      " << node_continuity << "\n";
    f << "\n[JUNCTIONS]\n";
    for (const char* j : {"J1", "J2", "J3"}) {
        f << j << "      0     50        2.0";
        if (storage_area > 0.0)
            f << "    0    0    " << storage_area;
        f << "\n";
    }
    f << "\n[OUTFALLS]\n"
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
      << "\n[TIMESERIES]\n";
    if (zero_inflow)
        f << "QIN     0:00      0.0\n"
          << "QIN     6:00      0.0\n";
    else
        f << "QIN     0:00      0.05\n"
          << "QIN     0:10      0.05\n"
          << "QIN     0:11      0.10\n"
          << "QIN     6:00      0.10\n";
    f << "\n[REPORT]\n"
      << "NODES ALL\n"
      << "LINKS ALL\n";
    return f.str();
}

// Eight 300 m pipes in series under a fixed outfall stage above their crowns, so every junction
// stays slot-sealed while a stepped inflow moves the heads (#387).
std::string sealedChainDeck() {
    const double q[] = {0.05, 0.3, 0.1, 0.4, 0.05, 0.35, 0.15, 0.4, 0.05};
    std::ostringstream f;
    f << "[OPTIONS]\n"
      << "FLOW_UNITS           CMS\n"
      << "FLOW_ROUTING         DYNWAVE\n"
      << "LINK_OFFSETS         DEPTH\n"
      << "SURCHARGE_METHOD     SLOT\n"
      << "START_DATE           01/01/2020\n"
      << "START_TIME           00:00:00\n"
      << "END_DATE             01/01/2020\n"
      << "END_TIME             04:00:00\n"
      << "REPORT_STEP          00:05:00\n"
      << "ROUTING_STEP         20\n"
      << "VARIABLE_STEP        0\n"
      << "LENGTHENING_STEP     0\n"
      << "MAX_TRIALS           8\n"
      << "\n[JUNCTIONS]\n";
    for (int k = 1; k <= 8; ++k)
        f << "J" << k << "      0     50        2.0\n";
    f << "\n[OUTFALLS]\n"
      << "O1      0     FIXED     2.0\n"
      << "\n[CONDUITS]\n";
    for (int k = 1; k <= 8; ++k)
        f << "C" << k << "      J" << k << "    " << (k < 8 ? "J" + std::to_string(k + 1) : "O1")
          << "  300   0.013  0  0\n";
    f << "\n[XSECTIONS]\n";
    for (int k = 1; k <= 8; ++k)
        f << "C" << k << "      CIRCULAR  1.0  0  0  0\n";
    f << "\n[INFLOWS]\n"
      << "J1      FLOW      QIN\n"
      << "\n[TIMESERIES]\n";
    for (int k = 0; k < 9; ++k)
        f << "QIN     " << (k * 30) / 60 << ":" << std::setw(2) << std::setfill('0')
          << (k * 30) % 60 << std::setfill(' ') << "      " << q[k] << "\n";
    f << "\n[REPORT]\n"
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

std::string surchargedThreeWayJunctionDeck() {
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
           "J1A    0.0 50.0 2.5 0 0\n"
           "J1B    0.0 50.0 2.4 0 0\n"
           "JHUB   0.0 50.0 2.3 0 0\n"
           "J3     0.0 50.0 2.0 0 0\n"
           "\n[OUTFALLS]\n"
           "O1     0.0 FIXED 2.0 NO\n"
           "\n[CONDUITS]\n"
           "C1A    J1A  JHUB 300 0.013 0 0 0 0\n"
           "C1B    J1B  JHUB 250 0.015 0 0 0 0\n"
           "C2     JHUB J3   300 0.012 0 0 0 0\n"
           "C3     J3   O1   300 0.013 0 0 0 0\n"
           "\n[ORIFICES]\n"
           "OR1    JHUB J3   SIDE 0.0 0.65 NO 0\n"
           "\n[XSECTIONS]\n"
           "C1A    CIRCULAR 1.0 0 0 0 1\n"
           "C1B    CIRCULAR 0.9 0 0 0 1\n"
           "C2     CIRCULAR 1.1 0 0 0 1\n"
           "C3     CIRCULAR 1.2 0 0 0 1\n"
           "OR1    CIRCULAR 0.6 0 0 0 1\n"
           "\n[INFLOWS]\n"
           "J1A    FLOW QINA 1 1 1\n"
           "J1B    FLOW QINB 1 1 1\n"
           "\n[TIMESERIES]\n"
           "QINA   0:00 0.05\n"
           "QINA   0:10 0.05\n"
           "QINA   0:11 0.18\n"
           "QINA   6:00 0.18\n"
           "QINB   0:00 0.04\n"
           "QINB   0:15 0.04\n"
           "QINB   0:16 0.12\n"
           "QINB   6:00 0.12\n"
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

#ifdef SLOT_VARSTEP_HAS_2D
std::string coupled2dSlotDeck(double coupling_area_m2) {
    std::ostringstream m;
    m << std::fixed << std::setprecision(4);
    m << "[OPTIONS]\n"
         "FLOW_UNITS           CMS\n"
         "FLOW_ROUTING         DYNWAVE\n"
         "SURCHARGE_METHOD     SLOT\n"
         "START_DATE           01/01/2026\n"
         "START_TIME           00:00:00\n"
         "END_DATE             01/01/2026\n"
         "END_TIME             00:30:00\n"
         "REPORT_STEP          00:01:00\n"
         "ROUTING_STEP         30\n"
         "VARIABLE_STEP        0.75\n"
         "LENGTHENING_STEP     0\n"
         "MAX_TRIALS           8\n"
         "ALLOW_PONDING        NO\n"
         "\n"
         "[JUNCTIONS]\n"
         "J1      0.0   1.0   0.95   0.0   0\n"
         "\n"
         "[OUTFALLS]\n"
         "O1      0.0   FIXED 0.95   NO\n"
         "\n"
         "[CONDUITS]\n"
         "C1      J1    O1  300.0   0.013   0   0   0\n"
         "\n"
         "[XSECTIONS]\n"
         "C1      CIRCULAR  0.4   0   0   0   1\n"
         "\n"
         "[2D_OPTIONS]\n"
         "INTEGRATOR       EXPLICIT\n"
         "LTS_TIERS        4\n"
         "MAX_TIMESTEP     30\n"
         "DRY_DEPTH        0.002\n"
         "COUPLING_CD      0.7\n"
         "REPORT_2D        NO\n"
         "\n"
         "[2D_VERTICES]\n"
         " 0.0    0.0   1.0\n"
         "10.0    0.0   1.0\n"
         "10.0   10.0   1.0\n"
         " 0.0   10.0   1.0\n"
         "\n"
         "[2D_TRIANGLES]\n"
         "0     1   2   0.03\n"
         "0     2   3   0.03\n"
         "\n"
         "[2D_VERTEX_NODE_MAP]\n"
         "0     J1    0.7  "
      << coupling_area_m2
      << "\n"
         "\n[REPORT]\n"
         "NODES ALL\n"
         "LINKS ALL\n";
    return m.str();
}

RunMetrics runCoupled2d(const fs::path& dir, const std::string& tag, double coupling_area_m2) {
    const auto inp = dir / (tag + ".inp");
    const auto rpt = dir / (tag + ".rpt");
    const auto out = dir / (tag + ".out");
    {
        std::ofstream f(inp);
        f << coupled2dSlotDeck(coupling_area_m2);
    }
    RunMetrics m;
    SWMM_Engine e = swmm_engine_create();
    EXPECT_NE(e, nullptr);
    EXPECT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                               nullptr),
              SWMM_OK)
        << tag << ": " << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK) << tag << ": " << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_start(e, 1), SWMM_OK) << tag << ": " << swmm_get_last_error_msg(e);
    double elapsed = 0.0;
    double prev_s = 0.0;
    while (true) {
        const double rain = (prev_s < 600.0) ? 0.002 : 0.0;
        EXPECT_EQ(
            swmm_2d_force_rainfall_uniform(e, rain, SWMM_FORCING_OVERRIDE, SWMM_FORCING_PERSIST),
            SWMM_OK);
        const int rc = swmm_engine_step(e, &elapsed);
        EXPECT_EQ(rc, SWMM_OK) << tag << ": " << swmm_get_last_error_msg(e);
        if (rc != SWMM_OK || elapsed <= 0.0)
            break;
        m.step_days.push_back(elapsed);
        prev_s = elapsed * 86400.0;
    }
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    parseReportMetrics(m, rpt, out);
    return m;
}
#endif

} // namespace

TEST(SlotVariableStepSurcharged, ThreePipe30sAnd60sLegacyAndV6Explicit) {
    CaseDir out_dir("3pipe_explicit");

    // Mass-conserving fixed-step references (dt = 5 s, VARIABLE_STEP = 0):
    // EXTRAN and TPA both close continuity within 0.05%. SLOT carries a known pre-existing
    // ~-1.93% t=0 storage accounting offset on initially-surcharged conduits; we record both
    // the true EXTRAN/TPA references and the fixed-5 s SLOT baseline rather than treating
    // -1.93% as mass-balanced.
    const RunMetrics ref_extran =
        runV6(out_dir.dir, "ref5_extran", threePipeSurchargedDeck("EXTRAN", 5.0, 0.0, 0.01, 8));
    const RunMetrics ref_tpa =
        runV6(out_dir.dir, "ref5_tpa", threePipeSurchargedDeck("TPA", 5.0, 0.0, 0.01, 8));
    EXPECT_LT(std::fabs(ref_extran.continuity_err_pct), 0.05)
        << "5 s EXTRAN reference cont=" << ref_extran.continuity_err_pct << "%";
    EXPECT_LT(std::fabs(ref_tpa.continuity_err_pct), 0.05)
        << "5 s TPA reference cont=" << ref_tpa.continuity_err_pct << "%";

    const std::string ref_slot_deck = threePipeSurchargedDeck("SLOT", 5.0, 0.0, 0.01, 8);
    const RunMetrics ref_leg = runLegacy(out_dir.dir, "ref5_slot", ref_slot_deck);
    const RunMetrics ref_v6 = runV6(out_dir.dir, "ref5_slot", ref_slot_deck);
    ASSERT_DOUBLE_EQ(ref_leg.non_conv_pct, 0.0);
    ASSERT_DOUBLE_EQ(ref_v6.non_conv_pct, 0.0);

    for (const double dt : {30.0, 60.0}) {
        SCOPED_TRACE("ROUTING_STEP=" + std::to_string(dt));
        const std::string tag = "dt" + std::to_string(static_cast<int>(dt));
        const std::string deck = threePipeSurchargedDeck("SLOT", dt, 0.75, 0.01, 8);

        const RunMetrics leg = runLegacy(out_dir.dir, tag, deck);
        const RunMetrics v6 = runV6(out_dir.dir, tag, deck);

        ASSERT_FALSE(std::isnan(leg.continuity_err_pct));
        ASSERT_FALSE(std::isnan(leg.non_conv_pct));
        EXPECT_LT(std::fabs(leg.continuity_err_pct - ref_leg.continuity_err_pct), 0.25)
            << "legacy cont=" << leg.continuity_err_pct << "% vs ref=" << ref_leg.continuity_err_pct
            << "% NC=" << leg.non_conv_pct << "% dt_avg=" << leg.avg_step_sec;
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

        // Time-Step Critical Elements distinguishes pressure-limited nodes from Courant-critical.
        const std::string leg_crit = extractSection(leg.rpt_text, "Time-Step Critical Elements");
        const std::string v6_crit = extractSection(v6.rpt_text, "Time-Step Critical Elements");
        EXPECT_NE(leg_crit.find(", pressure)"), std::string::npos) << leg_crit;
        EXPECT_NE(v6_crit.find(", pressure)"), std::string::npos) << v6_crit;

        expectSameRoutingSteps(leg, v6, 6.0 * 3600.0);
    }
}

TEST(SlotVariableStepSurcharged, SemiImplicit30sConvergesWithoutLimiter) {
    CaseDir out_dir("3pipe_semi_implicit");
    const RunMetrics ref_si =
        runV6(out_dir.dir, "ref5_si",
              threePipeSurchargedDeck("SLOT", 5.0, 0.0, 0.01, 8, "SEMI_IMPLICIT"));

    // Under NODE_CONTINUITY SEMI_IMPLICIT, the implicit denominator A + 0.5*dt*sumdqdh handles
    // surcharge stiffness directly: the explicit pressure-step limiter must NOT fire at 30 s.
    const RunMetrics v6 =
        runV6(out_dir.dir, "si_dt30",
              threePipeSurchargedDeck("SLOT", 30.0, 0.75, 0.01, 8, "SEMI_IMPLICIT"));
    ASSERT_FALSE(std::isnan(v6.continuity_err_pct));
    ASSERT_FALSE(std::isnan(v6.non_conv_pct));
    EXPECT_LT(std::fabs(v6.continuity_err_pct - ref_si.continuity_err_pct), 0.25)
        << "v6 SEMI_IMPLICIT cont=" << v6.continuity_err_pct
        << "% vs ref=" << ref_si.continuity_err_pct << "% NC=" << v6.non_conv_pct
        << "% dt_avg=" << v6.avg_step_sec;
    EXPECT_LT(v6.non_conv_pct, 5.0)
        << "v6 SEMI_IMPLICIT NC=" << v6.non_conv_pct << "% dt_avg=" << v6.avg_step_sec;
    EXPECT_GT(v6.avg_step_sec, 28.0)
        << "pressure-step limiter must be skipped under SEMI_IMPLICIT (dt_avg=" << v6.avg_step_sec
        << ")";
    const std::string crit = extractSection(v6.rpt_text, "Time-Step Critical Elements");
    EXPECT_EQ(crit.find(", pressure)"), std::string::npos) << crit;
}

TEST(SlotVariableStepSurcharged, PhysicalChamberJunctionsSkippedByLimiter) {
    CaseDir out_dir("physical_chamber");

    // Physical-chamber junctions (storageArea > 0) solve an implicit chamber+pipe volume residual
    // and must be skipped by getPressureStep() in both legacy C and v6 C++.
    const std::string deck =
        threePipeSurchargedDeck("SLOT", 30.0, 0.75, 0.01, 30, "", 10.0, 1.0e-6);
    const RunMetrics leg = runLegacy(out_dir.dir, "chamber30", deck);
    const RunMetrics v6 = runV6(out_dir.dir, "chamber30", deck);

    ASSERT_FALSE(std::isnan(leg.continuity_err_pct));
    ASSERT_FALSE(std::isnan(v6.continuity_err_pct));
    EXPECT_LT(std::fabs(leg.continuity_err_pct), 0.1) << "legacy cont=" << leg.continuity_err_pct;
    EXPECT_LT(std::fabs(v6.continuity_err_pct), 0.1) << "v6 cont=" << v6.continuity_err_pct;
    EXPECT_GT(leg.avg_step_sec, 28.0) << "legacy chamber avg_dt=" << leg.avg_step_sec;
    EXPECT_GT(v6.avg_step_sec, 28.0) << "v6 chamber avg_dt=" << v6.avg_step_sec;
    EXPECT_EQ(extractSection(leg.rpt_text, "Time-Step Critical Elements").find(", pressure)"),
              std::string::npos);
    EXPECT_EQ(extractSection(v6.rpt_text, "Time-Step Critical Elements").find(", pressure)"),
              std::string::npos);
    expectSameRoutingSteps(leg, v6, 6.0 * 3600.0);
}

TEST(SlotVariableStepSurcharged, BudgetDecoupledFromVariableStepAndHighRoughness) {
    CaseDir out_dir("decoupled_budget_and_n");

    // Fixed target stiffness budget (mu_target = 10.0, decoupled from CourantFactor):
    // lowering VARIABLE_STEP to 0.50 must NOT needlessly shorten pressure-limited steps,
    // and raising VARIABLE_STEP to 1.00 or 2.00 must stay bounded identically.
    std::vector<double> leg_steps_vs;
    std::vector<double> v6_steps_vs;
    for (const double vs : {0.50, 0.75, 1.00, 2.00}) {
        SCOPED_TRACE("VARIABLE_STEP=" + std::to_string(vs));
        const std::string tag = "vs_" + std::to_string(static_cast<int>(vs * 100));
        const std::string deck = threePipeSurchargedDeck("SLOT", 30.0, vs, 0.01, 8);
        const RunMetrics leg = runLegacy(out_dir.dir, tag, deck);
        const RunMetrics v6 = runV6(out_dir.dir, tag, deck);
        EXPECT_LT(leg.non_conv_pct, 1.0);
        EXPECT_LT(v6.non_conv_pct, 1.0);
        expectSameRoutingSteps(leg, v6, 6.0 * 3600.0);
        leg_steps_vs.push_back(leg.avg_step_sec);
        v6_steps_vs.push_back(v6.avg_step_sec);
    }
    for (std::size_t k = 1; k < leg_steps_vs.size(); ++k) {
        EXPECT_NEAR(leg_steps_vs[0], leg_steps_vs[k], 1.0e-2)
            << "legacy pressure-limited avg_dt should not vary with VARIABLE_STEP";
        EXPECT_NEAR(v6_steps_vs[0], v6_steps_vs[k], 1.0e-2)
            << "v6 pressure-limited avg_dt should not vary with VARIABLE_STEP";
    }

    // Convergence holds across high roughness n = 0.03 and n = 0.10 at dt = 60 s.
    for (const double n : {0.03, 0.10}) {
        const std::string n_tag = "n" + std::to_string(static_cast<int>(n * 1000));
        const RunMetrics ref = runLegacy(out_dir.dir, n_tag + "_ref5",
                                         threePipeSurchargedDeck("SLOT", 5.0, 0.0, n, 8));
        ASSERT_DOUBLE_EQ(ref.non_conv_pct, 0.0);

        const std::string deck = threePipeSurchargedDeck("SLOT", 60.0, 0.75, n, 8);
        const RunMetrics leg = runLegacy(out_dir.dir, n_tag + "_dt60", deck);
        const RunMetrics v6 = runV6(out_dir.dir, n_tag + "_dt60", deck);

        EXPECT_LT(std::fabs(leg.continuity_err_pct - ref.continuity_err_pct), 0.25);
        EXPECT_LT(leg.non_conv_pct, 1.0);
        EXPECT_LT(std::fabs(v6.continuity_err_pct - ref.continuity_err_pct), 0.25);
        EXPECT_LT(v6.non_conv_pct, 1.0);
        expectSameRoutingSteps(leg, v6, 6.0 * 3600.0);
    }
}

// Issue #387: each slot-sealed junction's Newton step held its neighbours' heads fixed, so along a
// run of sealed junctions the trials converged at sqrt(1/2) per trial or slower (this chain: 3.68
// trials per step, 1.11 % of steps unconverged, -0.060 % continuity). Adjoining sealed junctions
// now take the step together (2.60 trials, none unconverged), in both engines alike.
TEST(SlotVariableStepSurcharged, AdjoiningSealedJunctionsConvergeTogether) {
    CaseDir out_dir("sealed_chain");
    const std::string deck = sealedChainDeck();
    const RunMetrics leg = runLegacy(out_dir.dir, "chain", deck);
    const RunMetrics v6 = runV6(out_dir.dir, "chain", deck);
    for (const RunMetrics* m : {&leg, &v6}) {
        const double trials = parseMetricAfter(m->rpt_text, "Routing Time Step Summary",
                                               "Average Iterations per Step");
        EXPECT_LT(trials, 3.0);
        EXPECT_EQ(m->non_conv_pct, 0.0);
        EXPECT_LT(std::fabs(m->continuity_err_pct), 0.01);
    }
    EXPECT_EQ(
        parseMetricAfter(leg.rpt_text, "Routing Time Step Summary", "Average Iterations per Step"),
        parseMetricAfter(v6.rpt_text, "Routing Time Step Summary", "Average Iterations per Step"));
    EXPECT_EQ(leg.continuity_err_pct, v6.continuity_err_pct);
    expectSameRoutingSteps(leg, v6, 4.0 * 3600.0);
}

TEST(SlotVariableStepSurcharged, SurchargedOrificeRegulatorDqdhUnscaled) {
    CaseDir out_dir("surcharged_orifice");
    const std::string deck = surchargedOrificeDeck();

    const RunMetrics leg = runLegacy(out_dir.dir, "orifice", deck);
    const RunMetrics v6 = runV6(out_dir.dir, "orifice", deck);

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
    EXPECT_LT(v6.non_conv_pct, 5.0) << "v6 orifice cont=" << v6.continuity_err_pct
                                    << "% NC=" << v6.non_conv_pct << "% dt_avg=" << v6.avg_step_sec;
    EXPECT_LT(v6.avg_step_sec, 5.0)
        << "dt-independent orifice dqdh should limit avg step below 5 s in v6";
    EXPECT_NE(extractSection(v6.rpt_text, "Time-Step Critical Elements").find(", pressure)"),
              std::string::npos);

    expectSameRoutingSteps(leg, v6, 6.0 * 3600.0);
}

TEST(SlotVariableStepSurcharged, StreetInletExchangeInletTestAndExample7) {
    CaseDir out_dir("street_inlets");
    const fs::path tests_root(SLOT_VARSTEP_TEST_DATA_DIR);

    // 1) InletTest (inlet_test_slot.inp) at ROUTING_STEP 30 s, SLOT EXPLICIT.
    //    Before inlet conductance was added to sumdqdh_reg, NC was 25.03% (avg_dt 14.81 s).
    const std::string inlet_raw =
        readTextFile(tests_root / "unit/engine/data/inlet_submergence/inlet_test_slot.inp");
    ASSERT_FALSE(inlet_raw.empty());
    const std::string inlet_30 =
        patchOption(patchOption(inlet_raw, "ROUTING_STEP", "30"), "REPORT_STEP", "00:01:00");

    const RunMetrics inl_leg = runLegacy(out_dir.dir, "inlet_test_30", inlet_30);
    const RunMetrics inl_v6 = runV6(out_dir.dir, "inlet_test_30", inlet_30);
    EXPECT_NE(inl_leg.rpt_text.find("Routing Time Step ........ 30.00 sec"), std::string::npos);
    EXPECT_NE(inl_v6.rpt_text.find("Routing Time Step ........ 30.00 sec"), std::string::npos);
    EXPECT_NE(inl_leg.rpt_text.find("Report Time Step ......... 00:01:00"), std::string::npos);
    EXPECT_NE(inl_v6.rpt_text.find("Report Time Step ......... 00:01:00"), std::string::npos);
    EXPECT_LT(std::fabs(inl_leg.continuity_err_pct), 0.5);
    EXPECT_LT(std::fabs(inl_v6.continuity_err_pct), 0.5);
    EXPECT_LT(inl_leg.non_conv_pct, 1.0) << "InletTest legacy NC=" << inl_leg.non_conv_pct;
    EXPECT_LT(inl_v6.non_conv_pct, 1.0) << "InletTest v6 NC=" << inl_v6.non_conv_pct;
    EXPECT_LT(inl_v6.avg_step_sec, 6.0) << "InletTest avg_dt=" << inl_v6.avg_step_sec;
    EXPECT_NE(extractSection(inl_leg.rpt_text, "Time-Step Critical Elements").find(", pressure)"),
              std::string::npos);
    EXPECT_NE(extractSection(inl_v6.rpt_text, "Time-Step Critical Elements").find(", pressure)"),
              std::string::npos);
    expectSameRoutingSteps(inl_leg, inl_v6, 6.0 * 3600.0);

    // 2) Example7-Inlets switched to SURCHARGE_METHOD SLOT at ROUTING_STEP 30 s.
    //    Before inlet conductance was added, NC was 11.79% (avg_dt 6.09 s, 0 pressure-limited).
    const std::string ex7_raw = readTextFile(tests_root / "parity/inlets/Example7-Inlets.inp");
    ASSERT_FALSE(ex7_raw.empty());
    const std::string ex7_slot_30 =
        patchOption(patchOption(ex7_raw, "SURCHARGE_METHOD", "SLOT"), "ROUTING_STEP", "30");

    const RunMetrics ex7_leg = runLegacy(out_dir.dir, "ex7_slot_30", ex7_slot_30);
    const RunMetrics ex7_v6 = runV6(out_dir.dir, "ex7_slot_30", ex7_slot_30);
    EXPECT_NE(ex7_leg.rpt_text.find("Routing Time Step ........ 30.00 sec"), std::string::npos);
    EXPECT_NE(ex7_v6.rpt_text.find("Routing Time Step ........ 30.00 sec"), std::string::npos);
    EXPECT_LT(std::fabs(ex7_leg.continuity_err_pct), 0.5);
    EXPECT_LT(std::fabs(ex7_v6.continuity_err_pct), 0.5);
    EXPECT_LT(ex7_leg.non_conv_pct, 6.5) << "Ex7 legacy NC=" << ex7_leg.non_conv_pct;
    EXPECT_LT(ex7_v6.non_conv_pct, 6.5) << "Ex7 v6 NC=" << ex7_v6.non_conv_pct;
    EXPECT_LT(ex7_v6.avg_step_sec, 5.0) << "Ex7 avg_dt=" << ex7_v6.avg_step_sec;
    EXPECT_NE(extractSection(ex7_leg.rpt_text, "Time-Step Critical Elements").find(", pressure)"),
              std::string::npos);
    EXPECT_NE(extractSection(ex7_v6.rpt_text, "Time-Step Critical Elements").find(", pressure)"),
              std::string::npos);
    expectSameRoutingSteps(ex7_leg, ex7_v6, 3.0 * 3600.0);
}

#ifdef SLOT_VARSTEP_HAS_2D
TEST(SlotVariableStepSurcharged, TwoDimensionalCouplingConductanceEngages) {
    CaseDir out_dir("coupling_2d");

    // Surcharged 1D junction J1 (pipe crown 0.4 m, initial depth 0.95 m, outfall fixed at 0.95 m)
    // coupled to a 100 m^2 2D pan receiving rain. Larger coupling area produces larger 2D
    // exchange conductance |dQ_2D/dh|, which feeds sumdqdh_reg and tightens getPressureStep().
    const RunMetrics loose = runCoupled2d(out_dir.dir, "coupled_loose", 0.05);
    const RunMetrics stiff = runCoupled2d(out_dir.dir, "coupled_stiff", 4.0);

    ASSERT_FALSE(std::isnan(loose.avg_step_sec));
    ASSERT_FALSE(std::isnan(stiff.avg_step_sec));
    // J1 starts surcharged at 0.95 m above its 0.4 m crown, so SLOT carries its ~-2.0% t=0
    // initial-slot accounting offset in both runs; 2D surface continuity stays exact (< 0.05%)
    // and both 1D runs agree closely while the stiffer 2D coupling visibly tightens avg_dt.
    EXPECT_LT(std::fabs(loose.continuity_err_pct), 2.5)
        << "loose cont=" << loose.continuity_err_pct;
    EXPECT_LT(std::fabs(stiff.continuity_err_pct), 2.5)
        << "stiff cont=" << stiff.continuity_err_pct;
    EXPECT_LT(std::fabs(stiff.continuity_err_pct - loose.continuity_err_pct), 0.25);
    EXPECT_LT(std::fabs(parseMetricAfter(stiff.rpt_text, "2D Surface Routing Continuity",
                                         "Continuity Error (%)")),
              0.05);
    EXPECT_LT(stiff.non_conv_pct, 1.0);
    EXPECT_LT(stiff.avg_step_sec, 0.5 * loose.avg_step_sec)
        << "stiff 2D coupling conductance should tighten avg_dt (" << stiff.avg_step_sec
        << " s vs loose " << loose.avg_step_sec << " s)";
    EXPECT_NE(extractSection(stiff.rpt_text, "Time-Step Critical Elements").find(", pressure)"),
              std::string::npos)
        << extractSection(stiff.rpt_text, "Time-Step Critical Elements");
}
#endif

TEST(SlotVariableStepSurcharged, DynamicSlotPureConduitUnshortened) {
    CaseDir out_dir("dynamic_slot_3pipe");

    // DYNAMIC_SLOT already applies its own L / (|v| + c_p) pressure-celerity CFL in getLinkStep()
    // (~8.96 s on the 3-pipe deck). Including DYNAMIC_SLOT in tracksPressureStep() acts only as a
    // safety net for stiff regulators/inlets/2D exchange and must NOT shorten pure-conduit steps
    // or emit ", pressure)" critical-node entries.
    const RunMetrics r =
        runV6(out_dir.dir, "ds_30", threePipeSurchargedDeck("DYNAMIC_SLOT", 30.0, 0.75, 0.01, 8));
    ASSERT_FALSE(std::isnan(r.avg_step_sec));
    ASSERT_FALSE(std::isnan(r.non_conv_pct));
    EXPECT_NE(r.rpt_text.find("Routing Time Step ........ 30.00 sec"), std::string::npos);
    EXPECT_LT(r.non_conv_pct, 1.0) << "DYNAMIC_SLOT NC=" << r.non_conv_pct;
    EXPECT_NEAR(r.avg_step_sec, 8.96, 0.25)
        << "DYNAMIC_SLOT pure-conduit avg_dt should remain unshortened near 8.96 s (got "
        << r.avg_step_sec << " s)";
    const std::string crit = extractSection(r.rpt_text, "Time-Step Critical Elements");
    EXPECT_EQ(crit.find(", pressure)"), std::string::npos) << crit;
}

TEST(SlotVariableStepSurcharged, Tpa30sAnd60sExplicitAndSemiImplicit) {
    CaseDir out_dir("tpa_30_60");

    // 1) TPA SEMI_IMPLICIT: with the trapezoidal->instantaneous phi-fade extended to sealed TPA
    //    junctions (matching EXTRAN), small-step (0.5 s), 30 s, and 60 s runs all converge cleanly
    //    without triggering the explicit pressure-step limiter (<0.25% continuity, <3% NC).
    for (const double dt : {0.5, 30.0, 60.0}) {
        SCOPED_TRACE("TPA SEMI_IMPLICIT dt=" + std::to_string(dt));
        const std::string tag =
            (dt < 1.0) ? "tpa_si_0p5" : ("tpa_si_" + std::to_string(static_cast<int>(dt)));
        const RunMetrics r = runV6(
            out_dir.dir, tag, threePipeSurchargedDeck("TPA", dt, 0.75, 0.01, 8, "SEMI_IMPLICIT"));
        EXPECT_LT(std::fabs(r.continuity_err_pct), 0.25)
            << "TPA SI cont=" << r.continuity_err_pct << "% NC=" << r.non_conv_pct;
        EXPECT_LT(r.non_conv_pct, 3.0)
            << "TPA SI cont=" << r.continuity_err_pct << "% NC=" << r.non_conv_pct;
        const double min_expected_dt = (dt < 1.0) ? (0.9 * dt) : (dt - 2.0);
        EXPECT_GT(r.avg_step_sec, min_expected_dt)
            << "TPA SI must skip pressure-step limiter (avg_dt=" << r.avg_step_sec << ")";
        EXPECT_EQ(extractSection(r.rpt_text, "Time-Step Critical Elements").find(", pressure)"),
                  std::string::npos);
    }

    // 2) TPA EXPLICIT on 3-pipe at 30 s and 60 s: getPressureStep() engages (~10.69 s avg_dt,
    //    2.08% NC vs 29.96 s / 59.83 s and 3.05% / 3.88% NC on base). Continuity still reads
    //    +6.22% at both 30 s and 60 s (5 s TPA reference: -0.024%) because the variable step's
    //    first step is MINIMUM_STEP (0.5 s), where the zero-storage head update of this initially
    //    surcharged network spikes (issue #250): the same deck with MINIMUM_STEP 5 closes
    //    continuity under the limiter. A blanket pressure-celerity CFL is intentionally omitted
    //    because it shortens test_engine_tpa_continuity's force main past its 2% parity tolerance
    //    against 30 s EXTRAN.
    for (const double dt : {30.0, 60.0}) {
        SCOPED_TRACE("TPA EXPLICIT dt=" + std::to_string(dt));
        const std::string tag = "tpa_exp_" + std::to_string(static_cast<int>(dt));
        const RunMetrics r =
            runV6(out_dir.dir, tag, threePipeSurchargedDeck("TPA", dt, 0.75, 0.01, 8));
        EXPECT_LT(r.non_conv_pct, 2.5)
            << "TPA EXP cont=" << r.continuity_err_pct << "% NC=" << r.non_conv_pct;
        EXPECT_LT(r.avg_step_sec, 15.0) << "TPA EXP avg_dt=" << r.avg_step_sec;
        EXPECT_NE(extractSection(r.rpt_text, "Time-Step Critical Elements").find(", pressure)"),
                  std::string::npos);

        const RunMetrics r5 = runV6(
            out_dir.dir, tag + "_min5",
            patchOption(threePipeSurchargedDeck("TPA", dt, 0.75, 0.01, 8), "MINIMUM_STEP", "5"));
        EXPECT_LT(std::fabs(r5.continuity_err_pct), 0.25)
            << "TPA EXP MINIMUM_STEP 5 cont=" << r5.continuity_err_pct
            << "% NC=" << r5.non_conv_pct;
        EXPECT_LT(r5.non_conv_pct, 2.5) << "TPA EXP MINIMUM_STEP 5 cont=" << r5.continuity_err_pct
                                        << "% NC=" << r5.non_conv_pct;
        EXPECT_LT(r5.avg_step_sec, 15.0) << "TPA EXP MINIMUM_STEP 5 avg_dt=" << r5.avg_step_sec;
        EXPECT_NE(extractSection(r5.rpt_text, "Time-Step Critical Elements").find(", pressure)"),
                  std::string::npos);
    }

    // 3) Example7-Inlets under TPA EXPLICIT at 30 s: closes continuity and converges cleanly.
    const fs::path tests_root(SLOT_VARSTEP_TEST_DATA_DIR);
    const std::string ex7_raw = readTextFile(tests_root / "parity/inlets/Example7-Inlets.inp");
    ASSERT_FALSE(ex7_raw.empty());
    const std::string ex7_tpa_30 =
        patchOption(patchOption(ex7_raw, "SURCHARGE_METHOD", "TPA"), "ROUTING_STEP", "30");
    const RunMetrics ex7_tpa = runV6(out_dir.dir, "ex7_tpa_30", ex7_tpa_30);
    EXPECT_NE(ex7_tpa.rpt_text.find("Routing Time Step ........ 30.00 sec"), std::string::npos);
    EXPECT_LT(std::fabs(ex7_tpa.continuity_err_pct), 0.5);
    EXPECT_LT(ex7_tpa.non_conv_pct, 6.0);
    EXPECT_NE(extractSection(ex7_tpa.rpt_text, "Time-Step Critical Elements").find(", pressure)"),
              std::string::npos);
}

TEST(SlotVariableStepSurcharged, CheckpointRestoreRebuildsPressureStepState) {
    CaseDir out_dir("checkpoint_restore");

    auto verifyRoundTrip = [&](const std::string& tag, const std::string& deck, double split_sec) {
        SCOPED_TRACE(tag);
        const auto inp = out_dir.dir / (tag + ".inp");
        {
            std::ofstream f(inp);
            f << deck;
        }
        const auto rpt_cont = out_dir.dir / (tag + "_cont.rpt");
        const auto rpt_rest = out_dir.dir / (tag + "_rest.rpt");
        const auto ckpt_path = out_dir.dir / (tag + ".ckpt");

        SWMM_CheckpointSessionOptions opts{};
        opts.struct_size = sizeof(opts);
        opts.schema_version = 1;
        opts.output = SWMM_CHECKPOINT_OUTPUT_NONE;

        // 1) Continuous reference run that also saves a checkpoint once elapsed >= split_sec.
        std::vector<double> cont_post_steps;
        bool saved = false;
        {
            SWMM_Engine e = swmm_engine_create();
            ASSERT_NE(e, nullptr);
            ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt_cont.string().c_str(), nullptr,
                                       nullptr),
                      SWMM_OK)
                << swmm_get_last_error_msg(e);
            ASSERT_EQ(swmm_checkpoint_start_session(e, &opts), SWMM_OK)
                << swmm_checkpoint_last_error_msg();
            double elapsed = 0.0;
            while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
                if (saved) {
                    cont_post_steps.push_back(elapsed);
                } else if (elapsed * 86400.0 >= split_sec) {
                    ASSERT_EQ(swmm_checkpoint_save(e, ckpt_path.string().c_str()), SWMM_OK)
                        << swmm_checkpoint_last_error_msg();
                    saved = true;
                }
            }
            ASSERT_TRUE(saved);
            EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
            EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
            swmm_engine_close(e);
            swmm_engine_destroy(e);
        }

        // 2) Fresh engine restores the checkpoint and completes the run; rebuildPressureStepState()
        //    must reproduce the exact post-checkpoint variable steps and final report stats.
        std::vector<double> rest_post_steps;
        {
            SWMM_Engine e = swmm_engine_create();
            ASSERT_NE(e, nullptr);
            ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt_rest.string().c_str(), nullptr,
                                       nullptr),
                      SWMM_OK)
                << swmm_get_last_error_msg(e);
            ASSERT_EQ(swmm_checkpoint_start_session(e, &opts), SWMM_OK)
                << swmm_checkpoint_last_error_msg();
            ASSERT_EQ(swmm_checkpoint_restore(e, ckpt_path.string().c_str()), SWMM_OK)
                << swmm_checkpoint_last_error_msg();
            double elapsed = 0.0;
            while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0)
                rest_post_steps.push_back(elapsed);
            EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
            EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
            swmm_engine_close(e);
            swmm_engine_destroy(e);
        }

        ASSERT_GT(cont_post_steps.size(), 10u);
        ASSERT_EQ(rest_post_steps.size(), cont_post_steps.size());
        for (std::size_t k = 0; k < cont_post_steps.size(); ++k) {
            ASSERT_NEAR(rest_post_steps[k] * 86400.0, cont_post_steps[k] * 86400.0, 1.0e-3)
                << "post-restore step " << k << " diverged";
        }
        const std::string r_cont = readTextFile(rpt_cont);
        const std::string r_rest = readTextFile(rpt_rest);
        EXPECT_NEAR(parseMetricAfter(r_rest, "Routing Time Step Summary", "Average Time Step"),
                    parseMetricAfter(r_cont, "Routing Time Step Summary", "Average Time Step"),
                    1.0e-2);
        EXPECT_EQ(extractSection(r_rest, "Time-Step Critical Elements"),
                  extractSection(r_cont, "Time-Step Critical Elements"));
    };

    verifyRoundTrip(
        "ckpt_3pipe_60",
        patchOption(threePipeSurchargedDeck("SLOT", 60.0, 0.75, 0.01, 8), "END_TIME", "01:00:00"),
        1800.0);
    verifyRoundTrip("ckpt_orifice_60", patchOption(surchargedOrificeDeck(), "END_TIME", "01:00:00"),
                    1800.0);
    verifyRoundTrip("ckpt_3way_60",
                    patchOption(surchargedThreeWayJunctionDeck(), "END_TIME", "01:00:00"), 1800.0);
    verifyRoundTrip(
        "ckpt_tpa_60",
        patchOption(threePipeSurchargedDeck("TPA", 60.0, 0.75, 0.01, 8), "END_TIME", "01:00:00"),
        1800.0);
    // Note: street-inlet junctions (nodes.is_inlet) are excluded from hydraulic checkpoints
    // upstream by Router::checkCheckpointProfile(); inlet_conductance_fn_ in
    // rebuildPressureStepState() is kept as a defensive hook if inlet checkpoints are enabled.
#ifdef SLOT_VARSTEP_HAS_2D
    {
        // Coupled 2D SLOT deck with mesh aquifer profile (required by managed surface sessions)
        // and initial 2D ponding (0.25 m) over coupling_area = 4.0 m^2 so 2D coupling conductance
        // feeds sumdqdh_reg and must be recovered by rebuildPressureStepState() on restore.
        std::string deck_2d = "[OPTIONS]\n"
                              "FLOW_UNITS           CMS\n"
                              "FLOW_ROUTING         DYNWAVE\n"
                              "SURCHARGE_METHOD     SLOT\n"
                              "START_DATE           01/01/2026\n"
                              "START_TIME           00:00:00\n"
                              "END_DATE             01/01/2026\n"
                              "END_TIME             00:05:00\n"
                              "REPORT_STEP          00:01:00\n"
                              "ROUTING_STEP         30\n"
                              "VARIABLE_STEP        0.75\n"
                              "LENGTHENING_STEP     0\n"
                              "MAX_TRIALS           8\n"
                              "ALLOW_PONDING        NO\n"
                              "\n[JUNCTIONS]\n"
                              "J1      0.0   1.0   0.95   0.0   0\n"
                              "\n[OUTFALLS]\n"
                              "O1      0.0   FIXED 0.95   NO\n"
                              "\n[CONDUITS]\n"
                              "C1      J1    O1  300.0   0.013   0   0   0\n"
                              "\n[XSECTIONS]\n"
                              "C1      CIRCULAR  0.4   0   0   0   1\n"
                              "\n[2D_OPTIONS]\n"
                              "INTEGRATOR       EXPLICIT\n"
                              "LTS_TIERS        1\n"
                              "MAX_TIMESTEP     5\n"
                              "DRY_DEPTH        0.002\n"
                              "COUPLING_CD      0.7\n"
                              "EVAPORATION      NO\n"
                              "INFILTRATION     NO\n"
                              "GROUNDWATER      YES\n"
                              "REPORT_2D        NO\n"
                              "\n[2D_VERTICES]\n"
                              " 0.0    0.0   1.0\n"
                              "10.0    0.0   1.0\n"
                              "10.0   10.0   1.0\n"
                              " 0.0   10.0   1.0\n"
                              "\n[2D_TRIANGLES]\n"
                              "0     1   2   0.03   0.25\n"
                              "0     2   3   0.03   0.25\n"
                              "\n[2D_VERTEX_NODE_MAP]\n"
                              "0     J1    0.7  4.0\n"
                              "\n[2D_AQUIFER_OPTIONS]\n"
                              "CLOSURE          CLOSED_FORM\n"
                              "NODE_ENROLMENT   ROWS\n"
                              "LINK_SEEPAGE     NONE\n"
                              "GW_ET            NONE\n"
                              "\n[2D_AQUIFER]\n"
                              "* 36 1 0.45 0.1 2 HG0 0.3 C_LOSS 0.02\n"
                              "\n[REPORT]\n"
                              "NODES ALL\n"
                              "LINKS ALL\n";
        verifyRoundTrip("ckpt_2d_30", deck_2d, 120.0);
    }
#endif
}

TEST(SlotVariableStepSurcharged, ExtranModeUntouched) {
    CaseDir out_dir("extran_untouched");
    const std::string deck = threePipeSurchargedDeck("EXTRAN", 60.0, 0.75, 0.01, 8);

    const RunMetrics leg = runLegacy(out_dir.dir, "extran", deck);
    const RunMetrics v6 = runV6(out_dir.dir, "extran", deck);

    // Baseline EXTRAN on this surcharged 60 s deck is untouched by the pressure-step limiter:
    // neither engine reports a pressure-limited node and both keep the ~60 s step. Its continuity
    // error comes from the variable step's first step at MINIMUM_STEP (issue #250) and is not
    // pinned here.
    EXPECT_GT(leg.avg_step_sec, 55.0)
        << "EXTRAN must not be throttled by the SLOT pressure-step limiter";
    EXPECT_EQ(extractSection(leg.rpt_text, "Time-Step Critical Elements").find(", pressure)"),
              std::string::npos);
    EXPECT_EQ(extractSection(v6.rpt_text, "Time-Step Critical Elements").find(", pressure)"),
              std::string::npos);

    EXPECT_NEAR(v6.continuity_err_pct, leg.continuity_err_pct, 1.0e-6);
    EXPECT_NEAR(v6.non_conv_pct, leg.non_conv_pct, 1.0e-6);
    EXPECT_NEAR(v6.avg_step_sec, leg.avg_step_sec, 1.0e-6);

    expectSameRoutingSteps(leg, v6, 6.0 * 3600.0);
    // Bytes 4..7 of a SWMM .out file store the engine version (53000 vs 60000);
    // compare the entire payload after the 8-byte magic+version header.
    ASSERT_GT(leg.out_bytes.size(), 8u);
    ASSERT_EQ(v6.out_bytes.size(), leg.out_bytes.size());
    EXPECT_TRUE(
        std::equal(leg.out_bytes.begin() + 8, leg.out_bytes.end(), v6.out_bytes.begin() + 8))
        << "EXTRAN binary output payload diverged between legacy and v6";
}

TEST(SlotVariableStepSurcharged, UnsurchargedFreeSurfaceSlotUntouched) {
    CaseDir out_dir("free_surface_slot");
    const std::string slot_deck = freeSurfaceUnsurchargedDeck("SLOT");
    const std::string extran_deck = freeSurfaceUnsurchargedDeck("EXTRAN");

    const RunMetrics leg_slot = runLegacy(out_dir.dir, "fs_slot", slot_deck);
    const RunMetrics leg_extran = runLegacy(out_dir.dir, "fs_extran", extran_deck);
    const RunMetrics v6_slot = runV6(out_dir.dir, "fs_slot", slot_deck);
    const RunMetrics v6_extran = runV6(out_dir.dir, "fs_extran", extran_deck);

    // Strictly below crown (all depths < 0.96 * yFull), SLOT and EXTRAN are identical
    // and the pressure-step limiter must be a complete no-op.
    EXPECT_EQ(leg_slot.step_days, leg_extran.step_days);
    EXPECT_EQ(leg_slot.out_bytes, leg_extran.out_bytes);
    EXPECT_EQ(v6_slot.step_days, v6_extran.step_days);
    EXPECT_EQ(v6_slot.out_bytes, v6_extran.out_bytes);
    EXPECT_EQ(extractSection(leg_slot.rpt_text, "Time-Step Critical Elements").find(", pressure)"),
              std::string::npos);
    EXPECT_EQ(extractSection(v6_slot.rpt_text, "Time-Step Critical Elements").find(", pressure)"),
              std::string::npos);
    expectSameRoutingSteps(leg_slot, v6_slot, 2.0 * 3600.0);
}

/// The "Initial Stored Volume" row of the routing continuity table, as printed.
static std::string initialStoredRow(const RunMetrics& m) {
    const auto pos = m.rpt_text.find("Initial Stored Volume");
    if (pos == std::string::npos)
        return {};
    return m.rpt_text.substr(pos, m.rpt_text.find('\n', pos) - pos);
}

TEST(SlotVariableStepSurcharged, SurchargedStartOpensTheLedgerWithItsSlotVolume) {
    CaseDir out_dir("3pipe_slot_start");
    // Water at rest above the crown and no inflow: nothing moves, so the ledger must close
    // exactly. Before the fix the first step booked each pipe's slot storage as water created
    // during the run (-7.76 % here, -1.93 % with the deck's inflow; issue #249), because the
    // initial volume used the area capped at a_full while the routing stored the slot too.
    for (const char* method : {"SLOT", "EXTRAN"}) {
        const std::string deck =
            threePipeSurchargedDeck(method, 5.0, 0.0, 0.01, 8, "", 0.0, 0.0, true);
        const RunMetrics leg = runLegacy(out_dir.dir, std::string("rest_") + method, deck);
        const RunMetrics v6 = runV6(out_dir.dir, std::string("rest_") + method, deck);
        EXPECT_NEAR(leg.continuity_err_pct, 0.0, 5.0e-4) << method;
        EXPECT_NEAR(v6.continuity_err_pct, 0.0, 5.0e-4) << method;
        EXPECT_EQ(initialStoredRow(leg), initialStoredRow(v6)) << method;
        EXPECT_FALSE(initialStoredRow(v6).empty()) << method;
    }
    // Under SLOT the opening volume carries the slot: more than the 707 m3 of the three full pipes.
    const RunMetrics slot =
        runV6(out_dir.dir, "rest_SLOT_again",
              threePipeSurchargedDeck("SLOT", 5.0, 0.0, 0.01, 8, "", 0.0, 0.0, true));
    EXPECT_NE(initialStoredRow(slot).find("0.762"), std::string::npos) << initialStoredRow(slot);

    // DYNAMIC_SLOT is a 6.0 method: the same rest test closes on the engine alone.
    const RunMetrics dps =
        runV6(out_dir.dir, "rest_DYNAMIC_SLOT",
              threePipeSurchargedDeck("DYNAMIC_SLOT", 5.0, 0.0, 0.01, 8, "", 0.0, 0.0, true));
    EXPECT_NEAR(dps.continuity_err_pct, 0.0, 5.0e-4);
}

TEST(SlotVariableStepSurcharged, PhysicalChambersHoldASurchargedStartAtSmallSteps) {
    CaseDir out_dir("chamber_rest");
    // Physical-chamber junctions solve an exact volume residual each step. Before the fix the
    // slot volume the first step booked on each pipe was charged to the chambers, which could
    // not supply it within a 1 s or 5 s step: both engines stopped with "Physical junction J1:
    // continuity residual ..." (ERROR 107) on a network at rest (issue #250, blocker of the
    // step-growth cap). At 30 s the flows carried it and the run passed.
    for (double dt : {1.0, 5.0}) {
        const std::string tag = "rest_chamber_dt" + std::to_string(static_cast<int>(dt));
        const std::string deck =
            threePipeSurchargedDeck("SLOT", dt, 0.0, 0.01, 30, "", 10.0, 1.0e-6, true);
        const RunMetrics leg = runLegacy(out_dir.dir, tag, deck);
        const RunMetrics v6 = runV6(out_dir.dir, tag, deck);
        EXPECT_EQ(leg.rpt_text.find("Physical junction"), std::string::npos) << tag;
        EXPECT_EQ(v6.rpt_text.find("Physical junction"), std::string::npos) << tag;
        EXPECT_NEAR(leg.continuity_err_pct, 0.0, 5.0e-4) << tag;
        EXPECT_NEAR(v6.continuity_err_pct, 0.0, 5.0e-4) << tag;
    }
    // With the deck's inflow the same chambers converge at a fixed 1 s step as they do at 30 s.
    const std::string deck = threePipeSurchargedDeck("SLOT", 1.0, 0.0, 0.01, 30, "", 10.0, 1.0e-6);
    const RunMetrics leg = runLegacy(out_dir.dir, "inflow_chamber_dt1", deck);
    const RunMetrics v6 = runV6(out_dir.dir, "inflow_chamber_dt1", deck);
    EXPECT_EQ(leg.rpt_text.find("Physical junction"), std::string::npos);
    EXPECT_EQ(v6.rpt_text.find("Physical junction"), std::string::npos);
    EXPECT_LT(std::fabs(leg.continuity_err_pct), 0.5);
    EXPECT_LT(std::fabs(v6.continuity_err_pct), 0.5);
}

/// Ten flat 300 m x 1 m pipes under 2 m of tailwater: every node 2.0 m deep, 0.02 m3/s into J1,
/// conduit InitFlow q0 (the deck of issue #256, after PR #255 by corinne-wf-home).
static std::string tenPipeInitFlowDeck(const std::string& surcharge_method, double q0) {
    std::ostringstream f;
    f << std::fixed << std::setprecision(3);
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
      << "ROUTING_STEP         5\n"
      << "VARIABLE_STEP        0\n"
      << "LENGTHENING_STEP     0\n"
      << "MAX_TRIALS           8\n\n"
      << "[JUNCTIONS]\n";
    for (int i = 1; i <= 10; ++i)
        f << "J" << i << "  0  50  2.0\n";
    f << "\n[OUTFALLS]\nO1  0  FIXED  2.0\n\n[CONDUITS]\n";
    for (int i = 1; i <= 10; ++i)
        f << "C" << i << "  J" << i << "  " << (i < 10 ? "J" + std::to_string(i + 1) : "O1")
          << "  300  0.01  0  0  " << q0 << "\n";
    f << "\n[XSECTIONS]\n";
    for (int i = 1; i <= 10; ++i)
        f << "C" << i << "  CIRCULAR  1.0  0  0  0\n";
    f << "\n[INFLOWS]\nJ1  FLOW  QIN\n\n[TIMESERIES]\nQIN  0:00  0.02\nQIN  6:00  0.02\n\n"
      << "[REPORT]\nNODES ALL\nLINKS ALL\n";
    return f.str();
}

TEST(SlotVariableStepSurcharged, InitFlowLeavesTheOpeningVolumeAlone) {
    CaseDir out_dir("initflow_opening");
    // Issue #256: a conduit InitFlow is a starting guess for the flow, not for the water the pipe
    // holds. With every node 2 m deep the ten pipes are full from the first step, yet the ledger
    // opened each q0 pipe at its normal depth: -50.854 % under EXTRAN in both engines, while the
    // same deck with InitFlow 0 closed at 0.000 %.
    for (const char* method : {"EXTRAN", "SLOT"}) {
        SCOPED_TRACE(method);
        const RunMetrics leg0 =
            runLegacy(out_dir.dir, std::string("q0_") + method, tenPipeInitFlowDeck(method, 0.0));
        const RunMetrics leg = runLegacy(out_dir.dir, std::string("q002_") + method,
                                         tenPipeInitFlowDeck(method, 0.02));
        const RunMetrics v60 =
            runV6(out_dir.dir, std::string("q0_") + method, tenPipeInitFlowDeck(method, 0.0));
        const RunMetrics v6 =
            runV6(out_dir.dir, std::string("q002_") + method, tenPipeInitFlowDeck(method, 0.02));
        EXPECT_FALSE(initialStoredRow(v6).empty());
        EXPECT_EQ(initialStoredRow(leg), initialStoredRow(leg0));
        EXPECT_EQ(initialStoredRow(v6), initialStoredRow(v60));
        EXPECT_EQ(initialStoredRow(v6), initialStoredRow(leg));
        EXPECT_NEAR(leg.continuity_err_pct, leg0.continuity_err_pct, 0.01);
        EXPECT_NEAR(v6.continuity_err_pct, v60.continuity_err_pct, 0.01);
        EXPECT_LT(std::fabs(leg.continuity_err_pct), 0.01);
        EXPECT_LT(std::fabs(v6.continuity_err_pct), 0.01);
    }
}

/// One 4500 ft triangular channel (TRAPEZOIDAL 9 / 0 / 3 / 3, A = 3 y^2) from a junction 6 ft deep
/// to a fixed outfall held at its own invert, 1 s long: the ends start 6 ft apart in depth.
static std::string triangularChannelDeck(const std::string& surcharge_method) {
    std::ostringstream f;
    f << "[OPTIONS]\n"
      << "FLOW_UNITS           CFS\n"
      << "FLOW_ROUTING         DYNWAVE\n"
      << "LINK_OFFSETS         DEPTH\n"
      << "SURCHARGE_METHOD     " << surcharge_method << "\n"
      << "START_DATE           01/01/2002\n"
      << "START_TIME           00:00:00\n"
      << "END_DATE             01/01/2002\n"
      << "END_TIME             00:00:01\n"
      << "REPORT_STEP          00:00:01\n"
      << "ROUTING_STEP         0.1\n"
      << "VARIABLE_STEP        0\n"
      << "LENGTHENING_STEP     0\n"
      << "INERTIAL_DAMPING     NONE\n"
      << "MIN_SURFAREA         12.557\n"
      << "MAX_TRIALS           20\n"
      << "HEAD_TOLERANCE       0.0001\n\n"
      << "[JUNCTIONS]\nJ1  101.6  9.4  6  0  0\n\n"
      << "[OUTFALLS]\nO1  89.9  FIXED  89.9  NO\n\n"
      << "[CONDUITS]\nC1  J1  O1  4500  0.016  0  0  0  0\n\n"
      << "[XSECTIONS]\nC1  TRAPEZOIDAL  9  0  3  3  1\n\n"
      << "[REPORT]\nNODES ALL\nLINKS ALL\n";
    return f.str();
}

TEST(SlotVariableStepSurcharged, UnequalEndDepthsOpenTheLedgerAtTheMeanOfTheEndAreas) {
    CaseDir out_dir("triangle_opening");
    // Issue #258: the ledger opened a conduit at A(mean end depth) while the dynamic wave books
    // (A(y1) + A(y2)) / 2 from its first step (dwflow.c newVolume). For this channel A(3 ft) is
    // 27 ft2 and (A(6 ft) + A(0)) / 2 is 54 ft2: the run then reported half its water as created.
    // extran3-noinflow's 1030 carried 2.88 of its 3.12 acre-feet gap this way.
    for (const char* method : {"EXTRAN", "SLOT"}) {
        SCOPED_TRACE(method);
        const std::string deck = triangularChannelDeck(method);
        const RunMetrics leg = runLegacy(out_dir.dir, std::string("tri_") + method, deck);
        const RunMetrics v6 = runV6(out_dir.dir, std::string("tri_") + method, deck);
        // (3 * 36 + 0) / 2 ft2 * 4500 ft = 243,000 ft3 = 5.579 acre-feet (2.789 before).
        const double leg_init =
            parseMetricAfter(leg.rpt_text, "Flow Routing Continuity", "Initial Stored Volume");
        const double v6_init =
            parseMetricAfter(v6.rpt_text, "Flow Routing Continuity", "Initial Stored Volume");
        EXPECT_NEAR(leg_init, 5.579, 0.002);
        EXPECT_NEAR(v6_init, 5.579, 0.002);
        EXPECT_EQ(initialStoredRow(leg), initialStoredRow(v6));
        // The row is the gate. The error that remains is the first second's transient: the
        // junction drains on its MIN_SURFAREA floor, which the ledger never books, and the
        // (A(y1) + A(y2)) / 2 volume moves with the end depths rather than with the water.
        // Before the fix the run reported about -100 % (every cubic foot above A(3 ft) created);
        // after it -1.176 %. Since #304 the outfall books its surface-area share of the conduit,
        // (w_mid + w2) L / 4 per foot of end depth, as a junction there would, and this run, whose
        // ends start 6 ft apart and move in opposite directions, reads 4.845 %: the second-order
        // term (3 L / 4) (y1 - y2) (dy1 - dy2) that the two nodes of an interior conduit leave,
        // which the omitted share used to mask here. The legacy engine books the same share.
        EXPECT_LT(std::fabs(leg.continuity_err_pct), 6.0) << leg.continuity_err_pct;
        EXPECT_LT(std::fabs(v6.continuity_err_pct), 6.0) << v6.continuity_err_pct;
        EXPECT_NEAR(leg.continuity_err_pct, v6.continuity_err_pct, 0.002);
    }
}

/// A 500 ft DUMMY conduit from a junction 2 ft deep to a 3 ft pipe that drains to a free outfall.
static std::string dummyConduitDeck(const std::string& surcharge_method) {
    std::ostringstream f;
    f << "[OPTIONS]\n"
      << "FLOW_UNITS           CFS\n"
      << "FLOW_ROUTING         DYNWAVE\n"
      << "SURCHARGE_METHOD     " << surcharge_method << "\n"
      << "START_DATE           01/01/2002\n"
      << "START_TIME           00:00:00\n"
      << "END_DATE             01/01/2002\n"
      << "END_TIME             00:01:00\n"
      << "REPORT_STEP          00:00:10\n"
      << "ROUTING_STEP         1\n"
      << "VARIABLE_STEP        0\n\n"
      << "[JUNCTIONS]\nJ1  100  6  2\nJ2  99  6  1\n\n"
      << "[OUTFALLS]\nO1  98  FREE  NO\n\n"
      << "[CONDUITS]\nD1  J1  J2  500  0.015  0  0  0\nC1  J2  O1  400  0.015  0  0  0\n\n"
      << "[XSECTIONS]\nD1  DUMMY  0  0  0  0\nC1  CIRCULAR  3  0  0  0\n\n"
      << "[INFLOWS]\nJ1  FLOW  \"\"  FLOW  1.0  1.0  2\n\n"
      << "[REPORT]\nNODES ALL\nLINKS ALL\n";
    return f.str();
}

TEST(SlotVariableStepSurcharged, ADummyConduitStoresNothing) {
    CaseDir out_dir("dummy_conduit");
    // The #258 opening (initConduitVolume) caps a conduit's end depths at yFull and books
    // getArea = aFull. A DUMMY section's yFull and aFull are TINY (1e-6), so the legacy engine
    // opened this 500 ft DUMMY conduit with 0.0005 ft3, and, routing a DUMMY conduit as a
    // non-conduit link, never changed it: every period of the .out carried it, where 6.0 (and
    // legacy before #258, from xsect_getAofY(DUMMY) = 0) report 0. Benchmarks parity: 25 decks.
    for (const char* method : {"EXTRAN", "SLOT"}) {
        SCOPED_TRACE(method);
        const std::string deck = dummyConduitDeck(method);
        const auto inp = out_dir.dir / (std::string("dummy_") + method + ".inp");
        std::ofstream(inp) << deck;
        const std::string base = (out_dir.dir / (std::string("dummy_") + method)).string();

        ASSERT_EQ(swmm_open(inp.string().c_str(), (base + "_leg.rpt").c_str(), ""), 0);
        ASSERT_EQ(swmm_start(0), 0);
        double elapsed = 0.0;
        for (int k = 0; k < 5; ++k) {
            ASSERT_EQ(swmm_step(&elapsed), 0);
            EXPECT_EQ(swmm_getValue(swmm_LINK_VOLUME, 0), 0.0) << "legacy step " << k;
        }
        EXPECT_GT(swmm_getValue(swmm_LINK_VOLUME, 1), 0.0);
        EXPECT_EQ(swmm_end(), 0);
        EXPECT_EQ(swmm_close(), 0);

        SWMM_Engine e = swmm_engine_create();
        ASSERT_EQ(
            swmm_engine_open(e, inp.string().c_str(), (base + "_v6.rpt").c_str(), "", nullptr),
            SWMM_OK)
            << swmm_get_last_error_msg(e);
        ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK) << swmm_get_last_error_msg(e);
        ASSERT_EQ(swmm_engine_start(e, 0), SWMM_OK) << swmm_get_last_error_msg(e);
        for (int k = 0; k < 5; ++k) {
            ASSERT_EQ(swmm_engine_step(e, &elapsed), SWMM_OK);
            double volume = -1.0;
            ASSERT_EQ(swmm_link_get_volume(e, 0, &volume), SWMM_OK);
            EXPECT_EQ(volume, 0.0) << "6.0 step " << k;
        }
        swmm_engine_end(e);
        swmm_engine_close(e);
        swmm_engine_destroy(e);
    }
}

/// The #258 channel (TRAPEZOIDAL 9 / 0 / 3 / 3, A = 3 y^2, 4500 ft) from a junction @p init_depth
/// deep to a TIMESERIES outfall whose stage goes from @p stage0 to @p stage4 over 4 h and holds
/// for 4 h more. No inflow: every change of the conduit's water that no flow carries is the stage
/// boundary's (issue #304, S6-17; EXAM2_WITH_TIDE's conduit 1030 in miniature).
static std::string tidalChannelDeck(const std::string& surcharge_method, double init_depth,
                                    double stage0, double stage4) {
    std::ostringstream f;
    f << "[OPTIONS]\n"
      << "FLOW_UNITS           CFS\n"
      << "FLOW_ROUTING         DYNWAVE\n"
      << "LINK_OFFSETS         DEPTH\n"
      << "SURCHARGE_METHOD     " << surcharge_method << "\n"
      << "START_DATE           01/01/2002\n"
      << "START_TIME           00:00:00\n"
      << "END_DATE             01/01/2002\n"
      << "END_TIME             08:00:00\n"
      << "REPORT_STEP          00:10:00\n"
      << "ROUTING_STEP         10\n"
      << "VARIABLE_STEP        0\n"
      << "LENGTHENING_STEP     0\n"
      << "MIN_SURFAREA         12.566\n"
      << "MAX_TRIALS           8\n"
      << "HEAD_TOLERANCE       0.005\n\n"
      << "[JUNCTIONS]\nJ1  0  20  " << init_depth << "\n\n"
      << "[OUTFALLS]\nO1  0  TIMESERIES  STAGE  NO\n\n"
      << "[CONDUITS]\nC1  J1  O1  4500  0.015  0  0  0\n\n"
      << "[XSECTIONS]\nC1  TRAPEZOIDAL  9  0  3  3\n\n"
      << "[TIMESERIES]\nSTAGE  0:00  " << stage0 << "\nSTAGE  4:00  " << stage4 << "\nSTAGE  8:00  "
      << stage4 << "\n\n"
      << "[REPORT]\nNODES ALL\nLINKS ALL\n";
    return f.str();
}

TEST(SlotVariableStepSurcharged, StageBoundaryStorageIsBookedAtTheOutfall) {
    CaseDir out_dir("triangle_tide");
    // Issue #304 (S6-17): a conduit's volume is (A(y1) + A(y2)) L / 2 from its end depths, and
    // each end node books its storage through its share of the conduit's surface area times its
    // depth change. At an outfall whose stage is prescribed no node update runs, so the
    // downstream half followed the stage with no flow to carry it. A stage that falls from 8 ft
    // to 0 takes 3 * 8^2 / 2 * 4500 = 432,000 ft3 (9.917 acre-feet) out of that half; one that
    // rises from 0 to 8 ft puts it in. From rest (no surge, every step converged) the ledger
    // reported 50.664 % for the fall and -76.993 % for the rise before the booking, under EXTRAN
    // and SLOT alike; with the opening of #258 right, EXAM2_WITH_TIDE read 12.1 % over 8 h the
    // same way. With the outfall's share booked: 0.038 % and 0.069 % at the 10 s step, -0.024 %
    // and 0.014 % at 2 s, the step-size term that remains. Booking half the end area instead
    // (w2 L / 2) left 0.688 % and 1.342 % at every step size: the junction's share is
    // (w1 + w_mid) L / 4, so a sloped water surface leaves (w1 - w_mid) L / 4 per foot unbooked
    // unless the outfall's share pairs with it. The legacy engine books the same share.
    struct Case {
        const char* name;
        double init_depth, stage0, stage4;
    };
    for (const Case& c : {Case{"fall", 8.0, 8.0, 0.0}, Case{"rise", 0.0, 0.0, 8.0}})
        for (const char* method : {"EXTRAN", "SLOT"}) {
            SCOPED_TRACE(std::string(c.name) + " " + method);
            const std::string name = std::string("tide_") + c.name + "_" + method;
            const std::string deck = tidalChannelDeck(method, c.init_depth, c.stage0, c.stage4);
            const RunMetrics leg = runLegacy(out_dir.dir, name, deck);
            const RunMetrics v6 = runV6(out_dir.dir, name, deck);
            EXPECT_LT(std::fabs(leg.continuity_err_pct), 0.5) << leg.continuity_err_pct;
            EXPECT_LT(std::fabs(v6.continuity_err_pct), 0.5) << v6.continuity_err_pct;
            EXPECT_NEAR(leg.continuity_err_pct, v6.continuity_err_pct, 0.002);
        }
}

/// A dry junction draining through a 100 ft, 1 ft pipe to a FIXED outfall whose stage, @p stage
/// ft, the outfall holds from the start (legacy initNodeDepths), under SURCHARGE_METHOD SLOT.
static std::string stageAtTwiceTheCrownDeck(double stage) {
    std::ostringstream f;
    f << "[OPTIONS]\n"
      << "FLOW_UNITS           CFS\n"
      << "FLOW_ROUTING         DYNWAVE\n"
      << "LINK_OFFSETS         DEPTH\n"
      << "SURCHARGE_METHOD     SLOT\n"
      << "START_DATE           01/01/2002\n"
      << "START_TIME           00:00:00\n"
      << "END_DATE             01/01/2002\n"
      << "END_TIME             00:01:00\n"
      << "REPORT_STEP          00:00:10\n"
      << "ROUTING_STEP         1\n"
      << "VARIABLE_STEP        0\n\n"
      << "[JUNCTIONS]\nJ1  0  20  0\n\n"
      << "[OUTFALLS]\nO1  0  FIXED  " << stage << "  NO\n\n"
      << "[CONDUITS]\nC1  J1  O1  100  0.01  0  0  0\n\n"
      << "[XSECTIONS]\nC1  CIRCULAR  1  0  0  0\n\n"
      << "[REPORT]\nNODES ALL\nLINKS ALL\n";
    return f.str();
}

TEST(SlotVariableStepSurcharged, ADryEndAgainstAStageAtTwiceTheCrownSeedsNoSlot) {
    CaseDir out_dir("stage_twice_crown");
    // Issues #249, #250: under SLOT a closed conduit whose end depths average above its crown
    // starts with the slot's area. Legacy initLinks averages the end depths floored at 0; the
    // 6.0 seed of #258 floored them at FUDGE, so a dry end against a stage of exactly twice the
    // crown averaged (FUDGE + 2) / 2 ft, above the 1 ft crown, and 6.0 alone started the pipe
    // surcharged: from the first step its flows and depths left legacy's (benchmarks
    // backinflow-slot, 2255 node depths over tolerance). At 2.5 ft both engines seed the slot.
    for (const double stage : {2.0, 2.5}) {
        SCOPED_TRACE(stage);
        const auto inp = out_dir.dir / ("stage_" + std::to_string(stage) + ".inp");
        std::ofstream(inp) << stageAtTwiceTheCrownDeck(stage);
        const std::string base = (out_dir.dir / ("stage_" + std::to_string(stage))).string();

        std::vector<double> leg_depth, leg_flow;
        ASSERT_EQ(swmm_open(inp.string().c_str(), (base + "_leg.rpt").c_str(), ""), 0);
        ASSERT_EQ(swmm_start(0), 0);
        double elapsed = 0.0;
        for (int k = 0; k < 10; ++k) {
            ASSERT_EQ(swmm_step(&elapsed), 0);
            leg_depth.push_back(swmm_getValue(swmm_NODE_DEPTH, 0));
            leg_flow.push_back(swmm_getValue(swmm_LINK_FLOW, 0));
        }
        EXPECT_EQ(swmm_end(), 0);
        EXPECT_EQ(swmm_close(), 0);

        SWMM_Engine e = swmm_engine_create();
        ASSERT_EQ(
            swmm_engine_open(e, inp.string().c_str(), (base + "_v6.rpt").c_str(), "", nullptr),
            SWMM_OK)
            << swmm_get_last_error_msg(e);
        ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK) << swmm_get_last_error_msg(e);
        ASSERT_EQ(swmm_engine_start(e, 0), SWMM_OK) << swmm_get_last_error_msg(e);
        for (int k = 0; k < 10; ++k) {
            ASSERT_EQ(swmm_engine_step(e, &elapsed), SWMM_OK);
            double depth = 0.0, flow = 0.0;
            ASSERT_EQ(swmm_node_get_depth(e, 0, &depth), SWMM_OK);
            ASSERT_EQ(swmm_link_get_flow(e, 0, &flow), SWMM_OK);
            EXPECT_NEAR(depth, leg_depth[k], 1e-9 * std::max(1.0, std::fabs(leg_depth[k])))
                << "step " << k;
            EXPECT_NEAR(flow, leg_flow[k], 1e-9 * std::max(1.0, std::fabs(leg_flow[k])))
                << "step " << k;
        }
        swmm_engine_end(e);
        swmm_engine_close(e);
        swmm_engine_destroy(e);
        // The outfall fills the pipe backwards in both: water reaches the junction.
        EXPECT_GT(leg_depth.back(), 0.0);
    }
}

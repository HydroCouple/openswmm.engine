// SPDX-License-Identifier: Apache-2.0

/**
 * @file      test_side_orifice_crown_transition.cpp
 * @brief     Unit tests for the side-orifice crown-transition blend (USEPA SWMM #248) in both
 *            the legacy C solver and the refactored C++ engine.
 *
 * @details Verifies that linearly fading out the crown weir-to-orifice mismatch over 0.25 * D_eff
 *          above hcrown:
 *          - eliminates the submerged crown discharge drop (r = 0.97) and upward jump (r = 0.50);
 *          - preserves free-flow (r <= 0), crown-submerged (r >= 1), and bottom-orifice laws;
 *          - handles partial gate openings, RECT_CLOSED geometry, reverse flow, and flap gates;
 *          - produces an exact stored dqdh derivative inside the blend band (non-flap FD < 1e-8);
 *          - preserves step-for-step parity between the legacy C solver and v6 EXPLICIT mode,
 *            and remains continuous across the crown under NODE_CONTINUITY SEMI_IMPLICIT.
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

#include "core/SWMMEngine.hpp"
#include <openswmm/legacy/engine/openswmm_solver.h>

namespace {

const std::filesystem::path kOutDir = std::filesystem::path(SIDE_ORIFICE_TEST_OUT_DIR);
constexpr double kGravity = 32.2;
constexpr double kPi = 3.141592654;

struct RampTrace {
    std::vector<double> y;
    std::vector<double> q;
};

struct ProbeSpec {
    std::string id;
    std::string type;  // "SIDE" or "BOTTOM"
    std::string shape; // "CIRCULAR" or "RECT_CLOSED"
    double geom1 = 2.0;
    double geom2 = 0.0;
    double cd = 0.65;
    double setting = 1.0;
    bool flap = false;
    bool reverse = false;
    double h_up = 2.0;   // head at high-head end (ft above invert 0)
    double h_down = 0.0; // head at low-head end (ft above invert 0)
};

struct ProbeResult {
    double q = 0.0;
    double dqdh = 0.0;
    double h_up_actual = 0.0;
};

std::string buildRampDeck(const std::string& continuity, const std::string& orifice_type,
                          const std::string& shape, double geom1, double geom2, double cd,
                          double setting, bool flap, double y0, double tailwater_stage,
                          double inflow, const std::string& end_time = "01:00:00",
                          int routing_step = 5) {
    std::ostringstream f;
    f << std::setprecision(15);
    f << "[OPTIONS]\n"
      << "FLOW_UNITS CFS\n"
      << "FLOW_ROUTING DYNWAVE\n"
      << "LINK_OFFSETS DEPTH\n"
      << "START_DATE 01/01/2026\n"
      << "END_DATE 01/01/2026\n"
      << "END_TIME " << end_time << "\n"
      << "REPORT_STEP 00:01:00\n"
      << "ROUTING_STEP " << routing_step << "\n"
      << "VARIABLE_STEP 0\n"
      << "MAX_TRIALS 50\n"
      << "HEAD_TOLERANCE 1e-8\n"
      << "THREADS 1\n";
    if (continuity != "EXPLICIT") {
        f << "NODE_CONTINUITY " << continuity << "\n";
    }
    f << "[STORAGE]\n"
      << "J1 0 10 " << y0 << " FUNCTIONAL 0 0 10000 0 0\n"
      << "[OUTFALLS]\n"
      << "O1 0 FIXED " << tailwater_stage << " NO\n"
      << "[ORIFICES]\n"
      << "L1 J1 O1 " << orifice_type << " 0 " << cd << " " << (flap ? "YES" : "NO") << " 0\n"
      << "[XSECTIONS]\n"
      << "L1 " << shape << " " << geom1 << " " << geom2 << " 0 0\n"
      << "[INFLOWS]\n"
      << "J1 FLOW \"\" FLOW 1.0 1.0 " << inflow << "\n";
    if (setting < 1.0) {
        f << "[CONTROLS]\n"
          << "RULE R_SET\n"
          << "IF SIMULATION TIME >= 0\n"
          << "THEN ORIFICE L1 SETTING = " << setting << "\n";
    }
    f << "[REPORT]\nINPUT NO\n";
    return f.str();
}

RampTrace runRamp(const std::string& name, const std::string& text, bool legacy) {
    std::filesystem::create_directories(kOutDir);
    const auto path = (kOutDir / (name + (legacy ? "_legacy" : "_engine") + ".inp")).string();
    {
        std::ofstream ofs(path);
        ofs << text;
    }
    RampTrace r;
    double elapsed = 0.0;
    if (legacy) {
        EXPECT_EQ(swmm_open(path.c_str(), (path + ".rpt").c_str(), ""), 0);
        EXPECT_EQ(swmm_start(0), 0);
        const int l1 = swmm_getIndex(swmm_LINK, "L1");
        const int j1 = swmm_getIndex(swmm_NODE, "J1");
        do {
            EXPECT_EQ(swmm_step(&elapsed), 0);
            r.y.push_back(swmm_getValue(swmm_NODE_DEPTH, j1));
            r.q.push_back(swmm_getValue(swmm_LINK_FLOW, l1));
        } while (elapsed > 0.0);
        EXPECT_EQ(swmm_end(), 0);
        EXPECT_EQ(swmm_close(), 0);
    } else {
        openswmm::SWMMEngine engine;
        EXPECT_EQ(engine.open(path.c_str(), (path + ".rpt").c_str(), ""), 0);
        EXPECT_EQ(engine.initialize(), 0);
        EXPECT_EQ(engine.start(0), 0);
        const auto& ctx = engine.context();
        const auto l1 = static_cast<std::size_t>(ctx.link_names.find("L1"));
        const auto j1 = static_cast<std::size_t>(ctx.node_names.find("J1"));
        do {
            EXPECT_EQ(engine.step(&elapsed), 0);
            r.y.push_back(ctx.nodes.depth[j1]);
            r.q.push_back(ctx.links.flow[l1]);
        } while (elapsed > 0.0);
        EXPECT_EQ(engine.end(), 0);
    }
    return r;
}

/// Evaluate a batch of independent single-orifice probes in one short 2-step DW simulation.
/// Huge storage areas (1e12 ft2) hold node heads constant to ~1e-11 ft over 2 s so each probe
/// reports the instantaneous orifice law Q(h1, h2) and dqdh(h1, h2).
std::vector<ProbeResult> runProbeBatch(const std::string& name, const std::string& continuity,
                                       const std::vector<ProbeSpec>& specs, bool legacy) {
    std::filesystem::create_directories(kOutDir);
    std::ostringstream f;
    f << std::setprecision(17);
    f << "[OPTIONS]\n"
      << "FLOW_UNITS CFS\n"
      << "FLOW_ROUTING DYNWAVE\n"
      << "LINK_OFFSETS DEPTH\n"
      << "START_DATE 01/01/2026\n"
      << "END_DATE 01/01/2026\n"
      << "END_TIME 00:00:02\n"
      << "REPORT_STEP 00:00:01\n"
      << "ROUTING_STEP 1\n"
      << "VARIABLE_STEP 0\n"
      << "MAX_TRIALS 50\n"
      << "HEAD_TOLERANCE 1e-10\n"
      << "THREADS 1\n";
    if (continuity != "EXPLICIT") {
        f << "NODE_CONTINUITY " << continuity << "\n";
    }

    f << "[STORAGE]\n";
    for (const auto& s : specs) {
        const double y1 = s.reverse ? s.h_down : s.h_up;
        const double y2 = s.reverse ? s.h_up : s.h_down;
        f << "U_" << s.id << " 0 20 " << y1 << " FUNCTIONAL 0 0 1e12 0 0\n";
        f << "D_" << s.id << " 0 20 " << y2 << " FUNCTIONAL 0 0 1e12 0 0\n";
    }

    // SWMM requires at least one outfall node in a drainage network.
    f << "[OUTFALLS]\n"
      << "DUMMY_OUT 0 FREE NO\n";

    f << "[ORIFICES]\n";
    for (const auto& s : specs) {
        f << "L_" << s.id << " U_" << s.id << " D_" << s.id << " " << s.type << " 0 " << s.cd
          << " " << (s.flap ? "YES" : "NO") << " 0\n";
    }

    f << "[XSECTIONS]\n";
    for (const auto& s : specs) {
        f << "L_" << s.id << " " << s.shape << " " << s.geom1 << " " << s.geom2 << " 0 0\n";
    }

    bool any_partial = false;
    for (const auto& s : specs) {
        if (s.setting < 1.0) {
            any_partial = true;
            break;
        }
    }
    if (any_partial) {
        f << "[CONTROLS]\n";
        int rule_id = 0;
        for (const auto& s : specs) {
            if (s.setting < 1.0) {
                f << "RULE R_" << rule_id++ << "\n"
                  << "IF SIMULATION TIME >= 0\n"
                  << "THEN ORIFICE L_" << s.id << " SETTING = " << s.setting << "\n";
            }
        }
    }

    f << "[REPORT]\nINPUT NO\n";

    const auto path = (kOutDir / (name + (legacy ? "_legacy" : "_engine") + ".inp")).string();
    {
        std::ofstream ofs(path);
        ofs << f.str();
    }

    std::vector<ProbeResult> out(specs.size());
    double elapsed = 0.0;
    if (legacy) {
        EXPECT_EQ(swmm_open(path.c_str(), (path + ".rpt").c_str(), ""), 0);
        EXPECT_EQ(swmm_start(0), 0);
        do {
            EXPECT_EQ(swmm_step(&elapsed), 0);
        } while (elapsed > 0.0);
        for (std::size_t i = 0; i < specs.size(); ++i) {
            const std::string lname = "L_" + specs[i].id;
            const std::string unode = (specs[i].reverse ? "D_" : "U_") + specs[i].id;
            const int li = swmm_getIndex(swmm_LINK, lname.c_str());
            const int ui = swmm_getIndex(swmm_NODE, unode.c_str());
            out[i].q = swmm_getValue(swmm_LINK_FLOW, li);
            out[i].h_up_actual = swmm_getValue(swmm_NODE_DEPTH, ui);
        }
        EXPECT_EQ(swmm_end(), 0);
        EXPECT_EQ(swmm_close(), 0);
    } else {
        openswmm::SWMMEngine engine;
        EXPECT_EQ(engine.open(path.c_str(), (path + ".rpt").c_str(), ""), 0);
        EXPECT_EQ(engine.initialize(), 0);
        EXPECT_EQ(engine.start(0), 0);
        do {
            EXPECT_EQ(engine.step(&elapsed), 0);
        } while (elapsed > 0.0);
        const auto& ctx = engine.context();
        for (std::size_t i = 0; i < specs.size(); ++i) {
            const std::string lname = "L_" + specs[i].id;
            const std::string unode = (specs[i].reverse ? "D_" : "U_") + specs[i].id;
            const auto li = static_cast<std::size_t>(ctx.link_names.find(lname));
            const auto ui = static_cast<std::size_t>(ctx.node_names.find(unode));
            out[i].q = ctx.links.flow[li];
            out[i].dqdh = ctx.links.dqdh[li];
            out[i].h_up_actual = ctx.nodes.depth[ui];
        }
        EXPECT_EQ(engine.end(), 0);
    }
    return out;
}

int countFlowDrops(const RampTrace& t) {
    int drops = 0;
    for (std::size_t i = 1; i < t.y.size(); ++i) {
        if (t.y[i] > t.y[i - 1] + 1e-12 && t.q[i] < t.q[i - 1] - 1e-12) {
            ++drops;
        }
    }
    return drops;
}

void expectLegacyEngineParity(const RampTrace& leg, const RampTrace& eng) {
    ASSERT_LE(leg.y.size(), eng.y.size());
    ASSERT_LE(eng.y.size(), leg.y.size() + 1);
    for (std::size_t i = 0; i < leg.y.size(); ++i) {
        ASSERT_EQ(eng.y[i], leg.y[i]) << "depth parity mismatch at step " << i;
        ASSERT_EQ(eng.q[i], leg.q[i]) << "flow parity mismatch at step " << i;
    }
}

void expectProbeParity(const std::vector<ProbeResult>& leg, const std::vector<ProbeResult>& eng) {
    ASSERT_EQ(leg.size(), eng.size());
    for (std::size_t i = 0; i < leg.size(); ++i) {
        EXPECT_EQ(eng[i].q, leg[i].q) << "probe parity mismatch at index " << i;
    }
}

TEST(SideOrificeCrownTransition, HighTailwaterIsMonotoneAcrossCrown) {
    // USEPA SWMM #248 reproducer: circular 2 ft side orifice, Cd = 0.65, r = 0.97 (stage = 1.94).
    // Constant inflow fills J1 steadily from y0 = 1.95 ft across hcrown = 2.00 ft past 2.50 ft.
    // Unpatched SWMM drops discharge by ~15.8% as head rises across hcrown.
    const std::string text_ex = buildRampDeck("EXPLICIT", "SIDE", "CIRCULAR", 2.0, 0.0, 0.65, 1.0,
                                              false, 1.95, 1.94, 16.0, "00:30:00", 2);
    const std::string text_si = buildRampDeck("SEMI_IMPLICIT", "SIDE", "CIRCULAR", 2.0, 0.0, 0.65,
                                              1.0, false, 1.95, 1.94, 16.0, "00:30:00", 2);

    const RampTrace leg = runRamp("r97_ex", text_ex, true);
    const RampTrace eng_ex = runRamp("r97_ex", text_ex, false);
    const RampTrace eng_si = runRamp("r97_si", text_si, false);

    ASSERT_LT(leg.y.front(), 2.0);
    ASSERT_GT(leg.y.back(), 2.55);
    EXPECT_EQ(countFlowDrops(leg), 0);
    EXPECT_EQ(countFlowDrops(eng_ex), 0);
    EXPECT_EQ(countFlowDrops(eng_si), 0);
    expectLegacyEngineParity(leg, eng_ex);
}

TEST(SideOrificeCrownTransition, ModerateTailwaterIsContinuousAcrossCrown) {
    // At r = 0.50 (stage = 1.00 ft for D = 2.0 ft), unpatched SWMM jumps upward by +18.3% across
    // the crown. Verify continuity at hcrown = 2.00 ft, monotonicity across [1.90, 2.60],
    // continuity at top of blend band 2.50 ft, and exact legacy/v6 parity.
    const double eps = 1e-5;
    std::vector<ProbeSpec> specs;
    const std::vector<double> heads = {
        1.90,
        1.95,
        2.0 - eps,
        2.0 + eps,
        2.10,
        2.25,
        2.40,
        2.5 - eps,
        2.5 + eps,
        2.60,
    };
    for (std::size_t i = 0; i < heads.size(); ++i) {
        ProbeSpec s;
        s.id = "m" + std::to_string(i);
        s.type = "SIDE";
        s.shape = "CIRCULAR";
        s.geom1 = 2.0;
        s.cd = 0.65;
        s.h_up = heads[i];
        s.h_down = 1.0;
        specs.push_back(s);
    }

    const auto leg = runProbeBatch("moderate_r50", "EXPLICIT", specs, true);
    const auto eng = runProbeBatch("moderate_r50", "EXPLICIT", specs, false);
    expectProbeParity(leg, eng);

    // Continuity at hcrown = 2.0 (indices 2 and 3): < 0.1% vs unpatched +18.3%
    const double crown_rel_jump = std::fabs(eng[3].q - eng[2].q) / eng[2].q;
    EXPECT_LT(crown_rel_jump, 1e-3);

    // Continuity at hcrown + 0.25 * D = 2.50 (indices 7 and 8)
    const double top_rel_jump = std::fabs(eng[8].q - eng[7].q) / eng[7].q;
    EXPECT_LT(top_rel_jump, 1e-3);

    // Strict monotonicity across all probe heads
    for (std::size_t i = 1; i < eng.size(); ++i) {
        EXPECT_GT(eng[i].q, eng[i - 1].q) << "non-monotone step at index " << i;
    }
}

TEST(SideOrificeCrownTransition, FreeFlowAndCrownSubmergedAreUnchanged) {
    // Non-flap free flow (h2 <= hcrest) and crown-submerged flow (h2 >= hcrown) must match the
    // exact unblended SWMM rating curves and keep legacy/v6 parity.
    const double D = 2.0;
    const double cd = 0.65;
    const double area = 0.25 * kPi * D * D;
    const double c_orif = cd * area * std::sqrt(2.0 * kGravity);
    const double c_weir = cd * std::sqrt(D / 2.0) * area * std::sqrt(2.0 * kGravity);

    std::vector<ProbeSpec> specs;
    const std::vector<double> free_heads = {1.50, 1.90, 2.00, 2.10, 2.25, 2.50, 3.00};
    for (std::size_t i = 0; i < free_heads.size(); ++i) {
        ProbeSpec s;
        s.id = "f" + std::to_string(i);
        s.type = "SIDE";
        s.shape = "CIRCULAR";
        s.geom1 = D;
        s.cd = cd;
        s.h_up = free_heads[i];
        s.h_down = 0.0;
        specs.push_back(s);
    }

    const std::vector<double> sub_heads = {2.25, 2.40, 2.60};
    for (std::size_t i = 0; i < sub_heads.size(); ++i) {
        ProbeSpec s;
        s.id = "s" + std::to_string(i);
        s.type = "SIDE";
        s.shape = "CIRCULAR";
        s.geom1 = D;
        s.cd = cd;
        s.h_up = sub_heads[i];
        s.h_down = 2.20; // r = 1.10 > 1.0
        specs.push_back(s);
    }

    const auto leg = runProbeBatch("free_and_submerged", "EXPLICIT", specs, true);
    const auto eng = runProbeBatch("free_and_submerged", "EXPLICIT", specs, false);
    expectProbeParity(leg, eng);

    for (std::size_t i = 0; i < free_heads.size(); ++i) {
        const double h1 = eng[i].h_up_actual;
        const double expected =
            (h1 < D) ? c_weir * std::pow(h1 / D, 1.5) : c_orif * std::sqrt(h1 - 0.5 * D);
        EXPECT_NEAR(eng[i].q, expected, 1e-8 * expected) << "free flow mismatch at h1=" << h1;
    }

    const std::size_t base = free_heads.size();
    for (std::size_t i = 0; i < sub_heads.size(); ++i) {
        const double h1 = eng[base + i].h_up_actual;
        const double expected = c_orif * std::sqrt(h1 - 2.20);
        EXPECT_NEAR(eng[base + i].q, expected, 1e-8 * expected)
            << "crown-submerged mismatch at h1=" << h1;
    }
}

TEST(SideOrificeCrownTransition, PartiallyGatedRectClosedReverseAndFlapGate) {
    const double eps = 1e-5;
    std::vector<ProbeSpec> specs;

    auto addCrownSweep = [&](const std::string& prefix, const std::string& shape, double geom1,
                             double geom2, double setting, bool flap, bool reverse) {
        const double d_eff = geom1 * setting;
        const double h2 = 0.97 * d_eff;
        const std::vector<double> xs = {
            0.985,
            1.0 - eps / d_eff,
            1.0 + eps / d_eff,
            1.05,
            1.15,
            1.25 - eps / d_eff,
            1.25 + eps / d_eff,
            1.35,
        };
        for (std::size_t i = 0; i < xs.size(); ++i) {
            ProbeSpec s;
            s.id = prefix + "_" + std::to_string(i);
            s.type = "SIDE";
            s.shape = shape;
            s.geom1 = geom1;
            s.geom2 = geom2;
            s.cd = 0.65;
            s.setting = setting;
            s.flap = flap;
            s.reverse = reverse;
            s.h_up = xs[i] * d_eff;
            s.h_down = h2;
            specs.push_back(s);
        }
    };

    // 0..7: partially gated (setting = 0.5, CIRCULAR D = 2 -> D_eff = 1)
    addCrownSweep("gate", "CIRCULAR", 2.0, 0.0, 0.5, false, false);
    // 8..15: RECT_CLOSED 2x2, full opening
    addCrownSweep("rect", "RECT_CLOSED", 2.0, 2.0, 1.0, false, false);
    // 16..23: forward circular D = 2, r = 0.97 (reference for reverse antisymmetry)
    addCrownSweep("fwd", "CIRCULAR", 2.0, 0.0, 1.0, false, false);
    // 24..31: reverse circular D = 2, r = 0.97
    addCrownSweep("rev", "CIRCULAR", 2.0, 0.0, 1.0, false, true);
    // 32..39: flap gate YES forward circular D = 2, r = 0.97
    addCrownSweep("flap", "CIRCULAR", 2.0, 0.0, 1.0, true, false);
    // 40: flap gate YES reverse (must be blocked to 0)
    {
        ProbeSpec s;
        s.id = "flap_rev";
        s.type = "SIDE";
        s.shape = "CIRCULAR";
        s.geom1 = 2.0;
        s.cd = 0.65;
        s.flap = true;
        s.reverse = true;
        s.h_up = 2.10;
        s.h_down = 1.94;
        specs.push_back(s);
    }

    const auto leg = runProbeBatch("variants", "EXPLICIT", specs, true);
    const auto eng = runProbeBatch("variants", "EXPLICIT", specs, false);
    expectProbeParity(leg, eng);

    auto checkSweep = [&](std::size_t offset, const char* label, double sign) {
        SCOPED_TRACE(label);
        for (std::size_t i = 0; i < 8; ++i) {
            const double mag = sign * eng[offset + i].q;
            EXPECT_GT(mag, 0.0) << "index " << i;
            if (i > 0) {
                const double prev = sign * eng[offset + i - 1].q;
                EXPECT_GT(mag, prev) << "drop at index " << i;
            }
        }
        // Continuity at crown (indices 1 and 2) and top of blend band (indices 5 and 6)
        const double q_c_lo = sign * eng[offset + 1].q;
        const double q_c_hi = sign * eng[offset + 2].q;
        EXPECT_LT(std::fabs(q_c_hi - q_c_lo) / q_c_lo, 2e-3);

        const double q_t_lo = sign * eng[offset + 5].q;
        const double q_t_hi = sign * eng[offset + 6].q;
        EXPECT_LT(std::fabs(q_t_hi - q_t_lo) / q_t_lo, 2e-3);
    };

    checkSweep(0, "partially_gated", +1.0);
    checkSweep(8, "rect_closed", +1.0);
    checkSweep(16, "forward_ref", +1.0);
    checkSweep(24, "reverse_flow", -1.0);
    checkSweep(32, "flap_gate_forward", +1.0);

    // Exact reverse-flow antisymmetry: q_rev == -q_fwd
    for (std::size_t i = 0; i < 8; ++i) {
        EXPECT_NEAR(eng[24 + i].q, -eng[16 + i].q, 1e-10) << "antisymmetry mismatch at " << i;
    }

    // Flap gate blocks reverse flow
    EXPECT_DOUBLE_EQ(eng[40].q, 0.0);
    EXPECT_DOUBLE_EQ(leg[40].q, 0.0);
}

TEST(SideOrificeCrownTransition, BottomOrificeIsUntouched) {
    // Verify BOTTOM orifice still uses its unmodified legacy rating curve above and below hCrit,
    // and keeps exact legacy/v6 parity.
    const double D = 2.0;
    const double cd = 0.65;
    const double area = 0.25 * kPi * D * D;
    const double f_area = area * std::sqrt(2.0 * kGravity);
    const double c_orif = cd * f_area;
    const double h_crit = (cd / 0.414) * (D / 4.0);
    const double c_weir = cd * std::sqrt(h_crit) * f_area;

    std::vector<ProbeSpec> specs;
    // Below hCrit (weir regime with Villemonte) and above hCrit (orifice regime)
    const std::vector<std::pair<double, double>> cases = {
        {1.0 + 0.5 * h_crit, 1.0}, // submerged weir regime
        {1.0 + 1.5 * h_crit, 1.0}, // submerged orifice regime
        {0.5 * h_crit, 0.0},       // free weir regime
        {1.5 * h_crit, 0.0},       // free orifice regime
    };
    for (std::size_t i = 0; i < cases.size(); ++i) {
        ProbeSpec s;
        s.id = "b" + std::to_string(i);
        s.type = "BOTTOM";
        s.shape = "CIRCULAR";
        s.geom1 = D;
        s.cd = cd;
        s.h_up = cases[i].first;
        s.h_down = cases[i].second;
        specs.push_back(s);
    }

    const auto leg = runProbeBatch("bottom_untouched", "EXPLICIT", specs, true);
    const auto eng = runProbeBatch("bottom_untouched", "EXPLICIT", specs, false);
    expectProbeParity(leg, eng);

    for (std::size_t i = 0; i < cases.size(); ++i) {
        const double h1 = eng[i].h_up_actual;
        const double h2 = cases[i].second;
        const double head = (h2 > 0.0) ? (h1 - h2) : h1;
        const double f = std::min(head / h_crit, 1.0);
        double expected = (f < 1.0) ? (c_weir * std::pow(f, 1.5)) : (c_orif * std::sqrt(head));
        if (f < 1.0 && h2 > 0.0) {
            const double ratio = h2 / h1;
            expected *= std::pow(1.0 - std::pow(ratio, 1.5), 0.385);
        }
        EXPECT_NEAR(eng[i].q, expected, 1e-8 * expected) << "bottom orifice mismatch at " << i;
    }
}

TEST(SideOrificeCrownTransition, DqdhMatchesCenteredFiniteDifferenceInBlendBand) {
    // Check stored Link::dqdh against centered finite differences across shapes, settings,
    // tailwater ratios, and interior positions in (hcrown, hcrown + 0.25 * D_eff).
    struct CaseDef {
        std::string shape;
        double geom1;
        double geom2;
        double setting;
        double r;
        double u; // fraction of blendSpan in (0, 1)
    };

    std::vector<CaseDef> cases;
    const std::vector<double> settings = {0.5, 1.0};
    const std::vector<double> ratios = {0.1, 0.5, 0.8, 0.97};
    const std::vector<double> positions = {0.10, 0.50, 0.90};
    for (const std::string& shape : {std::string("CIRCULAR"), std::string("RECT_CLOSED")}) {
        const double geom2 = (shape == "RECT_CLOSED") ? 2.0 : 0.0;
        for (double setting : settings) {
            for (double r : ratios) {
                for (double u : positions) {
                    cases.push_back({shape, 2.0, geom2, setting, r, u});
                }
            }
        }
    }

    std::vector<ProbeSpec> specs;
    specs.reserve(cases.size() * 3);
    for (std::size_t i = 0; i < cases.size(); ++i) {
        const auto& c = cases[i];
        const double d_eff = c.geom1 * c.setting;
        const double h1 = d_eff + c.u * 0.25 * d_eff;
        const double h2 = c.r * d_eff;
        const double eps = 1e-5 * d_eff;

        const double offsets[3] = {-eps, 0.0, +eps};
        const char* tags[3] = {"lo", "mid", "hi"};
        for (int k = 0; k < 3; ++k) {
            ProbeSpec s;
            s.id = "d" + std::to_string(i) + "_" + tags[k];
            s.type = "SIDE";
            s.shape = c.shape;
            s.geom1 = c.geom1;
            s.geom2 = c.geom2;
            s.cd = 0.65;
            s.setting = c.setting;
            s.h_up = h1 + offsets[k];
            s.h_down = h2;
            specs.push_back(s);
        }
    }

    const auto eng = runProbeBatch("dqdh_fd", "EXPLICIT", specs, false);

    double max_rel_err = 0.0;
    for (std::size_t i = 0; i < cases.size(); ++i) {
        const auto& lo = eng[3 * i + 0];
        const auto& mid = eng[3 * i + 1];
        const auto& hi = eng[3 * i + 2];

        const double fd = (hi.q - lo.q) / (hi.h_up_actual - lo.h_up_actual);
        EXPECT_GT(mid.dqdh, 0.0) << "non-positive dqdh at case " << i;
        EXPECT_GT(fd, 0.0) << "non-positive FD slope at case " << i;
        const double rel_err = std::fabs(mid.dqdh - fd) / fd;
        max_rel_err = std::max(max_rel_err, rel_err);
        EXPECT_LT(rel_err, 1e-8) << "dqdh FD mismatch at case " << i << " (shape=" << cases[i].shape
                                 << ", setting=" << cases[i].setting << ", r=" << cases[i].r
                                 << ", u=" << cases[i].u << ")";
    }
    EXPECT_LT(max_rel_err, 1e-8);
}

TEST(SideOrificeCrownTransition, SemiImplicitSmallOpeningContinuousAcrossCrown) {
    // Under NODE_CONTINUITY SEMI_IMPLICIT, a small 1 ft side orifice at r = 0.97 has
    // hcrown - h2 = 0.03 ft < SI_SMOOTH_HEAD (0.05 ft). Verify the crown transition stays
    // continuous and monotone, with positive dqdh matching centered finite differences.
    const double eps = 1e-5;
    std::vector<ProbeSpec> specs;
    const std::vector<double> heads = {
        0.98,
        1.0 - eps,
        1.0 + eps,
        1.05,
        1.125 - eps,
        1.125,
        1.125 + eps,
        1.25 - eps,
        1.25 + eps,
        1.35,
    };
    for (std::size_t i = 0; i < heads.size(); ++i) {
        ProbeSpec s;
        s.id = "si" + std::to_string(i);
        s.type = "SIDE";
        s.shape = "CIRCULAR";
        s.geom1 = 1.0;
        s.cd = 0.65;
        s.h_up = heads[i];
        s.h_down = 0.97;
        specs.push_back(s);
    }

    const auto eng = runProbeBatch("semi_implicit_small", "SEMI_IMPLICIT", specs, false);

    // Continuity at hcrown = 1.0 (indices 1 and 2) and blend top = 1.25 (indices 7 and 8)
    EXPECT_LT(std::fabs(eng[2].q - eng[1].q) / eng[1].q, 2e-3);
    EXPECT_LT(std::fabs(eng[8].q - eng[7].q) / eng[7].q, 2e-3);

    // Strict monotonicity across all heads
    for (std::size_t i = 1; i < eng.size(); ++i) {
        EXPECT_GT(eng[i].q, eng[i - 1].q) << "SEMI_IMPLICIT drop at index " << i;
    }

    // Mid-band dqdh matches centered FD (indices 4, 5, 6 at h1 = 1.125)
    const double fd = (eng[6].q - eng[4].q) / (eng[6].h_up_actual - eng[4].h_up_actual);
    EXPECT_GT(eng[5].dqdh, 0.0);
    EXPECT_LT(std::fabs(eng[5].dqdh - fd) / fd, 1e-8);
}

} // namespace

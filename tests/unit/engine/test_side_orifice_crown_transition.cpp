// SPDX-License-Identifier: Apache-2.0

/**
 * @file      test_side_orifice_crown_transition.cpp
 * @brief     Unit tests for the side-orifice crown-transition blend (USEPA SWMM #248) in both
 *            the legacy C solver and the refactored C++ engine.
 *
 * @details Verifies that linearly fading out the crown weir-to-orifice mismatch over 0.25 * D_eff
 *          above hcrown and applying regime-independent Armco flap-gate head loss:
 *          - eliminates the submerged crown discharge drop (r = 0.97) and upward jump (r = 0.50);
 *          - matches hand-calculated analytical values inside the blend band;
 *          - preserves free-flow (r <= 0), crown-submerged (r >= 1), and non-flap bottom-orifice
 *            laws, and keeps discharge non-increasing as tailwater h2 rises;
 *          - eliminates free flap-gate jumps at the side-orifice crown and bottom-orifice hCrit,
 *            and guards SEMI_IMPLICIT flap-gate continuity across SI_SMOOTH_HEAD;
 *          - handles partial gate openings, RECT_CLOSED geometry, reverse flow, and KINWAVE;
 *          - produces an exact stored dqdh derivative inside the blend band (EXPLICIT: dQ/dh1;
 *            SEMI_IMPLICIT: max(|dQ/dh1|, |dQ/dh2|), verified against 5-point finite differences);
 *          - preserves step-for-step parity between the legacy C solver and v6 EXPLICIT mode.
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
    double h_down_actual = 0.0;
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
        f << "L_" << s.id << " U_" << s.id << " D_" << s.id << " " << s.type << " 0 " << s.cd << " "
          << (s.flap ? "YES" : "NO") << " 0\n";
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
            const std::string dnode = (specs[i].reverse ? "U_" : "D_") + specs[i].id;
            const int li = swmm_getIndex(swmm_LINK, lname.c_str());
            const int ui = swmm_getIndex(swmm_NODE, unode.c_str());
            const int di = swmm_getIndex(swmm_NODE, dnode.c_str());
            out[i].q = swmm_getValue(swmm_LINK_FLOW, li);
            out[i].h_up_actual = swmm_getValue(swmm_NODE_DEPTH, ui);
            out[i].h_down_actual = swmm_getValue(swmm_NODE_DEPTH, di);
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
            const std::string dnode = (specs[i].reverse ? "U_" : "D_") + specs[i].id;
            const auto li = static_cast<std::size_t>(ctx.link_names.find(lname));
            const auto ui = static_cast<std::size_t>(ctx.node_names.find(unode));
            const auto di = static_cast<std::size_t>(ctx.node_names.find(dnode));
            out[i].q = ctx.links.flow[li];
            out[i].dqdh = ctx.links.dqdh[li];
            out[i].h_up_actual = ctx.nodes.depth[ui];
            out[i].h_down_actual = ctx.nodes.depth[di];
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
    // Unpatched SWMM drops discharge instantaneously by -18.9% at r = 0.97 (observed as a -15.8%
    // step in the USEPA SWMM #248 benchmark deck; tending to -100% as r -> 1) across hcrown.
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
        1.90, 1.95, 2.0 - eps, 2.0 + eps, 2.10, 2.25, 2.40, 2.5 - eps, 2.5 + eps, 2.60,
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
            0.985, 1.0 - eps / d_eff,  1.0 + eps / d_eff,  1.05,
            1.15,  1.25 - eps / d_eff, 1.25 + eps / d_eff, 1.35,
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
    // Verify BOTTOM orifice still uses its legacy rating curve above and below hCrit, with the
    // tailwater counted once (#282), and keeps exact legacy/v6 parity.
    const double D = 2.0;
    const double cd = 0.65;
    const double area = 0.25 * kPi * D * D;
    const double f_area = area * std::sqrt(2.0 * kGravity);
    const double c_orif = cd * f_area;
    const double h_crit = (cd / 0.414) * (D / 4.0);
    const double c_weir = cd * std::sqrt(h_crit) * f_area;

    std::vector<ProbeSpec> specs;
    // Below hCrit (weir regime) and above hCrit (orifice regime)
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
        // Since #282 the tailwater counts once: the head difference carries it, so no Villemonte
        // factor on top (EPA SWMM 5.2.4 applied both).
        EXPECT_NEAR(eng[i].q, expected, 1e-8 * expected) << "bottom orifice mismatch at " << i;
    }
}

TEST(SideOrificeCrownTransition, DqdhMatchesCenteredFiniteDifferenceInBlendBand) {
    // Check stored Link::dqdh against BOTH centered finite differences AND the analytical
    // blended slope across shapes, settings, tailwater ratios, and interior positions in
    // (hcrown, hcrown + 0.25 * D_eff). Checking the analytical blended derivative ensures this
    // test fails on unpatched SWMM (where unblended dqdh matches unblended FD).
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

    auto openArea = [](const std::string& shape, double g1, double g2, double y_open) -> double {
        if (shape == "RECT_CLOSED") {
            return g2 * y_open;
        }
        const double rad = 0.5 * g1;
        if (y_open >= g1) {
            return kPi * rad * rad;
        }
        // Circular segment area at depth y_open = g1 * 0.5 -> semicircle
        const double theta = 2.0 * std::acos(std::clamp(1.0 - y_open / rad, -1.0, 1.0));
        return 0.5 * rad * rad * (theta - std::sin(theta));
    };

    double max_rel_err = 0.0;
    for (std::size_t i = 0; i < cases.size(); ++i) {
        const auto& c = cases[i];
        const auto& lo = eng[3 * i + 0];
        const auto& mid = eng[3 * i + 1];
        const auto& hi = eng[3 * i + 2];

        const double fd = (hi.q - lo.q) / (hi.h_up_actual - lo.h_up_actual);
        EXPECT_GT(mid.dqdh, 0.0) << "non-positive dqdh at case " << i;
        EXPECT_GT(fd, 0.0) << "non-positive FD slope at case " << i;
        const double rel_err = std::fabs(mid.dqdh - fd) / fd;
        max_rel_err = std::max(max_rel_err, rel_err);
        EXPECT_LT(rel_err, 1e-8) << "dqdh FD mismatch at case " << i << " (shape=" << c.shape
                                 << ", setting=" << c.setting << ", r=" << c.r << ", u=" << c.u
                                 << ")";

        // Independent analytical blended slope check (fails on unpatched base commit)
        const double d_eff = c.geom1 * c.setting;
        const double blend_span = 0.25 * d_eff;
        const double a_eff = openArea(c.shape, c.geom1, c.geom2, d_eff);
        const double c_orif = 0.65 * a_eff * std::sqrt(2.0 * kGravity);
        const double c_weir = 0.65 * std::sqrt(d_eff / 2.0) * a_eff * std::sqrt(2.0 * kGravity);
        const double h1_act = mid.h_up_actual;
        const double h2_act = mid.h_down_actual;
        const double hmid = 0.5 * d_eff;
        const double head = (h2_act < hmid) ? (h1_act - hmid) : (h1_act - h2_act);
        const double dq_orif = (c_orif * std::sqrt(head)) / (2.0 * head);
        const double q_weir = c_weir * std::pow(1.0 - std::pow(h2_act / d_eff, 1.5), 0.385);
        const double h_co = (h2_act < hmid) ? (d_eff - hmid) : (d_eff - h2_act);
        const double q_orif_c = c_orif * std::sqrt(h_co);
        const double dq_expected = dq_orif - (q_weir - q_orif_c) / blend_span;
        EXPECT_NEAR(mid.dqdh, dq_expected, 1e-6 * dq_expected)
            << "analytical blended dqdh mismatch at case " << i;
    }
    EXPECT_LT(max_rel_err, 1e-8);
}

TEST(SideOrificeCrownTransition, AnalyticalHandCalculatedValueInBlendBand) {
    // Independent analytical verification (not relying on legacy/v6 parity):
    // Circular D = 2.0 ft side orifice, Cd = 0.65, hcrest = 0, hcrown = 2.0, blendSpan = 0.50.
    // Case A: h1 = 1.1 * D = 2.20 ft, r = 0.97 (h2 = 1.94 ft) -> weight = 0.6,
    //         Q = Q_orif(2.20, 1.94) + 0.6 * (Q_weir(2.0, 1.94) - Q_orif(2.0, 1.94))
    //           = 8.918306670989 cfs.
    // Case B: h1 = 1.1 * D = 2.20 ft, r = 0.50 (h2 = 1.00 ft) -> weight = 0.6, deltaQ < 0.
    const double D = 2.0;
    const double cd = 0.65;
    const double area = 0.25 * kPi * D * D;
    const double c_orif = cd * area * std::sqrt(2.0 * kGravity);
    const double c_weir = cd * std::sqrt(D / 2.0) * area * std::sqrt(2.0 * kGravity);
    const double blend_span = 0.25 * D;

    std::vector<ProbeSpec> specs;
    {
        ProbeSpec s;
        s.id = "a97";
        s.type = "SIDE";
        s.shape = "CIRCULAR";
        s.geom1 = D;
        s.cd = cd;
        s.h_up = 1.1 * D;
        s.h_down = 0.97 * D;
        specs.push_back(s);
    }
    {
        ProbeSpec s;
        s.id = "a50";
        s.type = "SIDE";
        s.shape = "CIRCULAR";
        s.geom1 = D;
        s.cd = cd;
        s.h_up = 1.1 * D;
        s.h_down = 0.50 * D;
        specs.push_back(s);
    }

    const auto leg = runProbeBatch("analytic_band", "EXPLICIT", specs, true);
    const auto eng = runProbeBatch("analytic_band", "EXPLICIT", specs, false);
    expectProbeParity(leg, eng);

    for (std::size_t i = 0; i < specs.size(); ++i) {
        const double h1 = eng[i].h_up_actual;
        const double h2 = eng[i].h_down_actual;
        const double weight = 1.0 - (h1 - D) / blend_span;
        const double q_mid = c_orif * std::sqrt(h1 - h2);
        const double q_weir_crown = c_weir * std::pow(1.0 - std::pow(h2 / D, 1.5), 0.385);
        const double q_orif_crown = c_orif * std::sqrt(D - h2);
        const double delta_q = q_weir_crown - q_orif_crown;
        const double q_expected = q_mid + weight * delta_q;
        const double dq_expected = q_mid / (2.0 * (h1 - h2)) - delta_q / blend_span;

        EXPECT_NEAR(leg[i].q, q_expected, 1e-8 * q_expected) << "legacy analytic mismatch " << i;
        EXPECT_NEAR(eng[i].q, q_expected, 1e-8 * q_expected) << "engine analytic mismatch " << i;
        EXPECT_NEAR(eng[i].dqdh, dq_expected, 1e-8 * dq_expected)
            << "engine analytic dqdh mismatch " << i;
    }
    // Pin the concrete hand-calculated number for h1 = 1.1*D, r = 0.97
    EXPECT_NEAR(eng[0].q, 8.918306670989, 1e-6);
}

TEST(SideOrificeCrownTransition, TailwaterMonotonicityAcrossCrestMidpointAndCrown) {
    // At fixed h1, Q must never rise as tailwater h2 rises across the crest (0), midpoint (0.5*D),
    // and crown (D), both with and without flap gate, under EXPLICIT and SEMI_IMPLICIT.
    const double D = 2.0;
    const std::vector<double> fixed_h1s = {0.75 * D, 1.0 * D, 1.1 * D, 1.25 * D, 1.5 * D};
    const std::vector<double> h2_grid = {
        0.0, 0.05, 0.25, 0.50, 0.95, 1.00, 1.05, 1.40, 1.75, 1.94, 1.99, 2.00, 2.05, 2.40, 2.80,
    };

    for (bool flap : {false, true}) {
        std::vector<ProbeSpec> specs;
        std::vector<std::pair<std::size_t, std::size_t>> slices;
        for (std::size_t hi = 0; hi < fixed_h1s.size(); ++hi) {
            const double h1 = fixed_h1s[hi];
            const std::size_t start = specs.size();
            for (std::size_t j = 0; j < h2_grid.size(); ++j) {
                if (h2_grid[j] >= h1 - 0.02) {
                    continue;
                }
                ProbeSpec s;
                s.id = "tw" + std::to_string(hi) + "_" + std::to_string(j);
                s.type = "SIDE";
                s.shape = "CIRCULAR";
                s.geom1 = D;
                s.cd = 0.65;
                s.flap = flap;
                s.h_up = h1;
                s.h_down = h2_grid[j];
                specs.push_back(s);
            }
            slices.emplace_back(start, specs.size());
        }

        const std::string tag = flap ? "tw_mono_flap" : "tw_mono_noflap";
        const auto leg = runProbeBatch(tag + "_ex", "EXPLICIT", specs, true);
        const auto eng_ex = runProbeBatch(tag + "_ex", "EXPLICIT", specs, false);
        const auto eng_si = runProbeBatch(tag + "_si", "SEMI_IMPLICIT", specs, false);
        expectProbeParity(leg, eng_ex);

        for (std::size_t hi = 0; hi < slices.size(); ++hi) {
            const auto [beg, end] = slices[hi];
            for (std::size_t idx = beg + 1; idx < end; ++idx) {
                EXPECT_LE(eng_ex[idx].q, eng_ex[idx - 1].q + 1e-12)
                    << "EXPLICIT Q rose with h2 (flap=" << flap << ", h1=" << fixed_h1s[hi]
                    << ", idx=" << idx << ")";
                EXPECT_LE(eng_si[idx].q, eng_si[idx - 1].q + 1e-12)
                    << "SEMI_IMPLICIT Q rose with h2 (flap=" << flap << ", h1=" << fixed_h1s[hi]
                    << ", idx=" << idx << ")";
            }
        }
    }
}

TEST(SideOrificeCrownTransition, FreeFlapGateContinuousAcrossCrownAndHCrit) {
    // Free-outflow (h2 = 0) flap-gate ratings must be continuous and strictly monotone across
    // the crown of a SIDE orifice and across hCrit of a BOTTOM orifice for Cd in {0.4, 0.65, 0.8}.
    // Previously legacy jumped +3.32% (Cd 0.65) / +5.77% (Cd 0.4) at the side crown and
    // +0.85% (Cd 0.65) / +3.30% (Cd 0.4) at bottom hCrit.
    const double D = 2.0;
    const double eps = 1e-5;
    const std::vector<double> cds = {0.4, 0.65, 0.8};

    std::vector<ProbeSpec> specs;
    // Side orifices: 7 probes per Cd
    for (std::size_t ci = 0; ci < cds.size(); ++ci) {
        const double cd = cds[ci];
        const std::vector<double> heads = {
            1.80, 2.0 - eps, 2.0 + eps, 2.05, 2.25, 2.50, 2.80,
        };
        for (std::size_t j = 0; j < heads.size(); ++j) {
            ProbeSpec s;
            s.id = "fs" + std::to_string(ci) + "_" + std::to_string(j);
            s.type = "SIDE";
            s.shape = "CIRCULAR";
            s.geom1 = D;
            s.cd = cd;
            s.flap = true;
            s.h_up = heads[j];
            s.h_down = 0.0;
            specs.push_back(s);
        }
    }
    const std::size_t bottom_offset = specs.size();
    // Bottom orifices: 6 probes per Cd around hCrit = (Cd / 0.414) * (D / 4)
    for (std::size_t ci = 0; ci < cds.size(); ++ci) {
        const double cd = cds[ci];
        const double h_crit = (cd / 0.414) * (D / 4.0);
        const std::vector<double> heads = {
            0.80 * h_crit, h_crit - eps, h_crit + eps, 1.05 * h_crit, 1.30 * h_crit, 1.80 * h_crit,
        };
        for (std::size_t j = 0; j < heads.size(); ++j) {
            ProbeSpec s;
            s.id = "fb" + std::to_string(ci) + "_" + std::to_string(j);
            s.type = "BOTTOM";
            s.shape = "CIRCULAR";
            s.geom1 = D;
            s.cd = cd;
            s.flap = true;
            s.h_up = heads[j];
            s.h_down = 0.0;
            specs.push_back(s);
        }
    }

    const auto leg = runProbeBatch("free_flap_gate", "EXPLICIT", specs, true);
    const auto eng = runProbeBatch("free_flap_gate", "EXPLICIT", specs, false);
    expectProbeParity(leg, eng);

    for (std::size_t ci = 0; ci < cds.size(); ++ci) {
        const std::size_t base = ci * 7;
        for (std::size_t j = 1; j < 7; ++j) {
            EXPECT_GT(eng[base + j].q, eng[base + j - 1].q)
                << "free side flap drop at Cd=" << cds[ci] << ", j=" << j;
        }
        const double jump = std::fabs(eng[base + 2].q - eng[base + 1].q) / eng[base + 1].q;
        EXPECT_LT(jump, 1e-3) << "free side flap crown jump at Cd=" << cds[ci];
    }

    for (std::size_t ci = 0; ci < cds.size(); ++ci) {
        const std::size_t base = bottom_offset + ci * 6;
        for (std::size_t j = 1; j < 6; ++j) {
            EXPECT_GT(eng[base + j].q, eng[base + j - 1].q)
                << "free bottom flap drop at Cd=" << cds[ci] << ", j=" << j;
        }
        const double jump = std::fabs(eng[base + 2].q - eng[base + 1].q) / eng[base + 1].q;
        EXPECT_LT(jump, 1e-3) << "free bottom flap hCrit jump at Cd=" << cds[ci];
    }
}

TEST(SideOrificeCrownTransition, SemiImplicitFlapGateContinuousAcrossSmoothHead) {
    // Regression guard: under SEMI_IMPLICIT, verify that the rewritten flap-gate path stays
    // continuous and strictly monotone with no step where head - hLoss crosses
    // SI_SMOOTH_HEAD = 0.05 ft (base was already continuous here; an earlier revision of this
    // PR had introduced a step across SI_SMOOTH_HEAD).
    const double D = 2.0;
    const double h2 = 2.10; // crown-submerged (h2 > D = 2.0), full orifice driven by h1 - h2
    const std::vector<double> cds = {0.40, 0.65};
    const int n_pts = 25; // dh from 0.0480 to 0.0528 in steps of 0.0002 ft

    std::vector<ProbeSpec> specs;
    for (std::size_t ci = 0; ci < cds.size(); ++ci) {
        for (int i = 0; i < n_pts; ++i) {
            const double dh = 0.0480 + 0.0002 * static_cast<double>(i);
            ProbeSpec s;
            s.id = "sf" + std::to_string(ci) + "_" + std::to_string(i);
            s.type = "SIDE";
            s.shape = "CIRCULAR";
            s.geom1 = D;
            s.cd = cds[ci];
            s.flap = true;
            s.h_up = h2 + dh;
            s.h_down = h2;
            specs.push_back(s);
        }
    }

    const auto eng = runProbeBatch("si_flap_smooth", "SEMI_IMPLICIT", specs, false);
    for (std::size_t ci = 0; ci < cds.size(); ++ci) {
        const std::size_t base = ci * static_cast<std::size_t>(n_pts);
        for (int i = 1; i < n_pts; ++i) {
            const double q_prev = eng[base + static_cast<std::size_t>(i - 1)].q;
            const double q_curr = eng[base + static_cast<std::size_t>(i)].q;
            EXPECT_GT(q_curr, q_prev)
                << "SI flap drop across SI_SMOOTH_HEAD at Cd=" << cds[ci] << ", step " << i;
            // For dh = 0.0002 ft at dh ~ 0.05 ft, smooth slope is <= 0.4% per step
            const double rel_step = (q_curr - q_prev) / q_prev;
            EXPECT_LT(rel_step, 5e-3)
                << "SI flap upward step across SI_SMOOTH_HEAD at Cd=" << cds[ci] << ", step " << i;
        }
    }
}

TEST(SideOrificeCrownTransition, SemiImplicitSmallOpeningContinuousAcrossCrown) {
    // Under NODE_CONTINUITY SEMI_IMPLICIT:
    // 1. A small 1 ft side orifice at r = 0.97 has hcrown - h2 = 0.03 ft < SI_SMOOTH_HEAD (0.05).
    //    Verify continuity and monotonicity across the crown and band top.
    // 2. Inside the blend band, stored dqdh must equal max(|dQ/dh1|, |dQ/dh2|), matching the SI
    //    Villemonte path. At D = 2.0, r = 0.99, mid-band h1 = 1.125*D = 2.25 ft, |dQ/dh2| is
    //    ~1.69x larger than dQ/dh1; verify dqdh matches |dQ/dh2| to < 1e-7.
    const double eps = 1e-5;
    std::vector<ProbeSpec> specs;
    const std::vector<double> heads = {
        0.98, 1.0 - eps, 1.0 + eps, 1.05, 1.125, 1.25 - eps, 1.25 + eps, 1.35,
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

    // 5-point stencil (center, h1-eps, h1+eps, h2-eps, h2+eps) for two SI blend-band cases:
    // (a) D = 1.0, r = 0.97 (h2 = 0.97, h1 = 1.125)
    // (b) D = 2.0, r = 0.99 (h2 = 1.98, h1 = 2.25) -> |dQ/dh2| > |dQ/dh1|
    struct SiDqCase {
        std::string tag;
        double D;
        double h1;
        double h2;
    };
    const std::vector<SiDqCase> dq_cases = {
        {"d1_r97", 1.0, 1.125, 0.97},
        {"d2_r99", 2.0, 2.25, 1.98},
    };
    const std::size_t stencil_offset = specs.size();
    for (const auto& c : dq_cases) {
        const double dh = 1e-5 * c.D;
        const std::pair<double, double> pts[5] = {
            {c.h1, c.h2},      {c.h1 - dh, c.h2}, {c.h1 + dh, c.h2},
            {c.h1, c.h2 - dh}, {c.h1, c.h2 + dh},
        };
        const char* names[5] = {"c", "m1", "p1", "m2", "p2"};
        for (int k = 0; k < 5; ++k) {
            ProbeSpec s;
            s.id = c.tag + "_" + names[k];
            s.type = "SIDE";
            s.shape = "CIRCULAR";
            s.geom1 = c.D;
            s.cd = 0.65;
            s.h_up = pts[k].first;
            s.h_down = pts[k].second;
            specs.push_back(s);
        }
    }

    const auto eng = runProbeBatch("semi_implicit_small", "SEMI_IMPLICIT", specs, false);

    // Continuity at hcrown = 1.0 (indices 1 and 2) and blend top = 1.25 (indices 5 and 6)
    EXPECT_LT(std::fabs(eng[2].q - eng[1].q) / eng[1].q, 2e-3);
    EXPECT_LT(std::fabs(eng[6].q - eng[5].q) / eng[5].q, 2e-3);

    // Strict monotonicity across all heads
    for (std::size_t i = 1; i < heads.size(); ++i) {
        EXPECT_GT(eng[i].q, eng[i - 1].q) << "SEMI_IMPLICIT drop at index " << i;
    }

    for (std::size_t ci = 0; ci < dq_cases.size(); ++ci) {
        const std::size_t b = stencil_offset + ci * 5;
        const double fd1 =
            (eng[b + 2].q - eng[b + 1].q) / (eng[b + 2].h_up_actual - eng[b + 1].h_up_actual);
        const double fd2 =
            (eng[b + 4].q - eng[b + 3].q) / (eng[b + 4].h_down_actual - eng[b + 3].h_down_actual);
        EXPECT_GT(fd1, 0.0);
        EXPECT_LT(fd2, 0.0);
        const double expected_dqdh = std::max(std::fabs(fd1), std::fabs(fd2));
        EXPECT_NEAR(eng[b].dqdh, expected_dqdh, 1e-7 * expected_dqdh)
            << "SI blend-band dqdh mismatch for " << dq_cases[ci].tag;
        if (ci == 1) {
            // Confirm r = 0.99 mid-band is genuinely dominated by |dQ/dh2|
            EXPECT_GT(std::fabs(fd2), 1.2 * std::fabs(fd1));
        }
    }
}

TEST(SideOrificeCrownTransition, KinematicWaveSideOrificeContinuousAcrossCrown) {
    // KINWAVE routing discharges a storage node freely through a side orifice (tailwater is
    // ignored / taken at the upstream invert). Verify monotonicity across the crown and exact
    // legacy/v6 parity both without and with a flap gate.
    for (bool flap : {false, true}) {
        std::ostringstream f;
        f << std::setprecision(15);
        f << "[OPTIONS]\n"
          << "FLOW_UNITS CFS\n"
          << "FLOW_ROUTING KINWAVE\n"
          << "LINK_OFFSETS DEPTH\n"
          << "START_DATE 01/01/2026\n"
          << "END_DATE 01/01/2026\n"
          << "END_TIME 00:30:00\n"
          << "REPORT_STEP 00:01:00\n"
          << "ROUTING_STEP 5\n"
          << "THREADS 1\n"
          << "[STORAGE]\n"
          << "J1 0 10 1.80 FUNCTIONAL 0 0 10000 0 0\n"
          << "[OUTFALLS]\n"
          << "O1 0 FREE NO\n"
          << "[ORIFICES]\n"
          << "L1 J1 O1 SIDE 0 0.65 " << (flap ? "YES" : "NO") << " 0\n"
          << "[XSECTIONS]\n"
          << "L1 CIRCULAR 2.0 0 0 0\n"
          << "[INFLOWS]\n"
          << "J1 FLOW \"\" FLOW 1.0 1.0 25.0\n"
          << "[REPORT]\nINPUT NO\n";

        const std::string tag = flap ? "kw_flap" : "kw_noflap";
        const RampTrace leg = runRamp(tag, f.str(), true);
        const RampTrace eng = runRamp(tag, f.str(), false);

        ASSERT_LT(leg.y.front(), 2.0);
        ASSERT_GT(leg.y.back(), 2.3);
        EXPECT_EQ(countFlowDrops(leg), 0) << "KINWAVE legacy drop (flap=" << flap << ")";
        EXPECT_EQ(countFlowDrops(eng), 0) << "KINWAVE engine drop (flap=" << flap << ")";
        expectLegacyEngineParity(leg, eng);
    }
}

} // namespace

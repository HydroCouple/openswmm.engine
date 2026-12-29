// SPDX-License-Identifier: Apache-2.0

/**
 * @file      test_surcharged_weir_crown_transition.cpp
 * @brief     Unit tests for the surcharged-weir crown-transition blend (issue #248, Part 1.1)
 *            in both the legacy C solver and the refactored C++ engine.
 *
 * @details Verifies that for a weir with Surcharge YES, linearly fading out the crown mismatch
 *          between the submerged weir equation and the equivalent orifice over a quarter of the
 *          opening height above hcrown, with the Armco flap-gate loss solved to convergence:
 *          - eliminates the submerged crown discharge drop (r = 0.97) and upward jump (r = 0.50),
 *            and the level sticking at the crown that they cause;
 *          - matches hand-calculated values inside the blend band, with end contractions;
 *          - preserves free-flow (r <= 0), crown-submerged (r >= 1), below-crown, above-band and
 *            Surcharge NO laws, and keeps discharge non-increasing as tailwater rises;
 *          - holds for transverse, side-flow, V-notch and trapezoidal weirs, full and partly
 *            open, in forward and reverse flow;
 *          - stores the derivative of the blended law (EXPLICIT: dQ/dh1; SEMI_IMPLICIT:
 *            max(|dQ/dh1|, |dQ/dh2|)), verified against 5-point finite differences;
 *          - passes flow through a drowned flap gate at every head difference, at the flow whose
 *            own head loss reproduces it;
 *          - preserves parity between the legacy C solver and v6 EXPLICIT mode.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "core/SWMMEngine.hpp"
#include <openswmm/legacy/engine/openswmm_solver.h>

namespace {

const std::filesystem::path kOutDir = std::filesystem::path(SURCHARGED_WEIR_TEST_OUT_DIR);
constexpr double kGravity = 32.2;
constexpr double kMetersPerFoot = 0.3048;
constexpr double kCmsPerCfs = 0.02832; // the factor both engines report CMS flows with

struct Trace {
    std::vector<double> y;  // upstream depth, user units
    std::vector<double> y2; // downstream depth, user units
    std::vector<double> q;  // weir flow, user units
};

/// One weir between two nodes; heads are measured from the common node invert.
struct WeirProbe {
    std::string type = "TRANSVERSE";
    std::string xsect = "RECT_OPEN 2.0 4.0 0 0";
    double cd = 3.33;
    int end_con = 0;
    double cd2 = 0.0;
    bool surcharge = true;
    bool flap = false;
    bool reverse = false;
    double setting = 1.0;
    double h_up = 2.0;
    double h_down = 0.0;
};

struct ProbeResult {
    double q = 0.0;
    double dqdh = 0.0;
    double h_up = 0.0;
    double h_down = 0.0;
};

std::string writeDeck(const std::string& name, const std::string& text, bool legacy) {
    std::filesystem::create_directories(kOutDir);
    const auto path = (kOutDir / (name + (legacy ? "_legacy" : "_engine") + ".inp")).string();
    std::ofstream ofs(path);
    ofs << text;
    return path;
}

/// Runs a deck with nodes `up`, `down` and weir `link`, recording every routing step.
Trace runTrace(const std::string& name, const std::string& text, bool legacy, const char* up,
               const char* down, const char* link) {
    const auto path = writeDeck(name, text, legacy);
    Trace r;
    double elapsed = 0.0;
    if (legacy) {
        EXPECT_EQ(swmm_open(path.c_str(), (path + ".rpt").c_str(), ""), 0);
        EXPECT_EQ(swmm_start(0), 0);
        const int l = swmm_getIndex(swmm_LINK, link);
        const int u = swmm_getIndex(swmm_NODE, up);
        const int d = swmm_getIndex(swmm_NODE, down);
        do {
            EXPECT_EQ(swmm_step(&elapsed), 0);
            r.y.push_back(swmm_getValue(swmm_NODE_DEPTH, u));
            r.y2.push_back(swmm_getValue(swmm_NODE_DEPTH, d));
            r.q.push_back(swmm_getValue(swmm_LINK_FLOW, l));
        } while (elapsed > 0.0);
        EXPECT_EQ(swmm_end(), 0);
        EXPECT_EQ(swmm_close(), 0);
    } else {
        openswmm::SWMMEngine engine;
        EXPECT_EQ(engine.open(path.c_str(), (path + ".rpt").c_str(), ""), 0);
        EXPECT_EQ(engine.initialize(), 0);
        EXPECT_EQ(engine.start(0), 0);
        const auto& ctx = engine.context();
        const auto l = static_cast<std::size_t>(ctx.link_names.find(link));
        const auto u = static_cast<std::size_t>(ctx.node_names.find(up));
        const auto d = static_cast<std::size_t>(ctx.node_names.find(down));
        const bool si = text.find("FLOW_UNITS CMS") != std::string::npos;
        const double len = si ? kMetersPerFoot : 1.0;
        const double flow = si ? kCmsPerCfs : 1.0;
        do {
            EXPECT_EQ(engine.step(&elapsed), 0);
            r.y.push_back(ctx.nodes.depth[u] * len);
            r.y2.push_back(ctx.nodes.depth[d] * len);
            r.q.push_back(ctx.links.flow[l] * flow);
        } while (elapsed > 0.0);
        EXPECT_EQ(engine.end(), 0);
    }
    return r;
}

/// Evaluate independent single-weir probes in one short run. Huge storage areas (1e12 ft2) hold
/// the node heads constant to ~1e-11 ft, so each probe reports Q(h1, h2) and dqdh(h1, h2).
std::vector<ProbeResult> runProbes(const std::string& name, const std::string& continuity,
                                   const std::vector<WeirProbe>& specs, bool legacy) {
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
    for (std::size_t i = 0; i < specs.size(); ++i) {
        const auto& s = specs[i];
        f << "U" << i << " 0 20 " << (s.reverse ? s.h_down : s.h_up) << " FUNCTIONAL 0 0 1e12\n";
        f << "D" << i << " 0 20 " << (s.reverse ? s.h_up : s.h_down) << " FUNCTIONAL 0 0 1e12\n";
    }
    f << "[OUTFALLS]\nDUMMY_OUT 0 FREE NO\n";

    f << "[WEIRS]\n";
    for (std::size_t i = 0; i < specs.size(); ++i) {
        const auto& s = specs[i];
        f << "L" << i << " U" << i << " D" << i << " " << s.type << " 0 " << s.cd << " "
          << (s.flap ? "YES" : "NO") << " " << s.end_con << " " << s.cd2 << " "
          << (s.surcharge ? "YES" : "NO") << "\n";
    }
    f << "[XSECTIONS]\n";
    for (std::size_t i = 0; i < specs.size(); ++i) {
        f << "L" << i << " " << specs[i].xsect << "\n";
    }
    f << "[CONTROLS]\n";
    for (std::size_t i = 0; i < specs.size(); ++i) {
        if (specs[i].setting < 1.0) {
            f << "RULE R" << i << "\nIF SIMULATION TIME >= 0\nTHEN WEIR L" << i
              << " SETTING = " << specs[i].setting << "\n";
        }
    }
    f << "[REPORT]\nINPUT NO\n";

    const auto path = writeDeck(name, f.str(), legacy);
    std::vector<ProbeResult> out(specs.size());
    double elapsed = 0.0;
    if (legacy) {
        EXPECT_EQ(swmm_open(path.c_str(), (path + ".rpt").c_str(), ""), 0);
        EXPECT_EQ(swmm_start(0), 0);
        do {
            EXPECT_EQ(swmm_step(&elapsed), 0);
        } while (elapsed > 0.0);
        for (std::size_t i = 0; i < specs.size(); ++i) {
            const std::string n = std::to_string(i);
            const std::string un = (specs[i].reverse ? "D" : "U") + n;
            const std::string dn = (specs[i].reverse ? "U" : "D") + n;
            out[i].q = swmm_getValue(swmm_LINK_FLOW, swmm_getIndex(swmm_LINK, ("L" + n).c_str()));
            out[i].h_up = swmm_getValue(swmm_NODE_DEPTH, swmm_getIndex(swmm_NODE, un.c_str()));
            out[i].h_down = swmm_getValue(swmm_NODE_DEPTH, swmm_getIndex(swmm_NODE, dn.c_str()));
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
            const std::string n = std::to_string(i);
            const std::string un = (specs[i].reverse ? "D" : "U") + n;
            const std::string dn = (specs[i].reverse ? "U" : "D") + n;
            const auto li = static_cast<std::size_t>(ctx.link_names.find("L" + n));
            out[i].q = ctx.links.flow[li];
            out[i].dqdh = ctx.links.dqdh[li];
            out[i].h_up = ctx.nodes.depth[static_cast<std::size_t>(ctx.node_names.find(un))];
            out[i].h_down = ctx.nodes.depth[static_cast<std::size_t>(ctx.node_names.find(dn))];
        }
        EXPECT_EQ(engine.end(), 0);
    }
    return out;
}

void expectParity(const std::vector<ProbeResult>& leg, const std::vector<ProbeResult>& eng) {
    ASSERT_EQ(leg.size(), eng.size());
    for (std::size_t i = 0; i < leg.size(); ++i) {
        EXPECT_EQ(eng[i].q, leg[i].q) << "probe parity mismatch at index " << i;
    }
}

int countFlowDrops(const Trace& t) {
    int drops = 0;
    for (std::size_t i = 1; i < t.y.size(); ++i) {
        if (t.y[i] > t.y[i - 1] + 1e-12 && t.q[i] < t.q[i - 1] - 1e-12) {
            ++drops;
        }
    }
    return drops;
}

/// Transverse weir, Cd 3.33, Y = 2 ft, L = 4 ft, filling a storage node across the crown.
std::string rampDeck(const std::string& continuity, double y0, double stage, double inflow) {
    std::ostringstream f;
    f << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING DYNWAVE\nLINK_OFFSETS DEPTH\n"
      << "START_DATE 01/01/2026\nEND_DATE 01/01/2026\nEND_TIME 00:30:00\nREPORT_STEP 00:01:00\n"
      << "ROUTING_STEP 2\nVARIABLE_STEP 0\nMAX_TRIALS 50\nHEAD_TOLERANCE 1e-8\nTHREADS 1\n";
    if (continuity != "EXPLICIT") {
        f << "NODE_CONTINUITY " << continuity << "\n";
    }
    f << "[STORAGE]\nJ1 0 10 " << y0 << " FUNCTIONAL 0 0 10000\n"
      << "[OUTFALLS]\nO1 0 FIXED " << stage << " NO\n"
      << "[WEIRS]\nL1 J1 O1 TRANSVERSE 0 3.33 NO 0 0 YES\n"
      << "[XSECTIONS]\nL1 RECT_OPEN 2.0 4.0 0 0\n"
      << "[INFLOWS]\nJ1 FLOW \"\" FLOW 1.0 1.0 " << inflow << "\n"
      << "[REPORT]\nINPUT NO\n";
    return f.str();
}

double villemonte(double r, double p) {
    return r <= 0.0 ? 1.0 : std::pow(1.0 - std::pow(r, p), 0.385);
}

TEST(SurchargedWeirCrownTransition, HighTailwaterIsMonotoneAcrossCrown) {
    // r = 0.97 (stage 1.94 on a 2 ft opening). Unpatched, discharge falls from 11.4 to 9.2 cfs as
    // the rising head passes the crown.
    const std::string ex = rampDeck("EXPLICIT", 1.95, 1.94, 32.0);
    const std::string si = rampDeck("SEMI_IMPLICIT", 1.95, 1.94, 32.0);
    const Trace leg = runTrace("r97_ex", ex, true, "J1", "O1", "L1");
    const Trace eng = runTrace("r97_ex", ex, false, "J1", "O1", "L1");
    const Trace eng_si = runTrace("r97_si", si, false, "J1", "O1", "L1");

    ASSERT_LT(leg.y.front(), 2.0);
    ASSERT_GT(leg.y.back(), 2.55);
    EXPECT_EQ(countFlowDrops(leg), 0);
    EXPECT_EQ(countFlowDrops(eng), 0);
    EXPECT_EQ(countFlowDrops(eng_si), 0);

    ASSERT_LE(leg.y.size(), eng.y.size());
    ASSERT_LE(eng.y.size(), leg.y.size() + 1);
    for (std::size_t i = 0; i < leg.y.size(); ++i) {
        ASSERT_EQ(eng.y[i], leg.y[i]) << "depth parity mismatch at step " << i;
        ASSERT_EQ(eng.q[i], leg.q[i]) << "flow parity mismatch at step " << i;
    }
}

TEST(SurchargedWeirCrownTransition, ModerateTailwaterIsContinuousAcrossCrown) {
    // r = 0.50: unpatched, discharge jumps +18.3 % across the crown.
    const double eps = 1e-5;
    std::vector<WeirProbe> specs;
    for (double h1 :
         {1.90, 1.95, 2.0 - eps, 2.0 + eps, 2.10, 2.25, 2.40, 2.5 - eps, 2.5 + eps, 2.60}) {
        WeirProbe s;
        s.h_up = h1;
        s.h_down = 1.0;
        specs.push_back(s);
    }
    const auto leg = runProbes("moderate", "EXPLICIT", specs, true);
    const auto eng = runProbes("moderate", "EXPLICIT", specs, false);
    expectParity(leg, eng);

    EXPECT_LT(std::fabs(eng[3].q - eng[2].q) / eng[2].q, 1e-4) << "jump at the crown";
    EXPECT_LT(std::fabs(eng[8].q - eng[7].q) / eng[7].q, 1e-4) << "jump at the top of the band";
    for (std::size_t i = 1; i < eng.size(); ++i) {
        EXPECT_GT(eng[i].q, eng[i - 1].q) << "flow not rising with head at index " << i;
    }
}

TEST(SurchargedWeirCrownTransition, BlendBandMatchesHandCalculation) {
    // Two end contractions on a 4 ft crest; h1 = 2.2 ft, h2 = 1.94 ft, Y = 2 ft.
    const double Y = 2.0;
    WeirProbe s;
    s.end_con = 2;
    s.h_up = 2.2;
    s.h_down = 1.94;
    const auto leg = runProbes("analytic", "EXPLICIT", {s}, true);
    const auto eng = runProbes("analytic", "EXPLICIT", {s}, false);
    expectParity(leg, eng);

    const double h1 = eng[0].h_up;
    const double h2 = eng[0].h_down;
    const double q_free_crown = 3.33 * (4.0 - 0.1 * 2.0 * Y) * std::pow(Y, 1.5);
    const double c = q_free_crown / std::sqrt(Y / 2.0);
    const double weight = 1.0 - (h1 - Y) / (0.25 * Y);
    const double q_surcharged = c * std::sqrt(h1 - h2);
    const double delta = q_free_crown * villemonte(h2 / Y, 1.5) - c * std::sqrt(Y - h2);
    const double q_expected = q_surcharged + weight * delta;
    const double dq_expected = q_surcharged / (2.0 * (h1 - h2)) - delta / (0.25 * Y);

    EXPECT_NEAR(eng[0].q, q_expected, 1e-8 * q_expected);
    EXPECT_NEAR(leg[0].q, q_expected, 1e-8 * q_expected);
    EXPECT_NEAR(eng[0].dqdh, dq_expected, 1e-8 * dq_expected);
    EXPECT_NEAR(eng[0].q, 18.453042, 1e-5);
}

TEST(SurchargedWeirCrownTransition, LawsOutsideTheBandAreUnchanged) {
    const double Y = 2.0;
    const double q_free_crown = 3.33 * 4.0 * std::pow(Y, 1.5);
    const double c = q_free_crown / std::sqrt(Y / 2.0);
    std::vector<WeirProbe> specs;
    auto add = [&](double h1, double h2, bool surcharge) {
        WeirProbe s;
        s.h_up = h1;
        s.h_down = h2;
        s.surcharge = surcharge;
        specs.push_back(s);
    };
    for (double h1 : {1.5, 2.1, 2.3, 2.8}) {
        add(h1, 0.0, true); // free outfall side
    }
    for (double h1 : {2.3, 2.45, 2.8}) {
        add(h1, 2.2, true); // tailwater above the crown
    }
    add(1.8, 1.0, true);   // below the crown
    add(1.99, 1.94, true); // below the crown, highly submerged
    add(2.5, 1.94, true);  // at the top of the band
    add(3.0, 1.0, true);   // above the band
    for (double h1 : {1.8, 2.1, 2.3, 3.0}) {
        add(h1, 1.0, false); // Surcharge NO: capped weir equation
    }
    // Surcharge NO with a flap gate must remain unaffected by the surcharging-weir Armco change.
    {
        WeirProbe s;
        s.h_up = 1.8;
        s.h_down = 0.0;
        s.surcharge = false;
        s.flap = true;
        specs.push_back(s);
    }
    const auto leg = runProbes("unchanged", "EXPLICIT", specs, true);
    const auto eng = runProbes("unchanged", "EXPLICIT", specs, false);
    expectParity(leg, eng);

    for (std::size_t i = 0; i < specs.size(); ++i) {
        if (specs[i].flap) {
            // Surcharge NO + flap keeps SWMM 5's legacy weir-head Armco loss:
            // veloc = q / (length * head), hLoss = (4/g) * v^2 * exp(-1.15 * v / sqrt(head)).
            const double h1 = eng[i].h_up;
            const double q0 = 3.33 * 4.0 * std::pow(h1, 1.5);
            const double v0 = q0 / (4.0 * h1);
            const double h_loss = (4.0 / 32.2) * v0 * v0 * std::exp(-1.15 * v0 / std::sqrt(h1));
            const double expected = 3.33 * 4.0 * std::pow(h1 - h_loss, 1.5);
            EXPECT_NEAR(eng[i].q, expected, 1e-6 * expected) << "probe " << i;
            continue;
        }
        const double h1 = eng[i].h_up;
        const double h2 = eng[i].h_down;
        double expected = 0.0;
        if (specs[i].surcharge && h1 >= Y) {
            expected = c * std::sqrt(h1 - std::max(h2, Y / 2.0));
        } else {
            expected = 3.33 * 4.0 * std::pow(std::min(h1, Y), 1.5) * villemonte(h2 / h1, 1.5);
        }
        EXPECT_NEAR(eng[i].q, expected, 1e-8 * expected) << "probe " << i;
    }
}

TEST(SurchargedWeirCrownTransition, DischargeNeverRisesWithTailwater) {
    const std::vector<double> h1s = {1.5, 2.0, 2.2, 2.5, 3.0};
    const std::vector<double> h2s = {0.0,  0.05, 0.5,  0.95, 1.0,  1.05, 1.4,
                                     1.75, 1.94, 1.99, 2.0,  2.05, 2.4};
    for (bool flap : {false, true}) {
        std::vector<WeirProbe> specs;
        std::vector<std::pair<std::size_t, std::size_t>> slices;
        for (double h1 : h1s) {
            const std::size_t start = specs.size();
            for (double h2 : h2s) {
                if (h2 < h1 - 0.02) {
                    WeirProbe s;
                    s.flap = flap;
                    s.h_up = h1;
                    s.h_down = h2;
                    specs.push_back(s);
                }
            }
            slices.emplace_back(start, specs.size());
        }
        const std::string tag = flap ? "tw_flap" : "tw_noflap";
        const auto leg = runProbes(tag + "_ex", "EXPLICIT", specs, true);
        const auto eng = runProbes(tag + "_ex", "EXPLICIT", specs, false);
        const auto si = runProbes(tag + "_si", "SEMI_IMPLICIT", specs, false);
        expectParity(leg, eng);
        for (const auto& [beg, end] : slices) {
            for (std::size_t i = beg + 1; i < end; ++i) {
                EXPECT_LE(eng[i].q, eng[i - 1].q + 1e-9) << "EXPLICIT flap=" << flap << " " << i;
                EXPECT_LE(si[i].q, si[i - 1].q + 1e-9) << "SEMI_IMPLICIT flap=" << flap << " " << i;
            }
        }
    }
}

struct Shape {
    std::string name;
    std::string type;
    std::string xsect;
    double cd;
    int end_con;
    double cd2;
    double setting;
};

const std::vector<Shape>& shapes() {
    static const std::vector<Shape> s = {
        {"transverse", "TRANSVERSE", "RECT_OPEN 2.0 4.0 0 0", 3.33, 2, 0.0, 1.0},
        {"transverse_half", "TRANSVERSE", "RECT_OPEN 2.0 4.0 0 0", 3.33, 0, 0.0, 0.5},
        {"sideflow", "SIDEFLOW", "RECT_OPEN 2.0 4.0 0 0", 3.33, 0, 0.0, 1.0},
        {"vnotch", "V-NOTCH", "TRIANGULAR 2.0 4.0 0 0", 2.5, 0, 0.0, 1.0},
        {"vnotch_partial", "V-NOTCH", "TRIANGULAR 2.0 4.0 0 0", 2.5, 0, 0.0, 0.6},
        {"trapezoidal", "TRAPEZOIDAL", "TRAPEZOIDAL 2.0 3.0 1.0 1.0", 3.33, 0, 2.5, 1.0},
        {"trapezoidal_partial", "TRAPEZOIDAL", "TRAPEZOIDAL 2.0 3.0 1.0 1.0", 3.33, 0, 2.5, 0.6},
    };
    return s;
}

/// A probe at head ratio x and tailwater ratio r of the current opening of a 2 ft weir.
WeirProbe shapeProbe(const Shape& sh, double x, double r, bool flap) {
    const double open = 2.0 * sh.setting;
    const double crest = 2.0 - open;
    WeirProbe s;
    s.type = sh.type;
    s.xsect = sh.xsect;
    s.cd = sh.cd;
    s.end_con = sh.end_con;
    s.cd2 = sh.cd2;
    s.setting = sh.setting;
    s.flap = flap;
    s.h_up = crest + x * open;
    s.h_down = r > 0.0 ? crest + r * open : 0.0;
    return s;
}

TEST(SurchargedWeirCrownTransition, EveryWeirTypeIsContinuousAndMonotoneAcrossCrown) {
    const double e = 5e-6;
    // Every x exceeds every r, so each (shape, r) group holds all of xs.
    const std::vector<double> xs = {0.975, 0.99, 1.0 - e,  1.0 + e,  1.05,
                                    1.125, 1.2,  1.25 - e, 1.25 + e, 1.35};
    for (bool flap : {false, true}) {
        std::vector<WeirProbe> specs;
        std::vector<std::string> labels;
        for (const auto& sh : shapes()) {
            for (double r : {0.0, 0.1, 0.5, 0.85, 0.97}) {
                for (double x : xs) {
                    specs.push_back(shapeProbe(sh, x, r, flap));
                }
                labels.push_back(sh.name + " r=" + std::to_string(r));
            }
        }
        const std::string tag = flap ? "shapes_flap" : "shapes_noflap";
        const auto leg = runProbes(tag + "_ex", "EXPLICIT", specs, true);
        const auto eng = runProbes(tag + "_ex", "EXPLICIT", specs, false);
        const auto si = runProbes(tag + "_si", "SEMI_IMPLICIT", specs, false);
        expectParity(leg, eng);

        for (const auto* res : {&eng, &si}) {
            for (std::size_t g = 0; g < labels.size(); ++g) {
                const std::size_t b = g * xs.size();
                const std::string where = labels[g] + " flap=" + std::to_string(flap) +
                                          (res == &si ? " SEMI_IMPLICIT" : " EXPLICIT");
                const auto q = [&](std::size_t i) { return (*res)[b + i].q; };
                EXPECT_LT(std::fabs(q(3) - q(2)) / q(2), 1e-3) << "crown jump, " << where;
                EXPECT_LT(std::fabs(q(8) - q(7)) / q(7), 1e-3) << "band-top jump, " << where;
                for (std::size_t i = 1; i < xs.size(); ++i) {
                    EXPECT_GE(q(i), q(i - 1)) << "flow falls, " << where << " x=" << xs[i];
                    EXPECT_GE((*res)[b + i].dqdh, 0.0) << "negative dqdh, " << where;
                }
            }
        }
    }
}

TEST(SurchargedWeirCrownTransition, DqdhMatchesCenteredFiniteDifferenceInBlendBand) {
    const double step = 1e-4;
    const std::vector<double> offs = {-2 * step, -step, 0.0, step, 2 * step};
    for (const std::string continuity : {"EXPLICIT", "SEMI_IMPLICIT"}) {
        std::vector<WeirProbe> specs;
        std::vector<std::string> labels;
        for (const auto& sh : shapes()) {
            // r = 0.93 keeps every opening clear of the SEMI_IMPLICIT ramp's kink at
            // a head difference of SI_SMOOTH_HEAD.
            for (double r : {0.1, 0.5, 0.8, 0.93}) {
                for (double x : {1.04, 1.12, 1.21}) {
                    for (double d1 : offs) {
                        WeirProbe s = shapeProbe(sh, x, r, false);
                        s.h_up += d1;
                        specs.push_back(s);
                    }
                    for (double d2 : offs) {
                        WeirProbe s = shapeProbe(sh, x, r, false);
                        s.h_down += d2;
                        specs.push_back(s);
                    }
                    labels.push_back(sh.name + " r=" + std::to_string(r) +
                                     " x=" + std::to_string(x));
                }
            }
        }
        const auto res = runProbes("fd_" + continuity, continuity, specs, false);
        for (std::size_t g = 0; g < labels.size(); ++g) {
            const std::size_t b = g * 10;
            auto diff = [&](std::size_t o, bool downstream) {
                const auto h = [&](std::size_t i) {
                    return downstream ? res[b + o + i].h_down : res[b + o + i].h_up;
                };
                return (8.0 * (res[b + o + 3].q - res[b + o + 1].q) -
                        (res[b + o + 4].q - res[b + o].q)) /
                       (6.0 * (h(3) - h(1)));
            };
            const double dq1 = diff(0, false);
            const double expected =
                continuity == "EXPLICIT" ? dq1 : std::max(std::fabs(dq1), std::fabs(diff(5, true)));
            EXPECT_GT(res[b + 2].dqdh, 0.0) << labels[g] << " " << continuity;
            EXPECT_NEAR(res[b + 2].dqdh, expected, 1e-5 * std::fabs(expected))
                << labels[g] << " " << continuity;
        }
    }
}

/// Armco (Nagler) flap-gate head loss: `depth` is the wetted depth of the gate opening, `area`
/// the opening's area up to it.
double armcoLoss(double q, double area, double depth) {
    const double v = q / area;
    return (4.0 / kGravity) * v * v * std::exp(-1.15 * v / std::sqrt(depth));
}

TEST(SurchargedWeirCrownTransition, DrownedFlapGateFlowReproducesItsOwnHeadLoss) {
    // Both heads above the crown. The flow solves q = c sqrt(dh - loss(q)); one pass of the loss
    // shuts these gates below a head difference of 2.5 to 3.5 % of the opening height. The expected flows were
    // worked out apart from the engines, by bisection of that equation.
    struct Case {
        std::string type;
        std::string xsect;
        double cd, y_open, width, q_crown;
        std::vector<double> dh, expected;
    };
    const std::vector<Case> cases = {
        {"TRANSVERSE",
         "RECT_OPEN 2.0 4.0 0 0",
         3.33,
         2.0,
         4.0,
         3.33 * 4.0 * std::pow(2.0, 1.5),
         {0.01, 0.09, 0.3, 1.0, 2.0},
         {2.10, 7.47, 16.87, 36.46, 52.95}},
        {"SIDEFLOW",
         "RECT_OPEN 5.0 10.0 0 0",
         3.3,
         5.0,
         10.0,
         3.3 * std::pow(10.0, 0.83) * std::pow(5.0, 1.67),
         {0.01, 0.09, 0.3, 1.0, 5.0},
         {12.21, 40.03, 81.99, 179.31, 459.44}},
    };
    for (const auto& c : cases) {
        std::vector<WeirProbe> specs;
        for (double dh : c.dh) {
            WeirProbe s;
            s.type = c.type;
            s.xsect = c.xsect;
            s.cd = c.cd;
            s.flap = true;
            s.h_down = c.y_open + 1.0;
            s.h_up = s.h_down + dh;
            specs.push_back(s);
        }
        const auto leg = runProbes("flap_drowned_" + c.type, "EXPLICIT", specs, true);
        const auto eng = runProbes("flap_drowned_" + c.type, "EXPLICIT", specs, false);
        expectParity(leg, eng);
        const double coeff = c.q_crown / std::sqrt(c.y_open / 2.0);
        for (std::size_t i = 0; i < specs.size(); ++i) {
            const double q = eng[i].q;
            const double loss = armcoLoss(q, c.width * c.y_open, c.y_open);
            EXPECT_NEAR(q, coeff * std::sqrt(eng[i].h_up - eng[i].h_down - loss), 1e-6 * q)
                << c.type << " dh=" << c.dh[i];
            EXPECT_NEAR(q, c.expected[i], 0.006) << c.type << " dh=" << c.dh[i];
        }
    }
}

TEST(SurchargedWeirCrownTransition, FreeFlapGateFlowReproducesItsOwnHeadLoss) {
    // Free outfall, either side of the crown: the gate depth and area are those of the flow below
    // the crown and those of the opening above it, so the law is continuous there.
    const double Y = 2.0;
    const double c = 3.33 * 4.0 * std::pow(Y, 1.5) / std::sqrt(Y / 2.0);
    const double eps = 1e-5;
    std::vector<WeirProbe> specs;
    for (double h1 : {0.2, 1.5, Y - eps, Y + eps, 3.0}) {
        WeirProbe s;
        s.flap = true;
        s.h_up = h1;
        specs.push_back(s);
    }
    WeirProbe back = specs.back();
    back.reverse = true;
    specs.push_back(back);

    const auto leg = runProbes("flap_free", "EXPLICIT", specs, true);
    const auto eng = runProbes("flap_free", "EXPLICIT", specs, false);
    expectParity(leg, eng);
    EXPECT_EQ(eng.back().q, 0.0) << "flap gate passes reverse flow";

    for (std::size_t i = 0; i + 1 < specs.size(); ++i) {
        const double h1 = eng[i].h_up;
        const double depth = std::min(h1, Y);
        const double h = h1 - armcoLoss(eng[i].q, 4.0 * depth, depth);
        const double expected = h < Y ? 3.33 * 4.0 * std::pow(h, 1.5) : c * std::sqrt(h - Y / 2.0);
        EXPECT_NEAR(eng[i].q, expected, 1e-7 * expected) << "probe " << i;
    }
    EXPECT_LT(std::fabs(eng[3].q - eng[2].q) / eng[2].q, 1e-4) << "flap jump at the crown";
}

TEST(SurchargedWeirCrownTransition, FlapGateNeverShutsWhileTheHeadsDiffer) {
    for (const std::string continuity : {"EXPLICIT", "SEMI_IMPLICIT"}) {
        std::vector<WeirProbe> specs;
        std::vector<std::size_t> starts;
        for (const auto& sh : shapes()) {
            starts.push_back(specs.size());
            for (double dh : {1e-4, 1e-3, 5e-3, 0.02, 0.05, 0.08, 0.1, 0.2, 0.5}) {
                WeirProbe s = shapeProbe(sh, 1.6, 1.6, true);
                s.h_up += dh;
                specs.push_back(s);
            }
        }
        starts.push_back(specs.size());
        const auto eng = runProbes("flap_open_" + continuity, continuity, specs, false);
        if (continuity == "EXPLICIT") {
            expectParity(runProbes("flap_open_" + continuity, continuity, specs, true), eng);
        }
        for (std::size_t g = 0; g + 1 < starts.size(); ++g) {
            EXPECT_GT(eng[starts[g]].q, 0.0) << shapes()[g].name << " " << continuity;
            for (std::size_t i = starts[g] + 1; i < starts[g + 1]; ++i) {
                EXPECT_GT(eng[i].q, eng[i - 1].q) << shapes()[g].name << " " << continuity
                                                  << " dh=" << specs[i].h_up - specs[i].h_down;
            }
        }
    }
}

TEST(SurchargedWeirCrownTransition, FlapGateDqdhIsTheSlopeOfTheConvergedLaw) {
    // Drowned gates. At small head differences the loss rises with flow, and the law's slope at
    // the reduced head is up to 2.7 times the true one, so the loss is differentiated with the
    // flow. Past v = 2 sqrt(depth) / 1.15 the loss falls again and the law's slope is stored as it
    // is, up to 7 % low.
    const double step = 1e-4;
    const std::vector<std::pair<double, double>> cases = {
        {0.01, 1e-4}, {0.04, 1e-4}, {0.08, 1e-4}, {0.3, 0.08}, {0.5, 0.08}};
    std::vector<WeirProbe> specs;
    for (const auto& sh : shapes()) {
        for (const auto& [x, tolerance] : cases) {
            for (double d1 : {-2 * step, -step, 0.0, step, 2 * step}) {
                WeirProbe s = shapeProbe(sh, 1.6, 1.6, true);
                s.h_up += x * 2.0 * sh.setting + d1;
                specs.push_back(s);
            }
        }
    }
    const auto res = runProbes("flap_fd", "EXPLICIT", specs, false);
    std::size_t b = 0;
    for (const auto& sh : shapes()) {
        for (const auto& [x, tolerance] : cases) {
            const auto* r = &res[b];
            const double fd =
                (8.0 * (r[3].q - r[1].q) - (r[4].q - r[0].q)) / (6.0 * (r[3].h_up - r[1].h_up));
            EXPECT_NEAR(r[2].dqdh, fd, tolerance * fd) << sh.name << " dh/opening=" << x;
            b += 5;
        }
    }
}

TEST(SurchargedWeirCrownTransition, ReverseFlow) {
    const double eps = 1e-5;
    std::vector<WeirProbe> specs;
    // 0..1: transverse, forward and reverse.
    for (bool reverse : {false, true}) {
        WeirProbe s;
        s.reverse = reverse;
        s.h_up = 2.2;
        s.h_down = 1.0;
        specs.push_back(s);
    }
    // 2..5: reversed side-flow weir either side of the crown, free and submerged. Its weir
    // equation is the transverse one but cSurcharge comes from the side-flow one, a free-flow
    // step that predates this blend; the blend must leave exactly that step when submerged.
    for (double h2 : {0.0, 1.0}) {
        for (double h1 : {2.0 - eps, 2.0 + eps}) {
            WeirProbe s;
            s.type = "SIDEFLOW";
            s.reverse = true;
            s.h_up = h1;
            s.h_down = h2;
            specs.push_back(s);
        }
    }
    // 6..7: reversed side-flow weir in the band, tailwater just below and above the crest.
    for (double h2 : {0.0, 1e-6}) {
        WeirProbe s;
        s.type = "SIDEFLOW";
        s.reverse = true;
        s.h_up = 2.2;
        s.h_down = h2;
        specs.push_back(s);
    }
    // 8..9: reversed side-flow weir across exact band top (2.5 ft).
    // 8..10: reversed side-flow weir at and around exact band top (2.5 ft).
    for (double h1 : {2.5 - eps, 2.5, 2.5 + eps}) {
        WeirProbe s;
        s.type = "SIDEFLOW";
        s.reverse = true;
        s.h_up = h1;
        s.h_down = 1.0;
        specs.push_back(s);
    }
    // 11..22: reverse V-NOTCH and TRAPEZOIDAL at and around crown (2.0) and band top (2.5).
    for (const auto& wt : std::vector<std::tuple<std::string, std::string, double, double>>{
             {"V-NOTCH", "TRIANGULAR 2.0 4.0 0 0", 2.5, 0.0},
             {"TRAPEZOIDAL", "TRAPEZOIDAL 2.0 3.0 1.0 1.0", 3.33, 2.5}}) {
        for (double h1 : {2.0 - eps, 2.0, 2.0 + eps, 2.5 - eps, 2.5, 2.5 + eps}) {
            WeirProbe s;
            s.type = std::get<0>(wt);
            s.xsect = std::get<1>(wt);
            s.cd = std::get<2>(wt);
            s.cd2 = std::get<3>(wt);
            s.reverse = true;
            s.h_up = h1;
            s.h_down = 1.5;
            specs.push_back(s);
        }
    }
    // 23: nontrivial partial V-NOTCH flap parity (Audit 72 N1: (y*y)*s operation order).
    {
        WeirProbe s;
        s.type = "V-NOTCH";
        s.xsect = "TRIANGULAR 2.03 5.722831 0 0";
        s.cd = 1.775;
        s.cd2 = 0.84;
        s.setting = 0.7743;
        s.flap = true;
        s.h_up = 2.1114;
        s.h_down = 1.387121939;
        specs.push_back(s);
    }
    const auto leg = runProbes("reverse", "EXPLICIT", specs, true);
    const auto eng = runProbes("reverse", "EXPLICIT", specs, false);
    expectParity(leg, eng);

    EXPECT_NEAR(eng[1].q, -eng[0].q, 1e-9 * eng[0].q);
    const double step_free = eng[3].q / eng[2].q;
    const double step_sub = eng[5].q / eng[4].q;
    EXPECT_NEAR(step_sub, step_free, 1e-4 * std::fabs(step_free));
    EXPECT_NEAR(eng[7].q, eng[6].q, 1e-6 * std::fabs(eng[6].q));
    EXPECT_NEAR(eng[9].q, eng[8].q, 1e-4 * std::fabs(eng[8].q));
    EXPECT_NEAR(eng[10].q, eng[9].q, 1e-4 * std::fabs(eng[9].q));
    for (std::size_t base_idx : {std::size_t{11}, std::size_t{17}}) {
        EXPECT_NEAR(eng[base_idx + 1].q, eng[base_idx].q, 1e-3 * std::fabs(eng[base_idx].q));
        EXPECT_NEAR(eng[base_idx + 2].q, eng[base_idx + 1].q,
                    1e-3 * std::fabs(eng[base_idx + 1].q));
        EXPECT_NEAR(eng[base_idx + 4].q, eng[base_idx + 3].q,
                    1e-3 * std::fabs(eng[base_idx + 3].q));
        EXPECT_NEAR(eng[base_idx + 5].q, eng[base_idx + 4].q,
                    1e-3 * std::fabs(eng[base_idx + 4].q));
    }
    // Bit-exact (0-ULP) v6/legacy match on the nontrivial partial triangular flap probe.
    EXPECT_EQ(eng[23].q, leg[23].q);
}

TEST(SurchargedWeirCrownTransition, SemiImplicitSmallOpeningStaysContinuous) {
    // Openings under 2 * SI_SMOOTH_HEAD: the ramp spans at most half the opening, so the law is
    // continuous as the tailwater passes the midpoint and rises with head across the crown.
    for (const double Y : {0.08, 0.005}) {
        const std::string xsect = "RECT_OPEN " + std::to_string(Y) + " 1.0 0 0";
        std::vector<WeirProbe> specs;
        auto add = [&](double x, double r) {
            WeirProbe s;
            s.xsect = xsect;
            s.h_up = x * Y;
            s.h_down = r * Y;
            specs.push_back(s);
        };
        const std::vector<double> xs = {0.999999, 1.000001, 1.05,     1.1,
                                        1.15,     1.2,      1.249999, 1.250001};
        const std::vector<double> rs = {0.3, 0.5, 0.55, 0.97};
        for (double r : rs) {
            for (double x : xs) {
                add(x, r);
            }
        }
        const std::size_t sweep = specs.size();
        add(2.0, 0.49999);
        add(2.0, 0.50001);
        // Midpoint switch close to crown (x = 1.05, inside the old 0.05 ft ramp for Y = 0.08).
        add(1.05, 0.49999);
        add(1.05, 0.50001);
        // Ramp-threshold continuity at h1 - h2 = d = min(0.05, Y/2) (outside the blend band).
        const double d_ramp = std::min(0.05, 0.5 * Y);
        const double h2_ramp = 1.3 * Y;
        {
            WeirProbe s_lo;
            s_lo.xsect = xsect;
            s_lo.h_up = h2_ramp + d_ramp * 0.9999;
            s_lo.h_down = h2_ramp;
            specs.push_back(s_lo);
            WeirProbe s_hi = s_lo;
            s_hi.h_up = h2_ramp + d_ramp * 1.0001;
            specs.push_back(s_hi);
        }
        const auto si = runProbes("small_" + std::to_string(Y), "SEMI_IMPLICIT", specs, false);

        for (std::size_t g = 0; g < rs.size(); ++g) {
            const std::size_t b = g * xs.size();
            EXPECT_LT(std::fabs(si[b + 1].q - si[b].q) / si[b].q, 1e-3)
                << "crown jump, Y=" << Y << " r=" << rs[g];
            for (std::size_t i = 1; i < xs.size(); ++i) {
                EXPECT_GE(si[b + i].q, si[b + i - 1].q)
                    << "flow falls, Y=" << Y << " r=" << rs[g] << " x=" << xs[i];
            }
        }
        EXPECT_LT(std::fabs(si[sweep + 1].q - si[sweep].q) / si[sweep].q, 1e-3)
            << "midpoint switch jump at 2Y, Y=" << Y;
        EXPECT_LT(std::fabs(si[sweep + 3].q - si[sweep + 2].q) / si[sweep + 2].q, 1e-3)
            << "midpoint switch jump at 1.05Y, Y=" << Y;
        EXPECT_LT(std::fabs(si[sweep + 5].q - si[sweep + 4].q) / si[sweep + 4].q, 1e-3)
            << "ramp-threshold jump, Y=" << Y;
        // Slope drops by a factor of 2 across the ramp switch (C/sqrt(d) -> C/(2*sqrt(d))).
        EXPECT_NEAR(si[sweep + 4].dqdh / si[sweep + 5].dqdh, 2.0, 1e-2)
            << "ramp-threshold slope ratio, Y=" << Y;
    }
}

/// The surcharging-weir deck of R. Dickinson's check on issue #248 (SI): a 0.4 m x 1.0 m
/// transverse weir, 0.5 m above the invert, between a slowly filling storage and a storage
/// held `tw` m above the crest; 1 s steps for 12 h.
std::string chatterDeck(const std::string& continuity, double tw) {
    std::ostringstream f;
    f << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2026\n"
      << "END_DATE 01/01/2026\nEND_TIME 12:00:00\nREPORT_STEP 00:01:00\nROUTING_STEP 1\n"
      << "VARIABLE_STEP 0\nTHREADS 1\n";
    if (continuity != "EXPLICIT") {
        f << "NODE_CONTINUITY " << continuity << "\n";
    }
    f << "[STORAGE]\nUP 10 4 0.0 FUNCTIONAL 0 0 400 0 0\n"
      << "DN 10 4 " << 0.5 + tw << " FUNCTIONAL 0 0 5000 0 0\n"
      << "[OUTFALLS]\nOUT 10 FIXED " << 10.5 + tw << " NO\n"
      << "[WEIRS]\nR1 UP DN TRANSVERSE 0.5 1.84 NO 0 0 YES\n"
      << "[CONDUITS]\nC2 DN OUT 50 0.013 0 0 0 0\n"
      << "[XSECTIONS]\nR1 RECT_OPEN 0.4 1.0 0 0\nC2 CIRCULAR 1.5 0 0 0 1\n"
      << "[INFLOWS]\nUP FLOW RAMP FLOW 1.0 1.0\n"
      << "[TIMESERIES]\nRAMP 0:00 0.0\nRAMP 12:00 1.2\n"
      << "[REPORT]\nINPUT NO\n";
    return f.str();
}

struct Chatter {
    int crossings = 0; // times the upstream level crossed the crown
    int near = 0;      // steps (seconds) within 2 mm of the crown
    int drops = 0;     // forward-flow steps where the head rose and the flow fell
};

Chatter chatter(const Trace& t) {
    const double crown = 0.9; // m above the node invert
    Chatter c;
    for (std::size_t i = 0; i < t.y.size(); ++i) {
        if (std::fabs(t.y[i] - crown) < 0.002) {
            ++c.near;
        }
        if (i > 0 && (t.y[i - 1] < crown) != (t.y[i] < crown)) {
            ++c.crossings;
        }
    }
    for (std::size_t i = 1; i < t.y.size(); ++i) {
        // The deck opens with the downstream storage draining back through the weir; skip it.
        if (t.y[i - 1] > t.y2[i - 1] && t.y[i] > t.y[i - 1] + 1e-12 &&
            t.q[i] < t.q[i - 1] - 1e-12) {
            ++c.drops;
        }
    }
    return c;
}

TEST(SurchargedWeirCrownTransition, DickinsonChatterDeckCrossesTheCrownOnce) {
    for (const std::string continuity : {"EXPLICIT", "SEMI_IMPLICIT"}) {
        for (const double tw : {0.15, -0.3}) {
            const std::string text = chatterDeck(continuity, tw);
            const std::string name =
                "chatter_" + continuity + (tw > 0.0 ? "_submerged" : "_control");
            const Trace eng = runTrace(name, text, false, "UP", "DN", "R1");
            const Chatter c = chatter(eng);
            std::cout << "[ CHATTER  ] v6 " << continuity << " tw=" << tw
                      << " crossings=" << c.crossings << " seconds_within_2mm=" << c.near
                      << " forward_flow_falls_with_rising_head=" << c.drops << std::endl;
            EXPECT_EQ(c.crossings, 1) << name;
            EXPECT_EQ(c.drops, 0) << name;

            if (continuity == "EXPLICIT") {
                const Trace leg = runTrace(name, text, true, "UP", "DN", "R1");
                const Chatter l = chatter(leg);
                std::cout << "[ CHATTER  ] legacy " << continuity << " tw=" << tw
                          << " crossings=" << l.crossings << " seconds_within_2mm=" << l.near
                          << " forward_flow_falls_with_rising_head=" << l.drops << std::endl;
                EXPECT_EQ(l.crossings, 1) << name;
                EXPECT_EQ(l.near, c.near) << name;
                ASSERT_LE(leg.y.size(), eng.y.size());
                for (std::size_t i = 0; i < leg.y.size(); ++i) {
                    ASSERT_NEAR(eng.y[i], leg.y[i], 1e-9) << "depth parity, step " << i;
                    ASSERT_NEAR(eng.q[i], leg.q[i], 1e-9) << "flow parity, step " << i;
                }
            }
        }
    }
}

} // namespace

/**
 * @file test_polygon_checkpoint.cpp
 * @brief The hydraulic checkpoint's model fingerprint covers a link's compiled boundary, so a
 *        checkpoint is refused by a model whose boundary differs and restores identically into one
 *        whose boundary is the same, whether it came from the deck or from a section installed
 *        through the API before the run.
 *
 * The fingerprint named every LINK_MODEL field (full depth, area, width, the raw Geom1-4, the curve
 * name) but not the boundary chain a compiled section is built from, so two models whose chains
 * differed while those scalars agreed exchanged checkpoints. Writes under
 * tests/output/polygon_checkpoint.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_links.h>

#include "core/SWMMEngine.hpp"
#include "core/SimulationContext.hpp"

namespace fs = std::filesystem;
using openswmm::SWMMEngine;

namespace {

constexpr double kPi = 3.14159265358979323846;

fs::path outDir() {
    const fs::path dir = fs::path(OPENSWMM_FV_TEST_OUT_DIR) / "polygon_checkpoint";
    fs::create_directories(dir);
    return dir;
}

/// C0 is the POLYGON PCIRC (a four-arc 4 ft circle), C1 a plain 4 ft circle; DYNWAVE, two hours.
fs::path writeDeck(const std::string& name) {
    const fs::path path = outDir() / (name + ".inp");
    std::ofstream os(path);
    os.precision(17);
    const double b = std::tan(kPi / 8.0);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         DYNWAVE\n"
          "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             02:00:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         5\n\n"
          "[JUNCTIONS]\nJ0  40.0  12.0  0  0  0\nJ1  39.6  12.0  0  0  0\n\n"
          "[OUTFALLS]\nO1  39.2  FREE  NO\n\n"
          "[CONDUITS]\n"
          "C0  J0  J1  200.0  0.013  0  0  0\n"
          "C1  J1  O1  200.0  0.013  0  0  0\n\n"
          "[XSECTIONS]\nC0  POLYGON   1.0  0  0  0  1  PCIRC\nC1  CIRCULAR  4.0  0  0  0  1\n\n"
          "[CURVES]\nPCIRC  XPOLYGON  2  0  "
       << b << "\nPCIRC  0  2  " << b << "\nPCIRC  -2  0  " << b << "\nPCIRC  0  -2  " << b
       << "\n\n[INFLOWS]\nJ0  FLOW  \"\"  FLOW  1.0  1.0  5.0\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    return path;
}

struct Session {
    SWMMEngine e;
    bool started = false;

    ~Session() {
        if (started)
            e.end();
        e.close();
    }
    SWMM_Engine handle() { return static_cast<SWMM_Engine>(&e); }

    void open(const std::string& tag) {
        const fs::path inp = writeDeck(tag);
        const fs::path rpt = outDir() / (tag + ".rpt");
        ASSERT_EQ(e.open(inp.string().c_str(), rpt.string().c_str(), nullptr), 0)
            << e.context().error_message;
    }
    /// A closed 2 x 4 ft box on C0 through the API, before the run: part of the model then.
    void installBox() {
        const double x[4] = {-1.0, 1.0, 1.0, -1.0}, y[4] = {0.0, 0.0, 4.0, 4.0};
        double displaced = 0.0;
        ASSERT_EQ(swmm_link_set_section_boundary(handle(), 0, x, y, nullptr, 4, 0, 0, &displaced),
                  SWMM_OK);
    }
    void start() {
        ASSERT_EQ(e.initialize(), 0) << e.context().error_message;
        ASSERT_EQ(e.start(0), 0) << e.context().error_message;
        started = true;
        ASSERT_EQ(e.enableCheckpointing(), "");
    }
    void step(int n) {
        for (int k = 0; k < n; ++k) {
            double t = 0.0;
            ASSERT_EQ(e.step(&t), SWMM_OK);
        }
    }
    std::vector<double> hydraulics() const {
        const auto& c = e.context();
        std::vector<double> v = {c.current_time};
        v.insert(v.end(), c.links.flow.begin(), c.links.flow.end());
        v.insert(v.end(), c.links.depth.begin(), c.links.depth.end());
        v.insert(v.end(), c.nodes.depth.begin(), c.nodes.depth.end());
        return v;
    }
};

} // namespace

TEST(PolygonCheckpoint, AModelWhoseCompiledBoundaryDiffersIsRefused) {
    Session a, b;
    a.open("fingerprint_a");
    a.start();
    a.step(6);
    const fs::path path = outDir() / "fingerprint.bin";
    ASSERT_EQ(a.e.saveCheckpoint(path.string()), "");

    // A fresh session of the same deck with one vertex of C0's chain moved and nothing else:
    // every scalar the fingerprint already names (full depth, area, width, Geom1-4, the curve
    // name) is untouched.
    b.open("fingerprint_b");
    b.start();
    auto& ctx = b.e.context();
    const int ci = ctx.links.xsect_cheb_idx[0];
    ASSERT_GE(ci, 0);
    auto& chain = ctx.cheb_boundaries[static_cast<std::size_t>(ci)];
    ASSERT_FALSE(chain.empty());
    chain[0].x0 += 1.0e-3;
    const std::string refused = b.e.loadCheckpoint(path.string());
    EXPECT_NE(refused, "") << "a checkpoint of another boundary was accepted";
    EXPECT_NE(refused.find("model"), std::string::npos) << refused;
}

TEST(PolygonCheckpoint, TheSameDeckRestoresAndContinuesIdentically) {
    Session a, b;
    a.open("deck_a");
    a.start();
    a.step(12);
    const fs::path path = outDir() / "deck.bin";
    ASSERT_EQ(a.e.saveCheckpoint(path.string()), "");

    b.open("deck_b");
    b.start();
    ASSERT_EQ(b.e.loadCheckpoint(path.string()), "");
    EXPECT_EQ(a.hydraulics(), b.hydraulics());
    for (int k = 0; k < 24; ++k) {
        a.step(1);
        b.step(1);
        ASSERT_EQ(a.hydraulics(), b.hydraulics()) << "step " << k;
    }
}

TEST(PolygonCheckpoint, ASectionInstalledBeforeTheRunRestoresIntoTheSameChangeOnly) {
    Session a, b, c;
    a.open("api_a");
    a.installBox();
    a.start();
    a.step(12);
    const fs::path path = outDir() / "api.bin";
    ASSERT_EQ(a.e.saveCheckpoint(path.string()), "");

    // The same change on a fresh session: taken, and the two continue as one.
    b.open("api_b");
    b.installBox();
    b.start();
    ASSERT_EQ(b.e.loadCheckpoint(path.string()), "");
    EXPECT_EQ(a.hydraulics(), b.hydraulics());
    for (int k = 0; k < 24; ++k) {
        a.step(1);
        b.step(1);
        ASSERT_EQ(a.hydraulics(), b.hydraulics()) << "step " << k;
    }

    // The deck alone (C0 still the circle): refused.
    c.open("api_c");
    c.start();
    const std::string refused = c.e.loadCheckpoint(path.string());
    EXPECT_NE(refused, "");
    EXPECT_NE(refused.find("model"), std::string::npos) << refused;
}

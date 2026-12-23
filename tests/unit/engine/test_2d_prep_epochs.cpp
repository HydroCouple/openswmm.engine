// SPDX-License-Identifier: Apache-2.0
// P4 prep epochs (2026-12-15): every writer of the four held forcing arrays (rainfall,
// coupling_flux, evap_rate, infil_rate) and of the edge conveyance factors bumps the matching
// change epoch after it writes, so a device backend resolves a column only when its epoch moved.
// These gates run the CPU marcher on small decks and check the contract the WebGPU host relies
// on: an array that changed between two steps has an epoch that moved, an array no writer
// touches keeps its epoch, and the conveyance API bumps exactly once per call.
//
// Outputs (decks, reports, per-step epoch tables) land in ./prep_epochs_out/ (working dir is
// tests/unit/engine/data) for review.
#include <gtest/gtest.h>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_forcing.h>
#include "2d/SurfaceRouter2D.hpp"
#include "2d/data/MeshData.hpp"
#include "2d/data/SurfaceStateData.hpp"
#include "core/SWMMEngine.hpp"

namespace fs = std::filesystem;

namespace {
// A flat 10 m × 10 m patch of two triangles beside junction J1 → C1 → free outfall O1, under a
// gage storm of 40 mm/h for the first ten minutes (RAINFALL_MODE SYSTEM maps the gage to every
// cell). Nothing couples the patch to the network: on the CPU marcher coupling_flux carries
// only the forcing API's and the roof cells' rates. `infil` gives the cells a Horton soil.
std::string deck(bool infil) {
    std::string s = "[OPTIONS]\n"
                    "FLOW_UNITS           CMS\n"
                    "FLOW_ROUTING         DYNWAVE\n"
                    "START_DATE           01/01/2026\n"
                    "START_TIME           00:00:00\n"
                    "END_DATE             01/01/2026\n"
                    "END_TIME             00:30:00\n"
                    "REPORT_STEP          00:01:00\n"
                    "WET_STEP             00:01:00\n"
                    "DRY_STEP             00:01:00\n"
                    "ROUTING_STEP         6\n"
                    "ALLOW_PONDING        NO\n"
                    "\n[EVAPORATION]\nCONSTANT             0.0\n"
                    "\n[RAINGAGES]\nRG1     INTENSITY 0:05      1.0   TIMESERIES   RAIN_TS\n"
                    "\n[TIMESERIES]\n"
                    "RAIN_TS     01/01/2026   00:00  40.0\n"
                    "RAIN_TS                  00:10  40.0\n"
                    "RAIN_TS                  00:15  0.0\n"
                    "RAIN_TS                  00:30  0.0\n"
                    "\n[JUNCTIONS]\nJ1      0.0   1.0       0          0         0\n"
                    "\n[OUTFALLS]\nO1     -0.5    FREE  NO\n"
                    "\n[CONDUITS]\nC1      J1    O1  30.0    0.013      0         0          0\n"
                    "\n[XSECTIONS]\nC1      CIRCULAR  0.3    0      0      0      1\n"
                    "\n[2D_OPTIONS]\n"
                    "MAX_TIMESTEP     30\n"
                    "DRY_DEPTH        0.002\n"
                    "RAINFALL_MODE    SYSTEM\n"
                    "REPORT_2D        NO\n";
    if (infil)
        s += "INFIL_STEP       00:01:00\n";
    s += "\n[2D_VERTICES]\n"
         " 0.0    0.0   1.0\n"
         "10.0    0.0   1.0\n"
         "10.0   10.0   1.0\n"
         " 0.0   10.0   1.0\n"
         "\n[2D_TRIANGLES]\n";
    s += infil ? "0     1   2   0.03   0.0   LAWN\n0     2   3   0.03   0.0   LAWN\n"
               : "0     1   2   0.03\n0     2   3   0.03\n";
    if (infil)
        s += "\n[2D_INFILTRATION_DEFAULTS]\n"
             "LAWN     HORTON     76.2  12.7  4.14  7.0  0    LOST\n";
    return s;
}

struct Snapshot {
    std::uint64_t epoch[5] = {}; // rain, coupling, evap, infil, conveyance
    std::vector<double> values[5];
};

const char* const kName[5] = {"rainfall", "coupling_flux", "evap_rate", "infil_rate",
                              "edge_conveyance"};

Snapshot snapshot(SWMM_Engine eng) {
    auto& router = reinterpret_cast<openswmm::SWMMEngine*>(eng)->surfaceRouter2D();
    const auto& st = router.state();
    const auto& m = router.mesh();
    Snapshot s;
    s.epoch[0] = st.rain_epoch;
    s.epoch[1] = st.coupling_epoch;
    s.epoch[2] = st.evap_epoch;
    s.epoch[3] = st.infil_epoch;
    s.epoch[4] = m.edge_conveyance_epoch;
    s.values[0] = st.rainfall;
    s.values[1] = st.coupling_flux;
    s.values[2] = st.evap_rate;
    s.values[3] = st.infil_rate;
    s.values[4] = m.edge_conveyance;
    return s;
}

enum class Probe { None, Conveyance, CouplingForce }; // an API call after the tenth step

struct Trial {
    bool ok = false;
    std::vector<Snapshot> steps; // after start, then after every step
    int violations[5] = {};      // array changed while its epoch stood still
    bool changed[5] = {};        // array changed at some step
    bool moved[5] = {};          // epoch moved at some step
    // Probe::Conveyance: epoch deltas of the set and the reset call, and the reset's factors.
    std::uint64_t set_delta = 0, reset_delta = 0;
    bool reset_all_ones = false;
};

Trial runDeck(const fs::path& dir, const std::string& tag, bool infil, Probe probe) {
    Trial r;
    fs::create_directories(dir);
    const fs::path inp = dir / (tag + ".inp"), rpt = dir / (tag + ".rpt"),
                   out = dir / (tag + ".out");
    std::ofstream(inp) << deck(infil);
    SWMM_Engine eng = swmm_engine_create();
    if (swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                         nullptr) != SWMM_OK ||
        swmm_engine_initialize(eng) != SWMM_OK) {
        swmm_engine_close(eng);
        swmm_engine_destroy(eng);
        return r;
    }
    int active = 0;
    swmm_2d_is_active(eng, &active);
    if (!active || swmm_engine_start(eng, 1) != SWMM_OK) {
        swmm_engine_close(eng);
        swmm_engine_destroy(eng);
        return r;
    }
    r.steps.push_back(snapshot(eng));
    std::ofstream table(dir / (tag + "_epochs.csv"));
    table << "step,rain,coupling,evap,infil,conveyance\n";
    double elapsed = 0.0;
    int step = 0;
    while (true) {
        if (swmm_engine_step(eng, &elapsed) != SWMM_OK || elapsed <= 0.0)
            break;
        ++step;
        if (step == 10 && probe == Probe::Conveyance) {
            const std::uint64_t before = snapshot(eng).epoch[4];
            if (swmm_2d_set_edge_conveyance(eng, 0, 0, 0.5) != SWMM_OK)
                break;
            const std::uint64_t after_set = snapshot(eng).epoch[4];
            if (swmm_2d_reset_edge_conveyance(eng) != SWMM_OK)
                break;
            const Snapshot after_reset = snapshot(eng);
            r.set_delta = after_set - before;
            r.reset_delta = after_reset.epoch[4] - after_set;
            r.reset_all_ones = true;
            for (double v : after_reset.values[4])
                r.reset_all_ones = r.reset_all_ones && v == 1.0;
        }
        if (step == 10 && probe == Probe::CouplingForce &&
            swmm_2d_force_coupling_flux(eng, 0, 5e-4, SWMM_FORCING_OVERRIDE,
                                        SWMM_FORCING_PERSIST) != SWMM_OK)
            break;
        const Snapshot now = snapshot(eng);
        const Snapshot& prev = r.steps.back();
        for (int k = 0; k < 5; ++k) {
            const bool changed = now.values[k] != prev.values[k];
            const bool moved = now.epoch[k] != prev.epoch[k];
            r.changed[k] = r.changed[k] || changed;
            r.moved[k] = r.moved[k] || moved;
            if (changed && !moved)
                ++r.violations[k];
        }
        table << step;
        for (int k = 0; k < 5; ++k)
            table << ',' << now.epoch[k];
        table << '\n';
        r.steps.push_back(now);
    }
    swmm_engine_end(eng);
    swmm_engine_report(eng);
    swmm_engine_close(eng);
    swmm_engine_destroy(eng);
    r.ok = step > 10;
    return r;
}
} // namespace

class PrepEpochs2DTest : public ::testing::Test {
protected:
    fs::path dir_ = "prep_epochs_out";
};

// Gage rain on a patch with no soil and no coupling: the forcing refresh rewrites the rain and
// evaporation arrays (both epochs move, the rain changes when the storm stops); nothing writes
// the coupling, infiltration or conveyance arrays and their epochs stand still.
TEST_F(PrepEpochs2DTest, GageRainMovesOnlyRainAndEvaporation) {
    const Trial r = runDeck(dir_, "gage_rain", false, Probe::None);
    ASSERT_TRUE(r.ok);
    for (int k = 0; k < 5; ++k)
        EXPECT_EQ(r.violations[k], 0) << kName[k] << " changed under an unmoved epoch";
    EXPECT_TRUE(r.changed[0]) << "the gage rain never reached the array";
    EXPECT_TRUE(r.moved[0]);
    EXPECT_TRUE(r.moved[2]);
    for (int k : {1, 3, 4}) {
        EXPECT_FALSE(r.changed[k]) << kName[k] << " changed on an uncoupled patch without soil";
        EXPECT_EQ(r.steps.front().epoch[k], r.steps.back().epoch[k])
            << kName[k] << " epoch moved on an uncoupled patch without soil";
    }
}

// A Horton soil under the rain: the infiltration kernels publish a rate every INFIL_STEP and
// bump the infiltration epoch with it; the coupling epoch still stands still.
TEST_F(PrepEpochs2DTest, InfiltrationPublishesWithItsEpoch) {
    const Trial r = runDeck(dir_, "gage_rain_infil", true, Probe::None);
    ASSERT_TRUE(r.ok);
    for (int k = 0; k < 5; ++k)
        EXPECT_EQ(r.violations[k], 0) << kName[k] << " changed under an unmoved epoch";
    EXPECT_TRUE(r.changed[3]) << "no infiltration rate was ever published";
    EXPECT_TRUE(r.moved[3]);
    EXPECT_FALSE(r.changed[1]);
    EXPECT_EQ(r.steps.front().epoch[1], r.steps.back().epoch[1]);
}

// The forcing API writes a coupling rate on one cell after the tenth step: the coupling epoch
// stands still until then and moves with the batch-start restore and the forced pass after.
TEST_F(PrepEpochs2DTest, ForcedCouplingMovesTheCouplingEpoch) {
    const Trial r = runDeck(dir_, "forced_coupling", false, Probe::CouplingForce);
    ASSERT_TRUE(r.ok);
    for (int k = 0; k < 5; ++k)
        EXPECT_EQ(r.violations[k], 0) << kName[k] << " changed under an unmoved epoch";
    EXPECT_EQ(r.steps[9].epoch[1], r.steps[0].epoch[1]) << "coupling epoch moved before the force";
    EXPECT_TRUE(r.changed[1]) << "the forced coupling rate never reached the array";
    EXPECT_TRUE(r.moved[1]);
    EXPECT_FALSE(r.changed[3]);
}

// The runtime conveyance API: one set call and one reset call each bump the mesh epoch exactly
// once, and the reset restores the unrestricted factors.
TEST_F(PrepEpochs2DTest, ConveyanceApiBumpsOncePerCall) {
    const Trial r = runDeck(dir_, "conveyance_api", false, Probe::Conveyance);
    ASSERT_TRUE(r.ok);
    EXPECT_EQ(r.set_delta, 1u);
    EXPECT_EQ(r.reset_delta, 1u);
    EXPECT_TRUE(r.reset_all_ones);
    EXPECT_EQ(r.violations[4], 0);
    EXPECT_EQ(r.steps.back().epoch[4], r.steps.front().epoch[4] + 2);
}

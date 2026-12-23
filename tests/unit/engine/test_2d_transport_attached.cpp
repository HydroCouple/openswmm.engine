// SPDX-License-Identifier: Apache-2.0
//
// Copyright 2026 Caleb Buahin
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/**
 * @file      test_2d_transport_attached.cpp
 * @brief     Hydraulic variables, attached (WALL) species and particle rules on the mesh.
 *
 * @details Two parts. The hydraulic variables: pipe expressions on a cell read its depth, speed,
 *          shear velocity, Reynolds number and friction factor in project units, current at every
 *          reaction stage and not only on the statistics cadence, and `Q` is refused by name.
 *          The attached species: a WALL species is a density on the cell's plan area that only
 *          the reaction stage changes, so an exchange written with AV conserves mass between the
 *          water and the bed, flow cannot move it, and a dry cell keeps it. The particle rules of
 *          [REACTION_PARTICLES] are the exception: infiltrating water and a cell that goes dry
 *          leave a particle species on the bed instead of taking it away or holding it. They run on
 *          the CPU marcher and, where the build has it, the Kokkos OpenMP plugin.
 *
 *          Decks and engine files are written to tests/output/mesh_attached for review.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <numeric>
#include <sstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_coupling.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_hotstart.h>
#include <openswmm/engine/openswmm_nodes.h>

#include "2d/SurfaceRouter2D.hpp"
#include "core/SWMMEngine.hpp"
#include "platform_test_support.hpp"
#include "transport/TransportPolicy.hpp"

namespace fs = std::filesystem;

namespace {

const fs::path kOutDir = fs::path(OPENSWMM_MESH_ATTACHED_TEST_OUT_DIR) / "mesh_attached";
constexpr double kFt = 0.3048; // m, written out so the test does not share the engine's constant

/// A rectangular grid of squares split into triangles, both diagonals alternating by column.
struct Grid {
    int nx = 4, ny = 4;
    double dx = 5.0;
    double n = 0.03;
    std::function<double(double, double)> bed = [](double, double) { return 0.0; };
    std::function<double(double, double)> depth = [](double, double) { return 0.5; }; ///< centroid
    std::string options_2d;                                                           ///< rows
    std::string end_time = "00:10:00";
    std::string sections;   ///< further sections of the deck
    std::string after_mesh; ///< rows that name vertices or cells already read
};

std::string gridDeck(const Grid& g) {
    std::ostringstream d;
    d.precision(17);
    d << "[OPTIONS]\nFLOW_UNITS CMS\nINFILTRATION HORTON\nFLOW_ROUTING DYNWAVE\n"
         "START_DATE 01/01/2026\nSTART_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME "
      << g.end_time
      << "\nREPORT_STEP 00:01:00\nWET_STEP 00:01:00\nDRY_STEP 00:01:00\nROUTING_STEP 1\n"
         "THREADS 1\nWATER_AGE YES\n\n"
         "[JUNCTIONS]\nJ1 -10 5 0 0 0\n\n[OUTFALLS]\nO1 -10.5 FREE NO\n\n"
         "[CONDUITS]\nC1 J1 O1 100 0.013 0 0 0\n\n[XSECTIONS]\nC1 CIRCULAR 0.5 0 0 0 1\n\n"
      << g.sections << "\n[2D_OPTIONS]\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nREPORT_2D NO\n"
      << "DRY_DEPTH 0.001\n"
      << g.options_2d << "\n[2D_VERTICES]\n;; UNITS: SI (m)\n";
    for (int j = 0; j <= g.ny; ++j)
        for (int i = 0; i <= g.nx; ++i)
            d << i * g.dx << " " << j * g.dx << " " << g.bed(i * g.dx, j * g.dx) << "\n";
    d << "\n[2D_TRIANGLES]\n";
    const auto tri = [&](int a, int b, int c) {
        const int w = g.nx + 1;
        const double cx = g.dx * (a % w + b % w + c % w) / 3.0;
        const double cy = g.dx * (a / w + b / w + c / w) / 3.0;
        d << a << " " << b << " " << c << " " << g.n << " " << g.depth(cx, cy) << "\n";
    };
    for (int j = 0; j < g.ny; ++j)
        for (int i = 0; i < g.nx; ++i) {
            const int sw = j * (g.nx + 1) + i, se = sw + 1, nw = sw + g.nx + 1, ne = nw + 1;
            if (i % 2 == 0) {
                tri(sw, se, ne);
                tri(sw, ne, nw);
            } else {
                tri(sw, se, nw);
                tri(se, ne, nw);
            }
        }
    d << "\n" << g.after_mesh << "[REPORT]\nINPUT NO\n";
    return d.str();
}

/// An opened deck; destroyed with the object.
struct Model {
    SWMM_Engine e = nullptr;
    openswmm::SWMMEngine* eng = nullptr;
    std::string error; ///< set when the engine did not start
    bool started = false;

    Model(const std::string& tag, const std::string& deck, const std::string& hotstart = "") {
        fs::create_directories(kOutDir);
        const auto file = [&](const char* ext) { return (kOutDir / (tag + ext)).string(); };
        std::ofstream(file(".inp"), std::ios::trunc) << deck;
        e = swmm_engine_create();
        eng = static_cast<openswmm::SWMMEngine*>(e);
        bool ok = swmm_engine_open(e, file(".inp").c_str(), file(".rpt").c_str(),
                                   file(".out").c_str(), nullptr) == SWMM_OK &&
                  swmm_engine_initialize(e) == SWMM_OK;
        if (ok && !hotstart.empty()) {
            SWMM_HotStart hs = nullptr;
            ok = swmm_hotstart_open(hotstart.c_str(), &hs) == SWMM_OK &&
                 swmm_hotstart_apply(e, hs) == SWMM_OK;
            if (hs)
                swmm_hotstart_close(hs);
        }
        started = ok && swmm_engine_start(e, 0) == SWMM_OK;
        if (!started)
            error = std::string(swmm_get_last_error_msg(e)) + " " + eng->context().error_message;
    }
    ~Model() {
        if (started)
            swmm_engine_end(e);
        swmm_engine_close(e);
        swmm_engine_destroy(e);
    }
    Model(const Model&) = delete;
    Model& operator=(const Model&) = delete;

    /// One routing step; false at the end of the run or on an error (recorded).
    bool step() {
        double elapsed = 0.0;
        if (swmm_engine_step(e, &elapsed) != SWMM_OK) {
            error = std::string(swmm_get_last_error_msg(e)) + " " + eng->context().error_message;
            return false;
        }
        return elapsed > 0.0;
    }
    void finish() {
        while (step()) {
        }
    }
    const openswmm::twoD::SurfaceRouter2D& router() const { return eng->surfaceRouter2D(); }
    const openswmm::twoD::SurfaceStateData& surface() const {
        using Solver = openswmm::twoD::ISurfaceSolver;
        router().ensureHostSurface(Solver::kHostSurface | Solver::kHostTransport);
        return router().state();
    }
    const openswmm::twoD::SurfaceTransportState& tr() const { return surface().transport; }
    const std::vector<double>& area() const { return router().mesh().tri_area; }
    double conc(const std::string& species, int c) const {
        return tr().cell_mass[tr().idx(tr().rowIndex(species), c)] /
               surface().volume[static_cast<std::size_t>(c)];
    }
    double rowTotal(const std::string& species) const {
        const auto first = tr().cell_mass.begin() + tr().idx(tr().rowIndex(species), 0);
        return std::accumulate(first, first + tr().n_cells, 0.0);
    }
    double attachedTotal(const std::string& species) const {
        return tr().attachedTotal(tr().attachedIndex(species), area());
    }
    bool warned(const std::string& text) const {
        const auto& w = eng->context().warnings;
        return std::any_of(w.begin(), w.end(),
                           [&](const auto& line) { return line.find(text) != std::string::npos; });
    }
};

/// Species that take the value of each hydraulic variable a mesh cell supplies.
const std::string kProbes = "[REACTION_SPECIES]\nBULK P_D FT\nBULK P_U FT\nBULK P_RE X\n"
                            "BULK P_US FT\nBULK P_FF X\n\n"
                            "[REACTION_TERMS]\nshear US\n\n"
                            "[REACTION_PIPES]\nFORMULA P_D D\nFORMULA P_U U\nFORMULA P_RE RE\n"
                            "FORMULA P_US shear\nFORMULA P_FF FF\n\n";

/// The probes against a cell's own depth and velocity, with friction restated in SI: the
/// Manning friction slope n^2 u^2 / h^(4/3) gives u* = sqrt(g h S_f) = n u sqrt(g) / h^(1/6).
void expectProbesMatchCell(const Model& r, int c) {
    const auto& s = r.surface();
    const auto uc = static_cast<std::size_t>(c);
    const double h = s.depth[uc], n = r.router().mesh().mannings_n[uc];
    const double u = std::hypot(s.face_vx[uc], s.face_vy[uc]);
    EXPECT_NEAR(r.conc("P_D", c), h, 1e-12 * h) << "cell " << c;
    EXPECT_NEAR(r.conc("P_U", c), u, 1e-12 * std::max(u, 1e-6)) << "cell " << c;
    // PHI and g are the engine's rounded US customary constants: 5e-4 between the systems.
    const double us = n * u * std::sqrt(9.81) / std::pow(h, 1.0 / 6.0);
    EXPECT_NEAR(r.conc("P_US", c), us, 5e-4 * us) << "cell " << c;
    const double ff = 8.0 * 9.81 * n * n / std::cbrt(h);
    EXPECT_NEAR(r.conc("P_FF", c), ff, 5e-4 * ff) << "cell " << c;
    // The engine's viscosity is 1.1e-5 ft2/s.
    const double re = 4.0 * h * u / (1.1e-5 * kFt * kFt);
    EXPECT_NEAR(r.conc("P_RE", c), re, 1e-9 * std::max(re, 1.0)) << "cell " << c;
}

} // namespace

// ---------------------------------------------------------------------------
// Hydraulic variables
// ---------------------------------------------------------------------------

TEST(MeshReactionHydraulics, StillPanReadsItsDepthAndNoShear) {
    Grid g;
    g.end_time = "00:01:00";
    g.sections = kProbes;
    Model r("still_pan", gridDeck(g));
    ASSERT_TRUE(r.started) << r.error;
    r.finish();
    for (int c = 0; c < r.tr().n_cells; ++c) {
        EXPECT_NEAR(r.conc("P_D", c), 0.5, 1e-12) << c;
        EXPECT_NEAR(r.conc("P_U", c), 0.0, 1e-12) << c;
        EXPECT_NEAR(r.conc("P_US", c), 0.0, 1e-12) << c;
        EXPECT_NEAR(r.conc("P_RE", c), 0.0, 1e-6) << c;
        EXPECT_NEAR(r.conc("P_FF", c), 8.0 * 9.81 * 0.03 * 0.03 / std::cbrt(0.5), 1e-4) << c;
    }
}

// Uniform flow on a 0.43 % plane at the Manning normal depth, under the closure that owns a cell
// momentum and the one whose velocity is rebuilt from its face fluxes. There the friction slope
// is the bed slope, so the shear velocity is sqrt(g h S).
TEST(MeshReactionHydraulics, ShearVelocityIsSqrtGRSAtNormalDepth) {
    const double slope = 0.0043, n = 0.0328, q = 2.0;
    const double h_n = std::pow(q * n / std::sqrt(slope), 0.6);
    for (const std::string momentum : {"FULL_SWE", "LOCAL_INERTIAL"}) {
        SCOPED_TRACE(momentum);
        Grid g;
        g.nx = 60;
        g.ny = 1;
        g.dx = 1.0;
        g.n = n;
        g.bed = [&](double x, double) { return slope * (60.0 - x); };
        g.depth = [&](double, double) { return h_n; };
        g.end_time = "00:05:00";
        g.options_2d = "MOMENTUM_EQUATION " + momentum +
                       "\nCFL_NUMBER 0.5\nMAX_TIMESTEP 1.0\nFROUDE_MAX 3\nRAINFALL_MODE NONE\n";
        std::ostringstream bc;
        bc.precision(17);
        // Edge i faces vertex i: the west edge is edge 1 of triangle 1 (sw, ne, nw), the east edge
        // edge 2 of triangle 119 (se, ne, nw).
        bc << kProbes << "[2D_BOUNDARY_CONDITIONS]\n1 1 SPECIFIED_FLOW " << -q
           << "\n119 2 SPECIFIED_STAGE " << h_n << "\n\n";
        g.sections = bc.str();
        Model r("normal_depth_" + momentum, gridDeck(g));
        ASSERT_TRUE(r.started) << r.error;
        r.finish();
        ASSERT_TRUE(r.error.empty()) << r.error;
        const double us = std::sqrt(9.81 * h_n * slope);
        double sum = 0.0;
        for (int c = 40; c < 80; ++c) {
            expectProbesMatchCell(r, c);
            sum += r.conc("P_US", c);
        }
        EXPECT_NEAR(sum / 40.0, us, 0.03 * us) << "mean shear velocity of the mid reach";
    }
}

// The statistics cadence refreshes the cell velocity every 30 s; a reaction stage must not read
// one that old. A draining front changes it at every step.
TEST(MeshReactionHydraulics, SpeedIsCurrentAtEveryStage) {
    Grid g;
    g.end_time = "00:00:20"; // shorter than one statistics sample
    g.depth = [](double x, double) { return x < 10.0 ? 0.6 : 0.2; };
    g.sections = kProbes;
    for (const std::string momentum : {"FULL_SWE", "LOCAL_INERTIAL", "DIFFUSIVE_WAVE"}) {
        SCOPED_TRACE(momentum);
        g.options_2d = "MOMENTUM_EQUATION " + momentum + "\nMAX_TIMESTEP 0.5\n";
        Model r("dam_break_" + momentum, gridDeck(g));
        ASSERT_TRUE(r.started) << r.error;
        double last = -1.0, last_age = 0.0;
        int changed = 0, stages = 0, moving = 0;
        while (r.step()) {
            const double age = r.conc("__WATER_AGE__", 0);
            if (age == last_age)
                continue; // the surface held this step for its next batch
            last_age = age;
            double speed = 0.0;
            for (int c = 0; c < r.tr().n_cells; ++c)
                speed += r.conc("P_U", c);
            if (speed == 0.0 && last == 0.0)
                break; // the diffusive pan has levelled
            if (speed != last)
                ++changed;
            if (speed > 0.0)
                ++moving;
            last = speed;
            ++stages;
            for (int c = 0; c < r.tr().n_cells; ++c)
                expectProbesMatchCell(r, c);
        }
        EXPECT_TRUE(r.error.empty()) << r.error;
        EXPECT_GE(stages, momentum == "DIFFUSIVE_WAVE" ? 5 : 15);
        EXPECT_GE(changed, stages - 1) << "a stage read a held velocity";
        EXPECT_GE(moving, stages - 1);
    }
}

TEST(MeshReactionHydraulics, FlowIsRefusedByNameAlsoThroughATerm) {
    for (const bool term : {false, true}) {
        Grid g;
        g.sections = std::string("[REACTION_SPECIES]\nBULK A MG\n\n[REACTION_TERMS]\nqt Q*2\n\n") +
                     "[REACTION_PIPES]\nRATE A -0.1*A*" + (term ? "qt" : "Q") + "\n\n";
        Model r(term ? "flow_refused_term" : "flow_refused", gridDeck(g));
        EXPECT_FALSE(r.started);
        EXPECT_NE(r.error.find("'A' reads 'Q'"), std::string::npos) << r.error;
        // The class switched off, the same system runs in the pipes.
        g.options_2d = "TRANSPORT_MSX NO\n";
        Model off(term ? "flow_pipes_only_term" : "flow_pipes_only", gridDeck(g));
        EXPECT_TRUE(off.started) << off.error;
    }
}

// Reading the variables is an observation: beside a probe, the hydraulics and another species'
// kinetics are bit for bit what they are without it.
TEST(MeshReactionHydraulics, ReadingThemDisturbsNothing) {
    Grid g;
    g.depth = [](double x, double) { return x < 10.0 ? 0.6 : 0.2; };
    g.sections = "[REACTION_SPECIES]\nBULK A MG\n\n[REACTION_PIPES]\nRATE A -2*A\n\n"
                 "[2D_INITIAL_QUALITY]\n* A 3\n\n";
    Model plain("identity_plain", gridDeck(g));
    g.sections = "[REACTION_SPECIES]\nBULK A MG\nBULK P FT\n\n"
                 "[REACTION_PIPES]\nRATE A -2*A\nFORMULA P US\n\n"
                 "[2D_INITIAL_QUALITY]\n* A 3\n\n";
    Model probed("identity_probed", gridDeck(g));
    ASSERT_TRUE(plain.started && probed.started) << plain.error << probed.error;
    plain.finish();
    probed.finish();
    EXPECT_EQ(plain.surface().volume, probed.surface().volume);
    const auto& a = plain.tr().cell_mass;
    ASSERT_EQ(plain.tr().rowIndex("A"), 0);
    EXPECT_TRUE(
        std::equal(a.begin(), a.begin() + plain.tr().n_cells, probed.tr().cell_mass.begin()));
    EXPECT_LT(plain.rowTotal("A"), 3.0 * 0.4 * 400.0) << "the species did not react";
}

// ---------------------------------------------------------------------------
// Attached species
// ---------------------------------------------------------------------------

namespace {

/// Settling at `settle` and resuspension at `lift`, written once with AV as a pipe deck would.
/// `settle` is in litres per AREA_UNITS per second, so that settle*A is a flux.
std::string exchange(const std::string& units, double settle, double lift) {
    std::ostringstream s;
    s.precision(17);
    s << "[REACTION_OPTIONS]\nWALL_GEOMETRY YES\nCOUPLING FULL\nRATE_UNITS SEC\nAREA_UNITS "
      << units << "\nRTOL 1e-8\nATOL 1e-12\n\n"
      << "[REACTION_SPECIES]\nWALL W MG\nBULK A MG\n\n" // WALL first: the rows skip it
      << "[REACTION_COEFFICIENTS]\nCONSTANT vs " << settle << "\nCONSTANT kr " << lift
      << "\n\n[REACTION_PIPES]\nRATE A -(vs*A-kr*W)*AV\nRATE W vs*A-kr*W\n\n";
    return s.str();
}

/// 1 mm/s of settling, in litres per area unit per second.
double settlingPerArea(const std::string& units) {
    const double litres_per_m2 = 1.0;
    return units == "M2"    ? litres_per_m2
           : units == "CM2" ? litres_per_m2 * 1e-4
                            : litres_per_m2 * kFt * kFt;
}

} // namespace

// A still pan settles as exp(-vs t / h) whatever the area unit, and the bed holds what the water
// lost: A0 h (1 - exp(-vs t / h)) per unit area.
TEST(MeshAttachedSpecies, SettlingFollowsTheClosedFormInEveryAreaUnit) {
    for (const std::string units : {"FT2", "M2", "CM2"}) {
        SCOPED_TRACE(units);
        Grid g;
        g.sections =
            exchange(units, settlingPerArea(units), 0.0) + "[2D_INITIAL_QUALITY]\n* A 4\n\n";
        Model r("settling_" + units, gridDeck(g));
        ASSERT_TRUE(r.started) << r.error;
        EXPECT_EQ(r.tr().n_msx, 1);
        ASSERT_EQ(r.tr().attached_names, std::vector<std::string>{"W"});
        r.finish();
        // The water's own age is the time the surface has run: it trails the routing clock by the
        // part of a batch still held at the last step.
        const double age = r.conc("__WATER_AGE__", 0);
        EXPECT_NEAR(age, 600.0, 1.0);
        const double left = std::exp(-1e-3 * age / 0.5);
        const double m2_per_unit = settlingPerArea(units); // 1 L/m2 written in the unit
        for (int c = 0; c < r.tr().n_cells; ++c) {
            EXPECT_NEAR(r.conc("A", c), 4.0 * left, 1e-6) << c;
            EXPECT_NEAR(r.tr().attached_density[r.tr().idx(0, c)],
                        4.0 * 500.0 * (1.0 - left) * m2_per_unit, 1e-3 * m2_per_unit)
                << c; // 500 L of water over each m2
        }
        // The same numbers through the C API.
        std::vector<double> density(static_cast<std::size_t>(r.tr().n_cells));
        int written = 0;
        ASSERT_EQ(swmm_2d_get_cell_attached(r.e, "W", density.data(),
                                            static_cast<int>(density.size()), &written),
                  SWMM_OK);
        EXPECT_EQ(written, r.tr().n_cells);
        EXPECT_EQ(density, r.tr().attached_density);
        EXPECT_EQ(swmm_2d_get_cell_attached(r.e, "A", density.data(), 1, &written),
                  SWMM_ERR_BADINDEX);
    }
}

// Water sloshing over a bowl whose rim wets and dries exchanges with the bed both ways: the
// water's and the bed's mass together are the initial mass, and each side's ledger closes.
TEST(MeshAttachedSpecies, ExchangeOnAClosedBasinConservesMassAndLedgers) {
    for (const std::string closure : {"FLAT", "VFR"}) {
        SCOPED_TRACE(closure);
        Grid g;
        g.nx = g.ny = 6;
        g.bed = [](double x, double y) {
            return 0.004 * ((x - 15.0) * (x - 15.0) + (y - 15.0) * (y - 15.0));
        };
        g.depth = [&](double x, double y) {
            return x < 20.0 ? std::max(0.0, 0.8 - g.bed(x, y)) : 0.0;
        };
        g.options_2d = "MOMENTUM_EQUATION FULL_SWE\nCELL_CLOSURE " + closure + "\n";
        g.sections = exchange("FT2", settlingPerArea("FT2"), 2e-3) +
                     "[2D_INITIAL_QUALITY]\n* A 4\n* W 5\n\n";
        Model r("basin_" + closure, gridDeck(g));
        ASSERT_TRUE(r.started) << r.error;
        const double water0 = r.rowTotal("A"), bed0 = r.attachedTotal("W");
        ASSERT_GT(water0, 0.0);
        ASSERT_GT(bed0, 0.0);
        const int a = r.tr().rowIndex("A");
        while (r.step()) {
            const double total = r.rowTotal("A") + r.attachedTotal("W");
            ASSERT_NEAR(total, water0 + bed0, 1e-9 * (water0 + bed0));
        }
        EXPECT_TRUE(r.error.empty()) << r.error;
        EXPECT_NEAR(r.tr().totalIncludingLedgers(a), water0, 1e-9 * water0);
        EXPECT_NEAR(r.attachedTotal("W") - r.tr().attached_gained[0], bed0, 1e-9 * bed0);
        EXPECT_NEAR(r.tr().reacted[static_cast<std::size_t>(a)], r.tr().attached_gained[0],
                    1e-9 * water0);
        EXPECT_EQ(r.router().surfaceReactionLoss(a), r.tr().reacted[static_cast<std::size_t>(a)]);
        EXPECT_GT(std::abs(r.tr().attached_gained[0]), 1e-3 * bed0) << "nothing was exchanged";
    }
}

// Flow over a bed that does not react carries none of it: every density is the seeded one, while
// the same water moves a bulk species.
TEST(MeshAttachedSpecies, FlowDoesNotMoveTheBedInventory) {
    Grid g;
    g.depth = [](double x, double) { return x < 10.0 ? 0.6 : 0.2; };
    std::ostringstream iq;
    iq << "[2D_INITIAL_QUALITY]\n";
    for (int c = 0; c < 32; ++c)
        iq << "CELL " << c + 1 << " W " << 1.0 + 0.1 * c << "\nCELL " << c + 1 << " A " << c
           << "\n";
    g.options_2d = "DISPERSION 0.5\n";
    g.sections = "[REACTION_SPECIES]\nWALL W MG\nBULK A MG\n\n"
                 "[REACTION_PIPES]\nRATE A 0\nRATE W 0\n\n" +
                 iq.str() + "\n";
    Model r("bed_stays", gridDeck(g));
    ASSERT_TRUE(r.started) << r.error;
    const auto seeded = r.tr().attached_density;
    const auto bulk = r.tr().cell_mass;
    ASSERT_NEAR(seeded[31], 4.1, 1e-14);
    r.finish();
    EXPECT_EQ(r.tr().attached_density, seeded);
    EXPECT_NE(r.tr().cell_mass, bulk);
    EXPECT_NEAR(r.rowTotal("A"), std::accumulate(bulk.begin(), bulk.end(), 0.0),
                1e-9 * r.rowTotal("A"));
}

// A pan evaporates dry and rain fills it again. While dry nothing reacts and the bed keeps its
// density to the bit; when wet again it resuspends, and the total never changed.
TEST(MeshAttachedSpecies, BedIsKeptThroughDryingAndRewetting) {
    Grid g;
    g.depth = [](double, double) { return 0.01; };
    g.end_time = "00:20:00";
    g.options_2d = "RAINFALL_MODE SYSTEM\nEVAPORATION CLIMATE\n";
    g.sections = exchange("M2", 1e-2, 1e-3) + "[2D_INITIAL_QUALITY]\n* A 4\n\n" +
                 "[EVAPORATION]\nCONSTANT 10000\n\n" // 0.12 mm/s: dry in 90 s
                 "[RAINGAGES]\nRG1 INTENSITY 0:05 1.0 TIMESERIES RAIN\n\n"
                 "[TIMESERIES]\nRAIN 0:00 0\nRAIN 0:10 3000\nRAIN 0:15 3000\nRAIN 0:20 0\n\n";
    Model r("dry_and_rewet", gridDeck(g));
    ASSERT_TRUE(r.started) << r.error;
    const double total = r.rowTotal("A") + r.attachedTotal("W");
    const double dry = 0.001 * r.area()[0];
    std::vector<double> held;
    int dry_steps = 0;
    double lifted = 0.0;
    while (r.step()) {
        ASSERT_NEAR(r.rowTotal("A") + r.attachedTotal("W"), total, 1e-9 * total);
        if (!(r.surface().volume[0] > dry)) {
            if (held.empty())
                held = r.tr().attached_density;
            ASSERT_EQ(r.tr().attached_density, held) << "a dry cell changed its bed";
            ++dry_steps;
        } else if (!held.empty()) {
            lifted = held[0] - r.tr().attached_density[0];
        }
    }
    EXPECT_TRUE(r.error.empty()) << r.error;
    EXPECT_GT(dry_steps, 100);
    ASSERT_FALSE(held.empty());
    EXPECT_GT(held[0], 0.0);
    EXPECT_GT(lifted, 0.0) << "the rewetted bed did not resuspend";
}

// Declaring a WALL species, before the BULK one, moves no row and changes no result; the bulk
// species still meets its own node array across the coupling.
TEST(MeshAttachedSpecies, AWallSpeciesLeavesTheRowsAndTheirCouplingAlone) {
    Grid g;
    g.nx = g.ny = 2;
    g.end_time = "00:05:00";
    const std::string kinetics = "\n[REACTION_PIPES]\nRATE A -0.5*A\n\n";
    g.after_mesh = "[2D_VERTEX_NODE_MAP]\n0 J1 0.7 1.0\n\n";
    const std::string tail = "[2D_INITIAL_QUALITY]\n* A 4\n";
    g.sections = "[REACTION_SPECIES]\nBULK A MG\n" + kinetics + tail;
    Model bulk("rows_bulk", gridDeck(g));
    g.sections = "[REACTION_SPECIES]\nWALL W MG\nBULK A MG\n" + kinetics + tail + "* W 7\n";
    Model wall("rows_wall", gridDeck(g));
    ASSERT_TRUE(bulk.started && wall.started) << bulk.error << wall.error;
    EXPECT_TRUE(bulk.tr().msx_species.empty() && bulk.tr().attached_density.empty() &&
                bulk.tr().reacted.empty());
    bulk.finish();
    wall.finish();
    EXPECT_EQ(bulk.surface().volume, wall.surface().volume);
    EXPECT_EQ(bulk.tr().row_names, wall.tr().row_names);
    EXPECT_EQ(bulk.tr().cell_mass, wall.tr().cell_mass);
    EXPECT_EQ(bulk.tr().lost_coupling, wall.tr().lost_coupling);
    ASSERT_GT(bulk.tr().lost_coupling[0], 0.0) << "the pan did not drain";
    const auto j1 = static_cast<std::size_t>(swmm_node_index(wall.e, "J1"));
    const double at_node = bulk.eng->context().reactions.msx_node_conc[j1];
    EXPECT_GT(at_node, 0.0);
    EXPECT_EQ(wall.eng->context().reactions.msx_node_conc[2 * j1 + 1], at_node);
    for (double w : wall.tr().attached_density)
        EXPECT_EQ(w, 7.0);
}

TEST(MeshAttachedSpecies, HotStartRestoresTheBedInventory) {
    Grid g;
    g.depth = [](double x, double) { return x < 10.0 ? 0.6 : 0.2; };
    g.sections = exchange("FT2", settlingPerArea("FT2"), 2e-3) + "[2D_INITIAL_QUALITY]\n* A 4\n\n";
    const std::string deck = gridDeck(g);
    const std::string file = (kOutDir / "bed.hs").string();
    std::vector<double> density, mass;
    {
        Model r("hotstart_save", deck);
        ASSERT_TRUE(r.started) << r.error;
        for (int k = 0; k < 200; ++k)
            ASSERT_TRUE(r.step()) << r.error;
        density = r.tr().attached_density;
        mass = r.tr().cell_mass;
        ASSERT_EQ(swmm_hotstart_save(r.e, file.c_str()), SWMM_OK);
    }
    ASSERT_GT(density[0], 0.0);
    Model r("hotstart_use", deck, file);
    ASSERT_TRUE(r.started) << r.error;
    EXPECT_EQ(r.tr().attached_density, density);
    EXPECT_EQ(r.tr().cell_mass, mass);
    r.finish();
    EXPECT_TRUE(r.error.empty()) << r.error;

    // A model without the species says that the file's bed is dropped.
    g.sections = "[REACTION_SPECIES]\nBULK A MG\n\n[REACTION_PIPES]\nRATE A 0\n\n";
    Model other("hotstart_other", gridDeck(g), file);
    ASSERT_TRUE(other.started) << other.error;
    EXPECT_TRUE(other.tr().attached_density.empty());
}

TEST(MeshAttachedSpecies, PolicyCountsTheRowsAndNamesTheBed) {
    Grid g;
    g.sections = "[REACTION_SPECIES]\nWALL W MG\nBULK A MG\n\n[REACTION_PIPES]\nRATE A -1*A\n\n";
    Model r("policy", gridDeck(g));
    ASSERT_TRUE(r.started) << r.error;
    using namespace openswmm::transport;
    const auto m = resolve(r.eng->context());
    const auto& cell = m.at(Domain::SURFACE_2D, SpeciesClass::MSX);
    EXPECT_EQ(cell.state, CellState::ENABLED);
    EXPECT_EQ(cell.count, 1);
    EXPECT_NE(cell.reason.find("held on the bed"), std::string::npos) << cell.reason;
}

// ---------------------------------------------------------------------------
// Particle rules, [REACTION_PARTICLES]
// ---------------------------------------------------------------------------

namespace {

/// A particle S with its bed B and a dissolved D, no kinetics. `paired` writes the section.
std::string particles(bool paired) {
    return std::string("[REACTION_SPECIES]\nWALL B MG\nBULK S MG\nBULK D MG\n\n") +
           (paired ? "[REACTION_PARTICLES]\nS B\n\n" : "") +
           "[2D_INITIAL_QUALITY]\n* S 4\n* D 3\n\n";
}

const std::string kInfiltration = "[2D_INFILTRATION_DEFAULTS]\n* CONSTANT 300 - - - -\n\n";

/// The cells' masses of one row.
std::vector<double> rowMass(const Model& m, const std::string& species) {
    const auto first = m.tr().cell_mass.begin() + m.tr().idx(m.tr().rowIndex(species), 0);
    return {first, first + m.tr().n_cells};
}

const std::vector<std::pair<std::string, std::string>> kSchemes = {
    {"li", "MOMENTUM_EQUATION LOCAL_INERTIAL\n"},
    {"li_lts", "MOMENTUM_EQUATION LOCAL_INERTIAL\nLTS_TIERS 4\n"},
    {"dw", "MOMENTUM_EQUATION DIFFUSIVE_WAVE\n"},
    {"swe", "MOMENTUM_EQUATION FULL_SWE\n"},
    {"hancock", "MOMENTUM_EQUATION FULL_SWE\nRECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME HANCOCK\n"},
    {"rk2", "MOMENTUM_EQUATION FULL_SWE\nRECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME RK2\n"}};

/// A pan whose water sloshes while it infiltrates.
Grid sloshingPan(const std::string& options, bool paired) {
    Grid g;
    g.depth = [](double x, double) { return x < 10.0 ? 0.6 : 0.2; };
    g.options_2d = options;
    g.sections = particles(paired) + kInfiltration;
    return g;
}

/// Kinetics beside the rules in a bowl whose rim wets and dries while the water infiltrates.
Grid reactingBowl() {
    Grid g;
    g.nx = g.ny = 6;
    g.bed = [](double x, double y) {
        return 0.004 * ((x - 15.0) * (x - 15.0) + (y - 15.0) * (y - 15.0));
    };
    g.depth = [bed = g.bed](double x, double y) {
        return x < 20.0 ? std::max(0.0, 0.8 - bed(x, y)) : 0.0;
    };
    g.options_2d = "MOMENTUM_EQUATION FULL_SWE\n";
    g.sections = exchange("FT2", settlingPerArea("FT2"), 2e-3) + "[REACTION_PARTICLES]\nA W\n\n" +
                 "[2D_INITIAL_QUALITY]\n* A 4\n* W 5\n\n" + kInfiltration;
    return g;
}

/// The surface backend of the models started in its scope. "omp" is the Kokkos OpenMP plugin,
/// whose host arrays read NaN after each publication until a reader asks for them.
struct BackendScope {
    explicit BackendScope(const std::string& name) {
#ifdef OPENSWMM_TEST_OMP_DIRECTORY
        if (name == "omp") {
            set("OPENSWMM_GPU_PLUGIN_PATH", OPENSWMM_TEST_OMP_DIRECTORY);
            set("OPENSWMM_2D_THREADS", "2");
            set("OPENSWMM_2D_POISON_STALE", "1");
        }
#endif
        set("OPENSWMM_2D_BACKEND", name.c_str());
    }
    ~BackendScope() {
        for (const auto& [key, value, existed] : saved)
            if (existed)
                plattest::setEnvVar(key.c_str(), value.c_str());
            else
                plattest::unsetEnvVar(key.c_str());
    }
    BackendScope(const BackendScope&) = delete;
    BackendScope& operator=(const BackendScope&) = delete;

private:
    struct Saved {
        std::string key, value;
        bool existed;
    };
    std::vector<Saved> saved;
    void set(const char* key, const char* value) {
        const char* old = std::getenv(key);
        saved.push_back({key, old ? old : "", old != nullptr});
        plattest::setEnvVar(key, value);
    }
};

/// The rules on each backend that carries them.
class MeshParticleBackends : public ::testing::TestWithParam<const char*> {
protected:
    BackendScope scope{GetParam()};
    std::string tag(const std::string& name) const { return name + "_" + GetParam(); }
    /// The model started, and on the backend under test: a fallback would prove nothing.
    static ::testing::AssertionResult serves(const Model& m) {
        if (!m.started)
            return ::testing::AssertionFailure() << m.error;
        const std::string& name = m.router().backendName();
        return name.rfind(GetParam(), 0) == 0 ? ::testing::AssertionSuccess()
                                              : ::testing::AssertionFailure() << "ran on " << name;
    }
};

INSTANTIATE_TEST_SUITE_P(Cpu, MeshParticleBackends, ::testing::Values("cpu"));
#ifdef OPENSWMM_TEST_OMP_DIRECTORY
INSTANTIATE_TEST_SUITE_P(OpenMpPlugin, MeshParticleBackends, ::testing::Values("omp"));
#endif

} // namespace

// Water infiltrates from a sloshing pan under every scheme the marcher has. It takes the
// dissolved species with it, exactly as without the section, and leaves the particles: at one
// concentration ratio throughout, the bed holds 4/3 of what the dissolved species lost.
TEST_P(MeshParticleBackends, InfiltrationLeavesParticlesOnTheBed) {
    for (const auto& [name, options] : kSchemes) {
        SCOPED_TRACE(name);
        Model r(tag("infiltration_" + name), gridDeck(sloshingPan(options, true)));
        Model plain(tag("infiltration_" + name + "_plain"), gridDeck(sloshingPan(options, false)));
        ASSERT_TRUE(serves(r));
        ASSERT_TRUE(serves(plain));
        const double total = r.rowTotal("S");
        const auto s = static_cast<std::size_t>(r.tr().rowIndex("S"));
        const auto d = static_cast<std::size_t>(r.tr().rowIndex("D"));
        while (r.step())
            ASSERT_NEAR(r.rowTotal("S") + r.attachedTotal("B"), total, 1e-9 * total);
        plain.finish();
        EXPECT_TRUE(r.error.empty()) << r.error;
        EXPECT_EQ(r.tr().lost_infiltration[s], 0.0);
        EXPECT_GT(r.attachedTotal("B"), 0.05 * total);
        EXPECT_NEAR(r.attachedTotal("B"), r.tr().lost_infiltration[d] * 4.0 / 3.0, 1e-9 * total);
        // One booking on each side, and the row's budget closes through the C ledger too.
        EXPECT_NEAR(r.tr().settled[s], r.tr().attached_gained[0], 1e-12 * total);
        EXPECT_NEAR(r.tr().totalIncludingLedgers(static_cast<int>(s)), total, 1e-9 * total);
        double settled = 0.0;
        ASSERT_EQ(swmm_2d_get_species_ledger(r.e, static_cast<int>(s), 12, &settled), SWMM_OK);
        EXPECT_EQ(settled, r.tr().settled[s]);
        // The water and the dissolved species are bit for bit the run without the section, where
        // the particles left with the water.
        EXPECT_EQ(r.surface().volume, plain.surface().volume);
        EXPECT_EQ(rowMass(r, "D"), rowMass(plain, "D"));
        EXPECT_EQ(rowMass(r, "S"), rowMass(plain, "S"));
        EXPECT_EQ(r.tr().lost_infiltration[d], plain.tr().lost_infiltration[d]);
        EXPECT_GT(plain.tr().lost_infiltration[s], 0.05 * total);
        EXPECT_EQ(plain.attachedTotal("B"), 0.0);
    }
}

// A pan dries, by evaporation or by infiltration, and rain fills it again. Its particles are all on
// the bed from the step it goes dry and stay there; the dissolved species does what it did.
TEST_P(MeshParticleBackends, ACellThatGoesDryDepositsItsParticles) {
    for (const bool evaporation : {true, false}) {
        SCOPED_TRACE(evaporation ? "evaporation" : "infiltration");
        Grid g;
        g.depth = [](double, double) { return 0.01; };
        g.end_time = "00:20:00";
        g.options_2d = "RAINFALL_MODE SYSTEM\nEVAPORATION CLIMATE\n";
        const std::string climate =
            (evaporation ? "[EVAPORATION]\nCONSTANT 10000\n\n" : kInfiltration) +
            "[RAINGAGES]\nRG1 INTENSITY 0:05 1.0 TIMESERIES RAIN\n\n"
            "[TIMESERIES]\nRAIN 0:00 0\nRAIN 0:10 3000\nRAIN 0:15 3000\nRAIN 0:20 0\n\n";
        const std::string name = evaporation ? "dry_evaporation" : "dry_infiltration";
        g.sections = particles(true) + climate;
        Model r(tag(name), gridDeck(g));
        g.sections = particles(false) + climate;
        Model plain(tag(name + "_plain"), gridDeck(g));
        ASSERT_TRUE(serves(r));
        ASSERT_TRUE(serves(plain));
        const double total = r.rowTotal("S");
        int dry_steps = 0, wet_again = 0;
        while (r.step()) {
            ASSERT_TRUE(plain.step());
            ASSERT_NEAR(r.rowTotal("S") + r.attachedTotal("B"), total, 1e-9 * total);
            ASSERT_EQ(rowMass(r, "D"), rowMass(plain, "D"));
            const bool dry = !(r.surface().volume[0] > 0.001 * r.area()[0]);
            if (!dry && dry_steps == 0) {
                ASSERT_GT(r.rowTotal("S"), 0.0);
                continue;
            }
            for (double mass : rowMass(r, "S"))
                ASSERT_EQ(mass, 0.0);
            ++(dry ? dry_steps : wet_again);
        }
        EXPECT_TRUE(r.error.empty()) << r.error;
        EXPECT_GT(dry_steps, 100);
        EXPECT_GT(wet_again, 100);
        EXPECT_GT(plain.rowTotal("S"), 0.0) << "without the rule the dry cell holds it";
        EXPECT_EQ(r.surface().volume, plain.surface().volume);
    }
}

// With kinetics beside the rules, a bowl whose rim wets and dries, and infiltration, the water's
// and the bed's mass together stay what they were and every ledger closes.
TEST_P(MeshParticleBackends, TheRulesAndTheReactionsShareTheBed) {
    Model r(tag("bowl_rules"), gridDeck(reactingBowl()));
    ASSERT_TRUE(serves(r));
    const double water0 = r.rowTotal("A"), bed0 = r.attachedTotal("W");
    while (r.step())
        ASSERT_NEAR(r.rowTotal("A") + r.attachedTotal("W"), water0 + bed0, 1e-9 * (water0 + bed0));
    EXPECT_TRUE(r.error.empty()) << r.error;
    const auto a = static_cast<std::size_t>(r.tr().rowIndex("A"));
    EXPECT_GT(r.tr().settled[a], 1e-3 * water0);
    EXPECT_NE(r.tr().reacted[a], 0.0);
    EXPECT_NEAR(r.tr().totalIncludingLedgers(static_cast<int>(a)), water0, 1e-9 * water0);
    EXPECT_NEAR(r.tr().settled[a] + r.tr().reacted[a], r.tr().attached_gained[0], 1e-9 * water0);
}

// An aquifer under the mesh receives the dissolved species with the water and no particles.
TEST(MeshParticleRules, AnAquiferReceivesNoParticles) {
    Grid g;
    g.sections = particles(true) + kInfiltration;
    g.after_mesh = "[2D_AQUIFER_OPTIONS]\nCLOSURE CLOSED_FORM\nNODE_ENROLMENT ROWS\n\n"
                   "[2D_AQUIFER]\n* 36.0 1.0 0.45 0.10 2.0 HG0 0.2\n\n";
    Model r("aquifer", gridDeck(g));
    ASSERT_TRUE(r.started) << r.error;
    const double total = r.rowTotal("S");
    r.finish();
    EXPECT_TRUE(r.error.empty()) << r.error;
    const auto& gw = r.router().subsurface().transport();
    ASSERT_GE(gw.rowIndex("S"), 0);
    EXPECT_EQ(gw.gained_infil[static_cast<std::size_t>(gw.rowIndex("S"))], 0.0);
    EXPECT_GT(gw.gained_infil[static_cast<std::size_t>(gw.rowIndex("D"))], 0.0);
    EXPECT_GT(r.attachedTotal("B"), 1e-3 * total);
    EXPECT_NEAR(r.rowTotal("S") + r.attachedTotal("B"), total, 1e-9 * total);
}

// Where nothing infiltrates and nothing dries the section changes no bit, and without it none of
// the rules' state exists.
TEST_P(MeshParticleBackends, TheSectionAloneChangesNothing) {
    Grid g;
    g.depth = [](double x, double) { return x < 10.0 ? 0.6 : 0.2; };
    const std::string base =
        exchange("FT2", settlingPerArea("FT2"), 2e-3) + "[2D_INITIAL_QUALITY]\n* A 4\n\n";
    g.sections = base;
    Model plain(tag("identity_no_section"), gridDeck(g));
    g.sections = base + "[REACTION_PARTICLES]\nA W\n\n";
    Model paired(tag("identity_section"), gridDeck(g));
    ASSERT_TRUE(serves(plain));
    ASSERT_TRUE(serves(paired));
    EXPECT_TRUE(plain.tr().particle_bed.empty() && plain.tr().infiltration_left.empty() &&
                plain.tr().particle_wet.empty() && plain.tr().settled.empty());
    plain.finish();
    paired.finish();
    EXPECT_EQ(paired.tr().settled[static_cast<std::size_t>(paired.tr().rowIndex("A"))], 0.0);
    EXPECT_EQ(plain.surface().volume, paired.surface().volume);
    EXPECT_EQ(plain.tr().cell_mass, paired.tr().cell_mass);
    EXPECT_EQ(plain.tr().attached_density, paired.tr().attached_density);
    EXPECT_EQ(plain.tr().attached_gained, paired.tr().attached_gained);
}

// A run saved while its particles settle and continued from the file ends where the whole run does.
TEST_P(MeshParticleBackends, HotStartContinuesWithAPair) {
    Grid g;
    g.depth = [](double, double) { return 0.01; };
    g.sections = particles(true) + kInfiltration;
    const std::string deck = gridDeck(g);
    const std::string file = (kOutDir / (tag("particles") + ".hs")).string();
    std::vector<double> density, mass;
    double total = 0.0;
    {
        Model r(tag("particles_save"), deck);
        ASSERT_TRUE(serves(r));
        total = r.rowTotal("S");
        for (int k = 0; k < 60; ++k)
            ASSERT_TRUE(r.step()) << r.error;
        density = r.tr().attached_density;
        mass = r.tr().cell_mass;
        ASSERT_EQ(swmm_hotstart_save(r.e, file.c_str()), SWMM_OK);
    }
    ASSERT_GT(density[0], 0.0);
    ASSERT_GT(mass[0], 0.0);
    Model r(tag("particles_use"), deck, file);
    ASSERT_TRUE(serves(r));
    EXPECT_EQ(r.tr().attached_density, density);
    EXPECT_EQ(r.tr().cell_mass, mass);
    r.finish();
    EXPECT_TRUE(r.error.empty()) << r.error;
    EXPECT_FALSE(r.surface().volume[0] > 0.001 * r.area()[0]) << "the pan did not dry";
    EXPECT_EQ(r.rowTotal("S"), 0.0);
    EXPECT_NEAR(r.attachedTotal("B"), total, 1e-9 * total);
}

#ifdef OPENSWMM_TEST_OMP_DIRECTORY
// The plugin mirrors the CPU marcher: the water, every row, the bed and each cell's share of the
// ledgers are the same bits, with the section and without it. The row totals are summed in another
// order.
TEST(MeshParticleRules, OpenMpPluginMatchesTheMarcher) {
    const auto compare = [](const std::string& name, const Grid& g) {
        SCOPED_TRACE(name);
        const std::string deck = gridDeck(g);
        Model cpu("parity_" + name + "_cpu", deck);
        const BackendScope scope("omp");
        Model omp("parity_" + name + "_omp", deck);
        ASSERT_TRUE(cpu.started && omp.started) << cpu.error << omp.error;
        ASSERT_EQ(cpu.router().backendName().rfind("cpu", 0), 0u) << cpu.router().backendName();
        ASSERT_EQ(omp.router().backendName().rfind("omp", 0), 0u) << omp.router().backendName();
        cpu.finish();
        omp.finish();
        EXPECT_TRUE(omp.error.empty()) << omp.error;
        EXPECT_EQ(cpu.surface().volume, omp.surface().volume);
        EXPECT_EQ(cpu.tr().cell_mass, omp.tr().cell_mass);
        EXPECT_EQ(cpu.tr().attached_density, omp.tr().attached_density);
        EXPECT_EQ(cpu.tr().settled, omp.tr().settled);
        EXPECT_EQ(cpu.tr().attached_gained, omp.tr().attached_gained);
        const auto& a = cpu.tr().lost_infiltration;
        const auto& b = omp.tr().lost_infiltration;
        ASSERT_EQ(a.size(), b.size());
        for (std::size_t s = 0; s < a.size(); ++s)
            EXPECT_NEAR(a[s], b[s], 1e-12 * std::abs(a[s])) << s;
    };
    for (const auto& [name, options] : kSchemes)
        for (const bool paired : {true, false})
            compare(name + (paired ? "" : "_plain"), sloshingPan(options, paired));
    compare("bowl", reactingBowl());
}
#endif

// What cannot carry the rules refuses the model by the section's name and says what to change.
TEST(MeshParticleRules, PathsWithoutTheRulesRefuseTheModel) {
    Grid rk2;
    rk2.options_2d = "MOMENTUM_EQUATION FULL_SWE\nRECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME RK2\n";
    rk2.after_mesh = "[2D_AQUIFER_OPTIONS]\nCLOSURE CLOSED_FORM\nNODE_ENROLMENT ROWS\n\n"
                     "[2D_AQUIFER]\n* 36.0 1.0 0.45 0.10 2.0 HG0 0.2\n\n";
    Grid amr;
    amr.options_2d = "MOMENTUM_EQUATION FULL_SWE\nAMR DYNAMIC\n";
    const std::string plain = gridDeck(amr);
    // An unsplit tree: every triangle is its own base.
    std::istringstream rows(plain.substr(plain.find("[2D_TRIANGLES]")));
    std::string row;
    std::getline(rows, row);
    amr.after_mesh = "[2D_REFINEMENT]\n";
    for (int a, b, c; std::getline(rows, row) && std::istringstream(row) >> a >> b >> c;)
        amr.after_mesh +=
            "BASE " + std::to_string(a) + " " + std::to_string(b) + " " + std::to_string(c) + "\n";
    amr.after_mesh += "\n";
    // Each message names a remedy, and the deck with the remedy starts.
    const auto refused = [](Grid g, const std::string& tag, const std::string& from,
                            const std::string& remedy) {
        SCOPED_TRACE(tag);
        g.sections = particles(true);
        Model r(tag, gridDeck(g));
        EXPECT_FALSE(r.started);
        EXPECT_NE(r.error.find("[REACTION_PARTICLES]"), std::string::npos) << r.error;
        EXPECT_NE(r.error.find(remedy), std::string::npos) << r.error;
        g.options_2d.replace(g.options_2d.find(from), from.size(), remedy);
        Model fixed(tag + "_fixed", gridDeck(g));
        EXPECT_TRUE(fixed.started) << fixed.error;
    };
    refused(rk2, "refused_rk2_aquifer", "ORDER2_TIME_SCHEME RK2", "ORDER2_TIME_SCHEME HANCOCK");
    refused(amr, "refused_amr", "AMR DYNAMIC", "AMR OFF");
}

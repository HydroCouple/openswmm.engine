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
 * @file      test_2d_sediment_closure_matrix.cpp
 * @brief     Sediment verification cases on the mesh under every momentum closure and time order.
 *
 * @details Each case is written once and runs under DIFFUSIVE_WAVE, LOCAL_INERTIAL and FULL_SWE
 *          at first order, and FULL_SWE at second order with RK2 and with HANCOCK, on the CPU
 *          marcher and, where the build has it, the Kokkos OpenMP plugin:
 *          - a planar Thacker basin: a uniform concentration stays uniform, a particle species and
 *            its bed conserve mass through drying, nothing goes negative;
 *          - a settling column, a settling basin in steady uniform flow, and the approach of the
 *            concentration to the erosion-deposition equilibrium, against closed forms;
 *          - a particle species crossing between the mesh and a node both ways.
 *          Two more cases compare the closures' shear velocity and resuspension: steady flow at
 *          1.2 times the critical shear stress, and a dam break.
 *
 *          Every tolerance is derived beside the case it belongs to. The measured values are
 *          written to tests/output/closure_matrix/closure_matrix.csv (closure_matrix_subset.csv
 *          under a test filter); the reviewed copy and its description are in
 *          docs/validation/sediment_closure_matrix.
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
#include <tuple>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_nodes.h>

#include "2d/SurfaceRouter2D.hpp"
#include "core/SWMMEngine.hpp"
#include "platform_test_support.hpp"

namespace fs = std::filesystem;

namespace {

const fs::path kOutDir = fs::path(OPENSWMM_CLOSURE_MATRIX_TEST_OUT_DIR) / "closure_matrix";
constexpr double kG = 9.81;

/// The closures and time orders the engine has. Second order exists under FULL_SWE only.
struct Scheme {
    std::string name, options;
};
void PrintTo(const Scheme& s, std::ostream* os) {
    *os << s.name;
}
const std::vector<Scheme> kSchemes = {
    {"DW1", "MOMENTUM_EQUATION DIFFUSIVE_WAVE\n"},
    {"LI1", "MOMENTUM_EQUATION LOCAL_INERTIAL\n"},
    {"SWE1", "MOMENTUM_EQUATION FULL_SWE\n"},
    {"SWE2_RK2", "MOMENTUM_EQUATION FULL_SWE\nRECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME RK2\n"},
    {"SWE2_HANCOCK",
     "MOMENTUM_EQUATION FULL_SWE\nRECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME HANCOCK\n"}};

/// Measured values of the whole process, written as one table when it ends.
class Record : public ::testing::Environment {
public:
    static Record& get() {
        static auto* record = new Record; // gtest owns it once registered
        return *record;
    }
    void add(const std::string& test, const std::string& backend, const std::string& scheme,
             const std::string& quantity, const std::string& unit, double value) {
        rows_ << test << "," << backend << "," << scheme << "," << quantity << "," << unit << ","
              << value << "\n";
    }
    void TearDown() override {
        fs::create_directories(kOutDir);
        const bool all = GTEST_FLAG_GET(filter) == "*";
        std::ofstream(kOutDir / (all ? "closure_matrix.csv" : "closure_matrix_subset.csv"),
                      std::ios::trunc)
            << "case,backend,scheme,quantity,unit,value\n"
            << rows_.str();
    }

private:
    Record() { rows_.precision(6); }
    std::ostringstream rows_;
};
[[maybe_unused]] const auto* const kRegistered =
    ::testing::AddGlobalTestEnvironment(&Record::get());

/// A rectangle of squares split into triangles, the diagonals alternating by column.
struct Grid {
    int nx = 4, ny = 4;
    double dx = 5.0;
    double n = 0.03;
    std::function<double(double, double)> bed = [](double, double) { return 0.0; };
    std::function<double(double, double)> depth = [](double, double) { return 0.5; };
    double u = 0.0, v = 0.0; ///< initial velocity of every cell, m/s
    double seconds = 600.0;
    double routing_step = 1.0;
    std::string options, options_2d, sections;
    std::string after_mesh; ///< rows that name vertices or cells already read
};

std::string clock(double seconds) {
    const int s = static_cast<int>(std::lround(seconds));
    char text[16];
    std::snprintf(text, sizeof text, "%02d:%02d:%02d", s / 3600, s / 60 % 60, s % 60);
    return text;
}

std::string gridDeck(const Grid& g) {
    std::ostringstream d;
    d.precision(17);
    d << "[OPTIONS]\nFLOW_UNITS CMS\nINFILTRATION HORTON\nFLOW_ROUTING DYNWAVE\n"
         "START_DATE 01/01/2026\nSTART_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME "
      << clock(g.seconds)
      << "\nREPORT_STEP 00:01:00\nWET_STEP 00:01:00\nDRY_STEP 00:01:00\nROUTING_STEP "
      << g.routing_step << "\nTHREADS 1\nWATER_AGE YES\n"
      << g.options
      << "\n"
         "[JUNCTIONS]\nJ1 0 1 0 0 0\n\n[OUTFALLS]\nO1 -0.5 FREE NO\n\n"
         "[CONDUITS]\nC1 J1 O1 30 0.013 0 0 0\n\n[XSECTIONS]\nC1 CIRCULAR 0.3 0 0 0 1\n\n"
      << g.sections
      << "\n[2D_OPTIONS]\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nREPORT_2D NO\nDRY_DEPTH 0.001\n"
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
    if (g.u != 0.0 || g.v != 0.0) {
        d << "\n[2D_INITIAL_VELOCITY]\n";
        for (int c = 0; c < 2 * g.nx * g.ny; ++c)
            d << c << " " << g.u << " " << g.v << "\n";
    }
    d << "\n" << g.after_mesh << "[REPORT]\nINPUT NO\n";
    return d.str();
}

/// An opened deck; destroyed with the object.
struct Model {
    SWMM_Engine e = nullptr;
    openswmm::SWMMEngine* eng = nullptr;
    std::string error;
    bool started = false;

    Model(const std::string& tag, const std::string& deck) {
        fs::create_directories(kOutDir);
        const auto file = [&](const char* ext) { return (kOutDir / (tag + ext)).string(); };
        std::ofstream(file(".inp"), std::ios::trunc) << deck;
        e = swmm_engine_create();
        eng = static_cast<openswmm::SWMMEngine*>(e);
        started = swmm_engine_open(e, file(".inp").c_str(), file(".rpt").c_str(),
                                   file(".out").c_str(), nullptr) == SWMM_OK &&
                  swmm_engine_initialize(e) == SWMM_OK && swmm_engine_start(e, 0) == SWMM_OK;
        if (started)
            fetch();
        else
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
        fetch();
        return elapsed > 0.0;
    }
    void finish() {
        while (step()) {
        }
    }
    const openswmm::twoD::SurfaceRouter2D& router() const { return eng->surfaceRouter2D(); }
    /// Bring what the readers below use to the host, once a step.
    void fetch() const {
        using Solver = openswmm::twoD::ISurfaceSolver;
        router().ensureHostSurface(Solver::kHostSurface | Solver::kHostTransport);
    }
    const openswmm::twoD::SurfaceStateData& surface() const { return router().state(); }
    const openswmm::twoD::SurfaceTransportState& tr() const { return surface().transport; }
    const std::vector<double>& area() const { return router().mesh().tri_area; }
    double volume(int c) const { return surface().volume[static_cast<std::size_t>(c)]; }
    bool wet(int c) const { return volume(c) > 0.001 * area()[static_cast<std::size_t>(c)]; }
    double conc(const std::string& species, int c) const {
        return tr().cell_mass[tr().idx(tr().rowIndex(species), c)] / volume(c);
    }
    double bed(const std::string& species, int c) const {
        return tr().attached_density[tr().idx(tr().attachedIndex(species), c)];
    }
    double rowTotal(const std::string& species) const {
        const auto first = tr().cell_mass.begin() + tr().idx(tr().rowIndex(species), 0);
        return std::accumulate(first, first + tr().n_cells, 0.0);
    }
    double attachedTotal(const std::string& species) const {
        return tr().attachedTotal(tr().attachedIndex(species), area());
    }
    /// The smallest suspended mass and bed density of any species and cell.
    double lowest() const {
        const auto& t = tr();
        double low = *std::min_element(t.cell_mass.begin(), t.cell_mass.end());
        if (!t.attached_density.empty())
            low = std::min(low,
                           *std::min_element(t.attached_density.begin(), t.attached_density.end()));
        return low;
    }
    /// Seconds the surface has run: the water's age of a cell no water enters.
    double seconds() const { return conc("__WATER_AGE__", 0); }
};

/// The surface backend of the models started in its scope. "omp" is the Kokkos OpenMP plugin.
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

/// One closure and time order on one backend.
class ClosureMatrix : public ::testing::TestWithParam<std::tuple<std::string, Scheme>> {
protected:
    const std::string backend = std::get<0>(GetParam());
    const Scheme scheme = std::get<1>(GetParam());
    BackendScope scope{backend};
    std::string tag(const std::string& name) const {
        return name + "_" + scheme.name + "_" + backend;
    }
    void record(const std::string& test, const std::string& quantity, const std::string& unit,
                double value) const {
        Record::get().add(test, backend, scheme.name, quantity, unit, value);
    }
    /// The model started, and on the backend under test: a fallback would prove nothing.
    ::testing::AssertionResult serves(const Model& m) const {
        if (!m.started)
            return ::testing::AssertionFailure() << m.error;
        const std::string& name = m.router().backendName();
        return name.rfind(backend, 0) == 0 ? ::testing::AssertionSuccess()
                                           : ::testing::AssertionFailure() << "ran on " << name;
    }
};

std::string schemeName(const ::testing::TestParamInfo<ClosureMatrix::ParamType>& info) {
    return std::get<1>(info.param).name;
}
INSTANTIATE_TEST_SUITE_P(Cpu, ClosureMatrix,
                         ::testing::Combine(::testing::Values("cpu"),
                                            ::testing::ValuesIn(kSchemes)),
                         schemeName);
#ifdef OPENSWMM_TEST_OMP_DIRECTORY
INSTANTIATE_TEST_SUITE_P(OpenMpPlugin, ClosureMatrix,
                         ::testing::Combine(::testing::Values("omp"),
                                            ::testing::ValuesIn(kSchemes)),
                         schemeName);
#endif

/// A particle S with its bed B and a dissolved D, both inert, at 3.7 mg/L (4 would multiply
/// without rounding).
const std::string kInert =
    "[REACTION_SPECIES]\nBULK S MG\nBULK D MG\nWALL B MG\n\n"
    "[REACTION_PIPES]\nRATE S 0\nRATE D 0\nRATE B 0\n\n"
    "[REACTION_TANKS]\nRATE S 0\nRATE D 0\n\n"
    "[REACTION_PARTICLES]\nS B\n\n[2D_INITIAL_QUALITY]\n* S 3.7\n* D 3.7\n\n";

/// Settling at WS (m/s) and excess-shear erosion at E = M (TAU/TAU_C - 1) (mg/m2/s, 0 below
/// TAU_C (Pa)) of a particle S, on a bed B that holds `store` mg/m2. The attached species beside
/// them integrate over a cell's wet time: T the time, T_UP the time above TAU_C, ERODED the gross
/// erosion, and I_U, I_US, I_TAU the speed, shear velocity and shear stress.
std::string sediment(double ws, double m, double tau_c, double store) {
    std::ostringstream s;
    s.precision(17);
    s << "[REACTION_OPTIONS]\nSOLVER RK5\nCOUPLING FULL\nRATE_UNITS SEC\nWALL_GEOMETRY YES\n"
         "AREA_UNITS M2\nRTOL 1e-8\nATOL 1e-10\n\n"
         "[REACTION_SPECIES]\nBULK S MG\nWALL B MG\nWALL T X\nWALL T_UP X\nWALL ERODED MG\n"
         "WALL I_U X\nWALL I_US X\nWALL I_TAU X\n\n"
         "[REACTION_COEFFICIENTS]\nCONSTANT WS "
      << ws << "\nCONSTANT M " << m << "\nCONSTANT TAU_C " << tau_c
      << "\nCONSTANT RHO 1000\n\n"
         "[REACTION_TERMS]\nTAU RHO*US^2\nERO M*MAX(TAU/TAU_C-1,0)\nSET 1000*WS*S\n\n"
         "[REACTION_PIPES]\nRATE S (ERO-SET)*AV\nRATE B SET-ERO\nRATE T 1\n"
         "RATE T_UP STEP(TAU-TAU_C)\nRATE ERODED ERO\nRATE I_U U\nRATE I_US US\nRATE I_TAU TAU\n\n"
         "[REACTION_PARTICLES]\nS B\n\n[2D_INITIAL_QUALITY]\n* B "
      << store << "\n";
    return s.str();
}

} // namespace

// ---------------------------------------------------------------------------
// Thacker basin
// ---------------------------------------------------------------------------

namespace {

/// Thacker's planar surface in a paraboloid, the SWASHES case: a = 1 m, h0 = 0.1 m, L = 4 m,
/// eta = 0.5. Its water is a disc that circles the basin and wets and dries cells all the way.
/// The solution has no friction; Manning's n of 0.01 s/m^(1/3) is there because the diffusive
/// wave has no velocity without it, and its friction slope is 2 % of the bed slopes.
struct Thacker {
    static constexpr double h0 = 0.1, eta = 0.5;
    static double omega() { return std::sqrt(2.0 * kG * h0); }
    static double depth(double x, double y, double t) {
        const double X
        = x - 2.0 - eta * std::cos(omega() * t);
        const double Y = y - 2.0 - eta * std::sin(omega() * t);
        return std::max(0.0, h0 * (1.0 - X * X - Y * Y));
    }
    static Grid grid(const Scheme& scheme) {
        Grid g;
        g.nx = g.ny = 24;
        g.dx = 4.0 / 24.0;
        g.n = 0.01;
        g.bed = [](double x, double y) {
            return h0 * ((x - 2.0) * (x - 2.0) + (y - 2.0) * (y - 2.0) - 1.0);
        };
        g.depth = [](double x, double y) { return depth(x, y, 0.0); };
        g.v = eta * omega();
        g.seconds = 14.0; // 3.1 periods
        g.routing_step = 0.1;
        g.options_2d = scheme.options + "MAX_TIMESTEP 0.1\n";
        g.sections = kInert;
        return g;
    }
};

} // namespace

// Tolerances: the uniform concentration 1e-12 (test_2d_transport_s1), mass 1e-10 of the total
// (the same tests), and none for a negative value.
TEST_P(ClosureMatrix, ThackerBasinKeepsUniformityAndMass) {
    Model r(tag("thacker"), gridDeck(Thacker::grid(scheme)));
    ASSERT_TRUE(serves(r));
    const double s0 = r.rowTotal("S"), d0 = r.rowTotal("D");
    ASSERT_GT(s0, 0.0);
    double uniform = 0.0, mass = 0.0, low = 0.0;
    std::vector<char> was(static_cast<std::size_t>(r.tr().n_cells), 0);
    int dried = 0, rewetted = 0;
    std::vector<char> ever = was;
    while (r.step()) {
        for (int c = 0; c < r.tr().n_cells; ++c) {
            const auto uc = static_cast<std::size_t>(c);
            const bool wet = r.wet(c);
            if (wet)
                uniform = std::max(uniform, std::abs(r.conc("D", c) / 3.7 - 1.0));
            dried += was[uc] && !wet;
            rewetted += !was[uc] && wet && ever[uc];
            was[uc] = wet;
            ever[uc] |= wet;
        }
        mass = std::max({mass, std::abs(r.rowTotal("S") + r.attachedTotal("B") - s0) / s0,
                         std::abs(r.rowTotal("D") - d0) / d0});
        low = std::min(low, r.lowest());
    }
    EXPECT_TRUE(r.error.empty()) << r.error;
    EXPECT_GT(dried, 20) << "the basin did not dry";
    if (scheme.name != "DW1") // without inertia the water runs to the bottom and stays
        EXPECT_GT(rewetted, 20) << "the basin did not wet again";
    EXPECT_GT(r.attachedTotal("B"), 0.001 * s0) << "drying left nothing on the bed";
    EXPECT_LT(uniform, 1e-12);
    EXPECT_LT(mass, 1e-10);
    EXPECT_GE(low, 0.0);
    record("thacker", "uniformity_error", "relative", uniform);
    record("thacker", "mass_error", "relative", mass);
    record("thacker", "lowest_value", "mg", low);
    record("thacker", "cells_dried", "count", dried);
    record("thacker", "cells_rewetted", "count", rewetted);
    record("thacker", "bed_share", "fraction", r.attachedTotal("B") / s0);
    double error = 0.0, exact = 0.0;
    const auto& m = r.router().mesh();
    for (int c = 0; c < r.tr().n_cells; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        const double h = Thacker::depth(m.tri_cx[uc], m.tri_cy[uc], 14.0);
        error += std::abs(r.volume(c) - h * m.tri_area[uc]);
        exact += h * m.tri_area[uc];
    }
    record("thacker", "depth_L1_error", "relative", error / exact);
}

// ---------------------------------------------------------------------------
// Settling column
// ---------------------------------------------------------------------------

// Still water of depth h: C = C0 exp(-WS t / h) and the bed holds C0 h (1 - exp(-WS t / h)).
// Nothing moves, so the only error is the integrator's, at RTOL 1e-8: tolerance 1e-6.
TEST_P(ClosureMatrix, SettlingColumnFollowsTheClosedForm) {
    const double ws = 1e-3, h = 0.5, c0 = 40.0;
    Grid g;
    g.options_2d = scheme.options;
    g.sections = sediment(ws, 0.0, 1.0, 0.0) + "* S 40\n\n";
    Model r(tag("column"), gridDeck(g));
    ASSERT_TRUE(serves(r));
    r.finish();
    EXPECT_TRUE(r.error.empty()) << r.error;
    const double t = r.seconds(), left = std::exp(-ws * t / h);
    EXPECT_NEAR(t, 600.0, 1.0);
    double water = 0.0, bed = 0.0;
    for (int c = 0; c < r.tr().n_cells; ++c) {
        water = std::max(water, std::abs(r.conc("S", c) / (c0 * left) - 1.0));
        bed = std::max(bed, std::abs(r.bed("B", c) / (1000.0 * c0 * h * (1.0 - left)) - 1.0));
    }
    EXPECT_LT(water, 1e-6);
    EXPECT_LT(bed, 1e-6);
    record("column", "concentration_error", "relative", water);
    record("column", "deposit_error", "relative", bed);
}

// ---------------------------------------------------------------------------
// Steady uniform flow
// ---------------------------------------------------------------------------

namespace {

/// A channel one column of two triangles wide on a plane bed, in Manning uniform flow at the depth
/// h0 for the discharge q0. The discharge q enters at x = 0 and its normal depth holds the outlet.
/// Settling gives the length L = q / WS, whatever depth the closure finds. The defaults are 0.2 m at
/// 0.5 m/s on a slope of 0.01 (Froude 0.36, RHO g h S = 19.6 Pa) and L = 100 m. FLUX_DH_EPS (4 mm)
/// is below the 17 mm the bed drops between the centroids of a column.
struct Channel {
    double h0 = 0.2, q0 = 0.1, slope = 1e-2, ws = 1e-3;
    double length = 300.0, dx = 5.0, dt = 1.0, q = 0.1, seconds = 3600.0;
    double c_in = 0.0, m = 0.0, tau_c = 1.0, store = 0.0;
    double outlet = 1.0; ///< depth held at the outlet over the normal depth
    std::string options;

    double n() const { return std::pow(h0, 5.0 / 3.0) * std::sqrt(slope) / q0; }
    double depth() const { return std::pow(q * n() / std::sqrt(slope), 0.6); }
    double tau() const { return 1000.0 * kG * depth() * slope; }
    double relaxation() const { return q / ws; }
    int columns() const { return static_cast<int>(std::lround(length / dx)); }
    /// Error bound of the scheme, relative to the inflow or equilibrium concentration. The water
    /// passes the two triangles of a column in series, each a mixed cell of residence d = dx / (2 L)
    /// in units of L: C_k = (1 + d)^-(k+1). A column's mean less exp(-x/L) at its centre is
    /// -(d/2) (1 - x/L) exp(-x/L) to first order, at most dx / (4 L). Settling after each advance
    /// instead of during it takes up to dt U / (2 L) more.
    double bound() const {
        return 0.25 * dx / relaxation() + 0.5 * dt * (q / depth()) / relaxation();
    }
    std::string deck() const {
        Grid g;
        g.nx = columns();
        g.ny = 1;
        g.dx = dx;
        g.n = n();
        g.bed = [this](double x, double) { return slope * (length - x); };
        g.depth = [this](double, double) { return depth(); };
        g.u = q / depth();
        g.seconds = seconds;
        g.routing_step = dt;
        g.options_2d = options + "RAINFALL_MODE NONE\n";
        std::ostringstream bc;
        bc.precision(17);
        // Edge i faces vertex i: the west edge is edge 1 of cell 1, the east edge is edge 2 of the
        // last cell (nx is even).
        bc << sediment(ws, m, tau_c, store) << "\n[2D_BOUNDARY_CONDITIONS]\n1 1 SPECIFIED_FLOW "
           << -q << "\n"
           << 2 * g.nx - 1 << " 2 SPECIFIED_STAGE " << outlet * depth()
           << "\n\n[2D_BOUNDARY_QUALITY]\n1 1 S " << c_in << "\n\n";
        g.sections = bc.str();
        return gridDeck(g);
    }
};

/// Column means of a channel run: the state at its end, the rates over its last sixth.
struct ChannelResult {
    std::vector<double> conc, deposit, u, us, tau, above, erosion, depth;
    double mass_error = 0.0, low = 0.0;
    double inlet = 0.0; ///< concentration leaving the first column, that of its second triangle
    double mean(const std::vector<double>& v, double from, double to) const {
        const auto a = v.begin() + static_cast<std::ptrdiff_t>(from * v.size());
        const auto b = v.begin() + static_cast<std::ptrdiff_t>(to * v.size());
        return std::accumulate(a, b, 0.0) / static_cast<double>(b - a);
    }
};

ChannelResult runChannel(Model& r, const Channel& ch) {
    ChannelResult out;
    const char* const kSums[] = {"B", "T", "T_UP", "ERODED", "I_U", "I_US", "I_TAU"};
    const int nx = ch.columns();
    const auto sums = [&] {
        std::vector<std::vector<double>> v;
        for (const char* name : kSums) {
            v.emplace_back();
            for (int i = 0; i < nx; ++i)
                v.back().push_back(0.5 * (r.bed(name, 2 * i) + r.bed(name, 2 * i + 1)));
        }
        return v;
    };
    const auto s = static_cast<std::size_t>(r.tr().rowIndex("S"));
    const double start = r.attachedTotal("B");
    std::vector<std::vector<double>> before;
    double elapsed = 0.0;
    while (r.step()) {
        elapsed += ch.dt;
        if (before.empty() && elapsed >= ch.seconds * 5.0 / 6.0)
            before = sums();
        const double in = r.tr().gained_boundary[s], lost = r.tr().lost_boundary[s];
        const double held = r.rowTotal("S") + r.attachedTotal("B");
        out.mass_error =
            std::max(out.mass_error, std::abs(held + lost - in - start) / (start + in + lost));
        out.low = std::min(out.low, r.lowest());
    }
    const auto after = sums();
    out.inlet = r.conc("S", 0);
    for (int i = 0; i < nx; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const auto rate = [&](int k) {
            return (after[static_cast<std::size_t>(k)][ui] -
                    before[static_cast<std::size_t>(k)][ui]) /
                   (after[1][ui] - before[1][ui]);
        };
        out.deposit.push_back(rate(0));
        out.above.push_back(rate(2));
        out.erosion.push_back(rate(3));
        out.u.push_back(rate(4));
        out.us.push_back(rate(5));
        out.tau.push_back(rate(6));
        const double water = r.volume(2 * i) + r.volume(2 * i + 1);
        out.conc.push_back(
            (r.conc("S", 2 * i) * r.volume(2 * i) + r.conc("S", 2 * i + 1) * r.volume(2 * i + 1)) /
            water);
        out.depth.push_back(water / (ch.dx * ch.dx));
    }
    return out;
}

} // namespace

// Settling alone removes 1 - exp(-WS x / (U h)) of the inflow, and the deposit grows at WS C. The
// bound on the error is Channel::bound(), 0.015 of the inflow on 5 m columns; it halves with the
// grid and the step, so the error must too (to within 20 %).
TEST_P(ClosureMatrix, SettlingBasinRemovesTheClosedFormFraction) {
    double error[2] = {};
    for (const int k : {0, 1}) {
        Channel ch;
        ch.dx = k ? 2.5 : 5.0;
        ch.dt = k ? 0.5 : 1.0;
        ch.c_in = 100.0;
        ch.seconds = 1800.0; // three times the passage
        ch.options = scheme.options;
        Model r(tag(k ? "basin_fine" : "basin"), ch.deck());
        ASSERT_TRUE(serves(r));
        const ChannelResult p = runChannel(r, ch);
        EXPECT_TRUE(r.error.empty()) << r.error;
        double deposit = 0.0;
        for (int i = 0; i < ch.columns(); ++i) {
            const auto ui = static_cast<std::size_t>(i);
            const double exact = std::exp(-(i + 0.5) * ch.dx / ch.relaxation());
            error[k] = std::max(error[k], std::abs(p.conc[ui] / ch.c_in - exact));
            deposit =
                std::max(deposit, std::abs(p.deposit[ui] / (1000.0 * ch.ws * ch.c_in) - exact));
        }
        const std::string grid = k ? "_dx2.5" : "_dx5";
        EXPECT_LT(error[k], ch.bound()) << grid;
        EXPECT_LT(deposit, ch.bound()) << grid;
        EXPECT_LT(p.mass_error, 1e-10);
        EXPECT_GE(p.low, 0.0);
        record("basin", "concentration_error" + grid, "of inflow", error[k]);
        record("basin", "deposit_error" + grid, "of inflow", deposit);
        record("basin", "bound" + grid, "of inflow", ch.bound());
        record("basin", "removal_at_300m" + grid, "fraction", 1.0 - p.conc.back() / ch.c_in);
        record("basin", "mass_error" + grid, "relative", p.mass_error);
    }
    EXPECT_NEAR(error[0] / error[1], 2.0, 0.4) << "not first order";
    record("basin", "error_ratio", "-", error[0] / error[1]);
}

// Clear water over an eroding bed takes up C_eq (1 - exp(-x / L)), C_eq = E / WS. With the erosion
// rate E(x) each column measured, q dC/dx = E - WS C integrates column by column, which tests the
// transport and the settling apart from the hydraulics; the bound is the settling basin's. It starts
// from the concentration that leaves the first column, where the inflow face disturbs the velocity.
//
// The hydraulics: 1 m of water at 1 m/s on a slope of 0.002, TAU = 19.6 Pa at 1.2 times critical.
// The bed drops 2 % of the depth in a column; the shear velocity is expected within 1 % of
// sqrt(g h S) and C_eq, where 2 % of TAU is 12 % of E, within 12 % of 100 mg/L. The diffusive wave
// is held to another value. Its flux through a face takes the square root of the slope along the
// face normal, not of the whole slope, so a face at an angle a to the flow carries cos(a)^-1/2 of
// Manning's flow. On this mesh a column crosses one face at 0 and one at 45 degrees, which adds
// up to a conveyance of (2/3 + sqrt(2)/6)^-1/2 = 1.0527, a depth of 0.9697 and a shear velocity of
// 0.9697^(-7/6) = 1.0365 times uniform flow, and C_eq = 144.6 mg/L. No refinement removes it. The
// outlet holds the depth of the closure, or its backwater would reach far up the channel.
//
// A second run carries 5 % more discharge. In uniform flow U grows as q^0.4 and TAU as q^0.6 = U^1.5,
// so with r = TAU/TAU_C the erosion changes 1.5 r / (r - 1) times as much as the velocity, 9.0 times
// at r = 1.2. Expected within 10 % for the r each closure has.
TEST_P(ClosureMatrix, ErosionRelaxesToTheEquilibriumConcentration) {
    Channel ch;
    ch.h0 = ch.q0 = ch.q = 1.0;
    ch.slope = 2e-3;
    ch.ws = 5e-3;
    ch.length = 800.0;
    ch.dx = 10.0;
    ch.seconds = 2400.0;
    ch.tau_c = ch.tau() / 1.2;
    ch.m = 2500.0;
    ch.store = 1e7;
    ch.options = scheme.options;
    const double angle = scheme.name == "DW1" ? 1.0365 : 1.0;
    ch.outlet = scheme.name == "DW1" ? 0.9697 : 1.0;
    const double c_uniform = 500.0 * (1.2 * angle * angle - 1.0);
    double tau = 0.0;
    double u[2] = {}, e[2] = {};
    for (const int k : {0, 1}) {
        const std::string name = k ? "equilibrium_q105" : "equilibrium";
        SCOPED_TRACE(name);
        if (k)
            ch.q *= 1.05;
        Model r(tag(name), ch.deck());
        ASSERT_TRUE(serves(r));
        const ChannelResult p = runChannel(r, ch);
        EXPECT_TRUE(r.error.empty()) << r.error;
        u[k] = p.mean(p.u, 0.05, 0.95);
        e[k] = p.mean(p.erosion, 0.05, 0.95);
        const double c_eq = e[k] / (1000.0 * ch.ws);
        double error = 0.0, uniform = 0.0, conc = p.inlet;
        for (int i = 1; i < ch.columns(); ++i) {
            const auto ui = static_cast<std::size_t>(i);
            const double here = p.erosion[ui] / (1000.0 * ch.ws);
            const double half = std::exp(-0.5 * ch.dx / ch.relaxation());
            const double centre = here + (conc - here) * half;
            conc = here + (centre - here) * half;
            error = std::max(error, std::abs(p.conc[ui] - centre) / c_eq);
            const double x = (i + 0.5) * ch.dx / ch.relaxation();
            uniform = std::max(uniform, std::abs(p.conc[ui] / c_eq - 1.0 + std::exp(-x)));
        }
        const double us = std::sqrt(kG * ch.depth() * ch.slope);
        EXPECT_LT(error, ch.bound());
        EXPECT_NEAR(p.mean(p.us, 0.05, 0.95), angle * us, 0.01 * us);
        if (k == 0) {
            EXPECT_NEAR(c_eq, c_uniform, 0.12 * c_uniform);
            tau = p.mean(p.tau, 0.05, 0.95) / ch.tau_c;
        }
        EXPECT_LT(p.mass_error, 1e-10);
        EXPECT_GE(p.low, 0.0);
        record(name, "profile_error", "of C_eq", error);
        record(name, "profile_error_for_mean_E", "of C_eq", uniform);
        record(name, "bound", "of C_eq", ch.bound());
        record(name, "mass_error", "relative", p.mass_error);
        record(name, "C_far", "mg/L", p.mean(p.conc, 0.8, 0.95));
        record(name, "C_eq", "mg/L", c_eq);
        record(name, "D_mean", "m", p.mean(p.depth, 0.05, 0.95));
        record(name, "U_mean", "m/s", u[k]);
        record(name, "US_mean", "m/s", p.mean(p.us, 0.05, 0.95));
        record(name, "TAU_mean", "Pa", p.mean(p.tau, 0.05, 0.95));
        record(name, "time_above", "fraction", p.mean(p.above, 0.05, 0.95));
        for (const int i : {20, 40, 60}) {
            const auto ui = static_cast<std::size_t>(i);
            const std::string at = "_x" + std::to_string(i * 10 + 5);
            record(name, "U" + at, "m/s", p.u[ui]);
            record(name, "US" + at, "m/s", p.us[ui]);
            record(name, "TAU" + at, "Pa", p.tau[ui]);
            record(name, "E" + at, "mg/m2/s", p.erosion[ui]);
        }
    }
    const double amplification = (e[1] / e[0] - 1.0) / (u[1] / u[0] - 1.0);
    const double expected = 1.5 * tau / (tau - 1.0);
    EXPECT_NEAR(amplification, expected, 0.1 * expected);
    record("equilibrium", "E_change_per_U_change", "-", amplification);
    record("equilibrium", "E_change_per_U_change_expected", "-", expected);
}

// ---------------------------------------------------------------------------
// Exchange with the network
// ---------------------------------------------------------------------------

// J1 takes 0.3 m3/s for 8 minutes, more than its pipe carries, spills onto the pan, and drains the
// pan afterwards; the pan infiltrates 100 mm/hr, which leaves the particles on its bed. A pollutant
// P with the feed and start of S and D is their twin in the 1D ledgers. Fed at 3.7 mg/L
// everywhere, the water that crosses must read 3.7 mg/L where it arrives. With a feed that rises from 0 to
// 8 mg/L and falls back, mesh, bed, network and outfall together hold the feed as exactly as the
// network's own ledger does. Tolerance 1e-9, that of test_2d_transport_s3.
TEST_P(ClosureMatrix, ParticlesCrossBetweenMeshAndNode) {
    for (const bool constant : {true, false}) {
        SCOPED_TRACE(constant ? "constant feed" : "changing feed");
        const std::string name = constant ? "_constant" : "_changing";
        const double c0 = constant ? 3.7 : 0.0;
        Grid g;
        g.dx = 2.5;
        g.bed = [](double, double) { return 0.5; };
        g.depth = [](double, double) { return 0.2; };
        g.seconds = 1200.0;
        g.options_2d = scheme.options + "RAINFALL_MODE NONE\n";
        std::ostringstream s;
        s << "[POLLUTANTS]\nP MG/L 0 0 0 0\n\n"
             "[REACTION_SPECIES]\nBULK S MG\nBULK D MG\nWALL B MG\n\n"
             "[REACTION_PIPES]\nRATE S 0\nRATE D 0\nRATE B 0\n\n"
             "[REACTION_TANKS]\nRATE S 0\nRATE D 0\n\n[REACTION_PARTICLES]\nS B\n\n"
             "[TIMESERIES]\nQ 0:00 0.3\nQ 0:08 0.3\nQ 0:08:05 0\nQ 0:20 0\n"
          << (constant ? "C 0:00 3.7\nC 0:20 3.7\n" : "C 0:00 0\nC 0:04 8\nC 0:08 0\nC 0:20 0\n")
          << "\n[INFLOWS]\nJ1 FLOW Q FLOW 1 1\nJ1 P C CONCEN 1 1\nJ1 S C CONCEN 1 1\n"
             "J1 D C CONCEN 1 1\n\n[2D_INITIAL_QUALITY]\n";
        for (const char* species : {"P", "S", "D"})
            s << "* " << species << " " << c0 << "\n";
        s << "\n[2D_INFILTRATION_DEFAULTS]\n* CONSTANT 100 - - - -\n\n";
        g.sections = s.str();
        g.after_mesh = "[2D_VERTEX_NODE_MAP]\n0 J1 0.7 1.0\n\n";
        Model r(tag("exchange" + name), gridDeck(g));
        ASSERT_TRUE(serves(r));
        const auto& ctx = r.eng->context();
        const auto j1 = static_cast<std::size_t>(swmm_node_index(r.e, "J1"));
        const auto o1 = static_cast<std::size_t>(swmm_node_index(r.e, "O1"));
        const double initial = r.rowTotal("S");
        double donor = 0.0, low = 0.0;
        while (r.step()) {
            low = std::min(low, r.lowest());
            if (!constant)
                continue;
            for (int c = 0; c < r.tr().n_cells; ++c)
                if (r.wet(c))
                    donor = std::max({donor, std::abs(r.conc("S", c) / c0 - 1.0),
                                      std::abs(r.conc("D", c) / c0 - 1.0)});
            if (ctx.nodes.depth[j1] > 0.01) // S is species 0 and D species 1 of 3
                for (const std::size_t k : {0, 1})
                    donor = std::max(donor,
                                     std::abs(ctx.reactions.msx_node_conc[3 * j1 + k] / c0 - 1.0));
        }
        EXPECT_TRUE(r.error.empty()) << r.error;
        EXPECT_GT(ctx.mass_balance_2d.coupling_1d_to_2d_in, 0.5) << "no spill onto the mesh";
        EXPECT_GT(ctx.mass_balance_2d.coupling_2d_to_1d_out, 0.5) << "no drain to the node";
        EXPECT_GE(low, 0.0);

        const auto& tr = r.tr();
        const auto row = static_cast<std::size_t>(tr.rowIndex("S"));
        const auto twin = static_cast<std::size_t>(tr.rowIndex("P"));
        const double bed = r.attachedTotal("B"), water = r.rowTotal("S");
        const double f = r.router().options().flow_2d_to_1d;
        const double gained = tr.gained_coupling[row], lost = tr.lost_coupling[row];
        const double mesh = std::abs(water + bed + lost - gained - initial) / (initial + gained);
        EXPECT_LT(mesh, 1e-9) << "mesh water and bed against the exchange ledgers";
        EXPECT_GT(bed, 0.01 * (initial + gained)) << "nothing settled";
        EXPECT_NEAR(gained, tr.gained_coupling[twin], 1e-9 * gained);
        EXPECT_NEAR(lost, tr.lost_coupling[twin], 1e-9 * lost);

        // ft3 mg/L from here on, as the network's ledgers.
        const auto& mb = ctx.mass_balance;
        const auto& led = ctx.reactions.msx_ledger;
        const double o1_load = ctx.nodes.stat_total_load[o1];
        double queued = 0.0;
        for (std::size_t k = 0; k < ctx.reactions.msx_coupling_queue.size(); k += 3)
            queued += ctx.reactions.msx_coupling_queue[k];
        EXPECT_NEAR(led.inflow[0], mb.qual_routing_ex_in[0], 1e-9 * led.inflow[0]);
        EXPECT_NEAR(led.outflow[0], mb.qual_routing_outflow[0], 1e-9 * led.outflow[0]);
        const double spill = std::abs(gained * f - (led.outflow[0] - o1_load)) / (gained * f);
        EXPECT_LT(spill, 1e-9) << "the mesh did not gain the spill the network booked";
        const double feed = led.inflow[0] - (lost * f - queued);
        const double stored = mb.qual_routing_final[0] - mb.qual_routing_init[0];
        const double system =
            feed - o1_load - stored - (water + bed - initial) * f - queued - led.flooding[0];
        const double network = led.inflow[0] - led.outflow[0] - led.flooding[0] - stored;
        EXPECT_LT(std::abs(system - network) / feed, 1e-9)
            << "the exchange added error to the network's own";
        if (constant)
            EXPECT_LT(donor, 1e-9);
        record("exchange" + name, "mesh_error", "relative", mesh);
        record("exchange" + name, "spill_error", "relative", spill);
        record("exchange" + name, "seam_error", "of feed", std::abs(system - network) / feed);
        record("exchange" + name, "network_own_error", "of feed", network / feed);
        if (constant)
            record("exchange" + name, "donor_error", "relative", donor);
        record("exchange" + name, "spill_volume", "m3", ctx.mass_balance_2d.coupling_1d_to_2d_in);
        record("exchange" + name, "drain_volume", "m3", ctx.mass_balance_2d.coupling_2d_to_1d_out);
        record("exchange" + name, "bed_share", "of mesh supply", bed / (initial + gained));
    }
}

// The exchange case runs under the network's default quality solver. EULERIAN_ARD does not hold a
// uniform concentration at a node that drains: fed at 3.7 mg/L for 8 minutes and then cut off, J1
// falls to 2.9 mg/L at one step and stays near 3.3, with no other water in the network. No particle,
// closure or exchange is involved: J1 is not coupled to the mesh here, and P is an ordinary
// pollutant. This records the present behaviour of a defect; when it is repaired the second value
// is 3.7 too.
TEST(ClosureExchange, EulerianArdDilutesADrainingNode) {
    double lowest[2] = {3.7, 3.7};
    const std::string solvers[2] = {"LEGACY", "EULERIAN_ARD"};
    for (const int k : {0, 1}) {
        SCOPED_TRACE(solvers[k]);
        Grid g;
        g.options = "QUALITY_SOLVER " + solvers[k] + "\n";
        g.options_2d = "RAINFALL_MODE NONE\n";
        g.sections = "[POLLUTANTS]\nP MG/L 0 0 0 0\n\n"
                     "[TIMESERIES]\nQ 0:00 0.3\nQ 0:08 0.3\nQ 0:08:05 0\nQ 0:20 0\n"
                     "C 0:00 3.7\nC 0:20 3.7\n\n"
                     "[INFLOWS]\nJ1 FLOW Q FLOW 1 1\nJ1 P C CONCEN 1 1\n\n";
        Model r("draining_node_" + solvers[k], gridDeck(g));
        ASSERT_TRUE(r.started) << r.error;
        const auto& ctx = r.eng->context();
        const auto j1 = static_cast<std::size_t>(swmm_node_index(r.e, "J1"));
        const auto stride = static_cast<std::size_t>(ctx.n_pollutants());
        double seconds = 0.0;
        while (r.step())
            if (++seconds > 60.0 && ctx.nodes.depth[j1] > 0.01)
                lowest[k] = std::min(lowest[k], ctx.nodes.conc[j1 * stride]);
        EXPECT_TRUE(r.error.empty()) << r.error;
        Record::get().add("draining_node", "cpu", solvers[k], "lowest_concentration", "mg/L",
                          lowest[k]);
    }
    EXPECT_NEAR(lowest[0], 3.7, 1e-9);
    EXPECT_LT(lowest[1], 3.5);
}

// ---------------------------------------------------------------------------
// Dam break
// ---------------------------------------------------------------------------

namespace {

/// 1 m of water released over 0.2 m in a closed flume of 100 m, for 60 s.
Grid damBreak(const Scheme& scheme, double tau_c) {
    Grid g;
    g.nx = 50;
    g.ny = 1;
    g.dx = 2.0;
    g.depth = [](double x, double) { return x < 50.0 ? 1.0 : 0.2; };
    g.seconds = 60.0;
    g.routing_step = 0.25;
    g.options_2d = scheme.options + "MAX_TIMESTEP 0.25\nRAINFALL_MODE NONE\n";
    g.sections = sediment(5e-3, 2500.0, tau_c, 1e7) + "\n";
    return g;
}

} // namespace

// No closed form: mass and signs are checked, and the shear each closure finds is recorded at five
// fixed columns with the erosion it drives, for a critical stress the wave exceeds widely and one
// near its peak.
TEST_P(ClosureMatrix, DamBreakErosionConservesMassAndIsRecorded) {
    for (const double tau_c : {2.0, 20.0}) {
        const std::string name = "dam_break_tauc" + std::to_string(static_cast<int>(tau_c));
        SCOPED_TRACE(name);
        Model r(tag(name), gridDeck(damBreak(scheme, tau_c)));
        ASSERT_TRUE(serves(r));
        const double total = r.attachedTotal("B");
        double mass = 0.0, low = 0.0;
        while (r.step()) {
            mass = std::max(mass, std::abs(r.rowTotal("S") + r.attachedTotal("B") - total) / total);
            low = std::min(low, r.lowest());
        }
        EXPECT_TRUE(r.error.empty()) << r.error;
        EXPECT_LT(mass, 1e-10);
        EXPECT_GE(low, 0.0);
        record(name, "mass_error", "relative", mass);
        record(name, "eroded", "kg", r.attachedTotal("ERODED") * 1e-3);
        record(name, "suspended_at_end", "kg", r.rowTotal("S") * 1e-3);
        for (const int i : {15, 22, 25, 30, 37}) {
            const auto mean = [&](const std::string& sum) {
                return (r.bed(sum, 2 * i) + r.bed(sum, 2 * i + 1)) /
                       (r.bed("T", 2 * i) + r.bed("T", 2 * i + 1));
            };
            const std::string at = "_x" + std::to_string(2 * i + 1);
            record(name, "U" + at, "m/s", mean("I_U"));
            record(name, "US" + at, "m/s", mean("I_US"));
            record(name, "TAU" + at, "Pa", mean("I_TAU"));
            record(name, "time_above" + at, "fraction", mean("T_UP"));
            record(name, "E" + at, "mg/m2/s", mean("ERODED"));
        }
    }
}

// ---------------------------------------------------------------------------
// Combinations
// ---------------------------------------------------------------------------

// Second order belongs to FULL_SWE. The other closures accept RECONSTRUCTION_ORDER 2 and run at
// first order, to the bit.
TEST(ClosureCombinations, SecondOrderDoesNothingOutsideFullSwe) {
    for (const std::string momentum : {"DIFFUSIVE_WAVE", "LOCAL_INERTIAL"})
        for (const std::string time : {"RK2", "HANCOCK"}) {
            SCOPED_TRACE(momentum + " " + time);
            Scheme scheme{"", "MOMENTUM_EQUATION " + momentum + "\n"};
            Model first("order1_" + momentum, gridDeck(damBreak(scheme, 2.0)));
            scheme.options += "RECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME " + time + "\n";
            Model second("order2_" + momentum + "_" + time, gridDeck(damBreak(scheme, 2.0)));
            ASSERT_TRUE(first.started && second.started) << first.error << second.error;
            first.finish();
            second.finish();
            EXPECT_EQ(first.surface().volume, second.surface().volume);
            EXPECT_EQ(first.tr().cell_mass, second.tr().cell_mass);
            EXPECT_EQ(first.tr().attached_density, second.tr().attached_density);
        }
}

// Over an aquifer RK2 carries neither the particle rules nor the attached species and hydraulic
// variables of a reaction. It says so and names the scheme that does; every other one runs.
TEST(ClosureCombinations, OnlyRk2RefusesSedimentOverAnAquifer) {
    const std::string kinetics = sediment(1e-3, 0.0, 1.0, 0.0);
    std::string no_pairs = kinetics;
    const std::string pairs = "[REACTION_PARTICLES]\nS B\n\n";
    no_pairs.erase(no_pairs.find(pairs), pairs.size());
    for (const Scheme& scheme : kSchemes)
        for (const bool particles : {true, false}) {
            SCOPED_TRACE(scheme.name + (particles ? " particles" : " no particles"));
            Grid g;
            g.options_2d = scheme.options;
            g.sections = (particles ? kinetics : no_pairs) + "* S 4\n\n";
            g.after_mesh = "[2D_AQUIFER_OPTIONS]\nCLOSURE CLOSED_FORM\nNODE_ENROLMENT ROWS\n\n"
                           "[2D_AQUIFER]\n* 36.0 1.0 0.45 0.10 2.0 HG0 0.2\n\n";
            Model r("aquifer_" + scheme.name + (particles ? "_particles" : ""), gridDeck(g));
            EXPECT_EQ(r.started, scheme.name != "SWE2_RK2") << r.error;
            if (!r.started) {
                EXPECT_NE(
                    r.error.find(particles ? "[REACTION_PARTICLES]" : "RK2 surface reactions"),
                    std::string::npos)
                    << r.error;
                EXPECT_NE(r.error.find("ORDER2_TIME_SCHEME HANCOCK"), std::string::npos) << r.error;
                RecordProperty(particles ? "particles" : "kinetics", r.error);
            }
        }
}

// ---------------------------------------------------------------------------
// What moves the shear stress of steady uniform flow
// ---------------------------------------------------------------------------

namespace {

/// The channel's shear stress and erosion over uniform flow's, away from its ends.
std::pair<double, double> shearOfUniformFlow(const std::string& tag, Channel ch) {
    ch.length = 40.0 * ch.dx;
    ch.seconds = 900.0;
    ch.tau_c = ch.tau() / 1.2;
    ch.m = 500.0;
    ch.store = 1e7;
    Model r(tag, ch.deck());
    EXPECT_TRUE(r.started) << r.error;
    if (!r.started)
        return {};
    const ChannelResult p = runChannel(r, ch);
    EXPECT_TRUE(r.error.empty()) << r.error;
    return {p.mean(p.tau, 0.25, 0.75) / ch.tau(), p.mean(p.erosion, 0.25, 0.75) / 100.0};
}

} // namespace

// On a mesh whose bed drops by a fifth of the depth in one column the two triangles of the column
// hold different depths, and the shear stress is not uniform flow's. The error belongs to the mesh:
// it at least halves (to within 20 %) from a drop of 0.2 to one of 0.1 depths, and again to 0.05.
// The diffusive wave tends to its own value (above), 1.0365^2 = 1.0743, and runs without its floor.
TEST(ClosureShear, StressErrorFallsWithTheBedDropPerCell) {
    for (const Scheme& scheme : kSchemes) {
        SCOPED_TRACE(scheme.name);
        const bool diffusive = scheme.name == "DW1";
        double last = 0.0;
        for (const double dx : {4.0, 2.0, 1.0}) {
            Channel ch;
            ch.dx = dx;
            ch.options = scheme.options + (diffusive ? "FLUX_DH_EPS 0\n" : "");
            const std::string drop = std::to_string(static_cast<int>(dx * 5.0));
            const auto [tau, erosion] =
                shearOfUniformFlow("bed_drop" + drop + "_" + scheme.name, ch);
            Record::get().add("bed_drop", "cpu", scheme.name, "TAU_drop" + drop + "%",
                              "of uniform flow", tau);
            Record::get().add("bed_drop", "cpu", scheme.name, "E_drop" + drop + "%",
                              "of uniform flow", erosion);
            const double error = std::abs(tau - (diffusive ? 1.0743 : 1.0));
            if (last > 0.0)
                EXPECT_LT(error, 0.6 * last) << "dx " << dx;
            last = error;
        }
    }
}

// FLUX_DH_EPS (4 mm) linearises the diffusive flux where the water surface drops less than that
// between two cells, which conveys less than Manning's law. On a slope of 0.001 the surface drops
// 1.7 to 3.3 mm between the cells of a 5 m mesh: the water runs deeper and slower, and a bed at 1.2
// times the critical stress erodes a fraction of what it does without the floor. This records the
// present behaviour.
TEST(ClosureShear, DiffusiveWaveFloorLowersTheStressOnAMildSlope) {
    double tau[2] = {}, erosion[2] = {};
    for (const bool floor : {false, true}) {
        Channel ch;
        ch.slope = 1e-3;
        ch.options = kSchemes[0].options + (floor ? "" : "FLUX_DH_EPS 0\n");
        const std::string scheme = floor ? "DW1" : "DW1_no_floor";
        std::tie(tau[floor], erosion[floor]) = shearOfUniformFlow("mild_slope_" + scheme, ch);
        Record::get().add("mild_slope", "cpu", scheme, "TAU", "of uniform flow", tau[floor]);
        Record::get().add("mild_slope", "cpu", scheme, "E", "of uniform flow", erosion[floor]);
    }
    EXPECT_LT(tau[1], 0.9 * tau[0]);
    EXPECT_LT(erosion[1], 0.5 * erosion[0]);
}

/**
 * @file test_fv_friction_law.cpp
 * @brief FV_FRICTION: Darcy-Weisbach friction of ordinary conduits under the finite volume solver.
 *
 * The roughness length of a conduit is derived from its Manning n so the two laws agree in fully
 * rough flow at full depth. The tests check that derivation, the friction factor kernel, that the
 * default (and an explicit MANNING) leaves results bit-identical, and that a mild uniform reach
 * settles at the depth whose Colebrook-White friction slope equals the bed slope.
 *
 * Decks, reports and binary outputs are written under fv_friction_law_out in the test working directory for review.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_model.h>

#include "../../src/engine/core/Constants.hpp"
#include "../../src/engine/hydraulics/fv/FvKernels.hpp"

namespace fs = std::filesystem;
namespace k = openswmm::fv::kernels;
using openswmm::constants::GRAVITY;
using openswmm::constants::PHI;

namespace {

const char* const kOutDir = "fv_friction_law_out";

std::string outPath(const std::string& name) {
    fs::create_directories(kOutDir);
    return (fs::path(kOutDir) / name).string();
}

constexpr double kFtPerM = 1.0 / 0.3048;
constexpr double kN = 0.013;     // Manning n of every conduit
constexpr double kWidth = 1.0;   // m
constexpr double kHeight = 1.0;  // m
constexpr double kSlope = 0.002; // mild: the flow is subcritical, so C1 is uniform once it is
                                 // beyond the drawdown of the free outfall 1500 m below it

// A steady 0.5 m3/s down two 1 m wide open rectangular conduits at a 0.2 % slope.
std::string channelModel(const std::string& extra) {
    std::ostringstream ss;
    ss << "[OPTIONS]\n"
          "FLOW_UNITS           CMS\n"
          "FLOW_ROUTING         FV\n"
          "START_DATE           01/01/2026\n"
          "START_TIME           00:00:00\n"
          "END_DATE             01/01/2026\n"
          "END_TIME             04:00:00\n"
          "REPORT_STEP          00:05:00\n"
          "ROUTING_STEP         1\n"
          "FV_CELL_LENGTH       5\n"
       << extra
       << "\n[JUNCTIONS]\n;;Name Elev MaxDepth InitDepth\n"
          "J1  4.0  3  0\n"
          "J2  3.0  3  0\n"
          "\n[OUTFALLS]\n;;Name Elev Type Gated\nOUT  0.0  FREE NO\n"
          "\n[CONDUITS]\n;;Name From To Length N Z1 Z2\n"
          "C1  J1  J2    500  0.013  0  0\n"
          "C2  J2  OUT  1500  0.013  0  0\n"
          "\n[XSECTIONS]\n;;Link Shape G1 G2 G3 G4 Barrels\n"
          "C1  RECT_OPEN  1.0  1.0  0  0\n"
          "C2  RECT_OPEN  1.0  1.0  0  0\n"
          "\n[INFLOWS]\n;;Node Constituent TimeSeries Type Mfactor Sfactor Baseline\n"
          "J1  FLOW  \"\"  FLOW  1.0  1.0  0.5\n";
    return ss.str();
}

struct Reach {
    bool ok = false;
    double q = 0.0; ///< C1 flow at the end of the run, m3/s
    double y = 0.0; ///< C1 depth at the end of the run, m
};

Reach runChannel(const std::string& base, const std::string& extra) {
    Reach r;
    const std::string inp = outPath(base + ".inp");
    {
        std::ofstream f(inp);
        f << channelModel(extra);
    }
    SWMM_Engine e = swmm_engine_create();
    if (swmm_engine_open(e, inp.c_str(), outPath(base + ".rpt").c_str(),
                         outPath(base + ".out").c_str(), nullptr) != 0) {
        ADD_FAILURE() << "open failed: " << swmm_get_last_error_msg(e);
        swmm_engine_destroy(e);
        return r;
    }
    EXPECT_EQ(swmm_engine_initialize(e), 0) << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_start(e, 1), 0) << swmm_get_last_error_msg(e);
    const int c1 = swmm_link_index(e, "C1");
    EXPECT_GE(c1, 0);
    double elapsed = 0.0;
    do {
        if (swmm_engine_step(e, &elapsed) != 0) {
            ADD_FAILURE() << "step failed: " << swmm_get_last_error_msg(e);
            break;
        }
        if (elapsed > 0.0) {
            swmm_link_get_flow(e, c1, &r.q);
            swmm_link_get_depth(e, c1, &r.y);
        }
    } while (elapsed > 0.0);
    swmm_engine_end(e);
    swmm_engine_destroy(e);
    r.ok = true;
    return r;
}

std::string fileBytes(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

double roughFactor() {
    return GRAVITY * (kN / PHI) * (kN / PHI);
}

// Friction slope of the reach's state under each law (internal units).
double manningSlope(double u, double r) {
    return roughFactor() * u * u / (GRAVITY * r * std::cbrt(r));
}
double darcySlope(double u, double r, double ks) {
    return k::frictionFactorDW(u, r, ks) * u * u / (8.0 * GRAVITY * r);
}

} // namespace

TEST(FvFrictionKernel, DerivedLengthReproducesManningWhenFullAndFullyRough) {
    for (const double r_full : {0.25, 1.0, 4.0}) {
        const double ks = k::roughnessLengthOfManning(roughFactor(), r_full);
        ASSERT_GT(ks, 0.0);
        EXPECT_LT(ks, r_full);
        const double f_manning = 8.0 * roughFactor() / std::cbrt(r_full);
        // A speed high enough that the smooth-wall term of the factor vanishes.
        EXPECT_NEAR(k::frictionFactorDW(1.0e6, r_full, ks), f_manning, 1.0e-4 * f_manning);
    }
    EXPECT_EQ(k::roughnessLengthOfManning(0.0, 1.0), 0.0);
    EXPECT_EQ(k::roughnessLengthOfManning(roughFactor(), 0.0), 0.0);
}

TEST(FvFrictionKernel, FactorIsFiniteAndFallsWithReynoldsNumber) {
    const double r = 0.5, ks = 0.005;
    EXPECT_EQ(k::frictionFactorDW(0.0, r, ks), 0.0);
    EXPECT_EQ(k::frictionGammaDW(1.0, 0.0, ks), 0.0);
    double last = k::frictionFactorDW(1.0e-7, r, ks);
    EXPECT_NEAR(last, 64.0 / (4.0 * r * 1.0e-7 / openswmm::constants::VISCOS), 1.0e-9 * last);
    for (double u = 1.0e-6; u < 1.0e3; u *= 1.5) {
        const double f = k::frictionFactorDW(u, r, ks);
        EXPECT_LE(f, last) << "u = " << u;
        last = f;
    }
    // A film of water over a rough wall: the relative-roughness cap keeps the factor finite.
    const double f_film = k::frictionFactorDW(5.0, 1.0e-4, 0.01);
    EXPECT_TRUE(std::isfinite(f_film));
    EXPECT_LT(f_film, 1.0);
}

TEST(FvFriction, ManningIsBitIdenticalToAbsent) {
    const auto a = runChannel("absent", "");
    const auto b = runChannel("manning", "FV_FRICTION          MANNING\n");
    ASSERT_TRUE(a.ok && b.ok);
    EXPECT_EQ(fileBytes(outPath("absent.out")), fileBytes(outPath("manning.out")));
}

TEST(FvFriction, UniformReachSettlesOnTheSelectedLaw) {
    const auto mn = runChannel("uniform_manning", "");
    const auto dw = runChannel("uniform_darcy", "FV_FRICTION          DARCY_WEISBACH\n");
    ASSERT_TRUE(mn.ok && dw.ok);
    EXPECT_NEAR(mn.q, 0.5, 0.005);
    EXPECT_NEAR(dw.q, 0.5, 0.005);

    const double r_full = kWidth * kHeight / (kWidth + 2.0 * kHeight) * kFtPerM;
    const double ks = k::roughnessLengthOfManning(roughFactor(), r_full);
    auto state = [](const Reach& s, double* u, double* r) {
        *u = s.q / (kWidth * s.y) * kFtPerM;
        *r = kWidth * s.y / (kWidth + 2.0 * s.y) * kFtPerM;
    };
    double u = 0.0, r = 0.0;
    state(mn, &u, &r);
    EXPECT_NEAR(manningSlope(u, r), kSlope, 0.03 * kSlope);
    state(dw, &u, &r);
    EXPECT_NEAR(darcySlope(u, r, ks), kSlope, 0.03 * kSlope);
    // Part full the derived roughness length resists a little less than Manning's n: the reach
    // runs shallower by millimetres, more than the solver's noise.
    EXPECT_LT(dw.y, mn.y - 0.001);
    RecordProperty("manning_depth_m", std::to_string(mn.y));
    RecordProperty("darcy_depth_m", std::to_string(dw.y));
    std::printf("uniform depth: Manning %.4f m, Darcy-Weisbach %.4f m (ks %.3f mm)\n", mn.y, dw.y,
                ks / kFtPerM * 1000.0);
}

TEST(FvFriction, UnknownLawIsRejected) {
    const std::string inp = outPath("bad_law.inp");
    {
        std::ofstream f(inp);
        f << channelModel("FV_FRICTION          CHEZY\n");
    }
    SWMM_Engine e = swmm_engine_create();
    EXPECT_NE(swmm_engine_open(e, inp.c_str(), outPath("bad_law.rpt").c_str(),
                               outPath("bad_law.out").c_str(), nullptr),
              0);
    swmm_engine_destroy(e);
}

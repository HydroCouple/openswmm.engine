/**
 * @file test_conduit_bed.cpp
 * @brief [REACTION_BED]: deposits that take up room in a conduit, and the friction of a section
 *        whose perimeter is part wall and part bed.
 *
 * A WALL species listed in [REACTION_BED] is turned into a flat bed by its bulk density; the
 * finite volume solver then routes through the conduit's section cut off at that bed. The tests
 * check the bed height against the closed-form geometry of each supported shape, that the cut
 * leaves the attached mass and the water in place alone, that the bed follows a growing deposit,
 * the refusals, and the wall-and-bed friction factor.
 *
 * Decks, reaction files, reports and outputs are written under conduit_bed_out in the test
 * working directory for review.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include <openswmm/engine/openswmm_engine.h>

#include "core/Constants.hpp"
#include "core/SWMMEngine.hpp"
#include "hydraulics/fv/FvKernels.hpp"
#include "transport/components/ReactionModule/ReactionGeometry.hpp"

namespace fs = std::filesystem;
namespace k = openswmm::fv::kernels;

namespace {

const char* const kOutDir = "conduit_bed_out";
constexpr double kFtPerM = 1.0 / 0.3048;
constexpr double kPi = 3.14159265358979323846;
constexpr double kDensity = 1.6e6; // mg/L, 1600 kg/m3
constexpr double kLength = 100.0;  // m

std::string outPath(const std::string& name) {
    fs::create_directories(kOutDir);
    return (fs::path(kOutDir) / name).string();
}

// One conduit from a junction with a steady 0.2 m3/s inflow to a free outfall.
std::string deck(const std::string& rxn, const std::string& xsect, const std::string& options) {
    std::ostringstream ss;
    ss << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING FV\n"
          "START_DATE 01/01/2026\nSTART_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 01:00:00\n"
          "ROUTING_STEP 2\nREPORT_STEP 00:10:00\nFV_CELL_LENGTH 10\n"
       << options
       << "\n[JUNCTIONS]\nJ1 1.0 4 0 0 0\n"
          "\n[OUTFALLS]\nOUT 0.9 FREE NO\n"
          "\n[CONDUITS]\nC1 J1 OUT 100 0.013 0 0 0\n"
          "\n[XSECTIONS]\nC1 "
       << xsect
       << "\n\n[INFLOWS]\nJ1 FLOW \"\" FLOW 1.0 1.0 0.2\n"
          "\n[PROCESS_COMPONENTS]\norg.hydrocouple.openswmm.reactions config=\""
       << rxn << "\"\n\n[REPORT]\nINPUT NO\n";
    return ss.str();
}

// A bed species BED that gains `rate` mg/m2/s and starts at `initial` mg/m2 on C1.
std::string reactions(double initial, double rate, double grain, const std::string& extra = "") {
    std::ostringstream ss;
    ss.precision(17);
    ss << "[REACTION_OPTIONS]\nCOUPLING FULL\nRATE_UNITS SEC\nWALL_GEOMETRY YES\nAREA_UNITS M2\n"
          "[REACTION_SPECIES]\nBULK XQ MG\nBULK XU MG\nBULK XRH MG\nBULK XFF MG\nBULK XUS MG\n"
          "WALL BED MG\n"
          "[REACTION_COEFFICIENTS]\nCONSTANT K "
       << rate
       << "\n[REACTION_PIPES]\nFORMULA XQ Q\nFORMULA XU U\nFORMULA XRH RH\nFORMULA XFF FF\n"
          "FORMULA XUS US\nRATE BED K\n"
          "[REACTION_BED]\nBED "
       << kDensity << " " << grain << "\n[REACTION_QUALITY]\nLINK C1 BED " << initial << "\n"
       << extra;
    return ss.str();
}

struct BedRun {
    bool started = false;
    double bed_height = 0.0;                     ///< m
    double bed_width = 0.0;                      ///< m
    double bed_ks = 0.0;                         ///< m
    double y_full = 0.0;                         ///< m, of the section in place at the end
    double a_full = 0.0;                         ///< m2
    double density = 0.0;                        ///< mg/m2, BED on C1 at the end
    double mass = 0.0;                           ///< mg, attached inventory of BED at the end
    double depth = 0.0;                          ///< m, C1 water depth at the end
    double q = 0, u = 0, rh = 0, ff = 0, us = 0; ///< the reaction variables at the end
    double max_height = 0.0;                     ///< m, highest bed seen
    int height_changes = 0;
    std::string error;
};

BedRun run(const std::string& base, const std::string& rxn_text, const std::string& xsect,
           const std::string& options = "") {
    BedRun r;
    const std::string inp = outPath(base + ".inp");
    {
        std::ofstream(outPath(base + ".rxn")) << rxn_text;
        std::ofstream(inp) << deck(base + ".rxn", xsect, options);
    }
    SWMM_Engine e = swmm_engine_create();
    int rc = swmm_engine_open(e, inp.c_str(), outPath(base + ".rpt").c_str(),
                              outPath(base + ".out").c_str(), nullptr);
    if (rc == 0)
        rc = swmm_engine_initialize(e);
    if (rc == 0)
        rc = swmm_engine_start(e, 1);
    if (rc != 0) {
        r.error = swmm_get_last_error_msg(e);
        for (const auto& msg : static_cast<openswmm::SWMMEngine*>(e)->context().errors)
            r.error += " | " + msg;
        swmm_engine_destroy(e);
        return r;
    }
    r.started = true;
    const auto& ctx = static_cast<openswmm::SWMMEngine*>(e)->context();
    double elapsed = 0.0, last = 0.0;
    do {
        if (swmm_engine_step(e, &elapsed) != 0) {
            ADD_FAILURE() << "step failed: " << swmm_get_last_error_msg(e);
            break;
        }
        const double h = ctx.reactions.bed_height.empty() ? 0.0 : ctx.reactions.bed_height[0];
        if (h != last)
            ++r.height_changes;
        last = h;
        r.max_height = std::max(r.max_height, h / kFtPerM);
        if (elapsed > 0.0) {
            const auto& x = ctx.reactions.msx_link_conc;
            r.q = x[0], r.u = x[1], r.rh = x[2], r.ff = x[3], r.us = x[4], r.density = x[5];
            r.depth = ctx.links.depth[0] / kFtPerM;
        }
    } while (elapsed > 0.0);
    r.bed_height = ctx.reactions.bed_height[0] / kFtPerM;
    r.bed_width = ctx.reactions.bed_width[0] / kFtPerM;
    r.bed_ks = ctx.reactions.bed_ks[0] / kFtPerM;
    r.y_full = ctx.links.xsect_y_full[0] / kFtPerM;
    r.a_full = ctx.links.xsect_a_full[0] / (kFtPerM * kFtPerM);
    r.mass = openswmm::transport::reactionAttachedMass(ctx, 5);
    swmm_engine_end(e);
    swmm_engine_destroy(e);
    return r;
}

// Area of a circle of diameter d below height z.
double segment(double d, double z) {
    const double rad = 0.5 * d, theta = 2.0 * std::acos(1.0 - z / rad);
    return 0.5 * rad * rad * (theta - std::sin(theta));
}

// mg/m2 on a reference wall `perimeter` wide that makes a bed of cross-section `area`.
double densityFor(double area, double perimeter) {
    return area * kDensity * 1000.0 / perimeter; // 1000 L per m3
}

} // namespace

TEST(ConduitBed, CircularBedHasTheHeightOfItsDeposit) {
    const double d = 1.0, z = 0.15;
    const double initial = densityFor(segment(d, z), kPi * d);
    const BedRun r = run("circular", reactions(initial, 0.0, 0.002), "CIRCULAR 1.0 0 0 0");
    ASSERT_TRUE(r.started) << r.error;
    EXPECT_NEAR(r.bed_height, z, 0.0025 * d + 1e-9); // installed in steps of 0.5 % of the depth
    EXPECT_NEAR(r.bed_width, 2.0 * std::sqrt(r.bed_height * (d - r.bed_height)), 1e-6);
    EXPECT_NEAR(r.bed_ks, 2.5 * 0.002, 1e-9);
    // The section in place is the circle above the bed.
    EXPECT_NEAR(r.y_full, d - r.bed_height, 1e-6);
    EXPECT_NEAR(r.a_full, kPi * d * d / 4.0 - segment(d, r.bed_height), 2e-4);
    // The cut leaves the deposit alone: the density still refers to the clean wall.
    EXPECT_NEAR(r.density, initial, 1e-9 * initial);
    EXPECT_NEAR(r.mass, initial * kPi * d * kLength, 1e-6 * r.mass);
    EXPECT_EQ(r.height_changes, 1);
}

// Under EULERIAN_ARD the deposit is held per cell; the bed is cut from the conduit's total.
TEST(ConduitBed, CircularBedUnderTheEulerianQualitySolver) {
    const double d = 1.0, z = 0.15;
    const double initial = densityFor(segment(d, z), kPi * d);
    const BedRun r = run("circular_ard", reactions(initial, 0.0, 0.002), "CIRCULAR 1.0 0 0 0",
                         "QUALITY_SOLVER EULERIAN_ARD\n");
    ASSERT_TRUE(r.started) << r.error;
    EXPECT_NEAR(r.bed_height, z, 0.0025 * d + 1e-9);
    EXPECT_NEAR(r.a_full, kPi * d * d / 4.0 - segment(d, r.bed_height), 2e-4);
    EXPECT_NEAR(r.mass, initial * kPi * d * kLength, 1e-6 * r.mass);
}

TEST(ConduitBed, RectangularAndTrapezoidalBeds) {
    {
        // 1.2 m wide closed box, bed 0.2 m deep.
        const BedRun r =
            run("rect_closed", reactions(densityFor(1.2 * 0.2, 2.0 * (1.2 + 1.0)), 0, 0.002),
                "RECT_CLOSED 1.0 1.2 0 0");
        ASSERT_TRUE(r.started) << r.error;
        EXPECT_NEAR(r.bed_height, 0.2, 0.0025 + 1e-9);
        EXPECT_NEAR(r.bed_width, 1.2, 1e-6);
        EXPECT_NEAR(r.a_full, 1.2 * (1.0 - r.bed_height), 2e-4);
    }
    {
        // Open trapezoid, 1 m bottom, side slopes 1 and 2 (run over rise), 1.5 m deep; bed 0.3 m.
        const double b = 1.0, s1 = 1.0, s2 = 2.0, h = 1.5, z = 0.3;
        const double area = (b + 0.5 * (s1 + s2) * z) * z;
        const double perimeter = b + h * (std::sqrt(1 + s1 * s1) + std::sqrt(1 + s2 * s2));
        const BedRun r = run("trapezoid", reactions(densityFor(area, perimeter), 0, 0.002),
                             "TRAPEZOIDAL 1.5 1.0 1.0 2.0");
        ASSERT_TRUE(r.started) << r.error;
        EXPECT_NEAR(r.bed_height, z, 0.0025 * h + 1e-9);
        EXPECT_NEAR(r.bed_width, b + (s1 + s2) * r.bed_height, 1e-6);
        const double zi = r.bed_height;
        EXPECT_NEAR(r.a_full, (b + 0.5 * (s1 + s2) * h) * h - (b + 0.5 * (s1 + s2) * zi) * zi,
                    5e-4);
    }
}

TEST(ConduitBed, BedFollowsAGrowingDeposit) {
    // From nothing towards 0.25 m in the hour; the deposit grows only on the wetted wall.
    const double d = 1.0;
    const double rate = densityFor(segment(d, 0.25), kPi * d) / 3600.0;
    const BedRun r = run("growing", reactions(0.0, rate, 0.002), "CIRCULAR 1.0 0 0 0");
    ASSERT_TRUE(r.started) << r.error;
    EXPECT_GT(r.height_changes, 8); // re-cut many times on the way up
    EXPECT_EQ(r.max_height, r.bed_height);
    // The height is the closed-form height of the deposit the run ended with.
    double lo = 0.0, hi = d;
    for (int i = 0; i < 60; ++i) {
        const double mid = 0.5 * (lo + hi);
        (densityFor(segment(d, mid), kPi * d) < r.density ? lo : hi) = mid;
    }
    EXPECT_NEAR(r.bed_height, lo, 0.0075 * d + 1e-9);
    EXPECT_GT(r.bed_height, 0.1);
}

TEST(ConduitBed, BedIsCappedAtFourFifthsOfTheDepth) {
    const double d = 1.0;
    const BedRun r =
        run("capped", reactions(densityFor(0.99 * kPi * d * d / 4.0, kPi * d), 0, 0.002),
            "CIRCULAR 1.0 0 0 0");
    ASSERT_TRUE(r.started) << r.error;
    EXPECT_NEAR(r.bed_height, 0.8 * d, 1e-9);
}

TEST(ConduitBed, WithoutBedSpeciesNothingChanges) {
    const std::string none =
        "[REACTION_OPTIONS]\nCOUPLING FULL\nRATE_UNITS SEC\nWALL_GEOMETRY YES\nAREA_UNITS M2\n"
        "[REACTION_SPECIES]\nBULK XQ MG\nBULK XU MG\nBULK XRH MG\n"
        "BULK XFF MG\nBULK XUS MG\nWALL BED MG\n"
        "[REACTION_PIPES]\nFORMULA XQ Q\nFORMULA XU U\nFORMULA XRH RH\n"
        "FORMULA XFF FF\nFORMULA XUS US\nRATE BED 0\n"
        "[REACTION_QUALITY]\nLINK C1 BED 1.0e7\n";
    const std::string inp = outPath("no_bed.inp");
    std::ofstream(outPath("no_bed.rxn")) << none;
    std::ofstream(inp) << deck("no_bed.rxn", "CIRCULAR 1.0 0 0 0", "");
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), outPath("no_bed.rpt").c_str(),
                               outPath("no_bed.out").c_str(), nullptr),
              0);
    ASSERT_EQ(swmm_engine_initialize(e), 0);
    ASSERT_EQ(swmm_engine_start(e, 1), 0);
    double elapsed = 0.0;
    do {
        ASSERT_EQ(swmm_engine_step(e, &elapsed), 0);
    } while (elapsed > 0.0);
    const auto& ctx = static_cast<openswmm::SWMMEngine*>(e)->context();
    EXPECT_TRUE(ctx.reactions.bed_height.empty());
    EXPECT_TRUE(ctx.xsect_runtime_changed_links.empty());
    EXPECT_NEAR(ctx.links.xsect_y_full[0], 1.0 * kFtPerM, 1e-9);
    swmm_engine_end(e);
    swmm_engine_destroy(e);
}

TEST(ConduitBed, Refusals) {
    const std::string ok = reactions(1.0e6, 0.0, 0.002);
    EXPECT_FALSE(run("refuse_dynwave", ok, "CIRCULAR 1.0 0 0 0", "FLOW_ROUTING DYNWAVE\n").started);
    const BedRun egg = run("refuse_egg", ok, "EGG 1.0 0 0 0");
    EXPECT_FALSE(egg.started);
    EXPECT_NE(egg.error.find("REACTION_BED"), std::string::npos) << egg.error;
    // A BULK species, a missing grain size, a nonpositive density, a duplicate row.
    const std::string base = "[REACTION_OPTIONS]\nCOUPLING FULL\nRATE_UNITS SEC\n"
                             "WALL_GEOMETRY YES\nAREA_UNITS M2\n"
                             "[REACTION_SPECIES]\nBULK XQ MG\nWALL BED MG\n"
                             "[REACTION_PIPES]\nRATE XQ 0\nRATE BED 0\n[REACTION_BED]\n";
    EXPECT_FALSE(run("refuse_bulk", base + "XQ 1.6e6 0.002\n", "CIRCULAR 1.0 0 0 0").started);
    EXPECT_FALSE(run("refuse_items", base + "BED 1.6e6\n", "CIRCULAR 1.0 0 0 0").started);
    EXPECT_FALSE(run("refuse_density", base + "BED 0 0.002\n", "CIRCULAR 1.0 0 0 0").started);
    // Without WALL_GEOMETRY a density has no area to make a mass of.
    EXPECT_FALSE(run("refuse_no_geometry",
                     "[REACTION_OPTIONS]\nRATE_UNITS SEC\n[REACTION_SPECIES]\nBULK XQ MG\n"
                     "WALL BED MG\n[REACTION_PIPES]\nRATE XQ 0\nRATE BED 0\n"
                     "[REACTION_BED]\nBED 1.6e6 0.002\n",
                     "CIRCULAR 1.0 0 0 0")
                     .started);
    EXPECT_FALSE(
        run("refuse_duplicate", base + "BED 1.6e6 0.002\nBED 1.6e6 0.002\n", "CIRCULAR 1.0 0 0 0")
            .started);
}

TEST(ConduitBedFriction, KernelWeightsWallAndBedByPerimeter) {
    const double u = 3.0, r = 0.6,
                 rf = openswmm::constants::GRAVITY * (0.013 / 1.486) * (0.013 / 1.486);
    const double f_wall = 8.0 * rf / std::cbrt(r), f_bed = k::frictionFactorDW(u, r, 0.02);
    const double a = 2.0, perimeter = a / r;
    auto factor = [&](double width, double ks_wall) {
        return k::frictionGammaBed(u, r, a, rf, ks_wall, width, 0.02) * 8.0 * r / u;
    };
    EXPECT_NEAR(factor(0.0, 0.0), f_wall, 1e-12);
    EXPECT_NEAR(factor(perimeter, 0.0), f_bed, 1e-12);
    EXPECT_NEAR(factor(10.0 * perimeter, 0.0), f_bed, 1e-12); // never more than the whole perimeter
    EXPECT_NEAR(factor(0.25 * perimeter, 0.0), 0.75 * f_wall + 0.25 * f_bed, 1e-12);
    // A Darcy-Weisbach wall takes its own roughness length.
    EXPECT_NEAR(factor(0.25 * perimeter, 0.001),
                0.75 * k::frictionFactorDW(u, r, 0.001) + 0.25 * f_bed, 1e-12);
    EXPECT_EQ(k::frictionGammaBed(u, 0.0, a, rf, 0.0, 1.0, 0.02), 0.0);
}

TEST(ConduitBedFriction, RoughBedSlowsTheFlowAndReactionsReadTheCompositeFactor) {
    const double d = 1.0;
    const double initial = densityFor(segment(d, 0.15), kPi * d);
    const BedRun fine = run("bed_fine", reactions(initial, 0.0, 0.0002), "CIRCULAR 1.0 0 0 0");
    const BedRun coarse = run("bed_coarse", reactions(initial, 0.0, 0.02), "CIRCULAR 1.0 0 0 0");
    ASSERT_TRUE(fine.started && coarse.started) << fine.error << coarse.error;
    EXPECT_EQ(fine.bed_height, coarse.bed_height);
    EXPECT_GT(coarse.depth, fine.depth + 0.002); // same flow, rougher bed: deeper
    EXPECT_GT(coarse.ff, fine.ff);
    for (const BedRun* r : {&fine, &coarse}) {
        // FF from the variables the expressions read: Manning on the wall, the bed's roughness
        // length on its share of the perimeter (Q/U)/RH.
        const double rf = openswmm::constants::GRAVITY * (0.013 / 1.486) * (0.013 / 1.486);
        const double u = r->u * kFtPerM, rh = r->rh * kFtPerM;
        const double f_wall = 8.0 * rf / std::cbrt(rh);
        const double share = r->bed_width / ((r->q / r->u) / r->rh);
        const double f =
            f_wall + share * (k::frictionFactorDW(u, rh, r->bed_ks * kFtPerM) - f_wall);
        EXPECT_NEAR(r->ff, f, 1e-4 * f);
        EXPECT_NEAR(r->us, r->u * std::sqrt(r->ff / 8.0), 1e-9 * r->us);
    }
}

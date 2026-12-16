// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_2d_lake_at_rest_order2.cpp
 * @brief RECONSTRUCTION_ORDER 2 keeps a lake at rest on walled strips (issue #228).
 *
 * The reporter's 25 m x 2 m strips (flat bed and the SWASHES immersed bump; every triangle touches
 * a wall) start exactly at rest under FULL_SWE with second-order reconstruction. The reflecting
 * wall flux reads each wall cell's state reconstructed at the wall face midpoint, which the
 * Barth-Jespersen limiter did not bound: the surface left rest from rounding level and reached
 * 0.19 m and 1.3 m/s by 200 s. Every routing step must now hold the surface and velocity at
 * rounding level. The working directory is tests/unit/engine/data.
 *
 * Reopened: the SWASHES emerged bump on 50 x 4 squares puts the shoreline on cell edges, so the
 * wet cells beside the dry crest run at order 2 with two wet neighbors. The plane through two
 * neighbors is an exact interpolant, and on the skewed stencil the connected face midpoints lie
 * outside the hull of its data, so the face values took negative weights and the surface left
 * rest at 30 s, reaching 1e-2 m by 200 s. A shoreline cell now borrows its wet neighbors' wet
 * neighbors, so its plane is a least-squares fit again and still exact for a linear surface.
 * Drift is measured from each cell's own starting surface, which on the dry crest is its bed.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "platform_test_support.hpp"
#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_engine.h>

namespace {

struct Drift {
    bool ran = false;
    std::string error;
    double eta = 0.0;   ///< largest |surface - starting surface| over all cells and steps (m)
    double speed = 0.0; ///< largest cell speed over all cells and steps (m/s)
    int steps = 0;
};

/// Run a deck to its end and record the largest departure from rest after every step.
Drift run(const std::string& base) {
    Drift d;
    const std::string deck = "2d_lake_at_rest_order2/" + base + ".inp";
    const std::string rpt = "2d_lake_at_rest_order2/_" + base + ".rpt";
    const std::string out = "2d_lake_at_rest_order2/_" + base + ".out";
    SWMM_Engine e = swmm_engine_create();
    if (swmm_engine_open(e, deck.c_str(), rpt.c_str(), out.c_str(), nullptr) != SWMM_OK ||
        swmm_engine_initialize(e) != SWMM_OK || swmm_engine_start(e, 0) != SWMM_OK) {
        d.error = swmm_get_last_error_msg(e);
        swmm_engine_destroy(e);
        return d;
    }
    int n = 0;
    EXPECT_EQ(swmm_2d_cell_count(e, &n), SWMM_OK);
    std::vector<double> head(static_cast<std::size_t>(n)), vx(head.size()), vy(head.size());
    std::vector<double> head0(head.size());
    EXPECT_EQ(swmm_2d_get_heads_bulk(e, head0.data()), SWMM_OK);
    double t = 0.0;
    while (swmm_engine_step(e, &t) == SWMM_OK && t > 0.0) {
        EXPECT_EQ(swmm_2d_get_heads_bulk(e, head.data()), SWMM_OK);
        EXPECT_EQ(swmm_2d_get_velocities_bulk(e, vx.data(), vy.data()), SWMM_OK);
        for (std::size_t i = 0; i < head.size(); ++i) {
            d.eta = std::max(d.eta, std::fabs(head[i] - head0[i]));
            d.speed = std::max(d.speed, std::hypot(vx[i], vy[i]));
        }
        ++d.steps;
    }
    swmm_engine_end(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    d.ran = true;
    return d;
}

/// Scoped OPENSWMM_2D_BACKEND for one run.
struct Backend {
    explicit Backend(const char* mode) { plattest::setEnvVar("OPENSWMM_2D_BACKEND", mode); }
    ~Backend() { plattest::unsetEnvVar("OPENSWMM_2D_BACKEND"); }
};

/// Write `_hancock_<base>.inp` beside the deck: the same model with ORDER2_TIME_SCHEME HANCOCK.
std::string hancockDeck(const std::string& base) {
    const std::string dir = "2d_lake_at_rest_order2/";
    std::ifstream in(dir + base + ".inp");
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::string key = "ORDER2_TIME_SCHEME     RK2\n";
    const auto at = text.find(key);
    EXPECT_NE(at, std::string::npos) << base;
    if (at != std::string::npos)
        text.replace(at, key.size(), "ORDER2_TIME_SCHEME     HANCOCK\n");
    std::ofstream(dir + "_hancock_" + base + ".inp") << text;
    return "_hancock_" + base;
}

/// Write `_lts4_<base>.inp` beside the deck: the same model with LTS_TIERS 4 (`base` is a
/// HANCOCK deck, which keeps the tiers; RK2 would reduce them to 1).
std::string tieredDeck(const std::string& base) {
    const std::string dir = "2d_lake_at_rest_order2/";
    std::ifstream in(dir + base + ".inp");
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::string key = "LTS_TIERS              1\n";
    const auto at = text.find(key);
    EXPECT_NE(at, std::string::npos) << base;
    if (at != std::string::npos)
        text.replace(at, key.size(), "LTS_TIERS              4\n");
    std::ofstream(dir + "_lts4_" + base + ".inp") << text;
    return "_lts4_" + base;
}

void expectAtRest(const Drift& d) {
    ASSERT_TRUE(d.ran) << d.error;
    EXPECT_GT(d.steps, 100);
    EXPECT_LT(d.eta, 1e-10) << "the surface left rest by " << d.eta << " m";
    EXPECT_LT(d.speed, 1e-10) << "the water moved at " << d.speed << " m/s";
}

} // namespace

TEST(LakeAtRestOrder2, FlatWalledStripStaysAtRest) {
    Backend cpu("cpu");
    expectAtRest(run("flat_strip_25x2"));
}

TEST(LakeAtRestOrder2, ImmersedBumpWalledStripStaysAtRest) {
    Backend cpu("cpu");
    expectAtRest(run("bump_strip_25x2"));
}

TEST(LakeAtRestOrder2, EmergedBumpShorelineStaysAtRest) {
    Backend cpu("cpu");
    expectAtRest(run("emerged_bump_50x4"));
}

TEST(LakeAtRestOrder2, KokkosOpenMpBackendKeepsTheStripAtRest) {
    // The Kokkos plugin limits its gradients the same way; skipped where the plugin is not built.
    Backend omp("omp");
    const Drift d = run("bump_strip_25x2");
    if (!d.ran)
        GTEST_SKIP() << "OpenMP surface plugin unavailable: " << d.error;
    expectAtRest(d);
}

TEST(LakeAtRestOrder2, KokkosOpenMpBackendKeepsTheEmergedBumpAtRest) {
    Backend omp("omp");
    const Drift d = run("emerged_bump_50x4");
    if (!d.ran)
        GTEST_SKIP() << "OpenMP surface plugin unavailable: " << d.error;
    expectAtRest(d);
}

// ORDER2_TIME_SCHEME HANCOCK: a lake at rest has zero predicted rates, so the single stage keeps
// the walls' and the shoreline's balance exactly as the RK2 stage does.
TEST(LakeAtRestOrder2, HancockFlatWalledStripStaysAtRest) {
    Backend cpu("cpu");
    expectAtRest(run(hancockDeck("flat_strip_25x2")));
}

TEST(LakeAtRestOrder2, HancockImmersedBumpWalledStripStaysAtRest) {
    Backend cpu("cpu");
    expectAtRest(run(hancockDeck("bump_strip_25x2")));
}

TEST(LakeAtRestOrder2, HancockEmergedBumpShorelineStaysAtRest) {
    Backend cpu("cpu");
    expectAtRest(run(hancockDeck("emerged_bump_50x4")));
}

// The Kokkos plugins serve HANCOCK (OPENSWMM_GPU_CAP_SWE_HANCOCK): their predictor has the same
// zero rates at rest, so the walls and the shoreline keep their balance. Skipped where the plugin
// is not built; test_2d_order2_hancock.cpp checks that the plugin, not a fallback, served it.
TEST(LakeAtRestOrder2, KokkosOpenMpBackendKeepsHancockFlatStripAtRest) {
    Backend omp("omp");
    const Drift d = run(hancockDeck("flat_strip_25x2"));
    if (!d.ran)
        GTEST_SKIP() << "OpenMP surface plugin unavailable: " << d.error;
    expectAtRest(d);
}

TEST(LakeAtRestOrder2, KokkosOpenMpBackendKeepsHancockImmersedBumpAtRest) {
    Backend omp("omp");
    const Drift d = run(hancockDeck("bump_strip_25x2"));
    if (!d.ran)
        GTEST_SKIP() << "OpenMP surface plugin unavailable: " << d.error;
    expectAtRest(d);
}

TEST(LakeAtRestOrder2, KokkosOpenMpBackendKeepsHancockEmergedBumpAtRest) {
    Backend omp("omp");
    const Drift d = run(hancockDeck("emerged_bump_50x4"));
    if (!d.ran)
        GTEST_SKIP() << "OpenMP surface plugin unavailable: " << d.error;
    expectAtRest(d);
}

// HANCOCK keeps the LTS tiers: a lake at rest has zero increments in every tier, so a coarser
// side's scaled increment is zero too and the shoreline keeps its balance across the tier
// interfaces, on the CPU marcher and on the plugin.
TEST(LakeAtRestOrder2, HancockEmergedBumpShorelineStaysAtRestUnderTiers) {
    Backend cpu("cpu");
    expectAtRest(run(tieredDeck(hancockDeck("emerged_bump_50x4"))));
}

TEST(LakeAtRestOrder2, KokkosOpenMpBackendKeepsHancockEmergedBumpAtRestUnderTiers) {
    Backend omp("omp");
    const Drift d = run(tieredDeck(hancockDeck("emerged_bump_50x4")));
    if (!d.ran)
        GTEST_SKIP() << "OpenMP surface plugin unavailable: " << d.error;
    expectAtRest(d);
}

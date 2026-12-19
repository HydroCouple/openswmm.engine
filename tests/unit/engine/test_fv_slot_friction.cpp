// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_fv_slot_friction.cpp
 * @brief FV friction above the crown is the conveyance velocity's (benchmarks issue #2).
 *
 * The Preissmann slot stores water above a closed conduit's crown but carries none. FV took the
 * friction velocity as Q over the cell's area, slot included, so the friction slope fell as the
 * pressure head rose: on the benchmarks' surcharge-cycle deck the hold head sat 0.126 m under the
 * analytic HGL, and a slot nine times narrower (FV_SLOT_CELERITY x 3) cut that to 0.031 m.
 *
 * Deck: data/fv_slot_friction/pressurized_pipe.inp, a horizontal 1 m pipe in six 100 m conduits
 * held 1 to 5 m above its crown at a steady 2 m3/s. The head drop from N1 to N5 (400 m) is the
 * Manning slope at Q / A_full times 400 m, 2.783 m, whatever the slot width.
 *
 * @note Working directory is tests/unit/engine/data (set by CMakeLists).
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>
#include <string>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_nodes.h>

namespace {

/** Sf(Q / A_full) * 400 m for the deck's pipe (n 0.013, D 1 m, Q 2 m3/s). */
double frictionDrop() {
    const double n = 0.013, q = 2.0, d = 1.0, kPi = 3.14159265358979;
    const double a = kPi * d * d / 4.0, r = d / 4.0;
    return std::pow(n * q / (a * std::pow(r, 2.0 / 3.0)), 2.0) * 400.0;
}

struct Drop {
    double mean = 0.0;     ///< mean N1 - N5 head drop over the last 5 minutes, m
    double min_head = 0.0; ///< lowest N5 head over those minutes, m (crown 1.0 m)
};

/**
 * Runs the deck with @p extra option lines (written to fv_slot_friction/_<tag>.inp) and averages
 * the N1 - N5 head drop over the last 5 minutes of the 20 minute run.
 */
Drop headDrop(const std::string& tag, const std::string& extra) {
    std::ifstream in("fv_slot_friction/pressurized_pipe.inp");
    EXPECT_TRUE(in.good()) << "cannot open fv_slot_friction/pressurized_pipe.inp";
    std::stringstream ss;
    ss << in.rdbuf();
    std::string text = ss.str();
    const std::string key = "FV_LTS                 NO\n";
    const auto at = text.find(key);
    EXPECT_NE(at, std::string::npos);
    text.insert(at + key.size(), extra);
    const std::string base = "fv_slot_friction/_" + tag;
    {
        std::ofstream out(base + ".inp");
        out << text;
    }

    Drop d;
    d.min_head = 1.0e9;
    SWMM_Engine e = swmm_engine_create();
    EXPECT_NE(e, nullptr);
    EXPECT_EQ(swmm_engine_open(e, (base + ".inp").c_str(), (base + ".rpt").c_str(),
                               (base + ".out").c_str(), nullptr),
              SWMM_OK);
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    const int n1 = swmm_node_index(e, "N1"), n5 = swmm_node_index(e, "N5");
    EXPECT_GE(n1, 0);
    EXPECT_GE(n5, 0);
    double t = 0.0, sum = 0.0;
    int count = 0;
    do {
        if (swmm_engine_step(e, &t) != SWMM_OK || t <= 0.0)
            break;
        if (t * 86400.0 >= 900.0) {
            double h1 = 0.0, h5 = 0.0;
            swmm_node_get_head(e, n1, &h1);
            swmm_node_get_head(e, n5, &h5);
            sum += h1 - h5;
            d.min_head = std::min(d.min_head, h5);
            ++count;
        }
    } while (t > 0.0);
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    EXPECT_GT(count, 0);
    d.mean = count > 0 ? sum / count : 0.0;
    return d;
}

} // namespace

TEST(FvSlotFriction, PressurizedPipeFollowsTheFrictionLine) {
    const double ref = frictionDrop();
    const Drop d = headDrop("default", "");
    ASSERT_GT(d.min_head, 1.5) << "the pipe did not stay pressurized";
    EXPECT_NEAR(d.mean, ref, 0.01 * ref)
        << "head drop N1-N5 " << d.mean << " m against Sf(Q/A_full)*400 " << ref << " m";
}

TEST(FvSlotFriction, SlotWidthDoesNotMoveTheFrictionLine) {
    const Drop wide = headDrop("wide_slot", "");
    const Drop narrow = headDrop("narrow_slot", "FV_SLOT_CELERITY       91.44\n");
    ASSERT_GT(std::min(wide.min_head, narrow.min_head), 1.5) << "the pipe did not stay pressurized";
    EXPECT_NEAR(wide.mean, narrow.mean, 0.005 * frictionDrop())
        << "default slot " << wide.mean << " m, slot nine times narrower " << narrow.mean << " m";
}

TEST(FvSlotFriction, ImplicitPressurizedPassFollowsTheFrictionLine) {
    const double ref = frictionDrop();
    const Drop d = headDrop("implicit", "FV_PRESSURIZED_IMPLICIT YES\n");
    ASSERT_GT(d.min_head, 1.5) << "the pipe did not stay pressurized";
    EXPECT_NEAR(d.mean, ref, 0.01 * ref)
        << "head drop N1-N5 " << d.mean << " m against Sf(Q/A_full)*400 " << ref << " m";
}

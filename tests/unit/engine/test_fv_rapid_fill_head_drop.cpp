// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_fv_rapid_fill_head_drop.cpp
 * @brief Friction head drop of a pressurized FV pipe chain (issue #224).
 *
 * The benchmarks' rapid-fill pipe (horizontal, 1 m, 500 m in 25 conduits of
 * 20 m, n = 0.01, 2 m3/s) under FLOW_ROUTING FV: once full, the head drop
 * from N000 to N020 (x = 400 m) is the Manning friction slope times 400 m,
 * 1.647 m. Every pressurized degree-2 junction took the solved path, whose
 * ghost head cost about 0.2 v^2/2g at each junction, and the drop read
 * 2.984 m. A junction between two cells of one section keeps the splice
 * until a cell reaches its rim; the drop was 1.529 m, and is 1.565 m since
 * friction above the crown takes the conveyance velocity (benchmarks #2).
 * The gate is 0.2 m.
 *
 * @note Working directory is tests/unit/engine/data (set by CMakeLists).
 */

#include <gtest/gtest.h>

#include <cmath>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_nodes.h>

TEST(FvRapidFill, FilledPipeChainKeepsTheFrictionHeadDrop) {
    const double n = 0.01, q = 2.0, d = 1.0, kPi = 3.14159265358979;
    const double a = kPi * d * d / 4.0, r = d / 4.0;
    const double sf = std::pow(n * q / (a * std::pow(r, 2.0 / 3.0)), 2.0);
    const double dropRef = sf * 400.0; // 1.647 m

    SWMM_Engine e = swmm_engine_create();
    ASSERT_NE(e, nullptr);
    ASSERT_EQ(swmm_engine_open(e, "fv_rapid_fill/rapid_fill_fv.inp",
                               "fv_rapid_fill/_rapid_fill_fv.rpt",
                               "fv_rapid_fill/_rapid_fill_fv.out", nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    const int n0 = swmm_node_index(e, "N000"), n20 = swmm_node_index(e, "N020");
    ASSERT_GE(n0, 0);
    ASSERT_GE(n20, 0);
    // Mean over the last minute of the 10 min run, as the benchmark grades it.
    double t = 0.0, sum = 0.0;
    int count = 0;
    do {
        ASSERT_EQ(swmm_engine_step(e, &t), SWMM_OK); // t in days
        if (t <= 0.0)
            break;
        if (t * 86400.0 >= 540.0) {
            double h0 = 0.0, h20 = 0.0;
            swmm_node_get_head(e, n0, &h0);
            swmm_node_get_head(e, n20, &h20);
            sum += h0 - h20;
            ++count;
        }
    } while (t > 0.0);
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    ASSERT_GT(count, 0);
    const double drop = sum / count;
    EXPECT_NEAR(drop, dropRef, 0.2)
        << "head drop over 400 m " << drop << " m against Sf*400 " << dropRef << " m";
}

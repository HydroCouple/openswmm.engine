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
 * @file      test_section_rebuild_on_edit.cpp
 * @brief     Edits to SHAPE curves, streets and transects rebuild the sections that use them (#319).
 *
 * @details In an opened model each edit call rebuilds, in place, the section tables of every
 *          conduit drawn from the edited source and refreshes the conduits' full values. A
 *          repeated edit or a repeated swmm_link_set_xsect on the same source does not grow
 *          ctx.transect_tables, an edit that leaves the source unbuildable keeps the previous
 *          section, and after initialize the tables are left alone (their element pointers are
 *          cached; see test_transect_table_stability.cpp).
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @license   Apache-2.0
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 */

#include <gtest/gtest.h>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_infrastructure.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_tables.h>
#include <openswmm/engine/openswmm_xsect.h>

#include "core/SWMMEngine.hpp"

namespace {

constexpr const char* kInp = "section_rebuild_on_edit.inp";
constexpr const char* kRpt = "_section_rebuild_on_edit.rpt";
constexpr const char* kOut = "_section_rebuild_on_edit.out";

class SectionRebuildOnEdit : public ::testing::Test {
protected:
    void SetUp() override {
        engine_ = swmm_engine_create();
        ASSERT_NE(engine_, nullptr);
        ASSERT_EQ(swmm_engine_open(engine_, kInp, kRpt, kOut, nullptr), SWMM_OK);
    }

    void TearDown() override {
        if (engine_ != nullptr) {
            swmm_engine_close(engine_);
            swmm_engine_destroy(engine_);
            engine_ = nullptr;
        }
    }

    openswmm::SimulationContext& ctx() {
        return static_cast<openswmm::SWMMEngine*>(engine_)->context();
    }

    int link(const char* id) const { return swmm_link_index(engine_, id); }

    /// The full area of a link's section as swmm_link_create_xsect builds it (#319's reading).
    double full_area(const char* id) {
        SWMM_XSect xs = nullptr;
        EXPECT_EQ(swmm_link_create_xsect(engine_, link(id), &xs), SWMM_OK) << id;
        double y = 0.0, a = 0.0, r = 0.0, w = 0.0, s = 0.0, a_max = 0.0;
        EXPECT_EQ(swmm_xsect_full_properties(xs, &y, &a, &r, &w, &s, &a_max), SWMM_OK) << id;
        swmm_xsect_free(xs);
        return a;
    }

    /// The full area stored on the link, which the conduit's flow scalars are built from.
    double link_a_full(const char* id) {
        return ctx().links.xsect_a_full[static_cast<std::size_t>(link(id))];
    }

    double q_full(const char* id) {
        const int row = ctx().link_subtypes.conduit_row(link(id));
        return ctx().link_subtypes.conduits.q_full[static_cast<std::size_t>(row)];
    }

    // The edits of #319: SH1 twice as wide, ST1's road twice as wide, TR1's banks twice as high.
    int widen_shape_curve() {
        const double d[] = {0.0, 0.5, 1.0}, w[] = {1.0, 2.0, 1.0};
        return swmm_table_replace_points(engine_, swmm_table_index(engine_, "SH1"), d, w, 3, 0, 0.0,
                                         nullptr);
    }
    int widen_street() {
        return swmm_street_set_params(engine_, swmm_street_index(engine_, "ST1"), 40.0, 0.5, 2.0,
                                      0.016, 0.0, 0.0, 2, 0.0, 0.0, 0.0);
    }
    int raise_banks(const char* transect = "TR1") {
        const int tr = swmm_transect_index(engine_, transect);
        int rc = swmm_transect_clear_stations(engine_, tr);
        const double st[] = {0, 5, 10, 15}, el[] = {10, 0, 0, 10};
        for (int i = 0; i < 4 && rc == SWMM_OK; ++i)
            rc = swmm_transect_add_station(engine_, tr, st[i], el[i]);
        return rc;
    }

    /// Set a link again with its own shape and geometry, as #319 does.
    int set_again(const char* id) {
        int shape = 0;
        double g1 = 0.0, g2 = 0.0, g3 = 0.0, g4 = 0.0;
        const int rc = swmm_link_get_xsect(engine_, link(id), &shape, &g1, &g2, &g3, &g4);
        if (rc != SWMM_OK)
            return rc;
        return swmm_link_set_xsect(engine_, link(id), shape, g1, g2, g3, g4);
    }

    SWMM_Engine engine_ = nullptr;
};

TEST_F(SectionRebuildOnEdit, EachEditRebuildsTheSectionsThatUseIt) {
    ASSERT_NEAR(full_area("C1"), 3.0, 1e-9);
    ASSERT_NEAR(full_area("C2"), 12.0, 1e-9);
    ASSERT_NEAR(full_area("C3"), 50.0, 1e-9);
    ASSERT_NEAR(full_area("C6"), 6.75, 1e-9);
    const double q1 = q_full("C1"), q2 = q_full("C2"), q3 = q_full("C3");

    ASSERT_EQ(widen_shape_curve(), SWMM_OK);
    ASSERT_EQ(widen_street(), SWMM_OK);
    ASSERT_EQ(raise_banks(), SWMM_OK);

    // Every user follows, the links sharing a section table (C5 with C1, C4 with C2) and the one
    // drawing the same curve at another depth (C6) included.
    for (const char* id : {"C1", "C5"}) {
        EXPECT_NEAR(full_area(id), 6.0, 1e-9) << id;
        EXPECT_NEAR(link_a_full(id), 6.0, 1e-9) << id;
    }
    EXPECT_NEAR(full_area("C6"), 13.5, 1e-9);
    EXPECT_NEAR(link_a_full("C6"), 13.5, 1e-9);
    for (const char* id : {"C2", "C4"}) {
        EXPECT_NEAR(full_area(id), 32.0, 1e-9) << id;
        EXPECT_NEAR(link_a_full(id), 32.0, 1e-9) << id;
    }
    EXPECT_NEAR(full_area("C3"), 100.0, 1e-9);
    EXPECT_NEAR(link_a_full("C3"), 100.0, 1e-9);
    EXPECT_NEAR(ctx().links.xsect_y_full[static_cast<std::size_t>(link("C3"))], 10.0, 1e-12);

    // The conduits' flow scalars follow their new sections.
    EXPECT_GT(q_full("C1"), q1);
    EXPECT_GT(q_full("C2"), q2);
    EXPECT_GT(q_full("C3"), q3);
}

TEST_F(SectionRebuildOnEdit, RepeatedEditsAndSetsKeepTheTablePool) {
    const auto n = ctx().transect_tables.size();
    for (int round = 0; round < 3; ++round) {
        ASSERT_EQ(widen_shape_curve(), SWMM_OK);
        ASSERT_EQ(widen_street(), SWMM_OK);
        ASSERT_EQ(raise_banks(), SWMM_OK);
        for (const char* id : {"C1", "C2", "C3", "C4", "C5", "C6"})
            ASSERT_EQ(set_again(id), SWMM_OK) << id << " round " << round;
    }
    EXPECT_EQ(ctx().transect_tables.size(), n);
    EXPECT_NEAR(full_area("C1"), 6.0, 1e-9);
    EXPECT_NEAR(full_area("C6"), 13.5, 1e-9);
    EXPECT_NEAR(full_area("C2"), 32.0, 1e-9);
    EXPECT_NEAR(full_area("C3"), 100.0, 1e-9);
    EXPECT_NEAR(link_a_full("C3"), 100.0, 1e-9);
}

TEST_F(SectionRebuildOnEdit, AnUnfinishedEditKeepsThePreviousSection) {
    const int tr = swmm_transect_index(engine_, "TR1");
    ASSERT_EQ(swmm_transect_clear_stations(engine_, tr), SWMM_OK);
    EXPECT_NEAR(full_area("C3"), 50.0, 1e-9);
    ASSERT_EQ(swmm_transect_add_station(engine_, tr, 0.0, 10.0), SWMM_OK);
    EXPECT_NEAR(full_area("C3"), 50.0, 1e-9);
    EXPECT_NEAR(link_a_full("C3"), 50.0, 1e-9);
    const double st[] = {5.0, 10.0, 15.0}, el[] = {0.0, 0.0, 10.0};
    for (int i = 0; i < 3; ++i)
        ASSERT_EQ(swmm_transect_add_station(engine_, tr, st[i], el[i]), SWMM_OK);
    EXPECT_NEAR(full_area("C3"), 100.0, 1e-9);

    // No channel roughness: the transect cannot be built, so the section stays.
    ASSERT_EQ(swmm_transect_set_roughness(engine_, tr, 0.03, 0.03, 0.0), SWMM_OK);
    EXPECT_NEAR(full_area("C3"), 100.0, 1e-9);

    const int sh = swmm_table_index(engine_, "SH1");
    ASSERT_EQ(swmm_table_clear(engine_, sh), SWMM_OK);
    EXPECT_NEAR(full_area("C1"), 3.0, 1e-9);
    EXPECT_NEAR(link_a_full("C1"), 3.0, 1e-9);
    const double d[] = {0.0, 0.5, 1.0}, w[] = {1.0, 2.0, 1.0};
    for (int i = 0; i < 3; ++i)
        ASSERT_EQ(swmm_table_add_point(engine_, sh, d[i], w[i]), SWMM_OK);
    EXPECT_NEAR(full_area("C1"), 6.0, 1e-9);
}

TEST_F(SectionRebuildOnEdit, ATransectAddedAfterOpenFollowsItsEdits) {
    ASSERT_EQ(swmm_transect_add(engine_, "TR2"), SWMM_OK);
    const int tr = swmm_transect_index(engine_, "TR2");
    ASSERT_EQ(tr, 1);
    ASSERT_EQ(swmm_transect_set_roughness(engine_, tr, 0.03, 0.03, 0.03), SWMM_OK);
    const double st[] = {0.0, 5.0, 10.0, 15.0}, el[] = {5.0, 0.0, 0.0, 5.0};
    for (int i = 0; i < 4; ++i)
        ASSERT_EQ(swmm_transect_add_station(engine_, tr, st[i], el[i]), SWMM_OK);
    ASSERT_EQ(swmm_link_set_xsect(engine_, link("C3"), SWMM_XSECT_IRREGULAR, tr, 0, 0, 0), SWMM_OK);
    EXPECT_NEAR(full_area("C3"), 50.0, 1e-9);
    const auto n = ctx().transect_tables.size();

    ASSERT_EQ(raise_banks("TR2"), SWMM_OK);
    EXPECT_NEAR(full_area("C3"), 100.0, 1e-9);
    EXPECT_NEAR(link_a_full("C3"), 100.0, 1e-9);
    ASSERT_EQ(set_again("C3"), SWMM_OK);
    EXPECT_NEAR(full_area("C3"), 100.0, 1e-9);
    EXPECT_EQ(ctx().transect_tables.size(), n);
}

TEST_F(SectionRebuildOnEdit, EditsAfterInitializeLeaveTheTablesAlone) {
    ASSERT_EQ(swmm_engine_initialize(engine_), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(engine_, 0), SWMM_OK);
    const int c3 = link("C3");
    const int slot = ctx().links.xsect_curve[static_cast<std::size_t>(c3)];
    const auto n = ctx().transect_tables.size();
    const auto* data = ctx().transect_tables.data();
    const auto* area_tbl = ctx().transect_tables[static_cast<std::size_t>(slot)].area_tbl;
    const double a_full = link_a_full("C3");

    // The transect setters store data in any state; the section waits for the next open.
    raise_banks();
    widen_street();
    EXPECT_EQ(ctx().transect_tables.size(), n);
    EXPECT_EQ(ctx().transect_tables.data(), data);
    EXPECT_EQ(ctx().transect_tables[static_cast<std::size_t>(slot)].area_tbl, area_tbl);
    EXPECT_DOUBLE_EQ(ctx().transect_tables[static_cast<std::size_t>(slot)].a_full, 50.0);
    EXPECT_DOUBLE_EQ(link_a_full("C3"), a_full);

    double elapsed = 0.0;
    for (int i = 0; i < 5; ++i)
        ASSERT_EQ(swmm_engine_step(engine_, &elapsed), SWMM_OK);
    ASSERT_EQ(swmm_engine_end(engine_), SWMM_OK);
}

} // namespace

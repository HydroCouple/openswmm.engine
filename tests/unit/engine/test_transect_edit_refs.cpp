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
 * @file      test_transect_edit_refs.cpp
 * @brief     Transects renamed, removed or added in an opened model keep their conduits' references
 *            (#350).
 *
 * @details An IRREGULAR conduit names its transect (links.pump_curve_name); links.xsect_curve is
 *          the index of its section table, which equals the transect's index only for the tables
 *          the open built. A rename renames the transect for its conduits and its table, a transect
 *          a conduit uses is not removed, and a conduit's roughness, length factor and Link Summary
 *          row come from the transect it names. Each in-place edit is checked against the same model
 *          saved and opened again: both runs give the same flows. Each test writes its files to
 *          data/transect_edit_refs_out/<test name>/.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @license   Apache-2.0
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 */

#include <gtest/gtest.h>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_infrastructure.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_xsect.h>

#include "core/SWMMEngine.hpp"

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace {

constexpr const char* kInp = "transect_edit_refs.inp";
constexpr const char* kDir = "transect_edit_refs_out";
constexpr const char* kConduits[] = {"C1", "C2", "C3", "C4"};

/// The file @p file of the running test, in data/transect_edit_refs_out/<test name>/.
std::string out_path(const std::string& file) {
    const std::string dir =
        std::string(kDir) + "/" + ::testing::UnitTest::GetInstance()->current_test_info()->name();
    std::filesystem::create_directories(dir);
    return dir + "/" + file;
}

/// Open @p inp with its report and output named after @p tag; *out is null when the open fails.
int open_model(const std::string& inp, const std::string& tag, SWMM_Engine* out) {
    *out = swmm_engine_create();
    if (*out == nullptr)
        return SWMM_ERR_BADHANDLE;
    const int rc = swmm_engine_open(*out, inp.c_str(), out_path(tag + ".rpt").c_str(),
                                    out_path(tag + ".out").c_str(), nullptr);
    if (rc != SWMM_OK) {
        swmm_engine_destroy(*out);
        *out = nullptr;
    }
    return rc;
}

void close_model(SWMM_Engine e) {
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

/// Run to the end and write the report; the flows of C1..C4 after each step.
std::vector<double> run(SWMM_Engine e) {
    std::vector<int> links;
    for (const char* id : kConduits)
        links.push_back(swmm_link_index(e, id));
    std::vector<double> q;
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double t = 0.0;
    int rc = SWMM_OK;
    do {
        rc = swmm_engine_step(e, &t);
        for (const int j : links) {
            double f = 0.0;
            swmm_link_get_flow(e, j, &f);
            q.push_back(f);
        }
    } while (rc == SWMM_OK && t > 0.0);
    EXPECT_EQ(rc, SWMM_OK);
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
    return q;
}

void expect_same_flows(const std::vector<double>& a, const std::vector<double>& b) {
    ASSERT_EQ(a.size(), b.size());
    for (std::size_t i = 0; i < a.size(); ++i)
        ASSERT_EQ(a[i], b[i]) << kConduits[i % 4] << " at step " << i / 4 + 1;
}

/// The roughness column of each conduit's row in a report's Link Summary.
std::map<std::string, std::string> link_summary_n(const std::string& rpt) {
    std::ifstream in(rpt);
    std::map<std::string, std::string> n;
    std::string line;
    bool in_summary = false;
    while (std::getline(in, line)) {
        if (line.find("Link Summary") != std::string::npos) {
            in_summary = true;
        } else if (in_summary && line.find("Cross Section Summary") != std::string::npos) {
            break;
        } else if (in_summary && line.find("CONDUIT") != std::string::npos) {
            std::istringstream row(line);
            std::string id, token, last;
            row >> id;
            while (row >> token)
                last = token;
            n[id] = last;
        }
    }
    return n;
}

/// The transect swmm_link_get_xsect reports for an IRREGULAR link (-1 when it names none).
int transect_of(SWMM_Engine e, const char* link) {
    int shape = 0;
    double g1 = 0.0, g2 = 0.0, g3 = 0.0, g4 = 0.0;
    if (swmm_link_get_xsect(e, swmm_link_index(e, link), &shape, &g1, &g2, &g3, &g4) != SWMM_OK ||
        shape != SWMM_XSECT_IRREGULAR)
        return -2;
    return static_cast<int>(g1);
}

/// A transect shaped as the deck's, of channel roughness @p n and meander factor @p length_factor.
int add_transect(SWMM_Engine e, const char* id, double n, double length_factor) {
    if (swmm_transect_add(e, id) != SWMM_OK)
        return -1;
    const int t = swmm_transect_index(e, id);
    int rc = swmm_transect_set_roughness(e, t, n, n, n);
    if (rc == SWMM_OK)
        rc = swmm_transect_set_bank_stations(e, t, 0.0, 10.0);
    if (rc == SWMM_OK)
        rc = swmm_transect_set_modifiers(e, t, 1.0, 0.0, length_factor);
    const double st[] = {0.0, 1.0, 9.0, 10.0}, el[] = {5.0, 0.0, 0.0, 5.0};
    for (int i = 0; i < 4 && rc == SWMM_OK; ++i)
        rc = swmm_transect_add_station(e, t, st[i], el[i]);
    return rc == SWMM_OK ? t : -1;
}

class TransectEditRefs : public ::testing::Test {
protected:
    void SetUp() override { ASSERT_EQ(open_model(kInp, "open", &engine_), SWMM_OK); }

    void TearDown() override {
        if (engine_ != nullptr)
            close_model(engine_);
        engine_ = nullptr;
    }

    openswmm::SimulationContext& ctx() {
        return static_cast<openswmm::SWMMEngine*>(engine_)->context();
    }

    int link(const char* id) const { return swmm_link_index(engine_, id); }
    int transect(const char* id) const { return swmm_transect_index(engine_, id); }
    int slot(const char* id) { return ctx().links.xsect_curve[static_cast<std::size_t>(link(id))]; }

    /// The full area of a link's section as swmm_link_create_xsect builds it.
    double full_area(const char* id) {
        SWMM_XSect xs = nullptr;
        EXPECT_EQ(swmm_link_create_xsect(engine_, link(id), &xs), SWMM_OK) << id;
        double y = 0.0, a = 0.0, r = 0.0, w = 0.0, s = 0.0, a_max = 0.0;
        EXPECT_EQ(swmm_xsect_full_properties(xs, &y, &a, &r, &w, &s, &a_max), SWMM_OK) << id;
        swmm_xsect_free(xs);
        return a;
    }

    /// Save the model, run it in place, then run the saved model: same flows, same roughness.
    std::map<std::string, std::string> expect_runs_as_saved() {
        const std::string saved = out_path("saved.inp");
        EXPECT_EQ(swmm_model_write(engine_, saved.c_str()), SWMM_OK);
        const auto q_open = run(engine_);
        close_model(engine_);
        engine_ = nullptr;
        const auto n_open = link_summary_n(out_path("open.rpt"));

        SWMM_Engine reopened = nullptr;
        EXPECT_EQ(open_model(saved, "reopened", &reopened), SWMM_OK);
        if (reopened == nullptr)
            return n_open;
        const auto q_saved = run(reopened);
        close_model(reopened);
        expect_same_flows(q_open, q_saved);
        EXPECT_EQ(n_open, link_summary_n(out_path("reopened.rpt")));
        return n_open;
    }

    SWMM_Engine engine_ = nullptr;
};

TEST_F(TransectEditRefs, ARenameReachesTheSavedModel) {
    ASSERT_EQ(swmm_transect_rename(engine_, transect("TR1"), "TR1B"), SWMM_OK);
    EXPECT_EQ(transect_of(engine_, "C1"), transect("TR1B"));

    const std::string saved = out_path("saved.inp");
    ASSERT_EQ(swmm_model_write(engine_, saved.c_str()), SWMM_OK);
    SWMM_Engine reopened = nullptr;
    ASSERT_EQ(open_model(saved, "reopened", &reopened), SWMM_OK);
    EXPECT_EQ(transect_of(reopened, "C1"), swmm_transect_index(reopened, "TR1B"));
    EXPECT_EQ(swmm_transect_index(reopened, "TR1"), -1);
    close_model(reopened);
}

TEST_F(TransectEditRefs, ARenamedTransectKeepsItsTableAndItsConduits) {
    const auto pool = ctx().transect_tables.size();
    const double a1 = full_area("C1");
    ASSERT_EQ(swmm_transect_rename(engine_, transect("TR1"), "TR1B"), SWMM_OK);

    // Another conduit set to the renamed transect draws the table the open built for it.
    ASSERT_EQ(
        swmm_link_set_xsect(engine_, link("C2"), SWMM_XSECT_IRREGULAR, transect("TR1B"), 0, 0, 0),
        SWMM_OK);
    EXPECT_EQ(slot("C2"), slot("C1"));
    EXPECT_EQ(ctx().transect_tables.size(), pool);

    // An edit of the renamed transect rebuilds the sections of both its conduits (#319).
    const int tr = transect("TR1B");
    ASSERT_EQ(swmm_transect_clear_stations(engine_, tr), SWMM_OK);
    const double st[] = {0.0, 1.0, 9.0, 10.0}, el[] = {10.0, 0.0, 0.0, 10.0};
    for (int i = 0; i < 4; ++i)
        ASSERT_EQ(swmm_transect_add_station(engine_, tr, st[i], el[i]), SWMM_OK);
    EXPECT_GT(full_area("C1"), 1.5 * a1);
    EXPECT_EQ(full_area("C2"), full_area("C1"));
    EXPECT_EQ(ctx().transect_tables.size(), pool);
}

TEST_F(TransectEditRefs, ATransectAddedAfterOpenRunsAsTheSavedModel) {
    // TR4 keeps TR1's length factor: the slope the open computed for C1 stays right.
    const int tr4 = add_transect(engine_, "TR4", 0.11, 1.0);
    ASSERT_GE(tr4, 0);
    ASSERT_GE(add_transect(engine_, "TR5", 0.15, 2.0), 0);
    ASSERT_EQ(swmm_link_set_xsect(engine_, link("C1"), SWMM_XSECT_IRREGULAR, tr4, 0, 0, 0),
              SWMM_OK);
    ASSERT_NE(slot("C1"), tr4) << "C1's table should not sit at TR4's index";

    const auto n = expect_runs_as_saved();
    EXPECT_EQ(n.at("C1"), "0.1100");
    EXPECT_EQ(n.at("C2"), "0.0500");
}

TEST_F(TransectEditRefs, AnAddedTransectsLengthFactorSetsTheRoutingLength) {
    const int tr4 = add_transect(engine_, "TR4", 0.11, 1.5);
    ASSERT_GE(tr4, 0);
    ASSERT_GE(add_transect(engine_, "TR5", 0.15, 1.0), 0);
    ASSERT_EQ(swmm_link_set_xsect(engine_, link("C1"), SWMM_XSECT_IRREGULAR, tr4, 0, 0, 0),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(engine_), SWMM_OK);
    const int row = ctx().link_subtypes.conduit_row(link("C1"));
    ASSERT_GE(row, 0);
    EXPECT_EQ(ctx().link_subtypes.conduits.true_length[static_cast<std::size_t>(row)], 100.0 / 1.5);
}

TEST_F(TransectEditRefs, ATransectInUseIsNotRemoved) {
    const auto pool = ctx().transect_tables.size();
    const int c1_slot = slot("C1");
    EXPECT_EQ(swmm_transect_remove(engine_, transect("TR1")), SWMM_ERR_DEPENDENCY);
    EXPECT_EQ(swmm_transect_count(engine_), 4);
    EXPECT_EQ(transect("TR1"), 1);
    EXPECT_EQ(transect_of(engine_, "C1"), 1);
    EXPECT_EQ(slot("C1"), c1_slot);
    EXPECT_EQ(ctx().transect_tables.size(), pool);

    const auto n = expect_runs_as_saved();
    EXPECT_EQ(n.at("C1"), "0.0300");
}

TEST_F(TransectEditRefs, RemovingAnUnusedTransectKeepsTheOthers) {
    const auto pool = ctx().transect_tables.size();
    ASSERT_EQ(swmm_transect_remove(engine_, transect("TR0")), SWMM_OK);
    EXPECT_EQ(swmm_transect_count(engine_), 3);
    EXPECT_EQ(transect_of(engine_, "C1"), transect("TR1"));
    EXPECT_EQ(transect_of(engine_, "C2"), transect("TR2"));
    EXPECT_EQ(transect_of(engine_, "C3"), transect("TR3"));

    // TR0's table goes with it, and each remaining transect's table sits at its index again.
    EXPECT_EQ(ctx().transect_tables.size(), pool - 1);
    EXPECT_EQ(slot("C1"), transect("TR1"));
    EXPECT_EQ(slot("C3"), transect("TR3"));

    const auto n = expect_runs_as_saved();
    EXPECT_EQ(n.at("C1"), "0.0300");
    EXPECT_EQ(n.at("C2"), "0.0500");
    EXPECT_EQ(n.at("C3"), "0.0800");
    EXPECT_EQ(n.at("C4"), "0.0130");
}

TEST_F(TransectEditRefs, RemoveIsRefusedOnceTheRunStarts) {
    ASSERT_EQ(swmm_engine_initialize(engine_), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(engine_, 0), SWMM_OK);
    EXPECT_EQ(swmm_transect_remove(engine_, transect("TR0")), SWMM_ERR_LIFECYCLE);
    EXPECT_EQ(swmm_transect_count(engine_), 4);
    ASSERT_EQ(swmm_engine_end(engine_), SWMM_OK);
}

} // namespace

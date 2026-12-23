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
 * @file      test_slope_on_edit.cpp
 * @brief     An edit in an opened model that changes a conduit's drop or routing length gives it
 *            the slope of the model saved and opened again (#354).
 *
 * @details The open computes each conduit's slope from the drop between its ends over its routing
 *          length. Length, offset, invert, end-node and transect length-factor edits stored the new
 *          value only, so the getter, the report and a run from the same engine kept the slope of
 *          the model as opened. Each test edits an opened model, saves it, runs it, then opens the
 *          saved model and runs that: the slopes, the Link Summary, the Link Flow Summary and the
 *          binary output must match. An edit that turns a conduit adverse changes the slope's sign
 *          only: the conduit keeps its ends until a run starts, which reverses it as the open of the
 *          saved model does (#358); the run reports its flow in the authored direction, negative when
 *          the water runs against it. An invert edit finds the
 *          conduits on its node through an index of the links on each node; the tests that change
 *          the topology after the index was built keep both counts where they were, so only the
 *          index's own invalidation can catch the change. Files are written to
 *          data/slope_on_edit_out/<test name>/.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @license   Apache-2.0
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 */

#include <gtest/gtest.h>

#include "core/SWMMEngine.hpp"
#include "input/PostParseResolver.hpp"

#include <openswmm/engine/openswmm_edit.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_infrastructure.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_nodes.h>

#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <string>
#include <vector>

namespace {

constexpr const char* kInp = "slope_on_edit.inp";
constexpr const char* kElevInp = "slope_on_edit_elev.inp";
constexpr const char* kDir = "slope_on_edit_out";

/// The file @p file of the running test, in data/slope_on_edit_out/<test name>/.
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

/// Run to the end, write the report and close.
void run_to_end(SWMM_Engine e) {
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double t = 0.0;
    int rc = SWMM_OK;
    do {
        rc = swmm_engine_step(e, &t);
    } while (rc == SWMM_OK && t > 0.0);
    EXPECT_EQ(rc, SWMM_OK);
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

double slope(SWMM_Engine e, const char* link) {
    double s = 0.0;
    EXPECT_EQ(swmm_link_get_slope(e, swmm_link_index(e, link), &s), SWMM_OK);
    return s;
}

int node_of(SWMM_Engine e, const char* name) {
    return swmm_node_index(e, name);
}
int link_of(SWMM_Engine e, const char* name) {
    return swmm_link_index(e, name);
}

/// The lines of the report section titled @p title, up to the next section or the run's clock lines;
/// empty when absent.
std::vector<std::string> section(const std::string& rpt, const std::string& title) {
    std::ifstream in(rpt);
    std::vector<std::string> lines;
    std::string line;
    bool inside = false;
    while (std::getline(in, line)) {
        if (!inside) {
            inside = line == "  " + title;
            continue;
        }
        // The title's own lower border, then the body up to the next section's upper border.
        if (line.find("*****") != std::string::npos) {
            if (lines.empty())
                continue;
            break;
        }
        if (line.rfind("  Analysis begun on:", 0) == 0)
            break;
        lines.push_back(line);
    }
    return lines;
}

/// True when a line of @p rpt contains @p text.
bool report_has(const std::string& rpt, const std::string& text) {
    std::ifstream in(rpt);
    std::string line;
    while (std::getline(in, line))
        if (line.find(text) != std::string::npos)
            return true;
    return false;
}

std::string bytes(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

/// The slopes of @p links in the model edited in place and in the same model saved and opened again.
struct Slopes {
    std::map<std::string, double> in_place;
    std::map<std::string, double> reopened;
};

/// Open @p inp ("open"), apply @p edit, save, read the slopes of @p links and run; then open the
/// saved model ("reopened"), read the same slopes and run.
Slopes edit_and_reopen(const char* inp, const std::function<void(SWMM_Engine)>& edit,
                       const std::vector<const char*>& links) {
    Slopes s;
    SWMM_Engine e = nullptr;
    EXPECT_EQ(open_model(inp, "open", &e), SWMM_OK);
    if (e == nullptr)
        return s;
    edit(e);
    const std::string saved = out_path("saved.inp");
    EXPECT_EQ(swmm_model_write(e, saved.c_str()), SWMM_OK);
    for (const char* l : links)
        s.in_place[l] = slope(e, l);
    run_to_end(e);

    SWMM_Engine r = nullptr;
    EXPECT_EQ(open_model(saved, "reopened", &r), SWMM_OK);
    if (r == nullptr)
        return s;
    for (const char* l : links)
        s.reopened[l] = slope(r, l);
    run_to_end(r);
    return s;
}

/// The in-place and reopened runs report the same link slopes and flows.
void expect_same_link_reports() {
    for (const char* title : {"Link Summary", "Link Flow Summary"}) {
        const auto expected = section(out_path("reopened.rpt"), title);
        ASSERT_FALSE(expected.empty()) << title << " missing from the reopened model's report";
        EXPECT_EQ(section(out_path("open.rpt"), title), expected) << title;
    }
}

/// The in-place and reopened runs report the same link slopes and flows and write the same output.
void expect_same_runs() {
    expect_same_link_reports();
    EXPECT_TRUE(bytes(out_path("open.out")) == bytes(out_path("reopened.out")))
        << "the binary outputs differ";
}

TEST(SlopeOnEdit, ALengthEditRunsAsTheSavedModel) {
    const auto edit = [](SWMM_Engine e) {
        ASSERT_EQ(swmm_link_set_length(e, link_of(e, "C1"), 200.0), SWMM_OK);
    };
    const auto s = edit_and_reopen(kInp, edit, {"C1"});
    EXPECT_NEAR(s.reopened.at("C1"), 0.005, 1e-5);
    EXPECT_EQ(s.in_place.at("C1"), s.reopened.at("C1"));
    expect_same_runs();
}

TEST(SlopeOnEdit, AnOffsetEditRunsAsTheSavedModel) {
    const auto edit = [](SWMM_Engine e) {
        ASSERT_EQ(swmm_link_set_offset_up(e, link_of(e, "C1"), 0.5), SWMM_OK);
        ASSERT_EQ(swmm_link_set_offset_dn(e, link_of(e, "C1"), 0.25), SWMM_OK);
    };
    const auto s = edit_and_reopen(kInp, edit, {"C1"});
    EXPECT_NEAR(s.reopened.at("C1"), 0.0125, 1e-5);
    EXPECT_EQ(s.in_place.at("C1"), s.reopened.at("C1"));
    expect_same_runs();
}

TEST(SlopeOnEdit, AnInvertEditRefreshesEveryConduitOnTheNode) {
    double c1 = 0.0, c2 = 0.0;
    const auto edit = [&](SWMM_Engine e) {
        c1 = slope(e, "C1");
        c2 = slope(e, "C2");
        ASSERT_EQ(swmm_node_set_invert_elev(e, node_of(e, "J3"), 10.5), SWMM_OK);
    };
    const auto s = edit_and_reopen(kInp, edit, {"C1", "C2", "C3", "C4"});
    EXPECT_NEAR(s.reopened.at("C3"), 0.005, 1e-5);
    EXPECT_NEAR(s.reopened.at("C4"), 0.015, 1e-5);
    for (const char* l : {"C3", "C4"})
        EXPECT_EQ(s.in_place.at(l), s.reopened.at(l)) << l;
    // The conduits on other nodes keep the slope the open gave them, to the bit.
    EXPECT_EQ(s.in_place.at("C1"), c1);
    EXPECT_EQ(s.in_place.at("C2"), c2);
    expect_same_runs();
}

TEST(SlopeOnEdit, ALengthFactorEditRunsAsTheSavedModel) {
    const auto edit = [](SWMM_Engine e) {
        const int tr = swmm_transect_index(e, "TR1");
        double xf = 0.0, yf = 0.0, lf = 0.0;
        ASSERT_EQ(swmm_transect_get_modifiers(e, tr, &xf, &yf, &lf), SWMM_OK);
        ASSERT_EQ(swmm_transect_set_modifiers(e, tr, xf, yf, 2.0), SWMM_OK);
    };
    const auto s = edit_and_reopen(kInp, edit, {"C2"});
    EXPECT_NEAR(s.reopened.at("C2"), 0.02, 1e-4);
    EXPECT_EQ(s.in_place.at("C2"), s.reopened.at("C2"));
    expect_same_runs();
}

TEST(SlopeOnEdit, ReconnectingAConduitRunsAsTheSavedModel) {
    const auto edit = [](SWMM_Engine e) {
        ASSERT_EQ(swmm_link_set_nodes(e, link_of(e, "C1"), node_of(e, "J1"), node_of(e, "O4")),
                  SWMM_OK);
    };
    const auto s = edit_and_reopen(kInp, edit, {"C1"});
    EXPECT_NEAR(s.reopened.at("C1"), 0.02, 1e-4);
    EXPECT_EQ(s.in_place.at("C1"), s.reopened.at("C1"));
    expect_same_runs();
}

TEST(SlopeOnEdit, AnEditThatTurnsAConduitAdverseKeepsItsEnds) {
    int from = -1, to = -1;
    const auto edit = [&](SWMM_Engine e) {
        ASSERT_EQ(swmm_node_set_invert_elev(e, node_of(e, "J3"), 11.5), SWMM_OK);
        EXPECT_EQ(swmm_link_get_from_node(e, link_of(e, "C3"), &from), SWMM_OK);
        EXPECT_EQ(swmm_link_get_to_node(e, link_of(e, "C3"), &to), SWMM_OK);
        EXPECT_EQ(from, node_of(e, "J4"));
        EXPECT_EQ(to, node_of(e, "J3"));
    };
    const auto s = edit_and_reopen(kInp, edit, {"C3", "C4"});
    // The reopened model reverses C3 under DYNWAVE; in place it keeps its ends and a negative slope
    // until the run starts, which reverses it the same way (#358).
    EXPECT_GT(s.reopened.at("C3"), 0.0);
    EXPECT_EQ(s.in_place.at("C3"), -s.reopened.at("C3"));
    EXPECT_EQ(s.in_place.at("C4"), s.reopened.at("C4"));
    expect_same_runs();
}

TEST(SlopeOnEdit, AZeroDropTakesTheSavedModelsFloorWithoutANewWarning) {
    const auto edit = [](SWMM_Engine e) {
        ASSERT_EQ(swmm_node_set_invert_elev(e, node_of(e, "J1"), 9.0), SWMM_OK);
    };
    const auto s = edit_and_reopen(kInp, edit, {"C1"});
    EXPECT_GT(s.reopened.at("C1"), 0.0);
    EXPECT_LT(s.reopened.at("C1"), 1e-4);
    EXPECT_EQ(s.in_place.at("C1"), s.reopened.at("C1"));
    // The open warns about the drop it raises; an edit does not.
    EXPECT_TRUE(report_has(out_path("reopened.rpt"), "WARNING 04"));
    EXPECT_FALSE(report_has(out_path("open.rpt"), "WARNING 04"));
    expect_same_runs();
}

TEST(SlopeOnEdit, SettingAFilledConduitsOffsetsToTheirOwnValuesChangesNothing) {
    double as_opened = 0.0;
    const auto edit = [&](SWMM_Engine e) {
        const int c1 = link_of(e, "C1");
        as_opened = slope(e, "C1");
        double up = 0.0, dn = 0.0;
        ASSERT_EQ(swmm_link_get_offset_up(e, c1, &up), SWMM_OK);
        ASSERT_EQ(swmm_link_get_offset_dn(e, c1, &dn), SWMM_OK);
        ASSERT_EQ(swmm_link_set_offset_up(e, c1, up), SWMM_OK);
        ASSERT_EQ(swmm_link_set_offset_dn(e, c1, dn), SWMM_OK);
    };
    const auto s = edit_and_reopen(kElevInp, edit, {"C1"});
    EXPECT_NEAR(as_opened, 0.01, 1e-5);
    EXPECT_EQ(s.in_place.at("C1"), as_opened);
    EXPECT_EQ(s.in_place.at("C1"), s.reopened.at("C1"));
    expect_same_runs();
}

TEST(SlopeOnEdit, AnOffsetEditOnAFilledConduitWithElevationOffsetsRunsAsTheSavedModel) {
    const auto edit = [](SWMM_Engine e) {
        ASSERT_EQ(swmm_link_set_offset_up(e, link_of(e, "C1"), 0.75), SWMM_OK);
    };
    const auto s = edit_and_reopen(kElevInp, edit, {"C1"});
    EXPECT_NEAR(s.reopened.at("C1"), 0.015, 1e-5);
    EXPECT_EQ(s.in_place.at("C1"), s.reopened.at("C1"));
    expect_same_runs();
}

/// The links ending at @p node, by a scan of every link, in increasing index.
std::vector<int> scanned_links(const openswmm::SimulationContext& ctx, int node) {
    std::vector<int> found;
    for (int j = 0; j < ctx.n_links(); ++j) {
        const auto uj = static_cast<std::size_t>(j);
        if (ctx.links.node1[uj] == node || ctx.links.node2[uj] == node)
            found.push_back(j);
    }
    return found;
}

TEST(SlopeOnEdit, TheNodeLinkIndexListsTheLinksOnEachNodeAfterEveryTopologyEdit) {
    SWMM_Engine e = nullptr;
    ASSERT_EQ(open_model(kInp, "open", &e), SWMM_OK);
    auto& ctx = static_cast<openswmm::SWMMEngine*>(e)->context();
    const auto expect_index_matches_scan = [&](const char* step) {
        for (int n = 0; n < ctx.n_nodes(); ++n) {
            const auto listed = openswmm::input::node_links(ctx, n);
            EXPECT_EQ(std::vector<int>(listed.begin(), listed.end()), scanned_links(ctx, n))
                << step << ", node " << n;
        }
    };
    expect_index_matches_scan("opened");
    ASSERT_EQ(swmm_link_set_nodes(e, link_of(e, "C1"), node_of(e, "J2"), node_of(e, "O1")),
              SWMM_OK);
    expect_index_matches_scan("reconnected");
    ASSERT_EQ(swmm_link_delete(e, link_of(e, "C2"), nullptr), SWMM_OK);
    expect_index_matches_scan("link deleted");
    ASSERT_EQ(swmm_node_add(e, "J6", SWMM_NODE_JUNCTION), SWMM_OK);
    expect_index_matches_scan("node added");
    ASSERT_EQ(swmm_link_add(e, "C5", SWMM_LINK_CONDUIT), SWMM_OK);
    expect_index_matches_scan("link added without ends");
    ASSERT_EQ(swmm_link_set_nodes(e, link_of(e, "C5"), node_of(e, "J6"), node_of(e, "J6")),
              SWMM_OK);
    expect_index_matches_scan("both ends at one node");
    ASSERT_EQ(swmm_link_set_nodes(e, link_of(e, "C5"), node_of(e, "J6"), node_of(e, "O4")),
              SWMM_OK);
    expect_index_matches_scan("link connected");
    ASSERT_EQ(swmm_link_pop_last(e, "C5"), SWMM_OK);
    expect_index_matches_scan("connected link popped");
    ASSERT_EQ(swmm_conduit_split(e, link_of(e, "C3"), 0.5, "V1", "C3B", 0, nullptr, nullptr),
              SWMM_OK);
    expect_index_matches_scan("conduit split");
    ASSERT_EQ(swmm_node_delete(e, node_of(e, "J4"), nullptr), SWMM_OK);
    expect_index_matches_scan("node deleted");
    EXPECT_TRUE(openswmm::input::node_links(ctx, -1).empty());
    EXPECT_TRUE(openswmm::input::node_links(ctx, ctx.n_nodes()).empty());
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

/// An invert edit to J1's own value: no slope changes, and the node-to-link index is built for the
/// model as it stands.
void build_index(SWMM_Engine e) {
    ASSERT_EQ(swmm_node_set_invert_elev(e, node_of(e, "J1"), 10.0), SWMM_OK);
}

TEST(SlopeOnEdit, AnInvertEditAfterAReconnectRefreshesTheConduitAtItsNewEnd) {
    const auto edit = [](SWMM_Engine e) {
        build_index(e);
        ASSERT_EQ(swmm_link_set_nodes(e, link_of(e, "C1"), node_of(e, "J2"), node_of(e, "O1")),
                  SWMM_OK);
        ASSERT_EQ(swmm_node_set_invert_elev(e, node_of(e, "J2"), 10.5), SWMM_OK);
    };
    const auto s = edit_and_reopen(kInp, edit, {"C1", "C2"});
    EXPECT_NEAR(s.reopened.at("C1"), 0.015, 1e-5);
    for (const char* l : {"C1", "C2"})
        EXPECT_EQ(s.in_place.at(l), s.reopened.at(l)) << l;
    expect_same_runs();
}

TEST(SlopeOnEdit, AnInvertEditAfterALinkDeleteRefreshesTheRenumberedConduits) {
    const auto edit = [](SWMM_Engine e) {
        build_index(e);
        // The delete moves C3 and C4 down one row; the add puts the link count back.
        ASSERT_EQ(swmm_link_delete(e, link_of(e, "C2"), nullptr), SWMM_OK);
        ASSERT_EQ(swmm_link_add(e, "C5", SWMM_LINK_CONDUIT), SWMM_OK);
        ASSERT_EQ(swmm_node_set_invert_elev(e, node_of(e, "J3"), 10.5), SWMM_OK);
        ASSERT_EQ(swmm_link_pop_last(e, "C5"), SWMM_OK);
    };
    const auto s = edit_and_reopen(kInp, edit, {"C3", "C4"});
    EXPECT_NEAR(s.reopened.at("C3"), 0.005, 1e-5);
    EXPECT_NEAR(s.reopened.at("C4"), 0.015, 1e-5);
    for (const char* l : {"C3", "C4"})
        EXPECT_EQ(s.in_place.at(l), s.reopened.at(l)) << l;
    expect_same_runs();
}

TEST(SlopeOnEdit, AnInvertEditAfterALinkDeleteIsUndoneRefreshesTheRenumberedConduits) {
    const auto edit = [](SWMM_Engine e) {
        SWMM_DeleteRecord record = nullptr;
        ASSERT_EQ(swmm_link_delete_recorded(e, link_of(e, "C2"), nullptr, &record), SWMM_OK);
        ASSERT_EQ(swmm_link_add(e, "C5", SWMM_LINK_CONDUIT), SWMM_OK);
        build_index(e);
        ASSERT_EQ(swmm_link_pop_last(e, "C5"), SWMM_OK);
        // The undo moves C3 and C4 up one row and puts the link count back.
        ASSERT_EQ(swmm_delete_record_restore(e, record), SWMM_OK);
        swmm_delete_record_destroy(record);
        ASSERT_EQ(swmm_node_set_invert_elev(e, node_of(e, "J3"), 10.5), SWMM_OK);
    };
    const auto s = edit_and_reopen(kInp, edit, {"C3", "C4"});
    EXPECT_NEAR(s.reopened.at("C3"), 0.005, 1e-5);
    EXPECT_NEAR(s.reopened.at("C4"), 0.015, 1e-5);
    for (const char* l : {"C3", "C4"})
        EXPECT_EQ(s.in_place.at(l), s.reopened.at(l)) << l;
    expect_same_runs();
}

TEST(SlopeOnEdit, AnInvertEditAfterANodeDeleteRefreshesTheRenumberedNodesConduits) {
    const auto edit = [](SWMM_Engine e) {
        // J2 loses its only conduit, so its delete takes no link with it.
        ASSERT_EQ(swmm_link_set_nodes(e, link_of(e, "C2"), node_of(e, "J1"), node_of(e, "O2")),
                  SWMM_OK);
        build_index(e);
        // The delete moves every later node down one row; the add puts the node count back.
        ASSERT_EQ(swmm_node_delete(e, node_of(e, "J2"), nullptr), SWMM_OK);
        ASSERT_EQ(swmm_node_add(e, "J6", SWMM_NODE_JUNCTION), SWMM_OK);
        ASSERT_EQ(swmm_node_set_invert_elev(e, node_of(e, "J3"), 10.5), SWMM_OK);
        ASSERT_EQ(swmm_node_pop_last(e, "J6"), SWMM_OK);
    };
    const auto s = edit_and_reopen(kInp, edit, {"C3", "C4"});
    EXPECT_NEAR(s.reopened.at("C3"), 0.005, 1e-5);
    EXPECT_NEAR(s.reopened.at("C4"), 0.015, 1e-5);
    for (const char* l : {"C3", "C4"})
        EXPECT_EQ(s.in_place.at(l), s.reopened.at(l)) << l;
    expect_same_runs();
}

TEST(SlopeOnEdit, AnInvertEditAfterANodeDeleteIsUndoneRefreshesTheRenumberedNodesConduits) {
    const auto edit = [](SWMM_Engine e) {
        ASSERT_EQ(swmm_link_set_nodes(e, link_of(e, "C2"), node_of(e, "J1"), node_of(e, "O2")),
                  SWMM_OK);
        SWMM_DeleteRecord record = nullptr;
        ASSERT_EQ(swmm_node_delete_recorded(e, node_of(e, "J2"), nullptr, &record), SWMM_OK);
        ASSERT_EQ(swmm_node_add(e, "J6", SWMM_NODE_JUNCTION), SWMM_OK);
        build_index(e);
        ASSERT_EQ(swmm_node_pop_last(e, "J6"), SWMM_OK);
        // The undo moves every later node up one row and puts the node count back.
        ASSERT_EQ(swmm_delete_record_restore(e, record), SWMM_OK);
        swmm_delete_record_destroy(record);
        ASSERT_EQ(swmm_node_set_invert_elev(e, node_of(e, "J3"), 10.5), SWMM_OK);
    };
    const auto s = edit_and_reopen(kInp, edit, {"C3", "C4"});
    EXPECT_NEAR(s.reopened.at("C3"), 0.005, 1e-5);
    EXPECT_NEAR(s.reopened.at("C4"), 0.015, 1e-5);
    for (const char* l : {"C3", "C4"})
        EXPECT_EQ(s.in_place.at(l), s.reopened.at(l)) << l;
    expect_same_runs();
}

TEST(SlopeOnEdit, AnInvertEditAfterASplitRefreshesTheNewConduit) {
    const auto edit = [](SWMM_Engine e) {
        ASSERT_EQ(swmm_node_add(e, "N9", SWMM_NODE_JUNCTION), SWMM_OK);
        ASSERT_EQ(swmm_link_add(e, "X5", SWMM_LINK_CONDUIT), SWMM_OK);
        build_index(e);
        ASSERT_EQ(swmm_link_pop_last(e, "X5"), SWMM_OK);
        ASSERT_EQ(swmm_node_pop_last(e, "N9"), SWMM_OK);
        // The split adds a node and a link, back to the counts the index was built at.
        ASSERT_EQ(swmm_conduit_split(e, link_of(e, "C1"), 0.5, "V1", "C1B", 0, nullptr, nullptr),
                  SWMM_OK);
        ASSERT_EQ(swmm_node_set_invert_elev(e, node_of(e, "O1"), 8.5), SWMM_OK);
    };
    const auto s = edit_and_reopen(kInp, edit, {"C1", "C1B"});
    EXPECT_NEAR(s.reopened.at("C1"), 0.01, 1e-5);
    EXPECT_NEAR(s.reopened.at("C1B"), 0.02, 1e-5);
    for (const char* l : {"C1", "C1B"})
        EXPECT_EQ(s.in_place.at(l), s.reopened.at(l)) << l;
    // The split puts V1 after the outfalls; the saved model lists it with the junctions, so the
    // binary outputs order the nodes differently.
    expect_same_link_reports();
}

// ---------------------------------------------------------------------------------------------
// #358: a run started from the engine that was edited reverses each adverse conduit as the open of
// the saved model does.
// ---------------------------------------------------------------------------------------------

/// kInp with its one line @p from replaced by @p to, written to the running test's folder as
/// @p name; returns its path.
std::string variant(const std::string& from, const std::string& to, const std::string& name) {
    std::string text = bytes(kInp);
    const auto at = text.find(from);
    EXPECT_NE(at, std::string::npos) << from;
    EXPECT_EQ(text.find(from, at + 1), std::string::npos) << from;
    if (at != std::string::npos)
        text.replace(at, from.size(), to);
    const std::string path = out_path(name);
    std::ofstream(path, std::ios::binary) << text;
    return path;
}

/// kInp with J3 raised above J4, so the open reverses C3.
std::string adverse_model() {
    return variant("J3      10     5", "J3      11.5   5", "adverse.inp");
}

TEST(SlopeOnEdit, AnAdverseConduitRunsReversedWithItsOffsetsLossesAndInitialFlow) {
    const auto edit = [](SWMM_Engine e) {
        const int c3 = link_of(e, "C3");
        ASSERT_EQ(swmm_link_set_offset_up(e, c3, 0.5), SWMM_OK);
        ASSERT_EQ(swmm_link_set_offset_dn(e, c3, 0.25), SWMM_OK);
        ASSERT_EQ(swmm_link_set_loss_coeff(e, c3, 0.5, 1.0, 0.0), SWMM_OK);
        ASSERT_EQ(swmm_link_set_initial_flow(e, c3, 1.5), SWMM_OK);
        ASSERT_EQ(swmm_node_set_invert_elev(e, node_of(e, "J3"), 12.0), SWMM_OK);
    };
    const auto s = edit_and_reopen(kInp, edit, {"C3"});
    EXPECT_GT(s.reopened.at("C3"), 0.0);
    EXPECT_EQ(s.in_place.at("C3"), -s.reopened.at("C3"));
    expect_same_runs();
}

TEST(SlopeOnEdit, AnEditThatTurnsAConduitTheOpenReversedDownhillRunsItAsAuthored) {
    const std::string inp = adverse_model();
    const auto edit = [](SWMM_Engine e) {
        ASSERT_EQ(swmm_node_set_invert_elev(e, node_of(e, "J3"), 10.0), SWMM_OK);
    };
    const auto s = edit_and_reopen(inp.c_str(), edit, {"C3"});
    EXPECT_GT(s.reopened.at("C3"), 0.0);
    EXPECT_EQ(s.in_place.at("C3"), -s.reopened.at("C3"));
    expect_same_runs();
}

TEST(SlopeOnEdit, ARestoredModelRunsAsTheSavedModel) {
    const std::string inp = adverse_model();
    const auto edit = [](SWMM_Engine e) {
        int restored = 0;
        ASSERT_EQ(swmm_links_restore_authored_orientation(e, &restored), SWMM_OK);
        EXPECT_EQ(restored, 1);
    };
    const auto s = edit_and_reopen(inp.c_str(), edit, {"C3"});
    EXPECT_GT(s.reopened.at("C3"), 0.0);
    EXPECT_EQ(s.in_place.at("C3"), -s.reopened.at("C3"));
    expect_same_runs();
}

TEST(SlopeOnEdit, AnAdverseConduitUnderFvRunsAsTheSavedModel) {
    const std::string inp =
        variant("FLOW_ROUTING         DYNWAVE", "FLOW_ROUTING         FV", "fv.inp");
    const auto edit = [](SWMM_Engine e) {
        ASSERT_EQ(swmm_node_set_invert_elev(e, node_of(e, "J3"), 11.5), SWMM_OK);
    };
    const auto s = edit_and_reopen(inp.c_str(), edit, {"C3"});
    EXPECT_GT(s.reopened.at("C3"), 0.0);
    EXPECT_EQ(s.in_place.at("C3"), -s.reopened.at("C3"));
    expect_same_runs();
}

TEST(SlopeOnEdit, AnAdverseDummyConduitStaysUnreversed) {
    const auto edit = [](SWMM_Engine e) {
        ASSERT_EQ(swmm_link_set_xsect(e, link_of(e, "C3"), SWMM_XSECT_DUMMY, 0.0, 0.0, 0.0, 0.0),
                  SWMM_OK);
        ASSERT_EQ(swmm_node_set_invert_elev(e, node_of(e, "J3"), 11.5), SWMM_OK);
    };
    const auto s = edit_and_reopen(kInp, edit, {"C3"});
    // The open never reverses a DUMMY conduit, so neither does the run.
    EXPECT_LT(s.reopened.at("C3"), 0.0);
    EXPECT_EQ(s.in_place.at("C3"), s.reopened.at("C3"));
    expect_same_runs();
}

/// The code swmm_engine_initialize returns for the model @p inp opened as @p tag, closed after.
int initialize_code(const std::string& inp, const std::string& tag,
                    const std::function<void(SWMM_Engine)>& edit) {
    SWMM_Engine e = nullptr;
    EXPECT_EQ(open_model(inp, tag, &e), SWMM_OK);
    if (e == nullptr)
        return SWMM_ERR_BADHANDLE;
    edit(e);
    if (tag == "open")
        EXPECT_EQ(swmm_model_write(e, out_path("saved.inp").c_str()), SWMM_OK);
    const int rc = swmm_engine_initialize(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return rc;
}

TEST(SlopeOnEdit, AnAdverseConduitUnderKinwaveIsRefusedAsInTheSavedModel) {
    const std::string inp =
        variant("FLOW_ROUTING         DYNWAVE", "FLOW_ROUTING         KINWAVE", "kinwave.inp");
    const auto edit = [](SWMM_Engine e) {
        ASSERT_EQ(swmm_node_set_invert_elev(e, node_of(e, "J3"), 11.5), SWMM_OK);
    };
    // Kinematic wave reverses nothing and refuses an adverse conduit (ERROR 115), in place as in
    // the saved model.
    const int in_place = initialize_code(inp, "open", edit);
    const int reopened = initialize_code(out_path("saved.inp"), "reopened", [](SWMM_Engine) {});
    EXPECT_NE(reopened, SWMM_OK);
    EXPECT_EQ(in_place, reopened);
    EXPECT_TRUE(report_has(out_path("reopened.rpt"), "ERROR 115"));
    EXPECT_TRUE(report_has(out_path("open.rpt"), "ERROR 115"));
}

TEST(SlopeOnEdit, AnAdverseConduitBesideAVirtualJunctionRunsAsTheSavedModel) {
    const auto edit = [](SWMM_Engine e) {
        ASSERT_EQ(swmm_conduit_split(e, link_of(e, "C1"), 0.5, "V1", "C1B", 0, nullptr, nullptr),
                  SWMM_OK);
        // O1 above V1: C1B runs uphill, and V1 becomes a sag between two conduits draining into it.
        ASSERT_EQ(swmm_node_set_invert_elev(e, node_of(e, "O1"), 10.0), SWMM_OK);
    };
    const auto s = edit_and_reopen(kInp, edit, {"C1", "C1B"});
    EXPECT_GT(s.reopened.at("C1B"), 0.0);
    EXPECT_EQ(s.in_place.at("C1B"), -s.reopened.at("C1B"));
    EXPECT_EQ(s.in_place.at("C1"), s.reopened.at("C1"));
    // The split puts V1 after the outfalls; the saved model lists it with the junctions.
    expect_same_link_reports();
}

} // namespace

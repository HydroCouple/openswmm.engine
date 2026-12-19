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
 *          only: the conduit keeps its ends (a reopened model reverses it). Files are written to
 *          data/slope_on_edit_out/<test name>/.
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

/// The in-place and reopened runs report the same link slopes and flows and write the same output.
void expect_same_runs() {
    for (const char* title : {"Link Summary", "Link Flow Summary"}) {
        const auto expected = section(out_path("reopened.rpt"), title);
        ASSERT_FALSE(expected.empty()) << title << " missing from the reopened model's report";
        EXPECT_EQ(section(out_path("open.rpt"), title), expected) << title;
    }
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
    // The reopened model reverses C3 under DYNWAVE; in place it keeps its ends and a negative slope.
    EXPECT_GT(s.reopened.at("C3"), 0.0);
    EXPECT_EQ(s.in_place.at("C3"), -s.reopened.at("C3"));
    EXPECT_EQ(s.in_place.at("C4"), s.reopened.at("C4"));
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

} // namespace

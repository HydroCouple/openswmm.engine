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
 * @file      test_input_error_order.cpp
 * @brief     Input errors in legacy's order and form: file order, one per row, only the
 *            first-pass errors when there are any, and each with its row (E3.3, benchmarks
 *            issue #7).
 *
 * @details Legacy reads the file twice. Its first pass registers every object and reads
 *          [OPTIONS]; a duplicate ID or a bad option ends the read there. Its second pass reports
 *          the first error of each row, in file order. v6 reported errors in the order its
 *          handlers raised them, several per row, and went on past a duplicate ID. Errors found
 *          after reading (undefined names) came after every other, checks legacy runs only on
 *          clean input were reported beside input errors, and [CONTROLS] was checked only when
 *          the run initialized, stopping at a rule's first bad line. The reader tests use stand-in section
 *          handlers; the engine tests run both engines on decks in data/input_error_order/ and
 *          write the reports there with the `_` prefix that .gitignore excludes.
 */

#include <gtest/gtest.h>

#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "core/SimulationContext.hpp"
#include "input/InputReader.hpp"
#include "input/SectionRegistry.hpp"

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_nodes.h>
#include <openswmm/engine/openswmm_tables.h>
#include <openswmm/legacy/engine/openswmm_solver.h>

namespace {

using openswmm::SimulationContext;
using Lines = std::vector<std::string>;

/** Reads @p text with @p registry's handlers. */
void read(const std::string& text, openswmm::input::SectionRegistry& registry,
          SimulationContext& ctx) {
    openswmm::input::InputReader reader(registry);
    reader.read_text(text, ctx);
}

/** A section whose rows starting with @p bad raise @p errors, in a row loop. */
void rowErrors(openswmm::input::SectionRegistry& registry, const char* tag, std::string bad,
               Lines errors) {
    registry.register_custom(tag, [bad, errors](SimulationContext& ctx, const Lines& lines) {
        for (const auto& line : lines) {
            ctx.input_row(lines, line);
            if (line.rfind(bad, 0) == 0)
                ctx.errors.insert(ctx.errors.end(), errors.begin(), errors.end());
        }
    });
}

std::string slurp(const std::string& path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

/** The report's error lines, in order. */
Lines errorLines(const std::string& rpt) {
    Lines out;
    std::size_t at = 0;
    while ((at = rpt.find("ERROR ", at)) != std::string::npos) {
        const auto end = rpt.find('\n', at);
        out.push_back(rpt.substr(at, end == std::string::npos ? end : end - at));
        at = end;
    }
    return out;
}

/** The N of each "at line N of [SECTION] section:" in @p rpt, in order. */
std::vector<int> atLines(const std::string& rpt) {
    std::vector<int> out;
    const std::string key = " at line ";
    for (auto at = rpt.find(key); at != std::string::npos; at = rpt.find(key, at + 1))
        out.push_back(std::stoi(rpt.substr(at + key.size())));
    return out;
}

/** The error codes of @p lines, in order ("  ERROR 209: ..." gives 209). */
std::vector<int> codes(const Lines& lines) {
    std::vector<int> out;
    for (const auto& line : lines) {
        const auto at = line.find("ERROR ");
        if (at != std::string::npos)
            out.push_back(std::stoi(line.substr(at + 6)));
    }
    return out;
}

/** Legacy runs input_error_order/<name>.inp, which must fail; its report's error lines. */
Lines legacyErrors(const std::string& name) {
    const std::string base = "input_error_order/_" + name + "_legacy";
    EXPECT_NE(swmm_run(("input_error_order/" + name + ".inp").c_str(), (base + ".rpt").c_str(),
                       (base + ".out").c_str()),
              0)
        << name;
    return errorLines(slurp(base + ".rpt"));
}

/** v6 opens input_error_order/<name>.inp, which must fail; its API error list. */
Lines v6Errors(const std::string& name) {
    const std::string base = "input_error_order/_" + name + "_v6";
    SWMM_Engine e = swmm_engine_create();
    EXPECT_NE(swmm_engine_open(e, ("input_error_order/" + name + ".inp").c_str(),
                               (base + ".rpt").c_str(), (base + ".out").c_str(), nullptr),
              SWMM_OK)
        << name;
    Lines out;
    for (int i = 0; i < swmm_get_error_count(e); ++i)
        out.emplace_back(swmm_get_error_at(e, i));
    swmm_engine_destroy(e);
    return out;
}

/** The report legacyErrors() or v6Errors() wrote for @p name; @p engine is "legacy" or "v6". */
std::string reportOf(const std::string& name, const std::string& engine) {
    return slurp("input_error_order/_" + name + "_" + engine + ".rpt");
}

} // namespace

TEST(InputErrorOrder, RowKeepsOnlyItsFirstError) {
    openswmm::input::SectionRegistry registry;
    rowErrors(registry, "A", "bad",
              {"ERROR 211: invalid number x", "ERROR 205: invalid keyword y"});
    SimulationContext ctx;
    read("[A]\nok\nbad row\n", registry, ctx);
    ASSERT_EQ(ctx.errors, Lines{"ERROR 211: invalid number x"});
    ASSERT_EQ(ctx.error_locations.size(), 1u);
    EXPECT_EQ(ctx.error_locations[0].section, "A");
    EXPECT_EQ(ctx.error_locations[0].line, 3);
    EXPECT_TRUE(ctx.error_locations[0].exact);
}

TEST(InputErrorOrder, ErrorsFollowTheFileNotTheHandlersPasses) {
    // The handler checks its rows twice and finds the later row's fault first.
    openswmm::input::SectionRegistry registry;
    registry.register_custom("A", [](SimulationContext& ctx, const Lines& lines) {
        for (const auto& line : lines) {
            ctx.input_row(lines, line);
            if (line == "late")
                ctx.errors.push_back("ERROR 211: invalid number late");
        }
        for (const auto& line : lines) {
            ctx.input_row(lines, line);
            if (line == "early")
                ctx.errors.push_back("ERROR 205: invalid keyword early");
        }
    });
    SimulationContext ctx;
    read("[A]\nearly\nlate\n", registry, ctx);
    EXPECT_EQ(ctx.errors,
              (Lines{"ERROR 205: invalid keyword early", "ERROR 211: invalid number late"}));
}

TEST(InputErrorOrder, SectionWithoutRowsKeepsEveryErrorInItsPlace) {
    // A handler that never names its row: its errors keep their section's place and none is
    // dropped as a second error of a row.
    openswmm::input::SectionRegistry registry;
    registry.register_custom("B", [](SimulationContext& ctx, const Lines&) {
        ctx.errors.push_back("ERROR 209: undefined object b1");
        ctx.errors.push_back("ERROR 209: undefined object b2");
    });
    rowErrors(registry, "A", "bad", {"ERROR 211: invalid number a"});
    SimulationContext ctx;
    read("[A]\nbad\n[B]\nrow\nrow\n[A]\nbad\n", registry, ctx);
    EXPECT_EQ(ctx.errors, (Lines{"ERROR 211: invalid number a", "ERROR 209: undefined object b1",
                                 "ERROR 209: undefined object b2", "ERROR 211: invalid number a"}));
    EXPECT_FALSE(ctx.error_locations[1].exact);
    EXPECT_EQ(ctx.error_locations[1].line, 4);
}

TEST(InputErrorOrder, FirstPassErrorsReplaceTheRest) {
    openswmm::input::SectionRegistry registry;
    rowErrors(registry, "A", "bad", {"ERROR 211: invalid number a"});
    rowErrors(registry, "B", "dup", {"  ERROR 207: duplicate ID name X"});
    rowErrors(registry, "OPTIONS", "bad", {"ERROR 205: invalid keyword FOO"});
    SimulationContext ctx;
    read("[A]\nbad\n[B]\ndup\n[A]\nbad\n[OPTIONS]\nbad\n", registry, ctx);
    EXPECT_EQ(ctx.errors,
              (Lines{"  ERROR 207: duplicate ID name X", "ERROR 205: invalid keyword FOO"}));
    EXPECT_TRUE(ctx.input_first_pass_failed);
}

TEST(InputErrorOrder, DuplicateRuleNameIsASecondPassError) {
    openswmm::input::SectionRegistry registry;
    rowErrors(registry, "A", "bad", {"ERROR 211: invalid number a"});
    rowErrors(registry, "CONTROLS", "RULE", {"ERROR 207: duplicate ID name R1"});
    SimulationContext ctx;
    read("[A]\nbad\n[CONTROLS]\nRULE R1\n", registry, ctx);
    EXPECT_EQ(ctx.errors.size(), 2u);
    EXPECT_FALSE(ctx.input_first_pass_failed);
}

TEST(InputErrorOrder, DuplicateIdIsTheOnlyErrorAsInLegacy) {
    const std::string deck = "input_error_order/duplicate_and_number.inp";
    const std::string legacy_rpt = "input_error_order/_duplicate_and_number_order_legacy.rpt";
    EXPECT_NE(swmm_run(deck.c_str(), legacy_rpt.c_str(),
                       "input_error_order/_duplicate_and_number_order_legacy.out"),
              0);
    const Lines legacy = errorLines(slurp(legacy_rpt));
    ASSERT_EQ(legacy.size(), 1u);
    EXPECT_EQ(legacy[0].rfind("ERROR 207: duplicate ID name J1", 0), 0u) << legacy[0];

    const std::string v6_rpt = "input_error_order/_duplicate_and_number_order_v6.rpt";
    SWMM_Engine e = swmm_engine_create();
    EXPECT_NE(swmm_engine_open(e, deck.c_str(), v6_rpt.c_str(), "", nullptr), SWMM_OK);
    ASSERT_EQ(swmm_get_error_count(e), 1);
    EXPECT_STREQ(swmm_get_error_at(e, 0), "  ERROR 207: duplicate ID name J1.");
    swmm_engine_destroy(e);
    EXPECT_EQ(errorLines(slurp(v6_rpt)),
              Lines{"ERROR 207: duplicate ID name J1. at line 18 of [OUTFALLS] section:"});
    EXPECT_EQ(atLines(slurp(v6_rpt)), atLines(slurp(legacy_rpt)));
}

// ---- Phase 2: errors found after reading take their rows' places --------------------------------

TEST(InputErrorOrder, UndefinedNameFoundAfterReadingKeepsItsRowsPlace) {
    // The gage name resolves after reading; its row comes before the unknown shape's.
    const Lines legacy = legacyErrors("resolver_row_order");
    EXPECT_EQ(codes(legacy), (std::vector<int>{209, 205})) << ::testing::PrintToString(legacy);
    const Lines v6 = v6Errors("resolver_row_order");
    EXPECT_EQ(codes(v6), codes(legacy)) << ::testing::PrintToString(v6);
    ASSERT_FALSE(v6.empty());
    EXPECT_EQ(v6[0], "  ERROR 209: undefined object RG9.");
}

TEST(InputErrorOrder, ConduitWithTwoUndefinedNodesIsOneError) {
    const Lines legacy = legacyErrors("two_undefined_nodes");
    ASSERT_EQ(legacy.size(), 1u) << ::testing::PrintToString(legacy);
    EXPECT_EQ(legacy[0].rfind("ERROR 209: undefined object J9", 0), 0u) << legacy[0];
    EXPECT_EQ(v6Errors("two_undefined_nodes"), Lines{"  ERROR 209: undefined object J9."});
}

TEST(InputErrorOrder, CurveSequenceWaitsForCleanInput) {
    // Legacy checks curve sequence in project_validate, which an input error skips.
    const Lines legacy = legacyErrors("curve_sequence_and_shape");
    EXPECT_EQ(codes(legacy), std::vector<int>{205}) << ::testing::PrintToString(legacy);
    const Lines v6 = v6Errors("curve_sequence_and_shape");
    EXPECT_EQ(codes(v6), codes(legacy)) << ::testing::PrintToString(v6);
}

TEST(InputErrorOrder, CurveSequenceAndAmbiguousOutletReportTogether) {
    // On clean input both checks run, the curves first.
    const Lines legacy = legacyErrors("curve_sequence_and_ambiguous_outlet");
    EXPECT_EQ(codes(legacy), (std::vector<int>{171, 108})) << ::testing::PrintToString(legacy);
    const Lines v6 = v6Errors("curve_sequence_and_ambiguous_outlet");
    EXPECT_EQ(codes(v6), codes(legacy)) << ::testing::PrintToString(v6);
}

/** A model built through the API whose storage curve SC1 is out of sequence. */
static void buildModelWithACurveOutOfSequence(SWMM_Engine e) {
    ASSERT_EQ(swmm_node_add(e, "J0", SWMM_NODE_JUNCTION), SWMM_OK);
    ASSERT_EQ(swmm_node_add(e, "OUT", SWMM_NODE_OUTFALL), SWMM_OK);
    ASSERT_EQ(swmm_link_add(e, "C1", SWMM_LINK_CONDUIT), SWMM_OK);
    ASSERT_EQ(swmm_link_set_nodes(e, 0, 0, 1), SWMM_OK);
    ASSERT_EQ(swmm_node_set_invert_elev(e, 0, 10.0), SWMM_OK);
    ASSERT_EQ(swmm_node_set_invert_elev(e, 1, 7.0), SWMM_OK);
    ASSERT_EQ(swmm_link_set_length(e, 0, 400.0), SWMM_OK);
    ASSERT_EQ(swmm_link_set_xsect(e, 0, SWMM_XSECT_CIRCULAR, 1.5, 0.0, 0.0, 0.0), SWMM_OK);
    ASSERT_EQ(swmm_curve_add(e, "SC1", 1 /* STORAGE */), SWMM_OK);
    const int sc1 = swmm_table_index(e, "SC1");
    ASSERT_GE(sc1, 0);
    for (const auto& [x, y] : {std::pair{0.0, 10.0}, std::pair{2.0, 20.0}, std::pair{1.0, 30.0}})
        ASSERT_EQ(swmm_table_add_point(e, sc1, x, y), SWMM_OK);
}

TEST(InputErrorOrder, ApiModelWithACurveOutOfSequenceStillFailsToFinalize) {
    // An opened deck checks curve sequence when it validates; a model built through the API has
    // no such stage, so finalizing it must still refuse the curve.
    SWMM_Engine e = swmm_engine_new();
    ASSERT_NE(e, nullptr);
    buildModelWithACurveOutOfSequence(e);
    EXPECT_NE(swmm_finalize_model(e), SWMM_OK);
    const char* msg = swmm_get_last_error_msg(e);
    EXPECT_NE(std::string(msg ? msg : "").find("ERROR 171"), std::string::npos) << (msg ? msg : "");
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

// ---- Phase 2b: [CONTROLS] lines are checked with the other input --------------------------------

TEST(InputErrorOrder, EveryBadRuleLineIsAnInputErrorInFileOrder) {
    const Lines legacy = legacyErrors("rules_before_cross_section");
    EXPECT_EQ(codes(legacy), (std::vector<int>{209, 209, 209, 209, 205}))
        << ::testing::PrintToString(legacy);
    const Lines v6 = v6Errors("rules_before_cross_section");
    EXPECT_EQ(v6, (Lines{"  ERROR 209: undefined object J9.", "  ERROR 209: undefined object P9.",
                         "  ERROR 209: undefined object J9.", "  ERROR 209: undefined object P9.",
                         "  ERROR 205: invalid keyword BOGUS."}));
}

TEST(InputErrorOrder, RuleLineAfterABadConditionIsStillChecked) {
    // The condition names no object; the action's setting is above an outlet's full opening.
    const Lines legacy = legacyErrors("rule_setting_above_one");
    EXPECT_EQ(codes(legacy), (std::vector<int>{205, 211})) << ::testing::PrintToString(legacy);
    const Lines v6 = v6Errors("rule_setting_above_one");
    EXPECT_EQ(codes(v6), codes(legacy)) << ::testing::PrintToString(v6);
}

TEST(InputErrorOrder, CleanRulesStillOpenAndInitialize) {
    SWMM_Engine e = swmm_engine_create();
    EXPECT_EQ(swmm_engine_open(e, "input_error_order/rules_clean.inp",
                               "input_error_order/_rules_clean_v6.rpt",
                               "input_error_order/_rules_clean_v6.out", nullptr),
              SWMM_OK);
    EXPECT_EQ(swmm_get_error_count(e), 0);
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

// ---- Phase 3: each input error with its row ----------------------------------------------------

TEST(InputErrorOrder, ReportGivesEachErrorTheLineLegacyGives) {
    for (const std::string name :
         {"resolver_row_order", "two_undefined_nodes", "rules_before_cross_section"}) {
        legacyErrors(name);
        v6Errors(name);
        const std::string legacy = reportOf(name, "legacy");
        const std::string v6 = reportOf(name, "v6");
        EXPECT_FALSE(atLines(legacy).empty()) << name;
        EXPECT_EQ(atLines(v6), atLines(legacy)) << name << "\n" << v6;
    }
    // The full section name, then the row as written.
    EXPECT_NE(slurp("input_error_order/_resolver_row_order_v6.rpt")
                  .find("ERROR 209: undefined object RG9. at line 14 of [SUBCATCHMENTS] section:\n"
                        "  S1  RG9  J1  1  50  100  0.5  0\n"),
              std::string::npos);
}

TEST(InputErrorOrder, LocationApiGivesTheRow) {
    SWMM_Engine e = swmm_engine_create();
    EXPECT_NE(swmm_engine_open(e, "input_error_order/resolver_row_order.inp",
                               "input_error_order/_resolver_row_order_api.rpt",
                               "input_error_order/_resolver_row_order_api.out", nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_get_error_count(e), 2);
    int line = -1;
    EXPECT_STREQ(swmm_get_error_location_at(e, 0, &line), "SUBCATCHMENTS");
    EXPECT_EQ(line, 14);
    EXPECT_STREQ(swmm_get_error_location_at(e, 1, &line), "XSECTIONS");
    EXPECT_EQ(line, 32);
    EXPECT_STREQ(swmm_get_error_location_at(e, 2, &line), "");
    EXPECT_EQ(line, 0);
    EXPECT_STREQ(swmm_get_error_location_at(e, 0, nullptr), "SUBCATCHMENTS");
    swmm_engine_destroy(e);
    EXPECT_STREQ(swmm_get_error_location_at(nullptr, 0, &line), "");
}

TEST(InputErrorOrder, ErrorWithoutARowHasNoLocation) {
    // A built model has no input rows.
    SWMM_Engine e = swmm_engine_new();
    ASSERT_NE(e, nullptr);
    buildModelWithACurveOutOfSequence(e);
    EXPECT_NE(swmm_finalize_model(e), SWMM_OK);
    ASSERT_GT(swmm_get_error_count(e), 0);
    int line = -1;
    EXPECT_STREQ(swmm_get_error_location_at(e, 0, &line), "");
    EXPECT_EQ(line, 0);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

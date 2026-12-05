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
 * @brief     Input errors in legacy's order: file order, one per row, and only the first-pass
 *            errors when there are any (E3.3 phase 1, benchmarks issue #7).
 *
 * @details Legacy reads the file twice. Its first pass registers every object and reads
 *          [OPTIONS]; a duplicate ID or a bad option ends the read there. Its second pass reports
 *          the first error of each row, in file order. v6 reported errors in the order its
 *          handlers raised them, several per row, and went on past a duplicate ID. The reader
 *          tests use stand-in section handlers; the engine test runs both engines on a deck in
 *          data/input_error_order/ and writes the reports there with the `_` prefix that
 *          .gitignore excludes.
 */

#include <gtest/gtest.h>

#include <fstream>
#include <string>
#include <vector>

#include "core/SimulationContext.hpp"
#include "input/InputReader.hpp"
#include "input/SectionRegistry.hpp"

#include <openswmm/engine/openswmm_engine.h>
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
    EXPECT_EQ(errorLines(slurp(v6_rpt)), Lines{"ERROR 207: duplicate ID name J1."});
}

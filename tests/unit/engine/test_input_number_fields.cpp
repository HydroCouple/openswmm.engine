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
 * @file      test_input_number_fields.cpp
 * @brief     A word where legacy reads a number, a keyword, a date or a name gets legacy's error
 *            (benchmarks issue #10).
 *
 * @details v6 read a word in a numeric field as 0 and ran; legacy stops with ERROR 211 naming it.
 *          The sweep takes valid decks, puts `abc` in place of each token after a row's name, and
 *          reads each such deck with legacy 5.3.0 and with v6 in this process. The first error each
 *          writes in its report must agree in code, message and line. The decks are the
 *          keyword_prefix decks and data/number_fields/extras.inp; rows of [TITLE] and [CONTROLS]
 *          are not swept. There is one TEST per input handler file; a file whose phase has not come
 *          yet is skipped, with its count. The mutant and its reports are written to
 *          data/number_fields/ with the `_` prefix that .gitignore excludes, and a mismatch keeps
 *          them as _mismatch_<handler>_<deck>_L<line>_T<token>.*.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "core/ErrorCodes.hpp"
#include "input/InputParseUtils.hpp"
#include "input/Tokenizer.hpp"

#include <openswmm/engine/openswmm_climate.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_inflows.h>
#include <openswmm/engine/openswmm_infrastructure.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_nodes.h>
#include <openswmm/engine/openswmm_pollutants.h>
#include <openswmm/engine/openswmm_reactions.h>
#include <openswmm/engine/openswmm_subcatchments.h>
#include <openswmm/engine/openswmm_tables.h>
#include <openswmm/legacy/engine/openswmm_solver.h>

namespace {

namespace fs = std::filesystem;
using Lines = std::vector<std::string>;

const char* const kDecks[] = {
    "keyword_prefix/network.inp",  "keyword_prefix/nodes.inp",  "keyword_prefix/hydrology.inp",
    "keyword_prefix/inflows.inp",  "keyword_prefix/inlets.inp", "number_fields/extras.inp",
    "number_fields/hydrology.inp", "number_fields/inflows.inp", "number_fields/quality.inp",
    "number_fields/infra.inp",     "number_fields/files.inp"};

const std::set<std::string> kNotSwept = {"TITLE", "CONTROLS"};

/** The sections each input handler file reads. */
const std::map<std::string, Lines> kSections = {
    {"Nodes", {"JUNCTIONS", "OUTFALLS", "DIVIDERS", "STORAGE"}},
    {"Links",
     {"CONDUITS", "PUMPS", "ORIFICES", "WEIRS", "OUTLETS", "XSECTIONS", "LOSSES", "TRANSECTS"}},
    {"Catchment", {"SUBCATCHMENTS", "SUBAREAS", "INFILTRATION", "RAINGAGES"}},
    {"Hydrology",
     {"EVAPORATION", "TEMPERATURE", "SNOWPACKS", "AQUIFERS", "GROUNDWATER", "GWF", "LID_CONTROLS",
      "LID_USAGE"}},
    {"Inflows", {"PATTERNS", "INFLOWS", "DWF", "RDII", "HYDROGRAPHS"}},
    {"Infra", {"STREETS", "INLETS", "INLET_USAGE", "ADJUSTMENTS", "EVENTS"}},
    {"Files", {"FILES"}},
    {"Quality",
     {"POLLUTANTS", "LANDUSES", "COVERAGES", "BUILDUP", "WASHOFF", "TREATMENT", "LOADINGS"}},
    {"Tables", {"TIMESERIES", "CURVES"}},
    {"Controls", {"REPORT"}},
    {"Options", {"OPTIONS"}}};

/** Handler files whose phase of benchmarks #10 has not come yet. */
const std::set<std::string> kPending = {};

/**
 * Where legacy's error for a bad token @p ti of a row names the token before it, and v6 names the
 * bad one (owner, 2026-12-09: v6 keeps the more specific name):
 * - [HYDROGRAPHS] Dmax/Drecov/Dinit (rdii_readUnitHydParams reports tok[i + 2] for tok[i + 3]);
 * - [POLLUTANTS] Cinit (landuse_readPollutParams reports Cdwf);
 * - [BUILDUP] EXT scaling factor and series (landuse_readBuildupParams reports the token before).
 */
bool legacyNamesTokenBefore(const std::string& section, const Lines& tok, std::size_t ti) {
    using openswmm::input::legacy_findmatch;
    if (section == "HYDROGRAPHS")
        return ti >= 6 && ti <= 8 && legacy_findmatch(tok[2], {"SHORT", "MEDIUM", "LONG"}) >= 0;
    if (section == "POLLUTANTS")
        return ti == 10;
    if (section == "BUILDUP")
        return (ti == 4 || ti == 5) &&
               legacy_findmatch(tok[2], {"NONE", "POW", "EXP", "SAT", "EXT"}) == 4;
    return false;
}

/** The input handler file that reads @p section, or "" when kSections does not list it. */
std::string handlerOf(const std::string& section) {
    for (const auto& [handler, sections] : kSections)
        if (std::find(sections.begin(), sections.end(), section) != sections.end())
            return handler;
    return "";
}

std::string slurp(const std::string& path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

Lines readLines(const std::string& path) {
    Lines out;
    std::istringstream in(slurp(path));
    for (std::string line; std::getline(in, line);)
        out.push_back(line);
    return out;
}

/**
 * The report's first error as both engines word it: "ERROR nnn: <message> at line N". v6 keeps
 * its message's period before " at line" and names the section in full where legacy abbreviates
 * it, so the period and the section are dropped. v6 may also say where in its message (" in
 * [CURVES] row C1"), which legacy leaves to the line number; that is dropped too. Empty when the
 * report has no error.
 */
std::string firstError(const std::string& rpt) {
    const auto at = rpt.find("ERROR ");
    if (at == std::string::npos)
        return "";
    std::string line = rpt.substr(at, rpt.find('\n', at) - at);
    // Legacy formats ERROR 185 into the buffer validateLidProc built the LID's name in, so its
    // report shows the message's template where the name belongs (report_writeErrorMsg): only
    // the code is compared.
    if (line.rfind("ERROR 185:", 0) == 0)
        return "ERROR 185";
    if (const auto of = line.find(" of ["); of != std::string::npos)
        line.erase(of);
    if (const auto in = line.find(" in ["); in != std::string::npos)
        if (const auto p = line.find(". at line ", in); p != std::string::npos)
            line.erase(in, p - in);
    if (const auto p = line.find(". at line "); p != std::string::npos)
        line.erase(p, 1);
    // Legacy's ERROR 235 text ends in a period with no space before " at line" is added.
    if (const auto p = line.find(".at line "); p != std::string::npos)
        line.replace(p, 1, " ");
    return line;
}

/** Legacy reads @p inp (swmm_open, swmm_close); the first error of its report. */
std::string legacyFirst(const std::string& inp, const std::string& base) {
    fs::remove(base + ".rpt");
    swmm_open(inp.c_str(), (base + ".rpt").c_str(), (base + ".out").c_str());
    swmm_close();
    return firstError(slurp(base + ".rpt"));
}

/** v6 opens @p inp; the first error of its report. A clean open leaves no report behind. */
std::string v6First(const std::string& inp, const std::string& base) {
    fs::remove(base + ".rpt");
    SWMM_Engine e = swmm_engine_create();
    swmm_engine_open(e, inp.c_str(), (base + ".rpt").c_str(), (base + ".out").c_str(), nullptr);
    swmm_engine_destroy(e);
    return firstError(slurp(base + ".rpt"));
}

const std::string kMutant = "number_fields/_mutant";

struct Sweep {
    int mutants = 0;
    Lines mismatches;
};

/**
 * Every mutant of every row the @p handler file reads, through both engines: each token after the
 * row's name, in turn, becomes each of @p values.
 */
Sweep sweep(const std::string& handler, const Lines& values) {
    const std::string keep = "_mismatch_" + handler + "_";
    for (const auto& f : fs::directory_iterator("number_fields"))
        if (f.path().filename().string().rfind(keep, 0) == 0)
            fs::remove(f.path());

    Sweep s;
    for (const std::string deck : kDecks) {
        const Lines lines = readLines(deck);
        std::string stem = deck.substr(0, deck.size() - 4);
        std::replace(stem.begin(), stem.end(), '/', '_');
        std::string section;
        for (std::size_t li = 0; li < lines.size(); ++li) {
            std::istringstream row(lines[li].substr(0, lines[li].find(';')));
            Lines tok;
            for (std::string t; row >> t;)
                tok.push_back(t);
            if (tok.empty())
                continue;
            if (tok[0].front() == '[') {
                section = tok[0].substr(1, tok[0].find(']') - 1);
                continue;
            }
            if (kNotSwept.count(section) != 0)
                continue;
            const std::string h = handlerOf(section);
            if (h.empty()) {
                ADD_FAILURE() << deck << " line " << li + 1 << ": [" << section
                              << "] has no handler file in kSections";
                continue;
            }
            if (h != handler)
                continue;
            for (std::size_t ti = 1; ti < tok.size(); ++ti) {
                if (tok[ti].front() == '"')
                    continue;
                for (const std::string& value : values) {
                    Lines mut = tok;
                    mut[ti] = value;
                    std::string text;
                    for (std::size_t i = 0; i < lines.size(); ++i) {
                        if (i != li) {
                            text += lines[i] + "\n";
                            continue;
                        }
                        for (const auto& t : mut)
                            text += t + "  ";
                        text += "\n";
                    }
                    std::ofstream(kMutant + ".inp") << text;
                    const std::string lg = legacyFirst(kMutant + ".inp", kMutant + ".legacy");
                    const std::string v6 = v6First(kMutant + ".inp", kMutant + ".v6");
                    ++s.mutants;
                    if (lg == v6)
                        continue;
                    // Owner (2026-12-05): a [REPORT] name not in the model stays v6's WARNING 109.
                    if (section == "REPORT" && lg.rfind("ERROR 209:", 0) == 0 && v6.empty())
                        continue;
                    // Owner (2026-12-13): a word in [POLLUTANTS] Mwt, which legacy does not read,
                    // is v6's ERROR 211 (PollutantMwtIsANumber).
                    if (section == "POLLUTANTS" && ti == 11 && lg.empty() &&
                        v6.rfind("ERROR 211: invalid number " + value + " ", 0) == 0)
                        continue;
                    if (legacyNamesTokenBefore(section, tok, ti)) {
                        std::string named = v6;
                        if (const auto at = named.find(" " + value + " "); at != std::string::npos)
                            named.replace(at + 1, value.size(), tok[ti - 1]);
                        if (lg == named)
                            continue;
                    }
                    const std::string tag = "number_fields/" + keep + stem + "_L" +
                                            std::to_string(li + 1) + "_T" + std::to_string(ti) +
                                            (value == "abc" ? "" : "_V" + value);
                    for (const char* ext : {".inp", ".legacy.rpt", ".v6.rpt"})
                        if (fs::exists(kMutant + ext))
                            fs::copy_file(kMutant + ext, tag + ext,
                                          fs::copy_options::overwrite_existing);
                    s.mismatches.push_back(deck + " line " + std::to_string(li + 1) + " [" +
                                           section + "] token " + std::to_string(ti) + " (" +
                                           tok[ti] + " -> " + value + "): legacy '" + lg +
                                           "', v6 '" + v6 + "'");
                }
            }
        }
    }
    return s;
}

/**
 * The sweep of @p handler agrees with legacy. Each token becomes `abc`; a handler file whose
 * range checks are ported is also swept with `-1` and `0`, legacy's commonest range limits.
 */
void expectLegacyErrors(const std::string& handler, const Lines& values = {"abc"}) {
    const Sweep s = sweep(handler, values);
    ASSERT_GT(s.mutants, 0) << handler;
    if (kPending.count(handler) != 0)
        GTEST_SKIP() << s.mismatches.size() << " of " << s.mutants << " " << handler
                     << " mutants differ from legacy; benchmarks #10 phase pending";
    EXPECT_TRUE(s.mismatches.empty())
        << s.mismatches.size() << " of " << s.mutants << " " << handler
        << " mutants differ from legacy (files: data/number_fields/_mismatch_" << handler << "_*)";
    for (std::size_t i = 0; i < s.mismatches.size() && i < 20; ++i)
        ADD_FAILURE() << s.mismatches[i];
}

} // namespace

TEST(NumberFields, NodesMatchLegacy) {
    expectLegacyErrors("Nodes", {"abc", "-1", "0"});
}
TEST(NumberFields, LinksMatchLegacy) {
    expectLegacyErrors("Links", {"abc", "-1", "0"});
}
TEST(NumberFields, CatchmentMatchesLegacy) {
    expectLegacyErrors("Catchment", {"abc", "-1", "0"});
}
TEST(NumberFields, HydrologyMatchesLegacy) {
    expectLegacyErrors("Hydrology", {"abc", "-1", "0"});
}
TEST(NumberFields, InflowsMatchLegacy) {
    expectLegacyErrors("Inflows", {"abc", "-1", "0"});
}
TEST(NumberFields, InfraMatchesLegacy) {
    expectLegacyErrors("Infra", {"abc", "-1", "0"});
}
TEST(NumberFields, FilesMatchesLegacy) {
    expectLegacyErrors("Files", {"abc", "-1", "0"});
}
TEST(NumberFields, QualityMatchesLegacy) {
    expectLegacyErrors("Quality", {"abc", "-1", "0"});
}
TEST(NumberFields, TablesMatchLegacy) {
    expectLegacyErrors("Tables");
}
TEST(NumberFields, ReportMatchesLegacy) {
    expectLegacyErrors("Controls");
}
TEST(NumberFields, OptionsMatchLegacy) {
    expectLegacyErrors("Options");
}

TEST(NumberFields, PlusSignReadsItsValueOnEveryPlatform) {
    using openswmm::input::parse_double_strict;
    using openswmm::input::to_double;
    EXPECT_EQ(to_double("+5"), 5.0);
    EXPECT_EQ(to_double("+2.5e1"), 25.0);
    double v = 0.0;
    EXPECT_TRUE(parse_double_strict("+5", v));
    EXPECT_EQ(v, 5.0);
}

TEST(NumberFields, OnlyAWholeNumberIsANumber) {
    using openswmm::input::parse_double_strict;
    for (const char* ok : {"0", "5", "-5", "+5", ".5", "5.", "1e5", "1E-5", "-0.25"}) {
        double v = -1.0;
        EXPECT_TRUE(parse_double_strict(ok, v)) << ok;
    }
    for (const char* bad :
         {"abc", "1.5.3", "1e", "-", ".", "+", "++5", "+-5", "5abc", "0x10", "-0x10", "+0X1"}) {
        double v = -1.0;
        EXPECT_FALSE(parse_double_strict(bad, v)) << bad;
        EXPECT_EQ(v, -1.0) << bad;
    }
}

TEST(NumberFields, IntegerFieldReadsAsLegacyGetInt) {
    using openswmm::input::parse_int_legacy;
    const std::pair<const char*, int> cases[] = {{"3", 3},     {"1.999", 2},   {"2.5", 2},
                                                 {"-2.5", -2}, {"-1.995", -2}, {"0", 0}};
    for (const auto& [token, expected] : cases) {
        int n = -99;
        EXPECT_TRUE(parse_int_legacy(token, n)) << token;
        EXPECT_EQ(n, expected) << token;
    }
    int n = -99;
    EXPECT_FALSE(parse_int_legacy("abc", n));
    EXPECT_EQ(n, -99);
}

TEST(NumberFields, FirstBadFieldIsTheRowsError) {
    using openswmm::format_error;
    using openswmm::input::numbers_ok;
    const Lines tok = {"J1", "100", "abc", "xyz"};
    Lines errors;
    EXPECT_FALSE(numbers_ok(errors, tok, {1, 2, 3, 9}));
    EXPECT_EQ(errors, Lines{format_error(openswmm::ERR_NUMBER, "abc")});
    errors.clear();
    EXPECT_TRUE(numbers_ok(errors, tok, {1, 9}));
    EXPECT_TRUE(errors.empty());
    EXPECT_FALSE(numbers_ok(errors, tok, {3}, openswmm::ERR_NAME));
    EXPECT_EQ(errors, Lines{format_error(openswmm::ERR_NAME, "xyz")});
}

TEST(NumberFields, StartDryDaysStaysLenient) {
    // Legacy reads START_DRY_DAYS with atof (project.c:592): a word reads 0.
    std::string deck = slurp("number_fields/extras.inp");
    const std::string options = "[OPTIONS]\n";
    deck.insert(deck.find(options) + options.size(), "START_DRY_DAYS       abc\n");
    const std::string inp = "number_fields/_start_dry_days.inp";
    std::ofstream(inp) << deck;
    EXPECT_EQ(legacyFirst(inp, "number_fields/_start_dry_days.legacy"), "");
    EXPECT_EQ(v6First(inp, "number_fields/_start_dry_days.v6"), "");
}

namespace {

/** extras.inp with its second [TIMESERIES] row replaced by @p rows, written to @p inp. */
void writeTimeseriesDeck(const std::string& inp, const std::string& rows) {
    std::string deck = slurp("number_fields/extras.inp");
    const std::string last = "TS1   1:00   0.0\n";
    deck.replace(deck.find(last), last.size(), rows);
    std::ofstream(inp) << deck;
}

/** The points v6 reads for TS1 from @p inp. */
std::vector<std::pair<double, double>> timeseriesPoints(const std::string& inp) {
    std::vector<std::pair<double, double>> out;
    SWMM_Engine e = swmm_engine_create();
    EXPECT_EQ(swmm_engine_open(e, inp.c_str(), "number_fields/_ts_points.rpt",
                               "number_fields/_ts_points.out", nullptr),
              SWMM_OK)
        << inp;
    const int idx = swmm_table_index(e, "TS1");
    int n = 0;
    swmm_table_get_point_count(e, idx, &n);
    for (int i = 0; i < n; ++i) {
        double x = 0.0, y = 0.0;
        swmm_table_get_point(e, idx, i, &x, &y);
        out.emplace_back(x, y);
    }
    swmm_engine_destroy(e);
    return out;
}

} // namespace

// Legacy table_readTimeseries reads any number of [date] time value entries from one row; v6
// read the first and dropped the rest without a word.
TEST(NumberFields, TimeseriesRowReadsEveryEntry) {
    const std::string one = "number_fields/_ts_one_row.inp";
    const std::string rows = "number_fields/_ts_rows.inp";
    writeTimeseriesDeck(one, "TS1   1:00   0.5   01/01/2020 2:00   0.25   3.5   0.0\n");
    writeTimeseriesDeck(rows, "TS1   1:00   0.5\nTS1   01/01/2020 2:00   0.25\nTS1   3.5   0.0\n");
    const auto a = timeseriesPoints(one);
    EXPECT_EQ(a.size(), 4u);
    EXPECT_EQ(a, timeseriesPoints(rows));
    EXPECT_EQ(legacyFirst(one, "number_fields/_ts_one_row.legacy"), "");
}

// A [TIMESERIES] row that legacy refuses gets legacy's error: too few tokens, or a time or a value
// legacy cannot read. A leading integer is a time to legacy (`1abc` is 1:00), and an entry cut
// short by the row's end is dropped without an error.
TEST(NumberFields, TimeseriesErrorsMatchLegacy) {
    const char* const rows[] = {"TS1   1.0",
                                "TS1   1:00   0.0   2:00",
                                "TS1   01/01/2020   1:00",
                                "TS1   1:00   0.0   01/01/2020",
                                "TS1   1:00   0.0   abc   1.0",
                                "TS1   1:00   0.0   2:00   abc",
                                "TS1   1abc   0.0",
                                "TS1   1:-5   0.0",
                                "TS1   FILE"};
    const std::string inp = "number_fields/_ts_case.inp";
    for (const char* row : rows) {
        writeTimeseriesDeck(inp, std::string(row) + "\n");
        EXPECT_EQ(v6First(inp, "number_fields/_ts_case.v6"),
                  legacyFirst(inp, "number_fields/_ts_case.legacy"))
            << row;
    }
}

namespace {

/** extras.inp with a [CURVES] section of @p rows appended, written to @p inp. */
void writeCurvesDeck(const std::string& inp, const std::string& rows) {
    std::ofstream(inp) << slurp("number_fields/extras.inp") << "\n[CURVES]\n" << rows;
}

/** @p base with its row @p row (exactly as written there) replaced by @p with, to @p inp. */
void writeExtrasDeck(const std::string& inp, const std::string& row, const std::string& with,
                     const std::string& base = "number_fields/extras.inp") {
    std::string text = slurp(base);
    const auto at = text.find(row + "\n");
    if (at != std::string::npos)
        text.replace(at, row.size(), with);
    std::ofstream(inp) << text;
}

/** Every error of the report at @p rpt, each as firstError words it. */
Lines allErrors(const std::string& rpt) {
    Lines out;
    const std::string text = slurp(rpt);
    for (auto at = text.find("ERROR "); at != std::string::npos; at = text.find("ERROR ", at + 1))
        // Not the template legacy's ERROR 185 shows after its message (see firstError).
        if (text.substr(at, text.find('\n', at) - at).find("%s") == std::string::npos)
            out.push_back(firstError(text.substr(at)));
    return out;
}

} // namespace

// Legacy table_readCurve reads a curve's type from its first row only and every later token as
// an x y pair, so a type repeated on a later row is ERROR 211 and a pair cut short ERROR 203. A
// row of the name alone is ERROR 203 before the curve's first row is read, and a curve goes on
// across [CURVES] sections. Every error of the report is compared, not only the first.
TEST(NumberFields, CurvesErrorsMatchLegacy) {
    const char* const cases[] = {"C1  STORAGE  0  10\nC1  STORAGE  5  20\n",
                                 "C1  STORAGE  0  10  5\n",
                                 "C1  STORAGE  0  10\nC1  5\n",
                                 "C1  STORAGE\nC1  0  10\n",
                                 "C1  STORAGE  0  10\n\n[CURVES]\nC1  5  20\n",
                                 "C1  GENERAL  0  10\nC1  5  20\n",
                                 "C1\nC1  STORAGE  0  10\n"};
    const std::string inp = "number_fields/_curve_case.inp";
    for (const char* rows : cases) {
        writeCurvesDeck(inp, rows);
        ASSERT_TRUE(fs::exists(inp)) << "run from tests/unit/engine/data";
        legacyFirst(inp, "number_fields/_curve_case.legacy");
        ASSERT_TRUE(fs::exists("number_fields/_curve_case.legacy.rpt")) << rows;
        v6First(inp, "number_fields/_curve_case.v6");
        EXPECT_EQ(allErrors("number_fields/_curve_case.v6.rpt"),
                  allErrors("number_fields/_curve_case.legacy.rpt"))
            << rows;
    }
}

// Legacy registers every row's name in its counting pass, so a node row it refuses still defines
// the node and the rows naming it read as before: the refused row's error is the deck's only one.
// v6 left a node refused for a keyword or too few items undefined, and each row naming it added
// ERROR 209. The row's checks run in legacy's order (an outfall's invert before its type), and an
// outfall's gate is read only when it ends the row (a route-to follows it here). Every error of
// the report is compared.
TEST(NumberFields, NodeRowErrorsMatchLegacy) {
    const std::pair<const char*, const char*> cases[] = {
        {"O1   80   FREE   NO", "O1   80   abc   NO"},
        {"O1   80   FREE   NO", "O1   80"},
        {"O1   80   FREE   NO", "O1   abc   xyz   NO"},
        {"O1   80   FREE   NO", "O1   80   FREE   abc   S1"},
        {"J1   100   10   0   0   0", "J1"},
        {"J1   100   10   0   0   0", "J1   100   abc   0   0   0"},
        {"SU1   90   8   0   FUNCTIONAL   100   0   50   0   0   0.5",
         "SU1   abc   8   0   xyz   100   0   50"}};
    const std::string inp = "number_fields/_node_case.inp";
    for (const auto& [row, with] : cases) {
        writeExtrasDeck(inp, row, with);
        ASSERT_NE(slurp(inp).find(with), std::string::npos) << "run from tests/unit/engine/data";
        legacyFirst(inp, "number_fields/_node_case.legacy");
        ASSERT_TRUE(fs::exists("number_fields/_node_case.legacy.rpt")) << with;
        v6First(inp, "number_fields/_node_case.v6");
        EXPECT_EQ(allErrors("number_fields/_node_case.v6.rpt"),
                  allErrors("number_fields/_node_case.legacy.rpt"))
            << with;
    }
}

// A link or transect row legacy refuses for too few items still defines its link or transect, as
// legacy's counting pass registers every name, so the [XSECTIONS] rows naming it read as before.
// v6 skipped a short link row without a word (its [XSECTIONS] row then failed instead) and read a
// short weir, X1, NC or GR row with defaults. The NC and GR cases keep an earlier full row, so TR1
// stays valid. A word in a geometry field is ERROR 211, but legacy does not read a
// CUSTOM shape's Geom3 and Geom4, and reads Barrels and the culvert code with atoi ("2abc" is 2, a
// word in the culvert code is 0). Every error of the report is compared.
TEST(NumberFields, LinkRowErrorsMatchLegacy) {
    const std::pair<const char*, const char*> cases[] = {
        {"C2   J2   J1   400   0.013   0   0", "C2   J2   J1   400"},
        {"W1   SU1   J1   ROADWAY   1   3.33   NO   0   0   NO   10   PAVED   WC1",
         "W1   SU1   J1   ROADWAY   1"},
        {"NC   0.03   0.03   0.015", "NC   0.03   0.03   0.015\nNC   0.03   0.03"},
        {"X1   TR1   4   0   30   0   0   0   1   1   0", "X1   TR1   4   0   30"},
        {"GR   10   0   5   10   5   20   10   30", "GR   10   0   5   10\nGR   5   20   10"},
        {"C1   CIRCULAR   1   0   0   0   1   0", "C1   CIRCULAR   1   0   abc   0   1   0"},
        {"C2   CUSTOM     2   SC1   0   0   1", "C2   CUSTOM     2   SC1   abc   xyz   1"},
        {"C1   CIRCULAR   1   0   0   0   1   0", "C1   CIRCULAR   1   0   0   0   2abc   abc"}};
    const std::string inp = "number_fields/_link_case.inp";
    for (const auto& [row, with] : cases) {
        writeExtrasDeck(inp, row, with);
        ASSERT_NE(slurp(inp).find(with), std::string::npos) << "run from tests/unit/engine/data";
        legacyFirst(inp, "number_fields/_link_case.legacy");
        ASSERT_TRUE(fs::exists("number_fields/_link_case.legacy.rpt")) << with;
        v6First(inp, "number_fields/_link_case.v6");
        EXPECT_EQ(allErrors("number_fields/_link_case.v6.rpt"),
                  allErrors("number_fields/_link_case.legacy.rpt"))
            << with;
    }
}

// Legacy's value ranges for nodes, links and transects, as it tests them: a storage shape's
// parameters and its exfiltration's Green-Ampt parameters (two exfiltration items are ERROR 203),
// a weir's coefficients, end contractions and road width, a cross section xsect_setParams refuses
// (ERROR 119; an open rectangle that is not a conduit ignores Geom3), a CUSTOM depth and a culvert
// code (ERROR 211). Then the checks legacy makes without a line: a conduit's length (111) and
// roughness (113), link by link, a node's initial depth above its full and surcharge depths (138,
// with ponding allowed too; only a 2D deck's storage unit may start ponded), a storage unit's
// negative volume at full depth (140), a divider's link that does not touch it (136) and its
// weir's parameters (137), and a transect's stations, roughness, banks and depth (223 to 231) when
// the next NC row or section starts; a station left of the one before it is ERROR 221 at its GR
// row, as its factor places it, and an NC row's negative or missing channel roughness ERROR 211 or
// 227 naming nothing. v6 ran all of these. Every error of the report is compared.
TEST(NumberFields, NodeAndLinkRangesMatchLegacy) {
    // A divider D1 that both C2 and C3 leave, as kinematic wave requires.
    const char* const kTwoConduits =
        "C2   J2   J1   400   0.013   0   0\nC3   J3   J1   400   0.013   0   0";
    const std::pair<const char*, const char*> cases[] = {
        {"SU1   90   8   0   FUNCTIONAL   100   0   50   0   0   0.5",
         "SU1   90   8   0   FUNCTIONAL   100   0   -50   0   0   0.5"},
        {"SU1   90   8   0   FUNCTIONAL   100   0   50   0   0   0.5",
         "SU1   90   8   0   FUNCTIONAL   100   0   50   0   0   -0.5"},
        {"SU1   90   8   0   FUNCTIONAL   100   0   50   0   0   0.5",
         "SU1   90   8   9   FUNCTIONAL   100   0   50   0   0   0.5"},
        {"SU1   90   8   0   FUNCTIONAL   100   0   50   0   0   0.5",
         "SU1   90   8   9   FUNCTIONAL   100   0   50   0   0   0.5\n\n[OPTIONS]\n"
         "ALLOW_PONDING   YES\n\n[STORAGE]"},
        {"SU2   90   8   0   CONICAL   20   10   0.5   0   0   4   0.5   0.25",
         "SU2   90   8   0   CONICAL   0   10   0.5   0   0   4   0.5   0.25"},
        {"SU2   90   8   0   CONICAL   20   10   0.5   0   0   4   0.5   0.25",
         "SU2   90   8   0   CONICAL   20   10   0.5   0   0   4   0.5   2"},
        {"SU2   90   8   0   CONICAL   20   10   0.5   0   0   4   0.5   0.25",
         "SU2   90   8   0   CONICAL   20   10   0.5   0   0   4   0.5"},
        {"SU1   90   8   0   FUNCTIONAL   100   0   50   0   0   0.5",
         "SU1   90   8   0   FUNCTIONAL   -100   0   50   0   0   0.5"},
        {"C1   J1   O1   400   0.013   0   0   0   0\nC2   J2   J1   400   0.013   0   0",
         "C1   J1   O1   400   0   0   0   0   0\nC2   J2   J1   0   0.013   0   0"},
        {kTwoConduits, "C2   D1   J1   400   0.013   0   0\nC3   D1   J1   400   0.013   0   0\n\n"
                       "[DIVIDERS]\nD1   95   C1   WEIR   0   1.5   1.25   0   0   0   0"},
        {kTwoConduits, "C2   D1   J1   400   0.013   0   0\nC3   D1   J1   400   0.013   0   0\n\n"
                       "[DIVIDERS]\nD1   95   C2   WEIR   0   0   1.25   0   0   0   0"},
        {kTwoConduits, "C2   D1   J1   400   0.013   0   0\nC3   D1   J1   400   0.013   0   0\n\n"
                       "[DIVIDERS]\nD1   95   C2   WEIR   100   1.5   1.25   0   0   0   0"},
        {"W1   SU1   J1   ROADWAY   1   3.33   NO   0   0   NO   10   PAVED   WC1",
         "W1   SU1   J1   ROADWAY   1   3.33   NO   -2   0   NO   10   PAVED   WC1"},
        {"W1   SU1   J1   ROADWAY   1   3.33   NO   0   0   NO   10   PAVED   WC1",
         "W1   SU1   J1   ROADWAY   1   3.33   NO   *   0   NO   -10   PAVED   WC1"},
        {"W1   RECT_OPEN  1   2   0   0", "W1   RECT_OPEN  1   0   0   0"},
        {"W1   RECT_OPEN  1   2   0   0", "W1   RECT_OPEN  1   2   5   0"},
        {"C1   CIRCULAR   1   0   0   0   1   0", "C1   RECT_OPEN   1   2   3   0   1   0"},
        {"C1   CIRCULAR   1   0   0   0   1   0", "C1   TRAPEZOIDAL   1   0   0   0   1   0"},
        {"C1   CIRCULAR   1   0   0   0   1   0", "C1   CIRCULAR   1   0   0   0   1   -1"},
        {"C2   CUSTOM     2   SC1   0   0   1", "C2   CUSTOM     0   SC1   0   0   1"},
        {"GR   10   0   5   10   5   20   10   30", "GR   10   0   5   -1   5   20   10   30"},
        {"X1   TR1   4   0   30   0   0   0   1   1   0",
         "X1   TR1   4   0   -1   0   0   0   1   1   0"},
        {"X1   TR1   4   0   30   0   0   0   1   1   0",
         "X1   TR1   4   0   30   0   0   0   1   -1   0"},
        {"NC   0.03   0.03   0.015", "NC   -0.03   0.03   0.015"},
        {"NC   0.03   0.03   0.015", "NC   0.03   0.03   0"},
        {"GR   10   0   5   10   5   20   10   30", "GR   10   0"},
        {"GR   10   0   5   10   5   20   10   30", "GR   10   0   10   30"},
        {"GR   10   0   5   10   5   20   10   30",
         "GR   10   0\nNC   0.03   0.03   0.015\nX1   TR2   4   0   30   0   0   0   1   1   0\n"
         "GR   10   0   5   10   5   20   10   40"}};
    const std::string inp = "number_fields/_range_case.inp";
    for (const auto& [row, with] : cases) {
        writeExtrasDeck(inp, row, with);
        ASSERT_NE(slurp(inp).find(with), std::string::npos) << "run from tests/unit/engine/data";
        ASSERT_EQ(slurp(inp).find(std::string(row) + "\n"), std::string::npos) << row;
        legacyFirst(inp, "number_fields/_range_case.legacy");
        ASSERT_TRUE(fs::exists("number_fields/_range_case.legacy.rpt")) << with;
        v6First(inp, "number_fields/_range_case.v6");
        EXPECT_EQ(allErrors("number_fields/_range_case.v6.rpt"),
                  allErrors("number_fields/_range_case.legacy.rpt"))
            << with;
    }
}

// Legacy finds a link row's end nodes (and a pump's or a tabular outlet's curve, or a tabular
// storage unit's curve) before it reads the fields after them, so a name never defined is the
// row's error even when such a field is bad too; v6 reads those names only after every section,
// and holds the field's error until then. A curve defined further down the file leaves the field's
// error the row's. Every error of the report is compared.
TEST(NumberFields, NodeAndLinkNamesComeBeforeTheirFields) {
    const std::pair<const char*, const char*> cases[] = {
        {"C2   J2   J1   400   0.013   0   0", "C2   J2   NOWHERE   abc   0.013   0   0"},
        {"W1   SU1   J1   ROADWAY   1   3.33   NO   0   0   NO   10   PAVED   WC1",
         "W1   SU1   NOWHERE   ROADWAY   1   -3.33   NO   0   0   NO   10   PAVED   WC1"},
        {"[WEIRS]", "[PUMPS]\nP1   J1   NOWHERE   *   ON   -1\n\n[WEIRS]"},
        {"[WEIRS]", "[PUMPS]\nP1   J1   O1   NOCURVE   xyz\n\n[WEIRS]"},
        {"[WEIRS]", "[ORIFICES]\nOR1   J1   NOWHERE   SIDE   0   -0.65\n\n[WEIRS]"},
        {"[WEIRS]", "[OUTLETS]\nOL1   J2   J1   0   TABULAR/HEAD   NOCURVE   xyz\n\n[WEIRS]"},
        {"[WEIRS]", "[OUTLETS]\nOL1   J2   J1   0   TABULAR/HEAD   SC1   xyz\n\n[WEIRS]"},
        {"SU1   90   8   0   FUNCTIONAL   100   0   50   0   0   0.5",
         "SU1   90   8   0   TABULAR   NOCURVE   0   0   abc"},
        {"SU1   90   8   0   FUNCTIONAL   100   0   50   0   0   0.5",
         "SU1   90   8   0   TABULAR   SC1   abc"}};
    const std::string inp = "number_fields/_name_case.inp";
    for (const auto& [row, with] : cases) {
        writeExtrasDeck(inp, row, with);
        ASSERT_NE(slurp(inp).find(with), std::string::npos) << "run from tests/unit/engine/data";
        legacyFirst(inp, "number_fields/_name_case.legacy");
        ASSERT_TRUE(fs::exists("number_fields/_name_case.legacy.rpt")) << with;
        v6First(inp, "number_fields/_name_case.v6");
        EXPECT_EQ(allErrors("number_fields/_name_case.v6.rpt"),
                  allErrors("number_fields/_name_case.legacy.rpt"))
            << with;
    }
}

// A subcatchment or rain gage row legacy refuses for too few items still defines its object, as
// legacy's counting pass registers every name, so the rows naming it read as before. v6 skipped a
// short [SUBCATCHMENTS], [SUBAREAS] or [RAINGAGES] row silently and read a short Horton row with
// 0; a [SUBAREAS] or [INFILTRATION] row naming no subcatchment was dropped silently, where legacy
// stops with ERROR 209 at the row. Legacy reads an infiltration method only from its own words
// (MOD_HORTON is not one, so it is a parameter here), and does not read a Green-Ampt row's tokens
// past its three parameters. A gage interval of "1abc" is one hour to legacy's datetime_strToTime.
// Legacy finds a row's gage, outlet, snow pack or series before it reads the numbers after it, so
// one that is never defined is the row's error even when such a number is bad too; v6 reads those
// names only after every section, and holds the number's error until then. Every error of the
// report is compared.
TEST(NumberFields, CatchmentRowErrorsMatchLegacy) {
    const std::pair<const char*, const char*> cases[] = {
        {"S1   G1   J1   5   50   500   0.5   0", "S1   G1   J1   5   50   500   0.5"},
        {"S1   0.01   0.1   0.05   0.05   25   OUTLET", "S1   0.01   0.1   0.05   0.05   25"},
        {"S1   0.01   0.1   0.05   0.05   25   OUTLET",
         "S9   0.01   0.1   0.05   0.05   25   OUTLET"},
        {"S3   3.0   0.5   0.25   GREEN_AMPT", "S9   3.0   0.5   0.25   GREEN_AMPT"},
        {"S1   3.0   0.5   4   7   0", "S1   3.0   0.5   4"},
        {"S1   3.0   0.5   4   7   0", "S1   3.0   0.5   4   MOD_HORTON"},
        {"S3   3.0   0.5   0.25   GREEN_AMPT", "S3   3.0   0.5   0.25   abc   GREEN_AMPT"},
        {"G2   VOLUME     1     1.0  TIMESERIES  TS2  1.5",
         "G2   VOLUME     1     1.0  TIMESERIES"},
        {"G1   INTENSITY  0:15  1.0  TIMESERIES  TS1", "G1   INTENSITY  0:15  1.0"},
        {"G1   INTENSITY  0:15  1.0  TIMESERIES  TS1",
         "G1   INTENSITY  1abc  1.0  TIMESERIES  TS1"},
        {"S1   G1   J1   5   50   500   0.5   0", "S1   G1   NOWHERE   abc   50   500   0.5   0"},
        {"S2   G2   J2   5   50   500   0.5   100   *   1.0   1.0",
         "S2   G2   J2   5   50   500   0.5   100   NOPACK   0   1.0"},
        {"G2   VOLUME     1     1.0  TIMESERIES  TS2  1.5",
         "G2   VOLUME     1     1.0  TIMESERIES  TSX  0"}};
    const std::string inp = "number_fields/_catchment_case.inp";
    for (const auto& [row, with] : cases) {
        writeExtrasDeck(inp, row, with);
        ASSERT_NE(slurp(inp).find(with), std::string::npos) << "run from tests/unit/engine/data";
        ASSERT_EQ(slurp(inp).find(std::string(row) + "\n"), std::string::npos) << row;
        legacyFirst(inp, "number_fields/_catchment_case.legacy");
        ASSERT_TRUE(fs::exists("number_fields/_catchment_case.legacy.rpt")) << with;
        v6First(inp, "number_fields/_catchment_case.v6");
        EXPECT_EQ(allErrors("number_fields/_catchment_case.v6.rpt"),
                  allErrors("number_fields/_catchment_case.legacy.rpt"))
            << with;
    }
}

// Legacy tests each catchment number as it reads it: a negative Area through CurbLen, or a scale
// factor that is not positive, is ERROR 211; a negative [SUBAREAS] number is ERROR 209 and a
// PctRouted outside 0 to 100 ERROR 211; a gage interval that is not positive is ERROR 213, in
// whole seconds rounded except decimal hours in its file reader (0.0001 h is 0 s for a series
// gage and 0.36 s for a file gage); a gage scale factor that is not positive is ERROR 211. A
// series gage naming '*', the writer's placeholder for no series, is ERROR 209. v6 read all of
// these, ignoring a scale factor that was not positive. Every error of the report is compared.
TEST(NumberFields, CatchmentRangesMatchLegacy) {
    const std::pair<const char*, const char*> cases[] = {
        {"S1   G1   J1   5   50   500   0.5   0", "S1   G1   J1   -5   50   500   0.5   0"},
        {"S1   G1   J1   5   50   500   0.5   0", "S1   G1   J1   5   50   500   0.5   -1"},
        {"S2   G2   J2   5   50   500   0.5   100   *   1.0   1.0",
         "S2   G2   J2   5   50   500   0.5   100   *   1.0   0"},
        {"S1   0.01   0.1   0.05   0.05   25   OUTLET",
         "S1   0.01   -0.1   0.05   0.05   25   OUTLET"},
        {"S2   0.01   0.1   0.05   0.05   25   PERVIOUS   50",
         "S2   0.01   0.1   0.05   0.05   25   PERVIOUS   150"},
        {"G1   INTENSITY  0:15  1.0  TIMESERIES  TS1",
         "G1   INTENSITY  0:00  1.0  TIMESERIES  TS1"},
        {"G2   VOLUME     1     1.0  TIMESERIES  TS2  1.5",
         "G2   VOLUME     0.0001  1.0  TIMESERIES  TS2  1.5"},
        {"G2   VOLUME     1     1.0  TIMESERIES  TS2  1.5",
         "G2   VOLUME     1     1.0  TIMESERIES  TS2  0"},
        {"G3   CUMULATIVE 0:15  1.0  FILE  \"rain.dat\"  STA1  IN  01/01/2020  1.2",
         "G3   CUMULATIVE 0.0001  1.0  FILE  \"rain.dat\"  STA1  IN  01/01/2020  1.2"},
        {"G3   CUMULATIVE 0:15  1.0  FILE  \"rain.dat\"  STA1  IN  01/01/2020  1.2",
         "G3   CUMULATIVE 0:15  1.0  FILE  \"rain.dat\"  STA1  IN  01/01/2020  -2"},
        {"G1   INTENSITY  0:15  1.0  TIMESERIES  TS1", "G1   INTENSITY  0:15  1.0  TIMESERIES  *"}};
    const std::string inp = "number_fields/_catchment_case.inp";
    for (const auto& [row, with] : cases) {
        writeExtrasDeck(inp, row, with);
        ASSERT_NE(slurp(inp).find(with), std::string::npos) << "run from tests/unit/engine/data";
        ASSERT_EQ(slurp(inp).find(std::string(row) + "\n"), std::string::npos) << row;
        legacyFirst(inp, "number_fields/_catchment_case.legacy");
        ASSERT_TRUE(fs::exists("number_fields/_catchment_case.legacy.rpt")) << with;
        v6First(inp, "number_fields/_catchment_case.v6");
        EXPECT_EQ(allErrors("number_fields/_catchment_case.v6.rpt"),
                  allErrors("number_fields/_catchment_case.legacy.rpt"))
            << with;
    }
}

// Legacy registers every subcatchment before it reads a row, so a [SUBAREAS] section above
// [SUBCATCHMENTS] reads as any other. v6 read sections in file order and dropped such a row
// silently: S3 kept no roughness. It is now read once every section is in.
TEST(NumberFields, SubareasAboveSubcatchmentsAreRead) {
    const std::string inp = "number_fields/_catchment_case.inp";
    writeExtrasDeck(inp, "ROUTING_STEP         0:00:30",
                    "ROUTING_STEP         0:00:30\n\n[SUBAREAS]\n"
                    "S3   0.02   0.1   0.05   0.05   25   OUTLET\n");
    ASSERT_NE(slurp(inp).find("S3   0.02"), std::string::npos) << "run from tests/unit/engine/data";
    legacyFirst(inp, "number_fields/_catchment_case.legacy");
    ASSERT_TRUE(fs::exists("number_fields/_catchment_case.legacy.rpt"));
    EXPECT_EQ(allErrors("number_fields/_catchment_case.legacy.rpt"), Lines{});

    const std::string base = "number_fields/_catchment_case.v6";
    fs::remove(base + ".rpt");
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(
        swmm_engine_open(e, inp.c_str(), (base + ".rpt").c_str(), (base + ".out").c_str(), nullptr),
        0)
        << slurp(base + ".rpt");
    double n = 0.0;
    EXPECT_EQ(swmm_subcatch_get_n_imperv(e, swmm_subcatch_index(e, "S3"), &n), 0);
    EXPECT_DOUBLE_EQ(n, 0.02);
    swmm_engine_destroy(e);
}

// Legacy's hydrology readers (climate.c, snow.c, gwater.c, lid.c) refuse a row with too few items
// (ERROR 203), a keyword they do not know (205), a name never defined (209) and a value that is
// not a number or is out of the reader's range (211); then project_validate refuses climate,
// LID, aquifer, groundwater and snow pack values that do not make one (ERROR 181, 183, 184, 185,
// 109, 110 and 182). v6 ran most of these rows, read their words as 0, or made its checks only
// when the run started. A bare FILE row of [EVAPORATION] is ERROR 203 too (climate.c:684). A
// drainage mat is read only for a green roof, so one read before the LID becomes a green roof
// leaves the roof without one (ERROR 184). Every error of the report is compared.
TEST(NumberFields, HydrologyRowErrorsMatchLegacy) {
    const char* const kRemoval = "SP1   REMOVAL      1.0     0.1     0.0    0.0    0.0    0.5   S2";
    const char* const kAquifer =
        "A1   0.5   0.15   0.30   0.1   12   15.0   0.35   14.0   0.002   0.0   3.5   0.40   PM";
    const char* const kGroundwater =
        "S1   A1   J1   10   0.001   1.5   0   0   0   0   5   0   3.5   0.4";
    const char* const kDrain = "LB   DRAIN      1     0.5    6     6     2     1     DC";
    const char* const kDrainMat = "LB   DRAINMAT   1     0.5    0.1";
    const char* const kSwale = "S2   LV   1   100    10   0   20   0";
    const char* const kLidUnit = "S1   LB   1   1000   10   0   50   0   \"*\"   J1   20";
    const std::string kTen = "0.1  0.2  0.3  0.4  0.5  0.6  0.7  0.8  0.9";
    const auto temperature = [](const std::string& rows) {
        return "[TEMPERATURE]\n" + rows + "\n\n[RAINGAGES]";
    };
    const std::pair<std::string, std::string> cases[] = {
        {"CONSTANT      0.1", "FILE"},
        {"CONSTANT      0.1", "CONSTANT"},
        {"CONSTANT      0.1", "MONTHLY  0.1  0.1"},
        {"CONSTANT      0.1", "FILE  1  1  1  1  1  1  1  1  1  1  1  abc"},
        {"TIMESERIES    TE", "TIMESERIES    NOSERIES"},
        {"TIMESERIES    TE", "RECOVERY"},
        {"[RAINGAGES]", temperature("TIMESERIES")},
        {"[RAINGAGES]", temperature("TIMESERIES   NOSERIES")},
        {"[RAINGAGES]", temperature("FILE")},
        {"[RAINGAGES]", temperature("SNOWMELT   34   0.5")},
        {"[RAINGAGES]", temperature("SNOWMELT   34   0.5   0.6   0   90   0")},
        {"[RAINGAGES]", temperature("SNOWMELT   34   1.5   0.6   0   50   0")},
        {"[RAINGAGES]", temperature("ADC   IMPERVIOUS   0.1")},
        {"[RAINGAGES]", temperature("ADC   IMPERVIOUS   " + kTen + "  1.5")},
        {"[RAINGAGES]", temperature("ADC   NEITHER   " + kTen + "  1.0")},
        {kRemoval, "SP1   PLOWABLE   0.001"},
        {kRemoval, "SP1   PLOWABLE   0.001   0.001   32.0   0.10   0.00   0.00"},
        {kRemoval, "SP1   PLOWABLE   0.001   0.001   32.0   1.5   0.00   0.00   0.0"},
        {kRemoval, "SP1   PLOWABLE   0.001   0.001   32.0   0.1   0.00   0.00   1.5"},
        {kRemoval, "SP1   REMOVAL   1.0   0.1   0.0   0.0   0.0   0.5   NOWHERE"},
        {kAquifer, "A1   0.5   0.15"},
        {kAquifer,
         "A1   0.5   0.15   0.30   0.1   12   15.0   0.35   14.0   0.002   0.0   3.5   0.40"
         "   PD"},
        {kAquifer,
         "A1   0.5   0.15   0.30   0.1   12   15.0   0.35   14.0   0.002   0.0   3.5   0.40"
         "   NOPAT"},
        {kAquifer,
         "A1   0.5   0.15   0.30   0.1   12   15.0   0.35   14.0   0.002   0.0   3.5   0.60"
         "   PM"},
        {kGroundwater, "S1   A1"},
        {kGroundwater, "S1   A1   J1   10"},
        {kGroundwater, "S1   NOAQ   J1   abc   0.001   1.5   0   0   0   0"},
        {kGroundwater, "S1   A1   NOWHERE   10   0.001   1.5   0   0   0   0   5   abc"},
        {kGroundwater, "S1   A1   J1   10   0.001   1.5   0   0   0   0   5   abc"},
        {kGroundwater, "S1   A1   J1   10   0.001   1.5   0   0   0   0   5   0   12"},
        {"LP   PP", "LP"},
        {"LP   PP", "LP   IT"},
        {"LB   SURFACE    6     0.0    0.1   1.0   5", "LB   SURFACE    6     0.0"},
        {"LB   SURFACE    6     0.0    0.1   1.0   5",
         "LB   SURFACE    6     1.0    0.1   1.0   5"},
        {"LB   SOIL       12    0.5    0.2   0.1   0.5   10   3.5",
         "LB   SOIL       12    1.5    0.2   0.1   0.5   10   3.5"},
        {kDrain, "LB   DRAIN      1"},
        {kDrain, "LB   DRAIN      1     0.5    6     6     2     1     NOCURVE"},
        {kDrain, "LB   DRAIN      1     0.5    6     6     1     1     DC"},
        {"LP   PAVEMENT   6     0.15   0     100   0     2     0.5",
         "LP   PAVEMENT   6     0.15   0     100   0     2     1.5"},
        {kDrainMat, "LB   DRAINMAT   1     0.5    abc"},
        {kDrainMat, "LB   DRAINMAT   1     0.5    0.1\nLB   GR"},
        {kDrainMat, "LB   REMOVALS   TSS"},
        {kDrainMat, "LB   REMOVALS   TSS   150"},
        {kDrainMat, "LB   REMOVALS   TSS   50   TSS"},
        {kDrainMat, "LB   REMOVALS   NOPOLL   50"},
        {kDrainMat, "LB   REMOVALS   NOPOLL   150"},
        {kDrainMat, "LB   REMOVALS   TSS   50   NOPOLL"},
        {kDrainMat, "LB   REMOVALS   TSS   abc   NOPOLL   50"},
        {kDrainMat, "LB   REMOVALS   TSS   50   NOPOLL   abc"},
        {kDrainMat, "LB   REMOVALS   TSS   50\nLB   REMOVALS   NOPOLL   50"},
        {"LV   VS", "LV   VS\nLX   SURFACE    6     0.25   0.1   1     5"},
        {kSwale, "S2   LV   1   100"},
        {kSwale, "S2   NOLID   1   abc   10   0   20   0"},
        {kSwale, "S9   LV   1   100    10   0   20   0"},
        {kSwale, "S2   LV   1   100    10   150   20   0"},
        {kSwale, "S2   LV   1   100    0   0   20   0"},
        {kLidUnit, "S1   LB   1   1000   10   0   50   0   *   NOWHERE   20"},
        {kLidUnit, "S1   LB   1   1000   10   0   50   0   *   J1   150"}};
    const std::string inp = "number_fields/_hydrology_case.inp";
    for (const auto& [row, with] : cases) {
        writeExtrasDeck(inp, row, with, "number_fields/hydrology.inp");
        ASSERT_NE(slurp(inp).find(with), std::string::npos) << "run from tests/unit/engine/data";
        legacyFirst(inp, "number_fields/_hydrology_case.legacy");
        ASSERT_TRUE(fs::exists("number_fields/_hydrology_case.legacy.rpt")) << with;
        v6First(inp, "number_fields/_hydrology_case.v6");
        EXPECT_EQ(allErrors("number_fields/_hydrology_case.v6.rpt"),
                  allErrors("number_fields/_hydrology_case.legacy.rpt"))
            << with;
    }
}

// Legacy registers every subcatchment and LID before it reads a row, so a [LID_USAGE] section
// above them reads as any other. v6 read sections in file order and dropped such a row silently;
// it is now read once every section is in.
TEST(NumberFields, LidUsageAboveItsNamesIsRead) {
    const std::string inp = "number_fields/_hydrology_case.inp";
    writeExtrasDeck(inp, "[EVAPORATION]",
                    "[LID_USAGE]\nS2   LP   1   100   10   0   10   0\n\n"
                    "[EVAPORATION]",
                    "number_fields/hydrology.inp");
    ASSERT_NE(slurp(inp).find("S2   LP"), std::string::npos) << "run from tests/unit/engine/data";
    legacyFirst(inp, "number_fields/_hydrology_case.legacy");
    ASSERT_TRUE(fs::exists("number_fields/_hydrology_case.legacy.rpt"));
    EXPECT_EQ(allErrors("number_fields/_hydrology_case.legacy.rpt"), Lines{});

    const std::string base = "number_fields/_hydrology_case.v6";
    fs::remove(base + ".rpt");
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(
        swmm_engine_open(e, inp.c_str(), (base + ".rpt").c_str(), (base + ".out").c_str(), nullptr),
        0)
        << slurp(base + ".rpt");
    EXPECT_EQ(swmm_lid_usage_count(e), 3);
    swmm_engine_destroy(e);
}

// Legacy reads [LID_USAGE] rows in file order, since its counting pass knows every name first. v6
// deferred a row whose DrainTo names a node further down to the replay after every section and
// appended it there, so a subcatchment's units changed order, and a saved model kept the new order
// (GUI test_usagebulk). A replayed row now goes back to its place in the file.
TEST(NumberFields, LidUsageDrainingToALaterNodeKeepsItsPlace) {
    const std::string inp = "number_fields/_lid_usage_order.inp";
    writeExtrasDeck(inp, "S2   LV   1   100    10   0   20   0",
                    "S1   LP   1   200    10   0   10   0\nS2   LV   1   100    10   0   20   0",
                    "number_fields/hydrology.inp");
    ASSERT_NE(slurp(inp).find("S1   LP"), std::string::npos) << "run from tests/unit/engine/data";
    using Rows = std::vector<std::pair<std::string, std::string>>;
    const Rows file_order{{"S1", "LB"}, {"S1", "LP"}, {"S2", "LV"}};
    const auto rows = [](SWMM_Engine e) {
        Rows out;
        for (int i = 0; i < swmm_lid_usage_count(e); ++i) {
            SWMM_LidUsageRecord r{};
            EXPECT_EQ(swmm_lid_usage_get_record(e, i, &r), SWMM_OK);
            out.emplace_back(swmm_subcatch_id(e, r.subcatch_idx), swmm_lid_id(e, r.control_idx));
        }
        return out;
    };

    const std::string base = "number_fields/_lid_usage_order";
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(
        swmm_engine_open(e, inp.c_str(), (base + ".rpt").c_str(), (base + ".out").c_str(), nullptr),
        0)
        << slurp(base + ".rpt");
    EXPECT_EQ(rows(e), file_order);
    SWMM_LidUsageRecord first{};
    ASSERT_EQ(swmm_lid_usage_get_record(e, 0, &first), SWMM_OK);
    EXPECT_STREQ(first.drain_to, "J1"); // the row's own fields came back with it
    EXPECT_DOUBLE_EQ(first.from_perv, 20.0);
    const std::string saved = base + ".saved.inp";
    ASSERT_EQ(swmm_model_write(e, saved.c_str()), SWMM_OK);
    swmm_engine_destroy(e);

    SWMM_Engine again = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(again, saved.c_str(), (base + ".saved.rpt").c_str(),
                               (base + ".saved.out").c_str(), nullptr),
              0)
        << slurp(base + ".saved.rpt");
    EXPECT_EQ(rows(again), file_order);
    swmm_engine_destroy(again);
}

// Legacy checks snow removal fractions only for a sum above 1.01 (ERROR 182, snow.c
// snow_validateSnowmelt). v6 also refused a negative fraction, a sum in (1, 1.01] and a transfer
// with no subcatchment named; it now opens them as legacy does (owner 2026-12-08).
TEST(NumberFields, SnowRemovalOpensAsLegacy) {
    const char* const kRemoval = "SP1   REMOVAL      1.0     0.1     0.0    0.0    0.0    0.5   S2";
    const std::string inp = "number_fields/_hydrology_case.inp";
    const std::string base = "number_fields/_hydrology_case.v6";
    for (const char* with : {"SP1   REMOVAL   1.0   0.1   0.0   0.0   0.405   0.5   S2",
                             "SP1   REMOVAL   1.0   -0.1   0.0   0.0   0.0   0.5   S2",
                             "SP1   REMOVAL   1.0   0.1   0.0   0.0   0.0   0.5"}) {
        writeExtrasDeck(inp, kRemoval, with, "number_fields/hydrology.inp");
        ASSERT_NE(slurp(inp).find(with), std::string::npos) << "run from tests/unit/engine/data";
        legacyFirst(inp, "number_fields/_hydrology_case.legacy");
        ASSERT_TRUE(fs::exists("number_fields/_hydrology_case.legacy.rpt")) << with;
        EXPECT_EQ(allErrors("number_fields/_hydrology_case.legacy.rpt"), Lines{}) << with;
        fs::remove(base + ".rpt");
        SWMM_Engine e = swmm_engine_create();
        EXPECT_EQ(swmm_engine_open(e, inp.c_str(), (base + ".rpt").c_str(), (base + ".out").c_str(),
                                   nullptr),
                  0)
            << with << "\n"
            << slurp(base + ".rpt");
        swmm_engine_destroy(e);
    }
}

// Legacy reads a [LID_USAGE] ToPerv as a number and routes a unit's outflow to the pervious area
// when it is above zero (lid.c:556). v6 read it as an integer, so 0.5 was no and 2 was stored as 2,
// which the LID solver did not take for yes.
TEST(NumberFields, LidUsageToPervIsANumberAboveZero) {
    const std::string inp = "number_fields/_hydrology_case.inp";
    writeExtrasDeck(inp,
                    "S1   LB   1   1000   10   0   50   0   \"*\"   J1   20\n"
                    "S2   LV   1   100    10   0   20   0",
                    "S1   LB   1   1000   10   0   50   0.5   \"*\"   J1   20\n"
                    "S2   LV   1   100    10   0   20   0\n"
                    "S2   LB   1   100    10   0   10   2",
                    "number_fields/hydrology.inp");
    ASSERT_NE(slurp(inp).find("S2   LB"), std::string::npos) << "run from tests/unit/engine/data";
    legacyFirst(inp, "number_fields/_hydrology_case.legacy");
    ASSERT_TRUE(fs::exists("number_fields/_hydrology_case.legacy.rpt"));
    EXPECT_EQ(allErrors("number_fields/_hydrology_case.legacy.rpt"), Lines{});

    const std::string base = "number_fields/_hydrology_case.v6";
    fs::remove(base + ".rpt");
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(
        swmm_engine_open(e, inp.c_str(), (base + ".rpt").c_str(), (base + ".out").c_str(), nullptr),
        0)
        << slurp(base + ".rpt");
    ASSERT_EQ(swmm_lid_usage_count(e), 3);
    // Keyed by subcatchment and LID: S1's row names drain outlet J1, defined below it, so it is
    // read after the others.
    std::map<std::pair<int, int>, int> to_perv;
    for (int u = 0; u < 3; ++u) {
        int subcatch = -1, lid = -1, value = -1;
        ASSERT_EQ(swmm_lid_usage_get(e, u, &subcatch, &lid, nullptr, nullptr, nullptr, nullptr,
                                     nullptr, &value, nullptr),
                  0);
        to_perv[{subcatch, lid}] = value;
    }
    const int s1 = swmm_subcatch_index(e, "S1"), s2 = swmm_subcatch_index(e, "S2");
    const int lb = swmm_lid_index(e, "LB"), lv = swmm_lid_index(e, "LV");
    EXPECT_EQ(to_perv,
              (std::map<std::pair<int, int>, int>{{{s1, lb}, 1}, {{s2, lv}, 0}, {{s2, lb}, 1}}));
    swmm_engine_destroy(e);
}

namespace {

/** The first value of the row @p row of the report table @p table (acre-feet); -1 if none. */
double reportValue(const std::string& rpt, const std::string& table, const std::string& row) {
    const auto at_table = rpt.find(table);
    const auto at_row = rpt.find(row, at_table);
    if (at_table == std::string::npos || at_row == std::string::npos)
        return -1.0;
    const auto value = rpt.find_first_not_of(". ", at_row + row.size());
    return std::stod(rpt.substr(value));
}

} // namespace

// With no [TEMPERATURE] SNOWMELT row legacy's site latitude is 40 degrees (project.c
// Temp.anglat), and Hargreaves evaporation uses it. v6 took 0, the equator, so a June week
// evaporated about a fifth less of the depression storage than legacy. The climate file's days
// differ, so the run also checks that Hargreaves averages the last seven days, as legacy does;
// v6 averaged the last seven steps and evaporated 1.1% more here.
TEST(NumberFields, LatitudeDefaultsToLegacys40) {
    const std::string inp = "number_fields/temperature_latitude.inp";
    ASSERT_TRUE(fs::exists(inp)) << "run from tests/unit/engine/data";

    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), "number_fields/_latitude.v6.rpt",
                               "number_fields/_latitude.v6.out", nullptr),
              0)
        << slurp("number_fields/_latitude.v6.rpt");
    double latitude = 0.0;
    ASSERT_EQ(swmm_climate_get_latitude(e, &latitude), 0);
    EXPECT_EQ(latitude, 40.0);
    swmm_engine_destroy(e);

    ASSERT_EQ(swmm_run(inp.c_str(), "number_fields/_latitude.legacy.rpt",
                       "number_fields/_latitude.legacy.out"),
              0)
        << slurp("number_fields/_latitude.legacy.rpt");
    ASSERT_EQ(swmm_engine_run(inp.c_str(), "number_fields/_latitude.v6.rpt",
                              "number_fields/_latitude.v6.out", nullptr),
              0)
        << slurp("number_fields/_latitude.v6.rpt");
    const char* const kTable = "Runoff Quantity Continuity";
    const double legacy =
        reportValue(slurp("number_fields/_latitude.legacy.rpt"), kTable, "Evaporation Loss");
    const double v6 =
        reportValue(slurp("number_fields/_latitude.v6.rpt"), kTable, "Evaporation Loss");
    ASSERT_GT(legacy, 0.0);
    EXPECT_NEAR(v6, legacy, 0.0005); // the report's three decimals agree
}

// Legacy's inflow readers (inflow.c, rdii.c) refuse a row with too few items (ERROR 203), a
// keyword they do not know (205), a name never defined (209) and a word for a number or a value
// out of range (211), at the row's first such token in the reader's order. Its counting pass has
// registered every pattern and unit hydrograph name, so a row naming one whose own rows are
// refused reads as any other. v6 skipped short rows, read words as 0 or 1, only warned for a
// constituent that is no pollutant, read a pattern's first row with a number for its type as
// MONTHLY and a type repeated on a later row as nothing, skipped legacy's older unit hydrograph
// format, and checked names in file order. Every error of the report is compared.
TEST(NumberFields, InflowsRowErrorsMatchLegacy) {
    const char* const kDaily = "DP   DAILY     0.8  1  1  1  1  1  1.3";
    const char* const kMonthly2 = "MP             1    1  1  1  1  1";
    const std::string kWeekend2 =
        "WP             0.7  0.7  0.7  0.7  0.7  0.7  0.7  0.7  0.7  0.7  0.7  0.7";
    const char* const kConcen = "J1   TSS    CTS   CONCEN   1.0   2.0   5     MP";
    const char* const kMass = "J2   BOD    MTS   MASS     2.5   1.5   0.1   DP";
    const char* const kFlow = "J1   FLOW   QTS   FLOW     1.0   1.5   0.5   HP";
    const char* const kDwf = "J2   TSS    20    MP   HP";
    const char* const kRdii = "J2   UH2   5000";
    const char* const kGage = "UH1   G1";
    const char* const kShort = "UH1   ALL   SHORT    0.02   1    2";
    const char* const kOld =
        "UH2   ALL   0.01   1   2   0.02   3   2   0.03   10   2   0.5   0.1   0.2";
    const std::pair<std::string, std::string> cases[] = {
        {kDaily, "DP"},
        {kDaily, "DP   abc   0.8  1  1  1  1  1  1.3"},
        {kDaily, "DP   0.8  1  1  1  1  1  1.3"},
        {kDaily, "DP   abc   0.8\nDP   1   xyz"},
        {kMonthly2, "MP   MONTHLY   1  1  1  1  1  1"},
        {kMonthly2, "MP   1  1  abc  1  1  1"},
        {kWeekend2, kWeekend2 + "  abc"},
        {kConcen, "J1   TSS"},
        {kConcen, "NOWHERE   TSS   CTS   CONCEN   1   abc"},
        {kConcen, "J1   NOPOLL   CTS   CONCEN   1   abc"},
        {kConcen, "J1   TSS   NOSERIES   CONCEN   1   abc"},
        {kConcen, "J1   TSS   CTS   FLOW   1.0   2.0"},
        {kConcen, "J1   TSS   CTS   CONCEN   abc   2.0   5   MP"},
        {kConcen, "J1   TSS   CTS   CONCEN   1.0   abc"},
        {kConcen, "J1   TSS   CTS   CONCEN   1.0   2.0   abc   NOPAT"},
        {kConcen, "J1   TSS   CTS   CONCEN   1.0   2.0   5   NOPAT"},
        {kMass, "J2   BOD   MTS   MASS   0   1.5"},
        {kMass, "J2   BOD   MTS   MASS   abc"},
        {kFlow, "J1   FLOW   QTS   abc   abc   1.5   0.5   HP"},
        {kFlow, "J1   FLOWX   \"\"   FLOW   1.0   1.5   0.5"},
        {kDwf, "J2   TSS"},
        {kDwf, "NOWHERE   TSS   abc"},
        {kDwf, "J2   NOPOLL   abc"},
        {kDwf, "J2   TSS   abc   NOPAT"},
        {kDwf, "J2   TSS   20   MP   NOPAT"},
        {kDwf, "J2   TSS   20   MP   \"\"   HP"},
        {kRdii, "J2   UH2"},
        {kRdii, "NOWHERE   UH2   abc"},
        {kRdii, "J2   NOUH   abc"},
        {kRdii, "J2   UH2   -1"},
        {kGage, "UH1   NOGAGE"},
        {kGage, "UH1   G9\n\n[RAINGAGES]\nG9   INTENSITY   1:00   1.0   TIMESERIES   R1\n\n"
                "[HYDROGRAPHS]"},
        {kGage, "UH1\nUH3\n\n[RDII]\nJ1   UH3   10\n\n[HYDROGRAPHS]\nUH1   G1"},
        {kShort, "UH1   ALL   SHORT   0.02"},
        {kShort, "UH1   XYZ   SHORT   0.02   1   2"},
        {kShort, "UH1   ALL   SHORT   abc   1   2"},
        {kShort, "UH1   JULY   SHORT   0.02   1   2"},
        {kShort, "UH1   ALL   OLDX   0.02   1   2"},
        {kOld, "UH2   ALL   0.01   1   2   0.02   abc   2   0.03   10   2"},
        {kOld, "UH2   ALL   0.01   1   2   0.02   3   2   0.03   10   2   0.5   abc"}};
    const std::string inp = "number_fields/_inflows_case.inp";
    for (const auto& [row, with] : cases) {
        writeExtrasDeck(inp, row, with, "number_fields/inflows.inp");
        ASSERT_NE(slurp(inp).find(with), std::string::npos) << "run from tests/unit/engine/data";
        legacyFirst(inp, "number_fields/_inflows_case.legacy");
        ASSERT_TRUE(fs::exists("number_fields/_inflows_case.legacy.rpt")) << with;
        v6First(inp, "number_fields/_inflows_case.v6");
        EXPECT_EQ(allErrors("number_fields/_inflows_case.v6.rpt"),
                  allErrors("number_fields/_inflows_case.legacy.rpt"))
            << with;
    }
}

// [INFLOWS] is read after every other section, so its rows keep the file's order. A pollutant row
// with no type is CONCEN, legacy's default (v6 stored FLOW, which its writer wrote back and
// legacy refuses, ERROR 205). A pattern keeps 24 factors, as legacy reads, and legacy's older
// unit hydrograph row gives the group all three responses.
TEST(NumberFields, InflowRowsReadAsLegacyReadsThem) {
    const std::string inp = "number_fields/_inflows_case.inp";
    writeExtrasDeck(inp, "J1   TSS    CTS   CONCEN   1.0   2.0   5     MP", "J1   TSS    CTS",
                    "number_fields/inflows.inp");
    {
        std::ofstream(inp, std::ios::app)
            << "\n[PATTERNS]\nWP   0.7  0.7  0.7  0.7  0.7  0.7  0.7  0.7  0.7  0.7  0.7  0.7\n";
    }
    ASSERT_NE(slurp(inp).find("J1   TSS    CTS\n"), std::string::npos)
        << "run from tests/unit/engine/data";
    const std::string base = "number_fields/_inflows_case.v6";
    fs::remove(base + ".rpt");
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(
        swmm_engine_open(e, inp.c_str(), (base + ".rpt").c_str(), (base + ".out").c_str(), nullptr),
        0)
        << slurp(base + ".rpt");
    ASSERT_EQ(swmm_ext_inflow_count(e), 3);
    const char* const kConstituents[] = {"FLOW", "TSS", "BOD"};
    const char* const kTypes[] = {"FLOW", "CONCEN", "MASS"};
    for (int i = 0; i < 3; ++i) {
        int node = -1;
        char cons[32], ts[32], type[32], pat[32];
        double m = 0.0, s = 0.0, b = 0.0;
        ASSERT_EQ(swmm_ext_inflow_get(e, i, &node, cons, 32, ts, 32, type, 32, &m, &s, &b, pat, 32),
                  SWMM_OK);
        EXPECT_STREQ(cons, kConstituents[i]);
        EXPECT_STREQ(type, kTypes[i]);
    }
    const int wp = swmm_pattern_index(e, "WP");
    int factors = 0;
    ASSERT_EQ(swmm_pattern_get_factor_count(e, wp, &factors), SWMM_OK);
    EXPECT_EQ(factors, 24);
    // UH1: ALL SHORT and JUN MEDIUM; UH2: the older row's SHORT, MEDIUM and LONG.
    EXPECT_EQ(swmm_hydrograph_count(e), 5);
    swmm_engine_destroy(e);
}

// Legacy's older unit hydrograph row (readOldUHFormat) gives a group all three responses and
// their initial abstraction; v6 skipped it, so a deck in that format produced no RDII. With the
// J1 row gone, only UH2, written in that format, produces RDII here. Its row is given twice, which
// legacy reports with one WARNING 13 for the row, not one per response.
TEST(NumberFields, OlderUnitHydrographRowRunsAsLegacy) {
    const std::string inp = "number_fields/_inflows_old_uh.inp";
    const std::string old_row =
        "UH2   ALL   0.01   1   2   0.02   3   2   0.03   10   2   0.5   0.1   0.2";
    writeExtrasDeck(inp, "J1   UH1   10000", "", "number_fields/inflows.inp");
    writeExtrasDeck(inp, old_row, old_row + "\n" + old_row, inp);
    ASSERT_EQ(slurp(inp).find("UH1   10000"), std::string::npos)
        << "run from tests/unit/engine/data";
    const std::string base = "number_fields/_inflows_old_uh";
    ASSERT_EQ(swmm_run(inp.c_str(), (base + ".legacy.rpt").c_str(), (base + ".legacy.out").c_str()),
              0)
        << slurp(base + ".legacy.rpt");
    ASSERT_EQ(swmm_engine_run(inp.c_str(), (base + ".v6.rpt").c_str(), (base + ".v6.out").c_str(),
                              nullptr),
              0)
        << slurp(base + ".v6.rpt");
    const char* const kTable = "Rainfall Dependent I/I";
    const double legacy = reportValue(slurp(base + ".legacy.rpt"), kTable, "RDII Produced");
    const double v6 = reportValue(slurp(base + ".v6.rpt"), kTable, "RDII Produced");
    ASSERT_GT(legacy, 0.0);
    EXPECT_NEAR(v6, legacy, 0.0005); // the report's three decimals agree
    const auto warnings13 = [](const std::string& rpt) {
        int n = 0;
        for (auto at = rpt.find("WARNING 13:"); at != std::string::npos;
             at = rpt.find("WARNING 13:", at + 1))
            ++n;
        return n;
    };
    EXPECT_EQ(warnings13(slurp(base + ".legacy.rpt")), 1);
    EXPECT_EQ(warnings13(slurp(base + ".v6.rpt")), 1);
}

// swmm_ext_inflow_add stores FLOW when given no type. A pollutant row of that type runs as CONCEN
// and is written CONCEN: FLOW there is legacy's ERROR 205, which v6 now gives too, so the saved
// model would not open again.
TEST(NumberFields, ApiPollutantInflowIsWrittenAsItRuns) {
    const std::string base = "number_fields/_inflows_api";
    const std::string saved = "number_fields/_inflows_api_saved.inp";
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, "number_fields/inflows.inp", (base + ".rpt").c_str(),
                               (base + ".out").c_str(), nullptr),
              0)
        << "run from tests/unit/engine/data";
    ASSERT_EQ(swmm_ext_inflow_add(e, swmm_node_index(e, "J2"), "TSS", "CTS", nullptr, 1.0, 1.0, 0.0,
                                  nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_model_write_compat(e, saved.c_str(), SWMM_INP_PROFILE_SWMM5), SWMM_OK);
    swmm_engine_destroy(e);
    EXPECT_EQ(legacyFirst(saved, "number_fields/_inflows_api_saved.legacy"), "");
    EXPECT_EQ(v6First(saved, "number_fields/_inflows_api_saved.v6"), "");
}

// Legacy's quality readers (landuse.c, subcatch.c, treatmnt.c) check each row in their order:
// item counts, names, keywords, numbers and their ranges. [BUILDUP] and [WASHOFF] ignore a row
// of fewer than three items; [COVERAGES] and [LOADINGS] read every pair; a treatment expression
// is legacy's mathexpr_create's to accept, which ends it at a word it does not know. Every error
// of the report is compared.
TEST(NumberFields, QualityRowErrorsMatchLegacy) {
    const char* const kTss = "TSS   MG/L   1   2   3   0.5   NO    *     0     4   5   1   6";
    const char* const kBod = "BOD   UG/L   1   2   3   0.5   YES   TSS   0.2   4   5";
    const char* const kNit = "NIT   #/L    0   0   0   0";
    const char* const kRes = "RES   7   0.5   2";
    const char* const kCov = "S1   RES   60   COM   40";
    const char* const kLoad = "S1   TSS   2.5   BOD   1.5";
    const char* const kPow = "RES   TSS   POW    10   0.5   2   AREA";
    const char* const kExt = "COM   BOD   EXT    3    1.5   BU  AREA";
    const char* const kNone = "RES   NIT   NONE";
    const char* const kExp = "RES   TSS   EXP    0.1   1.5   10   20";
    const char* const kRc = "RES   BOD   RC     2     1.2";
    const char* const kWNone = "COM   BOD   NONE";
    const char* const kTreat = "J1   TSS   R = 0.3 * DT / DT";
    const std::pair<std::string, std::string> cases[] = {
        {kNit, "NIT"},
        {kNit, "NIT   #/L   0   0   0"},
        {kNit, "NIT   #/L   abc   0   0   0\nNIX   XX   0   0   0   0"},
        {kBod, "BOD   UG/L   1   2   3   0.5   YES   NOPOLL"},
        {kBod, "BOD   UG/L   1   2   3   0.5   YES   NOPOLL   0.2"},
        {kBod, "BOD   UG/L   1   2   3   -0.5   YES"},
        {kBod, "BOD   UG/L   1   2   3   0.5   YES   -   0.2"},
        {kBod, "BOD   UG/L   1   2   3   0.5   YES   -"},
        {kTss, "TSS   MG/L   1   2   3   0.5   NO   *   abc"},
        {kTss, "TSS   MG/L   1   2   3   0.5   NO   *   0   4   5   1   -6"},
        {kRes, "RES   7"},
        {kRes, "RES   7   0.5"},
        {kRes, "RES   7   1.5   2"},
        {kRes, "RES   abc   2   2"},
        {kRes, "RES   7   0.5   2   extra"},
        {kCov, "S1   RES"},
        {kCov, "S1   RES   60   COM"},
        {kCov, "S1   RES   60   NOLU   40"},
        {kCov, "NOSUB   RES   60"},
        {kCov, "S1   RES   60   COM   abc"},
        {kLoad, "S1   TSS"},
        {kLoad, "S1   TSS   2.5   BOD"},
        {kLoad, "S1   TSS   2.5   NOPOLL   1"},
        {kLoad, "NOSUB   TSS   2.5"},
        {kLoad, "S1   TSS   abc"},
        {kNone, "RES   NIT"},
        {kNone, "RES   NIT   NONE   abc   xyz"},
        {kPow, "RES   TSS   POW   10   0.5"},
        {kPow, "RES   TSS   POW   10   0.5   2"},
        {kPow, "RES   TSS   POW   10   0.5   0.005   AREA"},
        {kPow, "RES   TSS   POW   10   0.5   11   AREA"},
        {kPow, "RES   TSS   POW   10   0.5   2   XYZ"},
        {kPow, "RES   TSS   POW   10   0.5   2   CURBX"},
        {kPow, "NOLU   TSS   POW   10   0.5   2   AREA"},
        {kPow, "RES   TSS   POWER   abc   0.5   2   XYZ"},
        {kExt, "COM   BOD   EXT   3   1.5   BU   XYZ"},
        {kExt, "COM   BOD   EXT   abc   1.5   NOSERIES   AREA"},
        {kExt, "COM   BOD   EXTERNAL   3   1.5   BU   CURB"},
        {kRc, "RES   BOD   RC   2"},
        {kRc, "RES   BOD"},
        {kExp, "RES   TSS   EXP   0.1   11"},
        {kExp, "RES   TSS   EXP   0.1   1.5   101"},
        {kExp, "RES   TSS   EXP   0.1   1.5   10   -1"},
        {kExp, "RES   TSS   EXPON   -0.1   abc"},
        {kWNone, "COM   BOD   NONE   abc"},
        {kWNone, "COM   BOD   XYZ"},
        {kTreat, "J1   TSS"},
        {kTreat, "NOWHERE   TSS   R = 0.3"},
        {kTreat, "J1   NOPOLL   R = 0.3"},
        {kTreat, "J1   TSS   X = 0.3"},
        {kTreat, "J1   TSS   r = 0.3"},
        {kTreat, "J1   TSS   R   0.3"},
        {kTreat, "J1   TSS   C ="},
        {kTreat, "J1   TSS   R = 0.3 abc"},
        {kTreat, "J1   TSS   R = abc"},
        {kTreat, "J1   TSS   R = 0.3 0 DT"},
        {kTreat, "J1   TSS   R = (0.3 * DT"},
        {kTreat, "J1   TSS   R = 0.3 * DT)"},
        {kTreat, "J1   TSS   R = exp 0.3"},
        {kTreat, "J1   TSS   R = -0.3 + -DT ^ 2"},
        {kTreat, "J1   TSS   R=0.5*DTX"},
        {kTreat, "J1   TSS   R = 0.5 * R_NOPOLL"},
        {kTreat, "J1   TSS   R = 0.5 * tss + r_bod"},
        {kTreat, "J1   TSS   R = step(DT) # 1"},
        {kTreat, "J1   TSS   R = 1.2.3"},
        {kTreat, "J1   TSS   R = 1e"},
        {kTreat, "J1   TSS   R = 2 ^ -1"},
        {kTreat, "J1   TSS   R = LOG10(2) * Sqrt(DT) / cosh(0)"}};
    const std::string inp = "number_fields/_quality_case.inp";
    for (const auto& [row, with] : cases) {
        writeExtrasDeck(inp, row, with, "number_fields/quality.inp");
        ASSERT_NE(slurp(inp).find(with), std::string::npos) << "run from tests/unit/engine/data";
        legacyFirst(inp, "number_fields/_quality_case.legacy");
        ASSERT_TRUE(fs::exists("number_fields/_quality_case.legacy.rpt")) << with;
        v6First(inp, "number_fields/_quality_case.v6");
        EXPECT_EQ(allErrors("number_fields/_quality_case.v6.rpt"),
                  allErrors("number_fields/_quality_case.legacy.rpt"))
            << with;
    }
}

// [POLLUTANTS] Mwt, this engine's 12th column, which legacy does not read: a word there is ERROR
// 211 at the row's line (owner, 2026-12-13); it read as 0. A number, of any sign, reads.
TEST(NumberFields, PollutantMwtIsANumber) {
    const std::string tss = "TSS   MG/L   1   2   3   0.5   NO    *     0     4   5   1   6";
    const std::string inp = "number_fields/_quality_mwt.inp";
    const std::string word = "TSS   MG/L   1   2   3   0.5   NO   *   0   4   5   abc   6";
    writeExtrasDeck(inp, tss, word, "number_fields/quality.inp");
    const std::string text = slurp(inp);
    const auto at = text.find(word);
    ASSERT_NE(at, std::string::npos) << "run from tests/unit/engine/data";
    const auto line =
        std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(at), '\n');
    EXPECT_EQ(legacyFirst(inp, "number_fields/_quality_mwt.legacy"), "");
    EXPECT_EQ(v6First(inp, "number_fields/_quality_mwt.v6"),
              "ERROR 211: invalid number abc at line " + std::to_string(line + 1));
    for (const char* mwt : {"-1", "0", "1e2"}) {
        std::string with = word;
        with.replace(with.find("abc"), 3, mwt);
        writeExtrasDeck(inp, tss, with, "number_fields/quality.inp");
        EXPECT_EQ(v6First(inp, "number_fields/_quality_mwt.v6"), "") << with;
    }
}

// A pollutant may be named `-`, and a CoPollut `-` names it, as in legacy (owner 2026-12-13:
// `-` is no longer this engine's "no co-pollutant").
TEST(NumberFields, CoPollutantDashNamesAPollutant) {
    const std::string inp = "number_fields/_quality_dash.inp";
    const std::string nit = "NIT   #/L    0   0   0   0";
    writeExtrasDeck(inp, nit, nit + "\n-     MG/L   0   0   0   0", "number_fields/quality.inp");
    writeExtrasDeck(inp, "BOD   UG/L   1   2   3   0.5   YES   TSS   0.2   4   5",
                    "BOD   UG/L   1   2   3   0.5   YES   -     0.2   4   5", inp);
    ASSERT_NE(slurp(inp).find("YES   -"), std::string::npos) << "run from tests/unit/engine/data";
    EXPECT_EQ(legacyFirst(inp, "number_fields/_quality_dash.legacy"), "");
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), "number_fields/_quality_dash.v6.rpt",
                               "number_fields/_quality_dash.v6.out", nullptr),
              SWMM_OK);
    int co = -2;
    double frac = 0.0;
    EXPECT_EQ(swmm_pollutant_get_co_pollutant(e, swmm_pollutant_index(e, "BOD"), &co, &frac),
              SWMM_OK);
    EXPECT_GE(co, 0);
    EXPECT_EQ(co, swmm_pollutant_index(e, "-"));
    EXPECT_DOUBLE_EQ(frac, 0.2);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

// Two legacy defects 6.0 does not copy (benchmarks #10 keeps 6.0's reading where legacy's own
// forms read alike): legacy reads a '-' before a digit right after ')' as a negative number and
// refuses "(TSS)-1" (swmm-code-review IO-40), and it cuts a line at 1024 characters (IO-06), so a
// longer expression can end on an operator. 6.0 reads both.
TEST(NumberFields, TreatmentKeepsWhatLegacysParserRefusesByMistake) {
    const std::string treat = "J1   TSS   R = 0.3 * DT / DT";
    const std::string inp = "number_fields/_quality_io40.inp";
    for (const char* with : {"J1   TSS   C = (TSS)-1", "J1   TSS   C = (TSS+2)-3"}) {
        writeExtrasDeck(inp, treat, with, "number_fields/quality.inp");
        ASSERT_NE(slurp(inp).find(with), std::string::npos) << "run from tests/unit/engine/data";
        EXPECT_EQ(legacyFirst(inp, "number_fields/_quality_io40.legacy").rfind("ERROR 233:", 0), 0u)
            << with;
        EXPECT_EQ(v6First(inp, "number_fields/_quality_io40.v6"), "") << with;
    }
    // 1,085 characters; its first 1024 end on "0 *".
    std::string expr = "R = ";
    for (int i = 0; i < 120; ++i)
        expr += "0 * DT + ";
    expr += "0";
    writeExtrasDeck(inp, treat, "J1   TSS   " + expr, "number_fields/quality.inp");
    ASSERT_NE(slurp(inp).find(expr), std::string::npos);
    EXPECT_EQ(v6First(inp, "number_fields/_quality_io40.v6"), "");
}

// Legacy knows every name before it reads a row, so [COVERAGES], [LOADINGS], [BUILDUP], [WASHOFF]
// and [TREATMENT] above the subcatchments, land uses, pollutants, nodes and series they name are
// read as anywhere else. v6 dropped such rows without a message; it now reads these sections
// after every other one.
TEST(NumberFields, QualitySectionsAboveTheirNamesAreRead) {
    std::string text = slurp("number_fields/quality.inp");
    // Section headers, not the title's mention of them.
    const auto from = text.find("\n[COVERAGES]");
    const auto to = text.find("\n[TIMESERIES]");
    const auto above = text.find("\n[RAINGAGES]");
    ASSERT_TRUE(from != std::string::npos && to != std::string::npos && above != std::string::npos)
        << "run from tests/unit/engine/data";
    ASSERT_LT(above, from);
    const std::string block = text.substr(from, to - from);
    text.erase(from, to - from);
    text.insert(above, block);
    const std::string base = "number_fields/_quality_order";
    std::ofstream(base + ".inp") << text;
    const std::string inp = base + ".inp";
    ASSERT_EQ(swmm_run(inp.c_str(), (base + ".legacy.rpt").c_str(), (base + ".legacy.out").c_str()),
              0)
        << slurp(base + ".legacy.rpt");
    ASSERT_EQ(swmm_engine_run(inp.c_str(), (base + ".v6.rpt").c_str(), (base + ".v6.out").c_str(),
                              nullptr),
              0)
        << slurp(base + ".v6.rpt");
    const std::string legacy = slurp(base + ".legacy.rpt");
    const std::string v6 = slurp(base + ".v6.rpt");
    for (const auto& [table, row] :
         {std::pair<std::string, std::string>{"Runoff Quality Continuity", "Initial Buildup"},
          {"Runoff Quality Continuity", "Surface Runoff"},
          {"Quality Routing Continuity", "Mass Reacted"}}) {
        ASSERT_GT(reportValue(legacy, table, row), 0.0) << row;
        EXPECT_NEAR(reportValue(v6, table, row), reportValue(legacy, table, row), 0.0005) << row;
    }
}

// A [BUILDUP], [WASHOFF] or [LOADINGS] name that is no pollutant may be one of the reactions
// component's species, known only once the component is applied after the read. Legacy's ERROR
// 209 for such a name is the row's error unless it is a species; when it is one, the row's next
// error is, at its row, and a row without one is read.
TEST(NumberFields, QualitySpeciesRowsKeepLegacysOrder) {
    std::ofstream("number_fields/_quality_species.rxn")
        << "[REACTION_OPTIONS]\nSOLVER RK5\n[REACTION_SPECIES]\nBULK X MG\n"
           "[REACTION_PIPES]\nRATE X 0\n[REACTION_TANKS]\nRATE X 0\n";
    const std::string components = "\n[PROCESS_COMPONENTS]\norg.hydrocouple.openswmm.reactions "
                                   "config=\"_quality_species.rxn\"\n";
    const char* const kPow = "RES   TSS   POW    10   0.5   2   AREA";
    const char* const kExp = "RES   TSS   EXP    0.1   1.5   10   20";
    const char* const kLoad = "S1   TSS   2.5   BOD   1.5";
    const std::pair<std::string, std::string> cases[] = {
        {kPow, kPow + std::string("\nRES   X   POW   10   0.5   2   AREA")},
        {kExp, kExp + std::string("\nRES   X   EXP   0.1   1.5   10   20")},
        {kLoad, "S1   TSS   2.5   X   1.5"},
        {kPow, kPow + std::string("\nRES   X   XYZ   10   0.5   2   AREA")},
        {kPow, kPow + std::string("\nRES   NOPE   XYZ   10   0.5   2   AREA")},
        {kExp, kExp + std::string("\nRES   X   EXP   -0.1   1.5")},
        {kLoad, "S1   X   1   NOPE   2"},
        {kLoad, "S1   X   1   TSS"},
        {kLoad, "S1   NOPE   1   TSS"}};
    const char* const expected[] = {"",
                                    "",
                                    "",
                                    "ERROR 205: invalid keyword XYZ",
                                    "ERROR 209: undefined object NOPE",
                                    "ERROR 211: invalid number -0.1",
                                    "ERROR 209: undefined object NOPE",
                                    "ERROR 203: too few items",
                                    "ERROR 209: undefined object NOPE"};
    const std::string inp = "number_fields/_quality_species.inp";
    for (std::size_t i = 0; i < std::size(cases); ++i) {
        writeExtrasDeck(inp, cases[i].first, cases[i].second, "number_fields/quality.inp");
        std::ofstream(inp, std::ios::app) << components;
        ASSERT_NE(slurp(inp).find(cases[i].second), std::string::npos)
            << "run from tests/unit/engine/data";
        const std::string first = v6First(inp, "number_fields/_quality_species.v6");
        EXPECT_EQ(first.substr(0, first.find(" at line")), expected[i]) << cases[i].second;
    }
}

// [STREETS], [INLETS], [INLET_USAGE] and [ADJUSTMENTS] rows the sweep cannot make: short rows,
// keywords, names, a street backing cut short, a refused design named again, a design named again
// that legacy reads over the first, and values that only a whole-number or getInt reading tells
// apart. Every error of the report is compared.
TEST(NumberFields, InfraRowErrorsMatchLegacy) {
    const char* const kStA = "ST_A   20.0   0.5   4   0.016   0.2   1.5   2   20.0   0.04   0.016";
    const char* const kStB = "ST_B   15.0   0.5   2   0.016   0     0     1";
    const char* const kStC = "ST_C   10.0   0.5   2   0.016   0     0     2   0";
    const char* const kInA = "IN_A   GRATE        2.0   2.0   GENERIC   0.6   1.5";
    const char* const kInB = "IN_B   CURB         4.0   0.5   HORIZONTAL";
    const char* const kInC = "IN_C   SLOTTED      4.0   0.2";
    const char* const kUse = "GUT4   IN_C   J5";
    const char* const kTemp =
        "TEMPERATURE    1     0     0     0     0     0     0     0     0     0     0     2";
    const char* const kPerv = "N-PERV         S1    P1";
    const std::pair<std::string, std::string> cases[] = {
        {kStB, "ST_B   15.0   0.5   2"},
        {kStB, "ST_B   15.0x   0.5   2   0.016"},
        {kStB, "ST_B   15.0   0.5   2   0.016   0   0   1.999"},
        {kStB, "ST_B   15.0   0.5   2   0.016   0   0   3"},
        {kStA, "ST_A   20.0   0.5   4   0.016   0.2   1.5   2   20.0   0.04"},
        {kStC, "ST_C   10.0   0.5   2   0.016   0   0   2   0   abc   xyz"},
        {kInC, "IN_C   SLOTTED"},
        {kInC, "IN_C   SLOTTED   4.0"},
        {kInC, "IN_C   SLOTTED   4.0e   0.2"},
        {kInA, "IN_A   GRATE   2.0   2.0"},
        {kInA, "IN_A   GRATE   2.0   2.0   GENERIC"},
        {kInA, "IN_A   GRATE   2.0   2.0   GENERIC   1.5"},
        {kInB, "IN_B   CURB   4.0   0.5   SIDEWAYS"},
        {kInB, "IN_B   BOX   4.0   0.5"},
        {kInB, "IN_B   BOX   4.0   0.5\nIN_B   CURB   4.0   0.5"},
        {kInB, "IN_B   CURB   abc   0.5\nIN_B   CURB   4.0   0.5"},
        {kInB, "IN_B   CURB   4.0   0.5   HORIZONTAL\nIN_B   CURB   6.0   0.4"},
        {kInC, "IN_C   SLOTTED   4.0   0.2\nIN_C   CURB   4.0   0.5\nIN_C   SLOTTED   5.0   0.3"},
        {kUse, "GUT4   IN_C"},
        {kUse, "NOLINK   IN_C   J5"},
        {kUse, "GUT4   NODESIGN   J5"},
        {kUse, "GUT4   IN_C   NOWHERE"},
        {kUse, "GUT4   IN_C   NOWHERE   1   abc"},
        {kUse, "GUT4   IN_C   J5   0.999"},
        {kUse, "GUT4   IN_C   J5   1x"},
        {kUse, "GUT4   IN_C   J5   1   100"},
        {kUse, "GUT4   IN_C   J5   1   0   0   0   0   SIDEWAYS"},
        {kTemp, "TEMPERATURE   1   0   0"},
        {kTemp, "TEMP   1   0   0   0   0   0   0   0   0   0   0   2x"},
        {kPerv, "N-PERV"},
        {kPerv, "N-PERV   S1"},
        {kPerv, "N-PERVIOUS   S1   P1"},
        {kPerv, "NPERV   S1   P1"},
        {kPerv, "N-PERV   NOSUB   NOPAT"},
        {kPerv, "N-PERV   S1   NOPAT"},
        {kPerv, "DSTORE   S1   R1"}};
    const std::string inp = "number_fields/_infra_case.inp";
    const auto expectSameErrors = [&inp](const std::string& with) {
        ASSERT_NE(slurp(inp).find(with), std::string::npos) << "run from tests/unit/engine/data";
        legacyFirst(inp, "number_fields/_infra_case.legacy");
        ASSERT_TRUE(fs::exists("number_fields/_infra_case.legacy.rpt")) << with;
        v6First(inp, "number_fields/_infra_case.v6");
        EXPECT_EQ(allErrors("number_fields/_infra_case.v6.rpt"),
                  allErrors("number_fields/_infra_case.legacy.rpt"))
            << with;
    };
    for (const auto& [row, with] : cases) {
        writeExtrasDeck(inp, row, with, "number_fields/infra.inp");
        expectSameErrors(with);
    }

    // A capture node declared below [INLET_USAGE]: legacy reads the row's fields, so a bad one is
    // the row's error.
    const std::string below = "number_fields/_infra_node_below.inp";
    writeExtrasDeck(below, "R1   3:00   0",
                    "R1   3:00   0\n\n[STORAGE]\nSU1   5   5   0   FUNCTIONAL   0   0   1000",
                    "number_fields/infra.inp");
    ASSERT_NE(slurp(below).find("[STORAGE]"), std::string::npos);
    for (const char* with : {"GUT4   IN_C   SU1", "GUT4   IN_C   SU1   1   abc"}) {
        writeExtrasDeck(inp, kUse, with, below);
        expectSameErrors(with);
    }
}

// A street or inlet design added through the API and never edited starts as the SWMM 5 GUI's new
// one, so the model it is saved in opens again. swmm_street_add started a street at zero widths,
// slope and roughness, which legacy and v6 both refuse (ERROR 211).
TEST(NumberFields, ApiStreetAndInletDefaultsOpenAgain) {
    const std::string base = "number_fields/_infra_api";
    const std::string saved = "number_fields/_infra_api_saved.inp";
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, "number_fields/infra.inp", (base + ".rpt").c_str(),
                               (base + ".out").c_str(), nullptr),
              0)
        << "run from tests/unit/engine/data";
    ASSERT_EQ(swmm_street_add(e, "ST_NEW"), SWMM_OK);
    for (const char* type : {"GRATE", "DROP_GRATE", "CURB", "DROP_CURB", "SLOTTED", "COMBO"})
        ASSERT_EQ(swmm_inlet_add(e, (std::string("IN_NEW_") + type).c_str(), type), SWMM_OK);
    ASSERT_EQ(swmm_model_write_compat(e, saved.c_str(), SWMM_INP_PROFILE_SWMM5), SWMM_OK);
    swmm_engine_destroy(e);
    ASSERT_NE(slurp(saved).find("IN_NEW_COMBO"), std::string::npos);
    EXPECT_EQ(legacyFirst(saved, "number_fields/_infra_api_saved.legacy"), "");
    EXPECT_EQ(v6First(saved, "number_fields/_infra_api_saved.v6"), "");
}

// [EVENTS] and [FILES] rows the sweep cannot make: short rows, the first token, keywords legacy
// matches by their leading letters, the routing interface files' modes, the dates and times only
// legacy's own reading accepts, and an event that does not end after it starts. Every error of the
// report is compared.
TEST(NumberFields, EventsAndFilesRowErrorsMatchLegacy) {
    const char* const kEvent = "01/01/2020     01:00        01/01/2020   02:00";
    const char* const kSave = "SAVE     HOTSTART   _files_hs_end.hsf";
    const char* const kRain = "SCRATCH  RAINFALL   _files_rain.rff       01/01/2020   0";
    const std::pair<std::string, std::string> cases[] = {
        {kEvent, "01/01/2020   01:00   01/01/2020"},
        {kEvent, "13/01/2020   01:00   01/01/2020   02:00"},
        {kEvent, "1/1   01:00   01/01/2020   02:00"},
        {kEvent, "01/01/2020   01:00   01/01/2020   01:00"},
        {kEvent, "01/01/2020   02:00   01/01/2020   01:00"},
        {kEvent, "01/01/2020   +1:30   01/01/2020   1abc"},
        {kEvent, "1.1/2020   01:00   feb-01-2020   -1:00"},
        {kEvent, "01/01/2020   01:00   01/01/2020   02:00   extra"},
        {kSave, "SAVE"},
        {kSave, "KEEP   HOTSTART   _files_hs_end.hsf"},
        {kSave, "SAVEX   HOTSTARTX   _files_hs_end.hsf"},
        {kSave, "SAVE   HOTSTART"},
        {kSave, "SAVE   INFLOWS   _files_in.txt"},
        {kSave, "NO   INFLOWS   _files_in.txt"},
        {kSave, "USE   OUTFLOWS   _files_out.txt"},
        {kSave, "SAVE   HOTSTART   _files_hs_end.hsf   01/01/2020   abc"},
        {kSave, "SAVE   HOTSTART   _files_hs_end.hsf   abc   abc   LEGACY"},
        {kSave, "SAVE   HOTSTART   _files_hs_end.hsf   01/01/2020"},
        {kRain, "SCRATCH   RAINFALL   _files_rain.rff   13/45/2020   0"},
        {kRain, "SCRATCH   RAINFALL   _files_rain.rff   jan/01/2020   2:30:15"}};
    const std::string inp = "number_fields/_files_case.inp";
    for (const auto& [row, with] : cases) {
        writeExtrasDeck(inp, row, with, "number_fields/files.inp");
        ASSERT_NE(slurp(inp).find(with), std::string::npos) << "run from tests/unit/engine/data";
        legacyFirst(inp, "number_fields/_files_case.legacy");
        ASSERT_TRUE(fs::exists("number_fields/_files_case.legacy.rpt")) << with;
        v6First(inp, "number_fields/_files_case.v6");
        EXPECT_EQ(allErrors("number_fields/_files_case.v6.rpt"),
                  allErrors("number_fields/_files_case.legacy.rpt"))
            << with;
    }
}

// ------------------------------------------------------------------------------------------------
// P9: 6.0-only sections and option keys. Legacy reads none of them, so there is no oracle: a word
// in a field must give an error that names it at the row's line, and the row is skipped.
// ------------------------------------------------------------------------------------------------

namespace {

/** The 6.0-only sections number_fields/six.inp sweeps: those whose readers report in the report. */
const std::set<std::string> kSixSections = {"OPTIONS",    "VIRTUAL_JUNCTIONS", "INLET_JUNCTIONS",
                                            "RDII_DECAY", "FROZEN_GROUND",     "INITIAL_QUALITY",
                                            "USER_FLAGS", "USER_FLAG_VALUES"};

/** The legacy keys of six.inp's [OPTIONS]: OptionsMatchLegacy compares them with legacy. */
const std::set<std::string> kSixLegacyOptions = {
    "FLOW_UNITS", "INFILTRATION", "FLOW_ROUTING", "START_DATE", "START_TIME",  "END_DATE",
    "END_TIME",   "REPORT_STEP",  "WET_STEP",     "DRY_STEP",   "ROUTING_STEP"};

/**
 * Fields that take any word on purpose: a [USER_FLAGS] type v6 does not know is read as STRING
 * (WARNING 102) and its description is free text; a [USER_FLAG_VALUES] object is not looked up
 * and an undefined flag is read as STRING (WARNING 103). Owner question P9-2 (benchmarks #10).
 */
bool sixFieldTakesAnyWord(const std::string& section, std::size_t ti) {
    if (section == "USER_FLAGS")
        return ti >= 1;
    if (section == "USER_FLAG_VALUES")
        return ti == 1 || ti == 2;
    return false;
}

/**
 * The report's first error placed at a row: "ERROR nnn: ...", or v6's own text that has no code,
 * each followed by " at line N of [SECTION] section:". Empty when the report has none.
 */
std::string firstRowError(const std::string& rpt) {
    const std::string text = slurp(rpt);
    auto at = text.find("ERROR ");
    const auto located = text.find(" at line ");
    if (located != std::string::npos && (at == std::string::npos || located < at))
        at = text.find_first_not_of(' ', text.rfind('\n', located) + 1);
    return at == std::string::npos ? "" : text.substr(at, text.find('\n', at) - at);
}

/** v6 opens @p inp; the report's first error placed at a row (firstRowError). */
std::string v6FirstRowError(const std::string& inp, const std::string& base) {
    v6First(inp, base);
    return firstRowError(base + ".rpt");
}

/** The 1-based line of @p text that starts with @p row, 0 when none does. */
int lineOf(const std::string& text, const std::string& row) {
    const auto at = text.find("\n" + row);
    return at == std::string::npos
               ? 0
               : static_cast<int>(std::count(text.begin(), text.begin() + at + 1, '\n')) + 1;
}

/**
 * Sweep @p deck's rows in @p sections: each token from @p first on (after a row's name by
 * default) becomes `abc` (a KEY=VALUE token's value only), and v6's first error must name it at
 * the row's line, with a legacy code that starts the report's line when @p coded.
 * @p skip(section, tok, ti) leaves token ti out. A miss is kept as
 * number_fields/_mismatch_<deck>_L<line>_T<token>.inp.
 * @return The misses, one line each; @p mutants counts the mutants made.
 */
template <class Skip>
Lines sweepSixDeck(const std::string& deck, const std::set<std::string>& sections, Skip skip,
                   int& mutants, bool coded = false, std::size_t first = 1) {
    const std::string stem = fs::path(deck).stem().string();
    for (const auto& f : fs::directory_iterator("number_fields"))
        if (f.path().filename().string().rfind("_mismatch_" + stem + "_", 0) == 0)
            fs::remove(f.path());
    const Lines lines = readLines(deck);
    const std::string mutant = "number_fields/_" + stem + "_mutant";
    std::string section;
    Lines misses;
    for (std::size_t li = 0; li < lines.size(); ++li) {
        const std::string s(openswmm::input::Tokenizer::trim(lines[li]));
        if (!s.empty() && s.front() == '[') {
            section = openswmm::input::Tokenizer::to_upper(s.substr(1, s.find(']') - 1));
            continue;
        }
        if (s.empty() || s.front() == ';' || sections.count(section) == 0)
            continue;
        std::istringstream row(s.substr(0, s.find(';')));
        Lines tok{std::istream_iterator<std::string>(row), std::istream_iterator<std::string>()};
        for (std::size_t ti = first; ti < tok.size(); ++ti) {
            if (tok[ti].front() == '"' || skip(section, tok, ti))
                continue;
            Lines mut = tok;
            const auto eq = tok[ti].find('=');
            mut[ti] =
                eq == std::string::npos || eq == 0 ? "abc" : tok[ti].substr(0, eq + 1) + "abc";
            Lines text = lines;
            text[li].clear();
            for (const auto& t : mut)
                text[li] += t + "  ";
            std::ofstream out(mutant + ".inp");
            for (const auto& l : text)
                out << l << "\n";
            out.close();
            ++mutants;
            const std::string first = v6FirstRowError(mutant + ".inp", mutant + ".v6");
            if (first.find("abc") == std::string::npos ||
                first.find(" at line " + std::to_string(li + 1) + " ") == std::string::npos ||
                (coded && (first.rfind("ERROR 2", 0) != 0 ||
                           slurp(mutant + ".v6.rpt")
                                   .find("\n  " + first.substr(0, first.find(" at line "))) ==
                               std::string::npos))) {
                const std::string keep = "number_fields/_mismatch_" + stem + "_L" +
                                         std::to_string(li + 1) + "_T" + std::to_string(ti);
                fs::copy_file(mutant + ".inp", keep + ".inp", fs::copy_options::overwrite_existing);
                misses.push_back("[" + section + "] line " + std::to_string(li + 1) + " token " +
                                 std::to_string(ti) + " (" + tok[ti] + "): " + first);
            }
        }
    }
    return misses;
}

/** The failure text of a sweep: how many of @p mutants missed, then each miss. */
std::string sweepMisses(const Lines& misses, int mutants) {
    std::string m = std::to_string(misses.size()) + " of " + std::to_string(mutants) + ":\n";
    for (const auto& x : misses)
        m += "  " + x + "\n";
    return m;
}

} // namespace

// Each token after a row's name in six.inp's 6.0-only sections, and the value of each [OPTIONS]
// key legacy does not read, becomes `abc`: v6's first error must name it at the row's line. It read
// such words as 0, dropped the row without a word, or kept a key's default.
TEST(NumberFields, SixOnlyWordsAreNamed) {
    const std::string deck = "number_fields/six.inp";
    ASSERT_EQ(v6First(deck, "number_fields/_six.v6"), "") << "run from tests/unit/engine/data";
    int mutants = 0;
    const Lines misses = sweepSixDeck(
        deck, kSixSections,
        [](const std::string& section, const Lines& tok, std::size_t ti) {
            return (section == "OPTIONS" &&
                    kSixLegacyOptions.count(openswmm::input::Tokenizer::to_upper(tok[0])) != 0) ||
                   sixFieldTakesAnyWord(section, ti);
        },
        mutants);
    EXPECT_GE(mutants, 80);
    EXPECT_TRUE(misses.empty()) << sweepMisses(misses, mutants);
}

// The readers that sent a row's error through the open's one message (no code, no line, the first
// error only) list each bad row at its line, legacy's code naming the word (benchmarks #10 P9b,
// owner decision P9-1): the 2D quality and node-coupling sections, the mesh snow sections,
// [UEB_OPTIONS], and this engine's own [TEMPERATURE] keys and [SNOWPACKS] UEB rows. A name these
// sections look up only at initialize (land use, species, tag, snowpack, series) is not swept here.
TEST(NumberFields, SixOnlyMessageReadersNameWords) {
    const auto upper = [](const std::string& t) { return openswmm::input::Tokenizer::to_upper(t); };
    const auto skip = [&](const std::string& section, const Lines& tok, std::size_t ti) {
        double v = 0.0;
        if (section == "2D_COVERAGES" || section == "2D_LOADINGS" || section == "2D_CURB_LENGTH")
            return !openswmm::input::parse_double_strict(tok[ti], v); // a land use, species or tag
        if (section == "2D_SNOW" || section == "2D_SNOW_DEFAULTS")
            return upper(tok[ti - 1]) == "SNOWPACK";
        if (section == "TEMPERATURE") // legacy's own keys: HydrologyMatchesLegacy
            return !std::set<std::string>{"SITE", "SNOWMELT_MODEL", "SHORTWAVE", "LONGWAVE"}.count(
                       upper(tok[0])) ||
                   upper(tok[ti - 1]) == "TIMESERIES";
        if (section == "SNOWPACKS")
            return upper(tok[1]) != "UEB";
        return false;
    };
    const std::pair<const char*, std::set<std::string>> decks[] = {
        {"number_fields/six_quality2d.inp", {"2D_COVERAGES", "2D_LOADINGS", "2D_CURB_LENGTH"}},
        {"number_fields/six_coupling2d.inp", {"2D_NODE_COUPLING"}},
        {"number_fields/six_snow2d.inp",
         {"TEMPERATURE", "UEB_OPTIONS", "SNOWPACKS", "2D_SNOW_OPTIONS", "2D_SNOW_DEFAULTS",
          "2D_SNOW"}}};
    int mutants = 0;
    Lines misses;
    for (const auto& [deck, sections] : decks) {
        ASSERT_EQ(v6First(deck, "number_fields/_six_message.v6"), "")
            << deck << ": run from tests/unit/engine/data";
        for (auto& m : sweepSixDeck(deck, sections, skip, mutants, true))
            misses.push_back(std::string(deck) + " " + m);
    }
    EXPECT_GE(mutants, 140);
    EXPECT_TRUE(misses.empty()) << sweepMisses(misses, mutants);

    // Every bad row is listed, not only the first, and v6's own text keeps its line.
    const std::string inp = "number_fields/_six_message_case.inp";
    std::string text = slurp("number_fields/six_quality2d.inp");
    for (const auto& [row, with] :
         {std::pair<std::string, std::string>{"*  TSS  12.5", "*  TSS  abc"},
          {"TAG pan    40", "TAG pan    xyz"},
          {"CELL 2     45", "CELL 2     0x10"},
          {"*          LU1  60  LU2  25", "*          LU1  60  LU2  45"}}) {
        const auto at = text.find("\n" + row + "\n");
        ASSERT_NE(at, std::string::npos) << row;
        text.replace(at + 1, row.size(), with);
    }
    std::ofstream(inp) << text;
    v6First(inp, "number_fields/_six_message_case.v6");
    const std::string rpt = slurp("number_fields/_six_message_case.v6.rpt");
    EXPECT_EQ(allErrors("number_fields/_six_message_case.v6.rpt"),
              (Lines{"ERROR 211: invalid number abc at line " +
                         std::to_string(lineOf(text, "*  TSS  abc")),
                     "ERROR 211: invalid number xyz at line " +
                         std::to_string(lineOf(text, "TAG pan    xyz")),
                     "ERROR 211: invalid number 0x10 at line " +
                         std::to_string(lineOf(text, "CELL 2     0x10"))}))
        << rpt;
    EXPECT_NE(rpt.find("sum to 105.000000 (> 100) at line " +
                       std::to_string(lineOf(text, "*          LU1  60  LU2  45")) +
                       " of [2D_COVERAGES]"),
              std::string::npos)
        << rpt;

    // v6's own text names the section the row is in (all three snow sections said [2D_SNOW]).
    text = slurp("number_fields/six_snow2d.inp");
    const std::string row = "* SNOWPACK SP QG 20";
    const auto at = text.find("\n" + row + "\n");
    ASSERT_NE(at, std::string::npos);
    text.replace(at + 1, row.size(), row + " SLOPE 10");
    std::ofstream(inp) << text;
    v6First(inp, "number_fields/_six_message_case.v6");
    EXPECT_NE(slurp("number_fields/_six_message_case.v6.rpt")
                  .find("[2D_SNOW_DEFAULTS] Supply both SLOPE and ASPECT, or use cell geometry. at "
                        "line " +
                        std::to_string(lineOf(text, row + " SLOPE 10")) + " of [2D_SNOW_DEFAULTS]"),
              std::string::npos)
        << slurp("number_fields/_six_message_case.v6.rpt");
}

// The groundwater transport and aquifer readers, which also sent a row's error through the open's
// one message, list each bad row at its line in the same way (benchmarks #10 P9b): the [GW_*]
// sections, the [2D_AQUIFER*] sections and [2D_SURFACE_OWNERSHIP]. A species, tag or series name,
// and a value that may be a series name, are looked up only at initialize: not swept here.
TEST(NumberFields, SixOnlyGroundwaterReadersNameWords) {
    const auto upper = [](const std::string& t) { return openswmm::input::Tokenizer::to_upper(t); };
    const std::set<std::string> names = {"TSS",   "A",      "B",      "__TEMPERATURE__", "Soil",
                                         "Field", "GWFLOW", "GWHEAD", "GWCONC"};
    const auto skip = [&](const std::string& section, const Lines& tok, std::size_t ti) {
        if (names.count(tok[ti]) != 0)
            return true;
        if (section == "GW_BOUNDARY_QUALITY") // VALUE: a number or a series name
            return ti == 4;
        if (section == "GW_SOURCES") // a word for SCALE is a species name: the kind after it errs
            return upper(tok[ti]) == "SCALE" ||
                   std::set<std::string>{"FLOW", "CONC", "MASS"}.count(upper(tok[ti - 1])) != 0;
        return false;
    };
    const std::pair<const char*, std::set<std::string>> decks[] = {
        {"number_fields/six_gw2d.inp",
         {"GW_TRANSPORT_OPTIONS", "GW_TRANSPORT_PARAMS", "GW_INITIAL_QUALITY",
          "GW_BOUNDARY_QUALITY", "GW_SORPTION", "GW_SOURCES", "2D_AQUIFER_BOUNDARIES"}},
        {"number_fields/six_aquifer2d.inp",
         {"2D_AQUIFER_OPTIONS", "2D_AQUIFER", "2D_AQUIFER_NODE", "2D_AQUIFER_LINKS"}}};
    int mutants = 0;
    Lines misses;
    for (const auto& [deck, sections] : decks) {
        ASSERT_EQ(v6First(deck, "number_fields/_six_message.v6"), "")
            << deck << ": run from tests/unit/engine/data";
        for (auto& m : sweepSixDeck(deck, sections, skip, mutants, true))
            misses.push_back(std::string(deck) + " " + m);
    }
    EXPECT_GE(mutants, 200);
    EXPECT_TRUE(misses.empty()) << sweepMisses(misses, mutants);

    const auto edit = [](std::string& text, const std::string& row, const std::string& with) {
        const auto at = text.find("\n" + row + "\n");
        ASSERT_NE(at, std::string::npos) << row;
        text.replace(at + 1, row.size(), with);
    };
    const auto at = [](const std::string& text, const std::string& row) {
        return " at line " + std::to_string(lineOf(text, row));
    };
    const std::string inp = "number_fields/_six_message_case.inp";
    const std::string rpt = "number_fields/_six_message_case.v6.rpt";

    // Every bad row is listed, two in one section too: DEPTH without its value (ignored before, as
    // was a word in DEPTH's place, which the sweep makes), a first token, which the sweep leaves
    // alone, hex and a negative decay. A leading + reads, as legacy reads it. v6's own text keeps
    // its line.
    std::string text = slurp("number_fields/six_gw2d.inp");
    const std::string deep = "DEEP_THERMAL_BC        GEOTHERMAL_FLUX 0.065 DEPTH";
    const std::string wide = "CELL 2     2600  860  1.8  0  0.8  0.08 1e-9  1e-9  0.06  7";
    edit(text, deep + " 20", deep);
    edit(text, "CELL 2     2600  860  1.8  0  0.8  0.08 1e-9  1e-9  0.06", wide);
    edit(text, "1 0 TSS CONC 3", "0x1 0 TSS CONC 3");
    edit(text, "CELL 2     B       0.5 0", "CELLS 2    B       0.5 0");
    edit(text, "*          TSS     2   0.1", "*          TSS     +2  0.1");
    edit(text, "TAG Soil   A       1.5 0", "TAG Soil   A       1.5 -1");
    std::ofstream(inp) << text;
    v6First(inp, "number_fields/_six_message_case.v6");
    EXPECT_EQ(allErrors(rpt),
              (Lines{"ERROR 203: too few items" + at(text, deep),
                     "ERROR 211: invalid number 0x1" + at(text, "0x1 0 TSS CONC 3"),
                     "ERROR 211: invalid number -1" + at(text, "TAG Soil   A       1.5 -1"),
                     "ERROR 205: invalid keyword CELLS" + at(text, "CELLS 2    B       0.5 0")}))
        << slurp(rpt);
    EXPECT_NE(slurp(rpt).find("[GW_TRANSPORT_PARAMS] too many columns (max 9 after the scope)" +
                              at(text, wide) + " of [GW_TRANSPORT_PARAMS]"),
              std::string::npos)
        << slurp(rpt);

    // The aquifer sections and [2D_SURFACE_OWNERSHIP] list their rows the same way, two in one
    // section too; [2D_AQUIFER]'s own text keeps its line.
    text = slurp("number_fields/six_aquifer2d.inp");
    const std::string ks = "CELL 2  0  8.0  0.45  0.10  2.0";
    const std::string n = "*  36.0  8.0  0.45  0.10  2.0  HG0 6.0  N 0x2";
    edit(text, "GW_BASE_STEP 5", "GW_BASE_STEP 0x5");
    edit(text,
         "*  36.0  8.0  0.45  0.10  2.0  HG0 6.0  N 2.0  L 0.5  C_LOSS 0  PSI_B 0.1  LAMBDA 0.5",
         n + "  L 0.5  C_LOSS 0  PSI_B 0.1  LAMBDA 0.5");
    edit(text,
         "CELL 2  36.0  8.0  0.45  0.10  2.0  SOIL_CHAR VAN_GENUCHTEN  CLOSURE CLOSED_FORM  "
         "M_LAYERS 4",
         ks);
    text += "\n[2D_SURFACE_OWNERSHIP]\nS1  MESH  UNIFORM\nS2  SUBCATCH  UNIFORM  EXTRA\n";
    std::ofstream(inp) << text;
    v6First(inp, "number_fields/_six_message_case.v6");
    EXPECT_EQ(allErrors(rpt),
              (Lines{"ERROR 211: invalid number 0x5" + at(text, "GW_BASE_STEP 0x5"),
                     "ERROR 211: invalid number 0x2" + at(text, n),
                     "ERROR 205: invalid keyword MESH" + at(text, "S1  MESH  UNIFORM")}))
        << slurp(rpt);
    EXPECT_NE(slurp(rpt).find("[2D_AQUIFER] KS must be > 0" + at(text, ks) + " of [2D_AQUIFER]"),
              std::string::npos)
        << slurp(rpt);
    EXPECT_NE(slurp(rpt).find("[2D_SURFACE_OWNERSHIP] expected Subcatchment SUBCATCH UNIFORM; "
                              "mesh conversion and unreviewed distribution are unavailable." +
                              at(text, "S2  SUBCATCH  UNIFORM  EXTRA") +
                              " of [2D_SURFACE_OWNERSHIP]"),
              std::string::npos)
        << slurp(rpt);
}

// The [2D_OPTIONS], mesh, node-map, boundary, conveyance, infiltration and 2D quality readers
// (SectionHandlers2D), which sent a row's error through the open's one message, list each bad row
// at its line too (benchmarks #10 P9b), the first token included: in most of these sections it is
// a number. A refused mesh row still fails the open, lenient or not (owner, 2026-12-14); a
// [2D_MESH_FILE] keeps one message, now with the code and the mesh file's own line. Names looked up
// only at initialize (node, species, tag, series) are not swept here.
TEST(NumberFields, SixOnlyMeshReadersNameWords) {
    const auto upper = [](const std::string& t) { return openswmm::input::Tokenizer::to_upper(t); };
    const auto skip = [&](const std::string& section, const Lines& tok, std::size_t ti) {
        if (section == "2D_VERTICES")
            return ti == 3;            // TAG
        if (section == "2D_TRIANGLES") // TAG; a lone fifth column is INIT_DEPTH or the TAG
            return ti == 5 || (ti == 4 && tok.size() == 5);
        if (section == "2D_QUADS")
            return ti == 6 || (ti == 5 && tok.size() == 6);
        if (section == "2D_VERTEX_NODE_MAP" || section == "2D_TRIANGLE_NODE_MAP")
            return ti == 1;                      // the node
        if (section == "2D_BOUNDARY_CONDITIONS") // PARAM_2 is reserved; GROUP; a series or curve
            return ti == 4 || ti == 5 ||
                   (ti == 3 && std::set<std::string>{"TS_STAGE", "TS_FLOW", "RATING_CURVE"}.count(
                                   upper(tok[2])) != 0);
        if (section == "2D_INFILTRATION_DEFAULTS")
            return ti == 0; // the tag
        if (section == "2D_INITIAL_QUALITY" || section == "2D_INITIAL_BED_QUALITY")
            return tok[ti] == "TSS" || tok[ti] == "pan" || tok[ti] == "lot";
        if (section == "2D_BOUNDARY_QUALITY")
            return ti == 2; // the species
        return false;
    };
    const std::string deck = "number_fields/six_mesh2d.inp";
    ASSERT_EQ(v6First(deck, "number_fields/_six_message.v6"), "")
        << deck << ": run from tests/unit/engine/data";
    int mutants = 0;
    const Lines misses = sweepSixDeck(
        deck,
        {"2D_OPTIONS", "2D_VERTICES", "2D_TRIANGLES", "2D_QUADS", "2D_INITIAL_VELOCITY",
         "2D_INITIAL_HGL", "2D_VERTEX_NODE_MAP", "2D_TRIANGLE_NODE_MAP", "2D_BOUNDARY_CONDITIONS",
         "2D_EDGE_CONVEYANCE", "2D_INFILTRATION_OPTIONS", "2D_INFILTRATION_DEFAULTS",
         "2D_INFILTRATION", "2D_INITIAL_QUALITY", "2D_INITIAL_BED_QUALITY", "2D_BOUNDARY_QUALITY"},
        skip, mutants, true, 0);
    EXPECT_GE(mutants, 220);
    EXPECT_TRUE(misses.empty()) << sweepMisses(misses, mutants);

    const auto edit = [](std::string& text, const std::string& row, const std::string& with) {
        const auto at = text.find("\n" + row + "\n");
        ASSERT_NE(at, std::string::npos) << row;
        text.replace(at + 1, row.size(), with);
    };
    const auto at = [](const std::string& text, const std::string& row) {
        return " at line " + std::to_string(lineOf(text, row));
    };
    const auto lenientOpen = [](const std::string& inp) {
        SWMM_Engine e = swmm_engine_create();
        swmm_engine_set_lenient_open(e, 1);
        const int rc = swmm_engine_open(e, inp.c_str(), "number_fields/_six_message_case.v6.rpt",
                                        "number_fields/_six_message_case.v6.out", nullptr);
        swmm_engine_close(e);
        swmm_engine_destroy(e);
        return rc;
    };
    const std::string inp = "number_fields/_six_message_case.inp";
    const std::string rpt = "number_fields/_six_message_case.v6.rpt";

    // Rows other than the mesh: every bad row is listed, two in one section too; an INTEGRATOR
    // word that never was one (it warned as a retired solver), a step word, hex, a node-map CD
    // word (ignored before), a short WALL_DRAG row and a negative INFIL_STEP. v6's own text keeps
    // its line. The rows are skipped, so a lenient open goes on.
    std::string text = slurp(deck);
    edit(text, "INTEGRATOR EXPLICIT", "INTEGRATOR RK4");
    edit(text, "COUPLING_POND_RELAX 0", "COUPLING_POND_RELAX 0x10");
    edit(text, "REPORT_2D_STEP 00:05:00", "REPORT_2D_STEP soon");
    edit(text, "GW_ET AUTO", "GW_ET AUTO\nINTEGRATOR CVODE");
    edit(text, "0  O1  0.7  1.0", "0  O1  0.7  big");
    edit(text, "1  2  WALL_DRAG  0.1", "1  2  WALL_DRAG");
    edit(text, "0  2  0.5", "2  2  0.5");
    edit(text, "INFIL_STEP 00:01:00", "INFIL_STEP -5");
    std::ofstream(inp) << text;
    v6First(inp, "number_fields/_six_message_case.v6");
    EXPECT_EQ(allErrors(rpt),
              (Lines{"ERROR 205: invalid keyword RK4" + at(text, "INTEGRATOR RK4"),
                     "ERROR 211: invalid number 0x10" + at(text, "COUPLING_POND_RELAX 0x10"),
                     "ERROR 213: invalid date/time soon" + at(text, "REPORT_2D_STEP soon"),
                     "ERROR 211: invalid number big" + at(text, "0  O1  0.7  big"),
                     "ERROR 203: too few items" + at(text, "1  2  WALL_DRAG"),
                     "ERROR 213: invalid date/time -5" + at(text, "INFIL_STEP -5")}))
        << slurp(rpt);
    EXPECT_NE(slurp(rpt).find("[2D_EDGE_CONVEYANCE] FROM_VERTEX and TO_VERTEX must differ" +
                              at(text, "2  2  0.5") + " of [2D_EDGE_CONVEYANCE]"),
              std::string::npos)
        << slurp(rpt);
    EXPECT_EQ(lenientOpen(inp), 0) << slurp(rpt);

    // Mesh rows: every bad row is listed, two in one section too, and the open fails even when
    // lenient. A word for INIT_DEPTH with a TAG after it is refused; alone it is the TAG. A refused
    // row keeps its slot but not its TAG, so a map row naming that TAG is refused too.
    text = slurp(deck);
    edit(text, "10.0  0.0 -10.0", "10.0  0.0");
    edit(text, "20.0 10.0 -10.0", "20.0 0x1p3 -10.0");
    edit(text, "0 1 2 0.03 0.5 pan", "0 1 2 0.03 deep pan");
    edit(text, "0 2 3 0.03 0.25", "0 2 3 0.03 wet");
    edit(text, "1 4 5 2 0.03 0.2 lot", "1 4 5 2");
    std::ofstream(inp) << text;
    v6First(inp, "number_fields/_six_message_case.v6");
    EXPECT_EQ(allErrors(rpt),
              (Lines{"ERROR 203: too few items" + at(text, "10.0  0.0\n"),
                     "ERROR 211: invalid number 0x1p3" + at(text, "20.0 0x1p3 -10.0"),
                     "ERROR 211: invalid number deep" + at(text, "0 1 2 0.03 deep pan"),
                     "ERROR 203: too few items" + at(text, "1 4 5 2\n"),
                     "ERROR 209: undefined object pan" + at(text, "pan  J1  0.5  2.0")}))
        << slurp(rpt);
    EXPECT_NE(lenientOpen(inp), 0);

    // A [2D_MESH_FILE]: every bad row, with the code and the mesh file and line in the text (owner
    // D-1, 2026-12-15, slice d); the report has no location for a row of another file.
    text = slurp(deck);
    text = text.substr(0, text.find("[2D_VERTICES]")) +
           "[2D_MESH_FILE]\nFILE _six_mesh2d_case.2dm\n\n[REPORT]\nINPUT NO\n";
    std::ofstream(inp) << text;
    std::ofstream("number_fields/_six_mesh2d_case.2dm")
        << "[2D_VERTICES]\n0 0 -10\n10 0 -10\nabc 10 -10\n0 10 -10\n"
           "[2D_TRIANGLES]\n0 1 2 0.03\n0 2 3 x\n"
           "[2D_VERTEX_NODE_MAP]\n0 J9 x 1.0\n";
    const Lines mesh_file_rows{
        "ERROR 211: invalid number abc in [2D_VERTICES] of _six_mesh2d_case.2dm line 4: X.",
        "ERROR 211: invalid number x in [2D_TRIANGLES] of _six_mesh2d_case.2dm line 8: MANNINGS_N.",
        "ERROR 211: invalid number x in [2D_VERTEX_NODE_MAP] of _six_mesh2d_case.2dm line 10: CD."};
    v6First(inp, "number_fields/_six_message_case.v6");
    EXPECT_EQ(allErrors(rpt), mesh_file_rows) << slurp(rpt);
    EXPECT_EQ(lenientOpen(inp), 0) << slurp(rpt);
    EXPECT_EQ(allErrors(rpt), mesh_file_rows) << slurp(rpt);
}

// A row of a file beside the .inp has no report location, so its error's text names the file and
// line after the section tag, before v6's own words (owner D-1, 2026-12-15, slice d).
TEST(NumberFields, FileRowErrorNamesTheFileAndLine) {
    using openswmm::input::file_row_error;
    EXPECT_EQ(file_row_error("  ERROR 211: invalid number abc in [2D_VERTICES] X.", "2D_VERTICES",
                             "m.2dm", 4),
              "  ERROR 211: invalid number abc in [2D_VERTICES] of m.2dm line 4: X.");
    EXPECT_EQ(file_row_error("  ERROR 211: invalid number abc in [REACTION_COEFFICIENTS]: kb.",
                             "REACTION_COEFFICIENTS", "m.rxn", 12),
              "  ERROR 211: invalid number abc in [REACTION_COEFFICIENTS] of m.rxn line 12: kb.");
    EXPECT_EQ(file_row_error("  ERROR 205: invalid keyword A in [S].", "S", "f", 1),
              "  ERROR 205: invalid keyword A in [S] of f line 1.");
    // A token that spells the tag is not the tag.
    EXPECT_EQ(file_row_error("  ERROR 211: invalid number [S] in [S] X.", "S", "f", 2),
              "  ERROR 211: invalid number [S] in [S] of f line 2: X.");
    // section_error's form, v6's text after a leading tag.
    EXPECT_EQ(file_row_error("[S] WALL_GEOMETRY must be YES or NO.", "S", "m.rxn", 5),
              "[S] of m.rxn line 5: WALL_GEOMETRY must be YES or NO.");
    // No tag: the section is named before the final period, or at the end.
    EXPECT_EQ(file_row_error("  ERROR 209: undefined object X.", "S", "m.rxn", 30),
              "  ERROR 209: undefined object X in [S] of m.rxn line 30.");
    EXPECT_EQ(file_row_error("no period", "S", "f", 3), "no period in [S] of f line 3");
}

// The node-LID sections (benchmarks #10 P9b slice b4): each token after a row's first in
// six_lidnode.inp becomes `abc`, and v6's first error must name it at the row's line with a
// legacy code. They listed a refused row as "Invalid [LID_NODES] row: <row>" with no code or line,
// read [LID_RICHARDS] and [LID_LAYER_TREATMENT] numbers with a stream (a word refused the whole
// row unnamed), and a name read after every section named the row's first token, not the one
// never defined. A treatment expression is free text after its R or C, as in [TREATMENT].
TEST(NumberFields, SixOnlyLidNodeReadersNameWords) {
    const auto skip = [](const std::string& section, const Lines&, std::size_t ti) {
        return section == "LID_LAYER_TREATMENT" && ti > 5; // the expression after R or C
    };
    const std::string deck = "number_fields/six_lidnode.inp";
    ASSERT_EQ(v6First(deck, "number_fields/_six_lidnode.v6"), "")
        << deck << ": run from tests/unit/engine/data";
    int mutants = 0;
    const Lines misses =
        sweepSixDeck(deck, {"LID_NODES", "LID_NODE_OUTLETS", "LID_LAYER_TREATMENT", "LID_RICHARDS"},
                     skip, mutants, true);
    EXPECT_EQ(mutants, 35);
    EXPECT_TRUE(misses.empty()) << sweepMisses(misses, mutants);

    const auto edit = [](std::string& text, const std::string& row, const std::string& with) {
        const auto at = text.find("\n" + row + "\n");
        ASSERT_NE(at, std::string::npos) << row;
        text.replace(at + 1, row.size(), with);
    };
    const auto at = [](const std::string& text, const std::string& row) {
        return " at line " + std::to_string(lineOf(text, row));
    };
    const auto lenientOpen = [](const std::string& inp) {
        SWMM_Engine e = swmm_engine_create();
        swmm_engine_set_lenient_open(e, 1);
        const int rc = swmm_engine_open(e, inp.c_str(), "number_fields/_six_lidnode_case.v6.rpt",
                                        "number_fields/_six_lidnode_case.v6.out", nullptr);
        swmm_engine_close(e);
        swmm_engine_destroy(e);
        return rc;
    };
    const std::string inp = "number_fields/_six_lidnode_case.inp";
    const std::string rpt = "number_fields/_six_lidnode_case.v6.rpt";

    // Every bad row is listed, two in one section too: a saturation out of range, a BOTTOM mode
    // word, a fractional layer, an expression that is not R or C and one that does not parse (its
    // removal's leading '+' reads), a cell count out of range, N at 1 and a hex number. The rows
    // are skipped, so a lenient open goes on.
    std::string text = slurp(deck);
    edit(text, "A Train 0", "A Train 120");
    edit(text, "B Train 0 BOTTOM SEALED", "B Train 0 BOTTOM LEAKY");
    edit(text, "V_BR 3 BOTTOM", "V_BR 2.5 BOTTOM");
    edit(text, "Train 2 REACTIVE 0 2 -", "Train 2 REACTIVE 0 2 X = 1");
    edit(text, "Train 3 REACTIVE 10 2 R = 0.1", "Train 3 REACTIVE +10 2 R = 0.1 +");
    edit(text, "Train OPTIONS 4 1e-7 1e-5 30", "Train OPTIONS 300 1e-7 1e-5 30");
    edit(text, "Train 2 .03 2 1.6 .5 .0001", "Train 2 .03 2 1 .5 .0001");
    edit(text, "Train 3 .03 2 1.6 .5 .0001", "Train 3 .03 0x2 1.6 .5 .0001");
    std::ofstream(inp) << text;
    v6First(inp, "number_fields/_six_lidnode_case.v6");
    EXPECT_EQ(
        allErrors(rpt),
        (Lines{"ERROR 211: invalid number 120" + at(text, "A Train 120"),
               "ERROR 205: invalid keyword LEAKY" + at(text, "B Train 0 BOTTOM LEAKY"),
               "ERROR 211: invalid number 2.5" + at(text, "V_BR 2.5 BOTTOM"),
               "ERROR 205: invalid keyword X" + at(text, "Train 2 REACTIVE 0 2 X = 1"),
               "ERROR 233: invalid math expression" + at(text, "Train 3 REACTIVE +10 2 R = 0.1 +"),
               "ERROR 211: invalid number 300" + at(text, "Train OPTIONS 300 1e-7 1e-5 30"),
               "ERROR 211: invalid number 1" + at(text, "Train 2 .03 2 1 .5 .0001"),
               "ERROR 211: invalid number 0x2" + at(text, "Train 3 .03 0x2 1.6 .5 .0001")}))
        << slurp(rpt);
    EXPECT_EQ(lenientOpen(inp), 0) << slurp(rpt);

    // A row cut short is ERROR 203 at its line; a row with more items than its section reads
    // keeps v6's text at its line.
    text = slurp(deck);
    edit(text, "A Train 0", "A Train 0 BOTTOM CURRENT X");
    edit(text, "B Train 0 BOTTOM SEALED", "B Train 0 BOTTOM");
    edit(text, "V_BR 3 BOTTOM", "V_BR 3 BOTTOM X");
    edit(text, "Train 2 REACTIVE 0 2 -", "Train 2 REACTIVE 0");
    edit(text, "Train OPTIONS 4 1e-7 1e-5 30", "Train OPTIONS 4 1e-7 1e-5 30 9");
    edit(text, "Train 2 .03 2 1.6 .5 .0001", "Train 2 .03 2 1.6 .5");
    edit(text, "Train 3 .03 2 1.6 .5 .0001", "Train 3 .03 2 1.6 .5 .0001 9");
    std::ofstream(inp) << text;
    v6First(inp, "number_fields/_six_lidnode_case.v6");
    EXPECT_EQ(allErrors(rpt),
              (Lines{"ERROR 203: too few items" + at(text, "B Train 0 BOTTOM"),
                     "ERROR 203: too few items" + at(text, "Train 2 REACTIVE 0"),
                     "ERROR 203: too few items" + at(text, "Train 2 .03 2 1.6 .5")}))
        << slurp(rpt);
    for (const std::string row : {"A Train 0 BOTTOM CURRENT X", "V_BR 3 BOTTOM X",
                                  "Train OPTIONS 4 1e-7 1e-5 30 9", "Train 3 .03 2 1.6 .5 .0001 9"})
        EXPECT_NE(slurp(rpt).find("too many items: " + row + at(text, row)), std::string::npos)
            << row << "\n"
            << slurp(rpt);

    // The LID sections above [STORAGE]: every row waits for the names read after it and is read
    // again after every section, and an error found then is still at the row's line. A REMOVAL
    // above 100 is ERROR 211 naming it, not the expression's 233.
    text = slurp(deck);
    {
        const auto from = text.find("[LID_NODES]\n"), to = text.find("[CONTROLS]\n");
        ASSERT_TRUE(from != std::string::npos && to != std::string::npos && from < to);
        const std::string block = text.substr(from, to - from);
        text.erase(from, to - from);
        text.insert(text.find("[STORAGE]\n"), block);
    }
    edit(text, "A Train 0", "A Train 0\nA Train 0");
    edit(text, "V_BR 3 BOTTOM", "V_BR 3 BOTTOM\nV_BR 3 BOTTOM");
    edit(text, "Train 3 REACTIVE 10 2 R = 0.1", "Train 3 REACTIVE 101 2 R = 0.1");
    edit(text, "Train 2 .03 2 1.6 .5 .0001", "Train 2 .03 abc 1.6 .5 .0001");
    std::ofstream(inp) << text;
    v6First(inp, "number_fields/_six_lidnode_case.v6");
    EXPECT_EQ(allErrors(rpt),
              (Lines{"ERROR 211: invalid number 101" + at(text, "Train 3 REACTIVE 101 2 R = 0.1"),
                     "ERROR 211: invalid number abc" + at(text, "Train 2 .03 abc 1.6 .5 .0001")}))
        << slurp(rpt);
    for (const std::string& want :
         {"duplicate assignment: A at line " + std::to_string(lineOf(text, "A Train 0") + 1),
          "duplicate LID outlet anchor: V_BR at line " +
              std::to_string(lineOf(text, "V_BR 3 BOTTOM") + 1)})
        EXPECT_NE(slurp(rpt).find(want), std::string::npos) << want << "\n" << slurp(rpt);

    // A quoted control name with a space is one token in every node-LID section, and a treatment
    // expression still starts after DECAY (its tokens joined as [TREATMENT] joins them).
    text = slurp(deck);
    for (auto at = text.find("Train"); at != std::string::npos; at = text.find("Train", at + 12))
        text.replace(at, 5, "\"Train Long\"");
    std::ofstream(inp) << text;
    EXPECT_EQ(v6First(inp, "number_fields/_six_lidnode_case.v6"), "") << slurp(rpt);

    // A name never defined is ERROR 209 naming it, the control or pollutant after a row's first
    // token too, at its row; a duplicate keeps v6's text at its row.
    text = slurp(deck);
    edit(text, "B Train 0 BOTTOM SEALED", "B Nope 0 BOTTOM SEALED");
    edit(text, "V_BR 3 BOTTOM", "V_XX 3 BOTTOM");
    edit(text, "Train 3 REACTIVE 10 2 R = 0.1", "Train 3 SILT 10 2 R = 0.1");
    edit(text, "Train 3 .03 2 1.6 .5 .0001",
         "Train 3 .03 2 1.6 .5 .0001\nTrain 3 .03 2 1.6 .5 .0001");
    std::ofstream(inp) << text;
    v6First(inp, "number_fields/_six_lidnode_case.v6");
    const Lines errors = allErrors(rpt);
    for (const auto& want :
         {"ERROR 209: undefined object Nope" + at(text, "B Nope 0 BOTTOM SEALED"),
          "ERROR 209: undefined object V_XX" + at(text, "V_XX 3 BOTTOM"),
          "ERROR 209: undefined object SILT" + at(text, "Train 3 SILT 10 2 R = 0.1")})
        EXPECT_NE(std::find(errors.begin(), errors.end(), want), errors.end()) << want << "\n"
                                                                               << slurp(rpt);
    EXPECT_NE(slurp(rpt).find("[LID_RICHARDS] duplicate material for layer 3 of Train at line " +
                              std::to_string(lineOf(text, "Train 3 .03 2 1.6 .5 .0001") + 1)),
              std::string::npos)
        << slurp(rpt);
}

// The names 6.0-only rows give that were looked up only when the run started (a land use, species,
// tag, cell, triangle, node, series or snowpack), or at the open without a line, are each ERROR
// 209 naming the name at the row's line when the model opens, every bad row listed (benchmarks #10
// P9b c-names). The run failed on the first, with no code or line, and only after the open.
TEST(NumberFields, SixOnlyNamesAreCheckedAtOpen) {
    const std::set<std::string> names = {"LU1",
                                         "LU2",
                                         "TSS",
                                         "pan",
                                         "lot",
                                         "O1",
                                         "J1",
                                         "SP",
                                         "SP2",
                                         "Soil",
                                         "Field",
                                         "A",
                                         "B",
                                         "GWFLOW",
                                         "GWHEAD",
                                         "GWCONC",
                                         "__TEMPERATURE__"};
    const auto skip = [&](const std::string&, const Lines& tok, std::size_t ti) {
        return names.count(tok[ti]) == 0;
    };
    const std::pair<const char*, std::set<std::string>> decks[] = {
        {"number_fields/six_quality2d.inp",
         {"2D_COVERAGES", "2D_LOADINGS", "2D_CURB_LENGTH", "2D_VERTEX_NODE_MAP"}},
        {"number_fields/six_mesh2d.inp",
         {"2D_VERTEX_NODE_MAP", "2D_TRIANGLE_NODE_MAP", "2D_INITIAL_QUALITY",
          "2D_INITIAL_BED_QUALITY", "2D_BOUNDARY_QUALITY"}},
        {"number_fields/six_snow2d.inp", {"2D_SNOW_DEFAULTS", "2D_SNOW"}},
        {"number_fields/six_gw2d.inp",
         {"2D_AQUIFER_BOUNDARIES", "GW_TRANSPORT_PARAMS", "GW_INITIAL_QUALITY",
          "GW_BOUNDARY_QUALITY", "GW_SORPTION", "GW_SOURCES"}}};
    int mutants = 0;
    Lines misses;
    for (const auto& [deck, sections] : decks) {
        ASSERT_EQ(v6First(deck, "number_fields/_six_names.v6"), "")
            << deck << ": run from tests/unit/engine/data";
        for (auto& m : sweepSixDeck(deck, sections, skip, mutants, true))
            misses.push_back(std::string(deck) + " " + m);
    }
    EXPECT_GE(mutants, 60);
    EXPECT_TRUE(misses.empty()) << sweepMisses(misses, mutants);

    const auto edit = [](std::string& text, const std::string& row, const std::string& with) {
        const auto at = text.find("\n" + row + "\n");
        ASSERT_NE(at, std::string::npos) << row;
        text.replace(at + 1, row.size(), with);
    };
    const auto at = [](const std::string& text, const std::string& row) {
        return " at line " + std::to_string(lineOf(text, row));
    };
    const auto undefined = [&](const std::string& name, const std::string& text,
                               const std::string& row) {
        return "ERROR 209: undefined object " + name + at(text, row);
    };
    const auto lenientOpen = [](const std::string& inp) {
        SWMM_Engine e = swmm_engine_create();
        swmm_engine_set_lenient_open(e, 1);
        const int rc = swmm_engine_open(e, inp.c_str(), "number_fields/_six_names_case.v6.rpt",
                                        "number_fields/_six_names_case.v6.out", nullptr);
        swmm_engine_close(e);
        swmm_engine_destroy(e);
        return rc;
    };
    const std::string inp = "number_fields/_six_names_case.inp";
    const std::string rpt = "number_fields/_six_names_case.v6.rpt";

    // Every bad row is listed, two in one section too, a row's first name only; a CELL beyond the
    // mesh is a name, and a [2D_LOADINGS] or [2D_CURB_LENGTH] TAG that matches no cell (accepted
    // before) too. The rows are kept, so a lenient open goes on.
    std::string text = slurp("number_fields/six_quality2d.inp");
    edit(text, "0 O1 0.7 1.0", "0 O9 0.7 1.0");
    edit(text, "*          LU1  60  LU2  25", "*          LU8  60  LU9  25");
    edit(text, "TAG pan    LU1  70  LU2  30", "TAG pond   LU1  70  LU2  30");
    edit(text, "CELL 2     LU1  10  LU2  90", "CELL 9     LU1  10  LU2  90");
    edit(text, "CELL 1  TSS  3", "CELL 1  TSX  3\nTAG pond  TSS  4\nCELL 6  TSS  5");
    edit(text, "TAG pan    40", "TAG pond   40");
    edit(text, "CELL 2     45", "CELL 5     45");
    std::ofstream(inp) << text;
    v6First(inp, "number_fields/_six_names_case.v6");
    EXPECT_EQ(
        allErrors(rpt),
        (Lines{undefined("O9", text, "0 O9 0.7 1.0"),
               undefined("LU8", text, "*          LU8  60  LU9  25"),
               undefined("pond", text, "TAG pond   LU1  70  LU2  30"),
               undefined("9", text, "CELL 9     LU1  10  LU2  90"),
               undefined("TSX", text, "CELL 1  TSX  3"),
               undefined("pond", text, "TAG pond  TSS  4"), undefined("6", text, "CELL 6  TSS  5"),
               undefined("pond", text, "TAG pond   40"), undefined("5", text, "CELL 5     45")}))
        << slurp(rpt);
    EXPECT_EQ(lenientOpen(inp), 0) << slurp(rpt);
    // No land use: initialize() refuses the coverages for that, not for a name.
    std::string none = text;
    for (const std::string row : {"LU1  0  0  0", "LU2  0  0  0", "LU1  TSS  POW  100  2  1  AREA",
                                  "LU2  TSS  POW  50  1  1  CURB", "LU1  TSS  EXP  0.1  1.0  0  0",
                                  "LU2  TSS  EXP  0.1  1.0  0  0"})
        edit(none, row, ";" + row);
    std::ofstream(inp) << none;
    v6First(inp, "number_fields/_six_names_case.v6");
    EXPECT_EQ(allErrors(rpt).size(), 1u) << slurp(rpt); // the node map's O9
    // No triangle: the run reads no row of the mesh, and the open passes them.
    none = text;
    edit(none, "0 1 2 0.03 0.5 pan", ";0 1 2 0.03 0.5 pan");
    edit(none, "0 2 3 0.03 0.5 pan", ";0 2 3 0.03 0.5 pan");
    std::ofstream(inp) << none;
    EXPECT_EQ(v6FirstRowError(inp, "number_fields/_six_names_case.v6"), "") << slurp(rpt);
    // Water age is carried, but it does not build up.
    std::string age = slurp("number_fields/six_quality2d.inp");
    edit(age, "ALLOW_PONDING        NO", "ALLOW_PONDING        NO\nWATER_AGE            YES");
    edit(age, "*  TSS  12.5", "*  __WATER_AGE__  12.5");
    std::ofstream(inp) << age;
    v6First(inp, "number_fields/_six_names_case.v6");
    EXPECT_EQ(allErrors(rpt), Lines{undefined("__WATER_AGE__", age, "*  __WATER_AGE__  12.5")})
        << slurp(rpt);

    // The initial, bed and boundary quality rows and the node maps of the mesh deck: a species
    // that is not carried, a temperature bed row, a TAG, a CELL, a TRI off the mesh and a node.
    text = slurp("number_fields/six_mesh2d.inp");
    edit(text, "A  J1", "A  J9");
    edit(text, "2    J1  *  1.5", "2    J8  *  1.5");
    edit(text, "*         TSS  1.5", "*         TSX  1.5");
    edit(text, "CELL 2    TSS  2.0", "CELL 7    TSS  2.0");
    edit(text, "TAG pan   TSS  0.5", "TAG pond  TSS  0.5");
    edit(text, "*         TSS  1.0", "*         __TEMPERATURE__  1.0");
    edit(text, "CELL 1    TSS  3.0", "CELL 8    TSS  3.0");
    edit(text, "TAG lot   TSS  0.5", "TAG pond  TSS  0.6");
    edit(text, "1  0  TSS  1.0", "7  0  TSS  1.0");
    std::ofstream(inp) << text;
    v6First(inp, "number_fields/_six_names_case.v6");
    EXPECT_EQ(allErrors(rpt),
              (Lines{undefined("J9", text, "A  J9"), undefined("J8", text, "2    J8  *  1.5"),
                     undefined("TSX", text, "*         TSX  1.5"),
                     undefined("7", text, "CELL 7    TSS  2.0"),
                     undefined("pond", text, "TAG pond  TSS  0.5"),
                     undefined("__TEMPERATURE__", text, "*         __TEMPERATURE__  1.0"),
                     undefined("8", text, "CELL 8    TSS  3.0"),
                     undefined("pond", text, "TAG pond  TSS  0.6"),
                     undefined("7", text, "7  0  TSS  1.0")}))
        << slurp(rpt);
    EXPECT_EQ(lenientOpen(inp), 0) << slurp(rpt);
    // Under IGNORE_2D the run reads none of these rows; with no carried species it refuses the
    // quality rows for that, not for a name. Either way the open passes them, as before.
    std::string off = text;
    edit(off, "ALLOW_PONDING        NO", "ALLOW_PONDING        NO\nIGNORE_2D            YES");
    std::ofstream(inp) << off;
    EXPECT_EQ(v6FirstRowError(inp, "number_fields/_six_names_case.v6"), "") << slurp(rpt);
    off = text;
    edit(off, "ALLOW_PONDING        NO", "ALLOW_PONDING        NO\nIGNORE_QUALITY       YES");
    std::ofstream(inp) << off;
    v6First(inp, "number_fields/_six_names_case.v6");
    EXPECT_EQ(allErrors(rpt),
              (Lines{undefined("J9", off, "A  J9"), undefined("J8", off, "2    J8  *  1.5")}))
        << slurp(rpt);
    // A carried temperature row: initial quality takes it, bed quality does not.
    std::string heat = slurp("number_fields/six_mesh2d.inp");
    edit(heat, "ALLOW_PONDING        NO", "ALLOW_PONDING        NO\nHEAT_TRANSPORT       YES");
    edit(heat, "TRANSPORT_TEMPERATURE NO", "TRANSPORT_TEMPERATURE YES");
    edit(heat, "*         TSS  1.5", "*         __TEMPERATURE__  1.5");
    edit(heat, "*         TSS  1.0", "*         __TEMPERATURE__  1.0");
    std::ofstream(inp) << heat;
    v6First(inp, "number_fields/_six_names_case.v6");
    EXPECT_EQ(allErrors(rpt),
              Lines{undefined("__TEMPERATURE__", heat, "*         __TEMPERATURE__  1.0")})
        << slurp(rpt);
    // Rows read from a [2D_MESH_FILE], the forms above: checked at the open too, each error
    // naming the file and line (owner D-1, 2026-12-15, slice d), the report no location.
    text = slurp("number_fields/six_mesh2d.inp");
    text = text.substr(0, text.find("[2D_VERTICES]")) +
           "[2D_MESH_FILE]\nFILE _six_names_case.2dm\n\n[REPORT]\nINPUT NO\n";
    std::ofstream(inp) << text;
    std::ofstream("number_fields/_six_names_case.2dm")
        << "[2D_VERTICES]\n0 0 -10\n10 0 -10\n10 10 -10\n0 10 -10\n"
           "[2D_TRIANGLES]\n0 1 2 0.03\n0 2 3 0.03\n"
           "[2D_VERTEX_NODE_MAP]\n0 J9 0.7 1.0\n"
           "[2D_TRIANGLE_NODE_MAP]\n1 J8 * 1.5\n"
           "[2D_INITIAL_QUALITY]\n* TSX 1.5\nCELL 7 TSS 2.0\nTAG FAR TSS 1.0\n"
           "[2D_INITIAL_BED_QUALITY]\n* __TEMPERATURE__ 1.0\nCELL 8 TSS 3.0\nTAG FAR TSS 0.6\n"
           "[2D_BOUNDARY_QUALITY]\n7 0 TSS 1.0\n1 0 TSY 1.0\n";
    const auto in_mesh_file = [](const std::string& name, const std::string& section, int line,
                                 const std::string& what) {
        return "ERROR 209: undefined object " + name + " in [" + section +
               "] of _six_names_case.2dm line " + std::to_string(line) + ": " + what + ".";
    };
    const std::string carried = "species (a carried pollutant or reactions-component species, "
                                "or __WATER_AGE__ / __TEMPERATURE__ with that option on)";
    const Lines from_mesh_file{
        in_mesh_file("J9", "2D_VERTEX_NODE_MAP", 10, "node"),
        in_mesh_file("J8", "2D_TRIANGLE_NODE_MAP", 12, "node"),
        in_mesh_file("TSX", "2D_INITIAL_QUALITY", 14, carried),
        in_mesh_file("7", "2D_INITIAL_QUALITY", 15, "CELL (beyond the mesh, 2 triangles)"),
        in_mesh_file("FAR", "2D_INITIAL_QUALITY", 16, "TAG (matches no triangle)"),
        in_mesh_file("__TEMPERATURE__", "2D_INITIAL_BED_QUALITY", 18,
                     "bed species (a carried pollutant or __WATER_AGE__, not __TEMPERATURE__)"),
        in_mesh_file("8", "2D_INITIAL_BED_QUALITY", 19, "CELL (beyond the mesh, 2 cells)"),
        in_mesh_file("FAR", "2D_INITIAL_BED_QUALITY", 20, "TAG (matches no mesh cell)"),
        in_mesh_file("7", "2D_BOUNDARY_QUALITY", 22, "TRI (off the mesh, 2 triangles)"),
        in_mesh_file("TSY", "2D_BOUNDARY_QUALITY", 23, carried)};
    v6First(inp, "number_fields/_six_names_case.v6");
    EXPECT_EQ(allErrors(rpt), from_mesh_file) << slurp(rpt);
    EXPECT_EQ(slurp(rpt).find(" at line "), std::string::npos) << slurp(rpt);
    EXPECT_EQ(lenientOpen(inp), 0) << slurp(rpt);
    EXPECT_EQ(allErrors(rpt), from_mesh_file) << slurp(rpt);

    // The groundwater and snow rows, two in one section too; a GW row's first name only.
    text = slurp("number_fields/six_gw2d.inp");
    edit(text, "CELL 1 EDGE 2 FLOW SERIES GWFLOW", "CELL 1 EDGE 2 FLOW SERIES GWFLOX");
    edit(text, "TAG Soil   A       1.5 0", "TAG Sand   C       1.5 0");
    edit(text, "CELL 2     B       0.5 0", "CELL 9     B       0.5 0");
    edit(text, "1 2 TSS TS GWCONC", "1 2 TSS TS GWCONX");
    std::ofstream(inp) << text;
    v6First(inp, "number_fields/_six_names_case.v6");
    EXPECT_EQ(allErrors(rpt), (Lines{undefined("GWFLOX", text, "CELL 1 EDGE 2 FLOW SERIES GWFLOX"),
                                     undefined("GWCONX", text, "1 2 TSS TS GWCONX"),
                                     undefined("Sand", text, "TAG Sand   C       1.5 0"),
                                     undefined("9", text, "CELL 9     B       0.5 0")}))
        << slurp(rpt);
    EXPECT_EQ(lenientOpen(inp), 0) << slurp(rpt);
    text = slurp("number_fields/six_snow2d.inp");
    edit(text, "* SNOWPACK SP QG 20", "* SNOWPACK SP9 QG 20");
    edit(text, "CELL 2 SNOWPACK SP2 FC 0.2 F 0.8 QG 10 AEP 0.2 SLOPE 5 ASPECT 90",
         "CELL 2 SNOWPACK SP8 FC 0.2 F 0.8 QG 10 AEP 0.2 SLOPE 5 ASPECT 90");
    std::ofstream(inp) << text;
    v6First(inp, "number_fields/_six_names_case.v6");
    EXPECT_EQ(
        allErrors(rpt),
        (Lines{undefined("SP9", text, "* SNOWPACK SP9 QG 20"),
               undefined("SP8", text,
                         "CELL 2 SNOWPACK SP8 FC 0.2 F 0.8 QG 10 AEP 0.2 SLOPE 5 ASPECT 90")}))
        << slurp(rpt);
}

// Rows of the 6.0-only sections the sweep cannot make: short rows, keywords, names, negatives, a
// section above the one that declares its names, a refused row whose name a conduit uses, and the
// number spellings P0 settled (a leading '+' reads, hex does not).
TEST(NumberFields, SixOnlyRowErrorsAreNamed) {
    const char* const kDecay = "UH1        SHORT     0.15  0.010  0.070  10.0  0.055     0.0      "
                               "SNOW  0.0    2.0";
    const char* const kVj = "VJ1     13.0  5.0";
    const char* const kIj = "IJ1     10.5  0.5       IN_A   J3           2        2.5    0     0 "
                            "      0       ON_SAG";
    const char* const kFrost = "S1          0.15       1.5           2.4e6         0.30          "
                               "8.0       3.0        5.0       13        0.2               300";
    const char* const kQuality = "NODE     J1       TSS          5.0";
    const char* const kFlag = "NODE          J1          Active    YES";
    struct Case {
        const char* row;
        std::string with;
        std::string error; // the first error's start, then the token it names ("" = opens clean)
        std::string token;
    };
    const Case cases[] = {
        {kDecay, "UH1  SHORT  0.15  0.010  0.070  10.0  0.055", "ERROR 203", ""},
        {kDecay, "UH9  SHORT  0.15  0.010  0.070  10.0  0.055  0.0", "ERROR 209", "UH9"},
        {kDecay, "UH1  BRIEF  0.15  0.010  0.070  10.0  0.055  0.0", "ERROR 205", "BRIEF"},
        {kDecay, "UH1  SHORT  0.15  -0.010  0.070  10.0  0.055  0.0", "ERROR 211", "-0.010"},
        {kDecay, "UH1  SHORT  0.15  0.010  0.070  10.0  0.055  0.0  SNOW  0.0", "ERROR 203", ""},
        {kDecay, "UH1  SHORT  0.15  0.010  0.070  10.0  0.055  0.0  RAIN  0.0  2.0", "ERROR 205",
         "RAIN"},
        {kDecay, "UH1  SHORT  0.15  0.010  0.070  10.0  0.055  0.0  SNOW  0.0  -2.0", "ERROR 211",
         "-2.0"},
        {kDecay, "UH1  SHORT  0.15  0.010  0.070  10.0  0.055  0.0  NOSNOW  0.0  2.0", "", ""},
        {kVj, "VJ1  13.0  5.0  extra", "ERROR", "VJ1"},
        {kIj, "IJ1  10.5  0.5  IN_A", "ERROR 203", ""},
        {kIj, "IJ1  10.5  0.5  IN_X  J3  2  2.5  0  0  0  ON_SAG", "ERROR 625", "IN_X"},
        {kFrost, "S1  1abc  1.5  2.4e6  0.30  8.0  3.0  5.0  13  0.2  300", "ERROR 211", "1abc"},
        {kQuality, "NODE  J1  TSS  +5.0", "", ""},
        {kQuality, "NODE  J1  TSS  0x10", "[INITIAL_QUALITY] bad value", "0x10"},
        {kQuality, "NODE  J9  TSS  5.0", "[INITIAL_QUALITY] unknown node", "J9"},
        {kFlag, "NODE  J1  Active", "ERROR 203", ""},
        {kFlag, "NODE  J1  Active  maybe", "ERROR 205", "maybe"},
        {kFlag, "NODE  J1  Active  ON", "", ""},
        {"QUALITY_STEP         10", "QUALITY_STEP  0:00:10", "", ""},
        {"QUALITY_STEP         10", "QUALITY_STEP  -1:10", "ERROR 213", "-1:10"},
        {"FV_CFL               0.5", "FV_CFL  0x1", "ERROR 211", "0x1"},
        {"FV_CFL               0.5", "FV_CFL  +0.5", "", ""},
        {"FV_BACKEND           AUTO", "FV_BACKEND  GPU", "ERROR 205", "GPU"}};
    const std::string inp = "number_fields/_six_case.inp";
    for (const auto& c : cases) {
        writeExtrasDeck(inp, c.row, c.with, "number_fields/six.inp");
        const std::string text = slurp(inp);
        ASSERT_NE(text.find(c.with), std::string::npos) << "run from tests/unit/engine/data";
        const std::string first = v6FirstRowError(inp, "number_fields/_six_case.v6");
        if (c.error.empty()) {
            EXPECT_EQ(first, "") << c.with;
            continue;
        }
        EXPECT_EQ(first.rfind(c.error, 0), 0u) << c.with << "\n  " << first;
        EXPECT_NE(first.find(c.token), std::string::npos) << c.with << "\n  " << first;
        EXPECT_NE(first.find(" at line " + std::to_string(lineOf(text, c.with)) + " "),
                  std::string::npos)
            << c.with << "\n  " << first;
    }

    // A refused [VIRTUAL_JUNCTIONS] or [INLET_JUNCTIONS] row still defines its junction: the
    // conduits naming it are not ERROR 209 as well.
    const std::pair<const char*, const char*> refused[] = {
        {kVj, "VJ1  abc  5.0"}, {kIj, "IJ1  abc  0.5  IN_A  J3  2  2.5  0  0  0  ON_SAG"}};
    for (const auto& [row, with] : refused) {
        writeExtrasDeck(inp, row, with, "number_fields/six.inp");
        v6First(inp, "number_fields/_six_case.v6");
        EXPECT_EQ(allErrors("number_fields/_six_case.v6.rpt"),
                  Lines{"ERROR 211: invalid number abc at line " +
                        std::to_string(lineOf(slurp(inp), with))})
            << with;
    }

    // [RDII_DECAY] above [HYDROGRAPHS] is read after it, so its unit hydrograph is declared.
    std::string moved = slurp("number_fields/six.inp");
    const auto from = moved.find("[RDII_DECAY]");
    const auto to = moved.find("\n[", from + 1) + 1;
    const std::string block = moved.substr(from, to - from);
    moved.erase(from, to - from);
    moved.insert(moved.find("[HYDROGRAPHS]"), block);
    std::ofstream(inp) << moved;
    ASSERT_LT(moved.find("[RDII_DECAY]"), moved.find("[HYDROGRAPHS]"));
    EXPECT_EQ(v6FirstRowError(inp, "number_fields/_six_case.v6"), "");
}

// Every v6-only yes/no key reads YES, TRUE, ON and 1 as yes and NO, FALSE, OFF and 0 as no. Each
// key read its own subset (ANDERSON_ACCEL and IGNORE_2D read ON as no, FV_LTS any word as yes).
TEST(NumberFields, SixOnlyFlagsReadEveryYesNoSpelling) {
    const std::pair<const char*, const char*> keys[] = {
        {"WATER_AGE", "WATER_AGE            NO"},
        {"IGNORE_2D", "IGNORE_2D            YES"},
        {"FV_PRESSURIZED_IMPLICIT", "FV_PRESSURIZED_IMPLICIT NO"},
        {"FV_COMPACTION", "FV_COMPACTION        YES"},
        {"FV_LTS", "FV_LTS               YES"},
        {"FV_NODE_FEEDBACK_DT", "FV_NODE_FEEDBACK_DT  NO"},
        {"FV_LTS_CROWN_TIER", "FV_LTS_CROWN_TIER    YES"},
        {"ANDERSON_ACCEL", "ANDERSON_ACCEL       NO"},
        {"RECORD_MODULATED_CONTROLS", "RECORD_MODULATED_CONTROLS NO"}};
    const std::pair<const char*, bool> spellings[] = {
        {"YES", true}, {"true", true},   {"On", true},   {"1", true},
        {"NO", false}, {"false", false}, {"off", false}, {"0", false}};
    const std::string inp = "number_fields/_six_flag.inp";
    for (const auto& [key, row] : keys)
        for (const auto& [spelling, yes] : spellings) {
            const std::string with = std::string(key) + "  " + spelling;
            writeExtrasDeck(inp, row, with, "number_fields/six.inp");
            ASSERT_NE(slurp(inp).find(with), std::string::npos)
                << "run from tests/unit/engine/data";
            SWMM_Engine e = swmm_engine_create();
            EXPECT_EQ(swmm_engine_open(e, inp.c_str(), "number_fields/_six_flag.rpt",
                                       "number_fields/_six_flag.out", nullptr),
                      0)
                << with;
            char buf[16] = {};
            ASSERT_EQ(swmm_options_get(e, key, buf, sizeof buf), SWMM_OK) << with;
            EXPECT_EQ(std::string(buf), yes ? "YES" : "NO") << with;
            swmm_engine_destroy(e);
        }
}

namespace {

/**
 * The token skip of a reactions sweep: a name the file declares (a species, coefficient, term or
 * pattern), a species' units (looked up only where a unit is read) and an expression, free text
 * after its species, compiled after every row is read.
 */
bool reactionTokenSkipped(const std::string& section, const Lines& tok, std::size_t ti) {
    if (section == "REACTION_SPECIES")
        return ti == 1 || ti == 2;
    if (section == "REACTION_COEFFICIENTS")
        return ti == 1;
    if (section == "REACTION_TERMS")
        return true;
    if (section == "REACTION_PATTERNS")
        return ti == 0;
    const auto form = std::find_if(tok.begin(), tok.end(), [](const std::string& t) {
        const std::string u = openswmm::input::Tokenizer::to_upper(t);
        return u == "RATE" || u == "EQUIL" || u == "FORMULA";
    });
    if (form == tok.end())
        return false;
    // [REACTION_SUBSURFACE] reads the species before the form, the others after it.
    const auto f = static_cast<std::size_t>(form - tok.begin());
    return ti > f + (section == "REACTION_SUBSURFACE" ? 0 : 1);
}

/**
 * Sweep the rows of the component file number_fields/<@p file> that @p deck names: each token
 * becomes `abc` in turn, and v6's first error must carry a legacy code, name the token, and name
 * the mutant file and the row's line after the section tag (owner D-1). @p skip as in
 * sweepSixDeck. A miss is kept as number_fields/_mismatch_<file stem>_L<line>_T<token>.<ext>.
 * @return The misses, one line each; @p mutants counts the mutants made.
 */
template <class Skip>
Lines sweepComponentFile(const std::string& deck, const std::string& file, Skip skip,
                         int& mutants) {
    const fs::path path(file);
    const std::string stem = path.stem().string();
    const std::string ext = path.extension().string();
    for (const auto& f : fs::directory_iterator("number_fields"))
        if (f.path().filename().string().rfind("_mismatch_" + stem + "_", 0) == 0)
            fs::remove(f.path());
    const std::string mutant_file = "_" + stem + "_mutant" + ext;
    const std::string mutant = "number_fields/_" + stem + "_mutant";
    std::string inp = slurp(deck);
    const auto named = inp.find("config=\"" + file + "\"");
    if (named == std::string::npos)
        return {deck + " does not name " + file};
    inp.replace(named + 8, file.size(), mutant_file);
    std::ofstream(mutant + ".inp") << inp;
    const Lines lines = readLines("number_fields/" + file);
    std::string section;
    Lines misses;
    for (std::size_t li = 0; li < lines.size(); ++li) {
        const std::string s(openswmm::input::Tokenizer::trim(lines[li]));
        if (!s.empty() && s.front() == '[') {
            section = openswmm::input::Tokenizer::to_upper(s.substr(1, s.find(']') - 1));
            continue;
        }
        if (s.empty() || s.front() == ';')
            continue;
        std::istringstream row(s.substr(0, s.find(';')));
        Lines tok{std::istream_iterator<std::string>(row), std::istream_iterator<std::string>()};
        for (std::size_t ti = 0; ti < tok.size(); ++ti) {
            if (skip(section, tok, ti))
                continue;
            Lines mut = tok;
            mut[ti] = "abc";
            Lines text = lines;
            text[li].clear();
            for (const auto& t : mut)
                text[li] += t + "  ";
            std::ofstream out("number_fields/" + mutant_file);
            for (const auto& l : text)
                out << l << "\n";
            out.close();
            ++mutants;
            const std::string first = v6FirstRowError(mutant + ".inp", mutant + ".v6");
            const std::string at = " of " + mutant_file + " line " + std::to_string(li + 1);
            if (first.rfind("ERROR 2", 0) != 0 || first.find("abc") == std::string::npos ||
                (first.find(at + ":") == std::string::npos &&
                 first.find(at + ".") == std::string::npos)) {
                fs::copy_file("number_fields/" + mutant_file,
                              "number_fields/_mismatch_" + stem + "_L" + std::to_string(li + 1) +
                                  "_T" + std::to_string(ti) + ext,
                              fs::copy_options::overwrite_existing);
                misses.push_back("[" + section + "] line " + std::to_string(li + 1) + " token " +
                                 std::to_string(ti) + " (" + tok[ti] + "): " + first);
            }
        }
    }
    return misses;
}

} // namespace

// The reactions file (benchmarks #10 P9b slice d2): each token of number_fields/six_reaction.rxn
// becomes `abc`, and v6's first error must carry legacy's code, name it, and name the file and
// line in its text (owner D-1). The same sections embedded in the .inp are reported at their .inp
// row. They had one message per row with no code; a bad option word, a lone key and a hex number
// were each read their own way. A [REACTION_SUBSURFACE] TAG or CELL and a MASSFLUX species' units,
// which only initialize read, are checked at open.
TEST(NumberFields, SixOnlyReactionReadersNameWords) {
    const std::string deck = "number_fields/six_reaction.inp";
    ASSERT_EQ(v6First(deck, "number_fields/_six_reaction.v6"), "")
        << deck << ": run from tests/unit/engine/data";
    const std::string rxn = slurp("number_fields/six_reaction.rxn");
    const std::set<std::string> sections = {
        "REACTION_OPTIONS",  "REACTION_SPECIES",       "REACTION_COEFFICIENTS",
        "REACTION_TERMS",    "REACTION_PIPES",         "REACTION_TANKS",
        "REACTION_WALLS",    "REACTION_QUALITY",       "REACTION_RAINFALL",
        "REACTION_PATTERNS", "REACTION_SOURCES",       "REACTION_PARAMETERS",
        "REACTION_REPORT",   "REACTION_SUBCATCHMENTS", "REACTION_BUILDUP",
        "REACTION_LIDS",     "REACTION_SUBSURFACE",    "REACTION_PARTICLES"};
    int mutants = 0;
    Lines misses = sweepComponentFile(deck, "six_reaction.rxn", reactionTokenSkipped, mutants);
    EXPECT_GE(mutants, 90);
    EXPECT_TRUE(misses.empty()) << sweepMisses(misses, mutants);

    // The same rows embedded in the .inp.
    std::string text = slurp(deck);
    const std::string embedded = "number_fields/_six_reaction_embedded.inp";
    const std::string embedded_head =
        text.substr(0, text.find("[PROCESS_COMPONENTS]")) + "[REPORT]\nINPUT NO\n\n";
    std::ofstream(embedded) << embedded_head + rxn;
    ASSERT_EQ(v6First(embedded, "number_fields/_six_reaction.v6"), "");
    mutants = 0;
    misses = sweepSixDeck(embedded, sections, reactionTokenSkipped, mutants, true, 0);
    EXPECT_GE(mutants, 90);
    EXPECT_TRUE(misses.empty()) << sweepMisses(misses, mutants);

    // The groundwater deck's reactions rows: a subsurface TAG is now looked up at open.
    mutants = 0;
    misses = sweepSixDeck("number_fields/six_gw2d.inp",
                          {"REACTION_OPTIONS", "REACTION_SPECIES", "REACTION_SUBSURFACE"},
                          reactionTokenSkipped, mutants, true, 0);
    EXPECT_GE(mutants, 25);
    EXPECT_TRUE(misses.empty()) << sweepMisses(misses, mutants);

    const auto edit = [](std::string& text, const std::string& row, const std::string& with) {
        const auto at = text.find("\n" + row + "\n");
        ASSERT_NE(at, std::string::npos) << row;
        text.replace(at + 1, row.size(), with);
    };
    const auto at = [](const std::string& text, const std::string& row) {
        return " at line " + std::to_string(lineOf(text, row));
    };
    const auto lenientOpen = [](const std::string& inp) {
        SWMM_Engine e = swmm_engine_create();
        swmm_engine_set_lenient_open(e, 1);
        const int rc = swmm_engine_open(e, inp.c_str(), "number_fields/_six_reaction_case.v6.rpt",
                                        "number_fields/_six_reaction_case.v6.out", nullptr);
        swmm_engine_close(e);
        swmm_engine_destroy(e);
        return rc;
    };
    const std::string inp = "number_fields/_six_reaction_case.inp";
    const std::string rpt = "number_fields/_six_reaction_case.v6.rpt";
    const std::string file = "_six_reaction_case.rxn";
    // Each error of the report up to its file line: v6's words after it are cut.
    const auto fileRows = [&]() {
        Lines out;
        for (const auto& e : allErrors(rpt)) {
            const auto of = e.find(" of " + file + " line ");
            out.push_back(
                of == std::string::npos
                    ? e
                    : e.substr(0, e.find_first_not_of("0123456789", of + file.size() + 10)));
        }
        return out;
    };
    const auto row = [&](const std::string& head, const std::string& section,
                         const std::string& text, const std::string& line) {
        return head + " in [" + section + "] of " + file + " line " +
               std::to_string(lineOf(text, line));
    };
    text = slurp(deck);
    edit(text, "org.hydrocouple.openswmm.reactions config=\"six_reaction.rxn\"",
         "org.hydrocouple.openswmm.reactions config=\"" + file + "\"");
    const std::string with_file = text;
    std::ofstream(inp) << with_file;

    // Every bad row of the file, in file order though [REACTION_WALLS] is read after the rows
    // below it: an option word, a lone key (read as no value before), hex, the first of a row's
    // two bad tokens, and one error for a row of two bad pattern factors. v6's own text keeps the
    // file and line.
    std::string rx = rxn;
    edit(rx, "SOLVER RK5", "SOLVER RK9");
    edit(rx, "ATOL 1e-8", "ATOL");
    edit(rx, "TEMPERATURE 20", "TEMPERATURE 0x10");
    edit(rx, "NODE Tank 100", "NODE Tanks big");
    edit(rx, "pat 1.0 0.5", "pat x 0.5 y");
    edit(rx, "SPECIES B NO", "SPECIES ALL NO");
    std::ofstream("number_fields/" + file) << rx;
    v6First(inp, "number_fields/_six_reaction_case.v6");
    EXPECT_EQ(
        fileRows(),
        (Lines{row("ERROR 205: invalid keyword RK9", "REACTION_OPTIONS", rx, "SOLVER RK9"),
               row("ERROR 203: too few items", "REACTION_OPTIONS", rx, "ATOL\n"),
               row("ERROR 211: invalid number 0x10", "REACTION_OPTIONS", rx, "TEMPERATURE 0x10"),
               row("ERROR 209: undefined object Tanks", "REACTION_WALLS", rx, "NODE Tanks big"),
               row("ERROR 211: invalid number x", "REACTION_PATTERNS", rx, "pat x 0.5 y")}))
        << slurp(rpt);
    EXPECT_NE(slurp(rpt).find("  ERROR 209: undefined object Tanks in [REACTION_WALLS] of " + file +
                              " line " + std::to_string(lineOf(rx, "NODE Tanks big")) + ": node."),
              std::string::npos)
        << slurp(rpt);
    EXPECT_NE(slurp(rpt).find("[REACTION_REPORT] of " + file + " line " +
                              std::to_string(lineOf(rx, "SPECIES ALL NO")) +
                              ": duplicate ALL row."),
              std::string::npos)
        << slurp(rpt);

    // An expression that does not compile is ERROR 233 at its row, in the file and embedded.
    rx = rxn;
    edit(rx, "RATE B loss", "RATE B abc * A");
    std::ofstream("number_fields/" + file) << rx;
    v6First(inp, "number_fields/_six_reaction_case.v6");
    Lines errors = allErrors(rpt);
    ASSERT_EQ(errors.size(), 1u) << slurp(rpt);
    EXPECT_EQ(errors[0].rfind(row("ERROR 233: invalid math expression", "REACTION_PIPES", rx,
                                  "RATE B abc * A") +
                                  ": 'B'",
                              0),
              0u)
        << errors[0];
    EXPECT_NE(errors[0].find("abc"), std::string::npos) << errors[0];
    text = slurp(embedded);
    edit(text, "RATE B loss", "RATE B abc * A");
    std::ofstream(inp) << text;
    v6First(inp, "number_fields/_six_reaction_case.v6");
    EXPECT_EQ(allErrors(rpt),
              (Lines{"ERROR 233: invalid math expression" + at(text, "RATE B abc * A")}))
        << slurp(rpt);
    // The report gives the row under its location, as for every .inp row.
    EXPECT_NE(slurp(rpt).find(at(text, "RATE B abc * A") +
                              " of [REACTION_PIPES] section:\n  RATE B abc * A\n"),
              std::string::npos)
        << slurp(rpt);
    EXPECT_EQ(lenientOpen(inp), 0) << slurp(rpt);
    EXPECT_EQ(allErrors(rpt),
              (Lines{"ERROR 233: invalid math expression" + at(text, "RATE B abc * A")}))
        << slurp(rpt);

    // The last token of each expression row: ERROR 233 at that row, in the file and embedded.
    const std::set<std::string> with_expressions = {
        "REACTION_TERMS",   "REACTION_PIPES", "REACTION_TANKS",     "REACTION_SUBCATCHMENTS",
        "REACTION_BUILDUP", "REACTION_LIDS",  "REACTION_SUBSURFACE"};
    const Lines rxn_lines = readLines("number_fields/six_reaction.rxn");
    const int head_lines = lineOf(embedded_head + rxn, "[REACTION_OPTIONS]") - 1;
    int expressions = 0;
    std::string section;
    for (std::size_t li = 0; li < rxn_lines.size(); ++li) {
        std::istringstream in(rxn_lines[li]);
        const Lines tok{std::istream_iterator<std::string>(in),
                        std::istream_iterator<std::string>()};
        if (!tok.empty() && tok[0].front() == '[') {
            section = tok[0].substr(1, tok[0].find(']') - 1);
            continue;
        }
        if (tok.empty() || with_expressions.count(section) == 0 ||
            !reactionTokenSkipped(section, tok, tok.size() - 1))
            continue;
        ++expressions;
        std::string mutated;
        for (std::size_t k = 0; k < rxn_lines.size(); ++k)
            mutated += (k == li ? rxn_lines[k].substr(0, rxn_lines[k].rfind(' ') + 1) + "abc"
                                : rxn_lines[k]) +
                       "\n";
        std::ofstream("number_fields/" + file) << mutated;
        std::ofstream(inp) << with_file;
        v6First(inp, "number_fields/_six_reaction_case.v6");
        errors = allErrors(rpt);
        const std::string head = "ERROR 233: invalid math expression in [" + section + "] of " +
                                 file + " line " + std::to_string(li + 1) + ": ";
        EXPECT_TRUE(errors.size() == 1 && errors[0].rfind(head, 0) == 0 &&
                    errors[0].find("abc") != std::string::npos)
            << rxn_lines[li] << "\n"
            << slurp(rpt);
        std::ofstream(inp) << embedded_head + mutated;
        v6First(inp, "number_fields/_six_reaction_case.v6");
        EXPECT_EQ(allErrors(rpt), (Lines{"ERROR 233: invalid math expression at line " +
                                         std::to_string(head_lines + li + 1)}))
            << rxn_lines[li] << "\n"
            << slurp(rpt);
    }
    EXPECT_EQ(expressions, 13);

    // The names initialize read: a species' units for a MASSFLUX row, a subsurface TAG no cell
    // has and a CELL beyond the mesh, at their .inp rows and in a reactions file.
    text = slurp("number_fields/six_gw2d.inp");
    edit(text, "BULK A MG", "BULK A abc");
    edit(text, "TAG Soil UNSAT A RATE -0.002*A", "TAG Nowhere UNSAT A RATE -0.002*A");
    edit(text, "CELL 2 UNSAT B RATE 0.002*A", "CELL 99 UNSAT B RATE 0.002*A");
    std::ofstream(inp) << text;
    v6First(inp, "number_fields/_six_reaction_case.v6");
    EXPECT_EQ(allErrors(rpt),
              (Lines{"ERROR 205: invalid keyword abc" + at(text, "1 0 A MASSFLUX 2"),
                     "ERROR 209: undefined object Nowhere" +
                         at(text, "TAG Nowhere UNSAT A RATE -0.002*A"),
                     "ERROR 209: undefined object 99" + at(text, "CELL 99 UNSAT B RATE 0.002*A")}))
        << slurp(rpt);
    const auto rxn_at = text.find("[REACTION_OPTIONS]");
    const auto rxn_end = text.find("[COORDINATES]");
    rx = text.substr(rxn_at, rxn_end - rxn_at);
    edit(rx, "BULK A abc", "BULK A MG");
    std::ofstream("number_fields/" + file) << rx;
    std::ofstream(inp)
        << text.substr(0, rxn_at) + text.substr(rxn_end) +
               "\n[PROCESS_COMPONENTS]\norg.hydrocouple.openswmm.reactions config=\"" + file +
               "\"\n";
    v6First(inp, "number_fields/_six_reaction_case.v6");
    EXPECT_EQ(fileRows(), (Lines{row("ERROR 209: undefined object Nowhere", "REACTION_SUBSURFACE",
                                     rx, "TAG Nowhere UNSAT A RATE -0.002*A"),
                                 row("ERROR 209: undefined object 99", "REACTION_SUBSURFACE", rx,
                                     "CELL 99 UNSAT B RATE 0.002*A")}))
        << slurp(rpt);

    // The API's text has no file: its error has the code and no file line.
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, deck.c_str(), "number_fields/_six_reaction.v6.rpt",
                               "number_fields/_six_reaction.v6.out", nullptr),
              0);
    char buf[512] = {};
    EXPECT_NE(swmm_reactions_check_text(e, "[REACTION_SPECIES]\nBULK Z MG 0x1\n", buf, sizeof buf),
              0);
    const std::string api(buf);
    EXPECT_NE(api.find("ERROR 211: invalid number 0x1 in [REACTION_SPECIES]"), std::string::npos)
        << api;
    EXPECT_EQ(api.find(" line "), std::string::npos) << api;
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

// The heat file (benchmarks #10 P9b slice d3): each token of number_fields/six_heat.heat becomes
// `abc`, and v6's first error must carry legacy's code, name it, and name the file and line in its
// text (owner D-1). They had one message per row with no code, and a row's later bad token could
// be reported before its first. A TAG, LINK, NODE, CELL2D or MESH_TAG override that names nothing
// is found at open, and is reported at its row of the file.
TEST(NumberFields, SixOnlyHeatReadersNameWords) {
    const std::string deck = "number_fields/six_heat.inp";
    ASSERT_EQ(v6First(deck, "number_fields/_six_heat.v6"), "")
        << deck << ": run from tests/unit/engine/data";
    const std::string heat = slurp("number_fields/six_heat.heat");
    int mutants = 0;
    const Lines misses = sweepComponentFile(
        deck, "six_heat.heat", [](const std::string&, const Lines&, std::size_t) { return false; },
        mutants);
    EXPECT_GE(mutants, 140);
    EXPECT_TRUE(misses.empty()) << sweepMisses(misses, mutants);

    const auto edit = [](std::string& text, const std::string& row, const std::string& with) {
        const auto at = text.find("\n" + row + "\n");
        ASSERT_NE(at, std::string::npos) << row;
        text.replace(at + 1, row.size(), with);
    };
    const std::string inp = "number_fields/_six_heat_case.inp";
    const std::string rpt = "number_fields/_six_heat_case.v6.rpt";
    const std::string file = "_six_heat_case.heat";
    // Each error of the report up to its file line: v6's words after it are cut.
    const auto fileRows = [&]() {
        Lines out;
        for (const auto& e : allErrors(rpt)) {
            const auto of = e.find(" of " + file + " line ");
            out.push_back(
                of == std::string::npos
                    ? e
                    : e.substr(0, e.find_first_not_of("0123456789", of + file.size() + 10)));
        }
        return out;
    };
    const auto row = [&](const std::string& head, const std::string& section,
                         const std::string& text, const std::string& line) {
        return head + " in [" + section + "] of " + file + " line " +
               std::to_string(lineOf(text, line));
    };
    std::string text = slurp(deck);
    edit(text, "org.hydrocouple.openswmm.heat config=\"six_heat.heat\"",
         "org.hydrocouple.openswmm.heat config=\"" + file + "\"");
    std::ofstream(inp) << text;

    // Every bad row of the file, in file order: a toggle word, hex in a temperature and in a
    // coefficient, the first of a row's two bad tokens, a series no [TIMESERIES] declares, three
    // out-of-range values and a lone key. v6's own text keeps the file and line.
    std::string hx = heat;
    edit(hx, "LAYER_CONDUCTION OFF", "LAYER_CONDUCTION MAYBE");
    edit(hx, "RAINFALL GLOBAL 12", "RAINFALL GLOBAL 0x10");
    edit(hx, "DWF GLOBAL 18", "DWF SUBCATCH 18");
    edit(hx, "DWF NODE J0 20", "DWF NODE J9 abc");
    edit(hx, "SHORTWAVE GLOBAL COMPUTED", "SHORTWAVE GLOBAL TIMESERIES nosuch");
    edit(hx, "SKY_VIEW GLOBAL 0.9", "SKY_VIEW GLOBAL 1.5");
    edit(hx, "LATITUDE GLOBAL 40.5", "LATITUDE GLOBAL 100");
    edit(hx, "SW_ATTEN_K GLOBAL 0.65", "SW_ATTEN_K");
    edit(hx, "SW_ATTEN_N GLOBAL 3.4", "SW_ATTEN_N GLOBAL 0x3");
    edit(hx, "BED_THICKNESS GLOBAL 0.3", "BED_THICKNESS GLOBAL 0");
    std::ofstream("number_fields/" + file) << hx;
    v6First(inp, "number_fields/_six_heat_case.v6");
    const Lines bad_rows = {
        row("ERROR 205: invalid keyword MAYBE", "HEAT_FLUXES", hx, "LAYER_CONDUCTION MAYBE"),
        row("ERROR 211: invalid number 0x10", "HEAT_SOURCES", hx, "RAINFALL GLOBAL 0x10"),
        row("ERROR 209: undefined object J9", "HEAT_SOURCES", hx, "DWF NODE J9 abc"),
        row("ERROR 209: undefined object nosuch", "RADIATIVE_FLUXES", hx,
            "SHORTWAVE GLOBAL TIMESERIES nosuch"),
        row("ERROR 211: invalid number 1.5", "RADIATIVE_FLUXES", hx, "SKY_VIEW GLOBAL 1.5"),
        row("ERROR 211: invalid number 100", "SOLAR_RADIATION", hx, "LATITUDE GLOBAL 100"),
        row("ERROR 203: too few items", "CLOUD_COVER", hx, "SW_ATTEN_K\n"),
        row("ERROR 211: invalid number 0x3", "CLOUD_COVER", hx, "SW_ATTEN_N GLOBAL 0x3"),
        row("ERROR 211: invalid number 0", "SEDIMENT_EXCHANGE", hx, "BED_THICKNESS GLOBAL 0")};
    EXPECT_EQ(fileRows(), bad_rows) << slurp(rpt);
    EXPECT_NE(slurp(rpt).find("  ERROR 211: invalid number 1.5 in [RADIATIVE_FLUXES] of " + file +
                              " line " + std::to_string(lineOf(hx, "SKY_VIEW GLOBAL 1.5")) +
                              ": SKY_VIEW (a fraction in [0,1])."),
              std::string::npos)
        << slurp(rpt);
    EXPECT_NE(slurp(rpt).find("[HEAT_SOURCES] of " + file + " line " +
                              std::to_string(lineOf(hx, "DWF SUBCATCH 18")) +
                              ": SUBCATCH scope arrives with plan phase H5"),
              std::string::npos)
        << slurp(rpt);
    // A lenient open stands, and reports the same rows.
    {
        SWMM_Engine e = swmm_engine_create();
        swmm_engine_set_lenient_open(e, 1);
        EXPECT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(),
                                   "number_fields/_six_heat_case.v6.out", nullptr),
                  0);
        swmm_engine_close(e);
        swmm_engine_destroy(e);
        EXPECT_EQ(fileRows(), bad_rows) << slurp(rpt);
    }

    // A row's value before its extra tokens, as legacy reads them in order.
    const struct {
        const char* from;
        const char* to;
        const char* section;
    } extra_tokens[] = {
        {"RAINFALL GLOBAL 12", "RAINFALL GLOBAL abc 5", "HEAT_SOURCES"},
        {"SHORTWAVE GLOBAL COMPUTED", "SHORTWAVE GLOBAL abc sw", "RADIATIVE_FLUXES"},
        {"LATITUDE GLOBAL 40.5", "LATITUDE GLOBAL abc 5", "SOLAR_RADIATION"},
        {"SW_ATTEN_K GLOBAL 0.65", "SW_ATTEN_K GLOBAL abc 5", "CLOUD_COVER"}};
    for (const auto& [from, to, section] : extra_tokens) {
        hx = heat;
        edit(hx, from, to);
        std::ofstream("number_fields/" + file) << hx;
        v6First(inp, "number_fields/_six_heat_case.v6");
        EXPECT_EQ(fileRows(), (Lines{row("ERROR 211: invalid number abc", section, hx, to)}))
            << slurp(rpt);
    }

    // The names open resolves: a NODE, a TAG and a LINK no object has, in file order though TAG
    // rows are resolved first.
    hx = heat;
    edit(hx, "ALBEDO NODE JA 0.15", "ALBEDO NODE J9 0.15");
    edit(hx, "GROUND_DEPTH TAG RIPARIAN 1.5", "GROUND_DEPTH TAG NOBODY 1.5");
    edit(hx, "GROUND_DEPTH LINK CA 1.25", "GROUND_DEPTH LINK C9 1.25");
    std::ofstream("number_fields/" + file) << hx;
    v6First(inp, "number_fields/_six_heat_case.v6");
    EXPECT_EQ(fileRows(), (Lines{row("ERROR 209: undefined object J9", "RADIATIVE_FLUXES", hx,
                                     "ALBEDO NODE J9 0.15"),
                                 row("ERROR 209: undefined object NOBODY", "SEDIMENT_EXCHANGE", hx,
                                     "GROUND_DEPTH TAG NOBODY 1.5"),
                                 row("ERROR 209: undefined object C9", "SEDIMENT_EXCHANGE", hx,
                                     "GROUND_DEPTH LINK C9 1.25")}))
        << slurp(rpt);
    EXPECT_NE(slurp(rpt).find("  ERROR 209: undefined object J9 in [RADIATIVE_FLUXES] of " + file +
                              " line " + std::to_string(lineOf(hx, "ALBEDO NODE J9 0.15")) +
                              ": node."),
              std::string::npos)
        << slurp(rpt);

    // The mesh names: a cell that is not a number, a cell beyond the three of the mesh and a
    // region no cell has, in file order though MESH_TAG rows are resolved first.
    hx = "[RADIATIVE_FLUXES]\nALBEDO CELL2D x 0.1\nALBEDO CELL2D 9 0.1\n"
         "SHADE_FACTOR MESH_TAG Nowhere 0.5\nSKY_VIEW MESH_TAG pan 0.5\n";
    std::ofstream("number_fields/" + file) << hx;
    text = slurp("number_fields/six_mesh2d.inp");
    text.insert(text.find("[REPORT]"),
                "[PROCESS_COMPONENTS]\norg.hydrocouple.openswmm.heat config=\"" + file + "\"\n\n");
    std::ofstream(inp) << text;
    v6First(inp, "number_fields/_six_heat_case.v6");
    EXPECT_EQ(
        fileRows(),
        (Lines{row("ERROR 211: invalid number x", "RADIATIVE_FLUXES", hx, "ALBEDO CELL2D x 0.1"),
               row("ERROR 209: undefined object 9", "RADIATIVE_FLUXES", hx, "ALBEDO CELL2D 9 0.1"),
               row("ERROR 209: undefined object Nowhere", "RADIATIVE_FLUXES", hx,
                   "SHADE_FACTOR MESH_TAG Nowhere 0.5")}))
        << slurp(rpt);
    EXPECT_NE(slurp(rpt).find(row("ERROR 209: undefined object 9", "RADIATIVE_FLUXES", hx,
                                  "ALBEDO CELL2D 9 0.1") +
                              ": CELL2D (beyond the mesh, 3 cells)."),
              std::string::npos)
        << slurp(rpt);
}

// The water-age and ARD files (benchmarks #10 P9b slice d4): each token of
// number_fields/six_age.age and six_ard.ard becomes `abc`, and v6's first error must carry
// legacy's code, name it, and name the file and line in its text (owner D-1). They had one message
// per row with no code, read a hex number, and reported a row's extra tokens before its value. A
// boundary's or source's node, conduit, species or series that names nothing is found at open, and
// is reported at its row of the file.
TEST(NumberFields, SixOnlyAgeArdReadersNameWords) {
    const std::string deck = "number_fields/six_age_ard.inp";
    ASSERT_EQ(v6First(deck, "number_fields/_six_age_ard.v6"), "")
        << deck << ": run from tests/unit/engine/data";
    const std::string age = slurp("number_fields/six_age.age");
    const std::string ard = slurp("number_fields/six_ard.ard");
    int age_mutants = 0;
    Lines misses = sweepComponentFile(
        deck, "six_age.age", [](const std::string&, const Lines&, std::size_t) { return false; },
        age_mutants);
    EXPECT_EQ(age_mutants, 17);
    EXPECT_TRUE(misses.empty()) << sweepMisses(misses, age_mutants);
    int ard_mutants = 0;
    misses = sweepComponentFile(
        deck, "six_ard.ard",
        [](const std::string& section, const Lines& tok, std::size_t ti) {
            // The detailed-output path is any text.
            return section == "TRANSPORT_OPTIONS" && ti == 1 &&
                   openswmm::input::Tokenizer::to_upper(tok[0]) == "DETAILED_OUTPUT";
        },
        ard_mutants);
    EXPECT_EQ(ard_mutants, 29);
    EXPECT_TRUE(misses.empty()) << sweepMisses(misses, ard_mutants);

    const auto edit = [](std::string& text, const std::string& row, const std::string& with) {
        const auto at = text.find("\n" + row + "\n");
        ASSERT_NE(at, std::string::npos) << row;
        text.replace(at + 1, row.size(), with);
    };
    const std::string inp = "number_fields/_six_age_ard_case.inp";
    const std::string rpt = "number_fields/_six_age_ard_case.v6.rpt";
    const std::string age_file = "_six_age_case.age";
    const std::string ard_file = "_six_ard_case.ard";
    // Each error of the report up to its file line: v6's words after it are cut.
    const auto fileRows = [&]() {
        Lines out;
        for (auto e : allErrors(rpt)) {
            for (const auto& file : {age_file, ard_file}) {
                const auto of = e.find(" of " + file + " line ");
                if (of != std::string::npos) {
                    e = e.substr(0, e.find_first_not_of("0123456789", of + file.size() + 10));
                    break;
                }
            }
            out.push_back(e);
        }
        return out;
    };
    const auto row = [](const std::string& head, const std::string& section,
                        const std::string& file, const std::string& text, const std::string& line) {
        return head + " in [" + section + "] of " + file + " line " +
               std::to_string(lineOf(text, line));
    };
    // Write the two case files and open the case deck.
    const auto open = [&](const std::string& age_text, const std::string& ard_text) {
        std::ofstream("number_fields/" + age_file) << age_text;
        std::ofstream("number_fields/" + ard_file) << ard_text;
        v6First(inp, "number_fields/_six_age_ard_case.v6");
    };
    std::string text = slurp(deck);
    edit(text, "org.hydrocouple.openswmm.waterage config=\"six_age.age\"",
         "org.hydrocouple.openswmm.waterage config=\"" + age_file + "\"");
    edit(text, "org.hydrocouple.openswmm.transport.ard config=\"six_ard.ard\"",
         "org.hydrocouple.openswmm.transport.ard config=\"" + ard_file + "\"");
    std::ofstream(inp) << text;

    // Every bad row of the age file, in file order: a value before the row's extra token, hex, a
    // scope v6 has yet to read, a node before its bad value and a short NODE row. v6's own text
    // keeps the file and line.
    std::string ax = age;
    edit(ax, "RAINFALL GLOBAL 0", "RAINFALL GLOBAL abc 5");
    edit(ax, "DWF GLOBAL 12", "DWF GLOBAL 0x1");
    edit(ax, "GW GLOBAL 240", "GW SUBCATCH 240");
    edit(ax, "DWF NODE J0 24", "DWF NODE J9 abc");
    edit(ax, "EXTERNAL_INFLOW NODE J1 6", "EXTERNAL_INFLOW NODE J1");
    open(ax, ard);
    const std::string age_section = "WATER_AGE_SOURCES";
    const Lines age_rows = {
        row("ERROR 211: invalid number abc", age_section, age_file, ax, "RAINFALL GLOBAL abc 5"),
        row("ERROR 211: invalid number 0x1", age_section, age_file, ax, "DWF GLOBAL 0x1"),
        row("ERROR 209: undefined object J9", age_section, age_file, ax, "DWF NODE J9 abc"),
        row("ERROR 203: too few items", age_section, age_file, ax, "EXTERNAL_INFLOW NODE J1\n")};
    EXPECT_EQ(fileRows(), age_rows) << slurp(rpt);
    EXPECT_NE(slurp(rpt).find("  " +
                              row("ERROR 209: undefined object J9", age_section, age_file, ax,
                                  "DWF NODE J9 abc") +
                              ": node."),
              std::string::npos)
        << slurp(rpt);
    EXPECT_NE(slurp(rpt).find("[WATER_AGE_SOURCES] of " + age_file + " line " +
                              std::to_string(lineOf(ax, "GW SUBCATCH 240")) +
                              ": SUBCATCH scope arrives with plan phase A3"),
              std::string::npos)
        << slurp(rpt);
    // A lenient open stands, and reports the same rows.
    const auto lenient = [&]() {
        SWMM_Engine e = swmm_engine_create();
        swmm_engine_set_lenient_open(e, 1);
        EXPECT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(),
                                   "number_fields/_six_age_ard_case.v6.out", nullptr),
                  0);
        return e;
    };
    {
        SWMM_Engine e = lenient();
        swmm_engine_close(e);
        swmm_engine_destroy(e);
        EXPECT_EQ(fileRows(), age_rows) << slurp(rpt);
    }

    // Every bad row of the ARD file, in file order: a lone key, hex in a scheme word and in a
    // coefficient, a cell length and a boundary value out of range, a conduit no link has, a
    // source's value before its extra token and a mode word.
    std::string dx = ard;
    edit(dx, "DISPERSION 0.5", "DISPERSION");
    edit(dx, "SCALAR_SCHEME MUSCL", "SCALAR_SCHEME 0x2");
    edit(dx, "TARGET_DX 50", "TARGET_DX -5");
    edit(dx, "C2 1.5", "C2 0x1");
    edit(dx, "C3 0", "C9 0");
    edit(dx, "C3 X VALUE 0.01", "C3 X VALUE abc extra");
    edit(dx, "J0 X VALUE 8", "J0 X VALUE -1");
    edit(dx, "J1 Y TIMESERIES bcts", "J1 Y SERIES bcts");
    open(age, dx);
    const Lines ard_rows = {
        row("ERROR 203: too few items", "TRANSPORT_OPTIONS", ard_file, dx, "DISPERSION\n"),
        row("ERROR 205: invalid keyword 0x2", "TRANSPORT_OPTIONS", ard_file, dx,
            "SCALAR_SCHEME 0x2"),
        row("ERROR 211: invalid number -5", "TRANSPORT_OPTIONS", ard_file, dx, "TARGET_DX -5"),
        row("ERROR 211: invalid number 0x1", "CONDUIT_DISPERSION", ard_file, dx, "C2 0x1"),
        row("ERROR 209: undefined object C9", "CONDUIT_DISPERSION", ard_file, dx, "C9 0"),
        row("ERROR 211: invalid number abc", "TRANSPORT_SOURCES", ard_file, dx,
            "C3 X VALUE abc extra"),
        row("ERROR 211: invalid number -1", "TRANSPORT_BOUNDARIES", ard_file, dx, "J0 X VALUE -1"),
        row("ERROR 205: invalid keyword SERIES", "TRANSPORT_BOUNDARIES", ard_file, dx,
            "J1 Y SERIES bcts")};
    EXPECT_EQ(fileRows(), ard_rows) << slurp(rpt);
    EXPECT_NE(slurp(rpt).find("  " +
                              row("ERROR 211: invalid number -1", "TRANSPORT_BOUNDARIES", ard_file,
                                  dx, "J0 X VALUE -1") +
                              ": VALUE (a non-negative concentration)."),
              std::string::npos)
        << slurp(rpt);
    {
        SWMM_Engine e = lenient();
        swmm_engine_close(e);
        swmm_engine_destroy(e);
        EXPECT_EQ(fileRows(), ard_rows) << slurp(rpt);
    }

    // A row's value before its extra tokens, as legacy reads them in order.
    const struct {
        const char* from;
        const char* to;
        const char* head;
        const char* section;
    } extra_tokens[] = {
        {"DISPERSION 0.5", "DISPERSION abc 5", "ERROR 211: invalid number abc",
         "TRANSPORT_OPTIONS"},
        {"SCALAR_SCHEME MUSCL", "SCALAR_SCHEME abc x", "ERROR 205: invalid keyword abc",
         "TRANSPORT_OPTIONS"},
        {"LIMITER VANLEER", "LIMITER abc x", "ERROR 205: invalid keyword abc", "TRANSPORT_OPTIONS"},
        {"TARGET_DX 50", "TARGET_DX abc 5", "ERROR 211: invalid number abc", "TRANSPORT_OPTIONS"},
        {"C2 1.5", "C2 abc 5", "ERROR 211: invalid number abc", "CONDUIT_DISPERSION"},
        {"J0 X VALUE 8", "J0 X VALUE abc 5", "ERROR 211: invalid number abc",
         "TRANSPORT_BOUNDARIES"}};
    for (const auto& [from, to, head, section] : extra_tokens) {
        dx = ard;
        edit(dx, from, to);
        open(age, dx);
        EXPECT_EQ(fileRows(), (Lines{row(head, section, ard_file, dx, to)})) << slurp(rpt);
    }

    // A scheme or limiter row refused for its extra token leaves the shared FV options as they
    // were.
    dx = ard;
    edit(dx, "SCALAR_SCHEME MUSCL", "SCALAR_SCHEME QUICKEST_ULTIMATE x");
    edit(dx, "LIMITER VANLEER", "LIMITER SUPERBEE x");
    open(age, dx);
    {
        SWMM_Engine e = lenient();
        char scheme[64] = {};
        char limiter[64] = {};
        EXPECT_EQ(swmm_options_get(e, "FV_SCALAR_SCHEME", scheme, sizeof scheme), SWMM_OK);
        EXPECT_EQ(swmm_options_get(e, "FV_LIMITER", limiter, sizeof limiter), SWMM_OK);
        swmm_engine_close(e);
        swmm_engine_destroy(e);
        EXPECT_EQ(std::string(scheme), "MUSCL");
        EXPECT_EQ(std::string(limiter), "MINMOD");
    }

    // The names open resolves: a source's conduit and series, a boundary's node and species, in
    // file order though boundary rows are resolved first.
    dx = ard;
    edit(dx, "C3 X VALUE 0.01", "C9 X VALUE 0.01");
    edit(dx, "C4 Y TIMESERIES srcts", "C4 Y TIMESERIES nosuch");
    edit(dx, "J0 X VALUE 8", "J9 X VALUE 8");
    edit(dx, "J1 Y TIMESERIES bcts", "J1 Z TIMESERIES bcts");
    open(age, dx);
    EXPECT_EQ(fileRows(), (Lines{row("ERROR 209: undefined object C9", "TRANSPORT_SOURCES",
                                     ard_file, dx, "C9 X VALUE 0.01"),
                                 row("ERROR 209: undefined object nosuch", "TRANSPORT_SOURCES",
                                     ard_file, dx, "C4 Y TIMESERIES nosuch"),
                                 row("ERROR 209: undefined object J9", "TRANSPORT_BOUNDARIES",
                                     ard_file, dx, "J9 X VALUE 8"),
                                 row("ERROR 209: undefined object Z", "TRANSPORT_BOUNDARIES",
                                     ard_file, dx, "J1 Z TIMESERIES bcts")}))
        << slurp(rpt);
    EXPECT_NE(slurp(rpt).find("  " +
                              row("ERROR 209: undefined object C9", "TRANSPORT_SOURCES", ard_file,
                                  dx, "C9 X VALUE 0.01") +
                              ": conduit."),
              std::string::npos)
        << slurp(rpt);
}

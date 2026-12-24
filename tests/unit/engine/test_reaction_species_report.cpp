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
 * @file      test_reaction_species_report.cpp
 * @brief     Mass balance of reaction species, read from the report text.
 *
 * @details Four tables: Reaction Species Routing Continuity and Attached Species Storage for the
 *          network under every QUALITY_SOLVER, 2D Surface Species Continuity and 2D Attached
 *          Species Storage for the mesh. Each budget is closed from the printed numbers alone and
 *          then compared with the engine's ledgers. The mesh part runs on the CPU marcher and,
 *          where the build has it, the Kokkos OpenMP plugin.
 *
 *          Decks and engine files are written to tests/output/species_report for review.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_coupling.h>
#include <openswmm/engine/openswmm_engine.h>

#include "2d/SurfaceRouter2D.hpp"
#include "core/SWMMEngine.hpp"
#include "platform_test_support.hpp"

namespace fs = std::filesystem;

namespace {

const fs::path kOutDir = fs::path(SPECIES_REPORT_TEST_OUT_DIR) / "species_report";
const char* const kWater = "Reaction Species Routing";
const char* const kAttached = "Attached Species Storage";
const char* const kMeshWater = "2D Surface Species Continuity";
const char* const kMeshAttached = "2D Attached Species Storage";
constexpr double kPrint = 0.0005; ///< rounding of a printed value
constexpr double kLitresPerFt3 = 28.317;
constexpr double kLbsPerMg = 2.203e-6;

/// One species' column of a report table: row label without its dots -> value.
struct Column {
    std::string unit;
    std::map<std::string, double> rows;
    double operator[](const std::string& label) const {
        const auto it = rows.find(label);
        if (it == rows.end())
            throw std::runtime_error("no row " + label);
        return it->second;
    }
};
using Table = std::map<std::string, Column>;

/// Every block of the table with this title.
Table table(const std::string& rpt, const std::string& title) {
    std::ifstream file(rpt);
    std::vector<std::string> lines;
    for (std::string line; std::getline(file, line);)
        lines.push_back(line);
    const auto words = [](const std::string& text) {
        std::istringstream in(text);
        std::vector<std::string> out;
        for (std::string w; in >> w;)
            out.push_back(w);
        return out;
    };
    Table out;
    for (std::size_t i = 1; i + 2 < lines.size(); ++i) {
        if (lines[i].rfind("  " + title, 0) != 0)
            continue;
        const auto names = words(lines[i - 1].substr(28));
        const auto units = words(lines[i].substr(2 + title.size()));
        if (names.empty() || names.size() != units.size())
            throw std::runtime_error("unreadable header of " + title);
        for (std::size_t k = i + 2; k < lines.size() && lines[k].size() > 28; ++k) {
            const auto label = lines[k].substr(2, lines[k].find(" .", 2) - 2);
            const auto values = words(lines[k].substr(28));
            for (std::size_t c = 0; c < names.size(); ++c)
                out[names[c]].rows[label] =
                    values.at(c) == "n/a" ? std::nan("") : std::stod(values[c]);
        }
        for (std::size_t c = 0; c < names.size(); ++c)
            out[names[c]].unit = units[c];
    }
    return out;
}

/// A deck run to the end with its report written. The engine stays readable; `ledger` is the
/// mesh's species ledger as the C API gave it before the engine ended, [row][term].
struct Deck {
    openswmm::SWMMEngine e;
    std::string rpt;
    std::vector<std::array<double, 13>> ledger;
    Deck(const std::string& tag, const std::string& deck, bool to_end = true) {
        fs::create_directories(kOutDir);
        const auto file = [&](const char* ext) { return (kOutDir / (tag + ext)).string(); };
        std::ofstream(file(".inp"), std::ios::trunc) << deck;
        rpt = file(".rpt");
        fs::remove(file(".out")); // checkpointed output needs a new file
        check(!e.open(file(".inp").c_str(), rpt.c_str(), file(".out").c_str()) && !e.initialize());
        if (!to_end)
            check(e.prepareOutputCheckpointing().empty());
        check(!e.start(1));
        if (to_end)
            finish();
        else
            check(e.enableCheckpointing().empty());
    }
    Deck(const Deck&) = delete;
    Deck& operator=(const Deck&) = delete;
    void check(bool ok) {
        if (!ok)
            throw std::runtime_error("engine: " + e.context().error_message);
    }
    void steps(int n) {
        double elapsed = 0;
        for (int i = 0; i < n; ++i)
            check(!e.step(&elapsed));
    }
    void finish() {
        double elapsed = 0;
        do
            check(!e.step(&elapsed));
        while (elapsed > 0);
        for (int row = 0; row < e.surfaceRouter2D().state().transport.n_msx; ++row) {
            ledger.emplace_back();
            for (int term = 0; term < 13; ++term)
                check(!swmm_2d_get_species_ledger(&e, row, term, &ledger.back()[term]));
        }
        check(!e.end() && !e.report());
    }
    const openswmm::ReactionData& rx() { return e.context().reactions; }
    std::size_t species(const std::string& name) {
        for (std::size_t s = 0; s < rx().species_name.size(); ++s)
            if (rx().species_name[s] == name)
                return s;
        throw std::runtime_error("no species " + name);
    }
};

std::string readText(const fs::path& file) {
    std::ifstream in(file);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

/// Supply and loss of a network BULK column, by the documented definition of the error.
std::pair<double, double> waterBalance(const Column& c) {
    const double reacted = c["Mass Reacted"];
    return {c["Initial Stored Mass"] + c["Inflow at Nodes"] + c["Transport Sources"] +
                c["Clamped to Zero (added)"] + std::max(-reacted, 0.0),
            c["External Outflow"] + c["Flooding Loss"] + c["Exfiltration Loss"] +
                c["Final Stored Mass"] + std::max(reacted, 0.0)};
}

void expectErrorMatchesRows(const Column& c, const std::pair<double, double>& balance) {
    const auto [in, out] = balance;
    if (in > 1.0) // enough printed digits
        EXPECT_NEAR(c["Continuity Error (%)"], 100 * (1 - out / in),
                    kPrint + 100 * 10 * kPrint / in);
}

std::string options(const std::string& solver) {
    return "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING DYNWAVE\nQUALITY_SOLVER " + solver +
           "\nSTART_DATE 01/01/2026\nEND_DATE 01/01/2026\nEND_TIME 04:00:00\nROUTING_STEP 5\n"
           "VARIABLE_STEP 0\nREPORT_STEP 00:05:00\n";
}

/// Two conduits, a pond and an outlet, fed with A at J0. B (micrograms) and N (a count) come
/// only from the reaction of A.
std::string chain(const std::string& solver) {
    return options(solver) +
           "[JUNCTIONS]\nJ0 10 10 0 0 0\nJ1 9 10 0 0 0\n[STORAGE]\nS 7.8 10 1 FUNCTIONAL 0 0 "
           "400 0 0\n[OUTFALLS]\nO 6 FREE NO\n"
           "[CONDUITS]\nC1 J0 J1 500 .013 0 0 0\nC2 J1 S 500 .013 0 0 0\nC3 S O 300 .013 0 0 0\n"
           "[XSECTIONS]\nC1 CIRCULAR 2 0 0 0\nC2 CIRCULAR 2 0 0 0\nC3 CIRCULAR 1 0 0 0\n"
           "[INFLOWS]\nJ0 FLOW \"\" FLOW 1 1 3\nJ0 A \"\" CONCEN 1 1 50\n"
           "[REACTION_OPTIONS]\nRATE_UNITS SEC\nSOLVER RK5\nATOL 1e-9\nRTOL 1e-8\n"
           "[REACTION_SPECIES]\nBULK A MG\nBULK B UG\nBULK N X\n"
           "[REACTION_PIPES]\nRATE A -2e-4*A\nRATE B 2e-1*A\nRATE N 4e-4*A\n"
           "[REACTION_TANKS]\nRATE A -2e-4*A\nRATE B 2e-1*A\nRATE N 4e-4*A\n";
}

class SpeciesReportSolvers : public ::testing::TestWithParam<const char*> {};
INSTANTIATE_TEST_SUITE_P(Network, SpeciesReportSolvers,
                         ::testing::Values("LEGACY", "EULERIAN_ARD", "LAGRANGIAN"));

} // namespace

// Every solver prints the table, its rows are the ledger's, and each species closes, the ones
// that only a reaction makes included.
TEST_P(SpeciesReportSolvers, EverySpeciesClosesAndTheRowsAreTheLedger) {
    Deck r(std::string("chain_") + GetParam(), chain(GetParam()));
    const Table t = table(r.rpt, kWater);
    ASSERT_EQ(t.size(), 3u);
    EXPECT_TRUE(table(r.rpt, kAttached).empty()); // no WALL species, no second table
    const auto& led = r.rx().msx_ledger;
    const std::map<std::string, std::pair<std::string, double>> units = {
        {"A", {"lbs", kLbsPerMg}}, {"B", {"lbs", kLbsPerMg / 1000}}, {"N", {"conc*L", 1.0}}};
    for (const auto& [name, column] : t) {
        SCOPED_TRACE(name);
        const auto s = r.species(name);
        const auto& [unit, factor] = units.at(name);
        EXPECT_EQ(column.unit, unit);
        const double f = kLitresPerFt3 * factor;
        const std::vector<std::pair<const char*, double>> rows = {
            {"Inflow at Nodes", led.inflow[s]},          {"Transport Sources", led.source[s]},
            {"External Outflow", led.outflow[s]},        {"Flooding Loss", led.flooding[s]},
            {"Exfiltration Loss", led.seepage[s]},       {"Mass Reacted", led.reacted[s]},
            {"Clamped to Zero (added)", led.clamped[s]}, {"Initial Stored Mass", led.init[s]}};
        for (const auto& [label, value] : rows)
            EXPECT_NEAR(column[label], value * f, kPrint + 1e-3 * std::fabs(value * f)) << label;
        const auto balance = waterBalance(column);
        expectErrorMatchesRows(column, balance);
        EXPECT_GT(balance.first, 0.1);
        RecordProperty(name + "_error_percent", std::to_string(column["Continuity Error (%)"]));
        // The transport's own error on this chain, under 3 % for an inert pollutant too.
        EXPECT_LT(std::fabs(column["Continuity Error (%)"]), 3.0);
    }
    // What A lost made B and N: 1000 ug and 2 counts per mg.
    const double a = t.at("A")["Mass Reacted"];
    EXPECT_GT(a, 1.0);
    EXPECT_NEAR(t.at("B")["Mass Reacted"], -a, 2e-3 * a);
    EXPECT_NEAR(t.at("N")["Mass Reacted"], -2 * a / kLbsPerMg, 2e-3 * a / kLbsPerMg);
    EXPECT_EQ(t.at("B")["Inflow at Nodes"], 0.0);
}

// A closed pond has no transport error, so the zero is exact: a product with no inflow and no
// initial mass reports 0, not -100.
TEST_P(SpeciesReportSolvers, AProductOfReactionAloneReportsNoError) {
    Deck r(std::string("pond_") + GetParam(),
           options(GetParam()) +
               "[STORAGE]\nS 0 10 5 FUNCTIONAL 0 0 400 0 0\n[OUTFALLS]\nO 15 FREE NO\n"
               "[CONDUITS]\nC2 S O 500 .013 7 0 0\n[XSECTIONS]\nC2 CIRCULAR 2 0 0 0\n"
               "[REACTION_OPTIONS]\nRATE_UNITS SEC\nSOLVER RK5\nATOL 1e-9\nRTOL 1e-8\n"
               "[REACTION_SPECIES]\nBULK A MG\nBULK B MG\n"
               "[REACTION_PIPES]\nRATE A -2e-4*A\nRATE B 2e-4*A\n"
               "[REACTION_TANKS]\nRATE A -2e-4*A\nRATE B 2e-4*A\n"
               "[REACTION_QUALITY]\nNODE S A 1000\n");
    const Table t = table(r.rpt, kWater);
    const auto &a = t.at("A"), &b = t.at("B");
    EXPECT_EQ(b["Initial Stored Mass"], 0.0);
    EXPECT_EQ(b["Inflow at Nodes"], 0.0);
    EXPECT_GT(b["Final Stored Mass"], 10.0);
    EXPECT_NEAR(b["Mass Reacted"], -b["Final Stored Mass"], 2 * kPrint);
    EXPECT_NEAR(b["Continuity Error (%)"], 0.0, kPrint);
    EXPECT_NEAR(a["Continuity Error (%)"], 0.0, kPrint);
    EXPECT_NEAR(a["Mass Reacted"], -b["Mass Reacted"], 2 * kPrint);
}

// [TRANSPORT_SOURCES] mass is its own inflow row and is the rate times the duration.
TEST(SpeciesReport, TransportSourcesAreALabelledInflow) {
    constexpr double kRate = 200.0; // mg/s
    fs::create_directories(kOutDir);
    std::ofstream(kOutDir / "sources.rxn")
        << "[REACTION_OPTIONS]\nRATE_UNITS SEC\nSOLVER EUL\n[REACTION_SPECIES]\nBULK A MG\n"
           "BULK X MG\n[REACTION_PIPES]\nRATE A 0\nRATE X 0\n";
    std::ofstream(kOutDir / "sources.ard") << "[TRANSPORT_SOURCES]\nC1 X VALUE " << kRate << "\n";
    std::string deck = chain("EULERIAN_ARD");
    deck.erase(deck.find("[REACTION_OPTIONS]"));
    Deck r("sources", deck + "[PROCESS_COMPONENTS]\norg.hydrocouple.openswmm.reactions "
                             "config=\"sources.rxn\"\norg.hydrocouple.openswmm.transport.ard "
                             "config=\"sources.ard\"\n");
    const Table t = table(r.rpt, kWater);
    const auto& x = t.at("X");
    const double injected = kRate * 4 * 3600 * kLbsPerMg;
    EXPECT_NEAR(x["Transport Sources"], injected, 2e-3 * injected);
    EXPECT_EQ(x["Inflow at Nodes"], 0.0);
    EXPECT_EQ(t.at("A")["Transport Sources"], 0.0);
    expectErrorMatchesRows(x, waterBalance(x));
    EXPECT_LT(std::fabs(x["Continuity Error (%)"]), 3.0);
}

namespace {

/// The shipped prototype under a solver, its .rxn copied beside the deck.
std::string prototype(const std::string& solver) {
    fs::create_directories(kOutDir);
    const fs::path source(SEDIMENT_EXAMPLES_DIR);
    std::ofstream(kOutDir / "sediment_prototype.rxn")
        << readText(source / "sediment_prototype.rxn");
    std::string deck = readText(source / "sediment_prototype.inp");
    const std::string key = "QUALITY_SOLVER LEGACY";
    if (deck.find(key) == std::string::npos)
        throw std::runtime_error("the prototype names another solver");
    return deck.replace(deck.find(key), key.size(), "QUALITY_SOLVER " + solver);
}

} // namespace

// The shipped prototype, suspended and attached stores together, from printed numbers only.
class SedimentPrototypeReport : public ::testing::TestWithParam<const char*> {};
INSTANTIATE_TEST_SUITE_P(Network, SedimentPrototypeReport,
                         ::testing::Values("LEGACY", "EULERIAN_ARD"));
TEST_P(SedimentPrototypeReport, SuspendedPlusAttachedClosesFromTheReport) {
    const std::string solver = GetParam();
    Deck r("prototype_" + solver, prototype(solver));
    const Table water = table(r.rpt, kWater), bed = table(r.rpt, kAttached);
    ASSERT_EQ(water.size(), 5u);
    ASSERT_EQ(bed.size(), 4u);
    for (const auto& [name, column] : bed) {
        SCOPED_TRACE(name);
        EXPECT_EQ(column.unit, "kg");
        const double in = column["Initial Attached Mass"] + column["Clamped to Zero (added)"] -
                          column["Mass Reacted"];
        EXPECT_NEAR(in, column["Final Attached Mass"], 4 * kPrint);
        EXPECT_LT(std::fabs(column["Continuity Error (%)"]), 0.01);
        const auto s = r.species(name);
        EXPECT_NEAR(column["Mass Reacted"], r.rx().msx_ledger.wall_reacted[s] * 1e-6, 2 * kPrint);
        EXPECT_NEAR(column["Initial Attached Mass"], r.rx().msx_ledger.wall_init[s] * 1e-6,
                    2 * kPrint);
    }
    EXPECT_GT(bed.at("BED")["Final Attached Mass"], 10.0);
    // The two quantities the reactions conserve, then the whole budget of each.
    const std::vector<std::pair<std::vector<std::string>, std::vector<std::string>>> conserved = {
        {{"C_bg"}, {"BED"}}, {{"P_free", "P_het", "C_dis", "C_sorb"}, {"PH_BED", "S_BED"}}};
    for (const auto& [bulk, wall] : conserved) {
        SCOPED_TRACE(bulk.front());
        double exchanged = 0, in = 0, out = 0;
        for (const auto& name : bulk) {
            const auto& c = water.at(name);
            exchanged += c["Mass Reacted"];
            in += c["Initial Stored Mass"] + c["Inflow at Nodes"] + c["Transport Sources"] +
                  c["Clamped to Zero (added)"];
            out += c["External Outflow"] + c["Flooding Loss"] + c["Exfiltration Loss"] +
                   c["Final Stored Mass"];
        }
        for (const auto& name : wall) {
            const auto& c = bed.at(name);
            exchanged += c["Mass Reacted"];
            in += c["Initial Attached Mass"] + c["Clamped to Zero (added)"];
            out += c["Final Attached Mass"];
        }
        EXPECT_GT(in, 5.0);
        EXPECT_NEAR(exchanged, 0.0, 6 * kPrint + 1e-5 * in);
        RecordProperty(solver + "_" + bulk.front() + "_percent",
                       std::to_string(100 * (1 - out / in)));
        EXPECT_NEAR(out, in, 0.01 * in);
    }
}

// A link hands on the value its mixing gave up water at, not the one its reaction left. With
// the reacted value, a species that reacts fast lost or gained the reaction's change times
// q dt / V every step: 1.7 % for the coarse solids of this deck, -1.8 % for the attached target.
TEST(SedimentHeteroaggregationReport, FastReactingSpeciesCloseUnderLegacyRouting) {
    const fs::path source(SEDIMENT_EXAMPLES_DIR);
    fs::create_directories(kOutDir);
    std::ofstream(kOutDir / "sediment_heteroaggregation.rxn")
        << readText(source / "sediment_heteroaggregation.rxn");
    Deck r("heteroaggregation_LEGACY", readText(source / "sediment_heteroaggregation.inp"));
    const Table water = table(r.rpt, kWater);
    for (const char* name : {"C_bg1", "C_bg2", "C_bg3", "P_free", "P_het1", "P_het2"}) {
        SCOPED_TRACE(name);
        const auto& c = water.at(name);
        EXPECT_GT(std::fabs(c["Mass Reacted"]), 0.1);
        EXPECT_LT(std::fabs(c["Continuity Error (%)"]), 0.5);
    }
}

// A session restored in mid-run reports the totals of the whole run.
TEST_P(SedimentPrototypeReport, TotalsSurviveASessionRestore) {
    const std::string solver = GetParam();
    const std::string file = (kOutDir / ("session_" + solver + ".chk")).string();
    fs::remove(file);
    Deck whole("session_whole_" + solver, prototype(solver), false);
    Deck restored("session_restored_" + solver, prototype(solver), false);
    whole.steps(3600);
    ASSERT_EQ(whole.e.saveCheckpoint(file), "");
    ASSERT_EQ(restored.e.loadCheckpoint(file), "");
    whole.finish();
    restored.finish();
    for (const char* title : {kWater, kAttached}) {
        const Table a = table(whole.rpt, title), b = table(restored.rpt, title);
        ASSERT_FALSE(a.empty());
        ASSERT_EQ(a.size(), b.size());
        for (const auto& [name, column] : a)
            EXPECT_EQ(column.rows, b.at(name).rows) << name;
    }
}

// ---------------------------------------------------------------------------
// Mesh
// ---------------------------------------------------------------------------

namespace {

/// A bowl whose rim wets and dries while its water infiltrates. A settles on W by a rule and
/// exchanges with it by a reaction; D only dissolves. `attached` false drops the bed.
std::string bowl(bool attached) {
    constexpr int n = 6;
    constexpr double dx = 5.0;
    std::ostringstream d;
    d.precision(17);
    d << "[OPTIONS]\nFLOW_UNITS CMS\nINFILTRATION HORTON\nFLOW_ROUTING DYNWAVE\n"
         "START_DATE 01/01/2026\nEND_DATE 01/01/2026\nEND_TIME 00:10:00\nREPORT_STEP 00:01:00\n"
         "WET_STEP 00:01:00\nDRY_STEP 00:01:00\nROUTING_STEP 1\nTHREADS 1\n"
         "[JUNCTIONS]\nJ1 -10 5 0 0 0\n[OUTFALLS]\nO1 -10.5 FREE NO\n"
         "[CONDUITS]\nC1 J1 O1 100 0.013 0 0 0\n[XSECTIONS]\nC1 CIRCULAR 0.5 0 0 0 1\n"
         "[REACTION_OPTIONS]\nWALL_GEOMETRY YES\nCOUPLING FULL\nRATE_UNITS SEC\nAREA_UNITS M2\n"
         "RTOL 1e-8\nATOL 1e-12\n[REACTION_SPECIES]\nBULK A MG\nBULK D MG\n";
    if (attached)
        d << "WALL W MG\n[REACTION_PIPES]\nRATE A -(1.0*A-2e-3*W)*AV\n"
             "RATE W 1.0*A-2e-3*W\n[REACTION_PARTICLES]\nA W\n";
    else
        d << "[REACTION_PIPES]\nRATE A -1e-3*A\n";
    d << "[2D_INITIAL_QUALITY]\n* A 4\n* D 3\n"
      << (attached ? "* W 5\n" : "")
      << "[2D_INFILTRATION_DEFAULTS]\n* CONSTANT 300 - - - -\n"
         "[2D_OPTIONS]\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nREPORT_2D NO\nDRY_DEPTH 0.001\n"
         "MOMENTUM_EQUATION FULL_SWE\n[2D_VERTICES]\n;; UNITS: SI (m)\n";
    const auto bed = [](double x, double y) {
        return 0.004 * ((x - 15) * (x - 15) + (y - 15) * (y - 15));
    };
    for (int j = 0; j <= n; ++j)
        for (int i = 0; i <= n; ++i)
            d << i * dx << " " << j * dx << " " << bed(i * dx, j * dx) << "\n";
    d << "[2D_TRIANGLES]\n";
    const auto tri = [&](int a, int b, int c) {
        const int w = n + 1;
        const double x = dx * (a % w + b % w + c % w) / 3.0, y = dx * (a / w + b / w + c / w) / 3.0;
        d << a << " " << b << " " << c << " 0.03 "
          << (x < 20 ? std::max(0.0, 0.8 - bed(x, y)) : 0.0) << "\n";
    };
    for (int j = 0; j < n; ++j)
        for (int i = 0; i < n; ++i) {
            const int sw = j * (n + 1) + i, ne = sw + n + 2;
            tri(sw, sw + 1, ne);
            tri(sw, ne, sw + n + 1);
        }
    d << "[REPORT]\nINPUT NO\n";
    return d.str();
}

/// Selects the surface backend for the models started in its scope.
struct BackendScope {
    explicit BackendScope(const std::string& name) {
        plattest::setEnvVar("OPENSWMM_2D_BACKEND", name.c_str());
#ifdef OPENSWMM_TEST_OMP_DIRECTORY
        if (name == "omp") {
            plattest::setEnvVar("OPENSWMM_GPU_PLUGIN_PATH", OPENSWMM_TEST_OMP_DIRECTORY);
            plattest::setEnvVar("OPENSWMM_2D_THREADS", "2");
            plattest::setEnvVar("OPENSWMM_2D_POISON_STALE", "1"); // stale host arrays read NaN
        }
#endif
    }
    ~BackendScope() {
        for (const char* key : {"OPENSWMM_2D_BACKEND", "OPENSWMM_GPU_PLUGIN_PATH",
                                "OPENSWMM_2D_THREADS", "OPENSWMM_2D_POISON_STALE"})
            plattest::unsetEnvVar(key);
    }
    BackendScope(const BackendScope&) = delete;
    BackendScope& operator=(const BackendScope&) = delete;
};

class SpeciesReportMesh : public ::testing::TestWithParam<const char*> {};
INSTANTIATE_TEST_SUITE_P(Cpu, SpeciesReportMesh, ::testing::Values("cpu"));
#ifdef OPENSWMM_TEST_OMP_DIRECTORY
INSTANTIATE_TEST_SUITE_P(OpenMpPlugin, SpeciesReportMesh, ::testing::Values("omp"));
#endif

} // namespace

// Rows equal the ledger the C API reads, and water and bed close with infiltration, a particle
// rule and an exchange at work.
TEST_P(SpeciesReportMesh, RowsAreTheLedgerAndClose) {
    BackendScope scope(GetParam());
    Deck r(std::string("bowl_") + GetParam(), bowl(true));
    const auto& router = r.e.surfaceRouter2D();
    ASSERT_EQ(router.backendName().rfind(GetParam(), 0), 0u) << router.backendName();
    const auto& tr = router.state().transport;
    const Table t = table(r.rpt, kMeshWater), beds = table(r.rpt, kMeshAttached);
    ASSERT_EQ(t.size(), 2u);
    ASSERT_EQ(beds.size(), 1u);
    constexpr double kKgPerNative = 1e-3; // m3 x mg/L
    const std::vector<std::pair<const char*, int>> terms = {
        {"Runtime Source Inflow", 1}, {"Runtime Source Outflow", 2}, {"Boundary Inflow", 3},
        {"Boundary Outflow", 4},      {"Rainfall Inflow", 5},        {"Infiltration Loss", 6},
        {"1D -> 2D Inflow", 7},       {"2D -> 1D Outflow", 8},       {"Aquifer Return Inflow", 9},
        {"Mass Reacted", 11},         {"Settled to Bed", 12}};
    for (const auto& [name, c] : t) {
        SCOPED_TRACE(name);
        const int row = tr.rowIndex(name);
        for (const auto& [label, term] : terms) {
            const double value = r.ledger.at(static_cast<std::size_t>(row))[term];
            EXPECT_NEAR(c[label], value * kKgPerNative, 2 * kPrint) << label;
        }
        const double gains = c["Initial Stored Mass"] + c["Rainfall Inflow"] + c["Washoff Inflow"] +
                             c["1D -> 2D Inflow"] + c["Boundary Inflow"] +
                             c["Aquifer Return Inflow"] + c["Bed Porewater Net Inflow"] +
                             c["Runtime Source Inflow"];
        const double losses = c["Runtime Source Outflow"] + c["2D -> 1D Outflow"] +
                              c["Boundary Outflow"] + c["Infiltration Loss"] + c["Mass Reacted"] +
                              c["Settled to Bed"] + c["Final Stored Mass"];
        EXPECT_NEAR(gains, losses, 16 * kPrint);
        EXPECT_NEAR(c["Continuity Error (%)"], 0.0, kPrint);
        EXPECT_GT(c["Initial Stored Mass"], 0.5);
    }
    EXPECT_GT(t.at("D")["Infiltration Loss"], 0.01);
    EXPECT_EQ(t.at("A")["Infiltration Loss"], 0.0);
    EXPECT_GT(t.at("A")["Settled to Bed"], 0.01);
    const auto& w = beds.at("W");
    EXPECT_EQ(w["Settled from Water"], t.at("A")["Settled to Bed"]);
    EXPECT_NEAR(w["Mass Reacted"], -t.at("A")["Mass Reacted"], 2 * kPrint);
    EXPECT_NEAR(w["Initial Attached Mass"] + w["Settled from Water"] - w["Mass Reacted"],
                w["Final Attached Mass"], 4 * kPrint);
    EXPECT_NEAR(w["Continuity Error (%)"], 0.0, kPrint);
}

// Without an attached species the mesh books no reaction loss: the report says so instead of
// showing the loss as an error, and a species that does not react still closes.
TEST_P(SpeciesReportMesh, UnbookedReactionLossIsNotReportedAsAnError) {
    BackendScope scope(GetParam());
    Deck r(std::string("bowl_no_bed_") + GetParam(), bowl(false));
    const Table t = table(r.rpt, kMeshWater);
    ASSERT_EQ(t.size(), 2u);
    EXPECT_TRUE(table(r.rpt, kMeshAttached).empty());
    EXPECT_TRUE(std::isnan(t.at("A")["Mass Reacted"]));
    EXPECT_TRUE(std::isnan(t.at("A")["Continuity Error (%)"]));
    EXPECT_LT(t.at("A")["Final Stored Mass"], t.at("A")["Initial Stored Mass"]);
    EXPECT_NEAR(t.at("D")["Continuity Error (%)"], 0.0, 2 * kPrint);
}

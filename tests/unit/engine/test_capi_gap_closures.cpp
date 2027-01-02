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
 * @file      test_capi_gap_closures.cpp
 * @brief     Input features that the C API could not reach before 2026-10-11
 *        (python/scripts/engine_feature_gaps.py), now readable and writable.
 *
 * @details Each closure is held to the same three claims:
 *          1. the value reads back what the parser stored (or the default);
 *          2. set → get round-trips, and the setter reaches the ENGINE field,
 *             not just a string table;
 *          3. a value set through the API survives save (swmm_model_write)
 *             and reopen.
 *
 *          Artifacts: tests/unit/engine/data/test_capi_gap_closures_artifacts/.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_transport.h>
#include <openswmm/engine/openswmm_heat.h>
#include <openswmm/engine/openswmm_spatial.h>
#ifdef OPENSWMM_HAS_2D
#include <openswmm/engine/openswmm_gw2d.h>
#endif

#include "core/SWMMEngine.hpp"

namespace fs = std::filesystem;

namespace {

/**
 * @brief Borrow internal engine state behind a test handle.
 *
 * Unchecked cast/dereference; no ownership transfer or mutation in this helper.
 *
 * @param[in] e Non-null live new-engine C API handle.
 * @return Mutable engine reference valid until e is destroyed.
 */
openswmm::SWMMEngine& cpp(SWMM_Engine e) {
    return *static_cast<openswmm::SWMMEngine*>(e);
}

/**
 * @brief Create and return the current-directory API-gap evidence folder.
 *
 * Creates missing directories and propagates filesystem exceptions. Does not change current
 * directory or remove prior artifacts.
 * @return Owned current_path()/test_capi_gap_closures_artifacts path.
 */
fs::path artifactDir() {
    fs::path d = fs::current_path() / "test_capi_gap_closures_artifacts";
    fs::create_directories(d);
    return d;
}

/**
 * @brief Read a standard option through a fixed fixture buffer.
 *
 * Uses 512-byte zeroed local storage; does not retry longer values, report distinct errors or
 * mutate the model.
 *
 * @param[in] e Borrowed engine handle.
 * @param[in] key Non-null option name.
 * @return Owned returned option string, or literal &lt;ERR&gt; on any rejected query.
 */
std::string getopt(SWMM_Engine e, const char* key) {
    char buf[512] = {};
    if (swmm_options_get(e, key, buf, static_cast<int>(sizeof(buf))) != SWMM_OK)
        return "<ERR>";
    return buf;
}

/**
 * @brief Read a extended option through a fixed fixture buffer.
 *
 * Uses 512-byte zeroed local storage; does not retry longer values, report distinct errors or
 * mutate the model.
 *
 * @param[in] e Borrowed engine handle.
 * @param[in] key Non-null option name.
 * @return Owned returned option string, or literal &lt;ERR&gt; on any rejected query.
 */
std::string getext(SWMM_Engine e, const char* key) {
    char buf[512] = {};
    if (swmm_options_get_ext(e, key, buf, static_cast<int>(sizeof(buf))) != SWMM_OK)
        return "<ERR>";
    return buf;
}

/// A small 1D deck: two junctions, an outfall, two conduits.
const char* kDeck1D = R"([TITLE]
C-API gap closures

[OPTIONS]
FLOW_UNITS           CFS
FLOW_ROUTING         DYNWAVE
START_DATE           01/01/2024
START_TIME           00:00:00
END_DATE             01/01/2024
END_TIME             01:00:00
REPORT_STEP          00:15:00
ROUTING_STEP         00:00:30
COMPATIBILITY        5
WATER_DENSITY        999.5

[JUNCTIONS]
;;Name  Elev  MaxDepth
J1      10    5
J2      9     5

[OUTFALLS]
;;Name  Elev  Type
O1      8     FREE

[CONDUITS]
;;Name  From  To  Length  N      InOff  OutOff  InitQ
C1      J1    J2  100     0.013  0      0       0
C2      J2    O1  100     0.013  0      0       0

[XSECTIONS]
;;Link  Shape     G1  G2  G3  G4  Barrels
C1      CIRCULAR  1   0   0   0   1
C2      CIRCULAR  1   0   0   0   1
)";

/// Opens a deck written to the artifact directory; closes and destroys on scope exit.
struct OpenedDeck {
    SWMM_Engine e = nullptr;
    /**
     * @brief Open an existing input and own its engine for the scope.
     *
     * Stores swmm_engine_open status in rc without asserting allocation/open success. Does not
     * initialize/start; destruction closes any partial allocated handle.
     *
     * @param[in] inp Borrowed input path; derived report/result destinations may be overwritten.
     */
    OpenedDeck(const fs::path& inp) {
        e = swmm_engine_create();
        const fs::path rpt = fs::path(inp).replace_extension(".rpt");
        const fs::path out = fs::path(inp).replace_extension(".out");
        rc = swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                              nullptr);
    }
    /**
     * @brief Close and destroy the scoped deck engine when non-null.
     *
     * Ignores close status; any borrowed engine/context references expire. No artifact deletion occurs.
     */
    ~OpenedDeck() {
        if (e) {
            swmm_engine_close(e);
            swmm_engine_destroy(e);
        }
    }
    int rc = -1;
};

/**
 * @brief Overwrite a named artifact with raw literal input text.
 *
 * Creates the artifact root, but not arbitrary nested parents. No parsing/escaping or status
 * assertion occurs.
 *
 * @param[in] name Non-null raw path appended below artifactDir.
 * @param[in] text Non-null text copied verbatim through a truncating stream.
 * @return Owned written input path, even if unchecked IO failed.
 */
fs::path writeDeck(const char* name, const char* text) {
    const fs::path p = artifactDir() / name;
    std::ofstream(p) << text;
    return p;
}

} // namespace

// ---------------------------------------------------------------------------
// [OPTIONS] keys that had no swmm_options_get/set branch.
// ---------------------------------------------------------------------------

TEST(CapiGapOptions, DefaultsAndParsedValuesRead) {
    OpenedDeck d(writeDeck("options_defaults.inp", kDeck1D));
    ASSERT_EQ(d.rc, SWMM_OK);
    EXPECT_DOUBLE_EQ(std::stod(getopt(d.e, "WATER_DENSITY")), 999.5); // parsed
    EXPECT_DOUBLE_EQ(std::stod(getopt(d.e, "WATER_SPECIFIC_HEAT_CAPACITY")), 4184.0);
    // Full precision: std::to_string would have printed 0.000000.
    EXPECT_DOUBLE_EQ(std::stod(getopt(d.e, "WIND_FUNC_COEFF_A")), 1.505e-8);
    EXPECT_DOUBLE_EQ(std::stod(getopt(d.e, "WIND_FUNC_COEFF_B")), 1.6e-8);
    EXPECT_DOUBLE_EQ(std::stod(getopt(d.e, "PRESSURE_RATIO")), 1.0);
    EXPECT_EQ(getopt(d.e, "FV_NODE_FEEDBACK_DT"), "NO");
    EXPECT_EQ(getopt(d.e, "COMPATIBILITY"), "5");
    EXPECT_EQ(getopt(d.e, "VIRTUAL_JUNCTION_MOMENTUM"), "NONE");
}

TEST(CapiGapOptions, SettersReachTheEngine) {
    OpenedDeck d(writeDeck("options_set.inp", kDeck1D));
    ASSERT_EQ(d.rc, SWMM_OK);
    ASSERT_EQ(swmm_options_set(d.e, "WATER_DENSITY", "998.2"), SWMM_OK);
    ASSERT_EQ(swmm_options_set(d.e, "WATER_SPECIFIC_HEAT_CAPACITY", "4180"), SWMM_OK);
    ASSERT_EQ(swmm_options_set(d.e, "WIND_FUNC_COEFF_A", "2.25e-8"), SWMM_OK);
    ASSERT_EQ(swmm_options_set(d.e, "WIND_FUNC_COEFF_B", "1.75e-8"), SWMM_OK);
    ASSERT_EQ(swmm_options_set(d.e, "PRESSURE_RATIO", "0.95"), SWMM_OK);
    ASSERT_EQ(swmm_options_set(d.e, "FV_NODE_FEEDBACK_DT", "YES"), SWMM_OK);
    ASSERT_EQ(swmm_options_set(d.e, "COMPATIBILITY", "4"), SWMM_OK);

    const auto& o = cpp(d.e).context().options;
    EXPECT_DOUBLE_EQ(o.water_density, 998.2);
    EXPECT_DOUBLE_EQ(o.water_specific_heat, 4180.0);
    EXPECT_DOUBLE_EQ(o.wind_func_coeff_a, 2.25e-8);
    EXPECT_DOUBLE_EQ(o.wind_func_coeff_b, 1.75e-8);
    EXPECT_DOUBLE_EQ(o.pressure_ratio, 0.95);
    EXPECT_TRUE(o.fv.node_feedback_dt);
    EXPECT_EQ(getopt(d.e, "COMPATIBILITY"), "4");

    // get -> set(echo) is a no-op.
    const std::string echoed = getopt(d.e, "WIND_FUNC_COEFF_A");
    ASSERT_EQ(swmm_options_set(d.e, "WIND_FUNC_COEFF_A", echoed.c_str()), SWMM_OK);
    EXPECT_DOUBLE_EQ(o.wind_func_coeff_a, 2.25e-8);

    // Malformed numerics are refused and leave the value alone.
    EXPECT_EQ(swmm_options_set(d.e, "PRESSURE_RATIO", "abc"), SWMM_ERR_BADPARAM);
    EXPECT_DOUBLE_EQ(o.pressure_ratio, 0.95);
}

TEST(CapiGapOptions, RetiredVirtualJunctionMomentumRefusesFull) {
    OpenedDeck d(writeDeck("options_vjm.inp", kDeck1D));
    ASSERT_EQ(d.rc, SWMM_OK);
    EXPECT_EQ(swmm_options_set(d.e, "VIRTUAL_JUNCTION_MOMENTUM", "NONE"), SWMM_OK);
    EXPECT_EQ(swmm_options_set(d.e, "VIRTUAL_JUNCTION_MOMENTUM", "FULL"), SWMM_ERR_BADPARAM);
    EXPECT_EQ(getopt(d.e, "VIRTUAL_JUNCTION_MOMENTUM"), "NONE");
}

TEST(CapiGapOptions, ValuesSurviveSaveAndReopen) {
    const fs::path saved = artifactDir() / "options_saved.inp";
    {
        OpenedDeck d(writeDeck("options_roundtrip.inp", kDeck1D));
        ASSERT_EQ(d.rc, SWMM_OK);
        ASSERT_EQ(swmm_options_set(d.e, "WATER_DENSITY", "998.2"), SWMM_OK);
        ASSERT_EQ(swmm_options_set(d.e, "WATER_SPECIFIC_HEAT_CAPACITY", "4180"), SWMM_OK);
        ASSERT_EQ(swmm_options_set(d.e, "WIND_FUNC_COEFF_A", "2.25e-8"), SWMM_OK);
        ASSERT_EQ(swmm_options_set(d.e, "WIND_FUNC_COEFF_B", "1.75e-8"), SWMM_OK);
        ASSERT_EQ(swmm_options_set(d.e, "PRESSURE_RATIO", "0.95"), SWMM_OK);
        // FV knobs are written only under FLOW_ROUTING FV (InpWriter keeps a
        // DW deck's [OPTIONS] legacy-clean), so select FV for that key.
        ASSERT_EQ(swmm_options_set(d.e, "FLOW_ROUTING", "FV"), SWMM_OK);
        ASSERT_EQ(swmm_options_set(d.e, "FV_NODE_FEEDBACK_DT", "YES"), SWMM_OK);
        ASSERT_EQ(swmm_options_set(d.e, "COMPATIBILITY", "4"), SWMM_OK);
        ASSERT_EQ(swmm_model_write(d.e, saved.string().c_str()), SWMM_OK);
    }
    OpenedDeck r(saved);
    ASSERT_EQ(r.rc, SWMM_OK);
    EXPECT_DOUBLE_EQ(std::stod(getopt(r.e, "WATER_DENSITY")), 998.2);
    EXPECT_DOUBLE_EQ(std::stod(getopt(r.e, "WATER_SPECIFIC_HEAT_CAPACITY")), 4180.0);
    EXPECT_DOUBLE_EQ(std::stod(getopt(r.e, "WIND_FUNC_COEFF_A")), 2.25e-8);
    EXPECT_DOUBLE_EQ(std::stod(getopt(r.e, "WIND_FUNC_COEFF_B")), 1.75e-8);
    EXPECT_DOUBLE_EQ(std::stod(getopt(r.e, "PRESSURE_RATIO")), 0.95);
    EXPECT_EQ(getopt(r.e, "FV_NODE_FEEDBACK_DT"), "YES");
    EXPECT_EQ(getopt(r.e, "COMPATIBILITY"), "4");
}

// ---------------------------------------------------------------------------
// [2D_OPTIONS] DISPERSION: was missing from is2DOptionKey, so set_ext wrote
// the generic ext map instead of SolverOptions2D::dispersion.
// ---------------------------------------------------------------------------

#ifdef OPENSWMM_HAS_2D
TEST(CapiGap2DOptions, DispersionReachesTheSolverOptions) {
    // Working directory is tests/unit/engine/data.
    const fs::path deck = fs::path("../../../../examples/2d_complete_example.inp");
    ASSERT_TRUE(fs::exists(deck)) << fs::absolute(deck);
    const fs::path inp = artifactDir() / "dispersion_2d.inp";
    fs::copy_file(deck, inp, fs::copy_options::overwrite_existing);
    {
        OpenedDeck d(inp);
        ASSERT_EQ(d.rc, SWMM_OK);
        EXPECT_DOUBLE_EQ(std::stod(getext(d.e, "DISPERSION")), 0.0);
        ASSERT_EQ(swmm_options_set_ext(d.e, "DISPERSION", "0.25"), SWMM_OK);
        EXPECT_DOUBLE_EQ(std::stod(getext(d.e, "DISPERSION")), 0.25);
        ASSERT_NE(cpp(d.e).context().twod_io.options, nullptr);
        EXPECT_DOUBLE_EQ(cpp(d.e).context().twod_io.options->dispersion, 0.25);
        EXPECT_EQ(cpp(d.e).context().options.ext_options.count("DISPERSION"), 0u);
        EXPECT_EQ(swmm_options_set_ext(d.e, "DISPERSION", "-1"), SWMM_ERR_BADPARAM);
        ASSERT_EQ(
            swmm_model_write(d.e, (artifactDir() / "dispersion_2d_saved.inp").string().c_str()),
            SWMM_OK);
    }
    OpenedDeck r(artifactDir() / "dispersion_2d_saved.inp");
    ASSERT_EQ(r.rc, SWMM_OK);
    EXPECT_DOUBLE_EQ(std::stod(getext(r.e, "DISPERSION")), 0.25);
}
#endif

// ---------------------------------------------------------------------------
// transport.ard authoring: DETAILED_OUTPUT, [CONDUIT_DISPERSION],
// [TRANSPORT_BOUNDARIES] and [TRANSPORT_SOURCES] were read-only.
// ---------------------------------------------------------------------------

namespace {

/**
 * @brief Truncate a fixture file and copy raw text.
 *
 * Uses a temporary local stream with unchecked open/write/close status. Does not retain caller
 * storage or create directories.
 *
 * @param[in] p Borrowed destination path; its parent must exist.
 * @param[in] text Borrowed text written verbatim.
 */
void writeText(const fs::path& p, const std::string& text) {
    std::ofstream(p) << text;
}

/**
 * @brief Collect an entire fixture file into owned text.
 *
 * Uses binary mode, preserving file bytes. The local stream closes on return; no model state is
 * touched and no borrowed buffer is returned. Default stream exception settings apply; allocation
 * exceptions may propagate.
 *
 * @param[in] p Borrowed input filename used for this synchronous open/read.
 * @return Owned string collected from the stream; empty can mean an empty file or failure to open.
 *     Partial read failures have no separate status.
 */
std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

/**
 * @brief Write an inert X reaction/ARD sidecar pair and referencing input deck.
 *
 * Overwrites all three artifacts, adds src_ts values and reaction/transport component rows to the
 * fixed 1D deck. Caller ensures a safe stem and valid config; no parser/runtime validation occurs.
 *
 * @param[in] stem Raw basename for .inp/.rxn/.ard beneath artifactDir; copied unescaped into quoted
 *     process paths.
 * @param[in] ard Raw ARD config text copied verbatim.
 * @return Owned input path, even if unchecked writes fail.
 */
fs::path writeArdDeck(const std::string& stem, const std::string& ard) {
    const fs::path dir = artifactDir();
    writeText(dir / (stem + ".rxn"),
              "[REACTION_OPTIONS]\nRATE_UNITS SEC\n[REACTION_SPECIES]\nBULK X MG\n"
              "[REACTION_PIPES]\nRATE X 0\n[REACTION_TANKS]\nRATE X 0\n");
    writeText(dir / (stem + ".ard"), ard);
    std::string deck = kDeck1D;
    deck += "\n[TIMESERIES]\nsrc_ts 0 1.0\nsrc_ts 1 1.0\n\n[PROCESS_COMPONENTS]\n"
            "org.hydrocouple.openswmm.reactions config=\"" +
            stem +
            ".rxn\"\n"
            "org.hydrocouple.openswmm.transport.ard config=\"" +
            stem + ".ard\"\n";
    const fs::path inp = dir / (stem + ".inp");
    writeText(inp, deck);
    return inp;
}

/**
 * @brief Read the number of ARD boundary rows through the public API.
 *
 * Ignores query status; callers compare the sentinel/count and query behavior separately.
 *
 * @param[in] e Borrowed engine handle passed unchanged to its count query.
 * @return Reported count, or initialized -1 if a rejected query leaves output unchanged.
 */
int boundaryCount(SWMM_Engine e) {
    int n = -1;
    swmm_transport_boundary_count(e, &n);
    return n;
}
/**
 * @brief Read the number of ARD source rows through the public API.
 *
 * Ignores query status; callers compare the sentinel/count and query behavior separately.
 *
 * @param[in] e Borrowed engine handle passed unchanged to its count query.
 * @return Reported count, or initialized -1 if a rejected query leaves output unchanged.
 */
int sourceCount(SWMM_Engine e) {
    int n = -1;
    swmm_transport_source_count(e, &n);
    return n;
}

} // namespace

TEST(CapiGapTransport, DetailedOutputReadsAndWrites) {
    OpenedDeck d(writeArdDeck("ard_detail", "[TRANSPORT_OPTIONS]\nDETAILED_OUTPUT cells.csv\n"));
    ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
    char buf[1024] = {};
    ASSERT_EQ(swmm_transport_get_detailed_output(d.e, buf, sizeof(buf)), SWMM_OK);
    EXPECT_EQ(fs::path(buf).filename(), "cells.csv"); // resolved against the .ard dir
    ASSERT_EQ(swmm_transport_set_detailed_output(d.e, "other.csv"), SWMM_OK);
    ASSERT_EQ(swmm_transport_get_detailed_output(d.e, buf, sizeof(buf)), SWMM_OK);
    EXPECT_STREQ(buf, "other.csv");
    EXPECT_EQ(cpp(d.e).context().ard_config.detailed_output_path, "other.csv");
    ASSERT_EQ(swmm_transport_set_detailed_output(d.e, ""), SWMM_OK);
    EXPECT_TRUE(cpp(d.e).context().ard_config.detailed_output_path.empty());
}

TEST(CapiGapTransport, ConduitDispersionUpsertAndRemove) {
    OpenedDeck d(writeArdDeck("ard_disp", "[TRANSPORT_OPTIONS]\nDISPERSION 0\n"));
    ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
    const int c2 = swmm_link_index(d.e, "C2");
    ASSERT_EQ(swmm_transport_set_conduit_disp(d.e, c2, 0.5), SWMM_OK);
    ASSERT_EQ(swmm_transport_set_conduit_disp(d.e, c2, 0.75), SWMM_OK); // replaces
    int n = 0, link = -1;
    double v = 0;
    ASSERT_EQ(swmm_transport_conduit_disp_count(d.e, &n), SWMM_OK);
    EXPECT_EQ(n, 1);
    ASSERT_EQ(swmm_transport_get_conduit_disp(d.e, 0, &link, &v), SWMM_OK);
    EXPECT_EQ(link, c2);
    EXPECT_DOUBLE_EQ(v, 0.75);
    EXPECT_EQ(swmm_transport_set_conduit_disp(d.e, c2, -1.0), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_transport_set_conduit_disp(d.e, 99, 1.0), SWMM_ERR_BADINDEX);
    ASSERT_EQ(swmm_transport_remove_conduit_disp(d.e, 0), SWMM_OK);
    ASSERT_EQ(swmm_transport_conduit_disp_count(d.e, &n), SWMM_OK);
    EXPECT_EQ(n, 0);
    EXPECT_EQ(swmm_transport_remove_conduit_disp(d.e, 0), SWMM_ERR_BADINDEX);
}

TEST(CapiGapTransport, BoundaryAndSourceRowsResolveOrAreRefused) {
    OpenedDeck d(writeArdDeck("ard_rows", "[TRANSPORT_OPTIONS]\nDISPERSION 0\n"));
    ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
    const auto& cfg = cpp(d.e).context().ard_config;

    ASSERT_EQ(swmm_transport_set_boundary(d.e, "J1", "X", 0, 8.25, nullptr), SWMM_OK);
    EXPECT_EQ(boundaryCount(d.e), 1);
    ASSERT_EQ(cfg.bc_node.size(), 1u); // resolved, so the run sees it
    EXPECT_EQ(cfg.bc_node[0], swmm_node_index(d.e, "J1"));
    EXPECT_DOUBLE_EQ(cfg.bc_value[0], 8.25);
    ASSERT_EQ(swmm_transport_set_boundary(d.e, "J1", "X", 0, 4.0, nullptr), SWMM_OK);
    EXPECT_EQ(boundaryCount(d.e), 1); // same node + species replaces
    EXPECT_DOUBLE_EQ(cfg.bc_value[0], 4.0);

    // Refusals leave the configuration as it was.
    EXPECT_EQ(swmm_transport_set_boundary(d.e, "NOPE", "X", 0, 1.0, nullptr), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_transport_set_boundary(d.e, "J2", "Y", 0, 1.0, nullptr), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_transport_set_boundary(d.e, "J2", "X", 0, -1.0, nullptr), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_transport_set_boundary(d.e, "J2", "X", 1, 0.0, "no_ts"), SWMM_ERR_BADPARAM);
    EXPECT_EQ(boundaryCount(d.e), 1);
    EXPECT_EQ(cfg.bc_node.size(), 1u);

    ASSERT_EQ(swmm_transport_set_source(d.e, "C1", "X", 1, 0.0, "src_ts"), SWMM_OK);
    ASSERT_EQ(swmm_transport_set_source(d.e, "C2", "X", 0, -0.5, nullptr), SWMM_OK); // extraction
    EXPECT_EQ(sourceCount(d.e), 2);
    EXPECT_EQ(cfg.src_link.size(), 2u);
    EXPECT_EQ(swmm_transport_set_source(d.e, "J1", "X", 0, 1.0, nullptr), SWMM_ERR_BADPARAM);

    ASSERT_EQ(swmm_transport_remove_source(d.e, 0), SWMM_OK);
    EXPECT_EQ(sourceCount(d.e), 1);
    EXPECT_EQ(cfg.src_link.size(), 1u);
    ASSERT_EQ(swmm_transport_remove_boundary(d.e, 0), SWMM_OK);
    EXPECT_EQ(boundaryCount(d.e), 0);
    EXPECT_TRUE(cfg.bc_node.empty());
    EXPECT_EQ(swmm_transport_remove_boundary(d.e, 0), SWMM_ERR_BADINDEX);
}

TEST(CapiGapTransport, EditsSurviveSaveAndReopen) {
    const fs::path inp = writeArdDeck("ard_save", "[TRANSPORT_OPTIONS]\nDISPERSION 0\n");
    const fs::path saved = artifactDir() / "ard_save_out.inp";
    {
        OpenedDeck d(inp);
        ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
        ASSERT_EQ(swmm_transport_set_detailed_output(d.e, "cells.csv"), SWMM_OK);
        ASSERT_EQ(swmm_transport_set_conduit_disp(d.e, swmm_link_index(d.e, "C2"), 0.75), SWMM_OK);
        ASSERT_EQ(swmm_transport_set_boundary(d.e, "J1", "X", 0, 8.25, nullptr), SWMM_OK);
        ASSERT_EQ(swmm_transport_set_source(d.e, "C1", "X", 1, 0.0, "src_ts"), SWMM_OK);
        ASSERT_EQ(swmm_model_write(d.e, saved.string().c_str()), SWMM_OK)
            << swmm_get_last_error_msg(d.e);
    }
    const std::string ard = slurp(artifactDir() / "ard_save.ard");
    EXPECT_NE(ard.find("DETAILED_OUTPUT"), std::string::npos) << ard;
    EXPECT_NE(ard.find("[CONDUIT_DISPERSION]"), std::string::npos) << ard;

    OpenedDeck r(saved);
    ASSERT_EQ(r.rc, SWMM_OK) << swmm_get_last_error_msg(r.e);
    char buf[1024] = {};
    ASSERT_EQ(swmm_transport_get_detailed_output(r.e, buf, sizeof(buf)), SWMM_OK);
    EXPECT_EQ(fs::path(buf).filename(), "cells.csv");
    int n = 0;
    ASSERT_EQ(swmm_transport_conduit_disp_count(r.e, &n), SWMM_OK);
    EXPECT_EQ(n, 1);
    EXPECT_EQ(boundaryCount(r.e), 1);
    EXPECT_EQ(sourceCount(r.e), 1);
}

TEST(CapiGapTransport, EditsAreRefusedOnceTheRunStarts) {
    OpenedDeck d(writeArdDeck("ard_lifecycle", "[TRANSPORT_OPTIONS]\nDISPERSION 0\n"));
    ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
    ASSERT_EQ(swmm_engine_initialize(d.e), SWMM_OK);
    EXPECT_EQ(swmm_transport_set_boundary(d.e, "J1", "X", 0, 1.0, nullptr), SWMM_ERR_LIFECYCLE);
    EXPECT_EQ(swmm_transport_set_detailed_output(d.e, "x.csv"), SWMM_ERR_LIFECYCLE);
}

// ---------------------------------------------------------------------------
// [SEDIMENT_EXCHANGE] GLOBAL parameters and per-element attribute overrides
// (radiative and sediment) had no C API.
// ---------------------------------------------------------------------------

namespace {

/**
 * @brief Write a heat sidecar and referencing tagged conduit fixture.
 *
 * Inserts HEAT_TRANSPORT ON at the known fixed OPTIONS anchor, adds a ground-temperature series,
 * component row and SHADED tags for C1/C2. Overwrites .heat/.inp without parsing; known base anchor
 * is a precondition.
 *
 * @param[in] stem Raw basename below artifactDir; copied unescaped into quoted sidecar path.
 * @param[in] heat Raw heat config text copied verbatim.
 * @return Owned input path, even if unchecked writes fail.
 */
fs::path writeHeatDeck(const std::string& stem, const std::string& heat) {
    const fs::path dir = artifactDir();
    writeText(dir / (stem + ".heat"), heat);
    std::string deck = kDeck1D;
    // HEAT_TRANSPORT must sit inside [OPTIONS]: insert it after FLOW_UNITS.
    const std::string key = "FLOW_UNITS           CFS\n";
    deck.insert(deck.find(key) + key.size(), "HEAT_TRANSPORT       ON\n");
    deck += "\n[TIMESERIES]\nground_ts 0 10.0\nground_ts 24 14.0\n\n"
            "[PROCESS_COMPONENTS]\norg.hydrocouple.openswmm.heat config=\"" +
            stem +
            ".heat\"\n\n"
            "[TAGS]\nLink C1 SHADED\nLink C2 SHADED\n";
    const fs::path inp = dir / (stem + ".inp");
    writeText(inp, deck);
    return inp;
}

const char* kHeatCfg = "[HEAT_SOURCES]\nINITIAL_STATE GLOBAL 20.0\n\n"
                       "[HEAT_FLUXES]\nSEDIMENT_EXCHANGE ON\n\n"
                       "[SEDIMENT_EXCHANGE]\nBED_THICKNESS GLOBAL 0.3\nBED_THICKNESS LINK C1 0.5\n";

/**
 * @brief Read a global sediment-exchange parameter for assertions.
 *
 * Ignores query status; does not mutate heat config.
 *
 * @param[in] e Borrowed engine handle.
 * @param[in] p Public sediment parameter selector, with its parameter-specific units.
 * @return Native public parameter value, or initialized -1 when rejection leaves output unchanged.
 */
double sed(SWMM_Engine e, int p) {
    double v = -1;
    swmm_heat_get_sediment(e, p, &v);
    return v;
}
/**
 * @brief Read the number of heat element overrides through the public API.
 *
 * Ignores query status; callers compare the sentinel/count and query behavior separately.
 *
 * @param[in] e Borrowed engine handle passed unchanged to its count query.
 * @return Reported count, or initialized -1 if a rejected query leaves output unchanged.
 */
int overrideCount(SWMM_Engine e) {
    int n = -1;
    swmm_heat_element_override_count(e, &n);
    return n;
}

} // namespace

TEST(CapiGapHeat, SedimentGlobalsReadAndWrite) {
    OpenedDeck d(writeHeatDeck("heat_sed", kHeatCfg));
    ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
    EXPECT_DOUBLE_EQ(sed(d.e, SWMM_HEAT_SED_BED_THICKNESS), 0.3); // parsed
    EXPECT_DOUBLE_EQ(sed(d.e, SWMM_HEAT_SED_GROUND_DEPTH), 2.0);  // default
    ASSERT_EQ(swmm_heat_set_sediment(d.e, SWMM_HEAT_SED_HYPORHEIC_VELOCITY, 1e-5), SWMM_OK);
    ASSERT_EQ(swmm_heat_set_sediment(d.e, SWMM_HEAT_SED_GROUND_TEMPERATURE, 9.5), SWMM_OK);
    const auto& sd = cpp(d.e).context().heat_config.sediment;
    EXPECT_DOUBLE_EQ(sd.hyporheic_velocity, 1e-5);
    EXPECT_DOUBLE_EQ(sd.ground_temp, 9.5);
    EXPECT_TRUE(sd.has_ground_temp);

    // The parser's refusals, unchanged values afterwards.
    EXPECT_EQ(swmm_heat_set_sediment(d.e, SWMM_HEAT_SED_BED_THICKNESS, 0.0), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_heat_set_sediment(d.e, SWMM_HEAT_SED_HYPORHEIC_VELOCITY, -1.0),
              SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_heat_set_sediment(d.e, SWMM_HEAT_SED_SOLUTE_DIFFUSIVITY, -1e-9),
              SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_heat_set_sediment(d.e, 99, 1.0), SWMM_ERR_BADINDEX);
    EXPECT_DOUBLE_EQ(sd.bed_thickness, 0.3);

    // Ground temperature from a timeseries, then back to the constant.
    ASSERT_EQ(swmm_heat_set_sediment_ground_timeseries(d.e, "ground_ts"), SWMM_OK);
    char buf[64] = {};
    ASSERT_EQ(swmm_heat_get_sediment_ground_timeseries(d.e, buf, sizeof(buf)), SWMM_OK);
    EXPECT_STREQ(buf, "ground_ts");
    EXPECT_EQ(swmm_heat_set_sediment_ground_timeseries(d.e, "missing"), SWMM_ERR_BADPARAM);
    ASSERT_EQ(swmm_heat_set_sediment_ground_timeseries(d.e, ""), SWMM_OK);
    ASSERT_EQ(swmm_heat_get_sediment_ground_timeseries(d.e, buf, sizeof(buf)), SWMM_OK);
    EXPECT_STREQ(buf, "");
}

TEST(CapiGapHeat, ElementOverridesResolveOrAreRefused) {
    OpenedDeck d(writeHeatDeck("heat_over", kHeatCfg));
    ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
    ASSERT_EQ(overrideCount(d.e), 1); // BED_THICKNESS LINK C1
    int attr = -1, scope = -1;
    char name[64] = {};
    double v = 0;
    ASSERT_EQ(swmm_heat_get_element_override(d.e, 0, &attr, &scope, name, 64, &v), SWMM_OK);
    EXPECT_EQ(attr, SWMM_HEAT_ATTR_BED_THICKNESS);
    EXPECT_EQ(scope, SWMM_HEAT_SCOPE_LINK);
    EXPECT_STREQ(name, "C1");
    EXPECT_DOUBLE_EQ(v, 0.5);

    const auto& ov = cpp(d.e).context().heat_config.overrides;
    const int c1 = swmm_link_index(d.e, "C1");
    ASSERT_EQ(swmm_heat_set_element_override(d.e, SWMM_HEAT_ATTR_BED_THICKNESS,
                                             SWMM_HEAT_SCOPE_LINK, "C1", 0.75),
              SWMM_OK);
    EXPECT_EQ(overrideCount(d.e), 1); // updated in place
    ASSERT_GT(ov.sed_link.size(), static_cast<std::size_t>(c1));
    EXPECT_DOUBLE_EQ(ov.sed_link[c1].bed_thickness, 0.75);

    ASSERT_EQ(swmm_heat_set_element_override(d.e, SWMM_HEAT_ATTR_SHADE_FACTOR, SWMM_HEAT_SCOPE_TAG,
                                             "SHADED", 0.4),
              SWMM_OK);
    EXPECT_EQ(overrideCount(d.e), 2);

    // A global edit refreshes the per-link copies of non-overridden attributes.
    ASSERT_EQ(swmm_heat_set_sediment(d.e, SWMM_HEAT_SED_GROUND_DEPTH, 3.0), SWMM_OK);
    EXPECT_DOUBLE_EQ(ov.sed_link[c1].ground_depth, 3.0);
    EXPECT_DOUBLE_EQ(ov.sed_link[c1].bed_thickness, 0.75);

    // Refusals leave the rows as they were.
    EXPECT_EQ(swmm_heat_set_element_override(d.e, SWMM_HEAT_ATTR_BED_THICKNESS,
                                             SWMM_HEAT_SCOPE_NODE, "J1", 0.5),
              SWMM_ERR_BADPARAM);
    EXPECT_EQ(
        swmm_heat_set_element_override(d.e, SWMM_HEAT_ATTR_ALBEDO, SWMM_HEAT_SCOPE_LINK, "C1", 1.5),
        SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_heat_set_element_override(d.e, SWMM_HEAT_ATTR_ALBEDO, SWMM_HEAT_SCOPE_LINK,
                                             "NOPE", 0.5),
              SWMM_ERR_BADPARAM);
    EXPECT_EQ(overrideCount(d.e), 2);

    ASSERT_EQ(swmm_heat_remove_element_override(d.e, 0), SWMM_OK);
    ASSERT_EQ(swmm_heat_remove_element_override(d.e, 0), SWMM_OK);
    EXPECT_EQ(overrideCount(d.e), 0);
    EXPECT_TRUE(ov.sed_link.empty()) << "removing the last row left stale per-link copies";
    EXPECT_EQ(swmm_heat_remove_element_override(d.e, 0), SWMM_ERR_BADINDEX);
}

TEST(CapiGapHeat, EditsSurviveSaveAndReopen) {
    const fs::path inp = writeHeatDeck("heat_save", kHeatCfg);
    const fs::path saved = artifactDir() / "heat_save_out.inp";
    {
        OpenedDeck d(inp);
        ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
        ASSERT_EQ(swmm_heat_set_sediment(d.e, SWMM_HEAT_SED_DENSITY, 1800.0), SWMM_OK);
        ASSERT_EQ(swmm_heat_set_sediment(d.e, SWMM_HEAT_SED_INITIAL_TEMPERATURE, 11.0), SWMM_OK);
        ASSERT_EQ(swmm_heat_set_sediment_ground_timeseries(d.e, "ground_ts"), SWMM_OK);
        ASSERT_EQ(swmm_heat_set_element_override(d.e, SWMM_HEAT_ATTR_SHADE_FACTOR,
                                                 SWMM_HEAT_SCOPE_TAG, "SHADED", 0.4),
                  SWMM_OK);
        ASSERT_EQ(swmm_model_write(d.e, saved.string().c_str()), SWMM_OK)
            << swmm_get_last_error_msg(d.e);
    }
    OpenedDeck r(saved);
    ASSERT_EQ(r.rc, SWMM_OK) << swmm_get_last_error_msg(r.e);
    EXPECT_DOUBLE_EQ(sed(r.e, SWMM_HEAT_SED_DENSITY), 1800.0);
    EXPECT_DOUBLE_EQ(sed(r.e, SWMM_HEAT_SED_INITIAL_TEMPERATURE), 11.0);
    char buf[64] = {};
    ASSERT_EQ(swmm_heat_get_sediment_ground_timeseries(r.e, buf, sizeof(buf)), SWMM_OK);
    EXPECT_STREQ(buf, "ground_ts");
    EXPECT_EQ(overrideCount(r.e), 2);
}

// ---------------------------------------------------------------------------
// [2D_AQUIFER_LINKS]: conduit-bed rows had no count/get/add/remove.
// ---------------------------------------------------------------------------

#ifdef OPENSWMM_HAS_2D
namespace {

/**
 * @brief Build an aquifer/conduit authoring fixture with optional link rows.
 *
 * Copies rows without escaping or validation; no file IO or simulation occurs.
 *
 * @param[in] link_rows Raw 2D_AQUIFER_LINKS body; empty omits the section.
 * @return Owned ten-minute CMS deck with 100 mm/hr conduit loss and an eight-metre aquifer.
 */
std::string aquiferDeck(const std::string& link_rows) {
    std::string d =
        "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\n"
        "START_DATE 01/01/2026\nSTART_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 00:10:00\n"
        "REPORT_STEP 00:01:00\nROUTING_STEP 5\n\n"
        "[JUNCTIONS]\nJ1 -5.00 6.0 0 0 0\n\n[OUTFALLS]\nO1 -5.05 FREE NO\n\n"
        "[CONDUITS]\nC1 J1 O1 30.0 0.013 0 0 0\n\n[XSECTIONS]\nC1 CIRCULAR 0.5 0 0 0 1\n\n"
        "[LOSSES]\nC1 0 0 0 NO 100\n\n"
        "[COORDINATES]\nJ1 1.0 5.0\nO1 9.0 5.0\n\n"
        "[2D_OPTIONS]\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nMAX_TIMESTEP 5\nREPORT_2D NO\n\n"
        "[2D_VERTICES]\n0.0 0.0 0.0\n10.0 0.0 0.0\n10.0 10.0 0.0\n0.0 10.0 0.0\n\n"
        "[2D_TRIANGLES]\n0 1 2 0.03 0.0\n0 2 3 0.03 0.0\n\n"
        "[2D_AQUIFER_OPTIONS]\nCLOSURE CLOSED_FORM\nNODE_ENROLMENT ROWS\n\n"
        "[2D_AQUIFER]\n*  36.0  8.0  0.45  0.10  2.0  HG0 2.0\n\n";
    if (!link_rows.empty())
        d += "[2D_AQUIFER_LINKS]\n" + link_rows + "\n";
    return d + "[REPORT]\nINPUT NO\n";
}

/**
 * @brief Read the number of aquifer link rows through the public API.
 *
 * Ignores query status; callers compare the sentinel/count and query behavior separately.
 *
 * @param[in] e Borrowed engine handle passed unchanged to its count query.
 * @return Reported count, or initialized -1 if a rejected query leaves output unchanged.
 */
int linkCount(SWMM_Engine e) {
    int n = -1;
    swmm_gw2d_link_count(e, &n);
    return n;
}

} // namespace

TEST(CapiGapAquiferLinks, ParsedRowsReadAndEdit) {
    OpenedDeck d(
        writeDeck("aquifer_links.inp", aquiferDeck("C1 KC 2.5 DC 0.3 EXCHANGE NO\n").c_str()));
    ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
    ASSERT_EQ(linkCount(d.e), 1);
    char name[64] = {};
    double kc = -1, dc = -1;
    int exch = -1;
    ASSERT_EQ(swmm_gw2d_link_get(d.e, 0, name, 64, &kc, &dc, &exch), SWMM_OK);
    EXPECT_STREQ(name, "C1");
    EXPECT_DOUBLE_EQ(kc, 2.5);
    EXPECT_DOUBLE_EQ(dc, 0.3);
    EXPECT_EQ(exch, 0);

    EXPECT_EQ(swmm_gw2d_link_add(d.e, "C1", -1.0, 0.0, 1), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_gw2d_link_add(d.e, "", 1.0, 0.0, 1), SWMM_ERR_BADPARAM);
    ASSERT_EQ(swmm_gw2d_link_remove(d.e, 0), SWMM_OK);
    EXPECT_EQ(linkCount(d.e), 0);
    EXPECT_EQ(swmm_gw2d_link_remove(d.e, 0), SWMM_ERR_BADPARAM);
}

TEST(CapiGapAquiferLinks, AddedRowSurvivesSaveAndRuns) {
    const fs::path saved = artifactDir() / "aquifer_links_saved.inp";
    {
        OpenedDeck d(writeDeck("aquifer_links_add.inp", aquiferDeck("").c_str()));
        ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
        ASSERT_EQ(linkCount(d.e), 0);
        ASSERT_EQ(swmm_gw2d_link_add(d.e, "C1", 2.5, 0.3, 1), SWMM_OK);
        ASSERT_EQ(swmm_model_write(d.e, saved.string().c_str()), SWMM_OK)
            << swmm_get_last_error_msg(d.e);
        ASSERT_EQ(swmm_engine_initialize(d.e), SWMM_OK) << swmm_get_last_error_msg(d.e);
        EXPECT_EQ(swmm_gw2d_link_add(d.e, "C1", 1.0, 0.0, 1), SWMM_ERR_LIFECYCLE);
        EXPECT_EQ(swmm_gw2d_link_remove(d.e, 0), SWMM_ERR_LIFECYCLE);
    }
    OpenedDeck r(saved);
    ASSERT_EQ(r.rc, SWMM_OK) << swmm_get_last_error_msg(r.e);
    ASSERT_EQ(linkCount(r.e), 1);
    char name[64] = {};
    double kc = -1, dc = -1;
    int exch = -1;
    ASSERT_EQ(swmm_gw2d_link_get(r.e, 0, name, 64, &kc, &dc, &exch), SWMM_OK);
    EXPECT_STREQ(name, "C1");
    EXPECT_DOUBLE_EQ(kc, 2.5);
    EXPECT_DOUBLE_EQ(dc, 0.3);
    EXPECT_EQ(exch, 1);
}
#endif

// ---------------------------------------------------------------------------
// [2D_INITIAL_QUALITY] was read-only through the API (cell concentrations
// only) and [2D_BOUNDARY_QUALITY] write-only (runtime override, no getter):
// the authored rows now have count/get/set/remove.
// ---------------------------------------------------------------------------

#ifdef OPENSWMM_HAS_2D
namespace {

/**
 * @brief Copy the complete 2D example and append quality authoring sections.
 *
 * Reads ../../../../examples/2d_complete_example.inp relative to the working directory with
 * unchecked slurp and writes via unchecked writeText. Does not verify the base file or parse the
 * appended model.
 *
 * @param[in] stem Raw artifact stem below artifactDir; matching .inp is overwritten.
 * @param[in] extra Raw sections appended after a TSS mg/L pollutant declaration.
 * @return Owned input path, even if reading/writing failed.
 */
fs::path writeQuality2DDeck(const std::string& stem, const std::string& extra) {
    std::string deck = slurp("../../../../examples/2d_complete_example.inp");
    deck += "\n[POLLUTANTS]\nTSS MG/L 0 0 0 0 NO * 0 0 0\n\n" + extra;
    const fs::path inp = artifactDir() / (stem + ".inp");
    writeText(inp, deck);
    return inp;
}

/**
 * @brief Read the number of 2D initial-quality rows through the public API.
 *
 * Ignores query status; callers compare the sentinel/count and query behavior separately.
 *
 * @param[in] e Borrowed engine handle passed unchanged to its count query.
 * @return Reported count, or initialized -1 if a rejected query leaves output unchanged.
 */
int iqCount(SWMM_Engine e) {
    int n = -1;
    swmm_2d_initial_quality_count(e, &n);
    return n;
}
/**
 * @brief Read the number of 2D boundary-quality rows through the public API.
 *
 * Ignores query status; callers compare the sentinel/count and query behavior separately.
 *
 * @param[in] e Borrowed engine handle passed unchanged to its count query.
 * @return Reported count, or initialized -1 if a rejected query leaves output unchanged.
 */
int bqCount(SWMM_Engine e) {
    int n = -1;
    swmm_2d_boundary_quality_count(e, &n);
    return n;
}

} // namespace

TEST(CapiGap2DQuality, InitialQualityRows) {
    OpenedDeck d(writeQuality2DDeck("q2d_iq", "[2D_INITIAL_QUALITY]\n* TSS 5.0\nCELL 2 TSS 7.5\n"));
    ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
    ASSERT_EQ(iqCount(d.e), 2);
    int scope = -1, cell = -9;
    char tag[64] = {}, sp[64] = {};
    double c = -1;
    ASSERT_EQ(swmm_2d_get_initial_quality(d.e, 1, &scope, tag, 64, &cell, sp, 64, &c), SWMM_OK);
    EXPECT_EQ(scope, SWMM_2D_QUAL_SCOPE_CELL);
    EXPECT_EQ(cell, 1); // CELL 2 in the deck is 1-based
    EXPECT_STREQ(sp, "TSS");
    EXPECT_DOUBLE_EQ(c, 7.5);

    ASSERT_EQ(swmm_2d_set_initial_quality(d.e, SWMM_2D_QUAL_SCOPE_CELL, nullptr, 1, "TSS", 9.0),
              SWMM_OK);
    EXPECT_EQ(iqCount(d.e), 2); // same key replaces
    ASSERT_EQ(swmm_2d_set_initial_quality(d.e, SWMM_2D_QUAL_SCOPE_TAG, "east", -1, "TSS", 1.0),
              SWMM_OK);
    EXPECT_EQ(iqCount(d.e), 3);
    EXPECT_EQ(swmm_2d_set_initial_quality(d.e, SWMM_2D_QUAL_SCOPE_CELL, nullptr, 999, "TSS", 1.0),
              SWMM_ERR_BADINDEX);
    EXPECT_EQ(swmm_2d_set_initial_quality(d.e, SWMM_2D_QUAL_SCOPE_GLOBAL, nullptr, -1, "TSS", -1.0),
              SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_2d_set_initial_quality(d.e, SWMM_2D_QUAL_SCOPE_TAG, "", -1, "TSS", 1.0),
              SWMM_ERR_BADPARAM);
    ASSERT_EQ(swmm_2d_remove_initial_quality(d.e, 2), SWMM_OK);
    EXPECT_EQ(iqCount(d.e), 2);
    EXPECT_EQ(swmm_2d_remove_initial_quality(d.e, 5), SWMM_ERR_BADINDEX);
}

TEST(CapiGap2DQuality, InitialBedQualityRows) {
    OpenedDeck d(writeQuality2DDeck(
        "q2d_ibq", "[2D_INITIAL_BED_QUALITY]\n* TSS 2.0\nTAG vault TSS 4.0\nCELL 2 TSS 7.5\n"));
    ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
    int count = -1;
    ASSERT_EQ(swmm_2d_initial_bed_quality_count(d.e, &count), SWMM_OK);
    EXPECT_EQ(count, 3);
    int scope = -1, cell = -9;
    char tag[64] = {}, species[64] = {};
    double conc = -1;
    ASSERT_EQ(swmm_2d_get_initial_bed_quality(d.e, 1, &scope, tag, 64, &cell, species, 64, &conc),
              SWMM_OK);
    EXPECT_EQ(scope, SWMM_2D_QUAL_SCOPE_TAG);
    EXPECT_STREQ(tag, "vault");
    EXPECT_STREQ(species, "TSS");
    EXPECT_DOUBLE_EQ(conc, 4.0);

    ASSERT_EQ(swmm_2d_set_initial_bed_quality(d.e, SWMM_2D_QUAL_SCOPE_CELL, nullptr, 1, "TSS", 9.0),
              SWMM_OK);
    ASSERT_EQ(swmm_2d_initial_bed_quality_count(d.e, &count), SWMM_OK);
    EXPECT_EQ(count, 3); // same key replaces
    EXPECT_EQ(
        swmm_2d_set_initial_bed_quality(d.e, SWMM_2D_QUAL_SCOPE_CELL, nullptr, 999, "TSS", 1.0),
        SWMM_ERR_BADINDEX);
    EXPECT_EQ(
        swmm_2d_set_initial_bed_quality(d.e, SWMM_2D_QUAL_SCOPE_GLOBAL, nullptr, -1, "TSS", -1.0),
        SWMM_ERR_BADPARAM);
    ASSERT_EQ(swmm_2d_remove_initial_bed_quality(d.e, 0), SWMM_OK);
    EXPECT_EQ(swmm_2d_remove_initial_bed_quality(d.e, 9), SWMM_ERR_BADINDEX);
}

TEST(CapiGap2DQuality, BoundaryQualityRows) {
    OpenedDeck d(writeQuality2DDeck("q2d_bq", "[2D_BOUNDARY_QUALITY]\n0 2 TSS 12.0\n"));
    ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
    ASSERT_EQ(bqCount(d.e), 1);
    int cell = -1, edge = -1;
    char sp[64] = {};
    double c = -1;
    ASSERT_EQ(swmm_2d_get_boundary_quality(d.e, 0, &cell, &edge, sp, 64, &c), SWMM_OK);
    EXPECT_EQ(cell, 0);
    EXPECT_EQ(edge, 2);
    EXPECT_STREQ(sp, "TSS");
    EXPECT_DOUBLE_EQ(c, 12.0);
    ASSERT_EQ(swmm_2d_set_boundary_quality(d.e, 0, 2, "TSS", 3.0), SWMM_OK);
    EXPECT_EQ(bqCount(d.e), 1);
    ASSERT_EQ(swmm_2d_set_boundary_quality(d.e, 2, 2, "TSS", 4.0), SWMM_OK);
    EXPECT_EQ(bqCount(d.e), 2);
    EXPECT_EQ(swmm_2d_set_boundary_quality(d.e, 0, 7, "TSS", 1.0), SWMM_ERR_BADINDEX);
    EXPECT_EQ(swmm_2d_set_boundary_quality(d.e, 0, 2, "TSS", -1.0), SWMM_ERR_BADPARAM);
    ASSERT_EQ(swmm_2d_remove_boundary_quality(d.e, 0), SWMM_OK);
    EXPECT_EQ(bqCount(d.e), 1);
}

TEST(CapiGap2DQuality, EditsSurviveSaveAndAreRefusedAfterInitialize) {
    const fs::path saved = artifactDir() / "q2d_saved.inp";
    {
        OpenedDeck d(writeQuality2DDeck("q2d_save", ""));
        ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
        ASSERT_EQ(
            swmm_2d_set_initial_quality(d.e, SWMM_2D_QUAL_SCOPE_GLOBAL, nullptr, -1, "TSS", 5.0),
            SWMM_OK);
        ASSERT_EQ(
            swmm_2d_set_initial_bed_quality(d.e, SWMM_2D_QUAL_SCOPE_TAG, "vault", -1, "TSS", 2.5),
            SWMM_OK);
        ASSERT_EQ(swmm_2d_set_boundary_quality(d.e, 0, 2, "TSS", 12.0), SWMM_OK);
        ASSERT_EQ(swmm_model_write(d.e, saved.string().c_str()), SWMM_OK)
            << swmm_get_last_error_msg(d.e);
        ASSERT_EQ(swmm_options_set(d.e, "HEAT_TRANSPORT", "YES"), SWMM_OK);
        ASSERT_EQ(swmm_options_set_ext(d.e, "HEAT_MODEL", "COUPLED"), SWMM_OK);
        ASSERT_EQ(swmm_options_set_ext(d.e, "BED_HEAT_MODEL", "LOCAL_STORAGE"), SWMM_OK);
        ASSERT_EQ(swmm_engine_initialize(d.e), SWMM_OK) << swmm_get_last_error_msg(d.e);
        EXPECT_EQ(swmm_2d_set_boundary_quality(d.e, 0, 2, "TSS", 1.0), SWMM_ERR_LIFECYCLE);
        EXPECT_EQ(swmm_2d_remove_initial_bed_quality(d.e, 0), SWMM_ERR_LIFECYCLE);
        EXPECT_EQ(swmm_2d_remove_initial_quality(d.e, 0), SWMM_ERR_LIFECYCLE);
    }
    OpenedDeck r(saved);
    ASSERT_EQ(r.rc, SWMM_OK) << swmm_get_last_error_msg(r.e);
    EXPECT_EQ(iqCount(r.e), 1);
    EXPECT_EQ(bqCount(r.e), 1);
    int bed_count = -1;
    ASSERT_EQ(swmm_2d_initial_bed_quality_count(r.e, &bed_count), SWMM_OK);
    EXPECT_EQ(bed_count, 1);
    int bed_scope = -1;
    char bed_tag[64] = {}, bed_species[64] = {};
    double bed_conc = -1;
    ASSERT_EQ(swmm_2d_get_initial_bed_quality(r.e, 0, &bed_scope, bed_tag, sizeof bed_tag, nullptr,
                                              bed_species, sizeof bed_species, &bed_conc),
              SWMM_OK);
    EXPECT_EQ(bed_scope, SWMM_2D_QUAL_SCOPE_TAG);
    EXPECT_STREQ(bed_tag, "vault");
    EXPECT_STREQ(bed_species, "TSS");
    EXPECT_DOUBLE_EQ(bed_conc, 2.5);
}
#endif

// ---------------------------------------------------------------------------
// [MAP] DIMENSIONS/UNITS and the GUI annotation sections ([LABELS],
// [BACKDROP], [PROFILE], [PROFILES]) had no C API.
// ---------------------------------------------------------------------------

namespace {

/**
 * @brief Copy public spatial annotation text using a size query then fill.
 *
 * Assumes successful sizing returns need>=1 and the fill query succeeds consistently. The second
 * status is ignored; no retry or length validation occurs, so intended stable valid fixture data is
 * required.
 *
 * @param[in] e Borrowed engine handle.
 * @param[in] section Non-null public annotation section name.
 * @return Owned annotation without trailing NUL, or literal &lt;ERR&gt; if the initial size query
 *     rejects.
 */
std::string annotation(SWMM_Engine e, const char* section) {
    int need = 0;
    if (swmm_spatial_get_annotation(e, section, nullptr, 0, &need) != SWMM_OK)
        return "<ERR>";
    std::string buf(static_cast<std::size_t>(need), '\0');
    swmm_spatial_get_annotation(e, section, buf.data(), need, nullptr);
    buf.resize(static_cast<std::size_t>(need - 1));
    return buf;
}

const char* kMapExtra =
    "\n[MAP]\nDIMENSIONS 0.0 0.0 1000.0 500.0\nUnits Meters\n\n"
    "[LABELS]\n;;X Y Label\n100.0 200.0 \"Outfall structure\" \"\" \"Arial\" 10 0 0\n\n"
    "[PROFILES]\n\"profileA        \" C1 C2\n";

} // namespace

TEST(CapiGapSpatial, MapExtentAndUnits) {
    OpenedDeck d(writeDeck("map.inp", (std::string(kDeck1D) + kMapExtra).c_str()));
    ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
    double x1 = -1, y1 = -1, x2 = -1, y2 = -1;
    ASSERT_EQ(swmm_spatial_get_map_dimensions(d.e, &x1, &y1, &x2, &y2), SWMM_OK);
    EXPECT_DOUBLE_EQ(x2, 1000.0);
    EXPECT_DOUBLE_EQ(y2, 500.0);
    char u[32] = {};
    ASSERT_EQ(swmm_spatial_get_map_units(d.e, u, sizeof(u)), SWMM_OK);
    EXPECT_STREQ(u, "METERS");
    ASSERT_EQ(swmm_spatial_set_map_dimensions(d.e, -10, -20, 30, 40), SWMM_OK);
    ASSERT_EQ(swmm_spatial_set_map_units(d.e, "feet"), SWMM_OK);
    EXPECT_EQ(cpp(d.e).context().spatial.map_units, "FEET");
    EXPECT_EQ(swmm_spatial_set_map_dimensions(d.e, NAN, 0, 1, 1), SWMM_ERR_BADPARAM);
    EXPECT_DOUBLE_EQ(cpp(d.e).context().spatial.map_x1, -10.0);
}

TEST(CapiGapSpatial, AnnotationSectionsReadWriteAndSurviveSave) {
    const fs::path saved = artifactDir() / "map_saved.inp";
    {
        OpenedDeck d(writeDeck("annot.inp", (std::string(kDeck1D) + kMapExtra).c_str()));
        ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
        const std::string labels = annotation(d.e, "labels"); // case-insensitive
        EXPECT_NE(labels.find("\"Outfall structure\""), std::string::npos) << labels;
        EXPECT_NE(annotation(d.e, "PROFILES").find("\"profileA        \""), std::string::npos);
        EXPECT_EQ(annotation(d.e, "BACKDROP"), "");
        EXPECT_EQ(annotation(d.e, "JUNCTIONS"), "<ERR>"); // not an annotation section

        ASSERT_EQ(swmm_spatial_set_annotation(d.e, "BACKDROP",
                                              "DIMENSIONS 0 0 1000 500\nFILE \"Site Post.jpg\"\n"),
                  SWMM_OK);
        ASSERT_EQ(swmm_spatial_set_annotation(d.e, "LABELS", ""), SWMM_OK); // removes
        EXPECT_EQ(annotation(d.e, "LABELS"), "");
        EXPECT_EQ(swmm_spatial_set_annotation(d.e, "OPTIONS", "x"), SWMM_ERR_BADPARAM);
        ASSERT_EQ(swmm_spatial_set_map_dimensions(d.e, -10, -20, 30, 40), SWMM_OK);
        ASSERT_EQ(swmm_model_write(d.e, saved.string().c_str()), SWMM_OK);
    }
    OpenedDeck r(saved);
    ASSERT_EQ(r.rc, SWMM_OK) << swmm_get_last_error_msg(r.e);
    EXPECT_EQ(annotation(r.e, "BACKDROP"), "DIMENSIONS 0 0 1000 500\nFILE \"Site Post.jpg\"");
    EXPECT_EQ(annotation(r.e, "LABELS"), "");
    EXPECT_NE(annotation(r.e, "PROFILES").find("profileA"), std::string::npos)
        << "the [PROFILES] spelling must survive";
    double x1 = 0, y2 = 0;
    ASSERT_EQ(swmm_spatial_get_map_dimensions(r.e, &x1, nullptr, nullptr, &y2), SWMM_OK);
    EXPECT_DOUBLE_EQ(x1, -10.0);
    EXPECT_DOUBLE_EQ(y2, 40.0);
}

// ---------------------------------------------------------------------------
// SAVE HOTSTART with an active 2D surface: a SWMM 5 (LEGACY) file cannot hold
// it. save_legacy_routing refuses one, but the end-of-run row is written after
// teardown has made the surface inactive, so the refusal never fired and a
// SWMM 5 file without the surface was written in silence. An explicit LEGACY
// row is now refused at start; a row without a keyword is native on a 2D model
// and holds the surface (V20), and a NATIVE row runs as before.
// ---------------------------------------------------------------------------

#ifdef OPENSWMM_HAS_2D
namespace {
/// Scoped OPENSWMM_2D_BACKEND override, restored on destruction.
struct SurfaceBackendOverride {
    bool present = false;
    std::string previous;
    explicit SurfaceBackendOverride(const char* value) {
        if (const char* old = std::getenv("OPENSWMM_2D_BACKEND")) {
            present = true;
            previous = old;
        }
        set(value);
    }
    ~SurfaceBackendOverride() { set(present ? previous.c_str() : nullptr); }
    static void set(const char* value) {
#ifdef _WIN32
        _putenv_s("OPENSWMM_2D_BACKEND", value ? value : "");
#else
        if (value)
            setenv("OPENSWMM_2D_BACKEND", value, 1);
        else
            unsetenv("OPENSWMM_2D_BACKEND");
#endif
    }
};
} // namespace

TEST(CapiGap2DHotstart, SurfaceWaterResumesFromANativeHotStart) {
    // Working directory is tests/unit/engine/data. On the CPU marcher and, where the OpenMP
    // plugin is available, on the plugin: a row without a keyword writes the native file with
    // the surface, and the continuation's initial 2D storage is the save's final storage.
    const std::string base = slurp("../../../../examples/2d_complete_example.inp");
    ASSERT_FALSE(base.empty());
    for (const char* backend : {"cpu", "omp"}) {
        SurfaceBackendOverride select(backend);
        const fs::path hsf = artifactDir() / (std::string("surface_2d_resume_") + backend + ".hsf");
        fs::remove(hsf);
        double final_storage = 0.0;
        bool plugin_available = true;
        {
            const fs::path inp =
                artifactDir() / (std::string("surface_2d_resume_save_") + backend + ".inp");
            writeText(inp, base + "\n[FILES]\nSAVE HOTSTART \"" + hsf.generic_string() + "\"\n");
            OpenedDeck d(inp);
            ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
            ASSERT_EQ(swmm_engine_initialize(d.e), SWMM_OK) << swmm_get_last_error_msg(d.e);
            ASSERT_EQ(swmm_engine_start(d.e, 0), SWMM_OK)
                << backend << ": " << swmm_get_last_error_msg(d.e);
            SWMM_2DRunStats stats{};
            ASSERT_EQ(swmm_2d_get_run_stats(d.e, &stats), SWMM_OK);
            plugin_available = std::string(stats.backend).find("omp") == 0;
            double elapsed = 0.0;
            int status = SWMM_OK;
            do {
                status = swmm_engine_step(d.e, &elapsed);
            } while (status == SWMM_OK && elapsed > 0.0);
            ASSERT_EQ(status, SWMM_OK) << swmm_get_last_error_msg(d.e);
            ASSERT_EQ(swmm_engine_end(d.e), SWMM_OK) << swmm_get_last_error_msg(d.e);
            final_storage = cpp(d.e).context().mass_balance_2d.final_storage;
        }
        if (std::string(backend) == "omp" && !plugin_available) {
            std::cout << "[  SKIPPED ] OpenMP plugin unavailable for the resume case\n";
            continue;
        }
        std::string stamp(14, '\0');
        std::ifstream(hsf, std::ios::binary).read(stamp.data(), 14);
        ASSERT_EQ(stamp, "OPENSWMM_HS_V1")
            << backend << ": the row without a keyword did not write a native file";
        EXPECT_GT(final_storage, 0.0) << backend;
        {
            const fs::path inp =
                artifactDir() / (std::string("surface_2d_resume_use_") + backend + ".inp");
            writeText(inp, base + "\n[FILES]\nUSE HOTSTART \"" + hsf.generic_string() + "\"\n");
            OpenedDeck d(inp);
            ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
            ASSERT_EQ(swmm_engine_initialize(d.e), SWMM_OK) << swmm_get_last_error_msg(d.e);
            ASSERT_EQ(swmm_engine_start(d.e, 0), SWMM_OK)
                << backend << ": " << swmm_get_last_error_msg(d.e);
            const auto& mb = cpp(d.e).context().mass_balance_2d;
            EXPECT_NEAR(mb.init_storage, final_storage, 1e-9 * std::max(1.0, final_storage))
                << backend << ": the continuation did not resume the surface water";
            double elapsed = 0.0;
            ASSERT_EQ(swmm_engine_step(d.e, &elapsed), SWMM_OK) << swmm_get_last_error_msg(d.e);
            ASSERT_EQ(swmm_engine_end(d.e), SWMM_OK) << swmm_get_last_error_msg(d.e);
        }
    }
}

TEST(CapiGap2DHotstart, SurfaceWaterResumesFromARestartRecord) {
    // [RESTART]: a record holds the native hot start bytes, so a model without an aquifer
    // records its surface (V20), and a run that starts from the record with MODE
    // INITIAL_CONDITIONS resumes it. (CONTINUE needs the engine checkpoint, which attaches
    // through the CPU marcher only.)
    const std::string base = slurp("../../../../examples/2d_complete_example.inp");
    ASSERT_FALSE(base.empty());
    const fs::path h5 = artifactDir() / "surface_2d_restart.h5";
    fs::remove(h5);
    double final_storage = 0.0;
    {
        const fs::path inp = artifactDir() / "surface_2d_restart_record.inp";
        writeText(inp, base + "\n[RESTART]\nRECORD_FILE \"" + h5.generic_string() +
                           "\"\nRECORD_FORMAT HDF5\nRECORD_AT END\n");
        OpenedDeck d(inp);
        ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
        ASSERT_EQ(swmm_engine_initialize(d.e), SWMM_OK) << swmm_get_last_error_msg(d.e);
        ASSERT_EQ(swmm_engine_start(d.e, 0), SWMM_OK) << swmm_get_last_error_msg(d.e);
        double elapsed = 0.0;
        int status = SWMM_OK;
        do {
            status = swmm_engine_step(d.e, &elapsed);
        } while (status == SWMM_OK && elapsed > 0.0);
        ASSERT_EQ(status, SWMM_OK) << swmm_get_last_error_msg(d.e);
        ASSERT_EQ(swmm_engine_end(d.e), SWMM_OK) << swmm_get_last_error_msg(d.e);
        final_storage = cpp(d.e).context().mass_balance_2d.final_storage;
    }
    ASSERT_TRUE(fs::exists(h5)) << "the END record was not written";
    EXPECT_GT(final_storage, 0.0);
    {
        const fs::path inp = artifactDir() / "surface_2d_restart_use.inp";
        writeText(inp, base + "\n[RESTART]\nSOURCE_FILE \"" + h5.generic_string() +
                           "\"\nSOURCE_RECORD LATEST\nMODE INITIAL_CONDITIONS\n");
        OpenedDeck d(inp);
        ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
        ASSERT_EQ(swmm_engine_initialize(d.e), SWMM_OK) << swmm_get_last_error_msg(d.e);
        ASSERT_EQ(swmm_engine_start(d.e, 0), SWMM_OK) << swmm_get_last_error_msg(d.e);
        EXPECT_NEAR(cpp(d.e).context().mass_balance_2d.init_storage, final_storage,
                    1e-9 * std::max(1.0, final_storage))
            << "the restart record did not resume the surface water";
        ASSERT_EQ(swmm_engine_end(d.e), SWMM_OK) << swmm_get_last_error_msg(d.e);
    }
}

TEST(CapiGap2DHotstart, Swmm5RowsAreRefusedAtStartWithAnActiveSurface) {
    // Working directory is tests/unit/engine/data.
    const std::string base = slurp("../../../../examples/2d_complete_example.inp");
    ASSERT_FALSE(base.empty());
    const fs::path hsf = artifactDir() / "surface_2d.hsf";
    for (const std::string keyword : {" LEGACY"}) {
        fs::remove(hsf);
        const fs::path inp = artifactDir() / "surface_2d_hotstart.inp";
        writeText(inp, base + "\n[FILES]\nSAVE HOTSTART \"" + hsf.generic_string() + "\"" +
                           keyword + "\n");
        OpenedDeck d(inp);
        ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
        ASSERT_EQ(swmm_engine_initialize(d.e), SWMM_OK) << swmm_get_last_error_msg(d.e);
        ASSERT_TRUE(cpp(d.e).surfaceRouter2D().isActive());
        EXPECT_EQ(swmm_engine_start(d.e, 0), SWMM_ERR_HOTSTART)
            << "row keyword '" << keyword << "'";
        EXPECT_NE(std::string(swmm_get_last_error_msg(d.e)).find("active 2D surface"),
                  std::string::npos)
            << swmm_get_last_error_msg(d.e);
        EXPECT_FALSE(fs::exists(hsf)) << "row keyword '" << keyword << "'";
    }

    fs::remove(hsf);
    const fs::path inp = artifactDir() / "surface_2d_hotstart_native.inp";
    writeText(inp, base + "\n[FILES]\nSAVE HOTSTART \"" + hsf.generic_string() + "\" NATIVE\n");
    {
        OpenedDeck d(inp);
        ASSERT_EQ(d.rc, SWMM_OK) << swmm_get_last_error_msg(d.e);
        ASSERT_EQ(swmm_engine_initialize(d.e), SWMM_OK) << swmm_get_last_error_msg(d.e);
        ASSERT_EQ(swmm_engine_start(d.e, 0), SWMM_OK) << swmm_get_last_error_msg(d.e);
        ASSERT_EQ(swmm_engine_end(d.e), SWMM_OK) << swmm_get_last_error_msg(d.e);
    }
    std::string stamp(14, '\0');
    std::ifstream(hsf, std::ios::binary).read(stamp.data(), 14);
    EXPECT_EQ(stamp, "OPENSWMM_HS_V1") << "the NATIVE row did not write a native file";
}
#endif

/*
 * test_sentinel_parity.cpp
 *
 * Input sentinels and defaults that legacy EPA SWMM gives a special meaning
 * (`*` placeholders, zero-means-default values, read-time clamps) and the
 * name/number checks legacy applies to the same rows. Every expectation below
 * was confirmed by running the fixture through the legacy engine.
 *
 *   [GROUNDWATER]  Egwt `*` (first character only) = receiving node invert;
 *                  -99 is a LITERAL elevation, not a sentinel; undefined
 *                  subcatchment/aquifer/node = ERROR 209; non-numeric = 211;
 *                  rows may precede the sections they reference; [GWF]
 *                  naming an undefined subcatchment = ERROR 209.
 *   [INFILTRATION] Horton DryTime 0 = TINY (infil.c:349), not "no recovery".
 *   [LID_USAGE]    RptFile `*` = no report file; Number 0 = unit not added.
 *   [DIVIDERS]     DivLink `*` = ERROR 136; undefined link = ERROR 209.
 *   [OUTLETS]      negative crest under LINK_OFFSETS DEPTH clamps to 0.
 *   [TEMPERATURE]  FILE start date (`*` = none) shifts the file days read;
 *                  a day missing one of Tmin/Tmax keeps that one's last value.
 *   [RAINGAGES]    FILE start date skips records dated earlier.
 *   [ORIFICES]/[WEIRS] a section shape the type's equation does not use, or
 *                  no [XSECTIONS] row = ERROR 143.
 *   [XSECTIONS]    conduit Barrels below 1 or non-numeric = ERROR 211, also
 *                  when the row precedes [CONDUITS]; not read for IRREGULAR.
 *
 * Fixtures live in tests/unit/engine/data/ (the test's WORKING_DIRECTORY).
 */

/**
 * @file      test_sentinel_parity.cpp
 * @brief     Tests for sentinel parity.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_climate.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_nodes.h>
#include <openswmm/engine/openswmm_forcing.h>
#include <openswmm/engine/openswmm_gages.h>
#include <openswmm/engine/openswmm_infrastructure.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_subcatchments.h>

namespace {

constexpr double kMissing = -1.0e10;

/**
 * @brief Collect an entire fixture file into owned text.
 *
 * Uses ordinary text mode and its platform newline rules. The local stream closes on return; no
 * model state is touched and no borrowed buffer is returned. Default stream exception settings
 * apply; allocation exceptions may propagate.
 *
 * @param[in] path Borrowed input filename used for this synchronous open/read.
 * @return Owned string collected from the stream; empty can mean an empty file or failure to open.
 *     Partial read failures have no separate status.
 */
std::string read_file(const std::string& path) {
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

/**
 * @brief Check a case-sensitive text fragment without modifying either string.
 *
 * @param[in] hay Borrowed text to search.
 * @param[in] needle Borrowed substring; an empty substring always matches.
 * @return True when std::string::find locates needle, false otherwise.
 */
bool contains(const std::string& hay, const std::string& needle) {
    return hay.find(needle) != std::string::npos;
}

// Open a deck; on success run it to completion and write the report. Returns
// the open() code and the report text.
/**
 * @brief Attempt a sentinel deck run and return its open status plus report text.
 *
 * On successful open/init/start, steps until failure/completion then ends/reports. Closes the
 * created handle but does not destroy it, so this helper does not release all native allocation
 * ownership. Missing/unreadable report yields empty text via read_file; no progress callback is
 * used.
 *
 * @param[in] stem Readable model path stem, without extension; same-stem .rpt/.out artifacts may be
 *     overwritten.
 * @param[out] rpt_text Replaced by available same-stem report contents, even after lifecycle
 *     failure.
 * @return Raw engine_open status only; later initialize/start/step/end/report failures are not
 *     reflected in this return.
 */
int run_model(const std::string& stem, std::string& rpt_text) {
    const std::string inp = stem + ".inp", rpt = stem + ".rpt", out = stem + ".out";
    SWMM_Engine e = swmm_engine_create();
    const int rc = swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr);
    if (rc == SWMM_OK && swmm_engine_initialize(e) == SWMM_OK &&
        swmm_engine_start(e, 1) == SWMM_OK) {
        double elapsed = 0.0;
        while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
        }
        swmm_engine_end(e);
        swmm_engine_report(e);
    }
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    rpt_text = read_file(rpt);
    return rc;
}

// Open only (no run) for property assertions. Caller closes.
/**
 * @brief Open a sentinel deck without initialization for property inspection.
 *
 * Records an EXPECT_EQ success diagnostic including report text. Does not check creation separately
 * or start/advance; same-stem report/output paths are passed to open.
 *
 * @param[in] stem Readable model path stem, without extension; same-stem .rpt/.out artifacts may be
 *     overwritten.
 * @return Created engine handle even after a nonfatal open failure; caller owns close/destroy
 *     responsibility.
 */
SWMM_Engine open_only(const std::string& stem) {
    SWMM_Engine e = swmm_engine_create();
    const std::string inp = stem + ".inp", rpt = stem + ".rpt", out = stem + ".out";
    EXPECT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), SWMM_OK)
        << read_file(rpt);
    return e;
}

/**
 * @brief Read the groundwater receiving-elevation parameter for one subcatchment.
 *
 * Uses nonfatal lookup/API expectations and discards the other seven parameters. Preserves
 * literal/sentinel values supplied by the API; no extra interpretation or conversion occurs.
 *
 * @param[in] e Live opened native engine with groundwater parameters.
 * @param[in] subcatch Non-null existing subcatchment identifier.
 * @return Eighth groundwater parameter in the API model/display elevation units, or zero if the
 *     getter leaves the initialized array unchanged.
 */
double egwt_of(SWMM_Engine e, const char* subcatch) {
    const int s = swmm_subcatch_index(e, subcatch);
    EXPECT_GE(s, 0);
    double v[8] = {};
    EXPECT_EQ(
        swmm_subcatch_get_gw_params(e, s, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]),
        SWMM_OK);
    return v[7];
}

/**
 * @brief Run a sentinel fixture and sample S1's accumulated runoff volume.
 *
 * Short-circuits open/init/start, then steps until failure/completion and samples before end.
 * Ignores getter/end/close statuses, closes but does not destroy the created handle. A partial run
 * may therefore return partial statistics without a distinct failure flag.
 *
 * @param[in] stem Readable model path stem, without extension; same-stem .rpt/.out artifacts may be
 *     overwritten.
 * @return S1 runoff-statistic volume in API display volume units (fixture US decks), initially -1
 *     if no successful lifecycle/getter assignment.
 */
double runoff_volume(const std::string& stem) {
    SWMM_Engine e = swmm_engine_create();
    const std::string inp = stem + ".inp", rpt = stem + ".rpt", out = stem + ".out";
    double vol = -1.0;
    if (swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr) == SWMM_OK &&
        swmm_engine_initialize(e) == SWMM_OK && swmm_engine_start(e, 0) == SWMM_OK) {
        double elapsed = 0.0;
        while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
        }
        swmm_subcatch_get_stat_runoff_vol(e, swmm_subcatch_index(e, "S1"), &vol);
        swmm_engine_end(e);
    }
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return vol;
}

// Run to the first step at or past `days` elapsed and return the air
// temperature there (deg F).
/**
 * @brief Sample air temperature at the first available step reaching the requested time.
 *
 * Steps until failure, completion or elapsed>=days, then samples/end/closes; no interpolation to
 * exact target occurs. Lifecycle/getter statuses have no separate result beyond the initial
 * sentinel. Created handle is closed but not destroyed.
 *
 * @param[in] stem Readable model path stem, without extension; same-stem .rpt/.out artifacts may be
 *     overwritten.
 * @param[in] days Target elapsed time in days; intended within the simulation window.
 * @return API air temperature in degrees F for these US fixtures, initially -1e30 if the run/getter
 *     does not assign it.
 */
double temperature_at(const std::string& stem, double days) {
    SWMM_Engine e = swmm_engine_create();
    const std::string inp = stem + ".inp", rpt = stem + ".rpt", out = stem + ".out";
    double temp = -1.0e30;
    if (swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr) == SWMM_OK &&
        swmm_engine_initialize(e) == SWMM_OK && swmm_engine_start(e, 0) == SWMM_OK) {
        double elapsed = 0.0;
        while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0 && elapsed < days) {
        }
        swmm_climate_get_temperature(e, &temp);
        swmm_engine_end(e);
    }
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return temp;
}

/**
 * @brief Read the opened G1 rainfall-series count in a sentinel deck.
 *
 * Uses open_only and a nonfatal getter expectation, then closes the handle without destroying it.
 * Does not initialize a model or consume rainfall records.
 *
 * @param[in] stem Readable model path stem, without extension; same-stem .rpt/.out artifacts may be
 *     overwritten.
 * @return API series count, initially -1 when retrieval does not assign it.
 */
int rain_series_count(const std::string& stem) {
    SWMM_Engine e = open_only(stem);
    int n = -1;
    EXPECT_EQ(swmm_gage_get_rainfall_series_count(e, swmm_gage_index(e, "G1"), &n), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return n;
}

// Re-write the opened deck and return the text of the written file.
/**
 * @brief Write an opened sentinel model to a new input file and collect its text.
 *
 * Uses nonfatal open/write expectations and closes but does not destroy the handle; still reads the
 * destination after write failure. Overwrites the rewritten input, leaving the original deck
 * unchanged.
 *
 * @param[in] stem Readable model path stem, without extension; same-stem .rpt/.out artifacts may be
 *     overwritten.
 * @return Owned available text from stem_rewritten.inp, empty/partial when writing/reading fails.
 */
std::string rewritten(const std::string& stem) {
    SWMM_Engine e = open_only(stem);
    const std::string path = stem + "_rewritten.inp";
    EXPECT_EQ(swmm_model_write(e, path.c_str()), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return read_file(path);
}

} // namespace

// ---------------------------------------------------------------------------
// [GROUNDWATER]
// ---------------------------------------------------------------------------

TEST(SentinelParityGroundwater, EgwtStarIsMissing) {
    SWMM_Engine e = open_only("sentinel_gw_egwt_star");
    EXPECT_EQ(egwt_of(e, "S1"), kMissing);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

// legacy gwater.c:240 tests only the first character: `*tok[m] != '*'`.
TEST(SentinelParityGroundwater, EgwtStarPrefixIsMissing) {
    SWMM_Engine e = open_only("sentinel_gw_egwt_star_prefix");
    EXPECT_EQ(egwt_of(e, "S1"), kMissing);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

// -99 is not a sentinel in either engine: it is an elevation of -99.
TEST(SentinelParityGroundwater, EgwtMinus99IsLiteralElevation) {
    SWMM_Engine e = open_only("sentinel_gw_egwt_minus99");
    EXPECT_EQ(egwt_of(e, "S1"), -99.0);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

// [GROUNDWATER] ahead of [SUBCATCHMENTS], [AQUIFERS] and [JUNCTIONS]: legacy
// counts every object before reading any row, so the references resolve.
TEST(SentinelParityGroundwater, RowBeforeReferencedSectionsResolves) {
    SWMM_Engine e = open_only("sentinel_gw_forward_refs");
    const int s = swmm_subcatch_index(e, "S1");
    ASSERT_GE(s, 0);
    int aq = -1, nd = -1;
    EXPECT_EQ(swmm_subcatch_get_aquifer(e, s, &aq), SWMM_OK);
    EXPECT_EQ(swmm_subcatch_get_gw_node(e, s, &nd), SWMM_OK);
    EXPECT_GE(aq, 0);
    EXPECT_EQ(nd, swmm_node_index(e, "J1"));
    EXPECT_EQ(egwt_of(e, "S1"), kMissing);
    char expr[64] = {};
    EXPECT_EQ(swmm_subcatch_get_gwf_expression(e, s, SWMM_GWF_LATERAL, expr, sizeof(expr)),
              SWMM_OK);
    EXPECT_STREQ(expr, "0.001*HGW");
    EXPECT_DOUBLE_EQ(
        [&] {
            double v[8] = {};
            swmm_subcatch_get_gw_params(e, s, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6],
                                        &v[7]);
            return v[1];
        }(),
        0.1);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

TEST(SentinelParityGroundwater, UndefinedAquiferIs209) {
    std::string rpt;
    EXPECT_NE(run_model("sentinel_gw_unknown_aquifer", rpt), SWMM_OK);
    EXPECT_TRUE(contains(rpt, "ERROR 209")) << rpt;
    EXPECT_TRUE(contains(rpt, "NOAQ")) << rpt;
}

TEST(SentinelParityGroundwater, UndefinedNodeIs209) {
    std::string rpt;
    EXPECT_NE(run_model("sentinel_gw_unknown_node", rpt), SWMM_OK);
    EXPECT_TRUE(contains(rpt, "ERROR 209")) << rpt;
    EXPECT_TRUE(contains(rpt, "NONODE")) << rpt;
}

TEST(SentinelParityGroundwater, UndefinedSubcatchmentIs209) {
    std::string rpt;
    EXPECT_NE(run_model("sentinel_gw_unknown_subcatch", rpt), SWMM_OK);
    EXPECT_TRUE(contains(rpt, "ERROR 209")) << rpt;
    EXPECT_TRUE(contains(rpt, "NOSUB")) << rpt;
}

// legacy gwater_readFlowExpression (gwater.c:299).
TEST(SentinelParityGroundwater, GwfUndefinedSubcatchmentIs209) {
    std::string rpt;
    EXPECT_NE(run_model("sentinel_gw_gwf_unknown_subcatch", rpt), SWMM_OK);
    EXPECT_TRUE(contains(rpt, "ERROR 209")) << rpt;
    EXPECT_TRUE(contains(rpt, "NOSUB")) << rpt;
}

TEST(SentinelParityGroundwater, NonNumericFieldIs211) {
    std::string rpt;
    EXPECT_NE(run_model("sentinel_gw_bad_number", rpt), SWMM_OK);
    EXPECT_TRUE(contains(rpt, "ERROR 211")) << rpt;
    EXPECT_TRUE(contains(rpt, "abc")) << rpt;
}

// ---------------------------------------------------------------------------
// [ORIFICES] / [WEIRS] cross-section shape
// ---------------------------------------------------------------------------

// legacy orifice_validate / weir_validate: an orifice must be CIRCULAR or
// RECT_CLOSED; TRANSVERSE, SIDEFLOW and ROADWAY weirs RECT_OPEN, V-NOTCH
// TRIANGULAR and TRAPEZOIDAL TRAPEZOIDAL. A regulator with no [XSECTIONS] row
// is refused as well. v6 ran them all, a V-notch weir on RECT_OPEN with no flow.
TEST(SentinelParityRegulators, ShapeTheEquationDoesNotUseIs143) {
    std::string rpt;
    EXPECT_NE(run_model("sentinel_regulator_shape_invalid", rpt), SWMM_OK);
    for (const char* link :
         {"OR_OPEN", "OR_TRI", "OR_NONE", "W_CIRC", "W_SIDE", "W_VRECT", "W_TRECT", "W_NONE"})
        EXPECT_TRUE(contains(rpt, std::string("ERROR 143: Regulator ") + link +
                                      " has invalid cross-section shape."))
            << link << "\n"
            << rpt;
}

TEST(SentinelParityRegulators, EveryTypeOnItsOwnShapeOpens) {
    std::string rpt;
    EXPECT_EQ(run_model("sentinel_regulator_shape_valid", rpt), SWMM_OK) << rpt;
    EXPECT_FALSE(contains(rpt, "ERROR")) << rpt;
}

// A row whose Geom1 is 0 on an allowed shape: the [XSECTIONS] handler reports
// the cross section (ERROR 119, legacy's only message, since it stops reading
// there). The shape check (ERROR 143) is a validation check, which legacy and
// v6 run only on clean input (E3.3, benchmarks issue #7).
TEST(SentinelParityRegulators, Geom1ZeroOnAnAllowedShapeReportsOnlyTheCrossSection) {
    std::string rpt;
    EXPECT_NE(run_model("sentinel_regulator_geom1_zero", rpt), SWMM_OK);
    EXPECT_TRUE(contains(
        rpt, "ERROR 119: invalid cross section for Link W_TR in [XSECTIONS] (Geom1 0 must be > 0)"))
        << rpt;
    EXPECT_FALSE(contains(rpt, "ERROR 143: Regulator")) << rpt;
}

// The programmatic builder reaches the same check through swmm_finalize_model,
// which runs resolve_cross_references and then fails the finalize on any
// recorded error, as a file open does.
TEST(SentinelParityRegulators, BuiltOrificeOnAnOpenShapeFailsFinalizeWith143) {
    for (const bool allowed : {false, true}) {
        SWMM_Engine e = swmm_engine_new();
        ASSERT_NE(e, nullptr);
        ASSERT_EQ(swmm_node_add(e, "J1", SWMM_NODE_JUNCTION), SWMM_OK);
        ASSERT_EQ(swmm_node_add(e, "O1", SWMM_NODE_OUTFALL), SWMM_OK);
        ASSERT_EQ(swmm_node_set_invert_elev(e, 0, 10.0), SWMM_OK);
        ASSERT_EQ(swmm_node_set_max_depth(e, 0, 5.0), SWMM_OK);
        ASSERT_EQ(swmm_node_set_invert_elev(e, 1, 9.0), SWMM_OK);
        ASSERT_EQ(swmm_link_add(e, "OR1", SWMM_LINK_ORIFICE), SWMM_OK);
        ASSERT_EQ(swmm_link_set_nodes(e, 0, 0, 1), SWMM_OK);
        ASSERT_EQ(swmm_link_set_xsect(e, 0, allowed ? SWMM_XSECT_CIRCULAR : SWMM_XSECT_RECT_OPEN,
                                      1.0, 2.0, 0.0, 0.0),
                  SWMM_OK);
        const int rc = swmm_finalize_model(e);
        std::string errors;
        for (int i = 0; i < swmm_get_error_count(e); ++i)
            if (const char* m = swmm_get_error_at(e, i))
                errors += std::string(m) + "\n";
        if (allowed) {
            EXPECT_EQ(rc, SWMM_OK) << errors;
            EXPECT_FALSE(contains(errors, "ERROR 143")) << errors;
        } else {
            EXPECT_NE(rc, SWMM_OK) << errors;
            EXPECT_TRUE(
                contains(errors, "ERROR 143: Regulator OR1 has invalid cross-section shape."))
                << errors;
        }
        swmm_engine_close(e);
        swmm_engine_destroy(e);
    }
}

// [XSECTIONS] Barrels
// ---------------------------------------------------------------------------

// legacy link.c reads a conduit's Barrels with atoi and stops with ERROR 211
// when the count is not positive. v6 kept the default 1 without a message.
TEST(SentinelParityXsections, BarrelsBelowOneIs211) {
    for (const char* stem :
         {"sentinel_xsect_barrels_zero", "sentinel_xsect_barrels_text",
          "sentinel_xsect_barrels_fraction", "sentinel_xsect_barrels_negative_before_conduit"}) {
        std::string rpt;
        EXPECT_NE(run_model(stem, rpt), SWMM_OK) << stem;
        EXPECT_TRUE(contains(rpt, "ERROR 211")) << stem << "\n" << rpt;
        EXPECT_TRUE(contains(rpt, "Barrels of link C1")) << stem << "\n" << rpt;
    }
}

// legacy returns before the Barrels item for IRREGULAR (and STREET) sections,
// so a bad count there runs with one barrel instead of stopping.
TEST(SentinelParityXsections, IrregularBarrelsZeroKeepsOneBarrel) {
    const std::string stem = "sentinel_xsect_barrels_irregular_zero";
    const std::string inp = stem + ".inp", rpt = stem + ".rpt", out = stem + ".out";
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), SWMM_OK);
    int barrels = 0;
    EXPECT_EQ(swmm_link_get_barrels(e, swmm_link_index(e, "C1"), &barrels), SWMM_OK);
    EXPECT_EQ(barrels, 1);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

// ---------------------------------------------------------------------------
// [INFILTRATION] Horton DryTime = 0
// ---------------------------------------------------------------------------

// legacy infil.c:349 replaces a zero drying time with TINY (1e-6 days), so the
// capacity recovers almost at once; it does not switch recovery off.
TEST(SentinelParityInfiltration, HortonDryTimeZeroIsTiny) {
    const double v0 = runoff_volume("sentinel_horton_drytime0");
    const double vtiny = runoff_volume("sentinel_horton_drytime_tiny");
    const double v7 = runoff_volume("sentinel_horton_drytime7");
    ASSERT_GT(v7, 0.0);
    EXPECT_EQ(v0, vtiny);
    EXPECT_NE(v0, v7); // the deck is sensitive to recovery at all
}

// ---------------------------------------------------------------------------
// [LID_USAGE]
// ---------------------------------------------------------------------------

TEST(SentinelParityLid, ReportFileStarWritesNoFile) {
    std::filesystem::remove("*");
    std::string rpt;
    ASSERT_EQ(run_model("sentinel_lid_rptfile_star", rpt), SWMM_OK) << rpt;
    EXPECT_FALSE(std::filesystem::exists("*"));
    std::filesystem::remove("*");
}

TEST(SentinelParityLid, NumberZeroAddsNoUnit) {
    SWMM_Engine e = open_only("sentinel_lid_number0");
    EXPECT_EQ(swmm_lid_usage_count(e), 0);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

// ---------------------------------------------------------------------------
// [DIVIDERS]
// ---------------------------------------------------------------------------

TEST(SentinelParityDivider, StarDiversionLinkIs136) {
    std::string rpt;
    EXPECT_NE(run_model("sentinel_divider_link_star", rpt), SWMM_OK);
    EXPECT_TRUE(contains(rpt, "ERROR 136")) << rpt;
    EXPECT_TRUE(contains(rpt, "D1")) << rpt;
}

TEST(SentinelParityDivider, UndefinedDiversionLinkIs209) {
    std::string rpt;
    EXPECT_NE(run_model("sentinel_divider_link_unknown", rpt), SWMM_OK);
    EXPECT_TRUE(contains(rpt, "ERROR 209")) << rpt;
    EXPECT_TRUE(contains(rpt, "C9")) << rpt;
}

// ---------------------------------------------------------------------------
// [OUTLETS]
// ---------------------------------------------------------------------------

// legacy link.c:2594: under DEPTH offsets a negative outlet crest reads as 0.
TEST(SentinelParityOutlet, NegativeCrestClampedUnderDepthOffsets) {
    SWMM_Engine e = open_only("sentinel_outlet_neg_crest");
    const int l = swmm_link_index(e, "OL1");
    ASSERT_GE(l, 0);
    double crest = -1.0;
    EXPECT_EQ(swmm_link_get_crest_height(e, l, &crest), SWMM_OK);
    EXPECT_EQ(crest, 0.0);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

// ---------------------------------------------------------------------------
// [TEMPERATURE] FILE
// ---------------------------------------------------------------------------

// The start date is a date (12/01/2019 = OADate 43800), not the 1.0 that
// to_double("12/01/2019") produced.
TEST(SentinelParityClimate, FileStartDateIsParsedAsADate) {
    SWMM_Engine e = open_only("sentinel_climate_startdate");
    double start = 0.0;
    EXPECT_EQ(swmm_climate_get_temp_file_start(e, &start), SWMM_OK);
    EXPECT_EQ(start, 43800.0);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

// The file holds 20 F every December day and 80 F every January day. A
// January run told to start the file at 12/01/2019 reads December (legacy
// climate_openFile / updateFileValues); without a date it reads January.
TEST(SentinelParityClimate, FileStartDateShiftsTheDaysRead) {
    EXPECT_EQ(temperature_at("sentinel_climate_startdate", 1.5), 20.0);
    EXPECT_EQ(temperature_at("sentinel_climate_nostart", 1.5), 80.0);
}

// The deck's title also carries the date, so match the FILE line itself.
TEST(SentinelParityClimate, FileStartDateRoundTrips) {
    const std::string text = rewritten("sentinel_climate_startdate");
    EXPECT_TRUE(contains(text, "\"sentinel_climate.dat\" 12/01/2019")) << text;
}

// Jan 1 is 40/40; Jan 2 gives Tmax 60 with Tmin missing. Legacy keeps Tmin at
// 40 and uses the new Tmax, so the Jan 2 afternoon is warmer than 40. Requiring
// both values left the temperature frozen at Jan 1's 40.
TEST(SentinelParityClimate, MissingTminKeepsPreviousTminButUsesNewTmax) {
    const double t = temperature_at("sentinel_climate_missing_tmin", 1.625); // Jan 2 15:00
    EXPECT_GT(t, 40.5);
    EXPECT_LE(t, 60.0);
}

// ---------------------------------------------------------------------------
// [RAINGAGES] FILE start date
// ---------------------------------------------------------------------------

// sentinel_rain.dat holds three records on Jan 1 and three on Jan 2; a start
// date of 01/02/2020 drops Jan 1's (legacy rain.c readStdLine).
TEST(SentinelParityRainFile, StartDateSkipsEarlierRecords) {
    EXPECT_EQ(rain_series_count("sentinel_raingage_file_nostart"), 6);
    EXPECT_EQ(rain_series_count("sentinel_raingage_file_startdate"), 3);
}

TEST(SentinelParityRainFile, StartDateRoundTrips) {
    const std::string text = rewritten("sentinel_raingage_file_startdate");
    EXPECT_TRUE(contains(text, "STA1 IN 01/02/2020")) << text;
}

// A [FILES] USE / SAVE RAINFALL row names SWMM 5's collated binary rainfall
// interface file (its layout is documented in the engine manual, issue #15).
// This engine reads the rainfall data files directly, so the row is reported
// with a warning and the run proceeds exactly as without it.
TEST(SentinelParityRainFile, InterfaceFileRowIsWarnedAndIgnored) {
    const std::string stem = "_sentinel_raingage_file_use_iface";
    std::ofstream(stem + ".inp") << read_file("sentinel_raingage_file_nostart.inp")
                                 << "\n[FILES]\nUSE RAINFALL \"_sentinel_rain_iface.rif\"\n";
    std::string rpt;
    ASSERT_EQ(run_model(stem, rpt), SWMM_OK);
    EXPECT_NE(rpt.find("USE RAINFALL is not supported"), std::string::npos) << rpt;
    EXPECT_DOUBLE_EQ(runoff_volume(stem), runoff_volume("sentinel_raingage_file_nostart"));
}

// Legacy project_readInput (project.c:191) refuses a reporting step shorter
// than the routing step with ERROR 195. v6 accepted it and emitted one report
// per routing step, so the report grid fell behind the routing clock and the
// binary output's time axis lagged the simulation (the mixed-flow study's
// water-hammer deck: the frame stamped 60 ms held the state at 90 ms). The
// check runs at initialize beside ERROR 191/193, where v6 handles legacy's
// other project_readInput date checks; the equal-step twin still runs.
TEST(SentinelParityOptions, ReportStepShorterThanRoutingStepIs195) {
    const std::string stem = "sentinel_report_step_short";
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, (stem + ".inp").c_str(), (stem + ".rpt").c_str(),
                               (stem + ".out").c_str(), nullptr),
              SWMM_OK);
    EXPECT_NE(swmm_engine_initialize(e), SWMM_OK);
    const std::string msg = swmm_get_last_error_msg(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    EXPECT_TRUE(contains(msg, "ERROR 195: reporting time step or duration is less than routing "
                              "time step."))
        << msg;
    EXPECT_TRUE(contains(read_file(stem + ".rpt"), "ERROR 195")) << read_file(stem + ".rpt");
}

TEST(SentinelParityOptions, ReportStepEqualToRoutingStepRuns) {
    std::string rpt;
    EXPECT_EQ(run_model("sentinel_report_step_equal", rpt), SWMM_OK) << rpt;
    EXPECT_FALSE(contains(rpt, "ERROR")) << rpt;
}

// ---------------------------------------------------------------------------
// [LID_CONTROLS] (#291, SWMM 5 Lean finding 12): a rooftop disconnection's only
// outlet is its surface flow (alpha = PHI / roughness * sqrt(slope)) and it can
// never overflow, so a surface roughness of 0 held every drop on the roof with
// no message. Both engines now refuse it as ERROR 185 naming the LID; the
// other LID types keep roughness 0 as immediate overflow.
// ---------------------------------------------------------------------------
TEST(SentinelParityLid, RoofDisconnectionRoughnessZeroIs185) {
    // The check runs at initialize (LID parameter validation), after a clean
    // open, so the verdict is the report's ERROR line, as for the other
    // initialize-time sentinels.
    std::string rpt;
    (void)run_model("sentinel_lid_roof_rough0", rpt);
    EXPECT_TRUE(contains(rpt, "ERROR 185: invalid parameter value for LID RD1")) << rpt;
}

TEST(SentinelParityLid, RoofDisconnectionWithRoughnessDrains) {
    std::string rpt;
    EXPECT_EQ(run_model("sentinel_lid_roof_rough01", rpt), SWMM_OK) << rpt;
    EXPECT_FALSE(contains(rpt, "ERROR")) << rpt;
}

// ---------------------------------------------------------------------------
// #278 (SWMM 5 Lean finding 24): the time of day lives on a circle, so the
// equality window of a CLOCKTIME premise wraps round midnight. The deck's 7 s
// grid lands at 23:59:59 and 00:00:06 either side of midnight; the rule fires
// on the pre-midnight step (OFF) and its ELSE turns the pump back ON on the
// next. Before the fix neither step matched and the day had no action.
// ---------------------------------------------------------------------------
TEST(SentinelParityControls, ClockTimeMidnightRuleFiresJustBeforeMidnight) {
    std::string rpt;
    ASSERT_EQ(run_model("sentinel_controls_clocktime_midnight", rpt), SWMM_OK) << rpt;
    EXPECT_TRUE(contains(rpt, "23:59:59 Link P1 setting changed to   0.00 by Control MIDNIGHT"))
        << rpt;
    EXPECT_TRUE(contains(rpt, "00:00:06 Link P1 setting changed to   1.00 by Control MIDNIGHT"))
        << rpt;
}

// ---------------------------------------------------------------------------
// #277 (SWMM 5 Lean finding 15): under RULE_STEP 5 min a TIME = 0:06:00
// premise lies between two rule evaluations; it fires at the nearer one
// (0:05:00). Before the fix the window was half the 60 s routing step and the
// rule never fired.
// ---------------------------------------------------------------------------
TEST(SentinelParityControls, TimePremiseBetweenRuleEvaluationsFiresAtTheNearerOne) {
    std::string rpt;
    ASSERT_EQ(run_model("sentinel_controls_time_between_rule_steps", rpt), SWMM_OK) << rpt;
    EXPECT_TRUE(contains(rpt, "00:05:00 Link P1 setting changed to   0.00 by Control SIXMIN"))
        << rpt;
}

// Run a deck to its end and return one node's final depth (project units), or
// -1 when the run fails.
static double final_node_depth(const std::string& stem, const char* node) {
    const std::string inp = stem + ".inp", rpt = stem + ".rpt", out = stem + ".out";
    SWMM_Engine e = swmm_engine_create();
    double depth = -1.0;
    if (swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr) == SWMM_OK &&
        swmm_engine_initialize(e) == SWMM_OK && swmm_engine_start(e, 1) == SWMM_OK) {
        double elapsed = 0.0;
        while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
        }
        const int idx = swmm_node_index(e, node);
        if (idx >= 0)
            swmm_node_get_depth(e, idx, &depth);
        swmm_engine_end(e);
    }
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return depth;
}

// ---------------------------------------------------------------------------
// #276 (SWMM 5 Lean finding 17): a PID orifice holds a storage at 6 ft under
// RULE_STEP 5 min. The controller now integrates over the rule step and holds
// 6.000 ft; before the fix it used the 10 s routing step and the pond stood at
// 4.69 ft after 12 h, still rising.
// ---------------------------------------------------------------------------
TEST(SentinelParityControls, PidUnderRuleStepHoldsThePondAtItsTarget) {
    const double depth = final_node_depth("pid_pond_rule_step_05", "STOR1");
    EXPECT_NEAR(depth, 6.0, 0.05) << depth;
}

// ---------------------------------------------------------------------------
// #283 (SWMM 5 Lean finding 7): MINIMUM_STEP is honored as written. Routing
// steps are rounded down to whole milliseconds, so a minimum between two
// milliseconds (0.0015 s) was honored on the first step and then cut to
// 0.001 s on every later one (4995 of 4997 steps on a Courant-limited deck),
// and a whole millisecond typed as 1.001 s was cut to 1.000 s whenever
// 1000 * 1.001 landed an ulp below 1001 (57 of 60). The minimum is now
// rounded up to a whole millisecond before the clamp and the floor tolerates
// an ulp.
// ---------------------------------------------------------------------------
namespace {

struct StepSweep {
    long steps = 0;
    long below = 0;
    double shortest = 1e9;
};

// Every routing step of a run but the last, which only lands on the end of
// the simulation and is not held to the minimum.
StepSweep sweep_steps(const std::string& stem, double min_step) {
    const std::string inp = stem + ".inp", rpt = stem + ".rpt", out = stem + ".out";
    SWMM_Engine e = swmm_engine_create();
    StepSweep s;
    if (swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr) == SWMM_OK &&
        swmm_engine_initialize(e) == SWMM_OK && swmm_engine_start(e, 1) == SWMM_OK) {
        double elapsed = 0.0, prev = 0.0, pending = -1.0;
        while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
            if (pending >= 0.0) {
                ++s.steps;
                s.shortest = std::min(s.shortest, pending);
                if (pending < min_step - 1e-9)
                    ++s.below;
            }
            pending = (elapsed - prev) * 86400.0;
            prev = elapsed;
        }
        swmm_engine_end(e);
    }
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return s;
}

} // namespace

TEST(SentinelParityRouting, MinimumStepBetweenMillisecondsIsRoundedUpAndHonored) {
    const StepSweep s = sweep_steps("sentinel_minimum_step_ms", 0.0015);
    ASSERT_GT(s.steps, 1000);
    EXPECT_EQ(s.below, 0);
    EXPECT_NEAR(s.shortest, 0.002, 1e-9);
}

TEST(SentinelParityRouting, WholeMillisecondMinimumIsNotCutByTheFloor) {
    const StepSweep s = sweep_steps("sentinel_minimum_step_1001", 1.001);
    ASSERT_GT(s.steps, 50);
    EXPECT_EQ(s.below, 0);
    EXPECT_NEAR(s.shortest, 1.001, 1e-9);
}

// ---------------------------------------------------------------------------
// #293 (SWMM 5 Lean finding 27): a unit hydrograph with K < 0 puts its base
// time before its peak and loses -K of the unit volume; it is refused as an
// invalid time base. K = 0 (a vertical fall at the peak) keeps the volume and
// runs. The check fires at initialize, so the report text carries the verdict.
// ---------------------------------------------------------------------------
TEST(SentinelParityRdii, UnitHydrographWithNegativeKIs151) {
    std::string rpt;
    (void)run_model("sentinel_rdii_k_negative", rpt);
    EXPECT_TRUE(contains(rpt, "ERROR 151: a Unit Hydrograph in set UH1 has invalid time base"))
        << rpt;
}

TEST(SentinelParityRdii, UnitHydrographWithZeroKRuns) {
    std::string rpt;
    EXPECT_EQ(run_model("sentinel_rdii_k_zero", rpt), SWMM_OK) << rpt;
    EXPECT_FALSE(contains(rpt, "ERROR")) << rpt;
}

// ---------------------------------------------------------------------------
// #281 (SWMM 5 Lean finding 14): a 3 ft CMP culvert mitered to a 2 % slope
// (inlet code 5) under a steady 60 cfs is inlet-controlled and submerged
// (Q/(A sqrt D) = 4.90 > 4), so the upstream depth settles at HDS-5's
// headwater HW/D = c (Q/(A sqrt D))^2 + Y + 0.7 S = 1.876, 5.63 ft. EPA SWMM
// 5.2.4 carries +7.0 S for the mitered inlets, ten times HDS-5, and both
// engines settled at 6.01 ft. The fixture is shared with the legacy test.
// ---------------------------------------------------------------------------
namespace {
// The Node Depth Summary row of one node, split on whitespace: name, type,
// average, maximum, maximum HGL, days, hr:min, reported maximum.
std::vector<std::string> node_depth_row(const std::string& rpt, const std::string& node) {
    std::istringstream in(rpt);
    std::string line;
    bool in_table = false;
    while (std::getline(in, line)) {
        if (line.find("Node Depth Summary") != std::string::npos)
            in_table = true;
        if (!in_table)
            continue;
        std::istringstream ss(line);
        std::vector<std::string> tok;
        std::string t;
        while (ss >> t)
            tok.push_back(t);
        if (!tok.empty() && tok[0] == node)
            return tok;
    }
    return {};
}

// The row of one object in a report summary table, split on whitespace.
std::vector<std::string> summary_row(const std::string& rpt, const std::string& table,
                                     const std::string& name) {
    std::istringstream in(rpt);
    std::string line;
    bool in_table = false;
    while (std::getline(in, line)) {
        if (line.find(table) != std::string::npos)
            in_table = true;
        if (!in_table)
            continue;
        std::istringstream ss(line);
        std::vector<std::string> tok;
        std::string t;
        while (ss >> t)
            tok.push_back(t);
        if (!tok.empty() && tok[0] == name)
            return tok;
    }
    return {};
}
} // namespace

TEST(SentinelParityCulvert, MiteredInletUsesHds5SlopeCorrection) {
    std::string rpt;
    ASSERT_EQ(run_model("sentinel_culvert_mitered_inlet", rpt), SWMM_OK) << rpt;
    const std::vector<std::string> row = node_depth_row(rpt, "J1");
    ASSERT_EQ(row.size(), 8u) << rpt;
    // The average and the reported depth are the steady headwater; the
    // Maximum column holds the first step's filling spike in both engines.
    EXPECT_NEAR(std::stod(row[2]), 5.63, 0.03) << rpt;
    EXPECT_NEAR(std::stod(row[7]), 5.63, 0.03) << rpt;
}

TEST(SentinelParityInlet, GrateSplashOverCaptureIsNotNegative) {
    std::string rpt;
    ASSERT_EQ(run_model("sentinel_grate_splash_over", rpt), SWMM_OK) << rpt;
    // O2 drains only the grate's capture node S1. The street runs at 12.6 ft/s,
    // 12.1 ft/s past the grate's splash-over velocity, where HEC-22 Eq(4-18)
    // gives Rf < 0 and the grate drew a negative flow out of S1 (#287). With Rf
    // floored at 0 the grate keeps its side-flow share, about 1.15 of 60 cfs.
    const std::vector<std::string> row = summary_row(rpt, "Outfall Loading Summary", "O2");
    ASSERT_GE(row.size(), 5u) << rpt;
    EXPECT_GT(std::stod(row[1]), 90.0) << rpt;         // flow frequency, percent
    EXPECT_NEAR(std::stod(row[2]), 1.15, 0.25) << rpt; // average flow, cfs
}

// ---------------------------------------------------------------------------
// #280 (SWMM 5 Lean finding 9): a vertical-walled 1000 m2 pond, 0.5 m deep,
// drains only by Green-Ampt seepage (Psi 320 mm, Ksat 1.0 mm/h, IMD 0.3).
// Green-Ampt under the full ponded depth, dF/dt = Ks (1 + (S + d) IMD / F)
// with d = 0.5 - F, seeps F = 0.1201 m in 24 h. A functional storage's bottom
// area was left in user units, so in this metric deck the floor was 93 m2 and
// the other 907 m2 seeped as bank at half the depth: 0.106 m. The same pond
// in US units seeped 0.120 m. The fixtures are shared with the legacy test.
// ---------------------------------------------------------------------------
TEST(SentinelParityExfil, MetricPondSeepsLikeItsUsUnitsCopy) {
    const double depth_si = final_node_depth("sentinel_storage_ga_seepage_si", "S1"); // m
    const double depth_us = final_node_depth("sentinel_storage_ga_seepage_us", "S1"); // ft
    ASSERT_GT(depth_si, 0.0);
    ASSERT_GT(depth_us, 0.0);
    const double seep_si = 0.5 - depth_si;
    const double seep_us = (1.64042 - depth_us) * 0.3048;
    EXPECT_NEAR(seep_si, seep_us, 0.002 * seep_us) << seep_si << " m vs " << seep_us << " m";
    EXPECT_NEAR(seep_si, 0.1201, 0.0024) << seep_si;
}

// #280: the paraboloid pond of sentinel_storage_ga_seepage_parabolic.inp
// (40 m by 40 m at its 5 m top, 0.5 m deep) seeps through its banks to
// 0.3953 m in 24 h. Legacy seeped nothing from a paraboloid until #280; its
// test pins the same depth.
TEST(SentinelParityExfil, ParaboloidPondSeepsThroughItsBanks) {
    const double depth = final_node_depth("sentinel_storage_ga_seepage_parabolic", "S1");
    EXPECT_NEAR(depth, 0.3953, 0.0005);
}

/**
 * @file      test_table_delete_curve_users.cpp
 * @brief     Table impact report and table delete against each kind of curve user (#325).
 *
 * @details The deck data/table_delete_curve_users.inp has one user of each curve kind: a POLYGON
 *          and a CUSTOM conduit section, a pump, a divider, a storage unit and an outlet. The
 *          impact report must name exactly those users; the delete must refuse while one remains
 *          and change nothing; and deleting an unused time series must leave every section as it
 *          was. Written models go to data/table_delete_curve_users_out/ (git-ignored, kept for
 *          review).
 *
 * @ingroup engine_tests
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>
#include <openswmm/engine/openswmm_edit.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_nodes.h>
#include <openswmm/engine/openswmm_tables.h>
#include <openswmm/engine/openswmm_xsect.h>

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

// The test cwd is tests/unit/engine/data.
const fs::path kDeck = "table_delete_curve_users.inp";
const fs::path kOutDir = "table_delete_curve_users_out";

/// Each curve in the deck and the one object that uses it ("kind name field").
const std::map<std::string, std::vector<std::string>> kUsers = {
    {"TS1", {}},
    {"PB", {"link C1 xsect_curve"}},
    {"SH1", {"link C2 xsect_curve"}},
    {"PC1", {"link P1 pump_curve"}},
    {"DC1", {"node D1 divider_curve"}},
    {"SC1", {"node SU1 storage_curve"}},
    {"OC1", {"link OL1 pump_curve"}},
};

/**
 * @brief Open a deck in an editable OPENED engine, with report and output under kOutDir.
 *
 * @param[in] inp Deck to open.
 * @param[in] tag Basename for this open's .rpt/.out.
 * @return Owned engine; the caller destroys it. Open failure is recorded as a test failure.
 */
SWMM_Engine open_deck(const fs::path& inp, const std::string& tag) {
    fs::create_directories(kOutDir);
    SWMM_Engine e = swmm_engine_create();
    const int rc =
        swmm_engine_open(e, inp.string().c_str(), (kOutDir / (tag + ".rpt")).string().c_str(),
                         (kOutDir / (tag + ".out")).string().c_str(), nullptr);
    EXPECT_EQ(rc, SWMM_OK) << inp << ": " << swmm_get_last_error_msg(e);
    return e;
}

/**
 * @brief Describe each report entry as "link|node <name> <field>", freeing the report.
 *
 * @param[in] e Engine the report's indices refer to.
 * @param[in,out] r Report to describe; freed on return.
 * @return One string per entry, in report order.
 */
std::vector<std::string> describe(SWMM_Engine e, SWMM_ImpactReport& r) {
    std::vector<std::string> out;
    for (int i = 0; i < r.n_entries; ++i) {
        const auto& en = r.entries[i];
        const std::string field = en.field ? en.field : "";
        if (en.obj_type == SWMM_REF_LINK)
            out.push_back("link " + std::string(swmm_link_id(e, en.obj_idx)) + " " + field);
        else if (en.obj_type == SWMM_REF_NODE)
            out.push_back("node " + std::string(swmm_node_id(e, en.obj_idx)) + " " + field);
        else
            out.push_back("type " + std::to_string(en.obj_type) + " " + field);
    }
    swmm_impact_report_free(&r);
    return out;
}

/**
 * @brief The impact report of one table, described.
 */
std::vector<std::string> impact_of(SWMM_Engine e, const char* table) {
    SWMM_ImpactReport r{};
    EXPECT_EQ(swmm_table_analyze_impact(e, swmm_table_index(e, table), &r), SWMM_OK) << table;
    return describe(e, r);
}

/**
 * @brief Area of a conduit's section at half its full depth (from the section's table for
 *        tabulated shapes), or -1 when the section cannot be built.
 */
double half_depth_area(SWMM_Engine e, const char* link) {
    SWMM_XSect x = nullptr;
    double y = 0.0, a = -1.0;
    if (swmm_link_create_xsect(e, swmm_link_index(e, link), &x) == SWMM_OK) {
        swmm_xsect_full_properties(x, &y, nullptr, nullptr, nullptr, nullptr, nullptr);
        swmm_xsect_area_of_depth(x, 0.5 * y, &a);
        swmm_xsect_free(x);
    }
    return a;
}

/**
 * @brief Write the open model to kOutDir/<tag>.inp and check the written file opens again.
 */
void expect_saved_model_reopens(SWMM_Engine e, const std::string& tag) {
    const fs::path saved = kOutDir / (tag + ".inp");
    ASSERT_EQ(swmm_model_write(e, saved.string().c_str()), SWMM_OK);
    SWMM_Engine again = open_deck(saved, tag + "_reopened");
    swmm_engine_close(again);
    swmm_engine_destroy(again);
}

} // namespace

// The report names each curve's own users: the POLYGON and CUSTOM sections by curve name, never
// an IRREGULAR or CUSTOM link whose section-table index equals the table's index.
TEST(TableDeleteCurveUsers, ImpactReportNamesEachCurvesUsers) {
    SWMM_Engine e = open_deck(kDeck, "impact");
    for (const auto& [table, users] : kUsers)
        EXPECT_EQ(impact_of(e, table.c_str()), users) << table;
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

// A curve that a conduit section, pump, outlet, divider or storage unit still names is not
// deleted: the call returns SWMM_ERR_DEPENDENCY, names the user, and the model is unchanged, so
// it still saves and opens again.
TEST(TableDeleteCurveUsers, DeleteIsRefusedWhileACurveUserNamesIt) {
    for (const auto& [table, users] : kUsers) {
        if (users.empty())
            continue;
        SCOPED_TRACE(table);
        SWMM_Engine e = open_deck(kDeck, "refuse_" + table);
        const int n_tables = swmm_table_count(e);
        SWMM_ImpactReport r{};
        EXPECT_EQ(swmm_table_delete(e, swmm_table_index(e, table.c_str()), &r),
                  SWMM_ERR_DEPENDENCY);
        EXPECT_EQ(describe(e, r), users);
        EXPECT_EQ(swmm_table_count(e), n_tables);
        EXPECT_GE(swmm_table_index(e, table.c_str()), 0);
        EXPECT_EQ(impact_of(e, table.c_str()), users);
        expect_saved_model_reopens(e, "refuse_" + table + "_saved");
        swmm_engine_close(e);
        swmm_engine_destroy(e);
    }
}

// Deleting the unused time series TS1 (table 0) changes no conduit's section, and every later
// curve keeps its users through the index shift.
TEST(TableDeleteCurveUsers, DeletingAnUnusedTimeSeriesKeepsEverySection) {
    SWMM_Engine e = open_deck(kDeck, "unused_ts");
    const char* links[] = {"C1", "C2", "C3"};
    double before[3];
    for (int i = 0; i < 3; ++i) {
        before[i] = half_depth_area(e, links[i]);
        ASSERT_GT(before[i], 0.0) << links[i];
    }
    const int n_tables = swmm_table_count(e);

    SWMM_ImpactReport r{};
    ASSERT_EQ(swmm_table_delete(e, swmm_table_index(e, "TS1"), &r), SWMM_OK);
    EXPECT_TRUE(describe(e, r).empty());
    EXPECT_EQ(swmm_table_count(e), n_tables - 1);

    for (int i = 0; i < 3; ++i)
        EXPECT_DOUBLE_EQ(half_depth_area(e, links[i]), before[i]) << links[i];
    for (const auto& [table, users] : kUsers)
        if (table != "TS1")
            EXPECT_EQ(impact_of(e, table.c_str()), users) << table;
    expect_saved_model_reopens(e, "unused_ts_saved");
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

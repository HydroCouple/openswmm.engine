/**
 * @file      test_transect_delete_section_users.cpp
 * @brief     Transect impact report and transect delete against the section tables (#325).
 *
 * @details A conduit's xsect_curve is a slot in the built section tables: a transect's own index
 *          for the tables built at open, an appended slot for a transect assigned after open, and
 *          appended slots for every STREET and CUSTOM section. The deck
 *          data/transect_delete_section_users.inp has two IRREGULAR conduits, a STREET conduit and
 *          a CUSTOM conduit. The report and the delete must find a transect's conduits by name,
 *          and the delete must leave every other conduit's section as it was.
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
#include <openswmm/engine/openswmm_infrastructure.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_xsect.h>

#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

// The test cwd is tests/unit/engine/data.
const fs::path kDeck = "transect_delete_section_users.inp";
const fs::path kOutDir = "transect_delete_section_users_out";

/**
 * @brief Open the deck in an editable OPENED engine, with report and output under kOutDir.
 *
 * @param[in] tag Basename for this open's .rpt/.out.
 * @return Owned engine; the caller destroys it. Open failure is recorded as a test failure.
 */
SWMM_Engine open_deck(const std::string& tag) {
    fs::create_directories(kOutDir);
    SWMM_Engine e = swmm_engine_create();
    const int rc =
        swmm_engine_open(e, kDeck.string().c_str(), (kOutDir / (tag + ".rpt")).string().c_str(),
                         (kOutDir / (tag + ".out")).string().c_str(), nullptr);
    EXPECT_EQ(rc, SWMM_OK) << swmm_get_last_error_msg(e);
    return e;
}

/**
 * @brief Describe each report entry as "link <name> <field>", freeing the report.
 */
std::vector<std::string> describe(SWMM_Engine e, SWMM_ImpactReport& r) {
    std::vector<std::string> out;
    for (int i = 0; i < r.n_entries; ++i) {
        const auto& en = r.entries[i];
        const std::string field = en.field ? en.field : "";
        if (en.obj_type == SWMM_REF_LINK)
            out.push_back("link " + std::string(swmm_link_id(e, en.obj_idx)) + " " + field);
        else
            out.push_back("type " + std::to_string(en.obj_type) + " " + field);
    }
    swmm_impact_report_free(&r);
    return out;
}

/**
 * @brief The impact report of one transect, described.
 */
std::vector<std::string> impact_of(SWMM_Engine e, const char* transect) {
    SWMM_ImpactReport r{};
    EXPECT_EQ(swmm_transect_analyze_impact(e, swmm_transect_index(e, transect), &r), SWMM_OK)
        << transect;
    return describe(e, r);
}

/**
 * @brief Area of a conduit's section at half its full depth, or -1 when it cannot be built.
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
 * @brief The conduit's section shape code, or -1 on failure.
 */
int shape_of(SWMM_Engine e, const char* link) {
    int shape = -1;
    double g1, g2, g3, g4;
    swmm_link_get_xsect(e, swmm_link_index(e, link), &shape, &g1, &g2, &g3, &g4);
    return shape;
}

/**
 * @brief Add a 15 ft wide, 6 ft deep rectangular-channel transect TR3 after open and draw the
 *        conduit on it, which appends its section table after the STREET and CUSTOM ones.
 */
void put_link_on_new_transect(SWMM_Engine e, const char* link) {
    ASSERT_EQ(swmm_transect_add(e, "TR3"), SWMM_OK);
    const int t = swmm_transect_index(e, "TR3");
    ASSERT_GE(t, 0);
    ASSERT_EQ(swmm_transect_set_roughness(e, t, 0.03, 0.03, 0.03), SWMM_OK);
    for (const auto& [station, elevation] :
         {std::pair{0.0, 6.0}, std::pair{0.0, 0.0}, std::pair{15.0, 0.0}, std::pair{15.0, 6.0}})
        ASSERT_EQ(swmm_transect_add_station(e, t, station, elevation), SWMM_OK);
    ASSERT_EQ(swmm_transect_set_bank_stations(e, t, 0.0, 15.0), SWMM_OK);
    ASSERT_EQ(
        swmm_link_set_xsect(e, swmm_link_index(e, link), SWMM_XSECT_IRREGULAR, t, 0.0, 0.0, 0.0),
        SWMM_OK);
}

} // namespace

// The report names the conduits drawn on the transect, never a CUSTOM or STREET conduit, also for
// a transect assigned after open, whose section-table slot is not its index.
TEST(TransectDeleteSectionUsers, ImpactNamesTheConduitsOnTheTransect) {
    SWMM_Engine e = open_deck("impact");
    using V = std::vector<std::string>;
    EXPECT_EQ(impact_of(e, "TR1"), V{"link C1 xsect_curve[transect]"});
    EXPECT_EQ(impact_of(e, "TR2"), V{"link C2 xsect_curve[transect]"});
    put_link_on_new_transect(e, "C2");
    EXPECT_EQ(impact_of(e, "TR3"), V{"link C2 xsect_curve[transect]"});
    EXPECT_TRUE(impact_of(e, "TR2").empty());
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

// Deleting TR1 resets C1 to CIRCULAR, as before, and leaves the IRREGULAR, STREET and CUSTOM
// conduits after it on their own sections.
TEST(TransectDeleteSectionUsers, DeleteKeepsEveryOtherConduitsSection) {
    SWMM_Engine e = open_deck("delete_tr1");
    const char* others[] = {"C2", "C3", "C4"};
    double before[3];
    for (int i = 0; i < 3; ++i) {
        before[i] = half_depth_area(e, others[i]);
        ASSERT_GT(before[i], 0.0) << others[i];
    }

    SWMM_ImpactReport r{};
    ASSERT_EQ(swmm_transect_delete(e, swmm_transect_index(e, "TR1"), &r), SWMM_OK);
    EXPECT_EQ(describe(e, r), std::vector<std::string>{"link C1 xsect_curve[transect]"});
    EXPECT_EQ(shape_of(e, "C1"), SWMM_XSECT_CIRCULAR);

    for (int i = 0; i < 3; ++i)
        EXPECT_DOUBLE_EQ(half_depth_area(e, others[i]), before[i]) << others[i];
    EXPECT_EQ(impact_of(e, "TR2"), std::vector<std::string>{"link C2 xsect_curve[transect]"});
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

// A transect added after open has no section table at its own index: that slot belongs to the
// STREET or CUSTOM conduit, and deleting the transect must not take it.
TEST(TransectDeleteSectionUsers, DeletingATransectAddedAfterOpenKeepsTheOtherSections) {
    SWMM_Engine e = open_deck("delete_tr3");
    put_link_on_new_transect(e, "C2");
    ASSERT_GT(half_depth_area(e, "C2"), 0.0);
    const char* others[] = {"C1", "C3", "C4"};
    double before[3];
    for (int i = 0; i < 3; ++i) {
        before[i] = half_depth_area(e, others[i]);
        ASSERT_GT(before[i], 0.0) << others[i];
    }

    SWMM_ImpactReport r{};
    ASSERT_EQ(swmm_transect_delete(e, swmm_transect_index(e, "TR3"), &r), SWMM_OK);
    EXPECT_EQ(describe(e, r), std::vector<std::string>{"link C2 xsect_curve[transect]"});
    EXPECT_EQ(shape_of(e, "C2"), SWMM_XSECT_CIRCULAR);

    for (int i = 0; i < 3; ++i)
        EXPECT_DOUBLE_EQ(half_depth_area(e, others[i]), before[i]) << others[i];
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

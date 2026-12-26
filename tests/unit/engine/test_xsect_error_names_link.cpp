// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_xsect_error_names_link.cpp
 * @brief Invalid cross-section geometry names its conduit (review IO-13, issue #175).
 *
 * LinksHandler.cpp (zero Geom1) and PostParseResolver.cpp (any geometry
 * setParams() refuses) reported ERROR 211 "invalid number" with an empty
 * token, so the message said neither which conduit nor what was wrong. Check
 * from IO-13_test6.c of HydroCouple/swmm-code-review (e13c013): a deck with
 * three conduits each refused for a different reason (FILLED_CIRCULAR with
 * sediment deeper than the pipe, CIRCULAR 0, HORIZ_ELLIPSE size code 99) is
 * rejected, and each conduit's name appears as a whole word in a report line
 * that starts with ERROR.
 *
 * @note Working directory is tests/unit/engine/data (set by CMakeLists).
 */

#include <gtest/gtest.h>

#include <cctype>
#include <fstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>

namespace {

bool namesWholeWord(const std::string& text, const std::string& id) {
    for (std::size_t p = text.find(id); p != std::string::npos; p = text.find(id, p + id.size())) {
        const bool before = p == 0 || !std::isalnum(static_cast<unsigned char>(text[p - 1]));
        const std::size_t q = p + id.size();
        const bool after = q >= text.size() ||
                           (!std::isalnum(static_cast<unsigned char>(text[q])) && text[q] != '_');
        if (before && after)
            return true;
    }
    return false;
}

} // namespace

TEST(XsectErrorNamesLink, EveryRefusedConduitIsNamedInItsErrorLine) {
    EXPECT_NE(swmm_engine_run("xsect_review/IO-13_bad-xsections.inp", "xsect_review/_IO-13.rpt",
                              "xsect_review/_IO-13.out", nullptr),
              SWMM_OK)
        << "a deck whose every conduit has invalid geometry must be rejected";

    std::vector<std::string> errors;
    std::ifstream rpt("xsect_review/_IO-13.rpt");
    for (std::string line; std::getline(rpt, line);) {
        const auto p = line.find("ERROR");
        if (p != std::string::npos)
            errors.push_back(line.substr(p));
    }
    ASSERT_FALSE(errors.empty()) << "no ERROR line in the report";
    for (const char* id : {"C1", "C2", "C3"}) {
        bool named = false;
        for (const auto& e : errors)
            named = named || namesWholeWord(e, id);
        EXPECT_TRUE(named) << id << " is not named by any ERROR line; first is: " << errors.front();
    }
}

// Legacy 5.3.0 reports the same refusals as ERROR 119 naming the link
// (link.c:250, PR #188); v6 reported ERROR 211, so the two engines refused the
// same deck with different codes.
TEST(XsectErrorNamesLink, EveryRefusalIsErrorCode119LikeLegacy) {
    EXPECT_NE(swmm_engine_run("xsect_review/IO-13_bad-xsections.inp", "xsect_review/_IO-13b.rpt",
                              "xsect_review/_IO-13b.out", nullptr),
              SWMM_OK);
    const std::string want = "ERROR 119: invalid cross section for Link ";
    std::ifstream rpt("xsect_review/_IO-13b.rpt");
    int refusals = 0;
    for (std::string line; std::getline(rpt, line);) {
        const auto p = line.find("ERROR");
        if (p == std::string::npos)
            continue;
        const std::string e = line.substr(p);
        if (!namesWholeWord(e, "C1") && !namesWholeWord(e, "C2") && !namesWholeWord(e, "C3"))
            continue;
        ++refusals;
        EXPECT_EQ(e.compare(0, want.size(), want), 0) << e;
    }
    EXPECT_EQ(refusals, 3) << "one refusal per conduit";
}

// #290 (SWMM 5 Lean finding 2): a RECT_TRIANGULAR section whose triangle is
// taller than the section was accepted by both engines and ran with a full
// area of w * (y_full - y_bot / 2), the triangle cut off at the full depth.
TEST(XsectErrorNamesLink, TriangleTallerThanTheSectionIsRefusedAs119) {
    EXPECT_NE(swmm_engine_run("xsect_review/rect_triang_tall.inp",
                              "xsect_review/_rect_triang_tall.rpt",
                              "xsect_review/_rect_triang_tall.out", nullptr),
              0)
        << "a 1.0 m deep section over a 1.5 m triangle must be rejected";
    std::ifstream rpt("xsect_review/_rect_triang_tall.rpt");
    std::string line;
    bool named = false;
    while (std::getline(rpt, line))
        if (line.find("ERROR 119: invalid cross section for Link C1") != std::string::npos)
            named = true;
    EXPECT_TRUE(named) << "no ERROR 119 line naming C1 in the report";
}

TEST(XsectErrorNamesLink, TriangleThatFillsTheSectionIsStillAccepted) {
    // y_bot == y_full is a plain triangle: the control deck runs.
    EXPECT_EQ(swmm_engine_run("xsect_review/rect_triang_full.inp",
                              "xsect_review/_rect_triang_full.rpt",
                              "xsect_review/_rect_triang_full.out", nullptr),
              0);
}

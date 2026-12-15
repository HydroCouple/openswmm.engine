/**
 * @file test_custom_xsect_api.cpp
 * @brief CUSTOM sections through the link API: swmm_link_get_xsect reports the
 *        shape curve's table index in geom2, swmm_link_set_xsect takes it there
 *        and builds the section on an opened model as the deck open does, and a
 *        handle from swmm_link_create_xsect answers at every depth for the
 *        tabulated shapes (CUSTOM, IRREGULAR, STREET) on an opened model.
 */

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_xsect.h>

namespace fs = std::filesystem;

namespace {

constexpr int kCustom = 22;

std::string outDir() {
    const std::string d = std::string(OPENSWMM_FV_TEST_OUT_DIR) + "/custom_xsect_api";
    std::error_code ec;
    fs::create_directories(d, ec);
    return d;
}

/// Two conduits in series under DYNWAVE, in CMS so the depth is converted. C0
/// takes @p c0_row; SH1 is a SHAPE curve listed after the STORAGE curve FIRST,
/// so its table index is 1. With @p profiles, C2 is the IRREGULAR transect T1
/// and C3 the STREET S1.
fs::path writeDeck(const std::string& name, const std::string& c0_row, bool profiles = false) {
    const fs::path path = fs::path(outDir()) / (name + ".inp");
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CMS\nFLOW_ROUTING         DYNWAVE\n"
          "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             01:00:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         5\n"
          "ALLOW_PONDING        NO\n\n"
          "[JUNCTIONS]\nJ0  12.0  4.0  0  0  0\nJ1  11.9  4.0  0  0  0\n\n"
          "[OUTFALLS]\nO1  11.8  FREE  NO\n\n"
          "[CONDUITS]\n"
          "C0  J0  J1  60.0  0.013  0  0  0\n"
          "C1  J1  O1  60.0  0.013  0  0  0\n";
    if (profiles)
        os << "C2  J0  J1  60.0  0.013  0  0  0\nC3  J0  J1  60.0  0.013  0  0  0\n";
    os << "\n[XSECTIONS]\n" << c0_row << "\nC1  CIRCULAR  1.0  0  0  0  1\n";
    if (profiles)
        os << "C2  IRREGULAR  T1  0  0  0  1\nC3  STREET  S1  0  0  0  1\n";
    os << "\n[CURVES]\nFIRST  STORAGE  0  100\nFIRST  4  100\n"
          "SH1  SHAPE  0  0.4\nSH1  0.5  1.0\nSH1  1.0  0.6\n\n";
    if (profiles)
        os << "[TRANSECTS]\nNC  0.04  0.04  0.03\nX1  T1  4  0  0  0  0  1  1  0\n"
              "GR  3  0  0  2  0  8  3  10\n\n"
              "[STREETS]\nS1  6  0.15  2  0.016  0  0  2  0  0  0\n\n";
    os << "[INFLOWS]\nJ0  FLOW  \"\"  FLOW  1.0  1.0  0.3\n\n"
          "[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    return path;
}

const std::string kCircularRow = "C0  CIRCULAR  1.0  0  0  0  1";
const std::string kCustomRow = "C0  CUSTOM  1.5  SH1  0  0  1";

struct Model {
    SWMM_Engine e = nullptr;
    bool opened = false, started = false;
    fs::path out, rpt;
};

Model open(const fs::path& inp, const std::string& tag) {
    Model r;
    r.e = swmm_engine_create();
    if (!r.e)
        return r;
    const fs::path dir = outDir();
    r.out = dir / (tag + ".out");
    r.rpt = dir / (tag + ".rpt");
    r.opened = swmm_engine_open(r.e, inp.string().c_str(), r.rpt.string().c_str(),
                                r.out.string().c_str(), nullptr) == SWMM_OK;
    return r;
}

bool run(Model& r) {
    if (!r.opened || swmm_engine_initialize(r.e) != SWMM_OK || swmm_engine_start(r.e, 1) != SWMM_OK)
        return false;
    r.started = true;
    double elapsed = 0.0;
    while (swmm_engine_step(r.e, &elapsed) == SWMM_OK && elapsed > 0.0) {
    }
    return true;
}

void finish(Model& r) {
    if (!r.e)
        return;
    if (r.started) {
        swmm_engine_end(r.e);
        swmm_engine_report(r.e);
    }
    swmm_engine_close(r.e);
    swmm_engine_destroy(r.e);
    r.e = nullptr;
}

std::string readAll(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

/// A report without the lines that hold the clock.
std::string reportOf(const fs::path& p) {
    std::istringstream is(readAll(p));
    std::string kept;
    for (std::string line; std::getline(is, line);)
        if (line.find("Analysis begun") == std::string::npos &&
            line.find("Analysis ended") == std::string::npos &&
            line.find("Elapsed") == std::string::npos)
            kept += line + "\n";
    return kept;
}

/// First row whose first token is @p id inside section @p section.
std::vector<std::string> rowOf(const std::string& text, const std::string& section,
                               const std::string& id) {
    std::istringstream is(text);
    bool in = false;
    for (std::string line; std::getline(is, line);) {
        if (!line.empty() && line[0] == '[') {
            in = (line.rfind("[" + section + "]", 0) == 0);
            continue;
        }
        std::istringstream ls(line);
        std::vector<std::string> t;
        for (std::string w; ls >> w;)
            t.push_back(w);
        if (in && !t.empty() && t[0] == id)
            return t;
    }
    return {};
}

struct Xsect {
    int shape = -1;
    double g[4] = {-1, -1, -1, -1};
    bool operator==(const Xsect& o) const {
        return shape == o.shape && g[0] == o.g[0] && g[1] == o.g[1] && g[2] == o.g[2] &&
               g[3] == o.g[3];
    }
};

Xsect xsectOf(SWMM_Engine e, int li) {
    Xsect x;
    EXPECT_EQ(swmm_link_get_xsect(e, li, &x.shape, &x.g[0], &x.g[1], &x.g[2], &x.g[3]), SWMM_OK);
    return x;
}

/// A link's section through a handle: its full values, then width and area at
/// a quarter, half and three quarters of its depth.
struct Section {
    double y_full = 0, a_full = 0, r_full = 0, w_max = 0, s_full = 0, a_max = 0;
    std::vector<double> width, area;
};

Section sectionOf(SWMM_Engine e, int li) {
    Section s;
    SWMM_XSect xs = nullptr;
    EXPECT_EQ(swmm_link_create_xsect(e, li, &xs), SWMM_OK);
    if (!xs)
        return s;
    EXPECT_EQ(swmm_xsect_full_properties(xs, &s.y_full, &s.a_full, &s.r_full, &s.w_max, &s.s_full,
                                         &s.a_max),
              SWMM_OK);
    for (const double f : {0.25, 0.5, 0.75}) {
        double w = -1, a = -1;
        EXPECT_EQ(swmm_xsect_width_of_depth(xs, f * s.y_full, &w), SWMM_OK);
        EXPECT_EQ(swmm_xsect_area_of_depth(xs, f * s.y_full, &a), SWMM_OK);
        s.width.push_back(w);
        s.area.push_back(a);
    }
    swmm_xsect_free(xs);
    return s;
}

void expectSameSection(const Section& a, const Section& b) {
    EXPECT_EQ(a.y_full, b.y_full);
    EXPECT_EQ(a.a_full, b.a_full);
    EXPECT_EQ(a.r_full, b.r_full);
    EXPECT_EQ(a.w_max, b.w_max);
    EXPECT_EQ(a.s_full, b.s_full);
    EXPECT_EQ(a.a_max, b.a_max);
    EXPECT_EQ(a.width, b.width);
    EXPECT_EQ(a.area, b.area);
}

} // namespace

TEST(CustomXsectApi, GetReportsTheShapeCurve) {
    Model m = open(writeDeck("get", kCustomRow), "get");
    ASSERT_TRUE(m.opened);
    const int sh1 = swmm_table_index(m.e, "SH1");
    ASSERT_EQ(sh1, 1);
    const Xsect x = xsectOf(m.e, swmm_link_index(m.e, "C0"));
    EXPECT_EQ(x.shape, kCustom);
    EXPECT_EQ(x.g[0], 1.5); // the depth, in project units
    EXPECT_EQ(x.g[1], sh1);
    EXPECT_EQ(x.g[2], 0.0);
    EXPECT_EQ(x.g[3], 0.0);
    finish(m);
}

TEST(CustomXsectApi, SetBuildsTheSectionAsTheDeckDoes) {
    Model a = open(writeDeck("set_from_circular", kCircularRow), "set");
    ASSERT_TRUE(a.opened);
    const int li = swmm_link_index(a.e, "C0");
    const int sh1 = swmm_table_index(a.e, "SH1");
    ASSERT_EQ(swmm_link_set_xsect(a.e, li, kCustom, 1.5, sh1, 0.0, 0.0), SWMM_OK);
    const Xsect set = xsectOf(a.e, li);
    EXPECT_EQ(set.shape, kCustom);
    EXPECT_EQ(set.g[0], 1.5);
    EXPECT_EQ(set.g[1], sh1);
    // An editor's read-back record, with a new depth and then the old one (its Undo).
    ASSERT_EQ(swmm_link_set_xsect(a.e, li, set.shape, 2.0, set.g[1], set.g[2], set.g[3]), SWMM_OK);
    EXPECT_EQ(xsectOf(a.e, li).g[0], 2.0);
    EXPECT_EQ(xsectOf(a.e, li).g[1], sh1);
    ASSERT_EQ(swmm_link_set_xsect(a.e, li, set.shape, set.g[0], set.g[1], set.g[2], set.g[3]),
              SWMM_OK);
    EXPECT_TRUE(xsectOf(a.e, li) == set);

    Model d = open(writeDeck("authored_custom", kCustomRow), "authored");
    ASSERT_TRUE(d.opened);
    const Section sa = sectionOf(a.e, li), sd = sectionOf(d.e, swmm_link_index(d.e, "C0"));
    // SH1's widest width 1.0 x the 1.5 m depth.
    EXPECT_NEAR(sd.w_max, 1.5, 1e-12);
    expectSameSection(sa, sd);

    // ...and routes exactly as the deck that authored the same section.
    ASSERT_TRUE(run(a));
    ASSERT_TRUE(run(d));
    finish(a);
    finish(d);
    const std::string out_a = readAll(a.out), out_d = readAll(d.out);
    ASSERT_FALSE(out_a.empty());
    EXPECT_EQ(out_a.size(), out_d.size());
    EXPECT_TRUE(out_a == out_d) << "the API-assigned section routes differently";
    // The report's summaries too: its Max/Full Flow reads the conduit's full flow.
    const std::string rpt_a = reportOf(a.rpt);
    EXPECT_NE(rpt_a.find("Link Flow Summary"), std::string::npos);
    EXPECT_TRUE(rpt_a == reportOf(d.rpt)) << "the API-assigned section reports differently";
}

TEST(CustomXsectApi, SetRefusesWhatCannotFormASection) {
    Model m = open(writeDeck("refusals", kCustomRow), "refusals");
    ASSERT_TRUE(m.opened);
    const int li = swmm_link_index(m.e, "C0");
    const int sh1 = swmm_table_index(m.e, "SH1");
    const Xsect before = xsectOf(m.e, li);
    const Section was = sectionOf(m.e, li);
    struct Refused {
        const char* why;
        double depth, curve;
    };
    for (const Refused& r : {Refused{"a STORAGE curve", 1.5, double(swmm_table_index(m.e, "FIRST"))},
                             Refused{"no such table", 1.5, 99.0}, Refused{"no curve", 1.5, -1.0},
                             Refused{"no depth", 0.0, double(sh1)}}) {
        EXPECT_EQ(swmm_link_set_xsect(m.e, li, kCustom, r.depth, r.curve, 0.0, 0.0),
                  SWMM_ERR_BADPARAM)
            << r.why;
        EXPECT_TRUE(xsectOf(m.e, li) == before) << r.why;
        expectSameSection(sectionOf(m.e, li), was);
    }
    finish(m);
}

TEST(CustomXsectApi, SaveWritesTheDepthAndTheCurve) {
    Model a = open(writeDeck("save_from_circular", kCircularRow), "save");
    ASSERT_TRUE(a.opened);
    const int li = swmm_link_index(a.e, "C0");
    ASSERT_EQ(swmm_link_set_xsect(a.e, li, kCustom, 1.5, swmm_table_index(a.e, "SH1"), 0.0, 0.0),
              SWMM_OK);
    const fs::path saved = fs::path(outDir()) / "saved.inp";
    ASSERT_EQ(swmm_model_write(a.e, saved.string().c_str()), SWMM_OK);
    finish(a);
    const auto row = rowOf(readAll(saved), "XSECTIONS", "C0");
    ASSERT_GE(row.size(), 4u);
    EXPECT_EQ(row[1], "CUSTOM");
    EXPECT_EQ(std::stod(row[2]), 1.5);
    EXPECT_EQ(row[3], "SH1");

    Model r = open(saved, "saved");
    ASSERT_TRUE(r.opened);
    const Xsect x = xsectOf(r.e, swmm_link_index(r.e, "C0"));
    EXPECT_EQ(x.shape, kCustom);
    EXPECT_EQ(x.g[0], 1.5);
    EXPECT_EQ(x.g[1], swmm_table_index(r.e, "SH1"));
    finish(r);
}

TEST(CustomXsectApi, LinkHandlesAnswerAtEveryDepthOnAnOpenedModel) {
    Model m = open(writeDeck("handles", kCustomRow, true), "handles");
    ASSERT_TRUE(m.opened);
    std::vector<Section> opened;
    for (const char* link : {"C0", "C2", "C3"}) {
        const Section s = sectionOf(m.e, swmm_link_index(m.e, link));
        EXPECT_GT(s.y_full, 0.0) << link;
        for (std::size_t i = 0; i < s.width.size(); ++i) {
            EXPECT_GT(s.width[i], 0.0) << link << " at " << i;
            EXPECT_GT(s.area[i], i ? s.area[i - 1] : 0.0) << link << " at " << i;
        }
        opened.push_back(s);
    }
    // SH1 is 1.0 x the depth wide at half of it.
    EXPECT_NEAR(opened[0].width[1], 1.5, 1e-9);
    // The same answers once the model is initialized.
    ASSERT_EQ(swmm_engine_initialize(m.e), SWMM_OK);
    int k = 0;
    for (const char* link : {"C0", "C2", "C3"})
        expectSameSection(sectionOf(m.e, swmm_link_index(m.e, link)), opened[k++]);
    finish(m);
}

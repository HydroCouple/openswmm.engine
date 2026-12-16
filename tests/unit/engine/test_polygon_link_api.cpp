/**
 * @file test_polygon_link_api.cpp
 * @brief POLYGON sections through the link API: swmm_link_set_xsect with an
 *        XPOLYGON curve on an opened model, the section boundary calls with
 *        bulges and the open flag, and the save of a boundary that names no
 *        curve.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_xsect.h>

namespace fs = std::filesystem;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kPolygon = 26;
constexpr int kXPolygon = 13;

std::string outDir() {
    const std::string d = std::string(OPENSWMM_FV_TEST_OUT_DIR) + "/polygon_link_api";
    std::error_code ec;
    fs::create_directories(d, ec);
    return d;
}

/// Two 4 ft conduits in series under DYNWAVE. C0 is authored either as the
/// POLYGON PCIRC (four quarter arcs tracing that circle) or as the CIRCULAR
/// it stands for; the PCIRC curve is written when asked.
fs::path writeDeck(const std::string& name, bool c0_polygon, bool with_curve) {
    const fs::path path = fs::path(outDir()) / (name + ".inp");
    std::ofstream os(path);
    os.precision(17);
    const double b = std::tan(kPi / 8.0);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         DYNWAVE\n"
          "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             01:00:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         5\n"
          "ALLOW_PONDING        NO\n\n"
          "[JUNCTIONS]\nJ0  40.0  12.0  0  0  0\nJ1  39.6  12.0  0  0  0\n\n"
          "[OUTFALLS]\nO1  39.2  FREE  NO\n\n"
          "[CONDUITS]\n"
          "C0  J0  J1  200.0  0.013  0  0  0\n"
          "C1  J1  O1  200.0  0.013  0  0  0\n\n"
          "[XSECTIONS]\n";
    os << (c0_polygon ? "C0  POLYGON   1.0  0  0  0  1  PCIRC\n"
                      : "C0  CIRCULAR  4.0  0  0  0  1\n");
    os << "C1  CIRCULAR  4.0  0  0  0  1\n\n";
    if (with_curve)
        os << "[CURVES]\nPCIRC  XPOLYGON  2  0  " << b << "\nPCIRC  0  2  " << b
           << "\nPCIRC  -2  0  " << b << "\nPCIRC  0  -2  " << b << "\n\n";
    os << "[INFLOWS]\nJ0  FLOW  \"\"  FLOW  1.0  1.0  12.0\n\n"
          "[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    return path;
}

struct Model {
    SWMM_Engine e = nullptr;
    bool opened = false, started = false;
    fs::path out;
};

Model open(const fs::path& inp, const std::string& tag) {
    Model r;
    r.e = swmm_engine_create();
    if (!r.e)
        return r;
    const fs::path dir = outDir();
    r.out = dir / (tag + ".out");
    r.opened = swmm_engine_open(r.e, inp.string().c_str(), (dir / (tag + ".rpt")).string().c_str(),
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
    if (r.started)
        swmm_engine_end(r.e);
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

std::vector<std::string> tokens(const std::string& line) {
    std::istringstream is(line);
    std::vector<std::string> t;
    for (std::string w; is >> w;)
        t.push_back(w);
    return t;
}

/// First line whose first token is @p id inside section @p section.
std::vector<std::string> rowOf(const std::string& text, const std::string& section,
                               const std::string& id) {
    std::istringstream is(text);
    bool in = false;
    for (std::string line; std::getline(is, line);) {
        if (!line.empty() && line[0] == '[') {
            in = (line.rfind("[" + section + "]", 0) == 0);
            continue;
        }
        if (!in)
            continue;
        auto t = tokens(line);
        if (!t.empty() && t[0] == id)
            return t;
    }
    return {};
}

struct Boundary {
    std::vector<double> x, y, bulge;
    int is_open = -1;
    int rc = SWMM_OK;
};

Boundary boundaryOf(SWMM_Engine e, int li) {
    Boundary b;
    int n = 0;
    b.rc = swmm_link_get_section_boundary(e, li, nullptr, nullptr, nullptr, &n, &b.is_open);
    if (b.rc != SWMM_OK)
        return b;
    const auto un = static_cast<std::size_t>(n);
    b.x.resize(un);
    b.y.resize(un);
    b.bulge.resize(un);
    int cap = n;
    b.rc = swmm_link_get_section_boundary(e, li, b.x.data(), b.y.data(), b.bulge.data(), &cap,
                                          nullptr);
    return b;
}

struct Full {
    double y_full = 0, a_full = 0, r_full = 0, w_max = 0, s_full = 0, a_max = 0;
    int is_open = -1;
};

Full fullOf(SWMM_Engine e, int li) {
    Full p;
    SWMM_XSect xs = nullptr;
    EXPECT_EQ(swmm_link_create_xsect(e, li, &xs), SWMM_OK);
    if (!xs)
        return p;
    EXPECT_EQ(swmm_xsect_full_properties(xs, &p.y_full, &p.a_full, &p.r_full, &p.w_max, &p.s_full,
                                         &p.a_max),
              SWMM_OK);
    EXPECT_EQ(swmm_xsect_is_open(xs, &p.is_open), SWMM_OK);
    swmm_xsect_free(xs);
    return p;
}

} // namespace

TEST(PolygonLinkApi, SetXsectAssignsAnXpolygonCurveOnAnOpenedModel) {
    Model a = open(writeDeck("api_circular", false, true), "api");
    ASSERT_TRUE(a.opened);
    const int li = swmm_link_index(a.e, "C0");
    const int ci = swmm_table_index(a.e, "PCIRC");
    ASSERT_GE(ci, 0);
    ASSERT_EQ(swmm_link_set_xsect(a.e, li, kPolygon, 1.0, 0.0, ci, 0.0), SWMM_OK);

    int shape = -1;
    double g1 = -1, g2 = -1, g3 = -1, g4 = -1;
    ASSERT_EQ(swmm_link_get_xsect(a.e, li, &shape, &g1, &g2, &g3, &g4), SWMM_OK);
    EXPECT_EQ(shape, kPolygon);
    EXPECT_EQ(g1, 1.0);
    EXPECT_EQ(g2, 0.0);
    EXPECT_EQ(g3, ci);
    EXPECT_EQ(g4, 0.0);

    // The section is compiled at once: a handle on the link answers as the
    // 4 ft circle the arcs trace.
    const Full p = fullOf(a.e, li);
    EXPECT_NEAR(p.y_full, 4.0, 1e-12);
    // Full values come from the compiled series, good to about 1e-9 relative.
    EXPECT_NEAR(p.a_full, kPi * 4.0, 1e-6);
    EXPECT_NEAR(p.w_max, 4.0, 1e-6);
    EXPECT_EQ(p.is_open, 0);
    const Boundary b = boundaryOf(a.e, li);
    ASSERT_EQ(b.rc, SWMM_OK);
    EXPECT_EQ(b.x.size(), 4u);
    ASSERT_TRUE(run(a));
    finish(a);

    // ...and routes exactly as the deck that authored the same section.
    Model d = open(writeDeck("authored_polygon", true, true), "authored");
    ASSERT_TRUE(d.opened);
    ASSERT_TRUE(run(d));
    finish(d);
    const std::string out_a = readAll(a.out), out_d = readAll(d.out);
    ASSERT_FALSE(out_a.empty());
    EXPECT_EQ(out_a.size(), out_d.size());
    EXPECT_TRUE(out_a == out_d) << "the API-assigned section routes differently";
}

TEST(PolygonLinkApi, SetXsectRefusesAReferenceThatCannotFormASection) {
    Model a = open(writeDeck("refusals", false, true), "refusals");
    ASSERT_TRUE(a.opened);
    const int li = swmm_link_index(a.e, "C0");
    EXPECT_EQ(swmm_link_set_xsect(a.e, li, kPolygon, 1.0, 0.0, 99, 0.0), SWMM_ERR_BADPARAM);
    // A STORAGE curve is not a boundary.
    ASSERT_EQ(swmm_curve_add(a.e, "STOR", 1), SWMM_OK);
    EXPECT_EQ(swmm_link_set_xsect(a.e, li, kPolygon, 1.0, 0.0, swmm_table_index(a.e, "STOR"), 0.0),
              SWMM_ERR_BADPARAM);
    // Two vertices bound no area: the curve exists, the section does not.
    ASSERT_EQ(swmm_curve_add(a.e, "TWO", kXPolygon), SWMM_OK);
    const int two = swmm_table_index(a.e, "TWO");
    ASSERT_EQ(swmm_curve_add_vertex(a.e, two, 0, 0, 0), SWMM_OK);
    ASSERT_EQ(swmm_curve_add_vertex(a.e, two, 1, 0, 0), SWMM_OK);
    EXPECT_EQ(swmm_link_set_xsect(a.e, li, kPolygon, 1.0, 0.0, two, 0.0), SWMM_ERR_GEOMETRY);
    // A bow tie crosses itself.
    ASSERT_EQ(swmm_curve_add(a.e, "BOW", kXPolygon), SWMM_OK);
    const int bow = swmm_table_index(a.e, "BOW");
    const double bx[] = {0, 2, 0, 2}, by[] = {0, 2, 2, 0};
    for (int i = 0; i < 4; ++i)
        ASSERT_EQ(swmm_curve_add_vertex(a.e, bow, bx[i], by[i], 0), SWMM_OK);
    EXPECT_EQ(swmm_link_set_xsect(a.e, li, kPolygon, 1.0, 0.0, bow, 0.0), SWMM_ERR_GEOMETRY);
    int n = 1;
    EXPECT_EQ(swmm_link_get_section_boundary(a.e, li, nullptr, nullptr, nullptr, &n, nullptr),
              SWMM_ERR_GEOMETRY);
    EXPECT_EQ(n, 0);
    finish(a);
}

TEST(PolygonLinkApi, SectionBoundaryKeepsArcsAndTheOpenFlag) {
    Model a = open(writeDeck("boundary", false, false), "boundary");
    ASSERT_TRUE(a.opened);
    const int c0 = swmm_link_index(a.e, "C0"), c1 = swmm_link_index(a.e, "C1");
    const double b = std::tan(kPi / 8.0);
    const double x[] = {2, 0, -2, 0}, y[] = {0, 2, 0, -2}, bulge[] = {b, b, b, b};
    ASSERT_EQ(swmm_link_set_section_boundary(a.e, c0, x, y, bulge, 4, 0, 0, nullptr), SWMM_OK);

    // The chain comes back in its normal form: the same counter-clockwise
    // order, lifted so its lowest point is the invert, arcs intact.
    const Boundary rb = boundaryOf(a.e, c0);
    ASSERT_EQ(rb.rc, SWMM_OK);
    ASSERT_EQ(rb.x.size(), 4u);
    EXPECT_EQ(rb.is_open, 0);
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT_EQ(rb.x[i], x[i]) << i;
        EXPECT_EQ(rb.y[i], y[i] + 2.0) << i;
        EXPECT_NEAR(rb.bulge[i], b, 1e-12) << i;
    }
    int shape = -1;
    double g1 = -1, g2 = -1, g3 = -1, g4 = -1;
    ASSERT_EQ(swmm_link_get_xsect(a.e, c0, &shape, &g1, &g2, &g3, &g4), SWMM_OK);
    EXPECT_EQ(shape, kPolygon);
    EXPECT_EQ(g1, 1.0);
    EXPECT_EQ(g2, 0.0);
    EXPECT_EQ(g3, -1.0);
    EXPECT_EQ(g4, 0.0);
    // The polygon call reads the same vertices.
    int n = 0;
    ASSERT_EQ(swmm_link_get_polygon(a.e, c0, nullptr, nullptr, &n), SWMM_OK);
    ASSERT_EQ(n, 4);
    std::vector<double> px(4), py(4);
    ASSERT_EQ(swmm_link_get_polygon(a.e, c0, px.data(), py.data(), &n), SWMM_OK);
    EXPECT_EQ(px, rb.x);
    EXPECT_EQ(py, rb.y);
    const Full circle = fullOf(a.e, c0);
    EXPECT_NEAR(circle.a_full, kPi * 4.0, 1e-6);
    EXPECT_EQ(circle.is_open, 0);

    // An open channel: an 8 ft wide, 8 ft deep U whose top edge is the free
    // surface.
    const double ux[] = {-4, -4, 4, 4}, uy[] = {8, 0, 0, 8};
    ASSERT_EQ(swmm_link_set_section_boundary(a.e, c1, ux, uy, nullptr, 4, 1, 0, nullptr), SWMM_OK);
    const Boundary ub = boundaryOf(a.e, c1);
    ASSERT_EQ(ub.rc, SWMM_OK);
    ASSERT_EQ(ub.x.size(), 4u);
    EXPECT_EQ(ub.is_open, 1);
    for (double bb : ub.bulge)
        EXPECT_EQ(bb, 0.0);
    const Full u = fullOf(a.e, c1);
    EXPECT_EQ(u.is_open, 1);
    EXPECT_NEAR(u.y_full, 8.0, 1e-12);
    EXPECT_NEAR(u.a_full, 64.0, 1e-6);
    EXPECT_NEAR(u.w_max, 8.0, 1e-6);
    ASSERT_EQ(swmm_link_get_xsect(a.e, c1, &shape, &g1, &g2, &g3, &g4), SWMM_OK);
    EXPECT_EQ(shape, kPolygon);
    EXPECT_EQ(g2, 1.0);
    EXPECT_EQ(g3, -1.0);

    ASSERT_TRUE(run(a)) << "both sections route";
    finish(a);
}

TEST(PolygonLinkApi, ABoundaryWithoutACurveSavesAsOneNamedForItsLinkAndReopens) {
    const fs::path dir = outDir();
    Model a = open(writeDeck("anonymous", false, false), "anonymous");
    ASSERT_TRUE(a.opened);
    const int c0 = swmm_link_index(a.e, "C0");
    // A house-shaped culvert, counter-clockwise from the invert's left corner.
    const double x[] = {-2, 2, 2, 0, -2}, y[] = {0, 0, 3, 4.5, 3};
    ASSERT_EQ(swmm_link_set_section_boundary(a.e, c0, x, y, nullptr, 5, 0, 0, nullptr), SWMM_OK);
    const fs::path saved = dir / "anonymous_saved.inp";
    ASSERT_EQ(swmm_model_write(a.e, saved.string().c_str()), SWMM_OK);
    const std::string text = readAll(saved);
    const auto row = rowOf(text, "XSECTIONS", "C0");
    ASSERT_GE(row.size(), 8u) << text;
    EXPECT_EQ(row[1], "POLYGON");
    EXPECT_EQ(std::stod(row[2]), 1.0);
    EXPECT_EQ(row[3], "0");
    EXPECT_EQ(row[7], "C0_XSECT");
    const auto curve = rowOf(text, "CURVES", "C0_XSECT");
    ASSERT_EQ(curve.size(), 4u) << text; // pairs: no arcs
    EXPECT_EQ(curve[1], "XPOLYGON");
    EXPECT_EQ(std::stod(curve[2]), -2.0);
    EXPECT_EQ(std::stod(curve[3]), 0.0);
    const Boundary before = boundaryOf(a.e, c0);
    ASSERT_EQ(before.rc, SWMM_OK);
    ASSERT_TRUE(run(a));
    finish(a);

    Model b = open(saved, "anonymous_reopened");
    ASSERT_TRUE(b.opened) << "the file this engine wrote does not reopen";
    const Boundary after = boundaryOf(b.e, swmm_link_index(b.e, "C0"));
    ASSERT_EQ(after.rc, SWMM_OK);
    EXPECT_EQ(after.x, before.x);
    EXPECT_EQ(after.y, before.y);
    EXPECT_EQ(after.is_open, 0);
    ASSERT_TRUE(run(b));
    finish(b);
    const std::string out_a = readAll(a.out), out_b = readAll(b.out);
    ASSERT_FALSE(out_a.empty());
    EXPECT_EQ(out_a.size(), out_b.size());
    EXPECT_TRUE(out_a == out_b) << "the reopened model routes differently";
}

TEST(PolygonLinkApi, ABoundaryWithArcsSavesItsBulges) {
    const fs::path dir = outDir();
    Model a = open(writeDeck("arcs", false, false), "arcs");
    ASSERT_TRUE(a.opened);
    const int c0 = swmm_link_index(a.e, "C0");
    const double b = std::tan(kPi / 8.0);
    const double x[] = {2, 0, -2, 0}, y[] = {0, 2, 0, -2}, bulge[] = {b, b, b, b};
    ASSERT_EQ(swmm_link_set_section_boundary(a.e, c0, x, y, bulge, 4, 0, 0, nullptr), SWMM_OK);
    const fs::path saved = dir / "arcs_saved.inp";
    ASSERT_EQ(swmm_model_write(a.e, saved.string().c_str()), SWMM_OK);
    const auto curve = rowOf(readAll(saved), "CURVES", "C0_XSECT");
    ASSERT_EQ(curve.size(), 5u); // triples: every row carries its bulge
    EXPECT_EQ(curve[1], "XPOLYGON");
    EXPECT_NEAR(std::stod(curve[4]), b, 1e-12);
    const Boundary before = boundaryOf(a.e, c0);
    const Full before_full = fullOf(a.e, c0);
    finish(a);

    Model r = open(saved, "arcs_reopened");
    ASSERT_TRUE(r.opened) << "the file this engine wrote does not reopen";
    const int rc0 = swmm_link_index(r.e, "C0");
    const Boundary after = boundaryOf(r.e, rc0);
    ASSERT_EQ(after.rc, SWMM_OK);
    ASSERT_EQ(after.x.size(), before.x.size());
    for (std::size_t i = 0; i < after.x.size(); ++i) {
        EXPECT_NEAR(after.x[i], before.x[i], 1e-12) << i;
        EXPECT_NEAR(after.y[i], before.y[i], 1e-12) << i;
        EXPECT_NEAR(after.bulge[i], before.bulge[i], 1e-12) << i;
    }
    const Full after_full = fullOf(r.e, rc0);
    EXPECT_NEAR(after_full.a_full, before_full.a_full, 1e-9);
    EXPECT_NEAR(after_full.y_full, before_full.y_full, 1e-12);
    finish(r);
}

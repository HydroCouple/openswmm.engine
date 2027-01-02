/**
 * @file test_polygon_roundtrip.cpp
 * @brief A POLYGON cross-section survives a save through swmm_model_write.
 *
 * The input writer used to have no POLYGON or XPOLYGON case: a saved model
 * came back with the link as `CIRCULAR 1 0 0 0` and the boundary curve as a
 * STORAGE curve without its bulges, and the file failed to reopen (error 171).
 * This suite opens a deck with a closed arc polygon and an open, scaled
 * straight-sided polygon, saves it, checks the written rows, reopens the saved
 * file, and requires the reopened model to report the same boundaries and to
 * produce the same binary results.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_links.h>

namespace fs = std::filesystem;

namespace {

constexpr double kPi = 3.14159265358979323846;

std::string outDir() {
    const std::string d = std::string(OPENSWMM_FV_TEST_OUT_DIR) + "/polygon_roundtrip";
    std::error_code ec;
    fs::create_directories(d, ec);
    return d;
}

/// Two conduits: C0 a closed 4 ft circle drawn as four quarter arcs (bulge
/// tan(pi/8)), C1 an open U-shaped channel drawn at twice its size and scaled
/// by 0.5, so the scale and the open flag both have to come back.
std::string deck() {
    std::ostringstream os;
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
          "[XSECTIONS]\n"
          "C0  POLYGON   1.0  0  0  0  1  PCIRC\n"
          "C1  POLYGON   0.5  1  0  0  1  PCHAN\n\n"
          "[CURVES]\n"
       << "PCIRC  XPOLYGON  2  0  " << b << "\nPCIRC  0  2  " << b << "\nPCIRC  -2  0  " << b
       << "\nPCIRC  0  -2  " << b << "\n"
       << "PCHAN  XPOLYGON  -4  8\nPCHAN  -4  0\nPCHAN  4  0\nPCHAN  4  8\n\n"
          "[INFLOWS]\nJ0  FLOW  \"\"  FLOW  1.0  1.0  12.0\n\n"
          "[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    return os.str();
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

std::vector<double> polygonOf(SWMM_Engine e, const char* id) {
    const int li = swmm_link_index(e, id);
    int n = 0;
    EXPECT_EQ(swmm_link_get_polygon(e, li, nullptr, nullptr, &n), SWMM_OK) << id;
    std::vector<double> x(static_cast<std::size_t>(n)), y(static_cast<std::size_t>(n));
    int cap = n;
    EXPECT_EQ(swmm_link_get_polygon(e, li, x.data(), y.data(), &cap), SWMM_OK) << id;
    x.insert(x.end(), y.begin(), y.end());
    return x;
}

} // namespace

TEST(PolygonRoundTrip, SavedModelReopensWithTheSameBoundariesAndResults) {
    const fs::path dir = outDir();
    const fs::path inp = dir / "polygon.inp";
    {
        std::ofstream f(inp);
        f << deck();
    }
    Model a = open(inp, "original");
    ASSERT_TRUE(a.opened);

    const fs::path saved = dir / "polygon_saved.inp";
    ASSERT_EQ(swmm_model_write(a.e, saved.string().c_str()), SWMM_OK);
    const std::string text = readAll(saved);

    // The [XSECTIONS] rows keep the shape, the scale, the open flag and the
    // curve name in the columns the parser reads them from.
    auto c0 = rowOf(text, "XSECTIONS", "C0");
    ASSERT_GE(c0.size(), 8u) << text;
    EXPECT_EQ(c0[1], "POLYGON");
    EXPECT_EQ(std::stod(c0[2]), 1.0);
    EXPECT_EQ(c0[3], "0");
    EXPECT_EQ(c0[7], "PCIRC");
    auto c1 = rowOf(text, "XSECTIONS", "C1");
    ASSERT_GE(c1.size(), 8u) << text;
    EXPECT_EQ(c1[1], "POLYGON");
    EXPECT_EQ(std::stod(c1[2]), 0.5);
    EXPECT_EQ(c1[3], "1");
    EXPECT_EQ(c1[7], "PCHAN");

    // The curves keep their type, and the arc polygon keeps a bulge column
    // on every row while the straight-sided one stays in pairs.
    auto pc = rowOf(text, "CURVES", "PCIRC");
    ASSERT_EQ(pc.size(), 5u) << text;
    EXPECT_EQ(pc[1], "XPOLYGON");
    EXPECT_NEAR(std::stod(pc[4]), std::tan(kPi / 8.0), 1e-15);
    auto ph = rowOf(text, "CURVES", "PCHAN");
    ASSERT_EQ(ph.size(), 4u) << text;
    EXPECT_EQ(ph[1], "XPOLYGON");
    EXPECT_EQ(text.find("STORAGE"), std::string::npos) << "a boundary curve was relabeled";

    const auto a_c0 = polygonOf(a.e, "C0");
    const auto a_c1 = polygonOf(a.e, "C1");
    ASSERT_TRUE(run(a));
    finish(a);

    Model b = open(saved, "saved");
    ASSERT_TRUE(b.opened) << "the file this engine wrote does not reopen";
    EXPECT_EQ(polygonOf(b.e, "C0"), a_c0);
    EXPECT_EQ(polygonOf(b.e, "C1"), a_c1);
    ASSERT_TRUE(run(b));
    finish(b);

    const std::string out_a = readAll(a.out);
    const std::string out_b = readAll(b.out);
    ASSERT_FALSE(out_a.empty());
    EXPECT_EQ(out_a.size(), out_b.size());
    EXPECT_TRUE(out_a == out_b) << "the reopened model routes differently";
}

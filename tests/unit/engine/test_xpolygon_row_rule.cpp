/**
 * @file test_xpolygon_row_rule.cpp
 * @brief An XPOLYGON data row is one vertex: X Y or X Y Bulge. Anything else is an error that
 *        names the curve and the row.
 *
 * The manual has always said one vertex per line. The parser instead took any number of vertices
 * per row and chose pairs or triples from the first row's token count, so a row of six values
 * meant two arcs on one curve and three straight vertices on another, and a wrong count on a later
 * row was reported with no row. Writes its decks under tests/output/xpolygon_row_rule.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_tables.h>

namespace fs = std::filesystem;

namespace {

constexpr double kPi = 3.14159265358979323846;

fs::path outDir() {
    const fs::path dir = fs::path(OPENSWMM_FV_TEST_OUT_DIR) / "xpolygon_row_rule";
    fs::create_directories(dir);
    return dir;
}

/// One POLYGON conduit on the curve PCIRC whose [CURVES] rows are @p curves.
fs::path writeDeck(const std::string& name, const std::string& curves) {
    const fs::path path = outDir() / (name + ".inp");
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         DYNWAVE\n"
          "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             01:00:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         5\n\n"
          "[JUNCTIONS]\nJ0  40.0  12.0  0  0  0\n\n[OUTFALLS]\nO1  39.6  FREE  NO\n\n"
          "[CONDUITS]\nC0  J0  O1  200.0  0.013  0  0  0\n\n"
          "[XSECTIONS]\nC0  POLYGON  1.0  0  0  0  1  PCIRC\n\n"
          "[CURVES]\n"
       << curves << "\n[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    return path;
}

struct Opened {
    SWMM_Engine e = nullptr;
    int rc = -1;
    std::string errors;
    ~Opened() {
        if (e) {
            swmm_engine_close(e);
            swmm_engine_destroy(e);
        }
    }
};

Opened open(const std::string& name, const std::string& curves) {
    Opened o;
    const fs::path inp = writeDeck(name, curves);
    o.e = swmm_engine_create();
    const fs::path dir = outDir();
    o.rc = swmm_engine_open(o.e, inp.string().c_str(), (dir / (name + ".rpt")).string().c_str(),
                            (dir / (name + ".out")).string().c_str(), nullptr);
    if (const char* m = swmm_get_last_error_msg(o.e); m && *m)
        o.errors += std::string(m) + '\n';
    const int n = swmm_get_error_count(o.e);
    for (int i = 0; i < n; ++i)
        if (const char* m = swmm_get_error_at(o.e, i); m && *m)
            o.errors += std::string(m) + '\n';
    return o;
}

std::string num(double v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.17g", v);
    return buf;
}

} // namespace

TEST(XpolygonRowRule, ARowIsOneVertexWithOrWithoutABulge) {
    const double b = std::tan(kPi / 8.0);
    // Two quarter arcs and two chords: pairs and triples mixed, one vertex each.
    const Opened o = open("mixed_rows", "PCIRC  XPOLYGON  2  0  " + num(b) +
                                            "\nPCIRC  0  2\n"
                                            "PCIRC  -2  0  " +
                                            num(b) + "\nPCIRC  0  -2\n");
    ASSERT_EQ(o.rc, SWMM_OK) << o.errors;
    const int ci = swmm_table_index(o.e, "PCIRC");
    ASSERT_GE(ci, 0);
    const double ex[4] = {2, 0, -2, 0}, ey[4] = {0, 2, 0, -2}, eb[4] = {b, 0, b, 0};
    for (int i = 0; i < 4; ++i) {
        double x = 0, y = 0, bulge = 0;
        ASSERT_EQ(swmm_curve_get_vertex(o.e, ci, i, &x, &y, &bulge), SWMM_OK) << "vertex " << i;
        EXPECT_DOUBLE_EQ(x, ex[i]) << "vertex " << i;
        EXPECT_DOUBLE_EQ(y, ey[i]) << "vertex " << i;
        EXPECT_DOUBLE_EQ(bulge, eb[i]) << "vertex " << i;
    }
    double x = 0, y = 0, bulge = 0;
    EXPECT_NE(swmm_curve_get_vertex(o.e, ci, 4, &x, &y, &bulge), SWMM_OK) << "a fifth vertex";
}

TEST(XpolygonRowRule, TwoVerticesOnOneRowAreRefusedNamingTheCurveAndTheRow) {
    const double b = std::tan(kPi / 8.0);
    // The six-value row that used to pass as two arcs (and as three chords on another curve).
    const Opened o =
        open("two_per_row", "PCIRC  XPOLYGON  2  0  " + num(b) + "  0  2  " + num(b) +
                                "\nPCIRC  -2  0  " + num(b) + "\nPCIRC  0  -2  " + num(b) + "\n");
    EXPECT_NE(o.rc, SWMM_OK);
    EXPECT_NE(o.errors.find("ERROR 171"), std::string::npos) << o.errors;
    EXPECT_NE(o.errors.find("PCIRC"), std::string::npos) << o.errors;
    EXPECT_NE(o.errors.find("row 1"), std::string::npos) << o.errors;
}

TEST(XpolygonRowRule, AShortRowAndALongRowAreRefusedByRow) {
    const double b = std::tan(kPi / 8.0);
    const Opened one = open("one_value", "PCIRC  XPOLYGON  2  0  " + num(b) +
                                             "\nPCIRC  0\n"
                                             "PCIRC  -2  0  " +
                                             num(b) + "\nPCIRC  0  -2  " + num(b) + "\n");
    EXPECT_NE(one.rc, SWMM_OK);
    EXPECT_NE(one.errors.find("PCIRC"), std::string::npos) << one.errors;
    EXPECT_NE(one.errors.find("row 2"), std::string::npos) << one.errors;

    // Four values used to read as two straight vertices.
    const Opened four = open("four_values", "PCIRC  XPOLYGON  2  0\nPCIRC  0  2\nPCIRC  -2  0\n"
                                            "PCIRC  0  -2  1  1\n");
    EXPECT_NE(four.rc, SWMM_OK);
    EXPECT_NE(four.errors.find("PCIRC"), std::string::npos) << four.errors;
    EXPECT_NE(four.errors.find("row 4"), std::string::npos) << four.errors;
}

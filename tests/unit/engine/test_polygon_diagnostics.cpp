/**
 * @file test_polygon_diagnostics.cpp
 * @brief A POLYGON section that cannot be built is an error that names the link, the curve and
 *        the reason; an unknown XSECT_GEOMETRY value is an error; an EXACT compile failure has a
 *        warning of its own.
 *
 * The resolver used to skip a POLYGON link silently when its row named no curve, an unknown curve,
 * a curve of another type or one with fewer than three vertices (the link routed with a zero
 * section), reported a refused boundary as "POLYGON boundary error 2", and ignored an option value
 * it did not know. Writes its decks under tests/output/polygon_diagnostics.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>

#include <openswmm/engine/openswmm_engine.h>

#include "core/ErrorCodes.hpp"

namespace fs = std::filesystem;

namespace {

constexpr double kPi = 3.14159265358979323846;

fs::path outDir() {
    const fs::path dir = fs::path(OPENSWMM_FV_TEST_OUT_DIR) / "polygon_diagnostics";
    fs::create_directories(dir);
    return dir;
}

std::string num(double v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.17g", v);
    return buf;
}

/// A closed four-arc circle of radius 2 as XPOLYGON rows, one vertex per row.
std::string circleRows(const std::string& name) {
    const std::string b = num(std::tan(kPi / 8.0));
    return name + "  XPOLYGON  2  0  " + b + "\n" + name + "  0  2  " + b + "\n" + name +
           "  -2  0  " + b + "\n" + name + "  0  -2  " + b + "\n";
}

/// One conduit C0 whose [XSECTIONS] row is @p xsection, with @p curves and extra @p options.
fs::path writeDeck(const std::string& name, const std::string& xsection, const std::string& curves,
                   const std::string& options = "") {
    const fs::path path = outDir() / (name + ".inp");
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         DYNWAVE\n"
          "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             01:00:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         5\n"
       << options
       << "\n[JUNCTIONS]\nJ0  40.0  12.0  0  0  0\n\n[OUTFALLS]\nO1  39.6  FREE  NO\n\n"
          "[CONDUITS]\nC0  J0  O1  200.0  0.013  0  0  0\n\n"
          "[XSECTIONS]\n"
       << xsection << "\n\n[CURVES]\n"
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
    bool has(const char* text) const { return errors.find(text) != std::string::npos; }
};

Opened open(const std::string& name, const std::string& xsection, const std::string& curves,
            const std::string& options = "") {
    Opened o;
    const fs::path inp = writeDeck(name, xsection, curves, options);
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

const char* kPolygonRow = "C0  POLYGON  1.0  0  0  0  1  PCIRC";

} // namespace

TEST(PolygonDiagnostics, AWellFormedSectionOpens) {
    const Opened o = open("ok", kPolygonRow, circleRows("PCIRC"));
    EXPECT_EQ(o.rc, SWMM_OK) << o.errors;
}

TEST(PolygonDiagnostics, AnUnknownCurveNamesTheLinkAndTheCurve) {
    const Opened o =
        open("unknown_curve", "C0  POLYGON  1.0  0  0  0  1  NOPE", circleRows("PCIRC"));
    EXPECT_NE(o.rc, SWMM_OK);
    EXPECT_TRUE(o.has("ERROR 119")) << o.errors;
    EXPECT_TRUE(o.has("C0")) << o.errors;
    EXPECT_TRUE(o.has("NOPE")) << o.errors;
}

TEST(PolygonDiagnostics, ACurveOfAnotherTypeIsRefused) {
    const Opened o = open("wrong_type", "C0  POLYGON  1.0  0  0  0  1  PST",
                          "PST  STORAGE  0  10\nPST  1  12\nPST  2  14\n");
    EXPECT_NE(o.rc, SWMM_OK);
    EXPECT_TRUE(o.has("ERROR 119")) << o.errors;
    EXPECT_TRUE(o.has("C0")) << o.errors;
    EXPECT_TRUE(o.has("PST")) << o.errors;
    EXPECT_TRUE(o.has("XPOLYGON")) << o.errors;
}

TEST(PolygonDiagnostics, FewerThanThreeVerticesIsRefused) {
    const Opened o = open("two_vertices", kPolygonRow, "PCIRC  XPOLYGON  0  0\nPCIRC  2  0\n");
    EXPECT_NE(o.rc, SWMM_OK);
    EXPECT_TRUE(o.has("ERROR 119")) << o.errors;
    EXPECT_TRUE(o.has("C0")) << o.errors;
    EXPECT_TRUE(o.has("PCIRC")) << o.errors;
    EXPECT_TRUE(o.has("3 vertices")) << o.errors;
}

TEST(PolygonDiagnostics, ARefusedBoundaryNamesTheReasonAndTheElements) {
    // A bow tie with a non-zero signed area: the chord (0,0)->(3,3) crosses (3,0)->(0,2).
    const Opened o = open("bow_tie", kPolygonRow,
                          "PCIRC  XPOLYGON  0  0\nPCIRC  3  3\nPCIRC  3  0\nPCIRC  0  2\n");
    EXPECT_NE(o.rc, SWMM_OK);
    EXPECT_TRUE(o.has("ERROR 171")) << o.errors;
    EXPECT_TRUE(o.has("PCIRC")) << o.errors;
    EXPECT_TRUE(o.has("C0")) << o.errors;
    EXPECT_TRUE(o.has("SELF_INTERSECTING")) << o.errors;
    EXPECT_TRUE(o.has("chords ")) << o.errors;
    EXPECT_FALSE(o.has("boundary error 2")) << o.errors;
}

TEST(PolygonDiagnostics, AnUnknownXsectGeometryValueIsAnError) {
    const Opened o =
        open("bad_option", kPolygonRow, circleRows("PCIRC"), "XSECT_GEOMETRY       APPROXIMATE\n");
    EXPECT_NE(o.rc, SWMM_OK);
    EXPECT_TRUE(o.has("ERROR 205")) << o.errors;
    EXPECT_TRUE(o.has("APPROXIMATE")) << o.errors;
    const Opened ok =
        open("good_option", kPolygonRow, circleRows("PCIRC"), "XSECT_GEOMETRY       EXACT\n");
    EXPECT_EQ(ok.rc, SWMM_OK) << ok.errors;
}

TEST(PolygonDiagnostics, TheExactFallbackWarningNamesTheLink) {
    // A circle always compiles, so the branch cannot be reached from a deck; the message it
    // would emit is what a user sees, and it must name the link and the option.
    const std::string w = openswmm::format_warning(openswmm::WARN_XSECT_EXACT_FALLBACK, "C7");
    EXPECT_NE(w.find("C7"), std::string::npos) << w;
    EXPECT_NE(w.find("EXACT"), std::string::npos) << w;
    EXPECT_NE(w.find("LEGACY"), std::string::npos) << w;
}

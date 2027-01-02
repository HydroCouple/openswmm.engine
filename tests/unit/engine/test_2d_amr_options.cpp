// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_2d_amr_options.cpp
 * @brief [2D_OPTIONS] AMR, AMR_TERRAIN_TOL, AMR_TERRAIN_RATIO, AMR_SURFACE_TOL, AMR_INTERVAL
 * and AMR_MIN_LEVEL: the keys, their writers, and the refusal of AMR DYNAMIC while adaptive
 * coarsening is not built (plan 2D_AMR_COARSENING_REFRAME_PLAN_2026-12-19, phases A0' and A3').
 *
 * The working directory is tests/unit/engine/data; files go to ./amr_options_out/.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "2d/data/SolverOptions2D.hpp"
#include "2d/input/SectionHandlers2D.hpp"
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>

using namespace openswmm::twoD;
namespace fs = std::filesystem;

namespace {

const fs::path kDir = "amr_options_out";

/// A flat closed 10 m x 10 m pair of triangles beside a one-pipe network; `extra` is appended
/// to [2D_OPTIONS].
std::string deck(const std::string& extra) {
    return "[OPTIONS]\n"
           "FLOW_UNITS           CMS\n"
           "FLOW_ROUTING         DYNWAVE\n"
           "START_DATE           01/01/2026\n"
           "START_TIME           00:00:00\n"
           "END_DATE             01/01/2026\n"
           "END_TIME             00:10:00\n"
           "REPORT_STEP          00:05:00\n"
           "WET_STEP             00:01:00\n"
           "DRY_STEP             00:01:00\n"
           "ROUTING_STEP         5\n"
           "\n[JUNCTIONS]\nJ1      0.0   1.0       0          0         0\n"
           "\n[OUTFALLS]\nO1     -0.5    FREE  NO\n"
           "\n[CONDUITS]\nC1      J1    O1  30.0    0.013      0         0          0\n"
           "\n[XSECTIONS]\nC1      CIRCULAR  0.3    0      0      0      1\n"
           "\n[2D_OPTIONS]\n"
           "MOMENTUM_EQUATION FULL_SWE\n"
           "REPORT_2D        NO\n" +
           extra +
           "\n[2D_VERTICES]\n"
           " 0.0    0.0   1.0\n"
           "10.0    0.0   1.0\n"
           "10.0   10.0   1.0\n"
           " 0.0   10.0   1.0\n"
           "\n[2D_TRIANGLES]\n"
           "0     1   2   0.03\n"
           "0     2   3   0.03\n";
}

std::string write(const std::string& name, const std::string& text) {
    fs::create_directories(kDir);
    const auto path = (kDir / (name + ".inp")).string();
    std::ofstream(path) << text;
    return path;
}

std::string slurp(const std::string& path) {
    std::ifstream f(path);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

} // namespace

TEST(AmrOptions, DefaultsFormatAndListing) {
    const SolverOptions2D o;
    EXPECT_EQ(o.amr, 0);
    EXPECT_EQ(o.amr_terrain_tol, 0.05);
    EXPECT_EQ(format2DOptionValue(o, "AMR"), "OFF");
    EXPECT_EQ(format2DOptionValue(o, "AMR_TERRAIN_TOL"), "0.05");

    // Listed together, in this order, after LTS_WINDOW_ALIGN.
    const auto keys = current2DOptionKeys();
    const auto at = std::find_if(keys.begin(), keys.end(), [](const char* k) {
        return std::string_view(k) == "LTS_WINDOW_ALIGN";
    });
    ASSERT_NE(at, keys.end());
    const std::vector<std::string_view> want = {"AMR", "AMR_TERRAIN_TOL"};
    ASSERT_GE(keys.end() - at, static_cast<std::ptrdiff_t>(want.size() + 1));
    for (std::size_t i = 0; i < want.size(); ++i) {
        EXPECT_EQ(std::string_view(at[static_cast<std::ptrdiff_t>(i) + 1]), want[i]);
        EXPECT_TRUE(is2DOptionKey(std::string(want[i])));
    }
    // The keys of the superseded static design are not options.
    for (const char* gone : {"AMR_MAX_LEVEL", "AMR_COUPLING_LEVEL"})
        EXPECT_FALSE(is2DOptionKey(gone)) << gone;
}

TEST(AmrOptions, ParseAcceptsRangesAndRefusesTheRest) {
    SolverOptions2D o;
    ASSERT_TRUE(parse2DOptionsLine({"AMR", "dynamic"}, o).empty());
    EXPECT_EQ(o.amr, 1);
    EXPECT_EQ(format2DOptionValue(o, "AMR"), "DYNAMIC");
    ASSERT_TRUE(parse2DOptionsLine({"AMR", "OFF"}, o).empty());
    EXPECT_EQ(o.amr, 0);

    // STATIC (the superseded design) and anything else is an unknown word that leaves the
    // value as it was.
    for (const char* bad : {"STATIC", "ON", "YES", "", "1"})
        EXPECT_FALSE(parse2DOptionsLine({"AMR", bad}, o).empty()) << bad;
    EXPECT_EQ(o.amr, 0);

    for (const char* gone : {"AMR_MAX_LEVEL", "AMR_COUPLING_LEVEL"})
        EXPECT_FALSE(parse2DOptionsLine({gone, "2"}, o).empty()) << gone;

    ASSERT_TRUE(parse2DOptionsLine({"AMR_TERRAIN_TOL", "0"}, o).empty());
    EXPECT_EQ(o.amr_terrain_tol, 0.0);
    ASSERT_TRUE(parse2DOptionsLine({"AMR_TERRAIN_TOL", "0.125"}, o).empty());
    EXPECT_EQ(o.amr_terrain_tol, 0.125);
    EXPECT_EQ(format2DOptionValue(o, "AMR_TERRAIN_TOL"), "0.125");
    for (const char* bad : {"-0.01", "nan", "inf", "x"})
        EXPECT_FALSE(parse2DOptionsLine({"AMR_TERRAIN_TOL", bad}, o).empty()) << bad;
    EXPECT_EQ(o.amr_terrain_tol, 0.125);
}

// The writers keep each key only when it differs from its default, so a model that sets none
// is saved as it was; the .inp and the GeoPackage read back the values written.
TEST(AmrOptions, WritersKeepTheKeysOnlyWhenSet) {
    struct Case {
        std::string name, extra;
        std::vector<std::pair<std::string, std::string>> want; ///< key, value read back
    };
    const std::vector<Case> cases = {
        {"defaults",
         "",
         {{"AMR", "OFF"}, {"AMR_TERRAIN_TOL", "0.05"}, {"FLUX_PRECISION", "DOUBLE"}}},
        {"set",
         "AMR DYNAMIC\nAMR_TERRAIN_TOL 0.2\nFLUX_PRECISION SINGLE\n",
         {{"AMR", "DYNAMIC"}, {"AMR_TERRAIN_TOL", "0.2"}, {"FLUX_PRECISION", "SINGLE"}}},
    };
    const char* kGpkgId = "org.hydrocouple.openswmm.plugins.geopackage";
    for (const auto& c : cases) {
        SWMM_Engine e = swmm_engine_create();
        const auto inp = write("writer_" + c.name, deck(c.extra));
        ASSERT_EQ(swmm_engine_open(e, inp.c_str(), "", "", nullptr), SWMM_OK)
            << swmm_get_last_error_msg(e);
        const auto saved = (kDir / ("writer_" + c.name + ".written.inp")).string();
        ASSERT_EQ(swmm_model_write(e, saved.c_str()), SWMM_OK);
        const auto text = slurp(saved);
        if (c.extra.empty()) {
            EXPECT_EQ(text.find("\nAMR"), std::string::npos) << text;
            EXPECT_EQ(text.find("FLUX_PRECISION"), std::string::npos) << text;
        } else {
            EXPECT_NE(text.find("AMR                    DYNAMIC\n"), std::string::npos) << text;
            EXPECT_NE(text.find("AMR_TERRAIN_TOL        0.20000000000000001\n"), std::string::npos)
                << text;
        }

        const auto gpkg = (kDir / ("writer_" + c.name + ".gpkg")).string();
        std::error_code ec;
        for (const char* sfx : {"", "-wal", "-shm"})
            fs::remove(gpkg + sfx, ec);
        const int rc = swmm_model_write_with_plugin(e, gpkg.c_str(), kGpkgId);
        swmm_engine_close(e);
        swmm_engine_destroy(e);

        for (const std::string& path : {saved, rc == SWMM_OK ? gpkg : std::string()}) {
            if (path.empty())
                continue;
            SWMM_Engine back = swmm_engine_create();
            const bool gp = path == gpkg;
            ASSERT_EQ(swmm_engine_open(back, path.c_str(), "", "", gp ? kGpkgId : nullptr), SWMM_OK)
                << path;
            for (const auto& [key, value] : c.want) {
                char buf[64] = {};
                ASSERT_EQ(swmm_options_get_ext(back, key.c_str(), buf, sizeof buf), SWMM_OK) << key;
                EXPECT_STREQ(buf, value.c_str()) << path << " " << key;
            }
            swmm_engine_close(back);
            swmm_engine_destroy(back);
        }
        if (rc != SWMM_OK)
            std::printf("geopackage plugin unavailable (rc=%d); the .inp round trip ran\n", rc);
    }
}

// Until adaptive coarsening is built, a model asking for it is refused when the 2D surface is
// set up, with a diagnostic that names the key. AMR OFF runs.
TEST(AmrOptions, DynamicIsRefusedUntilBuilt) {
    for (const std::string mode : {"OFF", "DYNAMIC"}) {
        const auto inp = write("refuse_" + mode, deck("AMR " + mode + "\n"));
        const auto rpt = (kDir / ("refuse_" + mode + ".rpt")).string();
        const auto out = (kDir / ("refuse_" + mode + ".out")).string();
        SWMM_Engine e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr), SWMM_OK)
            << swmm_get_last_error_msg(e);
        int rc = swmm_engine_initialize(e);
        if (rc == SWMM_OK)
            rc = swmm_engine_start(e, 0);
        std::string why = swmm_get_last_error_msg(e) ? swmm_get_last_error_msg(e) : "";
        if (rc == SWMM_OK)
            swmm_engine_end(e);
        swmm_engine_close(e);
        swmm_engine_destroy(e);
        why += slurp(rpt);
        if (mode == "OFF") {
            EXPECT_EQ(rc, SWMM_OK) << why;
        } else {
            EXPECT_NE(rc, SWMM_OK);
            EXPECT_NE(why.find("AMR DYNAMIC needs a [2D_REFINEMENT] tree"), std::string::npos)
                << why;
        }
    }
}

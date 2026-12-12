// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_2d_order2_hancock.cpp
 * @brief [2D_OPTIONS] ORDER2_TIME_SCHEME RK2|HANCOCK: the key, its writers, and the capability bit
 * that keeps accelerators from serving HANCOCK.
 *
 * HANCOCK (MUSCL-Hancock) advances RECONSTRUCTION_ORDER 2 in one stage: each face's traces are
 * advanced half a step by their cell's limited gradients, so every face is solved once per step
 * instead of twice (SSP-RK2). Its accuracy and balance gates run inside the existing order-2
 * tests, each of which also runs HANCOCK: the Stoker dam break and lake at rest
 * (test_2d_momentum_modes.cpp), the Thacker basins and the emerged bump
 * (test_2d_cpu_correctness.cpp) and the walled strips (test_2d_lake_at_rest_order2.cpp).
 * Being single-stage, it couples as order 1 does; those gates sit with the owners they test:
 * groundwater (test_gw_transport_kernel.cpp), live passive exchange
 * (test_changing_volume_storage_exchange.cpp) and checkpoints (test_engine_checkpoint.cpp).
 * The working directory is tests/unit/engine/data; files go to 2d_lake_at_rest_order2/_hancock_*.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

#include "2d/data/SolverOptions2D.hpp"
#include "2d/input/SectionHandlers2D.hpp"
#include "2d/solver/SurfaceCapabilities.hpp"
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>

#ifdef OPENSWMM_ORDER2_RESULTS_FILE_TEST
#include <hdf5.h>
#endif

using namespace openswmm::twoD;
namespace fs = std::filesystem;

namespace {

const fs::path kDir = "2d_lake_at_rest_order2";

/// A two-triangle surface-only FULL_SWE order-2 model; `extra` is appended verbatim.
std::string deck(const std::string& scheme, const std::string& extra = "") {
    return "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nIGNORE_QUALITY YES\n"
           "START_DATE 01/01/2026\nSTART_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 00:00:05\n"
           "REPORT_START_DATE 01/01/2026\nREPORT_START_TIME 00:00:00\nROUTING_STEP 1\n"
           "REPORT_STEP 00:00:01\n"
           "[2D_OPTIONS]\nMOMENTUM_EQUATION FULL_SWE\nRECONSTRUCTION_ORDER 2\n"
           "ORDER2_TIME_SCHEME " +
           scheme +
           "\nREPORT_2D NO\nMAX_TIMESTEP .05\nLTS_TIERS 1\nEVAPORATION NO\n"
           "[2D_VERTICES]\n0 0 .5\n4 0 .5\n0 2 .5\n4 2 .5\n"
           "[2D_TRIANGLES]\n0 1 2 .03 .04\n1 3 2 .03 .03\n" +
           extra;
}

std::string write(const std::string& name, const std::string& text) {
    const auto path = (kDir / ("_hancock_" + name + ".inp")).string();
    std::ofstream(path) << text;
    return path;
}

std::string slurp(const std::string& path) {
    std::ifstream f(path);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

/// Open, initialize and start a deck; empty on success, else the engine's error.
std::string startError(const std::string& inp) {
    SWMM_Engine e = swmm_engine_create();
    const std::string rpt = inp.substr(0, inp.size() - 4) + ".rpt";
    std::string error;
    if (swmm_engine_open(e, inp.c_str(), rpt.c_str(), "", nullptr) != SWMM_OK ||
        swmm_engine_initialize(e) != SWMM_OK || swmm_engine_start(e, 0) != SWMM_OK)
        error = swmm_get_last_error_msg(e);
    else
        swmm_engine_end(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return error;
}

} // namespace

TEST(Order2Hancock, OptionParsesFormatsAndIsListed) {
    SolverOptions2D o;
    EXPECT_EQ(o.order2_time_scheme, 0);
    EXPECT_EQ(format2DOptionValue(o, "ORDER2_TIME_SCHEME"), "RK2");
    EXPECT_TRUE(is2DOptionKey("ORDER2_TIME_SCHEME"));
    const auto keys = current2DOptionKeys();
    const auto at = std::find_if(keys.begin(), keys.end(), [](const char* k) {
        return std::string_view(k) == "ORDER2_TIME_SCHEME";
    });
    ASSERT_NE(at, keys.end());
    ASSERT_NE(at, keys.begin());
    EXPECT_EQ(std::string_view(*(at - 1)), "RECONSTRUCTION_ORDER");

    ASSERT_TRUE(parse2DOptionsLine({"ORDER2_TIME_SCHEME", "hancock"}, o).empty());
    EXPECT_EQ(o.order2_time_scheme, 1);
    EXPECT_EQ(format2DOptionValue(o, "ORDER2_TIME_SCHEME"), "HANCOCK");
    for (const char* bad : {"RK3", "", "1"})
        EXPECT_FALSE(parse2DOptionsLine({"ORDER2_TIME_SCHEME", bad}, o).empty()) << bad;
    EXPECT_EQ(o.order2_time_scheme, 1);
    ASSERT_TRUE(parse2DOptionsLine({"ORDER2_TIME_SCHEME", "RK2"}, o).empty());
    EXPECT_EQ(o.order2_time_scheme, 0);
}

TEST(Order2Hancock, WritersKeepTheSchemeAndOmitTheDefault) {
    for (const std::string scheme : {"RK2", "HANCOCK"}) {
        SWMM_Engine e = swmm_engine_create();
        const auto inp = write("writer_" + scheme, deck(scheme));
        ASSERT_EQ(swmm_engine_open(e, inp.c_str(), "", "", nullptr), SWMM_OK)
            << swmm_get_last_error_msg(e);
        const auto saved = (kDir / ("_hancock_writer_" + scheme + "_written.inp")).string();
        ASSERT_EQ(swmm_model_write(e, saved.c_str()), SWMM_OK);
        const auto text = slurp(saved);
        if (scheme == "RK2")
            EXPECT_EQ(text.find("ORDER2_TIME_SCHEME"), std::string::npos);
        else
            EXPECT_NE(text.find("ORDER2_TIME_SCHEME     HANCOCK"), std::string::npos);

        const auto gpkg = (kDir / ("_hancock_writer_" + scheme + ".gpkg")).string();
        std::error_code ec;
        for (const char* sfx : {"", "-wal", "-shm"})
            fs::remove(gpkg + sfx, ec);
        const char* kGpkgId = "org.hydrocouple.openswmm.plugins.geopackage";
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
            char buf[32] = {};
            ASSERT_EQ(swmm_options_get_ext(back, "ORDER2_TIME_SCHEME", buf, sizeof buf), SWMM_OK);
            EXPECT_STREQ(buf, scheme.c_str()) << path;
            swmm_engine_close(back);
            swmm_engine_destroy(back);
        }
        if (rc != SWMM_OK)
            std::printf("geopackage plugin unavailable (rc=%d); the .inp round trip ran\n", rc);
    }
}

TEST(Order2Hancock, OnlyTheCpuMarcherServesHancock) {
    SolverOptions2D o;
    o.momentum = Momentum2D::FULL_SWE;
    o.reconstruction_order = 2;
    EXPECT_FALSE(requiredSurfaceCapabilities(o, false, false) & OPENSWMM_GPU_CAP_SWE_HANCOCK);
    o.order2_time_scheme = 1;
    const auto need = requiredSurfaceCapabilities(o, false, false);
    EXPECT_TRUE(need & OPENSWMM_GPU_CAP_SWE_ORDER2);
    EXPECT_TRUE(need & OPENSWMM_GPU_CAP_SWE_HANCOCK);
    EXPECT_FALSE(kKokkosSurfaceCapabilities & OPENSWMM_GPU_CAP_SWE_HANCOCK);
    EXPECT_EQ(surfaceCapabilityNames(OPENSWMM_GPU_CAP_SWE_HANCOCK), "ORDER2_TIME_SCHEME HANCOCK");
    // The scheme only matters at order 2.
    o.reconstruction_order = 1;
    EXPECT_FALSE(requiredSurfaceCapabilities(o, false, false) & OPENSWMM_GPU_CAP_SWE_HANCOCK);
}

TEST(Order2Hancock, SurfaceOnlyModelRuns) {
    EXPECT_EQ(startError(write("surface", deck("HANCOCK"))), "");
}

#ifdef OPENSWMM_ORDER2_RESULTS_FILE_TEST
// The 2D results file names the scheme in a root attribute, order2_time_scheme = "HANCOCK",
// only when HANCOCK runs (FULL_SWE at order 2); RK2 and first-order files are unchanged.
TEST(Order2Hancock, ResultsFileNamesTheSchemeOnlyForHancock) {
    struct Case {
        std::string name, scheme;
        int order;
    };
    for (const Case& c : {Case{"rk2", "RK2", 2}, Case{"hancock", "HANCOCK", 2},
                          Case{"hancock_order1", "HANCOCK", 1}}) {
        const auto h5 = fs::absolute(kDir / ("_hancock_results_" + c.name + ".h5"));
        fs::remove(h5);
        auto text = deck(c.scheme);
        text.replace(text.find("REPORT_2D NO"), 12, "REPORT_2D YES\nOUTPUT_FILE " + h5.string());
        if (c.order == 1)
            text.replace(text.find("RECONSTRUCTION_ORDER 2"), 22, "RECONSTRUCTION_ORDER 1");
        const auto inp = write("results_" + c.name, text);
        const auto stem = inp.substr(0, inp.size() - 4);
        SWMM_Engine e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(e, inp.c_str(), (stem + ".rpt").c_str(), (stem + ".out").c_str(),
                                   nullptr),
                  SWMM_OK)
            << swmm_get_last_error_msg(e);
        ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK) << swmm_get_last_error_msg(e);
        ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK) << swmm_get_last_error_msg(e);
        double elapsed = 0;
        int status = SWMM_OK;
        while ((status = swmm_engine_step(e, &elapsed)) == SWMM_OK && elapsed > 0) {
        }
        EXPECT_EQ(status, SWMM_OK) << c.name;
        EXPECT_EQ(swmm_engine_end(e), SWMM_OK) << c.name;
        swmm_engine_close(e);
        swmm_engine_destroy(e);

        const hid_t file = H5Fopen(h5.string().c_str(), H5F_ACC_RDONLY, H5P_DEFAULT);
        ASSERT_GE(file, 0) << h5;
        const htri_t has = H5Aexists(file, "order2_time_scheme");
        if (c.name != "hancock") {
            EXPECT_EQ(has, 0) << c.name;
        } else {
            ASSERT_GT(has, 0);
            const hid_t attr = H5Aopen(file, "order2_time_scheme", H5P_DEFAULT);
            const hid_t type = H5Aget_type(attr);
            std::string value(H5Tget_size(type), '\0');
            EXPECT_GE(H5Aread(attr, type, value.data()), 0);
            EXPECT_STREQ(value.c_str(), "HANCOCK");
            H5Tclose(type);
            H5Aclose(attr);
        }
        H5Fclose(file);
    }
}
#endif

TEST(Order2Hancock, CoupledGroundwaterModelRuns) {
    const std::string aquifer = "[2D_AQUIFER_OPTIONS]\nCLOSURE CLOSED_FORM\nNODE_ENROLMENT ROWS\n"
                                "LINK_SEEPAGE NONE\nGW_ET NONE\n"
                                "[2D_AQUIFER]\n* 36 1 .45 .1 2 HG0 .3 C_LOSS .02\n";
    EXPECT_EQ(startError(write("gw_rk2", deck("RK2", aquifer))), "");
    EXPECT_EQ(startError(write("gw", deck("HANCOCK", aquifer))), "");
}

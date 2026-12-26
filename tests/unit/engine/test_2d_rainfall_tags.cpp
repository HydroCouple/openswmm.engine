// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      test_2d_rainfall_tags.cpp
 * @brief     Issue #411: [2D_RAINFALL] (rain gage and factor per region tag) and
 *            swmm_2d_force_rainfall_bulk.
 *
 * @details Inputs and outputs land in ./rainfall_tags_out/ (working directory
 *          tests/unit/engine/data) for review.
 *
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_edit.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_forcing.h>
#include <openswmm/engine/openswmm_gages.h>
#include <openswmm/engine/openswmm_heat.h>
#include <openswmm/engine/openswmm_infil2d.h>
#include <openswmm/engine/openswmm_model.h>

namespace fs = std::filesystem;

namespace {

const fs::path kOut = "rainfall_tags_out";
constexpr double kMmHr = 0.001 / 3600.0; // mm/hr -> m/s

/// Four flat cells tagged URBAN, URBAN, PARK and (none); gages A 10, B 40 and C 100 mm/hr held
/// for the ten-minute run. @p section goes first, so its gages are read after it.
std::string deck(const std::string& section, const std::string& mode = "SYSTEM") {
    return section +
           "\n[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2026\n"
           "END_DATE 01/01/2026\nEND_TIME 00:10:00\nROUTING_STEP 5\nWET_STEP 00:01:00\n"
           "DRY_STEP 00:01:00\nREPORT_STEP 00:05:00\n"
           "[RAINGAGES]\nA INTENSITY 1:00 1.0 TIMESERIES TA\nB INTENSITY 1:00 1.0 TIMESERIES TB\n"
           "C INTENSITY 1:00 1.0 TIMESERIES TC\n"
           "[TIMESERIES]\nTA 0:00 10\nTB 0:00 40\nTC 0:00 100\n"
           "[2D_OPTIONS]\nRAINFALL_MODE " +
           mode +
           "\n[2D_VERTICES]\n0 0 0\n20 0 0\n20 20 0\n0 20 0\n10 10 0\n"
           "[2D_TRIANGLES]\n0 1 4 0.03 0 URBAN\n1 2 4 0.03 0 URBAN\n2 3 4 0.03 0 PARK\n"
           "3 0 4 0.03 0\n";
}

std::string readAll(const fs::path& p) {
    std::ifstream f(p);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}

/// An existing input, as opposed to deck text.
struct Input {
    fs::path path;
    std::string plugin; ///< Empty for an .inp.
};

/// One engine on one deck; closed and destroyed with the scope.
struct Model {
    SWMM_Engine e = swmm_engine_create();
    int opened = 0;
    Model(const std::string& stem, const std::string& text) {
        fs::create_directories(kOut);
        const fs::path inp = kOut / (stem + ".inp");
        std::ofstream(inp) << text;
        open(inp, stem);
    }
    Model(const Input& input, const std::string& stem) {
        open(input.path, stem, input.plugin.empty() ? nullptr : input.plugin.c_str());
    }
    void open(const fs::path& input, const std::string& stem, const char* plugin = nullptr) {
        opened =
            swmm_engine_open(e, input.string().c_str(), (kOut / (stem + ".rpt")).string().c_str(),
                             (kOut / (stem + ".out")).string().c_str(), plugin);
    }
    Model(const Model&) = delete;
    Model& operator=(const Model&) = delete;
    ~Model() {
        swmm_engine_close(e);
        swmm_engine_destroy(e);
    }
    void run(double seconds) {
        double t = 0.0;
        int rc = SWMM_OK;
        do
            rc = swmm_engine_step(e, &t);
        while (rc == SWMM_OK && t > 0.0 && t * 86400.0 < seconds - 1.0);
        ASSERT_EQ(rc, SWMM_OK);
    }
    std::vector<double> rain() {
        std::vector<double> r(4);
        EXPECT_EQ(swmm_2d_get_rainfall_bulk(e, r.data()), SWMM_OK);
        return r;
    }
    /// Rows as "TAG gage factor;".
    std::string rows() {
        int n = 0;
        EXPECT_EQ(swmm_2d_rainfall_tags_count(e, &n), SWMM_OK);
        std::ostringstream s;
        for (int r = 0; r < n; ++r) {
            char tag[32];
            int gage = -1;
            double factor = 0.0;
            EXPECT_EQ(swmm_2d_rainfall_tags_get_tag(e, r, tag, sizeof tag), SWMM_OK);
            EXPECT_EQ(swmm_2d_rainfall_tags_get(e, r, &gage, &factor), SWMM_OK);
            s << tag << ' ' << gage << ' ' << factor << ';';
        }
        return s.str();
    }
};

void expectRain(const std::vector<double>& got, const std::vector<double>& mm_hr) {
    ASSERT_EQ(got.size(), mm_hr.size());
    for (std::size_t i = 0; i < got.size(); ++i)
        EXPECT_NEAR(got[i], mm_hr[i] * kMmHr, 1e-12) << "cell " << i;
}

const char* kRows = "[2D_RAINFALL]\n;;Tag Gage Factor\nURBAN B 0.8\nPARK A\n";

} // namespace

TEST(Rainfall2DTags, TaggedCellsTakeTheirGageAndTheRestFollowTheMode) {
    Model m("system", deck(kRows));
    ASSERT_EQ(m.opened, SWMM_OK);
    EXPECT_EQ(m.rows(), "URBAN 1 0.8;PARK 0 1;");
    ASSERT_EQ(swmm_engine_initialize(m.e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(m.e, 1), SWMM_OK);
    m.run(600);
    expectRain(m.rain(), {32, 32, 10, 50}); // the untagged cell takes the mean of the gages

    int method = 0, count = 0, gage = -1;
    double w = 0.0;
    ASSERT_EQ(swmm_2d_get_rainfall_weights(m.e, 0, &method, &gage, &w, 1, &count), SWMM_OK);
    EXPECT_EQ(method, 3);
    EXPECT_EQ(count, 1);
    EXPECT_EQ(gage, 1);
    EXPECT_DOUBLE_EQ(w, 0.8);
    ASSERT_EQ(swmm_2d_get_rainfall_weights(m.e, 3, &method, &gage, &w, 1, &count), SWMM_OK);
    EXPECT_EQ(method, -1);

    // The ledger books the same water: rate x area x time, 100 m2 a cell.
    std::vector<double> volume(4);
    ASSERT_EQ(swmm_2d_get_rain_volume_bulk(m.e, volume.data()), SWMM_OK);
    EXPECT_NEAR(volume[0], 32 * kMmHr * 100 * 600, 1e-6);
    EXPECT_NEAR(volume[2], 10 * kMmHr * 100 * 600, 1e-6);
}

// Under NONE only the tagged cells get rain, and their gages still advance.
TEST(Rainfall2DTags, ModeNoneRainsOnTheTaggedCellsOnly) {
    std::string text = deck(kRows, "NONE");
    const std::string flat = "TB 0:00 40\n";
    text.replace(text.find(flat), flat.size(), "TB 0:00 40\nTB 0:05 0\n");
    const std::string gage = "B INTENSITY 1:00";
    text.replace(text.find(gage), gage.size(), "B INTENSITY 0:05");
    Model m("none", text);
    ASSERT_EQ(m.opened, SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(m.e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(m.e, 1), SWMM_OK);
    m.run(240);
    expectRain(m.rain(), {32, 32, 10, 0});
    m.run(600);
    expectRain(m.rain(), {0, 0, 10, 0});
}

TEST(Rainfall2DTags, RoundTripsThroughInpGeoPackageAndHdf5) {
    Model m("source", deck(kRows));
    ASSERT_EQ(m.opened, SWMM_OK);
    const fs::path inp = kOut / "written.inp";
    ASSERT_EQ(swmm_model_write(m.e, inp.string().c_str()), SWMM_OK);
    EXPECT_NE(readAll(inp).find("URBAN            B                0.8\n"), std::string::npos);
    Model back(Input{inp, {}}, "written");
    ASSERT_EQ(back.opened, SWMM_OK);
    EXPECT_EQ(back.rows(), m.rows());

    for (const char* kind : {"geopackage", "hdf5"}) {
        const fs::path project =
            kOut / (std::string("written.") + (kind[0] == 'g' ? "gpkg" : "h5"));
        std::error_code ec;
        for (const char* sfx : {"", "-wal", "-shm"})
            fs::remove(project.string() + sfx, ec);
        const std::string id = std::string("org.hydrocouple.openswmm.plugins.") + kind;
        if (swmm_model_write_with_plugin(m.e, project.string().c_str(), id.c_str()) != SWMM_OK) {
            std::cout << kind << " plugin unavailable; not checked\n";
            continue;
        }
        Model from(Input{project, id}, std::string("from_") + kind);
        ASSERT_EQ(from.opened, SWMM_OK) << kind;
        EXPECT_EQ(from.rows(), m.rows()) << kind;
    }

    // No rows, no section.
    Model bare("bare", deck(""));
    ASSERT_EQ(bare.opened, SWMM_OK);
    ASSERT_EQ(swmm_model_write(bare.e, inp.string().c_str()), SWMM_OK);
    EXPECT_EQ(readAll(inp).find("[2D_RAINFALL]"), std::string::npos);
}

TEST(Rainfall2DTags, BadRowsRefuseTheModel) {
    int k = 0;
    for (const char* row : {"URBAN", "URBAN B 1 2", "URBAN B x", "URBAN B -1", "URBAN B nan",
                            "URBAN NOGAGE 1", "URBAN B\nURBAN A"}) {
        Model m("bad" + std::to_string(k++), deck("[2D_RAINFALL]\n" + std::string(row) + "\n"));
        EXPECT_NE(m.opened, SWMM_OK) << row;
    }
    // The tags are matched once the mesh is complete.
    Model m("unknown_tag", deck("[2D_RAINFALL]\nURBN B\n"));
    ASSERT_EQ(m.opened, SWMM_OK);
    EXPECT_NE(swmm_engine_initialize(m.e), SWMM_OK);
}

TEST(Rainfall2DTags, EditsThroughTheApi) {
    Model m("api", deck(""));
    ASSERT_EQ(m.opened, SWMM_OK);
    EXPECT_EQ(m.rows(), "");
    ASSERT_EQ(swmm_2d_rainfall_tags_set(m.e, "PARK", 2, 0.5), SWMM_OK);
    ASSERT_EQ(swmm_2d_rainfall_tags_set(m.e, "URBAN", 1, 1.0), SWMM_OK);
    ASSERT_EQ(swmm_2d_rainfall_tags_set(m.e, "PARK", 0, 2.0), SWMM_OK); // replaces in place
    EXPECT_EQ(m.rows(), "PARK 0 2;URBAN 1 1;");
    EXPECT_EQ(swmm_2d_rainfall_tags_set(m.e, "PARK", 3, 1.0), SWMM_ERR_BADINDEX);
    EXPECT_EQ(swmm_2d_rainfall_tags_set(m.e, "PARK", 0, -1.0), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_2d_rainfall_tags_set(m.e, "TWO WORDS", 0, 1.0), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_2d_rainfall_tags_set(m.e, "", 0, 1.0), SWMM_ERR_BADPARAM);
    ASSERT_EQ(swmm_2d_rainfall_tags_remove(m.e, "PARK"), SWMM_OK);
    ASSERT_EQ(swmm_2d_rainfall_tags_remove(m.e, "PARK"), SWMM_OK);
    EXPECT_EQ(m.rows(), "URBAN 1 1;");
    ASSERT_EQ(swmm_engine_initialize(m.e), SWMM_OK);
    EXPECT_EQ(swmm_2d_rainfall_tags_set(m.e, "PARK", 0, 1.0), SWMM_ERR_LIFECYCLE);
}

TEST(Rainfall2DTags, DeletingAGageDropsItsRowsAndUndoRestoresThem) {
    Model m("delete", deck("[2D_RAINFALL]\nURBAN A\nPARK C 0.5\n"));
    ASSERT_EQ(m.opened, SWMM_OK);
    SWMM_DeleteRecord record = nullptr;
    ASSERT_EQ(swmm_gage_delete_recorded(m.e, 0, nullptr, &record), SWMM_OK);
    EXPECT_EQ(m.rows(), "PARK 1 0.5;"); // C moved from index 2 to 1
    ASSERT_EQ(swmm_delete_record_restore(m.e, record), SWMM_OK);
    EXPECT_EQ(m.rows(), "URBAN 0 1;PARK 2 0.5;");
    swmm_delete_record_destroy(record);

    const std::vector<int> both{0, 1}; // a batch: A's row goes, C moves from 2 to 0
    record = nullptr;
    ASSERT_EQ(swmm_gage_delete_many_recorded(m.e, both.data(), 2, nullptr, &record), SWMM_OK);
    EXPECT_EQ(m.rows(), "PARK 0 0.5;");
    ASSERT_EQ(swmm_delete_record_restore(m.e, record), SWMM_OK);
    EXPECT_EQ(m.rows(), "URBAN 0 1;PARK 2 0.5;");
    swmm_delete_record_destroy(record);
}

// The configuration snapshot behind the editor's Undo holds the rows.
TEST(Rainfall2DTags, ConfigurationSnapshotRestoresTheRows) {
    Model m("snapshot", deck(kRows));
    ASSERT_EQ(m.opened, SWMM_OK);
    SWMM_ConfigSnapshot before = swmm_config_snapshot_create(m.e);
    ASSERT_NE(before, nullptr);
    ASSERT_EQ(swmm_2d_rainfall_tags_remove(m.e, "URBAN"), SWMM_OK);
    ASSERT_EQ(swmm_config_snapshot_restore(m.e, before), SWMM_OK);
    EXPECT_EQ(m.rows(), "URBAN 1 0.8;PARK 0 1;");
    swmm_config_snapshot_destroy(before);
}

TEST(Rainfall2DBulk, MatchesPerCellForcingAndLeavesUnlistedCells) {
    for (const bool persist : {true, false}) {
        const int hold = persist ? SWMM_FORCING_PERSIST : SWMM_FORCING_RESET;
        const std::vector<double> v{1e-6, 2e-6, 3e-6, 4e-6};
        const std::vector<int> some{3, 1};
        const std::vector<double> add{5e-7, 6e-7};
        std::vector<double> volume[2];
        for (int bulk = 0; bulk < 2; ++bulk) {
            Model m(std::string("bulk") + (persist ? "_persist" : "_reset") + std::to_string(bulk),
                    deck(kRows));
            ASSERT_EQ(m.opened, SWMM_OK);
            ASSERT_EQ(swmm_engine_initialize(m.e), SWMM_OK);
            ASSERT_EQ(swmm_engine_start(m.e, 1), SWMM_OK);
            m.run(120);
            if (bulk) {
                ASSERT_EQ(swmm_2d_force_rainfall_bulk(m.e, nullptr, v.data(), 4,
                                                      SWMM_FORCING_OVERRIDE, hold),
                          SWMM_OK);
                ASSERT_EQ(swmm_2d_force_rainfall_bulk(m.e, some.data(), add.data(), 2,
                                                      SWMM_FORCING_ADD, hold),
                          SWMM_OK);
            } else {
                for (int i = 0; i < 4; ++i)
                    ASSERT_EQ(swmm_2d_force_rainfall(m.e, i, v[static_cast<std::size_t>(i)],
                                                     SWMM_FORCING_OVERRIDE, hold),
                              SWMM_OK);
                for (std::size_t k = 0; k < 2; ++k)
                    ASSERT_EQ(swmm_2d_force_rainfall(m.e, some[k], add[k], SWMM_FORCING_ADD, hold),
                              SWMM_OK);
            }
            m.run(600);
            if (persist) { // cells 0 and 2 overridden; 1 and 3 their own rain plus the addition
                const auto r = m.rain();
                EXPECT_DOUBLE_EQ(r[0], 1e-6);
                EXPECT_NEAR(r[1], 32 * kMmHr + 6e-7, 1e-12);
                EXPECT_DOUBLE_EQ(r[2], 3e-6);
                EXPECT_NEAR(r[3], 50 * kMmHr + 5e-7, 1e-12);
            }
            volume[bulk].resize(4);
            ASSERT_EQ(swmm_2d_get_rain_volume_bulk(m.e, volume[bulk].data()), SWMM_OK);
        }
        EXPECT_EQ(volume[0], volume[1]) << "persist " << persist; // bit for bit
    }
}

TEST(Rainfall2DBulk, ARefusedCallChangesNothing) {
    Model m("refuse", deck(""));
    ASSERT_EQ(m.opened, SWMM_OK);
    const std::vector<double> v{1e-6, 1e-6, 1e-6, 1e-6};
    const int over = SWMM_FORCING_OVERRIDE, hold = SWMM_FORCING_PERSIST;
    EXPECT_NE(swmm_2d_force_rainfall_bulk(m.e, nullptr, v.data(), 4, over, hold), SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(m.e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(m.e, 1), SWMM_OK);
    m.run(120);
    const auto before = m.rain();

    const std::vector<double> bad{1e-6, std::numeric_limits<double>::quiet_NaN(), 1e-6, 1e-6};
    const std::vector<int> outside{0, 4};
    EXPECT_EQ(swmm_2d_force_rainfall_bulk(m.e, nullptr, bad.data(), 4, over, hold),
              SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_2d_force_rainfall_bulk(m.e, outside.data(), v.data(), 2, over, hold),
              SWMM_ERR_BADINDEX);
    EXPECT_EQ(swmm_2d_force_rainfall_bulk(m.e, nullptr, v.data(), 3, over, hold),
              SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_2d_force_rainfall_bulk(m.e, nullptr, nullptr, 4, over, hold), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_2d_force_rainfall_bulk(m.e, nullptr, v.data(), 4, 9, hold), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_2d_force_rainfall_bulk(m.e, outside.data(), nullptr, 0, over, hold), SWMM_OK);
    m.run(300);
    EXPECT_EQ(m.rain(), before);
}

#ifdef OPENSWMM_TEST_HAVE_OMP_PLUGIN
// Issue #411 on the plugin that shares its solver with CUDA: forcing and reading cell by cell
// between steps drains the pending ledgers at other times, and must book the same water.
TEST(Rainfall2DBulk, PluginLedgersDoNotDependOnHostReads) {
    std::string text = deck("[2D_INFILTRATION_DEFAULTS]\n* CONSTANT 5\n" + std::string(kRows));
    text.replace(text.find("[2D_OPTIONS]\n"), 13, "[2D_OPTIONS]\nBACKEND OMP\n");
    std::vector<double> rain[2], infil[2];
    for (int busy = 0; busy < 2; ++busy) {
        Model m("plugin" + std::to_string(busy), text);
        ASSERT_EQ(m.opened, SWMM_OK);
        ASSERT_EQ(swmm_engine_initialize(m.e), SWMM_OK);
        ASSERT_EQ(swmm_engine_start(m.e, 1), SWMM_OK);
        double t = 0.0;
        do {
            ASSERT_EQ(swmm_engine_step(m.e, &t), SWMM_OK);
            for (int i = 0; busy && t > 0.0 && i < 4; ++i) {
                double depth = 0.0;
                ASSERT_EQ(swmm_2d_get_depth(m.e, i, &depth), SWMM_OK);
                ASSERT_EQ(
                    swmm_2d_force_rainfall(m.e, i, 0.0, SWMM_FORCING_ADD, SWMM_FORCING_PERSIST),
                    SWMM_OK);
                ASSERT_EQ(swmm_2d_get_depth(m.e, i, &depth), SWMM_OK);
            }
        } while (t > 0.0 && t * 86400.0 < 540.0);
        rain[busy].resize(4);
        infil[busy].resize(4);
        ASSERT_EQ(swmm_2d_get_rain_volume_bulk(m.e, rain[busy].data()), SWMM_OK);
        ASSERT_EQ(swmm_infil2d_get_cum_bulk(m.e, infil[busy].data(), 4), SWMM_OK);
    }
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT_GT(infil[0][i], 0.0);
        EXPECT_NEAR(rain[0][i], rain[1][i], 1e-12 * rain[0][i]);
        EXPECT_NEAR(infil[0][i], infil[1][i], 1e-12 * infil[0][i]);
    }
}
#endif

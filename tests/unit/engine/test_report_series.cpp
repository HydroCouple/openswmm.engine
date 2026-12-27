// SPDX-License-Identifier: Apache-2.0
/**
 * @file      test_report_series.cpp
 * @brief     The optional series of [REPORT] SERIES: RDII by unit hydrograph group, buildup and
 *            washoff by land use, in the GeoPackage and the binary file.
 *
 * Outputs are written under tests/output/report_series in the source tree so a reviewer can open
 * them after a run.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

#include <openswmm/engine/openswmm_checkpoint.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_geopackage.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_output.h>
#include <openswmm/engine/openswmm_statistics.h>

#include "ScenarioTestSupport.hpp"
#include "core/SWMMEngine.hpp"

namespace {

using namespace openswmm;
using namespace openswmm::scn_test;

fs::path caseDir(const std::string& name) {
    const fs::path dir = fs::path(__FILE__).parent_path().parent_path().parent_path() / "output" /
                         "report_series" / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    return dir;
}

/// The scenario fixture with RDII at two nodes, buildup, washoff and a co-pollutant.
/// @p report is added to [REPORT].
std::string modelText(const std::string& report, const std::string& units = "CFS") {
    std::string model = readFile(fs::path("provenance") / "base.inp");
    auto replace = [&](const std::string& from, const std::string& to) {
        const auto at = model.find(from);
        EXPECT_NE(at, std::string::npos) << from;
        model.replace(at, from.size(), to);
    };
    replace("FLOW_UNITS           CFS", "FLOW_UNITS           " + units);
    if (units == "LPS") // 0.5 mm/h runs nothing off
        replace("TS1      01/01/2020  01:00  0.5", "TS1      01/01/2020  01:00  50");
    replace("DRY_DAYS             0", "DRY_DAYS             5");
    replace("[LANDUSES]",
            "Lead     UG/L   0      0    0      0       NO        TSS          0.2     "
            "0     0\nRain     MG/L   2      0    0      0       NO        *  0 0 0\n"
            "\n[LANDUSES]");
    replace("[COVERAGES]",
            "[BUILDUP]\nRES TSS POW 50 5 1 AREA\nCOM TSS EXP 40 0.5 0 AREA\n\n"
            "[WASHOFF]\nRES TSS EXP 5 1.2 0 0\nCOM TSS EMC 60 0 0 25\n\n[COVERAGES]");
    replace("[CONTROLS]",
            "[HYDROGRAPHS]\nUH1 RG1\nUH1 ALL SHORT 0.05 0.5 2\nUH1 ALL MEDIUM 0.03 2 2\n"
            "UH1 ALL LONG 0.02 4 2\nUH2 RG1\nUH2 ALL SHORT 0.1 1 1\n\n[RDII]\n"
            "J1 UH1 10\nJ1 UH2 5\nJ2 UH1 8\n\n[CONTROLS]");
    replace("[REPORT]\n", "[REPORT]\n" + report);
    replace("[OPTIONS]\n", "[OPTIONS]\nIO_OUTPUT_WRITER " + std::string(kGeoPackagePlugin) +
                               "\nIO_OUTPUT_PATH results.gpkg\nIO_REPORT_WRITER " +
                               std::string(kGeoPackagePlugin) + "\nIO_REPORT_PATH results.gpkg\n");
    return model;
}

/// Open a model written into @p dir. The caller closes it.
SWMM_Engine openModel(const fs::path& dir, const std::string& text, int& rc) {
    std::ofstream(dir / "model.inp") << text;
    SWMM_Engine e = swmm_engine_create();
    rc = swmm_engine_open(e, (dir / "model.inp").string().c_str(),
                          (dir / "model.rpt").string().c_str(),
                          (dir / "model.out").string().c_str(), nullptr);
    return e;
}

/// What a run gives that the files do not: values from the engine itself at the end.
struct RunValues {
    int columns = 0;
    std::vector<std::vector<double>> live;    ///< swmm_result_series_values() after each step.
    std::map<std::string, double> total_load; ///< "subcatchment|pollutant", user mass.
    double routed_rdii = 0.0;                 ///< ft3
};

RunValues run(const fs::path& dir, const std::string& text) {
    RunValues out;
    int rc = SWMM_OK;
    SWMM_Engine e = openModel(dir, text, rc);
    EXPECT_EQ(rc, SWMM_OK) << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_result_series_count(e), 0) << "the list is made at the start";
    rc = rc == SWMM_OK ? swmm_engine_initialize(e) : rc;
    rc = rc == SWMM_OK ? swmm_engine_start(e, 1) : rc;
    EXPECT_EQ(rc, SWMM_OK) << swmm_get_last_error_msg(e);
    out.columns = swmm_result_series_count(e);
    double elapsed = 0.0;
    while (rc == SWMM_OK) {
        rc = swmm_engine_step(e, &elapsed);
        if (elapsed <= 0.0)
            break;
        std::vector<double> now(static_cast<std::size_t>(out.columns));
        EXPECT_EQ(swmm_result_series_values(e, now.data(), out.columns), SWMM_OK);
        out.live.push_back(std::move(now));
    }
    const auto& ctx = static_cast<SWMMEngine*>(e)->context();
    const int np = ctx.n_pollutants();
    for (int sc = 0; sc < ctx.n_subcatches(); ++sc)
        for (int p = 0; p < np; ++p)
            out.total_load[ctx.subcatch_names.name_of(sc) + "|" + ctx.pollutant_names.name_of(p)] =
                ctx.subcatches.total_load[static_cast<std::size_t>(sc * np + p)];
    out.routed_rdii = ctx.mass_balance.routing_rdii;
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    EXPECT_EQ(swmm_engine_report(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return out;
}

using Key = std::tuple<std::string, std::string, std::string, std::string>;

/// Every series of a finished binary file, by type, object, part and variable.
struct OutFile {
    std::map<Key, std::vector<float>> series;
    std::map<Key, std::string> units;
    int periods = 0;

    explicit OutFile(const fs::path& path) {
        SWMM_Output o = swmm_output_open(path.string().c_str());
        EXPECT_NE(o, nullptr);
        if (!o)
            return;
        periods = swmm_output_get_period_count(o);
        for (int k = 0; k < swmm_output_column_count(o); ++k) {
            SWMM_OutputColumn c{};
            EXPECT_EQ(swmm_output_get_column(o, k, &c), 0);
            const Key key{c.object_type, c.object_id, c.sub_id ? c.sub_id : "", c.variable};
            auto& values = series[key];
            values.resize(static_cast<std::size_t>(periods));
            EXPECT_EQ(swmm_output_get_column_series(o, k, 0, periods - 1, values.data()), 0);
            units[key] = c.units;
        }
        for (int n = 0; n < swmm_output_get_node_count(o); ++n)
            if (swmm_output_has_node_variable(o, SWMM_OUT_NODE_RDII_INFLOW) == 1) {
                auto& values = series[{"NODE", swmm_output_get_node_id(o, n), "", "rdii_inflow"}];
                values.resize(static_cast<std::size_t>(periods));
                EXPECT_EQ(swmm_output_get_node_series(o, n, SWMM_OUT_NODE_RDII_INFLOW, 0,
                                                      periods - 1, values.data()),
                          0);
            }
        auto& system = series[{"SYSTEM", "", "", "ii_inflow"}];
        system.resize(static_cast<std::size_t>(periods));
        EXPECT_EQ(swmm_output_get_system_series(o, SWMM_OUT_SYS_RDII_INFLOW, 0, periods - 1,
                                                system.data()),
                  0);
        swmm_output_close(o);
    }
    const std::vector<float>& of(const Key& key) const {
        static const std::vector<float> none;
        const auto at = series.find(key);
        EXPECT_NE(at, series.end()) << std::get<0>(key) << " " << std::get<1>(key) << " "
                                    << std::get<2>(key) << " " << std::get<3>(key);
        return at == series.end() ? none : at->second;
    }
};

/// @p total is the sum of @p parts at every period, and is not zero throughout.
void expectSum(const std::vector<float>& total, const std::vector<const std::vector<float>*>& parts,
               const std::string& what) {
    float peak = 0.0f;
    for (std::size_t t = 0; t < total.size(); ++t) {
        double sum = 0.0;
        for (const auto* part : parts)
            sum += part->at(t);
        ASSERT_NEAR(sum, total[t], 1e-5 * std::abs(total[t]) + 1e-9) << what << " period " << t;
        peak = std::max(peak, std::abs(total[t]));
    }
    EXPECT_GT(peak, 0.0f) << what;
}

} // namespace

// The parts add up to what the run already reports, in both unit systems.
TEST(ReportSeries, PartsAddUpToTheTotals) {
    for (const std::string units : {"CFS", "LPS"}) {
        SCOPED_TRACE(units);
        const fs::path dir = caseDir("sums_" + units);
        const RunValues r = run(dir, modelText("SERIES RDII J1\nSERIES LANDUSES ALL\n", units));
        const OutFile out(dir / "model.out");
        ASSERT_EQ(out.periods, 96);
        // 4 nodes; 2 groups at J1 by 4; 3 subcatchments and 3 coverages by 3 pollutants.
        EXPECT_EQ(r.columns, 4 + 2 * 4 + 3 * 9 + 3 * 6);

        auto rdii = [&](const char* uh, const char* v) { return &out.of({"RDII", "J1", uh, v}); };
        auto node = [&](const char* n) { return &out.of({"NODE", n, "", "rdii_inflow"}); };
        expectSum(*node("J1"), {rdii("UH1", "rdii_flow"), rdii("UH2", "rdii_flow")}, "J1");
        expectSum(*rdii("UH1", "rdii_flow"),
                  {rdii("UH1", "rdii_flow_short"), rdii("UH1", "rdii_flow_medium"),
                   rdii("UH1", "rdii_flow_long")},
                  "UH1");
        expectSum(out.of({"SYSTEM", "", "", "ii_inflow"}), {node("J1"), node("J2")}, "system");
        EXPECT_EQ(out.series.count({"RDII", "J2", "UH1", "rdii_flow"}), 0u) << "not asked for";
        EXPECT_EQ(out.units.at({"RDII", "J1", "UH1", "rdii_flow"}), units);

        const std::string mass = units == "CFS" ? "lbs" : "kg";
        EXPECT_EQ(out.units.at({"COVERAGE", "S1", "RES", "washoff:TSS"}), mass + "/s");
        EXPECT_EQ(out.units.at({"COVERAGE", "S1", "RES", "buildup:TSS"}), mass);
        for (const std::string p : {"TSS", "Lead"})
            expectSum(out.of({"SUBCATCH", "S1", "", "washoff_load:" + p}),
                      {&out.of({"COVERAGE", "S1", "RES", "washoff:" + p}),
                       &out.of({"COVERAGE", "S1", "COM", "washoff:" + p}),
                       &out.of({"SUBCATCH", "S1", "", "ponded_load:" + p})},
                      p);
        expectSum(out.of({"SUBCATCH", "S1", "", "buildup:TSS"}),
                  {&out.of({"COVERAGE", "S1", "RES", "buildup:TSS"}),
                   &out.of({"COVERAGE", "S1", "COM", "buildup:TSS"})},
                  "buildup");
        // No land use gives Rain: it comes with the rainfall.
        expectSum(out.of({"SUBCATCH", "S3", "", "washoff_load:Rain"}),
                  {&out.of({"SUBCATCH", "S3", "", "ponded_load:Rain"})}, "Rain");

        // Over the run: S1 takes run-on from S3, which has no TSS, so its land uses give all.
        Db db(dir / "results.gpkg");
        for (const std::string p : {"TSS", "Lead"}) {
            const double sum = std::stod(db.scalar(
                "SELECT sum(value) FROM result_part_summary JOIN variables USING (variable_id) "
                "WHERE object_id = 'S1' AND name = 'total_washoff:" +
                p + "'"));
            EXPECT_GT(sum, 0.0);
            EXPECT_NEAR(sum, r.total_load.at("S1|" + p), 1e-9 * sum) << p;
        }
        const double volume = std::stod(db.scalar(
            "SELECT sum(value) FROM result_summary JOIN variables USING (variable_id) WHERE name "
            "= 'rdii_volume'"));
        EXPECT_NEAR(volume, r.routed_rdii, 1e-9 * volume);
        const double parts = std::stod(db.scalar(
            "SELECT sum(value) FROM result_part_summary JOIN variables USING (variable_id) WHERE "
            "name = 'rdii_volume'"));
        const double j1 = std::stod(db.scalar(
            "SELECT value FROM result_summary JOIN variables USING (variable_id) WHERE name = "
            "'rdii_volume' AND object_id = 'J1'"));
        EXPECT_NEAR(parts, j1, 1e-6 * j1);
    }
}

// The GeoPackage and the binary file hold the same values under the same names.
TEST(ReportSeries, BothFilesHoldTheSameSeries) {
    const fs::path dir = caseDir("both_files");
    const RunValues r = run(dir, modelText("SERIES RDII ALL\nSERIES LANDUSES S1\n"));
    const OutFile out(dir / "model.out");
    SWMM_Gpkg g = swmm_gpkg_open((dir / "results.gpkg").string().c_str());
    ASSERT_NE(g, nullptr);
    char id[128];
    ASSERT_EQ(swmm_gpkg_simulation_id(g, 0, id, sizeof id), SWMM_GPKG_OK);
    int compared = 0, wrong = 0;
    std::vector<double> times(96), values(96);
    for (const auto& [key, expected] : out.series) {
        const auto& [type, object, sub, variable] = key;
        if (type == "SYSTEM")
            continue;
        ASSERT_EQ(swmm_gpkg_read_result_part_ts(g, id, type.c_str(), object.c_str(), sub.c_str(),
                                                variable.c_str(), times.data(), values.data(), 96),
                  96)
            << type << " " << object << " " << sub << " " << variable;
        for (std::size_t t = 0; t < 96; ++t, ++compared)
            wrong += static_cast<float>(values[t]) != expected[t];
    }
    EXPECT_EQ(compared, r.columns * 96);
    EXPECT_EQ(wrong, 0);
    EXPECT_EQ(out.series.count({"COVERAGE", "S2", "RES", "washoff:TSS"}), 0u);
    EXPECT_EQ(out.series.count({"SUBCATCH", "S2", "", "washoff_load:TSS"}), 1u);
    // The last period is the engine's last step.
    SWMM_GpkgResultObjects objects = nullptr;
    ASSERT_EQ(swmm_gpkg_result_objects(g, id, "RDII", &objects), SWMM_GPKG_OK);
    ASSERT_EQ(swmm_gpkg_result_object_count(objects), 3);
    SWMM_GpkgResultObject o{};
    ASSERT_EQ(swmm_gpkg_result_object_get(objects, 1, &o), SWMM_GPKG_OK);
    EXPECT_STREQ(o.object_id, "J1");
    EXPECT_STREQ(o.sub_id, "UH2");
    swmm_gpkg_result_objects_free(objects);
    double peak = 0.0;
    EXPECT_EQ(swmm_gpkg_read_part_summary(g, id, "RDII", "J1", "UH2", "rdii_peak", &peak),
              SWMM_GPKG_OK);
    EXPECT_GT(peak, 0.0);
    EXPECT_EQ(swmm_gpkg_read_part_summary(g, id, "RDII", "J1", "UH9", "rdii_peak", &peak),
              SWMM_GPKG_ERR);
    EXPECT_EQ(swmm_gpkg_read_result_part_ts(g, id, "RDII", "J1", "UH9", "rdii_flow", times.data(),
                                            values.data(), 96),
              0);
    swmm_gpkg_close(g);
}

// Asking changes none of the results there were, and not asking leaves no trace.
TEST(ReportSeries, TheOtherResultsStayAsTheyWere) {
    const fs::path off = caseDir("off"), on = caseDir("on");
    EXPECT_EQ(run(off, modelText("")).columns, 0);
    run(on, modelText("SERIES RDII ALL\nSERIES LANDUSES ALL\n"));
    Db db(off / "results.gpkg");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM result_part_summary"), "0");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM options WHERE key LIKE 'RPT_SERIES%'"), "0");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM variables WHERE name LIKE '%rdii_%' OR name LIKE "
                        "'%:%'"),
              "0");

    SWMM_Output a = swmm_output_open((off / "model.out").string().c_str());
    SWMM_Output b = swmm_output_open((on / "model.out").string().c_str());
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(swmm_output_column_count(a), 0);
    EXPECT_EQ(swmm_output_has_node_variable(a, SWMM_OUT_NODE_RDII_INFLOW), 0);
    float x[64], y[64];
    int different = 0;
    for (int p = 0; p < 96; ++p) {
        for (int n = 0; n < swmm_output_get_node_count(a); ++n) {
            int nx = 0, ny = 0;
            ASSERT_EQ(swmm_output_get_node_attribute(a, n, p, x, &nx), 0);
            ASSERT_EQ(swmm_output_get_node_attribute(b, n, p, y, &ny), 0);
            ASSERT_EQ(nx, 6 + 3);
            ASSERT_EQ(ny, nx) << "a caller's array does not grow";
            different += std::memcmp(x, y, sizeof(float) * static_cast<std::size_t>(nx)) != 0;
        }
        for (int s = 0; s < swmm_output_get_subcatch_count(a); ++s) {
            int n = 0;
            ASSERT_EQ(swmm_output_get_subcatch_attribute(a, s, p, x, &n), 0);
            ASSERT_EQ(swmm_output_get_subcatch_attribute(b, s, p, y, &n), 0);
            different += std::memcmp(x, y, sizeof(float) * static_cast<std::size_t>(n)) != 0;
        }
        for (int v = 0; v < 15; ++v) {
            ASSERT_EQ(swmm_output_get_system_result(a, p, v, x), 0);
            ASSERT_EQ(swmm_output_get_system_result(b, p, v, y), 0);
            different += x[0] != y[0];
        }
    }
    EXPECT_EQ(different, 0);
    swmm_output_close(a);
    swmm_output_close(b);
}

// A live reader never takes the directory for periods, at whatever length it sees the file.
TEST(ReportSeries, ALiveReaderCountsPeriodsOnly) {
    const fs::path dir = caseDir("live");
    run(dir, modelText("SERIES RDII ALL\nSERIES LANDUSES ALL\n"));
    const std::string bytes = readFile(dir / "model.out");
    const auto directory = bytes.rfind("OSWMMEXT");
    ASSERT_NE(directory, std::string::npos);
    const fs::path partial = dir / "partial.out";
    std::ofstream(partial, std::ios::binary) << bytes.substr(0, directory);
    SWMM_Output o = swmm_output_open_live(partial.string().c_str());
    ASSERT_NE(o, nullptr);
    EXPECT_EQ(swmm_output_get_period_count(o), 96);
    EXPECT_EQ(swmm_output_column_count(o), 0);
    int periods = 0;
    for (const std::size_t size :
         {directory + 4, directory + 9, bytes.size() - 24, bytes.size() - 3}) {
        std::ofstream(partial, std::ios::binary) << bytes.substr(0, size);
        ASSERT_EQ(swmm_output_refresh(o, &periods), 0);
        EXPECT_EQ(periods, 96) << size;
        EXPECT_EQ(swmm_output_is_live(o), 1);
    }
    std::ofstream(partial, std::ios::binary) << bytes;
    ASSERT_EQ(swmm_output_refresh(o, &periods), 0);
    EXPECT_EQ(periods, 96);
    EXPECT_EQ(swmm_output_is_live(o), 0);
    EXPECT_GT(swmm_output_column_count(o), 0);
    swmm_output_close(o);
}

// The request survives saving, in every form, and stays out of a SWMM 5 file.
TEST(ReportSeries, TheRequestIsKeptWithTheModel) {
    const fs::path dir = caseDir("request");
    int rc = SWMM_OK;
    SWMM_Engine e = openModel(dir, modelText("SERIES rdii J1 J2\nSERIES LANDUSES ALL\n"), rc);
    ASSERT_EQ(rc, SWMM_OK) << swmm_get_last_error_msg(e);
    auto option = [](SWMM_Engine engine, const char* key) {
        char text[128] = {};
        EXPECT_EQ(swmm_options_get(engine, key, text, sizeof text), SWMM_OK);
        return std::string(text);
    };
    EXPECT_EQ(option(e, "RPT_SERIES_RDII"), "J1,J2");
    EXPECT_EQ(option(e, "RPT_SERIES_LANDUSES"), "ALL");
    ASSERT_EQ(swmm_model_write(e, (dir / "again.inp").string().c_str()), SWMM_OK);
    ASSERT_EQ(swmm_model_write_compat(e, (dir / "swmm5.inp").string().c_str(),
                                      SWMM_INP_PROFILE_SWMM5_STOCK),
              SWMM_OK);
    EXPECT_EQ(readFile(dir / "swmm5.inp").find("SERIES  "), std::string::npos);
    EXPECT_EQ(swmm_options_set(e, "RPT_SERIES_RDII", "NONE"), SWMM_OK);
    EXPECT_EQ(option(e, "RPT_SERIES_RDII"), "NONE");
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    ASSERT_EQ(saveAsGeoPackage(dir / "again.inp", dir / "model.gpkg", false), "");
    ASSERT_EQ(saveAsGeoPackage(dir / "model.gpkg", dir / "copy.gpkg", true), "");
    Db db(dir / "copy.gpkg");
    EXPECT_EQ(db.scalar("SELECT value FROM options WHERE key = 'RPT_SERIES_RDII'"), "J1,J2");
    EXPECT_EQ(db.scalar("SELECT value FROM options WHERE key = 'RPT_SERIES_LANDUSES'"), "ALL");

    for (const char* bad : {"SERIES RUNOFF ALL\n", "SERIES RDII\n"}) {
        const fs::path bad_dir = caseDir("bad");
        e = openModel(bad_dir, modelText(bad), rc);
        EXPECT_NE(rc, SWMM_OK) << bad;
        swmm_engine_close(e);
        swmm_engine_destroy(e);
    }
}

// A node may name one unit hydrograph group on several rows: they are one part. The `.out` only,
// as the GeoPackage model keeps one row for a node and group.
TEST(ReportSeries, RepeatedAssignmentsAreOnePart) {
    const fs::path dir = caseDir("repeated");
    std::string model = modelText("SERIES RDII ALL\n");
    const auto at = model.find("J1 UH2 5\n");
    ASSERT_NE(at, std::string::npos);
    model.insert(at, "J1 UH1 4\n");
    for (std::size_t io; (io = model.find("\nIO_")) != std::string::npos;)
        model.erase(io, model.find('\n', io + 1) - io);
    EXPECT_EQ(run(dir, model).columns, 4 + 3 * 4);
    const OutFile out(dir / "model.out");
    expectSum(
        out.of({"NODE", "J1", "", "rdii_inflow"}),
        {&out.of({"RDII", "J1", "UH1", "rdii_flow"}), &out.of({"RDII", "J1", "UH2", "rdii_flow"})},
        "J1");
}

// What cannot carry the series says so before the run starts.
TEST(ReportSeries, ConflictsAreRefused) {
    const fs::path dir = caseDir("refused");
    std::string model = modelText("SERIES RDII ALL\n");
    for (std::size_t at; (at = model.find("Rain     MG/L")) != std::string::npos;)
        model.replace(at, 4, "rdii_inflow");
    int rc = SWMM_OK;
    SWMM_Engine e = openModel(dir, model, rc);
    ASSERT_EQ(rc, SWMM_OK) << swmm_get_last_error_msg(e);
    rc = swmm_engine_initialize(e);
    if (rc == SWMM_OK)
        rc = swmm_engine_start(e, 1);
    EXPECT_NE(rc, SWMM_OK);
    EXPECT_NE(std::string(swmm_get_last_error_msg(e)).find("rdii_inflow"), std::string::npos)
        << swmm_get_last_error_msg(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    // A checkpoint session starts on a small network, and not once it asks for series.
    const std::string network = "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING DYNWAVE\n"
                                "START_DATE 01/01/2020\nEND_DATE 01/01/2020\nEND_TIME 01:00:00\n"
                                "REPORT_STEP 00:05:00\nROUTING_STEP 30\n\n"
                                "[JUNCTIONS]\nJ1 10 5 1 0 0\n\n[OUTFALLS]\nO1 8 FREE NO\n\n"
                                "[CONDUITS]\nC1 J1 O1 400 0.013 0 0\n\n"
                                "[XSECTIONS]\nC1 CIRCULAR 1.5 0 0 0 1\n\n[REPORT]\nNODES ALL\n";
    for (const bool asks : {false, true}) {
        const fs::path inp = dir / (asks ? "session_series.inp" : "session.inp");
        std::ofstream(inp) << network << (asks ? "SERIES RDII ALL\n" : "");
        fs::path rpt = inp;
        rpt.replace_extension(".rpt");
        e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), nullptr, nullptr),
                  SWMM_OK);
        SWMM_CheckpointSessionOptions options{};
        options.struct_size = sizeof options;
        options.schema_version = 1;
        options.output = SWMM_CHECKPOINT_OUTPUT_NONE;
        rc = swmm_checkpoint_start_session(e, &options);
        const std::string why = swmm_checkpoint_last_error_msg();
        EXPECT_EQ(rc == SWMM_OK, !asks) << why;
        EXPECT_EQ(why.find("SERIES") != std::string::npos, asks) << why;
        swmm_engine_close(e);
        swmm_engine_destroy(e);
    }
}

// A client asks for one run: the same series as a SERIES row gives, the model as it was, and the
// next open forgets it.
TEST(ReportSeries, ARunRequestLeavesTheModelAlone) {
    const fs::path dir = caseDir("run_request");
    int rc = SWMM_OK;
    SWMM_Engine e = openModel(dir, modelText(""), rc);
    ASSERT_EQ(rc, SWMM_OK) << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_set_run_series(nullptr, "RDII"), SWMM_ERR_BADHANDLE);
    EXPECT_EQ(swmm_engine_set_run_series(e, nullptr), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_engine_set_run_series(e, "RUNOFF"), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_engine_set_run_series(e, "rdii"), SWMM_OK);
    EXPECT_EQ(swmm_engine_set_run_series(e, "LANDUSES"), SWMM_OK);
    char option[64] = {};
    ASSERT_EQ(swmm_options_get(e, "RPT_SERIES_RDII", option, sizeof option), SWMM_OK);
    EXPECT_STREQ(option, "NONE");
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK) << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK) << swmm_get_last_error_msg(e);
    const int asked = swmm_result_series_count(e);
    EXPECT_EQ(swmm_engine_set_run_series(e, "RDII"), SWMM_ERR_LIFECYCLE);
    swmm_engine_close(e);

    // The same engine, opened again; close() forgets the built-in writers a model can name.
    std::string text = modelText("");
    for (auto at = text.find("\nIO_"); at != std::string::npos; at = text.find("\nIO_"))
        text.erase(at, text.find('\n', at + 1) - at);
    std::ofstream(dir / "model.inp") << text;
    ASSERT_EQ(swmm_engine_open(e, (dir / "model.inp").string().c_str(),
                               (dir / "again.rpt").string().c_str(),
                               (dir / "again.out").string().c_str(), nullptr),
              SWMM_OK)
        << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    EXPECT_EQ(swmm_result_series_count(e), 0);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    EXPECT_GT(asked, 0);
    EXPECT_EQ(asked,
              run(caseDir("run_request_row"), modelText("SERIES RDII ALL\nSERIES LANDUSES ALL\n"))
                  .columns);
}

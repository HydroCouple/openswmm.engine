// SPDX-License-Identifier: Apache-2.0
/**
 * @file      test_geopackage_result_blocks.cpp
 * @brief     A run's time series in a GeoPackage: written as blocks, read as blocks or rows.
 *
 * Outputs are written under tests/output/geopackage_result_blocks in the source tree so a
 * reviewer can open them after a run.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <openswmm/engine/openswmm_geopackage.h>

#include "ScenarioTestSupport.hpp"
#include "core/RunResultsFile.hpp"
#include "input/geopackage/GeoPackageSchema.hpp"
#include "input/geopackage/GpkgUtils.hpp"
#include "input/geopackage/ResultBlocks.hpp"
#include "input/geopackage/ScenarioExport.hpp"
#include "input/geopackage/ScenarioHash.hpp"
#include "input/geopackage/ScenarioHistory.hpp"
#include "input/geopackage/ScenarioPrune.hpp"

namespace {

using namespace openswmm;
using namespace openswmm::scn_test;

fs::path caseDir(const std::string& name) {
    const fs::path dir = fs::path(__FILE__).parent_path().parent_path().parent_path() / "output" /
                         "geopackage_result_blocks" / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    return dir;
}

/// A new GeoPackage with the schema, the catalog and an empty run.
gpkg::DbPtr newFile(const fs::path& path, const std::string& run) {
    auto db = gpkg::open_database(path.string());
    gpkg::create_schema(db.get());
    gpkg::populate_default_variables(db.get());
    exec(db.get(), "INSERT INTO simulations (simulation_id, name, created_at, engine_version, "
                   "status) VALUES ('" +
                       run + "', 'run', '2020-01-01T00:00:00Z', '6.0.0', 'completed')");
    return db;
}

int variable(sqlite3* db, const char* name, const char* type) {
    const auto id = rows(db, std::string("SELECT variable_id FROM variables WHERE name = '") +
                                 name + "' AND object_type = '" + type + "'");
    return id.empty() ? -1 : std::stoi(id[0]);
}

/// The value the synthetic runs hold: distinct for every object, variable and step.
double valueOf(int object, int k, int step) {
    return 0.1 * object + 1000.0 * k + 1.0 / (step + 3.0);
}

constexpr int kObjects = 300; // of the model; every third is not reported
constexpr int kSteps = 150;

std::vector<std::size_t> reported() {
    std::vector<std::size_t> indexes;
    for (std::size_t i = 0; i < kObjects; ++i)
        if (i % 3 != 2)
            indexes.push_back(i);
    return indexes;
}

/// Give a writer the steps from @p from to @p to of two node variables. The arrays interleave
/// them, as quality arrays do.
void feed(gpkg::ResultWriter& writer, sqlite3* db, int from, int to) {
    const int depth = variable(db, "depth", "NODE"), head = variable(db, "head", "NODE");
    std::vector<double> values(kObjects * 2);
    for (int t = from; t < to; ++t) {
        for (int i = 0; i < kObjects; ++i)
            for (int k = 0; k < 2; ++k)
                values[static_cast<std::size_t>(i * 2 + k)] = valueOf(i, k, t);
        writer.beginStep(40000.0 + t / 96.0);
        writer.put("NODE", depth, values, 2, 0);
        writer.put("NODE", head, values, 2, 1);
        writer.put("NODE", variable(db, "volume", "NODE"), {}); // an array the run does not fill
        if (writer.due())
            writer.write();
    }
}

std::vector<std::string> names(const std::vector<std::size_t>& indexes) {
    std::vector<std::string> ids;
    for (const auto i : indexes)
        ids.push_back("N" + std::to_string(i));
    return ids;
}

/// Every series and every step of the first @p steps steps against valueOf().
void check(sqlite3* db, const std::string& run, int steps, bool doubles) {
    const auto indexes = reported();
    auto expected = [&](std::size_t object, int k, int t) {
        const double v = valueOf(static_cast<int>(object), k, t);
        return doubles ? v : static_cast<double>(static_cast<float>(v));
    };
    const int id[2] = {variable(db, "depth", "NODE"), variable(db, "head", "NODE")};
    std::vector<double> times(kSteps + 10), values(kSteps + 10);
    int wrong = 0;
    for (const auto object : indexes) {
        const std::string name = "N" + std::to_string(object);
        for (int k = 0; k < 2; ++k) {
            ASSERT_EQ(gpkg::seriesLength(db, run, "NODE", name, id[k]), steps) << name;
            ASSERT_EQ(gpkg::readSeries(db, run, "NODE", name, id[k], times.data(), values.data(),
                                       static_cast<int>(times.size())),
                      steps);
            for (int t = 0; t < steps; ++t)
                wrong += times[t] != 40000.0 + t / 96.0 || values[t] != expected(object, k, t);
        }
    }
    EXPECT_EQ(wrong, 0) << "series";
    for (int t = 0; t < steps; ++t) {
        const auto row = gpkg::readStep(db, run, "NODE", id[1], t);
        ASSERT_EQ(row.size(), indexes.size()) << "step " << t;
        for (std::size_t i = 0; i < row.size(); ++i)
            wrong += row[i] != expected(indexes[i], 1, t);
    }
    EXPECT_EQ(wrong, 0) << "steps";
    EXPECT_TRUE(gpkg::readStep(db, run, "NODE", id[1], steps).empty());
    EXPECT_TRUE(gpkg::readStep(db, run, "NODE", id[1], -1).empty());
}

} // namespace

// Three blocks of objects by three of steps, the last of each short, in both precisions.
TEST(GeoPackageResultBlocks, EveryValueReadsBack) {
    for (const bool doubles : {false, true}) {
        const fs::path dir = caseDir(doubles ? "double" : "single");
        auto db = newFile(dir / "results.gpkg", "run_1");
        gpkg::ResultWriter writer(db.get(), "run_1", doubles);
        writer.objects("NODE", names(reported()), reported());
        feed(writer, db.get(), 0, kSteps);
        writer.write();
        check(db.get(), "run_1", kSteps, doubles);

        EXPECT_EQ(rows(db.get(), "SELECT max(block) + 1, count(DISTINCT step), count(*) FROM "
                                 "result_blocks"),
                  (std::vector<std::string>{"2 | 3 | 12"}));
        // What the run does not hold.
        const int depth = variable(db.get(), "depth", "NODE");
        EXPECT_EQ(gpkg::seriesLength(db.get(), "run_1", "NODE", "N2", depth), 0) << "unreported";
        EXPECT_EQ(gpkg::seriesLength(db.get(), "run_2", "NODE", "N0", depth), 0);
        EXPECT_EQ(gpkg::seriesLength(db.get(), "run_1", "NODE", "N0",
                                     variable(db.get(), "volume", "NODE")),
                  0);
        // A short array takes the first steps, as a row limit did.
        double t[70], v[70];
        ASSERT_EQ(gpkg::readSeries(db.get(), "run_1", "NODE", "N0", depth, t, v, 70), 70);
        EXPECT_EQ(t[69], 40000.0 + 69 / 96.0);
        std::vector<std::string> held;
        for (const auto& x : gpkg::resultVariables(db.get(), "run_1", "NODE"))
            held.push_back(x.name);
        EXPECT_EQ(held, (std::vector<std::string>{"depth", "head"}));
        const auto objects = gpkg::resultObjects(db.get(), "run_1", "NODE");
        ASSERT_EQ(objects.size(), reported().size());
        EXPECT_EQ(objects[2].id, "N3") << "the model's order";
    }
}

// A block that is not full is on file, for a reader of a run in progress and for a run that
// stops there; the steps after it replace it.
TEST(GeoPackageResultBlocks, AShortBlockIsReadAndThenReplaced) {
    const fs::path dir = caseDir("short_block");
    auto db = newFile(dir / "results.gpkg", "run_1");
    gpkg::ResultWriter writer(db.get(), "run_1", false);
    writer.objects("NODE", names(reported()), reported());
    int at = 0;
    for (const int stop : {1, 10, 64, 70, 128, 149}) {
        feed(writer, db.get(), at, stop);
        writer.write();
        writer.write(); // nothing new: writes nothing
        at = stop;
        check(db.get(), "run_1", stop, false);
    }
    EXPECT_EQ(rows(db.get(), "SELECT count(DISTINCT step) FROM result_blocks"),
              std::vector<std::string>{"3"});
}

TEST(GeoPackageResultBlocks, TheNewestStepsWaitAboutASecond) {
    const fs::path dir = caseDir("due");
    auto db = newFile(dir / "results.gpkg", "run_1");
    gpkg::ResultWriter writer(db.get(), "run_1", false);
    writer.objects("NODE", names(reported()), reported());
    feed(writer, db.get(), 0, 3);
    std::this_thread::sleep_for(std::chrono::milliseconds(1050));
    EXPECT_TRUE(writer.due());
    writer.write();
    EXPECT_FALSE(writer.due());
    std::this_thread::sleep_for(std::chrono::milliseconds(1050));
    EXPECT_FALSE(writer.due()) << "nothing new to write";
}

// A run ID used again starts its results afresh, whichever form the earlier ones have; deleting
// the run takes them all, and the check before it says how much they hold.
TEST(GeoPackageResultBlocks, ResultsGoWithTheirRun) {
    const fs::path dir = caseDir("delete");
    auto db = newFile(dir / "results.gpkg", "run_1");
    exec(db.get(), "INSERT INTO result_timeseries VALUES ('run_1', 'NODE', 'N0', 1, 1.0, 2.0)");
    for (int pass = 0; pass < 2; ++pass) {
        gpkg::ResultWriter writer(db.get(), "run_1", false);
        writer.objects("NODE", names(reported()), reported());
        feed(writer, db.get(), 0, kSteps);
        writer.write();
        check(db.get(), "run_1", kSteps, false);
        EXPECT_EQ(rows(db.get(), "SELECT (SELECT count(*) FROM result_runs), (SELECT count(*) "
                                 "FROM result_steps), (SELECT count(*) FROM result_timeseries)"),
                  (std::vector<std::string>{"1 | 150 | 0"}));
    }
    const long long data =
        std::stoll(rows(db.get(), "SELECT sum(length(data)) FROM result_blocks")[0]);
    const long long bytes = scn::measure(db.get()).of("run_1");
    EXPECT_GT(bytes, data * 8 / 10);
    EXPECT_LT(bytes, data * 16 / 10);
    scn::deleteRun(db.get(), "run_1");
    for (const char* table : {"result_runs", "result_objects", "result_steps", "result_blocks"})
        EXPECT_EQ(rows(db.get(), std::string("SELECT count(*) FROM ") + table),
                  std::vector<std::string>{"0"})
            << table;
}

// The C calls read a run an earlier engine stored as rows as they read one stored as blocks.
TEST(GeoPackageResultBlocks, TheCApiReadsRowsAndBlocks) {
    const fs::path dir = caseDir("c_api");
    const fs::path file = dir / "results.gpkg";
    {
        auto db = newFile(file, "run_blocks");
        exec(db.get(), "INSERT INTO simulations (simulation_id, name, created_at, "
                       "engine_version) SELECT 'run_rows', name, created_at, engine_version FROM "
                       "simulations WHERE simulation_id = 'run_blocks'");
        const int depth = variable(db.get(), "depth", "NODE");
        const int runoff = variable(db.get(), "runoff", "SYSTEM");
        gpkg::ResultWriter writer(db.get(), "run_blocks", true);
        writer.objects("NODE", {"A", "B"}, {0, 1});
        writer.objects("SYSTEM", {"system"}, {0});
        for (int t = 0; t < 5; ++t) {
            writer.beginStep(40000.0 + t);
            writer.put("NODE", depth, {t + 0.5, t + 0.25});
            writer.put("SYSTEM", runoff, {t * 2.0});
            for (const auto& [type, id, var, value] :
                 std::vector<std::tuple<std::string, std::string, int, double>>{
                     {"NODE", "A", depth, t + 0.5},
                     {"NODE", "B", depth, t + 0.25},
                     {"SYSTEM", "system", runoff, t * 2.0}})
                exec(db.get(), "INSERT INTO result_timeseries VALUES ('run_rows', '" + type +
                                   "', '" + id + "', " + std::to_string(var) + ", " +
                                   std::to_string(40000.0 + t) + ", " + std::to_string(value) +
                                   ")");
        }
        writer.write();
    }
    SWMM_Gpkg g = swmm_gpkg_open(file.string().c_str());
    ASSERT_NE(g, nullptr);
    for (const char* run : {"run_rows", "run_blocks"}) {
        SCOPED_TRACE(run);
        SWMM_GpkgResultObjects objects = nullptr;
        ASSERT_EQ(swmm_gpkg_result_objects(g, run, "NODE", &objects), SWMM_GPKG_OK);
        ASSERT_EQ(swmm_gpkg_result_object_count(objects), 2);
        SWMM_GpkgResultObject object{};
        ASSERT_EQ(swmm_gpkg_result_object_get(objects, 1, &object), SWMM_GPKG_OK);
        EXPECT_STREQ(object.object_id, "B");
        EXPECT_EQ(object.sub_id, nullptr);
        EXPECT_EQ(swmm_gpkg_result_object_get(objects, 2, &object), SWMM_GPKG_ERR);
        swmm_gpkg_result_objects_free(objects);

        SWMM_GpkgResultVariables variables = nullptr;
        ASSERT_EQ(swmm_gpkg_result_variables(g, run, "NODE", &variables), SWMM_GPKG_OK);
        ASSERT_EQ(swmm_gpkg_result_variable_count(variables), 1);
        SWMM_GpkgResultVariable depth{};
        ASSERT_EQ(swmm_gpkg_result_variable_get(variables, 0, &depth), SWMM_GPKG_OK);
        EXPECT_STREQ(depth.name, "depth");
        EXPECT_STREQ(depth.units, "m");
        EXPECT_STREQ(depth.units_us, "ft");
        swmm_gpkg_result_variables_free(variables);

        double times[8], values[8];
        EXPECT_EQ(swmm_gpkg_read_result_times(g, run, nullptr, 0), 5);
        ASSERT_EQ(swmm_gpkg_read_result_times(g, run, times, 8), 5);
        EXPECT_EQ(times[4], 40004.0);
        EXPECT_EQ(swmm_gpkg_read_result_times(g, run, times, 2), 2);
        ASSERT_EQ(swmm_gpkg_read_result_step(g, run, "NODE", "depth", 3, values, 8), 2);
        EXPECT_EQ(values[0], 3.5);
        EXPECT_EQ(values[1], 3.25);
        EXPECT_EQ(swmm_gpkg_read_result_step(g, run, "NODE", "depth", 5, values, 8), 0);
        EXPECT_EQ(swmm_gpkg_read_result_step(g, run, "NODE", "head", 0, values, 8), 0);
        EXPECT_EQ(swmm_gpkg_result_ts_count(g, run, "NODE", "B", "depth"), 5);
        ASSERT_EQ(swmm_gpkg_read_result_ts(g, run, "NODE", "B", "depth", times, values, 8), 5);
        EXPECT_EQ(values[4], 4.25);

        SWMM_GpkgRunFacts facts{};
        ASSERT_EQ(swmm_gpkg_run_facts(g, run, &facts), SWMM_GPKG_OK);
        EXPECT_EQ(facts.step_count, 5);
        EXPECT_EQ(facts.flow_units, -1) << "the file holds no model";
        EXPECT_TRUE(std::isnan(facts.start_date));
        EXPECT_STREQ(facts.engine_version, "6.0.0");
    }
    SWMM_GpkgRunFacts facts{};
    EXPECT_EQ(swmm_gpkg_run_facts(g, "nope", &facts), SWMM_GPKG_ERR);
    EXPECT_EQ(swmm_gpkg_run_facts(g, nullptr, &facts), SWMM_GPKG_ERR);
    EXPECT_EQ(swmm_gpkg_read_result_times(g, "nope", nullptr, 0), 0);
    swmm_gpkg_close(g);
}

namespace {

/// Run the scenario fixture (24 hours, 96 report periods, a pollutant) with its results in a
/// GeoPackage as well as a binary file. @return The engine's error text, empty on success.
std::string runFixture(const fs::path& dir, const std::string& extra_options,
                       const std::string& nodes = "ALL",
                       const std::string& writer = kGeoPackagePlugin,
                       const std::string& results = "results.gpkg") {
    std::ifstream in(fs::path("provenance") / "base.inp");
    std::stringstream text;
    text << in.rdbuf();
    std::string model = text.str();
    auto replace = [&](const std::string& from, const std::string& to) {
        const auto at = model.find(from);
        ASSERT_NE(at, std::string::npos) << from;
        model.replace(at, from.size(), to);
    };
    replace("[OPTIONS]\n", "[OPTIONS]\nIO_OUTPUT_WRITER " + writer + "\nIO_OUTPUT_PATH " + results +
                               "\n" + extra_options);
    replace("NODES       ALL", "NODES       " + nodes);
    std::ofstream(dir / "model.inp") << model;

    SWMM_Engine e = swmm_engine_create();
    int rc = swmm_engine_open(e, (dir / "model.inp").string().c_str(),
                              (dir / "model.rpt").string().c_str(),
                              (dir / "model.out").string().c_str(), nullptr);
    if (rc == SWMM_OK)
        rc = swmm_engine_initialize(e);
    if (rc == SWMM_OK)
        rc = swmm_engine_start(e, 1);
    double elapsed = 0.0;
    while (rc == SWMM_OK) {
        rc = swmm_engine_step(e, &elapsed);
        if (elapsed <= 0.0)
            break;
    }
    if (rc == SWMM_OK)
        rc = swmm_engine_end(e);
    const char* message = rc == SWMM_OK ? nullptr : swmm_get_last_error_msg(e);
    const std::string why = rc == SWMM_OK ? "" : message && *message ? message : "failed";
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return why;
}

/// The binary file's own reading: every value in file order.
struct Binary {
    int periods = 0;
    std::vector<int> counts; ///< Subcatchments, nodes, links, pollutants.
    std::vector<double> dates;
    std::vector<std::vector<float>> values; ///< By period.

    explicit Binary(const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        const std::vector<char> bytes((std::istreambuf_iterator<char>(in)), {});
        auto integer = [&](std::size_t at) {
            std::int32_t v;
            std::memcpy(&v, bytes.data() + at, sizeof v);
            return static_cast<int>(v);
        };
        const std::size_t end = bytes.size() - 24;
        const auto results = static_cast<std::size_t>(integer(end + 8));
        periods = integer(end + 12);
        for (const std::size_t at : {12u, 16u, 20u, 24u})
            counts.push_back(integer(at));
        const std::size_t record = (end - results) / static_cast<std::size_t>(periods);
        for (int p = 0; p < periods; ++p) {
            const char* at = bytes.data() + results + record * static_cast<std::size_t>(p);
            dates.emplace_back();
            std::memcpy(&dates.back(), at, 8);
            values.emplace_back((record - 8) / 4);
            std::memcpy(values.back().data(), at + 8, record - 8);
        }
    }
};

/// Every value of the run in @p results against the binary file's.
void holdsTheBinaryFilesValues(const fs::path& dir, const std::string& results = "results.gpkg") {
    const Binary out(dir / "model.out");
    ASSERT_EQ(out.periods, 96);
    SWMM_Gpkg g = swmm_gpkg_open((dir / results).string().c_str());
    ASSERT_NE(g, nullptr);
    char run[128];
    ASSERT_EQ(swmm_gpkg_simulation_id(g, 0, run, sizeof run), SWMM_GPKG_OK);
    std::vector<double> times(96);
    ASSERT_EQ(swmm_gpkg_read_result_times(g, run, times.data(), 96), 96);
    EXPECT_EQ(times, out.dates);
    SWMM_GpkgRunFacts facts{};
    ASSERT_EQ(swmm_gpkg_run_facts(g, run, &facts), SWMM_GPKG_OK);
    EXPECT_EQ(facts.start_date, 43831.0);
    EXPECT_EQ(facts.end_date, 43832.0);
    EXPECT_EQ(facts.report_step, 900.0);
    EXPECT_EQ(facts.flow_units, 0);
    EXPECT_EQ(facts.step_count, 96);
    EXPECT_STREQ(facts.status, "completed");

    const std::vector<std::pair<std::string, std::vector<std::string>>> layout = {
        {"SUBCATCH",
         {"rainfall", "snow_depth", "evap_loss", "infil_loss", "runoff", "gw_flow", "gw_elev",
          "soil_moist", "TSS"}},
        {"NODE", {"depth", "head", "volume", "lateral_inflow", "total_inflow", "overflow", "TSS"}},
        {"LINK", {"flow", "depth", "velocity", "volume", "capacity", "TSS"}},
        {"SYSTEM",
         {"air_temp", "rainfall", "snow_depth", "infil", "runoff", "dw_inflow", "gw_inflow",
          "ii_inflow", "ext_inflow", "total_inflow", "flooding", "outflow", "storage", "evap",
          "pet"}}};
    std::size_t at = 0;
    int compared = 0, different = 0;
    for (std::size_t type = 0; type < layout.size(); ++type) {
        const auto& [name, variables] = layout[type];
        const int count = type < 3 ? out.counts[type] : 1;
        std::vector<double> values(static_cast<std::size_t>(count));
        for (std::size_t k = 0; k < variables.size(); ++k)
            for (int p = 0; p < out.periods; ++p) {
                ASSERT_EQ(swmm_gpkg_read_result_step(g, run, name.c_str(), variables[k].c_str(), p,
                                                     values.data(), count),
                          count)
                    << name << " " << variables[k];
                for (int i = 0; i < count; ++i, ++compared) {
                    const auto n = at + static_cast<std::size_t>(i) * variables.size() + k;
                    const float expected = out.values[static_cast<std::size_t>(p)][n];
                    const float value = static_cast<float>(values[static_cast<std::size_t>(i)]);
                    const bool same = name == "SYSTEM" && variables[k] == "total_inflow"
                                          ? std::abs(value - expected) <= 1e-6f * expected
                                          : value == expected;
                    if (!same && ++different < 4)
                        ADD_FAILURE()
                            << name << " " << variables[k] << " period " << p << ": "
                            << values[static_cast<std::size_t>(i)] << " is not " << expected;
                }
            }
        at += static_cast<std::size_t>(count) * variables.size();
    }
    EXPECT_EQ(at, out.values[0].size()) << "every value of a period was compared";
    EXPECT_EQ(different, 0) << "of " << compared;
    swmm_gpkg_close(g);
}

} // namespace

// Every value of a run is the binary file's, value for value. The system's total inflow may
// differ in the last digit: the binary file adds its five parts after rounding them.
TEST(GeoPackageResultBlocks, ARunHoldsTheBinaryFilesValues) {
    const fs::path dir = caseDir("engine_run");
    ASSERT_EQ(runFixture(dir, ""), "");
    holdsTheBinaryFilesValues(dir);
}

#ifdef OPENSWMM_HAS_HDF5_MODEL
constexpr const char* kHdf5Plugin = "org.hydrocouple.openswmm.plugins.hdf5";

// The same calls read a run that keeps its series in an HDF5 file beside the project.
TEST(GeoPackageResultBlocks, AnHdf5RunHoldsTheBinaryFilesValues) {
    const fs::path dir = caseDir("engine_run_hdf5");
    ASSERT_EQ(runFixture(dir, "", "ALL", kHdf5Plugin), "");
    holdsTheBinaryFilesValues(dir);
    const Db db(dir / "results.gpkg");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM result_blocks"), "0");
    EXPECT_EQ(db.scalar("SELECT results_store FROM simulations WHERE status = 'completed'"),
              "hdf5");
    const std::string path =
        db.scalar("SELECT results_path FROM simulations WHERE status = 'completed'");
    EXPECT_EQ(path.rfind("results.results/", 0), 0u) << path;
    EXPECT_TRUE(fs::exists(dir / path));
}

// A run of a plain .inp writes an .h5 file and no project, and the same calls read it.
TEST(GeoPackageResultBlocks, AnHdf5FileAloneHoldsTheBinaryFilesValues) {
    const fs::path dir = caseDir("alone_hdf5");
    for (int run = 0; run < 2; ++run) // the second replaces the first
        ASSERT_EQ(runFixture(dir, "", "ALL", kHdf5Plugin, "alone.h5"), "");
    holdsTheBinaryFilesValues(dir, "alone.h5");
    std::set<std::string> files;
    for (const auto& entry : fs::directory_iterator(dir))
        files.insert(entry.path().filename().string());
    EXPECT_EQ(files, (std::set<std::string>{"alone.h5", "model.inp", "model.out", "model.rpt"}));
    EXPECT_EQ(swmm_gpkg_open((dir / "missing.h5").string().c_str()), nullptr);
    EXPECT_FALSE(fs::exists(dir / "missing.h5"));
}

// An .h5 file that is not a run's results stays as it is, and the run says why it stops.
TEST(GeoPackageResultBlocks, AnHdf5RunReplacesNoOtherFile) {
    const fs::path dir = caseDir("alone_other");
    std::ofstream(dir / "model.h5") << "not a run's results";
    const std::string why = runFixture(dir, "", "ALL", kHdf5Plugin, "model.h5");
    EXPECT_NE(why.find("model.h5"), std::string::npos) << why;
    std::ifstream in(dir / "model.h5");
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(in), {}), "not a run's results");
}

// Prune deletes a run's file and counts its size; a run whose file is gone is still listed.
TEST(GeoPackageResultBlocks, Hdf5ResultsGoWithTheirRun) {
    const fs::path dir = caseDir("prune_hdf5");
    ASSERT_EQ(runFixture(dir, "", "ALL", kHdf5Plugin), "");
    auto db = gpkg::open_database((dir / "results.gpkg").string());
    const std::string run =
        rows(db.get(), "SELECT simulation_id FROM simulations WHERE status = 'completed'").at(0);
    const fs::path file = gpkg::resultsFileOf(db.get(), run);
    ASSERT_TRUE(fs::exists(file)) << file;
    const auto size = static_cast<long long>(fs::file_size(file));

    fs::rename(file, dir / "moved.h5");
    SWMM_Gpkg g = swmm_gpkg_open((dir / "results.gpkg").string().c_str());
    ASSERT_NE(g, nullptr);
    SWMM_GpkgRunFacts facts{};
    EXPECT_EQ(swmm_gpkg_run_facts(g, run.c_str(), &facts), SWMM_GPKG_OK);
    EXPECT_STREQ(facts.status, "completed");
    EXPECT_EQ(facts.step_count, 0);
    double time = 0.0;
    EXPECT_EQ(swmm_gpkg_read_result_times(g, run.c_str(), &time, 1), SWMM_GPKG_ERR);
    EXPECT_NE(std::string(swmm_gpkg_last_error(g)).find(file.filename().string()),
              std::string::npos);
    swmm_gpkg_close(g);
    fs::rename(dir / "moved.h5", file);

    scn::PruneOptions options;
    options.runs_older_than_days = 0.0;
    options.keep_latest_run = false;
    const auto check = scn::pruneCheck(db.get(), options);
    ASSERT_EQ(check.runs.size(), 1u);
    EXPECT_TRUE(check.runs[0].removed);
    EXPECT_GE(check.runs[0].bytes, size);
    EXPECT_TRUE(fs::exists(file));
    scn::prune(db.get(), options);
    EXPECT_FALSE(fs::exists(file));
}

// A project file copied without its results reads the original's, and its clean-up leaves them.
TEST(GeoPackageResultBlocks, ACopiedProjectLeavesTheOriginalsResults) {
    const fs::path dir = caseDir("prune_copied_project");
    ASSERT_EQ(runFixture(dir, "", "ALL", kHdf5Plugin), "");
    fs::copy_file(dir / "results.gpkg", dir / "copy.gpkg");
    auto db = gpkg::open_database((dir / "copy.gpkg").string());
    const std::string run =
        rows(db.get(), "SELECT simulation_id FROM simulations WHERE status = 'completed'").at(0);
    const fs::path file = gpkg::resultsFileOf(db.get(), run);
    EXPECT_EQ(gpkg::resultTimes(db.get(), run).size(), 96u);
    scn::PruneOptions options;
    options.runs_older_than_days = 0.0;
    options.keep_latest_run = false;
    EXPECT_EQ(scn::prune(db.get(), options).runs.size(), 1u);
    EXPECT_TRUE(fs::exists(file)) << file;
}

// An exported project has its own copy of the files, under its own name.
TEST(GeoPackageResultBlocks, Hdf5ResultsTravelWithAnExport) {
    const fs::path dir = caseDir("export_hdf5");
    ASSERT_EQ(runFixture(dir, "", "ALL", kHdf5Plugin), "");
    auto db = gpkg::open_database((dir / "results.gpkg").string());
    const std::string run =
        rows(db.get(), "SELECT simulation_id FROM simulations WHERE status = 'completed'").at(0);
    const auto expected = gpkg::resultTimes(db.get(), run);
    ASSERT_EQ(expected.size(), 96u);
    const auto size = fs::file_size(gpkg::resultsFileOf(db.get(), run));
    const auto report = scn::exportCheck(db.get());
    EXPECT_EQ(report.result_file_bytes, static_cast<long long>(size));
    EXPECT_EQ(report.newest_result_file_bytes, report.result_file_bytes);
    EXPECT_GE(report.run_bytes, report.result_file_bytes);
    for (const auto runs : {scn::ExportRuns::All, scn::ExportRuns::Newest}) {
        const fs::path to = dir / (runs == scn::ExportRuns::All ? "all" : "newest");
        fs::create_directories(to);
        scn::exportProject(db.get(), (to / "copy.gpkg").string(), {true, runs});
        auto copy = gpkg::open_database((to / "copy.gpkg").string());
        const fs::path file = gpkg::resultsFileOf(copy.get(), run);
        EXPECT_EQ(file.parent_path(), to / "copy.results");
        EXPECT_EQ(gpkg::resultTimes(copy.get(), run), expected);
    }
    fs::create_directories(dir / "without");
    scn::exportProject(db.get(), (dir / "without" / "copy.gpkg").string(),
                       {true, scn::ExportRuns::All, false});
    EXPECT_FALSE(fs::exists(dir / "without" / "copy.results"));
    EXPECT_EQ(rows(gpkg::open_database((dir / "without" / "copy.gpkg").string()).get(),
                   "SELECT status FROM simulations WHERE simulation_id = '" + run + "'"),
              std::vector<std::string>{"completed"});
    fs::create_directories(dir / "none");
    scn::exportProject(db.get(), (dir / "none" / "copy.gpkg").string(),
                       {true, scn::ExportRuns::None});
    EXPECT_FALSE(fs::exists(dir / "none" / "copy.results"));
    EXPECT_TRUE(fs::exists(gpkg::resultsFileOf(db.get(), run))) << "the source keeps its own";
}

#ifdef OPENSWMM_HAS_2D_HDF5_OUTPUT
// Two runs of a model with a mesh each keep their own 2D file, whether the model or the host
// names the writer; a run with its series in the project writes the model's OUTPUT_FILE.
TEST(GeoPackageResultBlocks, Hdf5RunsKeepTheirOwn2dResults) {
    const fs::path dir = caseDir("surface_hdf5");
    const std::string mesh =
        "[2D_OPTIONS]\nINTEGRATOR EXPLICIT\nREPORT_2D YES\nOUTPUT_FILE surface.h5\n"
        "[2D_VERTICES]\n0 0 -10\n10 0 -10\n10 10 -10\n0 10 -10\n"
        "[2D_TRIANGLES]\n0 1 2 0.03 0.5\n0 2 3 0.03 0.5\n[OPTIONS]\n";
    ASSERT_EQ(runFixture(dir, mesh, "ALL", kHdf5Plugin), "");
    EXPECT_FALSE(fs::exists(dir / "surface.h5"));

    // The same model, with the writer named by the host after the 2D writer exists.
    std::ifstream in(dir / "model.inp");
    std::ofstream plain(dir / "plain.inp");
    for (std::string line; std::getline(in, line);)
        if (line.rfind("IO_OUTPUT_", 0) != 0)
            plain << line << '\n';
    plain.close();
    for (const std::string& writer : {kHdf5Plugin, kGeoPackagePlugin}) {
        SWMM_Engine e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(e, (dir / "plain.inp").string().c_str(),
                                   (dir / "plain.rpt").string().c_str(),
                                   (dir / "plain.out").string().c_str(), nullptr),
                  SWMM_OK);
        ASSERT_EQ(swmm_engine_set_run_writers(e, writer.c_str(), "", "results.gpkg"), SWMM_OK);
        ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
        ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK) << swmm_get_last_error_msg(e);
        double elapsed = 0.0;
        while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
        }
        EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
        swmm_engine_close(e);
        swmm_engine_destroy(e);
        EXPECT_EQ(fs::exists(dir / "surface.h5"), writer == kGeoPackagePlugin);
    }

    auto db = gpkg::open_database((dir / "results.gpkg").string());
    // The runs of plain.inp share a model: where the 2D file goes is no part of it. model.inp
    // names its writer, so it is another.
    EXPECT_EQ(rows(db.get(), "SELECT count(*) || ' ' || count(DISTINCT model_hash) FROM "
                             "simulations WHERE status = 'completed'"),
              std::vector<std::string>{"3 2"});
    SWMM_Gpkg g = swmm_gpkg_open((dir / "results.gpkg").string().c_str());
    ASSERT_NE(g, nullptr);
    std::set<std::string> files;
    for (const auto& run :
         rows(db.get(), "SELECT simulation_id FROM simulations WHERE status = 'completed'")) {
        const bool hdf5 = !gpkg::resultsFileOf(db.get(), run).empty();
        const int n = swmm_gpkg_run_surface_file(g, run.c_str(), nullptr, 0);
        ASSERT_EQ(n > 0, hdf5) << run;
        std::string file(static_cast<std::size_t>(n) + 1, '\0');
        EXPECT_EQ(swmm_gpkg_run_surface_file(g, run.c_str(), file.data(), n + 1), n);
        file.resize(static_cast<std::size_t>(n));
        if (!hdf5)
            continue;
        EXPECT_GT(fs::file_size(file), 0u);
        EXPECT_EQ(gpkg::runFilesOf(db.get(), run).size(), 2u);
        files.insert(file);
    }
    swmm_gpkg_close(g);
    ASSERT_EQ(files.size(), 2u);

    fs::create_directories(dir / "copy");
    scn::exportProject(db.get(), (dir / "copy" / "copy.gpkg").string(), {});
    for (const auto& file : files)
        EXPECT_TRUE(fs::exists(dir / "copy" / "copy.results" / fs::path(file).filename()));
    scn::PruneOptions options;
    options.runs_older_than_days = 0.0;
    options.keep_latest_run = false;
    scn::prune(db.get(), options);
    for (const auto& file : files)
        EXPECT_FALSE(fs::exists(file));
}
#endif

// A project from elsewhere cannot name a file outside its results folder.
TEST(GeoPackageResultBlocks, AnHdf5PathStaysInTheResultsFolder) {
    const fs::path dir = caseDir("path_hdf5");
    auto db = newFile(dir / "results.gpkg", "run_1");
    EXPECT_EQ(gpkg::resultsFileOf(db.get(), "run_1"), "");
    EXPECT_EQ(resultsPathFor("/x/results.gpkg", "../a b"), "results.results/%2E%2E%2Fa%20b.h5");
    for (const char* path : {"../other.results/run.h5", "/tmp/x.results/run.h5", "model.h5",
                             "results.results/model.gpkg", "folder/run.h5"}) {
        exec(db.get(), std::string("UPDATE simulations SET results_store = 'hdf5', results_path = "
                                   "'") +
                           path + "'");
        EXPECT_THROW(gpkg::resultsFileOf(db.get(), "run_1"), gpkg::GpkgError) << path;
    }
}
#endif

// The report options choose the objects, and IO_OUTPUT_PRECISION the precision.
TEST(GeoPackageResultBlocks, ReportAndPrecisionOptionsApply) {
    const fs::path dir = caseDir("options");
    ASSERT_EQ(runFixture(dir, "IO_OUTPUT_PRECISION DOUBLE\n", "J1"), "");
    Db db(dir / "results.gpkg");
    EXPECT_EQ(db.scalar("SELECT value_bytes FROM result_runs"), "8");
    EXPECT_EQ(rows(db.get(), "SELECT object_id FROM result_objects WHERE object_type = 'NODE'"),
              std::vector<std::string>{"J1"});
    const fs::path bad = caseDir("bad_precision");
    EXPECT_NE(runFixture(bad, "IO_OUTPUT_PRECISION HALF\n").find("IO_OUTPUT_PRECISION"),
              std::string::npos);
    // The refused run is not one that finished.
    Db refused(bad / "results.gpkg");
    EXPECT_EQ(refused.scalar("SELECT group_concat(status) FROM simulations"), "failed");
}

// A snapshot's object hashes are 32 bytes each; one written before schema 1.4.0 holds their hex
// digits and reads the same.
TEST(GeoPackageResultBlocks, HashesReadAsBytesAndAsDigits) {
    const fs::path dir = caseDir("hashes");
    const fs::path file = dir / "project.gpkg";
    ASSERT_EQ(saveAsGeoPackage(fs::path("provenance") / "base.inp", file, false), "");
    Db db(file);
    const auto first = scn::commit(db.get(), "Base", {"Ada Modeler", "", "test"});
    EXPECT_EQ(rows(db.get(), "SELECT DISTINCT typeof(attr_hash), length(attr_hash) FROM "
                             "prov_object_hashes"),
              std::vector<std::string>{"blob | 32"});
    EXPECT_EQ(rows(db.get(), "SELECT DISTINCT typeof(geom_hash) FROM prov_object_hashes ORDER BY "
                             "1"),
              (std::vector<std::string>{"blob", "null"}));
    const auto stored = scn::storedHashes(db.get(), first.snapshot_id);
    EXPECT_EQ(scn::modelHash(stored), first.model_hash);
    exec(db.get(), "UPDATE prov_object_hashes SET attr_hash = lower(hex(attr_hash)), geom_hash = "
                   "CASE WHEN geom_hash IS NULL THEN NULL ELSE lower(hex(geom_hash)) END");
    EXPECT_EQ(rows(db.get(), "SELECT DISTINCT typeof(attr_hash) FROM prov_object_hashes"),
              std::vector<std::string>{"text"});
    EXPECT_EQ(scn::modelHash(scn::storedHashes(db.get(), first.snapshot_id)), first.model_hash);
}

// A file written before schema 1.4.0 keeps its rain table with rowids: it commits, shares and
// switches like a new one.
TEST(GeoPackageResultBlocks, BothFormsOfTheRainTableKeepTheirHistory) {
    for (const bool older : {false, true}) {
        SCOPED_TRACE(older ? "with rowids" : "without rowids");
        const fs::path dir = caseDir(older ? "rain_rowid" : "rain_key");
        const fs::path file = dir / "project.gpkg";
        ASSERT_EQ(saveAsGeoPackage(fs::path("provenance") / "base.inp", file, false), "");
        Db db(file);
        if (older) {
            const std::string sql =
                db.scalar("SELECT sql FROM sqlite_master WHERE name = 'raingage_data'");
            exec(db.get(), "DROP TABLE raingage_data");
            exec(db.get(), sql.substr(0, sql.find("WITHOUT ROWID")));
        }
        EXPECT_EQ(db.scalar("SELECT count(*) FROM pragma_table_list('raingage_data') WHERE wr"),
                  older ? "0" : "1");
        exec(db.get(), "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < "
                       "500) INSERT INTO raingage_data (simulation_id, gage_id, record_time, "
                       "rainfall_value) SELECT 'default', 'RG1', strftime('%Y-%m-%dT%H:%M:%S', "
                       "'2020-01-01', (499 - i) || ' minutes'), i * 0.01 FROM n");
        const scn::Actor who{"Ada Modeler", "", "test"};
        const auto first = scn::commit(db.get(), "Base", who);
        exec(db.get(), "UPDATE options SET value = 'YES' WHERE simulation_id = 'default' AND key "
                       "= 'ALLOW_PONDING'");
        const auto second = scn::commit(db.get(), "Ponding", who);
        EXPECT_EQ(db.scalar("SELECT held_by FROM prov_snapshot_tables WHERE table_name = "
                            "'raingage_data' AND snapshot_id = '" +
                            second.snapshot_id + "'"),
                  first.snapshot_id)
            << "the rain is stored once";
        exec(db.get(), "UPDATE raingage_data SET rainfall_value = 9 WHERE simulation_id = "
                       "'default' AND record_time = '2020-01-01T00:07:00'");
        const auto third = scn::commit(db.get(), "Rain", who);
        EXPECT_NE(third.model_hash, second.model_hash);
        scn::switchTo(db.get(), first.revision_id, scn::OnDirty::Refuse);
        EXPECT_EQ(scn::modelHash(scn::hashPartition(db.get(), "default")), first.model_hash);
        EXPECT_EQ(db.scalar("SELECT count(*) || '|' || max(rainfall_value) FROM raingage_data "
                            "WHERE simulation_id = 'default'"),
                  "501|5.0");
        EXPECT_EQ(db.scalar("PRAGMA foreign_key_check"), "");
    }
}

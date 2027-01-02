// SPDX-License-Identifier: Apache-2.0
/**
 * @file      test_hdf5_run_results.cpp
 * @brief     A run's time series in an HDF5 file: written in whole blocks and read back.
 *
 * Outputs are written under tests/output/hdf5_run_results in the source tree so a reviewer can
 * open them after a run.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "io/hdf5/Hdf5RunResults.hpp"

namespace {

using namespace openswmm;
namespace fs = std::filesystem;

constexpr int kObjects = 300; // of the model; every third is not reported
constexpr int kSteps = 150;   // two blocks and a part of one

std::string fileFor(const std::string& name) {
    const fs::path dir = fs::path(__FILE__).parent_path().parent_path().parent_path() / "output" /
                         "hdf5_run_results";
    fs::create_directories(dir);
    return (dir / (name + ".h5")).string();
}

double valueOf(int object, int k, int step) {
    return 0.1 * object + 1000.0 * k + 1.0 / (step + 3.0);
}

std::vector<std::size_t> reported() {
    std::vector<std::size_t> indexes;
    for (std::size_t i = 0; i < kObjects; ++i)
        if (i % 3 != 2)
            indexes.push_back(i);
    return indexes;
}

std::unique_ptr<h5io::RunResultsWriter> start(const std::string& path, bool doubles) {
    auto writer = std::make_unique<h5io::RunResultsWriter>(
        path, std::vector<std::pair<std::string, std::string>>{{"run_id", "run_1"}},
        RunVariables{{{"NODE", 1}, {"depth", "HYDRAULIC", "m"}},
                     {{"NODE", 2}, {"TSS/fine", "QUALITY", "mg/L"}},
                     {{"NODE", 3}, {"names", "QUALITY", "mg/L"}},
                     {{"RDII", 4}, {"flow", "HYDROLOGY", "CMS"}}},
        doubles);
    std::vector<std::string> ids;
    for (const auto i : reported())
        ids.push_back("N" + std::to_string(i));
    writer->objects("NODE", ids, reported(), {});
    writer->objects("RDII", {"N0", "N0"}, {0, 0}, {"SHORT", "LONG"});
    return writer;
}

/// The third variable starts at step 100, in the second block.
void feed(h5io::RunResultsWriter& writer, int steps) {
    std::vector<double> values(kObjects * 3);
    for (int t = 0; t < steps; ++t) {
        for (int i = 0; i < kObjects; ++i)
            for (int k = 0; k < 3; ++k)
                values[static_cast<std::size_t>(i * 3 + k)] = valueOf(i, k, t);
        writer.beginStep(40000.0 + t / 96.0);
        writer.put("NODE", 1, values, 3, 0);
        writer.put("NODE", 2, values, 3, 1);
        if (t >= 100)
            writer.put("NODE", 3, values, 3, 2);
        writer.putRows("RDII", 4, {t + 0.25, t + 0.5}, 1, 0);
        if (writer.due())
            writer.write();
    }
}

void check(h5io::RunResultsReader& reader, int steps, bool doubles) {
    ASSERT_EQ(reader.times().size(), static_cast<std::size_t>(steps));
    const auto indexes = reported();
    ASSERT_EQ(reader.objects("NODE").size(), indexes.size());
    const char* names[3] = {"depth", "TSS/fine", "names"};
    int wrong = 0;
    auto same = [&](double got, std::size_t object, int k, int t) {
        const double v = valueOf(static_cast<int>(object), k, t);
        if (k == 2 && t < 100)
            return std::isnan(got);
        return got == (doubles ? v : static_cast<double>(static_cast<float>(v)));
    };
    for (int k = 0; k < 3; ++k) {
        for (const auto object : indexes) {
            const auto series = reader.series("NODE", "N" + std::to_string(object), "", names[k]);
            ASSERT_EQ(series.size(), static_cast<std::size_t>(steps)) << names[k];
            for (int t = 0; t < steps; ++t)
                wrong += !same(series[static_cast<std::size_t>(t)], object, k, t);
        }
        for (int t = 0; t < steps; ++t) {
            const auto row = reader.step("NODE", names[k], t);
            ASSERT_EQ(row.size(), indexes.size());
            for (std::size_t i = 0; i < row.size(); ++i)
                wrong += !same(row[i], indexes[i], k, t);
        }
    }
    EXPECT_EQ(wrong, 0);
    for (int t = 0; t < steps; ++t)
        wrong += reader.times()[static_cast<std::size_t>(t)] != 40000.0 + t / 96.0;
    EXPECT_EQ(wrong, 0) << "dates";
}

} // namespace

TEST(Hdf5RunResults, EveryValueReadsBack) {
    for (const bool doubles : {false, true}) {
        const auto path = fileFor(doubles ? "double" : "single");
        auto writer = start(path, doubles);
        feed(*writer, kSteps);
        writer->finish();
        h5io::RunResultsReader reader(path);
        EXPECT_EQ(reader.attribute("status"), "completed");
        EXPECT_EQ(reader.attribute("run_id"), "run_1");
        check(reader, kSteps, doubles);
    }
}

TEST(Hdf5RunResults, PartsNamesAndMissingSeries) {
    const auto path = fileFor("parts");
    auto writer = start(path, false);
    feed(*writer, kSteps);
    writer->finish();
    h5io::RunResultsReader reader(path);
    const auto part = reader.series("RDII", "N0", "LONG", "flow");
    ASSERT_EQ(part.size(), static_cast<std::size_t>(kSteps));
    EXPECT_EQ(part[7], 7.5);
    std::vector<std::string> names;
    for (const auto& v : reader.variables("NODE"))
        names.push_back(v.name + "|" + v.category + "|" + v.units);
    EXPECT_EQ(names, (std::vector<std::string>{"names|QUALITY|mg/L", "TSS/fine|QUALITY|mg/L",
                                               "depth|HYDRAULIC|m"}));
    EXPECT_TRUE(reader.series("NODE", "N2", "", "depth").empty()) << "not reported";
    EXPECT_TRUE(reader.series("NODE", "N0", "", "head").empty());
    EXPECT_TRUE(reader.series("RDII", "N0", "", "flow").empty()) << "a part must be named";
    EXPECT_TRUE(reader.objects("LINK").empty());
    EXPECT_TRUE(reader.variables("LINK").empty());
    EXPECT_TRUE(reader.step("NODE", "depth", kSteps).empty());
    EXPECT_TRUE(reader.step("NODE", "depth", -1).empty());
}

TEST(Hdf5RunResults, OtherFilesAreRefused) {
    EXPECT_THROW(h5io::RunResultsReader(fileFor("missing")), std::runtime_error);
    const auto path = fileFor("newer");
    {
        h5io::RunResultsWriter writer(path, {{"schema_version", "2.0"}}, {}, false);
        writer.finish();
    }
    try {
        h5io::RunResultsReader reader(path);
        FAIL() << "an unknown major version was read";
    } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("2.0"), std::string::npos) << e.what();
    }
}

#ifndef _WIN32
// The process ends without closing the file, as when a run is killed.
TEST(Hdf5RunResults, AStoppedRunKeepsItsWholeBlocks) {
    const auto path = fileFor("stopped");
    const pid_t child = fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        try {
            auto writer = start(path, false);
            feed(*writer, kSteps);
            _exit(0);
        } catch (...) {
            _exit(1);
        }
    }
    int status = 0;
    ASSERT_EQ(waitpid(child, &status, 0), child);
    ASSERT_EQ(status, 0);
    h5io::RunResultsReader reader(path);
    EXPECT_EQ(reader.attribute("status"), "running");
    check(reader, 2 * kBlockSteps, false);
}
#endif

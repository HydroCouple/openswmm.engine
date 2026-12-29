/**
 * @file      results_cli.cpp
 * @brief     Implementation of results_cli.hpp over the C API in openswmm_geopackage.h.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "results_cli.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#ifdef OPENSWMM_HAS_GEOPACKAGE
#include "openswmm_geopackage.h"
#endif

bool is_results_subcommand(const char* arg) {
    std::error_code ec;
    return std::strcmp(arg, "results") == 0 && !std::filesystem::exists(arg, ec);
}

void print_results_usage() {
    std::printf("  openswmm results export <project.gpkg> RUN -o FILE.csv\n");
}

#ifdef OPENSWMM_HAS_GEOPACKAGE

namespace {

/// A report date as `YYYY-MM-DD HH:MM:SS`, to the nearest second.
std::string dateText(double days) {
    using namespace std::chrono;
    const auto t = sys_days{year{1899} / 12 / 30} + seconds{std::llround(days * 86400.0)};
    const auto day = floor<std::chrono::days>(t);
    const year_month_day ymd{day};
    const hh_mm_ss time{t - day};
    char text[32];
    std::snprintf(text, sizeof text, "%04d-%02u-%02u %02d:%02d:%02d", int(ymd.year()),
                  unsigned(ymd.month()), unsigned(ymd.day()), int(time.hours().count()),
                  int(time.minutes().count()), int(time.seconds().count()));
    return text;
}

std::string csvField(const std::string& text) {
    if (text.find_first_of(",\"\r\n") == std::string::npos)
        return text;
    std::string out = "\"";
    for (const char c : text)
        out += c == '"' ? std::string("\"\"") : std::string(1, c);
    return out + "\"";
}

int fail(const std::string& why) {
    std::fprintf(stderr, "Error: %s\n", why.c_str());
    return 1;
}

int exportRun(const std::string& project, const std::string& run, const std::string& path) {
    std::error_code ec;
    // Opening a file that does not exist would create it.
    if (!std::filesystem::exists(project, ec))
        return fail("cannot find " + project);
    const std::unique_ptr<void, void (*)(SWMM_Gpkg)> file(swmm_gpkg_open(project.c_str()),
                                                          swmm_gpkg_close);
    SWMM_Gpkg g = file.get();
    if (!g)
        return fail("cannot open " + project + ": " + swmm_gpkg_last_error(nullptr));
    SWMM_GpkgRunFacts facts;
    if (swmm_gpkg_run_facts(g, run.c_str(), &facts) != SWMM_GPKG_OK) {
        std::string known;
        char id[256];
        for (int i = 0; i < swmm_gpkg_simulation_count(g); ++i)
            if (swmm_gpkg_simulation_id(g, i, id, sizeof id) == SWMM_GPKG_OK)
                known += std::string("\n  ") + id;
        return fail(project + " holds no run " + run +
                    (known.empty() ? "" : "; its runs are:" + known));
    }
    if (facts.step_count <= 0)
        return fail(run + " kept no results in " + project);

    std::ofstream out(std::filesystem::path(path), std::ios::binary);
    if (!out)
        return fail("cannot write " + path);
    out << "object_type,object_id,part,variable,units,date_time,value\n";
    std::vector<double> times(static_cast<std::size_t>(facts.step_count)), values(times.size());
    swmm_gpkg_read_result_times(g, run.c_str(), times.data(), facts.step_count);
    std::vector<std::string> dates;
    for (const double t : times)
        dates.push_back(dateText(t));
    long long rows = 0;
    // Flow units 0 to 2 (CFS, GPM, MGD) are a US run's.
    const bool us = facts.flow_units >= 0 && facts.flow_units <= 2;
    for (const char* type : {"SUBCATCH", "NODE", "LINK", "SYSTEM", "RDII", "COVERAGE"}) {
        SWMM_GpkgResultObjects objects = nullptr;
        SWMM_GpkgResultVariables variables = nullptr;
        if (swmm_gpkg_result_objects(g, run.c_str(), type, &objects) != SWMM_GPKG_OK ||
            swmm_gpkg_result_variables(g, run.c_str(), type, &variables) != SWMM_GPKG_OK) {
            swmm_gpkg_result_objects_free(objects);
            return fail(swmm_gpkg_last_error(g));
        }
        for (int o = 0; o < swmm_gpkg_result_object_count(objects); ++o) {
            SWMM_GpkgResultObject object;
            swmm_gpkg_result_object_get(objects, o, &object);
            for (int v = 0; v < swmm_gpkg_result_variable_count(variables); ++v) {
                SWMM_GpkgResultVariable variable;
                swmm_gpkg_result_variable_get(variables, v, &variable);
                const char* units = us ? variable.units_us : variable.units;
                const std::string head = std::string(type) + "," + csvField(object.object_id) +
                                         "," + csvField(object.sub_id ? object.sub_id : "") + "," +
                                         csvField(variable.name) + "," +
                                         csvField(units ? units : "") + ",";
                const int n = swmm_gpkg_read_result_part_ts(
                    g, run.c_str(), type, object.object_id, object.sub_id, variable.name,
                    times.data(), values.data(), facts.step_count);
                char number[32];
                for (int i = 0; i < n; ++i) {
                    std::snprintf(number, sizeof number, "%.9g", values[i]);
                    out << head << dates[static_cast<std::size_t>(i)] << ',' << number << '\n';
                }
                rows += n > 0 ? n : 0;
            }
        }
        swmm_gpkg_result_objects_free(objects);
        swmm_gpkg_result_variables_free(variables);
    }
    out.close();
    if (!out)
        return fail("cannot write " + path);
    std::printf("Wrote %lld rows to %s\n", rows, path.c_str());
    return 0;
}

} // namespace

#endif

int run_results_cli(int argc, char* argv[]) {
    std::string output;
    std::vector<std::string> words;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            print_results_usage();
            return 0;
        }
        if (arg == "-o" && i + 1 < argc)
            output = argv[++i];
        else
            words.push_back(arg);
    }
    if (words.size() != 3 || words[0] != "export" || output.empty()) {
        std::printf("Usage:\n");
        print_results_usage();
        return 2;
    }
#ifdef OPENSWMM_HAS_GEOPACKAGE
    return exportRun(words[1], words[2], output);
#else
    std::fprintf(stderr, "Error: this openswmm was built without GeoPackage support\n");
    return 1;
#endif
}

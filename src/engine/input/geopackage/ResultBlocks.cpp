/**
 * @file      ResultBlocks.cpp
 * @brief     Implementation of ResultBlocks.hpp.
 *
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ResultBlocks.hpp"
#include "GeoPackageSchema.hpp"
#include "core/FileIO.hpp"
#include "core/ResultSeries.hpp"
#include "core/RunResultsFile.hpp"
#include "core/UnitConversion.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <utility>

namespace openswmm::gpkg {

static_assert(std::endian::native == std::endian::little,
              "result_blocks.data is little-endian; swap the bytes on this platform");

namespace {

using Clock = std::chrono::steady_clock;

constexpr double kNone = std::numeric_limits<double>::quiet_NaN();
/// The newest steps wait at least this long, and this many times what writing them took last
/// time: rewriting a block that is not full stays near 2 % of the run.
constexpr Clock::duration kShortestWait = std::chrono::seconds(1);
constexpr int kWaitPerWrite = 50;

/// How a run's blocks are laid out; nothing for a run stored as rows, or an unknown one.
struct Layout {
    sqlite3_int64 run_key = 0;
    int value_bytes = 4;
    int block_objects = kBlockObjects;
    int block_steps = kBlockSteps;
};

std::optional<Layout> layoutOf(sqlite3* db, const std::string& run) {
    auto s = prepare(db, "SELECT run_key, value_bytes, block_objects, block_steps FROM "
                         "result_runs WHERE simulation_id = ?1");
    bind_text(s.get(), 1, run);
    if (sqlite3_step(s.get()) != SQLITE_ROW)
        return std::nullopt;
    return Layout{sqlite3_column_int64(s.get(), 0), column_int(s.get(), 1), column_int(s.get(), 2),
                  column_int(s.get(), 3)};
}

double valueAt(const void* data, const Layout& layout, std::size_t i) {
    if (layout.value_bytes == 8) {
        double v;
        std::memcpy(&v, static_cast<const char*>(data) + i * sizeof v, sizeof v);
        return v;
    }
    float v;
    std::memcpy(&v, static_cast<const char*>(data) + i * sizeof v, sizeof v);
    return v;
}

/// An object's position in the run's order; -1 for an object it does not report.
int positionOf(sqlite3* db, const Layout& layout, const std::string& type,
               const std::string& object, const std::string& sub_id) {
    auto s = prepare(db, "SELECT position FROM result_objects WHERE run_key = ?1 AND "
                         "object_type = ?2 AND object_id = ?3 AND sub_id = ?4");
    sqlite3_bind_int64(s.get(), 1, layout.run_key);
    bind_text(s.get(), 2, type);
    bind_text(s.get(), 3, object);
    bind_text(s.get(), 4, sub_id);
    return sqlite3_step(s.get()) == SQLITE_ROW ? column_int(s.get(), 0) : -1;
}

/// Objects in the block that holds @p position: the last block of a type may hold fewer.
int objectsInBlock(sqlite3* db, const Layout& layout, const std::string& type, int block) {
    auto s = prepare(db, "SELECT count(*) FROM result_objects WHERE run_key = ?1 AND "
                         "object_type = ?2 AND position >= ?3 AND position < ?4");
    sqlite3_bind_int64(s.get(), 1, layout.run_key);
    bind_text(s.get(), 2, type);
    bind_int(s.get(), 3, block * layout.block_objects);
    bind_int(s.get(), 4, (block + 1) * layout.block_objects);
    return sqlite3_step(s.get()) == SQLITE_ROW ? column_int(s.get(), 0) : 0;
}

bool hasBlocks(sqlite3* db, const Layout& layout, const std::string& type, int variable) {
    auto s = prepare(db, "SELECT 1 FROM result_blocks WHERE run_key = ?1 AND object_type = ?2 AND "
                         "variable_id = ?3 LIMIT 1");
    sqlite3_bind_int64(s.get(), 1, layout.run_key);
    bind_text(s.get(), 2, type);
    bind_int(s.get(), 3, variable);
    return sqlite3_step(s.get()) == SQLITE_ROW;
}

std::vector<double> stepsOf(sqlite3* db, const Layout& layout, int capacity) {
    auto s = prepare(db, "SELECT elapsed_time FROM result_steps WHERE run_key = ?1 ORDER BY step "
                         "LIMIT ?2");
    sqlite3_bind_int64(s.get(), 1, layout.run_key);
    bind_int(s.get(), 2, capacity);
    std::vector<double> times;
    while (sqlite3_step(s.get()) == SQLITE_ROW)
        times.push_back(column_double(s.get(), 0));
    return times;
}

/// The first object of a type, by ID, in a run stored as rows; empty when there is none.
std::string firstRowObject(sqlite3* db, const std::string& run, const std::string& type,
                           const std::string& after = {}) {
    auto s = prepare(db, "SELECT min(object_id) FROM result_timeseries WHERE simulation_id = ?1 "
                         "AND object_type = ?2 AND object_id > ?3");
    bind_text(s.get(), 1, run);
    bind_text(s.get(), 2, type);
    bind_text(s.get(), 3, after);
    return sqlite3_step(s.get()) == SQLITE_ROW && !column_is_null(s.get(), 0)
               ? column_text(s.get(), 0)
               : std::string();
}

/// The name of a variable; empty for one the catalog does not have.
std::string variableName(sqlite3* db, int variable) {
    auto s = prepare(db, "SELECT name FROM variables WHERE variable_id = ?1");
    bind_int(s.get(), 1, variable);
    return sqlite3_step(s.get()) == SQLITE_ROW ? column_text(s.get(), 0) : std::string();
}

/// A run's HDF5 results; null for a run that keeps its series in the project.
std::unique_ptr<RunResultsSource> resultsOf(sqlite3* db, const std::string& run) {
    const std::string path = resultsFileOf(db, run);
    if (path.empty())
        return nullptr;
#ifdef OPENSWMM_HAS_HDF5_MODEL
    return openRunResults(path);
#else
    throw GpkgError("the results of " + run + " are in " + path +
                    ", which this build cannot read: it has no HDF5");
#endif
}

int readRows(sqlite3* db, const std::string& run, const std::string& type,
             const std::string& object, int variable, double* times, double* values, int capacity) {
    auto s = prepare(db, "SELECT elapsed_time, value FROM result_timeseries "
                         "WHERE simulation_id = ? AND object_type = ? AND object_id = ? AND "
                         "variable_id = ? ORDER BY elapsed_time LIMIT ?");
    bind_text(s.get(), 1, run);
    bind_text(s.get(), 2, type);
    bind_text(s.get(), 3, object);
    bind_int(s.get(), 4, variable);
    bind_int(s.get(), 5, capacity);
    int n = 0;
    while (n < capacity && sqlite3_step(s.get()) == SQLITE_ROW) {
        times[n] = column_double(s.get(), 0);
        values[n] = column_double(s.get(), 1);
        ++n;
    }
    return n;
}

} // namespace

// ---------------------------------------------------------------------------
// Writing
// ---------------------------------------------------------------------------

ResultWriter::ResultWriter(sqlite3* db, const std::string& simulation_id, bool doubles)
    : db_(db), doubles_(doubles), written_at_(Clock::now()), wait_(kShortestWait) {
    deleteResults(db, simulation_id);
    auto run = prepare(db, "INSERT INTO result_runs (simulation_id, value_bytes, block_objects, "
                           "block_steps) VALUES (?1, ?2, ?3, ?4)");
    bind_text(run.get(), 1, simulation_id);
    bind_int(run.get(), 2, doubles ? 8 : 4);
    bind_int(run.get(), 3, kBlockObjects);
    bind_int(run.get(), 4, kBlockSteps);
    checked_model_step(db, run.get());
    run_key_ = sqlite3_last_insert_rowid(db);
    step_stmt_ = prepare(db, "INSERT INTO result_steps (run_key, step, elapsed_time) "
                             "VALUES (?1, ?2, ?3)");
    block_stmt_ = prepare(db, "INSERT OR REPLACE INTO result_blocks (run_key, object_type, "
                              "variable_id, block, step, data) VALUES (?1, ?2, ?3, ?4, ?5, ?6)");
}

void ResultWriter::objects(const std::string& type, const std::vector<std::string>& ids,
                           std::vector<std::size_t> indexes,
                           const std::vector<std::string>& sub_ids) {
    if (ids.empty())
        return;
    auto s = prepare(db_, "INSERT INTO result_objects (run_key, object_type, position, object_id, "
                          "sub_id) VALUES (?1, ?2, ?3, ?4, ?5)");
    for (std::size_t i = 0; i < ids.size(); ++i) {
        sqlite3_reset(s.get());
        sqlite3_bind_int64(s.get(), 1, run_key_);
        bind_text(s.get(), 2, type);
        bind_int(s.get(), 3, static_cast<int>(i));
        bind_text(s.get(), 4, ids[i]);
        bind_text(s.get(), 5, sub_ids.empty() ? std::string() : sub_ids[i]);
        checked_model_step(db_, s.get());
    }
    groups_[type].indexes = std::move(indexes);
}

bool ResultWriter::due() const {
    return times_.size() >= kBlockSteps ||
           (times_.size() > steps_kept_ && Clock::now() - written_at_ >= wait_);
}

template <typename Real>
void ResultWriter::writeBlocks(const std::string& type, const Group& group) {
    const std::size_t n = group.indexes.size(), steps = times_.size();
    std::vector<Real> data;
    for (const auto& [variable, kept] : group.variables) {
        for (std::size_t first = 0; first < n; first += kBlockObjects) {
            const std::size_t count = std::min<std::size_t>(kBlockObjects, n - first);
            data.resize(count * steps);
            for (std::size_t t = 0; t < steps; ++t) {
                const bool has = (t + 1) * n <= kept.size();
                const double* in = has ? kept.data() + t * n + first : nullptr;
                for (std::size_t i = 0; i < count; ++i)
                    data[i * steps + t] = static_cast<Real>(has ? in[i] : kNone);
            }
            sqlite3_stmt* s = block_stmt_.get();
            sqlite3_reset(s);
            sqlite3_bind_int64(s, 1, run_key_);
            bind_text(s, 2, type);
            bind_int(s, 3, variable);
            bind_int(s, 4, static_cast<int>(first / kBlockObjects));
            sqlite3_bind_int64(s, 5, static_cast<sqlite3_int64>(first_step_));
            sqlite3_bind_blob(s, 6, data.data(), static_cast<int>(data.size() * sizeof(Real)),
                              SQLITE_STATIC);
            checked_model_step(db_, s);
        }
    }
}

void ResultWriter::write() {
    if (times_.size() == steps_kept_)
        return;
    const auto start = Clock::now();
    for (std::size_t t = steps_kept_; t < times_.size(); ++t) {
        sqlite3_stmt* s = step_stmt_.get();
        sqlite3_reset(s);
        sqlite3_bind_int64(s, 1, run_key_);
        sqlite3_bind_int64(s, 2, static_cast<sqlite3_int64>(first_step_ + t));
        bind_double(s, 3, times_[t]);
        checked_model_step(db_, s);
    }
    for (const auto& [type, group] : groups_) {
        if (doubles_)
            writeBlocks<double>(type, group);
        else
            writeBlocks<float>(type, group);
    }
    steps_kept_ = times_.size();
    if (times_.size() >= kBlockSteps) {
        first_step_ += times_.size();
        steps_kept_ = 0;
        clearSteps();
    }
    written_at_ = Clock::now();
    wait_ = std::max(kShortestWait, kWaitPerWrite * (written_at_ - start));
}

void registerSeriesVariables(sqlite3* db, const ResultSeries& series) {
    auto existing = prepare(db, "SELECT category FROM variables WHERE name = ?1 AND "
                                "object_type = ?2");
    auto s = prepare(db, "INSERT INTO variables (name, object_type, category, units, units_us) "
                         "VALUES (?1, ?2, ?3, ?4, ?5) ON CONFLICT(name, object_type) DO UPDATE "
                         "SET units = excluded.units, units_us = excluded.units_us");
    for (const auto* tables : {&series.tables, &series.summary_tables})
        for (const auto& table : *tables)
            for (const auto& v : table.variables) {
                sqlite3_reset(existing.get());
                bind_text(existing.get(), 1, v.name);
                bind_text(existing.get(), 2, table.object_type);
                if (sqlite3_step(existing.get()) == SQLITE_ROW &&
                    column_text(existing.get(), 0) != v.category)
                    throw GpkgError("GeoPackage output: species '" + v.name +
                                    "' has the name of a [REPORT] SERIES variable of " +
                                    table.object_type + ". Rename the species.");
                sqlite3_reset(existing.get());
                sqlite3_reset(s.get());
                bind_text(s.get(), 1, v.name);
                bind_text(s.get(), 2, table.object_type);
                bind_text(s.get(), 3, v.category);
                bind_text(s.get(), 4, v.units);
                bind_text(s.get(), 5, v.units_us);
                checked_model_step(db, s.get());
            }
}

std::string resultsFileOf(sqlite3* db, const std::string& simulation_id) {
    // A file no engine with HDF5 results has written to lacks the columns.
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db,
                           "SELECT results_path FROM simulations WHERE simulation_id = ?1 AND "
                           "results_store = 'hdf5'",
                           -1, &raw, nullptr) != SQLITE_OK)
        return {};
    const StmtPtr s(raw);
    bind_text(s.get(), 1, simulation_id);
    if (sqlite3_step(s.get()) != SQLITE_ROW)
        return {};
    // A database in memory stands for a results file without a project (openResultsFile()).
    const std::string project = sqlite3_db_filename(db, "main");
    if (project.empty())
        return column_text(s.get(), 0);
    // The project may come from someone else, and prune deletes this file.
    const auto path = io::utf8_path(column_text(s.get(), 0));
    if (path.has_root_path() || std::distance(path.begin(), path.end()) != 2 ||
        path.parent_path().extension() != ".results" || path.extension() != ".h5")
        throw GpkgError("run " + simulation_id +
                        " names a results file outside its project's "
                        "results folder: " +
                        io::path_utf8(path));
    return io::path_utf8(io::utf8_path(project).parent_path() / path);
}

DbPtr openResultsFile(const std::string& path) {
#ifdef OPENSWMM_HAS_HDF5_MODEL
    const auto results = openRunResults(path);
    DbPtr db = open_database(":memory:");
    create_schema(db.get());
    populate_default_variables(db.get());
    const std::string run = results->attribute("run_id");
    auto s = prepare(db.get(), "INSERT INTO simulations (simulation_id, name, status, "
                               "engine_version, results_store, results_path, created_at) "
                               "VALUES (?1, ?1, ?2, ?3, 'hdf5', ?4, ?5)");
    bind_text(s.get(), 1, run);
    bind_text(s.get(), 2, results->attribute("status"));
    bind_text(s.get(), 3, results->attribute("engine_version"));
    bind_text(s.get(), 4, path);
    bind_text(s.get(), 5, results->attribute("created_at"));
    checked_model_step(db.get(), s.get());
    std::string flow;
    for (int code = 0; code <= 5; ++code)
        if (results->attribute("flow_units") == ucf::flowUnitsName(code))
            flow = std::to_string(code);
    s = prepare(db.get(), "INSERT INTO options (simulation_id, key, value) VALUES (?1, ?2, ?3)");
    for (const auto& [key, value] :
         {std::pair<const char*, std::string>{"START_DATE", results->attribute("start_date")},
          {"END_DATE", results->attribute("end_date")},
          {"REPORT_STEP", results->attribute("report_step")},
          {"FLOW_UNITS", flow}}) {
        if (value.empty())
            continue;
        sqlite3_reset(s.get());
        bind_text(s.get(), 1, run);
        bind_text(s.get(), 2, key);
        bind_text(s.get(), 3, value);
        checked_model_step(db.get(), s.get());
    }
    // The run's species and optional series are not in the default catalog.
    s = prepare(db.get(), "INSERT OR IGNORE INTO variables (name, object_type, category, units, "
                          "units_us) VALUES (?1, ?2, ?3, ?4, ?4)");
    for (const char* type : {"NODE", "LINK", "SUBCATCH", "SYSTEM", "RDII", "COVERAGE"})
        for (const auto& v : results->variables(type)) {
            sqlite3_reset(s.get());
            bind_text(s.get(), 1, v.name);
            bind_text(s.get(), 2, type);
            bind_text(s.get(), 3, v.category);
            bind_text(s.get(), 4, v.units);
            checked_model_step(db.get(), s.get());
        }
    return db;
#else
    throw GpkgError("this build cannot read " + path + ": it has no HDF5");
#endif
}

std::vector<std::string> runFilesOf(sqlite3* db, const std::string& simulation_id) {
    std::vector<std::string> files;
    if (const std::string file = resultsFileOf(db, simulation_id); !file.empty())
        for (const std::string& each : {file, surfaceFileFor(file)})
            if (std::error_code ec; std::filesystem::exists(io::utf8_path(each), ec))
                files.push_back(each);
    return files;
}

long long runFilesBytes(sqlite3* db, const std::string& simulation_id) {
    long long bytes = 0;
    for (const std::string& file : runFilesOf(db, simulation_id)) {
        std::error_code ec;
        if (const auto size = std::filesystem::file_size(io::utf8_path(file), ec); !ec)
            bytes += static_cast<long long>(size);
    }
    return bytes;
}

void deleteResults(sqlite3* db, const std::string& simulation_id) {
    // The other tables follow result_runs by their foreign keys.
    for (const char* table : {"result_runs", "result_timeseries"}) {
        auto s = prepare(db, std::string("DELETE FROM ") + table + " WHERE simulation_id = ?1");
        bind_text(s.get(), 1, simulation_id);
        checked_model_step(db, s.get());
    }
}

// ---------------------------------------------------------------------------
// Reading
// ---------------------------------------------------------------------------

std::vector<ResultObject> resultObjects(sqlite3* db, const std::string& run,
                                        const std::string& type) {
    if (const auto file = resultsOf(db, run)) {
        std::vector<ResultObject> held;
        for (const auto& [id, part] : file->objects(type))
            held.push_back({id, part});
        return held;
    }
    std::vector<ResultObject> out;
    if (const auto layout = layoutOf(db, run)) {
        auto s = prepare(db, "SELECT object_id, sub_id FROM result_objects WHERE run_key = ?1 AND "
                             "object_type = ?2 ORDER BY position");
        sqlite3_bind_int64(s.get(), 1, layout->run_key);
        bind_text(s.get(), 2, type);
        while (sqlite3_step(s.get()) == SQLITE_ROW)
            out.push_back({column_text(s.get(), 0), column_text(s.get(), 1)});
        return out;
    }
    for (std::string id = firstRowObject(db, run, type); !id.empty();
         id = firstRowObject(db, run, type, id))
        out.push_back({id, {}});
    return out;
}

std::vector<ResultVariable> resultVariables(sqlite3* db, const std::string& run,
                                            const std::string& type) {
    if (const auto file = resultsOf(db, run)) {
        std::set<std::string> names;
        for (const auto& v : file->variables(type))
            names.insert(v.name);
        auto all = prepare(db, "SELECT variable_id, name, category, units, units_us FROM "
                               "variables WHERE object_type = ?1 ORDER BY variable_id");
        bind_text(all.get(), 1, type);
        std::vector<ResultVariable> held;
        while (sqlite3_step(all.get()) == SQLITE_ROW)
            if (names.count(column_text(all.get(), 1)))
                held.push_back({column_int(all.get(), 0), column_text(all.get(), 1),
                                column_text(all.get(), 2), column_text(all.get(), 3),
                                column_text(all.get(), 4)});
        return held;
    }
    const auto layout = layoutOf(db, run);
    const std::string object = layout ? std::string() : firstRowObject(db, run, type);
    auto s = prepare(db, "SELECT variable_id, name, category, units, units_us FROM variables "
                         "WHERE object_type = ?1 ORDER BY variable_id");
    bind_text(s.get(), 1, type);
    std::vector<ResultVariable> out;
    while (sqlite3_step(s.get()) == SQLITE_ROW) {
        const int id = column_int(s.get(), 0);
        if (layout ? hasBlocks(db, *layout, type, id) : seriesLength(db, run, type, object, id) > 0)
            out.push_back({id, column_text(s.get(), 1), column_text(s.get(), 2),
                           column_text(s.get(), 3), column_text(s.get(), 4)});
    }
    return out;
}

std::vector<double> resultTimes(sqlite3* db, const std::string& run) {
    if (const auto file = resultsOf(db, run))
        return file->times();
    if (const auto layout = layoutOf(db, run))
        return stepsOf(db, *layout, -1);
    // Every series has the run's dates; the system has one whatever the model reports.
    auto s = prepare(db, "SELECT DISTINCT elapsed_time FROM result_timeseries WHERE simulation_id "
                         "= ?1 AND object_type = 'SYSTEM' AND object_id = 'system' ORDER BY 1");
    bind_text(s.get(), 1, run);
    std::vector<double> times;
    while (sqlite3_step(s.get()) == SQLITE_ROW)
        times.push_back(column_double(s.get(), 0));
    return times;
}

int seriesLength(sqlite3* db, const std::string& run, const std::string& type,
                 const std::string& object, int variable, const std::string& sub_id) {
    if (const auto file = resultsOf(db, run))
        return static_cast<int>(
            file->series(type, object, sub_id, variableName(db, variable)).size());
    if (const auto layout = layoutOf(db, run)) {
        if (positionOf(db, *layout, type, object, sub_id) < 0 ||
            !hasBlocks(db, *layout, type, variable))
            return 0;
        auto s = prepare(db, "SELECT count(*) FROM result_steps WHERE run_key = ?1");
        sqlite3_bind_int64(s.get(), 1, layout->run_key);
        return sqlite3_step(s.get()) == SQLITE_ROW ? column_int(s.get(), 0) : 0;
    }
    if (!sub_id.empty())
        return 0; // rows hold whole objects only
    auto s = prepare(db, "SELECT count(*) FROM result_timeseries WHERE simulation_id = ? AND "
                         "object_type = ? AND object_id = ? AND variable_id = ?");
    bind_text(s.get(), 1, run);
    bind_text(s.get(), 2, type);
    bind_text(s.get(), 3, object);
    bind_int(s.get(), 4, variable);
    return sqlite3_step(s.get()) == SQLITE_ROW ? column_int(s.get(), 0) : 0;
}

int readSeries(sqlite3* db, const std::string& run, const std::string& type,
               const std::string& object, int variable, double* times, double* values, int capacity,
               const std::string& sub_id) {
    if (const auto file = resultsOf(db, run)) {
        const auto series = file->series(type, object, sub_id, variableName(db, variable));
        const auto n = std::min<std::size_t>(series.size(), static_cast<std::size_t>(capacity));
        std::copy_n(file->times().begin(), n, times);
        std::copy_n(series.begin(), n, values);
        return static_cast<int>(n);
    }
    const auto layout = layoutOf(db, run);
    if (!layout)
        return sub_id.empty() ? readRows(db, run, type, object, variable, times, values, capacity)
                              : 0;
    const int position = positionOf(db, *layout, type, object, sub_id);
    if (position < 0 || !hasBlocks(db, *layout, type, variable))
        return 0;
    // The dates first: a run being written has blocks for every date it lists.
    const auto dates = stepsOf(db, *layout, capacity);
    const int n = static_cast<int>(dates.size());
    std::copy(dates.begin(), dates.end(), times);
    std::fill(values, values + n, kNone);
    const int block = position / layout->block_objects;
    const int count = objectsInBlock(db, *layout, type, block);
    auto s = prepare(db, "SELECT step, data FROM result_blocks WHERE run_key = ?1 AND object_type "
                         "= ?2 AND variable_id = ?3 AND block = ?4 AND step < ?5 ORDER BY step");
    sqlite3_bind_int64(s.get(), 1, layout->run_key);
    bind_text(s.get(), 2, type);
    bind_int(s.get(), 3, variable);
    bind_int(s.get(), 4, block);
    bind_int(s.get(), 5, n);
    while (sqlite3_step(s.get()) == SQLITE_ROW) {
        const int first = column_int(s.get(), 0);
        const void* data = sqlite3_column_blob(s.get(), 1);
        const int steps = sqlite3_column_bytes(s.get(), 1) / (count * layout->value_bytes);
        const std::size_t row = static_cast<std::size_t>(position % layout->block_objects) * steps;
        for (int t = 0; t < steps && first + t < n; ++t)
            values[first + t] = valueAt(data, *layout, row + t);
    }
    return n;
}

std::vector<double> readStep(sqlite3* db, const std::string& run, const std::string& type,
                             int variable, int step) {
    if (const auto file = resultsOf(db, run))
        return file->step(type, variableName(db, variable), step);
    std::vector<double> out;
    if (step < 0)
        return out;
    const auto layout = layoutOf(db, run);
    if (!layout) {
        const auto times = resultTimes(db, run);
        if (static_cast<std::size_t>(step) >= times.size())
            return out;
        auto s = prepare(db, "SELECT value FROM result_timeseries WHERE simulation_id = ?1 AND "
                             "object_type = ?2 AND object_id = ?3 AND variable_id = ?4 AND "
                             "elapsed_time = ?5");
        bind_text(s.get(), 1, run);
        bind_text(s.get(), 2, type);
        bind_int(s.get(), 4, variable);
        bind_double(s.get(), 5, times[static_cast<std::size_t>(step)]);
        bool any = false;
        for (const auto& object : resultObjects(db, run, type)) {
            sqlite3_reset(s.get());
            bind_text(s.get(), 3, object.id);
            const bool found = sqlite3_step(s.get()) == SQLITE_ROW;
            any |= found;
            out.push_back(found ? column_double(s.get(), 0) : kNone);
        }
        return any ? out : std::vector<double>();
    }
    auto objects = prepare(db, "SELECT count(*) FROM result_objects WHERE run_key = ?1 AND "
                               "object_type = ?2");
    sqlite3_bind_int64(objects.get(), 1, layout->run_key);
    bind_text(objects.get(), 2, type);
    const int n = sqlite3_step(objects.get()) == SQLITE_ROW ? column_int(objects.get(), 0) : 0;
    const int first = step - step % layout->block_steps;
    auto s = prepare(db, "SELECT data FROM result_blocks WHERE run_key = ?1 AND object_type = ?2 "
                         "AND variable_id = ?3 AND block = ?4 AND step = ?5");
    sqlite3_bind_int64(s.get(), 1, layout->run_key);
    bind_text(s.get(), 2, type);
    bind_int(s.get(), 3, variable);
    bind_int(s.get(), 5, first);
    for (int from = 0; from < n; from += layout->block_objects) {
        const int count = std::min(layout->block_objects, n - from);
        sqlite3_reset(s.get());
        bind_int(s.get(), 4, from / layout->block_objects);
        if (sqlite3_step(s.get()) != SQLITE_ROW)
            return {};
        const void* data = sqlite3_column_blob(s.get(), 0);
        const int steps = sqlite3_column_bytes(s.get(), 0) / (count * layout->value_bytes);
        if (step - first >= steps)
            return {};
        for (int i = 0; i < count; ++i)
            out.push_back(
                valueAt(data, *layout, static_cast<std::size_t>(i) * steps + (step - first)));
    }
    return out;
}

} // namespace openswmm::gpkg

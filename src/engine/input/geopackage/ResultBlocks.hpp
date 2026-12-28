/**
 * @file      ResultBlocks.hpp
 * @brief     A run's time series in a GeoPackage: written as blocks, read as blocks or rows.
 *
 * @details A run's results are four tables (GeoPackageSchema.cpp, Part B): result_runs gives the
 *          run a short key, result_objects the reported objects in order, result_steps the report
 *          dates, and result_blocks the values: one variable of up to kBlockObjects objects over
 *          up to kBlockSteps steps, object by object, as little-endian IEEE floats. A run of an
 *          engine before schema 1.4.0 has rows in result_timeseries instead; the readers take
 *          both.
 *
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_RESULT_BLOCKS_HPP
#define OPENSWMM_GEOPACKAGE_RESULT_BLOCKS_HPP

#include "GpkgUtils.hpp"
#include "core/RunResultsBuffer.hpp"

#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

namespace openswmm {
struct ResultSeries;
}

namespace openswmm::gpkg {

/**
 * @brief Writes one run's time series.
 *
 * Steps collect in memory and are written a block at a time. Until a block is full it is written
 * as far as it goes and replaced later, so a live reader and a stopped run have the newest steps:
 * due() spaces those writes by their own cost. The caller owns the transaction and the connection.
 */
class ResultWriter final : public RunResultsBuffer {
public:
    /// Start the run's results afresh: anything stored under the ID before is deleted.
    ResultWriter(sqlite3* db, const std::string& simulation_id, bool doubles);

    void objects(const std::string& type, const std::vector<std::string>& ids,
                 std::vector<std::size_t> indexes,
                 const std::vector<std::string>& sub_ids = {}) override;

    /// True when a block is full, or the newest steps have waited long enough.
    bool due() const override;

    /// Write the steps collected since the last full block.
    void write() override;

    void finish() override { write(); }

private:
    template <typename Real> void writeBlocks(const std::string& type, const Group& group);

    sqlite3* db_;
    sqlite3_int64 run_key_ = 0;
    bool doubles_;
    std::size_t first_step_ = 0; ///< The step the block in memory starts at.
    std::size_t steps_kept_ = 0; ///< Of the steps in memory, those written already.
    std::chrono::steady_clock::time_point written_at_;
    std::chrono::steady_clock::duration wait_;
    StmtPtr step_stmt_;
    StmtPtr block_stmt_;
};

/// Add the variables of the run's optional series and their summaries to the catalog.
/// @throws GpkgError when a species already has one of the names.
void registerSeriesVariables(sqlite3* db, const ResultSeries& series);

/// The HDF5 file that holds a run's time series; empty for a run that keeps them in the project.
/// @throws GpkgError for a stored path that is not one resultsPathFor() gives.
std::string resultsFileOf(sqlite3* db, const std::string& simulation_id);

/// Open a results file that belongs to no project as a database in memory that holds its one run,
/// so every result reader takes it.
/// @throws std::runtime_error for a file that is not a run's results.
DbPtr openResultsFile(const std::string& path);

/// The files a run has beside its project: its HDF5 results and its 2D results, those that exist.
std::vector<std::string> runFilesOf(sqlite3* db, const std::string& simulation_id);

/// The size of those files.
long long runFilesBytes(sqlite3* db, const std::string& simulation_id);

/// Delete a run's time series from the project, in either form.
void deleteResults(sqlite3* db, const std::string& simulation_id);

/// One object a run reports.
struct ResultObject {
    std::string id;
    std::string sub_id; ///< Empty for an object without parts.
};

/// One variable a run reports for an object type.
struct ResultVariable {
    int id = 0;
    std::string name;
    std::string category;
    std::string units;    ///< For an SI run.
    std::string units_us; ///< For a US run.
};

/// The objects of a type a run reports: in the model's order, or by ID for a run stored as rows.
std::vector<ResultObject> resultObjects(sqlite3* db, const std::string& run,
                                        const std::string& type);

/// The variables a run reports for an object type.
std::vector<ResultVariable> resultVariables(sqlite3* db, const std::string& run,
                                            const std::string& type);

/// A run's report dates, in days since 12/30/1899.
std::vector<double> resultTimes(sqlite3* db, const std::string& run);

/// Steps of one series; 0 when the run has no such series. @p sub_id names a part of the object.
int seriesLength(sqlite3* db, const std::string& run, const std::string& type,
                 const std::string& object, int variable, const std::string& sub_id = {});

/// Read a series into @p times and @p values, at most @p capacity steps. @return Steps read.
int readSeries(sqlite3* db, const std::string& run, const std::string& type,
               const std::string& object, int variable, double* times, double* values, int capacity,
               const std::string& sub_id = {});

/// One variable of every object of a type at one step, in resultObjects() order; a value the run
/// does not hold is NaN. Empty when the run has no such variable or step.
std::vector<double> readStep(sqlite3* db, const std::string& run, const std::string& type,
                             int variable, int step);

} // namespace openswmm::gpkg

#endif // OPENSWMM_GEOPACKAGE_RESULT_BLOCKS_HPP

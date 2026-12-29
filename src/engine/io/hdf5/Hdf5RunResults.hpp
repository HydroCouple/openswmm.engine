// SPDX-License-Identifier: Apache-2.0
/**
 * @file      Hdf5RunResults.hpp
 * @brief     One run's time series in an HDF5 file of its own.
 *
 * @details   /time holds the report dates. Each object type has a group (/nodes, /links,
 *            /subcatchments, /system, /rdii, /coverages) with its object names in `names`, the
 *            part of each in `parts` for a type stored in parts, and a [step, object] dataset for
 *            each variable. The file is the oldest HDF5 format and gets whole chunks only, so a
 *            stopped run leaves a file that opens with every step written before it stopped: at
 *            most kBlockSteps - 1 steps are lost. No one can read it while the run writes.
 *
 * @ingroup   engine_hdf5
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_HDF5_RUN_RESULTS_HPP
#define OPENSWMM_HDF5_RUN_RESULTS_HPP

#include "Hdf5Util.hpp"
#include "core/RunResultsFile.hpp"

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace openswmm::h5io {

inline constexpr const char* kResultsFormat = "openswmm-results-hdf5";
inline constexpr const char* kResultsVersion = "1.0";

/// Writes a run's results. Every call throws std::runtime_error when the file cannot be written.
class RunResultsWriter final : public RunResultsBuffer {
public:
    /// Create the file, replacing one of that name, with @p attributes on its root.
    RunResultsWriter(const std::string& path,
                     const std::vector<std::pair<std::string, std::string>>& attributes,
                     RunVariables variables, bool doubles);
    ~RunResultsWriter() override;

    void objects(const std::string& type, const std::vector<std::string>& ids,
                 std::vector<std::size_t> indexes,
                 const std::vector<std::string>& sub_ids) override;

    /// True when a block is full.
    bool due() const override;

    /// Write the block in memory if it is full.
    void write() override;

    /// Write the last steps, mark the run completed and close the file.
    void finish() override;

private:
    void writeSteps();
    void append(hid_t dataset, const std::vector<double>& kept, std::size_t objects);

    std::string path_;
    bool doubles_;
    Handle file_;
    Handle time_;
    std::map<std::string, Handle> type_groups_;
    RunVariables described_;
    std::map<std::pair<std::string, int>, Handle> datasets_;
    std::size_t first_step_ = 0; ///< The step the block in memory starts at.
};

/// Reads a run's results. Every call throws std::runtime_error when the file cannot be read.
class RunResultsReader final : public RunResultsSource {
public:
    explicit RunResultsReader(const std::string& path);
    ~RunResultsReader() override;

    std::string attribute(const std::string& name) const override;

    const std::vector<std::pair<std::string, std::string>>&
    objects(const std::string& type) override;

    std::vector<RunVariable> variables(const std::string& type) const override;

    const std::vector<double>& times() const override { return times_; }

    std::vector<double> series(const std::string& type, const std::string& object,
                               const std::string& sub_id, const std::string& variable) override;

    std::vector<double> step(const std::string& type, const std::string& variable,
                             int step) override;

private:
    /// The values of @p steps steps and @p objects objects from (step, object) on.
    std::vector<double> read(const std::string& type, const std::string& variable, std::size_t step,
                             std::size_t object, std::size_t steps, std::size_t objects);

    std::string path_;
    Handle file_;
    std::vector<double> times_;
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> objects_;
};

} // namespace openswmm::h5io

#endif // OPENSWMM_HDF5_RUN_RESULTS_HPP

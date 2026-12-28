// SPDX-License-Identifier: Apache-2.0
/**
 * @file      RunResultsBuffer.hpp
 * @brief     Collects a run's report steps for a store that writes them in blocks.
 *
 * The GeoPackage (gpkg::ResultWriter) and the HDF5 results file (h5io::RunResultsWriter) both
 * build on it, so a caller fills either in the same way.
 *
 * @ingroup   engine_core
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_RUN_RESULTS_BUFFER_HPP
#define OPENSWMM_ENGINE_RUN_RESULTS_BUFFER_HPP

#include <algorithm>
#include <cstddef>
#include <limits>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace openswmm {

inline constexpr int kBlockObjects = 128;
inline constexpr int kBlockSteps = 64;

class RunResultsBuffer {
public:
    virtual ~RunResultsBuffer() = default;

    /// Declare the objects of one type: their IDs and the index of each in the arrays put() gets.
    /// @p sub_ids names the part each row holds, for a type stored in parts; empty otherwise.
    virtual void objects(const std::string& type, const std::vector<std::string>& ids,
                         std::vector<std::size_t> indexes,
                         const std::vector<std::string>& sub_ids) = 0;

    /// Begin a report step. @p time is the report date in days since 12/30/1899.
    void beginStep(double time) { times_.push_back(time); }

    /// One variable of the current step: the declared object i is values[index * stride + offset].
    /// An array too short for the objects, or a variable below 0, is not stored.
    void put(const std::string& type, int variable, const std::vector<double>& values,
             std::size_t stride = 1, std::size_t offset = 0) {
        const auto group = groups_.find(type);
        if (variable < 0 || group == groups_.end())
            return;
        const auto& indexes = group->second.indexes;
        // The indexes rise, so the last is the largest.
        if (indexes.back() * stride + offset >= values.size())
            return;
        const std::size_t n = indexes.size();
        double* out = rowsFor(group->second, variable);
        const std::size_t* index = indexes.data();
        const double* in = values.data() + offset;
        for (std::size_t i = 0; i < n; ++i)
            out[i] = in[index[i] * stride];
    }

    /// As put(), with a value for each declared object in turn: values[i * stride + offset].
    /// @p rows gives the declared object of each value when the values are of some of them only;
    /// the others keep no value (NaN).
    void putRows(const std::string& type, int variable, const std::vector<double>& values,
                 std::size_t stride, std::size_t offset,
                 const std::vector<std::size_t>& rows = {}) {
        const auto group = groups_.find(type);
        if (variable < 0 || group == groups_.end())
            return;
        if (!rows.empty()) {
            if ((rows.size() - 1) * stride + offset >= values.size())
                return;
            double* some = rowsFor(group->second, variable);
            std::fill_n(some, group->second.indexes.size(), kNone);
            for (std::size_t i = 0; i < rows.size(); ++i)
                some[rows[i]] = values[i * stride + offset];
            return;
        }
        const std::size_t n = group->second.indexes.size();
        if ((n - 1) * stride + offset >= values.size())
            return;
        double* out = rowsFor(group->second, variable);
        const double* in = values.data() + offset;
        for (std::size_t i = 0; i < n; ++i)
            out[i] = in[i * stride];
    }

    /// True when write() has something worth writing.
    virtual bool due() const = 0;

    /// Write the steps collected, as far as the store takes them now.
    virtual void write() = 0;

    /// Write what is left and close the results of a completed run.
    virtual void finish() = 0;

protected:
    struct Group {
        std::vector<std::size_t> indexes;
        std::map<int, std::vector<double>> variables; ///< Steps in order, each every object.
    };

    static constexpr double kNone = std::numeric_limits<double>::quiet_NaN();

    /// Forget the steps in memory.
    void clearSteps() {
        times_.clear();
        for (auto& [type, group] : groups_)
            for (auto& [variable, kept] : group.variables)
                kept.clear();
    }

    std::map<std::string, Group> groups_;
    std::vector<double> times_; ///< Report dates of the steps in memory.

private:
    /// Room for one variable of the current step.
    double* rowsFor(Group& group, int variable) {
        const std::size_t n = group.indexes.size(), before = (times_.size() - 1) * n;
        auto& kept = group.variables[variable];
        // Steps that did not have the variable hold no value.
        kept.resize(before, kNone);
        kept.resize(before + n);
        return kept.data() + before;
    }
};

} // namespace openswmm

#endif // OPENSWMM_ENGINE_RUN_RESULTS_BUFFER_HPP

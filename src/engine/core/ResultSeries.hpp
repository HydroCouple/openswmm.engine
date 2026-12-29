// SPDX-License-Identifier: Apache-2.0
/**
 * @file      ResultSeries.hpp
 * @brief     The optional time series a run writes when [REPORT] SERIES asks for them.
 *
 * One list describes them for every writer and reader: tables of objects by variables, whose
 * values follow each other in SimulationSnapshot::series. A run that asks for none has no table.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_RESULT_SERIES_HPP
#define OPENSWMM_ENGINE_RESULT_SERIES_HPP

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace openswmm {

/// The families [REPORT] SERIES names. RDII, INFLOWS, NODEBALANCE and STORAGE select nodes,
/// SETTINGS, REGIME and LINKLOSSES links, LANDUSES, LID and SURFACE subcatchments, and INLETS the
/// conduits or nodes that hold an inlet.
inline constexpr std::string_view kSeriesFamilies[] = {
    "RDII",   "LANDUSES",   "INFLOWS", "NODEBALANCE", "STORAGE", "SETTINGS",
    "REGIME", "LINKLOSSES", "LID",     "INLETS",      "SURFACE"};

/// @param name Family name in upper case.
inline bool isSeriesFamily(std::string_view name) {
    for (const auto family : kSeriesFamilies)
        if (name == family)
            return true;
    return false;
}

/// One variable of a table. FLOW_UNITS stands for the model's flow units.
struct SeriesVariable {
    std::string name;
    std::string category;
    std::string units;    ///< Of an SI run.
    std::string units_us; ///< Of a US run.
};

/// Objects of one type, each with every variable: value (i, v) is
/// SimulationSnapshot::series[first + i * variables.size() + v].
struct SeriesTable {
    std::string object_type;
    std::vector<std::string> ids;
    std::vector<std::string> sub_ids; ///< The part of each object; empty for whole objects.
    std::vector<SeriesVariable> variables;
    std::size_t first = 0;

    /// Of the families that read their values from the engine's arrays: the family, and the place
    /// of each object in those arrays. Empty for RDII and LANDUSES. Such a table of whole objects
    /// holds some of the reported ones, in the model's order.
    std::string family;
    std::vector<int> rows;

    std::size_t size() const { return ids.size() * variables.size(); }
};

/// One total or peak of the run, known when it ends.
struct SeriesSummary {
    std::string object_type, id, sub_id, variable;
    double value = 0.0;
};

/// What the run keeps for its optional series. The engine sizes it at the start.
struct ResultSeries {
    std::vector<SeriesTable> tables;
    std::size_t size = 0; ///< Values per report step.

    std::vector<SeriesTable> summary_tables; ///< Object types and variables only.
    std::vector<SeriesSummary> summaries;

    // RDII family. Volumes are ft3 and peaks cfs.
    std::vector<int> rdii_nodes; ///< Node of each row of the NODE table.
    std::vector<double> rdii_volume, rdii_peak;
    std::vector<double> rdii_part_volume, rdii_part_peak; ///< Rows of the RDII table.

    // LANDUSES family.
    struct Coverage {
        int subcatch, landuse;
    };
    std::vector<int> landuse_subcatches; ///< Subcatchment of each row of the SUBCATCH table.
    std::vector<Coverage> coverages;     ///< Rows of the COVERAGE table.
    std::vector<double> mcf;             ///< [p] concentration mass to user mass.
    /// Washoff of the latest runoff step, concentration mass per second: from each land use
    /// [(sc * landuses + lu) * pollutants + p], and what came with rain and run-on
    /// [sc * pollutants + p]. Empty when the family is off.
    std::vector<double> washoff, ponded;
    std::vector<double> washoff_total; ///< As washoff, user mass over the run.

    // INFLOWS family: the kInflowParts parts of each row's lateral inflow, cfs, after this routing
    // step and the one before it.
    static constexpr std::size_t kInflowParts = 7;
    std::vector<int> inflow_nodes; ///< Node of each row.
    std::vector<double> inflows, old_inflows;

    // Lengths of the latest routed step and runoff step, s: storage and LID losses are held as
    // amounts of one step.
    double routing_step = 0.0, runoff_step = 0.0;

    /// Append a table and place its values after those of the tables before it.
    void add(SeriesTable table) {
        table.first = size;
        size += table.size();
        tables.push_back(std::move(table));
    }
};

} // namespace openswmm

#endif // OPENSWMM_ENGINE_RESULT_SERIES_HPP

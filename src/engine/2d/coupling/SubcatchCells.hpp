// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      SubcatchCells.hpp
 * @brief     Subcatchments that deliver their runoff straight to 2D mesh cells.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#pragma once
#include "../data/MeshData.hpp"
#include "../data/SurfaceTransportState.hpp"
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace openswmm {
struct SimulationContext;
}

namespace openswmm::twoD {

/// The cells around the mesh hole that holds one outline, as an AUTO row resolves them.
struct HoleCells {
    static constexpr int kNoHole = -1;         ///< The outline lies in no hole
    static constexpr int kNoOutline = -2;      ///< The outline has no interior point
    int hole = kNoHole;                        ///< Hole number; equal for outlines in one hole
    double perimeter = 0.0;                    ///< Length of cell edges on the hole
    std::vector<std::pair<int, double>> cells; ///< Cell and share of the runoff, ascending cells
};

/**
 * @brief The [2D_SUBCATCHMENT_CELL_MAP] subcatchments: runoff that lands on mesh cells instead
 * of an outlet node.
 *
 * @details Built for roofs: buildings are holes cut out of the mesh and each roof is a
 * subcatchment whose runoff spills onto the cells around its hole, with no outfall, junction or
 * conduit per roof. The map is cell-major: each receiving cell lists the subcatchments that
 * feed it and their weights, so a loop over cells writes each cell once, in any thread order.
 *
 * Each routing step, accumulate() adds the subcatchments' runoff, interpolated with the same
 * weight the 1D gives node inflow (SimulationContext::runoff_interp_f), to a pending volume per
 * receiving cell. Each 2D batch, inject() turns the pending volume into a rate held on the
 * cells' coupling source over the batch, which every surface backend integrates; the batch's
 * delivered volume is what the 2D ledger books as 1D -> 2D inflow. With enableWashoff(), the
 * subcatchments' pollutant washoff follows the same path as a mass rate on the cells' species
 * coupling source.
 */
class SubcatchCells {
public:
    /**
     * @brief Check the authored rows against the model when it opens, and resolve them.
     * @param[in,out] ctx Model with its subcatchments, outlets, LID and groundwater rows read.
     * @param[in,out] mesh Mesh holding the rows; each row's subcatch and cell indices are set.
     * @return Error messages, empty when the rows are usable. A subcatchment with outlet `*`
     * must be mapped, and a mapped subcatchment must have outlet `*`, no LID units and no
     * groundwater without its own node; the model may not have reaction species surface
     * washoff, WATER_AGE or HEAT_TRANSPORT (this release).
     */
    static std::vector<std::string> validate(SimulationContext& ctx, MeshData& mesh);

    /**
     * @brief Build the cell-major delivery map from the resolved rows.
     * @param[in] ctx Model with subcatchment polygons (AUTO rows).
     * @param[in] mesh Mesh with its topology and geometry built, in SI metres.
     * @param[in] xy_to_mesh Metres per model coordinate unit (polygons are in model units).
     * @return Empty on success, else an error naming the first subcatchment that failed.
     * @details AUTO rows find the mesh hole holding an interior point of the subcatchment's
     * first polygon ring; the cells along the hole's edges share the runoff by edge length.
     */
    std::string build(const SimulationContext& ctx, const MeshData& mesh, double xy_to_mesh);

    /**
     * @brief Resolve outlines as build() resolves AUTO rows, without a model.
     * @param[in] mesh Mesh with its topology and geometry built.
     * @param[in] xs,ys Each outline's coordinates, in the mesh's units; equal counts.
     * @return One entry per outline.
     */
    static std::vector<HoleCells> around(const MeshData& mesh,
                                         std::span<const std::span<const double>> xs,
                                         std::span<const std::span<const double>> ys);

    /// True when at least one subcatchment delivers to cells.
    bool active() const noexcept { return !cells_.empty(); }
    /// True when subcatchment `s` delivers to cells (valid after build).
    bool mapped(int s) const noexcept {
        return s >= 0 && static_cast<std::size_t>(s) < mapped_.size() &&
               mapped_[static_cast<std::size_t>(s)] != 0;
    }
    /// Per subcatchment, nonzero when it delivers to cells (valid after build).
    const std::vector<uint8_t>& mappedMask() const noexcept { return mapped_; }

    /**
     * @brief Carry the subcatchments' pollutant washoff to the receiving cells too.
     * @param[in] n_pollut Pollutants, the first rows of the mesh's transport state.
     * @details Call after build(). accumulate() then gathers each pollutant's washoff load beside
     * the runoff and injectMass() hands it to the cells.
     */
    void enableWashoff(int n_pollut);

    /**
     * @brief Add this routing step's runoff, and washoff when enabled, to the receiving cells'
     * pending volume and mass.
     * @param[in] ctx Context after the routing step's runoff interpolation.
     * @param[in] routing_dt Routing step, s.
     * @param[in] ft3_to_m3 Volume factor from 1D ft3 to 2D m3.
     * @param[in] threads Threads for the cell loop; each cell's sum is serial, so the result
     * does not depend on it.
     */
    void accumulate(const SimulationContext& ctx, double routing_dt, double ft3_to_m3, int threads);

    /**
     * @brief Hold the pending volume on the cells' coupling source as a rate over one batch.
     * @param[in,out] coupling_flux Per-cell coupling rate, m/s, + into 2D.
     * @param[in] mesh Mesh supplying cell areas.
     * @param[in] span Batch duration, s; must be positive.
     * @return Volume handed to the surface, m3. The pending volume is cleared.
     */
    double inject(std::vector<double>& coupling_flux, const MeshData& mesh, double span);

    /**
     * @brief Hold the pending washoff on the cells' species coupling source over one batch.
     * @param[in,out] tr Mesh transport state. The receiving cells' pollutant rows of
     * coupling_src are replaced, which clears last batch's rates (nothing else writes them).
     * @param[in] mesh Mesh supplying cell areas.
     * @param[in] span Batch duration, s; must be positive.
     * @details The surface adds coupling_src x area x dt while the cell's coupling inflow is
     * positive, as it is over a batch that carries washoff, and books it as coupling inflow in
     * the species ledger. The pending mass is cleared. Does nothing without enableWashoff().
     */
    void injectMass(SurfaceTransportState& tr, const MeshData& mesh, double span);

    /// Zero the receiving cells' coupling rate (the base is zero when no forcing is set).
    void clearRates(std::vector<double>& coupling_flux) const noexcept;

    /// Pending volume per receiving cell, m3, for checkpoints.
    std::vector<double>& pending() noexcept { return pending_; }
    const std::vector<double>& pending() const noexcept { return pending_; }

    /// Receiving cells, in ascending order.
    const std::vector<int>& cells() const noexcept { return cells_; }
    /// Row pointers into subcatchments()/weights() for each receiving cell.
    const std::vector<int>& offsets() const noexcept { return ptr_; }
    /// Subcatchment of each map entry.
    const std::vector<int>& subcatchments() const noexcept { return sub_; }
    /// Share of the subcatchment's runoff that goes to the entry's cell.
    const std::vector<double>& weights() const noexcept { return weight_; }

private:
    std::vector<int> cells_, ptr_, sub_;
    std::vector<double> weight_, pending_;
    std::vector<uint8_t> mapped_;
    int n_pollut_ = 0;
    std::vector<double> pending_mass_; ///< [k * n_pollut_ + p], concentration * m3
};

} // namespace openswmm::twoD

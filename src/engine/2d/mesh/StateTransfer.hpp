// SPDX-License-Identifier: Apache-2.0
#ifndef OPENSWMM_ENGINE_2D_MESH_STATE_TRANSFER_HPP
#define OPENSWMM_ENGINE_2D_MESH_STATE_TRANSFER_HPP
/**
 * @file StateTransfer.hpp
 * @brief Move the surface state from one run mesh to the next after an adapt (plan
 * 2D_AMR_COARSENING_REFRAME_PLAN_2026-12-19 §4.3; parent plan §2.4).
 *
 * Old and new run cells are grouped by forest node: a node that has cells in both meshes
 * (unchanged, or changed only in its green split) is a group of its own; a family that was
 * joined groups the children's old cells with the parent's new cell(s); a leaf that was split
 * groups its old cell(s) with the children's new cells. Within a group water is conserved
 * exactly: one new cell takes the summed volume and its free surface from its own closure;
 * several new cells share the summed volume at one free surface η* with Σ V_c(η*) equal to the
 * old total through each cell's own closure (all dry stays all dry). A new cell that is an old
 * cell (same vertices) is copied bit for bit. Momentum follows the parent plan: cell discharge
 * at the group's momentum-weighted velocity, face discharge inherited along old faces, taken
 * as the length-weighted mean on union faces and projected from the group velocity on faces
 * that did not exist. The transported species are mass (A5′): within a group each species'
 * total goes to the new cells by their share of the group's water, by area when the group is
 * dry, so the total is exact and a uniform concentration stays uniform.
 */
#include <span>
#include <vector>

#include "../data/SolverOptions2D.hpp"
#include "../data/SurfaceStateData.hpp"
#include "RunMesh.hpp"

namespace openswmm::twoD {

/// The CPU marcher's prognostic momentum, exchanged by value. An empty vector is not transferred.
struct MomentumFields {
    /// Outward unit discharge per edge slot [n_cells * kMaxCellVerts] (m²/s); the two slots of
    /// an interior face hold opposite values.
    std::vector<double> q_out;
    std::vector<double> qcx, qcy; ///< Cell unit discharge (h·u, h·v) per cell (m²/s)
};

/// What one transfer did, for the run statistics and the gate tests.
struct TransferReport {
    int cells_copied = 0;       ///< New cells that are an old cell, copied bit for bit
    int groups_joined = 0;      ///< Several old cells into one new cell
    int groups_split = 0;       ///< One old cell into several new cells (η* solve)
    int groups_mixed = 0;       ///< Several old and several new cells (η* solve)
    double max_eta_shift = 0.0; ///< Max |η_new − η_old| over the wet old cells of changed groups
    double volume_before = 0.0; ///< Σ V over the old mesh (m³)
    double volume_after = 0.0;  ///< Σ V over the new mesh (m³)
};

/**
 * @brief Transfer the run state from `from` to `to`.
 * @param[in] forest The forest both run meshes were built from, in its CURRENT (new) state.
 * @param[in] from, s_from, m_from The old run mesh, its state and momentum.
 * @param[in] to The new run mesh.
 * @param[out] s_to Resized to the new mesh and filled; its pointers (boundary, node coupling,
 * ...) are left null for the owner to set. Statistics arrays start fresh (under AMR the
 * published view keeps them). The transport carries over whole (row layout, ledgers, source
 * concentrations, boundary rows with their slots unchanged); its cell arrays are rebuilt on
 * the new cells: the species mass by the water's share (by area in a dry group), the runoff
 * volume by area, the coupling species rate copied on the cells that are unchanged and zero
 * elsewhere (only pinned cells, which never change, carry it).
 * @param[out] m_to Momentum on the new mesh; a field is filled only where `m_from` has it.
 * @param[in] opts Closure options (cell closure, VFR regularization, dry depth).
 * @throws std::invalid_argument when the sizes of `s_from`, its transport or `m_from` do not
 * match `from`.
 */
TransferReport transferRunState(const RefinementForest& forest, const RunMesh& from,
                                const SurfaceStateData& s_from, const MomentumFields& m_from,
                                const RunMesh& to, SurfaceStateData& s_to, MomentumFields& m_to,
                                const SolverOptions2D& opts);

/**
 * @brief transferRunState() given the cell maps between `from` and `to` (a RunMeshDelta's, or
 * runCellMaps()), so the unchanged cells are copied in runs straight from the maps and only the
 * changed cells are grouped by forest node. The form without the maps computes them first.
 * @param[in] forest, from, s_from, m_from, to, opts As in the form without the maps.
 * @param[out] s_to, m_to As in the form without the maps.
 * @param[in] old_of_new Per cell of `to`: its cell in `from`, -1 when added.
 * @param[in] new_of_old Per cell of `from`: its cell in `to`, -1 when removed.
 * @throws std::invalid_argument as the form without the maps, or when a map does not fit.
 */
TransferReport transferRunState(const RefinementForest& forest, const RunMesh& from,
                                const SurfaceStateData& s_from, const MomentumFields& m_from,
                                const RunMesh& to, SurfaceStateData& s_to, MomentumFields& m_to,
                                const SolverOptions2D& opts, std::span<const int> old_of_new,
                                std::span<const int> new_of_old);

/**
 * @brief Copy into `dst` exactly the per-cell and per-vertex fields transferRunState() fills,
 * and the transport it carries, leaving everything else of `dst` (statistics, ledgers,
 * pointers, scalars) as it is. The publication of a run state onto the authored mesh uses it so
 * the authored statistics keep accumulating.
 * @param[in,out] dst Receives the transferred fields; its other members are untouched.
 * @param[in] src The state to copy from.
 */
void assignTransferredFields(SurfaceStateData& dst, const SurfaceStateData& src);

/**
 * @brief The free surface η* at which the cells `cells` of `mesh` hold `volume` together,
 * through each cell's closure. Exposed for the tests.
 * @param[in] mesh The mesh the cells belong to.
 * @param[in] opts Closure options (cell closure, VFR regularization, dry depth).
 * @param[in] cells Zero-based cell indices that share the surface.
 * @param[in] volume Their total volume (m³).
 * @param[in] eta_hint A starting bracket end (an old free surface); any finite value works.
 * @return η*; for a nonpositive volume the lowest bed among the cells.
 */
double sharedFreeSurface(const MeshData& mesh, const SolverOptions2D& opts,
                         const std::vector<int>& cells, double volume, double eta_hint);

} // namespace openswmm::twoD

#endif // OPENSWMM_ENGINE_2D_MESH_STATE_TRANSFER_HPP

// SPDX-License-Identifier: Apache-2.0
#ifndef OPENSWMM_ENGINE_2D_MESH_RUN_MESH_HPP
#define OPENSWMM_ENGINE_2D_MESH_RUN_MESH_HPP
/**
 * @file RunMesh.hpp
 * @brief The run mesh of a refinement forest over an authored mesh (plan
 * 2D_AMR_COARSENING_REFRAME_PLAN_2026-12-19 §3.2, phase A3'): the closure of the forest's
 * current leaves as a MeshData the solver runs on, with the maps that publication (§3.3) and
 * state transfer (§4.3) need.
 *
 * The run mesh keeps every authored vertex at its authored id (a midpoint no leaf uses stays as
 * an isolated vertex, which the topology, validation and stencil builders accept); its cells are
 * the forest's leaves and green halves in leaf-mesh order. Per-cell columns come from the
 * authored cells beneath each run cell: copied bit for bit where one authored cell is the run
 * cell (so the run mesh at full refinement IS the authored mesh), otherwise by the rules of
 * plan §4.1 rule 1 (Manning n and tag must agree; initial depth, HGL and velocity are
 * area-weighted; coupling and conveyance stay at their defaults, because a cell carrying them is
 * pinned and never coarsens).
 */
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "../data/MeshData.hpp"
#include "RefinementForest.hpp"

namespace openswmm::twoD {

struct BoundaryData;

/**
 * @brief Authored cells that must stay at the authored level (plan decision DC5).
 * @details A cell is pinned when it has an exterior edge, a boundary slot that is not the
 * default wall (type, wall drag) or a conveyance factor other than 1, a coupled cell or vertex,
 * a triangle-coupling row, a resolved subcatchment delivery row, or is named in `extra`.
 * @param[in] authored Authored mesh with topology built (cell_nbr).
 * @param[in] boundary Its boundary data, or null when the model has none.
 * @param[in] extra Further authored cells to pin (LID release, outfall exchange, delivery cells
 * resolved by the router).
 * @return One flag per authored cell.
 */
std::vector<std::uint8_t> pinnedAuthoredCells(const MeshData& authored,
                                              const BoundaryData* boundary,
                                              std::span<const int> extra);

/// The run mesh and the maps between it, the forest and the authored mesh.
struct RunMesh {
    MeshData mesh; ///< Topology, validation and vertex stencils built
    LeafMesh leaf; ///< The forest's leaf mesh the cells came from (its own vertex numbering)
    /// Authored cell -> the run cell that contains its centroid (plan §3.3, intensive values).
    std::vector<int> run_of_authored;
    /// Per run cell: the level of its leaf; a green half is -(level + 1), so the sign tells the
    /// halves apart at level 0 too.
    std::vector<std::int8_t> level;
    CellOverlaps overlaps;            ///< Run cell -> authored cells and their area shares
    std::vector<std::uint8_t> pinned; ///< Per run cell: it covers a pinned authored cell
    /// Per forest node: its run cells (two for a green leaf), -1 where none.
    std::vector<std::array<int, 2>> cells_of_node;
    /// The run mesh is the authored mesh, cell for cell (no family coarsened).
    bool identity = false;
};

/**
 * @brief Build the run mesh of the forest's current leaves over the authored mesh.
 * @param[in] forest Attached to `authored` (every authored vertex is a forest vertex).
 * @param[in] authored The authored mesh with topology built.
 * @param[in] pinned_authored One flag per authored cell (pinnedAuthoredCells()).
 * @param[in] validate Run validateMesh on the result (the initial build). An adapt's build
 * skips it: the forest's closure built the mesh, and the validation was most of a small adapt.
 * @param[in] mean_bed Give a run cell that covers more than one authored cell, or part of one,
 * the mean of the authored beds it covers, by covered area, in place of the mean of its own three
 * vertices. With flat cells a level water surface then stays level when wet cells join or split.
 * @throws std::invalid_argument if the forest is not attached to this mesh, if a coarse run
 * cell's authored cells disagree in Manning n or tag or one of them carries coupling or
 * conveyance (a family that must not have been coarsened), or if the run mesh fails validation.
 */
RunMesh buildRunMesh(const RefinementForest& forest, const MeshData& authored,
                     std::span<const std::uint8_t> pinned_authored, bool validate = true,
                     bool mean_bed = false);

/**
 * @brief The forest's current leaves against a previous run mesh (plan
 * 2D_AMR_INCREMENTAL_RUN_MESH_PLAN_2026-12-22, step I1): the new leaf mesh and overlaps in run
 * order, as buildRunMesh() produces them, and the maps between the two cell numberings.
 * @details A new cell is unchanged when the previous run mesh has a cell of the same forest node
 * with the same three vertices and the same green flag; every other cell is added, and a
 * previous cell no new cell matches is removed. Only the added cells' overlaps are computed (an
 * unchanged cell keeps its previous row), and the cells are ordered by the same key and the
 * same stable sort as the full build, so the order is the full build's.
 */
struct RunMeshDelta {
    LeafMesh leaf;               ///< The new leaves in run order
    CellOverlaps overlaps;       ///< Their overlaps, in run order
    std::vector<int> old_of_new; ///< New run cell -> previous run cell, -1 when added
    std::vector<int> new_of_old; ///< Previous run cell -> new run cell, -1 when removed
    int n_added = 0;             ///< New cells with no previous cell
    int n_removed = 0;           ///< Previous cells with no new cell
};

/**
 * @brief The delta of the forest's current leaves against `prev` (see RunMeshDelta).
 * @param[in] forest Attached to the authored mesh `prev` was built over.
 * @param[in] prev The run mesh of this forest's leaves before the latest edits.
 * @throws std::invalid_argument if the forest is not attached or `prev` is not this forest's;
 * std::logic_error if the forest has vertices the authored mesh lacks.
 */
RunMeshDelta runMeshDelta(const RefinementForest& forest, const RunMesh& prev);

/**
 * @brief runMeshDelta() from the forest's record of changed nodes
 * (RefinementForest::takeChangedNodes()) instead of a full leaf enumeration: the previous cells of
 * the listed nodes are dropped, the cells of those that are leaves now re-emitted and matched, and
 * every other previous cell is kept with its row. The same result as the full form when the
 * record holds every node whose cells changed, which the forest's record does.
 * @throws std::invalid_argument as the full form, or for a node that is not the forest's.
 */
RunMeshDelta runMeshDelta(const RefinementForest& forest, const RunMesh& prev,
                          std::span<const int> changed);

/**
 * @brief The run mesh of the forest's current leaves from the previous run mesh and the delta
 * (plan step I2): what buildRunMesh(forest, authored, pinned_authored, false) returns, built
 * by copying the unchanged cells' rows through the delta's maps and computing the added cells'
 * as the full build does (the same functions), with the neighbors across the changed edges
 * paired by vertex pair and the stencils of the touched vertices alone recomputed.
 * @param[in] prev The run mesh the delta was taken against.
 * @param[in] forest Attached to `authored`, as for buildRunMesh().
 * @param[in] authored The authored mesh with topology built.
 * @param[in] pinned_authored One flag per authored cell.
 * @param[in] delta runMeshDelta(forest, prev).
 * @param[in] mean_bed As for buildRunMesh(); the same value as the run mesh `prev` was built with.
 * @throws std::invalid_argument if the delta is not against `prev`, or as buildRunMesh() for a
 * family that must not have been coarsened; the mesh is not validated.
 */
RunMesh updateRunMesh(const RunMesh& prev, const RefinementForest& forest, const MeshData& authored,
                      std::span<const std::uint8_t> pinned_authored, RunMeshDelta delta,
                      bool mean_bed = false);

/// updateRunMesh()'s scratch: per authored cell and per vertex, kept between adapts by the caller
/// so the update allocates nothing after the first one.
struct RunMeshScratch {
    std::vector<double> best;                ///< per authored cell: the best claim seen
    std::vector<std::uint8_t> touched;       ///< per vertex: a changed cell has it
    std::vector<int> vt_ptr, vt_idx, cursor; ///< the touched vertices' cells, CSR
};

/// updateRunMesh() with the caller's scratch; the form above uses a fresh one.
RunMesh updateRunMesh(const RunMesh& prev, const RefinementForest& forest, const MeshData& authored,
                      std::span<const std::uint8_t> pinned_authored, RunMeshDelta delta,
                      RunMeshScratch& scratch, bool mean_bed = false);

/**
 * @brief The cell maps between two run meshes of one forest, by the rule of runMeshDelta(): a
 * cell of `to` is a cell of `from` when `from` has a cell of the same node with the same three
 * vertices and the same green flag.
 * @param[in] from, to Run meshes of the same forest.
 * @param[out] old_of_new Per cell of `to`: its cell in `from`, -1 when none.
 * @param[out] new_of_old Per cell of `from`: its cell in `to`, -1 when none.
 * @throws std::invalid_argument if the two were built over different forests (node counts).
 */
void runCellMaps(const RunMesh& from, const RunMesh& to, std::vector<int>& old_of_new,
                 std::vector<int>& new_of_old);

/**
 * @brief The mesh-side part of plan §4.1 rule 1: may this family be joined?
 * @details True when `parent` is a split node whose four children are leaves at or above
 * `min_level` + 1, none of the children's run cells is pinned, no same-level neighbor across a
 * parent edge is pinned (it would lose its green split: record D3), and the children's
 * authored cells agree in Manning n and tag. The water rules (§4.1 rules 2–5) are the
 * caller's.
 * @param[in] forest The forest the run mesh was built from.
 * @param[in] run The current run mesh.
 * @param[in] authored The authored mesh with topology built.
 * @param[in] parent Forest node whose children would be joined.
 * @param[in] min_level Lowest level a joined cell may have.
 * @param[out] why Optional: the first failing condition, or empty.
 * @return True when every mesh-side condition holds.
 */
bool familyMayCoarsen(const RefinementForest& forest, const RunMesh& run, const MeshData& authored,
                      int parent, int min_level, std::string* why = nullptr);

/**
 * @brief The cells a wave can reach from the front within one adapt interval (plan §4.2; A4'):
 * a shortest-path sweep from the front that charges each cell crossed its own length (√area)
 * and takes every cell whose near side lies within `reach`. The front cells and their first
 * ring are always taken, so the halo never shrinks below one ring and a coarse cell counts for
 * its size instead of the smallest cell in the mesh setting the reach everywhere.
 * @param[in] mesh Mesh with topology built.
 * @param[in] front One flag per cell: the wet/dry front.
 * @param[in] reach Distance in the mesh's length unit; at or below zero takes the ring only.
 * @return One flag per cell.
 */
std::vector<std::uint8_t> haloByDistance(const MeshData& mesh, std::span<const std::uint8_t> front,
                                         double reach);

/**
 * @brief The halo with a reach of its own for every front cell (plan §4.2; A4'): the sweep of
 * the one-reach form, where each front cell's wave starts with its own distance budget and a
 * cell is taken when any wave reaches its near side with budget to spare. The front cells and
 * their first ring are always taken; a reach at or below zero takes that cell's ring only.
 * @param[in] mesh Mesh with topology built.
 * @param[in] front One flag per cell: the wet/dry front.
 * @param[in] reach One distance per cell in the mesh's length unit, read for the front cells.
 * @return One flag per cell.
 */
std::vector<std::uint8_t> haloByDistance(const MeshData& mesh, std::span<const std::uint8_t> front,
                                         std::span<const double> reach);

} // namespace openswmm::twoD

#endif // OPENSWMM_ENGINE_2D_MESH_RUN_MESH_HPP

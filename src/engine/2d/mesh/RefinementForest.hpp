// SPDX-License-Identifier: Apache-2.0

/**
 * @file      RefinementForest.hpp
 * @brief     Conforming red-green refinement of an all-triangle 2D mesh.
 *
 * @details   A forest of red refinement trees, one per base triangle. A red split joins a
 *            triangle's three edge midpoints into three corner children and one interior child,
 *            all similar to the parent. The forest stores only the red trees. Green closure is
 *            derived when the leaf mesh is generated: a red leaf with one split edge is halved
 *            from that edge's midpoint to the opposite vertex.
 *
 *            Two invariants hold after every call:
 *            - 2:1 balance: two leaves sharing all or part of an edge differ by at most one level.
 *              A leaf is refined only after any coarser neighbor is.
 *            - Closure: no red leaf has more than one split edge. A leaf left with two or three is
 *              refined red.
 *            So a green half is never refined itself: refining there means refining the red leaf
 *            it halves.
 *
 *            Ids are stable. Base vertices keep their authored ids. A midpoint is created once per
 *            edge and keeps its id and elevation after the cells that use it are coarsened away.
 *            A node's four children keep their ids when the node is coarsened and refined again.
 *            Single-threaded and deterministic: every result follows from the authored order and
 *            the order of the calls.
 *
 *            Two ways to build one:
 *            - From a base mesh (the mesher's use): refine() creates the midpoints, with the
 *              elevation callback, and rows() writes the tree as [2D_REFINEMENT] rows.
 *            - Attached to an authored mesh (the engine's use): every vertex, midpoints included,
 *              is authored, and the tree comes from the BASE and SPLIT rows. The leaf mesh at that
 *              point is the authored mesh (closureMismatch() checks it against [2D_TRIANGLES]);
 *              coarsen() then moves toward the base and refine() back, never below the authored
 *              cells. terrainError() and overlaps() serve the coarsening and its publication.
 *
 *            Plan: plans/2D_AMR_COARSENING_REFRAME_PLAN_2026-12-19.md §3 (phases A1, A1′).
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "../data/MeshData.hpp"

namespace openswmm::twoD {

/**
 * @brief The conforming mesh of a forest's leaves: an ordinary all-triangle mesh, with the
 * base cell, the node and the level of each cell.
 */
struct LeafMesh {
    /// Vertices: every base vertex first, at its authored id, then the midpoints the leaves use,
    /// in the order they were created.
    std::vector<double> vx, vy, vz;
    std::vector<int> tri;            ///< Three vertex ids per cell, in the parent's orientation
    std::vector<int> base_cell;      ///< Base cell of each cell; nondecreasing in cell order
    std::vector<int> node;           ///< Forest node of each cell; both halves of a green leaf
    std::vector<std::int8_t> level;  ///< Level of each cell; a green half has its leaf's level
    std::vector<std::uint8_t> green; ///< 1 for a green half
    std::vector<int> leaf_vertex;    ///< Forest vertex -> leaf mesh vertex; -1 where unused
};

/// One SPLIT row of [2D_REFINEMENT]: the node split and its edge midpoints as vertex ids.
struct SplitRow {
    int node;          ///< The node split; a leaf when the row is applied
    int m12, m23, m31; ///< Vertices at the midpoints of edges V1-V2, V2-V3, V3-V1
};

/// A tree as [2D_REFINEMENT] rows. Node ids: the BASE rows are nodes 0..nb-1 in order; each
/// SPLIT row makes the next four node ids its children (corner at V1, corner at V2, corner at
/// V3, interior), in the order written.
struct RefinementRows {
    std::vector<int> base;       ///< Three vertex ids per base node
    std::vector<SplitRow> split; ///< In the order that re-creates the node ids
};

/// Which authored cells each run cell covers, and what share of each authored cell's area.
struct CellOverlaps {
    std::vector<int> offset;      ///< Run cell -> first entry below; one more entry than cells
    std::vector<int> authored;    ///< Authored cell
    std::vector<double> fraction; ///< Share of the authored cell's area inside the run cell
};

/**
 * @brief Red-green refinement forest over an all-triangle mesh.
 */
class RefinementForest {
public:
    /**
     * @brief Elevation of a new midpoint at (x, y) on an edge whose ends are at za and zb.
     * Called once per midpoint, when it is created. The default is (za + zb) / 2.
     */
    using MidpointZ = std::function<double(double x, double y, double za, double zb)>;

    /// A SPLIT row's midpoint may be this far from its edge's midpoint, as a share of the edge.
    static constexpr double kMidpointTol = 1e-6;

    /**
     * @brief Build the forest with one leaf per base triangle.
     * @param[in] vx, vy, vz Base vertex coordinates, one entry each per vertex.
     * @param[in] tri Three vertex ids per base triangle.
     * @param[in] z Midpoint elevation; empty for linear interpolation.
     * @throws std::invalid_argument if the arrays disagree in length, a vertex id is out of
     * range, a triangle repeats a vertex, or an edge is shared by more than two triangles.
     */
    RefinementForest(std::span<const double> vx, std::span<const double> vy,
                     std::span<const double> vz, std::span<const int> tri, MidpointZ z = {});

    /**
     * @brief Attach the forest to an authored mesh: every vertex is given, the tree comes from
     * [2D_REFINEMENT] rows, and the forest creates no vertex.
     * @details The SPLIT rows are applied in order. Each names a node that is a leaf at that
     * point and the vertices at its three edge midpoints, which get the next four node ids as
     * children. No balance or closure split is added: the rows list every red split. The 2:1
     * and closure invariants are checked once all rows are applied. The leaf mesh at that point
     * is the authored mesh; overlaps() refers to its cells.
     * @param[in] vx, vy, vz Every authored vertex: base corners and midpoints alike.
     * @param[in] base Three vertex ids per base triangle (the BASE rows).
     * @param[in] split The SPLIT rows.
     * @throws std::invalid_argument naming the first row that cannot be applied (no such node, a
     * node already split, a midpoint out of range, a base corner, already a midpoint, an edge
     * that already has one, or a vertex not at its edge's midpoint to within kMidpointTol of the
     * edge length), or the invariant the finished tree breaks.
     */
    RefinementForest(std::span<const double> vx, std::span<const double> vy,
                     std::span<const double> vz, std::span<const int> base,
                     std::span<const SplitRow> split);

    int baseCellCount() const noexcept { return n_base_; }
    int baseVertexCount() const noexcept { return n_base_v_; }
    int nodeCount() const noexcept { return static_cast<int>(level_.size()); }
    int vertexCount() const noexcept { return static_cast<int>(vx_.size()); }
    /// True for a forest built by the attaching constructor.
    bool attached() const noexcept { return !authored_tri_.empty(); }
    /**
     * @brief Whether node n was a leaf when the forest was attached, that is an authored cell
     * (or the two green halves of one). Refinement back toward the authored mesh never splits
     * such a node. False for every node of a forest that was built rather than attached.
     */
    bool authoredLeaf(int n) const noexcept {
        const auto i = static_cast<std::size_t>(n);
        return i < authored_of_.size() && authored_of_[i][0] >= 0;
    }
    /**
     * @brief The leaf, other than n, that uses the whole edge k of node n (from vertex k to
     * vertex k + 1 of nodeVertices(n)): the neighbor at n's level across that edge.
     * @return -1 when the edge is on the boundary or the neighbor is finer (its leaves use the
     * edge's halves). n need not be a leaf: for a split node whose children are leaves this is
     * the neighbor that would lose its green split if the family were coarsened.
     */
    int leafAcross(int n, int k) const noexcept;
    /**
     * @brief The split nodes whose four children are all leaves: the families coarsen() can
     * join, in increasing node order.
     */
    std::vector<int> coarsenableParents() const;
    /// The midpoint vertex of edge (a, b), or -1 when the edge has none.
    int midpointOf(int a, int b) const noexcept { return findMidpoint(a, b); }
    /// The ends of the edge vertex v is the midpoint of; {-1, -1} for a base corner.
    std::array<int, 2> midpointEnds(int v) const noexcept {
        const auto i = static_cast<std::size_t>(v);
        return {mid_a_[i], mid_b_[i]};
    }

    bool isLeaf(int n) const noexcept { return leaf_[static_cast<std::size_t>(n)] != 0; }
    int level(int n) const noexcept { return level_[static_cast<std::size_t>(n)]; }
    int baseCell(int n) const noexcept { return base_[static_cast<std::size_t>(n)]; }
    int parent(int n) const noexcept { return parent_[static_cast<std::size_t>(n)]; }
    /// First of the node's four children (ids first..first+3); -1 before its first split. The
    /// children are leaves or interior nodes only while the node itself is not a leaf.
    int firstChild(int n) const noexcept { return child_[static_cast<std::size_t>(n)]; }
    std::array<int, 3> nodeVertices(int n) const noexcept;
    double vertexX(int v) const noexcept { return vx_[static_cast<std::size_t>(v)]; }
    double vertexY(int v) const noexcept { return vy_[static_cast<std::size_t>(v)]; }
    double vertexZ(int v) const noexcept { return vz_[static_cast<std::size_t>(v)]; }
    /// Set a vertex's elevation (a mesher's terrain sample at a new midpoint).
    void setVertexZ(int v, double z) noexcept { vz_[static_cast<std::size_t>(v)] = z; }

    /// The red leaves in leaf order: base cell order, then depth-first child order.
    std::vector<int> leaves() const;

    /**
     * @brief Split each listed leaf red, with whatever balance and closure then require.
     * @param[in] marked Node ids; ids out of range and nodes that are not leaves are ignored.
     * @return Number of red splits made, the listed ones included.
     */
    int refine(std::span<const int> marked);

    /**
     * @brief Coarsen each listed node whose four children are leaves, where the result stays
     * balanced and closed.
     * @details The listed families are coarsened together, so a uniform level coarsens in one
     * call. A family whose coarsening would leave its parent with two or more split edges, or
     * beside a leaf two levels finer, keeps its children.
     * @param[in] parents Node ids; others are ignored.
     * @return Number of families coarsened.
     */
    int coarsen(std::span<const int> parents);

    /// The conforming leaf mesh. @throws std::logic_error if a leaf has two split edges.
    LeafMesh leafMesh() const;

    /**
     * @brief Append leaf `n`'s cell, or the two halves of its green split, to `out` as leafMesh()
     * emits them, with forest vertex ids (an attached forest's are the leaf mesh's).
     * @throws std::logic_error if the leaf has two split edges.
     */
    void appendLeafCells(int n, LeafMesh& out) const;

    /**
     * @brief The nodes whose leaf cells may differ from the last call's, and clear the record.
     * @details Every node whose edges were added or removed since the last call (a split node and
     * its children, a joined family, one unjoined again), and every leaf registered on the parent
     * edge of one of those nodes' half edges: a leaf's green split is used() of the halves of its
     * edges, and used() changes nowhere else. A node not returned has the cells it had, or none.
     * A returned node may be unchanged after all; runMeshDelta() matches it like the others.
     */
    std::vector<int> takeChangedNodes();

    /**
     * @brief The tree as [2D_REFINEMENT] rows that re-create it through the attaching
     * constructor, with vertex ids in the leaf mesh's numbering.
     * @details Node ids are renumbered so that each SPLIT row's children are the next four ids:
     * a node that was split, coarsened and never split again has no row. Written after its
     * leaf mesh, the rows and the mesh describe the same forest.
     * @param[in] leaf The forest's current leafMesh().
     */
    RefinementRows rows(const LeafMesh& leaf) const;

    /**
     * @brief The terrain a leaf at node n hides: the largest distance from the plane through
     * n's corners to a vertex inside n (the midpoints of n and of every node below it, whether or
     * not those nodes are in use). 0 for a node that was never split. Exact: no sampling.
     */
    double terrainError(int n) const;

    /**
     * @brief For an attached forest, which authored cells each cell of `run` covers and by what
     * share of the authored cell's area.
     * @details A red run cell covers every authored cell beneath it whole. A green half covers
     * them cut by its median: the authored triangle clipped by that line, as an area ratio.
     * Shares below 1e-9 are left out and shares within 1e-9 of 1 are 1 (the exact shares are
     * small rationals). Over all run cells, each authored cell's shares sum to 1.
     * @param[in] run A leafMesh() of this forest.
     * @throws std::logic_error if the forest is not attached or has vertices the authored mesh
     * lacks.
     */
    CellOverlaps overlaps(const LeafMesh& run) const;

private:
    static std::uint64_t key(int a, int b) noexcept;
    int midpoint(int a, int b);
    int findMidpoint(int a, int b) const noexcept;
    void registerMidpoint(int a, int b, int m);
    bool used(int a, int b) const noexcept;
    bool anyUsedBelow(int a, int b) const noexcept;
    void addEdges(int n);
    void removeEdges(int n);
    void markChanged(int n);
    void emitLeaf(int n, int split_edge, LeafMesh& out) const;
    int coarserNeighbor(int p, int q) const noexcept;
    int splitEdges(int n, int* which = nullptr) const noexcept;
    bool finerByTwo(int n) const noexcept;
    void split(int n, std::vector<int>& queue, int& splits);
    void splitRaw(int n);
    void join(int n);
    void unjoin(int n);
    std::vector<int> activeInterior() const;
    std::string invariantBreach() const;

    int n_base_ = 0;
    int n_base_v_ = 0;
    std::vector<double> vx_, vy_, vz_;
    std::vector<int> mid_a_, mid_b_;                  ///< Edge a midpoint halves; -1 for others
    std::unordered_map<std::uint64_t, int> midpoint_; ///< Edge -> its midpoint
    std::vector<int> v_;                              ///< Three vertex ids per node
    std::vector<int> parent_, child_, base_;          ///< Per node
    std::vector<std::int8_t> level_;                  ///< Per node
    std::vector<std::uint8_t> leaf_;                  ///< Per node
    std::vector<int> changed_;               ///< Nodes whose edges changed since the last take
    std::vector<std::uint8_t> changed_flag_; ///< Per node: in changed_
    std::unordered_map<std::uint64_t, std::array<int, 2>> edge_; ///< Edge -> leaves using it
    MidpointZ z_;
    std::vector<int> authored_tri_;               ///< Attached: the authored cells' vertices
    std::vector<std::array<int, 2>> authored_of_; ///< Attached: authored cells per node; -1 none
};

/**
 * @brief Empty when the leaf mesh's cells are `tri` (same count, same vertex ids, same order
 * and orientation); otherwise a message naming the first difference.
 */
std::string closureMismatch(const LeafMesh& leaf, std::span<const int> tri);

/**
 * @brief An ordinary MeshData holding the leaf mesh's vertices and triangles, with every other
 * authored array at its default. Topology and geometry are not built.
 */
MeshData leafGeometryMesh(const LeafMesh& leaf);

/**
 * @brief The forest a mesh's [2D_REFINEMENT] rows describe, attached to the mesh's vertices.
 * @throws std::invalid_argument if the mesh has no rows or a quad, a row list is not whole, or
 * the attaching constructor refuses a row or the finished tree.
 */
RefinementForest attachForest(const MeshData& mesh);

/**
 * @brief Empty when the mesh's [2D_REFINEMENT] rows attach and their closure is the mesh's
 * cells, in order (the check initialize runs); otherwise the reason, one line.
 */
std::string refinementMismatch(const MeshData& mesh);

} // namespace openswmm::twoD

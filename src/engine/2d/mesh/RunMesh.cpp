// SPDX-License-Identifier: Apache-2.0
/**
 * @file RunMesh.cpp
 * @brief Run mesh of a refinement forest over an authored mesh (see RunMesh.hpp).
 */
#include "RunMesh.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <queue>
#include <stdexcept>
#include <string>
#include <utility>

#include "../data/BoundaryData.hpp"
#include "MeshBuilder.hpp"
#include "VertexReconstruction.hpp"

namespace openswmm::twoD {

namespace {

std::string cellName(int c) {
    return "run cell " + std::to_string(c);
}

/// Whether (px, py) lies in the triangle (ax, ay), (bx, by), (cx, cy), either orientation, to a
/// relative tolerance of the triangle's area.
bool insideTriangle(double px, double py, double ax, double ay, double bx, double by, double cx,
                    double cy) noexcept {
    const double area = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
    if (area == 0.0)
        return false;
    const double s = 1.0 / area;
    const double w0 = ((bx - px) * (cy - py) - (cx - px) * (by - py)) * s;
    const double w1 = ((cx - px) * (ay - py) - (ax - px) * (cy - py)) * s;
    const double w2 = 1.0 - w0 - w1;
    const double tol = -1e-9;
    return w0 >= tol && w1 >= tol && w2 >= tol;
}

} // namespace

std::vector<std::uint8_t> pinnedAuthoredCells(const MeshData& a, const BoundaryData* b,
                                              std::span<const int> extra) {
    const int n = a.n_cells();
    if (a.tri_area.size() != static_cast<std::size_t>(n) ||
        a.cell_nbr.size() < static_cast<std::size_t>(n) * kMaxCellVerts)
        throw std::invalid_argument("pinnedAuthoredCells: the authored mesh has no topology");
    std::vector<std::uint8_t> out(static_cast<std::size_t>(n), 0);
    for (int c = 0; c < n; ++c) {
        auto& pin = out[static_cast<std::size_t>(c)];
        const auto ci = static_cast<std::size_t>(c);
        if (a.tri_coupled_node[ci] >= 0 || !a.tri_coupled_node_name[ci].empty())
            pin = 1;
        const int nv = a.cell_vertex_count(c);
        for (int k = 0; k < nv; ++k) {
            const int slot = c * kMaxCellVerts + k;
            const auto si = static_cast<std::size_t>(slot);
            if (a.cell_neighbour(c, k) < 0)
                pin = 1;
            if (a.edge_conveyance[si] != 1.0)
                pin = 1;
            if (b && slot < b->size()) {
                if (b->edge_bc_type[si] != static_cast<int8_t>(BoundaryType::WALL))
                    pin = 1;
                if (b->edge_wall_drag[si] != 0.0)
                    pin = 1;
            }
            const auto v = static_cast<std::size_t>(a.cell_vertex(c, k));
            if (a.vert_coupled_node[v] >= 0 || !a.vert_coupled_node_name[v].empty())
                pin = 1;
        }
    }
    for (const auto& row : a.tri_couplings)
        if (row.tri >= 0 && row.tri < n)
            out[static_cast<std::size_t>(row.tri)] = 1;
    for (const auto& row : a.subcatch_cells)
        if (row.cell >= 0 && row.cell < n)
            out[static_cast<std::size_t>(row.cell)] = 1;
    for (const int c : extra)
        if (c >= 0 && c < n)
            out[static_cast<std::size_t>(c)] = 1;
    return out;
}

namespace {

/// The bed of a run cell that covers more than one authored cell, or part of one: the mean of the
/// authored beds it covers, by covered area (Liang, Hou and Xia 2015, Eq. 9). Any two sets of
/// such cells over the same ground then hold the same water at the same level, so joining wet
/// flat cells, or splitting them, leaves a level surface level. A run cell that is one authored
/// cell keeps its own bed.
void coveredBed(MeshData& m, int c, const MeshData& a, const CellOverlaps& ov) {
    const auto ci = static_cast<std::size_t>(c);
    const int e0 = ov.offset[ci], e1 = ov.offset[ci + 1];
    if (e1 - e0 == 1 && ov.fraction[static_cast<std::size_t>(e0)] == 1.0)
        return;
    double area = 0.0, z = 0.0;
    for (int e = e0; e < e1; ++e) {
        const auto ai = static_cast<std::size_t>(ov.authored[static_cast<std::size_t>(e)]);
        const double w = ov.fraction[static_cast<std::size_t>(e)] * a.tri_area[ai];
        area += w;
        z += w * a.tri_cz[ai];
    }
    if (area > 0.0)
        m.tri_cz[ci] = z / area;
}

/// The columns of run cell c of m from the authored cells it covers (plan §4.1 rule 1): copied
/// as they are where one authored cell is the run cell, else Manning n and tag must agree and
/// the initial depth, HGL and velocity are area-weighted. Returns the pinned flag: the run cell
/// covers a pinned authored cell.
std::uint8_t cellColumns(MeshData& m, int c, const MeshData& a, const CellOverlaps& ov,
                         std::span<const std::uint8_t> pinned_a) {
    const auto ci = static_cast<std::size_t>(c);
    std::uint8_t pinned = 0;
    const int e0 = ov.offset[ci], e1 = ov.offset[ci + 1];
    for (int e = e0; e < e1; ++e)
        if (pinned_a[static_cast<std::size_t>(ov.authored[static_cast<std::size_t>(e)])])
            pinned = 1;

    if (e1 - e0 == 1 && ov.fraction[static_cast<std::size_t>(e0)] == 1.0) {
        // One authored cell is this run cell: every column copied as it is.
        const auto ai = static_cast<std::size_t>(ov.authored[static_cast<std::size_t>(e0)]);
        m.mannings_n[ci] = a.mannings_n[ai];
        m.tri_init_depth[ci] = a.tri_init_depth[ai];
        if (std::isfinite(a.tri_init_hgl[ai]))
            m.tri_init_hgl.set(ci, a.tri_init_hgl[ai]);
        m.tri_init_u.set(ci, a.tri_init_u[ai]);
        m.tri_init_v.set(ci, a.tri_init_v[ai]);
        m.tri_tag.set(ci, a.tri_tag[ai]);
        m.tri_coupled_node[ci] = a.tri_coupled_node[ai];
        m.tri_coupled_node_name.set(ci, a.tri_coupled_node_name[ai]);
        m.tri_coupling_cd[ci] = a.tri_coupling_cd[ai];
        m.tri_coupling_area[ci] = a.tri_coupling_area[ai];
        for (int k = 0; k < kMaxCellVerts; ++k)
            m.edge_conveyance[ci * kMaxCellVerts + static_cast<std::size_t>(k)] =
                a.edge_conveyance[ai * kMaxCellVerts + static_cast<std::size_t>(k)];
        return pinned;
    }
    // A coarse cell: its authored cells must agree where the value is not additive.
    const auto a0 = static_cast<std::size_t>(ov.authored[static_cast<std::size_t>(e0)]);
    double area = 0.0, depth = 0.0, u = 0.0, v = 0.0, hgl = 0.0, hgl_area = 0.0;
    for (int e = e0; e < e1; ++e) {
        const auto ai = static_cast<std::size_t>(ov.authored[static_cast<std::size_t>(e)]);
        const double w = ov.fraction[static_cast<std::size_t>(e)] * a.tri_area[ai];
        if (a.mannings_n[ai] != a.mannings_n[a0])
            throw std::invalid_argument(cellName(c) + " covers authored cells " +
                                        std::to_string(a0) + " and " + std::to_string(ai) +
                                        " with different Manning n");
        if (a.tri_tag[ai] != a.tri_tag[a0])
            throw std::invalid_argument(cellName(c) + " covers authored cells " +
                                        std::to_string(a0) + " and " + std::to_string(ai) +
                                        " with different tags");
        if (a.tri_coupled_node[ai] >= 0 || !a.tri_coupled_node_name[ai].empty())
            throw std::invalid_argument(cellName(c) + " covers coupled authored cell " +
                                        std::to_string(ai));
        for (int k = 0; k < 3; ++k)
            if (a.edge_conveyance[ai * kMaxCellVerts + static_cast<std::size_t>(k)] != 1.0)
                throw std::invalid_argument(cellName(c) + " covers authored cell " +
                                            std::to_string(ai) +
                                            ", which has an edge conveyance factor");
        area += w;
        depth += w * a.tri_init_depth[ai];
        u += w * a.tri_init_u[ai];
        v += w * a.tri_init_v[ai];
        if (std::isfinite(a.tri_init_hgl[ai])) {
            hgl += w * a.tri_init_hgl[ai];
            hgl_area += w;
        }
    }
    m.mannings_n[ci] = a.mannings_n[a0];
    m.tri_tag.set(ci, a.tri_tag[a0]);
    m.tri_init_depth[ci] = area > 0.0 ? depth / area : 0.0;
    m.tri_init_u.set(ci, area > 0.0 ? u / area : 0.0);
    m.tri_init_v.set(ci, area > 0.0 ? v / area : 0.0);
    if (hgl_area > 0.0)
        m.tri_init_hgl.set(ci, hgl / hgl_area);
    return pinned;
}

/// Run cell c claims the authored cells it covers whose centroid it holds (a cut cell lies in
/// two halves by area: the point test picks the one, `best` the higher score so far).
void scoreRunCell(RunMesh& r, const MeshData& a, int c, std::vector<double>& best) {
    const MeshData& m = r.mesh;
    const CellOverlaps& ov = r.overlaps;
    const auto ci = static_cast<std::size_t>(c);
    const int v0 = m.cell_vertex(c, 0), v1 = m.cell_vertex(c, 1), v2 = m.cell_vertex(c, 2);
    for (int e = ov.offset[ci]; e < ov.offset[ci + 1]; ++e) {
        const int ac = ov.authored[static_cast<std::size_t>(e)];
        const auto ai = static_cast<std::size_t>(ac);
        const double fr = ov.fraction[static_cast<std::size_t>(e)];
        const bool inside =
            insideTriangle(a.tri_cx[ai], a.tri_cy[ai], m.vx[static_cast<std::size_t>(v0)],
                           m.vy[static_cast<std::size_t>(v0)], m.vx[static_cast<std::size_t>(v1)],
                           m.vy[static_cast<std::size_t>(v1)], m.vx[static_cast<std::size_t>(v2)],
                           m.vy[static_cast<std::size_t>(v2)]);
        const double score = inside ? 2.0 + fr : fr;
        if (score > best[ai]) {
            best[ai] = score;
            r.run_of_authored[ai] = c;
        }
    }
}

/// The authored mesh's vertices into m, every one at its id (the run mesh never renumbers).
void copyVertices(MeshData& m, const MeshData& a) {
    m.resize_vertices(a.n_vertices());
    m.vx = a.vx;
    m.vy = a.vy;
    m.vz = a.vz;
    m.vtag = a.vtag;
    m.vert_coupled_node = a.vert_coupled_node;
    m.vert_coupled_node_name = a.vert_coupled_node_name;
    m.vert_coupling_cd = a.vert_coupling_cd;
    m.vert_coupling_cd_set = a.vert_coupling_cd_set;
    m.vert_coupling_area = a.vert_coupling_area;
    m.vert_coupling_area_set = a.vert_coupling_area_set;
}

/// The rows keyed by an authored cell, remapped through the covering run cell (they sit on
/// pinned cells), and the refinement rows as authored.
void copyCellRows(RunMesh& r, const MeshData& a) {
    const int na = a.n_cells();
    MeshData& m = r.mesh;
    m.tri_couplings = a.tri_couplings;
    for (auto& row : m.tri_couplings)
        if (row.tri >= 0 && row.tri < na)
            row.tri = r.run_of_authored[static_cast<std::size_t>(row.tri)];
    m.subcatch_cells = a.subcatch_cells;
    for (auto& row : m.subcatch_cells)
        if (row.cell >= 0 && row.cell < na)
            row.cell = r.run_of_authored[static_cast<std::size_t>(row.cell)];
    m.refine_base = a.refine_base;
    m.refine_split = a.refine_split;
}

/// The lowest authored cell under run cell c of `ov`; INT_MAX when it covers none.
int firstAuthored(const CellOverlaps& ov, int c) {
    int key = std::numeric_limits<int>::max();
    for (int e = ov.offset[static_cast<std::size_t>(c)];
         e < ov.offset[static_cast<std::size_t>(c) + 1]; ++e)
        key = std::min(key, ov.authored[static_cast<std::size_t>(e)]);
    return key;
}

/// The order a stable sort by key gives, as a counting sort in linear time. A cell without a key
/// (INT_MAX) goes after every other, as the sort placed it.
std::vector<int> stableOrderByKey(std::span<const int> key) {
    const int nc = static_cast<int>(key.size());
    int n_key = 0;
    for (const int k : key)
        if (k != std::numeric_limits<int>::max())
            n_key = std::max(n_key, k + 1);
    const auto bucket = [&](int c) {
        const int k = key[static_cast<std::size_t>(c)];
        return static_cast<std::size_t>(k == std::numeric_limits<int>::max() ? n_key : k);
    };
    std::vector<int> start(static_cast<std::size_t>(n_key) + 2, 0);
    for (int c = 0; c < nc; ++c)
        ++start[bucket(c) + 1];
    for (std::size_t i = 1; i < start.size(); ++i)
        start[i] += start[i - 1];
    std::vector<int> order(static_cast<std::size_t>(nc));
    for (int c = 0; c < nc; ++c)
        order[static_cast<std::size_t>(start[bucket(c)]++)] = c;
    return order;
}

/// Order the run cells by the first authored cell each covers. [2D_TRIANGLES] is required to be
/// in the tree's closure order (closureMismatch), so with nothing coarsened the leaf order is the
/// authored order already; under coarsening this keeps the run order aligned with it, a coarse
/// cell sitting where its first authored cell was.
void orderByFirstAuthored(LeafMesh& lm, CellOverlaps& ov) {
    const int nc = static_cast<int>(lm.tri.size() / 3);
    std::vector<int> key(static_cast<std::size_t>(nc));
    for (int c = 0; c < nc; ++c)
        key[static_cast<std::size_t>(c)] = firstAuthored(ov, c);
    const std::vector<int> order = stableOrderByKey(key);
    LeafMesh pl;
    pl.vx = std::move(lm.vx);
    pl.vy = std::move(lm.vy);
    pl.vz = std::move(lm.vz);
    pl.leaf_vertex = std::move(lm.leaf_vertex);
    pl.tri.reserve(lm.tri.size());
    pl.base_cell.reserve(lm.base_cell.size());
    pl.node.reserve(lm.node.size());
    pl.level.reserve(lm.level.size());
    pl.green.reserve(lm.green.size());
    CellOverlaps po;
    po.offset.reserve(ov.offset.size());
    po.authored.reserve(ov.authored.size());
    po.fraction.reserve(ov.fraction.size());
    po.offset.push_back(0);
    for (const int o : order) {
        const auto oi = static_cast<std::size_t>(o);
        for (int k = 0; k < 3; ++k)
            pl.tri.push_back(lm.tri[oi * 3 + static_cast<std::size_t>(k)]);
        pl.base_cell.push_back(lm.base_cell[oi]);
        pl.node.push_back(lm.node[oi]);
        pl.level.push_back(lm.level[oi]);
        pl.green.push_back(lm.green[oi]);
        for (int e = ov.offset[oi]; e < ov.offset[oi + 1]; ++e) {
            po.authored.push_back(ov.authored[static_cast<std::size_t>(e)]);
            po.fraction.push_back(ov.fraction[static_cast<std::size_t>(e)]);
        }
        po.offset.push_back(static_cast<int>(po.authored.size()));
    }
    lm = std::move(pl);
    ov = std::move(po);
}

} // namespace

RunMesh buildRunMesh(const RefinementForest& f, const MeshData& a,
                     std::span<const std::uint8_t> pinned_a, bool validate, bool mean_bed) {
    const int na = a.n_cells();
    if (!f.attached())
        throw std::invalid_argument("RunMesh: the forest is not attached to an authored mesh");
    if (f.vertexCount() != a.n_vertices())
        throw std::invalid_argument("RunMesh: the forest has " + std::to_string(f.vertexCount()) +
                                    " vertices, the authored mesh " +
                                    std::to_string(a.n_vertices()));
    if (a.tri_area.size() != static_cast<std::size_t>(na) ||
        a.tri_cx.size() != static_cast<std::size_t>(na))
        throw std::invalid_argument("RunMesh: the authored mesh has no topology");
    if (pinned_a.size() != static_cast<std::size_t>(na))
        throw std::invalid_argument("RunMesh: one pinned flag per authored cell is required");
    for (int c = 0; c < na; ++c)
        if (a.cell_vertex_count(c) != 3)
            throw std::invalid_argument("RunMesh: the authored mesh has a quad (cell " +
                                        std::to_string(c) + ")");

    RunMesh r;
    r.leaf = f.leafMesh();
    r.overlaps = f.overlaps(r.leaf);
    if (r.overlaps.offset.size() != r.leaf.tri.size() / 3 + 1)
        throw std::logic_error("RunMesh: overlaps do not match the leaf mesh");
    orderByFirstAuthored(r.leaf, r.overlaps);
    const LeafMesh& lm = r.leaf;
    const CellOverlaps& ov = r.overlaps;
    const int nc = static_cast<int>(lm.tri.size() / 3);

    // Leaf-mesh vertex -> forest (= authored) vertex.
    std::vector<int> forest_of_leaf(lm.vx.size(), -1);
    for (int v = 0; v < f.vertexCount(); ++v) {
        const int to = lm.leaf_vertex[static_cast<std::size_t>(v)];
        if (to >= 0)
            forest_of_leaf[static_cast<std::size_t>(to)] = v;
    }

    MeshData& m = r.mesh;
    copyVertices(m, a);

    // Cells: the leaves and green halves, in the order of their first authored cell.
    m.resize_triangles(nc);
    r.level.resize(static_cast<std::size_t>(nc));
    r.pinned.assign(static_cast<std::size_t>(nc), 0);
    r.cells_of_node.assign(static_cast<std::size_t>(f.nodeCount()), {-1, -1});
    bool identity = nc == na;
    for (int c = 0; c < nc; ++c) {
        const auto ci = static_cast<std::size_t>(c);
        const int v0 = forest_of_leaf[static_cast<std::size_t>(lm.tri[ci * 3])];
        const int v1 = forest_of_leaf[static_cast<std::size_t>(lm.tri[ci * 3 + 1])];
        const int v2 = forest_of_leaf[static_cast<std::size_t>(lm.tri[ci * 3 + 2])];
        m.set_triangle(c, v0, v1, v2);
        r.level[ci] = lm.green[ci] ? static_cast<std::int8_t>(-(lm.level[ci] + 1)) : lm.level[ci];
        auto& cells = r.cells_of_node[static_cast<std::size_t>(lm.node[ci])];
        (cells[0] < 0 ? cells[0] : cells[1]) = c;
        if (identity &&
            (a.cell_vertex(c, 0) != v0 || a.cell_vertex(c, 1) != v1 || a.cell_vertex(c, 2) != v2))
            identity = false;
        r.pinned[ci] = cellColumns(m, c, a, ov, pinned_a);
    }
    r.identity = identity;

    // Authored cell -> the run cell holding its centroid; the overlaps say which run cells
    // touch it, the point test picks the one (a cut cell lies in two halves by area).
    r.run_of_authored.assign(static_cast<std::size_t>(na), -1);
    std::vector<double> best(static_cast<std::size_t>(na), -1.0);
    for (int c = 0; c < nc; ++c)
        scoreRunCell(r, a, c, best);
    for (int ac = 0; ac < na; ++ac)
        if (r.run_of_authored[static_cast<std::size_t>(ac)] < 0)
            throw std::logic_error("RunMesh: authored cell " + std::to_string(ac) +
                                   " is under no run cell");
    copyCellRows(r, a);

    buildMeshTopology(m);
    if (mean_bed)
        for (int c = 0; c < nc; ++c)
            coveredBed(m, c, a, ov);
    if (validate)
        if (const std::string why = validateMesh(m); !why.empty())
            throw std::invalid_argument("RunMesh: " + why);
    buildVertexStencils(m);
    return r;
}

RunMeshDelta runMeshDelta(const RefinementForest& f, const RunMesh& prev) {
    if (!f.attached())
        throw std::invalid_argument("runMeshDelta: the forest is not attached to an authored mesh");
    if (f.vertexCount() != f.baseVertexCount())
        throw std::logic_error("runMeshDelta: the forest has vertices the authored mesh lacks");
    const int no = prev.mesh.n_cells();
    if (prev.cells_of_node.size() != static_cast<std::size_t>(f.nodeCount()) ||
        prev.level.size() != static_cast<std::size_t>(no) ||
        prev.overlaps.offset.size() != static_cast<std::size_t>(no) + 1)
        throw std::invalid_argument("runMeshDelta: the previous run mesh is not this forest's");

    // The leaves in leaf order; every vertex is authored, so the ids are the forest's.
    LeafMesh lm = f.leafMesh();
    const int nc = static_cast<int>(lm.tri.size() / 3);

    // 1. Each new cell against the previous cells of its node: the same three vertices and the
    //    same green flag make it unchanged. The rest are added.
    std::vector<int> old_of(static_cast<std::size_t>(nc), -1);
    std::vector<int> added_of(static_cast<std::size_t>(nc), -1); // leaf index -> row in `added`
    LeafMesh added;
    for (int i = 0; i < nc; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const int n = lm.node[ui];
        const bool green = lm.green[ui] != 0;
        for (const int c : prev.cells_of_node[static_cast<std::size_t>(n)]) {
            if (c < 0 || (prev.level[static_cast<std::size_t>(c)] < 0) != green)
                continue;
            if (prev.mesh.cell_vertex(c, 0) == lm.tri[ui * 3] &&
                prev.mesh.cell_vertex(c, 1) == lm.tri[ui * 3 + 1] &&
                prev.mesh.cell_vertex(c, 2) == lm.tri[ui * 3 + 2]) {
                old_of[ui] = c;
                break;
            }
        }
        if (old_of[ui] >= 0)
            continue;
        added_of[ui] = static_cast<int>(added.node.size());
        for (int k = 0; k < 3; ++k)
            added.tri.push_back(lm.tri[ui * 3 + static_cast<std::size_t>(k)]);
        added.base_cell.push_back(lm.base_cell[ui]);
        added.node.push_back(n);
        added.level.push_back(lm.level[ui]);
        added.green.push_back(lm.green[ui]);
    }

    // 2. Overlaps for the added cells only: an unchanged cell's row is its previous row, the
    //    overlaps of a cell being a function of its node, vertices and green flag alone.
    const CellOverlaps add_ov = f.overlaps(added);

    // 3. The same key and the same stable sort as the full build give the same order.
    std::vector<int> key(static_cast<std::size_t>(nc));
    for (int i = 0; i < nc; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        key[ui] = old_of[ui] >= 0 ? firstAuthored(prev.overlaps, old_of[ui])
                                  : firstAuthored(add_ov, added_of[ui]);
    }
    const std::vector<int> order = stableOrderByKey(key);

    // 4. The leaves and overlaps in run order, and the maps.
    RunMeshDelta d;
    d.leaf.vx = std::move(lm.vx);
    d.leaf.vy = std::move(lm.vy);
    d.leaf.vz = std::move(lm.vz);
    d.leaf.leaf_vertex = std::move(lm.leaf_vertex);
    d.leaf.tri.reserve(lm.tri.size());
    d.leaf.base_cell.reserve(static_cast<std::size_t>(nc));
    d.leaf.node.reserve(static_cast<std::size_t>(nc));
    d.leaf.level.reserve(static_cast<std::size_t>(nc));
    d.leaf.green.reserve(static_cast<std::size_t>(nc));
    d.overlaps.offset.reserve(static_cast<std::size_t>(nc) + 1);
    d.overlaps.offset.push_back(0);
    d.old_of_new.resize(static_cast<std::size_t>(nc));
    d.new_of_old.assign(static_cast<std::size_t>(no), -1);
    for (int p = 0; p < nc; ++p) {
        const int i = order[static_cast<std::size_t>(p)];
        const auto ui = static_cast<std::size_t>(i);
        for (int k = 0; k < 3; ++k)
            d.leaf.tri.push_back(lm.tri[ui * 3 + static_cast<std::size_t>(k)]);
        d.leaf.base_cell.push_back(lm.base_cell[ui]);
        d.leaf.node.push_back(lm.node[ui]);
        d.leaf.level.push_back(lm.level[ui]);
        d.leaf.green.push_back(lm.green[ui]);
        const bool kept = old_of[ui] >= 0;
        const CellOverlaps& src = kept ? prev.overlaps : add_ov;
        const auto row = static_cast<std::size_t>(kept ? old_of[ui] : added_of[ui]);
        for (int e = src.offset[row]; e < src.offset[row + 1]; ++e) {
            d.overlaps.authored.push_back(src.authored[static_cast<std::size_t>(e)]);
            d.overlaps.fraction.push_back(src.fraction[static_cast<std::size_t>(e)]);
        }
        d.overlaps.offset.push_back(static_cast<int>(d.overlaps.authored.size()));
        d.old_of_new[static_cast<std::size_t>(p)] = old_of[ui];
        if (kept)
            d.new_of_old[static_cast<std::size_t>(old_of[ui])] = p;
        else
            ++d.n_added;
    }
    for (const int p : d.new_of_old)
        if (p < 0)
            ++d.n_removed;
    return d;
}

RunMeshDelta runMeshDelta(const RefinementForest& f, const RunMesh& prev,
                          std::span<const int> changed) {
    if (!f.attached())
        throw std::invalid_argument("runMeshDelta: the forest is not attached to an authored mesh");
    if (f.vertexCount() != f.baseVertexCount())
        throw std::logic_error("runMeshDelta: the forest has vertices the authored mesh lacks");
    const int no = prev.mesh.n_cells();
    const auto nodes = static_cast<std::size_t>(f.nodeCount());
    if (prev.cells_of_node.size() != nodes || prev.level.size() != static_cast<std::size_t>(no) ||
        prev.overlaps.offset.size() != static_cast<std::size_t>(no) + 1 ||
        prev.leaf.node.size() != static_cast<std::size_t>(no))
        throw std::invalid_argument("runMeshDelta: the previous run mesh is not this forest's");

    // The changed nodes, once each; their previous cells leave the kept set.
    std::vector<std::uint8_t> dirty(nodes, 0);
    std::vector<int> dirty_nodes;
    for (const int n : changed) {
        if (n < 0 || static_cast<std::size_t>(n) >= nodes)
            throw std::invalid_argument("runMeshDelta: a changed node is not this forest's");
        if (!dirty[static_cast<std::size_t>(n)]) {
            dirty[static_cast<std::size_t>(n)] = 1;
            dirty_nodes.push_back(n);
        }
    }

    // The cells of the changed nodes that are leaves now, matched against the node's previous
    // cells by vertex triple and green flag as the full form matches; the rest are added.
    LeafMesh cand;
    for (const int n : dirty_nodes)
        if (f.isLeaf(n))
            f.appendLeafCells(n, cand);
    const int ncand = static_cast<int>(cand.node.size());
    std::vector<int> cand_old(static_cast<std::size_t>(ncand), -1);
    std::vector<int> cand_added(static_cast<std::size_t>(ncand), -1);
    LeafMesh added;
    for (int i = 0; i < ncand; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const int n = cand.node[ui];
        const bool green = cand.green[ui] != 0;
        for (const int c : prev.cells_of_node[static_cast<std::size_t>(n)]) {
            if (c < 0 || (prev.level[static_cast<std::size_t>(c)] < 0) != green)
                continue;
            if (prev.mesh.cell_vertex(c, 0) == cand.tri[ui * 3] &&
                prev.mesh.cell_vertex(c, 1) == cand.tri[ui * 3 + 1] &&
                prev.mesh.cell_vertex(c, 2) == cand.tri[ui * 3 + 2]) {
                cand_old[ui] = c;
                break;
            }
        }
        if (cand_old[ui] >= 0)
            continue;
        cand_added[ui] = static_cast<int>(added.node.size());
        for (int k = 0; k < 3; ++k)
            added.tri.push_back(cand.tri[ui * 3 + static_cast<std::size_t>(k)]);
        added.base_cell.push_back(cand.base_cell[ui]);
        added.node.push_back(n);
        added.level.push_back(cand.level[ui]);
        added.green.push_back(cand.green[ui]);
    }
    const CellOverlaps add_ov = f.overlaps(added);

    // The cells before the sort: the kept previous cells in their order (a green pair stays
    // adjacent and in order), then the candidates in emission order. Keys are unique across
    // leaves and a pair never straddles the two blocks, so the stable sort gives the canonical
    // order the full form gives.
    std::vector<int> item_old, item_added;
    item_old.reserve(static_cast<std::size_t>(no) + static_cast<std::size_t>(ncand));
    item_added.reserve(item_old.capacity());
    for (int c = 0; c < no; ++c)
        if (!dirty[static_cast<std::size_t>(prev.leaf.node[static_cast<std::size_t>(c)])]) {
            item_old.push_back(c);
            item_added.push_back(-1);
        }
    for (int i = 0; i < ncand; ++i) {
        item_old.push_back(cand_old[static_cast<std::size_t>(i)]);
        item_added.push_back(cand_added[static_cast<std::size_t>(i)]);
    }
    const int nc = static_cast<int>(item_old.size());
    std::vector<int> key(static_cast<std::size_t>(nc));
    for (int i = 0; i < nc; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        key[ui] = item_old[ui] >= 0 ? firstAuthored(prev.overlaps, item_old[ui])
                                    : firstAuthored(add_ov, item_added[ui]);
    }
    const std::vector<int> order = stableOrderByKey(key);

    RunMeshDelta d;
    d.leaf.vx = prev.leaf.vx;
    d.leaf.vy = prev.leaf.vy;
    d.leaf.vz = prev.leaf.vz;
    d.leaf.leaf_vertex = prev.leaf.leaf_vertex;
    d.leaf.tri.reserve(static_cast<std::size_t>(nc) * 3);
    d.leaf.base_cell.reserve(static_cast<std::size_t>(nc));
    d.leaf.node.reserve(static_cast<std::size_t>(nc));
    d.leaf.level.reserve(static_cast<std::size_t>(nc));
    d.leaf.green.reserve(static_cast<std::size_t>(nc));
    d.overlaps.offset.reserve(static_cast<std::size_t>(nc) + 1);
    d.overlaps.authored.reserve(prev.overlaps.authored.size() + add_ov.authored.size());
    d.overlaps.fraction.reserve(d.overlaps.authored.capacity());
    d.overlaps.offset.push_back(0);
    d.old_of_new.resize(static_cast<std::size_t>(nc));
    d.new_of_old.assign(static_cast<std::size_t>(no), -1);
    for (int p = 0; p < nc; ++p) {
        const auto ui = static_cast<std::size_t>(order[static_cast<std::size_t>(p)]);
        const int c = item_old[ui];
        const bool kept = c >= 0;
        const LeafMesh& lsrc = kept ? prev.leaf : added;
        const auto row = static_cast<std::size_t>(kept ? c : item_added[ui]);
        for (int k = 0; k < 3; ++k)
            d.leaf.tri.push_back(lsrc.tri[row * 3 + static_cast<std::size_t>(k)]);
        d.leaf.base_cell.push_back(lsrc.base_cell[row]);
        d.leaf.node.push_back(lsrc.node[row]);
        d.leaf.level.push_back(lsrc.level[row]);
        d.leaf.green.push_back(lsrc.green[row]);
        const CellOverlaps& osrc = kept ? prev.overlaps : add_ov;
        for (int e = osrc.offset[row]; e < osrc.offset[row + 1]; ++e) {
            d.overlaps.authored.push_back(osrc.authored[static_cast<std::size_t>(e)]);
            d.overlaps.fraction.push_back(osrc.fraction[static_cast<std::size_t>(e)]);
        }
        d.overlaps.offset.push_back(static_cast<int>(d.overlaps.authored.size()));
        d.old_of_new[static_cast<std::size_t>(p)] = c;
        if (kept)
            d.new_of_old[static_cast<std::size_t>(c)] = p;
        else
            ++d.n_added;
    }
    for (const int p : d.new_of_old)
        if (p < 0)
            ++d.n_removed;
    return d;
}

RunMesh updateRunMesh(const RunMesh& prev, const RefinementForest& f, const MeshData& a,
                      std::span<const std::uint8_t> pinned_a, RunMeshDelta d, bool mean_bed) {
    RunMeshScratch scratch;
    return updateRunMesh(prev, f, a, pinned_a, std::move(d), scratch, mean_bed);
}

RunMesh updateRunMesh(const RunMesh& prev, const RefinementForest& f, const MeshData& a,
                      std::span<const std::uint8_t> pinned_a, RunMeshDelta d,
                      RunMeshScratch& scratch, bool mean_bed) {
    const int na = a.n_cells();
    const int nc = static_cast<int>(d.leaf.tri.size() / 3);
    const int no = prev.mesh.n_cells();
    if (d.old_of_new.size() != static_cast<std::size_t>(nc) ||
        d.new_of_old.size() != static_cast<std::size_t>(no) ||
        d.overlaps.offset.size() != static_cast<std::size_t>(nc) + 1)
        throw std::invalid_argument("updateRunMesh: the delta is not against this run mesh");
    if (pinned_a.size() != static_cast<std::size_t>(na))
        throw std::invalid_argument("updateRunMesh: one pinned flag per authored cell is required");
    const MeshData& pm = prev.mesh;
    const std::vector<int>& n2o = d.old_of_new;
    const std::vector<int>& o2n = d.new_of_old;

    RunMesh r;
    r.leaf = std::move(d.leaf);
    r.overlaps = std::move(d.overlaps);
    const LeafMesh& lm = r.leaf;
    const CellOverlaps& ov = r.overlaps;
    MeshData& m = r.mesh;
    copyVertices(m, a);

    // Cells: an unchanged cell's rows copied from the previous cell (its neighbors remapped;
    // -1 where the neighbor was removed, paired below), an added cell's computed as the full
    // build computes them.
    m.resize_triangles(nc);
    m.size_neighbours();
    m.size_geometry();
    r.level.resize(static_cast<std::size_t>(nc));
    r.pinned.assign(static_cast<std::size_t>(nc), 0);
    r.cells_of_node.assign(static_cast<std::size_t>(f.nodeCount()), {-1, -1});
    bool identity = nc == na;
    const auto k4 = static_cast<std::size_t>(kMaxCellVerts);
    const auto cellHeader = [&](int p) {
        const auto up = static_cast<std::size_t>(p);
        const int v0 = lm.tri[up * 3], v1 = lm.tri[up * 3 + 1], v2 = lm.tri[up * 3 + 2];
        m.set_triangle(p, v0, v1, v2);
        r.level[up] = lm.green[up] ? static_cast<std::int8_t>(-(lm.level[up] + 1)) : lm.level[up];
        auto& cells = r.cells_of_node[static_cast<std::size_t>(lm.node[up])];
        (cells[0] < 0 ? cells[0] : cells[1]) = p;
        if (identity &&
            (a.cell_vertex(p, 0) != v0 || a.cell_vertex(p, 1) != v1 || a.cell_vertex(p, 2) != v2))
            identity = false;
    };
    for (int p = 0; p < nc;) {
        const auto up = static_cast<std::size_t>(p);
        const int c = n2o[up];
        if (c < 0) {
            cellHeader(p);
            r.pinned[up] = cellColumns(m, p, a, ov, pinned_a);
            computeCellGeometry(m, p);
            if (mean_bed)
                coveredBed(m, p, a, ov);
            computeEdgeGeometry(m, p);
            ++p;
            continue;
        }
        // L unchanged cells c .. c+L-1 that stay p .. p+L-1: each dense column in one copy; the
        // lazy columns and the neighbors (remapped) cell by cell.
        int L = 1;
        while (p + L < nc && n2o[static_cast<std::size_t>(p + L)] == c + L)
            ++L;
        const auto uc = static_cast<std::size_t>(c), uL = static_cast<std::size_t>(L);
        const auto run = [&](const auto& from, auto& to) {
            std::copy_n(from.begin() + static_cast<std::ptrdiff_t>(uc), L,
                        to.begin() + static_cast<std::ptrdiff_t>(up));
        };
        run(pm.mannings_n, m.mannings_n);
        run(pm.tri_init_depth, m.tri_init_depth);
        run(pm.tri_coupled_node, m.tri_coupled_node);
        run(pm.tri_coupling_cd, m.tri_coupling_cd);
        run(pm.tri_coupling_area, m.tri_coupling_area);
        run(pm.tri_area, m.tri_area);
        run(pm.tri_cx, m.tri_cx);
        run(pm.tri_cy, m.tri_cy);
        run(pm.tri_cz, m.tri_cz);
        run(prev.pinned, r.pinned);
        const auto slots = [&](const auto& from, auto& to) {
            std::copy_n(from.begin() + static_cast<std::ptrdiff_t>(uc * k4),
                        static_cast<std::ptrdiff_t>(uL * k4),
                        to.begin() + static_cast<std::ptrdiff_t>(up * k4));
        };
        slots(pm.edge_conveyance, m.edge_conveyance);
        slots(pm.edge_length, m.edge_length);
        slots(pm.edge_nx, m.edge_nx);
        slots(pm.edge_ny, m.edge_ny);
        for (int i = 0; i < L; ++i) {
            const int pi = p + i, ci = c + i;
            const auto upi = static_cast<std::size_t>(pi), uci = static_cast<std::size_t>(ci);
            cellHeader(pi);
            if (std::isfinite(pm.tri_init_hgl[uci]))
                m.tri_init_hgl.set(upi, pm.tri_init_hgl[uci]);
            m.tri_init_u.set(upi, pm.tri_init_u[uci]);
            m.tri_init_v.set(upi, pm.tri_init_v[uci]);
            m.tri_tag.set(upi, pm.tri_tag[uci]);
            m.tri_coupled_node_name.set(upi, pm.tri_coupled_node_name[uci]);
            for (int k = 0; k < 3; ++k) {
                const int nb = pm.cell_neighbour(ci, k);
                m.cell_nbr[static_cast<std::size_t>(MeshData::slot(pi, k))] =
                    nb >= 0 ? o2n[static_cast<std::size_t>(nb)] : -1;
            }
        }
        p += L;
    }
    r.identity = identity;

    // Neighbors across the changed edges: every edge of an added cell and each edge of an
    // unchanged cell whose previous neighbor was removed, paired by vertex pair. A conforming
    // mesh shares each interior edge between two cells, so this is the relation
    // fillCellNeighbours computes and the table is the full build's.
    struct Rec {
        int lo, hi, cell, k;
    };
    std::vector<Rec> recs;
    for (int p = 0; p < nc; ++p) {
        const int c = n2o[static_cast<std::size_t>(p)];
        for (int k = 0; k < 3; ++k) {
            if (c >= 0 && (pm.cell_neighbour(c, k) < 0 ||
                           m.cell_nbr[static_cast<std::size_t>(MeshData::slot(p, k))] >= 0))
                continue;
            int va, vb;
            m.cell_edge_vertices(p, k, va, vb);
            recs.push_back({std::min(va, vb), std::max(va, vb), p, k});
        }
    }
    std::sort(recs.begin(), recs.end(), [](const Rec& x, const Rec& y) {
        return x.lo != y.lo ? x.lo < y.lo : x.hi != y.hi ? x.hi < y.hi : x.cell < y.cell;
    });
    for (std::size_t i = 0; i + 1 < recs.size(); ++i) {
        const Rec& x = recs[i];
        const Rec& y = recs[i + 1];
        if (x.lo != y.lo || x.hi != y.hi)
            continue;
        m.cell_nbr[static_cast<std::size_t>(MeshData::slot(x.cell, x.k))] = y.cell;
        m.cell_nbr[static_cast<std::size_t>(MeshData::slot(y.cell, y.k))] = x.cell;
        ++i;
    }

    // Authored cell -> run cell: kept through the map where the run cell is unchanged, decided
    // among the added cells (the competition for an authored cell is among the cells of one
    // leaf, all unchanged or all added) as the full build decides it.
    r.run_of_authored.assign(static_cast<std::size_t>(na), -1);
    for (int ac = 0; ac < na; ++ac) {
        const int co = prev.run_of_authored[static_cast<std::size_t>(ac)];
        if (co >= 0)
            r.run_of_authored[static_cast<std::size_t>(ac)] = o2n[static_cast<std::size_t>(co)];
    }
    std::vector<double>& best = scratch.best;
    best.assign(static_cast<std::size_t>(na), -1.0);
    for (int p = 0; p < nc; ++p)
        if (n2o[static_cast<std::size_t>(p)] < 0)
            scoreRunCell(r, a, p, best);
    for (int ac = 0; ac < na; ++ac)
        if (r.run_of_authored[static_cast<std::size_t>(ac)] < 0)
            throw std::logic_error("RunMesh: authored cell " + std::to_string(ac) +
                                   " is under no run cell");
    copyCellRows(r, a);

    // Vertex stencils: a vertex is touched when a cell of its previous or new triangle list
    // changed; the untouched copy their rows (indices remapped, weights unchanged), the touched
    // are recomputed from the new triangle list in increasing cell order, as the full build.
    const int nv = m.n_vertices();
    std::vector<std::uint8_t>& touched = scratch.touched;
    touched.assign(static_cast<std::size_t>(nv), 0);
    for (int c = 0; c < no; ++c)
        if (o2n[static_cast<std::size_t>(c)] < 0)
            for (int k = 0; k < 3; ++k)
                touched[static_cast<std::size_t>(pm.cell_vertex(c, k))] = 1;
    for (int p = 0; p < nc; ++p)
        if (n2o[static_cast<std::size_t>(p)] < 0)
            for (int k = 0; k < 3; ++k)
                touched[static_cast<std::size_t>(m.cell_vertex(p, k))] = 1;
    std::vector<int>& vt_ptr = scratch.vt_ptr;
    vt_ptr.assign(static_cast<std::size_t>(nv) + 1, 0);
    for (int p = 0; p < nc; ++p)
        for (int k = 0; k < 3; ++k) {
            const auto v = static_cast<std::size_t>(m.cell_vertex(p, k));
            if (touched[v])
                ++vt_ptr[v + 1];
        }
    for (int b = 0; b < nv; ++b)
        vt_ptr[static_cast<std::size_t>(b) + 1] += vt_ptr[static_cast<std::size_t>(b)];
    std::vector<int>& vt_idx = scratch.vt_idx;
    vt_idx.resize(static_cast<std::size_t>(vt_ptr[static_cast<std::size_t>(nv)]));
    std::vector<int>& cursor = scratch.cursor;
    cursor.assign(vt_ptr.begin(), vt_ptr.end() - 1);
    for (int p = 0; p < nc; ++p)
        for (int k = 0; k < 3; ++k) {
            const auto v = static_cast<std::size_t>(m.cell_vertex(p, k));
            if (touched[v])
                vt_idx[static_cast<std::size_t>(cursor[v]++)] = p;
        }
    m.vert_stencil_ptr.resize(static_cast<std::size_t>(nv) + 1);
    m.vert_stencil_idx.clear();
    m.vert_stencil_wt.clear();
    m.vert_stencil_idx.reserve(static_cast<std::size_t>(nc) * 3);
    m.vert_stencil_wt.reserve(static_cast<std::size_t>(nc) * 3);
    std::vector<double> weights;
    for (int b = 0; b < nv; ++b) {
        const auto ub = static_cast<std::size_t>(b);
        m.vert_stencil_ptr[ub] = static_cast<int>(m.vert_stencil_idx.size());
        if (!touched[ub]) {
            for (int e = pm.vert_stencil_ptr[ub]; e < pm.vert_stencil_ptr[ub + 1]; ++e) {
                const int t =
                    o2n[static_cast<std::size_t>(pm.vert_stencil_idx[static_cast<std::size_t>(e)])];
                if (t < 0)
                    throw std::logic_error("RunMesh: an untouched vertex lost a cell");
                m.vert_stencil_idx.push_back(t);
                m.vert_stencil_wt.push_back(pm.vert_stencil_wt[static_cast<std::size_t>(e)]);
            }
            continue;
        }
        const int M = vt_ptr[ub + 1] - vt_ptr[ub];
        if (M == 0)
            continue;
        const int* tris = vt_idx.data() + vt_ptr[ub];
        vertexStencilWeights(m, b, std::span<const int>(tris, static_cast<std::size_t>(M)),
                             weights);
        for (int i = 0; i < M; ++i) {
            m.vert_stencil_idx.push_back(tris[i]);
            m.vert_stencil_wt.push_back(weights[static_cast<std::size_t>(i)]);
        }
    }
    m.vert_stencil_ptr[static_cast<std::size_t>(nv)] = static_cast<int>(m.vert_stencil_idx.size());
    return r;
}

void runCellMaps(const RunMesh& from, const RunMesh& to, std::vector<int>& old_of_new,
                 std::vector<int>& new_of_old) {
    if (from.cells_of_node.size() != to.cells_of_node.size())
        throw std::invalid_argument("runCellMaps: the run meshes are of different forests");
    const int no = from.mesh.n_cells(), nn = to.mesh.n_cells();
    old_of_new.assign(static_cast<std::size_t>(nn), -1);
    new_of_old.assign(static_cast<std::size_t>(no), -1);
    for (int n = 0; n < nn; ++n) {
        const auto un = static_cast<std::size_t>(n);
        const bool green = to.level[un] < 0;
        for (const int o : from.cells_of_node[static_cast<std::size_t>(to.leaf.node[un])]) {
            if (o < 0 || (from.level[static_cast<std::size_t>(o)] < 0) != green)
                continue;
            if (from.mesh.cell_vertex(o, 0) == to.mesh.cell_vertex(n, 0) &&
                from.mesh.cell_vertex(o, 1) == to.mesh.cell_vertex(n, 1) &&
                from.mesh.cell_vertex(o, 2) == to.mesh.cell_vertex(n, 2)) {
                old_of_new[un] = o;
                new_of_old[static_cast<std::size_t>(o)] = n;
                break;
            }
        }
    }
}

bool familyMayCoarsen(const RefinementForest& f, const RunMesh& run, const MeshData& a, int parent,
                      int min_level, std::string* why) {
    const auto fail = [&](const std::string& what) {
        if (why)
            *why = what;
        return false;
    };
    if (parent < 0 || parent >= f.nodeCount() || f.isLeaf(parent))
        return fail("not a split node");
    const int first = f.firstChild(parent);
    if (first < 0)
        return fail("no children");
    for (int c = 0; c < 4; ++c)
        if (!f.isLeaf(first + c))
            return fail("a child is split");
    if (f.level(parent) < min_level)
        return fail("the parent is below AMR_MIN_LEVEL");
    const auto cellsOf = [&](int node) {
        return run.cells_of_node[static_cast<std::size_t>(node)];
    };
    for (int c = 0; c < 4; ++c)
        for (const int cell : cellsOf(first + c))
            if (cell >= 0 && run.pinned[static_cast<std::size_t>(cell)])
                return fail("a child is pinned");
    for (int k = 0; k < 3; ++k) {
        const int o = f.leafAcross(parent, k);
        if (o < 0)
            continue;
        for (const int cell : cellsOf(o))
            if (cell >= 0 && run.pinned[static_cast<std::size_t>(cell)])
                return fail("the neighbor across edge " + std::to_string(k) +
                            " is pinned and would lose its green split");
    }
    int a0 = -1;
    for (int c = 0; c < 4; ++c)
        for (const int cell : cellsOf(first + c)) {
            if (cell < 0)
                continue;
            const auto ci = static_cast<std::size_t>(cell);
            for (int e = run.overlaps.offset[ci]; e < run.overlaps.offset[ci + 1]; ++e) {
                const int ac = run.overlaps.authored[static_cast<std::size_t>(e)];
                if (a0 < 0) {
                    a0 = ac;
                    continue;
                }
                const auto ai = static_cast<std::size_t>(ac), bi = static_cast<std::size_t>(a0);
                if (a.mannings_n[ai] != a.mannings_n[bi])
                    return fail("the children differ in Manning n");
                if (a.tri_tag[ai] != a.tri_tag[bi])
                    return fail("the children differ in tag");
            }
        }
    if (why)
        why->clear();
    return true;
}

std::vector<std::uint8_t> haloByDistance(const MeshData& mesh, std::span<const std::uint8_t> front,
                                         double reach) {
    const std::vector<double> each(static_cast<std::size_t>(mesh.n_cells()), reach);
    return haloByDistance(mesh, front, each);
}

std::vector<std::uint8_t> haloByDistance(const MeshData& mesh, std::span<const std::uint8_t> front,
                                         std::span<const double> reach) {
    const int nc = mesh.n_cells();
    std::vector<std::uint8_t> in(static_cast<std::size_t>(nc), 0);
    // left[c]: the most distance any front cell's wave has left on reaching the side of c it
    // enters by; a front cell and its first ring start with that front cell's whole reach.
    std::vector<double> left(static_cast<std::size_t>(nc),
                             -std::numeric_limits<double>::infinity());
    using Item = std::pair<double, int>;
    std::priority_queue<Item> heap; // the wave with the most distance left first
    const auto offer = [&](int c, double budget) {
        const auto uc = static_cast<std::size_t>(c);
        in[uc] = 1;
        if (budget > left[uc]) {
            left[uc] = budget;
            heap.emplace(budget, c);
        }
    };
    for (int c = 0; c < nc; ++c) {
        if (c >= static_cast<int>(front.size()) || !front[static_cast<std::size_t>(c)])
            continue;
        const double r =
            c < static_cast<int>(reach.size()) && reach[static_cast<std::size_t>(c)] > 0.0
                ? reach[static_cast<std::size_t>(c)]
                : 0.0;
        offer(c, r);
        for (int k = 0; k < mesh.cell_vertex_count(c); ++k) {
            const int nb = mesh.cell_neighbour(c, k);
            if (nb >= 0)
                offer(nb, r);
        }
    }
    while (!heap.empty()) {
        const auto [b, c] = heap.top();
        heap.pop();
        const auto uc = static_cast<std::size_t>(c);
        if (b < left[uc])
            continue; // a wave with more left reached c after this entry was queued
        const double through = b - std::sqrt(mesh.tri_area[uc]);
        if (through < 0.0)
            continue;
        for (int k = 0; k < mesh.cell_vertex_count(c); ++k) {
            const int nb = mesh.cell_neighbour(c, k);
            if (nb >= 0 && through > left[static_cast<std::size_t>(nb)])
                offer(nb, through);
        }
    }
    return in;
}

} // namespace openswmm::twoD

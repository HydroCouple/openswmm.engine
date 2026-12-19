// SPDX-License-Identifier: Apache-2.0
#ifndef OPENSWMM_TESTS_2D_AMR_FIXTURES_HPP
#define OPENSWMM_TESTS_2D_AMR_FIXTURES_HPP
/**
 * @file amr_fixtures.hpp
 * @brief Shared fixtures of the AMR A3' tests: a jittered grid, a mesher-like attached forest
 * with three levels and green halves, the authored MeshData of such a forest with per-cell
 * columns, and the decorations (coupling, conveyance, boundaries) that pin cells.
 */
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "2d/data/BoundaryData.hpp"
#include "2d/data/MeshData.hpp"
#include "2d/mesh/MeshBuilder.hpp"
#include "2d/mesh/RefinementForest.hpp"
#include "2d/mesh/RunMesh.hpp"

namespace openswmm::twoD::amr_fixtures {

struct Base {
    std::vector<double> vx, vy, vz;
    std::vector<int> tri;
};

/// nx x ny squares of side 10 cut into two triangles with alternating diagonals; interior
/// vertices jittered (fixed seed), so the triangles are not similar.
inline Base grid(int nx, int ny, double jitter, unsigned seed = 11) {
    Base b;
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> d(-jitter, jitter);
    for (int j = 0; j <= ny; ++j)
        for (int i = 0; i <= nx; ++i) {
            const bool inner = i > 0 && i < nx && j > 0 && j < ny;
            b.vx.push_back(10.0 * i + (inner ? d(rng) : 0.0));
            b.vy.push_back(10.0 * j + (inner ? d(rng) : 0.0));
            b.vz.push_back(0.02 * b.vx.back() - 0.01 * b.vy.back() + 3.0);
        }
    const auto id = [nx](int i, int j) { return j * (nx + 1) + i; };
    for (int j = 0; j < ny; ++j)
        for (int i = 0; i < nx; ++i) {
            const int a = id(i, j), c = id(i + 1, j), e = id(i + 1, j + 1), f = id(i, j + 1);
            if ((i + j) % 2 == 0)
                b.tri.insert(b.tri.end(), {a, c, e, a, e, f});
            else
                b.tri.insert(b.tri.end(), {a, c, f, c, e, f});
        }
    return b;
}

inline double bumpyZ(double x, double y, double za, double zb) {
    return 0.5 * (za + zb) + 0.05 * std::sin(0.7 * x) * std::cos(0.3 * y) + 0.02;
}

inline bool inside(const RefinementForest& f, int n, double x, double y) {
    const auto t = f.nodeVertices(n);
    const double ax = f.vertexX(t[0]), ay = f.vertexY(t[0]);
    const double bx = f.vertexX(t[1]), by = f.vertexY(t[1]);
    const double cx = f.vertexX(t[2]), cy = f.vertexY(t[2]);
    const double s = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
    const double w0 = ((bx - x) * (cy - y) - (cx - x) * (by - y)) / s;
    const double w1 = ((cx - x) * (ay - y) - (ax - x) * (cy - y)) / s;
    return w0 >= -1e-12 && w1 >= -1e-12 && 1.0 - w0 - w1 >= -1e-12;
}

inline int leafAt(const RefinementForest& f, double x, double y) {
    for (const int n : f.leaves())
        if (inside(f, n, x, y))
            return n;
    return -1;
}

/// Three levels of local refinement with green halves, written out and attached again: the
/// forest the engine holds for a mesher-built model.
inline RefinementForest attachedMesherForest(const Base& b,
                                             RefinementForest::MidpointZ z = &bumpyZ) {
    RefinementForest built(b.vx, b.vy, b.vz, b.tri, std::move(z));
    const double spots[][2] = {{31.3, 24.7}, {5.0, 35.0}, {52.0, 8.0}, {44.0, 36.0}};
    for (int pass = 0; pass < 3; ++pass)
        for (const auto& s : spots) {
            const int marked[] = {leafAt(built, s[0], s[1])};
            built.refine(marked);
        }
    const LeafMesh lm = built.leafMesh();
    const RefinementRows rows = built.rows(lm);
    return RefinementForest(lm.vx, lm.vy, lm.vz, rows.base, rows.split);
}

/// The authored MeshData of an attached forest: its leaf mesh (vertex ids are the forest's),
/// with per-cell columns that vary by base cell (so families are homogeneous) and by cell (so
/// the area-weighted columns are exercised).
inline MeshData authoredOf(const RefinementForest& f) {
    const LeafMesh lm = f.leafMesh();
    MeshData a;
    const int nv = static_cast<int>(lm.vx.size());
    const int nc = static_cast<int>(lm.tri.size() / 3);
    a.resize_vertices(nv);
    a.vx = lm.vx;
    a.vy = lm.vy;
    a.vz = lm.vz;
    a.resize_triangles(nc);
    for (int c = 0; c < nc; ++c) {
        const auto ci = static_cast<std::size_t>(c);
        a.set_triangle(c, lm.tri[ci * 3], lm.tri[ci * 3 + 1], lm.tri[ci * 3 + 2]);
        const int base = lm.base_cell[ci];
        a.mannings_n[ci] = 0.02 + 0.005 * (base % 4);
        a.tri_tag.set(ci, "b" + std::to_string(base % 3));
        a.tri_init_depth[ci] = 0.1 + 0.001 * c;
        a.tri_init_u.set(ci, 0.01 * (c % 3));
        a.tri_init_v.set(ci, -0.02 * (c % 2));
        if (c % 5 == 0)
            a.tri_init_hgl.set(ci, 5.0 + 0.001 * c);
    }
    buildMeshTopology(a);
    return a;
}

inline bool exteriorCell(const MeshData& a, int c) {
    for (int k = 0; k < 3; ++k)
        if (a.cell_neighbour(c, k) < 0)
            return true;
    return false;
}

inline bool hullVertex(const MeshData& a, int v) {
    for (int c = 0; c < a.n_cells(); ++c)
        for (int k = 0; k < 3; ++k)
            if (a.cell_vertex(c, k) == v && a.cell_neighbour(c, k) < 0)
                return true;
    for (int c = 0; c < a.n_cells(); ++c)
        for (int k = 0; k < 3; ++k)
            if (a.cell_vertex(c, (k + 1) % 3) == v && a.cell_neighbour(c, k) < 0)
                return true;
    return false;
}

struct Decor {
    int coupled_cell = -1, coupled_vertex = -1, conveyance_cell = -1;
    int stage_cell = -1, drag_cell = -1;
};

/// Couple one interior cell and one interior vertex, give one interior cell an edge conveyance
/// factor, and one exterior edge a stage boundary, another a wall drag.
inline Decor decorate(MeshData& a, BoundaryData& b) {
    Decor d;
    b.resize(a.n_cells() * kMaxCellVerts);
    for (int c = 0; c < a.n_cells() && (d.coupled_cell < 0 || d.conveyance_cell < 0); ++c) {
        if (exteriorCell(a, c))
            continue;
        if (d.coupled_cell < 0) {
            d.coupled_cell = c;
            continue;
        }
        bool touches = false;
        for (int k = 0; k < 3; ++k)
            touches = touches || a.cell_neighbour(c, k) == d.coupled_cell;
        if (!touches)
            d.conveyance_cell = c;
    }
    for (int v = 0; v < a.n_vertices() && d.coupled_vertex < 0; ++v) {
        if (hullVertex(a, v))
            continue;
        bool near = false;
        for (int k = 0; k < 3; ++k)
            near = near || a.cell_vertex(d.coupled_cell, k) == v ||
                   a.cell_vertex(d.conveyance_cell, k) == v;
        if (!near)
            d.coupled_vertex = v;
    }
    for (int c = 0; c < a.n_cells() && (d.stage_cell < 0 || d.drag_cell < 0); ++c)
        for (int k = 0; k < 3; ++k) {
            if (a.cell_neighbour(c, k) >= 0)
                continue;
            const auto slot = static_cast<std::size_t>(c * kMaxCellVerts + k);
            if (d.stage_cell < 0) {
                d.stage_cell = c;
                b.edge_bc_type[slot] = static_cast<int8_t>(BoundaryType::SPECIFIED_STAGE);
                b.edge_bc_head[slot] = 4.0;
            } else if (d.drag_cell < 0 && c != d.stage_cell) {
                d.drag_cell = c;
                b.edge_wall_drag[slot] = 0.1;
            }
            break;
        }
    a.tri_coupled_node[static_cast<std::size_t>(d.coupled_cell)] = 3;
    a.tri_coupling_cd[static_cast<std::size_t>(d.coupled_cell)] = 0.7;
    a.tri_coupling_area[static_cast<std::size_t>(d.coupled_cell)] = 2.0;
    a.vert_coupled_node[static_cast<std::size_t>(d.coupled_vertex)] = 5;
    a.edge_conveyance[static_cast<std::size_t>(d.conveyance_cell * kMaxCellVerts)] = 0.5;
    return d;
}

inline double area(const MeshData& m, int c) {
    return m.tri_area[static_cast<std::size_t>(c)];
}

inline bool sameTriple(const MeshData& x, int cx, const MeshData& y, int cy) {
    for (int k = 0; k < 3; ++k)
        if (x.cell_vertex(cx, k) != y.cell_vertex(cy, k))
            return false;
    return true;
}

inline std::vector<int> eligibleFamilies(const RefinementForest& f, const RunMesh& run,
                                         const MeshData& a, int min_level = 0) {
    std::vector<int> out;
    for (const int p : f.coarsenableParents())
        if (familyMayCoarsen(f, run, a, p, min_level))
            out.push_back(p);
    return out;
}

} // namespace openswmm::twoD::amr_fixtures

#endif // OPENSWMM_TESTS_2D_AMR_FIXTURES_HPP

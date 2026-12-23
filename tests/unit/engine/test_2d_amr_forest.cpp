// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_2d_amr_forest.cpp
 * @brief RefinementForest, the red-green refinement of an all-triangle mesh (AMR phase A1 of
 * plans/2D_ADAPTIVE_MESH_REFINEMENT_PLAN_2026-11-12.md): geometry only, no solver.
 *
 * Every leaf mesh is checked for: a valid MeshData (buildMeshTopology + validateMesh); no hanging
 * vertex (an edge used by one leaf lies on the authored boundary); the authored area and
 * orientation; 2:1 balance across shared edges; each leaf inside its authored cell; and the
 * smallest angle. Red children are similar to their parent and a green half is a median split of
 * a red-family triangle, so no leaf angle can be smaller than the smallest angle among the
 * authored triangles and their median splits: the test asserts that exact bound and prints the
 * ratio of the smallest leaf angle to the smallest authored one.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "2d/data/MeshData.hpp"
#include "2d/mesh/MeshBuilder.hpp"
#include "2d/mesh/RefinementForest.hpp"

using namespace openswmm::twoD;

namespace {

struct Base {
    std::vector<double> vx, vy, vz;
    std::vector<int> tri;
    int cells() const { return static_cast<int>(tri.size() / 3); }
};

/// nx x ny squares of side 10, each cut into two triangles with alternating diagonals; interior
/// vertices moved by up to `jitter` in x and y (fixed seed), so the triangles are not similar.
Base grid(int nx, int ny, double jitter, unsigned seed = 7) {
    Base b;
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> d(-jitter, jitter);
    for (int j = 0; j <= ny; ++j)
        for (int i = 0; i <= nx; ++i) {
            const bool inner = i > 0 && i < nx && j > 0 && j < ny;
            const double x = 10.0 * i + (inner ? d(rng) : 0.0);
            const double y = 10.0 * j + (inner ? d(rng) : 0.0);
            b.vx.push_back(x);
            b.vy.push_back(y);
            b.vz.push_back(0.02 * x - 0.01 * y + 3.0);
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

RefinementForest forestOf(const Base& b, RefinementForest::MidpointZ z = {}) {
    return RefinementForest(b.vx, b.vy, b.vz, b.tri, std::move(z));
}

double signedArea(const std::vector<double>& x, const std::vector<double>& y, int a, int b, int c) {
    const auto A = static_cast<std::size_t>(a), B = static_cast<std::size_t>(b),
               C = static_cast<std::size_t>(c);
    return 0.5 * ((x[B] - x[A]) * (y[C] - y[A]) - (x[C] - x[A]) * (y[B] - y[A]));
}

double minAngle(double ax, double ay, double bx, double by, double cx, double cy) {
    const auto angle = [](double px, double py, double qx, double qy, double rx, double ry) {
        const double ux = qx - px, uy = qy - py, wx = rx - px, wy = ry - py;
        return std::atan2(std::abs(ux * wy - uy * wx), ux * wx + uy * wy);
    };
    return std::min({angle(ax, ay, bx, by, cx, cy), angle(bx, by, cx, cy, ax, ay),
                     angle(cx, cy, ax, ay, bx, by)});
}

/// The smallest angle a leaf may have: over every authored triangle and its three median splits.
double angleBound(const Base& b, double* base_min = nullptr) {
    double bound = 10.0, smallest = 10.0;
    for (int c = 0; c < b.cells(); ++c) {
        const auto* t = &b.tri[static_cast<std::size_t>(c) * 3];
        double px[3], py[3];
        for (int k = 0; k < 3; ++k) {
            px[k] = b.vx[static_cast<std::size_t>(t[k])];
            py[k] = b.vy[static_cast<std::size_t>(t[k])];
        }
        const double own = minAngle(px[0], py[0], px[1], py[1], px[2], py[2]);
        smallest = std::min(smallest, own);
        bound = std::min(bound, own);
        for (int k = 0; k < 3; ++k) {
            const int p = k, q = (k + 1) % 3, o = (k + 2) % 3;
            const double mx = 0.5 * (px[p] + px[q]), my = 0.5 * (py[p] + py[q]);
            bound = std::min({bound, minAngle(px[p], py[p], mx, my, px[o], py[o]),
                              minAngle(mx, my, px[q], py[q], px[o], py[o])});
        }
    }
    if (base_min)
        *base_min = smallest;
    return bound;
}

bool insideTriangle(const Base& b, int cell, double x, double y) {
    const auto* t = &b.tri[static_cast<std::size_t>(cell) * 3];
    const double s = signedArea(b.vx, b.vy, t[0], t[1], t[2]) > 0.0 ? 1.0 : -1.0;
    for (int k = 0; k < 3; ++k) {
        const auto P = static_cast<std::size_t>(t[k]), Q = static_cast<std::size_t>(t[(k + 1) % 3]);
        const double cross =
            (b.vx[Q] - b.vx[P]) * (y - b.vy[P]) - (b.vy[Q] - b.vy[P]) * (x - b.vx[P]);
        if (s * cross < -1e-9)
            return false;
    }
    return true;
}

std::uint64_t edgeKey(int a, int b) {
    return (static_cast<std::uint64_t>(std::min(a, b)) << 32) |
           static_cast<std::uint32_t>(std::max(a, b));
}

/// The leaf-mesh checks listed in the file comment. Returns the smallest leaf angle.
double checkLeafMesh(const Base& b, const LeafMesh& m) {
    const int n = static_cast<int>(m.tri.size() / 3);
    EXPECT_EQ(m.base_cell.size(), static_cast<std::size_t>(n));
    EXPECT_EQ(m.level.size(), static_cast<std::size_t>(n));
    EXPECT_EQ(m.green.size(), static_cast<std::size_t>(n));
    EXPECT_TRUE(std::is_sorted(m.base_cell.begin(), m.base_cell.end()));
    // Base vertices keep their ids and coordinates.
    for (std::size_t v = 0; v < b.vx.size(); ++v) {
        EXPECT_EQ(m.vx[v], b.vx[v]);
        EXPECT_EQ(m.vy[v], b.vy[v]);
        EXPECT_EQ(m.vz[v], b.vz[v]);
    }

    MeshData mesh = leafGeometryMesh(m);
    buildMeshTopology(mesh);
    EXPECT_EQ(validateMesh(mesh), "");

    // Area and orientation, leaf by leaf against the authored cell; each leaf inside it.
    double leaf_area = 0.0, base_area = 0.0;
    for (int c = 0; c < b.cells(); ++c) {
        const auto* t = &b.tri[static_cast<std::size_t>(c) * 3];
        base_area += std::abs(signedArea(b.vx, b.vy, t[0], t[1], t[2]));
    }
    double smallest = 10.0;
    for (int i = 0; i < n; ++i) {
        const auto* t = &m.tri[static_cast<std::size_t>(i) * 3];
        const int base = m.base_cell[static_cast<std::size_t>(i)];
        const auto* bt = &b.tri[static_cast<std::size_t>(base) * 3];
        const double a = signedArea(m.vx, m.vy, t[0], t[1], t[2]);
        const double ab = signedArea(b.vx, b.vy, bt[0], bt[1], bt[2]);
        EXPECT_GT(a * ab, 0.0) << "leaf " << i << " flips orientation";
        leaf_area += std::abs(a);
        const auto X
        = [&](int k) { return m.vx[static_cast<std::size_t>(t[k])]; };
        const auto Y = [&](int k) { return m.vy[static_cast<std::size_t>(t[k])]; };
        EXPECT_TRUE(insideTriangle(b, base, (X(0) + X(1) + X(2)) / 3.0, (Y(0) + Y(1) + Y(2)) / 3.0))
            << "leaf " << i << " outside authored cell " << base;
        smallest = std::min(smallest, minAngle(X(0), Y(0), X(1), Y(1), X(2), Y(2)));
    }
    EXPECT_NEAR(leaf_area, base_area, 1e-12 * base_area);
    EXPECT_GE(smallest, angleBound(b) - 1e-12);

    // Conformity and 2:1: an edge used once lies on an authored boundary edge; an edge used
    // twice joins two leaves at most one level apart.
    std::map<std::uint64_t, std::vector<int>> use;
    for (int i = 0; i < n; ++i)
        for (int k = 0; k < 3; ++k)
            use[edgeKey(m.tri[static_cast<std::size_t>(i * 3 + k)],
                        m.tri[static_cast<std::size_t>(i * 3 + (k + 1) % 3)])]
                .push_back(i);
    std::map<std::uint64_t, int> base_use;
    for (int c = 0; c < b.cells(); ++c)
        for (int k = 0; k < 3; ++k)
            ++base_use[edgeKey(b.tri[static_cast<std::size_t>(c * 3 + k)],
                               b.tri[static_cast<std::size_t>(c * 3 + (k + 1) % 3)])];
    std::vector<std::pair<int, int>> boundary;
    for (const auto& [k, count] : base_use)
        if (count == 1)
            boundary.emplace_back(static_cast<int>(k >> 32), static_cast<int>(k & 0xffffffffu));
    for (const auto& [k, leaves] : use) {
        EXPECT_LE(leaves.size(), 2u); // a non-void function: no ASSERT here
        if (leaves.size() == 2) {
            EXPECT_LE(std::abs(m.level[static_cast<std::size_t>(leaves[0])] -
                               m.level[static_cast<std::size_t>(leaves[1])]),
                      1);
            continue;
        }
        const auto p = static_cast<std::size_t>(k >> 32),
                   q = static_cast<std::size_t>(k & 0xffffffffu);
        bool on_boundary = false;
        for (const auto& [a, c] : boundary) {
            const auto A = static_cast<std::size_t>(a), C = static_cast<std::size_t>(c);
            const double ux = b.vx[C] - b.vx[A], uy = b.vy[C] - b.vy[A];
            const double len2 = ux * ux + uy * uy;
            const auto on = [&](std::size_t v) {
                const double wx = m.vx[v] - b.vx[A], wy = m.vy[v] - b.vy[A];
                const double t = (ux * wx + uy * wy) / len2;
                return std::abs(ux * wy - uy * wx) <= 1e-9 * len2 && t >= -1e-12 && t <= 1 + 1e-12;
            };
            if (on(p) && on(q)) {
                on_boundary = true;
                break;
            }
        }
        EXPECT_TRUE(on_boundary) << "hanging edge " << p << "-" << q;
    }
    return smallest;
}

bool sameMesh(const LeafMesh& a, const LeafMesh& b) {
    return a.vx == b.vx && a.vy == b.vy && a.vz == b.vz && a.tri == b.tri &&
           a.base_cell == b.base_cell && a.level == b.level && a.green == b.green;
}

/// The leaf of `f` whose centroid is nearest (x, y).
int leafNear(const RefinementForest& f, double x, double y) {
    int best = -1;
    double best_d = 1e300;
    for (const int n : f.leaves()) {
        const auto t = f.nodeVertices(n);
        const double cx = (f.vertexX(t[0]) + f.vertexX(t[1]) + f.vertexX(t[2])) / 3.0;
        const double cy = (f.vertexY(t[0]) + f.vertexY(t[1]) + f.vertexY(t[2])) / 3.0;
        const double d = (cx - x) * (cx - x) + (cy - y) * (cy - y);
        if (d < best_d) {
            best_d = d;
            best = n;
        }
    }
    return best;
}

} // namespace

TEST(AmrForest, UnrefinedForestIsTheAuthoredMesh) {
    const Base b = grid(4, 3, 2.0);
    const auto f = forestOf(b);
    EXPECT_EQ(f.baseCellCount(), b.cells());
    const LeafMesh m = f.leafMesh();
    EXPECT_EQ(m.vx, b.vx);
    EXPECT_EQ(m.vy, b.vy);
    EXPECT_EQ(m.vz, b.vz);
    EXPECT_EQ(m.tri, b.tri);
    for (int c = 0; c < b.cells(); ++c) {
        EXPECT_EQ(m.base_cell[static_cast<std::size_t>(c)], c);
        EXPECT_EQ(m.level[static_cast<std::size_t>(c)], 0);
        EXPECT_EQ(m.green[static_cast<std::size_t>(c)], 0);
    }
    checkLeafMesh(b, m);
}

TEST(AmrForest, UniformRefinementQuartersEveryCell) {
    const Base b = grid(4, 3, 2.0);
    auto f = forestOf(b);
    for (int pass = 1; pass <= 2; ++pass) {
        const auto leaves = f.leaves();
        EXPECT_EQ(f.refine(leaves), static_cast<int>(leaves.size()));
        const LeafMesh m = f.leafMesh();
        ASSERT_EQ(m.tri.size() / 3, static_cast<std::size_t>(b.cells()) << (2 * pass));
        EXPECT_EQ(std::count(m.green.begin(), m.green.end(), 1), 0);
        EXPECT_TRUE(std::all_of(m.level.begin(), m.level.end(), [&](auto l) { return l == pass; }));
        checkLeafMesh(b, m);
    }
}

// One interior cell refined: its three neighbors are halved green, nothing else changes.
TEST(AmrForest, OneSplitIsClosedByThreeGreenNeighbors) {
    const Base b = grid(4, 4, 0.0);
    auto f = forestOf(b);
    const int cell = leafNear(f, 21.0, 14.0);
    const int marked[] = {cell};
    EXPECT_EQ(f.refine(marked), 1);
    const LeafMesh m = f.leafMesh();
    EXPECT_EQ(std::count(m.green.begin(), m.green.end(), 1), 6);
    EXPECT_EQ(m.tri.size() / 3, static_cast<std::size_t>(b.cells() - 1 + 4 + 3));
    checkLeafMesh(b, m);
}

// Refining at one point to level 4 forces the balance cascade around it.
TEST(AmrForest, DeepLocalRefinementStaysBalanced) {
    const Base b = grid(6, 5, 3.0);
    auto f = forestOf(b);
    for (int pass = 0; pass < 4; ++pass) {
        const int marked[] = {leafNear(f, 31.3, 24.7)};
        EXPECT_GE(f.refine(marked), 1);
    }
    const LeafMesh m = f.leafMesh();
    EXPECT_EQ(*std::max_element(m.level.begin(), m.level.end()), 4);
    double base_min = 0.0;
    angleBound(b, &base_min);
    const double leaf_min = checkLeafMesh(b, m);
    std::printf("[AMR-A1] deep local: %zu leaves, smallest angle %.2f deg, authored %.2f deg, "
                "ratio %.3f\n",
                m.tri.size() / 3, leaf_min * 57.29577951308232, base_min * 57.29577951308232,
                leaf_min / base_min);
}

// Refine twice everywhere, then coarsen until nothing coarsens: the authored mesh exactly.
// Refining again restores the same nodes and vertices, and no midpoint elevation is sampled
// twice.
TEST(AmrForest, RefineAllThenCoarsenAllReturnsTheAuthoredMesh) {
    const Base b = grid(5, 4, 2.5);
    int sampled = 0;
    auto f = forestOf(b, [&](double x, double y, double, double) {
        ++sampled;
        return 0.5 * x - 0.25 * y;
    });
    f.refine(f.leaves());
    f.refine(f.leaves());
    const LeafMesh fine = f.leafMesh();
    const int nodes = f.nodeCount();
    const int vertices = f.vertexCount();
    EXPECT_EQ(sampled, vertices - f.baseVertexCount());
    for (std::size_t v = b.vx.size(); v < fine.vx.size(); ++v)
        EXPECT_EQ(fine.vz[v], 0.5 * fine.vx[v] - 0.25 * fine.vy[v]);

    int rounds = 0;
    for (;; ++rounds) {
        std::set<int> parents;
        for (const int n : f.leaves())
            if (f.parent(n) >= 0)
                parents.insert(f.parent(n));
        const std::vector<int> list(parents.begin(), parents.end());
        if (f.coarsen(list) == 0)
            break;
        ASSERT_LT(rounds, 10);
    }
    EXPECT_EQ(rounds, 2);
    const LeafMesh back = f.leafMesh();
    EXPECT_EQ(back.vx, b.vx);
    EXPECT_EQ(back.vy, b.vy);
    EXPECT_EQ(back.vz, b.vz);
    EXPECT_EQ(back.tri, b.tri);
    EXPECT_TRUE(std::all_of(back.level.begin(), back.level.end(), [](auto l) { return l == 0; }));

    f.refine(f.leaves());
    f.refine(f.leaves());
    EXPECT_TRUE(sameMesh(f.leafMesh(), fine));
    EXPECT_EQ(f.nodeCount(), nodes);
    EXPECT_EQ(f.vertexCount(), vertices);
    EXPECT_EQ(sampled, vertices - f.baseVertexCount());
}

// Linear interpolation by default: every midpoint of a planar bed lies on the plane.
TEST(AmrForest, DefaultMidpointElevationIsLinear) {
    const Base b = grid(4, 4, 2.0);
    auto f = forestOf(b);
    for (int pass = 0; pass < 3; ++pass) {
        const int marked[] = {leafNear(f, 17.0, 23.0), leafNear(f, 5.0, 5.0)};
        f.refine(marked);
    }
    const LeafMesh m = f.leafMesh();
    for (std::size_t v = 0; v < m.vx.size(); ++v)
        EXPECT_NEAR(m.vz[v], 0.02 * m.vx[v] - 0.01 * m.vy[v] + 3.0, 1e-12);
}

// A fixed random sequence of refinements and coarsenings keeps every invariant, and running it
// again gives the same mesh at every step.
TEST(AmrForest, RandomSequencesAreValidAndDeterministic) {
    const Base b = grid(6, 6, 3.0, 11);
    const auto run = [&b](std::vector<LeafMesh>& trail, bool check) {
        auto f = forestOf(b);
        std::mt19937 rng(2026);
        for (int step = 0; step < 60; ++step) {
            const auto leaves = f.leaves();
            std::uniform_int_distribution<std::size_t> pick(0, leaves.size() - 1);
            std::vector<int> marked;
            for (int k = 0; k < 6; ++k) {
                const int n = leaves[pick(rng)];
                if (f.level(n) < 4)
                    marked.push_back(n);
            }
            f.refine(marked);
            if (step % 3 == 2) {
                const auto now = f.leaves();
                std::uniform_int_distribution<std::size_t> pick2(0, now.size() - 1);
                std::vector<int> parents;
                for (int k = 0; k < 40; ++k) {
                    const int p = f.parent(now[pick2(rng)]);
                    if (p >= 0)
                        parents.push_back(p);
                }
                f.coarsen(parents);
            }
            trail.push_back(f.leafMesh());
            if (check) {
                SCOPED_TRACE("step " + std::to_string(step));
                checkLeafMesh(b, trail.back());
            }
        }
    };
    std::vector<LeafMesh> first, second;
    run(first, true);
    run(second, false);
    ASSERT_EQ(first.size(), second.size());
    for (std::size_t i = 0; i < first.size(); ++i)
        EXPECT_TRUE(sameMesh(first[i], second[i])) << "step " << i;
    EXPECT_GT(*std::max_element(first.back().level.begin(), first.back().level.end()), 1);
}

TEST(AmrForest, RefusesInvalidInput) {
    const std::vector<double> x = {0, 1, 0, 1}, y = {0, 0, 1, 1}, z = {0, 0, 0, 0};
    const auto make = [&](std::vector<int> t) { return RefinementForest(x, y, z, t); };
    EXPECT_THROW(make({0, 1, 4}), std::invalid_argument);
    EXPECT_THROW(make({0, 1, 1}), std::invalid_argument);
    EXPECT_THROW(make({0, 1}), std::invalid_argument);
    // Three triangles on edge 0-1.
    const std::vector<double> x5 = {0, 1, 0, 1, 0.5}, y5 = {0, 0, 1, -1, 2}, z5 = {0, 0, 0, 0, 0};
    const std::vector<int> t5 = {0, 1, 2, 1, 0, 3, 0, 1, 4};
    EXPECT_THROW(RefinementForest(x5, y5, z5, t5), std::invalid_argument);
    EXPECT_THROW(RefinementForest(x, y, z5, std::vector<int>{0, 1, 2}), std::invalid_argument);
}

// ---------------------------------------------------------------------------------------------
// A1': the authored mesh is the finest level (plans/2D_AMR_COARSENING_REFRAME_PLAN_2026-12-19.md
// §3). A mesher-built forest is written as its leaf mesh plus [2D_REFINEMENT] rows; the engine
// attaches a forest to that mesh, checks the closure, and coarsens from there.

namespace {

struct Written {
    LeafMesh mesh;
    RefinementRows rows;
};

Written writeOut(const RefinementForest& f) {
    Written w;
    w.mesh = f.leafMesh();
    w.rows = f.rows(w.mesh);
    return w;
}

RefinementForest attach(const Written& w) {
    return RefinementForest(w.mesh.vx, w.mesh.vy, w.mesh.vz, w.rows.base, w.rows.split);
}

bool sameRows(const RefinementRows& a, const RefinementRows& b) {
    if (a.base != b.base || a.split.size() != b.split.size())
        return false;
    for (std::size_t i = 0; i < a.split.size(); ++i)
        if (a.split[i].node != b.split[i].node || a.split[i].m12 != b.split[i].m12 ||
            a.split[i].m23 != b.split[i].m23 || a.split[i].m31 != b.split[i].m31)
            return false;
    return true;
}

/// What a std::invalid_argument said, or "" when nothing was thrown.
template <class F> std::string refusal(F&& make) {
    try {
        make();
    } catch (const std::invalid_argument& e) {
        return e.what();
    }
    return {};
}

/// A bed that is not planar between vertices: midpoints get a bump the corner plane misses.
double bumpyZ(double x, double y, double za, double zb) {
    return 0.5 * (za + zb) + 0.05 * std::sin(0.7 * x) * std::cos(0.3 * y) + 0.02;
}

double cellArea(const LeafMesh& m, int i) {
    const auto* t = &m.tri[static_cast<std::size_t>(i) * 3];
    return std::abs(signedArea(m.vx, m.vy, t[0], t[1], t[2]));
}

/// A forest with three levels and green halves, as a mesher would build it.
RefinementForest mesherForest(const Base& b) {
    auto f = forestOf(b, &bumpyZ);
    const double spots[][2] = {{31.3, 24.7}, {5.0, 35.0}, {52.0, 8.0}};
    for (int pass = 0; pass < 3; ++pass)
        for (const auto& s : spots) {
            const int marked[] = {leafNear(f, s[0], s[1])};
            f.refine(marked);
        }
    return f;
}

} // namespace

TEST(AmrForest, AttachReproducesAWrittenForest) {
    const Base b = grid(6, 5, 3.0);
    const auto f = mesherForest(b);
    const Written w = writeOut(f);
    EXPECT_GT(std::count(w.mesh.green.begin(), w.mesh.green.end(), 1), 0);
    EXPECT_EQ(w.rows.base, b.tri);
    EXPECT_GT(w.rows.split.size(), 9u);

    const auto g = attach(w);
    EXPECT_TRUE(g.attached());
    EXPECT_FALSE(f.attached());
    EXPECT_EQ(g.vertexCount(), static_cast<int>(w.mesh.vx.size()));
    EXPECT_EQ(g.baseVertexCount(), g.vertexCount());
    const LeafMesh gm = g.leafMesh();
    EXPECT_TRUE(sameMesh(gm, w.mesh));
    EXPECT_EQ(gm.node, w.mesh.node); // nothing was coarsened, so the node ids coincide
    EXPECT_EQ(closureMismatch(gm, w.mesh.tri), "");
    EXPECT_TRUE(sameRows(g.rows(gm), w.rows));

    // The authored elevations carry the terrain the coarse nodes hide.
    double worst = 0.0;
    for (int n = 0; n < g.nodeCount(); ++n) {
        EXPECT_EQ(g.terrainError(n), f.terrainError(n)) << n;
        EXPECT_EQ(g.terrainError(n) > 0.0, g.firstChild(n) >= 0) << n;
        worst = std::max(worst, g.terrainError(n));
    }
    EXPECT_GT(worst, 0.02);

    // An attached forest refines below the authored mesh like any other: balance holds with
    // authored midpoints, and new vertices come after the authored ones.
    auto h = attach(w);
    for (int pass = 0; pass < 2; ++pass) {
        const int marked[] = {leafNear(h, 31.3, 24.7)};
        EXPECT_GE(h.refine(marked), 1);
    }
    EXPECT_GT(h.vertexCount(), h.baseVertexCount());
    const LeafMesh hm = h.leafMesh();
    EXPECT_GT(*std::max_element(hm.level.begin(), hm.level.end()), 3);
    checkLeafMesh(b, hm);
}

// A node that was split, then coarsened and left so, has no row: the rows renumber the nodes
// and attach to the same mesh all the same.
TEST(AmrForest, AttachAfterCoarseningRenumbersTheNodes) {
    const Base b = grid(5, 4, 2.0);
    auto f = forestOf(b, &bumpyZ);
    f.refine(f.leaves());
    f.refine(f.leaves());
    std::vector<int> parents;
    for (const int n : f.leaves())
        if (f.parent(n) >= 0 && f.parent(n) % 3 == 0)
            parents.push_back(f.parent(n));
    EXPECT_GT(f.coarsen(parents), 0);
    const Written w = writeOut(f);
    const auto g = attach(w);
    EXPECT_LT(g.nodeCount(), f.nodeCount());
    EXPECT_EQ(g.vertexCount(), static_cast<int>(w.mesh.vx.size()));
    const LeafMesh gm = g.leafMesh();
    EXPECT_TRUE(sameMesh(gm, w.mesh));
    EXPECT_EQ(closureMismatch(gm, w.mesh.tri), "");
    EXPECT_TRUE(sameRows(g.rows(gm), w.rows));
    checkLeafMesh(b, gm);
}

TEST(AmrForest, TamperedTreesAreRefused) {
    const Base b = grid(4, 3, 0.0);
    auto f = forestOf(b);
    for (int pass = 0; pass < 2; ++pass) {
        const int marked[] = {leafNear(f, 15.0, 15.0)};
        f.refine(marked);
    }
    const Written w = writeOut(f);
    ASSERT_EQ(closureMismatch(attach(w).leafMesh(), w.mesh.tri), "");

    // A [2D_TRIANGLES] that is not the closure: a swapped pair, a missing triangle.
    auto tri = w.mesh.tri;
    std::swap(tri[3], tri[4]);
    EXPECT_NE(closureMismatch(attach(w).leafMesh(), tri).find("triangle 1 "), std::string::npos);
    tri = w.mesh.tri;
    tri.resize(tri.size() - 3);
    EXPECT_NE(closureMismatch(attach(w).leafMesh(), tri).find("triangles"), std::string::npos);

    // Rows that cannot be applied.
    const auto with = [&](auto edit) {
        Written t = w;
        edit(t);
        return refusal([&] { attach(t); });
    };
    EXPECT_NE(with([](Written& t) { t.rows.split[0].node = 1 << 20; }).find("no such node"),
              std::string::npos);
    EXPECT_NE(
        with([](Written& t) { t.rows.split.push_back(t.rows.split[0]); }).find("already split"),
        std::string::npos);
    EXPECT_NE(with([](Written& t) {
                  t.rows.split[0].m23 = t.rows.split[0].m12;
              }).find("already the midpoint"),
              std::string::npos);
    EXPECT_NE(with([](Written& t) { t.rows.split[0].m12 = t.rows.base[0]; }).find("base corner"),
              std::string::npos);
    EXPECT_NE(with([](Written& t) { t.rows.split[0].m12 = 1 << 20; }).find("is not a vertex"),
              std::string::npos);
    EXPECT_NE(with([](Written& t) {
                  // A vertex that exists but is not at the edge's midpoint.
                  t.mesh.vx.push_back(1.0);
                  t.mesh.vy.push_back(1.0);
                  t.mesh.vz.push_back(0.0);
                  t.rows.split[0].m12 = static_cast<int>(t.mesh.vx.size()) - 1;
              }).find("not at the midpoint"),
              std::string::npos);

    // Trees that break an invariant, by hand: a 2:1 breach and a leaf with two split edges.
    {
        // Two triangles on a square; the first is split, then its child on the shared edge.
        const std::vector<double> x = {0, 10, 10, 0, 5, 10, 5, 7.5, 10, 7.5},
                                  y = {0, 0, 10, 10, 0, 5, 5, 5, 7.5, 7.5}, z(10, 0.0);
        const std::vector<int> base = {0, 1, 2, 0, 2, 3};
        const std::vector<SplitRow> rows = {{0, 4, 5, 6}, {4, 7, 8, 9}};
        const auto why = refusal([&] { RefinementForest(x, y, z, base, rows); });
        EXPECT_NE(why.find("2:1"), std::string::npos) << why;
    }
    {
        // Four triangles; both neighbors of (0, 1, 4) are split, it is not.
        const std::vector<double> x = {0, 10, 20, 0, 10, 20, 5, 5, 0, 15, 15, 10},
                                  y = {0, 0, 0, 10, 10, 10, 5, 10, 5, 5, 10, 5}, z(12, 0.0);
        const std::vector<int> base = {0, 1, 4, 0, 4, 3, 1, 2, 5, 1, 5, 4};
        const std::vector<SplitRow> rows = {{1, 6, 7, 8}, {3, 9, 10, 11}};
        const auto why = refusal([&] { RefinementForest(x, y, z, base, rows); });
        EXPECT_NE(why.find("two split edges"), std::string::npos) << why;
    }
}

// The terrain a coarse node hides is read off the authored elevations exactly: a bump at one
// midpoint shows at its two level-0 parents and nowhere else, through a write and an attach.
TEST(AmrForest, TerrainErrorIsExactPerNode) {
    const Base b = grid(4, 3, 0.0);
    const double bx = 15.0, by = 5.0; // the midpoint of the diagonal of square (1, 0)
    auto f = forestOf(b, [&](double x, double y, double za, double zb) {
        const bool at = std::abs(x - bx) < 1e-9 && std::abs(y - by) < 1e-9;
        return 0.5 * (za + zb) + (at ? 0.3 : 0.0);
    });
    f.refine(f.leaves());
    f.refine(f.leaves());
    const auto g = attach(writeOut(f));
    int bumped = 0;
    for (int n = 0; n < g.nodeCount(); ++n) {
        const double e = g.terrainError(n);
        EXPECT_EQ(e, f.terrainError(n));
        if (g.level(n) == 0 && insideTriangle(b, g.baseCell(n), bx, by)) {
            EXPECT_NEAR(e, 0.3, 1e-12) << n;
            ++bumped;
        } else {
            EXPECT_NEAR(e, 0.0, 1e-12) << n;
        }
    }
    EXPECT_EQ(bumped, 2);
}

// Coarsening an attached forest: every authored cell's shares over the run cells sum to one,
// each run cell's shares weigh to its own area, and a red run cell covers whole cells only.
TEST(AmrForest, OverlapSharesPartitionTheAuthoredCells) {
    const Base b = grid(5, 4, 2.0);
    const Written w = writeOut(mesherForest(b));
    auto g = attach(w);
    const int authored = static_cast<int>(w.mesh.tri.size() / 3);

    // Before any coarsening every cell covers itself alone.
    {
        const CellOverlaps ov = g.overlaps(g.leafMesh());
        ASSERT_EQ(ov.authored.size(), static_cast<std::size_t>(authored));
        for (int i = 0; i < authored; ++i) {
            EXPECT_EQ(ov.offset[static_cast<std::size_t>(i)], i);
            EXPECT_EQ(ov.authored[static_cast<std::size_t>(i)], i);
            EXPECT_EQ(ov.fraction[static_cast<std::size_t>(i)], 1.0);
        }
    }

    int cut = 0, thirds = 0, rounds = 0;
    for (;; ++rounds) {
        std::set<int> parents;
        for (const int n : g.leaves())
            if (g.parent(n) >= 0)
                parents.insert(g.parent(n));
        const std::vector<int> list(parents.begin(), parents.end());
        if (g.coarsen(list) == 0)
            break;
        ASSERT_LT(rounds, 10);
        SCOPED_TRACE("round " + std::to_string(rounds));
        const LeafMesh run = g.leafMesh();
        checkLeafMesh(b, run);
        const CellOverlaps ov = g.overlaps(run);
        const int cells = static_cast<int>(run.tri.size() / 3);
        ASSERT_EQ(ov.offset.size(), static_cast<std::size_t>(cells) + 1);
        std::vector<double> covered(static_cast<std::size_t>(authored), 0.0);
        for (int i = 0; i < cells; ++i) {
            double weighed = 0.0;
            for (int e = ov.offset[static_cast<std::size_t>(i)];
                 e < ov.offset[static_cast<std::size_t>(i) + 1]; ++e) {
                const int a = ov.authored[static_cast<std::size_t>(e)];
                const double f = ov.fraction[static_cast<std::size_t>(e)];
                EXPECT_GT(f, 0.0);
                EXPECT_LE(f, 1.0);
                if (!run.green[static_cast<std::size_t>(i)])
                    EXPECT_EQ(f, 1.0) << "run cell " << i;
                else if (f < 1.0)
                    ++cut;
                if (std::abs(f - 1.0 / 3.0) < 1e-9 || std::abs(f - 2.0 / 3.0) < 1e-9)
                    ++thirds;
                covered[static_cast<std::size_t>(a)] += f;
                weighed += f * cellArea(w.mesh, a);
            }
            EXPECT_NEAR(weighed, cellArea(run, i), 1e-9 * cellArea(run, i)) << "run cell " << i;
        }
        for (int a = 0; a < authored; ++a)
            EXPECT_NEAR(covered[static_cast<std::size_t>(a)], 1.0, 1e-12) << "authored cell " << a;
    }
    EXPECT_EQ(rounds, 3);
    const auto final_leaves = g.leaves();
    EXPECT_TRUE(std::all_of(final_leaves.begin(), final_leaves.end(),
                            [&](int n) { return g.level(n) == 0; }));
    EXPECT_GT(cut, 0);
    std::printf("[AMR-A1'] overlaps: %d cut shares over %d rounds, %d of them thirds\n", cut,
                rounds, thirds);
}

// authoredLeaf() marks the nodes that were leaves at attach; leafAcross() finds the same-level
// neighbor that would lose its green split; coarsenableParents() lists the families coarsen()
// can join. Refining back toward the authored mesh never adds a node.
TEST(AmrForest, AuthoredLeavesNeighborsAcrossAndFamilies) {
    const Base b = grid(6, 4, 1.5);
    const auto built = mesherForest(b);
    for (int n = 0; n < built.nodeCount(); ++n)
        EXPECT_FALSE(built.authoredLeaf(n)) << "built forests have no authored leaves: " << n;
    RefinementForest f = attach(writeOut(built));
    const int nodes = f.nodeCount();
    for (int n = 0; n < nodes; ++n)
        EXPECT_EQ(f.authoredLeaf(n), f.isLeaf(n)) << n;

    // Every family: four leaf children of one split node; none twice; sorted.
    const auto families = f.coarsenableParents();
    ASSERT_FALSE(families.empty());
    EXPECT_TRUE(std::is_sorted(families.begin(), families.end()));
    EXPECT_EQ(std::adjacent_find(families.begin(), families.end()), families.end());
    for (const int p : families) {
        ASSERT_FALSE(f.isLeaf(p));
        for (int c = 0; c < 4; ++c)
            EXPECT_TRUE(f.isLeaf(f.firstChild(p) + c)) << p;
    }
    int with_four = 0;
    for (int n = 0; n < nodes; ++n)
        if (!f.isLeaf(n) && f.firstChild(n) >= 0 && f.isLeaf(f.firstChild(n)) &&
            f.isLeaf(f.firstChild(n) + 1) && f.isLeaf(f.firstChild(n) + 2) &&
            f.isLeaf(f.firstChild(n) + 3))
            ++with_four;
    EXPECT_EQ(static_cast<int>(families.size()), with_four);

    // leafAcross on leaves: symmetric, and the edge is shared (two vertices in common); -1 on
    // the boundary or toward a finer neighbor, where the edge is not used whole.
    int interior = 0, none = 0;
    for (const int n : f.leaves()) {
        const auto t = f.nodeVertices(n);
        for (int k = 0; k < 3; ++k) {
            const int o = f.leafAcross(n, k);
            if (o < 0) {
                ++none;
                continue;
            }
            ++interior;
            ASSERT_TRUE(f.isLeaf(o));
            EXPECT_EQ(f.level(o), f.level(n));
            const auto u = f.nodeVertices(o);
            int shared = 0;
            for (const int a : {t[k], t[(k + 1) % 3]})
                shared += std::count(u.begin(), u.end(), a);
            EXPECT_EQ(shared, 2) << n << " " << o;
            bool back = false;
            for (int j = 0; j < 3; ++j)
                back = back || f.leafAcross(o, j) == n;
            EXPECT_TRUE(back) << n << " " << o;
        }
    }
    EXPECT_GT(interior, 0);
    EXPECT_GT(none, 0);

    // For a split node whose children are leaves, leafAcross names the neighbor at the parent's
    // level, which is green-split now and whole once the family is joined.
    // The first family coarsen() accepts on its own (the joint rules refuse one whose
    // neighbors are finer on two edges).
    int p = -1;
    for (const int cand : families) {
        RefinementForest trial = f;
        const int one_cand[] = {cand};
        if (trial.coarsen(one_cand) == 1) {
            p = cand;
            break;
        }
    }
    ASSERT_GE(p, 0);
    std::vector<int> across;
    for (int k = 0; k < 3; ++k)
        if (const int o = f.leafAcross(p, k); o >= 0) {
            EXPECT_TRUE(f.isLeaf(o));
            EXPECT_EQ(f.level(o), f.level(p));
            across.push_back(o);
        }
    const LeafMesh before = f.leafMesh();
    const int one[] = {p};
    ASSERT_EQ(f.coarsen(one), 1);
    const LeafMesh after = f.leafMesh();
    EXPECT_EQ(f.nodeCount(), nodes);
    EXPECT_TRUE(f.isLeaf(p));
    EXPECT_FALSE(f.authoredLeaf(p));
    const auto cellsOf = [](const LeafMesh& m, int node) {
        return static_cast<int>(std::count(m.node.begin(), m.node.end(), node));
    };
    for (const int o : across) {
        EXPECT_EQ(cellsOf(before, o), 2) << o;
        EXPECT_EQ(cellsOf(after, o), 1) << o;
    }
    // Refining back restores the attached tree without creating a node.
    ASSERT_GE(f.refine(one), 1);
    EXPECT_EQ(f.nodeCount(), nodes);
    for (int n = 0; n < nodes; ++n)
        EXPECT_EQ(f.authoredLeaf(n), f.isLeaf(n)) << n;
    EXPECT_TRUE(sameMesh(f.leafMesh(), attach(writeOut(built)).leafMesh()));
}

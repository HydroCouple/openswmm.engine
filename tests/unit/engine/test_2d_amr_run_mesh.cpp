// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_2d_amr_run_mesh.cpp
 * @brief AMR A3': the run mesh of a forest over an authored mesh (plan
 * 2D_AMR_COARSENING_REFRAME_PLAN_2026-12-19 §3.2): at full refinement it is the authored mesh
 * column for column; after coarsening it partitions the authored cells, derives the per-cell
 * columns by the §4.1 rules, keeps pinned cells whole and maps every authored cell to the run
 * cell holding its centroid.
 */
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "2d/data/BoundaryData.hpp"
#include "2d/data/MeshData.hpp"
#include "2d/mesh/MeshBuilder.hpp"
#include "2d/mesh/RefinementForest.hpp"
#include "2d/mesh/RunMesh.hpp"

using namespace openswmm::twoD;

#include "amr_fixtures.hpp"

using namespace openswmm::twoD::amr_fixtures;

TEST(AmrRunMesh, PinnedCellsAreTheBoundaryCoupledAndConveyedOnes) {
    const Base b = grid(6, 5, 1.5);
    const RefinementForest f = attachedMesherForest(b);
    MeshData a = authoredOf(f);
    BoundaryData bd;
    const Decor d = decorate(a, bd);
    ASSERT_GE(d.coupled_cell, 0);
    ASSERT_GE(d.coupled_vertex, 0);
    ASSERT_GE(d.conveyance_cell, 0);
    ASSERT_GE(d.stage_cell, 0);
    ASSERT_GE(d.drag_cell, 0);

    const auto pinned = pinnedAuthoredCells(a, &bd, {});
    ASSERT_EQ(pinned.size(), static_cast<std::size_t>(a.n_cells()));
    int free_cells = 0;
    for (int c = 0; c < a.n_cells(); ++c) {
        bool expect = exteriorCell(a, c) || c == d.coupled_cell || c == d.conveyance_cell;
        for (int k = 0; k < 3; ++k)
            expect = expect || a.cell_vertex(c, k) == d.coupled_vertex;
        EXPECT_EQ(pinned[static_cast<std::size_t>(c)] != 0, expect) << "cell " << c;
        free_cells += pinned[static_cast<std::size_t>(c)] ? 0 : 1;
    }
    EXPECT_GT(free_cells, 0);
    // Without the boundary data the stage and drag cells are still pinned (exterior edges);
    // an interior cell is pinned only when named.
    int interior = -1;
    for (int c = 0; c < a.n_cells() && interior < 0; ++c)
        if (!pinned[static_cast<std::size_t>(c)])
            interior = c;
    ASSERT_GE(interior, 0);
    const int extra[] = {interior};
    const auto with_extra = pinnedAuthoredCells(a, nullptr, extra);
    EXPECT_TRUE(with_extra[static_cast<std::size_t>(interior)]);
    EXPECT_TRUE(with_extra[static_cast<std::size_t>(d.stage_cell)]);
    for (int c = 0; c < a.n_cells(); ++c)
        if (c != interior)
            EXPECT_EQ(with_extra[static_cast<std::size_t>(c)], pinned[static_cast<std::size_t>(c)])
                << c;
}

TEST(AmrRunMesh, FullRefinementIsTheAuthoredMeshColumnForColumn) {
    const Base b = grid(6, 5, 1.5);
    const RefinementForest f = attachedMesherForest(b);
    MeshData a = authoredOf(f);
    BoundaryData bd;
    decorate(a, bd);
    const auto pinned = pinnedAuthoredCells(a, &bd, {});

    const RunMesh run = buildRunMesh(f, a, pinned);
    const MeshData& m = run.mesh;
    EXPECT_TRUE(run.identity);
    ASSERT_EQ(m.n_cells(), a.n_cells());
    ASSERT_EQ(m.n_vertices(), a.n_vertices());
    EXPECT_EQ(m.vx, a.vx);
    EXPECT_EQ(m.vz, a.vz);
    EXPECT_EQ(m.vert_coupled_node, a.vert_coupled_node);
    EXPECT_EQ(m.cell_v, a.cell_v);
    EXPECT_EQ(m.cell_nbr, a.cell_nbr);
    EXPECT_EQ(m.tri_area, a.tri_area);
    EXPECT_EQ(m.tri_cz, a.tri_cz);
    EXPECT_EQ(m.edge_length, a.edge_length);
    EXPECT_EQ(m.mannings_n, a.mannings_n);
    EXPECT_EQ(m.tri_init_depth, a.tri_init_depth);
    EXPECT_EQ(m.tri_init_u.dense(), a.tri_init_u.dense());
    EXPECT_EQ(m.tri_init_v.dense(), a.tri_init_v.dense());
    EXPECT_EQ(m.tri_coupled_node, a.tri_coupled_node);
    EXPECT_EQ(m.tri_coupling_cd, a.tri_coupling_cd);
    EXPECT_EQ(m.tri_coupling_area, a.tri_coupling_area);
    EXPECT_EQ(m.edge_conveyance, a.edge_conveyance);
    EXPECT_EQ(m.vert_stencil_ptr,
              a.vert_stencil_ptr.empty() ? m.vert_stencil_ptr : a.vert_stencil_ptr);
    for (int c = 0; c < a.n_cells(); ++c) {
        const auto ci = static_cast<std::size_t>(c);
        EXPECT_EQ(m.tri_tag[ci], a.tri_tag[ci]) << c;
        const double ha = a.tri_init_hgl[ci], hm = m.tri_init_hgl[ci];
        EXPECT_TRUE((std::isnan(ha) && std::isnan(hm)) || ha == hm) << c;
        EXPECT_EQ(run.run_of_authored[ci], c);
        EXPECT_EQ(run.pinned[ci], pinned[ci]);
        EXPECT_EQ(run.overlaps.offset[ci], c);
        EXPECT_EQ(run.overlaps.authored[ci], c);
        EXPECT_EQ(run.overlaps.fraction[ci], 1.0);
        const int lvl = run.leaf.level[ci];
        EXPECT_EQ(run.level[ci], run.leaf.green[ci] ? -(lvl + 1) : lvl) << c;
    }
    int greens = 0;
    for (const auto g : run.leaf.green)
        greens += g;
    EXPECT_GT(greens, 0);
    // cells_of_node: every leaf has one cell, or two when green; split nodes none.
    for (int n = 0; n < f.nodeCount(); ++n) {
        const auto& cells = run.cells_of_node[static_cast<std::size_t>(n)];
        if (!f.isLeaf(n)) {
            EXPECT_EQ(cells[0], -1) << n;
            continue;
        }
        ASSERT_GE(cells[0], 0) << n;
        EXPECT_EQ(run.leaf.node[static_cast<std::size_t>(cells[0])], n);
        EXPECT_EQ(cells[1] >= 0, run.leaf.green[static_cast<std::size_t>(cells[0])] != 0) << n;
    }
}

// Bellinge's mesh is in EPSG:25832 (x ≈ 5.8e5, y ≈ 6.1e6 m). The share of an authored cell
// under its own green half must be exactly 1 there too, or buildRunMesh takes the coarse-cell
// branch on the authored mesh itself; A4' found it refusing a coupled cell at initialize.
TEST(AmrRunMesh, FullRefinementStaysTheIdentityOnProjectedCoordinates) {
    // The fixture refines at spots given in local coordinates; move the finished mesh.
    const RefinementForest local = attachedMesherForest(grid(6, 5, 1.5));
    LeafMesh lm = local.leafMesh();
    const RefinementRows rows = local.rows(lm);
    for (double& x : lm.vx)
        x += 582909.98773706215;
    for (double& y : lm.vy)
        y += 6132861.9736329485;
    const RefinementForest f(lm.vx, lm.vy, lm.vz, rows.base, rows.split);
    MeshData a = authoredOf(f);
    BoundaryData bd;
    decorate(a, bd);
    const auto pinned = pinnedAuthoredCells(a, &bd, {});

    const RunMesh run = buildRunMesh(f, a, pinned);
    EXPECT_TRUE(run.identity);
    ASSERT_EQ(run.mesh.n_cells(), a.n_cells());
    int greens = 0, off_one = 0;
    for (int c = 0; c < a.n_cells(); ++c) {
        const auto ci = static_cast<std::size_t>(c);
        EXPECT_EQ(run.overlaps.offset[ci], c) << c;
        EXPECT_EQ(run.overlaps.authored[ci], c) << c;
        EXPECT_EQ(run.overlaps.fraction[ci], 1.0) << c;
        greens += run.leaf.green[ci];
        off_one += run.overlaps.fraction[ci] != 1.0;
    }
    EXPECT_GT(greens, 0);
    std::printf("[AMR-A4'] projected coordinates: %d green halves, %d shares off 1\n", greens,
                off_one);
}

TEST(AmrRunMesh, CoarseningPartitionsTheAuthoredCellsAndKeepsPinnedOnesWhole) {
    const Base b = grid(6, 5, 1.5);
    RefinementForest f = attachedMesherForest(b);
    MeshData a = authoredOf(f);
    BoundaryData bd;
    decorate(a, bd);
    const auto pinned = pinnedAuthoredCells(a, &bd, {});
    const RunMesh fine = buildRunMesh(f, a, pinned);
    double authored_area = 0.0;
    for (int c = 0; c < a.n_cells(); ++c)
        authored_area += area(a, c);

    int rounds = 0, coarse_cells = 0, cut_shares = 0;
    for (;; ++rounds) {
        const RunMesh before = buildRunMesh(f, a, pinned);
        const auto families = eligibleFamilies(f, before, a);
        if (families.empty())
            break;
        ASSERT_LT(rounds, 6);
        const int joined = f.coarsen(families);
        if (joined == 0) // the closure refuses what is left (a base beside finer leaves)
            break;
        SCOPED_TRACE("round " + std::to_string(rounds));
        const RunMesh run = buildRunMesh(f, a, pinned);
        const MeshData& m = run.mesh;
        EXPECT_FALSE(run.identity);
        // Run cells keep the order of the first authored cell each covers ([2D_TRIANGLES] is in
        // the closure's order, so with nothing coarsened this is the authored order).
        for (int c = 0, last = -1; c < m.n_cells(); ++c) {
            int first = std::numeric_limits<int>::max();
            for (int e = run.overlaps.offset[static_cast<std::size_t>(c)];
                 e < run.overlaps.offset[static_cast<std::size_t>(c) + 1]; ++e)
                first = std::min(first, run.overlaps.authored[static_cast<std::size_t>(e)]);
            EXPECT_GE(first, last) << c;
            last = first;
        }
        EXPECT_LT(m.n_cells(), before.mesh.n_cells());
        EXPECT_EQ(m.n_vertices(), a.n_vertices());
        double run_area = 0.0;
        for (int c = 0; c < m.n_cells(); ++c)
            run_area += area(m, c);
        EXPECT_NEAR(run_area, authored_area, 1e-9 * authored_area);

        std::vector<double> covered(static_cast<std::size_t>(a.n_cells()), 0.0);
        for (int c = 0; c < m.n_cells(); ++c) {
            const auto ci = static_cast<std::size_t>(c);
            const int e0 = run.overlaps.offset[ci], e1 = run.overlaps.offset[ci + 1];
            double weighed = 0.0, depth = 0.0;
            bool pinned_under = false;
            for (int e = e0; e < e1; ++e) {
                const auto ai =
                    static_cast<std::size_t>(run.overlaps.authored[static_cast<std::size_t>(e)]);
                const double fr = run.overlaps.fraction[static_cast<std::size_t>(e)];
                covered[ai] += fr;
                weighed += fr * a.tri_area[ai];
                depth += fr * a.tri_area[ai] * a.tri_init_depth[ai];
                pinned_under = pinned_under || pinned[ai];
                EXPECT_EQ(m.mannings_n[ci], a.mannings_n[ai]) << "run " << c << " authored " << ai;
                EXPECT_EQ(m.tri_tag[ci], a.tri_tag[ai]) << "run " << c << " authored " << ai;
                if (fr < 1.0)
                    ++cut_shares;
            }
            EXPECT_NEAR(weighed, area(m, c), 1e-9 * area(m, c)) << c;
            EXPECT_EQ(run.pinned[ci] != 0, pinned_under) << c;
            if (e1 - e0 > 1) {
                ++coarse_cells;
                EXPECT_FALSE(run.pinned[ci]) << "a coarse cell covers a pinned authored cell";
                EXPECT_NEAR(m.tri_init_depth[ci], depth / weighed, 1e-12) << c;
                EXPECT_LT(m.tri_coupled_node[ci], 0) << c;
                for (int k = 0; k < 3; ++k)
                    EXPECT_EQ(m.edge_conveyance[ci * kMaxCellVerts + static_cast<std::size_t>(k)],
                              1.0);
            }
        }
        for (int ac = 0; ac < a.n_cells(); ++ac) {
            const auto ai = static_cast<std::size_t>(ac);
            EXPECT_NEAR(covered[ai], 1.0, 1e-12) << "authored cell " << ac;
            const int r = run.run_of_authored[ai];
            ASSERT_GE(r, 0) << ac;
            // The run cell holds the authored centroid.
            const double px = a.tri_cx[ai], py = a.tri_cy[ai];
            const int v0 = m.cell_vertex(r, 0), v1 = m.cell_vertex(r, 1), v2 = m.cell_vertex(r, 2);
            const double ax = m.vx[static_cast<std::size_t>(v0)],
                         ay = m.vy[static_cast<std::size_t>(v0)];
            const double bx = m.vx[static_cast<std::size_t>(v1)],
                         by = m.vy[static_cast<std::size_t>(v1)];
            const double cx = m.vx[static_cast<std::size_t>(v2)],
                         cy = m.vy[static_cast<std::size_t>(v2)];
            const double s = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
            const double w0 = ((bx - px) * (cy - py) - (cx - px) * (by - py)) / s;
            const double w1 = ((cx - px) * (ay - py) - (ax - px) * (cy - py)) / s;
            EXPECT_TRUE(w0 >= -1e-9 && w1 >= -1e-9 && 1.0 - w0 - w1 >= -1e-9)
                << "authored " << ac << " centroid outside run cell " << r;
            // Pinned cells are still themselves: same vertex triple, same columns.
            if (pinned[ai]) {
                EXPECT_TRUE(sameTriple(a, ac, m, r)) << ac;
                EXPECT_EQ(m.tri_coupled_node[static_cast<std::size_t>(r)], a.tri_coupled_node[ai]);
                for (int k = 0; k < kMaxCellVerts; ++k)
                    EXPECT_EQ(m.edge_conveyance[static_cast<std::size_t>(r) * kMaxCellVerts +
                                                static_cast<std::size_t>(k)],
                              a.edge_conveyance[ai * kMaxCellVerts + static_cast<std::size_t>(k)]);
            }
        }
        // cells_of_node agrees with the leaf mesh.
        for (int c = 0; c < m.n_cells(); ++c) {
            const auto& cells = run.cells_of_node[static_cast<std::size_t>(
                run.leaf.node[static_cast<std::size_t>(c)])];
            EXPECT_TRUE(cells[0] == c || cells[1] == c) << c;
        }
    }
    EXPECT_GE(rounds, 2);
    EXPECT_GT(coarse_cells, 0);
    EXPECT_GT(cut_shares, 0);
    std::printf("[AMR-A3'] run mesh: %d rounds, %d authored -> %d cells, %d cut shares\n", rounds,
                a.n_cells(), buildRunMesh(f, a, pinned).mesh.n_cells(), cut_shares);
}

TEST(AmrRunMesh, FamilyRulesRefusePinnedNeighborsMixedColumnsAndTheMinimumLevel) {
    const Base b = grid(6, 5, 1.5);
    RefinementForest f = attachedMesherForest(b);
    MeshData a = authoredOf(f);
    BoundaryData bd;
    decorate(a, bd);
    const auto pinned = pinnedAuthoredCells(a, &bd, {});
    const RunMesh run = buildRunMesh(f, a, pinned);
    const auto families = eligibleFamilies(f, run, a);
    ASSERT_FALSE(families.empty());

    // A family with a same-level neighbor across a parent edge: pinning that neighbor's
    // authored cells refuses the family (record D3); the children stay unpinned.
    int p = -1, across = -1;
    for (const int cand : families) {
        RefinementForest trial = f;
        const int one_cand[] = {cand};
        if (trial.coarsen(one_cand) != 1)
            continue;
        for (int k = 0; k < 3 && across < 0; ++k)
            across = f.leafAcross(cand, k);
        if (across >= 0) {
            p = cand;
            break;
        }
    }
    ASSERT_GE(p, 0) << "no eligible family with a same-level neighbor";
    std::vector<int> extra;
    for (const int cell : run.cells_of_node[static_cast<std::size_t>(across)])
        if (cell >= 0)
            for (int e = run.overlaps.offset[static_cast<std::size_t>(cell)];
                 e < run.overlaps.offset[static_cast<std::size_t>(cell) + 1]; ++e)
                extra.push_back(run.overlaps.authored[static_cast<std::size_t>(e)]);
    const auto pinned2 = pinnedAuthoredCells(a, &bd, extra);
    const RunMesh run2 = buildRunMesh(f, a, pinned2);
    std::string why;
    EXPECT_FALSE(familyMayCoarsen(f, run2, a, p, 0, &why));
    EXPECT_NE(why.find("neighbor"), std::string::npos) << why;
    EXPECT_TRUE(familyMayCoarsen(f, run, a, p, 0, &why)) << why;

    // AMR_MIN_LEVEL: the parent must be at or above it.
    EXPECT_TRUE(familyMayCoarsen(f, run, a, p, f.level(p), &why)) << why;
    EXPECT_FALSE(familyMayCoarsen(f, run, a, p, f.level(p) + 1, &why));
    EXPECT_NE(why.find("AMR_MIN_LEVEL"), std::string::npos) << why;

    // Mixed Manning n under the family: refused by the rule, and a forced join is refused by
    // the build.
    const int child = f.firstChild(p);
    const int child_cell = run.cells_of_node[static_cast<std::size_t>(child)][0];
    ASSERT_GE(child_cell, 0);
    const auto ai = static_cast<std::size_t>(run.overlaps.authored[static_cast<std::size_t>(
        run.overlaps.offset[static_cast<std::size_t>(child_cell)])]);
    MeshData mixed = a;
    mixed.mannings_n[ai] += 0.001;
    EXPECT_FALSE(familyMayCoarsen(f, run, mixed, p, 0, &why));
    EXPECT_NE(why.find("Manning"), std::string::npos) << why;
    RefinementForest g = f;
    const int one[] = {p};
    ASSERT_EQ(g.coarsen(one), 1);
    EXPECT_THROW((void)buildRunMesh(g, mixed, pinned), std::invalid_argument);
    EXPECT_NO_THROW((void)buildRunMesh(g, a, pinned));

    // Not a family: a leaf, a node with a split child, an out-of-range id.
    EXPECT_FALSE(familyMayCoarsen(f, run, a, child, 0, &why));
    EXPECT_FALSE(familyMayCoarsen(f, run, a, -1, 0, &why));
    EXPECT_FALSE(familyMayCoarsen(f, run, a, f.nodeCount(), 0, &why));
    int grand = -1;
    for (int n = 0; n < f.nodeCount() && grand < 0; ++n)
        if (!f.isLeaf(n) && f.firstChild(n) >= 0 && !f.isLeaf(f.firstChild(n)))
            grand = n;
    if (grand >= 0) {
        EXPECT_FALSE(familyMayCoarsen(f, run, a, grand, 0, &why));
        EXPECT_NE(why.find("split"), std::string::npos) << why;
    }

    // The build refuses a forest that is not attached, and one over a different mesh.
    RefinementForest loose(b.vx, b.vy, b.vz, b.tri);
    EXPECT_THROW((void)buildRunMesh(loose, a, pinned), std::invalid_argument);
    MeshData other = a;
    other.resize_vertices(a.n_vertices() + 1);
    EXPECT_THROW((void)buildRunMesh(f, other, pinned), std::invalid_argument);
}

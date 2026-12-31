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
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "2d/data/BoundaryData.hpp"
#include "2d/data/MeshData.hpp"
#include "2d/mesh/MeshBuilder.hpp"
#include "2d/mesh/RefinementForest.hpp"
#include "2d/mesh/RunMesh.hpp"
#include "2d/solver/InertialEdges.hpp"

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

// A4' D2: the halo counts each cell for its own size. On the attached mesher forest (10 m base
// cells, three levels of local refinement down to about 1.25 m) a front on one coarse cell with
// a 25 m reach takes the cells within that distance and no more, where rings counted from the
// smallest cell would have taken most of the mesh; reach zero is the front and its first ring
// exactly; a larger reach takes a superset.
TEST(AmrRunMesh, HaloByDistanceCountsEachCellForItsOwnSize) {
    const RefinementForest f = attachedMesherForest(grid(6, 5, 1.5));
    const MeshData a = authoredOf(f);
    const int nc = a.n_cells();
    int c0 = 0;
    double amax = 0.0, amin = std::numeric_limits<double>::infinity();
    for (int c = 0; c < nc; ++c) {
        amin = std::min(amin, a.tri_area[static_cast<std::size_t>(c)]);
        if (a.tri_area[static_cast<std::size_t>(c)] > amax) {
            amax = a.tri_area[static_cast<std::size_t>(c)];
            c0 = c;
        }
    }
    ASSERT_GT(amax, 10.0 * amin) << "the fixture needs a level jump";
    std::vector<std::uint8_t> front(static_cast<std::size_t>(nc), 0);
    front[static_cast<std::size_t>(c0)] = 1;

    const auto ring = haloByDistance(a, front, 0.0);
    int in_ring = 0;
    for (int c = 0; c < nc; ++c) {
        bool expect = c == c0;
        for (int k = 0; k < 3 && !expect; ++k)
            expect = a.cell_neighbour(c0, k) == c;
        EXPECT_EQ(ring[static_cast<std::size_t>(c)] != 0, expect) << "cell " << c;
        in_ring += ring[static_cast<std::size_t>(c)];
    }
    EXPECT_GE(in_ring, 2);

    const double reach = 25.0;
    const auto halo = haloByDistance(a, front, reach);
    const auto wider = haloByDistance(a, front, 2.0 * reach);
    int in_halo = 0, in_wider = 0;
    const double lmax = std::sqrt(amax);
    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        in_halo += halo[uc];
        in_wider += wider[uc];
        if (ring[uc])
            EXPECT_TRUE(halo[uc]) << c;
        if (halo[uc])
            EXPECT_TRUE(wider[uc]) << c;
        if (halo[uc] && !ring[uc]) {
            // reached across cells whose lengths sum to at most the reach: the centroid is
            // within the reach plus the entering cell's and the front cell's own extents
            const double d = std::hypot(a.tri_cx[c] - a.tri_cx[c0], a.tri_cy[c] - a.tri_cy[c0]);
            EXPECT_LE(d, reach + 2.0 * lmax) << "cell " << c << " at " << d;
        }
    }
    EXPECT_GT(in_halo, in_ring);
    EXPECT_GT(in_wider, in_halo);
    // Rings counted from the smallest cell would reach 1 + ceil(25 / sqrt(amin)) deep: most of
    // this 60 m x 50 m mesh. The distance halo stays local.
    const int rings_by_smallest = 1 + static_cast<int>(std::ceil(reach / std::sqrt(amin)));
    EXPECT_GE(rings_by_smallest, 20);
    EXPECT_LT(in_halo, nc / 2) << in_halo << " of " << nc;
    std::printf("[AMR-A4'] halo: front cell %d (area %.1f), ring %d, reach %.0f m -> %d cells, "
                "reach %.0f m -> %d cells, of %d (rings by the smallest cell: %d)\n",
                c0, amax, in_ring, reach, in_halo, 2.0 * reach, in_wider, nc, rings_by_smallest);
}
TEST(AmrRunMesh, HaloByDistanceTakesEachFrontCellsOwnReach) {
    const RefinementForest f = attachedMesherForest(grid(6, 5, 1.5));
    const MeshData a = authoredOf(f);
    const int nc = a.n_cells();
    int lo = 0, hi = 0;
    double amax = 0.0;
    for (int c = 0; c < nc; ++c) {
        if (a.tri_cx[c] < a.tri_cx[lo])
            lo = c;
        if (a.tri_cx[c] > a.tri_cx[hi])
            hi = c;
        amax = std::max(amax, a.tri_area[static_cast<std::size_t>(c)]);
    }
    const double lmax = std::sqrt(amax), reach = 25.0;
    ASSERT_GT(a.tri_cx[hi] - a.tri_cx[lo], reach + 2.0 * lmax)
        << "the fronts must sit beyond each other's reach";
    std::vector<std::uint8_t> front(static_cast<std::size_t>(nc), 0);
    front[static_cast<std::size_t>(lo)] = front[static_cast<std::size_t>(hi)] = 1;
    const auto dist = [&](int c, int from) {
        return std::hypot(a.tri_cx[c] - a.tri_cx[from], a.tri_cy[c] - a.tri_cy[from]);
    };

    // The same reach for every front cell is the one-reach sweep, cell for cell.
    std::vector<double> each(static_cast<std::size_t>(nc), 0.0);
    each[static_cast<std::size_t>(lo)] = each[static_cast<std::size_t>(hi)] = reach;
    EXPECT_EQ(haloByDistance(a, front, each), haloByDistance(a, front, reach));

    // The low front's wave is still (its ring only); the high front's wave reaches.
    each[static_cast<std::size_t>(lo)] = 0.0;
    const auto halo = haloByDistance(a, front, each);
    const auto ring = haloByDistance(a, front, 0.0);
    const auto both = haloByDistance(a, front, reach);
    int in_halo = 0, in_ring = 0, in_both = 0;
    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        in_halo += halo[uc];
        in_ring += ring[uc];
        in_both += both[uc];
        if (ring[uc])
            EXPECT_TRUE(halo[uc]) << "ring cell " << c;
        if (halo[uc])
            EXPECT_TRUE(both[uc]) << "cell " << c;
        if (halo[uc] && !ring[uc])
            EXPECT_LE(dist(c, hi), reach + 2.0 * lmax)
                << "cell " << c << " was reached from the still front at " << dist(c, lo);
        if (both[uc] && !halo[uc])
            EXPECT_LT(dist(c, lo), dist(c, hi)) << "cell " << c << " is on the reaching side";
    }
    EXPECT_GT(in_halo, in_ring);
    EXPECT_GT(in_both, in_halo);
    std::printf("[AMR-halo] own reach: fronts %d and %d, ring %d, one wave %d, both %d of %d\n", lo,
                hi, in_ring, in_halo, in_both, nc);
}

namespace {

/// Every array of two run meshes equal (bitwise for the doubles; NaN equals NaN).
void expectSameRunMesh(const RunMesh& x, const RunMesh& y) {
    const MeshData& m = x.mesh;
    const MeshData& n = y.mesh;
    ASSERT_EQ(m.n_cells(), n.n_cells());
    ASSERT_EQ(m.n_vertices(), n.n_vertices());
    EXPECT_EQ(m.vx, n.vx);
    EXPECT_EQ(m.vy, n.vy);
    EXPECT_EQ(m.vz, n.vz);
    EXPECT_EQ(m.vtag.dense(), n.vtag.dense());
    EXPECT_EQ(m.vert_coupled_node, n.vert_coupled_node);
    EXPECT_EQ(m.vert_coupled_node_name.dense(), n.vert_coupled_node_name.dense());
    EXPECT_EQ(m.vert_coupling_cd, n.vert_coupling_cd);
    EXPECT_EQ(m.vert_coupling_cd_set, n.vert_coupling_cd_set);
    EXPECT_EQ(m.vert_coupling_area, n.vert_coupling_area);
    EXPECT_EQ(m.vert_coupling_area_set, n.vert_coupling_area_set);
    EXPECT_EQ(m.cell_nv, n.cell_nv);
    EXPECT_EQ(m.cell_v, n.cell_v);
    EXPECT_EQ(m.cell_nbr, n.cell_nbr);
    EXPECT_EQ(m.tri_area, n.tri_area);
    EXPECT_EQ(m.tri_cx, n.tri_cx);
    EXPECT_EQ(m.tri_cy, n.tri_cy);
    EXPECT_EQ(m.tri_cz, n.tri_cz);
    EXPECT_EQ(m.edge_length, n.edge_length);
    EXPECT_EQ(m.edge_nx, n.edge_nx);
    EXPECT_EQ(m.edge_ny, n.edge_ny);
    EXPECT_EQ(m.quad_vfr_z, n.quad_vfr_z);
    EXPECT_EQ(m.quad_vfr_a, n.quad_vfr_a);
    EXPECT_EQ(m.edge_conveyance, n.edge_conveyance);
    EXPECT_EQ(m.mannings_n, n.mannings_n);
    EXPECT_EQ(m.tri_init_depth, n.tri_init_depth);
    EXPECT_EQ(m.tri_init_u.dense(), n.tri_init_u.dense());
    EXPECT_EQ(m.tri_init_v.dense(), n.tri_init_v.dense());
    EXPECT_EQ(m.tri_tag.dense(), n.tri_tag.dense());
    EXPECT_EQ(m.tri_coupled_node, n.tri_coupled_node);
    EXPECT_EQ(m.tri_coupled_node_name.dense(), n.tri_coupled_node_name.dense());
    EXPECT_EQ(m.tri_coupling_cd, n.tri_coupling_cd);
    EXPECT_EQ(m.tri_coupling_area, n.tri_coupling_area);
    for (int c = 0; c < m.n_cells(); ++c) {
        const auto ci = static_cast<std::size_t>(c);
        const double hx = m.tri_init_hgl[ci], hy = n.tri_init_hgl[ci];
        EXPECT_TRUE((std::isnan(hx) && std::isnan(hy)) || hx == hy) << "hgl of cell " << c;
    }
    ASSERT_EQ(m.tri_couplings.size(), n.tri_couplings.size());
    for (std::size_t i = 0; i < m.tri_couplings.size(); ++i) {
        EXPECT_EQ(m.tri_couplings[i].tri, n.tri_couplings[i].tri) << i;
        EXPECT_EQ(m.tri_couplings[i].node, n.tri_couplings[i].node) << i;
    }
    ASSERT_EQ(m.subcatch_cells.size(), n.subcatch_cells.size());
    for (std::size_t i = 0; i < m.subcatch_cells.size(); ++i)
        EXPECT_EQ(m.subcatch_cells[i].cell, n.subcatch_cells[i].cell) << i;
    EXPECT_EQ(m.refine_base, n.refine_base);
    EXPECT_EQ(m.refine_split, n.refine_split);
    EXPECT_EQ(m.vert_stencil_ptr, n.vert_stencil_ptr);
    EXPECT_EQ(m.vert_stencil_idx, n.vert_stencil_idx);
    EXPECT_EQ(m.vert_stencil_wt, n.vert_stencil_wt);
    EXPECT_EQ(x.leaf.tri, y.leaf.tri);
    EXPECT_EQ(x.leaf.node, y.leaf.node);
    EXPECT_EQ(x.leaf.level, y.leaf.level);
    EXPECT_EQ(x.leaf.green, y.leaf.green);
    EXPECT_EQ(x.leaf.base_cell, y.leaf.base_cell);
    EXPECT_EQ(x.leaf.leaf_vertex, y.leaf.leaf_vertex);
    EXPECT_EQ(x.leaf.vx, y.leaf.vx);
    EXPECT_EQ(x.run_of_authored, y.run_of_authored);
    EXPECT_EQ(x.level, y.level);
    EXPECT_EQ(x.pinned, y.pinned);
    EXPECT_EQ(x.cells_of_node, y.cells_of_node);
    EXPECT_EQ(x.identity, y.identity);
    EXPECT_EQ(x.overlaps.offset, y.overlaps.offset);
    EXPECT_EQ(x.overlaps.authored, y.overlaps.authored);
    EXPECT_EQ(x.overlaps.fraction, y.overlaps.fraction);
}

} // namespace

// Plan 2D_AMR_INCREMENTAL_RUN_MESH_PLAN_2026-12-22, I1: over random joins and splits the delta
// against the previous run mesh gives the full build's leaves and overlaps in the full build's
// order, its maps pair exactly the cells with the same vertices, and it names every change.
TEST(AmrRunMesh, DeltaAgainstThePreviousRunMeshIsTheFullBuild) {
    const Base b = grid(8, 7, 1.5);
    RefinementForest f = attachedMesherForest(b);
    MeshData a = authoredOf(f);
    BoundaryData bd;
    decorate(a, bd);
    const auto pinned = pinnedAuthoredCells(a, &bd, {});
    RunMesh run = buildRunMesh(f, a, pinned);
    RunMesh run_mb = buildRunMesh(f, a, pinned, true, true);
    (void)f.takeChangedNodes(); // the record starts with this run mesh

    std::mt19937 rng(7);
    int steps_with_change = 0, added_total = 0, removed_total = 0, identity_steps = 0;
    int changed_nodes_total = 0;
    RunMeshScratch scratch; // kept across the steps, as the router keeps it
    for (int step = 0; step < 40; ++step) {
        SCOPED_TRACE("step " + std::to_string(step));
        int changed = 0;
        if (step % 2 == 0) {
            // Join a random half of the eligible families.
            std::vector<int> families = eligibleFamilies(f, run, a);
            std::shuffle(families.begin(), families.end(), rng);
            families.resize(families.size() / 2 + (families.empty() ? 0 : 1));
            changed = f.coarsen(families);
        } else {
            // Split one to three random leaves that are not authored cells.
            std::vector<int> leaves;
            for (int n = 0; n < f.nodeCount(); ++n)
                if (f.isLeaf(n) && !f.authoredLeaf(n))
                    leaves.push_back(n);
            std::shuffle(leaves.begin(), leaves.end(), rng);
            leaves.resize(std::min<std::size_t>(leaves.size(), 1 + rng() % 3));
            changed = f.refine(leaves);
        }
        const std::vector<int> changed_nodes = f.takeChangedNodes();
        changed_nodes_total += static_cast<int>(changed_nodes.size());
        const RunMeshDelta d = runMeshDelta(f, run);
        const RunMesh full = buildRunMesh(f, a, pinned);
        const int nc = full.mesh.n_cells();

        // I6: the delta from the forest's record of changed nodes is the full enumeration's.
        {
            SCOPED_TRACE("delta from the changed nodes");
            const RunMeshDelta di = runMeshDelta(f, run, changed_nodes);
            EXPECT_EQ(di.leaf.tri, d.leaf.tri);
            EXPECT_EQ(di.leaf.node, d.leaf.node);
            EXPECT_EQ(di.leaf.level, d.leaf.level);
            EXPECT_EQ(di.leaf.green, d.leaf.green);
            EXPECT_EQ(di.leaf.base_cell, d.leaf.base_cell);
            EXPECT_EQ(di.leaf.leaf_vertex, d.leaf.leaf_vertex);
            EXPECT_EQ(di.leaf.vx, d.leaf.vx);
            EXPECT_EQ(di.leaf.vy, d.leaf.vy);
            EXPECT_EQ(di.leaf.vz, d.leaf.vz);
            EXPECT_EQ(di.overlaps.offset, d.overlaps.offset);
            EXPECT_EQ(di.overlaps.authored, d.overlaps.authored);
            EXPECT_EQ(di.overlaps.fraction, d.overlaps.fraction);
            EXPECT_EQ(di.old_of_new, d.old_of_new);
            EXPECT_EQ(di.new_of_old, d.new_of_old);
            EXPECT_EQ(di.n_added, d.n_added);
            EXPECT_EQ(di.n_removed, d.n_removed);
            if (changed > 0)
                EXPECT_FALSE(changed_nodes.empty());
            EXPECT_TRUE(f.takeChangedNodes().empty()) << "the record was not cleared";
        }

        // I2: the run mesh built from the delta is the full build, array for array.
        {
            SCOPED_TRACE("incremental build");
            const RunMesh inc = updateRunMesh(run, f, a, pinned, runMeshDelta(f, run), scratch);
            expectSameRunMesh(inc, full);
        }

        // The same with the mean bed (flat cells under AMR DYNAMIC): a run cell's bed is the mean
        // of the authored beds it covers, by covered area, from either build.
        {
            SCOPED_TRACE("mean bed");
            const RunMesh full_mb = buildRunMesh(f, a, pinned, true, true);
            const RunMesh inc_mb =
                updateRunMesh(run_mb, f, a, pinned, runMeshDelta(f, run_mb), scratch, true);
            expectSameRunMesh(inc_mb, full_mb);
            double covered = 0.0, held = 0.0;
            for (int c = 0; c < full_mb.mesh.n_cells(); ++c) {
                const auto uc = static_cast<std::size_t>(c);
                held += full_mb.mesh.tri_area[uc] * full_mb.mesh.tri_cz[uc];
            }
            for (int c = 0; c < a.n_cells(); ++c)
                covered +=
                    a.tri_area[static_cast<std::size_t>(c)] * a.tri_cz[static_cast<std::size_t>(c)];
            EXPECT_NEAR(held, covered, 1e-9 * std::abs(covered));
            run_mb = full_mb;
        }

        // The full build's leaves and overlaps, in its order.
        EXPECT_EQ(d.leaf.tri, full.leaf.tri);
        EXPECT_EQ(d.leaf.node, full.leaf.node);
        EXPECT_EQ(d.leaf.level, full.leaf.level);
        EXPECT_EQ(d.leaf.green, full.leaf.green);
        EXPECT_EQ(d.leaf.base_cell, full.leaf.base_cell);
        EXPECT_EQ(d.leaf.leaf_vertex, full.leaf.leaf_vertex);
        EXPECT_EQ(d.overlaps.offset, full.overlaps.offset);
        EXPECT_EQ(d.overlaps.authored, full.overlaps.authored);
        EXPECT_EQ(d.overlaps.fraction, full.overlaps.fraction);

        // The maps: inverse of each other, and a pair has the same vertices and level.
        ASSERT_EQ(d.old_of_new.size(), static_cast<std::size_t>(nc));
        ASSERT_EQ(d.new_of_old.size(), static_cast<std::size_t>(run.mesh.n_cells()));
        std::set<std::array<int, 3>> old_triples;
        for (int c = 0; c < run.mesh.n_cells(); ++c)
            old_triples.insert({run.mesh.cell_vertex(c, 0), run.mesh.cell_vertex(c, 1),
                                run.mesh.cell_vertex(c, 2)});
        int added = 0, removed = 0;
        for (int p = 0; p < nc; ++p) {
            const int c = d.old_of_new[static_cast<std::size_t>(p)];
            const std::array<int, 3> t{full.mesh.cell_vertex(p, 0), full.mesh.cell_vertex(p, 1),
                                       full.mesh.cell_vertex(p, 2)};
            if (c < 0) {
                ++added;
                EXPECT_EQ(old_triples.count(t), 0u) << "new cell " << p << " was in the old mesh";
                continue;
            }
            ASSERT_LT(c, run.mesh.n_cells());
            EXPECT_EQ(d.new_of_old[static_cast<std::size_t>(c)], p);
            EXPECT_TRUE(sameTriple(run.mesh, c, full.mesh, p)) << "new " << p << " old " << c;
            EXPECT_EQ(run.level[static_cast<std::size_t>(c)],
                      full.level[static_cast<std::size_t>(p)]);
            EXPECT_EQ(run.leaf.node[static_cast<std::size_t>(c)],
                      full.leaf.node[static_cast<std::size_t>(p)]);
        }
        for (int c = 0; c < run.mesh.n_cells(); ++c) {
            const int p = d.new_of_old[static_cast<std::size_t>(c)];
            if (p < 0)
                ++removed;
            else
                EXPECT_EQ(d.old_of_new[static_cast<std::size_t>(p)], c);
        }
        EXPECT_EQ(d.n_added, added);
        EXPECT_EQ(d.n_removed, removed);
        EXPECT_EQ(nc - added, run.mesh.n_cells() - removed) << "the unchanged cells disagree";
        if (changed == 0) {
            EXPECT_EQ(added, 0);
            EXPECT_EQ(removed, 0);
            ++identity_steps;
        } else {
            EXPECT_GT(added + removed, 0);
            ++steps_with_change;
        }
        added_total += added;
        removed_total += removed;
        run = full;
    }
    EXPECT_GT(steps_with_change, 10);
    EXPECT_GT(added_total, 0);
    EXPECT_GT(removed_total, 0);

    // With the forest unchanged the delta is the identity, and the incremental build the mesh.
    {
        SCOPED_TRACE("unchanged forest");
        expectSameRunMesh(updateRunMesh(run, f, a, pinned, runMeshDelta(f, run)), run);
    }
    const RunMeshDelta same = runMeshDelta(f, run);
    EXPECT_EQ(same.n_added, 0);
    EXPECT_EQ(same.n_removed, 0);
    EXPECT_EQ(same.overlaps.authored, run.overlaps.authored);
    for (int p = 0; p < run.mesh.n_cells(); ++p)
        EXPECT_EQ(same.old_of_new[static_cast<std::size_t>(p)], p);
    EXPECT_TRUE(f.takeChangedNodes().empty());
    const RunMeshDelta same_i = runMeshDelta(f, run, std::span<const int>{});
    EXPECT_EQ(same_i.old_of_new, same.old_of_new);
    EXPECT_EQ(same_i.overlaps.authored, same.overlaps.authored);
    EXPECT_EQ(same_i.leaf.tri, same.leaf.tri);

    // A delta against a run mesh of another forest is refused, and so is a node of another.
    const Base other = grid(4, 4, 0.5);
    const RefinementForest g = attachedMesherForest(other);
    EXPECT_THROW((void)runMeshDelta(g, run), std::invalid_argument);
    EXPECT_THROW((void)runMeshDelta(g, run, std::span<const int>{}), std::invalid_argument);
    const int not_a_node[] = {f.nodeCount()};
    EXPECT_THROW((void)runMeshDelta(f, run, not_a_node), std::invalid_argument);
    std::printf("[AMR-I1] delta: %d steps changed the mesh, %d left it (%d added, %d removed in "
                "all), %d cells now; %d changed nodes recorded in all\n",
                steps_with_change, identity_steps, added_total, removed_total, run.mesh.n_cells(),
                changed_nodes_total);
}

namespace {

void expectSameEdges(const InertialEdges& x, const InertialEdges& y) {
    EXPECT_EQ(x.ne, y.ne);
    EXPECT_EQ(x.needs.vfr_faces, y.needs.vfr_faces);
    EXPECT_EQ(x.needs.n_face, y.needs.n_face);
    EXPECT_EQ(x.needs.n2_face, y.needs.n2_face);
    EXPECT_EQ(x.cL, y.cL);
    EXPECT_EQ(x.cR, y.cR);
    EXPECT_EQ(x.slotL, y.slotL);
    EXPECT_EQ(x.slotR, y.slotR);
    EXPECT_EQ(x.xi, y.xi);
    EXPECT_EQ(x.conveyance, y.conveyance);
    EXPECT_EQ(x.inv_dx, y.inv_dx);
    EXPECT_EQ(x.zface, y.zface);
    EXPECT_EQ(x.ze_lo, y.ze_lo);
    EXPECT_EQ(x.ze_hi, y.ze_hi);
    EXPECT_EQ(x.nx, y.nx);
    EXPECT_EQ(x.ny, y.ny);
    EXPECT_EQ(x.mx, y.mx);
    EXPECT_EQ(x.my, y.my);
    EXPECT_EQ(x.inv_dx_normal, y.inv_dx_normal);
    EXPECT_EQ(x.n2_face, y.n2_face);
    EXPECT_EQ(x.n_face, y.n_face);
    EXPECT_EQ(x.cell_lchar, y.cell_lchar);
    EXPECT_EQ(x.cell_lpos, y.cell_lpos);
    EXPECT_EQ(x.cell_ptr, y.cell_ptr);
    EXPECT_EQ(x.cell_edge, y.cell_edge);
    EXPECT_EQ(x.cell_sign, y.cell_sign);
    EXPECT_EQ(x.cell_arm_x, y.cell_arm_x);
    EXPECT_EQ(x.cell_arm_y, y.cell_arm_y);
}

} // namespace

// I3: the edge table updated through the cell maps is the table a fresh build gives, array for
// array, over random joins and splits, for every set of needs, with the buffer reused as the
// router reuses it.
TEST(AmrRunMesh, EdgeTableUpdateIsTheBuild) {
    const Base b = grid(8, 7, 1.5);
    RefinementForest f = attachedMesherForest(b);
    MeshData a = authoredOf(f);
    BoundaryData bd;
    decorate(a, bd);
    const auto pinned = pinnedAuthoredCells(a, &bd, {});
    RunMesh run = buildRunMesh(f, a, pinned);
    (void)f.takeChangedNodes();

    constexpr std::size_t kVariants = 3;
    const InertialEdges::Needs variants[kVariants] = {
        {true, true, true}, {false, false, false}, {true, false, true}};
    InertialEdges prev[kVariants], buf[kVariants];
    for (std::size_t v = 0; v < kVariants; ++v)
        prev[v].build(run.mesh, variants[v]);

    std::mt19937 rng(11);
    int faces_total = 0, faces_kept = 0;
    for (int step = 0; step < 40; ++step) {
        SCOPED_TRACE("step " + std::to_string(step));
        if (step % 2 == 0) {
            std::vector<int> families = eligibleFamilies(f, run, a);
            std::shuffle(families.begin(), families.end(), rng);
            families.resize(families.size() / 2 + (families.empty() ? 0 : 1));
            f.coarsen(families);
        } else {
            std::vector<int> leaves;
            for (int n = 0; n < f.nodeCount(); ++n)
                if (f.isLeaf(n) && !f.authoredLeaf(n))
                    leaves.push_back(n);
            std::shuffle(leaves.begin(), leaves.end(), rng);
            leaves.resize(std::min<std::size_t>(leaves.size(), 1 + rng() % 3));
            f.refine(leaves);
        }
        RunMeshDelta d = runMeshDelta(f, run, f.takeChangedNodes());
        const std::vector<int> old_of_new = d.old_of_new;
        RunMesh next = updateRunMesh(run, f, a, pinned, std::move(d));
        for (std::size_t v = 0; v < kVariants; ++v) {
            SCOPED_TRACE("needs variant " + std::to_string(v));
            InertialEdges full;
            full.build(next.mesh, variants[v]);
            buf[v].update(next.mesh, prev[v], old_of_new);
            expectSameEdges(buf[v], full);
            std::swap(prev[v], buf[v]);
        }
        for (int e = 0; e < prev[0].ne; ++e) {
            ++faces_total;
            if (old_of_new[static_cast<std::size_t>(prev[0].cL[static_cast<std::size_t>(e)])] >=
                    0 &&
                old_of_new[static_cast<std::size_t>(prev[0].cR[static_cast<std::size_t>(e)])] >= 0)
                ++faces_kept;
        }
        run = std::move(next);
    }
    EXPECT_GT(faces_kept, 0);
    EXPECT_GT(faces_total, faces_kept);

    // A map that does not fit the mesh is refused.
    InertialEdges bad;
    EXPECT_THROW(bad.update(run.mesh, prev[0], std::span<const int>{}), std::invalid_argument);
    std::printf("[AMR-I3] edge table: %d of %d faces over 40 steps copied from the previous "
                "table\n",
                faces_kept, faces_total);
}

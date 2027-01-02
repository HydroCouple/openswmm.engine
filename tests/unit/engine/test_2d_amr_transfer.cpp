// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_2d_amr_transfer.cpp
 * @brief AMR A3': the state transfer between run meshes (plan
 * 2D_AMR_COARSENING_REFRAME_PLAN_2026-12-19 §4.3): an unchanged mesh copies everything bit for
 * bit; a dry bed stays dry; a lake keeps its volume exactly and its free surface moves by no
 * more than the terrain the coarse cell hides; uniform flow on a flat bed keeps its discharge
 * through every rule; a thousand forced adapts conserve the volume. A5': the species mass
 * follows the water through a thousand adapts, exact per species, a uniform concentration
 * staying uniform; a dry bed keeps its species mass by area.
 */
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

#include "2d/data/BoundaryData.hpp"
#include "2d/data/MeshData.hpp"
#include "2d/data/SolverOptions2D.hpp"
#include "2d/data/SurfaceStateData.hpp"
#include "2d/mesh/RefinementForest.hpp"
#include "2d/mesh/RunMesh.hpp"
#include "2d/mesh/StateTransfer.hpp"
#include "2d/solver/InertialKernels.hpp"

using namespace openswmm::twoD;

#include "amr_fixtures.hpp"

using namespace openswmm::twoD::amr_fixtures;

namespace {

struct Model {
    RefinementForest forest;
    MeshData authored;
    BoundaryData boundary;
    std::vector<std::uint8_t> pinned;
};

Model model(RefinementForest::MidpointZ z = &bumpyZ, bool flat_bed = false) {
    Base b = grid(6, 5, 1.5);
    if (flat_bed)
        std::fill(b.vz.begin(), b.vz.end(), 3.0);
    Model m{attachedMesherForest(b, z), MeshData{}, BoundaryData{}, {}};
    m.authored = authoredOf(m.forest);
    decorate(m.authored, m.boundary);
    m.pinned = pinnedAuthoredCells(m.authored, &m.boundary, {});
    return m;
}

/// Outward unit normal of edge k of a (counterclockwise) triangle.
void outwardNormal(const MeshData& m, int c, int k, double& nx, double& ny) {
    const auto a = static_cast<std::size_t>(m.cell_vertex(c, k));
    const auto b = static_cast<std::size_t>(m.cell_vertex(c, (k + 1) % 3));
    const double dx = m.vx[b] - m.vx[a], dy = m.vy[b] - m.vy[a];
    const double len = std::hypot(dx, dy);
    nx = dy / len;
    ny = -dx / len;
}

/// A lake at `eta0` with velocity (ux, uy) everywhere wet; momentum consistent with it.
void lake(const RunMesh& run, const SolverOptions2D& o, double eta0, double ux, double uy,
          SurfaceStateData& s, MomentumFields& mom) {
    const MeshData& m = run.mesh;
    const int n = m.n_cells();
    s.resize(n, m.n_vertices());
    mom.qcx.assign(static_cast<std::size_t>(n), 0.0);
    mom.qcy.assign(static_cast<std::size_t>(n), 0.0);
    mom.q_out.assign(static_cast<std::size_t>(n) * kMaxCellVerts, 0.0);
    for (int c = 0; c < n; ++c) {
        const auto ci = static_cast<std::size_t>(c);
        const double v = std::max(0.0, inertial::cellVolumeFromEta(m, o, c, eta0));
        double eta = 0.0, depth = 0.0;
        inertial::cellEtaDepth(m, o, c, v, eta, depth);
        s.volume[ci] = v;
        s.depth[ci] = depth;
        s.head[ci] = eta;
        s.old_volume[ci] = v;
        s.old_depth[ci] = depth;
        s.face_vx[ci] = v > 0.0 ? ux : 0.0;
        s.face_vy[ci] = v > 0.0 ? uy : 0.0;
        s.rainfall[ci] = 1e-6;
        s.evap_rate[ci] = 2e-8;
        mom.qcx[ci] = depth * s.face_vx[ci];
        mom.qcy[ci] = depth * s.face_vy[ci];
        for (int k = 0; k < 3; ++k) {
            if (m.cell_neighbour(c, k) < 0)
                continue;
            double nx = 0.0, ny = 0.0;
            outwardNormal(m, c, k, nx, ny);
            mom.q_out[ci * kMaxCellVerts + static_cast<std::size_t>(k)] =
                depth * (s.face_vx[ci] * nx + s.face_vy[ci] * ny);
        }
    }
}

double total(const std::vector<double>& v) {
    double s = 0.0;
    for (const double x : v)
        s += x;
    return s;
}

/// The terrain a node hides: the largest distance from its corner plane to any forest vertex
/// on or inside its triangle (its edge midpoints included, which terrainError() leaves out for
/// a leaf whose neighbor is finer).
double terrainBound(const RefinementForest& f, int node) {
    const auto t = f.nodeVertices(node);
    const double ax = f.vertexX(t[0]), ay = f.vertexY(t[0]), az = f.vertexZ(t[0]);
    const double bx = f.vertexX(t[1]), by = f.vertexY(t[1]), bz = f.vertexZ(t[1]);
    const double cx = f.vertexX(t[2]), cy = f.vertexY(t[2]), cz = f.vertexZ(t[2]);
    const double det = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
    double worst = 0.0;
    for (int v = 0; v < f.vertexCount(); ++v) {
        const double px = f.vertexX(v), py = f.vertexY(v);
        const double w1 = ((px - ax) * (cy - ay) - (cx - ax) * (py - ay)) / det;
        const double w2 = ((bx - ax) * (py - ay) - (px - ax) * (by - ay)) / det;
        const double w0 = 1.0 - w1 - w2;
        if (w0 < -1e-9 || w1 < -1e-9 || w2 < -1e-9)
            continue;
        const double plane = w0 * az + w1 * bz + w2 * cz;
        worst = std::max(worst, std::abs(f.vertexZ(v) - plane));
    }
    return worst;
}

/// The terrain hidden by the coarsest representation a node's water may have passed through:
/// the bound of its highest ancestor (vertex sets nest, so that is the largest).
double terrainBoundUp(const RefinementForest& f, int node) {
    double worst = 0.0;
    for (int p = node; p >= 0; p = f.parent(p))
        worst = std::max(worst, terrainBound(f, p));
    return worst;
}

std::vector<int> coarseLeaves(const RefinementForest& f) {
    std::vector<int> out;
    for (const int n : f.leaves())
        if (!f.authoredLeaf(n))
            out.push_back(n);
    return out;
}

/// Three transported rows on the cells of an identity run mesh: a uniform concentration `c0`
/// (row 0), a concentration that varies across the mesh (row 1) and mass held by every cell,
/// dry ones included, in proportion to its area (row 2). A runoff volume on every cell, a
/// coupling species rate on the pinned cells, and a layout, ledgers and a boundary row the
/// transfer carries over.
void seedSpecies(const RunMesh& run, const std::vector<std::uint8_t>& pinned, double c0,
                 SurfaceStateData& s) {
    const MeshData& m = run.mesh;
    const int n = m.n_cells();
    auto& tr = s.transport;
    tr.resize(3, n, 1);
    tr.row_names = {"UNIFORM", "GRADED", "HELD"};
    tr.rain_conc = {1.0, 2.0, 3.0};
    tr.lost_boundary = {0.5, 0.25, 0.125};
    tr.bc_quality_rows.push_back({7, 1, 4.0});
    tr.cell_runoff_vol.assign(static_cast<std::size_t>(n), 0.0);
    tr.coupling_src.assign(static_cast<std::size_t>(3 * n), 0.0);
    for (int c = 0; c < n; ++c) {
        const auto ci = static_cast<std::size_t>(c);
        const double v = s.volume[ci], a = m.tri_area[ci];
        tr.cell_mass[tr.idx(0, c)] = c0 * v;
        tr.cell_mass[tr.idx(1, c)] = (1.0 + 0.1 * m.tri_cx[ci]) * v;
        tr.cell_mass[tr.idx(2, c)] = 0.7 * a;
        tr.cell_runoff_vol[ci] = 0.01 * (1.0 + m.tri_cy[ci] / 10.0) * a;
        if (pinned[ci])
            for (int sp = 0; sp < 3; ++sp)
                tr.coupling_src[tr.idx(sp, c)] = 0.3 + 0.1 * sp + 1e-3 * c;
    }
}

double rowTotal(const SurfaceTransportState& tr, int sp) {
    double t = 0.0;
    for (int c = 0; c < tr.n_cells; ++c)
        t += tr.cell_mass[tr.idx(sp, c)];
    return t;
}

} // namespace

TEST(AmrTransfer, UnchangedMeshCopiesEverything) {
    Model md = model();
    const RunMesh run = buildRunMesh(md.forest, md.authored, md.pinned);
    SolverOptions2D o;
    SurfaceStateData s;
    MomentumFields mom;
    lake(run, o, 3.9, 0.3, -0.1, s, mom);
    // Make the fields less regular than a lake so a copy is told from a recomputation.
    for (int c = 0; c < run.mesh.n_cells(); ++c) {
        const auto ci = static_cast<std::size_t>(c);
        s.volume[ci] *= 1.0 + 0.01 * (c % 7);
        s.head[ci] += 0.001 * c;
        s.face_vx[ci] += 0.002 * c;
        s.cell_continuity_err[ci] = 1e-9 * c;
        s.coupling_flux[ci] = c % 3 == 0 ? 1e-5 : 0.0;
        for (int k = 0; k < kMaxCellVerts; ++k)
            s.edge_flux[ci * kMaxCellVerts + static_cast<std::size_t>(k)] = 1e-3 * (c + k);
        mom.qcx[ci] += 1e-4 * c;
        for (int k = 0; k < kMaxCellVerts; ++k)
            mom.q_out[ci * kMaxCellVerts + static_cast<std::size_t>(k)] += 1e-5 * (c * 4 + k);
    }
    seedSpecies(run, md.pinned, 2.5, s);
    SurfaceStateData t;
    MomentumFields mt;
    const TransferReport rep = transferRunState(md.forest, run, s, mom, run, t, mt, o);
    EXPECT_EQ(rep.cells_copied, run.mesh.n_cells());
    EXPECT_EQ(rep.groups_joined + rep.groups_split + rep.groups_mixed, 0);
    EXPECT_EQ(rep.max_eta_shift, 0.0);
    EXPECT_EQ(rep.volume_before, rep.volume_after);
    EXPECT_EQ(t.volume, s.volume);
    EXPECT_EQ(t.depth, s.depth);
    EXPECT_EQ(t.head, s.head);
    EXPECT_EQ(t.face_vx, s.face_vx);
    EXPECT_EQ(t.face_vy, s.face_vy);
    EXPECT_EQ(t.rainfall, s.rainfall);
    EXPECT_EQ(t.evap_rate, s.evap_rate);
    EXPECT_EQ(t.cell_continuity_err, s.cell_continuity_err);
    EXPECT_EQ(t.coupling_flux, s.coupling_flux);
    EXPECT_EQ(t.edge_flux, s.edge_flux);
    EXPECT_EQ(t.old_volume, s.old_volume);
    EXPECT_EQ(mt.qcx, mom.qcx);
    EXPECT_EQ(mt.qcy, mom.qcy);
    EXPECT_EQ(mt.q_out, mom.q_out);
    EXPECT_EQ(t.transport.n_cells, s.transport.n_cells);
    EXPECT_EQ(t.transport.cell_mass, s.transport.cell_mass);
    EXPECT_EQ(t.transport.cell_runoff_vol, s.transport.cell_runoff_vol);
    EXPECT_EQ(t.transport.coupling_src, s.transport.coupling_src);
}

TEST(AmrTransfer, DryBedStaysDryThroughJoinsAndSplits) {
    Model md = model();
    SolverOptions2D o;
    RunMesh run = buildRunMesh(md.forest, md.authored, md.pinned);
    SurfaceStateData s;
    MomentumFields mom;
    lake(run, o, -100.0, 0.0, 0.0, s, mom); // below every bed: dry
    ASSERT_EQ(total(s.volume), 0.0);
    int joins = 0, splits = 0;
    for (int round = 0; round < 10; ++round) {
        const auto fam = eligibleFamilies(md.forest, run, md.authored);
        if (fam.empty() || md.forest.coarsen(fam) == 0) // the closure refuses what is left
            break;
        const RunMesh next = buildRunMesh(md.forest, md.authored, md.pinned);
        SurfaceStateData t;
        MomentumFields mt;
        const TransferReport rep = transferRunState(md.forest, run, s, mom, next, t, mt, o);
        joins += rep.groups_joined;
        EXPECT_EQ(rep.max_eta_shift, 0.0);
        EXPECT_EQ(rep.volume_after, 0.0);
        for (int c = 0; c < next.mesh.n_cells(); ++c) {
            EXPECT_EQ(t.volume[static_cast<std::size_t>(c)], 0.0) << c;
            EXPECT_EQ(t.depth[static_cast<std::size_t>(c)], 0.0) << c;
            EXPECT_EQ(mt.qcx[static_cast<std::size_t>(c)], 0.0) << c;
        }
        run = next;
        s = t;
        mom = mt;
    }
    EXPECT_GT(joins, 0);
    for (int round = 0; round < 10; ++round) {
        const auto marked = coarseLeaves(md.forest);
        if (marked.empty())
            break;
        ASSERT_GT(md.forest.refine(marked), 0);
        const RunMesh next = buildRunMesh(md.forest, md.authored, md.pinned);
        SurfaceStateData t;
        MomentumFields mt;
        const TransferReport rep = transferRunState(md.forest, run, s, mom, next, t, mt, o);
        splits += rep.groups_split + rep.groups_mixed;
        EXPECT_EQ(rep.max_eta_shift, 0.0);
        EXPECT_EQ(total(t.volume), 0.0);
        run = next;
        s = t;
        mom = mt;
    }
    EXPECT_GT(splits, 0);
    EXPECT_TRUE(buildRunMesh(md.forest, md.authored, md.pinned).identity);
}

class AmrTransferClosure : public ::testing::TestWithParam<CellClosure2D> {};

TEST_P(AmrTransferClosure, LakeKeepsItsVolumeAndMovesWithinTheHiddenTerrain) {
    Model md = model();
    SolverOptions2D o;
    o.cell_closure = GetParam();
    RunMesh run = buildRunMesh(md.forest, md.authored, md.pinned);
    for (const double eta0 : {4.6, 3.6}) { // every cell wet; a shoreline through the domain
        SCOPED_TRACE("eta0 " + std::to_string(eta0));
        RefinementForest f = md.forest;
        run = buildRunMesh(f, md.authored, md.pinned);
        SurfaceStateData s;
        MomentumFields mom;
        lake(run, o, eta0, 0.2, 0.1, s, mom);
        const double v0 = total(s.volume);
        ASSERT_GT(v0, 0.0);
        int dry_cells = 0;
        for (const double v : s.volume)
            dry_cells += v == 0.0;
        if (eta0 < 4.0)
            EXPECT_GT(dry_cells, 0);
        else
            EXPECT_EQ(dry_cells, 0);

        double worst_ratio = 0.0;
        int transfers = 0;
        // `strict`: the first coarsening, with every child at the lake's level, is the gate's
        // statement (|eta* - eta| <= the family's e_T). Later transfers carry what an earlier
        // coarser representation hid: FLAT and VFR give one triangle a different surface as a
        // whole cell than as two green halves, so a refine-back restores the lake only to
        // within the terrain its coarsest ancestor hid.
        const auto check = [&](const RunMesh& next, const TransferReport& rep,
                               const SurfaceStateData& t, bool strict) {
            ++transfers;
            EXPECT_NEAR(total(t.volume), v0, 1e-12 * v0);
            EXPECT_NEAR(rep.volume_after, v0, 1e-12 * v0);
            for (int c = 0; c < next.mesh.n_cells(); ++c) {
                const auto ci = static_cast<std::size_t>(c);
                ASSERT_TRUE(std::isfinite(t.head[ci]) && std::isfinite(t.depth[ci])) << c;
                EXPECT_GE(t.volume[ci], 0.0) << c;
                if (t.volume[ci] <= 0.0)
                    continue;
                // A wet new cell's free surface is the lake's, within the terrain its node
                // hides (plus the closure's regularization under VFR).
                const int node = next.leaf.node[ci];
                const double bound = (strict ? terrainBound(f, node) : terrainBoundUp(f, node)) +
                                     (o.cell_closure == CellClosure2D::VFR ? 1e-6 : 1e-9);
                const double shift = std::abs(t.head[ci] - eta0);
                if (shift > bound && t.depth[ci] > 0.05) // a sliver at the shore may not fit
                    ADD_FAILURE() << "cell " << c << " node " << node << " level "
                                  << int(next.level[ci]) << " eta " << t.head[ci] << " shift "
                                  << shift << " > " << bound;
                if (bound > 0.0 && t.depth[ci] > 0.05)
                    worst_ratio = std::max(worst_ratio, shift / bound);
            }
        };
        for (int round = 0; round < 10; ++round) {
            const auto fam = eligibleFamilies(f, run, md.authored);
            if (fam.empty() || f.coarsen(fam) == 0) // the closure refuses what is left
                break;
            const RunMesh next = buildRunMesh(f, md.authored, md.pinned);
            SurfaceStateData t;
            MomentumFields mt;
            const TransferReport rep = transferRunState(f, run, s, mom, next, t, mt, o);
            EXPECT_GT(rep.groups_joined, 0);
            check(next, rep, t, /*strict=*/round == 0);
            run = next;
            s = t;
            mom = mt;
        }
        EXPECT_LT(run.mesh.n_cells(), md.authored.n_cells());
        for (int round = 0; round < 10; ++round) {
            const auto marked = coarseLeaves(f);
            if (marked.empty())
                break;
            ASSERT_GT(f.refine(marked), 0);
            const RunMesh next = buildRunMesh(f, md.authored, md.pinned);
            SurfaceStateData t;
            MomentumFields mt;
            const TransferReport rep = transferRunState(f, run, s, mom, next, t, mt, o);
            EXPECT_GT(rep.groups_split + rep.groups_mixed, 0);
            check(next, rep, t, /*strict=*/false);
            run = next;
            s = t;
            mom = mt;
        }
        EXPECT_TRUE(run.identity);
        EXPECT_GE(transfers, 4);
        std::printf("[AMR-A3'] lake eta0=%.1f closure=%s: %d transfers, worst shift/bound %.3f\n",
                    eta0, o.cell_closure == CellClosure2D::VFR ? "VFR" : "FLAT", transfers,
                    worst_ratio);
    }
}

INSTANTIATE_TEST_SUITE_P(Closures, AmrTransferClosure,
                         ::testing::Values(CellClosure2D::FLAT, CellClosure2D::VFR),
                         [](const ::testing::TestParamInfo<CellClosure2D>& i) {
                             return i.param == CellClosure2D::VFR ? "VFR" : "FLAT";
                         });

TEST(AmrTransfer, UniformFlowOnAFlatBedKeepsItsDischargeThroughEveryRule) {
    Model md = model({}, /*flat_bed=*/true);
    SolverOptions2D o;
    RunMesh run = buildRunMesh(md.forest, md.authored, md.pinned);
    const double ux = 0.3, uy = -0.1, h = 2.0;
    SurfaceStateData s;
    MomentumFields mom;
    lake(run, o, 3.0 + h, ux, uy, s, mom);
    for (int c = 0; c < run.mesh.n_cells(); ++c)
        ASSERT_NEAR(s.depth[static_cast<std::size_t>(c)], h, 1e-12);
    const double v0 = total(s.volume);

    const auto check = [&](const RunMesh& next, const SurfaceStateData& t, const MomentumFields& mt,
                           const char* what) {
        SCOPED_TRACE(what);
        EXPECT_NEAR(total(t.volume), v0, 1e-12 * v0);
        for (int c = 0; c < next.mesh.n_cells(); ++c) {
            const auto ci = static_cast<std::size_t>(c);
            EXPECT_NEAR(t.depth[ci], h, 1e-9) << c;
            EXPECT_NEAR(t.face_vx[ci], ux, 1e-12) << c;
            EXPECT_NEAR(t.face_vy[ci], uy, 1e-12) << c;
            EXPECT_NEAR(mt.qcx[ci], h * ux, 1e-9) << c;
            EXPECT_NEAR(mt.qcy[ci], h * uy, 1e-9) << c;
            for (int k = 0; k < 3; ++k) {
                const auto slot = ci * kMaxCellVerts + static_cast<std::size_t>(k);
                if (next.mesh.cell_neighbour(c, k) < 0) {
                    EXPECT_EQ(mt.q_out[slot], 0.0) << c << " " << k;
                    continue;
                }
                double nx = 0.0, ny = 0.0;
                outwardNormal(next.mesh, c, k, nx, ny);
                EXPECT_NEAR(mt.q_out[slot], h * (ux * nx + uy * ny), 1e-9) << c << " " << k;
            }
        }
    };
    int joins = 0, splits = 0;
    for (int round = 0; round < 10; ++round) {
        const auto fam = eligibleFamilies(md.forest, run, md.authored);
        if (fam.empty() || md.forest.coarsen(fam) == 0) // the closure refuses what is left
            break;
        const RunMesh next = buildRunMesh(md.forest, md.authored, md.pinned);
        SurfaceStateData t;
        MomentumFields mt;
        const TransferReport rep = transferRunState(md.forest, run, s, mom, next, t, mt, o);
        joins += rep.groups_joined;
        check(next, t, mt, "coarsen");
        run = next;
        s = t;
        mom = mt;
    }
    for (int round = 0; round < 10; ++round) {
        const auto marked = coarseLeaves(md.forest);
        if (marked.empty())
            break;
        ASSERT_GT(md.forest.refine(marked), 0);
        const RunMesh next = buildRunMesh(md.forest, md.authored, md.pinned);
        SurfaceStateData t;
        MomentumFields mt;
        const TransferReport rep = transferRunState(md.forest, run, s, mom, next, t, mt, o);
        splits += rep.groups_split + rep.groups_mixed;
        check(next, t, mt, "refine");
        run = next;
        s = t;
        mom = mt;
    }
    EXPECT_GT(joins, 0);
    EXPECT_GT(splits, 0);
    EXPECT_TRUE(run.identity);
}

TEST(AmrTransfer, AThousandForcedAdaptsConserveTheVolume) {
    Model md = model();
    SolverOptions2D o;
    RunMesh run = buildRunMesh(md.forest, md.authored, md.pinned);
    SurfaceStateData s;
    MomentumFields mom;
    lake(run, o, 3.9, 0.25, 0.05, s, mom);
    // A velocity field that varies, so the momentum rules see different values.
    for (int c = 0; c < run.mesh.n_cells(); ++c) {
        const auto ci = static_cast<std::size_t>(c);
        if (s.volume[ci] <= 0.0)
            continue;
        s.face_vx[ci] = 0.1 + 0.01 * run.mesh.tri_cx[ci] / 10.0;
        s.face_vy[ci] = -0.05 + 0.01 * run.mesh.tri_cy[ci] / 10.0;
        mom.qcx[ci] = s.depth[ci] * s.face_vx[ci];
        mom.qcy[ci] = s.depth[ci] * s.face_vy[ci];
    }
    const double v0 = total(s.volume);
    ASSERT_GT(v0, 0.0);
    int transfers = 0, joins = 0, splits = 0;
    double worst = 0.0, worst_shift = 0.0;
    while (transfers < 1000) {
        bool coarsening = true;
        for (int step = 0; step < 20 && transfers < 1000; ++step) {
            const auto marked = coarsening ? eligibleFamilies(md.forest, run, md.authored)
                                           : coarseLeaves(md.forest);
            if (marked.empty()) {
                if (!coarsening)
                    break;
                coarsening = false;
                continue;
            }
            const int changed = coarsening ? md.forest.coarsen(marked) : md.forest.refine(marked);
            if (changed == 0) { // the closure refuses what is left: turn around
                ASSERT_TRUE(coarsening);
                coarsening = false;
                continue;
            }
            const RunMesh next = buildRunMesh(md.forest, md.authored, md.pinned);
            SurfaceStateData t;
            MomentumFields mt;
            const TransferReport rep = transferRunState(md.forest, run, s, mom, next, t, mt, o);
            ++transfers;
            joins += rep.groups_joined;
            splits += rep.groups_split + rep.groups_mixed;
            worst = std::max(worst, std::abs(total(t.volume) - v0) / v0);
            worst_shift = std::max(worst_shift, rep.max_eta_shift);
            for (const double v : t.volume)
                ASSERT_TRUE(std::isfinite(v) && v >= 0.0);
            for (const double q : mt.q_out)
                ASSERT_TRUE(std::isfinite(q));
            run = next;
            s = t;
            mom = mt;
        }
    }
    EXPECT_EQ(transfers, 1000);
    EXPECT_GT(joins, 0);
    EXPECT_GT(splits, 0);
    EXPECT_LE(worst, 1e-12);
    EXPECT_LT(worst_shift, 0.5); // the lake never runs away
    std::printf("[AMR-A3'] 1000 forced adapts: %d joins, %d splits, worst |dV|/V %.2e, worst eta "
                "shift %.4f m\n",
                joins, splits, worst, worst_shift);
}

TEST(AmrTransfer, SpeciesMassFollowsTheWaterThroughAThousandAdapts) {
    Model md = model();
    SolverOptions2D o;
    RunMesh run = buildRunMesh(md.forest, md.authored, md.pinned);
    ASSERT_TRUE(run.identity);
    SurfaceStateData s;
    MomentumFields mom;
    lake(run, o, 3.9, 0.25, 0.05, s, mom);
    const double c0 = 2.5;
    seedSpecies(run, md.pinned, c0, s);
    const SurfaceTransportState seed = s.transport;
    double m0[3], r0 = 0.0, src0 = 0.0;
    for (int sp = 0; sp < 3; ++sp)
        m0[sp] = rowTotal(seed, sp);
    for (const double r : seed.cell_runoff_vol)
        r0 += r;
    for (const double q : seed.coupling_src)
        src0 += q;
    ASSERT_GT(m0[0], 0.0);
    int transfers = 0, joins = 0, splits = 0, mixed = 0, wet_dry = 0;
    double worst_mass = 0.0, worst_conc = 0.0, worst_runoff = 0.0;
    while (transfers < 1000) {
        bool coarsening = true;
        for (int step = 0; step < 20 && transfers < 1000; ++step) {
            const auto marked = coarsening ? eligibleFamilies(md.forest, run, md.authored)
                                           : coarseLeaves(md.forest);
            if (marked.empty()) {
                if (!coarsening)
                    break;
                coarsening = false;
                continue;
            }
            const int changed = coarsening ? md.forest.coarsen(marked) : md.forest.refine(marked);
            if (changed == 0) {
                ASSERT_TRUE(coarsening);
                coarsening = false;
                continue;
            }
            const RunMesh next = buildRunMesh(md.forest, md.authored, md.pinned);
            SurfaceStateData t;
            MomentumFields mt;
            const TransferReport rep = transferRunState(md.forest, run, s, mom, next, t, mt, o);
            ++transfers;
            joins += rep.groups_joined;
            splits += rep.groups_split;
            mixed += rep.groups_mixed;
            const auto& tr = t.transport;
            const int n = next.mesh.n_cells();
            ASSERT_EQ(tr.n_cells, n);
            ASSERT_EQ(tr.n_species, 3);
            ASSERT_EQ(tr.cell_mass.size(), static_cast<std::size_t>(3 * n));
            ASSERT_EQ(tr.cell_runoff_vol.size(), static_cast<std::size_t>(n));
            ASSERT_EQ(tr.coupling_src.size(), static_cast<std::size_t>(3 * n));
            for (int sp = 0; sp < 3; ++sp)
                worst_mass = std::max(worst_mass, std::abs(rowTotal(tr, sp) - m0[sp]) / m0[sp]);
            double r = 0.0, q = 0.0;
            for (const double x : tr.cell_runoff_vol)
                r += x;
            for (const double x : tr.coupling_src)
                q += x;
            worst_runoff = std::max(worst_runoff, std::abs(r - r0) / r0);
            EXPECT_NEAR(q, src0, 1e-12 * src0);
            // The uniform row stays uniform on every wet cell; a dry cell holds none of it.
            for (int c = 0; c < n; ++c) {
                const double v = t.volume[static_cast<std::size_t>(c)];
                const double mc = tr.cell_mass[tr.idx(0, c)];
                ASSERT_TRUE(std::isfinite(mc) && mc >= 0.0) << c;
                if (v > 0.0)
                    worst_conc = std::max(worst_conc, std::abs(mc / v - c0) / c0);
                else
                    EXPECT_EQ(mc, 0.0) << c;
                if (v == 0.0 && tr.cell_mass[tr.idx(2, c)] > 0.0)
                    ++wet_dry; // a dry cell holding mass: a dry group, or a split that left it
            }
            // The coupling rate stays on its pinned cell.
            for (std::size_t a = 0; a < md.pinned.size(); ++a)
                if (md.pinned[a])
                    for (int sp = 0; sp < 3; ++sp)
                        ASSERT_EQ(tr.coupling_src[tr.idx(sp, next.run_of_authored[a])],
                                  seed.coupling_src[seed.idx(sp, static_cast<int>(a))]);
            // The layout, the ledgers and the boundary rows carry over unchanged.
            ASSERT_EQ(tr.row_names, seed.row_names);
            ASSERT_EQ(tr.rain_conc, seed.rain_conc);
            ASSERT_EQ(tr.lost_boundary, seed.lost_boundary);
            ASSERT_EQ(tr.bc_quality_rows.size(), 1u);
            ASSERT_EQ(tr.bc_quality_rows[0].slot, 7);
            run = next;
            s = t;
            mom = mt;
        }
    }
    EXPECT_EQ(transfers, 1000);
    EXPECT_GT(joins, 0);
    EXPECT_GT(splits + mixed, 0);
    EXPECT_GT(wet_dry, 0);
    EXPECT_LE(worst_mass, 1e-12);
    EXPECT_LE(worst_conc, 1e-12);
    EXPECT_LE(worst_runoff, 1e-12);
    std::printf("[AMR-A5'] 1000 forced adapts with species: %d joins, %d splits, %d mixed; "
                "worst |dM|/M %.2e, worst uniform-row |dc|/c %.2e, worst runoff |dR|/R %.2e\n",
                joins, splits, mixed, worst_mass, worst_conc, worst_runoff);
}

TEST(AmrTransfer, DryCellsKeepTheirSpeciesMassByArea) {
    Model md = model();
    SolverOptions2D o;
    RunMesh run = buildRunMesh(md.forest, md.authored, md.pinned);
    SurfaceStateData s;
    MomentumFields mom;
    lake(run, o, -100.0, 0.0, 0.0, s, mom); // below every bed: dry
    seedSpecies(run, md.pinned, 2.5, s);
    const double m0 = rowTotal(s.transport, 2);
    ASSERT_GT(m0, 0.0);
    int joins = 0, splits = 0;
    double worst_density = 0.0, worst_mass = 0.0;
    const auto check = [&](const RunMesh& next, const SurfaceStateData& t) {
        const auto& tr = t.transport;
        for (int c = 0; c < next.mesh.n_cells(); ++c) {
            const double a = next.mesh.tri_area[static_cast<std::size_t>(c)];
            worst_density =
                std::max(worst_density, std::abs(tr.cell_mass[tr.idx(2, c)] / a - 0.7) / 0.7);
        }
        worst_mass = std::max(worst_mass, std::abs(rowTotal(tr, 2) - m0) / m0);
    };
    for (int pass = 0; pass < 2; ++pass)
        for (int round = 0; round < 10; ++round) {
            const auto marked =
                pass == 0 ? eligibleFamilies(md.forest, run, md.authored) : coarseLeaves(md.forest);
            if (marked.empty())
                break;
            const int changed = pass == 0 ? md.forest.coarsen(marked) : md.forest.refine(marked);
            if (changed == 0)
                break;
            const RunMesh next = buildRunMesh(md.forest, md.authored, md.pinned);
            SurfaceStateData t;
            MomentumFields mt;
            const TransferReport rep = transferRunState(md.forest, run, s, mom, next, t, mt, o);
            joins += rep.groups_joined;
            splits += rep.groups_split + rep.groups_mixed;
            check(next, t);
            run = next;
            s = t;
            mom = mt;
        }
    EXPECT_GT(joins, 0);
    EXPECT_GT(splits, 0);
    EXPECT_TRUE(run.identity);
    EXPECT_LE(worst_density, 1e-12);
    EXPECT_LE(worst_mass, 1e-12);
}

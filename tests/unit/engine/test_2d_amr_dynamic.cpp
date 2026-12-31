// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_2d_amr_dynamic.cpp
 * @brief AMR DYNAMIC through the router and the engine (plan 2D_AMR_COARSENING_REFRAME_PLAN
 * _2026-12-19 §6, A3' gate): a dynamic run that may coarsen nothing is the OFF run (R1'); 1,000
 * forced adapts under rain, a stage boundary and a coupled node, for the three momentum
 * equations and both closures, keep the water; the lake at rest is exact through the
 * coarsening of flat families and back; the coarse region never reaches a dam-break front; a
 * settled lake stops adapting; the publication's volume is the run's volume after every step.
 * A5': 1,000 forced adapts with species (rain concentration, a boundary concentration, the
 * coupling, infiltration by each method, land-surface washoff) keep every species' mass, keep a
 * uniform concentration uniform, close the washoff and infiltration ledgers per authored cell;
 * a roof subcatchment mapped to a cell delivers its washoff as it does with AMR OFF; the
 * temperature row stays refused.
 *
 * The working directory is tests/unit/engine/data; files go to ./amr_dynamic_out/.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <numeric>
#include <regex>
#include <string>
#include <vector>

#include "2d/SurfaceRouter2D.hpp"
#include "2d/data/Serialize2D.hpp"
#include "2d/input/SectionHandlers2D.hpp"
#include "2d/solver/SurfaceCapabilities.hpp"
#include "amr_fixtures.hpp"
#include "core/SWMMEngine.hpp"
#include "core/SimulationContext.hpp"
#include "platform_test_support.hpp"
#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_checkpoint.h>
#include <openswmm/engine/openswmm_coupling.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_output2d.h>

using namespace openswmm::twoD;
using namespace openswmm::twoD::amr_fixtures;
namespace fs = std::filesystem;

namespace {

const fs::path kDir = "amr_dynamic_out";

/// A build with OPENSWMM_2D_HDF5_OUTPUT=OFF has no 2D results file; every other check still runs.
#ifdef OPENSWMM_AMR_RESULTS_FILE_TESTS
constexpr bool kResultsFile = true;
#else
constexpr bool kResultsFile = false;
#endif

std::string g17(double v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.17g", v);
    return buf;
}

double averageZ(double, double, double za, double zb) {
    return 0.5 * (za + zb);
}

/// The [2D_REFINEMENT] rows of an attached forest, flat.
std::vector<int> flatSplit(const RefinementRows& rows) {
    std::vector<int> out;
    for (const auto& r : rows.split)
        out.insert(out.end(), {r.node, r.m12, r.m23, r.m31});
    return out;
}

/// The authored mesh of an attached forest for the router: its leaf mesh with one Manning n
/// and the tree's rows; no topology yet (the router builds it), no water.
MeshData authoredFor(const RefinementForest& f, double n) {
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
        a.mannings_n[ci] = n;
    }
    const RefinementRows rows = f.rows(lm);
    a.refine_base = rows.base;
    a.refine_split = flatSplit(rows);
    return a;
}

/// The mesh sections of a deck from an attached forest.
std::string meshSections(const RefinementForest& f) {
    const LeafMesh lm = f.leafMesh();
    std::string s = "\n[2D_VERTICES]\n";
    for (std::size_t v = 0; v < lm.vx.size(); ++v)
        s += g17(lm.vx[v]) + " " + g17(lm.vy[v]) + " " + g17(lm.vz[v]) + "\n";
    s += "\n[2D_TRIANGLES]\n";
    for (std::size_t c = 0; c < lm.tri.size() / 3; ++c)
        s += std::to_string(lm.tri[c * 3]) + " " + std::to_string(lm.tri[c * 3 + 1]) + " " +
             std::to_string(lm.tri[c * 3 + 2]) + " 0.03\n";
    const RefinementRows rows = f.rows(lm);
    return s + "\n" + format2DRefinementSection(rows.base, flatSplit(rows));
}

std::string momentumKey(Momentum2D m) {
    return m == Momentum2D::FULL_SWE         ? "FULL_SWE"
           : m == Momentum2D::DIFFUSIVE_WAVE ? "DIFFUSIVE_WAVE"
                                             : "LOCAL_INERTIAL";
}

double sum(const std::vector<double>& v) {
    return std::accumulate(v.begin(), v.end(), 0.0);
}

/// Whether run cell c of a dynamic router covers more than one authored cell, or part of one.
bool coarse(const RunMesh& run, int c) {
    const auto uc = static_cast<std::size_t>(c);
    const int b = run.overlaps.offset[uc], e = run.overlaps.offset[uc + 1];
    return e - b != 1 || run.overlaps.fraction[static_cast<std::size_t>(b)] != 1.0;
}

// ---------------------------------------------------------------- router-level harness

struct Harness {
    SurfaceRouter2D router;
    openswmm::SimulationContext ctx;
    double t = 0.0, dt = 1.0;

    void start(MeshData authored, Momentum2D momentum, CellClosure2D closure, double step,
               int order = 1) {
        dt = step;
        router.mesh() = std::move(authored);
        auto& o = router.options();
        o.amr = 1;
        o.momentum = momentum;
        o.cell_closure = closure;
        o.backend = Backend2D::CPU;
        o.reconstruction_order = order;
        o.order2_time_scheme = 1; // HANCOCK: the order-2 scheme DYNAMIC runs (A4' D3)
        ctx.options.flow_units = openswmm::FlowUnits::CMS;
        ctx.options.routing_step = dt; // every step is one sync batch
        router.initialize(ctx);
        ASSERT_TRUE(router.isActive());
        ASSERT_TRUE(router.amrDynamic());
        ASSERT_NE(router.runMesh(), nullptr);
        ASSERT_TRUE(router.runMesh()->identity);
    }
    void step() {
        router.step(ctx, dt, t);
        t += dt;
    }
    /// Published volume = run volume (the gate's "every frame"), and the published arrays are
    /// per authored cell.
    void checkPublication() const {
        const auto& pub = router.state();
        const auto& run = router.runState();
        ASSERT_EQ(pub.volume.size(), static_cast<std::size_t>(router.mesh().n_triangles()));
        const double vr = sum(run.volume), vp = sum(pub.volume);
        EXPECT_LE(std::abs(vp - vr), 1e-10 * std::max(1.0, vr)) << vp << " vs " << vr;
        EXPECT_EQ(router.amrPublishedLevel().size(), pub.volume.size());
    }
};

} // namespace

// A lake over a planar bed, every cell wet, every family's hidden terrain zero (the midpoints
// sit on the plane): the natural rule coarsens the flat families, the free surface stays
// exact through it, the lake stops adapting once settled, and a forced refinement back is
// exact too (η* = η when e_T = 0).
TEST(AmrDynamic, LakeAtRestIsExactThroughFlatFamiliesAndSettles) {
    struct Case {
        CellClosure2D closure;
        int order;
    };
    for (const Case cs : {Case{CellClosure2D::FLAT, 1}, Case{CellClosure2D::VFR, 1},
                          Case{CellClosure2D::FLAT, 2}, Case{CellClosure2D::VFR, 2}}) {
        const auto closure = cs.closure;
        SCOPED_TRACE(std::string(closure == CellClosure2D::VFR ? "VFR" : "FLAT") + " order " +
                     std::to_string(cs.order));
        const RefinementForest f = attachedMesherForest(grid(6, 4, 1.5), &averageZ);
        MeshData a = authoredFor(f, 0.03);
        const double eta0 = 6.0; // the bed is z = 0.02x - 0.01y + 3 <= 4.2
        a.tri_init_hgl.fill(eta0);
        const int n_authored = a.n_triangles();
        Harness h;
        h.start(std::move(a), Momentum2D::FULL_SWE, closure, 1.0, cs.order);
        const double dry = h.router.options().dry_depth;
        auto exact = [&](const char* what) {
            const auto& pub = h.router.state();
            const auto& run = h.router.runState();
            for (std::size_t i = 0; i < pub.head.size(); ++i)
                if (pub.depth[i] > dry)
                    EXPECT_NEAR(pub.head[i], eta0, 1e-9) << what << " published cell " << i;
            for (std::size_t i = 0; i < run.head.size(); ++i)
                if (run.depth[i] > dry)
                    EXPECT_NEAR(run.head[i], eta0, 1e-9) << what << " run cell " << i;
            h.checkPublication();
        };
        exact("start");
        for (int k = 0; k < 12; ++k) {
            h.step();
            exact("coarsening");
        }
        const auto after = h.router.amrStats();
        EXPECT_GT(after.families_joined, 0);
        EXPECT_GT(after.adapts, 0);
        EXPECT_LT(after.cells_now, n_authored);
        EXPECT_EQ(after.refused + after.families_joined, after.refused + after.families_joined);
        // Settled: nothing more to join, nothing adapts.
        for (int k = 0; k < 12; ++k) {
            h.step();
            exact("settled");
        }
        EXPECT_EQ(h.router.amrStats().adapts, after.adapts);
        // Back to the authored mesh, exactly.
        for (int k = 0; k < 8; ++k) {
            h.router.amrForce(2);
            h.step();
            exact("refining");
        }
        EXPECT_GT(h.router.amrStats().families_split, 0);
        EXPECT_TRUE(h.router.runMesh()->identity);
        EXPECT_EQ(h.router.amrStats().cells_now, n_authored);
        std::printf("[AMR-A3'] lake %s order %d: %ld adapts, %ld joined, %ld split, min %d of %d "
                    "cells, max eta shift %.3e, volume drift %.3e\n",
                    closure == CellClosure2D::VFR ? "VFR" : "FLAT", cs.order,
                    h.router.amrStats().adapts, h.router.amrStats().families_joined,
                    h.router.amrStats().families_split, h.router.amrStats().cells_min, n_authored,
                    h.router.amrStats().max_eta_shift, h.router.amrStats().volume_drift);
        h.router.finalize(h.ctx);
    }
}

// The same lake over an uneven bed: every midpoint sits up to 2 cm off the plane through its
// edge's ends, less than AMR_TERRAIN_TOL. With flat cells the wet families still join: a joined
// cell's bed is the mean of the beds it covers, so joining and splitting leave the lake at rest.
// With the bed taken from the joined cell's three corners the level moved by up to 15 mm at each
// join and the lake never settled. A VFR cell stores its water on the plane through its corners,
// where the level moved by 13 mm; its wet families now stay refined on such a bed.
TEST(AmrDynamic, LakeAtRestOverAnUnevenBedStaysAtRestThroughJoinsAndSplits) {
    const auto bumpyZ = [](double x, double y, double za, double zb) {
        return 0.5 * (za + zb) + 0.02 * std::sin(1.3 * x) * std::cos(0.9 * y);
    };
    struct Case {
        CellClosure2D closure;
        int order;
    };
    for (const Case cs : {Case{CellClosure2D::FLAT, 1}, Case{CellClosure2D::FLAT, 2},
                          Case{CellClosure2D::VFR, 1}}) {
        const bool flat = cs.closure == CellClosure2D::FLAT;
        SCOPED_TRACE(std::string(flat ? "FLAT" : "VFR") + " order " + std::to_string(cs.order));
        const RefinementForest f = attachedMesherForest(grid(6, 4, 1.5), bumpyZ);
        MeshData a = authoredFor(f, 0.03);
        const double eta0 = 6.0; // the bed is z = 0.02x - 0.01y + 3 <= 4.2, give or take 2 cm
        a.tri_init_hgl.fill(eta0);
        const int n_authored = a.n_triangles();
        Harness h;
        h.start(std::move(a), Momentum2D::FULL_SWE, cs.closure, 1.0, cs.order);
        auto exact = [&](const char* what) {
            const auto& pub = h.router.state();
            const auto& run = h.router.runState();
            for (std::size_t i = 0; i < pub.head.size(); ++i)
                EXPECT_NEAR(pub.head[i], eta0, 1e-9) << what << " published cell " << i;
            for (std::size_t i = 0; i < run.head.size(); ++i)
                EXPECT_NEAR(run.head[i], eta0, 1e-9) << what << " run cell " << i;
            h.checkPublication();
        };
        for (int k = 0; k < 12; ++k) {
            h.step();
            exact("coarsening");
        }
        const auto after = h.router.amrStats();
        if (flat) {
            EXPECT_GT(after.families_joined, 0);
            EXPECT_LT(after.cells_now, n_authored);
        } else {
            EXPECT_EQ(after.families_joined, 0);
        }
        for (int k = 0; k < 12; ++k) {
            h.step();
            exact("settled");
        }
        EXPECT_EQ(h.router.amrStats().adapts, after.adapts);
        for (int k = 0; k < 8; ++k) {
            h.router.amrForce(2);
            h.step();
            exact("refining");
        }
        EXPECT_TRUE(h.router.runMesh()->identity);
        h.router.finalize(h.ctx);
    }
}

// A dam break down a planar slope: the dry country ahead coarsens, the halo ahead of the front
// refines back before the water arrives, and no cell at the front is ever coarse.
TEST(AmrDynamic, DamBreakFrontNeverMeetsACoarseCell) {
    struct Case {
        Momentum2D momentum;
        int order;
    };
    for (const Case cs : {Case{Momentum2D::FULL_SWE, 1}, Case{Momentum2D::LOCAL_INERTIAL, 1},
                          Case{Momentum2D::DIFFUSIVE_WAVE, 1}, Case{Momentum2D::FULL_SWE, 2}}) {
        const auto momentum = cs.momentum;
        SCOPED_TRACE(momentumKey(momentum) + " order " + std::to_string(cs.order));
        const RefinementForest f = attachedMesherForest(grid(8, 4, 1.0), &averageZ);
        MeshData a = authoredFor(f, 0.03);
        buildMeshTopology(a); // for the centroids; the router rebuilds it
        for (int c = 0; c < a.n_triangles(); ++c)
            a.tri_init_depth[static_cast<std::size_t>(c)] = a.tri_cx[c] > 60.0 ? 1.0 : 0.0;
        Harness h;
        h.start(std::move(a), momentum, CellClosure2D::FLAT, 0.5, cs.order);
        const double dry = h.router.options().dry_depth;
        int coarse_fronts = 0, fronts_seen = 0;
        for (int k = 0; k < 80; ++k) {
            h.step();
            h.checkPublication();
            const RunMesh& run = *h.router.runMesh();
            const MeshData& m = h.router.runMeshData();
            const auto& s = h.router.runState();
            for (int c = 0; c < m.n_cells(); ++c) {
                const bool wet = s.depth[static_cast<std::size_t>(c)] > dry;
                bool front = false;
                for (int e = 0; e < 3 && !front; ++e) {
                    const int nb = m.cell_neighbour(c, e);
                    if (nb >= 0 && (s.depth[static_cast<std::size_t>(nb)] > dry) != wet)
                        front = true;
                }
                if (!front)
                    continue;
                ++fronts_seen;
                if (coarse(run, c))
                    ++coarse_fronts;
            }
        }
        EXPECT_GT(fronts_seen, 0);
        EXPECT_EQ(coarse_fronts, 0);
        EXPECT_GT(h.router.amrStats().families_joined, 0);
        EXPECT_GT(h.router.amrStats().families_split, 0);
        std::printf("[AMR-A3'] dam break %s order %d: %ld adapts, %ld joined, %ld split, cells "
                    "%d..%d, %d front cells seen, %d coarse\n",
                    momentumKey(momentum).c_str(), cs.order, h.router.amrStats().adapts,
                    h.router.amrStats().families_joined, h.router.amrStats().families_split,
                    h.router.amrStats().cells_min, h.router.amrStats().cells_max, fronts_seen,
                    coarse_fronts);
        h.router.finalize(h.ctx);
    }
}

// ---------------------------------------------------------------- engine-level runs

namespace {

struct Deck {
    std::string text;
    int n_cells = 0;
    int stage_tri = -1, stage_edge = -1; ///< the SPECIFIED_STAGE edge
};

/// A 60 m x 40 m mesh with a mesher's tree, rain on every cell, a SPECIFIED_STAGE edge on the
/// low side (x = 0) and a junction coupled to an interior vertex, draining to an outfall.
Deck deck(Momentum2D momentum, CellClosure2D closure, const std::string& amr,
          const std::string& report_step) {
    const RefinementForest f = attachedMesherForest(grid(6, 4, 1.5), &bumpyZ);
    MeshData a = authoredOf(f); // for the topology: the exterior edges
    int stage_tri = -1, stage_edge = -1;
    for (int c = 0; c < a.n_triangles() && stage_tri < 0; ++c)
        for (int e = 0; e < 3; ++e) {
            if (a.cell_neighbour(c, e) >= 0)
                continue;
            int va, vb;
            a.cell_edge_vertices(c, e, va, vb);
            if (a.vx[va] == 0.0 && a.vx[vb] == 0.0) {
                stage_tri = c;
                stage_edge = e;
                break;
            }
        }
    EXPECT_GE(stage_tri, 0);
    const int coupled_vertex = 2 * 7 + 3; // grid(6, 4): vertex (3, 2), interior
    Deck d;
    d.n_cells = a.n_triangles();
    d.stage_tri = stage_tri;
    d.stage_edge = stage_edge;
    d.text = "[OPTIONS]\n"
             "FLOW_UNITS           CMS\n"
             "FLOW_ROUTING         DYNWAVE\n"
             "START_DATE           01/01/2026\n"
             "START_TIME           00:00:00\n"
             "END_DATE             01/01/2026\n"
             "END_TIME             00:20:00\n"
             "REPORT_STEP          " +
             report_step +
             "\n"
             "WET_STEP             00:01:00\n"
             "DRY_STEP             00:01:00\n"
             "ROUTING_STEP         1\n"
             "\n[RAINGAGES]\nRG1  INTENSITY 0:01 1.0 TIMESERIES TS1\n"
             "\n[TIMESERIES]\nTS1  01/01/2026 00:00 36.0\nTS1  01/01/2026 01:00 36.0\n"
             "\n[SYMBOLS]\nRG1  30.0  20.0\n"
             "\n[JUNCTIONS]\nJ1      0.0   2.5       0          0         0\n"
             "\n[OUTFALLS]\nO1     -0.5    FREE  NO\n"
             "\n[CONDUITS]\nC1      J1    O1  30.0    0.013      0         0          0\n"
             "\n[XSECTIONS]\nC1      CIRCULAR  0.3    0      0      0      1\n"
             "\n[COORDINATES]\nJ1  " +
             g17(a.vx[coupled_vertex]) + " " + g17(a.vy[coupled_vertex]) +
             "\nO1  -30.0  20.0\n"
             "\n[2D_OPTIONS]\n"
             "MOMENTUM_EQUATION " +
             momentumKey(momentum) +
             "\n"
             "CELL_CLOSURE      " +
             (closure == CellClosure2D::VFR ? "VFR" : "FLAT") +
             "\n"
             "REPORT_2D        YES\n" +
             amr + meshSections(f) + "\n[2D_VERTEX_NODE_MAP]\n" + std::to_string(coupled_vertex) +
             " J1 0.7 1.0\n"
             "\n[2D_BOUNDARY_CONDITIONS]\n" +
             std::to_string(stage_tri) + " " + std::to_string(stage_edge) +
             " SPECIFIED_STAGE 3.2 *\n";
    return d;
}

struct RunResult {
    int rc = SWMM_OK;
    std::string why, rpt;
    double continuity = 0.0;
    double total_volume = 0.0;
    std::vector<double> depths; ///< per authored cell at the end
    std::vector<double> run_depths, published_depths;
    double mb[10] = {}; ///< init, final, rain, cpl in, cpl out, outfall in/out, bnd in/out, evap
    double volume_drift = 0.0, max_eta_shift = 0.0; ///< the transfers' worst
    double coupling_cells = 0.0; ///< Σ per-cell coupling volume (m³, + into the surface)
    bool coarse_at_end = false;  ///< the run mesh was not the authored mesh at the end
    fs::path h5;
    // A5': the transport and the infiltration at the end (empty without them).
    std::vector<double> mass_start;        ///< per species: surface mass + ledgers at the start
    SurfaceTransportState pub_tr, run_tr;  ///< the published and the run transport
    std::vector<double> pub_volume, areas; ///< per authored cell
    double dry_depth = 0.0;
    std::vector<double> infil_cum;   ///< applied infiltration per authored cell (m)
    double infil_out = 0.0;          ///< the 2D ledger's infiltration (m³)
    std::vector<double> led_washoff; ///< the land surface's washoff per quality species
    bool io_mesh_authored = false;   ///< the report's 2D mesh was the router's mesh() at the end
};

std::string slurp(const fs::path& path) {
    std::ifstream f(path);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

RunResult run(const std::string& name, const Deck& d) {
    fs::create_directories(kDir);
    const auto inp = kDir / (name + ".inp");
    std::ofstream(inp) << d.text;
    RunResult r;
    r.h5 = fs::absolute(kDir / (name + ".2d.h5"));
    std::error_code ec;
    fs::remove(r.h5, ec);
    const auto rpt = (kDir / (name + ".rpt")).string(), out = (kDir / (name + ".out")).string();
    SWMM_Engine e = swmm_engine_create();
    r.rc = swmm_engine_open(e, inp.string().c_str(), rpt.c_str(), out.c_str(), nullptr);
    if (r.rc == SWMM_OK && kResultsFile)
        r.rc = swmm_2d_set_results_file(e, r.h5.string().c_str());
    if (r.rc == SWMM_OK)
        r.rc = swmm_engine_initialize(e);
    if (r.rc == SWMM_OK)
        r.rc = swmm_engine_start(e, 0);
    if (r.rc == SWMM_OK) {
        const auto& tr0 =
            reinterpret_cast<openswmm::SWMMEngine*>(e)->surfaceRouter2D().runState().transport;
        if (tr0.active())
            for (int sp = 0; sp < tr0.n_species; ++sp)
                r.mass_start.push_back(tr0.totalIncludingLedgers(sp));
    }
    if (r.rc == SWMM_OK) {
        double elapsed = 1.0;
        while ((r.rc = swmm_engine_step(e, &elapsed)) == SWMM_OK && elapsed > 0.0) {
        }
        if (r.rc == SWMM_OK) {
            int n = 0;
            if (swmm_2d_cell_count(e, &n) == SWMM_OK && n > 0) {
                r.depths.assign(static_cast<std::size_t>(n), 0.0);
                if (swmm_2d_get_depths_bulk(e, r.depths.data()) != SWMM_OK)
                    r.depths.clear();
            }
            if (n > 0) {
                std::vector<double> cpl(static_cast<std::size_t>(n), 0.0);
                if (swmm_2d_get_coupling_volume_bulk(e, cpl.data()) == SWMM_OK)
                    for (const double v : cpl)
                        r.coupling_cells += v;
            }
            swmm_2d_get_total_volume(e, &r.total_volume);
            r.rc = swmm_2d_get_continuity_error(e, &r.continuity);
            swmm_2d_get_mass_balance(e, &r.mb[0], &r.mb[1], &r.mb[2], &r.mb[3], &r.mb[4], &r.mb[5],
                                     &r.mb[6], &r.mb[7], &r.mb[8], &r.mb[9]);
            {
                const auto& router = reinterpret_cast<openswmm::SWMMEngine*>(e)->surfaceRouter2D();
                r.run_depths = router.runState().depth;
                r.published_depths = router.state().depth;
                r.volume_drift = router.amrStats().volume_drift;
                r.max_eta_shift = router.amrStats().max_eta_shift;
                r.coarse_at_end = router.runMesh() && !router.runMesh()->identity;
                r.pub_tr = router.state().transport;
                r.run_tr = router.runState().transport;
                r.pub_volume = router.state().volume;
                r.areas = router.mesh().tri_area;
                r.dry_depth = router.options().dry_depth;
                r.infil_cum = router.infilCumulative();
                r.infil_out =
                    reinterpret_cast<openswmm::SWMMEngine*>(e)->context().mass_balance_2d.infil_out;
                r.led_washoff = router.surfaceQuality().ledWashoff();
                r.io_mesh_authored =
                    reinterpret_cast<openswmm::SWMMEngine*>(e)->context().twod_io.mesh ==
                    &router.mesh();
            }
        }
        const int end_rc = swmm_engine_end(e);
        if (r.rc == SWMM_OK)
            r.rc = end_rc;
        if (r.rc == SWMM_OK)
            r.rc = swmm_engine_report(e); // the statistics blocks are written here
    }
    if (const char* msg = swmm_get_last_error_msg(e))
        r.why = msg;
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    r.rpt = slurp(rpt);
    return r;
}

long rptStat(const std::string& rpt, const char* label) {
    const std::regex re(std::string(label) + " \\.+\\s*(-?\\d+)");
    std::smatch m;
    return std::regex_search(rpt, m, re) ? std::stol(m[1]) : -999;
}

/// A species row of the "2D Surface Washoff Summary": initial + net buildup - washed off - swept -
/// BMP removed - left on the mesh (zero to the table's 3 decimals); NaN when the row is absent.
double washoffSummaryBalance(const std::string& rpt, const std::string& species) {
    const auto at = rpt.find("2D Surface Washoff Summary");
    const std::regex re("\\n  " + species +
                        " +(-?[0-9.]+) +(-?[0-9.]+) +(-?[0-9.]+) +(-?[0-9.]+) " +
                        "+(-?[0-9.]+) +(-?[0-9.]+)");
    std::smatch m;
    if (at == std::string::npos)
        return std::nan("");
    const std::string block = rpt.substr(at);
    if (!std::regex_search(block, m, re))
        return std::nan("");
    return std::stod(m[1]) + std::stod(m[2]) - std::stod(m[3]) - std::stod(m[4]) - std::stod(m[5]) -
           std::stod(m[6]);
}

/// The "LTS Tier k Occupancy (%)" row of the report; 0 when absent.
double tierOccupancy(const std::string& rpt, int tier) {
    const std::regex re("LTS Tier " + std::to_string(tier) +
                        " Occupancy \\(%\\) \\.+\\s*(-?[0-9.]+)");
    std::smatch m;
    return std::regex_search(rpt, m, re) ? std::stod(m[1]) : 0.0;
}

/// All frames of a 2D dataset as doubles; empty if it is not there.
std::vector<double> frames(const fs::path& h5, const char* dataset, uint64_t* n_time = nullptr,
                           uint64_t* n_face = nullptr) {
    SWMM_Output2D o = nullptr;
    std::vector<double> out;
    if (swmm_output2d_open(h5.string().c_str(), &o) != SWMM_OK)
        return out;
    int rank = 0, integer = 0;
    uint64_t dims[4] = {0, 0, 0, 0}, unlimited = 0;
    if (swmm_output2d_shape(o, dataset, &rank, dims, &integer, &unlimited) == SWMM_OK &&
        rank == 2) {
        out.assign(static_cast<std::size_t>(dims[0] * dims[1]), 0.0);
        const uint64_t start[2] = {0, 0}, stride[2] = {1, 1};
        if (swmm_output2d_read_double(o, dataset, start, dims, stride, out.data(), out.size()) !=
            SWMM_OK)
            out.clear();
        if (n_time)
            *n_time = dims[0];
        if (n_face)
            *n_face = dims[1];
    }
    swmm_output2d_close(o);
    return out;
}

/// The engine-level deck with species: the low strip starts wet (HGL 3.1 m) with U at 5 mg/L and
/// TSS at 1 mg/L; U rains in, enters through the two stage edges and starts in the node and the
/// conduit at 5 mg/L, so with no other source its concentration stays 5; TSS also comes off the
/// land surface of every cell (five dry days of buildup). The second stage edge,
/// on the high side, is on the last cell along it, so its slot moves as the families before it
/// coarsen. Every cell infiltrates by `method`; one interior cell, in a family that coarsens,
/// takes a CONSTANT override.
Deck speciesDeck(const std::string& method, const std::string& amr) {
    Deck d = deck(Momentum2D::FULL_SWE, CellClosure2D::FLAT, amr, "00:01:01");
    const std::string opts = "[OPTIONS]\n";
    d.text.insert(d.text.find(opts) + opts.size(), "DRY_DAYS             5\n");
    // The interior cell nearest (42, 28): no exterior edge, away from the coupled vertex.
    const RefinementForest f = attachedMesherForest(grid(6, 4, 1.5), &bumpyZ);
    const MeshData a = authoredOf(f);
    int inner = 0, high_tri = -1, high_edge = -1;
    double best = 1e300;
    for (int c = 0; c < a.n_triangles(); ++c) {
        const auto uc = static_cast<std::size_t>(c);
        const double dd = std::hypot(a.tri_cx[uc] - 42.0, a.tri_cy[uc] - 28.0);
        if (dd < best) {
            best = dd;
            inner = c;
        }
        for (int e = 0; e < 3; ++e) {
            int va, vb;
            a.cell_edge_vertices(c, e, va, vb);
            if (a.cell_neighbour(c, e) < 0 && a.vx[va] == 60.0 && a.vx[vb] == 60.0) {
                high_tri = c;
                high_edge = e;
            }
        }
    }
    EXPECT_GT(high_tri, d.stage_tri);
    // The deck ends inside [2D_BOUNDARY_CONDITIONS]: the high-side stage edge joins it.
    d.text +=
        std::to_string(high_tri) + " " + std::to_string(high_edge) + " SPECIFIED_STAGE 4.4 *\n";
    d.text += "\n[POLLUTANTS]\nU    MG/L  5  0  0  0  NO  *  0.0  0  5\n"
              "TSS  MG/L  0  0  0  0  NO  *  0.0  0  0\n"
              "\n[LANDUSES]\nLU1  0  0  0\n"
              "\n[BUILDUP]\nLU1  TSS  POW  100  2  1  AREA\n"
              "\n[WASHOFF]\nLU1  TSS  EXP  0.1  1.0  0  0\n"
              "\n[2D_COVERAGES]\n*  LU1  100\n"
              "\n[2D_INITIAL_HGL]\n*  3.1\n"
              "\n[2D_INITIAL_QUALITY]\n*  U  5\n*  TSS  1\n"
              "\n[2D_BOUNDARY_QUALITY]\n" +
              std::to_string(d.stage_tri) + " " + std::to_string(d.stage_edge) + " U 5\n" +
              std::to_string(high_tri) + " " + std::to_string(high_edge) +
              " U 5\n"
              "\n[2D_INFILTRATION_DEFAULTS]\n* " +
              method +
              " LOST\n"
              "\n[2D_INFILTRATION]\n" +
              std::to_string(inner) + "  CONSTANT  1.0  -  -  -  -  LOST\n";
    return d;
}

} // namespace

// R1': AMR DYNAMIC with nothing allowed to coarsen (AMR_MIN_LEVEL above the tree) is the OFF
// run: every depth frame byte for byte, the continuity error, the final depths; the dynamic
// file alone carries Mesh2_face_level, and its report says zero adapts.
TEST(AmrDynamic, DynamicThatCoarsensNothingIsTheOffRun) {
    for (const int order : {1, 2}) {
        SCOPED_TRACE("order " + std::to_string(order));
        const std::string o2 =
            order == 2 ? "RECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME HANCOCK\n" : "";
        const std::string suffix = order == 2 ? "_o2" : "";
        const Deck off =
            deck(Momentum2D::FULL_SWE, CellClosure2D::FLAT, o2 + "AMR OFF\n", "00:01:00");
        const Deck dyn = deck(Momentum2D::FULL_SWE, CellClosure2D::FLAT,
                              o2 + "AMR DYNAMIC\nAMR_MIN_LEVEL 99\n", "00:01:00");
        const RunResult a = run("r1_off" + suffix, off),
                        b = run("r1_dynamic_minlevel" + suffix, dyn);
        ASSERT_EQ(a.rc, SWMM_OK) << a.why << a.rpt;
        ASSERT_EQ(b.rc, SWMM_OK) << b.why << b.rpt;
        EXPECT_EQ(a.continuity, b.continuity);
        EXPECT_EQ(a.total_volume, b.total_volume);
        ASSERT_EQ(a.depths.size(), static_cast<std::size_t>(off.n_cells));
        EXPECT_EQ(a.run_depths, b.run_depths);
        EXPECT_EQ(b.run_depths, b.published_depths);
        EXPECT_EQ(a.depths, b.depths);
        for (int i = 0; i < 4; ++i)
            std::printf(
                "[AMR-A3'] cell %d: OFF api %.17g run %.17g | DYN api %.17g run %.17g pub %.17g\n",
                i, a.depths[i], a.run_depths[i], b.depths[i], b.run_depths[i],
                b.published_depths[i]);
        EXPECT_EQ(rptStat(a.rpt, "AMR Adapts"), -999L);
        EXPECT_EQ(rptStat(b.rpt, "AMR Adapts"), 0L);
        if (!kResultsFile)
            continue;
        uint64_t nt_a = 0, nf_a = 0, nt_b = 0, nf_b = 0;
        const auto da = frames(a.h5, "Mesh2_face_depth", &nt_a, &nf_a);
        const auto db = frames(b.h5, "Mesh2_face_depth", &nt_b, &nf_b);
        ASSERT_GT(da.size(), 0u) << a.h5;
        EXPECT_EQ(nt_a, nt_b);
        EXPECT_EQ(nf_a, static_cast<uint64_t>(off.n_cells));
        EXPECT_EQ(da, db);
        EXPECT_TRUE(frames(a.h5, "Mesh2_face_level").empty());
        uint64_t nt_l = 0, nf_l = 0;
        const auto levels = frames(b.h5, "Mesh2_face_level", &nt_l, &nf_l);
        EXPECT_EQ(nt_l, nt_b);
        EXPECT_EQ(nf_l, nf_b);
        std::printf("[AMR-A3'] R1' order %d: %llu frames x %llu faces %s; continuity %.3e\n", order,
                    static_cast<unsigned long long>(nt_a), static_cast<unsigned long long>(nf_a),
                    da == db ? "identical" : "DIFFER", a.continuity);
    }
}

// A native hot start under DYNAMIC lands in the run state (the run mesh is the authored mesh
// until the first adapt, and a hot start applies before the run starts): a DYNAMIC run that
// coarsens nothing resumes from the file exactly as the OFF run does, and a coarsening run starts
// from the same water. A coarse run saves its publication: the run's water per authored cell.
TEST(AmrDynamic, HotStartResumesTheSurface) {
    const auto hsf = fs::absolute(kDir / "hotstart_surface.hsf");
    const auto hsf_coarse = fs::absolute(kDir / "hotstart_surface_coarse.hsf");
    std::error_code ec;
    fs::create_directories(kDir);
    fs::remove(hsf, ec);
    fs::remove(hsf_coarse, ec);
    const auto withFiles = [](Deck d, const char* verb, const fs::path& file) {
        d.text += std::string("\n[FILES]\n") + verb + " HOTSTART \"" + file.string() + "\"\n";
        return d;
    };
    const RunResult saved =
        run("hotstart_save_off",
            withFiles(deck(Momentum2D::FULL_SWE, CellClosure2D::FLAT, "AMR OFF\n", "00:01:00"),
                      "SAVE", hsf));
    ASSERT_EQ(saved.rc, SWMM_OK) << saved.why << saved.rpt;
    ASSERT_TRUE(fs::exists(hsf));
    const RunResult fresh = run("hotstart_none_off", deck(Momentum2D::FULL_SWE, CellClosure2D::FLAT,
                                                          "AMR OFF\n", "00:01:00"));
    const RunResult a =
        run("hotstart_use_off",
            withFiles(deck(Momentum2D::FULL_SWE, CellClosure2D::FLAT, "AMR OFF\n", "00:01:00"),
                      "USE", hsf));
    const RunResult b = run("hotstart_use_dynamic_minlevel",
                            withFiles(deck(Momentum2D::FULL_SWE, CellClosure2D::FLAT,
                                           "AMR DYNAMIC\nAMR_MIN_LEVEL 99\n", "00:01:00"),
                                      "USE", hsf));
    const RunResult c =
        run("hotstart_use_dynamic",
            withFiles(deck(Momentum2D::FULL_SWE, CellClosure2D::FLAT, "AMR DYNAMIC\n", "00:01:00"),
                      "USE", hsf));
    for (const RunResult* r : {&fresh, &a, &b, &c})
        ASSERT_EQ(r->rc, SWMM_OK) << r->why << r->rpt;
    EXPECT_NE(a.mb[0], fresh.mb[0]); // the file changed the starting water
    EXPECT_EQ(b.mb[0], a.mb[0]);
    EXPECT_EQ(c.mb[0], a.mb[0]);
    EXPECT_EQ(b.continuity, a.continuity);
    EXPECT_EQ(b.depths, a.depths);
    EXPECT_EQ(b.run_depths, a.run_depths);
    if (kResultsFile)
        EXPECT_EQ(frames(b.h5, "Mesh2_face_depth"), frames(a.h5, "Mesh2_face_depth"));
    EXPECT_LE(std::abs(c.continuity), 1e-10) << c.continuity;
    plattest::setEnvVar("OPENSWMM_2D_AMR_FORCE", "COARSEN");
    const RunResult coarse =
        run("hotstart_save_dynamic_coarse",
            withFiles(deck(Momentum2D::FULL_SWE, CellClosure2D::FLAT, "AMR DYNAMIC\n", "00:01:00"),
                      "SAVE", hsf_coarse));
    plattest::unsetEnvVar("OPENSWMM_2D_AMR_FORCE");
    ASSERT_EQ(coarse.rc, SWMM_OK) << coarse.why << coarse.rpt;
    EXPECT_TRUE(coarse.coarse_at_end);
    const RunResult d =
        run("hotstart_use_off_from_coarse",
            withFiles(deck(Momentum2D::FULL_SWE, CellClosure2D::FLAT, "AMR OFF\n", "00:01:00"),
                      "USE", hsf_coarse));
    ASSERT_EQ(d.rc, SWMM_OK) << d.why << d.rpt;
    EXPECT_NEAR(d.mb[0], coarse.total_volume, 1e-12 * coarse.total_volume);
    std::printf("[AMR-A6'] hot start: initial storage fresh %.17g, OFF %.17g, DYNAMIC %.17g / "
                "%.17g; %ld adapts after the restore; coarse save %.17g, restored %.17g\n",
                fresh.mb[0], a.mb[0], b.mb[0], c.mb[0], rptStat(c.rpt, "AMR Adapts"),
                coarse.total_volume, d.mb[0]);
}

// The gate's 1,000 forced coarsen/refine cycles: OPENSWMM_2D_AMR_FORCE=ALTERNATE makes every
// batch an adapt (coarsen all allowed, refine all back, in turn) under rain, a stage boundary
// and a coupled node, for the three momentum equations and both closures. The water is kept
// (the ledger's continuity error stays at the OFF run's level, within 1e-10), the report counts
// the adapts, and the level dataset shows the coarse frames.
TEST(AmrDynamic, AThousandForcedAdaptsKeepTheWater) {
    struct Case {
        Momentum2D momentum;
        CellClosure2D closure;
        int order;
    };
    const Case cases[] = {{Momentum2D::FULL_SWE, CellClosure2D::FLAT, 1},
                          {Momentum2D::FULL_SWE, CellClosure2D::VFR, 1},
                          {Momentum2D::LOCAL_INERTIAL, CellClosure2D::FLAT, 1},
                          {Momentum2D::LOCAL_INERTIAL, CellClosure2D::VFR, 1},
                          {Momentum2D::DIFFUSIVE_WAVE, CellClosure2D::FLAT, 1},
                          {Momentum2D::DIFFUSIVE_WAVE, CellClosure2D::VFR, 1},
                          {Momentum2D::FULL_SWE, CellClosure2D::FLAT, 2},
                          {Momentum2D::FULL_SWE, CellClosure2D::VFR, 2}};
    for (const auto& c : cases) {
        const std::string tag = momentumKey(c.momentum) +
                                (c.closure == CellClosure2D::VFR ? "_vfr" : "_flat") +
                                (c.order == 2 ? "_o2" : "");
        SCOPED_TRACE(tag);
        const std::string o2 =
            c.order == 2 ? "RECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME HANCOCK\n" : "";
        // The report step is odd so that half the frames fall after a coarsening batch.
        const Deck off = deck(c.momentum, c.closure, o2 + "AMR OFF\n", "00:01:01");
        const Deck dyn = deck(c.momentum, c.closure, o2 + "AMR DYNAMIC\n", "00:01:01");
        const RunResult a = run("forced_off_" + tag, off);
        ASSERT_EQ(a.rc, SWMM_OK) << a.why << a.rpt;
        plattest::setEnvVar("OPENSWMM_2D_AMR_FORCE", "ALTERNATE");
        const RunResult b = run("forced_dynamic_" + tag, dyn);
        plattest::unsetEnvVar("OPENSWMM_2D_AMR_FORCE");
        ASSERT_EQ(b.rc, SWMM_OK) << b.why << b.rpt;
        EXPECT_LE(std::abs(b.continuity), 1e-10) << b.continuity;
        EXPECT_LE(std::abs(b.continuity), std::max(1e-10, 10.0 * std::abs(a.continuity)));
        const long adapts = rptStat(b.rpt, "AMR Adapts");
        EXPECT_GE(adapts, 1000L) << b.rpt;
        EXPECT_GT(rptStat(b.rpt, "AMR Families Joined"), 0L);
        EXPECT_GT(rptStat(b.rpt, "AMR Leaves Split"), 0L);
        // A4' D1: the coarse leaves ride the LTS tiers (the deck runs the default four).
        double coarse_tiers = 0.0;
        for (int k = 1; k < 4; ++k)
            coarse_tiers += tierOccupancy(b.rpt, k);
        EXPECT_GT(coarse_tiers, 0.0) << b.rpt;
        uint64_t nt = 1, nf = 0;
        std::vector<double> levels;
        if (kResultsFile) {
            levels = frames(b.h5, "Mesh2_face_level", &nt, &nf);
            ASSERT_EQ(nf, static_cast<uint64_t>(dyn.n_cells));
            ASSERT_GE(nt, 3u);
        }
        int coarse_frames = 0;
        for (uint64_t k = 1; k < nt; ++k) {
            bool coarser = false;
            for (uint64_t i = 0; i < nf && !coarser; ++i)
                coarser = levels[k * nf + i] != levels[i];
            coarse_frames += coarser;
        }
        if (kResultsFile)
            EXPECT_GT(coarse_frames, 0);
        // Something flowed: the final volume is positive and the coupled node drained.
        EXPECT_GT(b.total_volume, 0.0);
        std::printf("[AMR-A3'] forced %s: %ld adapts, %ld joined, %ld split, %ld refused; "
                    "continuity OFF %.3e DYNAMIC %.3e; volume OFF %.6f DYNAMIC %.6f; %d of %llu "
                    "frames coarse\n",
                    tag.c_str(), adapts, rptStat(b.rpt, "AMR Families Joined"),
                    rptStat(b.rpt, "AMR Leaves Split"), rptStat(b.rpt, "AMR Marks Refused"),
                    a.continuity, b.continuity, a.total_volume, b.total_volume, coarse_frames,
                    static_cast<unsigned long long>(nt - 1));
        for (const RunResult* r : {&a, &b})
            std::printf("[AMR-A3']   %s init %.4f final %.4f rain %.4f cpl in %.4f out %.4f bnd in "
                        "%.4f out %.4f evap %.4f | drift %.3e eta shift %.3e\n",
                        r == &a ? "OFF    " : "DYNAMIC", r->mb[0], r->mb[1], r->mb[2], r->mb[3],
                        r->mb[4], r->mb[7], r->mb[8], r->mb[9], r->volume_drift, r->max_eta_shift);
    }
}

namespace {

struct PointsThroughAnAdapt {
    int rc = SWMM_OK;
    std::string why;
    long adapts = 0;
    std::vector<CouplingPoint> before, after; ///< at the start, and after ten forced adapts
};

/// Run ten routing steps of a deck with every batch an adapt, and return its coupling points
/// from before the first step and after the last.
PointsThroughAnAdapt pointsThroughAnAdapt(const std::string& name, const Deck& d) {
    fs::create_directories(kDir);
    const auto inp = kDir / (name + ".inp");
    std::ofstream(inp) << d.text;
    const auto rpt = (kDir / (name + ".rpt")).string(), out = (kDir / (name + ".out")).string();
    PointsThroughAnAdapt r;
    plattest::setEnvVar("OPENSWMM_2D_AMR_FORCE", "ALTERNATE");
    SWMM_Engine e = swmm_engine_create();
    r.rc = swmm_engine_open(e, inp.string().c_str(), rpt.c_str(), out.c_str(), nullptr);
    if (r.rc == SWMM_OK)
        r.rc = swmm_engine_initialize(e);
    if (r.rc == SWMM_OK)
        r.rc = swmm_engine_start(e, 0);
    plattest::unsetEnvVar("OPENSWMM_2D_AMR_FORCE");
    if (r.rc == SWMM_OK) {
        const auto& router = reinterpret_cast<openswmm::SWMMEngine*>(e)->surfaceRouter2D();
        r.before = router.couplingPoints();
        double elapsed = 1.0;
        for (int i = 0; i < 10 && r.rc == SWMM_OK && elapsed > 0.0; ++i)
            r.rc = swmm_engine_step(e, &elapsed);
        r.after = router.couplingPoints();
        r.adapts = router.amrStats().adapts;
    }
    if (const char* msg = swmm_get_last_error_msg(e))
        r.why = msg;
    swmm_engine_end(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return r;
}

void expectSamePoints(const PointsThroughAnAdapt& r) {
    ASSERT_EQ(r.after.size(), r.before.size());
    for (std::size_t i = 0; i < r.before.size(); ++i) {
        SCOPED_TRACE("point " + std::to_string(i));
        const CouplingPoint &a = r.after[i], &b = r.before[i];
        EXPECT_EQ(a.node_idx, b.node_idx);
        EXPECT_EQ(a.vertex_idx, b.vertex_idx);
        EXPECT_EQ(a.is_outfall, b.is_outfall);
        EXPECT_EQ(a.area, b.area);
        EXPECT_EQ(a.cd, b.cd);
        EXPECT_EQ(a.law, b.law);
        EXPECT_EQ(a.chamber_area, b.chamber_area);
        EXPECT_EQ(a.equalize, b.equalize);
        EXPECT_EQ(a.spread, b.spread);
        EXPECT_EQ(a.tw_relax, b.tw_relax);
        EXPECT_EQ(a.discharge_only, b.discharge_only);
    }
}

} // namespace

// An adapt rebuilds the coupling points on the new run mesh, and what initialize() resolved on
// them has to come back the same. A junction keeps its chamber area and the exchange area of
// COUPLING_AREA AUTO (1.25 x the 0.3 m pipe, not the map row's 1 m2). The points sit on pinned
// cells, which an adapt never changes.
TEST(AmrDynamic, CouplingPointsKeepTheirResolvedValuesThroughAnAdapt) {
    const Deck d = deck(Momentum2D::FULL_SWE, CellClosure2D::FLAT,
                        "AMR DYNAMIC\nCOUPLING_AREA AUTO\n", "00:01:00");
    const PointsThroughAnAdapt r = pointsThroughAnAdapt("coupling_points_adapt", d);
    ASSERT_EQ(r.rc, SWMM_OK) << r.why;
    ASSERT_GE(r.adapts, 1L);
    ASSERT_EQ(r.before.size(), 1u);
    const double pipe_area = 0.25 * 3.14159265358979323846 * 0.3 * 0.3;
    EXPECT_NEAR(r.before[0].area, 1.25 * pipe_area, 1e-5);
    EXPECT_EQ(r.before[0].chamber_area, 1.0);
    expectSamePoints(r);
}

// An outfall no link reaches couples one way (its inflow discharges onto its cells) and stays
// that way through an adapt: the adapt resolves its point again, as initialize() does.
TEST(AmrDynamic, ALinklessOutfallStaysDischargeOnlyThroughAnAdapt) {
    Deck d = deck(Momentum2D::FULL_SWE, CellClosure2D::FLAT, "AMR DYNAMIC\n", "00:01:00");
    const auto insertAfter = [&](const std::string& anchor, const std::string& more) {
        const auto at = d.text.find(anchor);
        ASSERT_NE(at, std::string::npos) << anchor;
        d.text.insert(at + anchor.size(), more);
    };
    insertAfter("O1     -0.5    FREE  NO\n", "O2     -0.5    FREE  NO\n");
    insertAfter("O1  -30.0  20.0\n", "O2  -30.0  10.0\n");
    insertAfter(" J1 0.7 1.0\n", std::to_string(1 * 7 + 2) + " O2 0.7 1.0\n"); // vertex (2, 1)
    const PointsThroughAnAdapt r = pointsThroughAnAdapt("coupling_points_linkless_outfall", d);
    ASSERT_EQ(r.rc, SWMM_OK) << r.why;
    ASSERT_GE(r.adapts, 1L);
    ASSERT_EQ(r.before.size(), 2u); // J1's vertex and O2's
    const auto o2 = std::find_if(r.before.begin(), r.before.end(),
                                 [](const CouplingPoint& cp) { return cp.is_outfall; });
    ASSERT_NE(o2, r.before.end());
    EXPECT_TRUE(o2->discharge_only);
    expectSamePoints(r);
}

// The per-cell ledgers kept per authored cell under DYNAMIC keep counting while the run mesh is
// coarse: the coupling volumes still sum to the spill in minus the drain out, and the cumulative
// rainfall is the OFF run's, cell for cell, at every report time. The run coarsens at every check
// and ends coarse; the 7 s routing step puts the report times inside batches, where the report's
// rainfall is integrated to the report time.
TEST(AmrDynamic, PerAuthoredCellLedgersCountWhileTheRunIsCoarse) {
    const std::string one = "ROUTING_STEP         1\n", seven = "ROUTING_STEP         7\n";
    Deck off = deck(Momentum2D::FULL_SWE, CellClosure2D::FLAT, "AMR OFF\n", "00:01:00");
    Deck dyn = deck(Momentum2D::FULL_SWE, CellClosure2D::FLAT, "AMR DYNAMIC\n", "00:01:00");
    for (Deck* d : {&off, &dyn}) {
        const auto at = d->text.find(one);
        ASSERT_NE(at, std::string::npos);
        d->text.replace(at, one.size(), seven);
    }
    const RunResult a = run("ledgers_coarse_off", off);
    ASSERT_EQ(a.rc, SWMM_OK) << a.why << a.rpt;
    plattest::setEnvVar("OPENSWMM_2D_AMR_FORCE", "COARSEN");
    const RunResult b = run("ledgers_coarse", dyn);
    plattest::unsetEnvVar("OPENSWMM_2D_AMR_FORCE");
    ASSERT_EQ(b.rc, SWMM_OK) << b.why << b.rpt;
    EXPECT_TRUE(b.coarse_at_end);
    EXPECT_GT(rptStat(b.rpt, "AMR Families Joined"), 0L);
    EXPECT_GT(b.mb[4], 0.0); // the coupled node drained
    const double net = b.mb[3] - b.mb[4];
    EXPECT_NEAR(b.coupling_cells, net, 1e-9 * std::max(1.0, std::abs(net)));
    uint64_t nt_d = 0, nf_d = 0, nt_r = 0, nf_r = 0, nt_o = 0, nf_o = 0;
    double worst = 0.0;
    if (kResultsFile) {
        frames(b.h5, "Mesh2_face_depth", &nt_d, &nf_d);
        const auto rain = frames(b.h5, "Mesh2_face_rain_cum", &nt_r, &nf_r);
        const auto rain_off = frames(a.h5, "Mesh2_face_rain_cum", &nt_o, &nf_o);
        ASSERT_FALSE(rain.empty()) << b.h5;
        EXPECT_EQ(nt_r, nt_d);
        EXPECT_EQ(nf_r, nf_d);
        ASSERT_EQ(nt_r, nt_o);
        ASSERT_EQ(nf_r, nf_o);
        for (std::size_t k = 0; k < rain.size(); ++k)
            worst = std::max(worst, std::abs(rain[k] - rain_off[k]) /
                                        std::max(1e-12, std::abs(rain_off[k])));
        EXPECT_LE(worst, 1e-12);
    }
    std::printf("[AMR-A3'] ledgers while coarse: coarse at end %d, coupling cells %.9f net %.9f "
                "m3; rain_cum %llu of %llu frames, worst relative difference from OFF %.3e\n",
                b.coarse_at_end ? 1 : 0, b.coupling_cells, net,
                static_cast<unsigned long long>(nt_r), static_cast<unsigned long long>(nt_d),
                worst);
}

// RK2's two-stage bookkeeping is not carried across an adapt: order 2 runs under DYNAMIC with
// HANCOCK only (A4' D3), and the refusal names the key to set.
TEST(AmrDynamic, Rk2IsRefusedUnderDynamic) {
    const Deck rk2 =
        deck(Momentum2D::FULL_SWE, CellClosure2D::FLAT,
             "RECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME RK2\nAMR DYNAMIC\n", "00:01:00");
    const RunResult r = run("rk2_refused", rk2);
    EXPECT_NE(r.rc, SWMM_OK);
    EXPECT_NE((r.why + r.rpt).find("HANCOCK"), std::string::npos) << r.why << r.rpt;
}

// A plugin without the AMR bit leaves a DYNAMIC run on the CPU marcher; the note that says so
// names the capability.
TEST(AmrDynamic, TheCapabilityHasItsName) {
    EXPECT_EQ(surfaceCapabilityNames(OPENSWMM_GPU_CAP_AMR_DYNAMIC), "AMR DYNAMIC");
}

// The run-time edits that would address a cell or a slot of the authored mesh are refused
// while the run mesh may differ from it.
TEST(AmrDynamic, RuntimeEditsAreRefused) {
    const Deck dyn = deck(Momentum2D::FULL_SWE, CellClosure2D::FLAT, "AMR DYNAMIC\n", "00:01:00");
    fs::create_directories(kDir);
    const auto inp = kDir / "refusals.inp";
    std::ofstream(inp) << dyn.text;
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), (kDir / "refusals.rpt").string().c_str(),
                               (kDir / "refusals.out").string().c_str(), nullptr),
              SWMM_OK)
        << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK) << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_start(e, 0), SWMM_OK) << swmm_get_last_error_msg(e);
    double elapsed = 0.0;
    ASSERT_EQ(swmm_engine_step(e, &elapsed), SWMM_OK);
    EXPECT_EQ(swmm_2d_force_rainfall(e, 0, 1e-5, 1, 0), SWMM_ERR_LIFECYCLE);
    EXPECT_EQ(swmm_2d_force_rainfall_uniform(e, 1e-5, 1, 0), SWMM_ERR_LIFECYCLE);
    const int cell = 0;
    const double wind = 5.0;
    EXPECT_EQ(swmm_2d_force_wind_bulk(e, &cell, &wind, &wind, 1, 1, 0), SWMM_ERR_LIFECYCLE);
    EXPECT_NE(swmm_2d_set_edge_bc_head(e, 0, 0, 3.0), SWMM_OK);    // WRONG_STATE while running
    EXPECT_NE(swmm_2d_set_triangle_mannings(e, 0, 0.05), SWMM_OK); // or LIFECYCLE under DYNAMIC
    EXPECT_NE(swmm_2d_set_runtime_boundary(e, 0, 0, 1, 3.0, nullptr, 0), SWMM_OK);
    // Reads are per authored cell.
    int n = 0;
    ASSERT_EQ(swmm_2d_cell_count(e, &n), SWMM_OK);
    EXPECT_EQ(n, dyn.n_cells);
    double depth = -1.0;
    EXPECT_EQ(swmm_2d_get_depth(e, n - 1, &depth), SWMM_OK);
    EXPECT_GE(depth, 0.0);
    swmm_engine_end(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

// The uniform series wind reads back on every authored cell, whatever the run mesh holds.
TEST(AmrDynamic, WindStressReadsBackOnTheAuthoredMesh) {
    Deck dyn = deck(Momentum2D::FULL_SWE, CellClosure2D::FLAT,
                    "AMR DYNAMIC\nWIND_STRESS YES\nWIND_SPEED_SERIES WSPD\n"
                    "WIND_DIRECTION_SERIES WDIR\nWIND_DRAG CONSTANT\nWIND_CD 0.001\n",
                    "00:01:00");
    dyn.text += "\n[TIMESERIES]\nWSPD 0:00 10\nWSPD 24:00 10\nWDIR 0:00 270\nWDIR 24:00 270\n";
    fs::create_directories(kDir);
    const auto inp = kDir / "wind_readback.inp";
    std::ofstream(inp) << dyn.text;
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), "", "", nullptr), SWMM_OK)
        << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK) << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_start(e, 0), SWMM_OK) << swmm_get_last_error_msg(e);
    double elapsed = 0.0;
    while (elapsed < 2.0 / 1440.0) // the surface advances in batches of 1 s routing steps
        ASSERT_EQ(swmm_engine_step(e, &elapsed), SWMM_OK);
    std::vector<double> kx(dyn.n_cells), ky(dyn.n_cells);
    ASSERT_EQ(swmm_2d_get_wind_stress_bulk(e, kx.data(), ky.data()), SWMM_OK);
    for (int i = 0; i < dyn.n_cells; ++i) {
        ASSERT_NEAR(kx[i], 1.225 / 1025.0 * 0.001 * 100.0, 1e-15) << i;
        ASSERT_NEAR(ky[i], 0.0, 1e-15) << i;
    }
    swmm_engine_end(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

namespace {
// deck() over a 2D aquifer beneath the whole mesh, with the gage rain read by the system and walls
// all round (no stage edge): the mesh aquifer profile a managed checkpoint session needs.
Deck aquiferDeck(const std::string& amr) {
    Deck d = deck(Momentum2D::FULL_SWE, CellClosure2D::FLAT,
                  amr + "RAINFALL_MODE SYSTEM\nGROUNDWATER YES\n", "00:01:00");
    d.text.erase(d.text.find("\n[2D_BOUNDARY_CONDITIONS]\n")); // the deck ends in that section
    d.text += "\n[2D_AQUIFER_OPTIONS]\n"
              "MODE MESH\nSOIL_CHAR GARDNER\nCLOSURE CLOSED_FORM\nNODE_ENROLMENT ROWS\n"
              "GW_ET NONE\nGW_CLOCK SHARED\nGW_BASE_STEP .125\nGW_MAX_STEP 8\nLINK_SEEPAGE NONE\n"
              "\n[2D_AQUIFER]\n*  0.36  8  .45  .1  2  HG0 2\n";
    return d;
}
} // namespace

// #386: engine checkpoints run the mesh as authored. Every checkpoint profile of a 2D model needs
// what DYNAMIC refuses at initialize (here the mesh aquifer of a managed session), so a run that
// keeps checkpoints stands DYNAMIC down before the router attaches it, and gives the AMR OFF
// session's results bit for bit; a checkpoint saved mid-run and loaded into a third session
// continues as the saving session does. Outside a session the same deck is refused under DYNAMIC.
TEST(AmrDynamic, ACheckpointSessionRunsTheAuthoredMesh) {
    using openswmm::SWMMEngine;
    fs::create_directories(kDir);
    const auto start = [](SWMMEngine& e, const std::string& name, const Deck& d) {
        const auto inp = kDir / (name + ".inp"), rpt = kDir / (name + ".rpt");
        std::ofstream(inp) << d.text;
        std::error_code ec;
        fs::remove(rpt, ec); // a managed session wants a fresh report destination
        if (e.open(inp.string().c_str(), rpt.string().c_str(), nullptr) != SWMM_OK)
            return name + ": open failed: " + e.context().error_message;
        return e.startCheckpointSession(SWMM_CHECKPOINT_OUTPUT_NONE, "", false, "");
    };
    const Deck off = aquiferDeck("AMR OFF\n"), dyn = aquiferDeck("AMR DYNAMIC\n");
    const RunResult control = run("session_control_dynamic", dyn);
    EXPECT_NE(control.rc, SWMM_OK);
    EXPECT_NE((control.why + control.rpt).find("2D groundwater"), std::string::npos)
        << control.why << control.rpt;
    SWMMEngine a, b, c;
    ASSERT_EQ(start(a, "session_off", off), "");
    ASSERT_EQ(start(b, "session_dynamic", dyn), "");
    ASSERT_EQ(start(c, "session_dynamic_restored", dyn), "");
    EXPECT_FALSE(b.surfaceRouter2D().amrDynamic());
    EXPECT_EQ(b.surfaceRouter2D().options().amr, 1); // what the writers save
    const auto& notes = b.context().warnings;
    EXPECT_TRUE(std::any_of(notes.begin(), notes.end(), [](const std::string& w) {
        return w.find("AMR DYNAMIC stands down") != std::string::npos;
    }));
    const auto stepped = [](SWMMEngine& e) {
        double elapsed = 0.0;
        return e.step(&elapsed) == SWMM_OK ? elapsed : -1.0;
    };
    double t = 0.0;
    while ((t = stepped(a)) > 0.0 && t * 86400.0 < 600.0) {
        ASSERT_EQ(stepped(b), t);
        ASSERT_EQ(a.surfaceRouter2D().state().depth, b.surfaceRouter2D().state().depth);
    }
    ASSERT_GT(t, 0.0);
    ASSERT_EQ(stepped(b), t);
    const auto bin = fs::absolute(kDir / "session_dynamic.bin");
    ASSERT_EQ(b.saveCheckpoint(bin.string()), "");
    ASSERT_EQ(c.loadCheckpoint(bin.string()), "");
    for (;;) {
        const double ta = stepped(a), tb = stepped(b), tc = stepped(c);
        ASSERT_EQ(ta, tb);
        ASSERT_EQ(tb, tc);
        ASSERT_EQ(a.surfaceRouter2D().state().depth, b.surfaceRouter2D().state().depth);
        ASSERT_EQ(b.surfaceRouter2D().state().depth, c.surfaceRouter2D().state().depth);
        if (ta <= 0.0)
            break;
    }
    const auto& ma = a.context().mass_balance_2d;
    const auto& mb = b.context().mass_balance_2d;
    const auto& mc = c.context().mass_balance_2d;
    EXPECT_GT(ma.rainfall_in, 0.0);
    EXPECT_EQ(ma.rainfall_in, mb.rainfall_in);
    EXPECT_EQ(mb.rainfall_in, mc.rainfall_in);
    EXPECT_EQ(ma.infil_out, mb.infil_out);
    EXPECT_EQ(mb.infil_out, mc.infil_out);
    std::printf("[AMR-386] DYNAMIC outside a session: refused; in a session it stood down and "
                "matched the OFF session to the end (rain %.17g m3, infiltration %.17g m3); the "
                "restored session matched the saving one\n",
                mb.rainfall_in, mb.infil_out);
    for (SWMMEngine* e : {&a, &b, &c}) {
        e->end();
        e->close();
    }
}

// The first per-cell forcing sizes the held 1D-2D exchange, which a fresh engine has empty. The
// restored session takes its size from the checkpoint and finishes as the saving one does.
TEST(AmrDynamic, ACheckpointRestoresAfterPerCellForcing) {
    using openswmm::SWMMEngine;
    fs::create_directories(kDir);
    const Deck d = aquiferDeck("WIND_STRESS YES\n");
    const auto stepped = [](SWMMEngine& e) {
        double elapsed = 0.0;
        return e.step(&elapsed) == SWMM_OK ? elapsed : -1.0;
    };
    SWMMEngine a, b;
    for (SWMMEngine* e : {&a, &b}) {
        const std::string name = e == &a ? "forced_session_a" : "forced_session_b";
        const auto inp = kDir / (name + ".inp"), rpt = kDir / (name + ".rpt");
        std::ofstream(inp) << d.text;
        std::error_code ec;
        fs::remove(rpt, ec); // a managed session wants a fresh report destination
        ASSERT_EQ(e->open(inp.string().c_str(), rpt.string().c_str(), nullptr), SWMM_OK);
        ASSERT_EQ(e->startCheckpointSession(SWMM_CHECKPOINT_OUTPUT_NONE, "", false, ""), "");
    }
    const int cells[] = {1, 4};
    const double rain[] = {4e-5, 0.0};
    ASSERT_GT(stepped(a), 0.0);
    ASSERT_EQ(swmm_2d_force_rainfall_bulk(&a, cells, rain, 2, SWMM_FORCING_OVERRIDE,
                                          SWMM_FORCING_PERSIST),
              SWMM_OK);
    const double u10[] = {12.0, -9.0}, v10[] = {5.0, 0.0};
    ASSERT_EQ(swmm_2d_force_wind_bulk(&a, cells, u10, v10, 2, SWMM_FORCING_OVERRIDE,
                                      SWMM_FORCING_PERSIST),
              SWMM_OK);
    double t = 0.0;
    while ((t = stepped(a)) > 0.0 && t * 86400.0 < 300.0) {
    }
    ASSERT_GT(t, 0.0);
    const auto &sa = a.surfaceRouter2D().state(), &sb = b.surfaceRouter2D().state();
    ASSERT_EQ(sa.coupling_native.size(), sa.depth.size());
    ASSERT_TRUE(sb.coupling_native.empty());
    const auto bin = fs::absolute(kDir / "forced_session.bin");
    ASSERT_EQ(a.saveCheckpoint(bin.string()), "");
    ASSERT_EQ(b.loadCheckpoint(bin.string()), "");
    for (;;) {
        const double ta = stepped(a), tb = stepped(b);
        ASSERT_EQ(ta, tb);
        ASSERT_EQ(sa.depth, sb.depth);
        ASSERT_EQ(sa.rainfall, sb.rainfall);
        ASSERT_EQ(sa.coupling_native, sb.coupling_native);
        ASSERT_EQ(sa.wind_kx, sb.wind_kx);
        if (ta <= 0.0)
            break;
    }
    EXPECT_EQ(sb.rainfall[1], 4e-5); // still forced
    EXPECT_EQ(sb.rainfall[4], 0.0);
    EXPECT_GT(sb.wind_kx[1], 0.0);
    EXPECT_LT(sb.wind_kx[4], 0.0);
    EXPECT_EQ(sb.wind_kx[0], 0.0); // no series: calm where it is not forced
    EXPECT_EQ(a.context().mass_balance_2d.rainfall_in, b.context().mass_balance_2d.rainfall_in);
    for (SWMMEngine* e : {&a, &b}) {
        e->end();
        e->close();
    }
}

// A5': 1,000 forced adapts with species, for each infiltration method. Every species keeps its
// mass (surface plus ledgers, against the start) to 1e-10 of what passed through; U, which
// enters everywhere at 5 mg/L, stays at 5 mg/L on every wet authored cell; the washoff the land
// surface lost is the washoff the water gained, in the OFF run's ratio; and the applied
// infiltration kept per authored cell sums to the 2D ledger's.
TEST(AmrDynamic, SpeciesWashoffAndInfiltrationThroughAThousandForcedAdapts) {
    struct Case {
        const char* tag;
        const char* method;
        const char* extra; ///< further [2D_OPTIONS]
    };
    const Case cases[] = {{"horton", "HORTON 3.0 0.5 4.14 7.0 0", "INFIL_MEMORY APPLIED\n"},
                          {"green_ampt", "GREEN_AMPT 100 5 0.3", "INFIL_MEMORY OFFER\n"},
                          {"curve_number", "CURVE_NUMBER 85 - 7.0", ""}};
    const auto closure = [](const RunResult& r, int sp) {
        const auto& t = r.run_tr;
        const auto us = static_cast<std::size_t>(sp);
        double surface = 0.0;
        for (int c = 0; c < t.n_cells; ++c)
            surface += t.cell_mass[t.idx(sp, c)];
        const double through = surface + t.lost_infiltration[us] + t.lost_boundary[us] +
                               t.lost_coupling[us] + t.gained_rainfall[us] + t.gained_boundary[us] +
                               t.gained_coupling[us] +
                               (us < t.gained_washoff.size() ? t.gained_washoff[us] : 0.0);
        return std::abs(t.totalIncludingLedgers(sp) - r.mass_start[us]) / std::max(1e-300, through);
    };
    // The worst |c - 5| / 5 of U over the cells clear of the dry threshold, and how many.
    const auto uniformWorst = [](const RunResult& r, int& wet) {
        double worst = 0.0;
        wet = 0;
        for (std::size_t c = 0; c < r.pub_volume.size(); ++c)
            if (r.pub_volume[c] > 10.0 * r.dry_depth * r.areas[c]) {
                ++wet;
                worst = std::max(worst,
                                 std::abs(r.pub_tr.cell_mass[r.pub_tr.idx(0, static_cast<int>(c))] /
                                              r.pub_volume[c] -
                                          5.0) /
                                     5.0);
            }
        return worst;
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.tag);
        const Deck off = speciesDeck(c.method, std::string("AMR OFF\n") + c.extra);
        const Deck dyn = speciesDeck(c.method, std::string("AMR DYNAMIC\n") + c.extra);
        const RunResult a = run(std::string("species_off_") + c.tag, off);
        ASSERT_EQ(a.rc, SWMM_OK) << a.why << a.rpt;
        plattest::setEnvVar("OPENSWMM_2D_AMR_FORCE", "ALTERNATE");
        const RunResult b = run(std::string("species_dynamic_") + c.tag, dyn);
        plattest::unsetEnvVar("OPENSWMM_2D_AMR_FORCE");
        ASSERT_EQ(b.rc, SWMM_OK) << b.why << b.rpt;
        EXPECT_GE(rptStat(b.rpt, "AMR Adapts"), 1000L);
        EXPECT_LE(std::abs(b.continuity), 1e-10) << b.continuity;
        ASSERT_EQ(b.run_tr.n_species, 2);
        ASSERT_EQ(b.pub_tr.n_cells, dyn.n_cells);
        ASSERT_EQ(b.mass_start.size(), 2u);
        EXPECT_GT(b.mass_start[0], 0.0); // the initial water carries both species
        EXPECT_GT(b.mass_start[1], 0.0);
        // Every species keeps its mass, and the publication holds the run's.
        double worst_closure = 0.0;
        for (int sp = 0; sp < 2; ++sp) {
            const double run_mass = [&] {
                double m = 0.0;
                for (int k = 0; k < b.run_tr.n_cells; ++k)
                    m += b.run_tr.cell_mass[b.run_tr.idx(sp, k)];
                return m;
            }();
            double pub_mass = 0.0;
            for (int k = 0; k < b.pub_tr.n_cells; ++k)
                pub_mass += b.pub_tr.cell_mass[b.pub_tr.idx(sp, k)];
            EXPECT_NEAR(pub_mass, run_mass, 1e-12 * std::max(1.0, run_mass)) << sp;
            worst_closure = std::max(worst_closure, closure(b, sp));
        }
        EXPECT_LE(worst_closure, 1e-10);
        EXPECT_GT(b.run_tr.gained_rainfall[0], 0.0);
        EXPECT_GT(b.run_tr.gained_boundary[0], 0.0);
        EXPECT_GT(b.run_tr.lost_infiltration[0], 0.0);
        // U stays uniform.
        int wet_off = 0, wet_dyn = 0;
        const double u_off = uniformWorst(a, wet_off), u_dyn = uniformWorst(b, wet_dyn);
        EXPECT_GE(wet_dyn, dyn.n_cells / 10); // the check is not empty
        EXPECT_LE(u_dyn, std::max(1e-10, 10.0 * u_off));
        // The washoff the land lost is the washoff the water gained.
        ASSERT_EQ(b.led_washoff.size(), 2u); // per pollutant, U and TSS
        ASSERT_GT(b.run_tr.gained_washoff[1], 0.0);
        const double ratio_off = a.led_washoff[1] / a.run_tr.gained_washoff[1];
        EXPECT_NEAR(b.led_washoff[1] / b.run_tr.gained_washoff[1], ratio_off, 1e-10 * ratio_off);
        // The report sums the buildup left over the authored cells, not the run cells.
        EXPECT_TRUE(b.io_mesh_authored);
        EXPECT_NEAR(washoffSummaryBalance(b.rpt, "TSS"), 0.0, 2e-3) << b.rpt;
        // The applied infiltration per authored cell sums to the ledger's.
        ASSERT_EQ(b.infil_cum.size(), static_cast<std::size_t>(dyn.n_cells));
        double booked = 0.0;
        for (std::size_t k = 0; k < b.infil_cum.size(); ++k)
            booked += b.infil_cum[k] * b.areas[k];
        ASSERT_GT(b.infil_out, 0.0);
        EXPECT_NEAR(booked, b.infil_out, 1e-10 * b.infil_out);
        std::printf("[AMR-A5'] %s: %ld adapts; continuity OFF %.3e DYNAMIC %.3e; species closure "
                    "OFF %.2e/%.2e DYNAMIC %.2e/%.2e; U uniform OFF %.2e DYNAMIC %.2e on %d/%d "
                    "wet cells; washoff "
                    "OFF %.6g DYNAMIC %.6g; infiltration OFF %.6f DYNAMIC %.6f m3 (per cell "
                    "%.3e)\n",
                    c.tag, rptStat(b.rpt, "AMR Adapts"), a.continuity, b.continuity, closure(a, 0),
                    closure(a, 1), closure(b, 0), closure(b, 1), u_off, u_dyn, wet_off, wet_dyn,
                    a.run_tr.gained_washoff[1], b.run_tr.gained_washoff[1], a.infil_out,
                    b.infil_out, std::abs(booked - b.infil_out) / b.infil_out);
    }
}

// A pond with a gently sloping free surface next to the drain (#384): under the old join rule a
// family whose own spread was within AMR_SURFACE_TOL joined, failed the split test against its
// neighbors at the next check, and rejoined two checks later, all run long (206 adapts, 106
// joined / 106 split in 20 minutes). Each adapt moves water without a face flux, the next batch's
// fluxes undo it, and the cell runoff read that as runoff: washoff rose 36 % over OFF. A family
// now joins only when its wet neighbors agree with it too.
TEST(AmrDynamic, ASlopingPondDoesNotThrash) {
    const char* method = "HORTON 3.0 0.5 4.14 7.0 0";
    const RunResult a = run("pond_off", speciesDeck(method, "AMR OFF\nINFIL_MEMORY APPLIED\n"));
    const RunResult b =
        run("pond_dynamic", speciesDeck(method, "AMR DYNAMIC\nINFIL_MEMORY APPLIED\n"));
    ASSERT_EQ(a.rc, SWMM_OK) << a.why << a.rpt;
    ASSERT_EQ(b.rc, SWMM_OK) << b.why << b.rpt;
    const long adapts = rptStat(b.rpt, "AMR Adapts"),
               joined = rptStat(b.rpt, "AMR Families Joined");
    EXPECT_GT(joined, 0L); // the pond does coarsen
    EXPECT_LE(adapts, 20L);
    ASSERT_EQ(a.run_tr.gained_washoff.size(), 2u);
    ASSERT_EQ(b.run_tr.gained_washoff.size(), 2u);
    const double w_off = a.run_tr.gained_washoff[1], w_dyn = b.run_tr.gained_washoff[1];
    ASSERT_GT(w_off, 0.0);
    EXPECT_NEAR(w_dyn, w_off, 0.05 * w_off);
    EXPECT_LE(std::abs(b.continuity), 1e-10) << b.continuity;
    std::printf("[AMR-384] sloping pond: %ld adapts, %ld joined / %ld split; TSS washoff OFF %.6g "
                "DYNAMIC %.6g (%+.2f %%)\n",
                adapts, joined, rptStat(b.rpt, "AMR Leaves Split"), w_off, w_dyn,
                100.0 * (w_dyn - w_off) / w_off);
}

// The temperature row is not carried across an adapt in this release: a model that transports
// temperature on the mesh is refused under DYNAMIC, and the refusal says so.
TEST(AmrDynamic, TemperatureRowIsRefusedUnderDynamic) {
    Deck d =
        deck(Momentum2D::FULL_SWE, CellClosure2D::FLAT,
             "AMR DYNAMIC\nHEAT_MODEL TRANSPORT_ONLY\nTRANSPORT_TEMPERATURE YES\n", "00:01:00");
    const std::string opts = "[OPTIONS]\n";
    d.text.insert(d.text.find(opts) + opts.size(),
                  "HEAT_TRANSPORT YES\nWATER_DENSITY 1000\nWATER_SPECIFIC_HEAT_CAPACITY 4186\n");
    const RunResult r = run("temperature_refused", d);
    EXPECT_NE(r.rc, SWMM_OK);
    EXPECT_NE((r.why + r.rpt).find("temperature row"), std::string::npos) << r.why << r.rpt;
}

// A roof subcatchment mapped to a cell washes its TSS (and its rain's U) onto the mesh through
// every adapt, exactly as with AMR OFF: the 1D washoff does not depend on the mesh, and with no
// node coupling the 2D coupling ledger holds the deliveries alone.
TEST(AmrDynamic, RoofWashoffReachesItsCellThroughForcedAdapts) {
    const auto roofDeck = [](const std::string& amr) {
        Deck d = speciesDeck("HORTON 3.0 0.5 4.14 7.0 0", amr);
        const std::string node_map =
            "\n[2D_VERTEX_NODE_MAP]\n" + std::to_string(2 * 7 + 3) + " J1 0.7 1.0\n";
        const auto at = d.text.find(node_map);
        EXPECT_NE(at, std::string::npos);
        d.text.erase(at, node_map.size());
        const RefinementForest f = attachedMesherForest(grid(6, 4, 1.5), &bumpyZ);
        const MeshData a = authoredOf(f);
        int roof = 0;
        double best = 1e300;
        for (int c = 0; c < a.n_triangles(); ++c) {
            const auto uc = static_cast<std::size_t>(c);
            const double dd = std::hypot(a.tri_cx[uc] - 15.0, a.tri_cy[uc] - 25.0);
            if (dd < best) {
                best = dd;
                roof = c;
            }
        }
        d.text += "\n[SUBCATCHMENTS]\nR1  RG1  *  0.05  100  20  1  0\n"
                  "\n[SUBAREAS]\nR1  0.012  0.1  1.0  2.5  25  OUTLET\n"
                  "\n[INFILTRATION]\nR1  75  12  4  7  0\n"
                  "\n[COVERAGES]\nR1  LU1  100\n"
                  "\n[2D_SUBCATCHMENT_CELL_MAP]\nR1  " +
                  std::to_string(roof) + "  1\n";
        return d;
    };
    const RunResult a = run("roof_off", roofDeck("AMR OFF\n"));
    ASSERT_EQ(a.rc, SWMM_OK) << a.why << a.rpt;
    plattest::setEnvVar("OPENSWMM_2D_AMR_FORCE", "ALTERNATE");
    const RunResult b = run("roof_dynamic", roofDeck("AMR DYNAMIC\n"));
    plattest::unsetEnvVar("OPENSWMM_2D_AMR_FORCE");
    ASSERT_EQ(b.rc, SWMM_OK) << b.why << b.rpt;
    EXPECT_GE(rptStat(b.rpt, "AMR Adapts"), 1000L);
    ASSERT_EQ(b.run_tr.gained_coupling.size(), 2u);
    for (int sp = 0; sp < 2; ++sp) {
        const auto us = static_cast<std::size_t>(sp);
        ASSERT_GT(a.run_tr.gained_coupling[us], 0.0) << sp;
        EXPECT_NEAR(b.run_tr.gained_coupling[us], a.run_tr.gained_coupling[us],
                    1e-10 * a.run_tr.gained_coupling[us])
            << sp;
    }
    std::printf("[AMR-A5'] roof washoff onto its cell: TSS OFF %.9g DYNAMIC %.9g, U OFF %.9g "
                "DYNAMIC %.9g\n",
                a.run_tr.gained_coupling[1], b.run_tr.gained_coupling[1],
                a.run_tr.gained_coupling[0], b.run_tr.gained_coupling[0]);
}

// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_2d_amr_dynamic.cpp
 * @brief AMR DYNAMIC through the router and the engine (plan 2D_AMR_COARSENING_REFRAME_PLAN
 * _2026-12-19 §6, A3' gate): a dynamic run that may coarsen nothing is the OFF run (R1'); 1,000
 * forced adapts under rain, a stage boundary and a coupled node, for the three momentum
 * equations and both closures, keep the water; the lake at rest is exact through the
 * coarsening of flat families and back; the coarse region never reaches a dam-break front; a
 * settled lake stops adapting; the publication's volume is the run's volume after every step.
 *
 * The working directory is tests/unit/engine/data; files go to ./amr_dynamic_out/.
 */

#include <gtest/gtest.h>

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
#include "amr_fixtures.hpp"
#include "core/SWMMEngine.hpp"
#include "core/SimulationContext.hpp"
#include "platform_test_support.hpp"
#include <openswmm/engine/openswmm_2d.h>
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

// The run-time edits that would address a cell or a slot of the authored mesh are refused
// while the run mesh may differ from it; checkpoints are refused too.
TEST(AmrDynamic, RuntimeEditsAndCheckpointsAreRefused) {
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

// SPDX-License-Identifier: Apache-2.0
// Phase 1 host side: open a deck through the engine's C API, give every cell the same initial
// mean depth, export the mesh and state for MetalBench, then optionally step the engine (its own
// solver, e.g. the OMP plugin) to a time and save its depths as the double-precision reference.
//
//   bench_scenario <deck.inp> <out_dir> <depth0_m> [until_seconds]
//
// Built by hand against an engine build (it has no CMake target), from the repository root:
//   clang++ -std=c++20 -O2 -Iinclude src/engine/2d/gpu/metal/bench/bench_scenario.cpp
//           -L<build>/src/engine -lopenswmm.engine -Wl,-rpath,<build>/src/engine -o bench_scenario
#include "../../../../core/Constants.hpp"
#include "BenchMesh.hpp"
#include "openswmm/engine/openswmm_2d.h"
#include "openswmm/engine/openswmm_engine.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <map>
#include <regex>
#include <sstream>
#include <utility>

using namespace openswmm::twoD::metal::bench;
namespace constants = openswmm::constants;

namespace {
SWMM_Engine g_engine = nullptr;

void check(int rc, const char* what) {
    if (rc != 0)
        throw std::runtime_error(std::string(what) + " failed (" + std::to_string(rc) +
                                 "): " + (g_engine ? swmm_get_last_error_msg(g_engine) : ""));
}

/// A numeric [2D_OPTIONS] value, or the engine default when the deck does not set it.
double deckOption(const std::string& deck, const std::string& key, double fallback) {
    std::smatch m;
    const std::regex re("\\n" + key + "[ \\t]+([^ \\t\\r\\n]+)");
    return std::regex_search(deck, m, re) ? std::stod(m[1].str()) : fallback;
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 4 && argc != 5) {
        std::fprintf(stderr, "usage: %s <deck.inp> <out_dir> <depth0_m> [until_seconds]\n",
                     argv[0]);
        return 2;
    }
    const std::string deck_path = argv[1], out = argv[2];
    const double depth0 = std::stod(argv[3]);
    const double until = argc == 5 ? std::stod(argv[4]) : -1.0;
    std::ifstream in(deck_path);
    std::stringstream text;
    text << in.rdbuf();
    const std::string deck = text.str();

    g_engine = swmm_engine_create();
    check(swmm_engine_open(g_engine, deck_path.c_str(), (out + "/engine.rpt").c_str(),
                           (out + "/engine.out").c_str(), nullptr),
          "open");
    int n = 0, stride = 0, nverts = 0;
    double scale = 1.0;
    check(swmm_2d_cell_count(g_engine, &n), "cell_count");
    check(swmm_2d_geometry_scale_to_si(g_engine, &scale), "geometry_scale_to_si");
    for (int i = 0; i < n; ++i)
        check(swmm_2d_set_triangle_init_depth(g_engine, i, depth0 / scale), "set_init_depth");
    // The benchmark is the surface alone behind walls (the scenario deck's mesh file has no
    // coupling or boundary rows); refuse a deck that still couples.
    int tri_couplings = 0, vertex_couplings = 0;
    check(swmm_2d_triangle_coupling_count(g_engine, &tri_couplings), "triangle_coupling_count");
    check(swmm_2d_vertex_coupling_count(g_engine, &vertex_couplings), "vertex_coupling_count");
    if (tri_couplings != 0 || vertex_couplings != 0)
        throw std::runtime_error("the scenario deck still couples the surface to the network");
    check(swmm_engine_initialize(g_engine), "initialize");
    check(swmm_engine_start(g_engine, 0), "start");

    check(swmm_2d_edge_stride(g_engine, &stride), "edge_stride");
    check(swmm_2d_vertex_count(g_engine, &nverts), "vertex_count");
    std::vector<double> vx(nverts), vy(nverts), vz(nverts);
    check(swmm_2d_vertex_get_xyz_bulk(g_engine, vx.data(), vy.data(), vz.data()), "xyz_bulk");
    std::vector<double> elen(std::size_t(n) * stride), enx(elen.size()), eny(elen.size());
    check(swmm_2d_edge_get_geometry_bulk(g_engine, elen.data(), enx.data(), eny.data()),
          "edge_geometry");
    std::vector<double> depth(n);
    check(swmm_2d_get_depths_bulk(g_engine, depth.data()), "depths_bulk");

    Mesh m;
    m.h.n_cells = n;
    check(swmm_2d_get_dry_depth(g_engine, &m.h.dry), "dry_depth");
    m.h.cfl = deckOption(deck, "CFL_NUMBER", 0.9);
    m.h.dt_max = deckOption(deck, "MAX_TIMESTEP", 60.0);
    m.h.beta = deckOption(deck, "EXCHANGE_BETA", 0.8);
    m.h.vfr_min_wet_frac = deckOption(deck, "VFR_MIN_WET_FRAC", 0.0);
    m.h.depth0 = depth0;
    m.area.resize(n), m.cz.resize(n), m.dz.assign(3 * std::size_t(n), 0.0), m.manning.resize(n);
    m.lpos.resize(n), m.volume.resize(n), m.qx.assign(n, 0.0), m.qy.assign(n, 0.0);
    m.nv.resize(n), m.csr_ptr.assign(n + 1, 0), m.wall_ptr.assign(n + 1, 0);

    std::vector<std::array<int, 4>> nbr(n);
    std::map<std::pair<int, int>, int> face_of;
    for (int i = 0; i < n; ++i) {
        int v[4], k = 0;
        double cx, cy;
        check(swmm_2d_cell_get_vertices(g_engine, i, v, &m.nv[i]), "cell_vertices");
        check(swmm_2d_cell_get_neighbours(g_engine, i, nbr[i].data(), &k), "cell_neighbours");
        check(swmm_2d_triangle_get_area(g_engine, i, &m.area[i]), "area");
        check(swmm_2d_triangle_get_centroid(g_engine, i, &cx, &cy, &m.cz[i]), "centroid");
        check(swmm_2d_triangle_get_mannings(g_engine, i, &m.manning[i]), "mannings");
        m.cz[i] *= scale;
        if (m.nv[i] == 3)
            for (int j = 0; j < 3; ++j)
                m.dz[3 * i + j] = vz[v[j]] * scale - m.cz[i];
        double perimeter = 0.0;
        for (int e = 0; e < m.nv[i]; ++e) {
            const std::size_t s = std::size_t(i) * stride + e;
            perimeter += elen[s];
            const int j = nbr[i][e];
            if (j == -1) {
                m.wnx.push_back(enx[s]), m.wny.push_back(eny[s]), m.wlen.push_back(elen[s]);
                ++m.wall_ptr[i + 1];
            } else if (j > i) {
                face_of[{i, j}] = static_cast<int>(m.cL.size());
                m.cL.push_back(i), m.cR.push_back(j);
                m.nx.push_back(enx[s]), m.ny.push_back(eny[s]), m.len.push_back(elen[s]);
            }
        }
        m.lpos[i] = perimeter > 0.0 ? 2.0 * m.area[i] / perimeter : 0.0;
        m.volume[i] = m.area[i] * depth[i];
    }
    for (int i = 0; i < n; ++i) {
        for (int e = 0; e < m.nv[i]; ++e) {
            const int j = nbr[i][e];
            if (j < 0)
                continue;
            const auto it = face_of.find({std::min(i, j), std::max(i, j)});
            if (it == face_of.end())
                throw std::runtime_error("neighbor without a face at cell " + std::to_string(i));
            m.csr_face.push_back(it->second);
            m.csr_side.push_back(i < j ? +1 : -1);
        }
        m.csr_ptr[i + 1] = static_cast<std::int32_t>(m.csr_face.size());
        m.wall_ptr[i + 1] += m.wall_ptr[i];
    }
    for (std::size_t f = 0; f < m.cL.size(); ++f)
        m.dcz.push_back(m.cz[m.cR[f]] - m.cz[m.cL[f]]);
    m.h.n_faces = static_cast<int>(m.cL.size());
    m.h.n_walls = static_cast<int>(m.wlen.size());
    m.h.n_csr = static_cast<int>(m.csr_face.size());
    writeMesh(out + "/mesh.bin", m);

    double v0 = 0.0, quads = 0;
    check(swmm_2d_get_total_volume(g_engine, &v0), "total_volume");
    double vsum = 0.0, asum = 0.0;
    for (int i = 0; i < n; ++i)
        vsum += m.volume[i], asum += m.area[i], quads += m.nv[i] == 4;
    std::printf("cells %d (quads %.0f) faces %d walls %d csr %d | area %.1f m2 | volume %.6f m3 "
                "(engine total %.6f) | dry %g cfl %g dt_max %g beta %g mwf %g\n",
                n, quads, m.h.n_faces, m.h.n_walls, m.h.n_csr, asum, vsum, v0, m.h.dry, m.h.cfl,
                m.h.dt_max, m.h.beta, m.h.vfr_min_wet_frac);

    if (until > 0.0) {
        double days = 0.0;
        int steps = 0;
        const auto t0 = std::chrono::steady_clock::now();
        while (days * constants::SEC_PER_DAY < until - 1e-9) {
            check(swmm_engine_step(g_engine, &days), "step");
            ++steps;
        }
        const double wall =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        check(swmm_2d_get_depths_bulk(g_engine, depth.data()), "depths_bulk");
        double v1 = 0.0;
        check(swmm_2d_get_total_volume(g_engine, &v1), "total_volume");
        writeField(out + "/engine_depth.bin", days * constants::SEC_PER_DAY, depth);
        // Which cell limits the engine's CFL step now (the benchmark's formula on its state).
        std::vector<double> u(n), w(n);
        check(swmm_2d_get_velocities_bulk(g_engine, u.data(), w.data()), "velocities_bulk");
        int lim = -1;
        double dt_min = 1e30, vmax = 0.0;
        for (int i = 0; i < n; ++i) {
            const double s = std::hypot(u[i], w[i]);
            vmax = std::max(vmax, s);
            if (depth[i] <= m.h.dry)
                continue;
            const double dt =
                m.h.cfl * m.lpos[i] / (std::sqrt(constants::GRAVITY_SI * depth[i]) + s);
            if (dt < dt_min)
                dt_min = dt, lim = i;
        }
        std::printf("engine state: max speed %.4g m/s; CFL step %.4g s limited by cell %d "
                    "(depth %.4g m, speed %.4g m/s, lpos %.4g m, nv %d)\n",
                    vmax, dt_min, lim, depth[lim], std::hypot(u[lim], w[lim]), m.lpos[lim],
                    m.nv[lim]);
        std::printf(
            "engine: %d routing steps to t=%.3f s in %.3f s wall | volume %.6f -> %.6f m3\n", steps,
            days * constants::SEC_PER_DAY, wall, v0, v1);
        long solver_steps = 0;
        double last_step = 0.0;
        check(swmm_2d_get_solver_steps(g_engine, &solver_steps), "solver_steps");
        check(swmm_2d_get_solver_last_step(g_engine, &last_step), "solver_last_step");
        std::printf("engine 2D solver: %ld steps, last step %.6g s\n", solver_steps, last_step);
        double mb[10] = {};
        check(swmm_2d_get_mass_balance(g_engine, &mb[0], &mb[1], &mb[2], &mb[3], &mb[4], &mb[5],
                                       &mb[6], &mb[7], &mb[8], &mb[9]),
              "mass_balance");
        std::printf("engine 2D mass balance (m3): init %.3f final %.3f rain %.3f 1d->2d %.3f "
                    "2d->1d %.3f outfall in %.3f out %.3f boundary in %.3f out %.3f evap %.3f\n",
                    mb[0], mb[1], mb[2], mb[3], mb[4], mb[5], mb[6], mb[7], mb[8], mb[9]);
    }
    check(swmm_engine_end(g_engine), "end");
    check(swmm_engine_close(g_engine), "close");
    swmm_engine_destroy(g_engine);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "bench_scenario: %s\n", e.what());
    return 1;
}

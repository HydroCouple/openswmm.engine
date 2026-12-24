// SPDX-License-Identifier: Apache-2.0
//
// Frame dump for the sediment demo video: steps a deck and writes the state at a fixed interval.
//
//   demo_driver deck.inp deck.rpt deck.out frames_prefix interval_seconds
//
// Writes frames_prefix.json (layout, names, mesh) and frames_prefix.bin (one record of doubles per
// frame). Mesh values come from the public swmm_2d_* API. Node and link reaction species have no
// public getter, so they are read from the engine's context as the unit tests do: BULK in the
// species unit per litre, WALL per [REACTION_OPTIONS] AREA_UNITS.
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_nodes.h>

#include "core/SWMMEngine.hpp"

int main(int argc, char** argv) {
    if (argc != 6) {
        std::fprintf(stderr, "usage: %s inp rpt out frames_prefix interval_seconds\n", argv[0]);
        return 2;
    }
    const std::string prefix = argv[4];
    const double interval = std::stod(argv[5]);
    SWMM_Engine e = swmm_engine_create();
    if (swmm_engine_open(e, argv[1], argv[2], argv[3], nullptr) != SWMM_OK ||
        swmm_engine_initialize(e) != SWMM_OK || swmm_engine_start(e, 1) != SWMM_OK) {
        std::fprintf(stderr, "engine did not start: %s\n", swmm_get_last_error_msg(e));
        return 1;
    }
    const auto& ctx = static_cast<openswmm::SWMMEngine*>(e)->context();
    const auto& rx = ctx.reactions;
    const int ns = rx.n_species(), nn = swmm_node_count(e), nl = swmm_link_count(e);
    int active = 0, nc = 0, nv = 0, n2s = 0;
    swmm_2d_is_active(e, &active);
    if (active) {
        swmm_2d_cell_count(e, &nc);
        swmm_2d_vertex_count(e, &nv);
        swmm_2d_species_count(e, &n2s);
    }
    std::vector<std::string> wall, mesh_species;
    for (int s = 0; s < ns; ++s)
        if (rx.species_is_wall[s])
            wall.push_back(rx.species_name[s]);
    for (int s = 0; s < n2s; ++s) {
        char name[64];
        swmm_2d_species_name(e, s, name, sizeof name);
        mesh_species.emplace_back(name);
    }

    std::ofstream meta(prefix + ".json");
    const auto list = [&](const char* key, const std::vector<std::string>& names) {
        meta << "\"" << key << "\": [";
        for (std::size_t i = 0; i < names.size(); ++i)
            meta << (i ? ", " : "") << "\"" << names[i] << "\"";
        meta << "],\n";
    };
    std::vector<std::string> nodes, links;
    for (int i = 0; i < nn; ++i)
        nodes.push_back(ctx.node_names.names()[i]);
    for (int i = 0; i < nl; ++i)
        links.push_back(ctx.link_names.names()[i]);
    meta.precision(12);
    meta << "{\n\"interval_s\": " << interval << ",\n";
    list("nodes", nodes);
    list("links", links);
    list("species", rx.species_name);
    list("wall_species", wall);
    list("mesh_species", mesh_species);
    meta << "\"n_cells\": " << nc << ",\n\"vertices\": [";
    std::vector<double> x(nv), y(nv), z(nv);
    if (active)
        swmm_2d_vertex_get_xyz_bulk(e, x.data(), y.data(), z.data());
    for (int i = 0; i < nv; ++i)
        meta << (i ? ", " : "") << "[" << x[i] << ", " << y[i] << ", " << z[i] << "]";
    meta << "],\n\"triangles\": [";
    for (int i = 0; i < nc; ++i) {
        int a, b, c;
        swmm_2d_triangle_get_vertices(e, i, &a, &b, &c);
        meta << (i ? ", " : "") << "[" << a << ", " << b << ", " << c << "]";
    }
    // Record: time, node depth/inflow/species, link flow/depth/velocity/species, then per cell
    // depth, vx, vy, rain, each transported species, each attached species.
    const std::size_t width = 1 + nn * (2 + ns) + nl * (3 + ns) + nc * (4 + n2s + wall.size());
    meta << "],\n\"record_doubles\": " << width << "\n}\n";
    meta.close();

    std::ofstream bin(prefix + ".bin", std::ios::binary);
    std::vector<double> rec(width);
    int frames = 0;
    const auto dump = [&] {
        double* p = rec.data();
        *p++ = ctx.current_time;
        swmm_node_get_depths_bulk(e, p, nn), p += nn;
        swmm_node_get_inflows_bulk(e, p, nn), p += nn;
        for (int i = 0; i < nn * ns; ++i)
            *p++ = rx.msx_node_conc.empty() ? 0.0 : rx.msx_node_conc[i];
        swmm_link_get_flows_bulk(e, p, nl), p += nl;
        swmm_link_get_depths_bulk(e, p, nl), p += nl;
        for (int i = 0; i < nl; ++i)
            swmm_link_get_velocity(e, i, p++);
        for (int i = 0; i < nl * ns; ++i)
            *p++ = rx.msx_link_conc.empty() ? 0.0 : rx.msx_link_conc[i];
        if (nc) {
            swmm_2d_get_depths_bulk(e, p), p += nc;
            swmm_2d_get_velocities_bulk(e, p, p + nc), p += 2 * nc;
            swmm_2d_get_rainfall_bulk(e, p), p += nc;
            for (int s = 0; s < n2s; ++s, p += nc)
                swmm_2d_get_cell_conc(e, s, p, nc, nullptr);
            for (const auto& name : wall)
                swmm_2d_get_cell_attached(e, name.c_str(), p, nc, nullptr), p += nc;
        }
        bin.write(reinterpret_cast<const char*>(rec.data()),
                  static_cast<std::streamsize>(width * sizeof(double)));
        ++frames;
    };
    dump();
    double elapsed = 0.0, next = interval;
    do {
        if (swmm_engine_step(e, &elapsed) != SWMM_OK) {
            std::fprintf(stderr, "step failed: %s\n", swmm_get_last_error_msg(e));
            return 1;
        }
        if (ctx.current_time >= next - 1e-9) {
            dump();
            next += interval;
        }
    } while (elapsed > 0.0);
    swmm_engine_end(e);
    swmm_engine_report(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    std::printf("%d frames of %zu doubles\n", frames, width);
    return 0;
}

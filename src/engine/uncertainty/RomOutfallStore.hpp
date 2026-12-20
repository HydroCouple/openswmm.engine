/**
 * @file RomOutfallStore.hpp
 * @brief L-9 (L8L9_JOINT_SPEC.md section 3): the outfall pond store.
 *
 * Every 2D water body that sets the stage of a coupled outfall is a store node in
 * the 1D planes. Pure geometry and edge algebra, no engine dependency: the mesh
 * is read through callbacks, the engine supplies seeds, omega and the coupled
 * manholes' stencils.
 *
 *  - An outfall whose own seed cells are all no deeper than pond_depth (1 cm) has
 *    no store: its 2D surface there is dry, so there is no water body to carry.
 *    It gets store_of_outfall = -1, like an outfall with no seed cell.
 *  - Footprint F_p: the seed cells plus every cell reached from them across a
 *    face whose mean depth exceeds pond_depth (1 cm), at most pond_max_cells per
 *    outfall (shared constants, RomPondConstants.hpp). Outfalls whose footprints
 *    share a cell are one store.
 *  - Shoreline B_p: cells outside every footprint that are wet by the marcher's
 *    own test (mean depth > dry_depth) and share a face with a footprint cell.
 *    One hop; adds no area, passes no flood on, merges nothing; a cell on two
 *    shorelines belongs to the lower store index.
 *  - Area S_p (ft2) = (1/len^2) sum_{c in F_p} dV/d(eta)_c, floored at the
 *    smallest seed cell's area.
 *  - A coupled manhole is on store p when its coupling cell or a cell of its
 *    vertex stencil is wet (mean depth > dry_depth) and lies in F_p or B_p.
 */
#ifndef OPENSWMM_ENGINE_UNCERTAINTY_ROM_OUTFALL_STORE_HPP
#define OPENSWMM_ENGINE_UNCERTAINTY_ROM_OUTFALL_STORE_HPP

#include "RomFlowResponse.hpp"
#include "RomPondConstants.hpp"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <numeric>
#include <vector>

namespace openswmm::uncertainty {

/// The mesh as the store needs it (all lengths m, areas m2).
struct StoreMesh {
    int n_cells = 0;
    std::function<int(int)> n_faces;                 ///< faces of a cell
    std::function<int(int, int)> neighbour;          ///< across face e, -1 when none
    std::function<double(int)> mean_depth;           ///< m
    std::function<double(int)> area;                 ///< cell area, m2
    std::function<double(int)> dvol_deta;            ///< m2: A * d(mean depth)/d(surface), >= 0
};

struct StoreParams {
    double pond_depth = kRomPondDepth;
    int max_cells = kRomPondMaxCells;
    double dry_depth = 1.0e-4;                       ///< the marcher's DRY_DEPTH (m)
    double len = 0.3048;                             ///< m per ft (len_1d_to_2d)
};

struct OutfallStores {
    int n_stores = 0;
    std::vector<int> store_of_outfall;               ///< per seed set; -1 when it has no seed cell deeper than pond_depth
    std::vector<double> S_ft2;                       ///< per store
    std::vector<int> fp;                             ///< per cell: store index or -1
    std::vector<int> shore;                          ///< per cell: store index or -1
    std::vector<int> fp_cells;                       ///< all footprint cells (for resetting)
    std::vector<int> shore_cells;
    std::vector<int> cells_per_store;
    std::vector<int> mark_, owner_;                  ///< scratch, reset through the touched lists
    std::vector<int> touched_;
};

/// Build the stores in place (the per-cell arrays persist between calls and are
/// reset through the touched lists, so a step costs the footprint, not the mesh).
/// `seeds[o]` are the cells outfall o's 2D stage is sampled from.
inline void buildOutfallStores(OutfallStores& r, const StoreMesh& m, const StoreParams& prm,
                               const std::vector<std::vector<int>>& seeds) {
    const auto nc = static_cast<std::size_t>(std::max(m.n_cells, 0));
    const std::size_t no = seeds.size();
    if (r.fp.size() != nc) {
        r.fp.assign(nc, -1); r.shore.assign(nc, -1); r.mark_.assign(nc, -1); r.owner_.assign(nc, -1);
        r.fp_cells.clear(); r.shore_cells.clear(); r.touched_.clear();
    }
    for (int c : r.fp_cells) r.fp[static_cast<std::size_t>(c)] = -1;
    for (int c : r.shore_cells) r.shore[static_cast<std::size_t>(c)] = -1;
    for (int c : r.touched_) { r.mark_[static_cast<std::size_t>(c)] = -1; r.owner_[static_cast<std::size_t>(c)] = -1; }
    r.fp_cells.clear(); r.shore_cells.clear(); r.touched_.clear();
    r.n_stores = 0;
    r.store_of_outfall.assign(no, -1);
    // Per-outfall flood, then union-find on shared cells.
    std::vector<int> parent(no);
    std::iota(parent.begin(), parent.end(), 0);
    std::function<int(int)> find = [&](int a) { return parent[static_cast<std::size_t>(a)] == a ? a : parent[static_cast<std::size_t>(a)] = find(parent[static_cast<std::size_t>(a)]); };
    std::vector<std::vector<int>> cells(no);
    for (std::size_t o = 0; o < no; ++o) {
        std::vector<int>& queue = cells[o];
        bool wet = false;                            // a dry outfall (no seed deeper than pond_depth) has no store
        for (int c : seeds[o])
            if (c >= 0 && c < m.n_cells && m.mean_depth(c) > prm.pond_depth) { wet = true; break; }
        if (!wet) continue;
        auto reach = [&](int c) {
            if (r.mark_[static_cast<std::size_t>(c)] == static_cast<int>(o)) return;
            r.mark_[static_cast<std::size_t>(c)] = static_cast<int>(o);
            r.touched_.push_back(c);
            queue.push_back(c);
        };
        for (int c : seeds[o]) if (c >= 0 && c < m.n_cells) reach(c);
        for (std::size_t q = 0; q < queue.size(); ++q) {
            const int c = queue[q];
            for (int e = 0; e < m.n_faces(c); ++e) {
                const int nb = m.neighbour(c, e);
                if (nb < 0 || nb >= m.n_cells) continue;
                if (!(m.mean_depth(nb) > prm.pond_depth)) continue;
                if (static_cast<int>(queue.size()) >= prm.max_cells) break;   // cap (the seed cells are always kept)
                reach(nb);
            }
        }
        for (int c : queue) {
            int& ow = r.owner_[static_cast<std::size_t>(c)];
            if (ow < 0) ow = static_cast<int>(o);
            else parent[static_cast<std::size_t>(find(static_cast<int>(o)))] = find(ow);
        }
    }
    // Store indices in order of first outfall with a seed.
    std::vector<int> sid(no, -1);
    for (std::size_t o = 0; o < no; ++o) {
        if (cells[o].empty()) continue;
        const int root = find(static_cast<int>(o));
        if (sid[static_cast<std::size_t>(root)] < 0) sid[static_cast<std::size_t>(root)] = r.n_stores++;
        r.store_of_outfall[o] = sid[static_cast<std::size_t>(root)];
    }
    r.S_ft2.assign(static_cast<std::size_t>(r.n_stores), 0.0);
    r.cells_per_store.assign(static_cast<std::size_t>(r.n_stores), 0);
    std::vector<double> min_seed(static_cast<std::size_t>(r.n_stores), 1.0e300);
    for (std::size_t o = 0; o < no; ++o) {
        const int p = r.store_of_outfall[o];
        if (p < 0) continue;
        for (int c : seeds[o])
            if (c >= 0 && c < m.n_cells) min_seed[static_cast<std::size_t>(p)] = std::min(min_seed[static_cast<std::size_t>(p)], m.area(c));
        for (int c : cells[o]) {
            int& f = r.fp[static_cast<std::size_t>(c)];
            if (f < 0) {
                f = p;
                r.fp_cells.push_back(c);
                r.S_ft2[static_cast<std::size_t>(p)] += m.dvol_deta(c);
                ++r.cells_per_store[static_cast<std::size_t>(p)];
            }
        }
    }
    const double l2 = prm.len * prm.len;
    for (int p = 0; p < r.n_stores; ++p) {
        const auto up = static_cast<std::size_t>(p);
        r.S_ft2[up] = std::max(r.S_ft2[up], min_seed[up]) / l2;
    }
    // Shoreline: one hop from the footprints, wet by the marcher's own test.
    for (int c : r.fp_cells) {
        const int p = r.fp[static_cast<std::size_t>(c)];
        for (int e = 0; e < m.n_faces(c); ++e) {
            const int nb = m.neighbour(c, e);
            if (nb < 0 || nb >= m.n_cells) continue;
            if (r.fp[static_cast<std::size_t>(nb)] >= 0) continue;
            if (!(m.mean_depth(nb) > prm.dry_depth)) continue;
            int& s = r.shore[static_cast<std::size_t>(nb)];
            if (s < 0) { s = p; r.shore_cells.push_back(nb); }
            else if (p < s) s = p;
        }
    }
}

inline OutfallStores buildOutfallStores(const StoreMesh& m, const StoreParams& prm,
                                        const std::vector<std::vector<int>>& seeds) {
    OutfallStores r;
    buildOutfallStores(r, m, prm, seeds);
    return r;
}

/// The store a coupled manhole stands on (-1: none): any cell of `stencil` that
/// is wet (mean depth > dry_depth) and lies in a footprint or a shoreline.
/// The lowest store index wins when the stencil touches several.
inline int manholeStore(const OutfallStores& s, const StoreMesh& m, const StoreParams& prm,
                        const std::vector<int>& stencil) {
    int best = -1;
    for (int c : stencil) {
        if (c < 0 || c >= m.n_cells) continue;
        if (!(m.mean_depth(c) > prm.dry_depth)) continue;
        const int f = s.fp[static_cast<std::size_t>(c)];
        const int b = s.shore[static_cast<std::size_t>(c)];
        for (int p : {f, b}) if (p >= 0 && (best < 0 || p < best)) best = p;
    }
    return best;
}

/// One store tie: manhole m (active index) to store p, coupling slope G (ft2/s).
struct StoreTie { int node = -1; int store = -1; double G = 0.0; };

/// Remap an edge list onto the store-augmented system of n + n_stores unknowns.
/// `edge_store[k]` (parallel to `edges`; -1 none) is the store slot an edge whose
/// downstream end is an outfall now drains into; its jd is weighted by
/// edge_omega[k] (the outfall's own omega). Ties append two-way conduit-type
/// lines with q = 0.
inline std::vector<FlowEdge> remapEdgesToStores(const std::vector<FlowEdge>& edges, int n,
                                                const std::vector<int>& edge_store,
                                                const std::vector<double>& edge_omega,
                                                const std::vector<StoreTie>& ties) {
    std::vector<FlowEdge> out = edges;
    for (std::size_t k = 0; k < out.size() && k < edge_store.size(); ++k) {
        const int p = edge_store[k];
        if (p < 0 || !out[k].conduit) continue;
        out[k].dn = n + p;
        out[k].jd *= (k < edge_omega.size() ? edge_omega[k] : 0.0);
    }
    for (const auto& t : ties) {
        FlowEdge e;
        e.up = t.node; e.dn = n + t.store; e.conduit = true; e.q = 0.0; e.ju = t.G; e.jd = -t.G;
        out.push_back(e);
    }
    return out;
}

}  // namespace openswmm::uncertainty

#endif  // OPENSWMM_ENGINE_UNCERTAINTY_ROM_OUTFALL_STORE_HPP

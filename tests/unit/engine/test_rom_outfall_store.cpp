/**
 * @file test_rom_outfall_store.cpp
 * @brief L-9 commit 3 -- the outfall pond store (RomOutfallStore.hpp),
 *        docs/uncertainty/notes/L8L9_JOINT_SPEC.md section 9, T16-T22.
 */
#include <gtest/gtest.h>

#include <cmath>
#include <vector>

#include "uncertainty/RomManningPlane.hpp"
#include "uncertainty/RomOutfallStore.hpp"

using namespace openswmm::uncertainty;

namespace {

// W x H grid of square cells (area `a` m2), 4 face neighbours, plain closure.
struct Grid {
    int W = 5, H = 5;
    double a = 100.0;
    std::vector<double> depth;
    explicit Grid(int w = 5, int h = 5, double area = 100.0) : W(w), H(h), a(area), depth(static_cast<std::size_t>(w * h), 0.0) {}
    int id(int x, int y) const { return y * W + x; }
    void wet(int x, int y, double d) { depth[static_cast<std::size_t>(id(x, y))] = d; }
    StoreMesh mesh() const {
        StoreMesh m;
        m.n_cells = W * H;
        m.n_faces = [](int) { return 4; };
        m.neighbour = [this](int c, int e) {
            const int x = c % W, y = c / W;
            const int nx = x + (e == 0) - (e == 1), ny = y + (e == 2) - (e == 3);
            return (nx < 0 || ny < 0 || nx >= W || ny >= H) ? -1 : id(nx, ny);
        };
        m.mean_depth = [this](int c) { return depth[static_cast<std::size_t>(c)]; };
        m.area = [this](int) { return a; };
        m.dvol_deta = [this](int c) { return depth[static_cast<std::size_t>(c)] > 0.0 ? a : 0.0; };
        return m;
    }
};

FlowEdge conduit(int up, int dn, double q, double ju, double jd) {
    FlowEdge e; e.up = up; e.dn = dn; e.conduit = true; e.q = q; e.ju = ju; e.jd = jd; return e;
}

}  // namespace

// T16: footprint = the connected part only; cap respected; a single wet seed gives the seed area.
TEST(RomOutfallStore, FootprintIsTheConnectedPartOnly) {
    Grid g;
    for (int x = 0; x < 3; ++x) g.wet(x, 0, 0.2);      // L-shaped pond
    g.wet(2, 1, 0.2); g.wet(2, 2, 0.2);
    g.wet(4, 4, 0.5);                                   // detached patch
    const StoreParams prm;
    const auto s = buildOutfallStores(g.mesh(), prm, {{g.id(0, 0)}});
    ASSERT_EQ(s.n_stores, 1);
    EXPECT_EQ(s.cells_per_store[0], 5);
    EXPECT_EQ(s.fp[static_cast<std::size_t>(g.id(4, 4))], -1);
    EXPECT_NEAR(s.S_ft2[0], 500.0 / (0.3048 * 0.3048), 1e-9);
    StoreParams cap = prm; cap.max_cells = 3;
    const auto sc = buildOutfallStores(g.mesh(), cap, {{g.id(0, 0)}});
    EXPECT_EQ(sc.cells_per_store[0], 3);
    Grid dry;                                           // isolated wet seed cell: the seed area
    dry.wet(2, 2, 0.02);
    const auto sd = buildOutfallStores(dry.mesh(), prm, {{dry.id(2, 2)}});
    ASSERT_EQ(sd.n_stores, 1);
    EXPECT_EQ(sd.cells_per_store[0], 1);
    EXPECT_NEAR(sd.S_ft2[0], 100.0 / (0.3048 * 0.3048), 1e-9);
}

// T17: units: 100 m2 is 1,076.39 ft2.
TEST(RomOutfallStore, AreaUnits) {
    Grid g(3, 3);
    g.wet(1, 1, 0.3);
    const auto s = buildOutfallStores(g.mesh(), StoreParams{}, {{g.id(1, 1)}});
    EXPECT_NEAR(s.S_ft2[0], 1076.39, 0.01);
}

// T18: one pipe into a store, omega = 1: Psi_p = -q t / S_p while the pipe is far from drowned.
TEST(RomOutfallStore, AnalyticResponse) {
    const int n = 1;
    const double q = 0.6, Sp = 2000.0, dt = 10.0;
    const std::vector<FlowEdge> e = {conduit(0, -1, q, 1.0e-9, -1.0e-9)};
    const auto em = remapEdgesToStores(e, n, {0}, {1.0}, {});
    ManningPlane mp;
    const std::vector<double> S = {80.0, Sp};
    for (int k = 1; k <= 30; ++k) ASSERT_TRUE(mp.step(n + 1, em, S.data(), dt, nullptr));
    EXPECT_NEAR(mp.psi[1], -q * 30 * dt / Sp, 1e-6 * q * 30 * dt / Sp);
    EXPECT_GT(mp.psi[0], 0.0);
}

// T19: omega = 0 isolates: the upstream plane is that of the system without a store.
TEST(RomOutfallStore, ZeroOmegaIsolates) {
    const int n = 2;
    const std::vector<FlowEdge> e = {conduit(0, 1, 0.4, 0.5, -0.3), conduit(1, -1, 0.5, 0.7, -0.4)};
    ManningPlane a, b;
    const std::vector<double> S2 = {50.0, 40.0}, S3 = {50.0, 40.0, 900.0};
    const auto em = remapEdgesToStores(e, n, {-1, 0}, {0.0, 0.0}, {});
    for (int k = 0; k < 8; ++k) {
        ASSERT_TRUE(a.step(n, e, S2.data(), 20.0, nullptr));
        ASSERT_TRUE(b.step(n + 1, em, S3.data(), 20.0, nullptr));
    }
    for (int k = 0; k < n; ++k) EXPECT_NEAR(b.psi[static_cast<std::size_t>(k)], a.psi[static_cast<std::size_t>(k)], 1e-14) << k;
    EXPECT_LT(b.psi[2], 0.0);   // the store still accumulates
}

// T20: two outfalls on one pond are one store.
TEST(RomOutfallStore, MergeSharedPond) {
    Grid g;
    for (int x = 0; x < 5; ++x) g.wet(x, 2, 0.2);
    g.wet(2, 0, 0.2);                                   // a separate wet pond (not face-connected to the row)
    const auto s = buildOutfallStores(g.mesh(), StoreParams{}, {{g.id(0, 2)}, {g.id(4, 2)}, {g.id(2, 0)}});
    EXPECT_EQ(s.store_of_outfall[0], s.store_of_outfall[1]);
    EXPECT_EQ(s.n_stores, 2) << "the third outfall's wet cell is its own pond";
}

// T20b: a manhole whose coupling cell is in the footprint is tied; a dry cell outside is not.
TEST(RomOutfallStore, ManholeInFootprint) {
    Grid g;
    for (int x = 0; x < 3; ++x) g.wet(x, 0, 0.2);
    const StoreParams prm;
    const auto s = buildOutfallStores(g.mesh(), prm, {{g.id(0, 0)}});
    EXPECT_EQ(manholeStore(s, g.mesh(), prm, {g.id(2, 0)}), 0);
    EXPECT_EQ(manholeStore(s, g.mesh(), prm, {g.id(4, 4)}), -1);
}

// T20c: shoreline admission and its four controls.
TEST(RomOutfallStore, ShorelineAdmission) {
    auto make = [](double shore_depth) {
        Grid g;
        for (int x = 0; x < 3; ++x) g.wet(x, 0, 0.2);
        g.wet(1, 1, shore_depth);
        return g;
    };
    StoreParams prm; prm.dry_depth = 1.0e-4;
    Grid g = make(0.002);
    const auto s = buildOutfallStores(g.mesh(), prm, {{g.id(0, 0)}});
    ASSERT_EQ(s.n_stores, 1);
    EXPECT_EQ(s.shore[static_cast<std::size_t>(g.id(1, 1))], 0);
    EXPECT_EQ(manholeStore(s, g.mesh(), prm, {g.id(1, 1)}), 0);          // tied
    // controls
    Grid thin = make(0.00005);                                           // under dry_depth
    const auto st = buildOutfallStores(thin.mesh(), prm, {{thin.id(0, 0)}});
    EXPECT_EQ(manholeStore(st, thin.mesh(), prm, {thin.id(1, 1)}), -1);
    Grid two = make(0.002);                                              // two faces away through a 2 mm cell
    two.wet(1, 1, 0.0); two.wet(1, 2, 0.002); two.wet(1, 3, 0.002);
    const auto s2 = buildOutfallStores(two.mesh(), prm, {{two.id(0, 0)}});
    EXPECT_EQ(manholeStore(s2, two.mesh(), prm, {two.id(1, 3)}), -1);
    Grid corner = make(0.0); corner.wet(3, 1, 0.002);                    // touches the pond at a corner only
    const auto sk = buildOutfallStores(corner.mesh(), prm, {{corner.id(0, 0)}});
    EXPECT_EQ(manholeStore(sk, corner.mesh(), prm, {corner.id(3, 1)}), -1);
    // G = 0 keeps the pin (the engine tests G > 0 before tying): the geometry still says store 0
    EXPECT_EQ(manholeStore(s, g.mesh(), prm, {g.id(1, 1)}), 0);
    // S_p and the store count do not depend on the shoreline cell
    Grid none = make(0.0);
    const auto sn = buildOutfallStores(none.mesh(), prm, {{none.id(0, 0)}});
    EXPECT_EQ(sn.n_stores, s.n_stores);
    EXPECT_EQ(sn.S_ft2[0], s.S_ft2[0]);
}

// T20d: vertex stencil: the coupling cell is two faces from the pond, one stencil cell is a wet shoreline cell.
TEST(RomOutfallStore, VertexStencil) {
    Grid g;
    for (int x = 0; x < 3; ++x) g.wet(x, 0, 0.2);
    g.wet(1, 1, 0.003);
    const StoreParams prm;
    const auto s = buildOutfallStores(g.mesh(), prm, {{g.id(0, 0)}});
    const int coupling = g.id(1, 2);                                     // dry, two faces from the pond
    EXPECT_EQ(manholeStore(s, g.mesh(), prm, {coupling}), -1);
    EXPECT_EQ(manholeStore(s, g.mesh(), prm, {coupling, g.id(1, 1)}), 0);
}

// T21: no stores: the remap is the identity and the plane is bitwise the plain one.
TEST(RomOutfallStore, NoCoupledOutfall) {
    const std::vector<FlowEdge> e = {conduit(0, 1, 0.4, 0.5, -0.3), conduit(1, -1, 0.5, 0.7, -0.4)};
    const auto em = remapEdgesToStores(e, 2, {-1, -1}, {}, {});
    ASSERT_TRUE(sameAdditiveEdges(e, em));
    ManningPlane a, b;
    const std::vector<double> S = {50.0, 40.0};
    for (int k = 0; k < 5; ++k) { a.step(2, e, S.data(), 20.0, nullptr); b.step(2, em, S.data(), 20.0, nullptr); }
    EXPECT_EQ(a.psi, b.psi);
}

// T22: volume with a store: reach plus store conserve S*Psi (net Manning source zero).
TEST(RomOutfallStore, VolumeWithStore) {
    const std::vector<FlowEdge> e = {conduit(0, 1, 0.4, 0.5, -0.3), conduit(1, -1, 0.5, 0.7, -0.4)};
    const auto em = remapEdgesToStores(e, 2, {-1, 0}, {0.0, 1.0}, {});
    ManningPlane mp;
    const std::vector<double> S = {50.0, 40.0, 700.0};
    for (int k = 0; k < 40; ++k) {
        ASSERT_TRUE(mp.step(3, em, S.data(), 20.0, nullptr));
        double v = 0.0;
        for (int t = 0; t < 3; ++t) v += S[static_cast<std::size_t>(t)] * mp.psi[static_cast<std::size_t>(t)];
        EXPECT_NEAR(v, 0.0, 1e-9) << k;
    }
    EXPECT_LT(mp.psi[2], 0.0);
}

// N-S2 (cross-vendor review): the store ties carry no source. A tie is a two-way line with q = 0, so it
// adds nothing to the Manning plane's source b; this holds by construction and is pinned here directly.
TEST(RomOutfallStore, TieEdgesCarryNoSource) {
    const std::vector<FlowEdge> e = {conduit(0, 1, 0.4, 0.5, -0.3), conduit(1, -1, 0.5, 0.7, -0.4), conduit(2, 1, 0.2, 0.6, -0.2)};
    const std::vector<StoreTie> ties = {{0, 0, 2.5}, {2, 0, 1.5}};
    const auto em = remapEdgesToStores(e, 3, {-1, 0, -1}, {0.0, 1.0, 0.0}, ties);
    ASSERT_EQ(em.size(), e.size() + ties.size());
    std::vector<FlowEdge> tie_edges;
    for (std::size_t k = e.size(); k < em.size(); ++k) {
        const StoreTie& t = ties[k - e.size()];
        EXPECT_EQ(em[k].q, 0.0) << k;
        EXPECT_EQ(em[k].d, 0.0) << k;
        EXPECT_TRUE(em[k].conduit) << k;
        EXPECT_EQ(em[k].up, t.node);
        EXPECT_EQ(em[k].dn, 3 + t.store);
        EXPECT_EQ(em[k].ju, t.G);
        EXPECT_EQ(em[k].jd, -t.G);
        tie_edges.push_back(em[k]);
    }
    // Alone they give b = 0 everywhere; added to the remapped conduits they leave b untouched.
    for (double v : manningPlaneSource(4, tie_edges)) EXPECT_EQ(v, 0.0);
    const std::vector<FlowEdge> no_ties(em.begin(), em.begin() + static_cast<std::ptrdiff_t>(e.size()));
    EXPECT_EQ(manningPlaneSource(4, em), manningPlaneSource(4, no_ties));
}

// N-S4 (cross-vendor review): the tie set changes between steps (a manhole joins the store's footprint, later
// leaves it). Ties are rebuilt every step as plain two-way q = 0 lines (remapEdgesToStores), so nothing is booked
// at a transition: sum S Psi (reach, manhole and store) changes only by the sources and the outfall-end outflow,
// across both transitions, and the store keeps its volume while it is not tied.
TEST(RomOutfallStore, TieSetChangeConservesVolume) {
    const int n = 3, nu = 4;                       // nodes 0..2, store slot 3
    const double dt = 20.0;
    const std::vector<double> S = {50.0, 40.0, 30.0, 700.0};
    const std::vector<FlowEdge> e = {conduit(0, 1, 0.4, 0.5, -0.3), conduit(1, -1, 0.5, 0.7, -0.4), conduit(2, 1, 0.2, 0.6, -0.2)};
    ManningPlane mp;
    mp.n = nu; mp.psi = {0.0, 0.0, 0.8, 0.3}; mp.S_prev = S;     // water in the manhole and in the store
    const double sources = 0.5 + 0.0;              // only conduit 1 ends at the outfall (q enters b at its upstream node)
    for (int step = 0; step < 45; ++step) {
        const bool tied = step >= 10 && step < 30;     // joins at 10, leaves at 30
        const std::vector<StoreTie> ties = tied ? std::vector<StoreTie>{{2, 0, 3.0}} : std::vector<StoreTie>{};
        std::vector<FlowEdge> em = remapEdgesToStores(e, n, {-1, -1, -1}, {}, ties);
        const std::vector<double> old = mp.psi;
        ASSERT_TRUE(mp.step(nu, em, S.data(), dt, nullptr)) << step;
        double dV = 0.0;
        for (int k = 0; k < nu; ++k) {
            ASSERT_TRUE(std::isfinite(mp.psi[static_cast<std::size_t>(k)])) << step;
            dV += S[static_cast<std::size_t>(k)] * (mp.psi[static_cast<std::size_t>(k)] - old[static_cast<std::size_t>(k)]);
        }
        const double leaving = em[1].ju * mp.psi[1];
        EXPECT_NEAR(dV / dt, sources - leaving, 1.0e-10 * (1.0 + std::fabs(sources))) << "step " << step;
        // operator: off-diagonals <= 0, column sums >= 0 (an M-matrix, so every pivot is positive)
        std::vector<std::vector<double>> L(nu, std::vector<double>(nu, 0.0));
        for (const auto& ed : em) {
            L[ed.up][ed.up] += ed.ju;
            if (ed.dn >= 0) { L[ed.dn][ed.up] -= ed.ju; L[ed.dn][ed.dn] -= ed.jd; L[ed.up][ed.dn] += ed.jd; }
        }
        for (int c = 0; c < nu; ++c) {
            double cs = 0.0;
            for (int r = 0; r < nu; ++r) { cs += L[r][c]; if (r != c) EXPECT_LE(L[r][c], 1.0e-14); }
            EXPECT_GE(cs, -1.0e-12) << "column " << c << " step " << step;
            EXPECT_GE(L[c][c], 0.0) << "diagonal " << c << " step " << step;
        }
        if (!tied) EXPECT_NEAR(mp.psi[3], old[3], 1.0e-12) << "an untied store holds its head, step " << step;
    }
}

// Dry outfall rule: an outfall whose own seed cells are all no deeper than the pond depth has no store.
TEST(RomOutfallStore, DrySeedCellsGiveNoStore) {
    Grid g;
    g.wet(3, 3, 0.2);                                   // water elsewhere, not touching the seed
    g.wet(2, 2, 0.005);                                 // under pond_depth (1 cm): still dry for this rule
    g.wet(2, 3, 0.005);
    const StoreParams prm;
    const auto s = buildOutfallStores(g.mesh(), prm, {{g.id(2, 2), g.id(2, 3)}});
    EXPECT_EQ(s.n_stores, 0);
    ASSERT_EQ(s.store_of_outfall.size(), 1u);
    EXPECT_EQ(s.store_of_outfall[0], -1);
    EXPECT_TRUE(s.fp_cells.empty());
    EXPECT_TRUE(s.shore_cells.empty());
    EXPECT_EQ(manholeStore(s, g.mesh(), prm, {g.id(2, 2)}), -1);   // wet by the marcher's test, on no store
    EXPECT_EQ(manholeStore(s, g.mesh(), prm, {g.id(3, 3)}), -1);
}

TEST(RomOutfallStore, OneWetSeedCellKeepsTheStore) {
    Grid g;
    g.wet(2, 3, 0.02);                                  // deeper than 1 cm
    const auto s = buildOutfallStores(g.mesh(), StoreParams{}, {{g.id(2, 2), g.id(2, 3)}});
    ASSERT_EQ(s.n_stores, 1);
    EXPECT_EQ(s.store_of_outfall[0], 0);
    EXPECT_EQ(s.cells_per_store[0], 2);                 // the dry seed cell is kept with the wet one
}

TEST(RomOutfallStore, WetAndDryOutfallGiveOneStore) {
    Grid g;
    g.wet(0, 0, 0.3);
    const StoreParams prm;
    const auto s = buildOutfallStores(g.mesh(), prm, {{g.id(4, 4)}, {g.id(0, 0)}});
    EXPECT_EQ(s.n_stores, 1);
    EXPECT_EQ(s.store_of_outfall[0], -1);               // the dry one
    EXPECT_EQ(s.store_of_outfall[1], 0);
    EXPECT_EQ(s.fp[static_cast<std::size_t>(g.id(4, 4))], -1);
}

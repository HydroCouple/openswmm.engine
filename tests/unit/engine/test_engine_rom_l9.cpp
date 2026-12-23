/**
 * @file test_engine_rom_l9.cpp
 * @brief L-9 (docs/uncertainty/notes/L8L9_JOINT_SPEC.md section 9) engine tests.
 *
 * T23  the sidecar never touches the deterministic run (1D chain, coupled outfall basin);
 * T25  omega_2d is recorded: ramp_2d when the 2D stage raised the outfall, else 0;
 * T26  a pipe into a 2D basin: store level negative for x > 0, upstream band non-zero,
 *      zero perturbation exact;
 * T27  a rain-only model never builds a Manning system;
 * T37  (commit 6, hook-free) the rain planes carry no store slot: state and edges live on the active nodes;
 * T38  a tied manhole carries no rain deviation while its Manning Psi is non-zero;
 * T43  (commit 4c) Example 8: the outlet chord fires and the deterministic run is untouched.
 *
 * Needs the 2D module. Inputs and outputs are written to ./rom_l9_out/ (working dir is
 * tests/unit/engine/data) for review.
 */
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_nodes.h>

#include "core/SWMMEngine.hpp"

namespace fs = std::filesystem;

namespace {

constexpr int kN = 4;
constexpr double kExtent = 12.0;

/// Pipe J1 -> C1 -> O1 with the outfall coupled to the corner vertex of a basin whose bed
/// RISES away from that corner (a sink), filled by rain on the mesh and by the pipe's own
/// discharge. `wet` = false removes the rain and the inflow: the mesh stays dry.
std::string coupled_model(bool wet, const std::string& uncertainty, const char* opt2d = "", double carve = 0.0) {
    std::string s =
        "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2026\nSTART_TIME 00:00:00\n"
        "END_DATE 01/01/2026\nEND_TIME 00:30:00\nREPORT_STEP 00:01:00\nROUTING_STEP 6\nALLOW_PONDING NO\n\n"
        "[JUNCTIONS]\nJ1 0.6 2.0 0 0 0\nJ2 0.4 2.0 0 0 0\nJ3 0.2 2.0 0 0 0\nJ4 0.0 2.0 0 0 0\n\n"
        "[OUTFALLS]\nO1 -0.2 FREE NO\n\n"
        "[CONDUITS]\nC1 J1 J2 30.0 0.013 0 0 0\nC2 J2 J3 30.0 0.013 0 0 0\nC3 J3 J4 30.0 0.013 0 0 0\nC4 J4 O1 30.0 0.013 0 0 0\n\n"
        "[XSECTIONS]\nC1 CIRCULAR 0.4 0 0 0 1\nC2 CIRCULAR 0.4 0 0 0 1\nC3 CIRCULAR 0.4 0 0 0 1\nC4 CIRCULAR 0.4 0 0 0 1\n\n"
        "[INFLOWS]\nJ1 FLOW TS_IN FLOW 1.0 1.0\n\n"
        "[RAINGAGES]\nRG1 INTENSITY 0:01 1.0 TIMESERIES TS1\n\n"
        "[TIMESERIES]\n";
    s += wet ? "TS1 0:00 80.0\nTS1 0:20 80.0\nTS1 0:21 0.0\nTS1 1:00 0.0\n"
               "TS_IN 0:00 0.12\nTS_IN 0:25 0.12\nTS_IN 0:26 0.0\nTS_IN 1:00 0.0\n"
             : "TS1 0:00 0.0\nTS1 1:00 0.0\nTS_IN 0:00 0.0\nTS_IN 1:00 0.0\n";
    s += "\n[2D_OPTIONS]\nMAX_TIMESTEP 4\nDRY_DEPTH 0.002\nCOUPLING_CD 0.7\nREPORT_2D NO\n";
    s += opt2d;
    s += "\n[2D_VERTICES]\n";
    char buf[128];
    const double d = kExtent / kN;
    for (int i = 0; i <= kN; ++i)
        for (int j = 0; j <= kN; ++j) {
            std::snprintf(buf, sizeof buf, "%8.3f %8.3f %8.4f\n", j * d, i * d, 0.5 + 0.03 * (i + j) - ((i + j) == 0 ? carve : 0.0));
            s += buf;
        }
    s += "\n[2D_TRIANGLES]\n";
    for (int i = 0; i < kN; ++i)
        for (int j = 0; j < kN; ++j) {
            const int v00 = i * (kN + 1) + j, v01 = v00 + 1, v10 = (i + 1) * (kN + 1) + j, v11 = v10 + 1;
            std::snprintf(buf, sizeof buf, "%d %d %d 0.03\n", v00, v01, v11); s += buf;
            std::snprintf(buf, sizeof buf, "%d %d %d 0.03\n", v00, v11, v10); s += buf;
        }
    s += "\n[2D_VERTEX_NODE_MAP]\n0 O1 0.7 1.0\n";
    s += uncertainty;
    return s;
}

struct L9Run {
    bool ok = false;
    std::vector<double> head, flow;     // J1 head, C1 flow per step
    std::vector<double> omega, ramp;    // O1 side-table per step
    std::vector<double> q95, q05;       // J1 band at the end
    double store_psi = 0.0;             // largest-magnitude store level (unit coefficient)
    int slots = 0, builds = 0, n_stores = 0;
    bool rom = false;
    double psi_j1 = 0.0;
};

L9Run runL9(const fs::path& dir, const std::string& tag, bool wet, const std::string& unc) {
    L9Run r;
    const fs::path inp = dir / (tag + ".inp"), rpt = dir / (tag + ".rpt"), out = dir / (tag + ".out");
    { std::ofstream f(inp); f << coupled_model(wet, unc); }
    SWMM_Engine eng = swmm_engine_create();
    if (swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(), nullptr) != SWMM_OK ||
        swmm_engine_initialize(eng) != SWMM_OK || swmm_engine_start(eng, 1) != SWMM_OK) {
        swmm_engine_destroy(eng);
        return r;
    }
    auto* impl = static_cast<openswmm::SWMMEngine*>(eng);
    const int j1 = swmm_node_index(eng, "J1");
    const int o1 = swmm_node_index(eng, "O1");
    double el = 0.0;
    while (swmm_engine_step(eng, &el) == SWMM_OK && el > 0.0) {
        double h = 0.0;
        swmm_node_get_head(eng, j1, &h);
        r.head.push_back(h);
        r.flow.push_back(impl->context().links.flow[0]);
        const int orow = impl->context().node_subtypes.outfall_row(o1);
        r.omega.push_back(orow >= 0 && static_cast<std::size_t>(orow) < impl->context().node_subtypes.outfalls.omega_2d.size()
                              ? impl->context().node_subtypes.outfalls.omega_2d[static_cast<std::size_t>(orow)] : -1.0);
        r.ramp.push_back(orow >= 0 ? impl->context().node_subtypes.outfalls.ramp_2d[static_cast<std::size_t>(orow)] : -1.0);
        const auto& pl = impl->rom1dManningPlaneState();
        const int na = static_cast<int>(impl->rom1dManningPsi().size());
        for (std::size_t k = static_cast<std::size_t>(na); k < pl.size(); ++k)
            if (std::fabs(pl[k]) > std::fabs(r.store_psi)) r.store_psi = pl[k];
        if (!impl->rom1dManningPsi().empty()) r.psi_j1 = impl->rom1dManningPsi()[0];
    }
    swmm_engine_end(eng);
    r.rom = impl->rom1d() != nullptr;
    if (impl->rom1d()) { r.q05 = impl->rom1d()->q05; r.q95 = impl->rom1d()->q95; }
    r.slots = impl->rom1dStoreSlots();
    r.builds = impl->rom1dManningBuilds();
    r.n_stores = impl->rom1dStores().n_stores;
    swmm_engine_report(eng);
    swmm_engine_close(eng);
    swmm_engine_destroy(eng);
    r.ok = true;
    return r;
}

const char* kUnc = "\n[UNCERTAINTY]\n1D MANNINGS_N 0.20\n";

}  // namespace

// T23: the sidecar (plane, store, ties) never changes a deterministic number.
TEST(RomL9Engine, SidecarLeavesTheDeterministicRunBitIdentical) {
    const fs::path dir = fs::current_path() / "rom_l9_out";
    fs::create_directories(dir);
    const L9Run off = runL9(dir, "t23_off", true, "");
    const L9Run on = runL9(dir, "t23_on", true, kUnc);
    ASSERT_TRUE(off.ok);
    ASSERT_TRUE(on.ok);
    ASSERT_TRUE(on.rom) << "the ROM never built: the comparison would be vacuous";
    ASSERT_GT(off.head.size(), 20u);
    ASSERT_EQ(off.head.size(), on.head.size());
    for (std::size_t i = 0; i < off.head.size(); ++i) {
        ASSERT_EQ(off.head[i], on.head[i]) << "J1 head at step " << i;
        ASSERT_EQ(off.flow[i], on.flow[i]) << "C1 flow at step " << i;
    }
}

// T25: omega is ramp_2d where the 2D stage raised the outfall, 0 otherwise and on a dry mesh.
TEST(RomL9Engine, OmegaIsRecordedWhereTheOverrideRaisedTheStage) {
    const fs::path dir = fs::current_path() / "rom_l9_out";
    fs::create_directories(dir);
    const L9Run wet = runL9(dir, "t25_wet", true, "");
    const L9Run dry = runL9(dir, "t25_dry", false, "");
    ASSERT_TRUE(wet.ok);
    ASSERT_TRUE(dry.ok);
    bool raised = false;
    for (std::size_t i = 0; i < wet.omega.size(); ++i) {
        ASSERT_GE(wet.omega[i], 0.0) << "omega_2d missing at step " << i;
        ASSERT_TRUE(wet.omega[i] == 0.0 || wet.omega[i] == wet.ramp[i]) << "step " << i;
        raised = raised || wet.omega[i] > 0.0;
    }
    EXPECT_TRUE(raised) << "the basin never drowned the outfall: the fixture does not test omega";
    for (double w : dry.omega) EXPECT_EQ(w, 0.0);
}

// T26: pipe into a basin. x > 0 brings less volume than the main run's balance leaves: the store
// level is negative, the drowned upstream node carries a band, zero perturbation is exact.
TEST(RomL9Engine, CoupledBasinStoreAndBand) {
    const fs::path dir = fs::current_path() / "rom_l9_out";
    fs::create_directories(dir);
    const L9Run on = runL9(dir, "t26_on", true, kUnc);
    const L9Run zero = runL9(dir, "t26_zero", true, "\n[UNCERTAINTY]\n1D MANNINGS_N 0.00\n1D INFLOW 0.30 LOGNORMAL FORCING_VECTOR\n");
    ASSERT_TRUE(on.ok);
    ASSERT_TRUE(zero.ok);
    ASSERT_TRUE(on.rom);
    EXPECT_GT(on.slots, 0) << "no store slot for the coupled outfall";
    EXPECT_GT(on.builds, 0) << "the Manning plane was never built";
    EXPECT_LT(on.store_psi, 0.0) << "the store level must be negative for x > 0 (b_p = -q)";
    ASSERT_FALSE(on.q95.empty());
    EXPECT_GT(on.q95[0] - on.q05[0], 0.0) << "no band at the upstream node";
    // Zero perturbation: no Manning system, Manning deviation exactly zero.
    EXPECT_EQ(zero.builds, 0);
    EXPECT_EQ(zero.psi_j1, 0.0);
}

// T27: a rain-only (no Manning) model never builds the Manning plane.
TEST(RomL9Engine, RainOnlyModelBuildsNoManningSystem) {
    const fs::path dir = fs::current_path() / "rom_l9_out";
    fs::create_directories(dir);
    const L9Run r = runL9(dir, "t27", true, "\n[UNCERTAINTY]\n1D MANNINGS_N 0.00\n1D INFLOW 0.30 LOGNORMAL FORCING_VECTOR\n");
    ASSERT_TRUE(r.ok);
    ASSERT_TRUE(r.rom);
    EXPECT_EQ(r.builds, 0);
}

// T16b: under CELL_CLOSURE VFR a carved cell's dV/d(eta) is the closure's derivative: zero below
// its lowest vertex, rising inside its relief, the plain area above it. Integrated over the whole
// range it must equal the cell's volume change, A * (eta1 - zbar) (mean depth of a fully wet cell).
TEST(RomL9Engine, VfrCellAreaIsTheClosureDerivative) {
    const fs::path dir = fs::current_path() / "rom_l9_out";
    fs::create_directories(dir);
    const fs::path inp = dir / "t16b.inp", rpt = dir / "t16b.rpt", out = dir / "t16b.out";
    { std::ofstream f(inp); f << coupled_model(false, "", "CELL_CLOSURE VFR\n", 1.0); }
    SWMM_Engine eng = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(), nullptr), SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(eng), SWMM_OK);
    auto* impl = static_cast<openswmm::SWMMEngine*>(eng);
    auto& router = impl->surfaceRouter2D();
    ASSERT_EQ(router.options().cell_closure, openswmm::twoD::CellClosure2D::VFR);
    const int c = 0;   // triangle (v00, v01, v11): contains the carved vertex
    const auto& mesh = router.mesh();
    const double area = mesh.tri_area[static_cast<std::size_t>(c)];
    const double z1 = mesh.vz[mesh.cell_vertex(c, 0)], z2 = mesh.vz[mesh.cell_vertex(c, 1)], z3 = mesh.vz[mesh.cell_vertex(c, 2)];
    const double zlo = std::min({z1, z2, z3}), zhi = std::max({z1, z2, z3}), zbar = (z1 + z2 + z3) / 3.0;
    ASSERT_GT(zhi - zlo, 0.9) << "the cell is not carved";
    auto dv = [&](double eta) {
        router.state().head[static_cast<std::size_t>(c)] = eta;
        return router.romCellDvolDeta(c);
    };
    EXPECT_EQ(dv(zlo - 0.05), 0.0) << "below the lowest vertex the cell holds no water";
    EXPECT_NEAR(dv(zhi + 0.5), area, 1.0e-6 * area) << "above the relief the factor is the plain area";
    const double mid = dv(0.5 * (zlo + zhi));
    EXPECT_GT(mid, 0.0);
    EXPECT_LT(mid, area) << "inside the relief the wet area is a fraction of the cell";
    const double eta1 = zhi + 0.5;
    double integral = 0.0;
    const int K = 20000;
    const double a = zlo - 0.05, db = (eta1 - a) / K;
    for (int k = 0; k < K; ++k) integral += 0.5 * (dv(a + k * db) + dv(a + (k + 1) * db)) * db;
    EXPECT_NEAR(integral, area * (eta1 - zbar), 2.0e-3 * area * (eta1 - zbar));
    swmm_engine_end(eng);
    swmm_engine_close(eng);
    swmm_engine_destroy(eng);
}

// ---- commit 4c (spec Revision 2026-12-09) ------------------------------------------------------

namespace {

struct RainRun {
    bool ok = false;
    std::vector<std::vector<double>> rain;      // rom1dAdditiveState() per step
    std::vector<std::vector<double>> man_psi;   // rom1dManningPsi() per step
    std::vector<std::vector<int>> ties;         // tied active nodes per step
    std::vector<std::vector<char>> pinned;      // rom1dRainPinned() per step
    int slots = 0;
    // T37 (hook-free): structure of the rain planes against the store-augmented Manning system.
    int steps_with_planes = 0;
    bool rain_edges_unmapped = true;    // every unmapped rain edge joins two ACTIVE nodes (index < na)
    bool rain_state_na_rows = true;     // rain state handed out = planes x na (slot rows cut off)
    bool rain_x_has_slot_edge = false;  // the rain planes' store-system edges DO reach a store slot
    bool rain_x_ever_nonempty = false;  // the rain planes ran on the store system at some step
    bool manning_has_slot_edge = false; // the Manning edges DO reach a store slot (vacuity guard)
};

/// Same coupled model with an extra manhole J4 coupled at vertex 1 (it can stand in the pond) and a
/// FORCING_VECTOR plane on the J1 inflow. 
RainRun runRain(const fs::path& dir, const std::string& tag, bool /*store*/, bool tie_manhole, double carve, bool wet = true) {
    RainRun r;
    const fs::path inp = dir / (tag + ".inp"), rpt = dir / (tag + ".rpt"), out = dir / (tag + ".out");
    std::string unc = std::string(tie_manhole ? "1 J4 0.7 1.0\n" : "") +
                      "\n[UNCERTAINTY]\n1D MANNINGS_N 0.20\n1D INFLOW 0.30 LOGNORMAL FORCING_VECTOR\n";
    std::string model = coupled_model(wet, unc, "", carve);
    if (tie_manhole) {   // a shallow J4 spills onto the basin at vertex 1 while the pipe runs
        const std::string j4 = "J4 0.0 2.0 0 0 0";
        model.replace(model.find(j4), j4.size(), "J4 0.0 0.15 0 0 0");
    }
    { std::ofstream f(inp); f << model; }
    SWMM_Engine eng = swmm_engine_create();
    const bool opened = swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(), nullptr) == SWMM_OK &&
                        swmm_engine_initialize(eng) == SWMM_OK && swmm_engine_start(eng, 1) == SWMM_OK;
    if (!opened) { swmm_engine_destroy(eng); return r; }
    auto* impl = static_cast<openswmm::SWMMEngine*>(eng);
    double el = 0.0;
    while (swmm_engine_step(eng, &el) == SWMM_OK && el > 0.0) {
        r.rain.push_back(impl->rom1dAdditiveState());
        r.man_psi.push_back(impl->rom1dManningPsi());
        std::vector<int> t;
        for (const auto& tie : impl->rom1dStoreTies()) t.push_back(tie.node);
        r.ties.push_back(std::move(t));
        r.pinned.push_back(impl->rom1dRainPinned());
        r.slots = std::max(r.slots, impl->rom1dStoreSlots());
        const std::size_t na = impl->rom1dManningPsi().size();
        if (na > 0) {
            const int np = impl->rom1dAdditivePlanes();
            if (np > 0) {
                ++r.steps_with_planes;
                if (impl->rom1dAdditiveState().size() != static_cast<std::size_t>(np) * na) r.rain_state_na_rows = false;
                for (const auto* lst : {&impl->rom1dAdditiveEdges(), &impl->rom1dAdditiveEdgesNeg()})
                    for (const auto& e : *lst)
                        if (e.up >= static_cast<int>(na) || e.dn >= static_cast<int>(na))
                            r.rain_edges_unmapped = false;
            }
            for (const auto& e : impl->rom1dManningEdges())
                if (e.up >= static_cast<int>(na) || e.dn >= static_cast<int>(na))
                    r.manning_has_slot_edge = true;
            if (!impl->rom1dRainEdgesOnStores().empty()) r.rain_x_ever_nonempty = true;
            for (const auto& e : impl->rom1dRainEdgesOnStores())
                if (e.up >= static_cast<int>(na) || e.dn >= static_cast<int>(na))
                    r.rain_x_has_slot_edge = true;
        }
    }
    swmm_engine_end(eng);
    swmm_engine_report(eng);
    swmm_engine_close(eng);
    swmm_engine_destroy(eng);
    r.ok = true;
    return r;
}

}  // namespace

// T37: the rain planes run on the same store system as the Manning plane (owner decision 2026-12-17,
// reverses D9). With a store slot present the rain planes' edge lists reach the slot, while the state
// handed out is still planes x na and the unmapped lists stay on the active nodes. A network without a
// store slot (dry mesh, no pond) runs the rain planes on their own lists: nothing on the store system.
TEST(RomL9Engine, RainPlanesCarryTheStoreSlot) {
    const fs::path dir = fs::current_path() / "rom_l9_out";
    fs::create_directories(dir);
    const RainRun on = runRain(dir, "t37", true, true, 0.0);
    ASSERT_TRUE(on.ok);
    ASSERT_GT(on.slots, 0) << "no store slot: the check would be vacuous";
    ASSERT_GT(on.steps_with_planes, 0) << "no rain plane ever ran";
    EXPECT_TRUE(on.manning_has_slot_edge) << "the Manning plane never used a slot edge: the fixture does not test the store";
    EXPECT_TRUE(on.rain_x_has_slot_edge) << "no rain edge reaches the store slot";
    EXPECT_TRUE(on.rain_state_na_rows) << "rain-plane state handed out has slot rows";
    EXPECT_TRUE(on.rain_edges_unmapped) << "an unmapped rain edge reaches a store slot";

    // The pipe alone, no 2D mesh: no store slot, the rain planes keep their own lists.
    const fs::path inp = dir / "t37_1d.inp", rpt = dir / "t37_1d.rpt", out = dir / "t37_1d.out";
    {
        std::ofstream f(inp);
        f << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2026\nSTART_TIME 00:00:00\n"
             "END_DATE 01/01/2026\nEND_TIME 00:30:00\nREPORT_STEP 00:01:00\nROUTING_STEP 6\n\n"
             "[JUNCTIONS]\nJ1 0.6 2.0 0 0 0\nJ2 0.4 2.0 0 0 0\n\n[OUTFALLS]\nO1 0.2 FREE NO\n\n"
             "[CONDUITS]\nC1 J1 J2 30.0 0.013 0 0 0\nC2 J2 O1 30.0 0.013 0 0 0\n\n"
             "[XSECTIONS]\nC1 CIRCULAR 0.4 0 0 0 1\nC2 CIRCULAR 0.4 0 0 0 1\n\n"
             "[INFLOWS]\nJ1 FLOW TS_IN FLOW 1.0 1.0\n\n[TIMESERIES]\nTS_IN 0:00 0.12\nTS_IN 1:00 0.12\n\n"
             "[UNCERTAINTY]\n1D MANNINGS_N 0.20\n1D INFLOW 0.30 LOGNORMAL FORCING_VECTOR\n";
    }
    SWMM_Engine eng = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(), nullptr), SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(eng), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(eng, 1), SWMM_OK);
    auto* impl = static_cast<openswmm::SWMMEngine*>(eng);
    double el = 0.0;
    bool used_store_system = false;
    while (swmm_engine_step(eng, &el) == SWMM_OK && el > 0.0) {
        if (!impl->rom1dRainEdgesOnStores().empty() || impl->rom1dStoreSlots() != 0) used_store_system = true;
    }
    swmm_engine_end(eng);
    swmm_engine_close(eng);
    swmm_engine_destroy(eng);
    EXPECT_FALSE(used_store_system) << "rain planes used the store system without a slot";
}

// T38: a manhole tied to the store is unpinned for BOTH planes now: where the main run spills at it
// (the rain planes' own pinned set says pinned), the rain deviation is no longer held at 0.
TEST(RomL9Engine, TiedManholeCarriesRainDeviationOnTheStoreSystem) {
    const fs::path dir = fs::current_path() / "rom_l9_out";
    fs::create_directories(dir);
    const RainRun on = runRain(dir, "t38", true, true, 0.0);
    ASSERT_TRUE(on.ok);
    int checked = 0, nonzero = 0;
    for (std::size_t i = 0; i < on.rain.size(); ++i) {
        const std::size_t na = on.man_psi[i].size();
        if (na == 0 || on.rain[i].size() < na) continue;
        for (int a : on.ties[i]) {
            const auto ua = static_cast<std::size_t>(a);
            if (ua >= on.pinned[i].size() || !on.pinned[i][ua]) continue;   // not spilling: no pin to keep
            ++checked;
            for (std::size_t p = 0; p * na < on.rain[i].size(); ++p)
                if (on.rain[i][p * na + ua] != 0.0) ++nonzero;
        }
    }
    EXPECT_GT(checked, 0) << "no spilling tied manhole: the fixture does not test the tie";
    EXPECT_GT(nonzero, 0) << "the tied, spilling manhole still has zero rain deviation (rain planes pinned it)";
}

// T43: Example 8 (pump, orifices, weirs, outlets): the chord fires (a dry outlet pipe of a node that
// receives structure inflow becomes a one-way edge) and the deterministic run is bit-identical with
// and without the sidecar.
TEST(RomL9Engine, Example8ChordFiresAndLeavesTheDeterministicRunAlone) {
    const std::string base = [] {
        std::ifstream f(std::string(OPENSWMM_L9_EX8_INP));
        return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    }();
    ASSERT_FALSE(base.empty()) << "Example8.inp not found: " << OPENSWMM_L9_EX8_INP;
    const fs::path dir = fs::current_path() / "rom_l9_out";
    fs::create_directories(dir);
    struct Out { bool ok = false; std::vector<double> head, flow; bool chord_edge = false; bool rom = false; };
    auto run = [&](const std::string& tag, bool rom) {
        Out o;
        const fs::path inp = dir / (tag + ".inp"), rpt = dir / (tag + ".rpt"), out = dir / (tag + ".out");
        { std::ofstream f(inp); f << base; if (rom) f << "\n[UNCERTAINTY]\n1D MANNINGS_N 0.20\n"; }
        SWMM_Engine eng = swmm_engine_create();
        if (swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(), nullptr) != SWMM_OK ||
            swmm_engine_initialize(eng) != SWMM_OK || swmm_engine_start(eng, 1) != SWMM_OK) {
            swmm_engine_destroy(eng);
            return o;
        }
        auto* impl = static_cast<openswmm::SWMMEngine*>(eng);
        double el = 0.0;
        while (swmm_engine_step(eng, &el) == SWMM_OK && el > 0.0) {
            const auto& c = impl->context();
            o.head.insert(o.head.end(), c.nodes.head.begin(), c.nodes.head.end());
            o.flow.insert(o.flow.end(), c.links.flow.begin(), c.links.flow.end());
            for (const auto& e : impl->rom1dManningEdges())
                if (!e.conduit && e.link >= 0 && c.links.type[static_cast<std::size_t>(e.link)] == openswmm::LinkType::CONDUIT)
                    o.chord_edge = true;
        }
        o.rom = impl->rom1d() != nullptr;
        swmm_engine_end(eng);
        swmm_engine_report(eng);
        swmm_engine_close(eng);
        swmm_engine_destroy(eng);
        o.ok = true;
        return o;
    };
    const Out off = run("t43_off", false);
    const Out on = run("t43_on", true);
    ASSERT_TRUE(off.ok);
    ASSERT_TRUE(on.ok);
    ASSERT_TRUE(on.rom) << "the ROM never built: the comparison would be vacuous";
    EXPECT_TRUE(on.chord_edge) << "no dry-outlet chord edge on Example 8";
    ASSERT_EQ(off.head.size(), on.head.size());
    ASSERT_EQ(off.flow.size(), on.flow.size());
    for (std::size_t i = 0; i < off.head.size(); ++i) ASSERT_EQ(off.head[i], on.head[i]) << "node head sample " << i;
    for (std::size_t i = 0; i < off.flow.size(); ++i) ASSERT_EQ(off.flow[i], on.flow[i]) << "link flow sample " << i;
}

// ---------------------------------------------------------------------------------------------
// PD-1 law 1: a structure DROWNED in the main run (both heads above its crest) gets a two-way rain
// line (a = dQ/dH_up >= 0, b = dQ/dH_dn <= 0); free structures and head-rated outlets keep the one-sided line.
// ---------------------------------------------------------------------------------------------
namespace {

struct DrownRun {
    bool ok = false;
    bool seen = false;          ///< the structure edge appeared in the rain list
    bool two_way = false;       ///< ... with jd < 0 at some step
    double a_max = 0.0, b_min = 0.0, ratio_dev = 0.0;   ///< largest a, most negative b, worst |a+b| / a on drowned steps
    double ep_d = -1.0;         ///< last forward line weight of a free structure
    double up_dev = 0.0;        ///< max |rain deviation| at the node upstream of the structure
    bool reverse_term = false;  ///< the rain list's reverse (dn -> up) term was non-negative on every step
    double dn_dev = 0.0;        ///< max |rain deviation| at the node downstream of the structure
    std::vector<double> head, flow;  ///< every node head and link flow after every step
};

// J0 -C0-> J1 =structure=> J2 -C1-> J3 -C2-> O1; the stage at O1 decides whether the structure is drowned.
DrownRun runDrown(const fs::path& dir, const std::string& tag, const std::string& structure_kind, bool drowned, bool rom = true) {
    DrownRun r;
    const fs::path inp = dir / (tag + ".inp"), rpt = dir / (tag + ".rpt"), out = dir / (tag + ".out");
    {
        std::ofstream f(inp);
        f << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2026\nSTART_TIME 00:00:00\n"
             "END_DATE 01/01/2026\nEND_TIME 00:40:00\nREPORT_STEP 00:01:00\nROUTING_STEP 5\n\n"
             "[JUNCTIONS]\nJ0 1.0 3.0 0 0 0\nJ1 0.8 3.0 0 0 0\nJ2 0.7 3.0 0 0 0\nJ3 "
          << (drowned ? "0.6" : "-1.0") << " 3.0 0 0 0\n\n[OUTFALLS]\n";
        if (drowned) f << "O1 0.5 FIXED 2.0 NO\n\n"; else f << "O1 -2.5 FREE NO\n\n";
        f << "[CONDUITS]\nC0 J0 J1 30.0 0.013 0 0 0\nC1 J2 J3 30.0 0.013 0 0 0\nC2 J3 O1 30.0 0.013 0 0 0\n\n";
        if (structure_kind == "WEIR")
            f << "[WEIRS]\nS1 J1 J2 TRANSVERSE 0.3 1.8 NO 0 0\n\n";
        else
            f << "[OUTLETS]\nS1 J1 J2 0.3 FUNCTIONAL/HEAD 0.5 1.0 NO\n\n";
        f << "[XSECTIONS]\nC0 CIRCULAR 0.5 0 0 0 1\nC1 CIRCULAR 0.5 0 0 0 1\nC2 CIRCULAR 0.5 0 0 0 1\n";
        if (structure_kind == "WEIR") f << "S1 RECT_OPEN 1.0 2.0 0 0\n";
        f << "\n[INFLOWS]\nJ0 FLOW TS_IN FLOW 1.0 1.0\nJ2 FLOW TS_IN FLOW 1.0 1.0\n\n"
             "[TIMESERIES]\nTS_IN 0:00 0.06\nTS_IN 2:00 0.06\n\n";
        if (rom) f << "[UNCERTAINTY]\n1D MANNINGS_N 0.20\n1D INFLOW 0.30 LOGNORMAL FORCING_VECTOR\n";
    }
    SWMM_Engine eng = swmm_engine_create();
    if (swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(), nullptr) != SWMM_OK ||
        swmm_engine_initialize(eng) != SWMM_OK || swmm_engine_start(eng, 1) != SWMM_OK) {
        swmm_engine_destroy(eng);
        return r;
    }
    auto* impl = static_cast<openswmm::SWMMEngine*>(eng);
    int sj = -1;
    for (int j = 0; j < impl->context().n_links(); ++j)
        if (impl->context().link_names.name_of(j) == "S1") sj = j;
    double el = 0.0;
    r.reverse_term = true;
    while (swmm_engine_step(eng, &el) == SWMM_OK && el > 0.0) {
        const auto& cx = impl->context();
        r.head.insert(r.head.end(), cx.nodes.head.begin(), cx.nodes.head.end());
        r.flow.insert(r.flow.end(), cx.links.flow.begin(), cx.links.flow.end());
        const auto& pos = impl->rom1dAdditiveEdges();
        const std::size_t na = impl->rom1dAdditiveState().size() / std::max(impl->rom1dAdditivePlanes(), 1);
        for (const auto& e : pos) {
            if (e.link != sj) continue;
            r.seen = true;
            if (e.jd < 0.0) {
                r.two_way = true;
                r.a_max = std::max(r.a_max, e.d);
                r.b_min = std::min(r.b_min, e.jd);
                if (e.d > 0.0) r.ratio_dev = std::max(r.ratio_dev, std::fabs(e.d + e.jd) / e.d);
            } else {
                r.ep_d = e.d;
            }
            if (na > 0 && e.up >= 0 && static_cast<std::size_t>(e.up) < na)
                for (int p = 0; p < impl->rom1dAdditivePlanes(); ++p)
                    r.up_dev = std::max(r.up_dev, std::fabs(impl->rom1dAdditiveState()[static_cast<std::size_t>(p) * na + static_cast<std::size_t>(e.up)]));
            if (na > 0 && e.dn >= 0 && static_cast<std::size_t>(e.dn) < na)
                for (int p = 0; p < impl->rom1dAdditivePlanes(); ++p)
                    r.dn_dev = std::max(r.dn_dev, std::fabs(impl->rom1dAdditiveState()[static_cast<std::size_t>(p) * na + static_cast<std::size_t>(e.dn)]));
        }
    }
    swmm_engine_end(eng);
    swmm_engine_report(eng);
    swmm_engine_close(eng);
    swmm_engine_destroy(eng);
    r.ok = true;
    return r;
}

}  // namespace

// Measured up_dev / dn_dev = 1.002 on this chain (max over steps and planes); half of it as the bound.
constexpr double RATIO_BOUND = 0.5;

// (a) A weir drowned in the main run: two-way line, a > 0, b < 0, and for a head-difference rating a ~ -b.
TEST(RomL9Engine, DrownedWeirGetsATwoWayRainLine) {
    const fs::path dir = fs::current_path() / "rom_l9_out";
    fs::create_directories(dir);
    const DrownRun r = runDrown(dir, "pd1_weir_drowned", "WEIR", true);
    ASSERT_TRUE(r.ok);
    ASSERT_TRUE(r.seen) << "the weir never reached the rain list";
    ASSERT_TRUE(r.two_way) << "a drowned weir kept the one-sided line";
    EXPECT_GT(r.a_max, 0.0);
    EXPECT_LT(r.b_min, 0.0);
    // Villemonte-free submergence of a flap-less weir: the rating moves with the head difference to
    // first order, so a common shift of both heads changes Q little: |a + b| << a.
    EXPECT_LT(r.ratio_dev, 0.5) << "a and b are not (nearly) opposite";
    // (d) the rain deviation reaches the node upstream of the drowned weir.
    EXPECT_GT(r.up_dev, 0.0);
    ASSERT_GT(r.dn_dev, 0.0);
    std::cout << "[measured] up_dev/dn_dev = " << r.up_dev / r.dn_dev << " (up " << r.up_dev
              << ", dn " << r.dn_dev << ")\n";
    EXPECT_GT(r.up_dev, RATIO_BOUND * r.dn_dev) << "upstream deviation too small next to downstream";
}

// The sidecar never touches the main run: with the drowned-weir block active (it perturbs and
// restores the node depth), every node head and link flow equals the run without the sidecar.
TEST(RomL9Engine, DrownedWeirLeavesTheDeterministicRunBitIdentical) {
    const fs::path dir = fs::current_path() / "rom_l9_out";
    fs::create_directories(dir);
    const DrownRun on = runDrown(dir, "pd1_weir_drowned_bit_on", "WEIR", true, true);
    const DrownRun off = runDrown(dir, "pd1_weir_drowned_bit_off", "WEIR", true, false);
    ASSERT_TRUE(on.ok);
    ASSERT_TRUE(off.ok);
    ASSERT_TRUE(on.two_way) << "the drowned block never ran: the comparison would be vacuous";
    ASSERT_FALSE(off.head.empty());
    ASSERT_EQ(on.head.size(), off.head.size());
    ASSERT_EQ(on.flow.size(), off.flow.size());
    for (std::size_t i = 0; i < off.head.size(); ++i) ASSERT_EQ(on.head[i], off.head[i]) << "head sample " << i;
    for (std::size_t i = 0; i < off.flow.size(); ++i) ASSERT_EQ(on.flow[i], off.flow[i]) << "flow sample " << i;
}

// (b) A free weir keeps the shipped one-sided line exactly: no downstream term.
TEST(RomL9Engine, FreeWeirKeepsTheOneSidedRainLine) {
    const fs::path dir = fs::current_path() / "rom_l9_out";
    fs::create_directories(dir);
    const DrownRun r = runDrown(dir, "pd1_weir_free", "WEIR", false);
    ASSERT_TRUE(r.ok);
    ASSERT_TRUE(r.seen) << "the free weir never reached the rain list";
    EXPECT_FALSE(r.two_way) << "a free weir got a downstream term";
    EXPECT_GT(r.ep_d, 0.0);
}

// (c) A head-rated outlet keeps the shipped line even when both heads are above its crest.
TEST(RomL9Engine, DrownedOutletKeepsTheShippedRainLine) {
    const fs::path dir = fs::current_path() / "rom_l9_out";
    fs::create_directories(dir);
    const DrownRun r = runDrown(dir, "pd1_outlet_drowned", "OUTLET", true);
    ASSERT_TRUE(r.ok);
    ASSERT_TRUE(r.seen) << "the outlet never reached the rain list";
    EXPECT_FALSE(r.two_way) << "an outlet got the drowned-structure line";
}

/**
 * @file test_polygon_section_growth.cpp
 * @brief Repeated run-time section changes reuse their slot instead of growing the pool.
 *
 * Every call to swmm_link_set_section_boundary (and every POLYGON assignment through
 * swmm_link_set_xsect on an opened model) compiles a 19 kB ChebSection. A sediment-tracking client
 * calls it thousands of times on the same link, so a call must overwrite the link's own section
 * when no other link shares it, append only when it is shared, and take an orphaned slot back
 * before growing the pool. Writes its decks under tests/output/polygon_section_growth.
 */

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_tables.h>

#include "core/SWMMEngine.hpp"
#include "core/SimulationContext.hpp"

namespace fs = std::filesystem;

namespace {

constexpr double kPi = 3.14159265358979323846;

fs::path outDir() {
    const fs::path dir = fs::path(OPENSWMM_FV_TEST_OUT_DIR) / "polygon_section_growth";
    fs::create_directories(dir);
    return dir;
}

/// Two conduits in series. With @p shared both are the POLYGON PCIRC, so the resolver gives them
/// ONE compiled section; otherwise C0 is PCIRC and C1 a plain 4 ft circle.
fs::path writeDeck(const std::string& name, bool shared, const char* routing = "DYNWAVE") {
    const fs::path path = outDir() / (name + ".inp");
    std::ofstream os(path);
    os.precision(17);
    const double b = std::tan(kPi / 8.0);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         " << routing
       << "\nSTART_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             01:00:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         5\nALLOW_PONDING        NO\n\n"
          "[JUNCTIONS]\nJ0  40.0  12.0  0  0  0\nJ1  39.6  12.0  0  0  0\n\n"
          "[OUTFALLS]\nO1  39.2  FREE  NO\n\n"
          "[CONDUITS]\n"
          "C0  J0  J1  200.0  0.013  0  0  0\n"
          "C1  J1  O1  200.0  0.013  0  0  0\n\n"
          "[XSECTIONS]\nC0  POLYGON   1.0  0  0  0  1  PCIRC\n";
    os << (shared ? "C1  POLYGON   1.0  0  0  0  1  PCIRC\n\n"
                  : "C1  CIRCULAR  4.0  0  0  0  1\n\n");
    os << "[CURVES]\nPCIRC  XPOLYGON  2  0  " << b << "\nPCIRC  0  2  " << b << "\nPCIRC  -2  0  "
       << b << "\nPCIRC  0  -2  " << b
       << "\n\n"
          "[INFLOWS]\nJ0  FLOW  \"\"  FLOW  1.0  1.0  5.0\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    return path;
}

SWMM_Engine openDeck(const fs::path& inp, const std::string& tag) {
    SWMM_Engine e = swmm_engine_create();
    if (!e)
        return nullptr;
    const fs::path dir = outDir();
    if (swmm_engine_open(e, inp.string().c_str(), (dir / (tag + ".rpt")).string().c_str(),
                         (dir / (tag + ".out")).string().c_str(), nullptr) != SWMM_OK) {
        swmm_engine_destroy(e);
        return nullptr;
    }
    return e;
}

void closeDeck(SWMM_Engine e) {
    if (!e)
        return;
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

const openswmm::SimulationContext& contextOf(SWMM_Engine e) {
    return static_cast<const openswmm::SWMMEngine*>(e)->context();
}

std::size_t sections(SWMM_Engine e) {
    return contextOf(e).cheb_sections.size();
}

/// A closed box of the given half width, 4 ft tall, as a CONSERVE_DEPTH boundary call on @p link.
int setBox(SWMM_Engine e, int link, double half, double* displaced = nullptr) {
    const double x[4] = {-half, half, half, -half};
    const double y[4] = {0.0, 0.0, 4.0, 4.0};
    double unused = 0.0;
    return swmm_link_set_section_boundary(e, link, x, y, nullptr, 4, 0, 0 /*CONSERVE_DEPTH*/,
                                          displaced ? displaced : &unused);
}

double fullArea(SWMM_Engine e, int link) {
    int shape = 0;
    double g1 = 0, g2 = 0, g3 = 0, g4 = 0;
    (void)swmm_link_get_xsect(e, link, &shape, &g1, &g2, &g3, &g4);
    const auto& ctx = contextOf(e);
    return ctx.links.xsect_a_full[static_cast<std::size_t>(link)];
}

} // namespace

TEST(PolygonSectionGrowth, TenThousandChangesOnOneLinkKeepThePoolConstant) {
    SWMM_Engine e = openDeck(writeDeck("growth_plain", false), "growth_plain");
    ASSERT_NE(e, nullptr);
    const std::size_t before = sections(e);
    ASSERT_GE(before, 1u);

    // The first call may take a slot of its own; every later one must reuse it.
    ASSERT_EQ(setBox(e, 0, 1.0), SWMM_OK);
    const std::size_t after_first = sections(e);
    EXPECT_LE(after_first, before + 1);

    using clock = std::chrono::steady_clock;
    const int n = 10000;
    std::vector<double> batch_ms;
    for (int k = 0; k < n; ++k) {
        const auto t0 = clock::now();
        ASSERT_EQ(setBox(e, 0, (k % 2) ? 1.0 : 1.5), SWMM_OK) << "call " << k;
        if (k % 1000 == 999)
            batch_ms.push_back(
                std::chrono::duration<double, std::milli>(clock::now() - t0).count());
    }
    EXPECT_EQ(sections(e), after_first) << "the pool grew with repeated calls on one link";
    EXPECT_EQ(contextOf(e).cheb_boundaries.size(), sections(e));
    // The section installed last (call 9999, an odd one) is the one the link evaluates: a 2 x 4 box.
    EXPECT_NEAR(fullArea(e, 0), 8.0, 1e-6);
    // One call's time every thousand calls, for the log: flat once the pool stops growing.
    std::string trace;
    for (double ms : batch_ms)
        trace += std::to_string(ms) + " ";
    RecordProperty("call_ms_every_1000", trace);
    closeDeck(e);
}

TEST(PolygonSectionGrowth, ASharedSectionIsNotOverwrittenAndTheNewSlotIsReusedAfterwards) {
    SWMM_Engine e = openDeck(writeDeck("growth_shared", true), "growth_shared");
    ASSERT_NE(e, nullptr);
    const auto& ctx = contextOf(e);
    // The resolver memoizes identical (curve, scale, open) sections: one slot for both links.
    ASSERT_EQ(ctx.links.xsect_cheb_idx[0], ctx.links.xsect_cheb_idx[1]);
    const std::size_t before = sections(e);
    const double c1_area = fullArea(e, 1);

    // C0 changes: C1 keeps the circle, so C0 must get a slot of its own.
    ASSERT_EQ(setBox(e, 0, 1.0), SWMM_OK);
    EXPECT_EQ(sections(e), before + 1);
    EXPECT_NE(ctx.links.xsect_cheb_idx[0], ctx.links.xsect_cheb_idx[1]);
    EXPECT_NEAR(fullArea(e, 1), c1_area, 0.0) << "the shared section was overwritten";
    EXPECT_NEAR(fullArea(e, 0), 8.0, 1e-6);

    // C0 changes again: its own slot is unshared now and is reused.
    ASSERT_EQ(setBox(e, 0, 1.5), SWMM_OK);
    EXPECT_EQ(sections(e), before + 1);
    EXPECT_NEAR(fullArea(e, 0), 12.0, 1e-6);
    EXPECT_NEAR(fullArea(e, 1), c1_area, 0.0);
    closeDeck(e);
}

TEST(PolygonSectionGrowth, AssigningByCurveAndLeavingPolygonReuseSlots) {
    SWMM_Engine e = openDeck(writeDeck("growth_assign", false), "growth_assign");
    ASSERT_NE(e, nullptr);
    const auto& ctx = contextOf(e);
    const std::size_t before = sections(e);
    const int ci = swmm_table_index(e, "PCIRC");
    ASSERT_GE(ci, 0);

    // Re-assigning the same curve on an opened model recompiles into the link's own slot.
    for (int k = 0; k < 5; ++k)
        ASSERT_EQ(swmm_link_set_xsect(e, 0, 26 /*POLYGON*/, 1.0, 0.0, ci, 0.0), SWMM_OK);
    EXPECT_EQ(sections(e), before);

    // Leaving POLYGON orphans the slot; the next section taken anywhere reuses it.
    ASSERT_EQ(swmm_link_set_xsect(e, 0, 1 /*CIRCULAR*/, 4.0, 0.0, 0.0, 0.0), SWMM_OK);
    EXPECT_EQ(ctx.links.xsect_cheb_idx[0], -1);
    ASSERT_EQ(setBox(e, 1, 1.0), SWMM_OK);
    EXPECT_EQ(sections(e), before) << "an orphaned slot was not taken back";
    EXPECT_NEAR(fullArea(e, 1), 8.0, 1e-6);
    closeDeck(e);
}

TEST(PolygonSectionGrowth, ChangesDuringAnFvRunKeepThePoolBoundedAndReadTheOldSection) {
    SWMM_Engine e = openDeck(writeDeck("growth_fv", false, "FV"), "growth_fv");
    ASSERT_NE(e, nullptr);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double t = 0.0;
    for (int k = 0; k < 24; ++k)
        ASSERT_EQ(swmm_engine_step(e, &t), SWMM_OK);
    const std::size_t before = sections(e);

    // The solver reconciles the cells against the OLD section through the mesh's pointer into the
    // pool, so a change during a run must leave that slot alone and take a second one. The slot it
    // leaves behind is the one the next change takes back: two slots per changing link, for ever.
    ASSERT_EQ(setBox(e, 0, 1.0), SWMM_OK);
    ASSERT_EQ(swmm_engine_step(e, &t), SWMM_OK);
    ASSERT_EQ(setBox(e, 0, 1.5), SWMM_OK);
    EXPECT_EQ(sections(e), before + 1);
    const std::size_t steady = sections(e);

    for (int k = 0; k < 200; ++k) {
        const double half = (k % 2) ? 1.5 : 1.0;
        double displaced = 0.0;
        ASSERT_EQ(setBox(e, 0, half, &displaced), SWMM_OK) << "call " << k;
        // CONSERVE_DEPTH on a wet box: the depth comes from the old width, the new area from the
        // new one. Narrowing from 3 ft to 2 ft displaces water (positive), widening takes it in
        // (negative). Had the old slot been overwritten first, the depth would be read from the
        // NEW width and nothing would be displaced.
        if (half < 1.25)
            EXPECT_GT(displaced, 0.0) << "call " << k;
        else
            EXPECT_LT(displaced, 0.0) << "call " << k;
        if (k % 20 == 19)
            ASSERT_EQ(swmm_engine_step(e, &t), SWMM_OK);
    }
    EXPECT_EQ(sections(e), steady) << "the pool grew with repeated calls during the run";
    EXPECT_EQ(contextOf(e).cheb_boundaries.size(), sections(e));
    EXPECT_EQ(swmm_engine_end(e), SWMM_OK);
    closeDeck(e);
}

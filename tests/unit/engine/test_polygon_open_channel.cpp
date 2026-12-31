/**
 * @file test_polygon_open_channel.cpp
 * @brief An open POLYGON channel is treated as open wherever the solver keys on it.
 *
 * The shape-code classification xsect::isOpen(int) cannot see a POLYGON's open flag: it lives
 * in the compiled section. Every site that decides open vs closed goes through
 * link::isOpenSection, so an open POLYGON behaves as the legacy open shape it traces:
 *   - Courant lengthening uses the hydraulic depth a_full / w_max (Routing.cpp, legacy
 *     link.c:1241-1243), so a POLYGON triangle lengthens like TRIANGULAR;
 *   - the free surface the heat and solute modules exchange through is the top width times
 *     the length for an open channel and zero for a closed conduit (BedExchange.cpp);
 *   - the section handle agrees (swmm_xsect_is_open).
 * Writes its decks and results under tests/output/polygon_open_channel.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_xsect.h>

#include "core/SWMMEngine.hpp"
#include "core/SimulationContext.hpp"
#include "transport/components/HeatFluxModules/BedExchange.hpp"

namespace fs = std::filesystem;

namespace {

constexpr double kPi = 3.14159265358979323846;

fs::path outDir() {
    const fs::path dir = fs::path(OPENSWMM_FV_TEST_OUT_DIR) / "polygon_open_channel";
    fs::create_directories(dir);
    return dir;
}

/// Two 100 ft conduits in series under DYNWAVE with Courant lengthening on. C0 is a 4 ft deep,
/// 4 ft wide triangle, C1 a 4 ft circle: as a POLYGON pair (PTRI open, PCIRC closed) or as the
/// legacy TRIANGULAR and CIRCULAR shapes they trace.
fs::path writeDeck(const std::string& name, bool polygon) {
    const fs::path path = outDir() / (name + ".inp");
    std::ofstream os(path);
    os.precision(17);
    const double b = std::tan(kPi / 8.0);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         DYNWAVE\n"
          "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             01:00:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         10\n"
          "LENGTHENING_STEP     10\nALLOW_PONDING        NO\n\n"
          "[JUNCTIONS]\nJ0  40.0  12.0  0  0  0\nJ1  39.0  12.0  0  0  0\n\n"
          "[OUTFALLS]\nO1  38.0  FREE  NO\n\n"
          "[CONDUITS]\n"
          "C0  J0  J1  100.0  0.013  0  0  0\n"
          "C1  J1  O1  100.0  0.013  0  0  0\n\n"
          "[XSECTIONS]\n";
    if (polygon)
        os << "C0  POLYGON   1.0  1  0  0  1  PTRI\n"
              "C1  POLYGON   1.0  0  0  0  1  PCIRC\n\n"
              "[CURVES]\nPTRI  XPOLYGON  -2  4\nPTRI  0  0\nPTRI  2  4\n"
              "PCIRC  XPOLYGON  2  0  "
           << b << "\nPCIRC  0  2  " << b << "\nPCIRC  -2  0  " << b << "\nPCIRC  0  -2  " << b
           << "\n\n";
    else
        os << "C0  TRIANGULAR  4.0  4.0  0  0  1\n"
              "C1  CIRCULAR    4.0  0  0  0  1\n\n";
    os << "[INFLOWS]\nJ0  FLOW  \"\"  FLOW  1.0  1.0  5.0\n\n"
          "[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    return path;
}

/// A 400 ft channel 4 ft wide and 3 ft deep at 0.1 %, as an open POLYGON or as the RECT_OPEN it
/// traces, under an inflow that rises from 40 to 160 cfs in ten minutes and falls back: three
/// times what the channel carries full, so the water rises above its banks into the 12 ft deep
/// junction.
fs::path writeOvertoppedDeck(const std::string& name, bool polygon, const char* method) {
    const fs::path path = outDir() / (name + ".inp");
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         DYNWAVE\n"
          "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             00:40:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         5\n"
          "ALLOW_PONDING        NO\nSURCHARGE_METHOD     "
       << method
       << "\n\n"
          "[JUNCTIONS]\nJ0  10.4  12.0  0  0  0\n\n"
          "[OUTFALLS]\nO1  10.0  FREE  NO\n\n"
          "[CONDUITS]\nC0  J0  O1  400.0  0.013  0  0  0\n\n"
          "[XSECTIONS]\n";
    if (polygon)
        os << "C0  POLYGON   1.0  1  0  0  1  PRECT\n\n"
              "[CURVES]\nPRECT  XPOLYGON  -2  3\nPRECT  -2  0\nPRECT  2  0\nPRECT  2  3\n\n";
    else
        os << "C0  RECT_OPEN  3.0  4.0  0  0  1\n\n";
    os << "[INFLOWS]\nJ0  FLOW  QIN  FLOW  1.0  1.0\n\n"
          "[TIMESERIES]\nQIN  0:00  40\nQIN  0:10  160\nQIN  0:20  40\nQIN  1:00  40\n\n"
          "[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    return path;
}

struct Model {
    SWMM_Engine e = nullptr;
    bool started = false;
};

/// Opens, initializes and starts the deck; the routing setup (Courant lengthening included)
/// has run when this returns true.
bool start(Model& m, const fs::path& inp, const std::string& tag) {
    m.e = swmm_engine_create();
    if (!m.e)
        return false;
    const fs::path dir = outDir();
    if (swmm_engine_open(m.e, inp.string().c_str(), (dir / (tag + ".rpt")).string().c_str(),
                         (dir / (tag + ".out")).string().c_str(), nullptr) != SWMM_OK)
        return false;
    if (swmm_engine_initialize(m.e) != SWMM_OK || swmm_engine_start(m.e, 1) != SWMM_OK)
        return false;
    m.started = true;
    return true;
}

void finish(Model& m) {
    if (!m.e)
        return;
    if (m.started)
        swmm_engine_end(m.e);
    swmm_engine_close(m.e);
    swmm_engine_destroy(m.e);
    m.e = nullptr;
}

const openswmm::SimulationContext& contextOf(const Model& m) {
    return static_cast<const openswmm::SWMMEngine*>(m.e)->context();
}

double modLength(const Model& m, int link) {
    const auto& ctx = contextOf(m);
    const int cr = ctx.link_subtypes.conduit_row(link);
    return cr < 0 ? -1.0 : ctx.link_subtypes.conduits.mod_length[static_cast<std::size_t>(cr)];
}

int sectionIsOpen(const Model& m, int link) {
    SWMM_XSect h = nullptr;
    if (swmm_link_create_xsect(m.e, link, &h) != SWMM_OK)
        return -1;
    int open = -1;
    swmm_xsect_is_open(h, &open);
    swmm_xsect_free(h);
    return open;
}

/// Largest depth at J0 over the run (ft); negative when the deck does not start.
double peakDepth(const std::string& name, bool polygon, const char* method) {
    Model m;
    if (!start(m, writeOvertoppedDeck(name, polygon, method), name)) {
        finish(m);
        return -1.0;
    }
    double elapsed = 0.0, peak = 0.0;
    while (swmm_engine_step(m.e, &elapsed) == SWMM_OK && elapsed > 0.0)
        peak = std::max(peak, contextOf(m).nodes.depth[0]);
    finish(m);
    return peak;
}

} // namespace

// An open channel has no crown, so no surcharge method gives it a slot: water above its banks
// keeps its free surface. The slot and TPA widths used to read the shape code, which cannot see
// an open POLYGON, and treated it as a closed pipe (review of 6.0.0-alpha.4): here 7.06 ft under
// SLOT and 7.05 ft under TPA where the same RECT_OPEN peaks at 6.77 ft. DYNAMIC_SLOT is left out:
// there RECT_OPEN itself peaks lower (5.85 ft), because that method does not cap an open
// section's area at its full area as the other three do.
TEST(PolygonOpenChannel, AnOvertoppedOpenPolygonRisesLikeTheOpenShapeItTraces) {
    for (const char* method : {"EXTRAN", "SLOT", "TPA"}) {
        SCOPED_TRACE(method);
        const std::string tag = std::string("overtopped_") + method;
        const double legacy = peakDepth(tag + "_rect_open", false, method);
        const double poly = peakDepth(tag + "_polygon", true, method);
        ::testing::Test::RecordProperty(tag, std::to_string(poly) + " ft as POLYGON, " +
                                                 std::to_string(legacy) + " ft as RECT_OPEN");
        ASSERT_GT(legacy, 3.0) << "fixture no longer rises above the channel's banks";
        EXPECT_NEAR(poly, legacy, 0.01);
    }
}

TEST(PolygonOpenChannel, CourantLengtheningUsesTheHydraulicDepthOfAnOpenPolygon) {
    Model poly, legacy;
    ASSERT_TRUE(start(poly, writeDeck("open_channel_polygon", true), "lengthen_polygon"));
    ASSERT_TRUE(start(legacy, writeDeck("open_channel_legacy", false), "lengthen_legacy"));

    // legacy link.c: an open channel's wave speed uses yFull = aFull / wMax, so the triangle
    // lengthens from a 2 ft hydraulic depth, not its 4 ft geometric depth. Both conduits are
    // lengthened at this step (the Courant ratio is well above 1).
    const double tri_legacy = modLength(legacy, 0), tri_poly = modLength(poly, 0);
    EXPECT_GT(tri_legacy, 150.0);
    EXPECT_NEAR(tri_poly, tri_legacy, 1e-6 * tri_legacy);

    // The closed circle keeps its geometric depth in both spellings.
    const double circ_legacy = modLength(legacy, 1), circ_poly = modLength(poly, 1);
    EXPECT_GT(circ_legacy, 150.0);
    EXPECT_NEAR(circ_poly, circ_legacy, 1e-6 * circ_legacy);

    finish(poly);
    finish(legacy);
}

TEST(PolygonOpenChannel, AnOpenPolygonChannelHasAFreeSurfaceAndAClosedOneHasNone) {
    Model poly;
    ASSERT_TRUE(start(poly, writeDeck("open_channel_polygon", true), "surface_polygon"));
    double elapsed = 0.0;
    for (int i = 0; i < 30; ++i)
        ASSERT_EQ(swmm_engine_step(poly.e, &elapsed), SWMM_OK);

    const auto& ctx = contextOf(poly);
    const double depth = ctx.links.depth[0];
    ASSERT_GT(depth, 0.0);
    // The 4 x 4 triangle is as wide as it is deep: top width = depth. The free surface is
    // that width times the authored length (100 ft) and one barrel.
    const double surface = openswmm::transport::heat::linkFreeSurfaceFt2(ctx, 0);
    EXPECT_NEAR(surface, depth * 100.0, 1e-6 * depth * 100.0);
    EXPECT_GT(ctx.links.depth[1], 0.0);
    EXPECT_EQ(openswmm::transport::heat::linkFreeSurfaceFt2(ctx, 1), 0.0);

    finish(poly);
}

TEST(PolygonOpenChannel, TheSectionHandleAgreesWithTheRoutingClassification) {
    Model poly;
    ASSERT_TRUE(start(poly, writeDeck("open_channel_polygon", true), "handle_polygon"));
    EXPECT_EQ(sectionIsOpen(poly, 0), 1);
    EXPECT_EQ(sectionIsOpen(poly, 1), 0);
    finish(poly);
}

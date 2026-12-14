/**
 * @file test_exact_geometry_run.cpp
 * @brief XSECT_GEOMETRY EXACT in the regression set: a circular network routed under EXACT agrees
 *        with its LEGACY run within the tabulated circle's own error, differs from it (the option
 *        engages), closes its continuity, and is deterministic run to run. The option can change
 *        on an opened model until it is initialized, a saved model keeps it, and a circle resized
 *        on an opened model routes as if the deck had that size.
 *
 * The legacy EPA engine the regression suite compares against does not know the option, so EXACT
 * is checked here against the LEGACY run of this engine instead. Writes under
 * tests/output/exact_geometry_run.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_massbalance.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_nodes.h>

namespace fs = std::filesystem;

namespace {

fs::path outDir() {
    const fs::path dir = fs::path(OPENSWMM_FV_TEST_OUT_DIR) / "exact_geometry_run";
    fs::create_directories(dir);
    return dir;
}

/// Three circular conduits of different diameters in series, DYNWAVE, a 20 cfs step inflow that
/// surcharges the smallest, two hours. @p c1 is the middle conduit's diameter in feet.
fs::path writeDeck(const std::string& name, const char* geometry, const char* c1 = "2.0") {
    const fs::path path = outDir() / (name + ".inp");
    std::ofstream os(path);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         DYNWAVE\n"
          "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             02:00:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         5\n"
          "VARIABLE_STEP        0\n"
          "XSECT_GEOMETRY       "
       << geometry
       << "\n\n[JUNCTIONS]\nJ0  40.0  12.0  0  0  0\nJ1  39.5  12.0  0  0  0\n"
          "J2  39.0  12.0  0  0  0\n\n[OUTFALLS]\nO1  38.5  FREE  NO\n\n"
          "[CONDUITS]\n"
          "C0  J0  J1  300.0  0.013  0  0  0\n"
          "C1  J1  J2  300.0  0.013  0  0  0\n"
          "C2  J2  O1  300.0  0.013  0  0  0\n\n"
          "[XSECTIONS]\nC0  CIRCULAR  3.0  0  0  0  1\nC1  CIRCULAR  "
       << c1
       << "  0  0  0  1\n"
          "C2  CIRCULAR  2.5  0  0  0  1\n\n"
          "[INFLOWS]\nJ0  FLOW  \"\"  FLOW  1.0  1.0  20.0\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    return path;
}

struct RunRecord {
    std::vector<double> flow, depth, node_depth; // every step, every link / node
    double continuity = 0.0;                     // routing continuity error, percent
    int errors = 0;
    int edit_rc = SWMM_OK; // what the edit before initialize returned
};

/// An edit made to the opened model before it is initialized; returns an engine code.
using Edit = std::function<int(SWMM_Engine)>;

/// Run the model in @p inp, applying @p edit between open and initialize.
RunRecord runFile(const std::string& name, const fs::path& inp, const Edit& edit = {}) {
    RunRecord r;
    const fs::path dir = outDir();
    SWMM_Engine e = swmm_engine_create();
    if (swmm_engine_open(e, inp.string().c_str(), (dir / (name + ".rpt")).string().c_str(),
                         (dir / (name + ".out")).string().c_str(), nullptr) != SWMM_OK) {
        r.errors = 1;
        swmm_engine_destroy(e);
        return r;
    }
    if (edit && (r.edit_rc = edit(e)) != SWMM_OK) {
        r.errors = 3;
        swmm_engine_close(e);
        swmm_engine_destroy(e);
        return r;
    }
    if (swmm_engine_initialize(e) != SWMM_OK || swmm_engine_start(e, 1) != SWMM_OK) {
        r.errors = 1;
        swmm_engine_close(e);
        swmm_engine_destroy(e);
        return r;
    }
    double t = 0.0;
    do {
        if (swmm_engine_step(e, &t) != SWMM_OK) {
            r.errors = 2;
            break;
        }
        for (int j = 0; j < 3; ++j) {
            double q = 0.0, d = 0.0;
            swmm_link_get_flow(e, j, &q);
            swmm_link_get_depth(e, j, &d);
            r.flow.push_back(q);
            r.depth.push_back(d);
        }
        for (int n = 0; n < 3; ++n) {
            double d = 0.0;
            swmm_node_get_depth(e, n, &d);
            r.node_depth.push_back(d);
        }
    } while (t > 0.0);
    swmm_engine_end(e);
    swmm_get_routing_continuity_error(e, &r.continuity);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return r;
}

RunRecord run(const std::string& name, const char* geometry, const Edit& edit = {},
              const char* c1 = "2.0") {
    return runFile(name, writeDeck(name, geometry, c1), edit);
}

/// The model's XSECT_GEOMETRY as the engine reports it.
std::string geometryOf(SWMM_Engine e) {
    char buf[32] = {};
    return swmm_options_get(e, "XSECT_GEOMETRY", buf, sizeof buf) == SWMM_OK ? buf : "?";
}

std::string readText(const fs::path& path) {
    std::ifstream is(path);
    std::stringstream ss;
    ss << is.rdbuf();
    return ss.str();
}

/// Largest |a - b| over the series, relative to the largest |a|.
double relDiff(const std::vector<double>& a, const std::vector<double>& b) {
    double scale = 0.0, worst = 0.0;
    for (double v : a)
        scale = std::max(scale, std::fabs(v));
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i)
        worst = std::max(worst, std::fabs(a[i] - b[i]));
    return scale > 0.0 ? worst / scale : worst;
}

} // namespace

TEST(ExactGeometryRun, ExactAgreesWithLegacyWithinTheTablesErrorAndEngages) {
    const RunRecord legacy = run("legacy", "LEGACY");
    const RunRecord exact = run("exact", "EXACT");
    ASSERT_EQ(legacy.errors, 0);
    ASSERT_EQ(exact.errors, 0);
    ASSERT_EQ(legacy.flow.size(), exact.flow.size());
    ASSERT_GT(legacy.flow.size(), 3u * 100u);

    const double dq = relDiff(legacy.flow, exact.flow);
    const double dd = relDiff(legacy.depth, exact.depth);
    const double dn = relDiff(legacy.node_depth, exact.node_depth);
    std::printf("[exact run] max rel. difference EXACT vs LEGACY: flow %.3e depth %.3e node depth "
                "%.3e; continuity LEGACY %.3f %% EXACT %.3f %%\n",
                dq, dd, dn, legacy.continuity, exact.continuity);
    // EPA's 51-point circle table is within about 1.4e-2 of the exact area; the routed flows and
    // depths of this network move by less than that.
    // Measured 2026-12-12: flow 2.9e-3, link depth 4.8e-3, node depth 1.5e-2.
    EXPECT_LT(dq, 0.01);
    EXPECT_LT(dd, 0.015);
    EXPECT_LT(dn, 0.05);
    // ...and the option did something: the compiled circle is not the table.
    EXPECT_GT(dq, 1.0e-4);
    EXPECT_LT(std::fabs(legacy.continuity), 1.0);
    EXPECT_LT(std::fabs(exact.continuity), 1.0);
}

TEST(ExactGeometryRun, ExactIsDeterministic) {
    const RunRecord first = run("exact_1", "EXACT");
    const RunRecord second = run("exact_2", "EXACT");
    ASSERT_EQ(first.errors, 0);
    ASSERT_EQ(second.errors, 0);
    EXPECT_EQ(first.flow, second.flow);
    EXPECT_EQ(first.depth, second.depth);
    EXPECT_EQ(first.node_depth, second.node_depth);
    EXPECT_EQ(first.continuity, second.continuity);
}

// The compiled circles are built when the model opens. Until it is initialized the option can
// still change, and the model then runs exactly as the deck that names the new value: the circles
// are compiled, or released, at once.
TEST(ExactGeometryRun, AnOpenedModelSwitchedBeforeInitializeRunsAsIfAuthored) {
    for (const auto& [from, to] : {std::pair<const char*, const char*>{"LEGACY", "EXACT"},
                                   std::pair<const char*, const char*>{"EXACT", "LEGACY"}}) {
        SCOPED_TRACE(std::string(from) + " -> " + to);
        const RunRecord authored = run(std::string("authored_") + to, to);
        std::string reported;
        const RunRecord switched =
            run(std::string("switched_to_") + to, from, [&, to = to](SWMM_Engine e) {
                const int rc = swmm_options_set(e, "XSECT_GEOMETRY", to);
                reported = geometryOf(e);
                return rc;
            });
        ASSERT_EQ(authored.errors, 0);
        ASSERT_EQ(switched.edit_rc, SWMM_OK) << "swmm_options_set refused the change";
        ASSERT_EQ(switched.errors, 0);
        EXPECT_EQ(reported, to);
        EXPECT_EQ(switched.flow, authored.flow);
        EXPECT_EQ(switched.depth, authored.depth);
        EXPECT_EQ(switched.node_depth, authored.node_depth);
        EXPECT_EQ(switched.continuity, authored.continuity);
    }
}

// Switched to LEGACY and back, the circles are compiled again into the slots the switch freed, in
// another order than at open, and the model still runs exactly as authored.
TEST(ExactGeometryRun, AnOpenedModelSwitchedAwayAndBackRunsAsIfAuthored) {
    const RunRecord authored = run("authored_round_trip", "EXACT");
    const RunRecord switched = run("switched_round_trip", "EXACT", [](SWMM_Engine e) {
        const int rc = swmm_options_set(e, "XSECT_GEOMETRY", "LEGACY");
        return rc != SWMM_OK ? rc : swmm_options_set(e, "XSECT_GEOMETRY", "EXACT");
    });
    ASSERT_EQ(authored.errors, 0);
    ASSERT_EQ(switched.edit_rc, SWMM_OK) << "swmm_options_set refused a change";
    ASSERT_EQ(switched.errors, 0);
    EXPECT_EQ(switched.flow, authored.flow);
    EXPECT_EQ(switched.depth, authored.depth);
    EXPECT_EQ(switched.node_depth, authored.node_depth);
    EXPECT_EQ(switched.continuity, authored.continuity);
}

// Once initialized the model's geometry is in use: a change is refused, the value in force is not.
TEST(ExactGeometryRun, AnInitializedModelKeepsItsGeometryMode) {
    const fs::path inp = writeDeck("initialized", "LEGACY");
    const fs::path dir = outDir();
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), (dir / "initialized.rpt").string().c_str(),
                               (dir / "initialized.out").string().c_str(), nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    EXPECT_EQ(swmm_options_set(e, "XSECT_GEOMETRY", "EXACT"), SWMM_ERR_LIFECYCLE);
    EXPECT_EQ(swmm_options_set(e, "XSECT_GEOMETRY", "LEGACY"), SWMM_OK);
    EXPECT_EQ(geometryOf(e), "LEGACY");
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

// A saved model keeps EXACT, so a run started from the saved file routes the compiled circles;
// a LEGACY model saves no XSECT_GEOMETRY line, as every model saved before the option existed.
TEST(ExactGeometryRun, ASavedModelKeepsItsGeometryMode) {
    const fs::path dir = outDir();
    for (const char* geometry : {"EXACT", "LEGACY"}) {
        SCOPED_TRACE(geometry);
        const std::string tag = std::string("saved_") + geometry;
        const fs::path inp = writeDeck(tag + "_source", geometry);
        const fs::path saved = dir / (tag + ".inp");
        SWMM_Engine e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), (dir / (tag + ".rpt")).string().c_str(),
                                   (dir / (tag + ".out")).string().c_str(), nullptr),
                  SWMM_OK);
        ASSERT_EQ(swmm_model_write(e, saved.string().c_str()), SWMM_OK);
#ifdef EXACT_RUN_HAS_CONTAINERS
        const std::pair<const char*, const char*> containers[] = {
            {".gpkg", "org.hydrocouple.openswmm.plugins.geopackage"},
            {".h5", "org.hydrocouple.openswmm.plugins.hdf5"}};
        for (const auto& [extension, plugin] : containers) {
            const fs::path container = dir / (tag + extension);
            std::error_code ec;
            fs::remove(container, ec);
            ASSERT_EQ(swmm_model_write_with_plugin(e, container.string().c_str(), plugin), SWMM_OK)
                << extension;
            SWMM_Engine reopened = swmm_engine_create();
            ASSERT_EQ(
                swmm_engine_open(reopened, container.string().c_str(), nullptr, nullptr, plugin),
                SWMM_OK)
                << extension;
            EXPECT_EQ(geometryOf(reopened), geometry) << extension;
            swmm_engine_close(reopened);
            swmm_engine_destroy(reopened);
        }
#endif
        swmm_engine_close(e);
        swmm_engine_destroy(e);

        const std::string text = readText(saved);
        const bool line = text.find("XSECT_GEOMETRY") != std::string::npos;
        EXPECT_EQ(line, std::string(geometry) == "EXACT") << text.substr(0, 2000);

        const RunRecord authored = run(tag + "_authored", geometry);
        const RunRecord reopened = runFile(tag + "_reopened", saved);
        ASSERT_EQ(authored.errors, 0);
        ASSERT_EQ(reopened.errors, 0);
        EXPECT_EQ(reopened.flow, authored.flow);
        EXPECT_EQ(reopened.depth, authored.depth);
        EXPECT_EQ(reopened.node_depth, authored.node_depth);
    }
}

// A circle resized on an opened model routes as if the deck had that diameter: under EXACT its
// new circle is compiled, and under either mode its full-flow values and the conduit's flow
// scalars are those a deck open computes.
TEST(ExactGeometryRun, ACircleResizedOnAnOpenedModelRunsAsIfAuthored) {
    for (const char* geometry : {"EXACT", "LEGACY"}) {
        SCOPED_TRACE(geometry);
        const RunRecord authored =
            run(std::string("resized_authored_") + geometry, geometry, {}, "2.5");
        const RunRecord resized =
            run(std::string("resized_") + geometry, geometry, [](SWMM_Engine e) {
                return swmm_link_set_xsect(e, 1, SWMM_XSECT_CIRCULAR, 2.5, 0.0, 0.0, 0.0);
            });
        ASSERT_EQ(authored.errors, 0);
        ASSERT_EQ(resized.errors, 0) << "edit returned " << resized.edit_rc;
        EXPECT_EQ(resized.flow, authored.flow);
        EXPECT_EQ(resized.depth, authored.depth);
        EXPECT_EQ(resized.node_depth, authored.node_depth);
    }
}

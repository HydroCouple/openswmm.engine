/**
 * @file test_exact_geometry_run.cpp
 * @brief XSECT_GEOMETRY EXACT in the regression set: a circular network routed under EXACT agrees
 *        with its LEGACY run within the tabulated circle's own error, differs from it (the option
 *        engages), closes its continuity, and is deterministic run to run.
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
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_massbalance.h>
#include <openswmm/engine/openswmm_nodes.h>

namespace fs = std::filesystem;

namespace {

fs::path outDir() {
    const fs::path dir = fs::path(OPENSWMM_FV_TEST_OUT_DIR) / "exact_geometry_run";
    fs::create_directories(dir);
    return dir;
}

/// Three circular conduits of different diameters in series, DYNWAVE, a 20 cfs step inflow that
/// surcharges the smallest, two hours.
fs::path writeDeck(const std::string& name, const char* geometry) {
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
          "[XSECTIONS]\nC0  CIRCULAR  3.0  0  0  0  1\nC1  CIRCULAR  2.0  0  0  0  1\n"
          "C2  CIRCULAR  2.5  0  0  0  1\n\n"
          "[INFLOWS]\nJ0  FLOW  \"\"  FLOW  1.0  1.0  20.0\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    return path;
}

struct RunRecord {
    std::vector<double> flow, depth, node_depth; // every step, every link / node
    double continuity = 0.0;                     // routing continuity error, percent
    int errors = 0;
};

RunRecord run(const std::string& name, const char* geometry) {
    RunRecord r;
    const fs::path inp = writeDeck(name, geometry);
    const fs::path dir = outDir();
    SWMM_Engine e = swmm_engine_create();
    if (swmm_engine_open(e, inp.string().c_str(), (dir / (name + ".rpt")).string().c_str(),
                         (dir / (name + ".out")).string().c_str(), nullptr) != SWMM_OK ||
        swmm_engine_initialize(e) != SWMM_OK || swmm_engine_start(e, 1) != SWMM_OK) {
        r.errors = 1;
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

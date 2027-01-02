/*
 *   test_solver_pollut_inflow_concen.cpp
 *
 *   [POLLUTANTS] Cinflow: the default concentration of direct [INFLOWS] FLOW
 *   inflows (issue #29, USEPA #157).
 *
 *   Rainfall, groundwater, RDII and dry weather flow each carry a global
 *   pollutant concentration (Crain, Cgw, Crdii, Cdwf); direct inflows did not,
 *   so a tracer on baseflows needed a CONCEN row at every node. Cinflow, the
 *   13th [POLLUTANTS] column (after OpenSWMM 6.0's Mwt), is that default:
 *   q * Cinflow enters every node with a FLOW inflow, and a node's own
 *   CONCEN/MASS row for the pollutant displaces it, as a [DWF] pollutant row
 *   displaces Cdwf. OpenSWMM 6.0 runs the same deck in
 *   test_pollut_inflow_concen.cpp.
 *
 *   Working directory is tests/unit/legacy/engine/data.
 */

#include <gtest/gtest.h>

#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "openswmm_output.h"
#include "openswmm_solver.h"

#define ED "../../../engine/data/"

namespace {

struct Concentrations {
    std::vector<float> ja, jb, jc; // TSS at the three junctions, per report period
    std::vector<float> cl_ja;      // Cl at JA
};

Concentrations runDeck(const char* inp) {
    const std::string rpt = std::string(ED) + "_pollut_inflow_concen.rpt",
                      out = std::string(ED) + "_pollut_inflow_concen.out";
    Concentrations r;
    if (swmm_run(inp, rpt.c_str(), out.c_str()) != 0) {
        ADD_FAILURE() << "swmm_run failed for " << inp;
        return r;
    }
    SMO_Handle o = nullptr;
    if (SMO_init(&o) != 0 || SMO_open(o, out.c_str()) != 0) {
        ADD_FAILURE() << "cannot open " << out;
        return r;
    }
    int periods = 0;
    SMO_getTimes(o, SMO_numPeriods, &periods);
    auto series = [&](int node, int pollutant) {
        std::vector<float> v;
        float* a = nullptr;
        int len = 0;
        const auto attr = static_cast<SMO_nodeAttribute>(SMO_pollutant_conc_node + pollutant);
        if (SMO_getNodeSeries(o, node, attr, 0, periods, &a, &len) == 0 && a) {
            v.assign(a, a + len);
            SMO_free(reinterpret_cast<void**>(&a));
        }
        return v;
    };
    r.ja = series(0, 0);
    r.jb = series(1, 0);
    r.jc = series(2, 0);
    r.cl_ja = series(0, 1);
    SMO_close(&o);
    return r;
}

} // namespace

TEST(SolverPollutInflowConcen, DefaultRidesEveryFlowInflowAndANodeRowDisplacesIt) {
    const Concentrations r = runDeck(ED "pollut_inflow_concen/inflow_concen.inp");
    ASSERT_EQ(r.ja.size(), 72u);
    ASSERT_EQ(r.jb.size(), 72u);
    ASSERT_EQ(r.jc.size(), 72u);
    // JA: no TSS row -> the 2 cfs inflow carries Cinflow = 100 mg/L.
    EXPECT_NEAR(r.ja.back(), 100.0f, 1e-3);
    // JB: its CONCEN 50 row displaces the default.
    EXPECT_NEAR(r.jb.back(), 50.0f, 1e-3);
    // JC: an explicit MASS 0 row displaces the default too.
    EXPECT_NEAR(r.jc.back(), 0.0f, 1e-6);
    // Cl has Cinflow 0 and no rows: nothing enters.
    EXPECT_NEAR(r.cl_ja.back(), 0.0f, 1e-6);
}

TEST(SolverPollutInflowConcen, NegativeCinflowIsError211) {
    std::ifstream in(ED "pollut_inflow_concen/inflow_concen.inp");
    std::stringstream ss;
    ss << in.rdbuf();
    std::string text = ss.str();
    const std::string row = "1    100\n";
    const auto at = text.find(row);
    ASSERT_NE(at, std::string::npos);
    text.replace(at, row.size(), "1    -5\n");
    const std::string inp = std::string(ED) + "_pollut_inflow_concen_negative.inp";
    std::ofstream(inp) << text;
    const std::string rpt = inp + ".rpt", out = inp + ".out";
    EXPECT_NE(swmm_run(inp.c_str(), rpt.c_str(), out.c_str()), 0);
    std::ifstream r(rpt);
    std::stringstream rs;
    rs << r.rdbuf();
    EXPECT_NE(rs.str().find("ERROR 211"), std::string::npos) << rs.str();
}

// SPDX-License-Identifier: Apache-2.0
// X3-P1 LTS schedule counters (2026-12-16): the explicit marcher books its tiered macro cycles,
// the global tail's settle and steps, and the FULL_SWE range scan as [PERF-2D] phases. These
// gates run the engine in-process on a small ponded patch and read the line the engine prints
// at close: a routing step shorter than one macro cycle reports no cycle and only tail steps,
// a routing step holding several cycles reports them, and the scan runs once per tail step and
// once per macro-cycle substep.
//
// The counters live in the engine library (header inline variables behind hidden visibility),
// so the printed line is the contract, captured through a stderr redirect as the infiltration
// integration test does. perf::enabled() latches OPENSWMM_PERF on its first call, so this binary
// sets it from a static initializer, before main runs. Without the variable every phase is a
// no-op (the CLI gate proves that on a benchmark deck: byte-identical .out with it on and off).
//
// Outputs (decks, reports, captured stderr) land in ./lts_counters_out/ (working dir is
// tests/unit/engine/data) for review.
#include <gtest/gtest.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_2d.h>
#include "core/ProcessPerf.hpp"
#include "platform_test_support.hpp"

namespace fs = std::filesystem;
namespace perf = openswmm::perf;

static_assert(std::string_view(perf::process_names.back().key) == "clock_publish",
              "every ProcessPhase needs its name: the printer walks the table by enum index");

namespace {

const bool g_perf_env = [] {
    plattest::setEnvVar("OPENSWMM_PERF", "1");
    return true;
}();

// A flat 10 m × 10 m closed patch of two triangles under a 40 mm/h storm for ten minutes, beside
// a one-pipe network that nothing couples it to (as the prep-epochs gates use). ROUTING_STEP is
// the 2D window. The pond reaches a few millimetres, where the wave CFL base step is seconds and
// one 8-substep macro cycle spans tens of seconds: a 6 s window is a tail, a 600 s window holds
// several cycles. The report step may not be shorter than the routing step (ERROR 195).
std::string deck(int routing_step) {
    return "[OPTIONS]\n"
           "FLOW_UNITS           CMS\n"
           "FLOW_ROUTING         DYNWAVE\n"
           "START_DATE           01/01/2026\n"
           "START_TIME           00:00:00\n"
           "END_DATE             01/01/2026\n"
           "END_TIME             00:30:00\n"
           "REPORT_STEP          " +
           std::string(routing_step > 60 ? "00:10:00" : "00:01:00") +
           "\n"
           "WET_STEP             00:01:00\n"
           "DRY_STEP             00:01:00\n"
           "ROUTING_STEP         " +
           std::to_string(routing_step) +
           "\n"
           "ALLOW_PONDING        NO\n"
           "\n[EVAPORATION]\nCONSTANT             0.0\n"
           "\n[RAINGAGES]\nRG1     INTENSITY 0:05      1.0   TIMESERIES   RAIN_TS\n"
           "\n[TIMESERIES]\n"
           "RAIN_TS     01/01/2026   00:00  40.0\n"
           "RAIN_TS                  00:10  40.0\n"
           "RAIN_TS                  00:15  0.0\n"
           "RAIN_TS                  00:30  0.0\n"
           "\n[JUNCTIONS]\nJ1      0.0   1.0       0          0         0\n"
           "\n[OUTFALLS]\nO1     -0.5    FREE  NO\n"
           "\n[CONDUITS]\nC1      J1    O1  30.0    0.013      0         0          0\n"
           "\n[XSECTIONS]\nC1      CIRCULAR  0.3    0      0      0      1\n"
           "\n[2D_OPTIONS]\n"
           "MOMENTUM_EQUATION FULL_SWE\n"
           "LTS_TIERS        4\n"
           // These tests count the global tail; LTS_WINDOW_ALIGN (default YES since 2026-12-16)
           // would replace the short window's tail steps with one aligned cycle.
           "LTS_WINDOW_ALIGN NO\n"
           "MAX_TIMESTEP     30\n"
           "DRY_DEPTH        0.002\n"
           "RAINFALL_MODE    SYSTEM\n"
           "REPORT_2D        NO\n"
           "\n[2D_VERTICES]\n"
           " 0.0    0.0   1.0\n"
           "10.0    0.0   1.0\n"
           "10.0   10.0   1.0\n"
           " 0.0   10.0   1.0\n"
           "\n[2D_TRIANGLES]\n"
           "0     1   2   0.03\n"
           "0     2   3   0.03\n";
}

struct Trial {
    bool ok = false;
    int steps = 0;                         ///< routing steps taken
    std::string line;                      ///< the [PERF-2D] line, verbatim
    std::map<std::string, std::string> kv; ///< its key=value pairs
    long internal_steps = -1;              ///< the report's 2D Internal Steps
    unsigned long long n(const char* key) const {
        const auto it = kv.find(key);
        return it == kv.end() ? ~0ull : std::stoull(it->second);
    }
};

Trial runDeck(const fs::path& dir, const std::string& tag, int routing_step) {
    Trial r;
    fs::create_directories(dir);
    const fs::path inp = dir / (tag + ".inp"), rpt = dir / (tag + ".rpt"),
                   out = dir / (tag + ".out"), err = dir / (tag + "_stderr.log");
    std::ofstream(inp) << deck(routing_step);

    // The engine prints its [PERF-*] lines to stderr when it closes: hold them in a file.
    std::fflush(stderr);
    const int saved_fd = plattest::dupFd(plattest::fileNo(stderr));
    FILE* redirected = std::freopen(err.string().c_str(), "w", stderr);
    {
        SWMM_Engine eng = swmm_engine_create();
        int active = 0;
        if (swmm_engine_open(eng, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                             nullptr) == SWMM_OK &&
            swmm_engine_initialize(eng) == SWMM_OK && swmm_2d_is_active(eng, &active) == SWMM_OK &&
            active && swmm_engine_start(eng, 1) == SWMM_OK) {
            double elapsed = 0.0;
            while (swmm_engine_step(eng, &elapsed) == SWMM_OK && elapsed > 0.0)
                ++r.steps;
            swmm_engine_end(eng);
            swmm_engine_report(eng);
        }
        swmm_engine_close(eng);
        swmm_engine_destroy(eng);
    }
    std::fflush(stderr);
    if (redirected)
        plattest::dup2Fd(saved_fd, plattest::fileNo(stderr));
    plattest::closeFd(saved_fd);

    std::ifstream f(err);
    for (std::string line; std::getline(f, line);) {
        if (line.rfind("[PERF-2D]", 0) != 0)
            continue;
        r.line = line;
        std::istringstream tokens(line.substr(9));
        for (std::string tok; tokens >> tok;) {
            const auto eq = tok.find('=');
            if (eq != std::string::npos)
                r.kv[tok.substr(0, eq)] = tok.substr(eq + 1);
        }
    }
    std::ifstream report(rpt);
    std::stringstream text;
    text << report.rdbuf();
    std::smatch m;
    const std::string rpt_text = text.str();
    if (std::regex_search(rpt_text, m, std::regex(R"(Internal Steps\s*\.*\s*(\d+))")))
        r.internal_steps = std::stol(m[1]);
    r.ok = r.steps > 0 && !r.line.empty() && r.internal_steps > 0;
    return r;
}

} // namespace

class LtsCounters2DTest : public ::testing::Test {
protected:
    fs::path dir_ = "lts_counters_out";
};

TEST_F(LtsCounters2DTest, ProfilingIsOnForThisBinary) {
    ASSERT_TRUE(g_perf_env);
    ASSERT_TRUE(perf::enabled()) << "OPENSWMM_PERF must be latched before the first perf call";
}

// A 6 s routing step is shorter than one macro cycle at the ponded depth: every window is a
// global tail. No macro cycle is booked; each tail step fires the whole face list once and
// scans once (fireFacesSwe); each window with a tail settles once before it.
TEST_F(LtsCounters2DTest, WindowShorterThanACycleReportsOnlyTailSteps) {
    const Trial r = runDeck(dir_, "window_6s", 6);
    ASSERT_TRUE(r.ok) << r.line;
    for (const char* key : {"n.macro_cycles", "n.tail_settle", "n.tail_steps", "n.swe_scan"})
        ASSERT_TRUE(r.kv.count(key)) << key << " missing from " << r.line;
    EXPECT_EQ(r.n("n.macro_cycles"), 0u) << r.line;
    EXPECT_GE(r.n("n.tail_steps"), 1u) << r.line;
    EXPECT_EQ(r.n("n.tail_steps"), static_cast<unsigned long long>(r.internal_steps)) << r.line;
    EXPECT_EQ(r.n("n.faces"), r.n("n.tail_steps")) << r.line;
    EXPECT_EQ(r.n("n.swe_scan"), r.n("n.tail_steps")) << r.line;
    EXPECT_GE(r.n("n.tail_settle"), 1u) << r.line;
    EXPECT_LE(r.n("n.tail_settle"), r.n("n.publish")) << r.line;
}

// A 600 s routing step holds several macro cycles: they are booked, and on a two-cell patch where
// both cells share one tier every substep fires one face list and scans once before it; the
// window's tail steps add one of each.
TEST_F(LtsCounters2DTest, WindowHoldingCyclesReportsThemAndScansEachSubstep) {
    const Trial r = runDeck(dir_, "window_600s", 600);
    ASSERT_TRUE(r.ok) << r.line;
    for (const char* key : {"n.macro_cycles", "n.tail_settle", "n.tail_steps", "n.swe_scan"})
        ASSERT_TRUE(r.kv.count(key)) << key << " missing from " << r.line;
    const unsigned long long macro = r.n("n.macro_cycles"), tail = r.n("n.tail_steps");
    EXPECT_GE(macro, 1u) << r.line;
    EXPECT_EQ(8 * macro + tail, static_cast<unsigned long long>(r.internal_steps)) << r.line;
    EXPECT_EQ(r.n("n.faces"), 8 * macro + tail) << r.line;
    EXPECT_EQ(r.n("n.swe_scan"), 8 * macro + tail) << r.line;
    EXPECT_LE(r.n("n.tail_settle"), r.n("n.publish")) << r.line;
}

// SPDX-License-Identifier: Apache-2.0
/**
 * @file test_2d_lts_window_align.cpp
 * @brief [2D_OPTIONS] LTS_WINDOW_ALIGN NO|YES: the key, its writers, the capability bit a plugin
 * needs to serve it, the schedule the engine reports under it, and the groundwater exclusion.
 *
 * YES replaces the global tail steps of a routing window that holds no macro cycle with one
 * tiered cycle whose base step divides the window, and makes the rebuild assign the tiers
 * against that base. The marcher gates (one aligned cycle per short window, fewer face
 * evaluations than the tail, exact landing, lake at rest across mixed tiers, thread invariance,
 * the excluded runs) are in test_2d_lts_equivalence.cpp beside the LTS fixtures. Here the engine
 * runs in-process on the two-cell ponded patch of the LTS counters test and reads the [PERF-2D]
 * line it prints at close (OPENSWMM_PERF latched from a static initializer).
 *
 * The working directory is tests/unit/engine/data; files go to ./lts_window_align_out/.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "2d/data/SolverOptions2D.hpp"
#include "2d/input/SectionHandlers2D.hpp"
#include "2d/solver/SurfaceCapabilities.hpp"
#include "core/ProcessPerf.hpp"
#include "platform_test_support.hpp"
#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>

#ifdef OPENSWMM_WINDOW_ALIGN_RESULTS_FILE_TEST
#include <hdf5.h>
#endif

using namespace openswmm::twoD;
namespace fs = std::filesystem;
namespace perf = openswmm::perf;

namespace {

const fs::path kDir = "lts_window_align_out";

const bool g_perf_env = [] {
    plattest::setEnvVar("OPENSWMM_PERF", "1");
    return true;
}();

/// The LTS counters test's patch: a flat closed 10 m x 10 m pair of triangles under a 40 mm/h
/// storm for ten minutes, beside a one-pipe network nothing couples it to. ROUTING_STEP is the
/// 2D window; at the ponded depth the wave step sits at the 30 s cap, so a 6 s window holds no
/// macro cycle and a 600 s window holds several. `extra` is appended to [2D_OPTIONS] (and may
/// open further sections); `cell_tag` is the cells' classification tag.
std::string deck(int routing_step, const std::string& align, const std::string& extra = "",
                 const std::string& cell_tag = "") {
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
           "LTS_WINDOW_ALIGN " +
           align +
           "\n"
           "MAX_TIMESTEP     30\n"
           "DRY_DEPTH        0.002\n"
           "RAINFALL_MODE    SYSTEM\n"
           "REPORT_2D        NO\n" +
           extra +
           "\n[2D_VERTICES]\n"
           " 0.0    0.0   1.0\n"
           "10.0    0.0   1.0\n"
           "10.0   10.0   1.0\n"
           " 0.0   10.0   1.0\n"
           "\n[2D_TRIANGLES]\n"
           "0     1   2   0.03 " +
           cell_tag + "\n0     2   3   0.03 " + cell_tag + "\n";
}

std::string write(const std::string& name, const std::string& text) {
    fs::create_directories(kDir);
    const auto path = (kDir / (name + ".inp")).string();
    std::ofstream(path) << text;
    return path;
}

std::string slurp(const std::string& path) {
    std::ifstream f(path);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

struct Trial {
    bool ok = false;
    int steps = 0;                         ///< routing steps taken
    double continuity = 0.0;               ///< 2D continuity error (%)
    std::string line;                      ///< the [PERF-2D] line, verbatim
    std::string kokkos_line;               ///< the [PERF-2D-KOKKOS] line of a plugin run, if any
    std::map<std::string, std::string> kv; ///< its key=value pairs, and the process counts
    long internal_steps = -1;              ///< the report's 2D Internal Steps
    std::vector<double> depths, heads;     ///< every cell's depth and head at the end of the run
    double volume = 0.0;                   ///< the surface's total volume at the end of the run
    unsigned long long n(const char* key) const {
        const auto it = kv.find(key);
        return it == kv.end() ? ~0ull : std::stoull(it->second);
    }
    /// A process counter: the [PERF-PROCESS-COUNTS] line is printed only when some counter is
    /// non-zero, so a counter the line lacks (or an absent line) is zero.
    unsigned long long count(const char* key) const {
        const auto it = kv.find(key);
        return it == kv.end() ? 0ull : std::stoull(it->second);
    }
};

/// Run the deck in-process with stderr held in a file; parse the [PERF-2D] phases and the
/// [PERF-PROCESS-COUNTS] counters into kv.
Trial runDeck(const std::string& tag, int routing_step, const std::string& align,
              const std::string& extra = "", const std::string& cell_tag = "") {
    Trial r;
    fs::create_directories(kDir);
    const fs::path inp = kDir / (tag + ".inp"), rpt = kDir / (tag + ".rpt"),
                   out = kDir / (tag + ".out"), err = kDir / (tag + ".stderr.log");
    std::ofstream(inp) << deck(routing_step, align, extra, cell_tag);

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
            int cells = 0;
            if (swmm_2d_cell_count(eng, &cells) == SWMM_OK && cells > 0) {
                r.depths.assign(static_cast<std::size_t>(cells), 0.0);
                r.heads.assign(static_cast<std::size_t>(cells), 0.0);
                swmm_2d_get_depths_bulk(eng, r.depths.data());
                swmm_2d_get_heads_bulk(eng, r.heads.data());
                swmm_2d_get_total_volume(eng, &r.volume);
            }
            swmm_engine_end(eng);
            swmm_2d_get_continuity_error(eng, &r.continuity);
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
        const bool phases = line.rfind("[PERF-2D]", 0) == 0;
        const bool counts = line.rfind("[PERF-PROCESS-COUNTS]", 0) == 0;
        const bool kokkos = line.rfind("[PERF-2D-KOKKOS]", 0) == 0;
        if (!phases && !counts && !kokkos)
            continue;
        if (phases)
            r.line = line;
        if (kokkos)
            r.kokkos_line = line;
        // The plugin's counters share names with the [PERF-2D] timers (macro_cycles=<seconds>):
        // they are keyed kokkos.<name>.
        const std::string prefix = kokkos ? "kokkos." : "";
        std::istringstream tokens(line.substr(line.find(']') + 1));
        for (std::string tok; tokens >> tok;) {
            const auto eq = tok.find('=');
            if (eq != std::string::npos)
                r.kv[prefix + tok.substr(0, eq)] = tok.substr(eq + 1);
        }
    }
    std::stringstream text;
    text << std::ifstream(rpt).rdbuf();
    std::smatch m;
    const std::string rpt_text = text.str();
    if (std::regex_search(rpt_text, m, std::regex(R"(Internal Steps\s*\.*\s*(\d+))")))
        r.internal_steps = std::stol(m[1]);
    r.ok = r.steps > 0 && !r.line.empty() && r.internal_steps > 0;
    return r;
}

} // namespace

TEST(LtsWindowAlignOption, OptionParsesFormatsAndIsListed) {
    SolverOptions2D o;
    EXPECT_EQ(o.lts_window_align, 1); // YES is the default (X3-P6, 2026-12-16)
    EXPECT_EQ(format2DOptionValue(o, "LTS_WINDOW_ALIGN"), "YES");
    EXPECT_TRUE(is2DOptionKey("LTS_WINDOW_ALIGN"));
    const auto keys = current2DOptionKeys();
    const auto at = std::find_if(keys.begin(), keys.end(), [](const char* k) {
        return std::string_view(k) == "LTS_WINDOW_ALIGN";
    });
    ASSERT_NE(at, keys.end());
    ASSERT_NE(at, keys.begin());
    EXPECT_EQ(std::string_view(*(at - 1)), "ORDER2_TIME_SCHEME");

    ASSERT_TRUE(parse2DOptionsLine({"LTS_WINDOW_ALIGN", "no"}, o).empty());
    EXPECT_EQ(o.lts_window_align, 0);
    EXPECT_EQ(format2DOptionValue(o, "LTS_WINDOW_ALIGN"), "NO");
    for (const char* bad : {"AUTO", "", "1", "MAYBE"})
        EXPECT_FALSE(parse2DOptionsLine({"LTS_WINDOW_ALIGN", bad}, o).empty()) << bad;
    EXPECT_EQ(o.lts_window_align, 0);
    ASSERT_TRUE(parse2DOptionsLine({"LTS_WINDOW_ALIGN", "YES"}, o).empty());
    EXPECT_EQ(o.lts_window_align, 1);
    ASSERT_TRUE(parse2DOptionsLine({"LTS_WINDOW_ALIGN", "off"}, o).empty());
    EXPECT_EQ(o.lts_window_align, 0);
    ASSERT_TRUE(parse2DOptionsLine({"LTS_WINDOW_ALIGN", "ON"}, o).empty());
    EXPECT_EQ(o.lts_window_align, 1);
}

// The writers record the key when it is NO (the non-default) and leave a YES model's text as it
// was.
TEST(LtsWindowAlignOption, WritersKeepTheKeyOnlyWhenOff) {
    for (const std::string align : {"YES", "NO"}) {
        SWMM_Engine e = swmm_engine_create();
        const auto inp = write("writer_" + align, deck(6, align));
        ASSERT_EQ(swmm_engine_open(e, inp.c_str(), "", "", nullptr), SWMM_OK)
            << swmm_get_last_error_msg(e);
        const auto saved = (kDir / ("writer_" + align + ".written.inp")).string();
        ASSERT_EQ(swmm_model_write(e, saved.c_str()), SWMM_OK);
        const auto text = slurp(saved);
        if (align == "NO")
            EXPECT_NE(text.find("LTS_WINDOW_ALIGN       NO"), std::string::npos) << text;
        else
            EXPECT_EQ(text.find("LTS_WINDOW_ALIGN"), std::string::npos) << text;

        const auto gpkg = (kDir / ("writer_" + align + ".gpkg")).string();
        std::error_code ec;
        for (const char* sfx : {"", "-wal", "-shm"})
            fs::remove(gpkg + sfx, ec);
        const char* kGpkgId = "org.hydrocouple.openswmm.plugins.geopackage";
        const int rc = swmm_model_write_with_plugin(e, gpkg.c_str(), kGpkgId);
        swmm_engine_close(e);
        swmm_engine_destroy(e);

        for (const std::string& path : {saved, rc == SWMM_OK ? gpkg : std::string()}) {
            if (path.empty())
                continue;
            SWMM_Engine back = swmm_engine_create();
            const bool gp = path == gpkg;
            ASSERT_EQ(swmm_engine_open(back, path.c_str(), "", "", gp ? kGpkgId : nullptr), SWMM_OK)
                << path;
            char buf[32] = {};
            ASSERT_EQ(swmm_options_get_ext(back, "LTS_WINDOW_ALIGN", buf, sizeof buf), SWMM_OK);
            EXPECT_STREQ(buf, align.c_str()) << path;
            swmm_engine_close(back);
            swmm_engine_destroy(back);
        }
        if (rc != SWMM_OK)
            std::printf("geopackage plugin unavailable (rc=%d); the .inp round trip ran\n", rc);
    }
}

// A plugin needs the bit exactly where the CPU marcher applies the switch (a groundwater model,
// excluded there too, never reaches a plugin). YES is the default (2026-12-16): a tiered model
// needs the bit unless it says NO, and a plugin without it is refused (the CPU marcher serves).
TEST(LtsWindowAlignOption, RequiredCapabilityFollowsTheMarcher) {
    SolverOptions2D o;
    o.lts_tiers = 4;
    EXPECT_TRUE(requiredSurfaceCapabilities(o, false, false) & OPENSWMM_GPU_CAP_WINDOW_ALIGN);
    o.lts_window_align = 0;
    EXPECT_FALSE(requiredSurfaceCapabilities(o, false, false) & OPENSWMM_GPU_CAP_WINDOW_ALIGN);
    o.lts_window_align = 1;
    EXPECT_TRUE(requiredSurfaceCapabilities(o, false, false) & OPENSWMM_GPU_CAP_WINDOW_ALIGN);
    for (Momentum2D mode : {Momentum2D::LOCAL_INERTIAL, Momentum2D::DIFFUSIVE_WAVE}) {
        o.momentum = mode;
        EXPECT_TRUE(requiredSurfaceCapabilities(o, false, false) & OPENSWMM_GPU_CAP_WINDOW_ALIGN);
    }
    o.momentum = Momentum2D::FULL_SWE;
    o.lts_tiers = 1;
    EXPECT_FALSE(requiredSurfaceCapabilities(o, false, false) & OPENSWMM_GPU_CAP_WINDOW_ALIGN);
    o.lts_tiers = 4;
    o.reconstruction_order = 2;
    EXPECT_FALSE(requiredSurfaceCapabilities(o, false, false) & OPENSWMM_GPU_CAP_WINDOW_ALIGN);
    o.reconstruction_order = 1;
    o.coriolis = Coriolis2D::CONSTANT_F;
    o.coriolis_f = 1.0e-4;
    ASSERT_TRUE(o.momentumPhysics());
    EXPECT_FALSE(requiredSurfaceCapabilities(o, false, false) & OPENSWMM_GPU_CAP_WINDOW_ALIGN);
    // The Kokkos marcher mirrors the aligned cycle (X3-P4), so a YES model reaches the plugins.
    EXPECT_TRUE(kKokkosSurfaceCapabilities & OPENSWMM_GPU_CAP_WINDOW_ALIGN);
    EXPECT_EQ(surfaceCapabilityNames(OPENSWMM_GPU_CAP_WINDOW_ALIGN), "LTS_WINDOW_ALIGN YES");
}

/// The schedule counters a YES run matches a NO run's wherever the switch does not apply.
const char* const kScheduleKeys[] = {
    "n.macro_cycles", "n.tail_steps", "n.tail_settle", "n.faces", "n.swe_scan", "n.publish",
};

class LtsWindowAlignRun : public ::testing::Test {
protected:
    void SetUp() override { ASSERT_TRUE(g_perf_env && perf::enabled()); }
};

// A 6 s window holds no macro cycle at the ponded depth (the wave step is a few seconds, far
// above the 0.75 s an 8-substep cycle would need): under NO every active window is a global
// tail; under YES every active window is one aligned cycle of one or two substeps, with no tail
// step and no tail settle. The two cells share tier 0, so each substep fires the one face list
// once and scans once: the substep count (the report's Internal Steps) is the face-pass count.
TEST_F(LtsWindowAlignRun, ShortWindowsRunOneCycleInsteadOfTailSteps) {
    const Trial no = runDeck("window_6s_no", 6, "NO");
    const Trial yes = runDeck("window_6s_yes", 6, "YES");
    ASSERT_TRUE(no.ok) << no.line;
    ASSERT_TRUE(yes.ok) << yes.line;
    for (const Trial* r : {&no, &yes})
        for (const char* key : {"n.macro_cycles", "n.tail_settle", "n.tail_steps", "n.swe_scan"})
            ASSERT_TRUE(r->kv.count(key)) << key << " missing from " << r->line;
    EXPECT_EQ(no.n("n.macro_cycles"), 0u) << no.line;
    EXPECT_GE(no.n("n.tail_steps"), 1u) << no.line;

    const unsigned long long cycles = yes.n("n.macro_cycles");
    const auto substeps = static_cast<unsigned long long>(yes.internal_steps);
    EXPECT_GE(cycles, 1u) << yes.line;
    EXPECT_EQ(yes.n("n.tail_steps"), 0u) << yes.line;
    EXPECT_EQ(yes.n("n.tail_settle"), 0u) << yes.line;
    EXPECT_GE(substeps, cycles) << yes.line;
    // 2^ceil(log2 x) < 2x: the aligned cycle takes fewer than twice the tail's steps.
    EXPECT_LE(substeps, 2ull * static_cast<unsigned long long>(no.internal_steps)) << yes.line;
    EXPECT_EQ(yes.n("n.faces"), substeps) << yes.line;
    EXPECT_EQ(yes.n("n.cells"), substeps) << yes.line;
    EXPECT_EQ(yes.n("n.swe_scan"), substeps) << yes.line;
    // The headroom holds on a pond that only deepens slowly: no aligned window fell to a full
    // cycle and a tail.
    EXPECT_EQ(yes.count("lts.align_cliffs"), 0u);
    EXPECT_LT(std::fabs(no.continuity), 0.1) << "2D continuity error (%) under NO";
    EXPECT_LT(std::fabs(yes.continuity), 0.1) << "2D continuity error (%) under YES";
}

// A 600 s window holds several cycles: the switch does not apply and the schedule is the NO one.
TEST_F(LtsWindowAlignRun, WindowsHoldingCyclesKeepTheirSchedule) {
    const Trial no = runDeck("window_600s_no", 600, "NO");
    const Trial yes = runDeck("window_600s_yes", 600, "YES");
    ASSERT_TRUE(no.ok) << no.line;
    ASSERT_TRUE(yes.ok) << yes.line;
    EXPECT_GE(no.n("n.macro_cycles"), 1u) << no.line;
    for (const char* key : kScheduleKeys)
        EXPECT_EQ(yes.n(key), no.n(key)) << key << "\n" << yes.line << "\n" << no.line;
    EXPECT_EQ(yes.internal_steps, no.internal_steps);
    EXPECT_EQ(yes.count("lts.align_cliffs"), 0u);
}

// Groundwater models are outside the switch (the aquifer's faces ride the surface ladder, and a
// managed checkpoint session exists only for them, so the switch enters no checkpoint identity):
// a YES deck with the mesh aquifer runs the NO schedule, counter for counter.
TEST_F(LtsWindowAlignRun, GroundwaterModelsKeepTheNoSchedule) {
    const std::string aquifer = "GROUNDWATER      YES\n"
                                "\n[2D_AQUIFER_OPTIONS]\n"
                                "MODE MESH\nSOIL_CHAR GARDNER\nCLOSURE CLOSED_FORM\n"
                                "NODE_ENROLMENT ROWS\nGW_ET NONE\nGW_CLOCK SHARED\n"
                                "GW_BASE_STEP .125\nGW_MAX_STEP 8\nLINK_SEEPAGE NONE\n"
                                "\n[2D_AQUIFER]\n"
                                // SI: Ks mm/h, column thickness m, porosity, residual content,
                                // Gardner alpha 1/m, initial saturated thickness m.
                                "TAG SOIL  0.36  8  .45  .1  2  HG0 2\n";
    const Trial no = runDeck("gw_6s_no", 6, "NO", aquifer, "SOIL");
    const Trial yes = runDeck("gw_6s_yes", 6, "YES", aquifer, "SOIL");
    ASSERT_TRUE(no.ok) << no.line;
    ASSERT_TRUE(yes.ok) << yes.line;
    EXPECT_GE(no.n("n.tail_steps"), 1u) << no.line;
    for (const char* key : kScheduleKeys)
        EXPECT_EQ(yes.n(key), no.n(key)) << key << "\n" << yes.line << "\n" << no.line;
    EXPECT_EQ(yes.internal_steps, no.internal_steps);
    EXPECT_EQ(yes.count("lts.align_cliffs"), 0u);
}

#ifdef OPENSWMM_TEST_OMP_DIRECTORY
namespace {
/// A process environment variable set for a scope and restored after it.
struct ScopedEnv {
    std::string key, value;
    bool existed;
    ScopedEnv(const char* k, const char* v) : key(k), existed(std::getenv(k) != nullptr) {
        if (existed)
            value = std::getenv(k);
        plattest::setEnvVar(k, v);
    }
    ~ScopedEnv() {
        if (existed)
            plattest::setEnvVar(key.c_str(), value.c_str());
        else
            plattest::unsetEnvVar(key.c_str());
    }
};

/// Every element bit for bit equal.
bool sameBits(const std::vector<double>& a, const std::vector<double>& b) {
    if (a.size() != b.size() || a.empty())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (std::memcmp(&a[i], &b[i], sizeof(double)) != 0)
            return false;
    return true;
}
} // namespace

// The Kokkos marcher mirrors the aligned cycle: on the OpenMP plugin a YES run takes the CPU
// marcher's cycles with no tail step and ends with its depths, heads and volume bit for bit,
// and a NO run keeps the plugin's own schedule and state.
TEST_F(LtsWindowAlignRun, OpenMpPluginMatchesTheMarcherBitForBit) {
    const Trial cpu_no = runDeck("omp_pair_cpu_no", 6, "NO");
    const Trial cpu_yes = runDeck("omp_pair_cpu_yes", 6, "YES");
    Trial omp_no, omp_yes;
    {
        ScopedEnv backend("OPENSWMM_2D_BACKEND", "omp"),
            path("OPENSWMM_GPU_PLUGIN_PATH", OPENSWMM_TEST_OMP_DIRECTORY),
            threads("OPENSWMM_2D_THREADS", "2");
        omp_no = runDeck("omp_pair_omp_no", 6, "NO");
        omp_yes = runDeck("omp_pair_omp_yes", 6, "YES");
    }
    const Trial* const all[] = {&cpu_no, &cpu_yes, &omp_no, &omp_yes};
    for (const Trial* r : all)
        ASSERT_TRUE(r->ok) << r->line << "\n" << r->kokkos_line;
    ASSERT_FALSE(omp_no.kokkos_line.empty()) << "the OpenMP plugin did not run the NO deck";
    ASSERT_FALSE(omp_yes.kokkos_line.empty()) << "the OpenMP plugin did not run the YES deck";
    EXPECT_TRUE(cpu_no.kokkos_line.empty());
    EXPECT_TRUE(cpu_yes.kokkos_line.empty());

    // The schedule: the plugin's counters against the marcher's. Under YES every active window
    // is one aligned cycle and no tail step, on both backends.
    EXPECT_GE(omp_no.n("kokkos.tail_steps"), 1u) << omp_no.kokkos_line;
    EXPECT_EQ(omp_no.n("kokkos.tail_steps"), cpu_no.n("n.tail_steps")) << omp_no.kokkos_line;
    EXPECT_EQ(omp_no.n("kokkos.macro_cycles"), cpu_no.n("n.macro_cycles")) << omp_no.kokkos_line;
    EXPECT_EQ(omp_yes.n("kokkos.tail_steps"), 0u) << omp_yes.kokkos_line;
    EXPECT_GE(omp_yes.n("kokkos.macro_cycles"), 1u) << omp_yes.kokkos_line;
    EXPECT_EQ(omp_yes.n("kokkos.macro_cycles"), cpu_yes.n("n.macro_cycles")) << omp_yes.kokkos_line;
    EXPECT_EQ(omp_yes.n("kokkos.align_cliffs"), cpu_yes.count("lts.align_cliffs"))
        << omp_yes.kokkos_line;
    EXPECT_EQ(omp_no.internal_steps, cpu_no.internal_steps);
    EXPECT_EQ(omp_yes.internal_steps, cpu_yes.internal_steps);

    // The state: bit for bit, under both settings. (On this two-cell deck both cells sit on
    // tier 0, so the aligned cycle's substeps are the tail's equal steps and YES ends where NO
    // does; the mixed-tier case is the GPU parity test's.)
    EXPECT_TRUE(sameBits(omp_no.depths, cpu_no.depths)) << "NO depths differ between omp and cpu";
    EXPECT_TRUE(sameBits(omp_no.heads, cpu_no.heads)) << "NO heads differ between omp and cpu";
    EXPECT_EQ(omp_no.volume, cpu_no.volume);
    EXPECT_TRUE(sameBits(omp_yes.depths, cpu_yes.depths))
        << "YES depths differ between omp and cpu";
    EXPECT_TRUE(sameBits(omp_yes.heads, cpu_yes.heads)) << "YES heads differ between omp and cpu";
    EXPECT_EQ(omp_yes.volume, cpu_yes.volume);
    EXPECT_LT(std::fabs(omp_yes.continuity), 0.1) << "2D continuity error (%) under YES on omp";
}
#endif

#ifdef OPENSWMM_WINDOW_ALIGN_RESULTS_FILE_TEST
// The results file records the key when it is NO (the non-default); a YES file keeps its layout.
TEST_F(LtsWindowAlignRun, ResultsFileRecordsTheKeyOnlyWhenOff) {
    for (const std::string align : {"YES", "NO"}) {
        const auto h5 = fs::absolute(kDir / ("results_" + align + ".h5"));
        fs::create_directories(kDir);
        fs::remove(h5);
        auto text = deck(6, align);
        text.replace(text.find("REPORT_2D        NO"), 19,
                     "REPORT_2D YES\nOUTPUT_FILE " + h5.string());
        const auto inp = write("results_" + align, text);
        const auto stem = inp.substr(0, inp.size() - 4);
        SWMM_Engine e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(e, inp.c_str(), (stem + ".rpt").c_str(), (stem + ".out").c_str(),
                                   nullptr),
                  SWMM_OK)
            << swmm_get_last_error_msg(e);
        ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK) << swmm_get_last_error_msg(e);
        ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK) << swmm_get_last_error_msg(e);
        double elapsed = 0;
        int status = SWMM_OK;
        while ((status = swmm_engine_step(e, &elapsed)) == SWMM_OK && elapsed > 0) {
        }
        EXPECT_EQ(status, SWMM_OK) << align;
        EXPECT_EQ(swmm_engine_end(e), SWMM_OK) << align;
        swmm_engine_close(e);
        swmm_engine_destroy(e);

        const hid_t file = H5Fopen(h5.string().c_str(), H5F_ACC_RDONLY, H5P_DEFAULT);
        ASSERT_GE(file, 0) << h5;
        const htri_t has = H5Aexists(file, "lts_window_align");
        if (align == "YES") {
            EXPECT_EQ(has, 0);
        } else {
            ASSERT_GT(has, 0);
            const hid_t attr = H5Aopen(file, "lts_window_align", H5P_DEFAULT);
            const hid_t type = H5Aget_type(attr);
            std::string value(H5Tget_size(type), '\0');
            EXPECT_GE(H5Aread(attr, type, value.data()), 0);
            EXPECT_STREQ(value.c_str(), "NO");
            H5Tclose(type);
            H5Aclose(attr);
        }
        H5Fclose(file);
    }
}
#endif

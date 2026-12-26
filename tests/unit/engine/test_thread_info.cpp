/**
 * @file      test_thread_info.cpp
 * @brief     Unit tests for the thread-capability query and the THREADS
 *        resolution rules (THREAD_LIMITS_AND_OVERSUBSCRIPTION_PLAN_2026-09-03).
 *
 * @details Covers:
 *   - swmm_get_thread_info(): sane hardware / OpenMP numbers.
 *   - threadinfo::resolveRequested / dwThreads / twoDThreads: 0 = auto,
 *     explicit N honoured, warnings on oversubscription and size gates.
 *   - swmm_get_effective_threads(): mirrors the engine's own resolution.
 *   - A full run with THREADS above the logical CPU count completes, emits
 *     the oversubscription warning, and produces results identical to
 *     THREADS = 1 (the any-thread-count contract).
 *
 * Artefacts are written under tests/output/thread_info (CLAUDE.md §4.1).
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_nodes.h>
#include <openswmm/engine/openswmm_links.h>

#include "core/ThreadInfo.hpp"

namespace fs = std::filesystem;
namespace ti = openswmm::threadinfo;

namespace {

const char* kDataDir = OPENSWMM_THREAD_TEST_DATA_DIR;

/**
 * @brief Form and attempt to create the reviewable thread-info evidence directory.
 *
 * Uses error_code overload and ignores filesystem errors. Does not change current directory or
 * create individual artifacts.
 * @return Owned OPENSWMM_THREAD_TEST_OUT_DIR/thread_info path even if directory creation fails.
 */
std::string outDir() {
    const std::string d = std::string(OPENSWMM_THREAD_TEST_OUT_DIR) + "/thread_info";
    std::error_code ec;
    fs::create_directories(d, ec);
    return d;
}

/**
 * @brief Copy Example1 with a requested THREADS option for capability tests.
 *
 * Nonfatally expects source open, then replaces lines beginning THREADS or inserts after the first
 * FLOW_ROUTING row. If neither anchor exists no THREADS row is added; later THREADS rows still
 * replace even after insertion. Does not parse numeric validity or preserve source line endings
 * exactly.
 *
 * @param[in] name Raw output stem below outDir; matching .inp may be overwritten.
 * @param[in] threads Requested integer copied verbatim into authored THREADS rows.
 * @return Owned destination filename, including after unchecked output failures.
 */
std::string writeVariant(const std::string& name, int threads) {
    std::ifstream in(std::string(kDataDir) + "/Example1.inp");
    EXPECT_TRUE(in.good()) << "cannot open the reference model";
    const std::string path = outDir() + "/" + name + ".inp";
    std::ofstream os(path);
    std::string line;
    bool wrote = false;
    while (std::getline(in, line)) {
        if (line.rfind("THREADS", 0) == 0) {
            os << "THREADS              " << threads << "\n";
            wrote = true;
        } else if (!wrote && line.rfind("FLOW_ROUTING", 0) == 0) {
            os << line << "\n";
            os << "THREADS              " << threads << "\n";
            wrote = true;
        } else {
            os << line << "\n";
        }
    }
    return path;
}

/**
 * @brief Search warning strings for a case-sensitive fragment.
 *
 * @param[in] w Borrowed warning vector, unchanged.
 * @param[in] needle Non-null substring; empty matches any existing entry.
 * @return True on a matching warning, false otherwise.
 */
bool hasWarningContaining(const std::vector<std::string>& w, const char* needle) {
    for (const auto& s : w)
        if (s.find(needle) != std::string::npos)
            return true;
    return false;
}

/**
 * @brief Copy public engine warning messages into owned storage.
 *
 * Does not clear warnings or retain borrowed C string pointers. Assumes indexed getters succeed; no
 * null/error handling is supplied here.
 *
 * @param[in] e Borrowed valid engine with stable warning count and non-null messages for each
 *     returned index.
 * @return Owned ordered warning vector.
 */
std::vector<std::string> engineWarnings(SWMM_Engine e) {
    std::vector<std::string> out;
    const int n = swmm_get_warning_count(e);
    for (int i = 0; i < n; ++i)
        out.emplace_back(swmm_get_warning_at(e, i));
    return out;
}

} // namespace

// ---------------------------------------------------------------------------
// Capability query
// ---------------------------------------------------------------------------

TEST(ThreadInfo, QueryReportsSaneNumbers) {
    SWMM_ThreadInfo info{};
    ASSERT_EQ(swmm_get_thread_info(&info), SWMM_OK);
    EXPECT_GE(info.logical_cpus, 1);
    EXPECT_GE(info.omp_max_threads, 1);
    EXPECT_TRUE(info.omp_available == 0 || info.omp_available == 1);
    EXPECT_GE(info.perf_cores, 0);
    EXPECT_GE(info.kokkos_omp_threads, 0);
    // Without OpenMP the runtime limit is 1 by definition; with it the
    // default limit can only be lowered by the environment / affinity.
    if (!info.omp_available)
        EXPECT_EQ(info.omp_max_threads, 1);
    EXPECT_EQ(swmm_get_thread_info(nullptr), SWMM_ERR_BADPARAM);
}

// ---------------------------------------------------------------------------
// Resolution rules
// ---------------------------------------------------------------------------

TEST(ThreadInfo, AutoUsesRuntimeLimitWithoutWarnings) {
    std::vector<std::string> w;
    EXPECT_EQ(ti::resolveRequested(0, "test", &w), ti::ompMaxThreads());
    EXPECT_TRUE(w.empty());
}

TEST(ThreadInfo, ExplicitWithinLimitIsHonouredSilently) {
    std::vector<std::string> w;
    EXPECT_EQ(ti::resolveRequested(1, "test", &w), 1);
    EXPECT_TRUE(w.empty()) << w.front();
}

TEST(ThreadInfo, ExplicitAboveLogicalIsHonouredAndWarned) {
    const int logical = ti::logicalCpus();
    ASSERT_GE(logical, 1);
    std::vector<std::string> w;
    const int req = logical + 3;
    EXPECT_EQ(ti::resolveRequested(req, "test", &w), req); // NOT clamped
    EXPECT_TRUE(hasWarningContaining(w, "logical processors"));
    EXPECT_TRUE(ti::isOversubscribed(req));
    EXPECT_FALSE(ti::isOversubscribed(logical));
}

// Deliberate oversubscription is honored (above), but only up to a ceiling:
// THREADS 2147483647 must not ask the runtime for a 2^31 team (fuzz F2).
TEST(ThreadInfo, ExplicitAboveCeilingIsLoweredAndWarned) {
    const int ceiling = ti::maxExplicitThreads();
    EXPECT_GE(ceiling, ti::kMaxThreadsUnknownCpus);
    EXPECT_GE(ceiling, ti::logicalCpus() * ti::kMaxThreadsPerLogicalCpu);

    std::vector<std::string> w;
    EXPECT_EQ(ti::resolveRequested(ceiling, "test", &w), ceiling);
    EXPECT_FALSE(hasWarningContaining(w, "ceiling"));

    for (const int req : {ceiling + 1, 1215752191, std::numeric_limits<int>::max()}) {
        std::vector<std::string> wc;
        EXPECT_EQ(ti::resolveRequested(req, "test", &wc), ceiling) << req;
        EXPECT_TRUE(hasWarningContaining(wc, "ceiling")) << req;
        EXPECT_EQ(ti::resolveRequested(req, "test", nullptr), ceiling) << req;
    }
}

namespace {
/**
 * @brief Set or remove a thread-test process environment variable.
 *
 * Ignores native status, mutates process-global state and does not preserve the old value. Tests
 * must serialize environment mutation and restore previous settings when required.
 *
 * @param[in] name Non-null valid variable name.
 * @param[in] value Non-null string sets/replaces its value; nullptr removes it. Empty also removes
 *     on Windows but stores empty on POSIX.
 */
void setEnvVar(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value ? value : "");
#else
    if (value)
        setenv(name, value, 1);
    else
        unsetenv(name);
#endif
}
} // namespace

// A host that runs the engine in-process (the GUI) declares the threads it
// keeps busy itself (OPENSWMM_HOST_RESERVED_THREADS). They count toward
// oversubscription, so the active spin-wait policy is not chosen for a team
// that only "fits" the machine on paper.
TEST(ThreadInfo, HostReservedThreadsCountTowardOversubscription) {
    const int logical = ti::logicalCpus();
    if (logical < 4)
        GTEST_SKIP() << "needs >= 4 logical CPUs";

    setEnvVar("OPENSWMM_HOST_RESERVED_THREADS", nullptr);
    EXPECT_EQ(ti::hostReservedThreads(), 0);
    EXPECT_FALSE(ti::isOversubscribed(logical - 2));
    EXPECT_TRUE(ti::isOversubscribed(logical + 1));

    setEnvVar("OPENSWMM_HOST_RESERVED_THREADS", "3");
    EXPECT_EQ(ti::hostReservedThreads(), 3);
    EXPECT_TRUE(ti::isOversubscribed(logical - 2));
    EXPECT_FALSE(ti::isOversubscribed(logical - 3));

    std::vector<std::string> warnings;
    EXPECT_EQ(ti::resolveRequested(logical - 2, "test", &warnings), logical - 2);
    ASSERT_FALSE(warnings.empty());
    bool named = false;
    for (const auto& w : warnings)
        named = named || w.find("host application reserves") != std::string::npos;
    EXPECT_TRUE(named);

    setEnvVar("OPENSWMM_HOST_RESERVED_THREADS", "garbage");
    EXPECT_EQ(ti::hostReservedThreads(), 0);
    setEnvVar("OPENSWMM_HOST_RESERVED_THREADS", nullptr);
}

// Compiling a model's distinct cross sections at load uses some of the cores even at the
// default THREADS 1: half of the performance cores (all logical CPUs where the platform does
// not report performance cores) left after the host's reservation, within OpenMP's maximum. A
// larger THREADS is used as given, THREADS 0 or less uses OpenMP's maximum, and the team never
// exceeds the sections or the explicit-request ceiling. The sections do not depend on it
// (test_section_compile_threads).
TEST(ThreadInfo, SectionCompileUsesHalfTheCoresAtTheDefault) {
    if (!ti::ompAvailable())
        GTEST_SKIP() << "needs OpenMP";
    const int cores = ti::perfCores() > 0 ? ti::perfCores() : ti::logicalCpus();
    if (cores < 4 || ti::ompMaxThreads() < 2)
        GTEST_SKIP() << "needs >= 4 cores and an OpenMP maximum >= 2";

    setEnvVar("OPENSWMM_HOST_RESERVED_THREADS", nullptr);
    const int half = std::min(cores / 2, ti::ompMaxThreads());
    EXPECT_GT(half, 1);
    EXPECT_EQ(ti::sectionCompileThreads(1, 1000), half);
    EXPECT_EQ(ti::sectionCompileThreads(1, 1), 1);
    EXPECT_EQ(ti::sectionCompileThreads(1, 2), std::min(2, half));
    EXPECT_EQ(ti::sectionCompileThreads(half + 3, 1000), half + 3);
    EXPECT_EQ(ti::sectionCompileThreads(0, 1000), std::min(1000, ti::ompMaxThreads()));
    EXPECT_EQ(ti::sectionCompileThreads(-1, 3), std::min(3, ti::ompMaxThreads()));
    EXPECT_EQ(ti::sectionCompileThreads(std::numeric_limits<int>::max(), 1 << 20),
              std::min(ti::maxExplicitThreads(), 1 << 20));

    // The host's reservation comes off before halving: all of them reserved leaves one.
    setEnvVar("OPENSWMM_HOST_RESERVED_THREADS", "2");
    EXPECT_EQ(ti::sectionCompileThreads(1, 1000),
              std::max(1, std::min((cores - 2) / 2, ti::ompMaxThreads())));
    setEnvVar("OPENSWMM_HOST_RESERVED_THREADS", std::to_string(cores).c_str());
    EXPECT_EQ(ti::sectionCompileThreads(1, 1000), 1);
    setEnvVar("OPENSWMM_HOST_RESERVED_THREADS", nullptr);
}

TEST(ThreadInfo, DwSizeGateReducesExplicitRequestWithWarning) {
    std::vector<std::string> w;
    // 40 conduits / 2000 per thread → cap 1.
    EXPECT_EQ(ti::dwThreads(4, 40, &w), 1);
    EXPECT_TRUE(hasWarningContaining(w, "conduits"));
    // A 1,015-conduit sewer network (Bellinge) ran 7x slower at 8 threads than
    // serial with the runtime's passive waiting: THREADS 8 must resolve to 1.
    w.clear();
    EXPECT_EQ(ti::dwThreads(8, 1015, &w), 1);
    EXPECT_TRUE(hasWarningContaining(w, "conduits"));
    // 8000 conduits → cap 4; a request of 4 within the machine passes.
    //
    // Silence needs BOTH gates open: enough logical processors, and an OpenMP
    // runtime limit that allows 4. resolveRequested warns on either bound
    // independently, and the second is not a property of the machine —
    // OMP_NUM_THREADS / OMP_THREAD_LIMIT / CPU affinity set it per process.
    // CI runs with OMP_NUM_THREADS=1, so on a 4-core runner logicalCpus() >= 4
    // held while the OpenMP limit was 1, and the "exceeds the OpenMP limit"
    // warning failed this w.empty() — a warning about the environment, not
    // about the conduit-count gate this test covers.
    w.clear();
    if (ti::logicalCpus() >= 4 && ti::ompMaxThreads() >= 4) {
        EXPECT_EQ(ti::dwThreads(4, 8000, &w), 4);
        EXPECT_TRUE(w.empty()) << w.front();
    }
}

TEST(ThreadInfo, DwAutoAppliesSizeGateAndStaysWithinRuntime) {
    std::vector<std::string> w;
    const int nt = ti::dwThreads(0, 100000, &w);
    EXPECT_GE(nt, 1);
    EXPECT_LE(nt, ti::ompMaxThreads());
    EXPECT_TRUE(w.empty());
    // Tiny model → serial regardless of hardware.
    EXPECT_EQ(ti::dwThreads(0, 10, &w), 1);
}

TEST(ThreadInfo, TwoDTriangleGate) {
    std::vector<std::string> w;
    EXPECT_EQ(ti::twoDThreads(4, 3, &w), 1); // 3 < 4*4
    EXPECT_TRUE(hasWarningContaining(w, "triangles"));
    w.clear();
    EXPECT_EQ(ti::twoDThreads(1, 3, &w), 1); // serial request: no warning
    EXPECT_TRUE(w.empty());
}

// THREADS 0 for the 2D marcher stops at the performance cores on Apple Silicon
// and uses all of them; elsewhere it is the runtime maximum.
TEST(ThreadInfo, TwoDAutoUsesEveryPerformanceCore) {
    std::vector<std::string> w;
    const int omp = ti::ompMaxThreads(), pcores = ti::perfCores();
    const int expected = pcores > 0 && omp > pcores ? pcores : omp;
    EXPECT_EQ(ti::twoDThreads(0, 1 << 24, &w), expected);
    EXPECT_TRUE(w.empty());
}

// ---------------------------------------------------------------------------
// Effective-thread query on a built model
// ---------------------------------------------------------------------------

TEST(ThreadInfo, EffectiveThreadsMirrorsRulesForSmallModel) {
    SWMM_Engine e = swmm_engine_new();
    ASSERT_NE(e, nullptr);
    ASSERT_EQ(swmm_node_add(e, "J1", SWMM_NODE_JUNCTION), SWMM_OK);
    ASSERT_EQ(swmm_node_add(e, "O1", SWMM_NODE_OUTFALL), SWMM_OK);
    ASSERT_EQ(swmm_link_add(e, "L1", SWMM_LINK_CONDUIT), SWMM_OK);
    ASSERT_EQ(swmm_options_set(e, "FLOW_ROUTING", "DYNWAVE"), SWMM_OK);

    int g = -1, dw = -1, td = -1;
    ASSERT_EQ(swmm_get_effective_threads(e, 8, &g, &dw, &td), SWMM_OK);
    EXPECT_EQ(g, 8);  // explicit request honoured for the general team
    EXPECT_EQ(dw, 1); // one conduit → size gate
    EXPECT_EQ(td, 0); // no 2D mesh

    ASSERT_EQ(swmm_get_effective_threads(e, 0, &g, &dw, &td), SWMM_OK);
    EXPECT_EQ(g, ti::ompMaxThreads());
    EXPECT_EQ(dw, 1);

    EXPECT_EQ(swmm_get_effective_threads(nullptr, 0, &g, &dw, &td), SWMM_ERR_BADPARAM);
    swmm_engine_destroy(e);
}

// ---------------------------------------------------------------------------
// Full run: oversubscribed THREADS completes, warns, and matches THREADS = 1
// ---------------------------------------------------------------------------

namespace {
struct RunResult {
    int err = 0;
    std::vector<std::string> warnings;
    std::string rptDigest; // continuity block of the .rpt, for comparison
};

/**
 * @brief Run a requested-thread variant and collect warnings/continuity report digest.
 *
 * Owns/closes/destroys engine, steps without a cap and still calls end/report after setup failure,
 * ignoring their statuses. Returns NOMEM on create refusal. Report reads have no separate status
 * and digest can be empty; does not compare variants or include timing lines.
 *
 * @param[in] name Safe variant name used by writeVariant and retained outDir artifacts.
 * @param[in] threads Requested thread count authored by writeVariant, not a guarantee of actual
 *     backend parallelism.
 * @return Owned first setup/step error, warnings and report lines from Flow Routing Continuity
 *     through the first Continuity Error line.
 */
RunResult runVariant(const std::string& name, int threads) {
    RunResult r;
    const std::string inp = writeVariant(name, threads);
    const std::string rpt = outDir() + "/" + name + ".rpt";
    const std::string out = outDir() + "/" + name + ".out";
    SWMM_Engine e = swmm_engine_create();
    if (!e) {
        r.err = SWMM_ERR_NOMEM;
        return r;
    }
    r.err = swmm_engine_open(e, inp.c_str(), rpt.c_str(), out.c_str(), nullptr);
    if (r.err == SWMM_OK)
        r.err = swmm_engine_initialize(e);
    if (r.err == SWMM_OK)
        r.err = swmm_engine_start(e, 1);
    if (r.err == SWMM_OK) {
        double elapsed = 0.0;
        do {
            r.err = swmm_engine_step(e, &elapsed);
        } while (elapsed > 0.0 && r.err == SWMM_OK);
    }
    swmm_engine_end(e);
    swmm_engine_report(e);
    r.warnings = engineWarnings(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    // Digest: every .rpt line from "Flow Routing Continuity" to the first
    // blank line after it (the volumes are what a thread-count regression
    // would perturb; timing lines are deliberately excluded).
    std::ifstream in(rpt);
    std::string line;
    bool capture = false;
    while (std::getline(in, line)) {
        if (line.find("Flow Routing Continuity") != std::string::npos)
            capture = true;
        if (capture) {
            if (line.find("Continuity Error") != std::string::npos) {
                r.rptDigest += line + "\n";
                break;
            }
            r.rptDigest += line + "\n";
        }
    }
    return r;
}
} // namespace

TEST(ThreadInfo, OversubscribedRunCompletesWarnsAndMatchesSerial) {
    const int logical = ti::logicalCpus();
    ASSERT_GE(logical, 1);

    const RunResult serial = runVariant("example1_threads_1", 1);
    ASSERT_EQ(serial.err, SWMM_OK);
    EXPECT_FALSE(hasWarningContaining(serial.warnings, "logical processors"));

    const RunResult over = runVariant("example1_threads_over", logical + 4);
    ASSERT_EQ(over.err, SWMM_OK);
    EXPECT_TRUE(hasWarningContaining(over.warnings, "logical processors"))
        << "expected the oversubscription warning";

    // Bit-identical continuity block: the thread count is timing-only.
    EXPECT_FALSE(serial.rptDigest.empty());
    EXPECT_EQ(over.rptDigest, serial.rptDigest);
}

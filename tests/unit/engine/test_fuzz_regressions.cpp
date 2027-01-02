/**
 * @file      test_fuzz_regressions.cpp
 * @brief     The decks under tests/fuzz/regressions, run through the public C
 *            API: each is a crash or hang that fuzz_inp_open found (#217) and
 *            must now be refused or run to completion.
 *
 * @details Covers:
 *   - 2d_missing_vertex.inp: a [2D_TRIANGLES] row that names a vertex
 *     [2D_VERTICES] never defined is refused before the topology build, which
 *     used to read past the vertex arrays.
 *   - threads_overflow.inp: THREADS 99999999999 is ERROR 211; atoi wrapped it
 *     to 1,215,752,191 threads and start-up hung asking OpenMP for that team.
 *   - threads_int_max.inp: THREADS 2147483647 is lowered to the machine's
 *     ceiling with a warning and the run completes.
 *
 * The third finding of #217, the OPENSWMM_PERF gate on the profiling
 * accumulators, is not checked here: the accumulators are header-inline
 * variables, so a test linked against the shared engine library reads its own
 * copies and cannot see the engine's. The nightly ThreadSanitizer run of
 * test_engine_concurrent is its guard.
 *
 * Outputs are written under tests/unit/engine/data/fuzz_regressions_out
 * (CLAUDE.md §4.1).
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <openswmm/engine/openswmm_engine.h>

namespace fs = std::filesystem;

namespace {

// tests/unit/engine -> tests/fuzz/regressions
const fs::path kDecks =
    (fs::path(__FILE__).parent_path().parent_path().parent_path() / "fuzz" / "regressions")
        .lexically_normal();
const fs::path kOut = fs::path(__FILE__).parent_path() / "data" / "fuzz_regressions_out";

std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

/// One engine opened on one regression deck; report and output take the deck's stem.
struct DeckRun {
    SWMM_Engine e = nullptr;
    int open_rc = SWMM_OK;
    fs::path rpt, out;

    explicit DeckRun(const char* deck) {
        fs::create_directories(kOut);
        const fs::path inp = kDecks / deck;
        rpt = kOut / fs::path(deck).replace_extension(".rpt");
        out = kOut / fs::path(deck).replace_extension(".out");
        std::error_code ec;
        fs::remove(rpt, ec);
        fs::remove(out, ec);
        e = swmm_engine_create();
        if (e)
            open_rc = swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(),
                                       out.string().c_str(), nullptr);
    }
    ~DeckRun() {
        if (e) {
            swmm_engine_close(e);
            swmm_engine_destroy(e);
        }
    }
    DeckRun(const DeckRun&) = delete;
    DeckRun& operator=(const DeckRun&) = delete;

    /// Every error the engine recorded, one per line, the last-error text first.
    std::string errors() const {
        std::string s;
        if (const char* m = swmm_get_last_error_msg(e); m && *m)
            s += std::string(m) + '\n';
        const int n = swmm_get_error_count(e);
        for (int i = 0; i < n; ++i)
            if (const char* m = swmm_get_error_at(e, i); m && *m)
                s += std::string(m) + '\n';
        return s;
    }

    /// initialize, start, step to the end, end, report; returns the first non-OK code.
    int runToEnd() {
        if (int rc = swmm_engine_initialize(e); rc != SWMM_OK)
            return rc;
        if (int rc = swmm_engine_start(e, 1); rc != SWMM_OK)
            return rc;
        double elapsed = 1.0;
        int rc = SWMM_OK;
        while ((rc = swmm_engine_step(e, &elapsed)) == SWMM_OK && elapsed > 0.0) {
        }
        if (rc != SWMM_OK)
            return rc;
        if (int rc_end = swmm_engine_end(e); rc_end != SWMM_OK)
            return rc_end;
        return swmm_engine_report(e);
    }
};

} // namespace

TEST(FuzzRegressions, UndefinedVertexIsRefusedBeforeTheTopologyBuild) {
    DeckRun r("2d_missing_vertex.inp");
    ASSERT_NE(r.e, nullptr);
    int rc = r.open_rc;
    if (rc == SWMM_OK)
        rc = swmm_engine_initialize(r.e);
    ASSERT_NE(rc, SWMM_OK);
    const std::string errors = r.errors();
    EXPECT_NE(errors.find("out-of-range vertex index 4"), std::string::npos) << errors;
    EXPECT_NE(errors.find("mesh has 4 vertices"), std::string::npos) << errors;
}

TEST(FuzzRegressions, ThreadsOutsideIntIsError211) {
    DeckRun r("threads_overflow.inp");
    ASSERT_NE(r.e, nullptr);
    ASSERT_NE(r.open_rc, SWMM_OK);
    const std::string errors = r.errors();
    EXPECT_NE(errors.find("ERROR 211"), std::string::npos) << errors;
    EXPECT_NE(errors.find("99999999999"), std::string::npos) << errors;
}

TEST(FuzzRegressions, ThreadsIntMaxIsLoweredToTheCeilingAndTheRunCompletes) {
    DeckRun r("threads_int_max.inp");
    ASSERT_NE(r.e, nullptr);
    ASSERT_EQ(r.open_rc, SWMM_OK) << r.errors();
    ASSERT_EQ(r.runToEnd(), SWMM_OK) << r.errors();
    const std::string report = slurp(r.rpt);
    // The report lists the warnings before the options block, unprefixed.
    EXPECT_NE(report.find("THREADS = 2147483647 is above this machine's ceiling of"),
              std::string::npos)
        << report.substr(0, 3000);
}

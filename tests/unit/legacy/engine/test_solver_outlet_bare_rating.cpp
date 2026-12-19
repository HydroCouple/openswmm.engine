/*
 *   test_solver_outlet_bare_rating.cpp
 *
 *   An [OUTLETS] row whose rating type has no qualifier (SWMM 5.0 style, a
 *   bare TABULAR or FUNCTIONAL) is depth-based (engine issue #238).
 *
 *   outlet_readParams looked for the qualifier with a second strtok and passed
 *   its NULL straight to strcomp, so legacy 5.3.0 segfaulted while reading the
 *   input (EPA 5.2.4, the frozen oracle, has the same three lines). Each deck
 *   has one TABULAR and one FUNCTIONAL outlet; the bare deck must run, and its
 *   binary output must match the deck that spells /DEPTH out.
 *
 *   Working directory is tests/unit/legacy/engine/data; the decks live in
 *   tests/unit/engine/data/outlet_bare_rating.
 */

#include <gtest/gtest.h>

#include <fstream>
#include <iterator>
#include <string>

#include "openswmm_solver.h"

#define OB "../../../engine/data/outlet_bare_rating/"

namespace {

std::string readAll(const char* path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

} // namespace

TEST(SolverOutletBareRating, BareTypeRunsAsDepthBased) {
    ASSERT_EQ(swmm_run(OB "outlet_bare.inp", OB "_bare_legacy.rpt", OB "_bare_legacy.out"), 0)
        << "a bare TABULAR / FUNCTIONAL outlet must read and run";
    ASSERT_EQ(swmm_run(OB "outlet_depth.inp", OB "_depth_legacy.rpt", OB "_depth_legacy.out"), 0);

    const std::string bare = readAll(OB "_bare_legacy.out");
    ASSERT_FALSE(bare.empty());
    EXPECT_TRUE(bare == readAll(OB "_depth_legacy.out"))
        << "a bare rating type must give the same results as /DEPTH";
}

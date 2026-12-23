/*
 *   test_solver_rdii_chunks.cpp
 *
 *   RDII rain chunks book the rain that fell over them, in their own month, on
 *   a grid that tiles every wet step (issue #279, SWMM 5 Lean finding 10). Each
 *   deck rains on 100 acres with R = 1, so the RDII volume by hand is rain
 *   depth x 100 / 12 acre-ft. Before the fix: a 600 s rain interval against a
 *   900 s WET_STEP gave 4.180 (hand 5.000); a chunk that straddles the end of
 *   a gage record took its start rate for the whole chunk, 7.500 (hand 6.667);
 *   the chunk that ends at midnight on the 1st took the new month's R, 5.208
 *   (hand 6.250). With a second unit hydrograph on the gage, the first chunk
 *   fix let that group's earlier reads zero the gage rate the first group used
 *   next, 4.167 (hand 5.000). An hour of rain from 01:00 on the second day of a
 *   run that starts on 12/31/1899 gave 10.312 (hand 10.000): the chunk cursor
 *   compared dates rounded two ways and took the 01:00 chunk a tick early
 *   (issue #344); the same storm from 01/01/2026 gave 10.000. The 6.0 engine is
 *   pinned on the same decks in tests/unit/engine/test_rdii_chunks.cpp.
 *
 *   Working directory is tests/unit/legacy/engine/data; the decks are shared
 *   with the 6.0 tests under tests/unit/engine/data.
 */

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "openswmm_solver.h"

#define D "../../../engine/data/rdii_chunks/"
#define OUT "../../../engine/data/rdii_chunks_out/"

namespace {

/* The routing continuity's RDII Inflow volume (acre-ft), or -1 if absent. */
double run_and_read(const std::string& name) {
    std::filesystem::create_directories(OUT);
    const std::string inp = D + name + ".inp";
    const std::string rpt = OUT + name + "_legacy.rpt";
    const std::string out = OUT + name + "_legacy.out";
    if (swmm_run(inp.c_str(), rpt.c_str(), out.c_str()) != 0)
        return -2.0;
    std::ifstream in(rpt);
    std::string line;
    while (std::getline(in, line)) {
        const auto at = line.find("RDII Inflow");
        if (at == std::string::npos)
            continue;
        // Skip the label's dot leader; the first number after it is the volume.
        std::istringstream rest(line.substr(line.find_first_not_of(". ", at + 11)));
        double volume = -1.0;
        rest >> volume;
        return volume;
    }
    return -1.0;
}

} // namespace

TEST(SolverRdiiChunks, IntervalThatDoesNotDivideTheWetStepKeepsTheVolume) {
    EXPECT_NEAR(run_and_read("grid"), 5.000, 0.002);
}

TEST(SolverRdiiChunks, DividingIntervalIsUnchanged) {
    EXPECT_NEAR(run_and_read("control"), 5.000, 0.002);
}

TEST(SolverRdiiChunks, ChunkStraddlingAGageRecordBooksTheRainThatFell) {
    EXPECT_NEAR(run_and_read("straddle"), 6.667, 0.002);
}

TEST(SolverRdiiChunks, ChunkEndingAtMonthBoundaryUsesItsOwnMonth) {
    EXPECT_NEAR(run_and_read("month"), 6.250, 0.002);
}

TEST(SolverRdiiChunks, SecondUnitHydrographOnTheGageKeepsTheFirstOnesRain) {
    EXPECT_NEAR(run_and_read("shared"), 5.000, 0.002);
}

TEST(SolverRdiiChunks, StormFromAStartOn18991231KeepsTheVolume) {
    EXPECT_NEAR(run_and_read("cursor_1899"), 10.000, 0.002);
}

TEST(SolverRdiiChunks, StormFromAStartOn20260101KeepsTheVolume) {
    EXPECT_NEAR(run_and_read("cursor_2026"), 10.000, 0.002);
}

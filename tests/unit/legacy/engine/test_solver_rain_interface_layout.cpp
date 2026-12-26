/*
 *   test_solver_rain_interface_layout.cpp
 *
 *   The binary rainfall interface file's layout (issue #15, USEPA #186).
 *
 *   rain.c documented the station-ID field as "(MAXMSG+1 (=80) bytes)" while
 *   MAXMSG has been 1024 since SWMM 5.2, so a file written to the comment did
 *   not read. The comment and the engine manual now give the layout the
 *   engine writes: a 10-byte stamp, a 4-byte gage count, 1037-byte gage
 *   headers (1025-byte NUL-terminated station ID, interval, start byte, end
 *   byte + 1) and 12-byte records (8-byte SWMM date, 4-byte float inches).
 *   This test writes a file with SAVE RAINFALL, reads it back field by field
 *   from that description, and then has the engine USE it, so the documented
 *   layout is the one both sides of the engine agree on.
 *
 *   Working directory is tests/unit/legacy/engine/data; the rain data file is
 *   shared with the 6.0 sentinel tests and given by absolute path because
 *   legacy resolves it against the working directory.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "openswmm_output.h"
#include "openswmm_solver.h"

#define ED "../../../engine/data/"

namespace {

const std::string kIface = std::filesystem::absolute("_rain_iface_layout.rif").generic_string();

std::string writeDeck(const char* name, const char* files_row) {
    const std::string rain = std::filesystem::absolute(ED "sentinel_rain.dat").generic_string();
    const std::string inp = std::string("_rain_iface_") + name + ".inp";
    std::ofstream f(inp);
    f << "[TITLE]\nIssue #15: rainfall interface file layout\n\n"
         "[OPTIONS]\nFLOW_UNITS CFS\nINFILTRATION HORTON\nFLOW_ROUTING KINWAVE\n"
         "START_DATE 01/01/2020\nSTART_TIME 00:00:00\nREPORT_START_DATE 01/01/2020\n"
         "REPORT_START_TIME 00:00:00\nEND_DATE 01/03/2020\nEND_TIME 00:00:00\n"
         "REPORT_STEP 01:00:00\nWET_STEP 00:15:00\nDRY_STEP 01:00:00\nROUTING_STEP 60\n"
         "THREADS 1\n\n"
         "[FILES]\n"
      << files_row << " RAINFALL \"" << kIface << "\"\n\n"
      << "[RAINGAGES]\nG1 INTENSITY 1:00 1.0 FILE \"" << rain << "\" STA1 IN\n\n"
      << "[SUBCATCHMENTS]\nS1 G1 O1 10 50 500 0.5 0\n\n"
         "[SUBAREAS]\nS1 0.01 0.1 0.05 0.05 25 OUTLET\n\n"
         "[INFILTRATION]\nS1 3 0.5 4 7 0\n\n"
         "[OUTFALLS]\nO1 0 FREE NO\n\n"
         "[REPORT]\nINPUT NO\nSUBCATCHMENTS ALL\nNODES NONE\nLINKS NONE\n";
    return inp;
}

std::vector<float> rainfallSeries(const std::string& out) {
    std::vector<float> t;
    SMO_Handle o = nullptr;
    if (SMO_init(&o) != 0 || SMO_open(o, out.c_str()) != 0) {
        ADD_FAILURE() << "cannot open " << out;
        return t;
    }
    int periods = 0;
    SMO_getTimes(o, SMO_numPeriods, &periods);
    float* series = nullptr;
    int len = 0;
    if (SMO_getSubcatchSeries(o, 0, SMO_rainfall_subcatch, 0, periods, &series, &len) == 0 &&
        series) {
        t.assign(series, series + len);
        SMO_free(reinterpret_cast<void**>(&series));
    }
    SMO_close(&o);
    return t;
}

template <class T> T readAt(const std::vector<unsigned char>& b, std::size_t at) {
    T v{};
    if (at + sizeof(T) > b.size()) {
        ADD_FAILURE() << "field at byte " << at << " runs past the file";
        return v;
    }
    std::memcpy(&v, b.data() + at, sizeof(T));
    return v;
}

} // namespace

TEST(SolverRainInterfaceLayout, SavedFileFollowsTheDocumentedLayout) {
    std::filesystem::remove(kIface);
    const std::string inp = writeDeck("save", "SAVE");
    const std::string rpt = inp + ".rpt", out = inp + ".out";
    ASSERT_EQ(swmm_run(inp.c_str(), rpt.c_str(), out.c_str()), 0);

    std::ifstream f(kIface, std::ios::binary);
    ASSERT_TRUE(f.is_open()) << kIface;
    std::vector<unsigned char> b((std::istreambuf_iterator<char>(f)),
                                 std::istreambuf_iterator<char>());

    // File stamp (10 bytes, no NUL) and the gage count.
    ASSERT_GE(b.size(), 14u);
    EXPECT_EQ(std::string(b.begin(), b.begin() + 10), "SWMM5-RAIN");
    const auto gages = readAt<std::int32_t>(b, 10);
    ASSERT_EQ(gages, 1);

    // One 1037-byte gage header at byte 14: 1025-byte station ID, then three ints.
    const std::size_t kHeader = 14, kIdBytes = 1025, kHeaderBytes = kIdBytes + 3 * 4;
    ASSERT_GE(b.size(), kHeader + kHeaderBytes);
    const char* id = reinterpret_cast<const char*>(b.data() + kHeader);
    EXPECT_EQ(std::string(id, std::strlen(id)), "STA1");
    EXPECT_LT(std::strlen(id), kIdBytes);
    const auto interval = readAt<std::int32_t>(b, kHeader + kIdBytes);
    const auto start = readAt<std::int32_t>(b, kHeader + kIdBytes + 4);
    const auto end = readAt<std::int32_t>(b, kHeader + kIdBytes + 8);
    EXPECT_EQ(interval, 3600);
    EXPECT_EQ(static_cast<std::size_t>(start), kHeader + kHeaderBytes)
        << "the first gage's records start right after the headers";

    // 12-byte records for the six non-zero hours of sentinel_rain.dat
    // (three on 1 Jan 2020, three on 2 Jan), and the end byte is one past the last.
    const std::size_t kRecord = 12;
    ASSERT_EQ(static_cast<std::size_t>(end - start), 6 * kRecord);
    ASSERT_EQ(b.size(), static_cast<std::size_t>(end));
    double prev = 0.0;
    for (int k = 0; k < 6; ++k) {
        const std::size_t at = static_cast<std::size_t>(start) + k * kRecord;
        const auto date = readAt<double>(b, at);
        const auto depth = readAt<float>(b, at + 8);
        EXPECT_FLOAT_EQ(depth, 0.5f) << "record " << k;
        // SWMM dates count days from 12/30/1899; 1 Jan 2020 is day 43831.
        EXPECT_EQ(std::floor(date), k < 3 ? 43831.0 : 43832.0) << "record " << k;
        if (k % 3 != 0)
            EXPECT_NEAR(date - prev, 3600.0 / 86400.0, 1e-9) << "record " << k;
        prev = date;
    }
}

TEST(SolverRainInterfaceLayout, EngineReadsBackWhatItWrote) {
    // A USE RAINFALL run from the saved file reproduces the SAVE run's
    // subcatchment rainfall series, so the layout read is the layout written.
    const std::string save = writeDeck("save", "SAVE");
    ASSERT_EQ(swmm_run(save.c_str(), (save + ".rpt").c_str(), (save + ".out").c_str()), 0);
    const std::string use = writeDeck("use", "USE");
    ASSERT_EQ(swmm_run(use.c_str(), (use + ".rpt").c_str(), (use + ".out").c_str()), 0);
    const auto a = rainfallSeries(save + ".out"), b = rainfallSeries(use + ".out");
    ASSERT_EQ(a.size(), 48u);
    ASSERT_EQ(a.size(), b.size());
    double total = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        EXPECT_FLOAT_EQ(a[i], b[i]) << "period " << i;
        total += a[i];
    }
    EXPECT_NEAR(total, 3.0, 1e-4) << "six hours at 0.5 in/h";
}

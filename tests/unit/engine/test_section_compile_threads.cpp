/**
 * @file test_section_compile_threads.cpp
 * @brief The resolver's compiled sections do not depend on how many threads compile them.
 *
 * Under XSECT_GEOMETRY EXACT the resolver compiles every distinct POLYGON section and every
 * distinct circle ahead of the loops that assign them to links, on threadinfo::
 * sectionCompileThreads() threads (half of the cores at THREADS 1). The same deck opened with
 * THREADS 1, 4 and 0 (every core) must give the sections of a one-thread compile (THREADS 1
 * with every core reserved for the host), field by field, in the same slots, with the same link
 * values and warnings. Writes its decks under tests/output/section_compile_threads.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_engine.h>

#include "core/SWMMEngine.hpp"
#include "core/SimulationContext.hpp"
#include "core/ThreadInfo.hpp"

namespace fs = std::filesystem;
using openswmm::chebsec::ChebSection;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kConduits = 48;

/// Sets (or, for nullptr, removes) an environment variable of this process.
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

fs::path outDir() {
    const fs::path dir = fs::path(OPENSWMM_FV_TEST_OUT_DIR) / "section_compile_threads";
    fs::create_directories(dir);
    return dir;
}

/// 48 conduits in series. The first 24 are POLYGONs over twelve curves (five to nine vertices,
/// every third with outward arcs), each curve used twice: once at scale 1, once at a scale of
/// its own, so 24 distinct sections. The rest are circles over eight diameters, three links each.
fs::path writeDeck(const std::string& name, int threads) {
    const fs::path path = outDir() / (name + ".inp");
    std::ofstream os(path);
    os.precision(17);
    os << "[OPTIONS]\nFLOW_UNITS           CFS\nFLOW_ROUTING         DYNWAVE\n"
          "XSECT_GEOMETRY       EXACT\nTHREADS              "
       << threads
       << "\nSTART_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
          "END_DATE             01/01/2026\nEND_TIME             00:10:00\n"
          "REPORT_STEP          00:05:00\nROUTING_STEP         5\nALLOW_PONDING        NO\n\n"
          "[JUNCTIONS]\n";
    for (int k = 0; k < kConduits; ++k)
        os << "J" << k << "  " << 100.0 - 0.2 * k << "  12.0  0  0  0\n";
    os << "\n[OUTFALLS]\nO1  " << 100.0 - 0.2 * kConduits << "  FREE  NO\n\n[CONDUITS]\n";
    for (int k = 0; k < kConduits; ++k) {
        const std::string to = k + 1 < kConduits ? "J" + std::to_string(k + 1) : "O1";
        os << "C" << k << "  J" << k << "  " << to << "  100.0  0.013  0  0  0\n";
    }
    os << "\n[XSECTIONS]\n";
    for (int k = 0; k < kConduits; ++k) {
        if (k < 24) {
            const int curve = k % 12;
            const double scale = k < 12 ? 1.0 : 1.0 + 0.05 * (curve + 1);
            os << "C" << k << "  POLYGON  " << scale << "  0  0  0  1  P" << curve << "\n";
        } else {
            os << "C" << k << "  CIRCULAR  " << 1.0 + 0.125 * (k % 8) << "  0  0  0  1\n";
        }
    }
    os << "\n[CURVES]\n";
    for (int c = 0; c < 12; ++c) {
        const int nv = 5 + c % 5;
        const double bulge = c % 3 == 0 ? 0.08 : 0.0;
        for (int i = 0; i < nv; ++i) {
            const double t = 2.0 * kPi * i / nv - 0.5 * kPi;
            os << "P" << c << (i == 0 ? "  XPOLYGON  " : "  ") << 2.0 * std::cos(t) << "  "
               << 2.0 + 2.0 * std::sin(t) << "  " << bulge << "\n";
        }
    }
    os << "\n[INFLOWS]\nJ0  FLOW  \"\"  FLOW  1.0  1.0  5.0\n\n[REPORT]\nINPUT  NO\nCONTROLS  NO\n";
    return path;
}

/// Every value of a compiled section and of the links that use it, as bits.
struct Snapshot {
    std::vector<std::uint64_t> bits;
    std::size_t sections = 0;
    std::size_t warnings = 0;

    void d(double v) {
        std::uint64_t u;
        std::memcpy(&u, &v, sizeof u);
        bits.push_back(u);
    }
    void i(long long v) { bits.push_back(static_cast<std::uint64_t>(v)); }

    void section(const ChebSection& s) {
        i(s.n_pieces), i(s.n_coef), i(s.is_open), i(s.n_srise), i(s.n_sfall), i(s.n_ycseg);
        for (double v : {s.y_full, s.w_max, s.yw_max, s.a_full, s.r_full, s.s_full, s.s_max,
                         s.a_max, s.s_peak, s.s_inv_q, s.yc_q_top, s.yc_inv_p, s.p_full})
            d(v);
        for (const auto& p : s.piece) {
            for (double v : {p.y_lo, p.y_hi, p.exp_lo, p.exp_hi, p.inv_span, p.a_lo, p.a_hi,
                             p.inv_span_a, p.rho_a})
                d(v);
            for (long long v :
                 {static_cast<long long>(p.inv_k), static_cast<long long>(p.inv_at_hi),
                  static_cast<long long>(p.n_a), static_cast<long long>(p.n_w),
                  static_cast<long long>(p.n_p), static_cast<long long>(p.n_i1),
                  static_cast<long long>(p.n_u), static_cast<long long>(p.off_a),
                  static_cast<long long>(p.off_w), static_cast<long long>(p.off_p),
                  static_cast<long long>(p.off_i1), static_cast<long long>(p.off_da),
                  static_cast<long long>(p.off_dp), static_cast<long long>(p.off_u)})
                i(v);
        }
        for (const auto* segs : {&s.sseg, &s.ycseg})
            for (const auto& g : *segs) {
                for (double v : {g.s0, g.f0, g.inv_df, g.u0, g.u1})
                    d(v);
                i(g.off), i(g.n), i(g.piece), i(g.map);
            }
        for (double c : s.coef)
            d(c);
    }
};

Snapshot load(const std::string& name, int threads) {
    Snapshot snap;
    const fs::path inp = writeDeck(name, threads);
    SWMM_Engine e = swmm_engine_create();
    EXPECT_NE(e, nullptr);
    if (!e)
        return snap;
    const fs::path dir = outDir();
    const int rc =
        swmm_engine_open(e, inp.string().c_str(), (dir / (name + ".rpt")).string().c_str(),
                         (dir / (name + ".out")).string().c_str(), nullptr);
    EXPECT_EQ(rc, SWMM_OK) << name;
    if (rc == SWMM_OK) {
        const auto& ctx = static_cast<const openswmm::SWMMEngine*>(e)->context();
        snap.sections = ctx.cheb_sections.size();
        snap.warnings = ctx.warnings.size();
        for (const auto& s : ctx.cheb_sections)
            snap.section(s);
        for (const auto& b : ctx.cheb_boundaries)
            for (const auto& el : b)
                for (double v : {el.x0, el.y0, el.x1, el.y1, el.cx, el.cy, el.radius, el.a0, el.a1})
                    snap.d(v);
        for (std::size_t j = 0; j < ctx.links.xsect_cheb_idx.size(); ++j) {
            snap.i(ctx.links.xsect_cheb_idx[j]);
            for (double v :
                 {ctx.links.xsect_y_full[j], ctx.links.xsect_a_full[j], ctx.links.xsect_r_full[j],
                  ctx.links.xsect_w_max[j], ctx.links.xsect_s_full[j], ctx.links.xsect_s_max[j]})
                snap.d(v);
        }
        swmm_engine_close(e);
    }
    swmm_engine_destroy(e);
    return snap;
}

} // namespace

TEST(SectionCompileThreads, SectionsDoNotDependOnThreads) {
    // Every core reserved for the host leaves the load one thread: the serial reference.
    setEnvVar("OPENSWMM_HOST_RESERVED_THREADS", "1000000");
    EXPECT_EQ(openswmm::threadinfo::sectionCompileThreads(1, 32), 1);
    const Snapshot serial = load("threads_1_serial", 1);
    setEnvVar("OPENSWMM_HOST_RESERVED_THREADS", nullptr);
    // 24 distinct POLYGONs and 8 distinct circles.
    ASSERT_EQ(serial.sections, 32u);
    for (const int threads : {1, 4, 0}) {
        const Snapshot par = load("threads_" + std::to_string(threads), threads);
        EXPECT_EQ(par.sections, serial.sections) << "THREADS " << threads;
        EXPECT_EQ(par.warnings, serial.warnings) << "THREADS " << threads;
        EXPECT_TRUE(par.bits == serial.bits) << "THREADS " << threads;
    }
}

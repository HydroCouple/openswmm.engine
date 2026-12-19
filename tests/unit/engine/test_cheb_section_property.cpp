/**
 * @file test_cheb_section_property.cpp
 * @brief Property test of the boundary compiler: random star polygons, random arc sections and
 *        random open channels that fromArcSpec accepts compile, and their compiled area, width and
 *        perimeter match the exact boundary integrals (evalExact, Green's theorem) at generic
 *        depths, while the compiled inverse y(A) returns a depth that carries the area asked for.
 *
 * The shapes come from std::mt19937_64's raw output (its sequence is fixed by the standard; the
 * library distributions are not), so every platform tests the same shapes. compile() may refuse a
 * shape only for capacity: more than kMaxPieces pieces (5) or a full coefficient pool (9). It may
 * never refuse one as NOT_MONOTONE (6): fromArcSpec has accepted it, so it is simple, and a simple
 * boundary's area never falls. A compiled shape leaves a piece without a compiled inverse u(A), to
 * the Newton solve, only when it has used every piece slot and cannot split it (#367).
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "hydraulics/ChebSection.hpp"
#include "hydraulics/XSectBoundary.hpp"

using namespace openswmm::chebsec;
using openswmm::xsboundary::BElem;
using openswmm::xsboundary::evalExact;
using openswmm::xsboundary::fromArcSpec;

namespace {

constexpr double kPi = 3.14159265358979323846;

/// Uniform on [0, 1) from the generator's raw 64 bits: the same on every platform.
double unit(std::mt19937_64& rng) {
    return static_cast<double>(rng() >> 11) * 0x1.0p-53;
}

struct Spec {
    std::vector<double> x, y, bulge;
};

std::string describe(const Spec& s) {
    std::string out;
    char buf[96];
    for (std::size_t i = 0; i < s.x.size(); ++i) {
        std::snprintf(buf, sizeof buf, " (%.17g, %.17g, %.17g)", s.x[i], s.y[i], s.bulge[i]);
        out += buf;
    }
    return out;
}

/// A star polygon about the origin: n vertices at sorted angles with radius 1 + 0.6 u, so no two
/// chords can cross; with @p arcs every edge bows out or in by a bulge of at most 0.25.
Spec starPolygon(std::mt19937_64& rng, int n, bool arcs) {
    std::vector<double> ang(static_cast<std::size_t>(n));
    for (double& a : ang)
        a = 2.0 * kPi * unit(rng);
    std::sort(ang.begin(), ang.end());
    Spec s;
    for (int i = 0; i < n; ++i) {
        const double r = 1.0 + 0.6 * unit(rng);
        s.x.push_back(r * std::cos(ang[static_cast<std::size_t>(i)]));
        s.y.push_back(r * std::sin(ang[static_cast<std::size_t>(i)]));
        s.bulge.push_back(arcs ? 0.5 * (unit(rng) - 0.5) : 0.0);
    }
    return s;
}

/// An open channel: a bed polyline with strictly increasing x from one bank at y = 4 to the other,
/// closed by the chord along the top that compile() treats as the free surface.
Spec bowl(std::mt19937_64& rng, int n) {
    Spec s;
    for (int i = 0; i < n; ++i) {
        const double f = static_cast<double>(i) / static_cast<double>(n - 1);
        const bool bank = (i == 0 || i + 1 == n);
        s.x.push_back(-2.0 + 4.0 * f + (bank ? 0.0 : 0.3 * (unit(rng) - 0.5)));
        s.y.push_back(bank ? 4.0 : 0.2 + 3.0 * unit(rng));
        s.bulge.push_back(0.0);
    }
    for (std::size_t i = 1; i < s.x.size(); ++i)
        if (s.x[i] <= s.x[i - 1])
            s.x[i] = s.x[i - 1] + 1.0e-3;
    return s;
}

/// Heights evalExact is not exact at: element ends and arc extremes.
std::vector<double> specialHeights(const std::vector<BElem>& elems) {
    std::vector<double> h;
    for (const auto& e : elems) {
        h.push_back(e.y0);
        h.push_back(e.y1);
        if (e.radius > 0.0) {
            h.push_back(e.cy + e.radius);
            h.push_back(e.cy - e.radius);
        }
    }
    return h;
}

bool nearAny(double y, const std::vector<double>& h, double tol) {
    for (double v : h)
        if (std::fabs(y - v) < tol)
            return true;
    return false;
}

struct Tally {
    int compiled = 0;
    int capacity = 0; ///< refused for pieces (5) or the coefficient pool (9)
    int pieces = 0;   ///< pieces of the compiled shapes
    int newton = 0;   ///< of those, pieces left without a compiled inverse (n_u == 0)
    int capped = 0;   ///< of those, pieces in a shape with no piece slot left
    double area = 0.0, width = 0.0, perim = 0.0, inv_area = 0.0, depth = 0.0;
};

/// Compiles @p s and compares 40 generic depths. Draws 40 numbers from @p rng only when the shape
/// compiled.
void check(const Spec& s, bool is_open, std::mt19937_64& rng, Tally& t, const char* what,
           int trial) {
    std::vector<BElem> elems;
    const bool arcs =
        std::any_of(s.bulge.begin(), s.bulge.end(), [](double b) { return b != 0.0; });
    if (fromArcSpec(s.x.data(), s.y.data(), arcs ? s.bulge.data() : nullptr,
                    static_cast<int>(s.x.size()), elems) != 0)
        return; // not a simple boundary: fromArcSpec's subject, not this test's
    ChebSection cs{};
    const int rc = compile(cs, elems.data(), static_cast<int>(elems.size()), is_open);
    if (rc == 5 || rc == 9) {
        ++t.capacity;
        return;
    }
    ASSERT_EQ(rc, 0) << what << " trial " << trial << ":" << describe(s);
    ++t.compiled;
    for (int p = 0; p < cs.n_pieces; ++p) {
        ++t.pieces;
        if (cs.piece[p].n_u == 0) {
            ++t.newton;
            if (cs.n_pieces == kMaxPieces) {
                ++t.capped;
                continue;
            }
            const ChebPiece& pc = cs.piece[p];
            ADD_FAILURE() << what << " trial " << trial << " piece " << p << " of " << cs.n_pieces
                          << " has no compiled inverse (inv_k " << int(pc.inv_k) << " at_hi "
                          << pc.inv_at_hi << " tags " << pc.exp_lo << "/" << pc.exp_hi << " y "
                          << pc.y_lo / cs.y_full << ".." << pc.y_hi / cs.y_full << " n_a " << pc.n_a
                          << "):" << describe(s);
        }
    }
    const auto special = specialHeights(elems);
    const double p_full = cs.a_full / cs.r_full;
    for (int k = 0; k < 40; ++k) {
        const double y = (0.02 + 0.96 * unit(rng)) * cs.y_full;
        if (nearAny(y, special, 1.0e-6 * cs.y_full))
            continue;
        const auto ex = evalExact(elems.data(), static_cast<int>(elems.size()), y);
        const double a = chebAofY(cs, y), w = chebWofY(cs, y), p = chebPofY(cs, y);
        t.area = std::max(t.area, std::fabs(a - ex.area) / cs.a_full);
        t.width = std::max(t.width, std::fabs(w - ex.width) / cs.w_max);
        t.perim = std::max(t.perim, std::fabs(p - ex.perim) / p_full);
        // Area, the conserved quantity, to the fit's tolerance. Width and perimeter catch a wrong
        // piece or map: a piece compile() keeps unresolved after its three splits carries them
        // to about 2e-6.
        EXPECT_NEAR(a, ex.area, 20.0 * kFitTol * cs.a_full)
            << what << " trial " << trial << " y/y_full " << y / cs.y_full;
        EXPECT_NEAR(w, ex.width, 1.0e-5 * cs.w_max)
            << what << " trial " << trial << " y/y_full " << y / cs.y_full;
        EXPECT_NEAR(p, ex.perim, 1.0e-5 * p_full)
            << what << " trial " << trial << " y/y_full " << y / cs.y_full;
        if (a > 1.0e-6 * cs.a_full) {
            // The depth y(A) returns must carry the area it was given; depth itself is then as
            // good as the width allows (dy = dA / W).
            const double yb = chebYofA(cs, a);
            const double miss = std::fabs(chebAofY(cs, yb) - a);
            t.inv_area = std::max(t.inv_area, miss / cs.a_full);
            t.depth = std::max(t.depth, std::fabs(yb - y) / cs.y_full);
            EXPECT_LE(miss, 50.0 * kFitTol * cs.a_full)
                << what << " trial " << trial << " y/y_full " << y / cs.y_full;
            EXPECT_LE(std::fabs(yb - y),
                      50.0 * kFitTol * cs.a_full / std::max(ex.width, 1.0e-9) + 1.0e-9 * cs.y_full)
                << what << " trial " << trial << " y/y_full " << y / cs.y_full;
        }
    }
}

void report(const char* what, const Tally& t) {
    std::printf("[cheb property] %s: %d compiled, %d refused for capacity, %d of %d pieces left to "
                "Newton (%d in shapes with every piece slot used); worst relative error A %.2e W "
                "%.2e P %.2e, A(y(A)) %.2e, y(A) %.2e\n",
                what, t.compiled, t.capacity, t.newton, t.pieces, t.capped, t.area, t.width,
                t.perim, t.inv_area, t.depth);
}

} // namespace

TEST(ChebSectionProperty, RandomPolygonsAndArcSectionsMatchGreensTheorem) {
    std::mt19937_64 rng(20261212ULL);
    Tally t;
    for (int trial = 0; trial < 240; ++trial) {
        const bool arcs = trial % 3 == 0;
        check(starPolygon(rng, 5 + trial % 12, arcs), false, rng, t, arcs ? "arcs" : "polygon",
              trial);
    }
    report("closed", t);
    EXPECT_GE(t.compiled, 180);
}

TEST(ChebSectionProperty, AnArcSectionPastTheOldCoefficientPoolCompiles) {
    // Trial 228 of the closed sequence above when the pool held 2048 coefficients: five vertices,
    // every edge an arc. It needs more than that, and compile() refused it with error 9.
    const Spec s{{0x1.49d687a4aa96cp-1, -0x1.5df24456ba949p-3, -0x1.6489fce63653ep-2,
                  -0x1.507ef82df4888p-1, -0x1.02637242bebbfp+0},
                 {0x1.71e7bf023697fp+0, 0x1.0100da9fdd447p+0, 0x1.46d7f09602c7bp+0,
                  0x1.5faafcb504774p+0, 0x1.5a19c2294c41cp-1},
                 {0x1.c0156ac39fe1ep-3, 0x1.06bf44ab2b55p-3, -0x1.92d0c4750558ap-3,
                  -0x1.8a88f8e0ed406p-3, 0x1.d775c9a8910fp-3}};
    std::mt19937_64 rng(228ULL);
    Tally t;
    check(s, false, rng, t, "arcs", 228);
    EXPECT_EQ(t.capacity, 0);
    EXPECT_EQ(t.compiled, 1);
}

TEST(ChebSectionProperty, RandomOpenChannelsMatchGreensTheorem) {
    std::mt19937_64 rng(4242ULL);
    Tally t;
    for (int trial = 0; trial < 120; ++trial)
        check(bowl(rng, 4 + trial % 9), true, rng, t, "open", trial);
    report("open", t);
    EXPECT_GE(t.compiled, 100);
}

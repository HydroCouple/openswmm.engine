// SPDX-License-Identifier: Apache-2.0
//
// Copyright 2026 Caleb Buahin
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/**
 * @file      test_portable_math.cpp
 * @brief     The portable exp/expm1/log/log1p/pow/cbrt/hypot/sin/cos: accuracy, special cases,
 *            portability.
 *
 * @details Four gates: every reference case (scripts/gen_portable_math_tables.py, 60-digit
 *   decimal) within 1 ulp; the C99 Annex F special values bit for bit against the system
 *   libm, and the ordinary arguments listed beside them within 2 ulp of it (libms disagree by
 *   an ulp at such points: glibc returns expm1(1) one ulp low, the UCRT expm1(-0.5)); a
 *   million pseudo-random arguments per function within 3 ulp of the system libm (both sides
 *   are within 1 ulp of the truth); and a hash of the results over a fixed sweep that every
 *   platform must reproduce, which is the point of the functions. The sweeps take their
 *   arguments from exact operations only: an argument made with the system exp differs by an
 *   ulp between libms, and pow(x, y) moves by about y ulp with it.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "math/PortableMath.hpp"
#include "math/PortableMathKernels.hpp"

namespace {

namespace pm = openswmm::pmath;

std::uint64_t bits(double d) {
    std::uint64_t u;
    std::memcpy(&u, &d, sizeof u);
    return u;
}

/// Doubles on one ordered integer line, so a difference counts ulps.
std::int64_t ordered(double d) {
    const std::uint64_t u = bits(d);
    return (u >> 63) ? -static_cast<std::int64_t>(u & 0x7fffffffffffffffULL)
                     : static_cast<std::int64_t>(u);
}

/// Distance in ulps; +-0 are equal, two nans are equal, a nan or an infinity against anything
/// else is far away.
double ulps(double a, double b) {
    if (std::isnan(a) && std::isnan(b))
        return 0.0;
    if (std::isnan(a) || std::isnan(b))
        return 1.0e300;
    if (a == b)
        return 0.0;
    if (std::isinf(a) || std::isinf(b))
        return 1.0e300;
    return std::fabs(static_cast<double>(ordered(a) - ordered(b)));
}

double parse(const std::string& s) {
    return std::strtod(s.c_str(), nullptr);
}

struct Case {
    std::string f;
    double x, y, expected;
};

std::vector<Case> referenceCases() {
    std::ifstream in(std::string(PORTABLE_MATH_DATA_DIR) + "/reference.tsv");
    std::vector<Case> out;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        std::istringstream row(line);
        std::string f, x, y, e;
        std::getline(row, f, '\t');
        std::getline(row, x, '\t');
        std::getline(row, y, '\t');
        std::getline(row, e, '\t');
        out.push_back({f, parse(x), y == "-" ? 0.0 : parse(y), parse(e)});
    }
    return out;
}

double call(const std::string& f, double x, double y) {
    if (f == "exp")
        return pm::exp(x);
    if (f == "expm1")
        return pm::expm1(x);
    if (f == "log")
        return pm::log(x);
    if (f == "log1p")
        return pm::log1p(x);
    if (f == "cbrt")
        return pm::cbrt(x);
    if (f == "hypot")
        return pm::hypot(x, y);
    if (f == "sin")
        return pm::sin(x);
    if (f == "cos")
        return pm::cos(x);
    return pm::pow(x, y);
}

double callStd(const std::string& f, double x, double y) {
    if (f == "exp")
        return std::exp(x);
    if (f == "expm1")
        return std::expm1(x);
    if (f == "log")
        return std::log(x);
    if (f == "log1p")
        return std::log1p(x);
    if (f == "cbrt")
        return std::cbrt(x);
    if (f == "hypot")
        return std::hypot(x, y);
    if (f == "sin")
        return std::sin(x);
    if (f == "cos")
        return std::cos(x);
    return std::pow(x, y);
}

/// xorshift64*: a fixed sequence on every platform.
struct Rng {
    std::uint64_t s = 0x9E3779B97F4A7C15ULL;
    std::uint64_t next() {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        return s * 0x2545F4914F6CDD1DULL;
    }
    double uniform() { return static_cast<double>(next() >> 11) * 0x1p-53; }
    double uniform(double lo, double hi) { return lo + (hi - lo) * uniform(); }
    /// Log-uniform over about [lo, hi) from one draw and exact operations only, a mantissa
    /// times a power of two. Made with the system exp and log, the arguments differed by an
    /// ulp between libms and the pow sweep gave four hashes on four platforms.
    double logUniform(double lo, double hi) {
        const std::uint64_t r = next();
        const int kmin = std::ilogb(lo), kmax = std::ilogb(hi);
        const int k =
            kmin + static_cast<int>((r & 0x7ff) % static_cast<std::uint64_t>(kmax - kmin + 1));
        return std::ldexp(1.0 + static_cast<double>(r >> 11) * 0x1p-53, k);
    }
};

} // namespace

TEST(PortableMath, ReferenceCasesWithinOneUlp) {
    const auto cases = referenceCases();
    ASSERT_GE(cases.size(), 2000u) << "reference.tsv missing or short";
    std::map<std::string, double> worst;
    std::map<std::string, int> count;
    for (const Case& c : cases) {
        const double got = call(c.f, c.x, c.y);
        const double d = ulps(got, c.expected);
        worst[c.f] = std::max(worst[c.f], d);
        ++count[c.f];
        EXPECT_LE(d, 1.0) << c.f << "(" << std::hexfloat << c.x << ", " << c.y << ") = " << got
                          << ", expected " << c.expected;
    }
    for (const auto& [f, w] : worst) {
        RecordProperty(f + "_max_ulp", std::to_string(w));
        std::cout << "  " << f << ": " << count[f] << " cases, max " << w << " ulp\n";
    }
}

TEST(PortableMath, ExactValues) {
    EXPECT_EQ(bits(pm::exp(0.0)), bits(1.0));
    EXPECT_EQ(bits(pm::exp(-0.0)), bits(1.0));
    EXPECT_EQ(bits(pm::expm1(0.0)), bits(0.0));
    EXPECT_EQ(bits(pm::expm1(-0.0)), bits(-0.0));
    EXPECT_EQ(bits(pm::log(1.0)), bits(0.0));
    EXPECT_EQ(bits(pm::log1p(0.0)), bits(0.0));
    EXPECT_EQ(bits(pm::log1p(-0.0)), bits(-0.0));
    EXPECT_EQ(pm::pow(4.0, 0.5), 2.0);
    EXPECT_EQ(pm::pow(9.0, 0.5), 3.0);
    EXPECT_EQ(pm::pow(2.0, 10.0), 1024.0);
    EXPECT_EQ(pm::pow(10.0, 2.0), 100.0);
    EXPECT_EQ(pm::pow(0.5, 2.0), 0.25);
    EXPECT_EQ(pm::pow(2.0, 1023.0), 0x1p1023);
    EXPECT_EQ(pm::pow(2.0, -1074.0), 0x1p-1074);
    EXPECT_EQ(pm::pow(0.5, 1074.0), 0x1p-1074);
    EXPECT_EQ(pm::pow(-2.0, 3.0), -8.0);
    EXPECT_EQ(pm::pow(-2.0, 2.0), 4.0);
    EXPECT_EQ(pm::exp(709.782712893384), 0x1.fffffffffff2ap+1023);
    EXPECT_EQ(pm::exp(709.79), std::numeric_limits<double>::infinity());
    EXPECT_EQ(pm::exp(-745.2), 0.0);
    EXPECT_EQ(pm::exp(-744.4400719213812), 0x1p-1074); // ln(2^-1074)
    EXPECT_EQ(pm::expm1(-37.5), -1.0);
    EXPECT_EQ(pm::expm1(-40.0), -1.0);
    EXPECT_EQ(pm::cbrt(8.0), 2.0);
    EXPECT_EQ(pm::cbrt(-27.0), -3.0);
    EXPECT_EQ(pm::cbrt(0.125), 0.5);
    EXPECT_EQ(pm::cbrt(1e-9), 1e-3);
    EXPECT_EQ(pm::cbrt(1000.0), 10.0);
    EXPECT_EQ(pm::hypot(3.0, 4.0), 5.0);
    EXPECT_EQ(pm::hypot(-5.0, 12.0), 13.0);
    EXPECT_EQ(pm::hypot(0x1p1000, 0x1p1000), 0x1p1000 * std::sqrt(2.0));
    EXPECT_EQ(pm::hypot(std::numeric_limits<double>::max(), 1.0),
              std::numeric_limits<double>::max());
    EXPECT_EQ(bits(pm::sin(0.0)), bits(0.0));
    EXPECT_EQ(bits(pm::sin(-0.0)), bits(-0.0));
    EXPECT_EQ(pm::cos(0.0), 1.0);
    EXPECT_EQ(pm::cos(-0.0), 1.0);
    EXPECT_EQ(pm::sin(0x1p-30), 0x1p-30); // below 2^-26 sin(x) rounds to x
    EXPECT_EQ(pm::cos(0x1p-30), 1.0);     // below 2^-27·√2 cos(x) rounds to 1
}

TEST(PortableMath, SpecialValuesMatchTheSystemLibm) {
    const double inf = std::numeric_limits<double>::infinity();
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double big = std::numeric_limits<double>::max();
    const double tiny = std::numeric_limits<double>::denorm_min();
    const double unary[] = {0.0,  -0.0,     1.0,   -1.0,   inf,       -inf, nan,
                            tiny, -tiny,    big,   -big,   0x1p-1022, 0.5,  2.0,
                            -0.5, 1.0e-300, 745.0, -745.0, -37.5,     710.0};
    // Zero, +-1 and infinity are settled by Annex F. An inexact result is a correctly rounded
    // or one-ulp-off double on either side (glibc returns expm1(1) and log1p(2) one ulp low,
    // the UCRT expm1(-0.5)), so those agree to 2 ulp.
    auto same = [](double a, double b, const std::string& what) {
        if (std::isnan(a) || std::isnan(b))
            EXPECT_TRUE(std::isnan(a) && std::isnan(b)) << what;
        else if (b == 0.0 || std::fabs(b) == 1.0 || std::isinf(b))
            EXPECT_EQ(bits(a), bits(b)) << what << " = " << a << " vs " << b;
        else
            EXPECT_LE(ulps(a, b), 2.0) << what << " = " << std::hexfloat << a << " vs " << b;
    };
    for (const char* f : {"exp", "expm1", "log", "log1p"})
        for (double x : unary) {
            std::ostringstream what;
            what << f << "(" << x << ")";
            same(call(f, x, 0.0), callStd(f, x, 0.0), what.str());
        }
    const double bases[] = {0.0,  -0.0, 1.0,   -1.0, inf,  -inf, nan,  2.0,      -2.0,     0.5,
                            -0.5, tiny, -tiny, big,  -big, 3.0,  -3.0, 1.0e-300, -1.0e-300};
    const double exponents[] = {0.0,      -0.0,   1.0,     -1.0,      inf,          -inf,
                                nan,      2.0,    -2.0,    3.0,       -3.0,         0.5,
                                -0.5,     1.5,    0x1p53,  -0x1p53,   0x1p53 + 2.0, 1.0e-70,
                                -1.0e-70, 1.0e20, -1.0e20, 1.0 / 3.0, 1023.0,       -1075.0};
    for (double x : bases)
        for (double y : exponents) {
            std::ostringstream what;
            what << "pm::pow(" << x << ", " << y << ")";
            same(pm::pow(x, y), std::pow(x, y), what.str());
        }
    for (double x : unary) {
        std::ostringstream what;
        what << "cbrt(" << x << ")";
        same(pm::cbrt(x), std::cbrt(x), what.str());
    }
    // hypot(±inf, nan) is +inf (Annex F); a nan with anything finite is nan; zeros give +0.
    const double sides[] = {0.0, -0.0, 1.0, -1.0, inf, -inf, nan, tiny, big, -big, 3.0, -4.0};
    for (double x : sides)
        for (double y : sides) {
            std::ostringstream what;
            what << "hypot(" << x << ", " << y << ")";
            same(pm::hypot(x, y), std::hypot(x, y), what.str());
        }
    // sin and cos: ±0, the subnormals and tiny values they return unchanged (or 1), and the
    // infinities and nan (nan). ±max takes the system libm by design (beyond 2^20·π/2), so it is
    // the same bits. Ordinary arguments are the reference cases' and the sweep's business.
    for (double x : {0.0, -0.0, inf, -inf, nan, tiny, -tiny, 0x1p-1022, 1.0e-300, big, -big})
        for (const char* f : {"sin", "cos"}) {
            std::ostringstream what;
            what << f << "(" << x << ")";
            same(call(f, x, 0.0), callStd(f, x, 0.0), what.str());
        }
}

TEST(PortableMath, RandomArgumentsNearTheSystemLibm) {
    Rng rng;
    constexpr int n = 1000000;
    std::map<std::string, double> worst;
    auto check = [&](const char* f, double x, double y) {
        const double d = ulps(call(f, x, y), callStd(f, x, y));
        worst[f] = std::max(worst[f], d);
        if (d > 3.0)
            ADD_FAILURE() << f << "(" << std::hexfloat << x << ", " << y << "): " << d
                          << " ulp from libm";
    };
    for (int i = 0; i < n; ++i) {
        check("exp", rng.uniform(-745.0, 709.7), 0.0);
        check("expm1",
              (i & 1) ? rng.uniform(-40.0, 40.0)
                      : ((i & 2) ? 1.0 : -1.0) * rng.logUniform(1.0e-18, 1.0),
              0.0);
        check("log", rng.logUniform(1.0e-308, 1.0e308), 0.0);
        check("log1p",
              (i & 1) ? rng.uniform(-1.0 + 1.0e-9, 1.0e6)
                      : ((i & 2) ? 1.0 : -1.0) * rng.logUniform(1.0e-18, 0.5),
              0.0);
        if (i & 1)
            check("pow", rng.logUniform(1.0e-5, 1.0e5), rng.uniform(-20.0, 20.0));
        else
            check("pow", 1.0 + ((i & 2) ? 1.0 : -1.0) * rng.logUniform(1.0e-15, 1.0e-2),
                  ((i & 4) ? 1.0 : -1.0) * rng.logUniform(1.0, 1.0e10));
    }
    // cbrt and hypot from their own stream, so the sweep above keeps its draws.
    Rng more;
    more.s = 0xD1B54A32D192ED03ULL;
    for (int i = 0; i < n; ++i) {
        check("cbrt", ((i & 1) ? 1.0 : -1.0) * more.logUniform(1.0e-300, 1.0e300), 0.0);
        check("hypot", more.uniform(-10.0, 10.0), more.logUniform(1.0e-8, 1.0e8));
    }
    // sin and cos from their own stream, up to 9π/4, where the libms agree with the truth to an
    // ulp. Beyond it Apple's x86-64 libm is up to 3 ulp from the port, which the reference cases
    // show within 1 ulp of the exact value up to 1.6e6.
    Rng trig;
    trig.s = 0xBF58476D1CE4E5B9ULL;
    for (int i = 0; i < n; ++i) {
        const double x = trig.uniform(-7.0685834705770345, 7.0685834705770345);
        check("sin", x, 0.0);
        check("cos", x, 0.0);
    }
    for (const auto& [f, w] : worst)
        std::cout << "  " << f << ": max " << w << " ulp from the system libm\n";
}

TEST(PortableMath, SameBitsOnEveryPlatform) {
    // FNV-1a over the result bits of a fixed sweep. The constants were taken on arm64 macOS;
    // Linux, Windows and x86-64 macOS must reproduce them, or the functions are not portable.
    // The arguments' own hash tells a sweep that differs (a test defect) from a function that
    // does.
    auto fnv = [](std::uint64_t h, double v) {
        std::uint64_t b = bits(v);
        for (int i = 0; i < 8; ++i) {
            h ^= b & 0xff;
            h *= 0x100000001b3ULL;
            b >>= 8;
        }
        return h;
    };
    Rng rng;
    std::uint64_t h_exp = 0xcbf29ce484222325ULL, h_expm1 = h_exp, h_log = h_exp, h_log1p = h_exp,
                  h_pow = h_exp, h_in = h_exp;
    for (int i = 0; i < 20000; ++i) {
        const double a = rng.uniform(-745.0, 709.7), b = rng.logUniform(1.0e-300, 1.0e300),
                     c = rng.uniform(-1.0 + 1.0e-6, 50.0), d = rng.logUniform(1.0e-4, 1.0e4),
                     e = rng.uniform(-40.0, 40.0);
        h_in = fnv(fnv(fnv(fnv(fnv(h_in, a), b), c), d), e);
        h_exp = fnv(h_exp, pm::exp(a));
        h_expm1 = fnv(h_expm1, pm::expm1(a / 20.0));
        h_log = fnv(h_log, pm::log(b));
        h_log1p = fnv(h_log1p, pm::log1p(c));
        h_pow = fnv(h_pow, pm::pow(d, e));
    }
    std::cout << std::hex << "  hashes: inputs " << h_in << " exp " << h_exp << " expm1 " << h_expm1
              << " log " << h_log << " log1p " << h_log1p << " pow " << h_pow << std::dec << "\n";
    const std::uint64_t kIn = PORTABLE_MATH_HASH_INPUTS, kExp = PORTABLE_MATH_HASH_EXP,
                        kExpm1 = PORTABLE_MATH_HASH_EXPM1, kLog = PORTABLE_MATH_HASH_LOG,
                        kLog1p = PORTABLE_MATH_HASH_LOG1P, kPow = PORTABLE_MATH_HASH_POW;
    EXPECT_EQ(h_in, kIn);
    EXPECT_EQ(h_exp, kExp);
    EXPECT_EQ(h_expm1, kExpm1);
    EXPECT_EQ(h_log, kLog);
    EXPECT_EQ(h_log1p, kLog1p);
    EXPECT_EQ(h_pow, kPow);

    // cbrt and hypot (2026-11-29), from their own stream so the hashes above keep their sweep:
    // the depths and speeds the 2D surface marcher sees and the whole range.
    Rng more;
    more.s = 0x94D049BB133111EBULL;
    std::uint64_t h_in2 = 0xcbf29ce484222325ULL, h_cbrt = h_in2, h_hypot = h_in2;
    for (int i = 0; i < 20000; ++i) {
        const double h = more.logUniform(1.0e-12, 1.0e2), w = more.logUniform(1.0e-300, 1.0e300),
                     u = more.uniform(-10.0, 10.0), v = more.logUniform(1.0e-8, 1.0e8);
        h_in2 = fnv(fnv(fnv(fnv(h_in2, h), w), u), v);
        h_cbrt = fnv(fnv(h_cbrt, pm::cbrt(h)), pm::cbrt(-w));
        h_hypot = fnv(h_hypot, pm::hypot(u, v));
    }
    std::cout << std::hex << "  hashes: inputs2 " << h_in2 << " cbrt " << h_cbrt << " hypot "
              << h_hypot << std::dec << "\n";
    EXPECT_EQ(h_in2, std::uint64_t(PORTABLE_MATH_HASH_INPUTS2));
    EXPECT_EQ(h_cbrt, std::uint64_t(PORTABLE_MATH_HASH_CBRT));
    EXPECT_EQ(h_hypot, std::uint64_t(PORTABLE_MATH_HASH_HYPOT));

    // sin and cos (2026-11-30), from their own stream: the medium range below 2^20·π/2, the
    // Coriolis half-step angles 0.5·dt·f and latitudes in radians. Finite results only: the nan
    // of sin(inf) is negative on x86 and positive on arm64. One draw per declarator: the two
    // operands of a product are evaluated in an unspecified order, and MSVC drew the second
    // first, so the Windows sweep had other arguments.
    Rng trig;
    trig.s = 0x2545F4914F6CDD1DULL;
    std::uint64_t h_in3 = 0xcbf29ce484222325ULL, h_sin = h_in3, h_cos = h_in3;
    for (int i = 0; i < 20000; ++i) {
        const double u = trig.uniform(-1.6e6, 1.6e6), g = trig.logUniform(1.0e-4, 120.0),
                     w = trig.uniform(-1.4584231711061317e-4, 1.4584231711061317e-4),
                     a = 0.5 * g * w, lat = trig.uniform(-90.0, 90.0) * 0.017453292519943295;
        h_in3 = fnv(fnv(fnv(h_in3, u), a), lat);
        h_sin = fnv(fnv(fnv(h_sin, pm::sin(u)), pm::sin(a)), pm::sin(lat));
        h_cos = fnv(fnv(fnv(h_cos, pm::cos(u)), pm::cos(a)), pm::cos(lat));
    }
    std::cout << std::hex << "  hashes: inputs3 " << h_in3 << " sin " << h_sin << " cos " << h_cos
              << std::dec << "\n";
    EXPECT_EQ(h_in3, std::uint64_t(PORTABLE_MATH_HASH_INPUTS3));
    EXPECT_EQ(h_sin, std::uint64_t(PORTABLE_MATH_HASH_SIN));
    EXPECT_EQ(h_cos, std::uint64_t(PORTABLE_MATH_HASH_COS));
}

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
 * @file      PortableMath.cpp
 * @brief     exp, expm1, log, log1p and pow in plain IEEE double arithmetic.
 *
 * @details Argument reduction and tables follow the ARM optimized-routines design:
 *   exp(x) = 2^(k/N) e^r with N = 128, k = round(N x / ln 2), |r| <= ln2 / 2N, 2^(k/N) from
 *   the table as 2^floor(k/N) times hi_i (1 + tail_i), and e^r - 1 as a degree-5 Taylor
 *   polynomial (truncation 5e-19). log(x) = k ln 2 + log(c_i) + log1p(r) with r = z/c_i - 1
 *   exact (1/c_i has at most nine significant bits, z is split so both partial products are
 *   exact), log(c_i) as a double-double from the table, the subinterval holding 1 using
 *   c = 1, and log1p(r) - r + r^2/2 as a degree-10 Taylor polynomial; the leading terms are
 *   tracked as hi + lo, so the pair is accurate to about 2^-67 relative, which pow needs
 *   because y log x is amplified by up to 745. pow = exp(y (hi + lo)) with the product split
 *   so the exponent's tail is carried into the reduction. expm1 and log1p reuse the cores with
 *   their leading terms exact.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "PortableMath.hpp"

#include <cstdint>
#include <cstring>
#include <limits>

#include "PortableMathTables.inc"

namespace openswmm::pmath {

namespace {

using namespace detail;

inline std::uint64_t asBits(double x) noexcept {
    std::uint64_t u;
    std::memcpy(&u, &x, sizeof u);
    return u;
}

inline double asDouble(std::uint64_t u) noexcept {
    double x;
    std::memcpy(&x, &u, sizeof x);
    return x;
}

/// Sign and exponent bits.
inline std::uint32_t top12(double x) noexcept {
    return static_cast<std::uint32_t>(asBits(x) >> 52);
}

constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr std::uint64_t kAbsMask = 0x7fffffffffffffffULL;

/// The quiet nan of an invalid operation.
inline double invalid(double x) noexcept {
    return (x - x) / (x - x);
}

// ---------------------------------------------------------------------------
// exp
// ---------------------------------------------------------------------------

/**
 * @brief Finish exp for 512 <= |x| < 1024, where the exponent of 2^k has left the field.
 * @param tmp   tail + e^r - 1 of the reduction.
 * @param sbits Bits of 2^k hi_i, with the exponent over- or underflowed by up to 460.
 * @param ki    The rounded N x / ln 2 as the shift trick leaves it (bit 31 set when k < 0).
 */
double expSpecial(double tmp, std::uint64_t sbits, std::uint64_t ki) noexcept {
    if ((ki & 0x80000000ULL) == 0) {
        // k > 0: the exponent of scale overflowed by at most 460.
        sbits -= 1009ULL << 52;
        const double scale = asDouble(sbits);
        return 0x1p1009 * (scale + scale * tmp);
    }
    // k < 0: the result may be subnormal.
    sbits += 1022ULL << 52;
    const double scale = asDouble(sbits);
    double y = scale + scale * tmp;
    if (y < 1.0) {
        // Round y to its final precision at 1.0 + y before scaling into the subnormal range,
        // so the result is rounded once; scaling the full-precision y would round it twice.
        double lo = scale - y + scale * tmp;
        const double hi = 1.0 + y;
        lo = 1.0 - hi + y + lo;
        y = (hi + lo) - 1.0;
        if (y == 0.0)
            y = 0.0; // not -0 from the subtraction
    }
    return 0x1p-1022 * y;
}

/**
 * @brief e^(x + xtail), negated when `negate` (pow's negative base with an odd exponent).
 * @param xtail The low part of a split argument, |xtail| <= |x| 2^-25; 0 for exp itself.
 */
double expInline(double x, double xtail, bool negate) noexcept {
    const std::uint32_t abstop = top12(x) & 0x7ff;
    bool special = false;
    // One unsigned compare: |x| < 2^-54 (0x3c9 is its exponent; smaller wraps), |x| >= 512
    // (exponent 0x408), inf or nan.
    if (abstop - 0x3c9u >= 0x408u - 0x3c9u) {
        if (abstop - 0x3c9u >= 0x80000000u) {
            // |x| < 2^-54: 1 + x rounds to 1.
            const double one = 1.0 + x;
            return negate ? -one : one;
        }
        if (abstop >= 0x409u) {
            // |x| >= 1024, inf or nan.
            if (asBits(x) == asBits(-kInf))
                return negate ? -0.0 : 0.0;
            if (abstop >= 0x7ffu) {
                const double r = 1.0 + x; // +inf, or the nan
                return negate ? -r : r;
            }
            if (asBits(x) >> 63)
                return negate ? -0.0 : 0.0; // certain underflow
            return negate ? -kInf : kInf;   // certain overflow
        }
        special = true; // 512 <= |x| < 1024
    }
    // exp(x) = 2^(k/N) e^r, k = round(N x / ln 2), |r| <= ln 2 / 2N.
    const double z = kInvLn2N * x;
    double kd = z + kShift; // the shift trick rounds to an integer in the low mantissa bits
    const std::uint64_t ki = asBits(kd);
    kd -= kShift;
    double r = x + kd * kNegLn2hiN + kd * kNegLn2loN; // kd * hi is exact, x - kd * hi too
    r += xtail;
    // 2^(k/N) = 2^floor(k/N) hi_i (1 + tail_i): the table holds hi_i with i << 45 taken off,
    // so adding ki << 45 lands the exponent and the index in one addition.
    const std::uint64_t idx = 2 * (ki % static_cast<std::uint64_t>(kTableSize));
    const std::uint64_t top = ki << (52 - kTableBits);
    const double tail = asDouble(kExpTable[idx]);
    const std::uint64_t sbits = kExpTable[idx + 1] + top;
    const double r2 = r * r;
    const double tmp = tail + r + r2 * (kExpC2 + r * kExpC3) + r2 * r2 * (kExpC4 + r * kExpC5);
    double y;
    if (special) {
        y = expSpecial(tmp, sbits, ki);
    } else {
        const double scale = asDouble(sbits);
        y = scale + scale * tmp;
    }
    return negate ? -y : y;
}

// ---------------------------------------------------------------------------
// log
// ---------------------------------------------------------------------------

struct LogDD {
    double hi;
    double lo;
};

/**
 * @brief log(x) as hi + lo for a positive normal x given by its bits.
 * @details Relative error of the pair about 2^-67. hi + lo rounded is log(x) within 0.52 ulp.
 */
LogDD logInline(std::uint64_t ix) noexcept {
    // x = 2^k z with z in [0x1.69555p-1, 0x1.69555p0); i indexes the 128 subintervals of z.
    const std::uint64_t tmp = ix - kLogOff;
    const int i = static_cast<int>((tmp >> (52 - kTableBits)) % kTableSize);
    const int k = static_cast<int>(static_cast<std::int64_t>(tmp) >> 52);
    const std::uint64_t iz = ix - (tmp & (0xfffULL << 52));
    const double z = asDouble(iz);
    const double kd = static_cast<double>(k);
    const double invc = kLogTable[i].invc;
    const double logc = kLogTable[i].logc;
    const double logctail = kLogTable[i].logctail;

    // r = z/c - 1 exactly: z split at bit 32 so that zhi * invc (30 bits), zlo * invc
    // (41 bits) and rhi * rhi (46 bits) are exact.
    const double zhi = asDouble((iz + (1ULL << 31)) & (~0ULL << 32));
    const double zlo = z - zhi;
    const double rhi = zhi * invc - 1.0;
    const double rlo = zlo * invc;
    const double r = rhi + rlo;

    // k ln 2 + log c + r as hi + lo: kd * kLn2hi is exact, logc is a multiple of 2^-43 so
    // t1 is exact, and t2's rounding is recovered in lo2.
    const double t1 = kd * kLn2hi + logc;
    const double t2 = t1 + r;
    const double lo1 = kd * kLn2lo + logctail;
    const double lo2 = t1 - t2 + r;

    // The -r^2/2 term: exact in rhi, with the cross and low parts in lo3.
    const double ar = -0.5 * r;
    const double arhi = -0.5 * rhi;
    const double arhi2 = rhi * arhi;
    const double hi = t2 + arhi2;
    const double lo3 = rlo * (ar + arhi);
    const double lo4 = t2 - hi + arhi2;

    // log1p(r) - r + r^2/2 = r^3 (1/3 - r/4 + ... - r^7/10): below 2^-67 of log x in all.
    const double r2 = r * r;
    const double r3 = r2 * r;
    const double p =
        r3 * (kLogA3 +
              r * (kLogA4 +
                   r * (kLogA5 +
                        r * (kLogA6 + r * (kLogA7 + r * (kLogA8 + r * (kLogA9 + r * kLogA10)))))));

    const double lo = lo1 + lo2 + lo3 + lo4 + p;
    const double y = hi + lo;
    return {y, hi - y + lo};
}

// ---------------------------------------------------------------------------
// pow helpers
// ---------------------------------------------------------------------------

/// 0 when y is not an integer, 1 when an odd integer, 2 when even (|y| >= 2^53 is even).
int checkint(std::uint64_t iy) noexcept {
    const int e = static_cast<int>((iy >> 52) & 0x7ff);
    if (e < 0x3ff)
        return 0;
    if (e > 0x3ff + 52)
        return 2;
    if (iy & ((1ULL << (0x3ff + 52 - e)) - 1))
        return 0;
    if (iy & (1ULL << (0x3ff + 52 - e)))
        return 1;
    return 2;
}

/// Zero, infinity or nan.
bool zeroInfNan(std::uint64_t i) noexcept {
    return 2 * i - 1 >= 2 * asBits(kInf) - 1;
}

} // namespace

// ---------------------------------------------------------------------------
// Public functions
// ---------------------------------------------------------------------------

double exp(double x) noexcept {
    return expInline(x, 0.0, false);
}

double expm1(double x) noexcept {
    const std::uint64_t ix = asBits(x);
    const std::uint32_t abstop = static_cast<std::uint32_t>(ix >> 52) & 0x7ff;
    if (abstop >= 0x7ffu)
        return ix == asBits(-kInf) ? -1.0 : x + x; // -inf, +inf, nan
    if (abstop < 0x3fbu) {
        // |x| < 2^-4: x + x^2 (1/2! + x/3! + ... + x^10/12!), the truncation below 2^-70.
        if (abstop < 0x3c9u)
            return x; // |x| < 2^-54, including +-0: x - x^2/2 rounds to x
        double q = kExpm1Q12;
        q = kExpm1Q11 + x * q;
        q = kExpm1Q10 + x * q;
        q = kExpm1Q9 + x * q;
        q = kExpm1Q8 + x * q;
        q = kExpm1Q7 + x * q;
        q = kExpm1Q6 + x * q;
        q = kExpm1Q5 + x * q;
        q = kExpm1Q4 + x * q;
        q = kExpm1Q3 + x * q;
        q = kExpm1Q2 + x * q;
        return x + (x * x) * q;
    }
    if (x > 709.0)
        return expInline(x, 0.0, false) - 1.0; // e^x >= 2^1023: the 1 is below its last bit
    if (x < -37.5)
        return -1.0; // e^x < 2^-54
    // -37.5 <= x <= 709, |x| >= 2^-4: the reduction of exp with the leading term as a pair.
    const double z = kInvLn2N * x;
    double kd = z + kShift;
    const std::uint64_t ki = asBits(kd);
    kd -= kShift;
    const double r = x + kd * kNegLn2hiN + kd * kNegLn2loN;
    const std::uint64_t idx = 2 * (ki % static_cast<std::uint64_t>(kTableSize));
    const std::uint64_t top = ki << (52 - kTableBits);
    const double tail = asDouble(kExpTable[idx]);
    const double scale = asDouble(kExpTable[idx + 1] + top);
    const double r2 = r * r;
    const double p = r + r2 * (kExpC2 + r * kExpC3) + r2 * r2 * (kExpC4 + r * kExpC5);
    // e^x - 1 = (scale - 1) + scale (tail + p) + scale tail p, the last below 2^-60 of the
    // result. scale - 1 is exact for scale in [1/2, 2^53); below 1/2 its rounding error e1 is
    // recovered (both partial sums are exact by Sterbenz) and added back, so the result is
    // rounded once.
    const double s1 = scale - 1.0;
    const double e1 = scale - (s1 + 1.0);
    return s1 + (e1 + scale * (tail + p));
}

double log(double x) noexcept {
    std::uint64_t ix = asBits(x);
    if (ix == asBits(1.0))
        return 0.0;
    // x below 2^-1022 (subnormal, zero or negative), inf or nan.
    if (ix - 0x0010000000000000ULL >= 0x7ff0000000000000ULL - 0x0010000000000000ULL) {
        if (2 * ix == 0)
            return -kInf; // +-0
        if (ix == asBits(kInf))
            return x;
        if ((ix >> 63) || 2 * ix >= 0xffe0000000000000ULL)
            return invalid(x); // negative, or nan
        // Subnormal: normalize and take the 2^52 out of k.
        ix = asBits(x * 0x1p52);
        ix -= 52ULL << 52;
    }
    const LogDD l = logInline(ix);
    return l.hi + l.lo;
}

double log1p(double x) noexcept {
    const std::uint64_t ix = asBits(x);
    const std::uint32_t abstop = static_cast<std::uint32_t>(ix >> 52) & 0x7ff;
    if (abstop >= 0x7ffu)
        return (ix >> 63) ? invalid(x) : x; // -inf and nan are nan, +inf is +inf
    if (x <= -1.0)
        return x == -1.0 ? -kInf : invalid(x);
    if (abstop < 0x3cau)
        return x; // |x| < 2^-53, including +-0: x - x^2/2 rounds to x
    // log(1 + x) = log(u) + log(1 + ulo/u) with u = 1 + x rounded and ulo its exact rounding
    // error; the second term is ulo/u to well below the last bit. u >= 2^-53 is normal.
    const double u = 1.0 + x;
    const double ulo = x - (u - 1.0);
    const LogDD l = logInline(asBits(u));
    return l.hi + (l.lo + ulo / u);
}

double pow(double x, double y) noexcept {
    std::uint64_t ix = asBits(x);
    const std::uint64_t iy = asBits(y);
    std::uint32_t topx = static_cast<std::uint32_t>(ix >> 52);
    const std::uint32_t topy = static_cast<std::uint32_t>(iy >> 52);
    bool negate = false;
    // x subnormal, zero, inf, nan or negative; or |y| < 2^-65, |y| >= 2^63, inf or nan.
    if (topx - 0x001u >= 0x7ffu - 0x001u || (topy & 0x7ff) - 0x3beu >= 0x43eu - 0x3beu) {
        if (zeroInfNan(iy)) {
            if (2 * iy == 0)
                return 1.0; // x^+-0 is 1, nan too
            if (ix == asBits(1.0))
                return 1.0; // 1^y is 1, nan too
            if (2 * ix > 2 * asBits(kInf) || 2 * iy > 2 * asBits(kInf))
                return x + y; // a nan
            if (2 * ix == 2 * asBits(1.0))
                return 1.0; // (+-1)^(+-inf) is 1
            if ((2 * ix < 2 * asBits(1.0)) == !(iy >> 63))
                return 0.0; // |x| < 1 to +inf, |x| > 1 to -inf
            return y * y;   // +inf
        }
        if (zeroInfNan(ix)) {
            double x2 = x * x;
            if ((ix >> 63) && checkint(iy) == 1)
                x2 = -x2; // (-0)^odd and (-inf)^odd keep the sign
            return (iy >> 63) ? 1.0 / x2 : x2;
        }
        // x and y are finite and nonzero here.
        if (ix >> 63) {
            const int yint = checkint(iy);
            if (yint == 0)
                return invalid(x); // a negative base takes an integer exponent only
            if (yint == 1)
                negate = true;
            ix &= kAbsMask;
            topx &= 0x7ff;
        }
        if ((topy & 0x7ff) - 0x3beu >= 0x43eu - 0x3beu) {
            // |y| < 2^-65 (the result is 1 to the last bit) or |y| >= 2^63 (certain overflow
            // or underflow); such a y is even or non-integer, so the sign is settled.
            if (ix == asBits(1.0))
                return 1.0;
            if ((topy & 0x7ff) < 0x3beu)
                return ix > asBits(1.0) ? 1.0 + y : 1.0 - y;
            if ((ix > asBits(1.0)) == (topy < 0x800u))
                return kInf; // |x| > 1 with y > 0, |x| < 1 with y < 0
            return 0.0;
        }
        if (topx == 0) {
            // Subnormal base: normalize and take the 2^52 out of k.
            ix = asBits(asDouble(ix) * 0x1p52);
            ix &= kAbsMask;
            ix -= 52ULL << 52;
        }
    }
    const LogDD l = logInline(ix);
    // y (hi + lo) as ehi + elo with yhi * lhi exact (26 bits each).
    const double yhi = asDouble(iy & (~0ULL << 27));
    const double ylo = y - yhi;
    const double lhi = asDouble(asBits(l.hi) & (~0ULL << 27));
    const double llo = l.hi - lhi + l.lo;
    const double ehi = yhi * lhi;
    const double elo = ylo * lhi + y * llo;
    return expInline(ehi, elo, negate);
}

} // namespace openswmm::pmath

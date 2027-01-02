// SPDX-License-Identifier: Apache-2.0 AND MIT AND SunPro
//
// Copyright 2026 Caleb Buahin (OpenSWMM adaptation)
// Portions Copyright © 2005-2020 Rich Felker, et al. (musl libc)
// Portions Copyright (C) 1993 by Sun Microsystems, Inc. (fdlibm, via FreeBSD msun)
//
// The OpenSWMM adaptation is licensed under the Apache License, Version 2.0 (the "License");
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
//
// The cbrt, hypot, sin and cos algorithms below are adapted from musl libc
// (https://musl.libc.org): src/math/cbrt.c (origin FreeBSD msun s_cbrt.c, Sun Microsystems,
// optimized by Bruce D. Evans), src/math/hypot.c (Rich Felker), src/math/sin.c and cos.c (origin
// FreeBSD s_sin.c and s_cos.c, Sun), src/math/__sin.c and __cos.c (origin FreeBSD k_sin.c and
// k_cos.c, Sun) and src/math/__rem_pio2.c (origin FreeBSD e_rem_pio2.c, Sun, optimized by Bruce
// D. Evans). musl's COPYRIGHT file licenses musl as a whole under the following MIT License:
//
//   Copyright © 2005-2020 Rich Felker, et al.
//
//   Permission is hereby granted, free of charge, to any person obtaining a copy of this
//   software and associated documentation files (the "Software"), to deal in the Software
//   without restriction, including without limitation the rights to use, copy, modify, merge,
//   publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons
//   to whom the Software is furnished to do so, subject to the following conditions:
//
//   The above copyright notice and this permission notice shall be included in all copies or
//   substantial portions of the Software.
//
//   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED,
//   INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR
//   PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE
//   FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
//   OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
//   DEALINGS IN THE SOFTWARE.
//
// The files of Sun origin named above carry this notice (the k_*.c and e_rem_pio2.c files read
// "SunSoft" for "SunPro"), which is preserved here:
//
//   Copyright (C) 1993 by Sun Microsystems, Inc. All rights reserved.
//   Developed at SunPro, a Sun Microsystems, Inc. business.
//   Permission to use, copy, modify, and distribute this
//   software is freely granted, provided that this notice
//   is preserved.

/**
 * @file      PortableMathKernels.hpp
 * @brief     Header-only portable cbrt, hypot, sin and cos, callable from the 2D kernels on host
 *            and device.
 *
 * @details Plain IEEE double arithmetic, no fused multiply-add (the engine builds with
 *   `-ffp-contract=off` / `/fp:precise`), no tables and no library calls but the correctly
 *   rounded `sqrt`, so the result depends on the input alone: the same bits on macOS, Linux,
 *   Windows, WebAssembly and the Kokkos OpenMP plugin. cbrt is within 0.667 ulp of the exact
 *   value and hypot, sin and cos within 1 ulp (musl's bounds). Unlike exp/log/pow
 *   (PortableMath.hpp, out of line with generated tables) these are inline so the surface kernels
 *   and the option headers that call them stay single-source across the engine, the device
 *   plugins and the tests.
 *
 *   sin and cos reduce the argument by π/2 with musl's medium Cody–Waite reduction, which covers
 *   |x| < 2^20·π/2 (about 1.65e6). Larger finite arguments need musl's Payne–Hanek reduction,
 *   which is not ported: they fall back to the system sin and cos and are not portable. The 2D
 *   callers (the Coriolis rotation, about 1e-4 rad per step, and the latitude, at most π/2) never
 *   come near.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com> (OpenSWMM adaptation)
 * @copyright Copyright (c) 2026 Caleb Buahin (OpenSWMM adaptation). Portions Copyright (c)
 *            2005-2020 Rich Felker, et al. (musl libc, MIT License) and Copyright (C) 1993 Sun
 *            Microsystems, Inc. (fdlibm); see the notices above and in NOTICE.
 * @license   Apache-2.0 (adaptation); MIT and the Sun fdlibm notice (adapted algorithms)
 */

#pragma once

#include <bit>
#include <cmath>
#include <cstdint>
#include <type_traits>

#if defined(__CUDACC__) || defined(__HIPCC__)
#define OPENSWMM_PMATH_KERNEL_FN __host__ __device__ inline
#else
#define OPENSWMM_PMATH_KERNEL_FN inline
#endif

namespace openswmm::pmath {

/**
 * @brief Portable cube root (musl/FreeBSD s_cbrt): within 0.667 ulp, odd, exact at ±0, ±inf, nan.
 * @param[in] x Any double.
 * @return cbrt(x) with the same bits on every IEEE double platform built without contraction.
 */
OPENSWMM_PMATH_KERNEL_FN double cbrt(double x) noexcept {
    constexpr std::uint32_t B1 = 715094163; // (1023 - 1023/3 - 0.03306235651) * 2^20
    constexpr std::uint32_t B2 = 696219795; // (1023 - 1023/3 - 54/3 - 0.03306235651) * 2^20
    // |1/cbrt(x) - p(x)| < 2^-23.5
    constexpr double P0 = 1.87595182427177009643, P1 = -1.88497979543377169875,
                     P2 = 1.621429720105354466140, P3 = -0.758397934778766047437,
                     P4 = 0.145996192886612446982;
    std::uint64_t ui = std::bit_cast<std::uint64_t>(x);
    std::uint32_t hx = static_cast<std::uint32_t>(ui >> 32) & 0x7fffffffu;
    if (hx >= 0x7ff00000u) // nan, inf
        return x + x;
    if (hx < 0x00100000u) { // zero or subnormal
        ui = std::bit_cast<std::uint64_t>(x * 0x1p54);
        hx = static_cast<std::uint32_t>(ui >> 32) & 0x7fffffffu;
        if (hx == 0)
            return x;
        hx = hx / 3 + B2;
    } else {
        hx = hx / 3 + B1;
    }
    ui &= 1ULL << 63;
    ui |= static_cast<std::uint64_t>(hx) << 32;
    double t = std::bit_cast<double>(ui);
    // A polynomial in r = t^3/x corrects t to about 23 bits.
    double r = (t * t) * (t / x);
    t = t * ((P0 + r * (P1 + r * P2)) + ((r * r) * r) * (P3 + r * P4));
    // Round t to 22 bits away from zero so t*t is exact, then one Newton step in double.
    ui = (std::bit_cast<std::uint64_t>(t) + 0x80000000ULL) & 0xffffffffc0000000ULL;
    t = std::bit_cast<double>(ui);
    const double s = t * t;
    r = x / s;
    const double w = t + t;
    r = (r - t) / (w + r);
    return t + t * r;
}

namespace detail {
/// x*x as hi + lo exactly (Dekker's split), for hypot. No fused multiply-add.
OPENSWMM_PMATH_KERNEL_FN void squareSplit(double x, double& hi, double& lo) noexcept {
    constexpr double kSplit = 0x1p27 + 1;
    const double xc = x * kSplit;
    const double xh = x - xc + xc;
    const double xl = x - xh;
    hi = x * x;
    lo = xh * xh - hi + 2 * xh * xl + xl * xl;
}
} // namespace detail

/**
 * @brief Portable hypot (musl): within 1 ulp, no intermediate overflow or underflow.
 * @param[in] x,y Any doubles.
 * @return sqrt(x² + y²) with the same bits on every IEEE double platform built without
 * contraction; hypot(±inf, nan) is +inf.
 */
OPENSWMM_PMATH_KERNEL_FN double hypot(double x, double y) noexcept {
    std::uint64_t ux = std::bit_cast<std::uint64_t>(x) & (~0ULL >> 1);
    std::uint64_t uy = std::bit_cast<std::uint64_t>(y) & (~0ULL >> 1);
    if (ux < uy) {
        const std::uint64_t swap = ux;
        ux = uy;
        uy = swap;
    }
    const int ex = static_cast<int>(ux >> 52), ey = static_cast<int>(uy >> 52);
    x = std::bit_cast<double>(ux);
    y = std::bit_cast<double>(uy);
    if (ey == 0x7ff)
        return y;
    if (ex == 0x7ff || uy == 0)
        return x;
    if (ex - ey > 64) // hypot ~= x + y*y/x/2, below half an ulp of x
        return x + y;
    double z = 1;
    if (ex > 0x3ff + 510) {
        z = 0x1p700;
        x *= 0x1p-700;
        y *= 0x1p-700;
    } else if (ey < 0x3ff - 450) {
        z = 0x1p-700;
        x *= 0x1p700;
        y *= 0x1p700;
    }
    double hx, lx, hy, ly;
    detail::squareSplit(x, hx, lx);
    detail::squareSplit(y, hy, ly);
    return z * std::sqrt(ly + lx + hy + hx);
}

namespace detail {
/// The high word of |x|, as musl's `GET_HIGH_WORD(ix, x); ix &= 0x7fffffff`.
OPENSWMM_PMATH_KERNEL_FN std::uint32_t absHighWord(double x) noexcept {
    return static_cast<std::uint32_t>(std::bit_cast<std::uint64_t>(x) >> 32) & 0x7fffffffu;
}

/// musl __sin: sin(x + y) for |x + y| <= about π/4, y the tail of a reduced argument; iy = 0
/// says y is zero.
OPENSWMM_PMATH_KERNEL_FN double sinKernel(double x, double y, int iy) noexcept {
    constexpr double S1 = -0x1.5555555555549p-3, S2 = 0x1.111111110f8a6p-7,
                     S3 = -0x1.a01a019c161d5p-13, S4 = 0x1.71de357b1fe7dp-19,
                     S5 = -0x1.ae5e68a2b9cebp-26, S6 = 0x1.5d93a5acfd57cp-33;
    const double z = x * x;
    const double w = z * z;
    const double r = S2 + z * (S3 + z * S4) + z * w * (S5 + z * S6);
    const double v = z * x;
    if (iy == 0)
        return x + v * (S1 + z * r);
    return x - ((z * (0.5 * y - v * r) - y) - v * S1);
}

/// musl __cos: cos(x + y) for |x + y| <= about π/4, y the tail of a reduced argument.
OPENSWMM_PMATH_KERNEL_FN double cosKernel(double x, double y) noexcept {
    constexpr double C1 = 0x1.555555555554cp-5, C2 = -0x1.6c16c16c15177p-10,
                     C3 = 0x1.a01a019cb159p-16, C4 = -0x1.27e4f809c52adp-22,
                     C5 = 0x1.1ee9ebdb4b1c4p-29, C6 = -0x1.8fae9be8838d4p-37;
    const double z = x * x;
    double w = z * z;
    const double r = z * (C1 + z * (C2 + z * C3)) + w * w * (C4 + z * (C5 + z * C6));
    const double hz = 0.5 * z;
    w = 1.0 - hz;
    return w + (((1.0 - w) - hz) + (z * r - x * y));
}

/// π/2 as pio2_1 (33 bits) + pio2_1t, and the further 33-bit splits musl's reduction uses.
inline constexpr double kPio2_1 = 0x1.921fb544p+0, kPio2_1t = 0x1.0b4611a626331p-34,
                        kPio2_2 = 0x1.0b4611a6p-34, kPio2_2t = 0x1.3198a2e037073p-69,
                        kPio2_3 = 0x1.3198a2ep-69, kPio2_3t = 0x1.b839a252049c1p-104;

/// x − n·π/2 for the small n of musl's fast paths: one round, good to 85 bits.
OPENSWMM_PMATH_KERNEL_FN int remPio2Near(double x, bool negative, int n, double& y0,
                                         double& y1) noexcept {
    const double m = n;
    if (!negative) {
        const double z = x - m * kPio2_1;
        y0 = z - m * kPio2_1t;
        y1 = (z - y0) - m * kPio2_1t;
        return n;
    }
    const double z = x + m * kPio2_1;
    y0 = z + m * kPio2_1t;
    y1 = (z - y0) + m * kPio2_1t;
    return -n;
}

/// musl __rem_pio2 for |x| < 2^20·π/2: x = n·π/2 + y0 + y1 with |y0 + y1| <= about π/4,
/// returns n. Finite larger arguments are the callers' to handle (not ported).
OPENSWMM_PMATH_KERNEL_FN int remPio2(double x, double& y0, double& y1) noexcept {
    constexpr double kToInt = 0x1.8p52, kPio4 = 0x1.921fb54442d18p-1,
                     kInvPio2 = 0x1.45f306dc9c883p-1;
    const bool negative = (std::bit_cast<std::uint64_t>(x) >> 63) != 0;
    const std::uint32_t ix = absHighWord(x);
    // Near ±π/2, ±π, ±3π/2 and ±2π one round cancels too much: those take the medium path.
    const bool nearMultiple = (ix <= 0x400f6a7au && (ix & 0xfffffu) == 0x921fbu) ||
                              ix == 0x4012d97cu || ix == 0x401921fbu;
    if (!nearMultiple) {
        if (ix <= 0x4002d97cu) // |x| ~<= 3π/4
            return remPio2Near(x, negative, 1, y0, y1);
        if (ix <= 0x400f6a7au) // |x| ~<= 5π/4
            return remPio2Near(x, negative, 2, y0, y1);
        if (ix <= 0x4015fdbcu) // |x| ~<= 7π/4
            return remPio2Near(x, negative, 3, y0, y1);
        if (ix <= 0x401c463bu) // |x| ~<= 9π/4
            return remPio2Near(x, negative, 4, y0, y1);
    }
    // Medium: n = rint(x/(π/2)), then x − n·π/2 in one, two or three rounds (85, 118, 151 bits).
    double fn = x * kInvPio2 + kToInt - kToInt;
    int n = static_cast<std::int32_t>(fn);
    double r = x - fn * kPio2_1;
    double w = fn * kPio2_1t;
    if (r - w < -kPio4) { // only under directed rounding
        --n;
        fn = fn - 1;
        r = x - fn * kPio2_1;
        w = fn * kPio2_1t;
    } else if (r - w > kPio4) {
        ++n;
        fn = fn + 1;
        r = x - fn * kPio2_1;
        w = fn * kPio2_1t;
    }
    y0 = r - w;
    const int ex = static_cast<int>(ix >> 20);
    int ey = static_cast<int>(std::bit_cast<std::uint64_t>(y0) >> 52) & 0x7ff;
    if (ex - ey > 16) {
        double t = r;
        w = fn * kPio2_2;
        r = t - w;
        w = fn * kPio2_2t - ((t - r) - w);
        y0 = r - w;
        ey = static_cast<int>(std::bit_cast<std::uint64_t>(y0) >> 52) & 0x7ff;
        if (ex - ey > 49) {
            t = r;
            w = fn * kPio2_3;
            r = t - w;
            w = fn * kPio2_3t - ((t - r) - w);
            y0 = r - w;
        }
    }
    y1 = (r - y0) - w;
    return n;
}
} // namespace detail

/**
 * @brief Portable sine (musl): within 1 ulp, odd, exact at ±0; nan for ±inf and nan.
 * @param[in] x Any double; |x| >= 2^20·π/2 falls back to the system sin (see the file header).
 * @return sin(x) with the same bits on every IEEE double platform built without contraction.
 */
OPENSWMM_PMATH_KERNEL_FN double sin(double x) noexcept {
    const std::uint32_t ix = detail::absHighWord(x);
    if (ix <= 0x3fe921fbu) {  // |x| ~<= π/4
        if (ix < 0x3e500000u) // |x| < 2^-26: sin(x) rounds to x
            return x;
        return detail::sinKernel(x, 0.0, 0);
    }
    if (ix >= 0x7ff00000u) // inf, nan
        return x - x;
    if (ix >= 0x413921fbu) // |x| >= 2^20·π/2: Payne–Hanek, not ported
        return std::sin(x);
    double y0, y1;
    switch (static_cast<unsigned>(detail::remPio2(x, y0, y1)) & 3u) {
    case 0:
        return detail::sinKernel(y0, y1, 1);
    case 1:
        return detail::cosKernel(y0, y1);
    case 2:
        return -detail::sinKernel(y0, y1, 1);
    default:
        return -detail::cosKernel(y0, y1);
    }
}

/**
 * @brief Portable cosine (musl): within 1 ulp, even, cos(±0) = 1; nan for ±inf and nan.
 * @param[in] x Any double; |x| >= 2^20·π/2 falls back to the system cos (see the file header).
 * @return cos(x) with the same bits on every IEEE double platform built without contraction.
 */
OPENSWMM_PMATH_KERNEL_FN double cos(double x) noexcept {
    const std::uint32_t ix = detail::absHighWord(x);
    if (ix <= 0x3fe921fbu) {  // |x| ~<= π/4
        if (ix < 0x3e46a09eu) // |x| < 2^-27·√2: cos(x) rounds to 1
            return 1.0;
        return detail::cosKernel(x, 0.0);
    }
    if (ix >= 0x7ff00000u) // inf, nan
        return x - x;
    if (ix >= 0x413921fbu) // |x| >= 2^20·π/2: Payne–Hanek, not ported
        return std::cos(x);
    double y0, y1;
    switch (static_cast<unsigned>(detail::remPio2(x, y0, y1)) & 3u) {
    case 0:
        return detail::cosKernel(y0, y1);
    case 1:
        return -detail::sinKernel(y0, y1, 1);
    case 2:
        return -detail::cosKernel(y0, y1);
    default:
        return detail::sinKernel(y0, y1, 1);
    }
}

/**
 * @brief cbrt for a kernel's `Real`: the portable function for double, the system one otherwise.
 *
 * The 2D surface kernels are templates on `Real`; the Metal window instantiates them with float
 * and keeps its own single-precision arithmetic, so only the double instantiation (the CPU
 * marcher, the Kokkos OpenMP plugin, the Metal worker's double CPU control) is made portable.
 */
template <class Real> OPENSWMM_PMATH_KERNEL_FN Real kernelCbrt(Real x) noexcept {
    if constexpr (std::is_same_v<Real, double>)
        return cbrt(x);
    else
        return std::cbrt(x);
}

/// hypot for a kernel's `Real`; see kernelCbrt().
template <class Real> OPENSWMM_PMATH_KERNEL_FN Real kernelHypot(Real x, Real y) noexcept {
    if constexpr (std::is_same_v<Real, double>)
        return hypot(x, y);
    else
        return std::hypot(x, y);
}

} // namespace openswmm::pmath

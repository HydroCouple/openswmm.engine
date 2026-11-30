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
//
// The cbrt and hypot algorithms below are adapted from musl libc (src/math/cbrt.c, which derives
// from FreeBSD's s_cbrt.c, and src/math/hypot.c):
//
//   Copyright © 2005-2020 Rich Felker, et al. Permission is hereby granted, free of charge, to any
//   person obtaining a copy of this software and associated documentation files (the
//   "Software"), to deal in the Software without restriction, including without limitation the
//   rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the
//   Software, and to permit persons to whom the Software is furnished to do so, subject to the
//   following conditions: The above copyright notice and this permission notice shall be included
//   in all copies or substantial portions of the Software. THE SOFTWARE IS PROVIDED "AS IS",
//   WITHOUT WARRANTY OF ANY KIND.
//
//   Copyright (C) 1993 by Sun Microsystems, Inc. All rights reserved. Developed at SunPro, a Sun
//   Microsystems, Inc. business. Permission to use, copy, modify, and distribute this software is
//   freely granted, provided that this notice is preserved.

/**
 * @file      PortableMathKernels.hpp
 * @brief     Header-only portable cbrt and hypot, callable from the 2D kernels on host and device.
 *
 * @details Plain IEEE double arithmetic, no fused multiply-add (the engine builds with
 *   `-ffp-contract=off` / `/fp:precise`), no tables and no library calls but the correctly
 *   rounded `sqrt`, so the result depends on the input alone: the same bits on macOS, Linux,
 *   Windows, WebAssembly and the Kokkos OpenMP plugin. cbrt is within 0.667 ulp of the exact
 *   value and hypot within 1 ulp (musl's bounds). Unlike exp/log/pow (PortableMath.hpp, out of
 *   line with generated tables) these two are inline so the surface kernels that call them stay
 *   single-source across the CPU marcher and the device plugins.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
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

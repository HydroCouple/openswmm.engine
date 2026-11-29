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
 * @file      Math2D.hpp
 * @brief     The exp, expm1, log, log1p and pow the 2D subsurface calls.
 *
 * @details With the CMake option `OPENSWMM_PORTABLE_2D_MATH` (ON by default since
 *   2026-11-29) these are the portable functions of math/PortableMath.hpp, which give the same
 *   bits on every platform, so the subsurface's own arithmetic is one result on macOS, Linux,
 *   Windows and WebAssembly. A 2D run is not yet: the surface marcher (Manning's cbrt, hypot),
 *   2D quality and heat still call the system libm. With the option OFF they are the system libm's, which are the faster where
 *   they use the hardware fused multiply-add that portability forbids: Apple's and glibc's
 *   portable log, log1p and pow cost 1.5 to 1.9 times as much per call and a sigma-column
 *   aquifer deck runs 1.2 to 1.5 times longer (2026-11-28, M1 Max, one thread). The two
 *   choices differ in the last bit only; both are within 1 ulp of the exact value.
 *
 *   Only the 2D subsurface calls through here. The 1D hydrology and hydraulics call the system
 *   libm directly: their results are bit-identical to the legacy engine on the same platform.
 *
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#pragma once

#include <cmath>

#if OPENSWMM_PORTABLE_2D_MATH
#include "math/PortableMath.hpp"
#endif

namespace openswmm::twoD::libm {

#if OPENSWMM_PORTABLE_2D_MATH
using openswmm::pmath::exp;
using openswmm::pmath::expm1;
using openswmm::pmath::log;
using openswmm::pmath::log1p;
using openswmm::pmath::pow;
#else
inline double exp(double x) noexcept {
    return std::exp(x);
}
inline double expm1(double x) noexcept {
    return std::expm1(x);
}
inline double log(double x) noexcept {
    return std::log(x);
}
inline double log1p(double x) noexcept {
    return std::log1p(x);
}
inline double pow(double x, double y) noexcept {
    return std::pow(x, y);
}
#endif

} // namespace openswmm::twoD::libm

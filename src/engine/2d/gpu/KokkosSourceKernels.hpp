// SPDX-License-Identifier: Apache-2.0

/**
 * @file      KokkosSourceKernels.hpp
 * @brief     Kokkos kernels for explicit surface water source preparation.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#pragma once
#include <Kokkos_Core.hpp>

namespace openswmm::twoD::gpu {
// Water-only counterpart of ExplicitInertialSolver::prepareCellSources.
// Input volume has already received face transfers; depth is the pre-source
// depth, as on the CPU. All returned transfers are volumes, not rates. Templates on the real
// type: the plugin uses double, the FP32 Metal worker float.
template <class Real> struct SourceBudgetT {
    Real volume, infiltration, evaporation, coupling;
    bool applied;
    // What the transport rows mix and debit with (KokkosSpeciesKernels.hpp): accepted rain m3,
    // the signed coupling request m3, the water the sinks shared and their satisfaction ratio.
    Real rain, coupling_request, available, scale;
};
using SourceBudget = SourceBudgetT<double>;
/**
 * @brief Apply the cubic wet/dry ramp to a held nonnegative sink demand.
 * @param[in] rate Finite sink rate m/s; nonpositive returns zero.
 * @param[in] h Finite pre-source cell depth m; nonpositive returns zero.
 * @param[in] dry Finite positive dry-depth threshold m; at/above it the full rate applies.
 * @return Effective sink rate m/s, using rate*t*t*(3-2*t) below the threshold. This computes no
 * volume budget by itself; no general finite/threshold validation occurs. Pure host/device math.
 */
template <class Real> KOKKOS_INLINE_FUNCTION Real sourceSink(Real rate, Real h, Real dry) {
    if (rate <= Real(0.0) || h <= Real(0.0))
        return Real(0.0);
    if (h >= dry)
        return rate;
    const Real t = h / dry;
    return rate * t * t * (Real(3.0) - Real(2.0) * t);
}
/**
 * @brief Compute a donor-limited water-only cell source update without mutating device arrays.
 * @param[in] volume Finite cell water m3 after face transfers; positive part is used with
 * incoming sources, except the no-source fast path returns volume unchanged.
 * @param[in] h Finite pre-source depth m used for evaporation/infiltration wet/dry ramps.
 * @param[in] area Finite positive cell area m2.
 * @param[in] dt Finite nonnegative source interval s.
 * @param[in] dry Finite positive dry-depth ramp threshold m.
 * @param[in] rain_rate Finite rainfall m/s; negative rainfall contributes zero.
 * @param[in] coupling_rate Finite signed coupling m/s, positive into the surface.
 * @param[in] infil_rate Finite held infiltration demand m/s, negative treated as zero.
 * @param[in] evap_rate Finite held evaporation demand m/s, negative treated as zero.
 * @return SourceBudget by value: final water m3, nonnegative actual infiltration/evaporation m3,
 * signed actual coupling m3 and applied flag. If every integrated transfer is zero,
 * applied=false; otherwise sinks and outgoing coupling share one availability scale against
 * volume plus inflows.
 * @note No general shape/finite validation, allocation, ownership transfer or state booking
 * occurs. Caller writes returned budgets/receipts once; quality/thermal paired transfers are
 * handled outside this water-only kernel. Intended inputs keep all products finite and volume
 * nonnegative.
 */
template <class Real>
KOKKOS_INLINE_FUNCTION SourceBudgetT<Real>
sourceBudget(Real volume, Real h, Real area, Real dt, Real dry, Real rain_rate, Real coupling_rate,
             Real infil_rate, Real evap_rate) {
    const Real adt = area * dt;
    const Real rain = (rain_rate > Real(0.0) ? rain_rate : Real(0.0)) * adt;
    const Real coupling = coupling_rate * adt;
    const Real inf = sourceSink(infil_rate, h, dry) * adt;
    const Real evap = sourceSink(evap_rate, h, dry) * adt;
    if (rain == Real(0.0) && coupling == Real(0.0) && inf == Real(0.0) && evap == Real(0.0))
        return {volume,    Real(0.0), Real(0.0), Real(0.0), false,
                Real(0.0), Real(0.0), Real(0.0), Real(1.0)};
    const Real incoming = rain + (coupling > Real(0.0) ? coupling : Real(0.0));
    const Real available = volume + incoming > Real(0.0) ? volume + incoming : Real(0.0);
    const Real out = coupling < Real(0.0) ? -coupling : Real(0.0);
    const Real requested = inf + evap + out;
    const Real scale =
        requested > available && requested > Real(0.0) ? available / requested : Real(1.0);
    return {requested >= available ? Real(0.0) : available - requested,
            inf * scale,
            evap * scale,
            (coupling > Real(0.0) ? coupling : Real(0.0)) - out * scale,
            true,
            rain,
            coupling,
            available,
            scale};
}
} // namespace openswmm::twoD::gpu

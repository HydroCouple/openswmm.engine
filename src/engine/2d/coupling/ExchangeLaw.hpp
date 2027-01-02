/**
 * @file      ExchangeLaw.hpp
 * @brief     Regime-aware 1D↔2D exchange law (COUPLING_LAW WEIR_ORIFICE):
 *        free / submerged weir and orifice, surface→sewer and sewer→surface.
 *
 * @details Pure functions of the two heads and a point's geometry and
 *          coefficients — no mesh, no SimulationContext — so the CPU marcher,
 *          the Kokkos solver and a HydroCouple component evaluate one law.
 *          Header-only and host/device callable (KOKKOS_INLINE_FUNCTION when
 *          Kokkos is included first).
 *
 *          SI throughout; heads and the crest in the 2D metre frame.
 *          Sign: Q > 0 drains 2D→1D, Q < 0 spills 1D→2D.
 *
 *          h_s = max(0, h2 − z) is the surface depth over the crest z.
 *
 *          Surface → sewer (h2 > h1, h_s > 0):
 *            free weir        Qf = ⅔ C_w  L_w √(2g) h_s φ(h_s)          (h1 ≤ z)
 *            submerged weir   Qs =   C_sw L_w √(2g) h_s φ(h2 − h1)      (h1 > z)
 *            orifice          free Of = C_oi A_o √(2g) φ(h_s), submerged
 *                             Os = C_oi A_o √(2g) φ(h2 − h1)
 *          The free and submerged forms blend over the band of sewer heads
 *          h1 ∈ [z − ε, z] with the Hermite smoothstep, ε the regularization
 *          head below: the weir is drowned once the sewer head reaches the
 *          crest, since a manhole full to its rim passes no free nappe
 *          (Rubinato et al. 2017 measured their h_p = Z_crest row as a
 *          submerged weir, about a fifth of the free rate: 0.22 measured,
 *          0.20 by their Eq. 1 with their coefficients), and it is free once the
 *          sewer head stands ε below the crest. Up to the crest the submerged
 *          forms take the crest as their downstream level, h2 − z, and over
 *          the ε/4 above it they ease onto the sewer head through the C¹ clip
 *          c(x) = x·S(4x/ε) of x = h1 − z, so Q never rises with the sewer
 *          head, never falls with the surface head, and is C¹ at the crest
 *          and at both band edges whatever C_sw is (the paper gives C_sw per
 *          regime; with C_sw = ⅔ C_w the two weir forms agree at h1 = z).
 *          The weir and the orifice then combine through
 *          the p-norm minimum (the limiting control governs):
 *            Q = (Qw^−p + Qo^−p)^(−1/p),  p = 16  (≤ min, 4.3 % under at Qw = Qo)
 *
 *          Sewer → surface (h1 > h2, h1 > z), orifice:
 *            Q = −C_oo A_o √(2g) [(1 − S) φ(h1 − z) + S φ(h1 − h2)],
 *          S the smoothstep of σ_out = (h2 − z)/(h1 − z) over [0, σ_band]:
 *          a dry surface (h2 ≤ z) discharges against the crest, a wet one
 *          against its own head, C¹ across h2 = z.
 *
 *          φ is the C¹-regularised square root (φ(x) = √x for x ≥ ε, a
 *          quadratic with finite slope below) that bounds the sensitivity as
 *          the heads meet. ε is a parameter: 0.02 m at field scale, scaled
 *          with the structure for a laboratory rig.
 *
 *          The functions and structs are templates on the real type: the
 *          engine uses double (Geometry, Coefficients, Result), the FP32 Metal
 *          worker float.
 *
 * @see plans/1D2D_FINE_SCALE_COUPLING_PLAN_2026-10-19.md §3 and §0R (R1–R6)
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_2D_EXCHANGE_LAW_HPP
#define OPENSWMM_ENGINE_2D_EXCHANGE_LAW_HPP

#include <cmath>
#include <type_traits>

#include "../../core/Constants.hpp"

#if defined(KOKKOS_INLINE_FUNCTION)
#define OPENSWMM_EXCHANGE_HD KOKKOS_INLINE_FUNCTION
#else
#define OPENSWMM_EXCHANGE_HD inline
#endif

namespace openswmm::twoD::exchange {

constexpr double kSigmaBand = 0.1; ///< submergence blend width

/// A coupling point's structure, SI.
template <class Real> struct GeometryT {
    Real z_crest = Real(0.0); ///< crest / rim elevation (m, 2D frame)
    Real l_weir = Real(0.0);  ///< weir crest length (m)
    Real a_orif = Real(0.0);  ///< orifice / open area (m²)
};
using Geometry = GeometryT<double>;

/// Discharge coefficients and the φ regularisation head.
template <class Real> struct CoefficientsT {
    Real c_w = Real(0.540);  ///< free weir
    Real c_sw = Real(0.360); ///< submerged weir
    Real c_oi = Real(0.167); ///< orifice, surface → sewer
    Real c_oo = Real(0.160); ///< orifice, sewer → surface
    Real h_eps = Real(0.02); ///< φ regularization head (m)
};
using Coefficients = CoefficientsT<double>;

/**
 * @brief C¹-regularised √x: √x for x ≥ ε, (3/(2√ε))x − x²/(2ε^{3/2}) below.
 *
 * @param[in] x Finite head difference in m; nonpositive values return zero.
 * @param[in] eps Finite strictly positive regularization head, m.
 * @return Regularized square root in sqrt(m).
 * @note Pure host/device scalar evaluation; invalid eps is not checked.
 */
template <class Real> OPENSWMM_EXCHANGE_HD Real phi(Real x, Real eps) {
    if (!(x > Real(0.0)))
        return Real(0.0);
    if (x >= eps)
        return std::sqrt(x);
    const Real inv_sqrt_e = Real(1.0) / std::sqrt(eps);
    return (Real(1.5) * inv_sqrt_e) * x - (Real(0.5) * inv_sqrt_e / eps) * x * x;
}

/**
 * @brief dφ/dx (finite at 0).
 *
 * @param[in] x Finite head difference in m; nonpositive values use the positive-side
 * regularization derivative at zero.
 * @param[in] eps Finite strictly positive regularization head, m.
 * @return Positive-side derivative in 1/sqrt(m); for x <= 0 this is not the derivative of the
 * clamped negative branch.
 * @note Pure host/device scalar evaluation; invalid eps is not checked.
 */
template <class Real> OPENSWMM_EXCHANGE_HD Real dphi(Real x, Real eps) {
    if (!(x > Real(0.0)))
        return Real(1.5) / std::sqrt(eps);
    if (x >= eps)
        return Real(0.5) / std::sqrt(x);
    const Real inv_sqrt_e = Real(1.0) / std::sqrt(eps);
    return Real(1.5) * inv_sqrt_e - (inv_sqrt_e / eps) * x;
}

/**
 * @brief Hermite smoothstep of t clamped to [0, 1].
 *
 * @param[in] t Finite dimensionless blend coordinate; clamped to [0,1].
 * @return Dimensionless Hermite blend in [0,1], with zero slope at both endpoints.
 * @note Pure host/device calculation with no retained state.
 */
template <class Real> OPENSWMM_EXCHANGE_HD Real smoothstep(Real t) {
    t = t < Real(0.0) ? Real(0.0) : (t > Real(1.0) ? Real(1.0) : t);
    return t * t * (Real(3.0) - Real(2.0) * t);
}

/**
 * @brief C¹ clip of x at zero from below: 0 for x ≤ 0, x·smoothstep(x/eps) over (0, eps), x beyond.
 *
 * @param[in] x Finite head above the crest, m.
 * @param[in] eps Strictly positive clip width, m.
 * @return Nondecreasing value in [0, x], with zero slope at 0 and unit slope from eps on.
 * @note Pure host/device calculation with no retained state.
 */
template <class Real> OPENSWMM_EXCHANGE_HD Real softclip(Real x, Real eps) {
    if (!(x > Real(0.0)))
        return Real(0.0);
    if (x >= eps)
        return x;
    return x * smoothstep(x / eps);
}

/**
 * @brief Slope of softclip: 0 for x ≤ 0, smoothstep(u) + 3u²(1 − u)·2 for u = x/eps in (0, 1), 1 beyond.
 *
 * @param[in] x Finite head above the crest, m.
 * @param[in] eps Strictly positive clip width, m.
 * @return d(softclip)/dx in [0, 1.5].
 * @note Pure host/device calculation with no retained state.
 */
template <class Real> OPENSWMM_EXCHANGE_HD Real dsoftclip(Real x, Real eps) {
    if (!(x > Real(0.0)))
        return Real(0.0);
    if (x >= eps)
        return Real(1.0);
    const Real u = x / eps;
    return smoothstep(u) + Real(6.0) * u * u * (Real(1.0) - u);
}

/**
 * @brief p-norm minimum, p = 16: (a^−16 + b^−16)^(−1/16) for a, b > 0, else 0. Evaluated as min
 * / (1 + r^16)^(1/16), r = min/max ∈ (0, 1], with four square roots — no overflow, no pow.
 * Weights ∂Q/∂a, ∂Q/∂b go to wa, wb.
 *
 * @param[in] a Finite nonnegative first candidate flow, m3/s.
 * @param[in] b Finite nonnegative second candidate flow, m3/s.
 * @param[out] wa Dimensionless sensitivity to a; set to zero if either candidate is nonpositive.
 * @param[out] wb Dimensionless sensitivity to b; set to zero if either candidate is nonpositive.
 * @return Smoothed limiting discharge in m3/s, no greater than min(a,b); zero if either
 * candidate is nonpositive.
 * @pre wa and wb refer to separate output scalars. No pointer/state ownership or allocation.
 */
template <class Real>
OPENSWMM_EXCHANGE_HD Real softmin(std::type_identity_t<Real> a, std::type_identity_t<Real> b,
                                  Real& wa, Real& wb) {
    wa = wb = Real(0.0);
    if (!(a > Real(0.0)) || !(b > Real(0.0)))
        return Real(0.0);
    const bool a_min = a <= b;
    const Real lo = a_min ? a : b;
    const Real r = lo / (a_min ? b : a);
    Real r16 = r * r;
    r16 *= r16;
    r16 *= r16;
    r16 *= r16;
    const Real root = std::sqrt(std::sqrt(std::sqrt(std::sqrt(Real(1.0) + r16))));
    const Real s = Real(1.0) / root; // Q / min
    const Real q = lo * s;
    // ∂Q/∂x = (Q/x)^17 for each argument x.
    Real s17 = s * s;
    s17 *= s17;
    s17 *= s17;
    s17 *= s17;
    s17 *= s;
    const Real rs = r * s;
    Real rs17 = rs * rs;
    rs17 *= rs17;
    rs17 *= rs17;
    rs17 *= rs17;
    rs17 *= rs;
    if (a_min) {
        wa = s17;
        wb = rs17;
    } else {
        wb = s17;
        wa = rs17;
    }
    return q;
}

/// Exchange Q (m³/s) and its head sensitivity G = −∂Q/∂h1 ≥ 0 (blend-weight
/// derivatives dropped, as for the gate and wet ramps: G is a pure damping
/// term on the 1D node continuity denominator and must never go negative).
template <class Real> struct ResultT {
    Real q = Real(0.0);
    Real g = Real(0.0);
};
using Result = ResultT<double>;

/**
 * @brief Evaluate the bidirectional regularized weir/orifice exchange and damping.
 * @param[in] geo Borrowed validated geometry: crest m, weir length m, orifice area m2.
 * @param[in] c Borrowed nonnegative discharge coefficients and strictly positive h_eps in m.
 * @param[in] h2 Finite surface water head, m in the crest datum.
 * @param[in] h1 Finite network-node water head, m in the same datum.
 * @return Value-owned Result: q in m3/s, positive surface-to-network and negative
 * network-to-surface; g in m2/s is nonnegative damping, with blend-weight derivatives
 * deliberately omitted. Equal or below-crest inactive heads return zero.
 * @note Inputs are not validated. Pure host/device calculation; no availability limiter, ledger
 * mutation, or retained references.
 */
template <class Real>
OPENSWMM_EXCHANGE_HD ResultT<Real>
exchange(const GeometryT<Real>& geo, const CoefficientsT<Real>& c, std::type_identity_t<Real> h2,
         std::type_identity_t<Real> h1) {
    ResultT<Real> r;
    const Real s2g = std::sqrt(Real(2.0 * constants::GRAVITY_SI));
    const Real z = geo.z_crest;
    const Real eps = c.h_eps;

    if (h2 > h1) {
        const Real hs = h2 - z;
        if (!(hs > Real(0.0)))
            return r;
        // Drowned at the crest, free ε below it; up to the crest the submerged forms see the
        // crest as their downstream level and over the ε above it ease onto the sewer head.
        const Real S = smoothstep(Real(1.0) + (h1 - z) / eps);
        const Real clip = Real(0.25) * eps;            // a numerical smoothing, kept narrow
        const Real dh_s = hs - softclip(h1 - z, clip); // ≥ h2 − h1 > 0

        const Real weir_free = Real(2.0 / 3.0) * c.c_w * geo.l_weir * s2g * hs * phi(hs, eps);
        const Real weir_sub = c.c_sw * geo.l_weir * s2g * hs * phi(dh_s, eps);
        const Real orif_free = c.c_oi * geo.a_orif * s2g * phi(hs, eps);
        const Real orif_sub = c.c_oi * geo.a_orif * s2g * phi(dh_s, eps);
        const Real qw = (Real(1.0) - S) * weir_free + S * weir_sub;
        const Real qo = (Real(1.0) - S) * orif_free + S * orif_sub;

        Real ww = Real(0.0), wo = Real(0.0);
        r.q = softmin(qw, qo, ww, wo);
        // Only the submerged forms depend on h1, and only above the crest.
        const Real dc = dsoftclip(h1 - z, clip);
        const Real dqw = S * c.c_sw * geo.l_weir * s2g * hs * dphi(dh_s, eps) * dc;
        const Real dqo = S * c.c_oi * geo.a_orif * s2g * dphi(dh_s, eps) * dc;
        r.g = ww * dqw + wo * dqo;
        return r;
    }
    if (h1 > h2 && h1 > z) {
        const Real head_dry = h1 - z;
        const Real S = (h2 > z) ? smoothstep((h2 - z) / (Real(kSigmaBand) * head_dry)) : Real(0.0);
        const Real k = c.c_oo * geo.a_orif * s2g;
        r.q = -k * ((Real(1.0) - S) * phi(head_dry, eps) + S * phi(h1 - h2, eps));
        r.g = k * ((Real(1.0) - S) * dphi(head_dry, eps) + S * dphi(h1 - h2, eps));
        return r;
    }
    return r;
}

} // namespace openswmm::twoD::exchange

#undef OPENSWMM_EXCHANGE_HD

#endif // OPENSWMM_ENGINE_2D_EXCHANGE_LAW_HPP

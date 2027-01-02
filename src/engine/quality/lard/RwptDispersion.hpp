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
 * @file      RwptDispersion.hpp
 * @brief     X3b: RWPT longitudinal dispersion on LARD segments.
 *
 * @details Subplan X3b (strategy §5, §2.5; §16 D-L4/D-L6). Longitudinal
 *          dispersion emerges from resolved VERTICAL shear plus a vertical
 *          random walk — the Taylor/Elder mechanism — rather than from a
 *          fitted D_L coefficient (that deterministic alternative is the
 *          ARD engine's E3 machinery; the user chose RWPT for LARD).
 *
 *          **D-X3b1 — particles carry no mass; they estimate the
 *          inter-segment dispersive exchange.** Persistent per-particle
 *          state is (ζ, η): ζ ∈ [0, V] the volume coordinate from the
 *          link's FRONT (upstream) boundary — volume coordinates make the
 *          substep's bulk advection an exact uniform shift (ζ += V_in) —
 *          and η ∈ (0,1) the normalized depth, which holds the velocity
 *          memory that shear dispersion correlates against position.
 *          Each substep, after the segment field is final (post-RELEASE):
 *
 *            1. ζ += V_in (ride the water); particles pushed past V are
 *               water that left — recycled as fresh entries near the
 *               front with a fresh η (deterministic draw).
 *            2. Shear + walk: ζ += (u(η) − ū)·dt·A ; η does a random walk
 *               with diffusivity D_η and its Itô drift, in inner steps of
 *               at most 0.02 mixing times. Each particle remembers its
 *               shear displacement X, fading over 10 mixing times.
 *            3. The particles' mean of dX·(X + dX/2) is half the growth
 *               of the variance of X: D_L·A²·dt, the longitudinal
 *               dispersion the shear and the walk produce over the step.
 *               One implicit diffusion step with that coefficient moves
 *               mass between the segments. A uniform field does not move;
 *               total mass is conserved by construction (every debit has
 *               a matching credit); no value leaves the range of its
 *               neighbours.
 *
 *          Until 6.0.0-alpha.4 step 3 moved mass at every boundary a
 *          particle crossed, by that step's displacement alone. A
 *          particle's memory of its depth, which is what makes shear
 *          dispersion, never reached the mass, and the dispersion that
 *          came out was proportional to the quality step and to the
 *          segment size: 0.05 times Elder's value at 0.25 s, 90 times at
 *          30 s.
 *
 *          Profiles (v1, wide-channel forms, documented deviations):
 *          - Turbulent (Re ≥ 2000): log-law deviation
 *            u(η) − ū = (u_star/κ)(1 + ln η), κ = 0.41; D_t = κ·u_star·h·η(1−η)
 *            (Rouse parabola). u* = √(g·R_h·S_f), S_f from Manning at the
 *            link's own n, R_h exact for CIRCULAR, ≈ h otherwise.
 *            The emergent longitudinal coefficient's reference is
 *            **Elder, D_L = 5.93·u*·h** — vertical-shear-only, exactly
 *            what is resolved here.
 *          - Laminar (Re < 2000): parabolic u(η) = 1.5·ū·η(2−η) deviation,
 *            D_t = D_m (molecular, 1.25e-9 m²/s → 1.3454e-8 ft²/s).
 *
 *          **D-L6 counter RNG**: draws are a pure function of
 *          (seed, link, global substep counter, particle, draw#) via a
 *          splitmix64-style hash — bit-reproducible under any threading,
 *          schedule, or run repetition; RWPT_SEED changes every draw.
 *
 *          NOT here (recorded): inter-LINK particle dispersion (ζ reflects
 *          at both link ends; segment exchange stops at the boundary
 *          node's CSTR, which already mixes), transverse-shear dispersion
 *          (Fischer's field-scale term — a calibrated-D machinery, not a
 *          resolved one), particle-count adaptivity, wall species.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_QUALITY_LARD_RWPT_DISPERSION_HPP
#define OPENSWMM_QUALITY_LARD_RWPT_DISPERSION_HPP
#include "../../core/Constants.hpp"
#include "../../core/CompletedSourceArchive.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "../../core/SimulationContext.hpp"
#include "SegmentStore.hpp"

namespace openswmm {
namespace lard {

constexpr int kRwptParticlesPerLink = 2000;
constexpr double kKappa = 0.41;      ///< von Kármán
constexpr double kNuWater = 1.05e-5; ///< kinematic viscosity, ft²/s
constexpr double kDm = 1.3454e-8;    ///< molecular diffusivity, ft²/s
constexpr double kEtaMin = 1.0e-3;   ///< log-law floor
constexpr double kReTurb = 2000.0;
constexpr double kRwptMemory = 10.0;    ///< how long a particle remembers its shear, mixing times
constexpr double kRwptInnerFrac = 0.02; ///< longest inner walk step, mixing times
constexpr double kRwptMaxInner = 64.0;  ///< most inner walk steps in one quality step
/// Tag of the particle state in a checkpoint: "RWPT" and the layout's number.
constexpr std::uint64_t kRwptLayout = 0x5257505400000002ULL;

// ---------------------------------------------------------------------------
// D-L6 counter-based RNG: pure function of the key, no state anywhere.
// ---------------------------------------------------------------------------
/**
 * @brief Mix one unsigned64-bit deterministic random key.
 * @param[in] z Counter/key input, unsigned overflow intentionally wraps modulo2^64.
 * @return SplitMix-style mixed key; pure, allocation-free, independent of shared random state.
 */
inline std::uint64_t rwpt_hash(std::uint64_t z) {
    z += 0x9e3779b97f4a7c15ULL;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}
/**
 * @brief Uniform in (0,1), keyed. `draw` distinguishes multiple draws per particle.
 *
 * @details Generate a deterministic counter-keyed pseudorandom uniform variate.
 * @param[in] seed Reproducibility seed, no global generator state.
 * @param[in] link Stable native link identity key.
 * @param[in] stepc Accepted quality-step counter; repeat tuple reproduces sample.
 * @param[in] particle Zero-based particle key; particle*8+draw wraps unsigned arithmetic.
 * @param[in] draw Draw stream key (draw+1 also used by normal).
 * @return Nominal open-unit variate from53 key bits with half-unit offset; final floating
 * rounding can reach1.
 * @note Pure/no allocation or model mutation; counter tuple design, not call order, controls
 * reproducibility.
 */
inline double rwpt_uniform(std::uint64_t seed, std::uint64_t link, std::uint64_t stepc,
                           std::uint64_t particle, std::uint64_t draw) {
    std::uint64_t k = rwpt_hash(seed ^ rwpt_hash(link));
    k = rwpt_hash(k ^ rwpt_hash(stepc));
    k = rwpt_hash(k ^ rwpt_hash(particle * 8ULL + draw));
    // 53-bit mantissa, strictly inside (0,1).
    return (static_cast<double>(k >> 11) + 0.5) * (1.0 / 9007199254740992.0);
}
/**
 * @brief Standard normal (Box–Muller on two keyed uniforms).
 *
 * @details Generate a deterministic Box-Muller normal variate from adjacent uniform draws.
 * @param[in] seed Reproducibility seed, no global generator state.
 * @param[in] link Stable native link identity key.
 * @param[in] stepc Accepted quality-step counter; repeat tuple reproduces sample.
 * @param[in] particle Zero-based particle key; particle*8+draw wraps unsigned arithmetic.
 * @param[in] draw Draw stream key (draw+1 also used by normal).
 * @return Standard normal sample using draws draw and draw+1; no cached paired variate.
 * @note Pure/no allocation or model mutation; counter tuple design, not call order, controls
 * reproducibility.
 */
inline double rwpt_normal(std::uint64_t seed, std::uint64_t link, std::uint64_t stepc,
                          std::uint64_t particle, std::uint64_t draw) {
    const double u1 = rwpt_uniform(seed, link, stepc, particle, draw);
    const double u2 = rwpt_uniform(seed, link, stepc, particle, draw + 1);
    return std::sqrt(-2.0 * std::log(u1)) * std::cos(6.283185307179586 * u2);
}

// ---------------------------------------------------------------------------
// Profile kernels — exposed free functions so the unit gates can pin the
// math without an engine run.
// ---------------------------------------------------------------------------
/**
 * @brief Velocity DEVIATION u(η) − ū. Turbulent: log-law; laminar: parabola.
 *
 * @details Evaluate longitudinal particle velocity relative to cross-sectional mean.
 * @param[in] eta Dimensionless ordinate, normally0..1; turbulent log floors at1e-3.
 * @param[in] ubar Mean positive speed ft/s used by laminar profile.
 * @param[in] ustar Friction speed ft/s used by turbulent log profile.
 * @param[in] turbulent True selects log-law, false parabolic laminar deviation.
 * @return Velocity deviation ft/s, not absolute velocity. No finite/range repair outside log
 * floor, allocation or state mutation.
 */
inline double rwpt_u_dev(double eta, double ubar, double ustar, bool turbulent) {
    // The kEtaMin floor belongs to the LOG-LAW only (ln 0 = -inf); clamping
    // the laminar parabola too biased its mean by ~1.5e-6*ubar — gate 4's
    // mean-free quadrature caught it (X3b round).
    if (turbulent)
        return (ustar / kKappa) * (1.0 + std::log(std::max(eta, kEtaMin)));
    return 1.5 * ubar * eta * (2.0 - eta) - ubar; // parabola, mean-free
}
/**
 * @brief Vertical diffusivity in η-units (D_t/h²), and its η-gradient (the Itô drift).
 * Turbulent: Rouse parabola κ·u*·h·η(1−η); laminar: molecular.
 *
 * @details Evaluate diffusivity in the dimensionless vertical particle coordinate.
 * @param[in] eta Dimensionless particle ordinate, caller supplies0..1 for physical profile.
 * @param[in] h Finite positive water depth ft; no zero guard.
 * @param[in] ustar Finite nonnegative friction speed ft/s.
 * @param[in] turbulent True selects shear profile, false molecular laminar profile.
 * @return Inverse-seconds diffusivity: laminar molecular Dm/h², turbulent
 * kappa*ustar*clamp(eta,0,1)*(1-clamp(eta,0,1))/h.
 * @note Pure/no allocation; no generic sign/finite/dry-depth validation.
 */
inline double rwpt_d_eta(double eta, double h, double ustar, bool turbulent) {
    if (!turbulent)
        return kDm / (h * h);
    const double e = std::min(std::max(eta, 0.0), 1.0);
    return kKappa * ustar * e * (1.0 - e) / h; // (κ u* h η(1-η))/h²
}
/**
 * @brief Evaluate coordinate diffusivity gradient used as stochastic drift.
 * @param[in] eta Dimensionless particle ordinate, caller supplies0..1 for physical profile.
 * @param[in] h Finite positive water depth ft; no zero guard.
 * @param[in] ustar Finite nonnegative friction speed ft/s.
 * @param[in] turbulent True selects shear profile, false molecular laminar profile.
 * @return 0 for laminar, otherwise kappa*ustar*(1-2*eta)/h in inverse seconds; eta is not
 * clamped here.
 * @note Pure/no allocation; no generic sign/finite/dry-depth validation.
 */
inline double rwpt_d_eta_grad(double eta, double h, double ustar, bool turbulent) {
    if (!turbulent)
        return 0.0;
    return kKappa * ustar * (1.0 - 2.0 * eta) / h;
}

/**
 * @brief Hydraulic radius: exact for CIRCULAR from flow area, ≈ depth otherwise (wide-channel v1
 * approximation, recorded).
 *
 * @details Estimate hydraulic radius for the RWPT turbulence calculation.
 * @param[in] area Unused area argument retained for geometry-call symmetry; circle area is
 * recomputed.
 * @param[in] depth Water depth ft; noncircular/invalid-circle fallback max(depth,0).
 * @param[in] diam Positive circular full diameter ft when circular is true.
 * @param[in] circular True selects circular-segment wetted geometry.
 * @return Radius ft from circle area/perimeter after clamped acos argument; tiny angle/perimeter
 * uses depth fallback. No finite geometry repair, allocation or state mutation.
 */
inline double rwpt_hyd_radius(double area, double depth, double diam, bool circular) {
    if (!circular || diam <= 0.0 || depth <= 0.0)
        return std::max(depth, 0.0);
    const double ratio = std::min(std::max(1.0 - 2.0 * depth / diam, -1.0), 1.0);
    const double theta = 2.0 * std::acos(ratio);
    if (theta <= 1.0e-6)
        return std::max(depth, 0.0);
    const double a = diam * diam / 8.0 * (theta - std::sin(theta));
    const double p = diam * theta / 2.0;
    (void)area;
    return (p > 0.0) ? a / p : std::max(depth, 0.0);
}

/**
 * @brief Persistent particle field + the per-substep exchange operator.
 */
class RwptDispersion {
public:
    /**
     * @brief Serialize/restore fixed particle state then validate position/ordinate values.
     * @param[in,out] a Archive already dimensioned for this link/particle layout; fixed() may
     * mutate zeta, eta and shear-memory buffers on load. Counts/dimensions and the exchange's
     * scratch are not archived.
     * @throws std::runtime_error A particle layout of an earlier build; nonfinite position,
     * ordinate or shear memory, or ordinate outside0..1; archive errors propagate. Negative
     * finite zeta sentinel is accepted.
     * @note Exclusive completed-source barrier; failures can leave changed arrays, no rollback
     * or clock advance.
     */
    void checkpoint(detail::CompletedSourceArchive& a) {
        // The layout until 6.0.0-alpha.4 began with the particle count and held a segment index
        // where the shear memory is now. The tag is no particle count, so such a file is refused
        // here and not read as something else.
        std::uint64_t layout = kRwptLayout;
        a(layout);
        if (layout != kRwptLayout)
            throw std::runtime_error(
                "Checkpoint holds DISPERSION RWPT particle state written by an earlier build; it "
                "cannot be resumed with this one.");
        a.fixed(zeta_, eta_, mem_);
        for (double v : zeta_)
            if (!std::isfinite(v))
                throw std::runtime_error("Invalid LARD particle position.");
        for (double v : eta_)
            if (!std::isfinite(v) || v < 0 || v > 1)
                throw std::runtime_error("Invalid LARD particle ordinate.");
        for (double v : mem_)
            if (!std::isfinite(v))
                throw std::runtime_error("Invalid LARD particle shear memory.");
    }
    /**
     * @brief Reset deterministic particle histories for new owner dimensions.
     * @param[in] n_links Nonnegative link count, with fitting products.
     * @param[in] n_per_link Positive particles per link, default2000 for useful dispersion.
     * @note Assigns zeta=-1 uninitialized sentinel, eta=.5, shear memory0. Does not reset
     * shared scratch bounds or hydraulic/clock state. No dimension/overflow validation;
     * allocation may partially reset. Exclusive initialization/reconfiguration; reproducibility
     * changes when particle count changes.
     */
    void resize(int n_links, int n_per_link = kRwptParticlesPerLink) {
        nl_ = n_links;
        npart_ = n_per_link;
        const std::size_t total = static_cast<std::size_t>(nl_) * static_cast<std::size_t>(npart_);
        zeta_.assign(total, -1.0); // <0 marks "not yet seeded"
        eta_.assign(total, 0.5);
        mem_.assign(total, 0.0);
    }

    /**
     * @brief One substep of dispersive exchange on link `l`'s segments.
     *
     * @param v_in     the volume that entered at the FRONT this substep (bulk-advection shift in
     * volume coordinates).
     * @param stepc    global substep counter (RNG key component).
     * @param delta    scratch, ns entries — reused across calls.
     *
     * @details Exchange segment species inventory using deterministic reflected RWPT particles.
     * @param[in,out] ctx Unused context retained by the transport interface; no mutation through
     * this argument.
     * @param[in,out] segs Prepared finite nonnegative segment ring for l, matching initialized
     * particle owner; updates concentrations by bounded pairwise transfers while preserving
     * represented family inventory.
     * @param[in] l Valid native link below resized particle and segment counts.
     * @param[in] ubar Positive finite absolute mean speed ft/s; nonpositive returns.
     * @param[in] h Finite water depth ft; <=1e-3 returns.
     * @param[in] rh Finite nonnegative hydraulic radius ft, floored1e-3 for friction estimate.
     * @param[in] n_manning Finite Manning coefficient in native US formulation used for slope
     * estimate.
     * - Additional argument v_in: Accepted incoming water ft3 shifting retained
     * volume-coordinate particles.
     * @param[in] q_dt Nonnegative absolute transported volume ft3 over this interval, scales
     * velocity deviation.
     * @param[in] dt Positive finite accepted quality duration s for vertical diffusion/drift.
     * - Additional argument stepc: Deterministic accepted-step counter; do not change on
     * repeated trial of same phase.
     * @param[in] seed Fixed simulation reproducibility seed.
     * - Additional argument delta: Unused; kept for the caller's interface.
     * @note Fewer than2 segments or nonpositive total water returns. Initializes/recycles
     * particles, walks each ordinate within0..1, reflects the volume coordinate in0..total
     * water, then solves one tridiagonal system per species. A step whose estimate is not
     * positive, or a segment without water, moves nothing. Requires finite qualified inputs,
     * no generic physical validation. Mutates particle state, then segment concentrations; no
     * rollback, global ledger/water/clock mutation. Scratch and store imply exclusive call,
     * even for distinct links.
     */
    void disperse(SimulationContext& ctx, SegmentStore& segs, int l, double ubar, double h,
                  double rh, double n_manning, double v_in, double q_dt, double dt,
                  std::uint64_t stepc, std::uint64_t seed, std::vector<double>& delta) {
        (void)ctx;
        (void)delta;
        int nseg = segs.count(l);
        if (nseg < 2 || h <= 1.0e-3 || ubar <= 0.0)
            return;
        const double vol = segs.total_volume(l);
        if (vol <= 0.0)
            return;
        const int ns = segs.species();

        // Friction: Manning S_f at the link's own n → u*. Regime by Re.
        const double sf = (n_manning * ubar) * (n_manning * ubar) /
                          (2.208 * std::pow(std::max(rh, 1.0e-3), 4.0 / 3.0));
        const double ustar = std::sqrt(constants::GRAVITY * std::max(rh, 1.0e-3) * sf);
        const bool turbulent = (ubar * 4.0 * rh / kNuWater) >= kReTurb;

        // The vertical walk of a particle and the shear it rides through. tmix = h / (kappa u*)
        // (turbulent) is the time the walk takes to cross the depth. The walk is taken in inner
        // steps of at most kRwptInnerFrac mixing times: a single step of the quality step's own
        // length loses the correlation between a particle's depth and its displacement, which
        // is what the dispersion is made of. A quality step longer than kRwptMaxInner inner
        // steps walks a window of that many and scales its estimate to the whole step: the
        // particles are a stationary sample of the shear, so a window of it gives the rate.
        const double tmix = 0.25 / rwpt_d_eta(0.5, h, ustar, turbulent);
        const double n_need = turbulent ? std::ceil(dt / (kRwptInnerFrac * tmix)) : 1.0;
        const int nin = static_cast<int>(std::min(std::max(n_need, 1.0), kRwptMaxInner));
        const double dti = (n_need <= kRwptMaxInner) ? dt / nin : kRwptInnerFrac * tmix;
        const double window = nin * dti;
        const double keep = std::exp(-window / (kRwptMemory * tmix));
        const double sstep = turbulent ? std::sqrt(2.0 * kKappa * ustar / h * dti) : 0.0;
        const double q_dti = q_dt * dti / dt;
        const auto ul = static_cast<std::uint64_t>(l);

        const std::size_t base = static_cast<std::size_t>(l) * static_cast<std::size_t>(npart_);
        double sum = 0.0;
        for (int p = 0; p < npart_; ++p) {
            const std::size_t ip = base + static_cast<std::size_t>(p);
            const auto up = static_cast<std::uint64_t>(p);
            double z = zeta_[ip];
            double e = eta_[ip];
            double m = mem_[ip];

            // Seed / recycle: unseeded particles spread evenly; particles
            // that rode out the back are new water entering at the front,
            // with no shear history.
            if (z < 0.0) {
                z = vol * (static_cast<double>(p) + 0.5) / static_cast<double>(npart_);
                e = rwpt_uniform(seed, ul, stepc, up, 7);
                m = 0.0;
            } else {
                z += v_in; // ride the bulk advection (volume coordinates)
                if (z >= vol) {
                    z = std::min(v_in, vol * rwpt_uniform(seed, ul, stepc, up, 8));
                    e = rwpt_uniform(seed, ul, stepc, up, 9);
                    m = 0.0;
                }
            }

            // Shear displacement in VOLUME units through the ratio form:
            // dζ = u_dev·dt·A = (u_dev/ū)·(Q·dt) — exact and unit-safe; Q·dt is the
            // substep's through-volume, supplied by the caller (NOT v_in, which differs
            // from Q·dt whenever the link's volume is changing). The deviation is
            // averaged over each inner step's two ends.
            double dz = 0.0;
            for (int k = 0; k < nin; ++k) {
                const double u0 = rwpt_u_dev(e, ubar, ustar, turbulent);
                const std::uint64_t pk =
                    up + static_cast<std::uint64_t>(npart_) * static_cast<std::uint64_t>(k);
                if (turbulent) {
                    // The walk with D = kappa u* h eta (1 - eta) and its Itô drift is the
                    // axial coordinate of Brownian motion on a unit sphere, z = 1 - 2 eta.
                    // A tangent step followed by a return to the sphere keeps eta uniform
                    // at any step length, where the Euler step with reflection piled
                    // particles up at the bed and the surface.
                    const double u1 = rwpt_uniform(seed, ul, stepc, pk, 3);
                    const double u2 = rwpt_uniform(seed, ul, stepc, pk, 4);
                    const double r = std::sqrt(-2.0 * std::log(u1));
                    const double g1 = r * std::cos(6.283185307179586 * u2);
                    const double g2 = r * std::sin(6.283185307179586 * u2);
                    const double zc = 1.0 - 2.0 * e;
                    const double zn = (zc - sstep * g1 * std::sqrt(std::max(1.0 - zc * zc, 0.0))) /
                                      std::sqrt(1.0 + sstep * sstep * (g1 * g1 + g2 * g2));
                    e = std::min(std::max(0.5 * (1.0 - zn), 0.0), 1.0);
                } else {
                    // Constant molecular diffusivity: the reflected Euler step is exact.
                    const double d_eta = rwpt_d_eta(e, h, ustar, turbulent);
                    const double drift = rwpt_d_eta_grad(e, h, ustar, turbulent);
                    e += drift * dti +
                         rwpt_normal(seed, ul, stepc, pk, 3) * std::sqrt(2.0 * d_eta * dti);
                    while (e < 0.0 || e > 1.0) {
                        if (e < 0.0)
                            e = -e;
                        if (e > 1.0)
                            e = 2.0 - e;
                    }
                }
                dz += 0.5 * (u0 + rwpt_u_dev(e, ubar, ustar, turbulent)) / ubar * q_dti;
            }

            // Half the growth of the particle's squared shear displacement X over the
            // window: d(X²)/2 = dX·(X + dX/2). X is the remembered displacement m, which
            // fades over kRwptMemory mixing times so that it stays finite.
            sum += dz * (m + 0.5 * dz);
            m = (m + dz) * keep;

            // Longitudinal reflection at the link ends (no inter-link
            // particle transfer — recorded).
            z += dz;
            while (z < 0.0 || z > vol) {
                if (z < 0.0)
                    z = -z;
                if (z > vol)
                    z = 2.0 * vol - z;
            }
            zeta_[ip] = z;
            eta_[ip] = e;
            mem_[ip] = m;
        }

        // D_L·A²·dt in ft⁶: the particles' mean, scaled from the window to the step. One
        // step's estimate is noisy and can be negative; a negative one moves nothing.
        const double dv2 = sum / static_cast<double>(npart_) * (dt / window);
        if (!(dv2 > 0.0))
            return;

        // Cells for the front. Plug flow keeps water of one concentration in one segment, so a
        // sharp front has a single large segment on each side, and an exchange between the two
        // changes each as a whole: the variance of the front comes out right and its shape does
        // not. Where two neighbours differ by more than the merge tolerance, a sliver of half
        // the mean segment volume is cut from each large one at their boundary.
        const double sliver = vol / (2.0 * segs.capacity());
        for (int j = 0; j + 1 < segs.count(l); ++j) {
            bool jump = false;
            for (int s = 0; s < ns && !jump; ++s) {
                const double cj = segs.seg_conc(l, j, s), cn = segs.seg_conc(l, j + 1, s);
                jump = std::abs(cj - cn) >
                       kMergeAtol + kMergeRtol * std::max(std::abs(cj), std::abs(cn));
            }
            if (!jump)
                continue;
            if (segs.seg_volume(l, j) > 2.0 * sliver &&
                segs.split(l, j, segs.seg_volume(l, j) - sliver))
                ++j;
            if (segs.seg_volume(l, j + 1) > 2.0 * sliver)
                segs.split(l, j + 1, sliver);
        }
        nseg = segs.count(l);

        // The exchange: one implicit diffusion step over the link's segments in volume
        // coordinates, v_j (c_j' - c_j) = k_(j-1) (c_(j-1)' - c_j') + k_j (c_(j+1)' - c_j'),
        // k_j = dv2 / (distance between the centres of segments j and j+1). Every pair's
        // debit is the other's credit, so mass conserves; the matrix is an M-matrix, so no
        // value leaves the range of its neighbours; a uniform field does not move.
        const auto un = static_cast<std::size_t>(nseg);
        lo_.assign(un, 0.0);
        di_.resize(un);
        up_.assign(un, 0.0);
        rhs_.resize(un);
        for (int j = 0; j < nseg; ++j)
            di_[static_cast<std::size_t>(j)] = segs.seg_volume(l, j);
        for (int j = 0; j + 1 < nseg; ++j) {
            const auto uj = static_cast<std::size_t>(j);
            const double vs = segs.seg_volume(l, j) + segs.seg_volume(l, j + 1);
            const double k = (vs > 0.0) ? dv2 / (0.5 * vs) : 0.0;
            up_[uj] = -k;
            lo_[uj + 1] = -k;
            di_[uj] += k;
            di_[uj + 1] += k;
        }
        for (int j = 1; j < nseg; ++j) {
            const auto uj = static_cast<std::size_t>(j);
            if (!(di_[uj - 1] > 0.0))
                return; // a segment without water
            lo_[uj] /= di_[uj - 1];
            di_[uj] -= lo_[uj] * up_[uj - 1];
        }
        if (!(di_[un - 1] > 0.0))
            return;
        for (int s = 0; s < ns; ++s) {
            for (int j = 0; j < nseg; ++j)
                rhs_[static_cast<std::size_t>(j)] = segs.seg_volume(l, j) * segs.seg_conc(l, j, s);
            for (int j = 1; j < nseg; ++j) {
                const auto uj = static_cast<std::size_t>(j);
                rhs_[uj] -= lo_[uj] * rhs_[uj - 1];
            }
            double c = rhs_[un - 1] / di_[un - 1];
            segs.set_seg_conc(l, nseg - 1, s, c);
            for (int j = nseg - 2; j >= 0; --j) {
                const auto uj = static_cast<std::size_t>(j);
                c = (rhs_[uj] - up_[uj] * c) / di_[uj];
                segs.set_seg_conc(l, j, s, c);
            }
        }
    }

private:
    int nl_ = 0, npart_ = 0;
    std::vector<double> zeta_, eta_;
    std::vector<double> mem_;                ///< remembered shear displacement per particle, ft³
    std::vector<double> lo_, di_, up_, rhs_; ///< the exchange's tridiagonal system
};

} // namespace lard
} // namespace openswmm

#endif // OPENSWMM_QUALITY_LARD_RWPT_DISPERSION_HPP

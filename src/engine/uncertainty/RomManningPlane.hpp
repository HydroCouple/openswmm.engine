/**
 * @file RomManningPlane.hpp
 * @brief L-9 (L8L9_JOINT_SPEC.md section 1): the full-order Manning plane.
 *
 * Member i's Manning deviation is dh_i = x_i * Psi with x_i = mm_i * theta_i - 1
 * (mm_i the built-in roughness multiplier, theta_i the product of every
 * registered RATE_MULT column) and ONE head field Psi per unit of x shared by all
 * members:
 *
 *     S dPsi/dt = -J Psi + b ,   b_k = sum_{e: up(e)=k} q_e - sum_{e: dn(e)=k} q_e
 *
 * (conduits only). J is the flow-response Jacobian exactly as the additive
 * channel assembles it (AdditiveSystem), so the plane is an additive plane whose
 * source is the conduit flow, stepped with the O-14 volume carry
 * Psi_old *= S_prev / S_now. Its steady limit is the H17 sweep on single-outlet
 * nodes and the L-1 split law on split reaches. A node with no flowing conduit
 * and no path to one is exactly zero.
 *
 * Pure: no engine dependency. The store-augmented system (RomOutfallStore.hpp)
 * is the same call with n + P unknowns.
 */
#ifndef OPENSWMM_ENGINE_UNCERTAINTY_ROM_MANNING_PLANE_HPP
#define OPENSWMM_ENGINE_UNCERTAINTY_ROM_MANNING_PLANE_HPP

#include "RomAdditiveChannel.hpp"
#include "RomFlowResponse.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <unordered_map>
#include <vector>

namespace openswmm::uncertainty {

/// b (size n): +q at the upstream node and -q at the downstream node of every
/// flowing conduit; structures, pumps and outfall ends (dn < 0) carry no
/// roughness, so structures add nothing and an outfall end adds only the +q.
inline std::vector<double> manningPlaneSource(int n, const std::vector<FlowEdge>& edges) {
    std::vector<double> b(static_cast<std::size_t>(std::max(n, 0)), 0.0);
    for (const auto& e : edges) {
        if (!e.conduit || !(e.q != 0.0)) continue;
        if (e.up >= 0 && e.up < n) b[static_cast<std::size_t>(e.up)] += e.q;
        if (e.dn >= 0 && e.dn < n) b[static_cast<std::size_t>(e.dn)] -= e.q;
    }
    return b;
}

/// x_i = mm_i * prod_c theta_ci - 1 (the product advance() forms for mm_i_eff).
inline std::vector<double> manningMemberCoefficients(const std::vector<double>& mm,
                                                     const std::vector<std::vector<double>>& rate_cols) {
    std::vector<double> x(mm.size());
    for (std::size_t i = 0; i < mm.size(); ++i) {
        double v = mm[i];
        for (const auto& c : rate_cols) if (i < c.size()) v *= c[i];
        x[i] = v - 1.0;
    }
    return x;
}

/// True when some member's coefficient is not exactly zero: only then is the
/// plane built (T7: all x_i == 0 builds nothing and every deviation is 0).
inline bool manningPlaneNeeded(const std::vector<double>& x) {
    for (double v : x) if (v != 0.0) return true;
    return false;
}

/// L-9 R2 (spec Revision 2026-12-08): the share of a conduit's conveyance that follows its MID
/// depth rather than the upstream depth, from the engine's momentum update
/// (aWtd = a1 + rho (aMid - a1)): m = rho + (1 - rho) (W/A) q / (2 k), capped at 1, with
/// W, A the top width and area at the mid depth and k = ju + jd = q K'/K.
inline double conduitMidShare(double rho, double W, double A, double q, double k) {
    return std::min(1.0, rho + (1.0 - rho) * 0.5 * (W / A) * q / k);
}

/// rho = clamp(2 (1 - Fr_mid), 0, 1) for forward flow downhill in head, else 1.
inline double conduitRho(double fr_mid, bool head_up_ge_dn) {
    if (!head_up_ge_dn) return 1.0;
    return std::clamp(2.0 * (1.0 - fr_mid), 0.0, 1.0);
}

/// Lag time of the conveyance depth: tau = m s / k with s = 1/2 W L nb (half the conduit's
/// top-width storage, the part S gives each end node).
inline double conduitLagTime(double m, double W, double L, int nb, double k) {
    return m * 0.5 * W * L * static_cast<double>(nb) / k;
}

/// Eligibility of an edge for the lag (R2 rule 1), the graph part: a flowing conduit between two
/// solved, unpinned nodes of the plane (n_active of them; store slots, outfall ends, store ties
/// (link < 0), structures and full / capacity-bounded pipes (k = ju + jd = 0) pass through).
/// The geometry part (mid depth below 0.999 y_full, A and W positive) stays with the engine.
inline bool conduitLagEligible(const FlowEdge& e, int n_active, const std::vector<char>& pinned) {
    if (!e.conduit || e.link < 0 || !(e.q > 0.0) || !(e.ju + e.jd > 1.0e-12)) return false;
    if (e.up < 0 || e.up >= n_active || e.dn < 0 || e.dn >= n_active) return false;
    return !(static_cast<std::size_t>(e.dn) < pinned.size() && pinned[static_cast<std::size_t>(e.dn)]);
}

/// The per-conduit lag states Y_e (head per unit x), keyed by link. A state belongs to the
/// upstream node it was started with: a flow reversal restarts it.
struct ConduitLag {
    struct State { int up = -1; double y = 0.0; };
    std::unordered_map<int, State> y;
    void clear() { y.clear(); }
};

/// One plane: state, carry and the backward-Euler step.
struct ManningPlane {
    AdditiveSystem sys;
    std::vector<double> psi;       ///< size n (unit coefficient)
    std::vector<double> S_prev;
    int n = -1;
    int builds = 0;                ///< systems built (T10: one per step)
    ConduitLag lag;                ///< conveyance-depth states (only with a tau vector)
    int lagged = 0;                ///< edges lagged in the last step

    void reset() { psi.clear(); S_prev.clear(); n = -1; lag.clear(); lagged = 0; }

    /// Step with the oriented edges, storage S (size n_nodes, > 0), dt and the
    /// pinned set. Returns false (state unchanged) when the build refuses.
    /// `tau` (parallel to `edges`, nullptr = no lag; entry 0 = edge not eligible) turns on the
    /// conveyance-depth lag of R2: an eligible edge carries the state Y_e,
    ///   tau dY/dt = Psi_up - Y,   F = ju Psi_up + jd Psi_dn - q - k (Psi_up - Y),  k = ju + jd,
    /// stepped as  theta = dt / (tau + dt), ju' = ju - (1 - theta) k, source q - (1 - theta) k Y_old,
    /// Y = Y_old + theta (Psi_up_new - Y_old). A state is carried with its upstream node's
    /// S_prev / S_now, starts at Psi_up, and is erased when its edge is no longer eligible.
    bool step(int n_nodes, const std::vector<FlowEdge>& edges, const double* S, double dt,
              const std::vector<char>* pinned, const std::vector<double>* tau = nullptr) {
        const auto un = static_cast<std::size_t>(std::max(n_nodes, 0));
        if (n_nodes != n) { psi.assign(un, 0.0); S_prev.clear(); n = n_nodes; lag.clear(); }
        if (S_prev.size() == un) {                                // O-14 carry
            for (std::size_t t = 0; t < un; ++t) psi[t] *= S_prev[t] / S[t];
            for (auto& kv : lag.y)
                if (kv.second.up >= 0 && static_cast<std::size_t>(kv.second.up) < un)
                    kv.second.y *= S_prev[static_cast<std::size_t>(kv.second.up)] / S[static_cast<std::size_t>(kv.second.up)];
        }
        S_prev.assign(S, S + un);
        lagged = 0;
        if (!tau) {
            if (!sys.build(n_nodes, edges, S, dt, pinned)) return false;
            ++builds;
            const std::vector<double> b = manningPlaneSource(n_nodes, edges);
            sys.step(b.data(), psi.data());
            lag.clear();
            return true;
        }
        std::vector<FlowEdge> el = edges;
        std::vector<double> b(un, 0.0);
        struct Pend { int link, up; double theta, yold; };
        std::vector<Pend> pend;
        for (std::size_t k = 0; k < el.size(); ++k) {
            FlowEdge& e = el[k];
            if (!e.conduit || !(e.q != 0.0)) continue;
            double src = e.q;
            const double tk = (k < tau->size()) ? (*tau)[k] : 0.0;
            if (tk > 0.0 && e.link >= 0 && e.up >= 0 && e.up < n_nodes) {
                const double kk = e.ju + e.jd;
                const double th = dt / (tk + dt);
                auto it = lag.y.find(e.link);
                const double yo = (it != lag.y.end() && it->second.up == e.up) ? it->second.y
                                                                                : psi[static_cast<std::size_t>(e.up)];
                e.ju -= (1.0 - th) * kk;
                src -= (1.0 - th) * kk * yo;
                pend.push_back({e.link, e.up, th, yo});
            }
            if (e.up >= 0 && e.up < n_nodes) b[static_cast<std::size_t>(e.up)] += src;
            if (e.dn >= 0 && e.dn < n_nodes) b[static_cast<std::size_t>(e.dn)] -= src;
        }
        if (!sys.build(n_nodes, el, S, dt, pinned)) return false;
        ++builds;
        sys.step(b.data(), psi.data());
        std::unordered_map<int, ConduitLag::State> next;
        for (const auto& p : pend) {
            next[p.link] = {p.up, p.yold + p.theta * (psi[static_cast<std::size_t>(p.up)] - p.yold)};
            ++lagged;
        }
        lag.y.swap(next);                                         // states of edges no longer lagged are erased
        return true;
    }
};

}  // namespace openswmm::uncertainty

#endif  // OPENSWMM_ENGINE_UNCERTAINTY_ROM_MANNING_PLANE_HPP

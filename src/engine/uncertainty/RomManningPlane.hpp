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
#include <cstddef>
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

/// One plane: state, carry and the backward-Euler step.
struct ManningPlane {
    AdditiveSystem sys;
    std::vector<double> psi;       ///< size n (unit coefficient)
    std::vector<double> S_prev;
    int n = -1;
    int builds = 0;                ///< systems built (T10: one per step)

    void reset() { psi.clear(); S_prev.clear(); n = -1; }

    /// Step with the oriented edges, storage S (size n_nodes, > 0), dt and the
    /// pinned set. Returns false (state unchanged) when the build refuses.
    bool step(int n_nodes, const std::vector<FlowEdge>& edges, const double* S, double dt,
              const std::vector<char>* pinned) {
        const auto un = static_cast<std::size_t>(std::max(n_nodes, 0));
        if (n_nodes != n) { psi.assign(un, 0.0); S_prev.clear(); n = n_nodes; }
        if (S_prev.size() == un)                                  // O-14 carry
            for (std::size_t t = 0; t < un; ++t) psi[t] *= S_prev[t] / S[t];
        S_prev.assign(S, S + un);
        if (!sys.build(n_nodes, edges, S, dt, pinned)) return false;
        ++builds;
        const std::vector<double> b = manningPlaneSource(n_nodes, edges);
        sys.step(b.data(), psi.data());
        return true;
    }
};

}  // namespace openswmm::uncertainty

#endif  // OPENSWMM_ENGINE_UNCERTAINTY_ROM_MANNING_PLANE_HPP

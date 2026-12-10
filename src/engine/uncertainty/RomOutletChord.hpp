/**
 * @file RomOutletChord.hpp
 * @brief L-9 commit 4c (L8L9_JOINT_SPEC.md Revision 2026-12-09, T2): a node that receives
 *        one-way inflow relays it through the chord of its outlet conduits.
 *
 * A structure or pump is a one-way edge of the Manning plane with the slope
 * d = max(tangent, secant over the member range). A conduit is an edge only while it
 * flows, with the tangent ju = q (relay / 2dh + K'/K); a dry pipe is no edge, and right
 * after wetting the tangent q K'/K is still near zero. A node fed by a structure while its
 * outlet pipe is dry (or has just wetted) would hold inflow with no outflow in the plane.
 * The members are not at that point of the rating: they carry what the structure delivers.
 *
 *   x_ref    = 1.645 rms_i(x_i)                       member range of the Manning coefficient
 *   Q_ref(k) = x_ref * sum over one-way (non-conduit) edges e into k of  d_e |Psi_up(e)|   [cfs]
 *
 * For each outlet conduit c of k with rating Q_c(y) (cfs, nondecreasing on [0, y_full]):
 *
 *   q_a = max(q0 - Q_ref, 0) ,  q_b = min(q0 + Q_ref, Q_c(y_full))
 *   chord_c = (q_b - q_a) / (y_c(q_b) - y_c(q_a))       (no change when q_b <= q_a)
 *   flowing:  ju_c += max(chord_c - (ju_c + jd_c), 0)   (jd, q unchanged)
 *   dry:      one-way edge k -> dn(c) with d = chord_c, conduit = false
 *
 * Q_ref -> 0 leaves every edge list bit for bit as it was; ju only grows and the dry edge is
 * one-way, so the system stays an M-matrix. Pure: the engine supplies the ratings.
 */
#ifndef OPENSWMM_ENGINE_UNCERTAINTY_ROM_OUTLET_CHORD_HPP
#define OPENSWMM_ENGINE_UNCERTAINTY_ROM_OUTLET_CHORD_HPP

#include "RomFlowResponse.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <functional>
#include <vector>

namespace openswmm::uncertainty {

/// A conduit's flow rating at its own friction slope: Q(y) in cfs, nondecreasing on [0, y_full].
struct OutletRating {
    bool valid = false;
    double y_full = 0.0;
    std::function<double(double)> Q;
};

/// Rating of a FLOWING pipe at its present friction slope: Q(y) = q0 K(y) / K(y0), K the conveyance
/// A R^(2/3), y0 the upstream-end depth the tangent ju was taken at. Its slope at y0 is q0 K'/K = ju + jd
/// exactly (the engine's tangent), so the chord tends to the edge as Q_ref -> 0, in backwater too.
inline OutletRating outletFlowingRating(const std::function<double(double)>& K, double y_full, double q0, double y0) {
    OutletRating r;
    const double K0 = K(y0);
    if (!(y_full > 0.0) || !(K0 > 0.0) || !(q0 > 0.0)) return r;
    r.y_full = y_full;
    r.Q = [K, q0, K0](double y) { return q0 * K(y) / K0; };
    r.valid = r.Q(y_full) > 0.0;
    return r;
}

/// Rating of a DRY pipe at normal flow on its bed slope: Q(y) = fac K(y), fac = (1.486 / n) sqrt(S0) nb.
inline OutletRating outletNormalRating(const std::function<double(double)>& K, double y_full, double fac) {
    OutletRating r;
    if (!(y_full > 0.0) || !(fac > 0.0)) return r;
    r.y_full = y_full;
    r.Q = [K, fac](double y) { return fac * K(y); };
    r.valid = r.Q(y_full) > 0.0;
    return r;
}

/// y with Q(y) = q, by 60 bisection steps on [0, y_full]; y_full when q >= Q(y_full).
inline double outletDepthOf(const OutletRating& r, double q) {
    if (q >= r.Q(r.y_full)) return r.y_full;
    double lo = 0.0, hi = r.y_full;
    for (int it = 0; it < 60; ++it) {
        const double md = 0.5 * (lo + hi);
        if (r.Q(md) < q) lo = md; else hi = md;
    }
    return 0.5 * (lo + hi);
}

/// The chord of the rating over the flow range q0 +- Q_ref (see the file header); 0 when it is empty.
inline double chordOfRating(const OutletRating& r, double q0, double q_ref) {
    if (!r.valid || !r.Q || !(r.y_full > 0.0)) return 0.0;
    const double qf = r.Q(r.y_full);
    const double qa = std::max(q0 - q_ref, 0.0);
    const double qb = std::min(q0 + q_ref, qf);
    if (!(qb > qa)) return 0.0;
    const double ya = outletDepthOf(r, qa), yb = outletDepthOf(r, qb);
    if (!(yb - ya > 1.0e-9)) return 0.0;
    return (qb - qa) / (yb - ya);
}

/// Q_ref per solved node (size n_active): x_ref * sum of d |Psi_up| over the one-way (non-conduit)
/// edges that end in the node. `psi` (the previous step's plane) may be shorter than the edge
/// indices need: a missing entry counts as 0.
inline std::vector<double> outletReferenceFlow(int n_active, const std::vector<FlowEdge>& edges,
                                               const std::vector<double>& psi, double x_ref) {
    std::vector<double> q(static_cast<std::size_t>(std::max(n_active, 0)), 0.0);
    for (const auto& e : edges) {
        if (e.conduit || e.up < 0 || e.dn < 0 || e.dn >= n_active) continue;
        const double p = (static_cast<std::size_t>(e.up) < psi.size()) ? psi[static_cast<std::size_t>(e.up)] : 0.0;
        q[static_cast<std::size_t>(e.dn)] += x_ref * e.d * std::fabs(p);
    }
    return q;
}

/// A dry downhill outlet conduit of a solved node: its rating, the upstream solved node and the
/// downstream index (solved node, store slot, or -1 for none).
struct DryOutlet {
    int link = -1;
    int up = -1;
    int dn = -1;
    OutletRating rating;
};

/// One firing of the chord (diagnostic).
struct ChordFire {
    int node = -1;
    bool dry = false;
    double q_ref = 0.0;
    double chord = 0.0;
    double k_edge = 0.0;   ///< ju + jd of the flowing edge before the change (0 for a dry edge)
};

/// Apply the chord to `edges`: `flowing` is parallel to `edges` (an entry with valid = false, or
/// an edge that is not a flowing conduit leaving a solved node, is left alone); `dry` are appended
/// as one-way edges. `q_ref` is the reference flow of the START of the step (dry edges added here do
/// not feed it). Returns the number of edges changed or added.
inline int applyOutletChord(std::vector<FlowEdge>& edges, int n_active, const std::vector<double>& q_ref,
                            const std::vector<OutletRating>& flowing, const std::vector<DryOutlet>& dry,
                            std::vector<ChordFire>* log = nullptr) {
    int fired = 0;
    auto qr = [&](int a) { return (a >= 0 && a < n_active && static_cast<std::size_t>(a) < q_ref.size()) ? q_ref[static_cast<std::size_t>(a)] : 0.0; };
    for (std::size_t k = 0; k < edges.size() && k < flowing.size(); ++k) {
        FlowEdge& e = edges[k];
        if (!e.conduit || e.link < 0 || e.up < 0 || e.up >= n_active || !(e.q > 0.0)) continue;
        const double Qr = qr(e.up);
        if (!(Qr > 0.0) || !flowing[k].valid) continue;
        const double c = chordOfRating(flowing[k], e.q, Qr);
        const double ke = e.ju + e.jd;
        if (c > ke) {
            if (log) log->push_back({e.up, false, Qr, c, ke});
            e.ju += c - ke;
            ++fired;
        }
    }
    for (const auto& d : dry) {
        const double Qr = qr(d.up);
        if (!(Qr > 0.0)) continue;
        const double c = chordOfRating(d.rating, 0.0, Qr);
        if (!(c > 0.0)) continue;
        FlowEdge e;
        e.up = d.up;
        e.dn = d.dn;
        e.link = d.link;
        e.conduit = false;
        e.d = c;
        edges.push_back(e);
        if (log) log->push_back({d.up, true, Qr, c, 0.0});
        ++fired;
    }
    return fired;
}

}  // namespace openswmm::uncertainty

#endif  // OPENSWMM_ENGINE_UNCERTAINTY_ROM_OUTLET_CHORD_HPP

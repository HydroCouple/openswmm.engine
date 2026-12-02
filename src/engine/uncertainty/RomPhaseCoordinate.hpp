/**
 * @file RomPhaseCoordinate.hpp
 * @brief PR H11 — per-member phase coordinate for the 1D ROM: a travel-time
 *        field `T̄(x)` and a bounded deterministic-head history ring that
 *        together let a member's reconstructed head be sampled at its own
 *        shifted time instead of the shared deterministic clock.
 *
 * @details The 1D sidecar is an AMPLITUDE method: member `i` carries
 *          `δa_i = Pᵀ(h_i − h_det)`, a deviation on a fixed spatial basis
 *          evolved by a dissipative operator. A PHASE error — a filling
 *          front arriving minutes early or late depending on Manning's n —
 *          is neither: it does not decay, and it is not expressible as an
 *          amplitude on a fixed basis. VALIDATION.md documents this as an
 *          unrepresented 2-4 m transient width at front passage.
 *
 *          Manning's law gives conveyance velocity `u ∝ 1/n`, and
 *          `LOCAL_INERTIAL_DEVIATION_OPERATOR.md` establishes the kinematic
 *          celerity `c_k = (5/3)·u`. A member with roughness multiplier
 *          `mm_i` therefore travels at `c_i = c̄/mm_i`, giving travel time
 *          `T_i = mm_i·T̄` and a per-member phase offset
 *
 *              τ_i(x) = (mm_i − 1) · T̄(x)
 *
 *          — the SAME `(mm−1)` structure as the already-validated amplitude
 *          fixed point `δa_ss = (mm−1)·b_j` (both are the first-order
 *          response of a `1/n` conveyance law). Reconstruction becomes
 *          `h_i(x,t) = h_det(x, t − τ_i) + P·δa_i`: one scalar per member,
 *          plus a bounded ring buffer of `h_det` planes.
 *
 *          `T̄(x)` is the FLOW-WEIGHTED MEAN signal lag of the water arriving
 *          at x (L-8c, `docs/uncertainty/notes/L8_PHASE_SPEC.md`): each conduit
 *          adds `(3/5)·L·A·min(f, w)/|Q|` where f is its free-surface length
 *          fraction and w its normal-flow fraction (a full conduit or a level
 *          pool adds none), lateral inflow enters with lag 0, and the mean is
 *          solved over the oriented flow graph (Kahn pass, Gauss-Seidel on
 *          cycles). It replaces the longest-path max and its u_min / cap
 *          constants.
 *
 *          `DetHistoryRing` stores a bounded, evenly-spaced history of
 *          `h_det` planes so a member with `τ_i > 0` can sample
 *          `H(t − τ_i)`. A member with `mm_i < 1` has `τ_i < 0` — a query
 *          into the FUTURE, which no history buffer holds — resolved by a
 *          past-anchored reflection `h_ref = 2·H(t) − H(t − |τ_i|)`, the
 *          first-order forward extrapolation over the same interval using
 *          only history that already exists. On a STEADY `h_det` this
 *          reflection and the `τ > 0` sample both equal `H(t)` exactly, so
 *          the phase channel contributes NO extra width once the network
 *          has settled — the same saturated-regime invariant the existing
 *          coverage gates already measure in.
 *
 *          Both `computeSignalLag` and `DetHistoryRing` are pure / plain-
 *          array structures with no dependency on DWSolver or
 *          SimulationContext, so they unit-test against hand-built fixtures
 *          independent of the real hydraulics.
 *
 * @ingroup engine_uncertainty
 */

#ifndef OPENSWMM_ENGINE_UNCERTAINTY_ROM_PHASE_COORDINATE_HPP
#define OPENSWMM_ENGINE_UNCERTAINTY_ROM_PHASE_COORDINATE_HPP

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace openswmm::uncertainty {

/// Configuration for the phase-coordinate machinery. `enabled` is the off
/// switch that preserves pre-H11 bit-identity. The signal-lag law (L-8c) has no
/// tuning constants: the former u_min / tau_edge_max / tau_total_max /
/// max_sweeps were deleted with the longest-path max they bounded.
struct PhaseConfig {
    /// Off switch. false ⇒ engine never refreshes/passes T̄; SpectralROM1D's
    /// unphased computeQuantiles() path runs unchanged.
    bool   enabled         = true;
    /// c_k = celerity_factor * u (Manning kinematic-wave celerity, 5/3).
    double celerity_factor = 5.0 / 3.0;
    /// Max planes retained by DetHistoryRing.
    int    max_planes      = 256;
};

/// Counters of one computeSignalLag() solve.
struct SignalLagStats {
    int    cycle_nodes = 0;   ///< nodes in or below a flow cycle (Kahn pass could not finalise)
    int    held_nodes  = 0;   ///< of those: closed circulation with no source, held at T = 0
    int    sweeps      = 0;   ///< Gauss-Seidel sweeps used
    bool   unconverged = false;
    double max_lag     = 0.0; ///< max T(x) after the elapsed-time bound (s)
};

/**
 * @brief Lag-times-flow of one conduit, |Q|·t_e = (1/celerity_factor)·L·A·min(f, w)
 *        (L-8c §2).
 *
 * @param celerity_factor 5/3. @param L length. @param A flow area (all barrels).
 * @param y1,y2 end depths above the end inverts (>= 0). @param z1,z2 end inverts
 *        (invert + offset). @param y_full full depth. Returns 0 when A <= 0.
 *
 * f = fraction of the length with a free surface (1 if max(y) <= y_full, 0 if
 * min(y) >= y_full, else linear in the end depths); w = |Δη|/|Δz| capped at 1
 * (a level pool, whose depth is set from downstream, has w = 0). A full
 * conduit and a level pool add no lag; a half-drowned one adds half.
 */
inline double conduitLagFlow(double celerity_factor, double L, double A,
                             double y1, double y2, double z1, double z2,
                             double y_full) noexcept {
    if (!(A > 0.0) || !(L > 0.0) || !(celerity_factor > 0.0)) return 0.0;
    const double ymax = std::max(y1, y2), ymin = std::min(y1, y2);
    double f;
    if (ymax <= y_full)      f = 1.0;
    else if (ymin >= y_full) f = 0.0;
    else                     f = (y_full - ymin) / (ymax - ymin);
    const double eta1 = z1 + y1, eta2 = z2 + y2;
    double w;
    if (z1 != z2) w = std::min(1.0, std::fabs(eta1 - eta2) / std::fabs(z1 - z2));
    else          w = (eta1 != eta2) ? 1.0 : 0.0;
    return (1.0 / celerity_factor) * L * A * std::min(f, w);
}

/**
 * @brief Flow-weighted signal lag T(x) over a directed flow graph (L-8c §2).
 *
 *     W_x  = Σ_{e→x} |Q_e| + q⁺_x
 *     T(x) = Σ_{e→x} ( |Q_e|·T(up_e) + lagQ_e ) / W_x     (W_x > 0), else 0
 *     T(x) <- min(T(x), t_elapsed)
 *
 * Lateral inflow q⁺ enters with lag 0. Exact (one Kahn pass) for every node
 * not in or below a flow cycle; those are solved by Gauss-Seidel from T = 0
 * (row-dominant M-matrix). A cycle with no inflow from outside and no q⁺ is
 * held at T = 0. Only edges with absQ > 0 take part.
 *
 * @param up,dn   edge end nodes, oriented by flow sign (flow runs up -> dn).
 * @param absQ    |Q_e|;  @param lagQ  |Q_e|·t_e (see conduitLagFlow); 0 for non-conduits.
 * @param qlat_pos  max(lateral inflow, 0) per node, or nullptr.
 * @param out     length n_nodes, overwritten.
 */
inline void computeSignalLag(int n_edges, const int* up, const int* dn,
                             const double* absQ, const double* lagQ,
                             int n_nodes, const double* qlat_pos,
                             double t_elapsed, double* out,
                             SignalLagStats* stats = nullptr) {
    SignalLagStats st;
    std::fill(out, out + std::max(n_nodes, 0), 0.0);
    if (n_nodes <= 0) { if (stats) *stats = st; return; }
    const auto N = static_cast<std::size_t>(n_nodes);

    std::vector<double> W(N, 0.0);
    std::vector<int> indeg(N, 0), ecount(N, 0);   // ecount: in-edge CSR counts
    std::vector<int> valid;                         // indices of participating edges
    valid.reserve(static_cast<std::size_t>(std::max(n_edges, 0)));
    for (int e = 0; e < n_edges; ++e) {
        const int a = up[e], b = dn[e];
        if (a < 0 || a >= n_nodes || b < 0 || b >= n_nodes) continue;
        if (!(absQ[e] > 0.0)) continue;
        valid.push_back(e);
        W[static_cast<std::size_t>(b)] += absQ[e];
        ++indeg[static_cast<std::size_t>(b)];
        ++ecount[static_cast<std::size_t>(a)];      // out-degree for the CSR below
    }
    if (qlat_pos)
        for (std::size_t x = 0; x < N; ++x) W[x] += std::max(qlat_pos[x], 0.0);

    // CSR of out-edges (for Kahn) and in-edges (for Gauss-Seidel).
    std::vector<int> ooff(N + 1, 0), ioff(N + 1, 0);
    for (std::size_t x = 0; x < N; ++x) { ooff[x + 1] = ooff[x] + ecount[x]; ioff[x + 1] = ioff[x] + indeg[x]; }
    std::vector<int> oedge(valid.size()), iedge(valid.size());
    {
        std::vector<int> oc(ooff.begin(), ooff.end() - 1), ic(ioff.begin(), ioff.end() - 1);
        for (int e : valid) {
            oedge[static_cast<std::size_t>(oc[static_cast<std::size_t>(up[e])]++)] = e;
            iedge[static_cast<std::size_t>(ic[static_cast<std::size_t>(dn[e])]++)] = e;
        }
    }
    auto solveNode = [&](std::size_t x) {
        if (!(W[x] > 0.0)) return 0.0;
        double num = 0.0;
        for (int k = ioff[x]; k < ioff[x + 1]; ++k) {
            const int e = iedge[static_cast<std::size_t>(k)];
            num += absQ[e] * out[up[e]] + lagQ[e];
        }
        return num / W[x];
    };

    // Kahn pass.
    std::vector<int> rem(indeg), queue;
    std::vector<char> done(N, 0);
    queue.reserve(N);
    for (std::size_t x = 0; x < N; ++x) if (rem[x] == 0) queue.push_back(static_cast<int>(x));
    for (std::size_t qi = 0; qi < queue.size(); ++qi) {
        const auto x = static_cast<std::size_t>(queue[qi]);
        out[x] = solveNode(x);
        done[x] = 1;
        for (int k = ooff[x]; k < ooff[x + 1]; ++k) {
            const auto y = static_cast<std::size_t>(dn[oedge[static_cast<std::size_t>(k)]]);
            if (--rem[y] == 0) queue.push_back(static_cast<int>(y));
        }
    }

    // Nodes in or below a flow cycle.
    std::vector<int> cyc;
    for (std::size_t x = 0; x < N; ++x) if (!done[x]) cyc.push_back(static_cast<int>(x));
    st.cycle_nodes = static_cast<int>(cyc.size());
    if (!cyc.empty()) {
        // Reachable from a source: q⁺ > 0, or an in-edge from a finalised node.
        std::vector<char> reach(N, 0);
        std::vector<int> stack;
        for (int xi : cyc) {
            const auto x = static_cast<std::size_t>(xi);
            bool seed = qlat_pos && qlat_pos[x] > 0.0;
            for (int k = ioff[x]; k < ioff[x + 1] && !seed; ++k)
                if (done[static_cast<std::size_t>(up[iedge[static_cast<std::size_t>(k)]])]) seed = true;
            if (seed) { reach[x] = 1; stack.push_back(xi); }
        }
        while (!stack.empty()) {
            const auto x = static_cast<std::size_t>(stack.back()); stack.pop_back();
            for (int k = ooff[x]; k < ooff[x + 1]; ++k) {
                const auto y = static_cast<std::size_t>(dn[oedge[static_cast<std::size_t>(k)]]);
                if (!done[y] && !reach[y]) { reach[y] = 1; stack.push_back(static_cast<int>(y)); }
            }
        }
        std::vector<int> gs;
        for (int xi : cyc) { if (reach[static_cast<std::size_t>(xi)]) gs.push_back(xi); else ++st.held_nodes; }
        bool converged = gs.empty();
        // Spec: at most n_nodes sweeps; floored at 1000 so a small cycle
        // (geometric rate ~ recirculated fraction) can reach 1e-12.
        const int max_sw = std::max(n_nodes, 1000);
        for (int sw = 0; sw < max_sw && !converged; ++sw) {
            double dmax = 0.0, tmax = 0.0;
            for (int xi : gs) {
                const auto x = static_cast<std::size_t>(xi);
                const double t = solveNode(x);
                dmax = std::max(dmax, std::fabs(t - out[x]));
                out[x] = t;
                tmax = std::max(tmax, t);
            }
            st.sweeps = sw + 1;
            if (dmax <= 1.0e-12 * tmax) converged = true;
        }
        st.unconverged = !converged;
    }

    for (std::size_t x = 0; x < N; ++x) {
        out[x] = std::min(out[x], std::max(t_elapsed, 0.0));
        st.max_lag = std::max(st.max_lag, out[x]);
    }
    if (stats) *stats = st;
}

/// τ_i(x) = (mm_i − 1) · T̄(x). Exactly 0.0 at mm_i == 1.0 for any T̄ — the
/// invariant the whole design rests on (nominal member never phase-shifts).
inline double phaseOffset(double mm, double tbar) noexcept {
    return (mm - 1.0) * tbar;
}

/**
 * @brief Bounded, evenly-spaced circular history of h_det planes, sampled by
 *        linear interpolation for the phase-coordinate reconstruction.
 *
 * Enforces a minimum push spacing so a horizon can be covered within
 * max_planes regardless of the caller's (possibly adaptive) step size.
 * Queries before the oldest retained plane clamp to the oldest plane
 * (fail-safe: degrades to LESS spread early on, same shape as the existing
 * amplitude-channel spin-up); queries after the newest clamp to the newest.
 */
class DetHistoryRing {
public:
    /// (Re)configure storage. min_spacing <= 0 disables spacing suppression
    /// (every push() is stored, subject to the capacity wrap).
    void configure(int n_nodes, int max_planes, double min_spacing) noexcept {
        n_nodes_ = std::max(0, n_nodes);
        cap_ = std::max(2, max_planes);
        min_spacing_ = std::max(0.0, min_spacing);
        reset();
    }

    /// Clear all stored planes (does not change configuration).
    void reset() noexcept {
        times_.clear();
        planes_.clear();
        head_ = 0;
        count_ = 0;
    }

    bool empty() const noexcept { return count_ == 0; }

    /// Number of planes currently stored.
    int count() const noexcept { return count_; }
    /// Current minimum push spacing (s).
    double spacing() const noexcept { return min_spacing_; }
    /// Time of the i-th stored plane, oldest = 0.
    double timeAtLogical(int i) const noexcept { return timeAt_(i); }

    /// Raise the push spacing to @p s and thin the stored planes to it (L-8c §3).
    /// Walks newest to oldest, always keeps the newest, keeps an older plane only
    /// if it is >= s older than the last kept one. Never resets, never lowers the
    /// spacing; order and the plane values are untouched. No-op when s <= spacing.
    void respace(double s) noexcept {
        if (!(s > min_spacing_)) return;
        min_spacing_ = s;
        if (count_ < 2) return;
        std::vector<int> keep;  // logical indices, newest first
        keep.push_back(count_ - 1);
        double t_kept = timeAt_(count_ - 1);
        for (int i = count_ - 2; i >= 0; --i) {
            if (t_kept - timeAt_(i) >= s) { keep.push_back(i); t_kept = timeAt_(i); }
        }
        const int m = static_cast<int>(keep.size());
        if (m == count_) return;
        std::vector<double> nt(static_cast<std::size_t>(cap_), 0.0);
        std::vector<double> np(static_cast<std::size_t>(cap_) * static_cast<std::size_t>(n_nodes_), 0.0);
        for (int j = 0; j < m; ++j) {            // oldest first
            const int li = keep[static_cast<std::size_t>(m - 1 - j)];
            const int slot = slotOf_(li);
            nt[static_cast<std::size_t>(j)] = times_[static_cast<std::size_t>(slot)];
            std::copy(&planes_[static_cast<std::size_t>(slot) * static_cast<std::size_t>(n_nodes_)],
                      &planes_[static_cast<std::size_t>(slot) * static_cast<std::size_t>(n_nodes_)] + n_nodes_,
                      &np[static_cast<std::size_t>(j) * static_cast<std::size_t>(n_nodes_)]);
        }
        times_.swap(nt); planes_.swap(np);
        head_ = 0; count_ = m;
    }

    /// Store plane at time t (length n_nodes_). Skipped if a plane was
    /// already pushed within min_spacing_ of t (except the very first push,
    /// which always stores). On overflow, evicts the oldest plane.
    void push(double t, const double* plane) noexcept {
        if (n_nodes_ <= 0) return;
        if (times_.empty())
            ensureStorage_();
        if (count_ > 0) {
            const double t_last = times_[lastIndex_()];
            if (t - t_last < min_spacing_) return;
        }
        const int slot = (head_ + count_) % cap_;
        std::copy(plane, plane + n_nodes_, &planes_[static_cast<std::size_t>(slot) * static_cast<std::size_t>(n_nodes_)]);
        times_[static_cast<std::size_t>(slot)] = t;
        if (count_ < cap_) {
            ++count_;
        } else {
            head_ = (head_ + 1) % cap_;  // overwrote the oldest slot; advance head
        }
    }

    /// Sample node `node` at time t_query via linear interpolation between
    /// the two bracketing stored planes; clamps outside the stored range.
    /// Returns 0.0 if empty or node is out of range (caller should guard
    /// with empty() first; this is a defensive fallback, not a contract).
    double sample(double t_query, int node) const noexcept {
        if (count_ == 0 || node < 0 || node >= n_nodes_) return 0.0;
        if (count_ == 1) return at_(0, node);

        const double t_oldest = times_[static_cast<std::size_t>(oldestSlot_())];
        const double t_newest = times_[static_cast<std::size_t>(lastIndex_())];
        if (t_query <= t_oldest) return at_(0, node);
        if (t_query >= t_newest) return at_(count_ - 1, node);

        // Binary search over logical index [0, count_) for the bracket.
        int lo = 0, hi = count_ - 1;
        while (hi - lo > 1) {
            const int mid = (lo + hi) / 2;
            if (timeAt_(mid) <= t_query) lo = mid; else hi = mid;
        }
        const double t0 = timeAt_(lo), t1 = timeAt_(hi);
        const double v0 = at_(lo, node), v1 = at_(hi, node);
        if (t1 <= t0) return v0;
        const double w = (t_query - t0) / (t1 - t0);
        return v0 + w * (v1 - v0);
    }

private:
    int n_nodes_ = 0;
    int cap_ = 2;
    double min_spacing_ = 0.0;
    std::vector<double> times_;
    std::vector<double> planes_;  // cap_ * n_nodes_, row-major by physical slot
    int head_ = 0;   // physical slot of the oldest stored plane
    int count_ = 0;  // number of valid planes currently stored

    void ensureStorage_() noexcept {
        times_.assign(static_cast<std::size_t>(cap_), 0.0);
        planes_.assign(static_cast<std::size_t>(cap_) * static_cast<std::size_t>(n_nodes_), 0.0);
    }

    int oldestSlot_() const noexcept { return head_; }
    int lastIndex_() const noexcept { return (head_ + count_ - 1) % cap_; }

    // logical index i in [0, count_) -> physical slot
    int slotOf_(int i) const noexcept { return (head_ + i) % cap_; }
    double timeAt_(int i) const noexcept { return times_[static_cast<std::size_t>(slotOf_(i))]; }
    double at_(int i, int node) const noexcept {
        const int slot = slotOf_(i);
        return planes_[static_cast<std::size_t>(slot) * static_cast<std::size_t>(n_nodes_) + static_cast<std::size_t>(node)];
    }
};

}  // namespace openswmm::uncertainty

#endif  // OPENSWMM_ENGINE_UNCERTAINTY_ROM_PHASE_COORDINATE_HPP

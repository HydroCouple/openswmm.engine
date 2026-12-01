/**
 * @file RomFlowSplit.hpp
 * @brief L-1d -- the 1D ROM's Manning sensitivity phi = dh/d(ln n) below a flow
 *        split (docs/uncertainty/notes/L1_LATERALS_SPEC.md, L1_LATERALS_CAUSE.md).
 *
 * The H17 sweep (RomFlowResponse.hpp) lets every node pass its own outflow
 * again with the heads downstream of it given. That is right where a node has
 * one way out, because then the outflow of the branch below is fixed by node
 * continuity. Below a split (a node with two or more outlets with positive
 * slope: a weir or orifice beside a pipe) the branch carries whatever the
 * split sends it, and the perturbation of the branch flow dI is not zero:
 * the pipe below the split is a pipe between two held heads. The sweep treats
 * it as a pipe with a free downstream end and reads a head 10-80x too large.
 *
 * Law (spec section 2): on the set K of nodes a split can reach, node
 * continuity on the perturbation, sum_out dQ - sum_in dQ = 0, is solved
 * directly (AdditiveSystem, the same column-dominant M-matrix machinery as the
 * rain channel). Every other node runs today's sweep unchanged, so a network
 * without a split is bit-identical to RomFlowResponse.hpp by construction.
 *
 * Dependency: RomAdditiveChannel.hpp (header only).
 */
#pragma once

#include "RomAdditiveChannel.hpp"
#include "RomFlowResponse.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace openswmm::uncertainty {

struct FlowResponseSolver {
    AdditiveSystem sys;
    PHOperator op;

    // Diagnostics (cumulative unless noted).
    long split_steps = 0;     ///< solves that used the direct law (K non-empty)
    int last_k = 0;           ///< |K| of the last solve
    int max_k = 0;            ///< largest |K| seen
    int closed_nodes = 0;     ///< last solve: nodes held because they form a closed circulation
    long fallbacks = 0;       ///< direct solve failed its check and the plain sweep was used

    /// Fill phi (size n). Same contract as solveFlowResponse. Returns its pass count.
    int solve(int n, const std::vector<FlowEdge>& edges, std::vector<double>& phi,
              const std::vector<char>* pinned) {
        last_k = 0;
        closed_nodes = 0;
        const auto un = static_cast<std::size_t>(std::max(n, 0));
        auto plain = [&]() { return solveFlowResponse(n, edges, phi, 50, pinned); };
        if (n <= 0) return plain();

        auto coef = [](const FlowEdge& e) { return e.conduit ? e.ju : e.d; };
        auto active = [&](int v) { return v >= 0 && v < n; };
        auto is_pinned = [&](int i) {
            return pinned && static_cast<std::size_t>(i) < pinned->size() && (*pinned)[static_cast<std::size_t>(i)] != 0;
        };

        // Outgoing edges per node and the positive outgoing slope.
        std::vector<std::vector<int>> outs(un);
        std::vector<double> den(un, 0.0);
        for (int k = 0; k < static_cast<int>(edges.size()); ++k) {
            const auto& e = edges[static_cast<std::size_t>(k)];
            if (!active(e.up)) continue;
            outs[static_cast<std::size_t>(e.up)].push_back(k);
            den[static_cast<std::size_t>(e.up)] += coef(e);
        }
        std::vector<char> held(un, 0), split(un, 0);
        for (int i = 0; i < n; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            held[ui] = (is_pinned(i) || !(den[ui] > 0.0)) ? 1 : 0;
        }
        bool any_split = false;
        for (int i = 0; i < n; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            if (held[ui]) continue;
            int npos = 0;
            for (int k : outs[ui]) if (coef(edges[static_cast<std::size_t>(k)]) > 0.0) ++npos;
            if (npos >= 2) { split[ui] = 1; any_split = true; }
        }
        // A pinned node feeding a conduit also starts a reach.
        bool any_seed = any_split;
        if (!any_seed)
            for (const auto& e : edges)
                if (active(e.up) && is_pinned(e.up) && e.conduit && active(e.dn)) { any_seed = true; break; }
        if (!any_seed) return plain();

        // Reach T: seeds and their closure.
        std::vector<char> inT(un, 0);
        std::vector<int> stack;
        auto seed = [&](int v) {
            if (active(v) && !inT[static_cast<std::size_t>(v)]) { inT[static_cast<std::size_t>(v)] = 1; stack.push_back(v); }
        };
        for (const auto& e : edges) {
            if (!active(e.up)) continue;
            const auto uu = static_cast<std::size_t>(e.up);
            if (split[uu] && coef(e) > 0.0) seed(e.dn);
            else if (is_pinned(e.up) && e.conduit) seed(e.dn);
        }
        while (!stack.empty()) {
            const int u = stack.back();
            stack.pop_back();
            for (int k : outs[static_cast<std::size_t>(u)]) {
                const auto& e = edges[static_cast<std::size_t>(k)];
                if (coef(e) > 0.0 || (e.conduit && is_pinned(u))) seed(e.dn);
            }
        }

        // Unknowns K.
        std::vector<char> inK(un, 0);
        for (int i = 0; i < n; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            if (held[ui]) continue;
            if (inT[ui]) inK[ui] = 1;
        }
        for (const auto& e : edges) {
            if (!active(e.up) || !active(e.dn)) continue;
            const auto uu = static_cast<std::size_t>(e.up), ud = static_cast<std::size_t>(e.dn);
            if (split[uu] && !held[uu] && !held[ud] && coef(e) > 0.0) inK[uu] = 1;
        }
        // Closed circulations: keep only K nodes with a positive path inside K
        // to an edge that leaves K (one reverse BFS).
        std::vector<std::vector<int>> feeders(un);
        std::vector<char> reach(un, 0);
        stack.clear();
        for (const auto& e : edges) {
            if (!active(e.up) || !inK[static_cast<std::size_t>(e.up)] || !(coef(e) > 0.0)) continue;
            if (active(e.dn) && inK[static_cast<std::size_t>(e.dn)]) {
                feeders[static_cast<std::size_t>(e.dn)].push_back(e.up);
            } else if (!reach[static_cast<std::size_t>(e.up)]) {
                reach[static_cast<std::size_t>(e.up)] = 1;
                stack.push_back(e.up);
            }
        }
        while (!stack.empty()) {
            const int u = stack.back();
            stack.pop_back();
            for (int f : feeders[static_cast<std::size_t>(u)])
                if (!reach[static_cast<std::size_t>(f)]) { reach[static_cast<std::size_t>(f)] = 1; stack.push_back(f); }
        }
        int k_count = 0, closed = 0;
        std::vector<char> given(un, 0);   // phi fixed before the sweep: K (solved) and closed nodes (held at 0)
        for (int i = 0; i < n; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            if (!inK[ui]) continue;
            if (reach[ui]) { ++k_count; given[ui] = 1; }
            else { inK[ui] = 0; given[ui] = 1; ++closed; }
        }
        closed_nodes = closed;
        if (k_count == 0) return plain();

        // Rows (spec section 2.4 / 3.2).
        op.n = n;
        op.Q.assign(un, 0.0);
        op.Rdiag.clear();
        op.two_way.clear();
        op.one_way.clear();
        rhs_.assign(un, 0.0);
        for (const auto& e : edges) {
            if (!active(e.up)) continue;
            const bool ku = inK[static_cast<std::size_t>(e.up)] != 0;
            const bool kv = active(e.dn) && inK[static_cast<std::size_t>(e.dn)] != 0;
            if (ku && e.conduit) {
                op.one_way.push_back({e.up, kv ? e.dn : -1, e.ju});
                rhs_[static_cast<std::size_t>(e.up)] += e.q;
                if (kv) {
                    op.one_way.push_back({e.dn, e.up, -e.jd});
                    rhs_[static_cast<std::size_t>(e.dn)] -= e.q;
                }
            } else if (ku && !e.conduit) {
                if (e.d > 0.0) op.one_way.push_back({e.up, kv ? e.dn : -1, e.d});
            } else if (is_pinned(e.up) && e.conduit && kv) {
                op.one_way.push_back({e.dn, -1, -e.jd});
                rhs_[static_cast<std::size_t>(e.dn)] -= e.q;
            }
        }
        hold_.assign(un, 1);
        for (std::size_t i = 0; i < un; ++i) hold_[i] = inK[i] ? 0 : 1;
        sys.build(op, 1.0, hold_.data());
        x_.assign(un, 0.0);
        sys.step(rhs_.data(), x_.data());

        // Check: the row residual, recomputed from the edges (the structure
        // inflow d*phi_up of a receiving K row included: spec section 2.4 in*).
        // This is the only effective guard: AdditiveSystem::step() writes 0
        // for a non-finite value, so the finiteness test below cannot fail
        // today and is kept only in case step() stops doing that.
        bool ok = sys.built;
        for (std::size_t i = 0; i < un && ok; ++i) if (inK[i] && !std::isfinite(x_[i])) ok = false;
        if (ok) {
            res_.assign(un, 0.0);
            double scale = 0.0;
            for (const auto& e : edges) {
                if (!active(e.up)) continue;
                const bool ku = inK[static_cast<std::size_t>(e.up)] != 0;
                const bool kv = active(e.dn) && inK[static_cast<std::size_t>(e.dn)] != 0;
                const double pu = x_[static_cast<std::size_t>(e.up)];
                const double pv = active(e.dn) ? x_[static_cast<std::size_t>(e.dn)] : 0.0;
                if (e.conduit) {
                    const double dq = e.ju * pu + e.jd * pv - e.q;
                    if (ku) { res_[static_cast<std::size_t>(e.up)] += dq; scale += std::fabs(e.q); }
                    if (kv && (ku || is_pinned(e.up))) { res_[static_cast<std::size_t>(e.dn)] -= (e.ju * (ku ? pu : 0.0) + e.jd * pv - e.q); scale += std::fabs(e.q); }
                } else if (ku) {
                    res_[static_cast<std::size_t>(e.up)] += e.d * pu;
                    if (kv) res_[static_cast<std::size_t>(e.dn)] -= e.d * pu;
                }
            }
            double worst = 0.0;
            for (std::size_t i = 0; i < un; ++i) if (inK[i]) worst = std::max(worst, std::fabs(res_[i]));
            if (!(worst <= 1.0e-9 * (scale + 1.0e-12))) ok = false;
        }
        if (!ok) {
            ++fallbacks;
            return plain();
        }

        ++split_steps;
        last_k = k_count;
        max_k = std::max(max_k, k_count);
        phi.assign(un, 0.0);
        for (std::size_t i = 0; i < un; ++i) if (inK[i]) phi[i] = x_[i];
        return solveFlowResponse(n, edges, phi, 50, pinned, &given);
    }

private:
    std::vector<double> rhs_, x_, res_;
    std::vector<std::uint8_t> hold_;
};

}  // namespace openswmm::uncertainty

/**
 * @file TransportFlows.hpp
 * @brief Link flows that balance every node's water, for the two transport solvers.
 *
 * @details The routers do not close a node's water balance to the last drop: the volume of a
 * conduit is computed from depths, not from its end flows. A transport solver that carries mass on
 * the raw flows must then either lose mass or let water that does not exist pile up in its node
 * stores. Here the imbalance of each node is passed on to its main outlet, node by node in flow
 * order, so that every store ends the step at the router's volume and the difference leaves at the
 * outfalls. A conduit takes the correction along its whole length, so its volume is untouched.
 */
#ifndef OPENSWMM_QUALITY_TRANSPORT_FLOWS_HPP
#define OPENSWMM_QUALITY_TRANSPORT_FLOWS_HPP

#include <algorithm>
#include <cmath>
#include <vector>

#include "../core/SimulationContext.hpp"
#include "../hydraulics/Node.hpp"

namespace openswmm::quality {

/// Evaporation and seepage of one conduit, all barrels, ft3/s. Negative seepage is water gained.
struct LinkLoss {
    double evap = 0.0, seep = 0.0;
};
inline LinkLoss linkLoss(const SimulationContext& ctx, int link) {
    const int row = ctx.link_subtypes.conduit_row(link);
    if (row < 0)
        return {};
    const auto ur = static_cast<std::size_t>(row);
    const auto& cd = ctx.link_subtypes.conduits;
    const double barrels = std::max(cd.barrels[ur], 1);
    return {cd.evap_loss_rate[ur] * barrels, cd.seep_loss_rate[ur] * barrels};
}

/// Water withdrawn from a node by negative lateral flow and by spill to the 2D surface, ft3/s.
inline double nodeWithdrawal(const SimulationContext& ctx, std::size_t n) {
    const auto& nodes = ctx.nodes;
    const double spill = nodes.coupling_gross && n < nodes.coupling_spill_outflow.size()
                             ? nodes.coupling_spill_outflow[n]
                             : std::max(0.0, -nodes.coupling_inflow[n]);
    return spill + std::max(0.0, -(nodes.lat_flow[n] - nodes.coupling_inflow[n]));
}

/// Balanced mid-conduit flows of one routing step.
class TransportFlows {
public:
    /**
     * @brief Compute the balanced flows from the accepted hydraulics.
     * @param[in] ctx Accepted hydraulics of the step, external loads assembled.
     * @param[in] store Water each node holds at the start of the step, ft3.
     * @param[in] flood_loss Water each node loses for good through its rim, ft3/s, or empty.
     * @param[in] dt Routing step, s.
     * @param[in] storeless Predicate node -> true where the solver keeps no store.
     */
    template <class Storeless>
    void update(const SimulationContext& ctx, const std::vector<double>& store,
                const std::vector<double>& flood_loss, double dt, Storeless storeless) {
        const auto& links = ctx.links;
        const auto& nodes = ctx.nodes;
        const auto nl = static_cast<std::size_t>(ctx.n_links());
        const auto nn = static_cast<std::size_t>(ctx.n_nodes());
        q_.assign(links.flow.begin(), links.flow.begin() + static_cast<std::ptrdiff_t>(nl));
        orderNodes(ctx);

        surplus_.assign(nn, 0.0);
        for (std::size_t n = 0; n < nn; ++n) {
            double s = nodes.qual_vol_in[n] - dt * nodeWithdrawal(ctx, n);
            if (n < flood_loss.size())
                s -= dt * flood_loss[n];
            const int row = ctx.node_subtypes.storage_row(static_cast<int>(n));
            if (row >= 0)
                s -= ctx.node_subtypes.storages.evap_loss[static_cast<std::size_t>(row)] +
                     ctx.node_subtypes.storages.exfil_loss[static_cast<std::size_t>(row)];
            if (!storeless(n))
                s += store[n] - node::storeVolume(nodes, static_cast<int>(n));
            surplus_[n] = s;
        }
        // Kinematic wave reports the flow at the downstream end, the others at mid-conduit.
        const double centre = ctx.options.routing_model == RoutingModel::KINWAVE ? 1.0 : 0.5;
        gain_.assign(nl, 0.0);
        for (std::size_t l = 0; l < nl; ++l) {
            double& gain = gain_[l];
            if (links.type[l] == LinkType::CONDUIT) {
                const LinkLoss loss = linkLoss(ctx, static_cast<int>(l));
                gain = links.volume[l] - links.old_volume[l] + dt * (loss.evap + loss.seep);
            }
            if (links.node1[l] >= 0)
                surplus_[static_cast<std::size_t>(links.node1[l])] -= dt * q_[l] + centre * gain;
            if (links.node2[l] >= 0)
                surplus_[static_cast<std::size_t>(links.node2[l])] +=
                    dt * q_[l] + (centre - 1.0) * gain;
        }
        for (const int n : order_) {
            const auto un = static_cast<std::size_t>(n);
            const int l = outlet_[un];
            if (l < 0 || nodes.type[un] == NodeType::OUTFALL)
                continue;
            const auto ul = static_cast<std::size_t>(l);
            const bool forward = sign_[ul] > 0;
            const int to = forward ? links.node2[ul] : links.node1[ul];
            // Water the downstream half of a filling conduit needs. Below this flow it would draw on
            // the node downstream. The correction never causes that, and at an outfall it prevents
            // it: a boundary the router lets discharge supplies nothing. What is left of the
            // imbalance is made up by the solver's own store.
            const double q = std::fabs(q_[ul]);
            const double fill = std::max(0.0, (forward ? 1.0 - centre : centre) * gain_[ul] / dt);
            const bool outfall =
                to >= 0 && nodes.type[static_cast<std::size_t>(to)] == NodeType::OUTFALL;
            const double lowest = outfall ? fill - q : std::min(0.0, fill - q);
            double dq = std::max(surplus_[un] / dt, lowest);
            // A conduit takes no more extra water than it holds; the rest waits in the store.
            if (links.type[ul] == LinkType::CONDUIT)
                dq = std::min(
                    dq, std::max(lowest, std::min(links.volume[ul], links.old_volume[ul]) / dt));
            q_[ul] += forward ? dq : -dq;
            surplus_[un] -= dq * dt;
            if (to >= 0)
                surplus_[static_cast<std::size_t>(to)] += dq * dt;
        }
    }
    double operator[](std::size_t link) const { return q_[link]; }
    bool empty() const { return q_.empty(); }

private:
    /// Upstream-to-downstream node order (kept while no flow reverses) and each node's main outlet.
    void orderNodes(const SimulationContext& ctx) {
        const auto& links = ctx.links;
        const auto nl = static_cast<std::size_t>(ctx.n_links());
        const auto nn = static_cast<std::size_t>(ctx.n_nodes());
        bool changed = sign_.size() != nl || order_.size() != nn;
        sign_.resize(nl, 0);
        for (std::size_t l = 0; l < nl; ++l) {
            const signed char s = q_[l] < 0.0 ? -1 : 1;
            changed = changed || s != sign_[l];
            sign_[l] = s;
        }
        outlet_.assign(nn, -1);
        for (std::size_t l = 0; l < nl; ++l) {
            const int from = sign_[l] > 0 ? links.node1[l] : links.node2[l];
            const int to = sign_[l] > 0 ? links.node2[l] : links.node1[l];
            // Without flow a structure passes nothing, and an outfall takes nothing.
            if (from < 0 || (q_[l] == 0.0 &&
                             (links.type[l] != LinkType::CONDUIT || to < 0 ||
                              ctx.nodes.type[static_cast<std::size_t>(to)] == NodeType::OUTFALL)))
                continue;
            int& best = outlet_[static_cast<std::size_t>(from)];
            if (best < 0 || std::fabs(q_[l]) > std::fabs(q_[static_cast<std::size_t>(best)]))
                best = static_cast<int>(l);
        }
        if (!changed)
            return;
        std::vector<int> waiting(nn, 0), first(nn + 1, 0), out(nl);
        for (std::size_t l = 0; l < nl; ++l) {
            const int from = sign_[l] > 0 ? links.node1[l] : links.node2[l];
            const int to = sign_[l] > 0 ? links.node2[l] : links.node1[l];
            if (from < 0 || to < 0)
                continue;
            ++first[static_cast<std::size_t>(from) + 1];
            ++waiting[static_cast<std::size_t>(to)];
        }
        for (std::size_t n = 0; n < nn; ++n)
            first[n + 1] += first[n];
        std::vector<int> fill(first.begin(), first.end() - 1);
        for (std::size_t l = 0; l < nl; ++l) {
            const int from = sign_[l] > 0 ? links.node1[l] : links.node2[l];
            const int to = sign_[l] > 0 ? links.node2[l] : links.node1[l];
            if (from >= 0 && to >= 0)
                out[static_cast<std::size_t>(fill[static_cast<std::size_t>(from)]++)] = to;
        }
        order_.clear();
        for (std::size_t n = 0; n < nn; ++n)
            if (waiting[n] == 0)
                order_.push_back(static_cast<int>(n));
        for (std::size_t i = 0; i < order_.size(); ++i) {
            const auto n = static_cast<std::size_t>(order_[i]);
            for (int k = first[n]; k < first[n + 1]; ++k) {
                const int to = out[static_cast<std::size_t>(k)];
                if (--waiting[static_cast<std::size_t>(to)] == 0)
                    order_.push_back(to);
            }
        }
        for (std::size_t n = 0; n < nn; ++n) // nodes on a loop
            if (waiting[n] > 0)
                order_.push_back(static_cast<int>(n));
    }

    std::vector<double> q_, surplus_, gain_;
    std::vector<signed char> sign_;
    std::vector<int> order_, outlet_;
};

} // namespace openswmm::quality

#endif

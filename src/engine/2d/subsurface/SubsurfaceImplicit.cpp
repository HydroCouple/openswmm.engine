// SPDX-License-Identifier: Apache-2.0
// GW_SOLVER IMPLICIT: every cell over one shared step. The lateral flow and the exchange with node
// beds are implicit in the heads; the columns advance one by one with the inflow those heads give,
// and passes correct the heads until flows and columns agree. The columns are solved on copies. A
// step is then booked once, through fireCell, with the solved column handed to it. What a cell's
// flows and its column still differ by is owed to the table (table_owed), so no water is lost.
#include "../../core/ProcessPerf.hpp"
#include "../../data/NodeData.hpp"
#include "../data/MeshData.hpp"
#include "../data/SolverOptions2D.hpp"
#include "../data/SurfaceStateData.hpp"
#include "../solver/InertialEdges.hpp"
#include "SigmaMoving.hpp"
#include "SubsurfaceSolver.hpp"
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>

namespace openswmm::twoD {
namespace {
constexpr double kBin = 60.0;         ///< s, resolution of the booked infiltration
constexpr double kShortestStep = 60.; ///< s, a step that does not converge is halved down to this
constexpr int kPasses = 10;
constexpr double kAgain = 0.1;       ///< a column is solved again when it is off by this share of
                                     ///< the tolerance
constexpr double kRest = 1.0e-4;     ///< m, inflow and deep loss a column at rest may wait for
constexpr double kRestPull = 1.0e-6; ///< 1/s, and the lateral coupling it may have
constexpr double kRestTime = 2048.;  ///< s, and how long
constexpr double kLeastStorage = 1.0e-3;
constexpr double kReduce = 1.0e-18; ///< the residual's square falls to this share
constexpr int kTry = 20;            ///< steps the diagonal gets before its progress is judged
constexpr int kMost = 80; ///< and how many it may be heading for; multigrid costs about as much

double harmonic(double a, double b) noexcept {
    return a + b > 0. ? 2. * a * b / (a + b) : 0.;
}
} // namespace

void SubsurfaceSolver::prepareImplicit(double epoch) {
    if (!implicitSolver() || implicit_)
        return;
    // What the shared step does not carry yet is refused, never dropped.
    const char* missing = !boundaries_.empty()    ? "[2D_AQUIFER_BOUNDARIES]"
                          : !sources_.empty()     ? "groundwater sources"
                          : tr_.n_species > 0     ? "groundwater quality"
                          : heat_.active()        ? "ground heat"
                          : lid_receipts_enabled_ ? "LID units that exchange with the aquifer"
                                                  : nullptr;
    for (int i = 0; i < state_.n_cells && !missing; ++i)
        if (covers(i) &&
            (state_.closure[i] == static_cast<int>(GwClosure::ENSLAVED) ||
             (state_.closure[i] == static_cast<int>(GwClosure::SIGMA) && !options_.moving_layers)))
            missing = "CLOSURE ENSLAVED, or CLOSURE SIGMA without SIGMA_LAYERS MOVING";
    if (missing)
        throw std::runtime_error(std::string("GW_SOLVER IMPLICIT does not support ") + missing +
                                 " yet; use GW_SOLVER CLOCK.");
    const auto n = static_cast<std::size_t>(state_.n_cells);
    const auto ne = state_.eacc_L.size();
    GwImplicitState s;
    s.time = s.planned = epoch;
    s.step = std::min(options_.maxStep(), kShortestStep);
    s.taken.assign(n, 0.);
    s.node_out.assign(node_beds_.size(), 0.);
    s.node_new.assign(node_beds_.size(), 0.);
    for (auto* v : {&s.given, &s.open, &s.along, &s.contact})
        v->assign(node_beds_.size(), 0.);
    s.table.resize(n);
    for (std::size_t i = 0; i < n; ++i)
        s.table[i] = state_.z_bed[i] + state_.hg[i];
    s.binned = s.sampled = s.published = epoch;
    s.storage.resize(n);
    for (std::size_t i = 0; i < n; ++i)
        s.storage[i] = covers(static_cast<int>(i)) ? specificYieldOf(static_cast<int>(i)) : 1.;
    s.row.assign(n, -1);
    for (int i = 0; i < state_.n_cells; ++i)
        if (covers(i)) {
            s.row[i] = static_cast<int>(s.cells.size());
            s.cells.push_back(i);
        }
    for (std::size_t e = 0; e < ne; ++e)
        if (covers(edges_->cL[e]) && covers(edges_->cR[e])) {
            s.faces.push_back(static_cast<int>(e));
            s.factor.push_back(harmonic(state_.Ks[edges_->cL[e]], state_.Ks[edges_->cR[e]]) *
                               edges_->xi[e] * edges_->inv_dx_normal[e]);
        }
    // Each row's faces, with the row on the other side.
    const std::size_t rows = s.cells.size();
    s.ptr.assign(rows + 1, 0);
    for (int e : s.faces) {
        ++s.ptr[s.row[edges_->cL[e]] + 1];
        ++s.ptr[s.row[edges_->cR[e]] + 1];
    }
    for (std::size_t r = 0; r < rows; ++r)
        s.ptr[r + 1] += s.ptr[r];
    s.other.resize(2 * s.faces.size());
    s.face.resize(2 * s.faces.size());
    auto next = s.ptr;
    for (std::size_t f = 0; f < s.faces.size(); ++f) {
        const int a = s.row[edges_->cL[s.faces[f]]], b = s.row[edges_->cR[s.faces[f]]];
        s.other[next[a]] = b;
        s.face[next[a]++] = static_cast<int>(f);
        s.other[next[b]] = a;
        s.face[next[b]++] = static_cast<int>(f);
    }
    implicit_.emplace(std::move(s));
}

// Each bed exchanges with its node as the routing goes: by the pipe's head now and a predicted
// table, which moves with the flow by the cell's measured response and with what the neighbours
// (their tables held) take or give, and never more than the node can spare. What the last step
// owed the node (nacc) goes with it, evenly until the next step is due; what the node cannot
// supply of that, the next step takes out of the cell again.
void SubsurfaceSolver::deliverNodeExchange(const NodeData& nodes, double end, bool all) {
    perf::ProcessTimer timer(perf::ProcessPhase::gw_node_exchange);
    auto& s = *implicit_;
    const double begin = s.sampled, dt = end - begin;
    if (!(dt > 0.) && !all)
        return;
    const double share = all ? 1. : std::min(1., dt / std::max(dt, s.planned - begin));
    const double l12 = opts_->len_1d_to_2d, v12 = opts_->vol_1d_to_2d;
    for (std::size_t b = 0; b < node_beds_.size(); ++b) {
        const auto& bed = node_beds_[b];
        const auto ni = static_cast<std::size_t>(bed.node);
        if (bed.cell < 0 || ni >= nodes.invert_elev.size())
            continue;
        const auto u = static_cast<std::size_t>(bed.cell);
        const double contact = nodes.invert_elev[ni] * l12 - bed.dC;
        const double pipe = (nodes.invert_elev[ni] + nodes.depth[ni]) * l12;
        const double cond = bedConductance(bed);
        const double bottom = state_.z_bed[u];
        double& table = s.table[u];
        s.contact[b] = contact;
        double pull = 0., toward = 0.; // m2/s, m3/s
        const auto r = static_cast<std::size_t>(s.row[u]);
        for (int k = s.ptr[r]; k < s.ptr[r + 1]; ++k) {
            const auto v = static_cast<std::size_t>(s.cells[s.other[k]]);
            const double there = state_.z_bed[v] + state_.hg[v];
            const double g = s.factor[s.face[k]] * (table > there ? table - bottom : state_.hg[v]);
            pull += g;
            toward += g * there;
        }
        const double holds = s.storage[u] * state_.area[u] + pull * dt; // m2
        if (cell_beds_[u].front() == b)
            table = std::clamp(table + (toward - pull * table) * dt / holds, bottom,
                               bottom + state_.zs[u]);
        double live = 0.; // m3, + to the node
        bool follows = false;
        if (dt > 0.) {
            follows = table >= contact;
            live = cond * (std::max(table, contact) - pipe) * dt /
                   (follows ? 1. + cond * dt / holds : 1.);
            // Not more than the aquifer holds, or has room for.
            const double most = (table - bottom) * holds,
                         least = -std::max(0., bottom + state_.zs[u] - table) * holds;
            follows = follows && live <= most && live >= least;
            live = std::clamp(live, least, most);
        }
        double owed = -state_.nacc[b] * share, vol = live + owed; // m3, + to the node
        if (vol < 0.) {
            const double held = std::max(0., nodes.volume[ni]) * v12;
            const double spare =
                std::max(0., held - node_drawn_gw_[ni]) + std::max(0., nodes.inflow[ni]) * v12 * dt;
            if (vol < -spare) {
                vol = -spare;
                live = std::clamp(live, vol, std::max(0., live));
                owed = vol - live;
                follows = false;
            }
            node_drawn_gw_[ni] += std::min(-vol, std::max(0., held - node_drawn_gw_[ni]));
            bed_recharge_vol_[b] -= vol;
        }
        table -= live / holds;
        s.given[b] += live;
        if (follows) {
            s.open[b] += dt;
            s.along[b] += table * dt;
        }
        state_.nacc[b] += owed;
        bed_exchange_cum_[b] += vol;
        node_exchange_vol_[ni] += vol;
    }
    s.sampled = end;
}

void SubsurfaceSolver::advanceImplicit(double end, SurfaceStateData& surface, bool finish) {
    auto& s = *implicit_;
    const double previous = s.published;
    s.finishing = finish;
    if (surface.nodes_1d)
        deliverNodeExchange(*surface.nodes_1d, end, false);
    const double slack = 1e-9 * std::max(1., end);
    const bool due = finish || end >= s.planned - slack;
    if (end > s.time && (due || end - s.binned >= kBin - slack)) {
        // Close a bin: what the surface booked by now, and its depth.
        s.bins.push_back({end, state_.xacc_from_surface, surface.depth});
        s.binned = end;
    }
    if (due && end > s.time) {
        s.window = end - s.time;
        double h = s.window;
        while (s.time < end) {
            if (h > end - s.time - slack)
                h = end - s.time;
            int passes = 0;
            const double to = h == end - s.time ? end : s.time + h;
            if (!solveImplicit(to, passes) && h > 2. * kShortestStep) {
                h *= .5;
                s.step = std::max(kShortestStep, .5 * s.step);
                ++s.halvings;
                continue;
            }
            bookImplicit(to, end, surface);
            if (passes <= 3)
                s.step = std::min(options_.maxStep(), 2. * s.step);
        }
        s.bins.clear();
        for (auto* v : {&s.given, &s.open, &s.along, &s.node_new})
            std::fill(v->begin(), v->end(), 0.);
        for (int i : s.cells)
            s.table[i] = state_.z_bed[i] + state_.hg[i];
        s.planned = (std::floor((end + slack) / s.step) + 1.) * s.step;
        if (finish && surface.nodes_1d)
            deliverNodeExchange(*surface.nodes_1d, end, true); // no later step will
    }
    s.published = end;
    if (s.cells.empty())
        return;
    for (int cell : s.cells) {
        const double step = state_.infil_interval[cell];
        if (step > 0 && std::floor(end / step) > std::floor(previous / step))
            publishCellInfiltration(cell, surface, step, end);
    }
}

// Conductance of a bed, m2/s (sampleNodeExchange's law).
double SubsurfaceSolver::bedConductance(const GwNodeBed& bed) const {
    const auto u = static_cast<std::size_t>(bed.cell);
    return (bed.Kc > 0. && bed.dC > 0.)
               ? bed.Kc * bed.area / bed.dC
               : state_.Ks[u] * bed.area / std::max(.5 * state_.zs[u], 1e-12);
}

// Outflow (m3/s) of a cell through one bed at table elevation `head`, and its slope: what the node
// was given, and what a table other than the predicted one changes. A table under the bed's contact
// does not change the leakage.
double SubsurfaceSolver::bedOutflow(int cell, std::size_t b, double head, double& slope) const {
    const auto& s = *implicit_;
    const double rate = s.given[b] / s.window;
    slope = 0.;
    if (!(state_.hg[static_cast<std::size_t>(cell)] > 0.) || !(s.open[b] > 0.))
        return rate;
    const double cond = bedConductance(node_beds_[b]) * s.open[b] / s.window;
    slope = head >= s.contact[b] ? cond : 0.;
    return rate + cond * (std::max(head, s.contact[b]) - s.along[b] / s.open[b]);
}

// Solve every cell from its own last time to `to`, on copies. True when flows and columns agree
// within GW_TOLERANCE.
bool SubsurfaceSolver::solveImplicit(double to, int& passes) {
    perf::ProcessTimer timer(perf::ProcessPhase::gw_clock);
    auto& s = *implicit_;
    const std::size_t rows = s.cells.size(), nf = s.faces.size();
    const double dt = to - s.time, tol = options_.tolerance;
    s.share = dt / (s.bins.back().end - s.time);
    s.result.resize(rows);
    for (auto* v : {&s.head, &s.mean, &s.flow, &s.used, &s.fixed, &s.bed_c, &s.bed_h, &s.bed_q,
                    &s.pull, &s.diag, &s.rhs, &s.dx})
        v->assign(rows, 0.);
    s.conduct.resize(nf);
    const auto rate = [&](std::size_t r) { return dt / state_.area[s.cells[r]]; };

    // What each cell gains whatever its head: pending face flows, conduit seepage, water owed.
    for (std::size_t r = 0; r < rows; ++r) {
        const int i = s.cells[r];
        double pending = state_.table_owed[i] + state_.lacc[i] * s.share;
        for (int k = edges_->cell_ptr[i]; k < edges_->cell_ptr[i + 1]; ++k) {
            const auto e = static_cast<std::size_t>(edges_->cell_edge[k]);
            if (e < state_.eacc_L.size())
                pending += edges_->cell_sign[k] > 0 ? state_.eacc_L[e] : state_.eacc_R[e];
        }
        for (const auto b : cell_beds_[i])
            pending -= state_.nacc[b] + s.node_new[b];
        s.fixed[r] = pending / state_.area[i];
        s.mean[r] = s.head[r] = state_.z_bed[i] + state_.hg[i];
        s.result[r].solved = s.result[r].idle = s.result[r].awake = false;
    }
    for (std::size_t f = 0; f < nf; ++f) { // the donor's saturated depth, held over the step
        const int l = edges_->cL[s.faces[f]], q = edges_->cR[s.faces[f]];
        const int up = state_.z_bed[l] + state_.hg[l] > state_.z_bed[q] + state_.hg[q] ? l : q;
        s.conduct[f] = s.factor[f] * state_.hg[up];
    }
    // The beds of a cell as outflow bed_q + bed_c (head - bed_h), m3/s.
    const auto beds = [&](const std::vector<double>& at) {
        for (std::size_t r = 0; r < rows; ++r) {
            double c = 0., q = 0., slope = 0.;
            for (const auto b : cell_beds_[s.cells[r]]) {
                q += bedOutflow(s.cells[r], b, at[r], slope);
                c += slope;
            }
            s.bed_c[r] = c;
            s.bed_q[r] = q;
            s.bed_h[r] = at[r];
        }
    };
    // Depth each cell gains over the step with the heads `at`.
    const auto gains = [&](const std::vector<double>& at, std::vector<double>& out) {
        for (std::size_t r = 0; r < rows; ++r)
            out[r] = s.fixed[r] - (s.bed_q[r] + s.bed_c[r] * (at[r] - s.bed_h[r])) * rate(r);
        for (std::size_t f = 0; f < nf; ++f) {
            const int a = s.row[edges_->cL[s.faces[f]]], b = s.row[edges_->cR[s.faces[f]]];
            const double q = s.conduct[f] * (at[a] - at[b]);
            out[a] -= q * rate(a);
            out[b] += q * rate(b);
        }
    };
    const int threads = opts_ ? std::max(1, opts_->num_threads) : 1;
    double miss = 0.;
    s.gridded = false;
    for (passes = 0; passes < kPasses; ++passes) {
        if (passes > 0)
            s.head = s.mean;
        beds(s.head);
        gains(s.head, s.flow);
        miss = 0.;
        for (std::size_t r = 0; r < rows; ++r)
            miss = std::max(miss, std::abs(s.flow[r] - s.used[r]));
        if (passes > 0 && miss <= tol)
            break;
        for (std::size_t r = 0; r < rows; ++r) {
            const int i = s.cells[r];
            s.diag[r] = s.storage[i] * state_.area[i] / dt + s.bed_c[r];
            s.rhs[r] = (s.flow[r] - s.used[r]) * state_.area[i] / dt;
        }
        solveHeads();
        for (std::size_t r = 0; r < rows; ++r)
            s.head[r] += s.dx[r];
        gains(s.head, s.flow);
        for (std::size_t r = 0; r < rows; ++r) {
            double c = s.bed_c[r];
            for (int k = s.ptr[r]; k < s.ptr[r + 1]; ++k)
                c += s.conduct[s.face[k]];
            s.pull[r] = c / state_.area[s.cells[r]];
        }
#if defined(SWMM_USE_OPENMP)
#pragma omp parallel for schedule(dynamic, 64) num_threads(threads)
#endif
        for (int k = 0; k < static_cast<int>(rows); ++k) {
            const auto r = static_cast<std::size_t>(k);
            const int i = s.cells[r];
            auto& out = s.result[r];
            const double mean = s.mean[r], before = s.used[r];
            if (passes > 0) {
                const double now =
                    s.flow[r] - (out.solved ? s.pull[r] * dt * (mean - s.head[r]) : 0.);
                if (std::abs(now - before) <= kAgain * tol)
                    continue;
            }
            const bool moved = out.solved;
            s.used[r] = advanceImplicitCell(r, to);
            s.mean[r] = out.solved && s.pull[r] > 0.
                            ? s.head[r] + (s.flow[r] - s.used[r]) / (s.pull[r] * dt)
                            : s.head[r];
            // The response, from two solved passes; a column at rest takes any flow and shows none.
            const double rise = s.mean[r] - mean;
            if (moved && out.solved && (s.used[r] - before) * rise > 0. && std::abs(rise) > 1e-6) {
                // Too small a response makes the neighbours overshoot, too large a one only costs
                // passes, so it rises at once and falls gradually.
                const double now =
                    std::clamp((s.used[r] - before) / rise, kLeastStorage,
                               std::max(kLeastStorage, state_.theta_s[i] - state_.theta_r[i]));
                s.storage[i] = now > s.storage[i] ? now : std::sqrt(now * s.storage[i]);
            }
        }
    }
    s.passes += static_cast<std::uint64_t>(passes);
    ++s.solves;
    // The flows that are booked: those at the mean heads, equal and opposite on every face.
    if (passes == kPasses) {
        s.head = s.mean;
        beds(s.head);
        gains(s.head, s.flow);
        miss = 0.;
        for (std::size_t r = 0; r < rows; ++r)
            miss = std::max(miss, std::abs(s.flow[r] - s.used[r]));
    }
    s.miss = miss;
    return miss <= tol;
}

// Conjugate gradients with the diagonal as preconditioner, or with multigrid once the diagonal
// proves slow, then for the rest of the step. Sums run in row order on one thread, so the result
// does not depend on THREADS.
void SubsurfaceSolver::solveHeads() {
    auto& s = *implicit_;
    const std::size_t rows = s.cells.size();
    auto &r = s.rhs, &x = s.dx;
    s.whole.resize(rows);
    s.z.resize(rows);
    s.p.resize(rows);
    s.q.resize(rows);
    std::fill(x.begin(), x.end(), 0.);
    double rz = 0.;
    for (std::size_t i = 0; i < rows; ++i) {
        s.whole[i] = s.diag[i];
        for (int k = s.ptr[i]; k < s.ptr[i + 1]; ++k)
            s.whole[i] += s.conduct[s.face[k]];
        s.p[i] = s.z[i] = r[i] / s.whole[i];
        rz += r[i] * s.z[i];
    }
    const double first = rz;
    double size = rz; // the residual's square over the diagonal, whatever the preconditioner
    const auto load = [&] {
        auto& m = s.grids.fine();
        if (m.rows() != static_cast<int>(rows)) {
            m.cols = static_cast<int>(rows);
            m.ptr.assign(1, 0);
            for (std::size_t i = 0; i < rows; ++i) {
                m.col.push_back(static_cast<int>(i));
                m.col.insert(m.col.end(), s.other.begin() + s.ptr[i],
                             s.other.begin() + s.ptr[i + 1]);
                m.ptr.push_back(static_cast<int>(m.col.size()));
            }
            m.val.resize(m.col.size());
        }
        for (std::size_t i = 0; i < rows; ++i) {
            m.val[m.ptr[i]] = s.whole[i];
            for (int k = s.ptr[i]; k < s.ptr[i + 1]; ++k)
                m.val[m.ptr[i] + 1 + k - s.ptr[i]] = -s.conduct[s.face[k]];
        }
    };
    const auto restart = [&] {
        s.grids.apply(r, s.z);
        s.p = s.z;
        rz = 0.;
        for (std::size_t i = 0; i < rows; ++i)
            rz += r[i] * s.z[i];
    };
    if (s.gridded) {
        load();
        restart();
    }
    for (int it = 0; it < 2000 && size > kReduce * first; ++it) {
        if (it == kTry && !s.gridded && std::log(size / first) * kMost > std::log(kReduce) * kTry) {
            load();
            s.grids.build();
            s.gridded = true;
            restart();
        }
        double pq = 0.;
        for (std::size_t i = 0; i < rows; ++i) {
            double sum = s.whole[i] * s.p[i];
            for (int k = s.ptr[i]; k < s.ptr[i + 1]; ++k)
                sum -= s.conduct[s.face[k]] * s.p[s.other[k]];
            s.q[i] = sum;
            pq += sum * s.p[i];
        }
        const double a = rz / pq;
        double next = 0.;
        for (std::size_t i = 0; i < rows; ++i) {
            x[i] += a * s.p[i];
            r[i] -= a * s.q[i];
            s.z[i] = r[i] / s.whole[i];
            next += r[i] * s.z[i];
        }
        size = next;
        if (s.gridded) {
            s.grids.apply(r, s.z);
            next = 0.;
            for (std::size_t i = 0; i < rows; ++i)
                next += r[i] * s.z[i];
        }
        for (std::size_t i = 0; i < rows; ++i)
            s.p[i] = s.z[i] + next / rz * s.p[i];
        rz = next;
        ++s.iterations;
    }
}

// One cell's column over [cell_completed_, to]. Returns the depth its saturated zone gained.
double SubsurfaceSolver::advanceImplicitCell(std::size_t r, double to) {
    auto& s = *implicit_;
    const int i = s.cells[r], m = state_.m_layers;
    const auto u = static_cast<std::size_t>(i), n = static_cast<std::size_t>(state_.n_cells);
    auto& out = s.result[r];
    const double A = state_.area[u], zs = state_.zs[u], from = cell_completed_[u], gain = s.flow[r];
    const bool awake = out.awake;
    out.solved = out.idle = false;
    out.awake = true;
    out.intake = 0.;
    // Water booked by `to`, and whether any arrived.
    double booked = 0.;
    for (const auto& bin : s.bins)
        if (bin.end <= to)
            booked = bin.booked[u];
    out.intake = std::max(0., booked - s.taken[u]);
    if (state_.closure[u] != static_cast<int>(GwClosure::SIGMA))
        return gain; // fireCell advances it with these flows
    double L = zs - state_.hg[u];
    if (!(state_.hg[u] > 0.))
        return gain;
    const double span = to - from;
    // A full column has no layers to solve. It stays full while the water at the ground covers what
    // it loses.
    const bool full = !(L > sigma::kMovingMinLength);
    if (full && -gain <= std::min(out.intake / A + surfaceDepthAt(i, s.time), state_.Ks[u] * span))
        return gain;
    const bool wet = out.intake > 0. || surfaceDepthAt(i, s.time) > 0.;
    if (!awake && !wet && cell_beds_[u].empty() && span < kRestTime &&
        std::abs(gain) + state_.c_loss[u] * state_.hg[u] / zs * span < kRest &&
        s.pull[r] < kRestPull && state_.et_pending[u] == 0. && !s.finishing) {
        out.idle = true;
        out.awake = false;
        return gain;
    }
    const auto p = paramsOf(i);
    thread_local std::vector<double> theta, edge, slope;
    theta.resize(m);
    edge.resize(m);
    slope.resize(m);
    for (int j = 0; j < m; ++j) {
        const auto k = static_cast<std::size_t>(j) * n + u;
        theta[j] = state_.theta_sigma[k];
        edge[j] = state_.sigma_edge[k];
        slope[j] = state_.sigma_slope[k];
    }
    if (full) {
        // The same water as a thin wet layer over a table just below the ground, which can drain.
        double lacks = 0.;
        for (int j = 0; j < m; ++j)
            lacks += (p.theta_s - theta[j]) * (edge[j] - (j ? edge[j - 1] : 0.)) * L;
        L = 1.01 * sigma::kMovingMinLength;
        std::fill(theta.begin(), theta.end(), p.theta_s - lacks / L);
        std::fill(slope.begin(), slope.end(), 0.);
    }
    const double demand = et_boundary_ ? state_.et_pending[u] * s.share / (A * span) : 0.;
    // A column that rested spans more than the step, but its neighbours pull for the step only.
    const double pull = s.pull[r] * (to - s.time) / span;
    double table = full ? zs - L : state_.hg[u], pond = 0., recharge = 0., gained = 0., lost = 0.,
           evaporated = 0., stress = 1., ground_rate = -1.;
    const auto piece = [&](auto&& self, double length, double water, double external, double depth,
                           int halved) -> bool {
        sigma::ColumnStep st;
        st.L_old = zs - table;
        st.dt = length;
        st.q_in = water / length;
        st.q_et = demand;
        st.pond = std::max(0., depth);
        st.wilting_suction = options_.wilting_suction;
        st.table_pull = pull;
        st.table_ref = s.head[r] - state_.z_bed[u];
        double deep = state_.c_loss[u] * table / zs, height = 0.;
        if (sigma::advanceMoving(p, theta.data(), edge.data(), slope.data(), m, zs, external, deep,
                                 st, height)) {
            table = height;
            pond += std::max(0., st.rejected * length);
            recharge += st.table_flux * length;
            gained += st.external;
            lost += deep * length;
            evaporated += st.et_taken * length;
            stress = st.et_stress;
            ground_rate = st.ground_rate;
            return true;
        }
        if (halved == 5)
            return false;
        if (!self(self, .5 * length, .5 * water, .5 * external, depth, halved + 1))
            return false;
        const double rest = .5 * water + std::exchange(pond, 0.);
        return self(self, .5 * length, rest, .5 * external, depth, halved + 1);
    };
    // Walk the bins; a piece ends when its water would fill the first layer with room.
    double room = 0.;
    for (int j = 0; j < m; ++j) {
        room += (edge[j] - (j ? edge[j - 1] : 0.)) * L * (p.theta_s - theta[j]);
        if (p.theta_s - theta[j] > .05 * (p.theta_s - p.theta_r))
            break;
    }
    const double front = std::max(1e-3, room);
    double start = from, at = s.time, water = 0., before = s.taken[u],
           depth = surfaceDepthAt(i, at);
    bool ok = true;
    const auto advance = [&](double until) {
        const double length = until - start;
        const double given = water + std::exchange(pond, 0.);
        ok = ok && piece(piece, length, given, gain * length / span, depth, 0);
        start = until;
        water = 0.;
    };
    for (const auto& bin : s.bins) {
        if (bin.end <= s.time || !ok)
            continue;
        if (bin.end > to)
            break;
        const double add = std::max(0., bin.booked[u] - before) / A;
        before = bin.booked[u];
        // Dry time ahead of the first water is a piece of its own.
        if (at > start && (water + pond + add > front || (water + pond == 0. && add > 0.)))
            advance(at);
        water += add;
        at = bin.end;
        depth = u < bin.depth.size() ? bin.depth[u] : 0.;
    }
    if (ok)
        advance(to);
    if (!ok)
        return gain; // fireCell settles this cell by trial
    out.solved = true;
    out.table = table;
    out.rejected = pond / span;
    out.recharge = recharge / span;
    out.gained = gained;
    out.deep = lost / span;
    out.evaporated = evaporated / span;
    out.stress = stress;
    out.ground_rate = ground_rate;
    out.column.resize(3 * static_cast<std::size_t>(m));
    std::copy(theta.begin(), theta.end(), out.column.begin());
    std::copy(edge.begin(), edge.end(), out.column.begin() + m);
    std::copy(slope.begin(), slope.end(), out.column.begin() + 2 * m);
    return gained;
}

double SubsurfaceSolver::surfaceDepthAt(int cell, double time) const {
    double depth = 0.;
    for (const auto& bin : implicit_->bins)
        if (bin.end <= time)
            depth = bin.depth[static_cast<std::size_t>(cell)];
    if (time < implicit_->bins.front().end)
        depth = implicit_->bins.front().depth[static_cast<std::size_t>(cell)];
    return std::max(0., depth);
}

// Book the solved step: face volumes, bed draws, then every cell that did not rest.
void SubsurfaceSolver::bookImplicit(double to, double end, SurfaceStateData& surface) {
    auto& s = *implicit_;
    s.largest_miss = std::max(s.largest_miss, s.miss);
    const double dt = to - s.time;
    for (std::size_t f = 0; f < s.faces.size(); ++f) {
        const auto e = static_cast<std::size_t>(s.faces[f]);
        const double vol =
            s.conduct[f] * (s.head[s.row[edges_->cL[e]]] - s.head[s.row[edges_->cR[e]]]) * dt;
        state_.eacc_L[e] -= vol;
        state_.eacc_R[e] += vol;
    }
    std::fill(s.node_out.begin(), s.node_out.end(), 0.);
    for (std::size_t r = 0; r < s.cells.size(); ++r)
        for (const auto b : cell_beds_[s.cells[r]]) {
            double slope = 0.;
            s.node_out[b] = dt * bedOutflow(s.cells[r], b, s.head[r], slope);
        }
    s.part = dt / s.window;
    accumulators_pending_ = true;
    std::vector<int> ids;
    ids.reserve(s.cells.size());
    for (std::size_t r = 0; r < s.cells.size(); ++r)
        if (!s.result[r].idle)
            ids.push_back(s.cells[r]);
    source_firing_end_ = to;
    fireGwCellList(ids, 0., surface, 0., to, GwFiringOrigin::direct, to);
    for (int i : ids)
        s.taken[i] += s.result[s.row[i]].intake;
    if (to == end)
        std::fill(s.taken.begin(), s.taken.end(), 0.);
    s.time = to;
    s.share = 1.;
}

} // namespace openswmm::twoD

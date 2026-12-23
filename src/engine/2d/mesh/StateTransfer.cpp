// SPDX-License-Identifier: Apache-2.0
/**
 * @file StateTransfer.cpp
 * @brief Surface state transfer between run meshes (see StateTransfer.hpp).
 */
#include "StateTransfer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include "../solver/InertialKernels.hpp"

namespace openswmm::twoD {

namespace {

std::uint64_t pairKey(int a, int b) noexcept {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(a)) << 32) |
           static_cast<std::uint32_t>(b);
}

/// The group key of a node with cells in `here`: the nearest of the node and its ancestors
/// that has cells in `there` (the coarser side of the pair), or the node itself when `there`
/// is finer beneath it (its cells climb to this node). Two cells share a group exactly when one
/// node is an ancestor of the other or they are the same node, at any depth, so the publication
/// of a run mesh coarsened by several levels onto the authored mesh groups like a single adapt.
int groupKey(const RefinementForest& f, const RunMesh& here, const RunMesh& there, int node) {
    (void)here;
    for (int a = node; a >= 0; a = f.parent(a))
        if (there.cells_of_node[static_cast<std::size_t>(a)][0] >= 0)
            return a;
    return node;
}

double lowestBed(const MeshData& m, int c) {
    double z = std::numeric_limits<double>::infinity();
    for (int k = 0; k < m.cell_vertex_count(c); ++k)
        z = std::min(z, m.vz[static_cast<std::size_t>(m.cell_vertex(c, k))]);
    return z;
}

/// Spread `total` over cells by `share` (summing to one): each cell takes its share and the
/// cell with the largest share what the others leave, so the parts add up to the total.
void spread(double total, const std::vector<double>& share, std::vector<double>& out) {
    out.resize(share.size());
    std::size_t big = 0;
    for (std::size_t i = 1; i < share.size(); ++i)
        if (share[i] > share[big])
            big = i;
    double given = 0.0;
    for (std::size_t i = 0; i < share.size(); ++i)
        if (i != big) {
            out[i] = total * share[i];
            given += out[i];
        }
    out[big] = total - given;
}

} // namespace

void assignTransferredFields(SurfaceStateData& dst, const SurfaceStateData& src) {
    dst.volume = src.volume;
    dst.depth = src.depth;
    dst.head = src.head;
    dst.grad_hx = src.grad_hx;
    dst.grad_hy = src.grad_hy;
    dst.grad_hx_lim = src.grad_hx_lim;
    dst.grad_hy_lim = src.grad_hy_lim;
    dst.vert_head = src.vert_head;
    dst.vert_depth_signed = src.vert_depth_signed;
    dst.face_vx = src.face_vx;
    dst.face_vy = src.face_vy;
    dst.cell_continuity_err = src.cell_continuity_err;
    dst.edge_flux = src.edge_flux;
    dst.rainfall = src.rainfall;
    dst.evap_rate = src.evap_rate;
    dst.infil_rate = src.infil_rate;
    dst.infil_applied = src.infil_applied;
    dst.coupling_flux = src.coupling_flux;
    dst.coupling_applied = src.coupling_applied;
    dst.net_source = src.net_source;
    dst.rainfall_forced = src.rainfall_forced;
    dst.rainfall_persist = src.rainfall_persist;
    dst.rainfall_force_val = src.rainfall_force_val;
    dst.evap_forced = src.evap_forced;
    dst.evap_persist = src.evap_persist;
    dst.evap_force_val = src.evap_force_val;
    dst.coupling_forced = src.coupling_forced;
    dst.coupling_persist = src.coupling_persist;
    dst.coupling_force_val = src.coupling_force_val;
    dst.old_depth = src.old_depth;
    dst.old_volume = src.old_volume;
    dst.evap_loss_total = src.evap_loss_total;
    dst.transport = src.transport;
}

double sharedFreeSurface(const MeshData& mesh, const SolverOptions2D& opts,
                         const std::vector<int>& cells, double volume, double eta_hint) {
    double lo = std::numeric_limits<double>::infinity();
    for (const int c : cells)
        lo = std::min(lo, lowestBed(mesh, c));
    if (!(volume > 0.0) || cells.empty())
        return lo;
    const auto total = [&](double eta) {
        double v = 0.0;
        for (const int c : cells)
            v += inertial::cellVolumeFromEta(mesh, opts, c, eta);
        return v;
    };
    double hi = std::isfinite(eta_hint) ? std::max(eta_hint, lo) : lo;
    double step = std::max(1.0, std::abs(hi - lo));
    for (int i = 0; i < 200 && total(hi) < volume; ++i) {
        hi += step;
        step *= 2.0;
    }
    for (int i = 0; i < 400; ++i) {
        const double mid = 0.5 * (lo + hi);
        if (mid <= lo || mid >= hi)
            break;
        if (total(mid) < volume)
            lo = mid;
        else
            hi = mid;
    }
    return hi;
}

TransferReport transferRunState(const RefinementForest& f, const RunMesh& from,
                                const SurfaceStateData& sf, const MomentumFields& mf,
                                const RunMesh& to, SurfaceStateData& st, MomentumFields& mt,
                                const SolverOptions2D& opts) {
    const MeshData& mo = from.mesh;
    const MeshData& mn = to.mesh;
    const int no = mo.n_cells(), nn = mn.n_cells();
    const auto uo = static_cast<std::size_t>(no), un = static_cast<std::size_t>(nn);
    if (sf.volume.size() != uo || sf.depth.size() != uo || sf.head.size() != uo)
        throw std::invalid_argument("transferRunState: the old state does not fit the old mesh");
    if (mo.n_vertices() != mn.n_vertices())
        throw std::invalid_argument("transferRunState: the run meshes differ in vertex count");
    const bool has_q = !mf.q_out.empty(), has_qc = !mf.qcx.empty();
    if (has_q && mf.q_out.size() != uo * kMaxCellVerts)
        throw std::invalid_argument("transferRunState: q_out does not fit the old mesh");
    if (has_qc && (mf.qcx.size() != uo || mf.qcy.size() != uo))
        throw std::invalid_argument("transferRunState: cell discharge does not fit the old mesh");
    const SurfaceTransportState& tf = sf.transport;
    const bool has_tr = tf.active();
    const auto ns = static_cast<std::size_t>(has_tr ? tf.n_species : 0);
    const bool has_runoff = has_tr && !tf.cell_runoff_vol.empty();
    const bool has_src = has_tr && !tf.coupling_src.empty();
    if (has_tr && (tf.n_cells != no || tf.cell_mass.size() != ns * uo ||
                   (has_runoff && tf.cell_runoff_vol.size() != uo) ||
                   (has_src && tf.coupling_src.size() != ns * uo)))
        throw std::invalid_argument("transferRunState: the transport does not fit the old mesh");

    TransferReport rep;
    for (const double v : sf.volume)
        rep.volume_before += v;

    st.resize(nn, mn.n_vertices());
    st.evap_loss_total = sf.evap_loss_total;
    // Vertex fields keep their ids; the owner reconstructs them from the new cells anyway.
    st.vert_head = sf.vert_head;
    st.vert_depth_signed = sf.vert_depth_signed;
    mt.q_out.assign(has_q ? un * kMaxCellVerts : 0, 0.0);
    mt.qcx.assign(has_qc ? un : 0, 0.0);
    mt.qcy.assign(has_qc ? un : 0, 0.0);
    // The transport carries over whole; its cell arrays are rebuilt on the new cells below.
    st.transport = tf;
    SurfaceTransportState& tt = st.transport;
    if (has_tr) {
        tt.n_cells = nn;
        tt.cell_mass.assign(ns * un, 0.0);
        if (has_runoff)
            tt.cell_runoff_vol.assign(un, 0.0);
        if (has_src)
            tt.coupling_src.assign(ns * un, 0.0);
    }

    // Groups by key. A key is a forest node, so the groups are three passes over the cells into
    // arrays indexed by node (a count, a prefix sum, a fill) instead of a map with a vector pair
    // per group: at 160k cells, of which a few hundred change per adapt, the map and its
    // vectors were most of the transfer.
    const auto nodes = static_cast<std::size_t>(f.nodeCount());
    std::vector<int> key_old(uo), key_new(un);
    std::vector<int> off_old(nodes + 1, 0), off_new(nodes + 1, 0);
    for (int c = 0; c < no; ++c) {
        const int k = groupKey(f, from, to, from.leaf.node[static_cast<std::size_t>(c)]);
        key_old[static_cast<std::size_t>(c)] = k;
        ++off_old[static_cast<std::size_t>(k) + 1];
    }
    for (int c = 0; c < nn; ++c) {
        const int k = groupKey(f, to, from, to.leaf.node[static_cast<std::size_t>(c)]);
        key_new[static_cast<std::size_t>(c)] = k;
        ++off_new[static_cast<std::size_t>(k) + 1];
    }
    for (std::size_t k = 0; k < nodes; ++k) {
        off_old[k + 1] += off_old[k];
        off_new[k + 1] += off_new[k];
    }
    std::vector<int> cells_old(uo), cells_new(un);
    std::vector<int> cursor(off_old.begin(), off_old.end() - 1);
    for (int c = 0; c < no; ++c)
        cells_old[static_cast<std::size_t>(
            cursor[static_cast<std::size_t>(key_old[static_cast<std::size_t>(c)])]++)] = c;
    cursor.assign(off_new.begin(), off_new.end() - 1);
    for (int c = 0; c < nn; ++c)
        cells_new[static_cast<std::size_t>(
            cursor[static_cast<std::size_t>(key_new[static_cast<std::size_t>(c)])]++)] = c;

    // Old slot by ordered vertex pair, for the face discharge of the slots not copied. Those
    // belong to the new cells of the changed groups, and every old face they look up (the same
    // face, the face a sub-face divides or the two a union joins) is held by an old cell of the
    // same group or by its neighbor across, so the map is filled from those cells only, after
    // the groups are known; `in_map` marks the changed groups' old cells.
    std::unordered_map<std::uint64_t, int> old_slot;
    std::vector<std::uint8_t> in_map(has_q ? uo : 0, 0);
    std::vector<std::uint8_t> new_slot_done(has_q ? un * kMaxCellVerts : 0, 0);
    std::vector<double> group_ux(un, 0.0), group_uy(un, 0.0); // per new cell: its group's ū

    const auto sameCell = [&](int o, int n) {
        for (int k = 0; k < 3; ++k)
            if (mo.cell_vertex(o, k) != mn.cell_vertex(n, k))
                return false;
        return true;
    };
    const auto copyCell = [&](int o, int n) {
        const auto oi = static_cast<std::size_t>(o), ni = static_cast<std::size_t>(n);
        st.depth[ni] = sf.depth[oi];
        st.head[ni] = sf.head[oi];
        st.volume[ni] = sf.volume[oi];
        st.grad_hx[ni] = sf.grad_hx[oi];
        st.grad_hy[ni] = sf.grad_hy[oi];
        st.grad_hx_lim[ni] = sf.grad_hx_lim[oi];
        st.grad_hy_lim[ni] = sf.grad_hy_lim[oi];
        st.face_vx[ni] = sf.face_vx[oi];
        st.face_vy[ni] = sf.face_vy[oi];
        st.cell_continuity_err[ni] = sf.cell_continuity_err[oi];
        for (int k = 0; k < kMaxCellVerts; ++k)
            st.edge_flux[ni * kMaxCellVerts + static_cast<std::size_t>(k)] =
                sf.edge_flux[oi * kMaxCellVerts + static_cast<std::size_t>(k)];
        st.rainfall[ni] = sf.rainfall[oi];
        st.evap_rate[ni] = sf.evap_rate[oi];
        st.infil_rate[ni] = sf.infil_rate[oi];
        st.infil_applied[ni] = sf.infil_applied[oi];
        st.coupling_flux[ni] = sf.coupling_flux[oi];
        st.coupling_applied[ni] = sf.coupling_applied[oi];
        st.net_source[ni] = sf.net_source[oi];
        st.rainfall_forced.set(ni, sf.rainfall_forced[oi]);
        st.rainfall_persist.set(ni, sf.rainfall_persist[oi]);
        st.rainfall_force_val.set(ni, sf.rainfall_force_val[oi]);
        st.evap_forced.set(ni, sf.evap_forced[oi]);
        st.evap_persist.set(ni, sf.evap_persist[oi]);
        st.evap_force_val.set(ni, sf.evap_force_val[oi]);
        st.coupling_forced.set(ni, sf.coupling_forced[oi]);
        st.coupling_persist.set(ni, sf.coupling_persist[oi]);
        st.coupling_force_val.set(ni, sf.coupling_force_val[oi]);
        st.old_depth[ni] = sf.old_depth[oi];
        st.old_volume[ni] = sf.old_volume[oi];
        if (has_qc) {
            mt.qcx[ni] = mf.qcx[oi];
            mt.qcy[ni] = mf.qcy[oi];
        }
        if (has_q)
            for (int k = 0; k < kMaxCellVerts; ++k) {
                mt.q_out[ni * kMaxCellVerts + static_cast<std::size_t>(k)] =
                    mf.q_out[oi * kMaxCellVerts + static_cast<std::size_t>(k)];
                new_slot_done[ni * kMaxCellVerts + static_cast<std::size_t>(k)] = 1;
            }
        group_ux[ni] = sf.face_vx[oi];
        group_uy[ni] = sf.face_vy[oi];
        if (has_tr) {
            for (int sp = 0; sp < tf.n_species; ++sp)
                tt.cell_mass[tt.idx(sp, n)] = tf.cell_mass[tf.idx(sp, o)];
            if (has_runoff)
                tt.cell_runoff_vol[ni] = tf.cell_runoff_vol[oi];
            if (has_src)
                for (int sp = 0; sp < tf.n_species; ++sp)
                    tt.coupling_src[tt.idx(sp, n)] = tf.coupling_src[tf.idx(sp, o)];
        }
    };
    // L unchanged cells o .. o+L-1 that stay o' .. o'+L-1: each field in one copy. The lazy
    // arrays stay element-wise (a set of the default on an unallocated array costs a compare).
    const auto copyRun = [&](int o, int n, int L) {
        const auto oi = static_cast<std::size_t>(o), ni = static_cast<std::size_t>(n),
                   uL = static_cast<std::size_t>(L), k3 = static_cast<std::size_t>(kMaxCellVerts);
        const auto run = [&](const std::vector<double>& from, std::vector<double>& to) {
            std::copy_n(from.begin() + static_cast<std::ptrdiff_t>(oi), L,
                        to.begin() + static_cast<std::ptrdiff_t>(ni));
        };
        run(sf.depth, st.depth);
        run(sf.head, st.head);
        run(sf.volume, st.volume);
        run(sf.grad_hx, st.grad_hx);
        run(sf.grad_hy, st.grad_hy);
        run(sf.grad_hx_lim, st.grad_hx_lim);
        run(sf.grad_hy_lim, st.grad_hy_lim);
        run(sf.face_vx, st.face_vx);
        run(sf.face_vy, st.face_vy);
        run(sf.cell_continuity_err, st.cell_continuity_err);
        std::copy_n(sf.edge_flux.begin() + static_cast<std::ptrdiff_t>(oi * k3), uL * k3,
                    st.edge_flux.begin() + static_cast<std::ptrdiff_t>(ni * k3));
        run(sf.rainfall, st.rainfall);
        run(sf.evap_rate, st.evap_rate);
        run(sf.infil_rate, st.infil_rate);
        run(sf.infil_applied, st.infil_applied);
        run(sf.coupling_flux, st.coupling_flux);
        run(sf.coupling_applied, st.coupling_applied);
        run(sf.net_source, st.net_source);
        for (std::size_t i = 0; i < uL; ++i) {
            st.rainfall_forced.set(ni + i, sf.rainfall_forced[oi + i]);
            st.rainfall_persist.set(ni + i, sf.rainfall_persist[oi + i]);
            st.rainfall_force_val.set(ni + i, sf.rainfall_force_val[oi + i]);
            st.evap_forced.set(ni + i, sf.evap_forced[oi + i]);
            st.evap_persist.set(ni + i, sf.evap_persist[oi + i]);
            st.evap_force_val.set(ni + i, sf.evap_force_val[oi + i]);
            st.coupling_forced.set(ni + i, sf.coupling_forced[oi + i]);
            st.coupling_persist.set(ni + i, sf.coupling_persist[oi + i]);
            st.coupling_force_val.set(ni + i, sf.coupling_force_val[oi + i]);
        }
        run(sf.old_depth, st.old_depth);
        run(sf.old_volume, st.old_volume);
        if (has_qc) {
            run(mf.qcx, mt.qcx);
            run(mf.qcy, mt.qcy);
        }
        if (has_q) {
            std::copy_n(mf.q_out.begin() + static_cast<std::ptrdiff_t>(oi * k3), uL * k3,
                        mt.q_out.begin() + static_cast<std::ptrdiff_t>(ni * k3));
            std::fill_n(new_slot_done.begin() + static_cast<std::ptrdiff_t>(ni * k3), uL * k3,
                        std::uint8_t{1});
        }
        run(sf.face_vx, group_ux);
        run(sf.face_vy, group_uy);
        if (has_tr) {
            for (int sp = 0; sp < tf.n_species; ++sp)
                std::copy_n(tf.cell_mass.begin() + static_cast<std::ptrdiff_t>(tf.idx(sp, o)), L,
                            tt.cell_mass.begin() + static_cast<std::ptrdiff_t>(tt.idx(sp, n)));
            if (has_runoff)
                run(tf.cell_runoff_vol, tt.cell_runoff_vol);
            if (has_src)
                for (int sp = 0; sp < tf.n_species; ++sp)
                    std::copy_n(
                        tf.coupling_src.begin() + static_cast<std::ptrdiff_t>(tf.idx(sp, o)), L,
                        tt.coupling_src.begin() + static_cast<std::ptrdiff_t>(tt.idx(sp, n)));
        }
    };
    std::vector<double> by_water, by_area, part; // the transport's shares, per changed group
    std::vector<int> old_cells, new_cells;       // the changed group's cells, reused

    // Unchanged one-cell groups first, in runs of consecutive old cells that stay consecutive:
    // almost every cell of a large mesh, in a few hundred runs.
    std::vector<std::uint8_t> group_done(nodes, 0);
    const auto unchangedSingle = [&](int o) {
        const auto k = static_cast<std::size_t>(key_old[static_cast<std::size_t>(o)]);
        if (off_old[k + 1] - off_old[k] != 1 || off_new[k + 1] - off_new[k] != 1)
            return -1;
        const int n = cells_new[static_cast<std::size_t>(off_new[k])];
        return sameCell(o, n) ? n : -1;
    };
    for (int o = 0; o < no;) {
        const int n = unchangedSingle(o);
        if (n < 0) {
            ++o;
            continue;
        }
        int L = 1;
        while (o + L < no && unchangedSingle(o + L) == n + L)
            ++L;
        copyRun(o, n, L);
        for (int i = 0; i < L; ++i)
            group_done[static_cast<std::size_t>(key_old[static_cast<std::size_t>(o + i)])] = 1;
        rep.cells_copied += L;
        o += L;
    }

    for (std::size_t k = 0; k < nodes; ++k) {
        const int n0 = off_new[k], n1 = off_new[k + 1];
        if (n0 == n1 || group_done[k])
            continue;
        const int o0 = off_old[k], o1 = off_old[k + 1];
        if (o0 == o1)
            throw std::logic_error("transferRunState: a new cell has no old cell beneath it");
        // Unchanged cells, including a green pair that stayed a green pair.
        if (o1 - o0 == n1 - n0) {
            bool same = true;
            for (int i = 0; i < n1 - n0 && same; ++i)
                same = sameCell(cells_old[static_cast<std::size_t>(o0 + i)],
                                cells_new[static_cast<std::size_t>(n0 + i)]);
            if (same) {
                for (int i = 0; i < n1 - n0; ++i)
                    copyCell(cells_old[static_cast<std::size_t>(o0 + i)],
                             cells_new[static_cast<std::size_t>(n0 + i)]);
                rep.cells_copied += n1 - n0;
                continue;
            }
        }
        old_cells.assign(cells_old.begin() + o0, cells_old.begin() + o1);
        new_cells.assign(cells_new.begin() + n0, cells_new.begin() + n1);
        if (has_q)
            for (const int o : old_cells)
                in_map[static_cast<std::size_t>(o)] = 1;
        // Totals over the old cells.
        double V = 0.0, A_old = 0.0, mom_x = 0.0, mom_y = 0.0, qc_x = 0.0, qc_y = 0.0;
        double rain = 0.0, evap = 0.0, infil_rate = 0.0, infil_applied = 0.0, net = 0.0;
        double eta_hint = -std::numeric_limits<double>::infinity();
        for (const int o : old_cells) {
            const auto oi = static_cast<std::size_t>(o);
            const double a = mo.tri_area[oi], v = sf.volume[oi];
            V += v;
            A_old += a;
            mom_x += v * sf.face_vx[oi];
            mom_y += v * sf.face_vy[oi];
            if (has_qc) {
                qc_x += a * mf.qcx[oi];
                qc_y += a * mf.qcy[oi];
            }
            rain += a * sf.rainfall[oi];
            evap += a * sf.evap_rate[oi];
            infil_rate += a * sf.infil_rate[oi];
            infil_applied += a * sf.infil_applied[oi];
            net += a * sf.net_source[oi];
            if (v > 0.0)
                eta_hint = std::max(eta_hint, sf.head[oi]);
        }
        const bool wet = V > 0.0;
        const double ux = wet ? mom_x / V : 0.0, uy = wet ? mom_y / V : 0.0;
        const double qux = wet ? qc_x / V : 0.0, quy = wet ? qc_y / V : 0.0; // ū from h·u
        if (new_cells.size() == 1)
            ++rep.groups_joined;
        else if (old_cells.size() == 1)
            ++rep.groups_split;
        else
            ++rep.groups_mixed;

        // Volumes of the new cells.
        std::vector<double> vols(new_cells.size(), 0.0);
        if (new_cells.size() == 1) {
            vols[0] = V;
        } else if (wet) {
            const double eta = sharedFreeSurface(mn, opts, new_cells, V, eta_hint);
            double sum = 0.0;
            std::size_t wettest = 0;
            for (std::size_t i = 0; i < new_cells.size(); ++i) {
                vols[i] = std::max(0.0, inertial::cellVolumeFromEta(mn, opts, new_cells[i], eta));
                sum += vols[i];
                if (vols[i] > vols[wettest])
                    wettest = i;
            }
            vols[wettest] += V - sum; // the closure's round-off, so the group is exact
            if (vols[wettest] < 0.0)
                vols[wettest] = 0.0;
        }
        for (std::size_t i = 0; i < new_cells.size(); ++i) {
            const int n = new_cells[i];
            const auto ni = static_cast<std::size_t>(n);
            double eta = 0.0, depth = 0.0;
            inertial::cellEtaDepth(mn, opts, n, vols[i], eta, depth);
            st.volume[ni] = vols[i];
            st.depth[ni] = depth;
            st.head[ni] = eta;
            st.old_depth[ni] = depth;
            st.old_volume[ni] = vols[i];
            st.face_vx[ni] = ux;
            st.face_vy[ni] = uy;
            group_ux[ni] = ux;
            group_uy[ni] = uy;
            st.rainfall[ni] = A_old > 0.0 ? rain / A_old : 0.0;
            st.evap_rate[ni] = A_old > 0.0 ? evap / A_old : 0.0;
            st.infil_rate[ni] = A_old > 0.0 ? infil_rate / A_old : 0.0;
            st.infil_applied[ni] = A_old > 0.0 ? infil_applied / A_old : 0.0;
            st.net_source[ni] = A_old > 0.0 ? net / A_old : 0.0;
            if (has_qc) {
                mt.qcx[ni] = depth * qux;
                mt.qcy[ni] = depth * quy;
            }
            if (vols[i] > 0.0)
                for (const int o : old_cells)
                    if (sf.volume[static_cast<std::size_t>(o)] > 0.0)
                        rep.max_eta_shift =
                            std::max(rep.max_eta_shift,
                                     std::abs(eta - sf.head[static_cast<std::size_t>(o)]));
        }

        // The species mass by the new cells' share of the group's water (by area when the
        // group is dry, as a dry cell keeps what it held), the runoff volume by area. The
        // coupling species rate stays zero here: only pinned cells carry it, and they are copied.
        if (has_tr) {
            const std::size_t m = new_cells.size();
            double A_new = 0.0;
            for (const int n : new_cells)
                A_new += mn.tri_area[static_cast<std::size_t>(n)];
            by_area.resize(m);
            by_water.resize(m);
            for (std::size_t i = 0; i < m; ++i) {
                by_area[i] = mn.tri_area[static_cast<std::size_t>(new_cells[i])] / A_new;
                by_water[i] = wet ? vols[i] / V : by_area[i];
            }
            for (int sp = 0; sp < tf.n_species; ++sp) {
                double M = 0.0;
                for (const int o : old_cells)
                    M += tf.cell_mass[tf.idx(sp, o)];
                spread(M, by_water, part);
                for (std::size_t i = 0; i < m; ++i)
                    tt.cell_mass[tt.idx(sp, new_cells[i])] = part[i];
            }
            if (has_runoff) {
                double R = 0.0;
                for (const int o : old_cells)
                    R += tf.cell_runoff_vol[static_cast<std::size_t>(o)];
                spread(R, by_area, part);
                for (std::size_t i = 0; i < m; ++i)
                    tt.cell_runoff_vol[static_cast<std::size_t>(new_cells[i])] = part[i];
            }
        }
    }

    // Face discharge of the slots not copied: along old faces, on union faces, or projected.
    if (has_q) {
        // The changed groups' old cells and their neighbors across, in cell order: a pair two
        // cells share in the same direction (either orientation is accepted) names the lower
        // cell, as it did when the map held every old cell.
        for (int o = 0; o < no; ++o)
            if (in_map[static_cast<std::size_t>(o)] == 1)
                for (int e = 0; e < 3; ++e)
                    if (const int nb = mo.cell_neighbour(o, e);
                        nb >= 0 && !in_map[static_cast<std::size_t>(nb)])
                        in_map[static_cast<std::size_t>(nb)] = 2;
        for (int o = 0; o < no; ++o)
            if (in_map[static_cast<std::size_t>(o)])
                for (int e = 0; e < 3; ++e)
                    old_slot.emplace(pairKey(mo.cell_vertex(o, e), mo.cell_vertex(o, (e + 1) % 3)),
                                     o * kMaxCellVerts + e);
        const auto oldQ = [&](int a, int b, bool& found) -> double {
            if (const auto it = old_slot.find(pairKey(a, b)); it != old_slot.end()) {
                found = true;
                return mf.q_out[static_cast<std::size_t>(it->second)];
            }
            if (const auto it = old_slot.find(pairKey(b, a)); it != old_slot.end()) {
                found = true;
                return -mf.q_out[static_cast<std::size_t>(it->second)];
            }
            found = false;
            return 0.0;
        };
        for (int c = 0; c < nn; ++c) {
            const auto ci = static_cast<std::size_t>(c);
            for (int k = 0; k < 3; ++k) {
                const auto slot = ci * kMaxCellVerts + static_cast<std::size_t>(k);
                if (new_slot_done[slot])
                    continue;
                const int a = mn.cell_vertex(c, k), b = mn.cell_vertex(c, (k + 1) % 3);
                if (mn.cell_neighbour(c, k) < 0) {
                    mt.q_out[slot] = 0.0; // exterior edges carry no face discharge
                    continue;
                }
                bool found = false;
                double q = oldQ(a, b, found);
                if (!found) {
                    // Sub-face of an old face: one end is a midpoint of an old edge the other end
                    // belongs to.
                    const auto ea = f.midpointEnds(a), eb = f.midpointEnds(b);
                    if (eb[0] >= 0 && (eb[0] == a || eb[1] == a)) {
                        // (a, b) with b the midpoint of (a, other): same direction as (a, other).
                        const int other = eb[0] == a ? eb[1] : eb[0];
                        q = oldQ(a, other, found);
                    }
                    if (!found && ea[0] >= 0 && (ea[0] == b || ea[1] == b)) {
                        // (a, b) with a the midpoint of (other, b): same direction as (other, b).
                        const int other = ea[0] == b ? ea[1] : ea[0];
                        q = oldQ(other, b, found);
                    }
                }
                if (!found) {
                    // Union of two old sub-faces (a, m) and (m, b): length-weighted mean.
                    const int m = f.midpointOf(a, b);
                    if (m >= 0) {
                        bool f1 = false, f2 = false;
                        const double q1 = oldQ(a, m, f1), q2 = oldQ(m, b, f2);
                        if (f1 && f2) {
                            const auto ai = static_cast<std::size_t>(a),
                                       bi = static_cast<std::size_t>(b),
                                       mi = static_cast<std::size_t>(m);
                            const double l1 =
                                std::hypot(mn.vx[mi] - mn.vx[ai], mn.vy[mi] - mn.vy[ai]);
                            const double l2 =
                                std::hypot(mn.vx[bi] - mn.vx[mi], mn.vy[bi] - mn.vy[mi]);
                            q = l1 + l2 > 0.0 ? (q1 * l1 + q2 * l2) / (l1 + l2) : 0.0;
                            found = true;
                        }
                    }
                }
                if (!found) {
                    // A face that did not exist: the group velocity projected on the outward
                    // normal, at the cell's depth.
                    const auto ai = static_cast<std::size_t>(a), bi = static_cast<std::size_t>(b);
                    const double dx = mn.vx[bi] - mn.vx[ai], dy = mn.vy[bi] - mn.vy[ai];
                    const double len = std::hypot(dx, dy);
                    const double nx = len > 0.0 ? dy / len : 0.0, ny = len > 0.0 ? -dx / len : 0.0;
                    q = st.depth[ci] * (group_ux[ci] * nx + group_uy[ci] * ny);
                }
                mt.q_out[slot] = q;
                new_slot_done[slot] = 1;
            }
        }
    }

    for (const double v : st.volume)
        rep.volume_after += v;
    return rep;
}

} // namespace openswmm::twoD

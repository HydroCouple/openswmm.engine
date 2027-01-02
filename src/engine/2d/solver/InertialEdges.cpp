/**
 * @file      InertialEdges.cpp
 * @brief     Implementation of the unique interior-edge builder.
 *
 * @see InertialEdges.hpp
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "InertialEdges.hpp"
#include "../data/MeshData.hpp"
#include "../../math/PortableMathKernels.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <vector>

namespace openswmm::twoD {

void InertialEdges::clearFaces() noexcept {
    cL.clear();
    cR.clear();
    xi.clear();
    inv_dx.clear();
    zface.clear();
    ze_lo.clear();
    ze_hi.clear();
    slotL.clear();
    slotR.clear();
    nx.clear();
    ny.clear();
    mx.clear();
    my.clear();
    inv_dx_normal.clear();
    skew.clear();
    n2_face.clear();
    n_face.clear();
    cell_lchar.clear();
    cell_lpos.clear();
}

void InertialEdges::reserveFaces(const MeshData& mesh) {
    const int nt = mesh.n_triangles();
    std::size_t n_interior = 0;
    for (int t = 0; t < nt; ++t) {
        const int nv_t = mesh.cell_vertex_count(t);
        for (int e = 0; e < nv_t; ++e) {
            const int nb = mesh.cell_neighbour(t, e);
            if (nb >= 0 && nb >= t)
                ++n_interior;
        }
    }
    for (auto* v : {&cL, &cR, &slotL, &slotR})
        v->reserve(n_interior);
    for (auto* v : {&xi, &inv_dx, &zface, &nx, &ny, &mx, &my, &inv_dx_normal, &skew})
        v->reserve(n_interior);
    if (needs.n2_face)
        n2_face.reserve(n_interior);
    if (needs.n_face)
        n_face.reserve(n_interior);
}

void InertialEdges::appendFace(const MeshData& mesh, int t, int e, int nb, int& e2_out) {
    cL.push_back(t);
    cR.push_back(nb);
    xi.push_back(mesh.edge_length[MeshData::slot(t, e)]);
    const double ddx = ::openswmm::pmath::hypot(mesh.tri_cx[t] - mesh.tri_cx[nb],
                                                mesh.tri_cy[t] - mesh.tri_cy[nb]);
    inv_dx.push_back(ddx > 1.0e-12 ? 1.0 / ddx : 0.0);
    zface.push_back(std::max(mesh.tri_cz[t], mesh.tri_cz[nb]));
    slotL.push_back(MeshData::slot(t, e));

    const int nv_nb = mesh.cell_vertex_count(nb);
    int e2 = 0;
    for (; e2 < nv_nb; ++e2)
        if (mesh.cell_neighbour(nb, e2) == t)
            break;
    slotR.push_back(MeshData::slot(nb, e2));
    e2_out = e2 < nv_nb ? e2 : -1;

    const int sl = MeshData::slot(t, e);
    nx.push_back(mesh.edge_nx[sl]);
    ny.push_back(mesh.edge_ny[sl]);
    mx.push_back(mesh.edge_mx(sl));
    my.push_back(mesh.edge_my(sl));
    {
        const double dxc = mesh.tri_cx[nb] - mesh.tri_cx[t];
        const double dyc = mesh.tri_cy[nb] - mesh.tri_cy[t];
        const double chord = ::openswmm::pmath::hypot(dxc, dyc);
        double dn = std::fabs(dxc * mesh.edge_nx[sl] + dyc * mesh.edge_ny[sl]);
        dn = std::max(dn, 0.3 * chord); // near-degenerate floor
        inv_dx_normal.push_back(dn > 1.0e-12 ? 1.0 / dn : 0.0);
        skew.push_back((dyc * mesh.edge_nx[sl] - dxc * mesh.edge_ny[sl]) * inv_dx_normal.back());
    }
    {
        const double nf = 0.5 * (mesh.mannings_n[t] + mesh.mannings_n[nb]);
        if (needs.n2_face)
            n2_face.push_back(nf * nf);
        if (needs.n_face)
            n_face.push_back(nf);
    }
}

void InertialEdges::finishCells(const MeshData& mesh, const std::vector<int>& slot_edge) {
    const int nt = mesh.n_triangles();
    ne = static_cast<int>(cL.size());
    if (needs.vfr_faces)
        buildVfrFaces(mesh);
    conveyance.assign(static_cast<std::size_t>(ne), 1.0);
    refreshConveyance(mesh);

    cell_lchar.assign(static_cast<std::size_t>(nt), 0.0);
    {
        std::vector<double> S(static_cast<std::size_t>(nt), 0.0);
        for (int e = 0; e < ne; ++e) {
            const double s = xi[e] * inv_dx_normal[e];
            S[cL[e]] += s;
            S[cR[e]] += s;
        }
        for (int t = 0; t < nt; ++t) {
            if (S[t] > 1.0e-30) {
                cell_lchar[t] = std::sqrt(2.0 * mesh.tri_area[t] / S[t]);
            } else if (mesh.cell_vertex_count(t) == 3) {
                double xi_max = 0.0;
                for (int e = 0; e < 3; ++e)
                    xi_max = std::max(xi_max, mesh.edge_length[MeshData::slot(t, e)]);
                cell_lchar[t] = (xi_max > 0.0) ? 2.0 * mesh.tri_area[t] / xi_max : 0.0;
            } else {
                double dmin = 1.0e300;
                for (int e = 0; e < mesh.cell_vertex_count(t); ++e)
                    dmin = std::min(dmin, mesh.edge_dist_c(MeshData::slot(t, e)));
                cell_lchar[t] = (dmin > 0.0 && dmin < 1.0e300) ? 2.0 * dmin : 0.0;
            }
        }
    }

    cell_lpos.assign(static_cast<std::size_t>(nt), 0.0);
    for (int t = 0; t < nt; ++t) {
        double P = 0.0;
        for (int e = 0; e < mesh.cell_vertex_count(t); ++e)
            P += mesh.edge_length[MeshData::slot(t, e)];
        cell_lpos[t] = (P > 0.0) ? 2.0 * mesh.tri_area[t] / P : 0.0;
    }

    cell_ptr.assign(static_cast<std::size_t>(nt) + 1, 0);
    for (int t = 0; t < nt; ++t) {
        int c = 0;
        for (int e = 0; e < kMaxCellVerts; ++e)
            if (slot_edge[static_cast<std::size_t>(MeshData::slot(t, e))] >= 0)
                ++c;
        cell_ptr[t + 1] = cell_ptr[t] + c;
    }
    const int total = cell_ptr[nt];
    cell_edge.assign(static_cast<std::size_t>(total), 0);
    cell_sign.assign(static_cast<std::size_t>(total), 0);
    cell_arm_x.assign(static_cast<std::size_t>(total), 0.0);
    cell_arm_y.assign(static_cast<std::size_t>(total), 0.0);

    std::vector<int> fill(static_cast<std::size_t>(nt), 0);
    for (int t = 0; t < nt; ++t) {
        for (int e = 0; e < kMaxCellVerts; ++e) {
            const int eid = slot_edge[static_cast<std::size_t>(MeshData::slot(t, e))];
            if (eid < 0)
                continue;
            const int pos = cell_ptr[t] + fill[t]++;
            cell_edge[pos] = eid;
            cell_sign[pos] = (cL[eid] == t) ? 1 : -1;
            cell_arm_x[pos] = mx[eid] - mesh.tri_cx[t];
            cell_arm_y[pos] = my[eid] - mesh.tri_cy[t];
        }
    }
}

void InertialEdges::build(const MeshData& mesh, Needs wanted) {
    needs = wanted;
    const int nt = mesh.n_triangles();
    clearFaces();
    std::vector<int> slot_edge(static_cast<std::size_t>(nt) * kMaxCellVerts, -1);
    reserveFaces(mesh);
    for (int t = 0; t < nt; ++t) {
        const int nv_t = mesh.cell_vertex_count(t);
        for (int e = 0; e < nv_t; ++e) {
            const int nb = mesh.cell_neighbour(t, e);
            if (nb < 0 || nb < t)
                continue; // boundary, or already counted
            const int eid = static_cast<int>(cL.size());
            int e2 = -1;
            appendFace(mesh, t, e, nb, e2);
            slot_edge[static_cast<std::size_t>(MeshData::slot(t, e))] = eid;
            if (e2 >= 0)
                slot_edge[static_cast<std::size_t>(MeshData::slot(nb, e2))] = eid;
        }
    }
    finishCells(mesh, slot_edge);
}

void InertialEdges::update(const MeshData& mesh, const InertialEdges& prev,
                           std::span<const int> old_of_new) {
    const int nt = mesh.n_triangles();
    if (old_of_new.size() != static_cast<std::size_t>(nt))
        throw std::invalid_argument(
            "InertialEdges::update: one previous cell per cell is required");
    needs = prev.needs;
    // The previous face of each previous left slot.
    const std::size_t prev_cells = prev.cell_ptr.empty() ? 0 : prev.cell_ptr.size() - 1;
    std::vector<int> prev_face_of_slot(prev_cells * kMaxCellVerts, -1);
    for (int f = 0; f < prev.ne; ++f)
        prev_face_of_slot[static_cast<std::size_t>(prev.slotL[f])] = f;

    clearFaces();
    std::vector<int> slot_edge(static_cast<std::size_t>(nt) * kMaxCellVerts, -1);
    reserveFaces(mesh);
    for (int t = 0; t < nt; ++t) {
        const int nv_t = mesh.cell_vertex_count(t);
        for (int e = 0; e < nv_t; ++e) {
            const int nb = mesh.cell_neighbour(t, e);
            if (nb < 0 || nb < t)
                continue; // boundary, or already counted
            const int eid = static_cast<int>(cL.size());
            int e2 = -1;
            const int o = old_of_new[static_cast<std::size_t>(t)];
            const int onb = old_of_new[static_cast<std::size_t>(nb)];
            if (o >= 0 && onb >= 0) {
                // Both cells unchanged: the face existed, oriented the same way (unchanged cells
                // keep their relative order) at the same local edges (the same vertex triples).
                const auto os = static_cast<std::size_t>(MeshData::slot(o, e));
                const int pf = os < prev_face_of_slot.size() ? prev_face_of_slot[os] : -1;
                if (pf < 0 || prev.cR[static_cast<std::size_t>(pf)] != onb)
                    throw std::logic_error("InertialEdges::update: a face of two unchanged cells "
                                           "has no previous face");
                const auto upf = static_cast<std::size_t>(pf);
                cL.push_back(t);
                cR.push_back(nb);
                xi.push_back(prev.xi[upf]);
                inv_dx.push_back(prev.inv_dx[upf]);
                zface.push_back(prev.zface[upf]);
                slotL.push_back(MeshData::slot(t, e));
                const int e2p = MeshData::slot_local(prev.slotR[upf]);
                slotR.push_back(MeshData::slot(nb, e2p));
                e2 = e2p < mesh.cell_vertex_count(nb) ? e2p : -1;
                nx.push_back(prev.nx[upf]);
                ny.push_back(prev.ny[upf]);
                mx.push_back(prev.mx[upf]);
                my.push_back(prev.my[upf]);
                inv_dx_normal.push_back(prev.inv_dx_normal[upf]);
                skew.push_back(prev.skew[upf]);
                if (needs.n2_face)
                    n2_face.push_back(prev.n2_face[upf]);
                if (needs.n_face)
                    n_face.push_back(prev.n_face[upf]);
            } else {
                appendFace(mesh, t, e, nb, e2);
            }
            slot_edge[static_cast<std::size_t>(MeshData::slot(t, e))] = eid;
            if (e2 >= 0)
                slot_edge[static_cast<std::size_t>(MeshData::slot(nb, e2))] = eid;
        }
    }
    finishCells(mesh, slot_edge);
}

void InertialEdges::buildVfrFaces(const MeshData& mesh) {
    if (ze_lo.size() == cL.size())
        return;
    // Endpoint bed elevations of each shared edge (MeshData connectivity
    // supplies the actual endpoint pair). Same rule as SurfaceFluxCalculator's
    // edgeEndpointZ — both incident cells see identical (z_lo, z_hi), so the
    // VFR face depth is antisymmetric and the FV flux mass-conservative.
    ze_lo.resize(cL.size());
    ze_hi.resize(cL.size());
    for (std::size_t k = 0; k < cL.size(); ++k) {
        int va, vb;
        mesh.cell_edge_vertices(MeshData::slot_cell(slotL[k]), MeshData::slot_local(slotL[k]), va,
                                vb);
        const double za = mesh.vz[va];
        const double zb = mesh.vz[vb];
        ze_lo[k] = std::min(za, zb);
        ze_hi[k] = std::max(za, zb);
    }
}

bool InertialEdges::refreshConveyance(const MeshData& mesh) {
    bool changed = false;
    for (int e = 0; e < ne; ++e) {
        const auto slot = static_cast<std::size_t>(slotL[e]);
        const double factor = slot < mesh.edge_conveyance.size() ? mesh.edge_conveyance[slot] : 1.0;
        changed |= conveyance[e] != factor;
        conveyance[e] = factor;
    }
    return changed;
}

} // namespace openswmm::twoD

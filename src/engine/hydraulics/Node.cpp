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
 * @file      Node.cpp
 * @brief     Node hydraulics — numerically identical to legacy node.c.
 *
 * @ingroup new_engine
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "Node.hpp"

#include "../core/UnitConversion.hpp"
#include "../data/NodeSubtypes.hpp"
#include "../data/StorageGeometry.hpp"
#include "../math/FindRoot.hpp"
#include <cmath>
#include <algorithm>

namespace openswmm {
namespace node {

// ============================================================================
// Storage geometry accessor (relational side-table)
// ============================================================================
//
// Relational node refactor (Phase 4): storage geometry (curve, a, b, c) lives in
// the dense StorageData side-table (the wide NodeData arrays are gone). Returns
// the row's geometry when a NodeSubtypes with a matching storage row is supplied;
// otherwise the resize defaults (-1 curve / 0 a,b,c) for the degenerate case
// (no side-table, or a non-storage node — callers gate on type[i]==STORAGE).
namespace {
struct StorageGeom {
    int curve;
    double a;
    double b;
    double c;
    StorageShape shape;
};

/**
 * @brief Read storage geometry from the relational subtype side table.
 *
 * @param[in] nodes Unused compatibility argument; no node data is read.
 * @param[in] subs Borrowed subtype table or nullptr; valid mapped rows must have aligned storage
 *     arrays.
 * @param[in] ui Valid global node index representable as int.
 * @return A coefficient/shape copy, or curve=-1 and zero FUNCTIONAL coefficients if no storage row
 *     exists.
 */
inline StorageGeom storageGeom(const NodeData& nodes, const NodeSubtypes* subs, std::size_t ui) {
    (void)nodes;
    if (subs != nullptr) {
        const int r = subs->storage_row(static_cast<int>(ui));
        if (r >= 0) {
            const auto ur = static_cast<std::size_t>(r);
            return StorageGeom{subs->storages.curve[ur], subs->storages.a[ur], subs->storages.b[ur],
                               subs->storages.c[ur], subs->storages.shape[ur]};
        }
    }
    return StorageGeom{-1, 0.0, 0.0, 0.0, StorageShape::FUNCTIONAL};
}

// The four geometric shapes (CYLINDRICAL/CONICAL/PARABOLOID/PYRAMIDAL) reuse the
// a/b/c slots as the coefficients of a QUADRATIC area relation, not the power law
// FUNCTIONAL uses (legacy node.c:993-999 vs :972-975):
//
//   geometric:  A(d) = c + a*d + b*d²      V(d) = d*(c + d*(a/2 + d*b/3))
//   functional: A(d) = c + a*d^b           V(d) = c*d + a/(b+1)*d^(b+1)
//
// `curve >= 0` (tabular) is still checked FIRST by every caller, so shape is only
// consulted for curve-less rows — that keeps the existing tabular/functional paths
// bit-identical.
/**
 * @brief Identify storage shapes whose area law is quadratic rather than a power law.
 *
 * @param[in] g Storage geometry descriptor.
 * @return True for CYLINDRICAL, CONICAL, PARABOLOID or PYRAMIDAL shape. Tabular precedence is
 *     decided by the caller.
 */
inline bool isGeometric(const StorageGeom& g) {
    return storage_shape_is_geometric(g.shape);
}
} // namespace

// ============================================================================
// Per-element: getVolume
// ============================================================================

double getVolume(const NodeData& nodes, int idx, double depth, TableData* tables, int unit_sys,
                 const NodeSubtypes* subs) {
    if (depth <= 0.0)
        return 0.0;
    auto ui = static_cast<std::size_t>(idx);
    if (nodes.storage_area[ui] > 0.0)
        return nodes.storage_area[ui] * std::clamp(depth, 0.0, nodes.full_depth[ui]);

    if (nodes.type[ui] == NodeType::STORAGE) {
        const int lr = subs ? subs->storage_row(idx) : -1;
        if (lr >= 0 && !subs->storages.lid_state[lr].cells.empty()) {
            const auto& state = subs->storages.lid_state[lr];
            if (state.richards) {
                const auto& surface = state.cells.front();
                return std::clamp(depth - surface.bottom, 0., surface.top - surface.bottom) *
                       surface.area * surface.porosity;
            }
            double volume = 0.0;
            for (const auto& cell : subs->storages.lid_state[lr].cells) {
                const double fraction =
                    std::clamp((depth - cell.bottom) / (cell.top - cell.bottom), 0.0, 1.0);
                volume +=
                    fraction * cell.geometric_volume * std::max(0.0, cell.porosity - cell.theta);
            }
            return volume;
        }
        // Clamp at fullDepth → fullVolume (matching legacy node.c lines 909-910)
        if (depth >= nodes.full_depth[ui] && nodes.full_volume[ui] > 0.0)
            return nodes.full_volume[ui];

        // Geometry fetched lazily, only after the clamp early-out (as legacy did).
        const StorageGeom g = storageGeom(nodes, subs, ui);

        if (g.curve >= 0) {
            // Tabulated: trapezoidal integration of area curve
            // (matching legacy table_getStorageVolume in table.c)
            auto ci = static_cast<std::size_t>(g.curve);
            if (tables && ci < tables->tables.size()) {
                double ucf_len = ucf::Ucf[ucf::LENGTH][unit_sys];
                double ucf_vol = ucf::Ucf[ucf::VOLUME][unit_sys];
                double vol_disp = table_getStorageVolume(tables->tables[ci], depth * ucf_len);
                return vol_disp / ucf_vol;
            }
            return 0.0;
        }
        // Geometric shapes: integrate the quadratic A(d) = a0 + a1*d + a2*d² →
        // V = a0*d + (a1/2)*d² + (a2/3)*d³, evaluated in Horner form exactly as
        // legacy does (node.c:955-957) so the FP rounding matches.
        if (isGeometric(g)) {
            double d = depth * ucf::Ucf[ucf::LENGTH][unit_sys];
            double v = d * (g.c + d * (g.a / 2.0 + d * g.b / 3.0));
            return v / ucf::Ucf[ucf::VOLUME][unit_sys];
        }

        // Functional: integrate A(d) = a0 + a1*d^a2 → V = a0*d + a1/(a2+1)*d^(a2+1)
        //
        // PARITY: legacy storage_getVolume (node.c:923-927) keeps a0/a1/a2 in
        // USER units and converts per call:
        //   d *= UCF(LENGTH);
        //   n = Storage[k].a2 + 1.0;
        //   v = (Storage[k].a0 * d) + Storage[k].a1 / n * pow(d, n);
        //   return v / UCF(VOLUME);
        // The SI VOLUME factor is the TRUNCATED 0.02832 (swmm5.c:157), not
        // 0.3048³, so this per-call regime is FP-distinguishable from
        // evaluating pre-converted internal coefficients — mirror it exactly.
        double d = depth * ucf::Ucf[ucf::LENGTH][unit_sys];
        double n = g.b + 1.0;
        double v = (g.c * d) + g.a / n * std::pow(d, n);
        return v / ucf::Ucf[ucf::VOLUME][unit_sys];
    }

    // JUNCTION / OUTFALL / DIVIDER: linear V = fullVolume * (d / fullDepth)
    double fd = nodes.full_depth[ui];
    if (fd <= 0.0)
        return 0.0;

    // fullVolume for a junction = MIN_SURFAREA * fullDepth (legacy convention),
    // UNLESS an override has been stored (e.g. a Type-1 pump wet well, set in
    // SWMMEngine::initialize from the pump curve's max volume — matches legacy
    // pump_validate). full_volume is 0 before init, so fall back then.
    double full_vol =
        nodes.full_volume[ui] > 0.0 ? nodes.full_volume[ui] : constants::MIN_SURFAREA * fd;
    return full_vol * (depth / fd);
}

// ============================================================================
// Per-element: getDepth (inverse of getVolume)
// ============================================================================

double getDepth(const NodeData& nodes, int idx, double volume, TableData* tables, int unit_sys,
                const NodeSubtypes* subs) {
    if (volume < 0.0)
        return 0.0;
    auto ui = static_cast<std::size_t>(idx);
    if (nodes.storage_area[ui] > 0.0)
        return std::clamp(volume / nodes.storage_area[ui], 0.0, nodes.full_depth[ui]);

    if (nodes.type[ui] == NodeType::STORAGE) {
        const int lr = subs ? subs->storage_row(idx) : -1;
        if (lr >= 0 && !subs->storages.lid_state[lr].cells.empty()) {
            const auto& cells = subs->storages.lid_state[lr].cells;
            if (subs->storages.lid_state[lr].richards) {
                const auto& surface = cells.front();
                return std::min(surface.top,
                                surface.bottom + volume / (surface.area * surface.porosity));
            }
            for (auto i = cells.rbegin(); i != cells.rend(); ++i) {
                const double capacity = i->geometric_volume * std::max(0.0, i->porosity - i->theta);
                if (capacity > 0.0 && volume < capacity)
                    return i->bottom + volume / capacity * (i->top - i->bottom);
                volume -= capacity;
            }
            return nodes.full_depth[ui];
        }
        if (volume <= 0.0)
            return 0.0;
        double fd = nodes.full_depth[ui];
        double fv = nodes.full_volume[ui];
        if (fv > 0.0 && volume >= fv)
            return fd;

        // Geometry fetched lazily, only after the clamp early-out (as legacy did).
        const StorageGeom g = storageGeom(nodes, subs, ui);

        if (g.curve >= 0) {
            // Tabulated: quadratic solve per interval (Gap #12).
            // Matches legacy table_getStorageDepth() in table.c.
            auto ci = static_cast<std::size_t>(g.curve);
            if (tables && ci < tables->tables.size()) {
                double ucf_len = ucf::Ucf[ucf::LENGTH][unit_sys];
                double ucf_vol = ucf::Ucf[ucf::VOLUME][unit_sys];
                double vol_disp = volume * ucf_vol; // internal ft³ → display units
                double d_disp = table_getStorageDepth(tables->tables[ci], vol_disp);
                return d_disp / ucf_len; // display units → ft
            }
            if (fv > 0.0)
                return fd * (volume / fv); // fallback if no table
            return 0.0;
        }

        // Functional: V = a0*d + a1/(a2+1) * d^(a2+1)
        //
        // PARITY: legacy storage_getDepth (node.c:778-866) keeps a0/a1/a2 in
        // USER units: it converts the target volume to user units up front
        // (v *= UCF(VOLUME), node.c:801), solves for depth in user units per
        // the case split below, then d /= UCF(LENGTH) and clamps to fullDepth
        // (node.c:861-864). Mirror the exact expressions and operand order.
        double a0 = g.c;
        double a1 = g.a;
        double a2 = g.b;
        const double ucf_len = ucf::Ucf[ucf::LENGTH][unit_sys];
        const double ucf_vol = ucf::Ucf[ucf::VOLUME][unit_sys];
        double v = volume * ucf_vol;
        double d;

        // The Newton functor is shared by the functional and geometric branches: it
        // recurses through getVolume/getSurfArea, which already dispatch on shape, so
        // the only per-shape work here is the seed and the closed forms.
        auto newtonSolve = [&](double seed) {
            d = seed;
            findroot::newton(0.0, fd * ucf_len, &d, 0.001, [&](double y, double* f, double* df) {
                double yFt = y / ucf_len;
                *f = getVolume(nodes, idx, yFt, tables, unit_sys, subs) * ucf_vol - v;
                *df = getSurfArea(nodes, idx, yFt, tables, unit_sys, subs) * ucf_vol / ucf_len;
            });
        };

        if (isGeometric(g)) {
            // Geometric shapes invert the QUADRATIC area relation, so none of the
            // FUNCTIONAL closed forms below apply — they would silently mis-fire on
            // these coefficients (e.g. a CYLINDRICAL row has a2 == 0, which would hit
            // the `v / (a0 + a1)` power-law case). Legacy node.c:855-861.
            switch (g.shape) {
            case StorageShape::CYLINDRICAL:
                // area = a0 (constant); v = a0*d.  a0 = π·A·B > 0 by validation.
                d = v / a0;
                break;
            case StorageShape::PARABOLOID:
                // area = a1*d; v = (a1/2)*d².  a1 = π·A·B/Z > 0 by validation.
                d = std::sqrt(2.0 * v / a1);
                break;
            default:
                // CONICAL / PYRAMIDAL: cubic in d — seed with the prismatic guess
                // v/a0 and let Newton converge (node.c:857-860).
                newtonSolve(v / a0);
                break;
            }
        } else if (a2 == 0.0) {
            // area = a0 + a1; v = (a0 + a1) * d              (node.c:825-829)
            d = v / (a0 + a1);
        } else if (a0 == 0.0) {
            // area = a1*d^a2; v = a1/(a2+1)*d^(a2+1)         (node.c:831-836)
            double e = 1.0 / (a2 + 1.0);
            d = std::pow(v / (a1 * e), e);
        } else if (a2 == 1.0 && a1 > 0.0) {
            // area = a0 + a1*d; v = a0*d + (a1/2)*d^2        (node.c:838-841)
            d = (std::sqrt(a0 * a0 + 2. * a1 * v) - a0) / a1;
        } else {
            // area = a0 + a1*d^a2 — Newton on the USER-unit depth over
            // [0, fullDepth*UCF(LENGTH)], xacc 0.001  (node.c:843-847).
            //
            // getVolume/getSurfArea take depth in INTERNAL (ft) units and
            // return volume/area in INTERNAL (ft3/ft2) units, while y and v
            // here are USER-unit. Convert at this boundary so *f/*df aren't
            // a mix of unit systems.
            //
            // BUGFIX (was PARITY-replicated quirk): legacy's storage_getVolDiff
            // (node.c:871-891 pre-fix) passed the user-unit trial depth
            // straight into the internal-unit storage_getVolume/
            // storage_getSurfArea and diffed the internal-unit result against
            // the user-unit target v — silent under US units (UCF(LENGTH) ==
            // UCF(VOLUME) == 1.0) but numerically wrong under SI. Legacy has
            // since been fixed the same way (node.c storage_getVolDiff); this
            // mirrors that fix rather than the original quirk.
            newtonSolve(v / (a0 + a1));
        }
        d /= ucf_len;           // node.c:861
        return std::min(d, fd); // node.c:862-864
    }

    // JUNCTION / OUTFALL / DIVIDER: V = MIN_SURFAREA * d → d = V / MIN_SURFAREA
    return volume / constants::MIN_SURFAREA;
}

// ============================================================================
// Per-element: getSurfArea
// ============================================================================

double getSurfArea(const NodeData& nodes, int idx, double depth, TableData* tables, int unit_sys,
                   const NodeSubtypes* subs) {
    auto ui = static_cast<std::size_t>(idx);
    if (nodes.storage_area[ui] > 0.0)
        return depth > nodes.full_depth[ui] ? 0.0 : nodes.storage_area[ui];

    if (nodes.type[ui] == NodeType::STORAGE) {
        const int lr = subs ? subs->storage_row(idx) : -1;
        if (lr >= 0 && !subs->storages.lid_state[lr].cells.empty()) {
            const auto& cells = subs->storages.lid_state[lr].cells;
            if (subs->storages.lid_state[lr].richards)
                return cells.front().area * cells.front().porosity;
            for (const auto& c : cells)
                if (depth >= c.bottom && depth < c.top)
                    return c.area * std::max(0.0, c.porosity - c.theta);
            const auto& c = depth <= 0.0 ? cells.back() : cells.front();
            return c.area * std::max(0.0, c.porosity - c.theta);
        }

        const StorageGeom g = storageGeom(nodes, subs, ui);
        // Return RAW storage-curve area (no MIN_SURFAREA clamp here).
        //
        // Legacy storage_getSurfArea (node.c:944) returns the curve value
        // directly; the MIN_SURFAREA floor is applied downstream in
        // setNodeDepth via MAX(surfArea, MinSurfArea). Clamping here
        // over-reports the effective area at degenerate storages (e.g.
        // A=0,B=0,C=19.625 → legacy returns 19.625; clamped returns 50),
        // which then interacts with the STORAGE-end scatter rule to keep
        // pipe halves the legacy would drop. On the Rich_BC_CSO model
        // this mis-scaled the Picard denominator by ~3× and shifted
        // flooding to non-legacy nodes.
        if (g.curve >= 0) {
            auto ci = static_cast<std::size_t>(g.curve);
            if (tables && ci < tables->tables.size()) {
                double ucf_len = ucf::Ucf[ucf::LENGTH][unit_sys];
                // PARITY: legacy storage_getSurfArea (node.c) uses the
                // EXTRAPOLATING table_lookupEx (table.c:469) — not the
                // clamped table_lookup — and converts units with two
                // successive divisions: `area / UCF(LENGTH) / UCF(LENGTH)`.
                // A single divide by (ucf_len*ucf_len) rounds differently.
                double area = table_lookupEx(tables->tables[ci], depth * ucf_len);
                return area / ucf_len / ucf_len;
            }
            return 0.0;
        }
        double ucf_len = ucf::Ucf[ucf::LENGTH][unit_sys];

        // Geometric shapes: quadratic area = a0 + d*(a1 + d*a2), Horner form and the
        // same two successive divisions as below (legacy node.c:993-999).
        if (isGeometric(g)) {
            double d = depth * ucf_len;
            double area = g.c + d * (g.a + d * g.b);
            return area / ucf_len / ucf_len;
        }

        // Functional: area = a0 + a1 * d^a2
        //
        // PARITY: legacy storage_getSurfArea (node.c:966-968, 977) keeps
        // a0/a1/a2 in USER units and converts per call, with TWO successive
        // divisions (not one divide by len²):
        //   area = Storage[k].a0 + Storage[k].a1 * pow(d*UCF(LENGTH), Storage[k].a2);
        //   return area / UCF(LENGTH) / UCF(LENGTH);
        double area = g.c + g.a * std::pow(depth * ucf_len, g.b);
        return area / ucf_len / ucf_len;
    }

    // Non-storage nodes: legacy node_getSurfArea returns 0 for everything
    // other than STORAGE. The MinSurfArea floor is applied in setNodeDepth.
    return 0.0;
}

// ============================================================================
// Per-element: getPondedArea
// ============================================================================

double getPondedArea(const NodeData& nodes, int idx, double depth, TableData* tables, int unit_sys,
                     const NodeSubtypes* subs) {
    auto ui = static_cast<std::size_t>(idx);

    if (depth <= nodes.full_depth[ui] || nodes.ponded_area[ui] == 0.0) {
        return getSurfArea(nodes, idx, depth, tables, unit_sys, subs);
    }

    // Flooded above rim — use the ponded area
    double a = nodes.ponded_area[ui];
    if (a <= 0.0)
        a = getSurfArea(nodes, idx, nodes.full_depth[ui], tables, unit_sys, subs);
    return a;
}

// ============================================================================
// Per-element: getMaxOutflow
// ============================================================================

double getMaxOutflow(const NodeData& nodes, int idx, double q, double drawn, double dt) {
    auto ui = static_cast<std::size_t>(idx);

    // Legacy node_getMaxOutflow (node.c:415-424) caps only nodes whose
    // fullVolume is nonzero — storage units and Type-1 pump wet wells. A
    // plain junction/outfall/divider has fullVolume identically 0 in legacy,
    // so its conduits are NEVER capped, and the engine-internal full_volume
    // convention (MIN_SURFAREA·fullDepth) must not leak into this cap.
    // NodeData::rpt_full_volume IS legacy's Node.fullVolume, so test it
    // directly — the old heuristic on full_volume capped a plain junction
    // whose MIN_SURFAREA volume happened to clear the threshold, trimming a
    // 1-ULP overflow contribution off its conduit's inflow
    // (1710-2014-20year-r3's node 0 at routing step 6).
    // Issue #271: `drawn` is what the node's other outlets and losses already take this step,
    // so n outlets can no longer each take all of its inflow and stored volume.
    if (nodes.rpt_full_volume[ui] > 0.0) {
        double q_max = nodes.inflow[ui] - drawn + nodes.old_volume[ui] / dt;
        q = std::min(q, q_max);
    }
    return std::max(0.0, q);
}

// ============================================================================
// Per-element: getOverflow
// ============================================================================

double getOverflow(double new_volume, double full_volume, double dt) {
    if (new_volume > full_volume && dt > 0.0) {
        return (new_volume - full_volume) / dt;
    }
    return 0.0;
}

double storeVolume(const NodeData& nodes, int idx, double depth, double volume) {
    auto ui = static_cast<std::size_t>(idx);
    const double v = std::max(volume, 0.0);
    // Storage: the curve volume. Outfall: a boundary, it stores nothing of
    // its own (the routers never book it a volume), so the store is whatever
    // was booked — 0 — rather than a MIN_SURFAREA bucket.
    if (nodes.type[ui] == NodeType::STORAGE || nodes.type[ui] == NodeType::OUTFALL)
        return v;
    const double fd = nodes.full_depth[ui];
    if (!(fd > 0.0))
        return v;
    double store = nodes.full_volume[ui] * (std::min(depth, fd) / fd);
    if (depth > fd)
        store += v; // ponded water above the rim
    return store;
}

double storeVolume(const NodeData& nodes, int idx) {
    auto ui = static_cast<std::size_t>(idx);
    return storeVolume(nodes, idx, nodes.depth[ui], nodes.volume[ui]);
}

// ============================================================================
// Batch: computeHeads
// ============================================================================

void computeHeads(const double* invert, const double* depth, double* head, int n) {
    for (int i = 0; i < n; ++i) {
        head[i] = invert[i] + depth[i];
    }
}

// ============================================================================
// Batch: computeVolumes
// ============================================================================

void computeVolumes(const NodeData& nodes, const double* depth, double* volume,
                    const NodeSubtypes* subs) {
    int n = nodes.count();
    for (int i = 0; i < n; ++i) {
        volume[i] = getVolume(nodes, i, depth[i], nullptr, 0, subs);
    }
}

// ============================================================================
// Batch: computeOverflows
// ============================================================================

void computeOverflows(const double* new_volume, const double* full_volume, double* overflow,
                      double dt, int n) {
    if (dt <= 0.0) {
        std::fill(overflow, overflow + n, 0.0);
        return;
    }
    double inv_dt = 1.0 / dt;
    for (int i = 0; i < n; ++i) {
        double excess = new_volume[i] - full_volume[i];
        overflow[i] = (excess > 0.0) ? excess * inv_dt : 0.0;
    }
}

} // namespace node
} // namespace openswmm

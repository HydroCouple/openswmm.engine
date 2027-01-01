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
 * @file      NetworkMeshData.hpp
 * @brief     SoA storage for the 1D finite-volume network mesh and its state.
 *
 * @details The FV counterpart of 2d/data/MeshData.hpp. Three index spaces:
 *
 *            cells  [0, n_cells)  — one control volume, U = [A, Q]
 *            faces  [0, n_faces)  — one interface, flux positive LEFT → RIGHT
 *            nodes  [0, n_nodes)  — the model's SWMM nodes, zero-D volumes
 *
 *          The mesh is INTERNAL numerical discretization and carries no named
 *          objects: conduits are cut into cell chains, virtual junctions become
 *          plain interior faces splicing two chains, and regular nodes become
 *          coupled zero-D volumes reached through boundary faces (plan §3.4).
 *
 *          Static after init — deliberately: fixed-size arrays and a fixed face
 *          graph are what keep the device-resident Kokkos design free of view
 *          rebuilds mid-run. Adaptivity is in time (LTS), not space (plan §3.2).
 *
 * @see plans/EXPLICIT_FV_KOKKOS_1D_SOLVER_PLAN.md §3.2, §4
 * @ingroup engine_fv
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_FV_NETWORK_MESH_DATA_HPP
#define OPENSWMM_ENGINE_FV_NETWORK_MESH_DATA_HPP

#include <cstdint>
#include <vector>

#include "../XSectBatch.hpp"
#include "../HydClosureKernels.hpp"
#include "../XSectKernels.hpp"
#include "FvClosureKernels.hpp"

namespace openswmm::fv {

/// Samples in a STORAGE node's flattened depth→volume table.
inline constexpr int kNodeVolSamples = 129;

/**
 * @brief Cross-section closure for one conduit's cell chain.
 *
 * One continuous geometry valid from dry bed to full pressurization: the
 * Preissmann slot is folded into A(h)/T(h)/R(h) so every cell evaluates the
 * same flux function and "transition" is just a depth crossing the crown
 * (plan §3.3). `t_slot` is derived from FV_SLOT_CELERITY, and the slot mouth is
 * tapered over [y_crown, y_full] so dA/dh stays Lipschitz through the crown —
 * a discontinuous dA/dh would produce spurious reflections and corrupt the
 * Riemann solver's wave-speed estimates.
 */
struct FvGeometry {
    XSectParams xs{}; ///< copied scalars; transect/profile table pointers remain borrowed

    double y_full = 0.0; ///< full depth (ft)
    double a_full = 0.0; ///< area when full (ft²)
    double w_max = 0.0;  ///< width at widest point (ft)
    double r_full = 0.0; ///< hydraulic radius when full (ft)

    /// `barrels` as a factor on AREA and TOP WIDTH (see `barrels` below). Kept
    /// beside the fields every area evaluation already loads.
    double barrel_scale = 1.0;

    /// Depth at which the slot begins to open. Closed shapes: SLOT_CROWN_CUTOFF
    /// · y_full (Sjöberg-style, engages just below the crown). Open shapes:
    /// y_full, with no taper — the section simply continues with vertical walls.
    double y_crown = 0.0;

    /// Top width of the slot above the crown, g·A_full/c_slot². Open shapes
    /// carry w_max here so the vertical-wall extension is one code path.
    double t_slot = 0.0;

    /// A(y_full) INCLUDING the slot area accumulated over the tapered mouth.
    /// Cached because every above-crown evaluation and the analytic I₁
    /// extension start from it.
    double a_crown = 0.0;

    /// I₁(y_full) — the table's last entry, cached for the same reason.
    double i1_crown = 0.0;

    /// Height of this section's flow invert above the conduit's own invert
    /// elevation (ft). Zero for every section that comes from the input file:
    /// a `[XSECTIONS]` shape is defined FROM the invert, so its lowest point is
    /// the invert. A run-time polygon (swmm_link_set_polygon) may instead sit
    /// on a raised bed — sediment, a liner floor — and the boundary compiler
    /// normalises that away by shifting the chain to min-y = 0. Recording the
    /// shift here is what lets a geometry change move `cell_zb` with it, so a
    /// free surface stays at the same ELEVATION rather than the same numeric
    /// depth. Without it, filling a pipe with sediment reads as adding capacity
    /// near the invert (the flat bed is wider there than the round one it
    /// replaced) instead of removing it.
    double bed_offset = 0.0;

    uint8_t is_open = 0; ///< open section: no crown, no slot taper

    int barrels = 1; ///< parallel identical barrels

    // Friction, losses, slope and the culvert curve are PER CONDUIT and live
    // in NetworkMeshData::conduit_* (plan Phase 1f): this block is one shared
    // entry per DISTINCT (section, barrels, open) so a 5000-pipe network with
    // a dozen sections keeps a dozen closure tables cache-resident instead of
    // streaming ~4 kB of geometry per cell every substep.

    /// The closure every FvKernels section function evaluates: the exact
    /// section (SectionGeometry.hpp) sampled at build time into a monotone
    /// cubic table with the slot folded in, or the polynomial class for open
    /// sections (FvClosureKernels.hpp). A fixed-size, pointer-free POD block,
    /// so the whole geometry can be captured by a device backend as plain
    /// bytes; `xs` above still carries host table pointers for the table-
    /// defined shapes and is read only at build time.
    FvClosure closure_tbl{};
};

/**
 * @brief SoA mesh geometry and topology for the FV network solver.
 */
struct NetworkMeshData {

    // -----------------------------------------------------------------------
    // Cells — indexed by cell index [0, n_cells)
    // -----------------------------------------------------------------------

    std::vector<int> cell_geom;    ///< index into `geom`
    std::vector<int> cell_conduit; ///< ConduitData row (for reporting)
    std::vector<double> cell_dx;   ///< cell length (ft)
    std::vector<double> cell_zb;   ///< bed elevation at cell centre (ft)

    /// dz/dx along the cell's OWN axis. The bed is linear within a conduit, so
    /// this is exact rather than reconstructed — which matters, because the
    /// second-order scheme reconstructs the free surface and the bed
    /// SEPARATELY and their difference is the depth it hands the Riemann
    /// solver. A limited bed slope would make lake-at-rest only approximately
    /// well balanced.
    std::vector<double> cell_dzdx;

    /// The two faces bounding each cell, with the side the cell occupies on
    /// each (0 = left, 1 = right). A 1D cell has exactly two, so this replaces
    /// a CSR: the cell update becomes a fixed-width GATHER with no atomics and
    /// no scatter races, which is what makes the update deterministic and
    /// identical across backends and thread counts.
    std::vector<int> cell_face0;
    std::vector<int> cell_face1;
    std::vector<int8_t> cell_side0;
    std::vector<int8_t> cell_side1;

    // -----------------------------------------------------------------------
    // Faces — indexed by face index [0, n_faces). Flux is positive LEFT → RIGHT.
    // -----------------------------------------------------------------------
    // A face with cell_l == -1 has a NODE on its left (a conduit's upstream
    // boundary); cell_r == -1 puts the node on its right (downstream boundary).
    // Interior faces (both cells ≥ 0) include virtual junctions, which are
    // nothing but a splice of two conduits' chains — mass and momentum flux
    // continuity are then properties of the scheme, not a special treatment.

    std::vector<int> face_cl;   ///< left cell  (-1 ⇒ node on the left)
    std::vector<int> face_cr;   ///< right cell (-1 ⇒ node on the right)
    std::vector<int> face_node; ///< coupled node (-1 for interior faces)

    /// Cross-section (index into `geom`) that this face reconstructs BOTH of
    /// its sides in. Almost always the adjacent cells' own section, which
    /// leaves the scheme untouched.
    ///
    /// It differs only where two conduits of DIFFERENT section meet at a
    /// clean degree-2 node, and there it is the section-averaged pair. Without
    /// it, such an interface is evaluated twice in two different geometries —
    /// each conduit's end face reconstructs the neighbour's state in its OWN
    /// section — so the wall the width step physically presents to the flow
    /// exerts no force. That missing wall-pressure term is the measured
    /// pseudo-2D defect (SWASHES §3.5): depths run too deep wherever the
    /// channel contracts and too shallow wherever it expands, antisymmetric in
    /// dB/dx and independent of Δx. Reconstructing both sides in one shared
    /// section makes the pair a single well-posed Riemann problem, and the
    /// hydrostatic-reconstruction correction already applied per side,
    /// g·(I₁(cell section, h) − I₁(face section, h*)), becomes exactly the
    /// discrete wall-pressure (I₂) source — consistently discretized with the
    /// flux it has to balance, which is what every additive closure got wrong.
    std::vector<int> face_geom; ///< index into `geom`

    /**
     * @brief Populate missing face section indices from adjacent cell geometry.
     *
     * No-op when face_geom already has n_faces entries, even if their contents are invalid. Otherwise
     * assigns a new n_faces-entry array, choosing the left cell when nonnegative and the right cell
     * otherwise. An invalid/missing chosen cell falls back to geometry index zero. Requires face_cr
     * aligned with face_cl; does not validate geom[0] exists. Allocation can throw after face_geom has
     * changed.
     */
    void deriveFaceGeom() {
        if (face_geom.size() == static_cast<std::size_t>(n_faces()))
            return;
        face_geom.assign(static_cast<std::size_t>(n_faces()), 0);
        for (int f = 0; f < n_faces(); ++f) {
            const auto uf = static_cast<std::size_t>(f);
            const int c = (face_cl[uf] >= 0) ? face_cl[uf] : face_cr[uf];
            face_geom[uf] = (c >= 0 && static_cast<std::size_t>(c) < cell_geom.size())
                                ? cell_geom[static_cast<std::size_t>(c)]
                                : 0;
        }
    }

    /**
     * @brief Select the section a face reconstructs both its sides in.
     *
     * A differing face_geom entry describes the one Riemann problem posed between the two conduits of a
     * degree-2 node, which exists only while that node splices them. Any other node face stands between
     * its own cell and the node's own head, so it keeps its cell's section. Interior faces always use
     * face_geom.
     *
     * @param[in] face Valid face index with face_geom, face_node and cell_geom populated.
     * @param[in] splicing True while the face's node presents its two faces directly to each other.
     * @return Borrowed section, valid until geom is next resized.
     */
    const FvGeometry& faceSection(int face, bool splicing) const noexcept {
        const auto uf = static_cast<std::size_t>(face);
        const int c = (face_cl[uf] >= 0) ? face_cl[uf] : face_cr[uf];
        if (splicing || face_node[uf] < 0 || c < 0)
            return geom[static_cast<std::size_t>(face_geom[uf])];
        return geom[static_cast<std::size_t>(cell_geom[static_cast<std::size_t>(c)])];
    }

    /// Flap-gate mask on a boundary face: bit 0 blocks a POSITIVE mass flux,
    /// bit 1 blocks a NEGATIVE one, 0 leaves the face open. A gate is a check
    /// valve, so a blocked face behaves as a wall only while the flux would run
    /// the wrong way. Both bits can be set at once — a gated conduit pointing
    /// out of a gated outfall is sealed in both directions, exactly as DW's two
    /// independent checks leave it.
    std::vector<uint8_t> face_gate;

    /// Conduit row whose CULVERT inlet this face is, or -1. Set only on the
    /// upstream boundary face of a conduit carrying a culvert code, which is
    /// where HEC-5 inlet control physically acts.
    std::vector<int> face_culvert;
    std::vector<double> face_zb; ///< bed elevation at the interface (ft)
    std::vector<double> face_dx; ///< centre-to-centre distance (ft)

    /// Orientation of each incident cell's own axis relative to the face's
    /// LEFT→RIGHT positive direction. +1 is the normal case (the face sits at
    /// cell L's downstream end and cell R's upstream end); −1 appears when a
    /// virtual junction splices two conduits that both point INTO it (or both
    /// out of it), which the [VIRTUAL_JUNCTIONS] rules permit — they constrain
    /// cross-section and offsets, not which end attaches.
    ///
    /// Q and u are odd under the flip and transform as `dir·q`; the momentum
    /// flux Q·u + g·I₁ is even, which is why only the momentum contribution
    /// carries the sign in the cell update and the mass contribution does not.
    std::vector<int8_t> face_dir_l;
    std::vector<int8_t> face_dir_r;

    /// 1 when the face splices two conduits at a virtual junction. Purely
    /// informational (the scheme treats it as any other interior face) — the
    /// equivalence test and the reporting path read it.
    std::vector<uint8_t> face_virtual;

    /// Node index of the virtual junction a spliced face replaced (-1 for
    /// every other face). face_node must stay -1 for spliced faces — they are
    /// interior to the solver — so the reporting path carries the association
    /// here instead of re-deriving it (matching inverts collides when two
    /// virtual junctions share a bit-identical invert, leaving the loser
    /// permanently unreported).
    std::vector<int> face_vj_node;

    /// Spliced face of each virtual junction (−1 for every other node): the
    /// reverse of face_vj_node. A lateral inflow at a virtual junction is
    /// diverted into the two cells adjoining that face
    /// (ExplicitFvSolver::refreshStructFlows), and the reporting path reads
    /// the same two cells' conduits for the node's through-flow — neither
    /// should scan the face list per node per step.
    std::vector<int> node_vj_face;

    // -----------------------------------------------------------------------
    // Conduit → cell map. Cells of a conduit are CONTIGUOUS by construction,
    // so a begin/count pair is a complete (and cheaper) CSR.
    // -----------------------------------------------------------------------

    std::vector<int> conduit_cell_begin; ///< first cell of conduit row r
    std::vector<int> conduit_cell_count; ///< cells in conduit row r
    std::vector<int> conduit_link;       ///< base LinkData index of conduit row r
    std::vector<int> conduit_section;    ///< index into `geom` (shared section block)

    // Per-conduit friction and losses (already lengthening-adjusted, see
    // Router::init) and the culvert inlet-control data — everything that
    // differs between conduits sharing one section block (plan Phase 1f).
    std::vector<double> conduit_roughness;    ///< Manning n
    std::vector<double> conduit_rough_factor; ///< g·(n/PHI)² — friction denominator factor
    /// Roughness length (ft) under FV_FRICTION DARCY_WEISBACH; 0 keeps Manning (the default, and
    /// every FORCE_MAIN, which has its own law). Empty, as on a hand-built mesh, is all zeros.
    std::vector<double> conduit_ks;
    /// Flat bed of a conduit ([REACTION_BED]): its width in one barrel (ft) and the roughness
    /// length of its surface (ft). Empty, or a zero width, is a conduit without a bed.
    std::vector<double> conduit_bed_width;
    std::vector<double> conduit_bed_ks;
    std::vector<double> conduit_loss_inlet;   ///< entrance loss coefficient K
    std::vector<double> conduit_loss_outlet;  ///< exit loss coefficient K
    std::vector<double> conduit_slope;        ///< bed slope the HEC-5 equations need
    std::vector<int> conduit_culvert_code;    ///< [XSECTIONS] culvert code (0 = none)
    /// The type code's inlet-control curve, RESOLVED at mesh build so the
    /// solver evaluates the closure with no engine dependency.
    std::vector<hydkernels::CulvertCurve> conduit_culvert_curve;
    std::vector<uint8_t> conduit_culvert_mitered;

    // -----------------------------------------------------------------------
    // Cell chains (CSR). A chain is a maximal run of cells joined by INTERIOR
    // faces, so it spans virtual junctions — a spliced pair of conduits is one
    // chain, which is exactly the property that makes a virtual junction
    // indistinguishable from an interior cut.
    //
    // Chains give the solver an ordered 1D stencil: the second-order scalar
    // reconstruction reads neighbours along the chain, and the implicit
    // dispersion solve is one tridiagonal system per chain (D-FV1). `dir` is
    // the cell's own axis relative to the chain's walking direction.
    // -----------------------------------------------------------------------

    std::vector<int> chain_ptr;      ///< [n_chains + 1] row pointers
    std::vector<int> chain_cells;    ///< cell indices in walk order
    std::vector<int8_t> chain_dir;   ///< cell axis vs. chain direction (±1)
    std::vector<int> cell_chain;     ///< chain of each cell
    std::vector<int> cell_chain_pos; ///< position within that chain

    /**
     * @brief Return the logical chains count from its owning vector.
     *
     * Returns zero for an empty CSR, otherwise chain_ptr.size()-1; does not validate row pointers or
     * membership.
     * @return Count as int; container sizes must be representable as int.
     */
    int n_chains() const noexcept {
        return chain_ptr.empty() ? 0 : static_cast<int>(chain_ptr.size()) - 1;
    }

    // -----------------------------------------------------------------------
    // Non-conduit links (pumps, orifices, weirs, outlets). Evaluated by their
    // existing structure equations outside the solver and applied here as
    // source/sink pairs on the two node volumes.
    //
    // DUMMY-xsect conduits belong here too. Legacy isTrueConduit
    // (dynwave.c:411-414) is false for them: they carry no cross-section, so
    // there is nothing to march, and DW routes them through findNonConduitFlow
    // as a pure pass-through instead. They differ from a real structure in that
    // their discharge is not a head relation the engine can evaluate outside
    // the solver — it is whatever arrives at the upstream node — so the solver
    // computes it itself (`struct_is_dummy`, see ExplicitFvSolver::
    // refreshDummyFlows) rather than reading FvStepForcing::structure_flow.
    // -----------------------------------------------------------------------

    std::vector<int> struct_link; ///< LinkData index
    std::vector<int> struct_n1;   ///< upstream node
    std::vector<int> struct_n2;   ///< downstream node

    /// 1 for a DUMMY-xsect conduit, 0 for a real structure. Parallel to
    /// `struct_link`.
    std::vector<uint8_t> struct_is_dummy;

    /// 1 when the node is the upstream end of a DUMMY link. Such a node is a
    /// free-drainage boundary, not a storing junction: the pass-through removes
    /// exactly what arrives, so its volume is constant and its head needs no
    /// relaxation (the correction would be identically zero — see
    /// ExplicitFvSolver::relaxOneNode).
    std::vector<uint8_t> node_dummy_drain;

    // -----------------------------------------------------------------------
    // Node → face map (CSR). Two-pass gather with NO atomics: the node update
    // reads its own face list in a fixed order, so the result is deterministic
    // and identical across backends and thread counts.
    // -----------------------------------------------------------------------

    std::vector<int> node_face_ptr;     ///< [n_nodes + 1] row pointers
    std::vector<int> node_face_idx;     ///< face indices
    std::vector<double> node_face_sign; ///< +1 flux ENTERS the node, −1 leaves it

    /// Bed elevation the node presents to each of its faces — the conduit
    /// invert at that end (node invert + link offset). Parallel to
    /// `node_face_idx`.
    std::vector<double> node_face_zb;

    // -----------------------------------------------------------------------
    // Node properties
    // -----------------------------------------------------------------------

    std::vector<double> node_invert;      ///< invert elevation (ft)
    std::vector<double> node_full_depth;  ///< crown / rim depth (ft)
    std::vector<double> node_ponded_area; ///< ponding area above the rim (ft²)
    std::vector<double> node_sur_depth;   ///< SURCHARGE_DEPTH above the rim (ft)

    /// Ponding eligibility, resolved at build time from the same rule DW uses
    /// (`(ALLOW_PONDING || 2D-coupled) && ponded_area > 0`). Without it the
    /// solver ponded on PONDED_AREA alone and ignored the project option.
    std::vector<uint8_t> node_can_pond;

    /// 1 for a street inlet's capture or street (bypass) node. Its exchange through the inlet
    /// follows the head difference between the two (issue #32), so, like a structure's end node,
    /// it keeps the storage (bucket) path: never an algebraic or pass-through junction. Empty when
    /// the model has no inlets.
    std::vector<uint8_t> node_inlet;

    /// 0 regular junction, 1 virtual junction (no volume — its faces were
    /// spliced into interior faces and it owns none), 2 storage, 3 outfall.
    std::vector<uint8_t> node_kind;

    /// Storage area of a NON-storage node (junction / outfall / divider), fixed
    /// for the run. This is deliberately the ENGINE's own convention —
    /// full_volume/full_depth, i.e. MIN_SURFAREA unless a pump wet well
    /// overrode it (node::getVolume's JUNCTION branch) — so the solver's volume
    /// ledger and the volume the engine reports for the same depth are the SAME
    /// function. Any other choice makes the solver hold water the mass balance
    /// cannot see, which shows up directly as routing continuity error.
    std::vector<double> node_area;

    // -- Tabulated storage relation (STORAGE nodes only) ---------------------
    //
    // The solver must invert volume → depth every substep, and it must do so
    // without reaching back into SimulationContext (the GPU plugin has no
    // access to it). Storage geometry is therefore FLATTENED at mesh build into
    // a monotone depth→volume table sampled from node::getVolume, exactly as
    // the cross-sections are flattened for the device path.
    //
    // Junctions need none of this: their storage is linear in depth with the
    // surface area held over the routing step (plan §3.4).

    std::vector<int> node_vol_off;     ///< offset into node_vol_tbl, −1 = none
    std::vector<double> node_vol_dmax; ///< depth at the table top (ft)
    std::vector<double> node_vol_atop; ///< surface area above dmax (ft²)
    std::vector<double> node_vol_tbl;  ///< kNodeVolSamples volumes per node

    // -----------------------------------------------------------------------
    // Geometry closures — one per conduit row
    // -----------------------------------------------------------------------

    std::vector<FvGeometry> geom;

    // -----------------------------------------------------------------------
    // Capacity queries
    // -----------------------------------------------------------------------

    /**
     * @brief Return the logical cells count from its owning vector.
     *
     * Other cell arrays must be kept aligned by the builder.
     * @return Count as int; container sizes must be representable as int.
     */
    int n_cells() const noexcept { return static_cast<int>(cell_dx.size()); }
    /**
     * @brief Return the logical faces count from its owning vector.
     *
     * Other face arrays must be kept aligned by the builder.
     * @return Count as int; container sizes must be representable as int.
     */
    int n_faces() const noexcept { return static_cast<int>(face_cl.size()); }
    /**
     * @brief Return the logical nodes count from its owning vector.
     *
     * Other node arrays must be kept aligned by the builder.
     * @return Count as int; container sizes must be representable as int.
     */
    int n_nodes() const noexcept { return static_cast<int>(node_invert.size()); }
    /**
     * @brief Return the logical conduits count from its owning vector.
     *
     * Other conduit arrays must be kept aligned by the builder.
     * @return Count as int; container sizes must be representable as int.
     */
    int n_conduits() const noexcept { return static_cast<int>(conduit_cell_begin.size()); }

    /**
     * @brief Remove every mesh/topology/geometry entry while retaining vector capacities.
     *
     * All logical counts become zero. Owned geometry objects are destroyed, but their borrowed
     * XSectParams profile tables are not freed. Existing element references and initialized solvers
     * depending on this mesh become invalid; reinitialize before reuse. No shrink-to-fit or external
     * context update is performed.
     */
    void clear() {
        cell_geom.clear();
        cell_conduit.clear();
        cell_dx.clear();
        cell_zb.clear();
        cell_dzdx.clear();
        cell_face0.clear();
        cell_face1.clear();
        cell_side0.clear();
        cell_side1.clear();
        face_cl.clear();
        face_cr.clear();
        face_node.clear();
        face_gate.clear();
        face_geom.clear();
        face_culvert.clear();
        face_zb.clear();
        face_dx.clear();
        face_virtual.clear();
        face_vj_node.clear();
        node_vj_face.clear();
        face_dir_l.clear();
        face_dir_r.clear();
        conduit_cell_begin.clear();
        conduit_cell_count.clear();
        conduit_link.clear();
        conduit_section.clear();
        conduit_roughness.clear();
        conduit_rough_factor.clear();
        conduit_ks.clear();
        conduit_bed_width.clear();
        conduit_bed_ks.clear();
        conduit_loss_inlet.clear();
        conduit_loss_outlet.clear();
        conduit_slope.clear();
        conduit_culvert_code.clear();
        conduit_culvert_curve.clear();
        conduit_culvert_mitered.clear();
        chain_ptr.clear();
        chain_cells.clear();
        chain_dir.clear();
        cell_chain.clear();
        cell_chain_pos.clear();
        struct_link.clear();
        struct_n1.clear();
        struct_n2.clear();
        struct_is_dummy.clear();
        node_dummy_drain.clear();
        node_face_ptr.clear();
        node_face_idx.clear();
        node_face_sign.clear();
        node_face_zb.clear();
        node_invert.clear();
        node_full_depth.clear();
        node_ponded_area.clear();
        node_sur_depth.clear();
        node_can_pond.clear();
        node_kind.clear();
        node_area.clear();
        node_vol_off.clear();
        node_vol_dmax.clear();
        node_vol_atop.clear();
        node_vol_tbl.clear();
        geom.clear();
    }
};

/// Node kind codes stored in NetworkMeshData::node_kind.
enum : uint8_t { kNodeJunction = 0, kNodeVirtual = 1, kNodeStorage = 2, kNodeOutfall = 3 };

/**
 * @brief Mutable solver state — the conserved variables and the node volumes.
 *
 * Separated from the mesh for the same reason SurfaceStateData is separated
 * from MeshData: the mesh is written once at init and is const to every kernel,
 * while this is what the integrator advances, what hot start serializes, and
 * what the reporting path reads.
 */
struct NetworkStateData {
    // Conserved cell variables aggregate every parallel barrel. Link reporting
    // uses these directly; it must not multiply them by geom.barrels again.
    std::vector<double> cell_a; ///< flow area (ft²)
    std::vector<double> cell_q; ///< discharge (cfs)

    // Derived, refreshed after every cell update so faces read a consistent
    // depth without re-inverting A(h) per face.
    std::vector<double> cell_h; ///< depth (ft)

    // Node state. `volume` is the prognostic mass ledger — depth follows from
    // it through the node's storage relation — so node mass is conserved
    // exactly (plan §3.4).
    std::vector<double> node_volume;    ///< stored volume (ft³)
    std::vector<double> node_head;      ///< water-surface elevation (ft)
    std::vector<double> node_surf_area; ///< storage area used this routing step (ft²)
    std::vector<double> node_overflow;  ///< flooding rate this substep (cfs)

    /// Cumulative overflow VOLUME (ft³) since the last publish, so a routing
    /// step made of many substeps reports a correct mean flooding rate.
    std::vector<double> node_overflow_vol;

    // Advected scalars, species-major: phi[s * n_cells + c]. Empty when transport
    // is off.
    std::vector<double> cell_phi;
    int n_species = 0;

    /// TPA regime flag per cell (issue #156 Phase 4): EMPTY unless
    /// FV_PRESSURE_CLOSURE TPA; 1 = pressurized (closure evaluates on the
    /// extended slot line, both signs of ΔA), 0 = free surface (table
    /// closure). Lives in the STATE because the static membership predicates
    /// (PressurizedHeadSolver::cellPressurized, the census edit) must see it.
    /// The flag is physical air-pathway history — updated once per substep by
    /// the solver's venting rule, saved/restored with the step-rejection
    /// snapshot, cleared (all-free) on cold start; a restart worst-case is
    /// one spurious re-pressurization step (TPA plan §5).
    std::vector<uint8_t> cell_tpa;

    /**
     * @brief Reset conserved, derived and transport arrays to requested zero-filled dimensions.
     *
     * assign replaces all cell/node/overflow values with zero and stores n_species. cell_phi is
     * species-major with n_cells*n_species entries. cell_tpa is deliberately untouched, so its
     * allocation/reset is the solver initialization responsibility. Existing references may be
     * invalidated; allocation failure can leave arrays partially resized/reset. This does not establish
     * geometry-consistent heads, areas or storage relations.
     *
     * @param[in] n_cells Nonnegative cell count; converted unchecked to size_t.
     * @param[in] n_nodes Nonnegative node count; converted unchecked to size_t.
     * @param[in] n_species_in Nonnegative species count; cell/species product must fit size_t and
     *     vector limits.
     */
    void resize(int n_cells, int n_nodes, int n_species_in) {
        const auto nc = static_cast<std::size_t>(n_cells);
        const auto nn = static_cast<std::size_t>(n_nodes);
        cell_a.assign(nc, 0.0);
        cell_q.assign(nc, 0.0);
        cell_h.assign(nc, 0.0);
        node_volume.assign(nn, 0.0);
        node_head.assign(nn, 0.0);
        node_surf_area.assign(nn, 0.0);
        node_overflow.assign(nn, 0.0);
        node_overflow_vol.assign(nn, 0.0);
        n_species = n_species_in;
        cell_phi.assign(nc * static_cast<std::size_t>(n_species_in), 0.0);
    }
};

} // namespace openswmm::fv

#endif // OPENSWMM_ENGINE_FV_NETWORK_MESH_DATA_HPP

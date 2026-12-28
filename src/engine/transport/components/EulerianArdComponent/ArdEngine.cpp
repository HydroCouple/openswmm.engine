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
 * @file      ArdEngine.cpp
 * @brief     Solver-agnostic Eulerian ARD transport engine — phase E1 body.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "../../../core/Constants.hpp"
#include "ArdEngine.hpp"
#include "../ReactionModule/ReactionSources.hpp"
#include "../../../core/CompletedSourceArchive.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "../../../core/SimulationContext.hpp"
#include "../../../core/UnitConversion.hpp"
#include "../../../quality/NegativeSources.hpp"
#include "../../../quality/QualityRouting.hpp"
#include "../../../hydraulics/Node.hpp"
#include "../../InitialQualitySeeds.hpp"
#include "../../TransportPolicy.hpp"                   // E2
#include "../ReactionModule/ReactionLegacyBinding.hpp" // U2: ensureMsxState
#include "../../../hydraulics/fv/FvKernels.hpp"
#include "../../../hydraulics/fv/NetworkMeshBuilder.hpp"
#include "../HeatFluxModules/BedExchange.hpp"
#include "../HeatFluxModules/HeatFluxes.hpp"
#include "../HeatFluxModules/HeatOverrides.hpp"
#include "../HeatFluxModules/SolarRadiation.hpp"
#include "../HeatFluxModules/SurfaceExchange.hpp"
#include "../../fvkernels/SpeciesTransportKernels.hpp"
#include "../ReactionModule/ReactionArdBinding.hpp"
#include "../ReactionModule/MsxLegacyTransport.hpp"

namespace openswmm::transport {

namespace fvk = openswmm::transport::fvkernels;
namespace k = openswmm::fv::kernels;

/**
 * @brief Export wet transport-cell thermal regions and their SI geometry.
 * @return Owning channel region snapshots with native parent link, global cell region index,
 * normalized along-link interval, volume m3, degC, length/depth m and free/wetted contact area
 * m2. Empty when uninitialized/thermal row absent; closed geometry has free area0. No context
 * mutation; allocation or geometry dependency may throw. Caller keeps initialized owner stable
 * during read, snapshots later stale.
 */
std::vector<ChannelThermalRegion> ArdEngine::thermalRegions() const {
    std::vector<ChannelThermalRegion> out;
    if (!initialized_ || temp_row_ < 0)
        return out;
    const auto nc = std::size_t(mesh_.n_cells());
    out.reserve(nc);
    for (std::size_t r = 0; r < mesh_.conduit_cell_begin.size(); ++r) {
        const int begin = mesh_.conduit_cell_begin[r], count = mesh_.conduit_cell_count[r];
        double length = 0;
        for (int k = 0; k < count; ++k)
            length += mesh_.cell_dx[begin + k];
        if (!(length > 0))
            continue;
        double along = 0;
        for (int k = 0; k < count; ++k) {
            const int c = begin + k;
            const double dx = mesh_.cell_dx[c], volume = state_.cell_a[c] * dx * .028316846592;
            if (volume > 0) {
                out.push_back({mesh_.conduit_link[r], c, along / length, (along + dx) / length,
                               volume, state_.cell_phi[std::size_t(temp_row_) * nc + c]});
                auto& region = out.back();
                const auto& g = mesh_.geom[mesh_.cell_geom[c]];
                const double depth = fv::kernels::depthOfArea(g, state_.cell_a[c]),
                             radius = fv::kernels::hydRadOfDepth(g, depth);
                region.length = dx * .3048;
                region.depth = depth * .3048;
                region.surface_area =
                    g.is_open ? fv::kernels::widthOfDepth(g, depth) * dx * .09290304 : 0;
                region.bed_area = radius > 0 ? state_.cell_a[c] / radius * dx * .09290304 : 0;
            }
            along += dx;
        }
    }
    return out;
}
/**
 * @brief Add validated per-cell signed temperature increments then publish all families.
 * @param[in,out] ctx Matching initialized public quality/scalar arrays; publish updates reported
 * means.
 * @param[in] updates Stable native-link/global-cell identities and signed celsius increments
 * degC.
 * @return Empty success, descriptive message before writes for unavailable
 * state/identity/nonfinite candidate. Repeated cell IDs allowed and prevalidated independently,
 * so aggregate overflow is caller responsibility. Publish/allocation may throw after writes; no
 * ledger/water/clock advance. Exclusive coupling phase.
 */
std::string ArdEngine::applyThermalIncrements(SimulationContext& ctx,
                                              const std::vector<ChannelThermalIncrement>& updates) {
    if (!initialized_ || temp_row_ < 0)
        return "ARD channel thermal state is unavailable.";
    const auto nc = std::size_t(mesh_.n_cells()), row = std::size_t(temp_row_) * nc;
    for (const auto& u : updates)
        if (u.region < 0 || std::size_t(u.region) >= nc ||
            cellLink(std::size_t(u.region)) != u.link || !std::isfinite(u.celsius) ||
            !std::isfinite(state_.cell_phi[row + u.region] + u.celsius))
            return "ARD thermal increment does not match its finite channel region.";
    for (const auto& u : updates)
        state_.cell_phi[row + u.region] += u.celsius;
    publish(ctx);
    return {};
}
/**
 * @brief Export carried row concentrations over available wet thermal transport-cell regions.
 * @param[in] ctx Stable canonical network row policy/names matching initialized owner.
 * @return Owning link/global-cell/normalized-interval snapshots with volume m3, canonical row
 * names and pollutant/native declared concentrations, age s and thermal degC. Requires thermal
 * row even when other species carried; absent heat yields empty. No mutation/clock change;
 * allocation can throw.
 */
std::vector<ChannelSpeciesRegion> ArdEngine::speciesRegions(const SimulationContext& ctx) const {
    std::vector<ChannelSpeciesRegion> out;
    const auto thermal = thermalRegions();
    if (!initialized_ || temp_row_ < 0)
        return out;
    const auto rows = canonicalRows(ctx, network1DEnables(ctx));
    const auto nc = std::size_t(mesh_.n_cells());
    out.reserve(thermal.size());
    for (const auto& t : thermal) {
        if (t.region < 0 || std::size_t(t.region) >= nc)
            continue;
        ChannelSpeciesRegion region;
        region.link = t.link;
        region.region = t.region;
        region.begin = t.begin;
        region.end = t.end;
        region.volume = t.volume;
        region.row_names = rows.names;
        region.concentration.resize(state_.n_species);
        for (int row = 0; row < state_.n_species; ++row)
            region.concentration[row] =
                state_.cell_phi[std::size_t(row) * nc + std::size_t(t.region)];
        out.push_back(std::move(region));
    }
    return out;
}
/**
 * @brief Validate unique cell species deltas then apply nonthermal rows and republish.
 * @param[in,out] ctx Matching initialized public family stores and canonical row layout.
 * @param[in] updates Stable native-link/global-cell records, concentration_delta total-row
 * tuples; thermal delta exactly0, finite/nonnegative candidate for every other carried row.
 * @return Empty success or descriptive validation error before writes. Duplicate cell region
 * refused. No external mass ledger, hydraulic water or clock booking. Allocations/publish can
 * throw after accepted updates; exclusive completed coupling owner and matching row units
 * required.
 */
std::string ArdEngine::applySpeciesIncrements(SimulationContext& ctx,
                                              const std::vector<ChannelSpeciesIncrement>& updates) {
    if (!initialized_ || temp_row_ < 0)
        return "ARD channel species state is unavailable.";
    const auto nc = std::size_t(mesh_.n_cells());
    std::vector<unsigned char> seen(nc, 0);
    for (const auto& u : updates) {
        if (u.region < 0 || std::size_t(u.region) >= nc ||
            cellLink(std::size_t(u.region)) != u.link ||
            u.concentration_delta.size() != std::size_t(state_.n_species) ||
            seen[std::size_t(u.region)]++)
            return "ARD species increment does not match a unique finite channel region.";
        for (int row = 0; row < state_.n_species; ++row) {
            const double delta = u.concentration_delta[row];
            const double next =
                state_.cell_phi[std::size_t(row) * nc + std::size_t(u.region)] + delta;
            if (!std::isfinite(delta) || !std::isfinite(next) || (row != temp_row_ && next < 0))
                return "ARD species increment is nonfinite or makes a carried mass negative.";
        }
        if (u.concentration_delta[temp_row_] != 0)
            return "ARD species update cannot modify the temperature row.";
    }
    for (const auto& u : updates)
        for (int row = 0; row < state_.n_species; ++row)
            if (row != temp_row_)
                state_.cell_phi[std::size_t(row) * nc + std::size_t(u.region)] +=
                    u.concentration_delta[row];
    publish(ctx);
    return {};
}

namespace {
/// CFL number for the advection subcycling. Conservative: the kernels are
/// TVD at CFL ≤ 1; 0.9 leaves headroom for the projected-flux ramp.
constexpr double kCfl = 0.9;
/// Hard cap on substeps per routing step (pathological velocities).
constexpr int kMaxSubsteps = 512;
/// Coupled dispersion: iterations allowed beyond the junction count, and the relative residual
/// at which the conjugate-gradient solve of the junction balances stops.
constexpr int kJunctionExtraIters = 50;
constexpr double kJunctionSolveTol = 1.0e-13;
/// Below this store volume (ft3) a node holds no meaningful concentration —
/// used to decide when a store has emptied rather than merely shrunk.
constexpr double kMinStoreVol = 1.0e-9;
/// Relative resync mismatch |v_new/v_old - 1| treated as hydraulic noise
/// rather than untracked water (see step()). The bit-exact DW kernels leave a
/// steady chain jittering by up to 5.6e-6 (test_ard_node_store); genuine
/// untracked gains (the draining-storage deck) are O(0.1).
constexpr double kResyncNoiseRel = 1.0e-4;
/// Debt 216's containment band: the temperature row is exempt from the
/// non-negativity floor (0 degC is an ordinary state, and flooring there
/// silently pins sub-zero water at freezing) but NOT unbounded — the naked
/// exemption let the near-dry store oscillation (the recorded CFL-starvation
/// family) run temp-mass to +-1e62 where the floor used to eat its negative
/// half. The band is the PARSER's own authoring range (parse_celsius,
/// HeatComponent.cpp kMinTemp/kMaxTemp — the values MUST agree): any deck
/// whose real temperatures live inside it is untouched, and a store outside
/// it is numerically broken by the engine's own definition.
constexpr double kTempFloorC = -50.0;
constexpr double kTempCeilC = 100.0;
/// Legacy's ZERO_VOLUME (massbal.c): one litre, in ft3. Below this an
/// element's mass/volume quotient is residue over residue — LEGACY treats
/// the element as holding no water at all, which is why it stays bounded on
/// a draining deck where a 1e-12 floor publishes astronomical quotients.
constexpr double kZeroVolumeFt3 = 0.0353147;

// --- E3 Fischer auto-computation guards (all internal ft units) -------------
/// Slope floor: a dead-flat conduit has S = 0 and the formula divides by
/// U* — the same reason legacy SWMM floors conduit slopes. Physics below
/// this floor is dominated by mixing the formula does not model anyway.
constexpr double kMinSlope = 1.0e-5;
/// Depth floor (ft): below this the conduit is effectively dry; v² in the
/// numerator vanishes faster than Y·U* in the denominator, so D → 0 is the
/// physical limit and also the numerically safe one.
constexpr double kMinFischerDepth = 0.01;
} // namespace

// ===========================================================================
// init — mesh + state sizing
// ===========================================================================

/**
 * @brief Build a transport mesh and seed finite-volume carried species/node stores.
 * @param[in,out] ctx Fully resolved hydraulic geometry, pollutant/native species, scalar
 * seeds/options, ARD config and output path. May ensure MSX state, resize/reseed public age/heat
 * arrays and open detail file.
 * @return True when mesh/state setup completes; false with warnings for no
 * rows, mesh errors or no cells. Caller decides legacy fallback and exposes warnings; earlier
 * setup may remain.
 * @note Replaces owned mesh/inventories/scratch; rows pollutants, MSX, optional age, final
 * temperature. Mesh lengths/dispersion converted display->native ft; TARGET_DX ignored under
 * hydraulic FV with warning. Resolves boundary/source mesh mapping, preserves age hotstart seeds
 * but initializes thermal overrides. DETAILED_OUTPUT opens/truncates configured CSV and writes
 * header; open failure only warns/disables writer. Allocation/IO/dependency exceptions can leave
 * partial state; initialized=true only at final success. No hydraulic water or engine clock
 * advance, exclusive initial lifecycle with stable dimensions.
 */
bool ArdEngine::init(SimulationContext& ctx) {
    warnings_.clear();
    initialized_ = false;

    // E4/R6: the mesh state carries pollutants (rows 0..np-1, index-aligned
    // with the legacy pollutant index) plus the MSX species (rows np..) when
    // a reactions component is active — MSX species are TRANSPORTED under
    // this engine, retiring the R4b element-local limitation here. WALL
    // species keep their row but it stays zero: their densities are held per
    // cell in cell_attached_ and per node in msx_node_conc.
    // E2: the class enables come from the one policy
    // (transport::network1DEnables — identical values to the pre-E2 inline
    // derivation: this engine only initialises when IGNORE_QUALITY is NO).
    // The row ORDER is the canonical SpeciesRegistry order (pollutants,
    // MSX, age, temperature), the same one the 2D surface state uses.
    const transport::ClassEnables en = transport::network1DEnables(ctx);
    const int np = en.n_pollut;
    int nm = 0;
    if (transport::ardReactionsActive(ctx))
        nm = en.n_msx;
    // A1a: the reserved __WATER_AGE__ species rides the mesh as the LAST
    // row (after pollutants and MSX): zero-order aging + volume-weighted
    // mixing come free from the shared kernels; loaders deliver per-source
    // age-volume like a pollutant load.
    const int na = en.age ? 1 : 0;
    // H4: __TEMPERATURE__ takes the row AFTER age, so the mesh row order
    // matches the reported column order H1 fixed (pollutants, MSX, age,
    // temperature). Advection, FCT, node mixing, structure passthrough and
    // dispersion are all generic over `ns` — the row gets every one of them
    // for free, at the same dispersion coefficient as a solute.
    const int nt = en.temperature ? 1 : 0;
    const int ns = np + nm + na + nt;
    nm_ = nm;
    age_row_ = (na > 0) ? np + nm : -1;
    temp_row_ = (nt > 0) ? np + nm + na : -1;
    if (ns <= 0)
        return false;

    // Mesh options are entered in DISPLAY units and must convert to internal
    // feet before meshing — exactly what Router::initFv does for the FV
    // solver. E1 passed ctx.options.fv RAW, a latent SI defect (an explicit
    // FV_CELL_LENGTH in metres meshed as feet; invisible to every CFS gate —
    // the lesson-20 shape). Fixed here alongside E5b's TARGET_DX, which sets
    // the transport-mesh cell length under non-FV hydraulics (plan §8
    // resolved); under FLOW_ROUTING FV the solver mesh governs and the key
    // warns.
    fv::FvOptions mesh_opts = ctx.options.fv;
    {
        const double ucf_len0 =
            ucf::Ucf[ucf::LENGTH][ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units))];
        mesh_opts.cell_length /= ucf_len0;
        mesh_opts.slot_celerity = fv::slotCelerityInternal(mesh_opts.slot_celerity, ucf_len0);
        mesh_opts.dispersion /= ucf_len0 * ucf_len0;
        if (ctx.ard_config.configured && ctx.ard_config.target_dx > 0.0) {
            if (ctx.options.routing_model == RoutingModel::FV) {
                warnings_.push_back("[TRANSPORT_OPTIONS] TARGET_DX is ignored under "
                                    "FLOW_ROUTING FV — the hydraulic solver's mesh governs "
                                    "transport (FV_CELL_LENGTH).");
            } else {
                mesh_opts.cell_length = ctx.ard_config.target_dx / ucf_len0;
            }
        }
    }
    const auto report = fv::buildNetworkMesh(ctx, mesh_opts, mesh_);
    for (const auto& w : report.warnings)
        warnings_.push_back(w);
    if (!report.errors.empty()) {
        for (const auto& e : report.errors)
            warnings_.push_back("EULERIAN_ARD mesh error: " + e);
        return false;
    }
    const int nc = mesh_.n_cells();
    const int nf = mesh_.n_faces();
    const int nn =
        static_cast<int>(mesh_.node_face_ptr.empty() ? 0 : mesh_.node_face_ptr.size() - 1);
    if (nc <= 0)
        return false;

    state_.resize(nc, nn, ns);
    cell_attached_.assign(
        nm > 0 && en.msx_has_wall ? static_cast<std::size_t>(nm) * static_cast<std::size_t>(nc) : 0,
        0.0);

    const auto unc = static_cast<std::size_t>(nc);
    const auto unf = static_cast<std::size_t>(nf);
    const auto uns = static_cast<std::size_t>(ns);

    face_q_.assign(unf, 0.0);
    f_mass_.assign(unf, 0.0);
    f_sstar_.assign(unf, 0.0);
    f_state_l_.assign(unf, k::FaceState{});
    f_state_r_.assign(unf, k::FaceState{});
    f_flux_.assign(unf, k::FaceFlux{});
    f_phi_l_.assign(uns * unf, 0.0);
    f_phi_r_.assign(uns * unf, 0.0);
    f_phi_flux_.assign(uns * unf, 0.0);
    cell_slope_.assign(unc, 0.0);
    lo_flux_.assign(unf, 0.0);
    anti_flux_.assign(unf, 0.0);
    td_.assign(unc, 0.0);
    anew_.assign(unc, 0.0);
    rplus_.assign(unc, 1.0);
    rminus_.assign(unc, 1.0);
    cell_u_.assign(unc, 0.0);
    cell_active_.assign(unc, char{1});
    active_faces_.resize(unf);
    for (int f = 0; f < nf; ++f)
        active_faces_[static_cast<std::size_t>(f)] = f;

    node_mass_.assign(static_cast<std::size_t>(nn) * uns, 0.0);
    node_vol_.assign(static_cast<std::size_t>(nn), 0.0);

    // Initial state: cell areas from link volume spread uniformly over the
    // conduit; pollutant rows (s < np) from the link's/node's initial
    // quality — the legacy arrays are np-STRIDED, not ns-strided (E4/R6
    // stride audit); MSX rows (s >= np) from the component's GLOBAL initial
    // values, matching R4's element-state seeding.
    const auto unp = static_cast<std::size_t>(np);
    // U2: MSX rows seed from the element state (msx_*_conc), which
    // ensureMsxState fills from GLOBAL + the per-element rows and a V4
    // hotstart overwrites. Sizing it here is idempotent and makes the seed
    // path identical under all three engines (D-IQ5, D-IQ6).
    const auto unm_msx = static_cast<std::size_t>(nm);
    if (nm > 0)
        transport::ensureMsxState(ctx);

    // A2a: hotstart-loaded ages win over INITIAL_STATE. Snapshot them
    // BEFORE the resize below wipes the arrays, and consume the flag.
    std::vector<double> hs_node_age, hs_link_age;
    bool age_from_hs = false;
    if (age_row_ >= 0 && ctx.water_age_state.hotstart_loaded) {
        age_from_hs = true;
        hs_node_age = ctx.water_age_state.node_age;
        hs_link_age = ctx.water_age_state.link_age;
    }
    const auto age_seed_link = [&](int link) {
        if (age_from_hs && static_cast<std::size_t>(link) < hs_link_age.size())
            return hs_link_age[static_cast<std::size_t>(link)];
        // E-A3: [INITIAL_QUALITY] __WATER_AGE__ rows override the global
        // (hotstart wins above, D-IQ7).
        return initialAgeSecondsFor(
            ctx, true, link,
            ctx.water_age_config.global_age[static_cast<int>(WaterAgeSource::INITIAL_STATE)]);
    };
    // H4: temperature's INITIAL_STATE. Unlike age (whose default is 0, so
    // an unseeded row merely looks plausible) HeatConfigData's defaults are
    // deliberately NON-zero — 0 degC is an ordinary temperature — so the
    // seed must come from the config, never from a zeroed array.
    const double temp_seed =
        ctx.heat_config.global_temp[static_cast<int>(HeatSource::INITIAL_STATE)];
    const auto age_seed_node = [&](std::size_t nd) {
        if (age_from_hs && nd < hs_node_age.size())
            return hs_node_age[nd];
        return initialAgeSecondsFor(
            ctx, false, static_cast<int>(nd),
            ctx.water_age_config.global_age[static_cast<int>(WaterAgeSource::INITIAL_STATE)]);
    };

    const int n_links = ctx.n_links();
    for (int r = 0; r < static_cast<int>(mesh_.conduit_link.size()); ++r) {
        const auto ur = static_cast<std::size_t>(r);
        const int link = mesh_.conduit_link[ur];
        if (link < 0 || link >= n_links)
            continue;
        const int b = mesh_.conduit_cell_begin[ur];
        const int n = mesh_.conduit_cell_count[ur];
        double length = 0.0;
        for (int i = 0; i < n; ++i)
            length += mesh_.cell_dx[static_cast<std::size_t>(b + i)];
        const double vol = ctx.links.old_volume[static_cast<std::size_t>(link)];
        const double a0 = (length > 0.0) ? vol / length : 0.0;
        for (int i = 0; i < n; ++i) {
            const auto uc = static_cast<std::size_t>(b + i);
            state_.cell_a[uc] = a0;
            for (int s = 0; s < np; ++s) {
                state_.cell_phi[static_cast<std::size_t>(s) * unc + uc] =
                    ctx.links
                        .conc[static_cast<std::size_t>(link) * unp + static_cast<std::size_t>(s)];
            }
            // U2: MSX rows seed from the element state (msx_link_conc),
            // which ensureMsxState fills with GLOBAL + the per-element rows
            // ([REACTION_QUALITY] LINK and, mirrored, [INITIAL_QUALITY]) —
            // the same numbers the inline fill produced — and which a V4
            // hotstart overwrites before this lazy init (D-IQ5).
            for (int m = 0; m < nm; ++m) {
                const std::size_t xi =
                    static_cast<std::size_t>(link) * unm_msx + static_cast<std::size_t>(m);
                const double seed = xi < ctx.reactions.msx_link_conc.size()
                                        ? ctx.reactions.msx_link_conc[xi]
                                        : ctx.reactions.init_global[static_cast<std::size_t>(m)];
                if (attachedRow(ctx, np + m))
                    cell_attached_[static_cast<std::size_t>(m) * unc + uc] = seed;
                else
                    state_.cell_phi[static_cast<std::size_t>(np + m) * unc + uc] = seed;
            }
            if (age_row_ >= 0)
                state_.cell_phi[static_cast<std::size_t>(age_row_) * unc + uc] =
                    age_seed_link(link);
            if (temp_row_ >= 0)
                state_.cell_phi[static_cast<std::size_t>(temp_row_) * unc + uc] =
                    initialTempFor(ctx, true, link, temp_seed); // E-A3
        }
    }
    for (int nd = 0; nd < nn && nd < ctx.n_nodes(); ++nd) {
        const auto und = static_cast<std::size_t>(nd);
        // The store is the water the continuity equation attributes to the
        // node (node::storeVolume), not nodes.volume: the routers book that
        // in legacy's convention, which is 0 for a junction below its rim.
        node_vol_[und] =
            node::storeVolume(ctx.nodes, nd, ctx.nodes.old_depth[und], ctx.nodes.old_volume[und]);
        for (int s = 0; s < np; ++s)
            node_mass_[und * uns + static_cast<std::size_t>(s)] =
                ctx.nodes.conc[und * unp + static_cast<std::size_t>(s)] * node_vol_[und];
        // U2: node MSX seeds from msx_node_conc (see the link loop).
        for (int m = 0; m < nm; ++m) {
            if (attachedRow(ctx, np + m))
                continue; // stays in msx_node_conc
            const std::size_t xi = und * unm_msx + static_cast<std::size_t>(m);
            node_mass_[und * uns + static_cast<std::size_t>(np + m)] =
                (xi < ctx.reactions.msx_node_conc.size()
                     ? ctx.reactions.msx_node_conc[xi]
                     : ctx.reactions.init_global[static_cast<std::size_t>(m)]) *
                node_vol_[und];
        }
        if (age_row_ >= 0)
            node_mass_[und * uns + static_cast<std::size_t>(age_row_)] =
                age_seed_node(und) * node_vol_[und];
        if (temp_row_ >= 0)
            node_mass_[und * uns + static_cast<std::size_t>(temp_row_)] =
                initialTempFor(ctx, false, nd, temp_seed) * // E-A3
                node_vol_[und];
    }
    if (age_row_ >= 0)
        ctx.water_age_state.resize(ctx.n_nodes(), ctx.n_links(),
                                   ctx.n_subcatches()); // A3: keep watershed rows
    if (temp_row_ >= 0) {
        ctx.heat_state.resize(ctx.n_nodes(), ctx.n_links(), temp_seed);
        // E-A3: mirror per-element temperature rows into the state arrays so
        // anything reading heat_state before the first publish agrees with
        // the mesh (which already carries them and republishes each step).
        applyInitialTempOverrides(ctx);
    }
    // (resize consumed hotstart_loaded — the loaded ages now live in the
    // mesh state and republish on the first step.)

    // E2: structures (pumps/orifices/weirs/outlets) transport as zero-volume
    // passthrough of the donor node store (plan §2.1, element coverage) — no
    // warning needed any more.

    // E3: dispersion configuration from the transport.ard component. Values
    // arrive in project display units (len²/s); convert to internal ft²/s
    // exactly the way Router::initFv converts FV_DISPERSION.
    disp_active_ = false;
    disp_mode_ = static_cast<int>(ArdDispersionMode::OFF);
    disp_global_ft_ = 0.0;
    conduit_disp_ft_.assign(mesh_.conduit_link.size(), -1.0);
    cell_disp_.assign(unc, 0.0);
    if (ctx.ard_config.configured && ctx.ard_config.any_dispersion()) {
        const double ucf_len =
            ucf::Ucf[ucf::LENGTH][ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units))];
        disp_mode_ = static_cast<int>(ctx.ard_config.dispersion_mode);
        disp_global_ft_ = ctx.ard_config.dispersion_value / (ucf_len * ucf_len);
        // Overrides are keyed by LINK index; invert mesh conduit_link so
        // each mesh conduit row learns its override (if any).
        for (std::size_t i = 0; i < ctx.ard_config.conduit_disp_link.size(); ++i) {
            const int link = ctx.ard_config.conduit_disp_link[i];
            const double d_ft = ctx.ard_config.conduit_disp_value[i] / (ucf_len * ucf_len);
            for (std::size_t r = 0; r < mesh_.conduit_link.size(); ++r)
                if (mesh_.conduit_link[r] == link)
                    conduit_disp_ft_[r] = d_ft;
        }
        disp_active_ = true;

        // Junction slots for the coupled dispersion solve: a JUNCTION node
        // where two or more chain ends meet. A chain end is the boundary face
        // of its first or last cell.
        const auto end_node = [&](int cell, bool last, bool single) {
            const auto uc = static_cast<std::size_t>(cell);
            const int f0 = mesh_.cell_face0[uc], f1 = mesh_.cell_face1[uc];
            const int n0 = mesh_.face_node[static_cast<std::size_t>(f0)];
            const int n1 = mesh_.face_node[static_cast<std::size_t>(f1)];
            if (single)
                return last ? n1 : n0;
            return (n0 >= 0) ? n0 : n1;
        };
        const int nch = mesh_.n_chains();
        std::vector<int> ends_at(ctx.nodes.type.size(), 0),
            node_a(static_cast<std::size_t>(nch), -1), node_b(static_cast<std::size_t>(nch), -1);
        for (int ch = 0; ch < nch; ++ch) {
            const auto uch = static_cast<std::size_t>(ch);
            const int b = mesh_.chain_ptr[uch], e = mesh_.chain_ptr[uch + 1];
            if (e <= b)
                continue;
            const bool single = (e - b == 1);
            node_a[uch] = end_node(mesh_.chain_cells[static_cast<std::size_t>(b)], false, single);
            node_b[uch] =
                end_node(mesh_.chain_cells[static_cast<std::size_t>(e - 1)], true, single);
            for (const int n : {node_a[uch], node_b[uch]})
                if (n >= 0 && ctx.nodes.type[static_cast<std::size_t>(n)] == NodeType::JUNCTION)
                    ++ends_at[static_cast<std::size_t>(n)];
        }
        std::vector<int> slot(ctx.nodes.type.size(), -1);
        n_disp_junc_ = 0;
        for (std::size_t n = 0; n < slot.size(); ++n)
            if (ends_at[n] >= 2)
                slot[n] = n_disp_junc_++;
        chain_ja_.assign(static_cast<std::size_t>(nch), -1);
        chain_jb_.assign(static_cast<std::size_t>(nch), -1);
        for (std::size_t ch = 0; ch < static_cast<std::size_t>(nch); ++ch) {
            if (node_a[ch] >= 0)
                chain_ja_[ch] = slot[static_cast<std::size_t>(node_a[ch])];
            if (node_b[ch] >= 0)
                chain_jb_[ch] = slot[static_cast<std::size_t>(node_b[ch])];
        }
    }

    // E4: kdecay is applied by the reaction stage (exact exponential) — the
    // E1 "not yet applied" warning is retired.

    // E5a: boundary/source rows onto the mesh. The rows were resolved to
    // indices at open (resolveArdTransportRows); here they map to species
    // ROWS (np + msx) and, for sources, to mesh conduit rows + lengths.
    bc_node_.clear();
    bc_srow_.clear();
    bc_ts_.clear();
    bc_value_.clear();
    bc_now_.clear();
    src_crow_.clear();
    src_srow_.clear();
    src_ts_.clear();
    src_value_.clear();
    src_len_.clear();
    src_now_.clear();
    if (nm > 0) {
        const auto& cfg = ctx.ard_config;
        for (std::size_t i = 0; i < cfg.bc_node.size(); ++i) {
            if (cfg.bc_msx[i] < 0 || cfg.bc_msx[i] >= nm)
                continue;
            if (cfg.bc_node[i] < 0 || cfg.bc_node[i] >= nn)
                continue;
            bc_node_.push_back(cfg.bc_node[i]);
            bc_srow_.push_back(np + cfg.bc_msx[i]);
            bc_value_.push_back(cfg.bc_value[i]);
            bc_ts_.push_back(cfg.bc_ts[i]);
        }
        bc_now_.assign(bc_node_.size(), 0.0);
        for (std::size_t i = 0; i < cfg.src_link.size(); ++i) {
            if (cfg.src_msx[i] < 0 || cfg.src_msx[i] >= nm)
                continue;
            // Find the mesh conduit row carrying this link.
            int crow = -1;
            for (std::size_t r2 = 0; r2 < mesh_.conduit_link.size(); ++r2)
                if (mesh_.conduit_link[r2] == cfg.src_link[i]) {
                    crow = static_cast<int>(r2);
                    break;
                }
            if (crow < 0)
                continue;
            double length = 0.0;
            const int b2 = mesh_.conduit_cell_begin[static_cast<std::size_t>(crow)];
            const int n2 = mesh_.conduit_cell_count[static_cast<std::size_t>(crow)];
            for (int i2 = 0; i2 < n2; ++i2)
                length += mesh_.cell_dx[static_cast<std::size_t>(b2 + i2)];
            src_crow_.push_back(crow);
            src_srow_.push_back(np + cfg.src_msx[i]);
            src_value_.push_back(cfg.src_value[i]);
            src_ts_.push_back(cfg.src_ts[i]);
            src_len_.push_back(std::max(length, 1.0e-6));
        }
        src_now_.assign(src_crow_.size(), 0.0);
    }

    // E5b: per-cell CSV sidecar. Failure to open is a WARNING (the run
    // proceeds without detail output), never fatal.
    detail_active_ = false;
    detail_time_s_ = 0.0;
    if (detail_out_.is_open())
        detail_out_.close();
    if (ctx.ard_config.configured && !ctx.ard_config.detailed_output_path.empty()) {
        detail_out_.open(ctx.ard_config.detailed_output_path, std::ios::out | std::ios::trunc);
        if (detail_out_.is_open()) {
            detail_out_ << "time_s,element,kind,cell,species,conc\n";
            detail_active_ = true;
        } else {
            warnings_.push_back("[TRANSPORT_OPTIONS] DETAILED_OUTPUT: could not open '" +
                                ctx.ard_config.detailed_output_path +
                                "' for writing — detail output disabled this run.");
        }
    }

    initialized_ = true;
    return true;
}

// ===========================================================================
// updateTransportRows — per-routing-step BC/source evaluation (E5a)
// ===========================================================================

/**
 * @brief Evaluate held ARD boundary/source values at current absolute model date.
 * @param[in,out] ctx Stable resolved time-series tables; cursor lookup may mutate table cursors.
 * @note Writes owner bc_now/source_now. Boundary concentration floors0; source series converts
 * declared mass/s to concentration*ft3/s by kLitersPerFt3, signed extraction retained. Invalid
 * TS uses stored constant. No generic finite repair, external clock advance or file read by this
 * wrapper; exclusive owner and table cursor phase, configured arrays parallel and covered.
 */
void ArdEngine::updateTransportRows(SimulationContext& ctx) {
    for (std::size_t i = 0; i < bc_node_.size(); ++i) {
        double c = bc_value_[i];
        const int ts = bc_ts_[i];
        if (ts >= 0 && ts < static_cast<int>(ctx.tables.count()))
            c = table_tseries_lookup_cursor(ctx.tables[ts], ctx.current_date);
        bc_now_[i] = std::max(0.0, c);
    }
    for (std::size_t i = 0; i < src_crow_.size(); ++i) {
        double r = src_value_[i]; // already internal conc·ft³/s
        const int ts = src_ts_[i];
        if (ts >= 0 && ts < static_cast<int>(ctx.tables.count()))
            r = table_tseries_lookup_cursor(ctx.tables[ts],
                                            ctx.current_date) /
                ucf::FT3_TO_L_EXACT; // ts values are species mass/s
        // P1.4: the sign is CARRIED. This was `std::max(0.0, r)`, which
        // silently zeroed a negative rate before the apply loop ever saw
        // it — so a [TRANSPORT_SOURCES] extraction row did nothing at all,
        // and said nothing about doing nothing. That is the same shape X6
        // fixed at the loader seam in this file ("silently DROPPED negative
        // loads while the ledger booked the full request"); cell sources
        // were scoped out of D-NS1 (X6 §2.5) and kept the defect.
        //
        // The BC clamp above is deliberately NOT changed: a boundary
        // CONCENTRATION below zero is meaningless, whereas a source RATE
        // below zero is extraction. Same expression, different quantity.
        src_now_[i] = r;
    }
}

// ===========================================================================
// projectHydraulics — continuity-consistent face fluxes (plan §3.2)
// ===========================================================================

/**
 * @brief Project held link flow/volume change to continuity-consistent mesh face rates.
 * @param[in] ctx Completed native link signed ft3/s and old/new volumes ft3, stable mesh
 * mapping.
 * @param[in] dt Positive finite routing seconds; nonpositive omits volume-change correction.
 * @note Resets owner face rates and builds linearly varying conduit flux q+(volume
 * delta/dt)*(.5-i/n), shared splice faces averaged. Fills hydraulic-flux/state scratch and
 * native ft/s cell velocities from current represented areas, no cell area change here.
 * Allocates face marker; exceptions may leave partial scratch. No context/water/clock mutation,
 * exclusive prepared mesh owner.
 */
void ArdEngine::projectHydraulics(SimulationContext& ctx, double dt) {
    const int nf = mesh_.n_faces();
    std::fill(face_q_.begin(), face_q_.end(), 0.0);
    std::vector<char> face_set(static_cast<std::size_t>(nf), char{0});

    for (int r = 0; r < static_cast<int>(mesh_.conduit_link.size()); ++r) {
        const auto ur = static_cast<std::size_t>(r);
        const int link = mesh_.conduit_link[ur];
        if (link < 0)
            continue;
        const auto ul = static_cast<std::size_t>(link);
        const int b = mesh_.conduit_cell_begin[ur];
        const int n = mesh_.conduit_cell_count[ur];
        if (n <= 0)
            continue;

        // Link flow + volume change over this routing step. The ramp
        // F_i = Q + dV/dt·(1/2 − i/n), i = 0..n (cell-boundary index along
        // the conduit axis), gives every cell exactly dV/n of storage change
        // and centres the profile on the solver's link flow. Uniform-field
        // preservation and exact conservation both follow (E1 gates).
        const double q = ctx.links.flow[ul];
        const double dv = (dt > 0.0) ? (ctx.links.volume[ul] - ctx.links.old_volume[ul]) / dt : 0.0;

        for (int i = 0; i <= n; ++i) {
            // The face between cell (b+i-1) and (b+i); ends map through the
            // cells' own face indices. Walk via the cell face pair arrays.
            // Side convention (per the FCT gather in the kernels): side == 0
            // means the CELL IS LEFT of that face — the face sits at the
            // cell's axis-POSITIVE (downstream) end; side == 1 means the face
            // is the cell's upstream face.
            int face = -1;
            if (i < n) {
                const auto uc = static_cast<std::size_t>(b + i);
                face = (mesh_.cell_side0[uc] == 1) ? mesh_.cell_face0[uc] : mesh_.cell_face1[uc];
                // upstream face of cell b+i (between b+i-1 and b+i)
            } else {
                const auto uc = static_cast<std::size_t>(b + n - 1);
                face = (mesh_.cell_side0[uc] == 0) ? mesh_.cell_face0[uc] : mesh_.cell_face1[uc];
                // downstream face of the last cell
            }
            if (face < 0 || face >= nf)
                continue;
            const auto uf = static_cast<std::size_t>(face);
            const double frac =
                (n > 0) ? (0.5 - static_cast<double>(i) / static_cast<double>(n)) : 0.0;
            const double fq = q + dv * frac;
            if (face_set[uf]) {
                // Splice face shared with the neighbouring conduit (virtual
                // junction): take the mean of the two conduits' end values.
                face_q_[uf] = 0.5 * (face_q_[uf] + fq);
            } else {
                face_q_[uf] = fq;
                face_set[uf] = char{1};
            }
        }
    }

    // Publish into the kernel-facing face arrays. Sign-of-flux upwinding is
    // the degenerate contact-speed criterion of the projected path (plan
    // §2, Riemann-solver clarification): sstar carries the flux sign.
    for (int f = 0; f < nf; ++f) {
        const auto uf = static_cast<std::size_t>(f);
        const double fq = face_q_[uf];
        f_mass_[uf] = fq;
        f_sstar_[uf] = fq;
        k::FaceFlux fl;
        fl.mass = fq;
        fl.sstar = fq;
        f_flux_[uf] = fl;

        const int cl = mesh_.face_cl[uf];
        const int cr = mesh_.face_cr[uf];
        k::FaceState sl{}, sr{};
        if (cl >= 0) {
            const auto ucl = static_cast<std::size_t>(cl);
            sl.a = state_.cell_a[ucl];
            sl.q = fq;
        }
        if (cr >= 0) {
            const auto ucr = static_cast<std::size_t>(cr);
            sr.a = state_.cell_a[ucr];
            sr.q = fq;
        }
        f_state_l_[uf] = sl;
        f_state_r_[uf] = sr;
    }

    // Cell velocities for the QUICKEST Courant number.
    const int nc = mesh_.n_cells();
    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        const double a = state_.cell_a[uc];
        cell_u_[uc] = (a > k::kDryArea)
                          ? 0.5 *
                                (face_q_[static_cast<std::size_t>(mesh_.cell_face0[uc])] +
                                 face_q_[static_cast<std::size_t>(mesh_.cell_face1[uc])]) /
                                a
                          : 0.0;
    }
}

// ===========================================================================
// updateDispersion — per-cell coefficients for this routing step (E3)
// ===========================================================================

/**
 * @brief Rebuild per-cell longitudinal dispersion coefficients from configured mode and held
 * hydraulics.
 * @param[in] ctx Matching native conduit depth ft, volume ft3, flow ft3/s, length/slope and
 * subtype arrays.
 * @note Per-conduit override>=0 wins; VALUE uses converted global ft2/s; FISCHER computes
 * .011*v²*B²/ (depth*sqrt(g*depth*max(abs(slope),1e-5))) for wet depth>.01ft, otherwise0; B is
 * the mean width of one barrel, area/(depth*barrels).
 * Broadcasts per-conduit coefficient to cells, no general finite validation or allocation. No
 * context/clock mutation; exclusive owner.
 */
void ArdEngine::updateDispersion(SimulationContext& ctx) {
    const auto mode = static_cast<ArdDispersionMode>(disp_mode_);
    for (int r = 0; r < static_cast<int>(mesh_.conduit_link.size()); ++r) {
        const auto ur = static_cast<std::size_t>(r);
        double d = 0.0;
        if (conduit_disp_ft_[ur] >= 0.0) {
            d = conduit_disp_ft_[ur]; // user override always wins
        } else if (mode == ArdDispersionMode::VALUE) {
            d = disp_global_ft_;
        } else if (mode == ArdDispersionMode::FISCHER) {
            // Fischer et al. (1979): D = 0.011 v²B²/(Y·U*), U* = √(g·Y·S) —
            // the CSH §4.2 coefficient model without the numerical-dispersion
            // correction (plan §2). Link-mean quantities, internal ft units:
            //   A = V/L, v = |Q|/A, Y = midpoint depth, B = A/(Y·barrels) (mean
            //   width of ONE barrel), S = |conduit slope| floored.
            // Link volume and flow cover all barrels, so v needs no correction,
            // but the width must be one barrel's: shear dispersion acts across
            // a single barrel, and B enters squared — the total width of n
            // barrels would inflate D by n².
            // A dry or stagnant conduit gets D = 0 (the physical limit).
            // Note D is unbounded above as Y → floor with v finite; that is
            // safe here because the implicit solve is unconditionally stable
            // and monotone — the worst case is over-mixing toward uniform,
            // never an overshoot.
            const int link = mesh_.conduit_link[ur];
            const int cr2 = (link >= 0) ? ctx.link_subtypes.conduit_row(link) : -1;
            if (link >= 0 && cr2 >= 0) {
                const auto ul = static_cast<std::size_t>(link);
                const auto ucr = static_cast<std::size_t>(cr2);
                const double len = ctx.link_subtypes.conduits.length[ucr];
                const double vol = ctx.links.volume[ul];
                const double y = ctx.links.depth[ul];
                const double a = (len > 0.0) ? vol / len : 0.0;
                if (a > k::kDryArea && y > kMinFischerDepth) {
                    const double vel = std::fabs(ctx.links.flow[ul]) / a;
                    if (vel > 0.0) {
                        const double barrels = std::max(
                            1.0, static_cast<double>(ctx.link_subtypes.conduits.barrels[ucr]));
                        const double b_w = a / (y * barrels);
                        const double s =
                            std::max(std::fabs(ctx.link_subtypes.conduits.slope[ucr]), kMinSlope);
                        const double ustar = std::sqrt(constants::GRAVITY * y * s);
                        d = 0.011 * vel * vel * b_w * b_w / (y * ustar);
                    }
                }
            }
        }
        const int b = mesh_.conduit_cell_begin[ur];
        const int n = mesh_.conduit_cell_count[ur];
        for (int i = 0; i < n; ++i)
            cell_disp_[static_cast<std::size_t>(b + i)] = d;
    }
}

// ===========================================================================
// substep — advection + node mixing over dt_sub
// ===========================================================================

/**
 * @brief Advance reconstructed/FCT advection, node mixing, sources and implicit dispersion once.
 * @param[in,out] ctx Prepared completed hydraulic/source arrays and quality/clamp/booster
 * ledgers; may append extraction diagnostic, but does not change hydraulic water or engine
 * clock.
 * @param[in] dt_sub Positive finite accepted transport subinterval s.
 * @param[in] load_frac Positive fraction of hydraulic interval for already-integrated
 * qual_vol_in; source mass/scalar numerators use dt_sub independently. Fractions over parent
 * step sum1.
 * @note Requires initialized owner, projected rates and refreshed BC/source/dispersion.
 * Virtual-node lateral receipts split half to adjacent cells; physical nodes consume external
 * and face inflows, set outgoing concentration then lose flux, structures transfer bounded donor
 * inventory. Cells/physical nodes floor nonthermal mass and clamp temperature[-50,100]degC
 * during advection. Configured boundary mass adds to existing native source rates; boosters run
 * after structure exchange. Distributed signed source rates applied over wet conduit cells,
 * extraction limited to available mass, then implicit dispersion Lie-split. No complete ledger
 * for every numerical clip. Shared scratch/allocations and dependencies can throw after partial
 * inventories/ledgers; no rollback or concurrent owner calls.
 */
void ArdEngine::substep(SimulationContext& ctx, double dt_sub, double load_frac) {
    const int ns = state_.n_species;
    const int nc = mesh_.n_cells();
    const int nf = mesh_.n_faces();
    const auto uns = static_cast<std::size_t>(ns);
    const auto unc = static_cast<std::size_t>(nc);
    const auto unf = static_cast<std::size_t>(nf);

    // 1. Interior reconstruction + FCT through the shared kernels.
    fvk::SpeciesKernelView v;
    v.mesh = &mesh_;
    v.state = &state_;
    v.scalar_scheme = ctx.options.fv.scalar_scheme;
    v.limiter = ctx.options.fv.limiter;
    v.dispersion = 0.0; // scalar path unused; per-cell array below (E3)
    v.cell_dispersion = disp_active_ ? &cell_disp_ : nullptr;
    v.hllc = true; // sstar = flux sign (projected path)
    v.f_mass = &f_mass_;
    v.f_sstar = &f_sstar_;
    v.f_state_l = &f_state_l_;
    v.f_state_r = &f_state_r_;
    v.f_flux = &f_flux_;
    v.cell_u = &cell_u_;
    v.cell_active = &cell_active_;
    v.active_faces = &active_faces_;
    v.f_phi_l = &f_phi_l_;
    v.f_phi_r = &f_phi_r_;
    v.f_phi_flux = &f_phi_flux_;
    v.cell_slope = &cell_slope_;
    v.lo_flux = &lo_flux_;
    v.anti_flux = &anti_flux_;
    v.td = &td_;
    v.anew = &anew_;
    v.rplus = &rplus_;
    v.rminus = &rminus_;
    fvk::reconstructScalars(v, dt_sub);

    const int nn = static_cast<int>(node_mass_.size() / std::max<std::size_t>(uns, 1));

    // 1b. External loads (washoff, DWF, RDII, GW, iface, direct inflows) are
    //     mixed into the store BEFORE the faces read it — "mix, then
    //     discharge". This ordering is the whole ballgame for a junction,
    //     whose own volume is small next to what passes through it.
    //
    //     Discharging first and mixing afterwards, as this did, meant the
    //     water leaving a node in a given step carried the concentration
    //     the node held BEFORE that step's inflow arrived — a full-step lag
    //     that got worse as ROUTING_STEP grew, and it broke in both
    //     directions:
    //
    //       * The face debit could exceed the store, and the max(0.0, ...)
    //         floor on volume swallowed the excess as a silent sink while
    //         the mass debit stood in full. A steady 5 cfs / 100 mg/L
    //         inflow published 70.6 mg/L at ROUTING_STEP 5.
    //       * Above ROUTING_STEP ~10 the mass debit itself exceeded the
    //         store's mass, the floor clamped the store at zero, and the
    //         receiving cell had already been handed the full oversized
    //         flux — mass created from nothing, 7730 mg/L out of a 100 mg/L
    //         inflow at ROUTING_STEP 20.
    //
    //     Mixing first makes a zero-volume junction behave the way legacy's
    //     findNodeQual does — what enters in a step leaves in that step at
    //     the mixed concentration — and makes the store's outflow
    //     self-limiting, because the volume the faces draw is the volume
    //     the inflow just delivered. LEGACY reads 100.000 at every routing
    //     step on that deck; so does this now.
    //
    //     NOTE the load asymmetry, which is not a typo: qual_vol_in is an
    //     AMOUNT already integrated over the routing step (the loaders add
    //     q*dt), so it is prorated by load_frac; qual_mass_in is a RATE
    //     (mass/sec — see mixAtNodes, which multiplies it by dt), so it
    //     integrates over dt_sub. Prorating the rate instead of integrating
    //     it made every external load land a factor of dt_step too small.
    //
    //     E4/R6 stride audit: qual_mass_in is a POLLUTANT array
    //     ([node * np + p]) — only the pollutant rows receive external
    //     loads. MSX species have no loading pathway until [TRANSPORT_
    //     SOURCES]/[TRANSPORT_BOUNDARIES] land (E5): inflow water carries
    //     ZERO MSX concentration, so sustained inflow dilutes MSX stores —
    //     the documented default, and the transport observable the R6 gate
    //     rides on.
    // 1a'. Loads at a VIRTUAL junction go to the two cells adjoining its
    //     spliced face, half each (see cell_src_vol_ in the header). The
    //     node-store stages below skip these nodes. A negative (extraction)
    //     load lands on the cells' own non-negativity floor in stage 3.
    has_vj_src_ = false;
    if (!mesh_.node_vj_face.empty()) {
        const int np_v = ctx.n_pollutants();
        const auto unp_v = static_cast<std::size_t>(np_v);
        auto ensure = [&]() {
            if (has_vj_src_)
                return;
            cell_src_vol_.assign(unc, 0.0);
            cell_src_mass_.assign(uns * unc, 0.0);
            has_vj_src_ = true;
        };
        auto credit_mass = [&](std::size_t uf, std::size_t s_row, double amount) {
            if (amount == 0.0)
                return;
            ensure();
            for (const int c : {mesh_.face_cl[uf], mesh_.face_cr[uf]})
                if (c >= 0)
                    cell_src_mass_[s_row * unc + static_cast<std::size_t>(c)] += 0.5 * amount;
        };
        for (int nd = 0; nd < nn && nd < ctx.n_nodes(); ++nd) {
            const auto und = static_cast<std::size_t>(nd);
            if (und >= mesh_.node_kind.size() || mesh_.node_kind[und] != fv::kNodeVirtual)
                continue;
            const int f = mesh_.node_vj_face[und];
            if (f < 0)
                continue;
            const auto uf = static_cast<std::size_t>(f);
            const double vol = load_frac * ctx.nodes.qual_vol_in[und];
            if (vol != 0.0) {
                ensure();
                for (const int c : {mesh_.face_cl[uf], mesh_.face_cr[uf]})
                    if (c >= 0)
                        cell_src_vol_[static_cast<std::size_t>(c)] += 0.5 * vol;
            }
            for (int s = 0; s < np_v; ++s)
                credit_mass(uf, static_cast<std::size_t>(s),
                            dt_sub *
                                ctx.nodes.qual_mass_in[und * unp_v + static_cast<std::size_t>(s)]);
            // U2: species rows np..np+nm-1 take the [INFLOWS] species loads.
            if (nm_ > 0 &&
                ctx.reactions.msx_ext_mass_in.size() >=
                    static_cast<std::size_t>(ctx.n_nodes()) * static_cast<std::size_t>(nm_))
                for (int m = 0; m < nm_; ++m) {
                    const double amount =
                        dt_sub * ctx.reactions.msx_ext_mass_in[und * static_cast<std::size_t>(nm_) +
                                                               static_cast<std::size_t>(m)];
                    credit_mass(uf, static_cast<std::size_t>(np_v + m), amount);
                    bookSpeciesInflow(ctx, m, amount);
                }
            if (age_row_ >= 0 && und < ctx.water_age_state.node_age_vol_in.size())
                credit_mass(uf, static_cast<std::size_t>(age_row_),
                            dt_sub * ctx.water_age_state.node_age_vol_in[und]);
            if (temp_row_ >= 0 && und < ctx.heat_state.node_temp_vol_in.size())
                credit_mass(uf, static_cast<std::size_t>(temp_row_),
                            dt_sub * ctx.heat_state.node_temp_vol_in[und]);
        }
        // E5a transport boundaries riding a virtual junction's inflow water
        // (the same rule as stage 1b(ii) below, routed to the cells).
        for (std::size_t i = 0; i < bc_node_.size(); ++i) {
            const auto und = static_cast<std::size_t>(bc_node_[i]);
            if (static_cast<int>(und) >= nn || und >= mesh_.node_kind.size() ||
                mesh_.node_kind[und] != fv::kNodeVirtual)
                continue;
            const int f = mesh_.node_vj_face[und];
            const double vol_ext = load_frac * ctx.nodes.qual_vol_in[und];
            if (f >= 0 && vol_ext > 0.0 && bc_now_[i] > 0.0) {
                credit_mass(static_cast<std::size_t>(f), static_cast<std::size_t>(bc_srow_[i]),
                            vol_ext * bc_now_[i]);
                bookSpeciesInflow(ctx, bc_srow_[i] - np_v, vol_ext * bc_now_[i]);
            }
        }
    }

    {
        const int np_l = ctx.n_pollutants();
        const auto unp_l = static_cast<std::size_t>(np_l);
        for (int nd = 0; nd < nn && nd < ctx.n_nodes(); ++nd) {
            const auto und = static_cast<std::size_t>(nd);
            // Virtual junctions were credited to their spliced cells in 1a'.
            if (und < mesh_.node_kind.size() && mesh_.node_kind[und] == fv::kNodeVirtual)
                continue;
            node_vol_[und] += load_frac * ctx.nodes.qual_vol_in[und];
            for (int s = 0; s < np_l; ++s) {
                // D-NS1 (X6): the old `max(0, ...)` silently DROPPED a
                // negative load while the loaders had booked the full
                // request — a silent ledger break. Extraction now applies
                // signed, clamped to the store's mass, shortfall counted
                // and un-booked. Positive loads take the identical value —
                // bit-inert on every non-negative deck.
                double delta =
                    dt_sub * ctx.nodes.qual_mass_in[und * unp_l + static_cast<std::size_t>(s)];
                double& mstore = node_mass_[und * uns + static_cast<std::size_t>(s)];
                if (delta < 0.0 && mstore + delta < 0.0) {
                    quality::bookNegativeSourceClamp(ctx, nd, s, -(mstore + delta));
                    delta = -mstore;
                }
                mstore += delta;
            }
            // U2: species rows np..np+nm-1 take the [INFLOWS] species loads
            // (msx_ext_mass_in, a rate; empty when no such row exists).
            // Same signed-with-floor rule as the pollutant rows above; the
            // species ledger books what was actually added.
            if (nm_ > 0 &&
                ctx.reactions.msx_ext_mass_in.size() >=
                    static_cast<std::size_t>(ctx.n_nodes()) * static_cast<std::size_t>(nm_)) {
                for (int m = 0; m < nm_; ++m) {
                    double delta =
                        dt_sub * ctx.reactions.msx_ext_mass_in[und * static_cast<std::size_t>(nm_) +
                                                               static_cast<std::size_t>(m)];
                    double& mstore = node_mass_[und * uns + static_cast<std::size_t>(np_l + m)];
                    if (delta < 0.0 && mstore + delta < 0.0)
                        delta = -mstore;
                    mstore += delta;
                    bookSpeciesInflow(ctx, m, delta);
                }
            }
            // Persistent user quality mass flux is NOT added here: it is
            // folded into qual_mass_in by QualitySolver::addExtInflowLoads(),
            // the same loader stage legacy uses, so the line above already
            // carries it. Adding it a second time here would double the mass.
            //
            // A1a: age-volume load — a RATE like qual_mass_in (the loaders
            // add q · age_source per pathway), so it integrates over dt_sub.
            if (age_row_ >= 0 && und < ctx.water_age_state.node_age_vol_in.size())
                node_mass_[und * uns + static_cast<std::size_t>(age_row_)] +=
                    dt_sub * ctx.water_age_state.node_age_vol_in[und];
            // H4: the heat channel is the same shape (degC·ft3/s), filled at
            // the same seven loader pathways per D-UT10, so it integrates
            // over the substep identically.
            if (temp_row_ >= 0 && und < ctx.heat_state.node_temp_vol_in.size())
                node_mass_[und * uns + static_cast<std::size_t>(temp_row_)] +=
                    dt_sub * ctx.heat_state.node_temp_vol_in[und];
        }
    }

    // 1b(ii). E5a transport boundaries ride the SAME external inflow water
    //     stage 1b just credited (the qual_vol_in the pollutant loaders
    //     integrated), each boundary species at its current concentration —
    //     internal store mass is conc·ft³, so vol·conc needs no conversion.
    //     Rows on dry-inflow nodes add nothing (vol_ext = 0).
    //
    //     This must stay beside the volume it rides on. It used to run
    //     after the outflow faces, which was consistent while the volume
    //     did too; once the volume moved ahead of the donor read and this
    //     did not, each substep read a store holding the boundary WATER but
    //     not yet its MASS. The donor came out diluted, less left than
    //     arrived, and the store climbed past the boundary value it was
    //     supposed to hold — 8.0128 against a boundary of 8.0.
    for (std::size_t i = 0; i < bc_node_.size(); ++i) {
        const auto und = static_cast<std::size_t>(bc_node_[i]);
        if (static_cast<int>(und) >= nn)
            continue;
        if (und < mesh_.node_kind.size() && mesh_.node_kind[und] == fv::kNodeVirtual)
            continue; // routed to the spliced cells in 1a'
        const double vol_ext = load_frac * ctx.nodes.qual_vol_in[und];
        if (vol_ext > 0.0 && bc_now_[i] > 0.0) {
            node_mass_[und * uns + static_cast<std::size_t>(bc_srow_[i])] += vol_ext * bc_now_[i];
            bookSpeciesInflow(ctx, bc_srow_[i] - ctx.n_pollutants(), vol_ext * bc_now_[i]);
        }
    }

    // 1c. Face INFLOWS are mixed in before the donor is read, for the same
    //     reason the external loads are (stage 1b) — a store must mix what
    //     arrives this substep before it decides what leaves. Applying the
    //     inflow afterwards made the store a forward-Euler CSTR, and a
    //     junction's own volume is far smaller than what passes through it:
    //     at ROUTING_STEP 20 on a plain 5 cfs chain the store's residence
    //     time is 3.2 s against a 20 s step, so dt*q/V = 6.25 — an explicit
    //     integration run at six times its stability bound. It oscillated
    //     and diverged, compounding link by link (C1 exact, C2 3-4x, C3
    //     8-12x) and manufacturing mass wherever the floor at zero clipped
    //     the negative half of the oscillation.
    //
    //     Mixing first makes the donor a weighted AVERAGE of what the store
    //     held and what just arrived, so it can never exceed the larger of
    //     the two: the maximum principle holds at any step size, with no
    //     extra substeps. It also cannot drive the store negative — the
    //     outflow demand dt*Qout*M/(V0 + Qin*dt) stays below M whenever
    //     Qin >= Qout, which is every junction that is not draining its own
    //     storage; the floors below still cover the ones that are.
    for (int nd = 0; nd < nn; ++nd) {
        const auto und = static_cast<std::size_t>(nd);
        const int b = mesh_.node_face_ptr[und];
        const int e = mesh_.node_face_ptr[und + 1];
        for (int p = b; p < e; ++p) {
            const auto uf =
                static_cast<std::size_t>(mesh_.node_face_idx[static_cast<std::size_t>(p)]);
            const double sign = mesh_.node_face_sign[static_cast<std::size_t>(p)];
            const double fq = face_q_[uf];
            if (sign * fq <= 0.0)
                continue; // into the CELL — stage 4
            node_vol_[und] += dt_sub * sign * fq;
            for (int s = 0; s < ns; ++s)
                node_mass_[und * uns + static_cast<std::size_t>(s)] +=
                    dt_sub * sign * f_phi_flux_[static_cast<std::size_t>(s) * unf + uf];
        }
    }

    // 2. Node boundary faces: replace the kernels' zero-gradient ghost with
    //    the node store as the inflow donor (fixes the FV plan's "no node
    //    concentration" gap for this engine). Outflow (cell → node) keeps
    //    the cell donor value the kernels already assembled.
    for (int nd = 0; nd < nn; ++nd) {
        const auto und = static_cast<std::size_t>(nd);
        const int b = mesh_.node_face_ptr[und];
        const int e = mesh_.node_face_ptr[und + 1];
        for (int p = b; p < e; ++p) {
            const auto uf =
                static_cast<std::size_t>(mesh_.node_face_idx[static_cast<std::size_t>(p)]);
            const double sign = mesh_.node_face_sign[static_cast<std::size_t>(p)];
            const double fq = face_q_[uf];
            // Flux INTO the node when sign*fq > 0; into the CELL otherwise.
            if (sign * fq < 0.0) {
                // An empty store has no concentration to donate. Dividing the
                // residual mass by a 1e-12 floor instead handed the receiving
                // cell an astronomical donor value, and on a storm deck under
                // FV that injection ran away (outfall load ~1e25). Below the
                // store threshold the donor contributes nothing, which is both
                // stable and what "the node holds no water" means.
                const double vol = node_vol_[und];
                // OUTFALL_BACKFLOW_QUALITY ZERO: an outfall donating into
                // the network is a fresh boundary — it contributes water
                // but no mass and no age (same rule as the LEGACY and LARD
                // solvers' held-state sites). Its store keeps the mass that
                // arrived; the flag guarantees that mass never re-enters.
                const bool fresh_outfall =
                    ctx.options.outfall_backflow_zero && ctx.nodes.type[und] == NodeType::OUTFALL;
                for (int s = 0; s < ns; ++s) {
                    const double cnode =
                        (!fresh_outfall && vol > kMinStoreVol)
                            ? node_mass_[und * uns + static_cast<std::size_t>(s)] / vol
                            : ((s == temp_row_ && und < ctx.heat_state.node_temp.size())
                                   ? ctx.heat_state.node_temp[und]
                                   : 0.0);
                    f_phi_flux_[static_cast<std::size_t>(s) * unf + uf] = fq * cnode;
                }
            }
        }
    }

    // 3. Cell update: species mass and area from the SAME fluxes.
    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        const int faces[2] = {mesh_.cell_face0[uc], mesh_.cell_face1[uc]};
        const int8_t sides[2] = {mesh_.cell_side0[uc], mesh_.cell_side1[uc]};
        const double inv_dx = 1.0 / mesh_.cell_dx[uc];
        double dA = 0.0;
        for (int e2 = 0; e2 < 2; ++e2) {
            const auto uf = static_cast<std::size_t>(faces[e2]);
            const double sg = (sides[e2] == 0) ? -1.0 : 1.0;
            dA += sg * f_mass_[uf];
        }
        const double a_old = state_.cell_a[uc];
        double a_new = std::max(0.0, a_old + dt_sub * dA * inv_dx);
        // Virtual-junction lateral water (1a') enters as a zero-momentum
        // area source before the divide, so it dilutes the species exactly
        // as the hydraulic solver's cell_qlat_ split does.
        if (has_vj_src_)
            a_new = std::max(0.0, a_new + cell_src_vol_[uc] * inv_dx);
        for (int s = 0; s < ns; ++s) {
            const auto sb = static_cast<std::size_t>(s);
            double dm = 0.0;
            for (int e2 = 0; e2 < 2; ++e2) {
                const auto uf = static_cast<std::size_t>(faces[e2]);
                const double sg = (sides[e2] == 0) ? -1.0 : 1.0;
                dm += sg * f_phi_flux_[sb * unf + uf];
            }
            double m = a_old * state_.cell_phi[sb * unc + uc] + dt_sub * dm * inv_dx;
            if (has_vj_src_)
                m += cell_src_mass_[sb * unc + uc] * inv_dx;
            // Debt 216: the temperature row is EXEMPT from the
            // non-negativity floor (its zero is 0 °C, an ordinary state —
            // H7b's LARD row made the same call) but CLAMPED to the
            // parser's own band instead: see kTempFloorC. Every genuine
            // species row keeps the floor.
            const double m_f = (s == temp_row_)
                                   ? std::clamp(m, kTempFloorC * a_new, kTempCeilC * a_new)
                                   : std::max(0.0, m);
            state_.cell_phi[sb * unc + uc] =
                (a_new > k::kDryArea) ? m_f / a_new : state_.cell_phi[sb * unc + uc];
        }
        state_.cell_a[uc] = a_new;
    }

    // 4. Node stores: the OUTFLOW half of the face exchange. Inflow faces
    //    (stage 1c) and external loads (stage 1b) were mixed in before the
    //    donor concentration was read, so only the debit is left here.
    for (int nd = 0; nd < nn && nd < ctx.n_nodes(); ++nd) {
        const auto und = static_cast<std::size_t>(nd);
        const int b = mesh_.node_face_ptr[und];
        const int e = mesh_.node_face_ptr[und + 1];
        double dvol = 0.0;
        for (int p = b; p < e; ++p) {
            const auto uf =
                static_cast<std::size_t>(mesh_.node_face_idx[static_cast<std::size_t>(p)]);
            const double sign = mesh_.node_face_sign[static_cast<std::size_t>(p)];
            const double fq = face_q_[uf];
            if (sign * fq > 0.0)
                continue; // into the NODE — stage 1c
            dvol += sign * fq;
            for (int s = 0; s < ns; ++s) {
                node_mass_[und * uns + static_cast<std::size_t>(s)] +=
                    dt_sub * sign * f_phi_flux_[static_cast<std::size_t>(s) * unf + uf];
            }
        }
        // Volume after the outflow faces. The inflows and the external load
        // were already credited, so this floor now only catches a store the
        // outflow genuinely drained — it is no longer sitting between the
        // debit and the credit, where it silently ate the difference.
        node_vol_[und] = std::max(0.0, node_vol_[und] + dt_sub * dvol);
        // The non-negativity floor is a property of a STORE, not of a
        // pollutant, so it runs over every row — including the MSX rows the
        // load loop above deliberately skips. Narrowing this clamp along
        // with the load stride left MSX store masses unfloored: a node that
        // repeatedly empties (the junction just upstream of an outfall)
        // accumulated a large oscillating NEGATIVE mass, which the node
        // boundary-face override then donated into the first cell of the
        // adjoining conduit. Symptom was a 0.67 mg/L divergence confined to
        // the outfall-adjacent conduit's MSX rows while every pollutant row
        // stayed bit-identical.
        for (int s = 0; s < ns; ++s) {
            auto& ms = node_mass_[und * uns + static_cast<std::size_t>(s)];
            if (s == temp_row_) {
                // debt 216 — the cell loop's band clamp, store edition.
                const double v = node_vol_[und];
                ms = std::clamp(ms, kTempFloorC * v, kTempCeilC * v);
            } else {
                ms = std::max(0.0, ms);
            }
        }
    }

    // 5. Structures (E2): pumps/orifices/weirs/outlets are zero-volume
    //    passthrough elements (plan §2.1 element coverage; same table as
    //    LARD §2). Water the hydraulic solver moves through a structure
    //    carries the DONOR node store's concentration; both stores update
    //    volume and mass symmetrically. Donor below the store-empty
    //    threshold moves water but no mass (consistent with the boundary
    //    donor guard above). Mass is capped at what the donor holds so a
    //    large q*dt_sub cannot go negative.
    const int n_struct = static_cast<int>(mesh_.struct_link.size());
    for (int i = 0; i < n_struct; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const int link = mesh_.struct_link[ui];
        if (link < 0 || link >= ctx.n_links())
            continue;
        const double q = ctx.links.flow[static_cast<std::size_t>(link)];
        if (q == 0.0)
            continue;
        const int donor_n = (q >= 0.0) ? mesh_.struct_n1[ui] : mesh_.struct_n2[ui];
        const int receiver_n = (q >= 0.0) ? mesh_.struct_n2[ui] : mesh_.struct_n1[ui];
        if (donor_n < 0 || receiver_n < 0 || donor_n >= nn || receiver_n >= nn)
            continue;
        const auto ud = static_cast<std::size_t>(donor_n);
        const auto ur = static_cast<std::size_t>(receiver_n);
        const double dv = std::fabs(q) * dt_sub;
        const double donor_vol = node_vol_[ud];
        if (donor_vol > kMinStoreVol) {
            for (int s = 0; s < ns; ++s) {
                const auto sb = static_cast<std::size_t>(s);
                const double c_donor = node_mass_[ud * uns + sb] / donor_vol;
                const double dm = std::min(dv * c_donor, node_mass_[ud * uns + sb]);
                node_mass_[ud * uns + sb] -= dm;
                node_mass_[ur * uns + sb] += dm;
            }
        }
        node_vol_[ud] = std::max(0.0, node_vol_[ud] - dv);
        node_vol_[ur] += dv;
    }

    // Booster stage follows accepted node exchanges. It changes mass only;
    // the next explicit face update uses the resulting mixed concentration.
    if (!ctx.reactions.sources.empty())
        for (int nd = 0; nd < nn; ++nd) {
            if (mesh_.node_kind[nd] == fv::kNodeVirtual)
                continue;
            double arriving = std::max(0., load_frac * ctx.nodes.qual_vol_in[nd]);
            for (int p = mesh_.node_face_ptr[nd]; p < mesh_.node_face_ptr[nd + 1]; ++p) {
                const auto f = mesh_.node_face_idx[p];
                arriving += dt_sub * std::max(0., mesh_.node_face_sign[p] * face_q_[f]);
            }
            for (int j = 0; j < n_struct; ++j) {
                const auto link = mesh_.struct_link[j];
                const double q = ctx.links.flow[link];
                if ((q >= 0 ? mesh_.struct_n2[j] : mesh_.struct_n1[j]) == nd)
                    arriving += std::abs(q) * dt_sub;
            }
            for (int m = 0; m < nm_; ++m) {
                auto& mass = node_mass_[std::size_t(nd) * uns + ctx.n_pollutants() + m];
                mass += reactionBoosterMass(ctx, nd, m, mass, node_vol_[nd], arriving);
            }
        }

    // 5c. E5a distributed sources: internal rate r (conc·ft³/s) spread over
    //     the conduit's cells ∝ dx ⇒ Δconc per cell = r·dt/(L·a) — dx
    //     cancels. Dry cells are skipped and their share is NOT delivered
    //     (a source into a dry conduit has no water to dissolve into);
    //     documented, and the mass-balance ledger (E5b) will book the
    //     undelivered remainder explicitly.
    for (std::size_t i = 0; i < src_crow_.size(); ++i) {
        const double r = src_now_[i];
        // P1.4: was `r <= 0.0`, which skipped extraction rows. Zero is still
        // nothing to do; a negative rate is now extraction (D-NS1).
        if (r == 0.0)
            continue;
        const auto ucrow = static_cast<std::size_t>(src_crow_[i]);
        const int b2 = mesh_.conduit_cell_begin[ucrow];
        const int n2 = mesh_.conduit_cell_count[ucrow];
        const auto sb = static_cast<std::size_t>(src_srow_[i]);
        double shortfall = 0.0; // unmet extraction, internal mass units
        for (int i2 = 0; i2 < n2; ++i2) {
            const auto uc = static_cast<std::size_t>(b2 + i2);
            const double a = state_.cell_a[uc];
            if (a <= k::kDryArea)
                continue;
            // Identical arithmetic to the pre-P1.4 form for a POSITIVE r —
            // same operations in the same order — so positive-source decks
            // stay bit-identical. Only the negative branch is new.
            double dphi = dt_sub * r / (src_len_[i] * a);
            double& phi = state_.cell_phi[sb * unc + uc];
            if (dphi < 0.0 && phi + dphi < 0.0) {
                // Clamp to what THIS cell holds. The deficit is per-cell
                // because the source's share is distributed ∝ dx, so a
                // conduit whose cells are unevenly loaded can clamp in one
                // cell while another still has mass to give.
                shortfall += -(phi + dphi) * a * mesh_.cell_dx[uc];
                dphi = -phi;
            }
            phi += dphi;
            ctx.reactions.msx_ledger
                .source[static_cast<std::size_t>(src_srow_[i] - ctx.n_pollutants())] +=
                dphi * a * mesh_.cell_dx[uc];
        }
        if (shortfall > 0.0)
            quality::bookNegativeCellSourceClamp(ctx, src_crow_[i], shortfall);
    }

    // 6. Dispersion (E3): implicit per-chain Thomas solve over the updated
    //    cells — sequential (Lie) operator split, advection → dispersion
    //    (plan §2). One full step of each, so the splitting error is O(dt),
    //    not the O(dt²) a symmetric Strang split would give; the substep is
    //    already Courant-limited by advection, and the dispersion half is
    //    unconditionally stable, so the first-order split is the cheap
    //    choice rather than an accuracy claim. Symmetrizing it is an E5
    //    option, not a defect. The kernel
    //    early-outs when v.cell_dispersion is null (disp_active_ false), so
    //    the pre-E3 substep is bit-identical. The kernel spans conduit
    //    chains (including splice virtual junctions) and closes their ends;
    //    where conduits meet at a plain junction, coupledDispersion solves
    //    chains and junctions together instead. Node stores themselves do
    //    not disperse.
    if (disp_active_ && n_disp_junc_ > 0)
        coupledDispersion(dt_sub);
    else
        fvk::dispersionSolve(v, dt_sub);
}

/**
 * @brief Implicit dispersion over conduit chains joined at junctions.
 * @param[in] dt_sub Substep duration, s.
 * @note Used in place of the shared chain kernel when at least one JUNCTION node joins two or
 * more conduit ends; that kernel closes every conduit end, so a front sharpened each time it
 * passed a junction. Interior faces are discretised exactly as in the kernel. A conduit end at a
 * junction exchanges with a zero-volume interface value c_n through the conductance
 * g = D A / (dx / 2), and c_n is the value at which the fluxes into the junction sum to zero, so
 * mass is conserved. The whole system is backward Euler and is solved without splitting: each
 * chain is reduced to its response to the interface values at its two ends (Thomas solves), and
 * the interface values follow from the junction balances, a symmetric positive definite system
 * solved by Jacobi-preconditioned conjugate gradients. Jacobi sweeps are not enough: their
 * contraction factor tends to 1 as D dt / dx² grows, and interface values left short of the
 * balance destroy mass. For two conduits this is the ordinary face between two cells. The
 * junction's own mixed store takes no part. Storage nodes, outfalls and dividers stay closed, as
 * do dry end cells, ends with D = 0 and junctions left with fewer than two open ends.
 */
void ArdEngine::coupledDispersion(double dt_sub) {
    const int ns = state_.n_species;
    const int nc = mesh_.n_cells();
    const int nch = mesh_.n_chains();
    const auto unc = static_cast<std::size_t>(nc);
    const auto unj = static_cast<std::size_t>(n_disp_junc_);
    // Per chain end: beta = dt g / V and g, zero when the end is closed.
    static thread_local std::vector<double> beta_a, beta_b, g_a, g_b, lo, di, hi, dw, rhs, cn, num,
        ones, res, dir, adir;
    static thread_local std::vector<int> open_ends;
    const auto uch_n = static_cast<std::size_t>(nch);
    beta_a.assign(uch_n, 0.0);
    beta_b.assign(uch_n, 0.0);
    g_a.assign(uch_n, 0.0);
    g_b.assign(uch_n, 0.0);
    open_ends.assign(unj, 0);
    const auto end_g = [&](int cell, double& g, double& beta) {
        const auto uc = static_cast<std::size_t>(cell);
        const double a = state_.cell_a[uc], d = cell_disp_[uc], dx = mesh_.cell_dx[uc];
        if (a <= k::kDryArea || d <= 0.0)
            return false;
        g = 2.0 * d * a / dx;
        beta = 2.0 * d * dt_sub / (dx * dx);
        return true;
    };
    for (int ch = 0; ch < nch; ++ch) {
        const auto uch = static_cast<std::size_t>(ch);
        const int b = mesh_.chain_ptr[uch], e = mesh_.chain_ptr[uch + 1];
        if (e <= b)
            continue;
        if (chain_ja_[uch] >= 0 &&
            end_g(mesh_.chain_cells[static_cast<std::size_t>(b)], g_a[uch], beta_a[uch]))
            ++open_ends[static_cast<std::size_t>(chain_ja_[uch])];
        if (chain_jb_[uch] >= 0 &&
            end_g(mesh_.chain_cells[static_cast<std::size_t>(e - 1)], g_b[uch], beta_b[uch]))
            ++open_ends[static_cast<std::size_t>(chain_jb_[uch])];
    }
    for (std::size_t ch = 0; ch < uch_n; ++ch) {
        if (chain_ja_[ch] >= 0 && open_ends[static_cast<std::size_t>(chain_ja_[ch])] < 2)
            g_a[ch] = beta_a[ch] = 0.0;
        if (chain_jb_[ch] >= 0 && open_ends[static_cast<std::size_t>(chain_jb_[ch])] < 2)
            g_b[ch] = beta_b[ch] = 0.0;
    }

    // Tridiagonal rows (species independent) and the forward-elimination factors, stored by
    // position in chain_cells; then the chain responses to a unit interface value at each end.
    const auto npos = mesh_.chain_cells.size();
    lo.assign(npos, 0.0);
    di.assign(npos, 1.0);
    hi.assign(npos, 0.0);
    dw.assign(npos, 0.0);
    disp_qa_.assign(npos, 0.0);
    disp_qb_.assign(npos, 0.0);
    disp_work_.assign(npos, 0.0);
    const auto solve = [&](int b, int e, std::vector<double>& x) { // x holds the rhs on entry
        for (int i = b + 1; i < e; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            x[ui] -= dw[ui] * x[ui - 1];
        }
        x[static_cast<std::size_t>(e - 1)] /= di[static_cast<std::size_t>(e - 1)];
        for (int i = e - 2; i >= b; --i) {
            const auto ui = static_cast<std::size_t>(i);
            x[ui] = (x[ui] - hi[ui] * x[ui + 1]) / di[ui];
        }
    };
    for (int ch = 0; ch < nch; ++ch) {
        const auto uch = static_cast<std::size_t>(ch);
        const int b = mesh_.chain_ptr[uch], e = mesh_.chain_ptr[uch + 1];
        if (e <= b)
            continue;
        for (int i = b; i < e; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            const auto uc = static_cast<std::size_t>(mesh_.chain_cells[ui]);
            const double dx = mesh_.cell_dx[uc];
            const double a = std::max(state_.cell_a[uc], k::kDryArea);
            double l = 0.0, h = 0.0;
            if (i > b) {
                const auto um = static_cast<std::size_t>(mesh_.chain_cells[ui - 1]);
                const double am = std::max(state_.cell_a[um], k::kDryArea);
                l = 0.5 * (cell_disp_[uc] + cell_disp_[um]) * 0.5 * (a + am) * dt_sub /
                    (dx * 0.5 * (dx + mesh_.cell_dx[um]) * a);
            }
            if (i < e - 1) {
                const auto up = static_cast<std::size_t>(mesh_.chain_cells[ui + 1]);
                const double ap = std::max(state_.cell_a[up], k::kDryArea);
                h = 0.5 * (cell_disp_[uc] + cell_disp_[up]) * 0.5 * (a + ap) * dt_sub /
                    (dx * 0.5 * (dx + mesh_.cell_dx[up]) * a);
            }
            lo[ui] = -l;
            hi[ui] = -h;
            di[ui] = 1.0 + l + h;
        }
        di[static_cast<std::size_t>(b)] += beta_a[uch];
        di[static_cast<std::size_t>(e - 1)] += beta_b[uch];
        for (int i = b + 1; i < e; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            dw[ui] = lo[ui] / di[ui - 1];
            di[ui] -= dw[ui] * hi[ui - 1];
        }
        if (beta_a[uch] > 0.0) {
            disp_qa_[static_cast<std::size_t>(b)] = beta_a[uch];
            solve(b, e, disp_qa_);
        }
        if (beta_b[uch] > 0.0) {
            disp_qb_[static_cast<std::size_t>(e - 1)] = beta_b[uch];
            solve(b, e, disp_qb_);
        }
    }

    // Junction balances: sum over open ends of g (c_n - c_end) = 0, with
    // c_end = p + q_self c_n + q_other c_other, p being the chain's response to its own content.
    // Row j is rhs[j] c_j - sum g q_other c_other = sum g p. The diagonal weight 1 - q_self is
    // formed as u + q_other, u being the chain's response to a unit content (the chain rows sum
    // to 1 plus the end terms, so u + q_a + q_b = 1): the difference itself cancels to nothing
    // once D dt / dx² is large.
    ones.assign(npos, 1.0);
    for (int ch = 0; ch < nch; ++ch) {
        const auto uch = static_cast<std::size_t>(ch);
        if (mesh_.chain_ptr[uch + 1] > mesh_.chain_ptr[uch])
            solve(mesh_.chain_ptr[uch], mesh_.chain_ptr[uch + 1], ones);
    }
    cn.assign(unj, 0.0);
    num.assign(unj, 0.0);
    res.assign(unj, 0.0);
    dir.assign(unj, 0.0);
    adir.assign(unj, 0.0);
    rhs.assign(unj, 0.0); // junction diagonal, species independent
    for (std::size_t ch = 0; ch < uch_n; ++ch) {
        const int b = mesh_.chain_ptr[ch], e = mesh_.chain_ptr[ch + 1];
        if (e <= b)
            continue;
        const auto ub = static_cast<std::size_t>(b), ue = static_cast<std::size_t>(e - 1);
        const bool loop = chain_ja_[ch] >= 0 && chain_ja_[ch] == chain_jb_[ch];
        if (g_a[ch] > 0.0)
            rhs[static_cast<std::size_t>(chain_ja_[ch])] +=
                g_a[ch] * (ones[ub] + (loop ? 0.0 : disp_qb_[ub]));
        if (g_b[ch] > 0.0)
            rhs[static_cast<std::size_t>(chain_jb_[ch])] +=
                g_b[ch] * (ones[ue] + (loop ? 0.0 : disp_qa_[ue]));
    }
    // out = (junction matrix) x; the off-diagonal pair of a chain is symmetric.
    const auto apply = [&](const std::vector<double>& x, std::vector<double>& out) {
        for (std::size_t j = 0; j < unj; ++j)
            out[j] = rhs[j] * x[j];
        for (std::size_t ch = 0; ch < uch_n; ++ch) {
            const int b = mesh_.chain_ptr[ch], e = mesh_.chain_ptr[ch + 1];
            const int ja = chain_ja_[ch], jb = chain_jb_[ch];
            if (e <= b || ja == jb || g_a[ch] <= 0.0 || g_b[ch] <= 0.0)
                continue;
            const auto ub = static_cast<std::size_t>(b), ue = static_cast<std::size_t>(e - 1);
            const auto ua = static_cast<std::size_t>(ja), uj = static_cast<std::size_t>(jb);
            out[ua] -= g_a[ch] * disp_qb_[ub] * x[uj];
            out[uj] -= g_b[ch] * disp_qa_[ue] * x[ua];
        }
    };
    const int max_iters = n_disp_junc_ + kJunctionExtraIters;

    for (int s = 0; s < ns; ++s) {
        const auto base = static_cast<std::size_t>(s) * unc;
        for (std::size_t i = 0; i < npos; ++i)
            disp_work_[i] = state_.cell_phi[base + static_cast<std::size_t>(mesh_.chain_cells[i])];
        for (int ch = 0; ch < nch; ++ch) {
            const auto uch = static_cast<std::size_t>(ch);
            if (mesh_.chain_ptr[uch + 1] > mesh_.chain_ptr[uch])
                solve(mesh_.chain_ptr[uch], mesh_.chain_ptr[uch + 1], disp_work_);
        }
        std::fill(num.begin(), num.end(), 0.0);
        for (std::size_t ch = 0; ch < uch_n; ++ch) {
            const int b = mesh_.chain_ptr[ch], e = mesh_.chain_ptr[ch + 1];
            if (e <= b)
                continue;
            if (g_a[ch] > 0.0)
                num[static_cast<std::size_t>(chain_ja_[ch])] +=
                    g_a[ch] * disp_work_[static_cast<std::size_t>(b)];
            if (g_b[ch] > 0.0)
                num[static_cast<std::size_t>(chain_jb_[ch])] +=
                    g_b[ch] * disp_work_[static_cast<std::size_t>(e - 1)];
        }
        // Start from the decoupled value num / rhs, then conjugate gradients preconditioned
        // by the diagonal. A junction with no open end has rhs = num = 0 and stays at 0.
        double norm_b = 0.0;
        for (std::size_t j = 0; j < unj; ++j) {
            cn[j] = (rhs[j] > 0.0) ? num[j] / rhs[j] : 0.0;
            norm_b += num[j] * num[j];
        }
        apply(cn, adir);
        double rz = 0.0, norm_r = 0.0;
        for (std::size_t j = 0; j < unj; ++j) {
            res[j] = num[j] - adir[j];
            dir[j] = (rhs[j] > 0.0) ? res[j] / rhs[j] : 0.0;
            rz += res[j] * dir[j];
            norm_r += res[j] * res[j];
        }
        const double stop = kJunctionSolveTol * kJunctionSolveTol * norm_b;
        for (int it = 0; it < max_iters && norm_r > stop && rz > 0.0; ++it) {
            apply(dir, adir);
            double curv = 0.0;
            for (std::size_t j = 0; j < unj; ++j)
                curv += dir[j] * adir[j];
            if (!(curv > 0.0))
                break;
            const double alpha = rz / curv;
            double rz_new = 0.0;
            norm_r = 0.0;
            for (std::size_t j = 0; j < unj; ++j) {
                cn[j] += alpha * dir[j];
                res[j] -= alpha * adir[j];
                const double z = (rhs[j] > 0.0) ? res[j] / rhs[j] : 0.0;
                rz_new += res[j] * z;
                norm_r += res[j] * res[j];
            }
            const double ratio = rz_new / rz;
            rz = rz_new;
            for (std::size_t j = 0; j < unj; ++j)
                dir[j] = ((rhs[j] > 0.0) ? res[j] / rhs[j] : 0.0) + ratio * dir[j];
        }
        for (std::size_t ch = 0; ch < uch_n; ++ch) {
            const int b = mesh_.chain_ptr[ch], e = mesh_.chain_ptr[ch + 1];
            const double ca = (g_a[ch] > 0.0) ? cn[static_cast<std::size_t>(chain_ja_[ch])] : 0.0;
            const double cb = (g_b[ch] > 0.0) ? cn[static_cast<std::size_t>(chain_jb_[ch])] : 0.0;
            for (int i = b; i < e; ++i) {
                const auto ui = static_cast<std::size_t>(i);
                state_.cell_phi[base + static_cast<std::size_t>(mesh_.chain_cells[ui])] =
                    disp_work_[ui] + disp_qa_[ui] * ca + disp_qb_[ui] * cb;
            }
        }
    }
}

// ===========================================================================
// step
// ===========================================================================

/**
 * @brief Advance one accepted projected-hydraulic ARD routing interval and publish family means.
 * @param[in,out] ctx Completed hydraulics and freshly assembled pollutant/native/age/thermal
 * sources; updates public current quality, entry old histories, HRT, heat/bed,
 * reaction/clamp/forcing diagnostics.
 * @param[in] dt Positive finite accepted routing seconds; uninitialized/nonpositive returns.
 * @note Captures pollutant old histories at entry, projects hydraulics and refreshes rows.
 * Resynchronizes node volume to hydraulic store, scales mass for shrinking/tiny relative-growth
 * corrections only. CFL=.9 chooses up to512 advection/dispersion substeps; cap warns once and
 * may exceed stability target. After transport increments age by whole dt, applies
 * atmospheric/bed heat, HRT/kinetics and bed solute, then publishes. Detail writer advances
 * private time and appends CSV when active. Caller applies node treatment separately then
 * absorbs it. No hydraulic/engine clock advance. Allocation/IO/solver errors can leave partial
 * accepted state, histories/ledgers/output without rollback; exclusive phase.
 */
void ArdEngine::step(SimulationContext& ctx, double dt) {
    if (!initialized_ || dt <= 0.0)
        return;

    // conc_old bookkeeping matches the legacy engine's convention.
    ctx.links.conc_old = ctx.links.conc;
    ctx.nodes.conc_old = ctx.nodes.conc;

    if (nm_ > 0)
        transport::armMsxRoutingLedger(ctx);

    projectHydraulics(ctx, dt);
    if (disp_active_)
        updateDispersion(ctx);
    if (!bc_node_.empty() || !src_crow_.empty())
        updateTransportRows(ctx);

    // Node volumes resync to the solver's each routing step (the store keeps
    // its own between substeps only).
    const int ns = state_.n_species;
    const int nn = std::min(ctx.n_nodes(), static_cast<int>(node_vol_.size()));
    const auto uns = static_cast<std::size_t>(ns);
    for (int nd = 0; nd < nn; ++nd) {
        const auto und = static_cast<std::size_t>(nd);
        const double v_old = node_vol_[und];
        const double v_new =
            node::storeVolume(ctx.nodes, nd, ctx.nodes.old_depth[und], ctx.nodes.old_volume[und]);

        // Water that leaves the SYSTEM — outfall discharge, flooding — rides no
        // mesh face, so the store never saw it go. Preserving mass across the
        // resync (as this did) left every boundary node accumulating mass it
        // could not shed while its volume snapped back toward zero, and
        // conc = mass/vol diverged: an outfall manufactured mass quadratically
        // in time. A well-mixed store discharges at its OWN concentration, so
        // the mass follows the water down. Scale DOWN only: a store whose
        // volume the solver reports as larger has gained water the store did
        // not track, and scaling up would create mass from nothing.
        // Except within kResyncNoiseRel: scaling down but never up turns
        // zero-mean solver jitter into one-way dilution (a steady 100 mg/L
        // arrived 2.5e-5 short), so inside the band concentration is kept.
        if (v_old > kMinStoreVol) {
            const double ratio = v_new / v_old;
            if (ratio < 1.0 || ratio - 1.0 <= kResyncNoiseRel)
                for (int s = 0; s < ns; ++s)
                    node_mass_[und * uns + static_cast<std::size_t>(s)] *= ratio;
        } else if (v_new <= kMinStoreVol) {
            for (int s = 0; s < ns; ++s)
                node_mass_[und * uns + static_cast<std::size_t>(s)] = 0.0;
        }
        // A hydraulic resynchronization can introduce water the projected
        // faces did not represent. Temperature follows the held water state,
        // including a dry store's configured initial temperature.
        if (temp_row_ >= 0 && v_new > v_old &&
            (v_old <= kMinStoreVol || v_new / v_old - 1.0 > kResyncNoiseRel)) {
            const double held =
                und < ctx.heat_state.node_temp.size() ? ctx.heat_state.node_temp[und] : 0.0;
            node_mass_[und * uns + static_cast<std::size_t>(temp_row_)] += (v_new - v_old) * held;
        }
        node_vol_[und] = v_new;
    }

    // CFL subcycling on the projected velocities.
    double dt_cfl = dt;
    const int nc = mesh_.n_cells();
    for (int c = 0; c < nc; ++c) {
        const auto uc = static_cast<std::size_t>(c);
        const double u = std::fabs(cell_u_[uc]);
        if (u > 1.0e-12)
            dt_cfl = std::min(dt_cfl, kCfl * mesh_.cell_dx[uc] / u);
    }
    int nsub = static_cast<int>(std::ceil(dt / std::max(dt_cfl, 1.0e-12)));
    if (nsub > kMaxSubsteps) {
        // E2 (validation note 5.3): the clamp must be LOUD — a silently
        // clamped run violates CFL and the max principle can leak. Warn once
        // per run with the achieved ratio so the user can shorten
        // ROUTING_STEP or coarsen FV_CELL_LENGTH.
        if (!warned_cfl_clamp_) {
            warned_cfl_clamp_ = true;
            ctx.warnings.push_back("QUALITY_SOLVER EULERIAN_ARD: transport subcycling clamped at " +
                                   std::to_string(kMaxSubsteps) + " substeps (needed " +
                                   std::to_string(nsub) +
                                   ") — effective CFL exceeds the stability target; shorten "
                                   "ROUTING_STEP or increase FV_CELL_LENGTH.");
        }
        nsub = kMaxSubsteps;
    }
    const double dt_sub = dt / static_cast<double>(nsub);
    const double load_frac = 1.0 / static_cast<double>(nsub);

    for (int i = 0; i < nsub; ++i)
        substep(ctx, dt_sub, load_frac);

    // A1a: aging — the exact integral of d(age)/dt = 1 over the routing
    // step. Cells carry age as a concentration-like mean (+= dt); stores
    // carry age-VOLUME (mass += dt·vol keeps the mean advancing by dt at
    // constant volume). Lie-split like every other stage.
    if (age_row_ >= 0) {
        const auto ar = static_cast<std::size_t>(age_row_);
        const auto unc0 = static_cast<std::size_t>(mesh_.n_cells());
        for (std::size_t c = 0; c < unc0; ++c)
            state_.cell_phi[ar * unc0 + c] += dt;
        const auto uns0 = static_cast<std::size_t>(state_.n_species);
        for (std::size_t nd2 = 0; nd2 < node_vol_.size(); ++nd2)
            node_mass_[nd2 * uns0 + ar] += dt * node_vol_[nd2];
    }

    // H4: surface heat fluxes, the same Lie-split slot aging occupies —
    // this is plan §1's `Sum(J)/Y - (Je + Jc)/Y` source term, applied PER
    // CELL rather than per link, which is the whole point of binding heat
    // to the mesh instead of leaving it on the LEGACY mirror.
    applyHeatFluxes(ctx, dt);

    // E4: reaction stage over the full routing step, Lie-split after the
    // advection–dispersion subcycle (roadmap lesson 13 — first-order
    // splitting, documented; the integrator substeps adaptively inside):
    // exact-exponential kdecay on pollutant rows + MSX integration per cell
    // (pipe scope) and per node store (tank scope).
    quality::updateUntreatedStorageHrt(ctx, dt); // review A6: tank HRT
    transport::reactArdStage(ctx, dt, state_.cell_phi.data(), state_.cell_a.data(),
                             mesh_.cell_dx.data(), mesh_.n_cells(), node_mass_.data(),
                             node_vol_.data(), static_cast<int>(node_vol_.size()),
                             ctx.n_pollutants(), state_.n_species, kMinStoreVol, temp_row_,
                             mesh_.cell_conduit.data(), mesh_.conduit_link.data(), nullptr, nullptr,
                             cell_attached_.empty() ? nullptr : cell_attached_.data(),
                             cell_attached_.empty() ? nullptr : ctx.reactions.msx_node_conc.data());
    reactStructureWalls(ctx, dt);

    // H6b-ARD: bed/channel SOLUTE exchange, per cell, in the same Lie-split
    // slot as the other source stages — after reactions so the bed sees the
    // reacted concentrations (the LEGACY ordering: the bed runs last).
    applyBedSoluteExchange(ctx, dt);

    publish(ctx);

    // E5b: per-cell sidecar rows (every routing step — see the header note).
    if (detail_active_) {
        detail_time_s_ += dt;
        writeDetailRows(ctx);
    }
}

/**
 * @brief Test whether a state row is a WALL species' (held at zero, never transported).
 * @param[in] ctx Matching reaction species flags.
 * @param[in] row Flattened state row; pollutant, age and temperature rows return false.
 * @return True for a WALL species row of an owner that holds attached densities.
 */
bool ArdEngine::attachedRow(const SimulationContext& ctx, int row) const {
    const int m = row - ctx.n_pollutants();
    return !cell_attached_.empty() && m >= 0 && m < nm_ &&
           ctx.reactions.species_is_wall[static_cast<std::size_t>(m)] != 0;
}

/**
 * @brief Book reaction-species mass entering the network at a node.
 * @param[in,out] ctx Armed species routing ledger.
 * @param[in] m Reaction species index.
 * @param[in] mass Signed concentration*ft3 actually added to the state.
 */
void ArdEngine::bookSpeciesInflow(SimulationContext& ctx, int m, double mass) const {
    ctx.reactions.msx_ledger.inflow[static_cast<std::size_t>(m)] += mass;
}

/**
 * @brief React the attached species of links that have no cells, as LEGACY does.
 * @param[in,out] ctx Published link concentrations; only WALL entries of msx_link_conc change.
 * @param[in] dt Accepted routing seconds.
 * @note Pumps, orifices, weirs, outlets and DUMMY conduits hold no water. WALL_GEOMETRY YES
 * therefore never reacts them; without it LEGACY integrates their density against the donor
 * node's water, and the bulk side has no store to act on.
 */
void ArdEngine::reactStructureWalls(SimulationContext& ctx, double dt) {
    auto& rx = ctx.reactions;
    if (cell_attached_.empty() || rx.wall_geometry)
        return;
    const auto unm = static_cast<std::size_t>(nm_);
    const auto unp = static_cast<std::size_t>(ctx.n_pollutants());
    std::vector<double> block(unm);
    for (const int link : mesh_.struct_link) {
        if (link < 0 || link >= ctx.n_links())
            continue;
        const auto ul = static_cast<std::size_t>(link);
        double* held = &rx.msx_link_conc[ul * unm];
        std::copy_n(held, unm, block.begin());
        reactSpeciesBlock(
            ctx, false, dt, block.data(), unp > 0 ? &ctx.links.conc[ul * unp] : nullptr, 0.0,
            temp_row_ >= 0 ? ctx.heat_state.link_temp[ul] : rx.default_temp_c, link, 0.0);
        for (std::size_t m = 0; m < unm; ++m)
            if (rx.species_is_wall[m])
                held[m] = block[m];
    }
}

// ===========================================================================
// absorbTreatedNodeConc — E5b treatment interop (see the header)
// ===========================================================================

/**
 * @brief Replace represented pollutant mass only at wet nodes marked for treatment.
 * @param[in] ctx Public post-treatment node concentrations and prepared treatment mask matching
 * owner.
 * @note Uninitialized/no pollutants/no treatment returns; wet node>1e-9ft3 receives
 * c*represented water, untreated/tiny nodes remain bit-identical. Does not alter native/age/heat
 * rows, publish or book removal again; caller treatment already owns ledger. Allocation-free,
 * unchecked parallel extents, exclusive post-treatment phase.
 */
void ArdEngine::absorbTreatedNodeConc(SimulationContext& ctx) {
    if (!initialized_)
        return;
    const int np = ctx.n_pollutants();
    if (np <= 0 || !ctx.treatment.hasAny())
        return;
    const int ns = state_.n_species;
    const auto uns = static_cast<std::size_t>(ns);
    const auto unp = static_cast<std::size_t>(np);
    const int nn = std::min(ctx.n_nodes(), static_cast<int>(node_vol_.size()));
    for (int nd = 0; nd < nn; ++nd) {
        const auto und = static_cast<std::size_t>(nd);
        if (!ctx.treatment.has_treatment[und])
            continue;
        const double vol = node_vol_[und];
        if (vol <= kMinStoreVol)
            continue;
        for (int p = 0; p < np; ++p)
            node_mass_[und * uns + static_cast<std::size_t>(p)] =
                ctx.nodes.conc[und * unp + static_cast<std::size_t>(p)] * vol;
    }
}

// ===========================================================================
// writeDetailRows — E5b per-cell CSV sidecar
// ===========================================================================

/**
 * @brief Append every cell/node carried concentration to the open diagnostic CSV stream.
 * @param[in] ctx Stable native link/node/species names matching state rows.
 * @note Requires active open writer. Uses private detail_time_s elapsed seconds, cell index
 * local to conduit and node cell0. Values in declared concentration/age seconds/degC, a WALL
 * species' density per AREA_UNITS; tiny node
 * volume yields0. Names emitted unquoted, stream failure not converted to an engine error here;
 * normal iostream policy applies. No physical/clock/ledger mutation; output writes/temporary
 * strings can fail after partial rows.
 */
void ArdEngine::writeDetailRows(SimulationContext& ctx) {
    const int ns = state_.n_species;
    const int np = ctx.n_pollutants();
    const auto unc = static_cast<std::size_t>(mesh_.n_cells());
    const auto uns = static_cast<std::size_t>(ns);
    const auto species_name = [&](int s) -> std::string {
        if (s == age_row_)
            return "__WATER_AGE__";
        if (s == temp_row_)
            return "__TEMPERATURE__";
        return (s < np) ? std::string(ctx.pollutant_names.name_of(s))
                        : ctx.reactions.species_name[static_cast<std::size_t>(s - np)];
    };
    for (int r = 0; r < static_cast<int>(mesh_.conduit_link.size()); ++r) {
        const auto ur = static_cast<std::size_t>(r);
        const int link = mesh_.conduit_link[ur];
        if (link < 0 || link >= ctx.n_links())
            continue;
        const std::string& lname = ctx.link_names.names()[static_cast<std::size_t>(link)];
        const int b = mesh_.conduit_cell_begin[ur];
        const int n = mesh_.conduit_cell_count[ur];
        for (int i = 0; i < n; ++i) {
            const auto uc = static_cast<std::size_t>(b + i);
            for (int s = 0; s < ns; ++s)
                detail_out_ << detail_time_s_ << ',' << lname << ",L," << i << ','
                            << species_name(s) << ','
                            << (attachedRow(ctx, s)
                                    ? cell_attached_[static_cast<std::size_t>(s - np) * unc + uc]
                                    : state_.cell_phi[static_cast<std::size_t>(s) * unc + uc])
                            << '\n';
        }
    }
    const int nn = std::min(ctx.n_nodes(), static_cast<int>(node_vol_.size()));
    for (int nd = 0; nd < nn; ++nd) {
        const auto und = static_cast<std::size_t>(nd);
        const double vol = node_vol_[und];
        const std::string& nname = ctx.node_names.names()[und];
        for (int s = 0; s < ns; ++s) {
            const double c =
                attachedRow(ctx, s) ? ctx.reactions.msx_node_conc[und * std::size_t(nm_) + (s - np)]
                : (vol > kMinStoreVol) ? node_mass_[und * uns + static_cast<std::size_t>(s)] / vol
                                       : 0.0;
            detail_out_ << detail_time_s_ << ',' << nname << ",N,0," << species_name(s) << ',' << c
                        << '\n';
        }
    }
}

// ===========================================================================
// applyHeatFluxes — H4: per-cell surface exchange on the transport mesh
// ===========================================================================

/// @details The LEGACY mirror applies H2/H3's fluxes once per LINK, on a
///          single lumped temperature. On the mesh a conduit is many cells
///          with their own temperatures, so the flux is evaluated per cell
///          against that cell's own state — which is what makes an advected
///          thermal wave possible at all, and is the reason plan §6 H4 asks
///          for the ARD binding rather than treating it as a refinement.
///
///          Free surface per cell: `top width(depth) x cell_dx`. The area
///          identity with the LEGACY path is deliberate — evaporation, H2
///          and H3 all use `top width x length`; here `length` is the cell's
///          share of it. Gated on `FvGeometry::is_open` exactly as the
///          LEGACY path gates on `xsect::isOpen`, which also sidesteps the
///          Preissmann slot: a closed conduit never exchanges, so the slot
///          width can never be mistaken for a free surface.
///
///          Node STORES take the same treatment as under LEGACY: only
///          storage nodes have a free surface (`kNodeStorage`), and their
///          state is a mass, so the flux converts to a mass change.
// ---------------------------------------------------------------------------
// applyBedSoluteExchange — H6b-ARD: per-cell transient-storage exchange
// ---------------------------------------------------------------------------
/**
 * @brief Resolve a mesh cell's native parent link identity.
 * @param[in] cell Global mesh cell index; absent/out-of-range conduit mapping returns-1.
 * @return Parent link ID or-1; no validation of returned link against external context,
 * allocation or mutation.
 */
int ArdEngine::cellLink(std::size_t cell) const noexcept {
    if (cell >= mesh_.cell_conduit.size())
        return -1;
    const int cr = mesh_.cell_conduit[cell];
    if (cr < 0 || static_cast<std::size_t>(cr) >= mesh_.conduit_link.size())
        return -1;
    return mesh_.conduit_link[static_cast<std::size_t>(cr)];
}

/**
 * @brief Exchange carried pollutant/native rows with per-cell bulk bed solute pools.
 * @param[in,out] ctx Enabled sediment config/contact mask and shared per-cell bed stores;
 * updates bed species concentrations, may resize/reseed bed shape while preserving compatible
 * thermal array.
 * @param[in] dt Positive finite accepted routing seconds; disabled/nonpositive/NaN/no exchange
 * rows returns.
 * @note Excludes reserved age/temp, uses SI m3 water/bulk-bed volumes and m3/s exchange;
 * mesh-contact links skipped to separate coupling owner. Applies exact two-pool increments to
 * cell and bed values, no global mass ledger or hydraulic/clock advance. Allocation or
 * geometry/dependency failure may leave partial bed reset/earlier exchanges; exclusive prepared
 * owner/context, stable row/material extents.
 */
void ArdEngine::applyBedSoluteExchange(SimulationContext& ctx, double dt) {
    if (!heat::bedExchangeEnabled(ctx) || !(dt > 0.0))
        return;

    // Exchanged rows are pollutants + MSX — everything BEFORE the reserved
    // age/temperature rows, which are last by construction (init()). Age
    // does not live in the bed (the reference carries no bed age) and
    // temperature has its own pair inside applyHeatFluxes.
    int n_exch = state_.n_species;
    if (age_row_ >= 0)
        --n_exch;
    if (temp_row_ >= 0)
        --n_exch;
    if (n_exch <= 0)
        return;

    auto& bed = ctx.bed_state;
    const int ncells = mesh_.n_cells();
    if (bed.cell_temp.size() != static_cast<std::size_t>(ncells) || bed.cell_n_species != n_exch) {
        // Solutes seed at ZERO (BedExchange.cpp's reasoning); the
        // temperature seed is preserved when only the species extent grows.
        const auto& sd = ctx.heat_config.sediment;
        const double t_keep =
            (bed.cell_temp.size() == static_cast<std::size_t>(ncells) && !bed.cell_temp.empty())
                ? bed.cell_temp[0]
                : (sd.has_initial_temp ? sd.initial_temp : sd.ground_temp);
        std::vector<double> keep_temp;
        if (bed.cell_temp.size() == static_cast<std::size_t>(ncells))
            keep_temp = bed.cell_temp;
        bed.resizeCells(ncells, n_exch, t_keep);
        if (!keep_temp.empty())
            bed.cell_temp = std::move(keep_temp);
    }

    const auto unc = static_cast<std::size_t>(ncells);
    const auto une = static_cast<std::size_t>(n_exch);

    for (std::size_t c = 0; c < unc; ++c) {
        const int mesh_link = cellLink(c);
        if (mesh_link >= 0 && std::size_t(mesh_link) < ctx.heat_state.mesh_contact_link.size() &&
            ctx.heat_state.mesh_contact_link[mesh_link])
            continue;
        const auto gi = static_cast<std::size_t>(mesh_.cell_geom[c]);
        if (gi >= mesh_.geom.size())
            continue;
        const auto& g = mesh_.geom[gi];
        const double area_x = state_.cell_a[c];
        if (!(area_x > 0.0))
            continue;
        const double vol_ft3 = area_x * mesh_.cell_dx[c];
        if (!(vol_ft3 > 0.0))
            continue;
        const double h = fv::kernels::depthOfArea(g, area_x);
        if (!(h > 0.0))
            continue;
        const double rh = fv::kernels::hydRadOfDepth(g, h);
        if (!(rh > 0.0))
            continue;
        const double bed_m2 = (area_x / rh) * mesh_.cell_dx[c] * ucf::FT2_TO_M2_EXACT;

        // PE2: the parent link's bed material (cells resolve to their link,
        // D-PE1), so the ARD bed and the LEGACY/LARD beds read one config.
        const auto& sd_c = heat::sedimentFor(ctx, HeatElement::link(cellLink(c)));
        const double vol_w = vol_ft3 * ucf::FT3_TO_M3_EXACT;
        const double vol_b = bed_m2 * sd_c.bed_thickness;
        const double q_exch = heat::bedExchangeQ(sd_c, bed_m2);
        if (!(q_exch > 0.0) || !(vol_b > 0.0))
            continue;

        for (std::size_t sp = 0; sp < une; ++sp) {
            double& cw = state_.cell_phi[sp * unc + c];
            double& cb = bed.cell_conc[sp * unc + c];
            const heat::SolutePairStep st = heat::exchangePair(cw, cb, vol_w, vol_b, q_exch, dt);
            cw += st.dc_w;
            cb += st.dc_b;
        }
    }
}

/**
 * @brief Apply per-cell/channel-bed and node atmospheric heat to represented thermal
 * inventories.
 * @param[in,out] ctx Enabled thermal/radiative/sediment configuration, completed node geometry
 * and weather/bed stores; refreshes solar forcing and may resize/reseed cell bed state.
 * @param[in] dt Positive finite accepted routing seconds; no thermal row/nonpositive/NaN or no
 * enabled flux returns.
 * @note Cell free surface only for open sections; viable bed pair jointly solves water/bed,
 * otherwise atmosphere acts alone. Mesh-contact links skipped. Nodes use represented volume and
 * native surface area; all heat calculations convert to SI with degC increments. No
 * post-flux[-50,100] clamp here. No water/clock/global-ledger advance; allocations/dependencies
 * can leave partial changes. Exclusive phase.
 */
void ArdEngine::applyHeatFluxes(SimulationContext& ctx, double dt) {
    if (temp_row_ < 0 || !(dt > 0.0))
        return;
    const bool bed_on = heat::bedExchangeEnabled(ctx);
    const bool any =
        ctx.heat_config.surface_exchange || ctx.heat_config.radiative_exchange || bed_on;
    if (!any)
        return;

    // H6b-ARD: per-CELL bed slices, 1:1 — the reference's own element
    // mapping (BedZoneData.hpp). Seeded once, at the bed's configured
    // initial temperature, NOT the water's (BedExchange.cpp's reasoning).
    double t_gr = 0.0;
    if (bed_on) {
        auto& bed = ctx.bed_state;
        const int ncells = mesh_.n_cells();
        if (bed.cell_temp.size() != static_cast<std::size_t>(ncells) || !bed.cells_seeded) {
            const auto& sd = ctx.heat_config.sediment;
            bed.resizeCells(ncells, bed.cell_n_species,
                            sd.has_initial_temp ? sd.initial_temp : sd.ground_temp);
        }
        t_gr = heat::groundTemperature(ctx);
    }

    // H6a: resolve this step's Jin and cloud fraction before any flux call.
    // Each of the four bindings does this in its own prologue — they run on
    // two different clocks, so no single upstream call site covers all of
    // them (SolarRadiation.hpp).
    heat::updateSolarForcing(ctx, dt);

    const double rho = ctx.options.water_density;
    const double cp = ctx.options.water_specific_heat;

    // The met forcing and wind-function coefficients that used to be
    // extracted here moved inside the shared evaluators with D-H5e; this
    // function no longer needs to know which parameters a flux family reads.

    /// Net flux OUT of the water, W/m2. Delegates to the shared
    /// composition (D-H5e) rather than re-summing the modules here: a
    /// hand-rolled copy is how the LEGACY node/link path came to relax each
    /// module separately, and a fifth flux family must not need editing in
    /// four places.
    // PE1: a CELL resolves to its PARENT LINK for attribute lookup (D-PE1).
    // Cells deliberately do not get their own attribute row: shading does
    // not vary within one conduit in any data a modeller can supply, and a
    // per-cell table would be one nothing could fill.
    const auto flux_out = [&](const HeatElement& e, double t_w) {
        return heat::netFluxOut(ctx, e, t_w);
    };

    // ---- Cells ----------------------------------------------------------
    const auto tr = static_cast<std::size_t>(temp_row_);
    const auto unc = static_cast<std::size_t>(mesh_.n_cells());
    for (std::size_t c = 0; c < unc; ++c) {
        const int mesh_link = cellLink(c);
        if (mesh_link >= 0 && std::size_t(mesh_link) < ctx.heat_state.mesh_contact_link.size() &&
            ctx.heat_state.mesh_contact_link[mesh_link])
            continue;
        const auto gi = static_cast<std::size_t>(mesh_.cell_geom[c]);
        if (gi >= mesh_.geom.size())
            continue;
        const auto& g = mesh_.geom[gi];
        const double area_x = state_.cell_a[c];
        if (!(area_x > 0.0))
            continue;
        const double vol_ft3 = area_x * mesh_.cell_dx[c];
        if (!(vol_ft3 > 0.0))
            continue;

        const double h = fv::kernels::depthOfArea(g, area_x);
        if (!(h > 0.0))
            continue;

        // H6b-ARD: a CLOSED cell has no free surface but it does have a
        // bed, so `is_open` gates the surface AREA rather than the whole
        // iteration — the same restructure the LEGACY link loop took, for
        // the same full-pipe reason.
        double surf_m2 = 0.0;
        if (g.is_open) {
            const double width = fv::kernels::widthOfDepth(g, h);
            if (width > 0.0)
                surf_m2 = width * mesh_.cell_dx[c] * ucf::FT2_TO_M2_EXACT;
        }

        const double t_w = state_.cell_phi[tr * unc + c];
        const HeatElement ce = HeatElement::link(cellLink(c));

        // H6b-ARD: the bed is a second body — the pair is relaxed
        // SIMULTANEOUSLY, never sequentially (D-H5e; BedExchange.hpp).
        // Contact area per cell: wetted perimeter x dx = (A/R) x dx, with
        // barrels already inside `area_x` via barrel_scale and R identical
        // per barrel, so A_total/R = n x per-barrel perimeter, exactly the
        // link derivation one level up.
        if (bed_on && c < ctx.bed_state.cell_temp.size()) {
            const double rh = fv::kernels::hydRadOfDepth(g, h);
            const double bed_m2 =
                (rh > 0.0) ? (area_x / rh) * mesh_.cell_dx[c] * ucf::FT2_TO_M2_EXACT : 0.0;
            // PE2: the parent link's bed attributes and boundary.
            const auto& sd_c = heat::sedimentFor(ctx, ce);
            const heat::BedCoupling bc = heat::bedCouplingFromContact(
                ctx, sd_c, bed_m2, vol_ft3, heat::groundTempFor(ctx, sd_c, t_gr));
            if (bc.viable()) {
                const heat::PairStep ps =
                    heat::relaxPair(bc, t_w, ctx.bed_state.cell_temp[c], flux_out(ce, t_w),
                                    flux_out(ce, t_w + heat::kProbeC), heat::kProbeC, surf_m2, dt);
                state_.cell_phi[tr * unc + c] += ps.dt_w;
                ctx.bed_state.cell_temp[c] += ps.dt_b;
                continue;
            }
        }
        if (!(surf_m2 > 0.0))
            continue;

        // D-H5d's integrator, not forward Euler. This site shipped as the
        // explicit step `-J·A·dt/(ρ cp V)` while the plan's §6.3 recorded it
        // as already correct — the SUMMING was correct (both modules through
        // netFluxOut), the STEPPING was not, and a draining cell's thin film
        // is exactly the regime whose k·dt explodes the explicit form
        // (SurfaceExchange.hpp). Found while reading for H6b (§3 of its
        // handoff); fixed here with the same relaxT the other bindings use.
        state_.cell_phi[tr * unc + c] +=
            heat::relaxT(flux_out(ce, t_w), flux_out(ce, t_w + heat::kProbeC), heat::kProbeC,
                         surf_m2, vol_ft3 * ucf::FT3_TO_M3_EXACT, dt, rho, cp);
    }

    // ---- Node stores ----------------------------------------------------
    const int unit_sys = ucf::getUnitSystem(static_cast<int>(ctx.options.flow_units));
    const auto uns = static_cast<std::size_t>(state_.n_species);
    const int nn = std::min(ctx.n_nodes(), static_cast<int>(node_vol_.size()));
    for (int nd = 0; nd < nn; ++nd) {
        const auto und = static_cast<std::size_t>(nd);
        const double vol_ft3 = node_vol_[und];
        if (!(vol_ft3 > 0.0))
            continue;
        const double area_ft2 = node::getSurfArea(ctx.nodes, nd, ctx.nodes.depth[und], &ctx.tables,
                                                  unit_sys, &ctx.node_subtypes);
        if (!(area_ft2 > 0.0))
            continue; // junctions have none

        const double t_w = node_mass_[und * uns + tr] / vol_ft3;
        const HeatElement ne = HeatElement::node(nd);
        // relaxT, same as the cell loop above — the node stores had the same
        // explicit step and the same thin-volume failure mode.
        const double dT = heat::relaxT(flux_out(ne, t_w), flux_out(ne, t_w + heat::kProbeC),
                                       heat::kProbeC, area_ft2 * ucf::FT2_TO_M2_EXACT,
                                       vol_ft3 * ucf::FT3_TO_M3_EXACT, dt, rho, cp);
        // The store carries MASS (conc x volume), so a temperature
        // change of dT is a mass change of dT x volume.
        node_mass_[und * uns + tr] += dT * vol_ft3;
    }
}

// ===========================================================================
// publish — cell state → legacy link/node arrays
// ===========================================================================

/**
 * @brief Publish represented conduit means, node concentrations and structure donor family
 * values.
 * @param[in,out] ctx Matching public pollutant/native/age/thermal arrays; may resize/reset MSX
 * arrays when shape differs. Pollutant arrays/counts and optional scalar extents prepared by
 * init.
 * @note Conduit means weighted by native cell volume; tiny pool concentration0 except thermal
 * value retained unless water>one litre. Node concentrations from stored mass/water, same
 * thermal threshold. A WALL species' link value is the length-weighted mean density of the
 * conduit's cells; its node and structure entries are the held state and are left alone.
 * Structures copy signed-flow donor node values, even at zero flow selecting
 * node1. Does not copy current pollutant values to old histories or advance clocks. Allocation
 * can leave partial publication; exclusive completed owner/context, no separate mass ledger
 * booking.
 */
void ArdEngine::publish(SimulationContext& ctx) {
    const int ns = state_.n_species;
    const int np = ctx.n_pollutants();
    const int na = (age_row_ >= 0) ? 1 : 0;
    const int nt = (temp_row_ >= 0) ? 1 : 0;
    // MSX rows (0 when no reactions component). BOTH reserved rows must be
    // subtracted: with only `- na`, a heat deck would report one MSX row too
    // many and the else-branches below would index msx_*_conc out of range.
    const int nm = ns - np - na - nt;
    const auto uns = static_cast<std::size_t>(ns);
    const auto unp = static_cast<std::size_t>(np);
    const auto unm = static_cast<std::size_t>(nm > 0 ? nm : 0);
    const auto unc = static_cast<std::size_t>(mesh_.n_cells());

    // E4/R6: MSX rows publish into the R4 element-state arrays
    // ([element * nm + m]) so reporting and the C API read one place under
    // either engine. Sized here (NOT via the legacy binding's ensure, whose
    // R4b warning does not apply — species ARE transported under ARD).
    auto& rx = ctx.reactions;
    if (nm > 0) {
        const auto want_l = static_cast<std::size_t>(ctx.n_links()) * unm;
        const auto want_n = static_cast<std::size_t>(ctx.n_nodes()) * unm;
        if (rx.msx_link_conc.size() != want_l)
            rx.msx_link_conc.assign(want_l, 0.0);
        if (rx.msx_node_conc.size() != want_n)
            rx.msx_node_conc.assign(want_n, 0.0);
    }

    for (int r = 0; r < static_cast<int>(mesh_.conduit_link.size()); ++r) {
        const auto ur = static_cast<std::size_t>(r);
        const int link = mesh_.conduit_link[ur];
        if (link < 0 || link >= ctx.n_links())
            continue;
        const int b = mesh_.conduit_cell_begin[ur];
        const int n = mesh_.conduit_cell_count[ur];
        for (int s = 0; s < ns; ++s) {
            const auto sb = static_cast<std::size_t>(s);
            double m = 0.0, vol = 0.0;
            if (attachedRow(ctx, s)) {
                // Cell shares of the reference wall go with length, so this mean
                // times the conduit's reference area is the attached inventory.
                for (int i = 0; i < n; ++i) {
                    const auto uc = static_cast<std::size_t>(b + i);
                    m += mesh_.cell_dx[uc] *
                         cell_attached_[static_cast<std::size_t>(s - np) * unc + uc];
                    vol += mesh_.cell_dx[uc];
                }
                rx.msx_link_conc[static_cast<std::size_t>(link) * unm +
                                 static_cast<std::size_t>(s - np)] = m / vol;
                continue;
            }
            for (int i = 0; i < n; ++i) {
                const auto uc = static_cast<std::size_t>(b + i);
                const double dv = state_.cell_a[uc] * mesh_.cell_dx[uc];
                m += dv * state_.cell_phi[sb * unc + uc];
                vol += dv;
            }
            const double conc = (vol > 1.0e-12) ? m / vol : 0.0;
            if (s == age_row_) {
                if (static_cast<std::size_t>(link) < ctx.water_age_state.link_age.size())
                    ctx.water_age_state.link_age[static_cast<std::size_t>(link)] = conc;
            } else if (s == temp_row_) {
                // H4: temperature publishes into heat_state, which is where
                // the snapshot builder reads it from REGARDLESS of engine —
                // so the .out column is fed by whichever engine is active.
                // Without this branch the row would fall through to the MSX
                // else and write past msx_link_conc.
                //
                // Below legacy's ZeroVolume the quotient is residue over
                // residue (a draining conduit published 6e+117 degC from
                // exactly this line) — HOLD the last real reading instead,
                // which is H1's carried-temperature convention for dry
                // elements and what the LEGACY engine does on this deck.
                if (static_cast<std::size_t>(link) < ctx.heat_state.link_temp.size() &&
                    vol > kZeroVolumeFt3)
                    ctx.heat_state.link_temp[static_cast<std::size_t>(link)] = conc;
            } else if (s < np) {
                ctx.links.conc[static_cast<std::size_t>(link) * unp + sb] = conc;
            } else {
                rx.msx_link_conc[static_cast<std::size_t>(link) * unm +
                                 static_cast<std::size_t>(s - np)] = conc;
            }
        }
    }

    const int nn = std::min(ctx.n_nodes(), static_cast<int>(node_vol_.size()));
    for (int nd = 0; nd < nn; ++nd) {
        const auto und = static_cast<std::size_t>(nd);
        const double vol = node_vol_[und];
        int donor = -1;
        if (und < mesh_.node_kind.size() && mesh_.node_kind[und] == fv::kNodeVirtual &&
            und < mesh_.node_vj_face.size()) {
            const int face = mesh_.node_vj_face[und];
            if (face >= 0)
                donor = face_q_[face] >= 0 ? mesh_.face_cl[face] : mesh_.face_cr[face];
        }
        for (int s = 0; s < ns; ++s) {
            if (attachedRow(ctx, s))
                continue;
            const double conc =
                donor >= 0
                    ? state_.cell_phi[static_cast<std::size_t>(s) * unc + donor]
                    : ((vol > 1.0e-12) ? node_mass_[und * uns + static_cast<std::size_t>(s)] / vol
                                       : 0.0);
            if (s == age_row_) {
                if (und < ctx.water_age_state.node_age.size())
                    ctx.water_age_state.node_age[und] = conc;
            } else if (s == temp_row_) {
                // The link loop's ZeroVolume hold, node-store edition — the
                // same deck read 2.8e+36 degC at an outfall store here.
                if (und < ctx.heat_state.node_temp.size() && (donor >= 0 || vol > kZeroVolumeFt3))
                    ctx.heat_state.node_temp[und] = conc;
            } else if (s < np) {
                ctx.nodes.conc[und * unp + static_cast<std::size_t>(s)] = conc;
            } else {
                rx.msx_node_conc[und * unm + static_cast<std::size_t>(s - np)] = conc;
            }
        }
    }

    // Structure links (E2) report the donor node's published concentration —
    // the zero-volume passthrough convention (matches legacy, which sets a
    // structure's quality from its upstream node). E4/R6: MSX rows too.
    const int n_struct = static_cast<int>(mesh_.struct_link.size());
    for (int i = 0; i < n_struct; ++i) {
        const auto ui = static_cast<std::size_t>(i);
        const int link = mesh_.struct_link[ui];
        if (link < 0 || link >= ctx.n_links())
            continue;
        const double q = ctx.links.flow[static_cast<std::size_t>(link)];
        const int donor_n = (q >= 0.0) ? mesh_.struct_n1[ui] : mesh_.struct_n2[ui];
        if (donor_n < 0 || donor_n >= nn)
            continue;
        const auto ud = static_cast<std::size_t>(donor_n);
        for (int s = 0; s < np; ++s)
            ctx.links.conc[static_cast<std::size_t>(link) * unp + static_cast<std::size_t>(s)] =
                ctx.nodes.conc[ud * unp + static_cast<std::size_t>(s)];
        for (int m2 = 0; m2 < nm; ++m2) {
            if (attachedRow(ctx, np + m2))
                continue;
            rx.msx_link_conc[static_cast<std::size_t>(link) * unm + static_cast<std::size_t>(m2)] =
                rx.msx_node_conc[ud * unm + static_cast<std::size_t>(m2)];
        }
        if (age_row_ >= 0 && static_cast<std::size_t>(link) < ctx.water_age_state.link_age.size() &&
            ud < ctx.water_age_state.node_age.size())
            ctx.water_age_state.link_age[static_cast<std::size_t>(link)] =
                ctx.water_age_state.node_age[ud];
        // H4: a regulator carries its donor node's temperature for the same
        // reason it carries its age — it stores nothing, so there is no
        // mixed value of its own.
        if (temp_row_ >= 0 && static_cast<std::size_t>(link) < ctx.heat_state.link_temp.size() &&
            ud < ctx.heat_state.node_temp.size())
            ctx.heat_state.link_temp[static_cast<std::size_t>(link)] = ctx.heat_state.node_temp[ud];
    }
}

// ===========================================================================
// totalMass — conservation ledger for the unit gates
// ===========================================================================

/**
 * @brief Sum represented inventory over cells and physical node stores for every carried row.
 * A WALL species' row is zero: its inventory is density times reactionWallArea, not in the water.
 * @param[in] ctx Unused context retained for diagnostics interface.
 * @return Owning total-row vector of concentration*ft3 inventories, age s*ft3, temperature
 * degC*ft3; no litre/user-mass or heat-capacity conversion. No physical/clock mutation, array
 * validation or implicit initialization. Allocation can throw; stable matching owned state
 * required.
 */
std::vector<double> ArdEngine::totalMass(const SimulationContext& ctx) const {
    (void)ctx;
    const int ns = state_.n_species;
    const auto uns = static_cast<std::size_t>(ns);
    const auto unc = static_cast<std::size_t>(mesh_.n_cells());
    std::vector<double> total(uns, 0.0);
    for (int s = 0; s < ns; ++s) {
        const auto sb = static_cast<std::size_t>(s);
        double m = 0.0;
        for (std::size_t c = 0; c < unc; ++c)
            m += state_.cell_a[c] * mesh_.cell_dx[c] * state_.cell_phi[sb * unc + c];
        for (std::size_t nd = 0; nd < node_vol_.size(); ++nd)
            m += node_mass_[nd * uns + sb];
        total[sb] = m;
    }
    return total;
}

} // namespace openswmm::transport

namespace openswmm::transport {
namespace {
/**
 * @brief Archive only fixed-size persistent finite-volume numerical arrays.
 * @tparam A Completed-source archive implementation supporting fixed vectors.
 * @tparam S Compatible network state type with required cell/node/scalar members.
 * @param[in,out] a Read/write archive, fixed extents already configured by initialized matching
 * mesh.
 * @param[in,out] s State fields serialized/restored; may be partially changed on archive
 * failure.
 * @note Excludes topology, dimensions, scratch, owner receipt vectors and context. No validation
 * in this helper; staging caller validates numerical values after read, no rollback or clock
 * mutation.
 */
template <class A, class S> void ardRestartFields(A& a, S& s) {
    a.fixed(s.cell_a, s.cell_q, s.cell_h, s.node_volume, s.node_head, s.node_surf_area,
            s.node_overflow, s.node_overflow_vol, s.cell_phi);
}
}
/**
 * @brief Export completed ARD numerical state without serializing live diagnostic writer.
 * @return Owning bytes with ready flag, fixed state arrays, node mass/volume, face flux and
 * warnings/latch.
 * @throws std::runtime_error Active detailed output cannot continue from checkpoint;
 * archive/allocation failures propagate. Does not validate finite values on save or serialize
 * mesh/options/source row mappings, context inventory, engine clock or scratch; retain matching
 * completed source separately. Stable owner required.
 */
std::string ArdEngine::checkpointState() const {
    if (detail_active_)
        throw std::runtime_error("ARD detailed output cannot continue from a checkpoint.");
    detail::CompletedSourceArchive a;
    auto ready = initialized_;
    a(ready);
    if (ready) {
        auto state = state_;
        auto mass = node_mass_, volume = node_vol_, flux = face_q_;
        auto warnings = warnings_;
        auto warned = warned_cfl_clamp_;
        ardRestartFields(a, state);
        a(mass, volume, flux, warnings, warned);
        if (!cell_attached_.empty()) {
            auto attached = cell_attached_;
            a(attached);
        }
    }
    return a.bytes();
}
/**
 * @brief Decode completed ARD state into a fresh staging owner against compatible context.
 * @param[in] bytes Archive from checkpointState with matching source/configuration/dimensions.
 * @param[in,out] ctx Matching completed native geometry/quality/options; ready snapshot calls
 * init, which may reseed public scalar/native stores before fixed numerical state replacement.
 * @throws std::runtime_error Detail path configured, init failure, archive/trailing extent
 * error, nonfinite stored numerical values or negative node volume. Other
 * allocations/dependencies propagate.
 * @note Decode mutates staging owner/context before validation, no rollback. Does not reject all
 * negative cell area/concentration values. False-ready snapshot leaves existing owner untouched,
 * so caller must use fresh staging owner and install only after broader physical/output
 * validation. No engine clock advance.
 */
void ArdEngine::restoreCheckpointState(const std::string& bytes, SimulationContext& ctx) {
    detail::CompletedSourceArchive a(bytes);
    bool ready = false;
    a(ready);
    if (ready) {
        if (!ctx.ard_config.detailed_output_path.empty() || !init(ctx))
            throw std::runtime_error("Cannot initialize staged ARD checkpoint transport.");
        ardRestartFields(a, state_);
        a.fixed(node_mass_, node_vol_, face_q_);
        a(warnings_, warned_cfl_clamp_);
        if (!cell_attached_.empty())
            a.fixed(cell_attached_);
        for (const auto* v : {&state_.cell_a, &state_.cell_q, &state_.cell_h, &state_.node_volume,
                              &state_.node_head, &state_.node_surf_area, &state_.node_overflow,
                              &state_.node_overflow_vol, &state_.cell_phi, &node_mass_, &node_vol_,
                              &face_q_, &cell_attached_})
            for (double value : *v)
                if (!std::isfinite(value))
                    throw std::runtime_error("Nonfinite ARD checkpoint state.");
        for (double value : node_vol_)
            if (value < 0)
                throw std::runtime_error("Negative ARD checkpoint volume.");
    }
    a.finish();
}
}

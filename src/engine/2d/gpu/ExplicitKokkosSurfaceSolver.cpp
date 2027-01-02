/**
 * @file      ExplicitKokkosSurfaceSolver.cpp
 * @brief     Kokkos port of the explicit local-inertial LTS marcher.
 *
 * @details Numerics are the serial ExplicitInertialSolver's, kernel for
 *          kernel — the scalar bodies come from InertialKernels.hpp /
 *          VfrClosure.hpp compiled with OPENSWMM_KERNEL_FN =
 *          KOKKOS_INLINE_FUNCTION (single source). See the header for the
 *          loop-structure mapping and the determinism contract.
 *
 * @see ExplicitInertialSolver.cpp (serial reference), ExplicitKokkosSurfaceSolver.hpp
 * @ingroup engine_2d_gpu
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <Kokkos_Core.hpp>

// Single-source scalar kernels, device-annotated for this TU.
#define OPENSWMM_KERNEL_FN KOKKOS_INLINE_FUNCTION

#include "ExplicitKokkosSurfaceSolver.hpp"
// Relative, not "core/FileIO.hpp": this TU is also compiled into the STANDALONE
// GPU plugin targets (openswmm_gpu_omp / _cuda), whose include path is only
// ../solver and ../data — src/engine is not on it. Matches how every other
// engine header is reached from this file (../data/MeshData.hpp, etc.).
#include "../../core/FileIO.hpp" // issue #7: UTF-8 paths on Windows
#include "../../hydrology/InfiltrationKernels.hpp"

#include <algorithm>
#include <limits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <numeric>

#include "KokkosPerfCounters.hpp"
#include "KokkosSourceKernels.hpp"
#include "KokkosSpeciesKernels.hpp"
#include <stdexcept>
#include "../data/MeshData.hpp"
#include "../data/SolverOptions2D.hpp"
#include "../data/SurfaceStateData.hpp"
#include "../data/BoundaryData.hpp"
#include "../coupling/NodeCoupling.hpp" // CouplingPoint
#include "../coupling/PondModel.hpp"
#include "../solver/InertialKernels.hpp"
#include "../solver/MomentumPhysics2D.hpp"
#include "../solver/DiffusiveKernels.hpp"
#include "../solver/SweKernels.hpp"
#include "../solver/SurfaceCapabilities.hpp"
#include "../../data/NodeData.hpp"
#include "../../data/ReactionData.hpp"
#include "../../transport/components/ReactionModule/ReactionExplicitKernel.hpp"

namespace openswmm::twoD::gpu {

/// The cell volume ↔ free-surface closure on the device: the triangle relation, or the quad
/// two-plane relation for a four-vertex cell under VFR. Same dispatch as inertial::cellEtaDepth
/// and inertial::cellVolumeFromEta.
struct CellClosure {
    DView area, cz, vz, quad_z, quad_a;
    IView cvv, nv;
    bool vfr, quads;
    double mwf;

    /// Volume → (η, depth) for cell i.
    KOKKOS_INLINE_FUNCTION void etaDepth(int i, double V, double& eta, double& depth) const {
        if (vfr && quads && nv(i) == 4) {
            inertial::etaDepthQuadScalar(area(i), cz(i), &quad_z(i * kQuadVfrZ), quad_a(i * 2),
                                         quad_a(i * 2 + 1), true, mwf, V, eta, depth);
            return;
        }
        inertial::etaDepthScalar(area(i), cz(i), vz(cvv(i * kMaxCellVerts + 0)),
                                 vz(cvv(i * kMaxCellVerts + 1)), vz(cvv(i * kMaxCellVerts + 2)),
                                 vfr, mwf, V, eta, depth);
    }
    /// Free surface → volume for cell i.
    KOKKOS_INLINE_FUNCTION double volumeFromEta(int i, double eta) const {
        if (quads && nv(i) == 4)
            return inertial::volumeFromEtaQuadScalar(area(i), cz(i), &quad_z(i * kQuadVfrZ),
                                                     quad_a(i * 2), quad_a(i * 2 + 1), vfr, mwf,
                                                     eta);
        return inertial::volumeFromEtaScalar(area(i), cz(i), vz(cvv(i * kMaxCellVerts + 0)),
                                             vz(cvv(i * kMaxCellVerts + 1)),
                                             vz(cvv(i * kMaxCellVerts + 2)), vfr, mwf, eta);
    }
};

/// The cells that must be active by themselves; as a reduction, also their count.
struct SeedCells {
    IView active, seed, pin, flips;
    DView depth, coup;
    double h_on, h_off;
    bool all_cells;

    KOKKOS_INLINE_FUNCTION void operator()(int i) const {
        const double thresh = active(i) ? h_off : h_on;
        seed(i) = (all_cells || depth(i) >= thresh || coup(i) != 0.0 || pin(i)) ? 1 : 0;
        if (i == 0)
            flips(0) = 0; // counted by the halo pass, read by the tier pass
    }
    KOKKOS_INLINE_FUNCTION void operator()(int i, int& n) const {
        (*this)(i);
        n += seed(i);
    }
};

/// The LTS tier of each active cell from its own step against the rebuild's base; a coupled or
/// pinned cell stays on tier zero. The reduction returns the shortest base the assigned tiers
/// allow, and how many cells changed activity (flips, counted by the halo pass) or tier since the
/// last rebuild.
struct TierAssign {
    IView active, pin, tier, flips;
    DView dtcell, coup;
    double tier_base;
    int K, tier_cap;

    KOKKOS_INLINE_FUNCTION void operator()(int i, double& mn, int& changed) const {
        if (i == 0)
            changed += flips(0);
        if (!active(i))
            return;
        int tk = 0;
        if (K > 1) {
            const double ratio = dtcell(i) / tier_base;
            if (ratio >= 2.0) {
                // floor(log2(ratio)) exactly, == the CPU marcher's std::ilogb; a
                // truncated std::log2 can round up within an ulp of a power of two.
                const int lg = static_cast<int>(Kokkos::logb(ratio));
                tk = (lg < tier_cap) ? lg : tier_cap;
            }
            if (coup(i) != 0.0 || pin(i))
                tk = 0;
        }
        if (tier(i) != tk) {
            tier(i) = tk;
            ++changed;
        }
        const double own = dtcell(i) / (1 << tk);
        if (own < mn)
            mn = own;
    }
};

CellClosure ExplicitKokkosSurfaceSolver::closure() const {
    return CellClosure{d_tri_area_, d_tri_cz_,
                       d_vz_,       d_quad_z_,
                       d_quad_a_,   d_cell_v_,
                       d_nv_,       opts_->cell_closure == CellClosure2D::VFR,
                       has_quads_,  opts_->vfr_min_wet_frac};
}

SpeciesRows ExplicitKokkosSurfaceSolver::speciesRows() const {
    SpeciesRows r;
    r.mass = d_cmass_;
    r.saccL = d_saccL_;
    r.saccR = d_saccR_;
    r.vol = d_volume_;
    r.rain_conc = d_rain_conc_;
    r.csrc = d_csrc_;
    r.runoff = d_runoff_;
    r.ledger = d_species_ledger_;
    r.binds = d_binds_;
    r.ptr = d_cell_ptr_;
    r.edge = d_cell_edge_;
    r.sign = d_sign_;
    r.tier = d_tier_;
    r.ftier = d_face_tier_;
    r.nv = d_nv_;
    r.ns = ns_;
    r.nt = mesh_ ? mesh_->n_triangles() : 0;
    r.temp_row = species_ ? state_->transport.temp_row : -1;
    r.age_row = species_ ? state_->transport.age_row : -1;
    r.dispersion = species_ ? opts_->dispersion : 0.0;
    r.beta3 = opts_ ? opts_->exchange_beta / 3.0 : 0.0;
    r.beta4 = opts_ ? opts_->exchange_beta / 4.0 : 0.0;
    r.has_csrc = has_csrc_;
    r.has_runoff = has_runoff_;
    return r;
}

namespace {

/// Active-set / tier rebuild cadence in macro cycles (== serial marcher).
constexpr int kRebuildEveryCycles = 4;
/// Doubles per block in the ledger fold's result: infiltration, storage, evaporation, rain.
constexpr int kFoldSlots = 4;
/// Halo depth (rings) under FRONT_REBUILD; == the serial marcher's constant.
constexpr int kFrontHaloRings = 5;

// ---------------------------------------------------------------------------
// Host→device mirroring helpers.
// ---------------------------------------------------------------------------
/**
 * @brief Allocate and populate one execution-space double view from a host vector.
 * @param[in] name Nonnull terminated Kokkos allocation label, copied into std::string.
 * @param[in] v Borrowed contiguous host double values; stable through synchronous deep_copy.
 * @return Ref-counted device view owning v.size() elements with identical values. Empty input
 * yields an empty view; no host pointer is retained. Kokkos must be initialized and not
 * finalizing.
 * @note Allocations/deep-copy failures propagate; this does not synchronize unrelated owner
 * state.
 */
DView devCopy(const char* name, const std::vector<double>& v) {
    DView d(Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string(name)), v.size());
    Kokkos::View<const double*, Kokkos::HostSpace, Kokkos::MemoryTraits<Kokkos::Unmanaged>> h(
        v.data(), v.size());
    Kokkos::deep_copy(d, h);
    return d;
}

/**
 * @brief Allocate and populate one execution-space int view from a host vector.
 * @param[in] name Nonnull terminated Kokkos allocation label, copied into std::string.
 * @param[in] v Borrowed contiguous host int values; stable through synchronous deep_copy.
 * @return Ref-counted device view owning v.size() elements with identical values. Empty input
 * yields an empty view; no host pointer is retained. Kokkos must be initialized and not
 * finalizing.
 * @note Allocations/deep-copy failures propagate; this does not synchronize unrelated owner
 * state.
 */
IView devCopy(const char* name, const std::vector<int>& v) {
    IView d(Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string(name)), v.size());
    Kokkos::View<const int*, Kokkos::HostSpace, Kokkos::MemoryTraits<Kokkos::Unmanaged>> h(
        v.data(), v.size());
    Kokkos::deep_copy(d, h);
    return d;
}

// On a host-resident execution space (OpenMP, Serial) the "device" views live in host
// memory, and Kokkos::deep_copy still runs a parallel kernel and a fence for what is a
// memcpy: ~0.25 ms per 27k-double array on a loaded machine, and the publish does about
// twenty of them per routing step (Bellinge 6 h: 7.4 s of copies, 3.8 s of fills, against
// 3.0 s of face fluxes). Copy and fill directly there; a real device space keeps deep_copy.
constexpr bool kHostResident =
    Kokkos::SpaceAccessibility<Kokkos::HostSpace, ExecSpace::memory_space>::accessible;

/**
 * @brief Refresh an existing device view from a host vector (no realloc).
 *
 * @param[in] d Existing writable execution-space double view, despite const handle reference;
 * its extent must exactly match v.size(). Ownership/shape is unchanged.
 * @param[in] v Borrowed host values, stable through synchronous deep_copy; not retained.
 * @note Replaces device contents, without allocation of the destination or shape validation
 * here. Requires initialized Kokkos and serialized view access; Kokkos failure propagates/aborts
 * per runtime. On a host-resident space this is a memcpy.
 */
void devRefresh(const DView& d, const std::vector<double>& v) {
    if constexpr (kHostResident) {
        if (!v.empty())
            std::memcpy(d.data(), v.data(), v.size() * sizeof(double));
        kperf::count_direct(kperf::Direct::ToDevice, v.size() * sizeof(double), d);
        return;
    }
    Kokkos::View<const double*, Kokkos::HostSpace, Kokkos::MemoryTraits<Kokkos::Unmanaged>> h(
        v.data(), v.size());
    Kokkos::deep_copy(d, h);
}

/// devRefresh for an int view (boundary types), the same direct path on a host-resident space.
void devRefresh(const IView& d, const std::vector<int>& v) {
    if constexpr (kHostResident) {
        if (!v.empty())
            std::memcpy(d.data(), v.data(), v.size() * sizeof(int));
        kperf::count_direct(kperf::Direct::ToDevice, v.size() * sizeof(int), d);
        return;
    }
    Kokkos::View<const int*, Kokkos::HostSpace, Kokkos::MemoryTraits<Kokkos::Unmanaged>> h(
        v.data(), v.size());
    Kokkos::deep_copy(d, h);
}

/**
 * @brief Upload a host forcing array only when it changed since its last upload (plan S1).
 *
 * @param[in] d The device view the array mirrors.
 * @param[in] v The host array as the router holds it now.
 * @param[in,out] shadow The copy uploaded last; replaced when v differs.
 * @note The router rewrites rain and evaporation on a 30 s cadence, infiltration on INFIL_STEP
 * and the coupling forcing every window, so most windows change two or three of the four arrays
 * not at all. The compare is bitwise (an unchanged array costs one memcmp and crosses nothing;
 * -0.0 against 0.0 re-uploads), so the device holds the same bits either way. Compared against a
 * host-side epoch, the shadow cannot miss a writer; its cost per unchanged array is one read of
 * the array, the same as the copy it replaces on a host-resident space.
 */
void devRefreshIfChanged(const DView& d, const std::vector<double>& v,
                         std::vector<double>& shadow) {
    if (shadow.size() == v.size() &&
        (v.empty() || std::memcmp(shadow.data(), v.data(), v.size() * sizeof(double)) == 0))
        return;
    shadow = v;
    devRefresh(d, v);
}

/**
 * @brief Upload a forcing array when its writer has announced a change (SurfaceStateData epochs).
 * @note An unchanged counter costs nothing: no read of the array, which on a mesh of a few hundred
 * thousand cells cost more per window than the copy it saved. A changed counter still goes
 * through the bitwise compare. Under OPENSWMM_2D_POISON_STALE (tests) an array that changed
 * without its counter is an error.
 */
void refreshForcing(const DView& d, const std::vector<double>& v, std::vector<double>& shadow,
                    std::uint64_t epoch, std::uint64_t& seen, bool verify, const char* name) {
    if (epoch == seen && shadow.size() == v.size()) {
        if (verify && !v.empty() &&
            std::memcmp(shadow.data(), v.data(), v.size() * sizeof(double)) != 0)
            throw std::runtime_error(std::string("2D device forcing changed without its epoch: ") +
                                     name);
        return;
    }
    devRefreshIfChanged(d, v, shadow);
    seen = epoch;
}

/**
 * @brief Copy a device view back into a host vector.
 *
 * @param[in,out] v Existing writable host vector, sized exactly to d.extent(0), stable during
 * copy.
 * @param[in] d Readable execution-space double view, not modified.
 * @note Copies synchronously through an unmanaged HostSpace view; never resizes v or retains its
 * address. Caller serializes device/host owner access. Kokkos failure propagates/aborts per
 * runtime. On a host-resident space this is a memcpy; the caller's fence has already completed
 * the kernels that wrote d.
 */
void hostRefresh(std::vector<double>& v, const DView& d) {
    if constexpr (kHostResident) {
        if (!v.empty())
            std::memcpy(v.data(), d.data(), v.size() * sizeof(double));
        kperf::count_direct(kperf::Direct::ToHost, v.size() * sizeof(double), d);
        return;
    }
    Kokkos::View<double*, Kokkos::HostSpace, Kokkos::MemoryTraits<Kokkos::Unmanaged>> h(v.data(),
                                                                                        v.size());
    Kokkos::deep_copy(h, d);
}

/**
 * @brief Zero an execution-space double view.
 * @param[in] d Writable view; on a host-resident space a plain fill, otherwise deep_copy(d, 0).
 */
void zeroFill(const DView& d) {
    if constexpr (kHostResident) {
        std::fill_n(d.data(), d.extent(0), 0.0);
        kperf::count_direct(kperf::Direct::Fill, d.extent(0) * sizeof(double), d);
    } else {
        Kokkos::deep_copy(d, 0.0);
    }
}

/**
 * @brief Upload a window packet (plan S7): the pinned host buffer into its device buffer.
 * @note Asynchronous on the solver's execution space instance on a device backend, so the unpack
 * kernel queued after it waits for the bytes and the host does not; a memcpy on a host-resident
 * space. The host buffer is rewritten at the next window only, long after the copy completed.
 */
void packetToDevice(const DView& d, const PinnedView& h) {
    if (d.extent(0) == 0)
        return;
    if constexpr (kHostResident) {
        std::memcpy(d.data(), h.data(), d.extent(0) * sizeof(double));
        kperf::count_direct(kperf::Direct::ToDevice, d.extent(0) * sizeof(double), d);
    } else {
        Kokkos::deep_copy(ExecSpace(), d, h);
    }
}

/// Download a window packet: the device buffer into its pinned host buffer, complete on return.
void packetToHost(const PinnedView& h, const DView& d) {
    if (d.extent(0) == 0)
        return;
    if constexpr (kHostResident) {
        std::memcpy(h.data(), d.data(), d.extent(0) * sizeof(double));
        kperf::count_direct(kperf::Direct::ToHost, d.extent(0) * sizeof(double), d);
    } else {
        Kokkos::deep_copy(h, d); // fences before and after: the packed bytes are on the host
    }
}

/**
 * @brief FULL_SWE finite-range test of one cell state: the face kernel's pressure and kinetic
 * fluxes must be finite for it (the serial marcher's scan, ExplicitInertialSolver).
 * @note Evaluated by every kernel that writes a cell, which records the cell in d_ctrl_(0);
 * pollControl() raises the error once per macro cycle. A failure is therefore reported at most
 * one cycle after the firing that would have refused it, and names the lowest cell found out of
 * range by then (plan D3).
 */
KOKKOS_INLINE_FUNCTION bool sweOutOfRange(double h, double eta, double qx, double qy, double dry) {
    return !(h >= 0) || !Kokkos::isfinite(eta) || !Kokkos::isfinite(qx) || !Kokkos::isfinite(qy) ||
           !Kokkos::isfinite(.5 * swe::kGravity * h * h) ||
           (h > dry && !Kokkos::isfinite((qx / h) * qx + (qy / h) * qy));
}

// ---------------------------------------------------------------------------
// Device twins of the small host-only helpers (bodies copied verbatim from
// SurfaceFluxCalculator.cpp / NodeCoupling.cpp — bit-identical math).
// ---------------------------------------------------------------------------
constexpr double kOrificeHEps = 0.02; // == NodeCoupling.cpp ORIFICE_H_EPS

/**
 * @brief Evaluate the device regularized square-root head law.
 * @param[in] a Finite nonnegative absolute head difference m.
 * @return sqrt(a) above 0.02 m, otherwise a C1 quadratic matching the value/slope at that
 * threshold. No validation, allocation or owner mutation; negative/nonfinite inputs are outside
 * the contract.
 */
KOKKOS_INLINE_FUNCTION double devOrificePhi(double a) {
    if (a >= kOrificeHEps)
        return std::sqrt(a);
    const double inv_sqrt_e = 1.0 / std::sqrt(kOrificeHEps);
    return (1.5 * inv_sqrt_e) * a - (0.5 * inv_sqrt_e / kOrificeHEps) * a * a;
}

/**
 * @brief Evaluate signed device orifice flow using the regularized root.
 * @param[in] dh Finite signed surface-minus-node head m.
 * @param[in] cd Finite nonnegative discharge coefficient.
 * @param[in] area Finite nonnegative effective aperture m2.
 * @return Signed m3/s, positive along dh; zero for |dh|<1e-12 m. No crown/wetness/source-budget
 * validation or reservation occurs. Allocation-free device helper.
 */
KOKKOS_INLINE_FUNCTION double devOrificeFlow(double dh, double cd, double area) {
    const double a = std::fabs(dh);
    if (a < 1.0e-12)
        return 0.0;
    const double sign = (dh > 0.0) ? 1.0 : -1.0;
    return sign * cd * area * std::sqrt(2.0 * inertial::kGravity) * devOrificePhi(a);
}

/**
 * @brief Interpolate the device opening area across the crown transition.
 * @param[in] h_max Higher driving head m.
 * @param[in] z_ground Crown transition elevation m in the same datum.
 * @param[in] A_inlet Finite inlet area m2 below the transition.
 * @param[in] A_manhole Finite full manhole area m2 at/above z_ground+0.05 m.
 * @return Linear area ramp across 0.05 m, with fixed endpoint areas. The unnamed full_depth
 * argument is unused. No validation, allocation or owner change occurs.
 */
KOKKOS_INLINE_FUNCTION double devEffectiveArea(double h_max, double z_ground, double /*full_depth*/,
                                               double A_inlet, double A_manhole) {
    if (h_max < z_ground)
        return A_inlet;
    const double d_trans = 0.05;
    const double frac = (h_max - z_ground) / d_trans < 1.0 ? (h_max - z_ground) / d_trans : 1.0;
    return A_inlet + frac * (A_manhole - A_inlet);
}

/**
 * @brief Apply the device source-side Hermite wetness ramp.
 * @param[in] d Finite source water depth m.
 * @param[in] dry_depth Finite positive ramp width m.
 * @return smoothstep(clamp(d/dry_depth,0,1)), dimensionless. No zero/finiteness guards or
 * mutation.
 */
KOKKOS_INLINE_FUNCTION double devWetRamp(double d, double dry_depth) {
    double t = d / dry_depth;
    t = (t < 0.0) ? 0.0 : (t > 1.0 ? 1.0 : t);
    return t * t * (3.0 - 2.0 * t);
}

} // anonymous namespace

#ifdef OPENSWMM_ENABLE_METAL_FACES
namespace {
namespace mw = openswmm::twoD::metal;

template <class V> std::vector<double> hostValues(const V& v) {
    const auto h = Kokkos::create_mirror_view_and_copy(Kokkos::HostSpace(), v);
    std::vector<double> out(h.extent(0));
    for (std::size_t k = 0; k < out.size(); ++k)
        out[k] = static_cast<double>(h(k));
    return out;
}

/// One surface window message (FaceProtocol.hpp): the arrays first, then the header and the op's
/// scalars in front of them.
class WindowMessage {
    std::vector<char> arrays_;
    std::uint32_t n_ = 0;

public:
    // Each array is sized once and its elements converted straight into place: inserting them
    // four bytes at a time cost about 1 ms of each Bellinge window (P3.6, P3.10).
    template <class T> void array(std::string_view name, const std::vector<T>& values) {
        const std::uint32_t id = mw::window_array(name);
        const mw::ElementType type = mw::kWindowArrays[id].type;
        const mw::ArrayHeader h{id, type, values.size()};
        static_assert(sizeof(float) == 4 && sizeof(std::int32_t) == 4);
        const std::size_t at = arrays_.size();
        arrays_.resize(at + sizeof h + 4 * values.size());
        char* p = arrays_.data() + at;
        std::memcpy(p, &h, sizeof h);
        p += sizeof h;
        if (type == mw::ElementType::f32)
            for (const T x : values) {
                const float f = static_cast<float>(x);
                std::memcpy(p, &f, sizeof f);
                p += sizeof f;
            }
        else
            for (const T x : values) {
                const std::int32_t i = static_cast<std::int32_t>(x);
                std::memcpy(p, &i, sizeof i);
                p += sizeof i;
            }
        ++n_;
    }
    std::vector<char> finish(mw::WindowOp op, const void* scalars, std::size_t bytes) const {
        const mw::WindowHeader h{op, mw::kSurfaceWindowVersion, n_, mw::WindowStatus::ok};
        std::vector<char> out(sizeof h + bytes + arrays_.size());
        std::memcpy(out.data(), &h, sizeof h);
        std::memcpy(out.data() + sizeof h, scalars, bytes);
        if (!arrays_.empty())
            std::memcpy(out.data() + sizeof h + bytes, arrays_.data(), arrays_.size());
        return out;
    }
};

void writeFile(const std::string& path, const void* data, std::size_t bytes) {
    std::FILE* f = openswmm::io::fopen_utf8(path, "wb");
    if (!f || std::fwrite(data, 1, bytes, f) != bytes || std::fclose(f) != 0)
        throw std::runtime_error("OPENSWMM_2D_WINDOW_DUMP: cannot write " + path);
}

std::string dumpName(const std::string& dir, long index, const char* ext) {
    char name[32];
    std::snprintf(name, sizeof name, "/w%05ld.%s", index, ext);
    return dir + name;
}

/// The datum of point k: the mean bed of its cell (zero for a point that never fires).
double pointDatum(const CouplingPoint& cp, const MeshData& m) {
    return cp.cell_idx >= 0 ? m.tri_cz[static_cast<std::size_t>(cp.cell_idx)] : 0.0;
}
} // namespace
#endif

// ===========================================================================
// initialize
// ===========================================================================

void ExplicitKokkosSurfaceSolver::initialize(MeshData& mesh, SurfaceStateData& state,
                                             SolverOptions2D& opts) {
    kperf::Scope performance_scope(perf_counters_);
    // Direct plugin users receive the same restriction as the factory: one
    // capability set (SurfaceCapabilities.hpp) decides both.
    bool has_quads = false;
    for (int i = 0; i < mesh.n_cells() && !has_quads; ++i)
        has_quads = mesh.cell_vertex_count(i) != 3;
    if (const std::uint64_t lacking =
            requiredSurfaceCapabilities(opts, has_quads, state.transport.active()) &
            ~kKokkosSurfaceCapabilities)
        throw std::invalid_argument("Kokkos marcher does not implement: " +
                                    surfaceCapabilityNames(lacking));
    if (initialized_)
        ensureHost(kHostAll); // a second initialize: the device's arrays go to the host first
    mesh_ = &mesh;
    state_ = &state;
    opts_ = &opts;

    // Perf review Phase A2: launch/fence/deep_copy counters (OPENSWMM_PERF).
    // Installed after Kokkos::initialize (plugin construction), before the
    // devCopy mirroring below so initialize's uploads are counted too.
    kperf::install();
    kperf::reset();

    const int nt = mesh.n_triangles();
    if (nt <= 0)
        return;

    edges_.build(mesh);
    const int ne = edges_.ne;

    // Geometry mirrors (const for the run).
    d_tri_area_ = devCopy("tri_area", mesh.tri_area);
    d_tri_cz_ = devCopy("tri_cz", mesh.tri_cz);
    d_tri_cx_ = devCopy("tri_cx", mesh.tri_cx);
    d_tri_cy_ = devCopy("tri_cy", mesh.tri_cy);
    d_vz_ = devCopy("vz", mesh.vz);
    d_vx_ = devCopy("vx", mesh.vx);
    d_vy_ = devCopy("vy", mesh.vy);
    // Padded [cell*kMaxCellVerts + k] connectivity (MeshData); a triangle's
    // fourth slot is padding and is never read.
    d_cell_v_ = devCopy("cell_v", mesh.cell_v);
    has_quads_ = has_quads;
    d_nv_ = devCopy("cell_nv", std::vector<int>(mesh.cell_nv.begin(), mesh.cell_nv.end()));
    // Quad two-plane closure tables and centroid-to-edge distances: read by
    // four-vertex cells only.
    d_quad_z_ = has_quads_ ? devCopy("quad_vfr_z", mesh.quad_vfr_z) : DView();
    d_quad_a_ = has_quads_ ? devCopy("quad_vfr_a", mesh.quad_vfr_a) : DView();
    d_slot_dist_ = has_quads_ ? devCopy("slot_dist", mesh.edge_dist_c_values()) : DView();
    d_vs_ptr_ = devCopy("vs_ptr", mesh.vert_stencil_ptr);
    d_vs_idx_ = devCopy("vs_idx", mesh.vert_stencil_idx);
    d_vs_wt_ = devCopy("vs_wt", mesh.vert_stencil_wt);
    d_edge_length_ = devCopy("edge_length", mesh.edge_length);
    d_mannings_n_ = devCopy("mannings_n", mesh.mannings_n);

    d_cL_ = devCopy("cL", edges_.cL);
    d_cR_ = devCopy("cR", edges_.cR);
    d_slotL_ = devCopy("slotL", edges_.slotL);
    d_slotR_ = devCopy("slotR", edges_.slotR);
    d_xi_ = devCopy("xi", edges_.xi);
    d_conveyance_ = devCopy("conveyance", edges_.conveyance);
    d_inv_dx_ = devCopy("inv_dx_normal", edges_.inv_dx_normal);
    d_zface_ = devCopy("zface", edges_.zface);
    d_ze_lo_ = devCopy("ze_lo", edges_.ze_lo);
    d_ze_hi_ = devCopy("ze_hi", edges_.ze_hi);
    d_nx_ = devCopy("nx", edges_.nx);
    d_ny_ = devCopy("ny", edges_.ny);
    d_mx_ = devCopy("mx", edges_.mx);
    d_my_ = devCopy("my", edges_.my);
    d_n2_ = devCopy("n2_face", edges_.n2_face);
    d_lchar_ = devCopy("cell_lchar", edges_.cell_lchar);
    diffusive_ = opts.momentum == Momentum2D::DIFFUSIVE_WAVE;
    swe_ = opts.momentum == Momentum2D::FULL_SWE;
    if (swe_ && opts.cfl_number > 0.5) {
        // Positivity bound of the first-order Godunov update (== serial marcher).
        if (opts.cfl_number != SolverOptions2D{}.cfl_number)
            std::fprintf(stderr,
                         "[openswmm 2D] MOMENTUM_EQUATION FULL_SWE: CFL_NUMBER %.3g "
                         "reduced to 0.5 (positivity bound of the Godunov update).\n",
                         opts.cfl_number);
        opts.cfl_number = 0.5;
    }
    second_order_ = false;
    if (swe_ && opts.reconstruction_order == 2) {
        // RK2's two stages need the global step; HANCOCK keeps the tiers (== serial).
        if (opts.order2_time_scheme == 0 && opts.lts_tiers > 1) {
            std::fprintf(stderr,
                         "[openswmm 2D] RECONSTRUCTION_ORDER 2 with ORDER2_TIME_SCHEME RK2 runs in "
                         "global-dt mode: LTS_TIERS %d reduced to 1.\n",
                         opts.lts_tiers);
            opts.lts_tiers = 1;
        }
        // The plugin cannot build the vertex stencils (that code lives in the
        // core); the router and the CPU marcher build them before this point.
        // Transport rows keep second order, as on the serial marcher.
        if (mesh.vert_stencil_ptr.size() != std::size_t(mesh.n_vertices() + 1))
            throw std::invalid_argument(
                "Kokkos marcher: RECONSTRUCTION_ORDER 2 requires built vertex stencils");
        second_order_ = true;
    }
    // ORDER2_TIME_SCHEME: the two-stage SSP-RK2 step, or HANCOCK's single stage through the
    // first-order macro cycle with half-step-advanced traces (== serial, rk2_).
    rk2_ = second_order_ && opts.order2_time_scheme == 0;
    muscl_ = second_order_ && std::getenv("OPENSWMM_2D_MUSCL_OFF") == nullptr;
    hk_tiered_ = second_order_ && !rk2_ && opts.lts_tiers > 1;
    {
        const int nv2 = second_order_ ? mesh.n_vertices() : 0;
        const int nt2 = second_order_ ? nt : 0;
        const int ntr = rk2_ ? nt : 0;
        const int nth = (second_order_ && !rk2_) ? nt : 0;
        d_hk_dh_ = DView("hk_dh", nth);
        d_hk_du_ = DView("hk_du", nth);
        d_hk_dv_ = DView("hk_dv", nth);
        d_gex_ = DView("gex", 2 * nt2);
        d_gey_ = DView("gey", 2 * nt2);
        d_gux_ = DView("gux", nt2);
        d_guy_ = DView("guy", nt2);
        d_gvx_ = DView("gvx", nt2);
        d_gvy_ = DView("gvy", nt2);
        d_vbounds_ = DView("vertex_bounds", 4 * nv2);
        d_arm_x_ = second_order_ ? devCopy("cell_arm_x", edges_.cell_arm_x) : DView();
        d_arm_y_ = second_order_ ? devCopy("cell_arm_y", edges_.cell_arm_y) : DView();
        d_slot_mx_ = second_order_ ? devCopy("slot_mx", mesh.edge_mid_values(0)) : DView();
        d_slot_my_ = second_order_ ? devCopy("slot_my", mesh.edge_mid_values(1)) : DView();
        d_rk_v0_ = DView("rk_v0", ntr);
        d_rk_qx0_ = DView("rk_qx0", ntr);
        d_rk_qy0_ = DView("rk_qy0", ntr);
        d_rk_inf0_ = DView("rk_inf0", ntr);
        d_rk_cpl0_ = DView("rk_cpl0", ntr);
        d_rk_evap0_ = DView("rk_evap0", ntr);
    }
    // Optional momentum physics: the wall-drag slots, the option checks and
    // the work arrays (== serial marcher's initialize).
    {
        std::vector<int> wd_slot, wd_group(1, 0);
        std::vector<double> wd_cw;
        if (state.boundary) {
            const auto& b = *state.boundary;
            // Only the edges with a drag are stored; visit them in slot order.
            for (const auto& [stored_slot, cw] : b.edge_wall_drag.entries()) {
                const int slot = int(stored_slot);
                if (!std::isfinite(cw) || cw < 0)
                    throw std::invalid_argument("WALL_DRAG requires finite nonnegative Cw.");
                if (cw == 0)
                    continue;
                const int i = MeshData::slot_cell(slot), e = MeshData::slot_local(slot);
                if (i >= mesh.n_cells() || e >= mesh.cell_vertex_count(i) ||
                    mesh.cell_neighbour(i, e) >= 0 ||
                    b.edge_bc_type[slot] != int8_t(BoundaryType::WALL))
                    throw std::invalid_argument("WALL_DRAG must name an exterior WALL edge.");
                wd_slot.push_back(slot);
                wd_cw.push_back(cw);
            }
        }
        opts.wall_drag_enabled = !wd_slot.empty();
        if (!std::isfinite(opts.eddy_viscosity_background) || opts.eddy_viscosity_background < 0)
            throw std::invalid_argument(
                "EDDY_VISCOSITY_BACKGROUND must be finite and nonnegative.");
        physics_ = opts.momentumPhysics();
        wall_drag_energy_ = 0.0;
        ph_substeps_ = ph_retries_ = 0;
        ph_last_limit_ = std::numeric_limits<double>::infinity();
        if (physics_) {
            if (!swe_ || opts.lts_tiers != 1)
                throw std::invalid_argument(
                    "Coriolis/Smagorinsky/wall drag require FULL_SWE and LTS_TIERS 1.");
            if (opts.coriolis == Coriolis2D::LATITUDE && !opts.coriolis_latitude_set)
                throw std::invalid_argument("CORIOLIS LATITUDE requires CORIOLIS_LATITUDE.");
            if (opts.coriolis == Coriolis2D::CONSTANT_F && !opts.coriolis_f_set)
                throw std::invalid_argument("CORIOLIS CONSTANT_F requires CORIOLIS_F.");
            if (!std::isfinite(opts.coriolisParameter()) || !std::isfinite(opts.smagorinsky_cs) ||
                !std::isfinite(opts.mixing_length_coefficient) ||
                opts.mixing_length_coefficient < 0 || opts.smagorinsky_cs < 0 ||
                !std::isfinite(opts.coriolis_latitude) || std::abs(opts.coriolis_latitude) > 90)
                throw std::invalid_argument("Invalid Coriolis/Smagorinsky parameters.");
            if (state.transport.active() || state.heat.enabled || state.snow.active() ||
                (state.node_coupling && !state.node_coupling->empty()))
                throw std::invalid_argument("Coriolis/Smagorinsky/wall drag currently require "
                                            "uncoupled surface hydraulics.");
            std::fprintf(stderr,
                         "[openswmm 2D] optional momentum physics: f=%.17g s^-1, "
                         "turbulence=%s Cs=%.17g, mixing-length c=%.17g, background nu=%.17g "
                         "m2/s, Kokkos global stepping.\n",
                         opts.coriolisParameter(), turbulenceName(opts.turbulence),
                         opts.smagorinsky_cs, opts.mixing_length_coefficient,
                         opts.eddy_viscosity_background);
        }
        // Slots of one cell are consecutive: one group per cell.
        for (std::size_t k = 1; k <= wd_slot.size(); ++k)
            if (k == wd_slot.size() ||
                MeshData::slot_cell(wd_slot[k]) != MeshData::slot_cell(wd_slot[k - 1]))
                wd_group.push_back(static_cast<int>(k));
        n_wall_drag_ = static_cast<int>(wd_slot.size());
        n_wall_groups_ = static_cast<int>(wd_group.size()) - 1;
        d_wd_slot_ = devCopy("wall_drag_slot", wd_slot);
        d_wd_cw_ = devCopy("wall_drag_cw", wd_cw);
        d_wd_group_ = devCopy("wall_drag_group", wd_group);
        d_wd_removed_ = DView("wall_drag_removed", 2 * n_wall_drag_);
        const int ntp = physics_ ? nt : 0, nep = physics_ ? ne : 0;
        for (DView* v : {&d_ph_rx_, &d_ph_ry_, &d_ph_sx_, &d_ph_sy_, &d_ph_tx_, &d_ph_ty_,
                         &d_ph_x0_, &d_ph_y0_, &d_ph_oldx_, &d_ph_oldy_, &d_ph_visc_})
            *v = DView("physics_cell", ntp);
        for (DView* v : {&d_ph_etx_, &d_ph_ety_, &d_ph_ebx_, &d_ph_eby_})
            *v = DView("physics_face", nep);
        constexpr int block = MomentumPhysics2D::energy_block;
        d_ph_energy_ = DView("physics_energy", (ntp + block - 1) / block);
        ph_energy_host_ = Kokkos::create_mirror_view(d_ph_energy_);
        d_ph_stgx_ = DView("stencil_gx", 5 * ntp);
        d_ph_stgy_ = DView("stencil_gy", 5 * ntp);
        d_ph_stid_ = IView("stencil_id", 5 * ntp);
        d_ph_stn_ = IView("stencil_count", ntp);
        d_ph_single_ = IView("stencil_single", ntp);
        d_ph_conn_ = IView("face_connected", nep);
        // Kept between evaluations while the wet and connected pattern is the same (#475).
        d_ph_wet_ = IView("cell_wet", ntp);
        d_ph_fn_ = IView("face_stencil_count", nep);
        for (DView* v : {&d_ph_fwi_, &d_ph_fbx_, &d_ph_fby_})
            *v = DView("physics_face_weight", nep);
        ph_face_width_ = 0;
        d_ph_fid_ = IView();
        d_ph_fgx_ = d_ph_fgy_ = DView();
        ph_pattern_valid_ = false;
        std::vector<int> sorted_edge;
        std::vector<double> wall_distance;
        if (physics_) {
            // Each cell's faces in ascending face order, the order in which
            // the CPU's face loop adds stress to the cell.
            sorted_edge = edges_.cell_edge;
            for (int i = 0; i < nt; ++i)
                std::sort(sorted_edge.begin() + edges_.cell_ptr[i],
                          sorted_edge.begin() + edges_.cell_ptr[i + 1]);
            if (opts.turbulence == Turbulence2D::MIXING_LENGTH &&
                opts.mixing_length_coefficient > 0) {
                // Distance from each centroid to the nearest mesh boundary edge
                // (== MomentumPhysics2D::computeWallDistance).
                std::vector<std::array<double, 4>> segments;
                for (int c = 0; c < mesh.n_cells(); ++c)
                    for (int k = 0; k < mesh.cell_vertex_count(c); ++k)
                        if (mesh.cell_neighbour(c, k) < 0) {
                            int a, b;
                            mesh.cell_edge_vertices(c, k, a, b);
                            segments.push_back({mesh.vx[a], mesh.vy[a], mesh.vx[b], mesh.vy[b]});
                        }
                wall_distance.assign(static_cast<std::size_t>(nt),
                                     std::numeric_limits<double>::infinity());
                for (int c = 0; c < nt; ++c) {
                    const double px = mesh.tri_cx[c], py = mesh.tri_cy[c];
                    double best = std::numeric_limits<double>::infinity();
                    for (const auto& g : segments) {
                        const double dx = g[2] - g[0], dy = g[3] - g[1], len2 = dx * dx + dy * dy;
                        const double t =
                            len2 > 0
                                ? std::clamp(((px - g[0]) * dx + (py - g[1]) * dy) / len2, 0.0, 1.0)
                                : 0.0;
                        best = std::min(
                            best, ::openswmm::pmath::hypot(px - g[0] - t * dx, py - g[1] - t * dy));
                    }
                    wall_distance[c] = best;
                }
            }
        }
        d_ph_sedge_ = devCopy("sorted_cell_edge", sorted_edge);
        d_ph_walld_ = devCopy("wall_distance", wall_distance);
    }
    // FRONT_REBUILD AUTO is on for FULL_SWE only (== serial marcher).
    front_rebuild_ = (opts.front_rebuild < 0) ? swe_ : (opts.front_rebuild != 0);
    front_breach_ = false;
    d_frontier_ = IView("frontier", front_rebuild_ ? nt : 0);
    d_ctrl_ = DView("ctrl", 3);
    {
        Kokkos::View<double*, Kokkos::HostSpace> ctrl0("ctrl_init", 3);
        ctrl0(0) = nt;     // no cell out of range
        ctrl0(1) = 0.0;    // no breach
        ctrl0(2) = 1.0e30; // no CFL candidate yet (plan S6)
        Kokkos::deep_copy(d_ctrl_, ctrl0);
    }
    dt_candidate_pending_ = false;
    d_edge_scratch_ =
        IView(Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string("edge_scratch")), ne);
    d_front_pack_ = IView();
    d_front_fix_ = IView();
    front_tier_host_.assign(static_cast<std::size_t>(nt), -1);
    d_fmxL_ = DView("fmxL", swe_ ? ne : 0);
    d_fmxR_ = DView("fmxR", swe_ ? ne : 0);
    d_fmyL_ = DView("fmyL", swe_ ? ne : 0);
    d_fmyR_ = DView("fmyR", swe_ ? ne : 0);
    d_lpos_ = swe_ ? devCopy("cell_lpos", edges_.cell_lpos) : DView();
    d_slot_nx_ = swe_ ? devCopy("slot_nx", mesh.edge_nx) : DView();
    d_slot_ny_ = swe_ ? devCopy("slot_ny", mesh.edge_ny) : DView();
    {
        // WALL boundary slots per cell, CSR, ascending slot order (== serial marcher).
        std::vector<int> wall_ptr(1, 0), wall_slot;
        if (swe_) {
            wall_ptr.reserve(static_cast<std::size_t>(nt) + 1);
            for (int i = 0; i < nt; ++i) {
                const int nvc = mesh.cell_vertex_count(i);
                for (int k2 = 0; k2 < nvc; ++k2) {
                    if (mesh.cell_neighbour(i, k2) >= 0)
                        continue;
                    const int slot = MeshData::slot(i, k2);
                    if (state.boundary &&
                        static_cast<BoundaryType>(state.boundary->edge_bc_type[slot]) !=
                            BoundaryType::WALL)
                        continue;
                    wall_slot.push_back(slot);
                }
                wall_ptr.push_back(static_cast<int>(wall_slot.size()));
            }
        }
        d_wall_ptr_ = devCopy("wall_ptr", wall_ptr);
        d_wall_slot_ = devCopy("wall_slot", wall_slot);
    }
    d_n_face_ = diffusive_ ? devCopy("n_face", edges_.n_face) : DView();
    // FULL_SWE reads it for the mass flux of a face where friction is stiff (#481).
    d_skew_ = swe_ ? devCopy("skew", edges_.skew) : DView();
    d_dw_slope_ = DView("dw_slope", diffusive_ ? nt : 0);
    d_cell_ptr_ = devCopy("cell_ptr", edges_.cell_ptr);
    d_cell_edge_ = devCopy("cell_edge", edges_.cell_edge);
    {
        // edges_.cell_sign is int8 on the host (gather-traffic diet in the CPU
        // marcher); the device kernels keep it as doubles they multiply by.
        std::vector<double> sgn(edges_.cell_sign.begin(), edges_.cell_sign.end());
        d_sign_ = devCopy("cell_sign", sgn);
    }

    // State + marching arrays.
    d_volume_ = devCopy("volume", state.volume);
    d_head_ = DView("head", nt);
    d_depth_ = DView("depth", nt);
    d_q_ = DView("q", ne);
    d_faccL_ = DView("faccL", ne);
    d_faccR_ = DView("faccR", ne);
    // Perot vectors serve the θ-blend AND the convective term (== serial).
    // FULL_SWE uses the same arrays as its prognostic cell momentum and has
    // no Perot reconstruction.
    have_perot_ = !swe_ && (opts.theta < 1.0 || opts.advection);
    d_qcx_ = DView("qcx", (have_perot_ || swe_) ? nt : 0);
    d_qcy_ = DView("qcy", (have_perot_ || swe_) ? nt : 0);
    d_rain_ = DView("rain", nt);
    d_coup_ = DView("coup", nt);
    d_evap_ = DView("evap", nt);
    d_infil_ = DView("infil", nt);
    rain_shadow_.clear(); // fresh views: the first pushForcings uploads every array
    evap_shadow_.clear();
    coup_shadow_.clear();
    infil_shadow_.clear();
    rain_epoch_seen_ = evap_epoch_seen_ = coup_epoch_seen_ = infil_epoch_seen_ = 0;
    infil_on_device_ = infil_rate_host_stale_ = rain_host_stale_ = false;
    d_rain_cum_ = DView();
    pin_cells_host_.clear();
    d_pin_cells_ = IView();
    // Plan S3: the ledger mirrors follow the bound vectors lazily (syncLedgerMirrors); whatever the
    // state arrays hold at initialize is pending for the first fold, as the host's drain saw it.
    d_infil_cum_ = DView();
    d_infil_since_ = DView();
    d_coupling_cum_ = DView();
    d_subcatch_recharge_ = DView();
    d_subcatch_ptr_ = IView();
    d_subcatch_cells_ = IView();
    d_fold_out_ = DView();
    d_pin_coupling_ = DView();
    d_infil_host_ = DView("infil_host", nt);
    d_coupling_host_ = DView("coupling_host", nt);
    host_applied_dirty_ = true;
    applied_host_stale_ = true;
    cum_host_stale_ = memory_host_stale_ = subcatch_host_stale_ = false;
    // Plan S4: the host arrays are the source at initialize, so they are current; the reader
    // cell list is rebuilt once the router has registered its cells and the pins are known.
    // Plan R1.1: the transport rows too, so a pull before the first advance cannot overwrite a host
    // write made since (the [2D_INITIAL_QUALITY] seeding goes up with mass_host_dirty_).
    host_valid_ = kHostSurface | kHostTransport;
    host_list_valid_ = 0;
    host_cells_dirty_ = true;
    d_host_cells_ = IView();
    d_gather_ = DView();
    poison_stale_ = std::getenv("OPENSWMM_2D_POISON_STALE") != nullptr;
    fail_reader_at_ = 0;
    if (const char* n = std::getenv("OPENSWMM_2D_FAIL_READER"))
        fail_reader_at_ = std::atoi(n); // test hook: the n-th cell read of this solver throws
    reader_calls_ = 0;
    reader_error_.clear();
    mass_host_dirty_ = runoff_host_dirty_ = true; // the first advance uploads the host's rows
    d_evap_applied_ = DView("evap_applied", nt);
    evap_applied_host_.assign(static_cast<std::size_t>(nt), 0.0);
    d_infil_applied_ = DView("infil_applied", nt);
    infil_applied_host_.assign(static_cast<std::size_t>(nt), 0.0);
    d_coupling_applied_ = DView("coupling_applied", nt);
    coupling_applied_host_.assign(static_cast<std::size_t>(nt), 0.0);
    d_edge_flux_ = DView("edge_flux", state.edge_flux.size());
    edge_flux_pending_ = false;
    d_active_ = IView("active", nt);
    d_active_flips_ = IView("active_flips", 1);
    lists_current_ = false;
    n_active_ = 0; // no cell is active until the first rebuild (lazySourcesDev tests the count)
    d_pin_t0_ = IView("pin_t0", nt);
    d_tier_ = IView("tier", nt);
    d_face_tier_ = IView("face_tier", ne);
    d_cells_compact_ =
        IView(Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string("cells_compact")), nt);
    d_edges_compact_ =
        IView(Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string("edges_compact")), ne);
    d_scratch_ = IView("scratch", nt);
    {
        // Order 2: the vertex segments compactByTier keys by tier (B3).
        const int nvc = second_order_ ? mesh.n_vertices() : 0;
        d_verts_compact_ = IView(
            Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string("verts_compact")), nvc);
        d_vert_key_ = IView("vert_key", nvc);
        d_vert_scratch_ = IView("vert_scratch", nvc);
    }
    d_dtcell_ = DView(Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string("dtcell")), nt);

    K_ = std::clamp(opts.lts_tiers, 1, 8);
    lts_window_align_ = opts.lts_window_align != 0;
    align_span_ = 0.0;
    rebuild_aligned_ = false;
    align_j_ = 0;
    align_cliffs_ = 0;

    // Non-WALL boundary entries (host scan, same rule as the serial marcher).
    bc_cell_host_.clear();
    bc_slot_host_.clear();
    if (state.boundary) {
        for (int i = 0; i < nt; ++i) {
            const int nvc = mesh.cell_vertex_count(i);
            for (int e = 0; e < nvc; ++e) {
                const int idx = MeshData::slot(i, e);
                const auto ty = static_cast<BoundaryType>(state.boundary->edge_bc_type[idx]);
                const bool interior = mesh.cell_neighbour(i, e) >= 0;
                if (!interior && ty != BoundaryType::WALL) {
                    bc_cell_host_.push_back(i);
                    bc_slot_host_.push_back(idx);
                }
            }
        }
    }
    const int nbc = static_cast<int>(bc_cell_host_.size());
    d_bc_cell_ = devCopy("bc_cell", bc_cell_host_);
    d_bc_slot_ = devCopy("bc_slot", bc_slot_host_);
    // The scan above lists boundary edges cell by cell, so each cell's edges
    // form one contiguous run. Runs touch disjoint cells and fire concurrently;
    // the edges inside a run keep their serial order.
    {
        std::vector<int> run_ptr;
        for (int k = 0; k < nbc; ++k)
            if (k == 0 || bc_cell_host_[k] != bc_cell_host_[k - 1])
                run_ptr.push_back(k);
        n_bc_runs_ = static_cast<int>(run_ptr.size());
        run_ptr.push_back(nbc);
        bc_run_max_ = 0;
        for (int r = 0; r < n_bc_runs_; ++r)
            bc_run_max_ = std::max(bc_run_max_, run_ptr[r + 1] - run_ptr[r]);
        d_bc_run_ptr_ = devCopy("bc_run_ptr", run_ptr);
        std::vector<int> open_run(swe_ && nbc > 0 ? nt : 0, -1);
        if (!open_run.empty())
            for (int r = 0; r < n_bc_runs_; ++r)
                open_run[bc_cell_host_[run_ptr[r]]] = r;
        d_open_run_ = devCopy("open_run", open_run);
        d_open_ = DView("open_cell", open_run.empty() ? 0 : 6 * n_bc_runs_);
    }
    d_bc_type_ = IView("bc_type", nbc);
    d_bc_accum_ = DView("bc_accum", nbc);
    d_bc_in_ = DView("bc_in", nbc);
    d_bc_out_ = DView("bc_out", nbc);
    d_bc_requested_ = DView("bc_requested", nbc);
    d_bc_last_flow_ = DView("bc_last_flow", nbc);
    d_bc_last_dt_ = DView("bc_last_dt", nbc);
    d_bc_conv_ = DView("bc_conv", swe_ ? nbc : 0); // FULL_SWE: the slots' conveyance, per window
    state.boundary_receipt_slots = bc_slot_host_;
    state.boundary_in_applied.assign(nbc, 0.0);
    state.boundary_out_applied.assign(nbc, 0.0);
    state.boundary_requested.assign(nbc, 0.0);
    state.boundary_last_flow.assign(nbc, 0.0);
    state.boundary_last_dt.assign(nbc, 0.0);
    d_bc_slope_ = DView("bc_slope", nbc);
    d_bc_head_ = DView("bc_head", nbc);
    d_bc_flow_ = DView("bc_flow", nbc);
    d_bc_q_ = DView("bc_q", nbc);

    // Coupling points (non-outfall; owned by the router, frozen topology).
    const std::size_t np = state.node_coupling ? state.node_coupling->size() : 0;
    {
        std::vector<int> cell(np), vert(np), node(np), law(np), hb(np), he(np), eq(np);
        std::vector<double> cd(np), area(np), geo(3 * np), coef(5 * np);
        for (std::size_t k = 0; k < np; ++k) {
            const auto& cp = (*state.node_coupling)[k];
            cell[k] = cp.cell_idx;
            vert[k] = cp.vertex_idx;
            node[k] = cp.node_idx;
            cd[k] = cp.cd;
            area[k] = cp.area;
            law[k] = cp.law;
            eq[k] = cp.equalize ? 1 : 0;
            hb[k] = cp.head_begin;
            he[k] = cp.head_end;
            geo[3 * k + 0] = cp.geo.z_crest;
            geo[3 * k + 1] = cp.geo.l_weir;
            geo[3 * k + 2] = cp.geo.a_orif;
            coef[5 * k + 0] = cp.coef.c_w;
            coef[5 * k + 1] = cp.coef.c_sw;
            coef[5 * k + 2] = cp.coef.c_oi;
            coef[5 * k + 3] = cp.coef.c_oo;
            coef[5 * k + 4] = cp.coef.h_eps;
        }
        d_cp_cell_ = devCopy("cp_cell", cell);
        d_cp_vertex_ = devCopy("cp_vertex", vert);
        d_cp_node_ = devCopy("cp_node", node);
        d_cp_cd_ = devCopy("cp_cd", cd);
        d_cp_area_ = devCopy("cp_area", area);
        d_cp_law_ = devCopy("cp_law", law);
        d_cp_eq_ = devCopy("cp_eq", eq);
        d_cp_head_b_ = devCopy("cp_head_b", hb);
        d_cp_head_e_ = devCopy("cp_head_e", he);
        d_cp_geo_ = devCopy("cp_geo", geo);
        d_cp_coef_ = devCopy("cp_coef", coef);
        const std::vector<int> head_cells =
            state.coupling_head_cells ? *state.coupling_head_cells : std::vector<int>{};
        d_head_cells_ = devCopy("head_cells", head_cells);

        // Exchange points interact only through a cell one of them drains or
        // fills (which another may also read through its head stencil) or
        // through a shared node's spill budget. Points linked that way form a
        // group that fires in serial point order; separate groups share no
        // state and fire concurrently, so the result equals the serial sweep.
        const int n_points = static_cast<int>(np);
        std::vector<int> root(np);
        std::iota(root.begin(), root.end(), 0);
        auto find = [&](int a) {
            while (root[a] != a)
                a = root[a] = root[root[a]];
            return a;
        };
        // The lower index becomes the root, so a group is keyed by its first point.
        auto join = [&](int a, int b) {
            a = find(a);
            b = find(b);
            if (a != b)
                root[std::max(a, b)] = std::min(a, b);
        };
        std::vector<int> cell_writer(static_cast<std::size_t>(nt), -1);
        std::map<int, int> node_user;
        for (int k = 0; k < n_points; ++k) {
            if (cell[k] < 0)
                continue; // never fires
            int& writer = cell_writer[cell[k]];
            if (writer < 0)
                writer = k;
            else
                join(k, writer);
            const auto [it, fresh] = node_user.try_emplace(node[k], k);
            if (!fresh)
                join(k, it->second);
        }
        auto reads = [&](int k, int c) {
            if (cell_writer[c] >= 0)
                join(k, cell_writer[c]);
        };
        for (int k = 0; k < n_points; ++k) {
            if (cell[k] < 0)
                continue;
            for (int p = hb[k]; p < he[k]; ++p)
                reads(k, head_cells[p]);
            if (vert[k] >= 0)
                for (int p = mesh.vert_stencil_ptr[vert[k]]; p < mesh.vert_stencil_ptr[vert[k] + 1];
                     ++p)
                    reads(k, mesh.vert_stencil_idx[p]);
        }
        std::vector<int> item(np), group_ptr;
        std::iota(item.begin(), item.end(), 0);
        std::stable_sort(item.begin(), item.end(), [&](int a, int b) { return find(a) < find(b); });
        for (int p = 0; p < n_points; ++p)
            if (p == 0 || find(item[p]) != find(item[p - 1]))
                group_ptr.push_back(p);
        n_cp_groups_ = static_cast<int>(group_ptr.size());
        group_ptr.push_back(n_points);
        cp_group_max_ = 0;
        for (int g = 0; g < n_cp_groups_; ++g)
            cp_group_max_ = std::max(cp_group_max_, group_ptr[g + 1] - group_ptr[g]);
        d_cp_group_ptr_ = devCopy("cp_group_ptr", group_ptr);
        d_cp_group_item_ = devCopy("cp_group_item", item);
    }
    d_exch_ = DView("exch", np);
    d_rk_exq_ = DView("rk_exchange_q", np);
    exch_host_.assign(np, 0.0);
    const std::size_t nn = state.nodes_1d ? state.nodes_1d->volume.size() : 0;
    d_node_drawn_ = DView("node_drawn", nn);
    d_node_spill_asked_ = DView("node_spill_asked", nn);
    d_node_spill_withheld_ = DView("node_spill_withheld", nn);
    spill_asked_host_.assign(nn, 0.0);
    spill_withheld_host_.assign(nn, 0.0);
    d_node_head_ = DView("node_head", nn);
    d_node_depth_ = DView("node_depth", nn);
    d_node_volume_ = DView("node_volume", nn);
    d_node_fullvol_ = DView("node_fullvol", nn);
    d_node_invert_ = DView("node_invert", nn);
    d_node_fulldepth_ = DView("node_fulldepth", nn);
    d_node_pond_area_ = DView("node_pond_area", nn);
    d_node_sealed_ = DView("node_sealed", nn);
    if (nn > 0) {
        devRefresh(d_node_invert_, state.nodes_1d->invert_elev);
        devRefresh(d_node_fulldepth_, state.nodes_1d->full_depth);
        // The spill budget's pond base (see SurfaceStateData::node_pond_base). When the
        // router publishes the spillable volume itself (node_spill_volume), that is pushed
        // in place of the node volume and the base stays zero.
        if (!state.node_spill_volume)
            devRefresh(d_node_fullvol_,
                       state.node_pond_base ? *state.node_pond_base : state.nodes_1d->full_volume);
    }

    // Transport rows: device state, face accumulators and the per-slot totals
    // the host folds into the ledgers. Nothing is allocated for a water-only model.
    species_ = state.transport.active();
    ns_ = species_ ? state.transport.n_species : 0;
    has_csrc_ = has_runoff_ = has_node_conc_ = false;
    {
        const std::size_t ns = static_cast<std::size_t>(ns_);
        const std::size_t unt = static_cast<std::size_t>(nt), une = static_cast<std::size_t>(ne);
        const std::size_t unbc = static_cast<std::size_t>(nbc);
        if (species_) {
            auto& tr = state.transport;
            if (state.heat.enabled || state.live_passive_exchange)
                throw std::invalid_argument("Kokkos marcher does not implement: surface heat "
                                            "exchange or live passive exchange");
            if (tr.cell_mass.size() != ns * unt)
                throw std::invalid_argument("Kokkos marcher: transport rows are not sized to "
                                            "the mesh");
            // [2D_BOUNDARY_QUALITY] rows onto this solver's boundary entries
            // (== serial marcher, including its refusals).
            tr.bc_conc.assign(unbc * ns, 0.0);
            for (const auto& row : tr.bc_quality_rows) {
                std::size_t k = 0;
                bool found = false;
                for (; k < bc_slot_host_.size(); ++k)
                    if (bc_slot_host_[k] == row.slot) {
                        found = true;
                        break;
                    }
                if (!found)
                    throw std::runtime_error("[2D_BOUNDARY_QUALITY] edge slot " +
                                             std::to_string(row.slot) +
                                             " is not a non-WALL boundary edge, so its "
                                             "concentration could never enter the mesh.");
                if (row.species < 0 || static_cast<std::size_t>(row.species) >= ns)
                    throw std::runtime_error("[2D_BOUNDARY_QUALITY] species index out of range.");
                tr.bc_conc[k * ns + static_cast<std::size_t>(row.species)] = row.conc;
            }
            d_cmass_ = devCopy("cell_mass", tr.cell_mass);
        } else {
            d_cmass_ = DView();
        }
        d_saccL_ = DView("saccL", une * ns);
        d_saccR_ = DView("saccR", une * ns);
        d_rain_conc_ = DView("rain_conc", ns);
        d_csrc_ = DView();
        d_runoff_ = DView();
        d_species_ledger_ = DView("species_ledger", kSpeciesLedgers * ns * unt);
        d_binds_ = IView("dispersion_binds", species_ ? une : 0);
        d_bc_conc_ = DView("bc_conc", unbc * ns);
        d_bc_gain_ = DView("bc_gain", unbc * ns);
        d_bc_loss_ = DView("bc_loss", unbc * ns);
        d_bc_req_mass_ = DView("bc_requested_mass", unbc * ns);
        d_bc_app_mass_ = DView("bc_applied_mass", unbc * ns);
        d_exch_mass_ = DView("exch_mass", np * ns);
        d_exch_spill_ = DView("exch_spill", species_ ? np : 0);
        d_cp_gain_ = DView("cp_gain", np * ns);
        d_node_conc_ = DView("node_row_conc", nn * ns);
        state.boundary_requested_mass.assign(unbc * ns, 0.0);
        state.boundary_applied_mass.assign(unbc * ns, 0.0);
    }

    // Tier-0 pins: BC cells + coupling cells (fastest-changing forcing).
    {
        auto pin = d_pin_t0_;
        Kokkos::deep_copy(pin, 0);
        auto bc_cell = d_bc_cell_;
        Kokkos::parallel_for(
            "pin_bc", Kokkos::RangePolicy<ExecSpace>(0, nbc),
            KOKKOS_LAMBDA(int k) { pin(bc_cell(k)) = 1; });
        auto cp_cell = d_cp_cell_;
        Kokkos::parallel_for(
            "pin_cp", Kokkos::RangePolicy<ExecSpace>(0, (int)np), KOKKOS_LAMBDA(int k) {
                const int ci = cp_cell(k);
                if (ci >= 0)
                    pin(ci) = 1;
            });
    }

    reconstructAllDev();
    // The seeded head/depth must be readable before the first step, as on the
    // CPU marcher (whose reconstruct writes the host arrays directly).
    hostRefresh(state.head, d_head_);
    hostRefresh(state.depth, d_depth_);

    // Seed face momentum from the optional [2D_INITIAL_VELOCITY] rows
    // (== serial marcher; host-side build, one refresh). Mean depth is
    // V/A under both closures, so it is derived directly from the seeded
    // volumes. t = 0 only — reinitialize() still zeroes face momentum.
    {
        bool any_uv = false;
        for (int i = 0; i < nt && !any_uv; ++i)
            any_uv = mesh.tri_init_u[i] != 0.0 || mesh.tri_init_v[i] != 0.0;
        if (any_uv && swe_) {
            // Cell momentum seeds directly: q = h·u (nothing on the faces).
            std::vector<double> cxh(static_cast<std::size_t>(nt)), cyh(cxh.size());
            for (int i = 0; i < nt; ++i) {
                cxh[i] = state.depth[i] * mesh.tri_init_u[i];
                cyh[i] = state.depth[i] * mesh.tri_init_v[i];
            }
            devRefresh(d_qcx_, cxh);
            devRefresh(d_qcy_, cyh);
        } else if (any_uv) {
            auto hdep = [&](int i) {
                const double v = std::max(state.volume[i], 0.0);
                return (mesh.tri_area[i] > 1.0e-30) ? v / mesh.tri_area[i] : 0.0;
            };
            std::vector<double> qh(static_cast<std::size_t>(ne), 0.0);
            for (int e = 0; e < ne; ++e) {
                const int a = edges_.cL[e], b = edges_.cR[e];
                const double qax = hdep(a) * mesh.tri_init_u[a];
                const double qay = hdep(a) * mesh.tri_init_v[a];
                const double qbx = hdep(b) * mesh.tri_init_u[b];
                const double qby = hdep(b) * mesh.tri_init_v[b];
                qh[e] = edges_.conveyance[e] > 0.0
                            ? 0.5 * ((qax + qbx) * edges_.nx[e] + (qay + qby) * edges_.ny[e])
                            : 0.0;
            }
            devRefresh(d_q_, qh);
            if (have_perot_) {
                const auto& ed = edges_;
                std::vector<double> cxh(static_cast<std::size_t>(nt), 0.0);
                std::vector<double> cyh(static_cast<std::size_t>(nt), 0.0);
                for (int i = 0; i < nt; ++i) {
                    double sx = 0.0, sy = 0.0;
                    for (int p = ed.cell_ptr[i]; p < ed.cell_ptr[i + 1]; ++p) {
                        const int e = ed.cell_edge[p];
                        const double fq = static_cast<double>(ed.cell_sign[p]) * qh[e] * ed.xi[e] *
                                          ed.conveyance[e];
                        sx += fq * (ed.mx[e] - mesh.tri_cx[i]);
                        sy += fq * (ed.my[e] - mesh.tri_cy[i]);
                    }
                    const double inv_a = 1.0 / mesh.tri_area[i];
                    cxh[i] = sx * inv_a;
                    cyh[i] = sy * inv_a;
                }
                devRefresh(d_qcx_, cxh);
                devRefresh(d_qcy_, cyh);
            }
        }
    }
    if (swe_) {
        qcx_host_.assign(static_cast<std::size_t>(nt), 0.0);
        qcy_host_.assign(static_cast<std::size_t>(nt), 0.0);
        hostRefresh(qcx_host_, d_qcx_);
        hostRefresh(qcy_host_, d_qcy_);
    }
    t_last_sync_ = 0.0;
    cycles_since_rebuild_ = 1000;
    accumulators_pending_ = true; // unknown after a restart: the next settle sweeps
    substeps_run_ = face_passes_ = last_steps_ = 0;
    last_dt_ = 0.0;
    tier_occupancy_.fill(0);
    telemetry_.clear();
    if (const char* p = std::getenv("OPENSWMM_2D_MARCHER_TELEMETRY"))
        telemetry_path_ = p;
#ifdef OPENSWMM_ENABLE_METAL_FACES
    window_dump_count_ = 0;
    if (const char* p = std::getenv("OPENSWMM_2D_WINDOW_DUMP"))
        window_dump_dir_ = p;
#endif
#ifdef OPENSWMM_ENABLE_METAL_FACES
    // A model inside the window path's scope runs the whole advance on the worker, any other
    // face offload. OPENSWMM_2D_METAL_WINDOW=1 requires the window (the worker's init refuses,
    // naming them, the settings outside its scope: FaceProtocol.hpp windowOutOfScope); =0 keeps
    // face offload.
    bool use_window = false;
    if (metal_requested_) {
        const char* window = std::getenv("OPENSWMM_2D_METAL_WINDOW");
        if (window && std::strcmp(window, "1") == 0) {
            use_window = true;
        } else if (!window || std::strcmp(window, "0") != 0) {
            mw::WindowInit scope{};
            fillWindowScope(scope);
            use_window =
                mw::windowOutOfScope(scope.momentum, scope.order, scope.tiers, scope.features)
                    .empty();
        }
    }
    if (use_window) {
        metal_window_ = std::make_unique<metal::WindowClient>();
        metal_window_->request(packWindowInit());
        window_static_stale_ = false;
    } else if (metal_requested_) {
        if (diffusive_ || second_order_ || opts.advection || species_) {
            std::string uses;
            for (const auto& [on, what] :
                 {std::pair{diffusive_, "MOMENTUM_EQUATION DIFFUSIVE_WAVE"},
                  std::pair{second_order_, "RECONSTRUCTION_ORDER 2"},
                  std::pair{opts.advection, "ADVECTION YES"},
                  std::pair{species_, "pollutant transport rows"}})
                if (on)
                    uses += (uses.empty() ? "" : ", ") + std::string(what);
            throw std::invalid_argument("Metal face flow requires first-order water-only flow "
                                        "without advection; this model uses " +
                                        uses);
        }
        if (swe_)
            metal_swe_ = std::make_unique<metal::SurfaceClient>();
        else
            metal_faces_ = std::make_unique<metal::FaceClient>();
    }
#endif
    buildStatisticsArrays(mesh, state); // plan S5: the refresh arrays and the per-slot geometry
    sizeWindowPackets();                // plan S7: the request and result packets
    initialized_ = true;
}

// ===========================================================================
// Elementwise passes
// ===========================================================================

void ExplicitKokkosSurfaceSolver::reconstructAllDev() {
    const int nt = mesh_->n_triangles();
    auto vol = d_volume_, head = d_head_, depth = d_depth_;
    const CellClosure cell = closure();
    Kokkos::parallel_for(
        "reconstructAll", Kokkos::RangePolicy<ExecSpace>(0, nt), KOKKOS_LAMBDA(int i) {
            double e, d;
            cell.etaDepth(i, vol(i), e, d);
            head(i) = e;
            depth(i) = d;
        });
}

void ExplicitKokkosSurfaceSolver::settleAccumulatorsDev() {
    // Nothing booked since every side was last gathered: the sweep would read zeros on every
    // cell and change nothing (== serial settleAccumulators and its accumulators_pending_).
    if (!accumulators_pending_)
        return;
    accumulators_pending_ = false;
    const int nt = mesh_->n_triangles();
    auto vol = d_volume_, head = d_head_, depth = d_depth_;
    auto faccL = d_faccL_, faccR = d_faccR_;
    auto ptr = d_cell_ptr_, edge = d_cell_edge_;
    auto sign = d_sign_;
    auto area = d_tri_area_;
    auto fmxL = d_fmxL_, fmxR = d_fmxR_, fmyL = d_fmyL_, fmyR = d_fmyR_;
    auto qcx = d_qcx_, qcy = d_qcy_;
    const bool swe = swe_;
    const CellClosure cell = closure();
    const bool species = species_;
    const SpeciesRows rows = speciesRows();
    Kokkos::parallel_for(
        "settle", Kokkos::RangePolicy<ExecSpace>(0, nt), KOKKOS_LAMBDA(int i) {
            double pending = 0.0;
            for (int p = ptr(i); p < ptr(i + 1); ++p) {
                const int e = edge(p);
                if (sign(p) > 0.0) {
                    pending += faccL(e);
                    faccL(e) = 0.0;
                } else {
                    pending += faccR(e);
                    faccR(e) = 0.0;
                }
            }
            // The rows settle in the same sweep, or a re-tiered cell would
            // strand their mass as it would the water (== serial).
            if (species)
                rows.settle(i);
            if (swe) {
                // Settle the momentum of mass already applied, so a re-tiered
                // or deactivated cell does not pick it up stale (== serial).
                double dmx = 0.0, dmy = 0.0;
                for (int p = ptr(i); p < ptr(i + 1); ++p) {
                    const int e = edge(p);
                    if (sign(p) > 0.0) {
                        dmx += fmxL(e);
                        fmxL(e) = 0.0;
                        dmy += fmyL(e);
                        fmyL(e) = 0.0;
                    } else {
                        dmx += fmxR(e);
                        fmxR(e) = 0.0;
                        dmy += fmyR(e);
                        fmyR(e) = 0.0;
                    }
                }
                if (dmx != 0.0 || dmy != 0.0) {
                    const double A = area(i);
                    qcx(i) += dmx / A;
                    qcy(i) += dmy / A;
                }
            }
            if (pending == 0.0)
                return;
            double v = vol(i) + pending;
            vol(i) = (v > 0.0) ? v : 0.0;
            double e2, d2;
            cell.etaDepth(i, vol(i), e2, d2);
            head(i) = e2;
            depth(i) = d2;
        });
}

void ExplicitKokkosSurfaceSolver::lazySourcesDev(double t) {
    const double dt_lazy = t - t_last_sync_;
    if (dt_lazy <= 0.0)
        return;
    applied_host_stale_ = true;
    const int nt = mesh_->n_triangles();
    if (n_active_ == nt) {
        // Every cell is on the active list (rain on the whole grid): the sweep below would
        // return at its first test on each one. The clock still moves, as it does after a sweep.
        t_last_sync_ = t;
        return;
    }
    auto vol = d_volume_, head = d_head_, depth = d_depth_;
    auto rain = d_rain_, coup = d_coup_, evap = d_evap_, infil = d_infil_;
    auto evap_app = d_evap_applied_;
    auto infil_app = d_infil_applied_;
    auto coup_app = d_coupling_applied_;
    auto active = d_active_;
    auto area = d_tri_area_;
    const double dry = opts_->dry_depth;
    const CellClosure cell = closure();
    const bool species = species_;
    const SpeciesRows rows = speciesRows();
    Kokkos::parallel_for(
        "lazySources", Kokkos::RangePolicy<ExecSpace>(0, nt), KOKKOS_LAMBDA(int i) {
            if (active(i))
                return;
            const auto budget = sourceBudget(vol(i), depth(i), area(i), dt_lazy, dry, rain(i),
                                             coup(i), infil(i), evap(i));
            if (!budget.applied)
                return;
            if (species)
                rows.applySources(i, budget, area(i) * dt_lazy);
            infil_app(i) += budget.infiltration / area(i);
            coup_app(i) += budget.coupling;
            evap_app(i) += budget.evaporation;
            vol(i) = budget.volume;
            double e2, d2;
            cell.etaDepth(i, vol(i), e2, d2);
            head(i) = e2;
            depth(i) = d2;
        });
    t_last_sync_ = t;
}

// ===========================================================================
// Active set + tier rebuild (device compaction via parallel_scan)
// ===========================================================================

void ExplicitKokkosSurfaceSolver::syncAndRebuild(double t) {
    settleAccumulatorsDev();
    lazySourcesDev(t);

    const int nt = mesh_->n_triangles();
    const int ne = edges_.ne;
    // Band scales with H_MOVE, capped at the historical ±1 mm (== serial).
    const double band = std::min(0.001, 0.5 * opts_->h_move);
    const double h_on = opts_->h_move + band;
    const double h_off = std::max(0.0, opts_->h_move - band);

    auto active = d_active_, seed = d_scratch_, pin = d_pin_t0_;
    auto depth = d_depth_, coup = d_coup_;
    // Optional stresses and rotation can accelerate any wet neighbor: the
    // momentum-physics mode keeps every cell active (== serial marcher).
    const bool all_cells = physics_;
    auto flips = d_active_flips_;
    const SeedCells seeds{active, seed, pin, flips, depth, coup, h_on, h_off, all_cells};
    int n_seed = 0;
    if (front_rebuild_)
        Kokkos::parallel_reduce("seed", Kokkos::RangePolicy<ExecSpace>(0, nt), seeds, n_seed);
    else
        Kokkos::parallel_for("seed", Kokkos::RangePolicy<ExecSpace>(0, nt), seeds);
    // Gather a cell's halo flag from immutable seeds; concurrent stores of
    // the same value are still data races on host/device memory models. The halo pass writes
    // every cell's flag, so the seeds need no copy into it first.
    {
        auto ptr = d_cell_ptr_, edge = d_cell_edge_, left = d_cL_, right = d_cR_;
        Kokkos::parallel_for(
            "halo", Kokkos::RangePolicy<ExecSpace>(0, nt), KOKKOS_LAMBDA(int i) {
                int on = seed(i);
                for (int p = ptr(i); p < ptr(i + 1) && !on; ++p) {
                    const int e = edge(p), j = left(e) == i ? right(e) : left(e);
                    on = seed(j);
                }
                if (active(i) != on) {
                    active(i) = on;
                    Kokkos::atomic_store(&flips(0), 1);
                }
            });
    }
    h_on_front_ = h_on;
    // The front passes changed activity or tiers past what the halo and tier passes count.
    bool front_moved = false;
    if (front_rebuild_) {
        // A dry-bed front can cross several rings between two macro cycles:
        // widen the halo (Jacobi rings, == serial marcher) and mark its outer
        // ring, whose wetting triggers the next rebuild.
        auto ptr = d_cell_ptr_, edge = d_cell_edge_, left = d_cL_, right = d_cR_;
        if (n_seed != 0 && n_seed != nt) {
            front_moved = true;
            for (int ring = 1; ring < kFrontHaloRings; ++ring) {
                Kokkos::deep_copy(seed, active);
                Kokkos::parallel_for(
                    "halo_ring", Kokkos::RangePolicy<ExecSpace>(0, nt), KOKKOS_LAMBDA(int i) {
                        if (seed(i))
                            return;
                        for (int p = ptr(i); p < ptr(i + 1); ++p) {
                            const int e = edge(p), j = left(e) == i ? right(e) : left(e);
                            if (seed(j)) {
                                active(i) = 1;
                                return;
                            }
                        }
                    });
            }
        }
        auto frontier = d_frontier_;
        auto ctrl = d_ctrl_;
        Kokkos::parallel_for(
            "frontier", Kokkos::RangePolicy<ExecSpace>(0, nt), KOKKOS_LAMBDA(int i) {
                int f = 0;
                if (active(i))
                    for (int p = ptr(i); p < ptr(i + 1) && !f; ++p) {
                        const int e = edge(p), j = left(e) == i ? right(e) : left(e);
                        f = active(j) ? 0 : 1;
                    }
                frontier(i) = f;
                if (i == 0)
                    ctrl(1) = 0.0; // the breach flag starts over with the new outer ring
            });
        front_breach_ = false;
    }

    // Per-cell CFL dt + exact min-reduce → dt0.
    if (diffusive_)
        refreshDiffusiveSlopes(false);
    auto dtcell = d_dtcell_;
    auto lchar = d_lchar_;
    auto qcx = d_qcx_, qcy = d_qcy_;
    auto mann = d_mannings_n_, dw_slope = d_dw_slope_, lpos = d_lpos_;
    const bool perot = have_perot_, diffusive = diffusive_, swe = swe_;
    const double alpha = opts_->cfl_number, dry = opts_->dry_depth;
    const double fr_max = opts_->froude_max, dh_eps = opts_->flux_dh_eps;
    const double beta = opts_->exchange_beta;
    const double dt_max = opts_->max_timestep;
    double dt0 = 1.0e30;
    Kokkos::parallel_reduce(
        "cfl_min", Kokkos::RangePolicy<ExecSpace>(0, nt),
        KOKKOS_LAMBDA(int i, double& mn) {
            if (!active(i)) {
                dtcell(i) = 1.0e30;
                return;
            }
            const double h = depth(i);
            double dt = 1.0e30;
            if (h > dry) {
                if (diffusive) {
                    // The explicit-diffusion bound replaces the gravity-wave one (== serial).
                    const double lc = lchar(i);
                    dt = diffusive::cellDiffusiveDt(alpha, lc, h, mann(i), dw_slope(i),
                                                    dh_eps / (lc > 1.0e-9 ? lc : 1.0e-9), beta);
                } else if (swe) {
                    // Cell momentum over depth, against the positivity length.
                    const double speed =
                        (h > 1.0e-6) ? inertial::qMagnitude(qcx(i), qcy(i)) / h : 0.0;
                    dt = inertial::cellCflDt(alpha, lpos(i), h, speed);
                } else {
                    double speed = 0.0;
                    if (perot && h > 1.0e-6)
                        speed = inertial::cflCellSpeed(qcx(i), qcy(i), h, fr_max);
                    dt = inertial::cellCflDt(alpha, lchar(i), h, speed);
                }
            }
            dt = (dt < dt_max) ? dt : dt_max;
            dtcell(i) = dt;
            if (dt < mn)
                mn = dt;
        },
        Kokkos::Min<double>(dt0));
    if (dt0 >= 1.0e30)
        dt0 = opts_->max_timestep; // fully quiescent
    dt0_ = dt0;

    // Tier assignment (active cells only; stale tiers persist like serial).
    const int K = K_;
    // LTS_WINDOW_ALIGN (== serial syncAndRebuild): a window that holds no macro cycle at this
    // base runs ONE tiered cycle of 2^j substeps (advance), so the tiers are assigned against
    // that cycle's base, capped at j, with the serial marcher's 10 % headroom against the
    // tighten-only refresh between rebuilds. dt0_ then becomes the finest step the assigned
    // tiers allow (below, after the front pull-down).
    constexpr double align_headroom = 0.1;
    rebuild_aligned_ = false;
    double tier_base = dt0;
    int tier_cap = K - 1;
    if (windowAligned() && align_span_ > 0.0 && align_span_ < (1 << (K - 1)) * dt0) {
        int j = 0;
        while ((1 << j) * dt0 < align_span_)
            ++j;
        tier_base = (1.0 + align_headroom) * align_span_ / (1 << j);
        tier_cap = j;
        align_j_ = j;
        rebuild_aligned_ = true;
    }
    // (refreshDt0 below re-evaluates this reduction between rebuilds,
    //  tighten-only — growth waits for the tier reassignment here.)
    auto tier = d_tier_;
    // The step the assigned tiers allow (below) comes out of this pass, unless the front
    // pull-down lowers tiers after it.
    double finest = 1.0e30;
    int changed = 0;
    Kokkos::parallel_reduce(
        "tier_assign", Kokkos::RangePolicy<ExecSpace>(0, nt),
        TierAssign{active, pin, tier, d_active_flips_, dtcell, coup, tier_base, K, tier_cap},
        Kokkos::Min<double>(finest), Kokkos::Sum<int>(changed));

    if (front_rebuild_) {
        // Dry halo cells got the coarsest tier, so a front could enter them
        // only once per macro cycle. Pull each dry active cell down to the
        // finest tier among its active neighbors. The serial marcher does this
        // as a Gauss-Seidel sweep over the edges, whose result depends on the
        // edge order, so it runs on the host in that same order: since plan S6
        // over the compact list of the edges that can act (frontPullDown).
        front_moved = frontPullDown() || front_moved;
    }
    if (rebuild_aligned_) {
        // The base step the aligned tiers allow: min over the active cells of the cell's own
        // step at its tier (>= tier_base by construction, except for a pinned cell whose own
        // step is shorter). Exact and order-independent, like the reduction above (== serial).
        if (front_moved) {
            finest = 1.0e30;
            Kokkos::parallel_reduce(
                "aligned_finest", Kokkos::RangePolicy<ExecSpace>(0, nt),
                KOKKOS_LAMBDA(int i, double& mn) {
                    if (!active(i))
                        return;
                    const double own = dtcell(i) / (1 << tier(i));
                    if (own < mn)
                        mn = own;
                },
                Kokkos::Min<double>(finest));
        }
        dt0_ = finest < 1.0e30 ? finest : opts_->max_timestep;
    }

    // Same activity and tiers as at the last rebuild: the face tiers and the compact lists below
    // would come out as they are.
    if (lists_current_ && changed == 0 && !front_moved) {
        for (int k = 0; k < K; ++k)
            tier_occupancy_[static_cast<std::size_t>(k)] += tier_off_[k + 1] - tier_off_[k];
        telemetry_.emplace_back(t, n_active_);
        return;
    }

    // Face tiers (min of incident, both-active) + stale-momentum zero.
    auto ftier = d_face_tier_;
    auto qv = d_q_;
    {
        auto cLv = d_cL_, cRv = d_cR_;
        Kokkos::parallel_for(
            "face_tier", Kokkos::RangePolicy<ExecSpace>(0, ne), KOKKOS_LAMBDA(int e) {
                const int a = cLv(e), b = cRv(e);
                if (active(a) && active(b)) {
                    const int ta = tier(a), tb = tier(b);
                    ftier(e) = (ta < tb) ? ta : tb;
                } else {
                    ftier(e) = K; // sentinel: not marched
                    qv(e) = 0.0;
                }
            });
    }

    // Compact per-tier lists (ascending order == serial push_back order).
    compactByTier(); // plan S6: one keyed scan per list instead of one plain scan per tier
    lists_current_ = true;

    telemetry_.emplace_back(t, n_active_);
}

namespace {
/// Per-tier running counts of a keyed compaction scan (plan S6); nine slots cover K <= 8 tiers.
struct TierCounts {
    int c[9];
    KOKKOS_INLINE_FUNCTION TierCounts() {
        for (int k = 0; k < 9; ++k)
            c[k] = 0;
    }
    KOKKOS_INLINE_FUNCTION TierCounts& operator+=(const TierCounts& o) {
        for (int k = 0; k < 9; ++k)
            c[k] += o.c[k];
        return *this;
    }
};

/// One scan over cells or faces: each kept item learns its position within its tier (ascending
/// index, as the per-tier scans listed them) and the scan's total counts every tier.
struct KeyedCompaction {
    using value_type = TierCounts;
    IView key, keep, pos;
    int sentinel;
    KOKKOS_INLINE_FUNCTION void operator()(int i, value_type& upd, bool final_pass) const {
        if (keep.extent(0) != 0 && !keep(i))
            return;
        const int k = key(i);
        if (k < 0 || k >= sentinel)
            return;
        if (final_pass)
            pos(i) = upd.c[k];
        upd.c[k] += 1;
    }
    KOKKOS_INLINE_FUNCTION void join(value_type& dst, const value_type& src) const { dst += src; }
    KOKKOS_INLINE_FUNCTION void init(value_type& v) const {
        for (int k = 0; k < 9; ++k)
            v.c[k] = 0;
    }
};
} // namespace

void ExplicitKokkosSurfaceSolver::compactByTier() {
    const int nt = mesh_->n_triangles();
    const int ne = edges_.ne;
    const int K = K_;
    auto active = d_active_, tier = d_tier_, ftier = d_face_tier_;
    auto cells_c = d_cells_compact_, edges_c = d_edges_compact_;
    auto cell_pos = d_scratch_, edge_pos = d_edge_scratch_;
    // Cells: active ones keyed by tier.
    TierCounts cells;
    Kokkos::parallel_scan("compact_cells_keyed", Kokkos::RangePolicy<ExecSpace>(0, nt),
                          KeyedCompaction{tier, active, cell_pos, K}, cells);
    Kokkos::Array<int, 9> off{};
    off[0] = 0;
    for (int k = 0; k < K; ++k) {
        tier_off_[k] = off[k];
        off[k + 1] = off[k] + cells.c[k];
        tier_occupancy_[static_cast<std::size_t>(k)] += cells.c[k];
    }
    tier_off_[K] = off[K];
    n_active_ = off[K];
    Kokkos::parallel_for(
        "compact_cells_place", Kokkos::RangePolicy<ExecSpace>(0, nt), KOKKOS_LAMBDA(int i) {
            if (active(i))
                cells_c(off[tier(i)] + cell_pos(i)) = i;
        });
    // Faces: keyed by face tier, the sentinel K excluded.
    TierCounts faces;
    Kokkos::parallel_scan("compact_edges_keyed", Kokkos::RangePolicy<ExecSpace>(0, ne),
                          KeyedCompaction{ftier, IView(), edge_pos, K}, faces);
    Kokkos::Array<int, 9> foff{};
    foff[0] = 0;
    for (int k = 0; k < K; ++k) {
        ftier_off_[k] = foff[k];
        foff[k + 1] = foff[k] + faces.c[k];
    }
    ftier_off_[K] = foff[K];
    Kokkos::parallel_for(
        "compact_edges_place", Kokkos::RangePolicy<ExecSpace>(0, ne), KOKKOS_LAMBDA(int e) {
            const int k = ftier(e);
            if (k < K)
                edges_c(foff[k] + edge_pos(e)) = e;
        });
    // Vertices (order 2): keyed by the finest tier among the active cells that reach them, so a
    // HANCOCK substep refits the bounds of exactly the vertices its due tiers read, and a global
    // step those of every active cell (B3). A vertex no active cell reaches is in no segment.
    if (d_verts_compact_.extent(0) != 0) {
        const int nv = mesh_->n_vertices();
        // One tier: the list only drops the vertices no active cell reaches, and building it costs
        // about as much as refitting the bounds of 40 % of the vertices, so the kernel walks every
        // vertex directly unless at least half the cells are inactive.
        verts_identity_ = (K == 1 && 2 * n_active_ >= nt);
        if (verts_identity_) {
            vtier_off_[0] = 0;
            vtier_off_[1] = nv;
        } else {
            auto vs_ptr = d_vs_ptr_, vs_idx = d_vs_idx_;
            auto vkey = d_vert_key_, vpos = d_vert_scratch_, verts_c = d_verts_compact_;
            Kokkos::parallel_for(
                "vertex_tier_key", Kokkos::RangePolicy<ExecSpace>(0, nv), KOKKOS_LAMBDA(int v) {
                    int k = K;
                    for (int p = vs_ptr(v); p < vs_ptr(v + 1); ++p) {
                        const int j = vs_idx(p);
                        if (active(j) && tier(j) < k)
                            k = tier(j);
                    }
                    vkey(v) = k;
                });
            TierCounts verts;
            Kokkos::parallel_scan("compact_verts_keyed", Kokkos::RangePolicy<ExecSpace>(0, nv),
                                  KeyedCompaction{vkey, IView(), vpos, K}, verts);
            Kokkos::Array<int, 9> voff{};
            voff[0] = 0;
            for (int k = 0; k < K; ++k) {
                vtier_off_[k] = voff[k];
                voff[k + 1] = voff[k] + verts.c[k];
            }
            vtier_off_[K] = voff[K];
            Kokkos::parallel_for(
                "compact_verts_place", Kokkos::RangePolicy<ExecSpace>(0, nv), KOKKOS_LAMBDA(int v) {
                    const int k = vkey(v);
                    if (k < K)
                        verts_c(voff[k] + vpos(v)) = v;
                });
        }
    }
}

bool ExplicitKokkosSurfaceSolver::frontPullDown() {
    // The host pass walked every edge in ascending order, lowering a dry cell's tier to its
    // neighbor's where both are active, for up to kFrontHaloRings passes. Activity and dryness
    // do not change during the pass, so only edges with both cells active and one of them dry
    // can ever act: the same pass over that compact list, in the same order, lowers the same
    // tiers. Six ints per candidate cross instead of three cell-sized arrays.
    const int ne = edges_.ne;
    const double dry_depth = opts_->dry_depth;
    auto active = d_active_, tier = d_tier_;
    auto depth = d_depth_;
    auto cL = d_cL_, cR = d_cR_;
    auto list = d_edge_scratch_;
    int count = 0;
    Kokkos::parallel_scan(
        "front_candidates", Kokkos::RangePolicy<ExecSpace>(0, ne),
        KOKKOS_LAMBDA(int e, int& upd, bool fin) {
            const int a = cL(e), b = cR(e);
            const int f =
                (active(a) && active(b) && (depth(a) <= dry_depth || depth(b) <= dry_depth)) ? 1
                                                                                             : 0;
            if (fin && f)
                list(upd) = e;
            upd += f;
        },
        count);
    if (count == 0)
        return false;
    const std::size_t words = 6 * static_cast<std::size_t>(count);
    if (d_front_pack_.extent(0) < words)
        d_front_pack_ = IView(
            Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string("front_pack")), words);
    auto pack = d_front_pack_;
    Kokkos::parallel_for(
        "front_pack", Kokkos::RangePolicy<ExecSpace>(0, count), KOKKOS_LAMBDA(int k) {
            const int e = list(k), a = cL(e), b = cR(e);
            pack(6 * k) = a;
            pack(6 * k + 1) = b;
            pack(6 * k + 2) = depth(a) <= dry_depth ? 1 : 0;
            pack(6 * k + 3) = depth(b) <= dry_depth ? 1 : 0;
            pack(6 * k + 4) = tier(a);
            pack(6 * k + 5) = tier(b);
        });
    Kokkos::fence();
    auto pack_h = Kokkos::create_mirror_view_and_copy(
        Kokkos::HostSpace(), Kokkos::subview(d_front_pack_, std::make_pair(std::size_t(0), words)));
    std::vector<int>& tier_of = front_tier_host_; // -1 outside the candidate cells
    for (int k = 0; k < count; ++k) {
        tier_of[static_cast<std::size_t>(pack_h(6 * k))] = pack_h(6 * k + 4);
        tier_of[static_cast<std::size_t>(pack_h(6 * k + 1))] = pack_h(6 * k + 5);
    }
    for (int ring = 0; ring < kFrontHaloRings; ++ring) {
        bool changed = false;
        for (int k = 0; k < count; ++k) {
            const std::size_t a = static_cast<std::size_t>(pack_h(6 * k));
            const std::size_t b = static_cast<std::size_t>(pack_h(6 * k + 1));
            if (pack_h(6 * k + 2) && tier_of[a] > tier_of[b]) {
                tier_of[a] = tier_of[b];
                changed = true;
            }
            if (pack_h(6 * k + 3) && tier_of[b] > tier_of[a]) {
                tier_of[b] = tier_of[a];
                changed = true;
            }
        }
        if (!changed)
            break;
    }
    front_fix_host_.clear();
    for (int k = 0; k < count; ++k)
        for (int side = 0; side < 2; ++side) {
            const std::size_t c = static_cast<std::size_t>(pack_h(6 * k + side));
            if (tier_of[c] >= 0 && tier_of[c] != pack_h(6 * k + 4 + side)) {
                front_fix_host_.push_back(static_cast<int>(c));
                front_fix_host_.push_back(tier_of[c]);
                tier_of[c] = -1; // written once; the sentinel also clears the entry
            }
        }
    for (int k = 0; k < count; ++k) {
        tier_of[static_cast<std::size_t>(pack_h(6 * k))] = -1;
        tier_of[static_cast<std::size_t>(pack_h(6 * k + 1))] = -1;
    }
    if (front_fix_host_.empty())
        return false;
    d_front_fix_ = devCopy("front_fix", front_fix_host_);
    auto fix = d_front_fix_;
    Kokkos::parallel_for(
        "front_fix",
        Kokkos::RangePolicy<ExecSpace>(0, static_cast<int>(front_fix_host_.size() / 2)),
        KOKKOS_LAMBDA(int k) { tier(fix(2 * k)) = fix(2 * k + 1); });
    return true;
}

void ExplicitKokkosSurfaceSolver::refreshDt0() {
    launchDtCandidate();
    pollControl();
}

void ExplicitKokkosSurfaceSolver::launchDtCandidate() {
    // Tighten-only dt0_ refresh between rebuilds (== serial marcher): depths
    // evolve for up to kRebuildEveryCycles macro cycles on a frozen dt0_, so
    // the realized CFL could exceed the configured bound. Tightening is safe
    // (every tier still satisfies dt_cell ≥ 2^k·dt0); growth waits for the
    // syncAndRebuild tier reassignment. Plan S6: the minimum is reduced into
    // the control packet and applied by pollControl, so the cycle's one
    // readback carries it.
    if (n_active_ == 0)
        return;
    if (diffusive_)
        refreshDiffusiveSlopes(true);
    // Over the compact active list (B3): a minimum is the same without the cells that contribute
    // nothing, and the list is the active set until the next rebuild.
    auto list = d_cells_compact_;
    auto tier = d_tier_;
    auto depth = d_depth_;
    auto lchar = d_lchar_;
    auto qcx = d_qcx_, qcy = d_qcy_;
    auto mann = d_mannings_n_, dw_slope = d_dw_slope_, lpos = d_lpos_;
    const bool perot = have_perot_, diffusive = diffusive_, swe = swe_;
    const double alpha = opts_->cfl_number, dry = opts_->dry_depth;
    const double fr_max = opts_->froude_max, dh_eps = opts_->flux_dh_eps;
    const double beta = opts_->exchange_beta;
    // The minimum lands in the control packet on the device; pollControl reads it with the
    // range check and the breach flag in one readback, then applies it to dt0_.
    auto candidate = Kokkos::subview(d_ctrl_, 2);
    Kokkos::parallel_reduce(
        "cfl_refresh", Kokkos::RangePolicy<ExecSpace>(0, tier_off_[K_]),
        KOKKOS_LAMBDA(int idx, double& mn) {
            const int i = list(idx);
            const double h = depth(i);
            if (h <= dry)
                return;
            double dt;
            if (diffusive) {
                const double lc = lchar(i);
                dt = diffusive::cellDiffusiveDt(alpha, lc, h, mann(i), dw_slope(i),
                                                dh_eps / (lc > 1.0e-9 ? lc : 1.0e-9), beta);
            } else if (swe) {
                const double speed = (h > 1.0e-6) ? inertial::qMagnitude(qcx(i), qcy(i)) / h : 0.0;
                dt = inertial::cellCflDt(alpha, lpos(i), h, speed);
            } else {
                double speed = 0.0;
                if (perot && h > 1.0e-6)
                    speed = inertial::cflCellSpeed(qcx(i), qcy(i), h, fr_max);
                dt = inertial::cellCflDt(alpha, lchar(i), h, speed);
            }
            dt /= (1 << tier(i));
            if (dt < mn)
                mn = dt;
        },
        Kokkos::Min<double, MemSpace>(candidate));
    dt_candidate_pending_ = true;
}

void ExplicitKokkosSurfaceSolver::pollControl() {
    double ctrl[3];
    if constexpr (kHostResident) {
        Kokkos::fence();
        ctrl[0] = d_ctrl_(0);
        ctrl[1] = d_ctrl_(1);
        ctrl[2] = d_ctrl_(2);
    } else {
        Kokkos::View<double*, Kokkos::HostSpace, Kokkos::MemoryTraits<Kokkos::Unmanaged>> h(ctrl,
                                                                                            3);
        Kokkos::deep_copy(h, d_ctrl_);
    }
    if (ctrl[0] < mesh_->n_triangles())
        throw std::runtime_error("FULL_SWE pressure or momentum exceeds finite range at cell " +
                                 std::to_string(static_cast<int>(ctrl[0])));
    if (ctrl[1] != 0.0)
        front_breach_ = true;
    if (dt_candidate_pending_) {
        if (ctrl[2] < dt0_) // refreshDt0's `if (fresh < dt0_) dt0_ = fresh`
            dt0_ = ctrl[2];
        dt_candidate_pending_ = false;
    }
}

void ExplicitKokkosSurfaceSolver::collapseToGlobalDt() {
    // Tail landing: everything active drops to tier 0 (serial semantics).
    settleAccumulatorsDev();
    const int nt = mesh_->n_triangles();
    const int ne = edges_.ne;
    const int K = K_;
    auto active = d_active_;
    auto tier = d_tier_;
    Kokkos::parallel_for(
        "collapse_cells", Kokkos::RangePolicy<ExecSpace>(0, nt), KOKKOS_LAMBDA(int i) {
            if (active(i))
                tier(i) = 0;
        });
    auto ftier = d_face_tier_;
    {
        auto cLv = d_cL_, cRv = d_cR_;
        Kokkos::parallel_for(
            "collapse_faces", Kokkos::RangePolicy<ExecSpace>(0, ne), KOKKOS_LAMBDA(int e) {
                if (active(cLv(e)) && active(cRv(e)))
                    ftier(e) = 0;
                else
                    ftier(e) = K;
            });
    }
    auto cells_c = d_cells_compact_;
    auto edges_c = d_edges_compact_;
    int count = 0;
    Kokkos::parallel_scan(
        "collapse_compact_cells", Kokkos::RangePolicy<ExecSpace>(0, nt),
        KOKKOS_LAMBDA(int i, int& upd, bool fin) {
            const int f = active(i) ? 1 : 0;
            if (fin && f)
                cells_c(upd) = i;
            upd += f;
        },
        count);
    int fcount = 0;
    Kokkos::parallel_scan(
        "collapse_compact_edges", Kokkos::RangePolicy<ExecSpace>(0, ne),
        KOKKOS_LAMBDA(int e, int& upd, bool fin) {
            const int f = (ftier(e) == 0) ? 1 : 0;
            if (fin && f)
                edges_c(upd) = e;
            upd += f;
        },
        fcount);
    for (int k = 1; k <= K; ++k) {
        tier_off_[k] = count;
        ftier_off_[k] = fcount;
    }
    tier_off_[0] = ftier_off_[0] = 0;
    n_active_ = count;
}

// ===========================================================================
// Marching kernels
// ===========================================================================

void ExplicitKokkosSurfaceSolver::refreshConveyance() {
    if (!edges_.refreshConveyance(*mesh_))
        return;
    devRefresh(d_conveyance_, edges_.conveyance);
    if (d_slot_conv_.extent(0) == mesh_->edge_conveyance.size())
        devRefresh(d_slot_conv_, mesh_->edge_conveyance); // the velocity least squares (plan S5)
#ifdef OPENSWMM_ENABLE_METAL_FACES
    window_static_stale_ = true;
#endif
    auto conv = d_conveyance_, q = d_q_;
    Kokkos::parallel_for(
        "close_faces", Kokkos::RangePolicy<ExecSpace>(0, edges_.ne), KOKKOS_LAMBDA(int e) {
            if (conv(e) == 0.0)
                q(e) = 0.0;
        });
    if (!have_perot_)
        return;
    auto ptr = d_cell_ptr_, edge = d_cell_edge_;
    auto sign = d_sign_, xi = d_xi_, mx = d_mx_, my = d_my_;
    auto cx = d_tri_cx_, cy = d_tri_cy_, area = d_tri_area_;
    auto qcx = d_qcx_, qcy = d_qcy_;
    const bool li = !diffusive_;
    Kokkos::parallel_for(
        "refresh_cell_discharge", Kokkos::RangePolicy<ExecSpace>(0, mesh_->n_cells()),
        KOKKOS_LAMBDA(int i) {
            double sx = 0.0, sy = 0.0;
            for (int p = ptr(i); p < ptr(i + 1); ++p) {
                const int e = edge(p);
                double f = sign(p) * q(e) * xi(e);
                if (li)
                    f *= conv(e);
                sx += f * (mx(e) - cx(i));
                sy += f * (my(e) - cy(i));
            }
            qcx(i) = sx / area(i);
            qcy(i) = sy / area(i);
        });
    auto cells = d_bc_cell_, slots = d_bc_slot_, vertices = d_cell_v_, nvv = d_nv_;
    auto bc_q = d_bc_q_, length = d_edge_length_, vx = d_vx_, vy = d_vy_;
    const int nbc = static_cast<int>(bc_cell_host_.size());
    // Serial perimeter pass: several boundary slots can belong to the same cell.
    Kokkos::parallel_for(
        "refresh_boundary_discharge", Kokkos::RangePolicy<ExecSpace>(0, 1), KOKKOS_LAMBDA(int) {
            for (int k = 0; k < nbc; ++k) {
                const int i = cells(k), slot = slots(k), edge = slot % kMaxCellVerts;
                const int va = vertices(i * kMaxCellVerts + (edge + 1) % nvv(i));
                const int vb = vertices(i * kMaxCellVerts + (edge + 2) % nvv(i));
                const double mx = 0.5 * (vx(va) + vx(vb)), my = 0.5 * (vy(va) + vy(vb));
                const double fo = -bc_q(k) * length(slot), inv_a = 1.0 / area(i);
                qcx(i) += fo * (mx - cx(i)) * inv_a;
                qcy(i) += fo * (my - cy(i)) * inv_a;
            }
        });
}

void ExplicitKokkosSurfaceSolver::fireFaces(int k, double dt_f, bool global_step) {
    const int lo = global_step ? 0 : ftier_off_[k];
    const int hi = global_step ? ftier_off_[K_] : ftier_off_[k + 1];
    if (lo >= hi)
        return;
    accumulators_pending_ = true; // the only writer of the side accumulators and the row gathers
#ifdef OPENSWMM_ENABLE_METAL_FACES
    if (metal_faces_)
        metal_faces_->inputs.resize(hi - lo);
    auto* const packed = metal_faces_ ? metal_faces_->inputs.data() : nullptr;
#endif
    if (diffusive_) {
        fireFacesDiffusive(lo, hi, dt_f, global_step);
        return;
    }
    if (swe_) {
        fireFacesSwe(lo, hi, dt_f, global_step);
        return;
    }
    auto list = d_edges_compact_;
    auto cLv = d_cL_, cRv = d_cR_;
    auto head = d_head_, vol = d_volume_;
    auto qv = d_q_, faccL = d_faccL_, faccR = d_faccR_;
    auto zface = d_zface_, inv_dx = d_inv_dx_, n2 = d_n2_, xi = d_xi_, conv = d_conveyance_;
    auto ze_lo = d_ze_lo_, ze_hi = d_ze_hi_;
    auto nxv = d_nx_, nyv = d_ny_;
    auto qcx = d_qcx_, qcy = d_qcy_;
    auto depthv = d_depth_;
    auto tier = d_tier_, ftier = d_face_tier_;
    const bool perot = have_perot_;
    // VFR_FACE: B&S Eq. 14 at the shared edge's true crest (== serial branch).
    const bool vfr_face = (opts_->face_reconstruction == FaceDepth2D::VFR_FACE);
    const double theta = opts_->theta;
    const bool physical_time_blend = opts_->theta_reference_step > 0.0;
    const double blend = inertial::momentumBlendFraction(theta, dt_f, opts_->theta_reference_step);
    const double dry = opts_->dry_depth;
    const double fr_max = opts_->froude_max;
    const double beta3 = opts_->exchange_beta / 3.0, beta4 = opts_->exchange_beta / 4.0;
    const bool quads = has_quads_;
    auto nvv = d_nv_;
    const bool advect = opts_->advection;
    const bool species = species_;
    const SpeciesRows rows = speciesRows();
    Kokkos::parallel_for(
        "fireFaces", Kokkos::RangePolicy<ExecSpace>(lo, hi), KOKKOS_LAMBDA(int idx) {
#ifdef OPENSWMM_ENABLE_METAL_FACES
            if (packed)
                packed[idx - lo] = {};
#endif
            const int e = list(idx);
            if (conv(e) == 0.0) {
                qv(e) = 0.0;
                return;
            }
            const double width = xi(e) * conv(e);
            const int a = cLv(e), b = cRv(e);
            const double hf = vfr_face
                                  ? inertial::faceFlowDepthVfr(head(a), head(b), ze_lo(e), ze_hi(e))
                                  : inertial::faceFlowDepth(head(a), head(b), zface(e));
            if (hf <= dry) {
                qv(e) = 0.0;
                return;
            }
            double qhat = qv(e);
            double q_mag = std::fabs(qv(e));
            if (perot) {
                const double qfx = 0.5 * (qcx(a) + qcx(b));
                const double qfy = 0.5 * (qcy(a) + qcy(b));
                const double qn = qfx * nxv(e) + qfy * nyv(e);
                qhat = physical_time_blend ? qv(e) + blend * (qn - qv(e))
                                           : theta * qv(e) + (1.0 - theta) * qn;
                // Vector friction magnitude, floored at |q_n| (== serial).
                const double qm = inertial::qMagnitude(qfx, qfy);
                if (qm > q_mag)
                    q_mag = qm;
            }
            double deta = head(b) - head(a);
            if (std::fabs(deta) < inertial::kEtaDeadband)
                deta = 0.0;
            const double slope = deta * inv_dx(e);
            // Convective momentum flux (ADVECTION, opt-in) — == serial branch:
            // both cells wet, else the pure local-inertial law holds the front.
            double adv = 0.0;
            if (advect && perot) {
                const double hL = depthv(a), hR = depthv(b);
                if (hL > dry && hR > dry) {
                    const double unL = (qcx(a) * nxv(e) + qcy(a) * nyv(e)) / hL;
                    const double unR = (qcx(b) * nxv(e) + qcy(b) * nyv(e)) / hR;
                    adv = inertial::inertialAdvection(qv(e), unL, hL, unR, hR, inv_dx(e));
                }
            }
#ifdef OPENSWMM_ENABLE_METAL_FACES
            if (packed) {
                const double ba = (quads && nvv(a) == 4) ? beta4 : beta3;
                const double bb = (quads && nvv(b) == 4) ? beta4 : beta3;
                // The worker spends the exporter's share of its volume. Like the
                // host branch below, a face fires 2^(tier(cell) - ftier(e)) times
                // per firing of that cell, so each firing gets that fraction.
                const int ra = global_step ? 1 : (1 << (tier(a) - ftier(e)));
                const int rb = global_step ? 1 : (1 << (tier(b) - ftier(e)));
                packed[idx - lo] = {float(hf),
                                    float(qhat),
                                    float(slope),
                                    float(n2(e)),
                                    float(q_mag),
                                    float(width),
                                    float(ba / ra * std::max(0., vol(a))),
                                    float(bb / rb * std::max(0., vol(b)))};
                return;
            }
#endif
            double qn1 =
                inertial::inertialFaceUpdate(qv(e), qhat, hf, dt_f, slope, n2(e), q_mag, adv);
            qn1 = inertial::froudeCap(qn1, hf, fr_max);

            const int exp_cell = (qn1 > 0.0) ? a : b;
            const int refire = global_step ? 1 : (1 << (tier(exp_cell) - ftier(e)));
            const double vmax = vol(exp_cell) > 0.0 ? vol(exp_cell) : 0.0;
            const double beta_share = (quads && nvv(exp_cell) == 4) ? beta4 : beta3;
            const double budget = beta_share / refire * vmax;
            const double take = std::fabs(qn1) * width * dt_f;
            if (take > budget)
                qn1 *= (take > 0.0) ? budget / take : 0.0;
            qv(e) = qn1;

            const double dM = qn1 * width * dt_f;
            faccL(e) -= dM;
            faccR(e) += dM;
            if (species)
                rows.bookFace(e, a, b, dM, hf, dt_f, global_step, xi(e), inv_dx(e), conv(e));
        });
#ifdef OPENSWMM_ENABLE_METAL_FACES
    if (metal_faces_) {
        ExecSpace().fence();
        metal_faces_->run({float(dt_f), float(dry), float(fr_max)});
        auto* const fluxes = metal_faces_->outputs.data();
        Kokkos::parallel_for(
            "applyMetalFaceFlux", Kokkos::RangePolicy<ExecSpace>(lo, hi), KOKKOS_LAMBDA(int idx) {
                const int e = list(idx);
                const auto f = fluxes[idx - lo];
                qv(e) = f.q;
                faccL(e) -= double(f.transfer);
                faccR(e) += double(f.transfer);
            });
        ExecSpace().fence();
    }
#endif
    face_passes_ += (hi - lo);
}

// MOMENTUM_EQUATION DIFFUSIVE_WAVE: Manning quasi-steady face discharge. The
// arithmetic and its order follow ExplicitInertialSolver::fireFacesDiffusive.
void ExplicitKokkosSurfaceSolver::fireFacesDiffusive(int lo, int hi, double dt_f,
                                                     bool global_step) {
    auto list = d_edges_compact_;
    auto cLv = d_cL_, cRv = d_cR_;
    auto head = d_head_, vol = d_volume_;
    auto qv = d_q_, faccL = d_faccL_, faccR = d_faccR_;
    auto zface = d_zface_, inv_dx = d_inv_dx_, nf = d_n_face_, xi = d_xi_, conv = d_conveyance_;
    auto ze_lo = d_ze_lo_, ze_hi = d_ze_hi_;
    auto tier = d_tier_, ftier = d_face_tier_;
    const bool vfr_face = (opts_->face_reconstruction == FaceDepth2D::VFR_FACE);
    const double dry = opts_->dry_depth, dh_eps = opts_->flux_dh_eps;
    const double beta3 = opts_->exchange_beta / 3.0, beta4 = opts_->exchange_beta / 4.0;
    const bool quads = has_quads_;
    auto nvv = d_nv_;
    const bool species = species_;
    const SpeciesRows rows = speciesRows();
    Kokkos::parallel_for(
        "fireFacesDiffusive", Kokkos::RangePolicy<ExecSpace>(lo, hi), KOKKOS_LAMBDA(int idx) {
            const int e = list(idx);
            const int a = cLv(e), b = cRv(e);
            const double hf = vfr_face
                                  ? inertial::faceFlowDepthVfr(head(a), head(b), ze_lo(e), ze_hi(e))
                                  : inertial::faceFlowDepth(head(a), head(b), zface(e));
            if (hf <= dry) {
                qv(e) = 0.0;
                return;
            }
            double deta = head(b) - head(a);
            if (std::fabs(deta) < inertial::kEtaDeadband)
                deta = 0.0;
            const double slope = deta * inv_dx(e);
            const double s_eps = dh_eps * inv_dx(e);
            double qn1 = diffusive::faceDischarge(hf, slope, nf(e), s_eps);
            qn1 *= conv(e);

            const int exp_cell = (qn1 > 0.0) ? a : b;
            const int refire = global_step ? 1 : (1 << (tier(exp_cell) - ftier(e)));
            const double vmax = vol(exp_cell) > 0.0 ? vol(exp_cell) : 0.0;
            const double beta_share = (quads && nvv(exp_cell) == 4) ? beta4 : beta3;
            const double budget = beta_share / refire * vmax;
            const double take = std::fabs(qn1) * xi(e) * dt_f;
            if (take > budget)
                qn1 *= (take > 0.0) ? budget / take : 0.0;
            qv(e) = qn1;

            const double dM = qn1 * xi(e) * dt_f;
            faccL(e) -= dM;
            faccR(e) += dM;
            if (species)
                rows.bookFace(e, a, b, dM, hf, dt_f, global_step, xi(e), inv_dx(e), 1.0);
        });
    face_passes_ += (hi - lo);
}

// MOMENTUM_EQUATION FULL_SWE, first order: Godunov face flux (SweKernels.hpp).
// The arithmetic and its order follow ExplicitInertialSolver::fireFacesSwe.
void ExplicitKokkosSurfaceSolver::fireFacesSwe(int lo, int hi, double dt_f, bool global_step) {
    const int nt = mesh_->n_triangles();
    auto head = d_head_, depth = d_depth_, vol = d_volume_;
    auto qcx = d_qcx_, qcy = d_qcy_;
    const double dry = opts_->dry_depth;
    // The finite-range check of this state (sweOutOfRange) is written by the kernels that
    // produced it and read once per macro cycle by pollControl(), not reduced over every cell
    // before each firing.

    // A tiered HANCOCK macro cycle fits the gradients and the increments itself, at each
    // cell's own cadence (runMacroCycle); every other caller fits them here (== serial).
    if (second_order_ && !hk_cycle_)
        computeLimitedGradientsSwe();
    const bool so = muscl_;
    // HANCOCK: advance every trace half a step before the faces are solved (== serial).
    const bool hk = so && !rk2_;
    if (hk && !hk_cycle_) {
        computeHancockPredictorSwe(dt_f);
        holdExchangeCells(dt_f);
    }
    const bool tiered = hk && hk_cycle_;
    const bool single = opts_->flux_precision == 1; // first order only
    const int substep = hk_substep_;
    auto hk_dh = d_hk_dh_, hk_du = d_hk_du_, hk_dv = d_hk_dv_;
    auto gex = d_gex_, gey = d_gey_, gux = d_gux_, guy = d_guy_, gvx = d_gvx_, gvy = d_gvy_;
    auto emx = d_mx_, emy = d_my_, ccx = d_tri_cx_, ccy = d_tri_cy_;

    auto list = d_edges_compact_;
    auto cLv = d_cL_, cRv = d_cR_;
    auto qv = d_q_, faccL = d_faccL_, faccR = d_faccR_;
    auto fmxL = d_fmxL_, fmxR = d_fmxR_, fmyL = d_fmyL_, fmyR = d_fmyR_;
    auto nxv = d_nx_, nyv = d_ny_, xi = d_xi_, conv = d_conveyance_;
    auto tier = d_tier_, ftier = d_face_tier_;
    const double beta3 = opts_->exchange_beta / 3.0, beta4 = opts_->exchange_beta / 4.0;
    const bool quads = has_quads_;
    auto nvv = d_nv_;
    auto zface = d_zface_, inv_dx = d_inv_dx_, skew = d_skew_, mann = d_mannings_n_;
    const bool species = species_;
    const SpeciesRows rows = speciesRows();
#ifdef OPENSWMM_ENABLE_METAL_FACES
    const metal::SurfaceOutput* metal_fluxes = nullptr;
    if (metal_swe_) {
        metal_swe_->inputs.resize(hi - lo);
        auto inputs = metal_swe_->inputs.data();
        Kokkos::parallel_for(
            "packSurfaceMetal", Kokkos::RangePolicy<ExecSpace>(lo, hi), KOKKOS_LAMBDA(int idx) {
                const int e = list(idx), a = cLv(e), b = cRv(e);
                // Subtract a common datum before converting to FP32. This preserves
                // small head differences on meshes at large absolute elevations.
                inputs[idx - lo] = {0.f,
                                    float(depth(a)),
                                    float(qcx(a)),
                                    float(qcy(a)),
                                    float(head(b) - head(a)),
                                    float(depth(b)),
                                    float(qcx(b)),
                                    float(qcy(b)),
                                    float(nxv(e)),
                                    float(nyv(e))};
            });
        ExecSpace().fence();
        metal_swe_->run({float(dt_f), float(dry), 0.f});
        metal_fluxes = metal_swe_->outputs.data();
    }
#endif
    Kokkos::parallel_for(
        "fireFacesSwe", Kokkos::RangePolicy<ExecSpace>(lo, hi), KOKKOS_LAMBDA(int idx) {
            const int e = list(idx);
            const int a = cLv(e), b = cRv(e);
            swe::FaceFlux F;
            double cLx, cLy, cRx, cRy;
            bool wet;
            // Face conveyance (leaky barriers): the open share of the edge carries the flux and
            // the closed share is a wall to each side (== serial, issue #473).
            const double c = conv(e);
            double wLx = 0.0, wLy = 0.0, wRx = 0.0, wRy = 0.0;
#ifdef OPENSWMM_ENABLE_METAL_FACES
            if (metal_fluxes) {
                const auto v = metal_fluxes[idx - lo];
                F = {v.mass, v.mx, v.my, 0.0};
                cLx = v.corr_lx;
                cLy = v.corr_ly;
                cRx = v.corr_rx;
                cRy = v.corr_ry;
                wet = true; // Dry faces return zero flux and corrections.
            } else
#endif
                if (so) {
                // MUSCL: extrapolate eta, depth and velocity to the face (== serial).
                const double ha = depth(a), hb = depth(b);
                const double za = head(a) - ha, zb = head(b) - hb;
                const double axa = emx(e) - ccx(a), aya = emy(e) - ccy(a);
                const double axb = emx(e) - ccx(b), ayb = emy(e) - ccy(b);
                const double ua = (ha > dry) ? qcx(a) / ha : 0.0;
                const double va = (ha > dry) ? qcy(a) / ha : 0.0;
                const double ub = (hb > dry) ? qcx(b) / hb : 0.0;
                const double vb = (hb > dry) ? qcy(b) / hb : 0.0;
                double etaLf = head(a) + gex(a) * axa + gey(a) * aya;
                double etaRf = head(b) + gex(b) * axb + gey(b) * ayb;
                double uLf = ua + gux(a) * axa + guy(a) * aya;
                double vLf = va + gvx(a) * axa + gvy(a) * aya;
                double uRf = ub + gux(b) * axb + guy(b) * ayb;
                double vRf = vb + gvx(b) * axb + gvy(b) * ayb;
                const double hLr = ha + gex(nt + a) * axa + gey(nt + a) * aya;
                const double hRr = hb + gex(nt + b) * axb + gey(nt + b) * ayb;
                const double hLf = hLr > 0.0 ? hLr : 0.0;
                const double hRf = hRr > 0.0 ? hRr : 0.0;
                // The face beds come from the step-start traces: the bed does not move.
                const double zLf = etaLf - hLf, zRf = etaRf - hRf;
                double hLc = ha, hRc = hb;
                if (hk) {
                    // The surface and the cell mean depth move together, so the bed term's
                    // cell depth is the predicted one; under LTS a coarser side's increment is
                    // scaled to this face's time lag and a side whose scaled depth would not
                    // stay wet keeps its step-start trace (== serial).
                    double fa = 1.0, fb = 1.0;
                    if (tiered) {
                        fa = swe::hancockLagFactor(tier(a), ftier(e), substep);
                        fb = swe::hancockLagFactor(tier(b), ftier(e), substep);
                        if (ha + fa * hk_dh(a) <= dry)
                            fa = 0.0;
                        if (hb + fb * hk_dh(b) <= dry)
                            fb = 0.0;
                    }
                    etaLf += fa * hk_dh(a);
                    etaRf += fb * hk_dh(b);
                    uLf += fa * hk_du(a);
                    vLf += fa * hk_dv(a);
                    uRf += fb * hk_du(b);
                    vRf += fb * hk_dv(b);
                    hLc += fa * hk_dh(a);
                    hRc += fb * hk_dh(b);
                }
                wet = swe::faceFluxReconBed(etaLf, uLf, vLf, za, hLc, etaRf, uRf, vRf, zb, hRc,
                                            nxv(e), nyv(e), dry, F, cLx, cLy, cRx, cRy, zLf, zRf);
                if (wet && c < 1.0) {
                    swe::wallSideRecon(etaLf, uLf, vLf, za, hLc, nxv(e), nyv(e), dry, zLf, wLx,
                                       wLy);
                    swe::wallSideRecon(etaRf, uRf, vRf, zb, hRc, -nxv(e), -nyv(e), dry, zRf, wRx,
                                       wRy);
                }
            } else if (single) {
                // FLUX_PRECISION SINGLE: the head difference is formed in double first, so it
                // keeps its digits at large elevations. The result is booked in double.
                swe::FaceFluxT<float> f;
                float lx, ly, rx, ry;
                wet = swe::faceFlux<float>(
                    0.0f, static_cast<float>(depth(a)), static_cast<float>(qcx(a)),
                    static_cast<float>(qcy(a)), static_cast<float>(head(b) - head(a)),
                    static_cast<float>(depth(b)), static_cast<float>(qcx(b)),
                    static_cast<float>(qcy(b)), static_cast<float>(nxv(e)),
                    static_cast<float>(nyv(e)), static_cast<float>(dry), f, lx, ly, rx, ry);
                F.mass = f.mass, F.mx = f.mx, F.my = f.my;
                cLx = lx, cLy = ly, cRx = rx, cRy = ry;
            } else {
                wet = swe::faceFlux(head(a), depth(a), qcx(a), qcy(a), head(b), depth(b), qcx(b),
                                    qcy(b), nxv(e), nyv(e), dry, F, cLx, cLy, cRx, cRy);
            }
            // Dry-dry face: no flux and no correction, so nothing to book.
            // Row dispersion still gets its call (== serial).
            if (!wet) {
                qv(e) = 0.0;
                if (species) {
                    const double hf0 = hostMax(head(a), head(b)) - zface(e);
                    rows.bookFace(e, a, b, 0.0, (hf0 > 0.0) ? hf0 : 0.0, dt_f, global_step, xi(e),
                                  inv_dx(e), 1.0);
                }
                return;
            }
            // #481: the friction-limited discharge where bed friction is stiff (== serial).
            double f_mass = F.mass;
            const double hf481 =
                hostMax(head(a), head(b)) - hostMax(head(a) - depth(a), head(b) - depth(b));
            if (F.mass != 0.0 && hf481 > dry) {
                const double ra = swe::frictionRateDepth(qcx(a), qcy(a), depth(a), mann(a));
                const double rb = swe::frictionRateDepth(qcx(b), qcy(b), depth(b), mann(b));
                const double rqt = ra * (qcy(a) * nxv(e) - qcx(a) * nyv(e)) +
                                   rb * (qcy(b) * nxv(e) - qcx(b) * nyv(e));
                f_mass =
                    swe::frictionBlendedMassFlux(F.mass, hf481, head(b) - head(a), ra + rb,
                                                 depth(a) + depth(b), inv_dx(e), skew(e) * rqt);
            }
            double fh = f_mass * c, fmx = F.mx * c, fmy = F.my * c;
            if (c < 1.0) {
                if (!so) {
                    swe::wallSide(head(a), depth(a), qcx(a), qcy(a), nxv(e), nyv(e), dry, wLx, wLy);
                    swe::wallSide(head(b), depth(b), qcx(b), qcy(b), -nxv(e), -nyv(e), dry, wRx,
                                  wRy);
                }
                cLx = c * cLx + (1.0 - c) * wLx;
                cLy = c * cLy + (1.0 - c) * wLy;
                cRx = c * cRx + (1.0 - c) * wRx;
                cRy = c * cRy + (1.0 - c) * wRy;
            }
            // Positivity share: mass and momentum are scaled together.
            if (fh != 0.0) {
                const int exp_cell = (fh > 0.0) ? a : b;
                const int refire = global_step ? 1 : (1 << (tier(exp_cell) - ftier(e)));
                const double vmax = vol(exp_cell) > 0.0 ? vol(exp_cell) : 0.0;
                const double beta_share = (quads && nvv(exp_cell) == 4) ? beta4 : beta3;
                const double budget = beta_share / refire * vmax;
                const double take = std::fabs(fh) * xi(e) * dt_f;
                if (take > budget) {
                    const double lam = (take > 0.0) ? budget / take : 0.0;
                    fh *= lam;
                    fmx *= lam;
                    fmy *= lam;
                }
            }
            qv(e) = fh;
            const double xdt = xi(e) * dt_f;
            const double dM = fh * xdt; // m³, + = cL→cR
            faccL(e) -= dM;
            faccR(e) += dM;
            // Momentum: −flux + bed-slope correction on the exporter side,
            // +flux + correction on the receiver side (m⁴/s).
            fmxL(e) += (-fmx + cLx) * xdt;
            fmyL(e) += (-fmy + cLy) * xdt;
            fmxR(e) += (fmx + cRx) * xdt;
            fmyR(e) += (fmy + cRy) * xdt;
            // The rows ride the mass flux; the dispersive conductance uses
            // the face depth the inertial law would have used (== serial).
            if (species) {
                const double hf = hostMax(head(a), head(b)) - zface(e);
                rows.bookFace(e, a, b, dM, (hf > 0.0) ? hf : 0.0, dt_f, global_step, xi(e),
                              inv_dx(e), 1.0);
            }
        });
#ifdef OPENSWMM_ENABLE_METAL_FACES
    if (metal_swe_)
        ExecSpace().fence();
#endif
    face_passes_ += (hi - lo);
}

// RECONSTRUCTION_ORDER 2: limited gradients. The arithmetic and its order
// follow ExplicitInertialSolver::computeLimitedGradientsSwe.
void ExplicitKokkosSurfaceSolver::computeLimitedGradientsSwe() {
    computeVertexBoundsSwe(K_);
    computeLimitedGradientsSwe(0, tier_off_[K_]);
}

// Velocity bounds at a vertex over the wet active cells that reach it: a function of the state
// alone. Over the vertices keyed to the first `tiers` tiers (compactByTier): every vertex an
// active cell of those tiers has, so a refit of their gradients reads bounds of this state; the
// other vertices keep values no refit reads (B3).
void ExplicitKokkosSurfaceSolver::computeVertexBoundsSwe(int tiers) {
    auto active = d_active_;
    auto head = d_head_, depth = d_depth_, qcx = d_qcx_, qcy = d_qcy_;
    auto vz = d_vz_;
    auto vs_ptr = d_vs_ptr_, vs_idx = d_vs_idx_;
    auto bounds = d_vbounds_;
    auto verts = d_verts_compact_;
    const bool ident = verts_identity_;
    const double dry = opts_->dry_depth;
    Kokkos::parallel_for(
        "swe_vertex_bounds", Kokkos::RangePolicy<ExecSpace>(0, vtier_off_[tiers]),
        KOKKOS_LAMBDA(int idx) {
            const int v = ident ? idx : verts(idx);
            double ulo = 1e300, uhi = -1e300, vlo = 1e300, vhi = -1e300;
            for (int p = vs_ptr(v); p < vs_ptr(v + 1); ++p) {
                const int j = vs_idx(p);
                const double h = depth(j);
                if (!active(j) || h <= dry || head(j) - vz(v) <= dry)
                    continue;
                const double u = qcx(j) / h, w = qcy(j) / h;
                ulo = (u < ulo) ? u : ulo;
                uhi = (uhi < u) ? u : uhi;
                vlo = (w < vlo) ? w : vlo;
                vhi = (vhi < w) ? w : vhi;
            }
            bounds(4 * v) = ulo;
            bounds(4 * v + 1) = uhi;
            bounds(4 * v + 2) = vlo;
            bounds(4 * v + 3) = vhi;
        });
}

// The limited gradients of the compact cells [lo, hi): every active cell, or one tier's cells at
// the start of their interval under HANCOCK with LTS (== serial list overload).
void ExplicitKokkosSurfaceSolver::computeLimitedGradientsSwe(int lo, int hi) {
    const int nt = mesh_->n_triangles();
    auto active = d_active_;
    auto head = d_head_, depth = d_depth_, qcx = d_qcx_, qcy = d_qcy_;
    auto vz = d_vz_, vx = d_vx_, vy = d_vy_;
    auto bounds = d_vbounds_;
    auto list = d_cells_compact_;
    const double dry = opts_->dry_depth;
    auto ptr = d_cell_ptr_, edge = d_cell_edge_, cLv = d_cL_, cRv = d_cR_;
    auto cx = d_tri_cx_, cy = d_tri_cy_;
    auto arm_x = d_arm_x_, arm_y = d_arm_y_;
    auto cvv = d_cell_v_, nvv = d_nv_;
    auto gex = d_gex_, gey = d_gey_, gux = d_gux_, guy = d_guy_, gvx = d_gvx_, gvy = d_gvy_;
    auto wall_ptr = d_wall_ptr_, wall_slot = d_wall_slot_;
    auto slot_mx = d_slot_mx_, slot_my = d_slot_my_;
    Kokkos::parallel_for(
        "swe_gradients", Kokkos::RangePolicy<ExecSpace>(lo, hi), KOKKOS_LAMBDA(int idx) {
            const int i = list(idx);
            gex(nt + i) = gey(nt + i) = gex(i) = gey(i) = 0;
            gux(i) = guy(i) = gvx(i) = gvy(i) = 0;
            const double hi = depth(i);
            if (hi <= 10 * dry)
                return;
            const double wi[4] = {head(i), qcx(i) / hi, qcy(i) / hi, hi};
            double lo[4] = {wi[0], wi[1], wi[2], wi[3]}, hiw[4] = {wi[0], wi[1], wi[2], wi[3]};
            double xx = 0, xy = 0, yy = 0, bx[4] = {0, 0, 0, 0}, by[4] = {0, 0, 0, 0};
            unsigned connected = 0;
            int count = 0;
            bool shore = false;
            const int begin = ptr(i), end = ptr(i + 1);
            for (int p = begin; p < end; ++p) {
                const int e = edge(p), j = cLv(e) == i ? cRv(e) : cLv(e);
                const double hj = depth(j), ej = head(j);
                const double si = wi[0] - hi, sj = ej - hj;
                const double sill = (si < sj) ? sj : si;
                if (hj <= dry || !active(j) || wi[0] - sill <= dry || ej - sill <= dry) {
                    shore = true;
                    continue;
                }
                connected |= 1u << (p - begin);
                ++count;
                const double dx = cx(j) - cx(i), dy = cy(j) - cy(i);
                const double wt = 1 / (dx * dx + dy * dy);
                xx += wt * dx * dx;
                xy += wt * dx * dy;
                yy += wt * dy * dy;
                const double wj[4] = {ej, qcx(j) / hj, qcy(j) / hj, hj};
                for (int m = 0; m < 4; ++m) {
                    bx[m] += wt * dx * (wj[m] - wi[m]);
                    by[m] += wt * dy * (wj[m] - wi[m]);
                    lo[m] = (wj[m] < lo[m]) ? wj[m] : lo[m];
                    hiw[m] = (hiw[m] < wj[m]) ? wj[m] : hiw[m];
                }
            }
            // A shoreline cell with two wet neighbors borrows their wet neighbors so its plane is
            // a least-squares fit, not an exact interpolant whose face values take negative
            // weights (#228 emerged bump; == serial).
            if (shore && count >= 1 && count < nvv(i)) {
                int seen[16], nseen = 0;
                for (int p = begin; p < end; ++p) {
                    if (!(connected & (1u << (p - begin))))
                        continue;
                    const int e = edge(p), j = cLv(e) == i ? cRv(e) : cLv(e);
                    const double hj = depth(j), ej = head(j);
                    for (int q = ptr(j); q < ptr(j + 1) && nseen < 16; ++q) {
                        const int e2 = edge(q), k = cLv(e2) == j ? cRv(e2) : cLv(e2);
                        bool skip = (k == i);
                        for (int r = begin; r < end && !skip; ++r) {
                            const int e3 = edge(r);
                            skip = (cLv(e3) == i ? cRv(e3) : cLv(e3)) == k;
                        }
                        for (int r = 0; r < nseen && !skip; ++r)
                            skip = seen[r] == k;
                        if (skip)
                            continue;
                        const double hk = depth(k), ek = head(k);
                        const double sj = ej - hj, sk = ek - hk;
                        const double sill = (sj < sk) ? sk : sj;
                        if (hk <= dry || !active(k) || ej - sill <= dry || ek - sill <= dry)
                            continue;
                        seen[nseen++] = k;
                        const double dx = cx(k) - cx(i), dy = cy(k) - cy(i);
                        const double wt = 1 / (dx * dx + dy * dy);
                        xx += wt * dx * dx;
                        xy += wt * dx * dy;
                        yy += wt * dy * dy;
                        const double wk[4] = {ek, qcx(k) / hk, qcy(k) / hk, hk};
                        for (int m = 0; m < 4; ++m) {
                            bx[m] += wt * dx * (wk[m] - wi[m]);
                            by[m] += wt * dy * (wk[m] - wi[m]);
                            lo[m] = (wk[m] < lo[m]) ? wk[m] : lo[m];
                            hiw[m] = (hiw[m] < wk[m]) ? wk[m] : hiw[m];
                        }
                        ++count;
                    }
                }
            }
            if (count < 2)
                return;
            const double det = xx * yy - xy * xy;
            // Shoreline conditioning bound (condition number < 98).
            if (det <= 1e-2 * (xx + yy) * (xx + yy))
                return;
            double gx[4] = {0, 0, 0, 0}, gy[4] = {0, 0, 0, 0}, phi[4] = {1, 1, 1, 1};
            for (int m = 0; m < 4; ++m) {
                if (shore && (m == 1 || m == 2))
                    continue;
                gx[m] = (yy * bx[m] - xy * by[m]) / det;
                gy[m] = (xx * by[m] - xy * bx[m]) / det;
            }
            // The depth is not limited on its own: it follows the limited surface (below).
            for (int p = begin; p < end; ++p) {
                if (!(connected & (1u << (p - begin))))
                    continue;
                for (int m = 0; m < 3; ++m) {
                    const double wf = wi[m] + gx[m] * arm_x(p) + gy[m] * arm_y(p);
                    const double lim = swe::bjLimiter(wi[m], wf, lo[m], hiw[m]);
                    phi[m] = (lim < phi[m]) ? lim : phi[m];
                }
            }
            // Wall faces: the reflecting wall flux reads the reconstructed state at their
            // midpoints, so they take the same bound (#228; == serial).
            for (int w = wall_ptr(i); w < wall_ptr(i + 1); ++w) {
                const int slot = wall_slot(w);
                const double ax = slot_mx(slot) - cx(i), ay = slot_my(slot) - cy(i);
                for (int m = 0; m < 3; ++m) {
                    const double wf = wi[m] + gx[m] * ax + gy[m] * ay;
                    const double lim = swe::bjLimiter(wi[m], wf, lo[m], hiw[m]);
                    phi[m] = (lim < phi[m]) ? lim : phi[m];
                }
            }
            const int nvc = nvv(i);
            if (!shore) {
                for (int k = 0; k < nvc; ++k) {
                    const int v = cvv(i * kMaxCellVerts + k);
                    if (head(i) - vz(v) <= dry) {
                        phi[1] = phi[2] = 0;
                        break;
                    }
                    const double ax = vx(v) - cx(i), ay = vy(v) - cy(i);
                    const double b0 = bounds(4 * v), b1 = bounds(4 * v + 1);
                    const double b2 = bounds(4 * v + 2), b3 = bounds(4 * v + 3);
                    const double l1 =
                        swe::bjLimiter(wi[1], wi[1] + gx[1] * ax + gy[1] * ay,
                                       (b0 < wi[1]) ? b0 : wi[1], (wi[1] < b1) ? b1 : wi[1]);
                    phi[1] = (l1 < phi[1]) ? l1 : phi[1];
                    const double l2 =
                        swe::bjLimiter(wi[2], wi[2] + gx[2] * ax + gy[2] * ay,
                                       (b2 < wi[2]) ? b2 : wi[2], (wi[2] < b3) ? b3 : wi[2]);
                    phi[2] = (l2 < phi[2]) ? l2 : phi[2];
                }
            }
            // The depth is the limited surface less the cell's own bed slope (#388; == serial).
            {
                double px[kMaxCellVerts], py[kMaxCellVerts], pz[kMaxCellVerts];
                const int v0 = cvv(i * kMaxCellVerts);
                for (int k = 0; k < nvc; ++k) {
                    const int v = cvv(i * kMaxCellVerts + k);
                    px[k] = vx(v) - cx(i);
                    py[k] = vy(v) - cy(i);
                    pz[k] = vz(v) - vz(v0);
                }
                double bed_gx, bed_gy;
                swe::cellBedSlope(px, py, pz, nvc, bed_gx, bed_gy);
                gx[3] = phi[0] * gx[0] - bed_gx;
                gy[3] = phi[0] * gy[0] - bed_gy;
                phi[3] = 1;
            }
            // No face depth below zero, at every cell now that the depth follows the surface
            // (== serial).
            {
                double positive = 1;
                for (int e = 0; e < nvc; ++e) {
                    const int a = cvv(i * kMaxCellVerts + e);
                    const int b = cvv(i * kMaxCellVerts + (e + 1) % nvc);
                    const double ax = .5 * (vx(a) + vx(b)) - cx(i);
                    const double ay = .5 * (vy(a) + vy(b)) - cy(i);
                    const double dh = phi[3] * (gx[3] * ax + gy[3] * ay);
                    if (dh < -hi) {
                        const double r = -hi / dh;
                        positive = (r < positive) ? r : positive;
                    }
                }
                phi[0] *= positive;
                phi[3] *= positive;
            }
            gex(i) = phi[0] * gx[0];
            gey(i) = phi[0] * gy[0];
            gex(nt + i) = phi[3] * gx[3];
            gey(nt + i) = phi[3] * gy[3];
            gux(i) = phi[1] * gx[1];
            guy(i) = phi[1] * gy[1];
            gvx(i) = phi[2] * gx[2];
            gvy(i) = phi[2] * gy[2];
        });
}

// ORDER2_TIME_SCHEME HANCOCK: each active cell's half-step increments of depth (and surface) and
// x/y velocity from its limited gradients, for the face and wall traces. The arithmetic and its
// order follow ExplicitInertialSolver::computeHancockPredictorSwe: a thin cell (depth <= 10 * dry,
// whose gradients are zero) and a cell whose predicted depth is not above dry keep zero
// increments, so their traces stay at the step's start.
void ExplicitKokkosSurfaceSolver::computeHancockPredictorSwe(double dt) {
    computeHancockPredictorSwe(0, tier_off_[K_], dt);
}

// The increments of the compact cells [lo, hi) over their step dt: every active cell, or one
// tier's cells over their own step under HANCOCK with LTS (== serial list overload).
void ExplicitKokkosSurfaceSolver::computeHancockPredictorSwe(int lo, int hi, double dt) {
    const int nt = mesh_->n_triangles();
    auto list = d_cells_compact_;
    auto depth = d_depth_, qcx = d_qcx_, qcy = d_qcy_;
    auto gex = d_gex_, gey = d_gey_, gux = d_gux_, guy = d_guy_, gvx = d_gvx_, gvy = d_gvy_;
    auto manning = d_mannings_n_;
    auto hk_dh = d_hk_dh_, hk_du = d_hk_du_, hk_dv = d_hk_dv_;
    const double dry = opts_->dry_depth, half = 0.5 * dt;
    Kokkos::parallel_for(
        "swe_hancock_predictor", Kokkos::RangePolicy<ExecSpace>(lo, hi), KOKKOS_LAMBDA(int idx) {
            const int i = list(idx);
            hk_dh(i) = hk_du(i) = hk_dv(i) = 0.0;
            const double h = depth(i);
            if (h <= 10 * dry)
                return;
            // A cell whose fit was dropped has no gradient to predict with (== serial).
            if (gex(i) == 0 && gey(i) == 0 && gex(nt + i) == 0 && gey(nt + i) == 0 && gux(i) == 0 &&
                guy(i) == 0 && gvx(i) == 0 && gvy(i) == 0)
                return;
            const double u = qcx(i) / h, v = qcy(i) / h;
            const double dh = -half * (u * gex(nt + i) + v * gey(nt + i) + h * (gux(i) + gvy(i)));
            const double hp = h + dh;
            if (hp <= dry)
                return;
            double qx = hp * (u - half * (u * gux(i) + v * guy(i) + swe::kGravity * gex(i)));
            double qy = hp * (v - half * (u * gvx(i) + v * gvy(i) + swe::kGravity * gey(i)));
            swe::frictionUpdate(qx, qy, hp, manning(i), half);
            hk_dh(i) = dh;
            hk_du(i) = qx / hp - u;
            hk_dv(i) = qy / hp - v;
        });
}

// RECONSTRUCTION_ORDER 2: one SSP-RK2 step. Two global Euler stages, then the
// average with the beginning state (the surface-only path of
// ExplicitInertialSolver::runRk2Step).
void ExplicitKokkosSurfaceSolver::runRk2Step(double dt) {
    const int nt = mesh_->n_triangles();
    // The beginning state in one launch per group (B3), in place of one deep_copy with its two
    // fences per array: the six cell arrays; the ledgers and the node draw; the species rows.
    // Every array copies its own extent, so the groups mix sizes.
    {
        auto vol = d_volume_, qcx = d_qcx_, qcy = d_qcy_;
        auto infil = d_infil_applied_, coupling = d_coupling_applied_, evap = d_evap_applied_;
        auto v0 = d_rk_v0_, qx0 = d_rk_qx0_, qy0 = d_rk_qy0_;
        auto inf0 = d_rk_inf0_, cpl0 = d_rk_cpl0_, evap0 = d_rk_evap0_;
        Kokkos::parallel_for(
            "rk2_snapshot", Kokkos::RangePolicy<ExecSpace>(0, nt), KOKKOS_LAMBDA(int i) {
                v0(i) = vol(i);
                qx0(i) = qcx(i);
                qy0(i) = qcy(i);
                inf0(i) = infil(i);
                cpl0(i) = coupling(i);
                evap0(i) = evap(i);
            });
    }
    auto fit = [](DView& keep, const DView& live) {
        if (keep.extent(0) != live.extent(0))
            keep = DView(Kokkos::view_alloc(Kokkos::WithoutInitializing, live.label() + "_rk0"),
                         live.extent(0));
    };
    auto ext = [](const DView& v) { return static_cast<int>(v.extent(0)); };
    fit(d_rk_bc_accum0_, d_bc_accum_);
    fit(d_rk_bc_in0_, d_bc_in_);
    fit(d_rk_bc_out0_, d_bc_out_);
    fit(d_rk_bc_req0_, d_bc_requested_);
    fit(d_rk_drawn_half_, d_node_drawn_);
    const int n_accum = ext(d_bc_accum_), n_in = ext(d_bc_in_), n_out = ext(d_bc_out_);
    const int n_req = ext(d_bc_requested_), n_drawn = ext(d_node_drawn_);
    const int n_ledgers = std::max({n_accum, n_in, n_out, n_req, n_drawn});
    {
        auto accum = d_bc_accum_, accum0 = d_rk_bc_accum0_;
        auto bc_in = d_bc_in_, bc_in0 = d_rk_bc_in0_, bc_out = d_bc_out_, bc_out0 = d_rk_bc_out0_;
        auto req = d_bc_requested_, req0 = d_rk_bc_req0_;
        auto drawn = d_node_drawn_, drawn0 = d_rk_drawn_half_;
        if (n_ledgers > 0)
            Kokkos::parallel_for(
                "rk2_snapshot_ledgers", Kokkos::RangePolicy<ExecSpace>(0, n_ledgers),
                KOKKOS_LAMBDA(int k) {
                    if (k < n_accum)
                        accum0(k) = accum(k);
                    if (k < n_in)
                        bc_in0(k) = bc_in(k);
                    if (k < n_out)
                        bc_out0(k) = bc_out(k);
                    if (k < n_req)
                        req0(k) = req(k);
                    if (k < n_drawn)
                        drawn0(k) = drawn(k);
                });
    }
    const int n_runoff = (species_ && has_runoff_) ? ext(d_runoff_) : 0;
    int n_rows = 0;
    if (species_) {
        fit(d_rk_cmass0_, d_cmass_);
        fit(d_rk_exm0_, d_exch_mass_);
        fit(d_rk_exs0_, d_exch_spill_);
        if (has_runoff_)
            fit(d_rk_runoff0_, d_runoff_);
        fit(d_rk_led0_, d_species_ledger_);
        fit(d_rk_bcg0_, d_bc_gain_);
        fit(d_rk_bcl0_, d_bc_loss_);
        fit(d_rk_bcrm0_, d_bc_req_mass_);
        fit(d_rk_bcam0_, d_bc_app_mass_);
        fit(d_rk_cpg0_, d_cp_gain_);
        n_rows = std::max({ext(d_cmass_), ext(d_exch_mass_), ext(d_exch_spill_), n_runoff,
                           ext(d_species_ledger_), ext(d_bc_gain_), ext(d_bc_loss_),
                           ext(d_bc_req_mass_), ext(d_bc_app_mass_), ext(d_cp_gain_)});
        auto cm = d_cmass_, cm0 = d_rk_cmass0_, exm = d_exch_mass_, exm0 = d_rk_exm0_;
        auto exs = d_exch_spill_, exs0 = d_rk_exs0_, ro = d_runoff_, ro0 = d_rk_runoff0_;
        auto led = d_species_ledger_, led0 = d_rk_led0_, bcg = d_bc_gain_, bcg0 = d_rk_bcg0_;
        auto bcl = d_bc_loss_, bcl0 = d_rk_bcl0_, bcrm = d_bc_req_mass_, bcrm0 = d_rk_bcrm0_;
        auto bcam = d_bc_app_mass_, bcam0 = d_rk_bcam0_, cpg = d_cp_gain_, cpg0 = d_rk_cpg0_;
        const int n_cm = ext(cm), n_exm = ext(exm), n_exs = ext(exs), n_led = ext(led);
        const int n_bcg = ext(bcg), n_bcl = ext(bcl), n_bcrm = ext(bcrm), n_bcam = ext(bcam);
        const int n_cpg = ext(cpg);
        if (n_rows > 0)
            Kokkos::parallel_for(
                "rk2_snapshot_rows", Kokkos::RangePolicy<ExecSpace>(0, n_rows),
                KOKKOS_LAMBDA(int k) {
                    if (k < n_cm)
                        cm0(k) = cm(k);
                    if (k < n_exm)
                        exm0(k) = exm(k);
                    if (k < n_exs)
                        exs0(k) = exs(k);
                    if (k < n_runoff)
                        ro0(k) = ro(k);
                    if (k < n_led)
                        led0(k) = led(k);
                    if (k < n_bcg)
                        bcg0(k) = bcg(k);
                    if (k < n_bcl)
                        bcl0(k) = bcl(k);
                    if (k < n_bcrm)
                        bcrm0(k) = bcrm(k);
                    if (k < n_bcam)
                        bcam0(k) = bcam(k);
                    if (k < n_cpg)
                        cpg0(k) = cpg(k);
                });
    }

    const bool exchange = !exch_host_.empty() && state_->nodes_1d;
    for (int stage = 0; stage < 2; ++stage) {
        if (exchange)
            fireExchange(dt, 1);
        rk_exchange_stage_ = exchange;
        fireFaces(0, dt, true);
        fireCells(0, dt, true);
        rk_exchange_stage_ = false;
    }

    auto active = d_active_;
    auto vol = d_volume_, head = d_head_, depth = d_depth_, qcx = d_qcx_, qcy = d_qcy_;
    auto infil = d_infil_applied_, coupling = d_coupling_applied_, evap = d_evap_applied_;
    auto v0 = d_rk_v0_, qx0 = d_rk_qx0_, qy0 = d_rk_qy0_;
    auto inf0 = d_rk_inf0_, cpl0 = d_rk_cpl0_, evap0 = d_rk_evap0_;
    const CellClosure cell = closure();
    const double dry = opts_->dry_depth;
    // An inactive cell was fired by neither stage, so its average is the
    // identity; only the dry-momentum reset is evaluated for it.
    Kokkos::parallel_for(
        "rk2_average", Kokkos::RangePolicy<ExecSpace>(0, nt), KOKKOS_LAMBDA(int i) {
            if (active(i)) {
                vol(i) = 0.5 * (v0(i) + vol(i));
                qcx(i) = 0.5 * (qx0(i) + qcx(i));
                qcy(i) = 0.5 * (qy0(i) + qcy(i));
                double e2, d2;
                cell.etaDepth(i, vol(i), e2, d2);
                head(i) = e2;
                depth(i) = d2;
                infil(i) = inf0(i) + 0.5 * (infil(i) - inf0(i));
                coupling(i) = cpl0(i) + 0.5 * (coupling(i) - cpl0(i));
            }
            evap(i) = evap0(i) + 0.5 * (evap(i) - evap0(i));
            if (depth(i) <= dry) {
                qcx(i) = 0.0;
                qcy(i) = 0.0;
            }
        });
    // The ledgers' averages in one launch (B3), each element as before: before + (live - before)/2.
    // d_exch_ was booked at half weight in each stage; so was the node draw, beside the full stage
    // value the spill budget used, so the draw takes the snapshot back.
    {
        auto accum = d_bc_accum_, accum0 = d_rk_bc_accum0_;
        auto bc_in = d_bc_in_, bc_in0 = d_rk_bc_in0_, bc_out = d_bc_out_, bc_out0 = d_rk_bc_out0_;
        auto req = d_bc_requested_, req0 = d_rk_bc_req0_;
        auto drawn = d_node_drawn_, drawn0 = d_rk_drawn_half_;
        if (n_ledgers > 0)
            Kokkos::parallel_for(
                "rk2_average_ledgers", Kokkos::RangePolicy<ExecSpace>(0, n_ledgers),
                KOKKOS_LAMBDA(int k) {
                    if (k < n_accum)
                        accum(k) = accum0(k) + 0.5 * (accum(k) - accum0(k));
                    if (k < n_in)
                        bc_in(k) = bc_in0(k) + 0.5 * (bc_in(k) - bc_in0(k));
                    if (k < n_out)
                        bc_out(k) = bc_out0(k) + 0.5 * (bc_out(k) - bc_out0(k));
                    if (k < n_req)
                        req(k) = req0(k) + 0.5 * (req(k) - req0(k));
                    if (k < n_drawn)
                        drawn(k) = drawn0(k);
                });
    }
    if (species_) {
        // The serial marcher blends every row inventory and total as one half of (before +
        // after); the per-cell and per-point values must match it bit for bit, so they use that
        // same form, in one launch over every row array (B3).
        auto cm = d_cmass_, cm0 = d_rk_cmass0_, exm = d_exch_mass_, exm0 = d_rk_exm0_;
        auto exs = d_exch_spill_, exs0 = d_rk_exs0_, ro = d_runoff_, ro0 = d_rk_runoff0_;
        auto led = d_species_ledger_, led0 = d_rk_led0_, bcg = d_bc_gain_, bcg0 = d_rk_bcg0_;
        auto bcl = d_bc_loss_, bcl0 = d_rk_bcl0_, bcrm = d_bc_req_mass_, bcrm0 = d_rk_bcrm0_;
        auto bcam = d_bc_app_mass_, bcam0 = d_rk_bcam0_, cpg = d_cp_gain_, cpg0 = d_rk_cpg0_;
        const int n_cm = ext(cm), n_exm = ext(exm), n_exs = ext(exs), n_led = ext(led);
        const int n_bcg = ext(bcg), n_bcl = ext(bcl), n_bcrm = ext(bcrm), n_bcam = ext(bcam);
        const int n_cpg = ext(cpg);
        if (n_rows > 0)
            Kokkos::parallel_for(
                "rk2_average_rows", Kokkos::RangePolicy<ExecSpace>(0, n_rows),
                KOKKOS_LAMBDA(int k) {
                    if (k < n_cm)
                        cm(k) = .5 * (cm0(k) + cm(k));
                    if (k < n_exm)
                        exm(k) = .5 * (exm0(k) + exm(k));
                    if (k < n_exs)
                        exs(k) = .5 * (exs0(k) + exs(k));
                    if (k < n_runoff)
                        ro(k) = .5 * (ro0(k) + ro(k));
                    if (k < n_led)
                        led(k) = .5 * (led0(k) + led(k));
                    if (k < n_bcg)
                        bcg(k) = .5 * (bcg0(k) + bcg(k));
                    if (k < n_bcl)
                        bcl(k) = .5 * (bcl0(k) + bcl(k));
                    if (k < n_bcrm)
                        bcrm(k) = .5 * (bcrm0(k) + bcrm(k));
                    if (k < n_bcam)
                        bcam(k) = .5 * (bcam0(k) + bcam(k));
                    if (k < n_cpg)
                        cpg(k) = .5 * (cpg0(k) + cpg(k));
                });
    }
    substeps_run_ += 2;
    last_steps_ += 2;
}

void ExplicitKokkosSurfaceSolver::refreshDiffusiveSlopes(bool compact) {
    // Over the compact active list between rebuilds (B3); over every cell with the active test
    // inside a rebuild, whose compact list is still the previous one.
    const int n = compact ? tier_off_[K_] : mesh_->n_triangles();
    auto list = d_cells_compact_;
    auto active = d_active_;
    auto ptr = d_cell_ptr_, edge = d_cell_edge_, cLv = d_cL_, cRv = d_cR_;
    auto head = d_head_, inv_dx = d_inv_dx_, dw_slope = d_dw_slope_;
    Kokkos::parallel_for(
        "dw_slopes", Kokkos::RangePolicy<ExecSpace>(0, n), KOKKOS_LAMBDA(int idx) {
            const int i = compact ? list(idx) : idx;
            if (!compact && !active(i))
                return;
            double smax = 0.0;
            for (int p = ptr(i); p < ptr(i + 1); ++p) {
                const int e = edge(p);
                const double sl = std::fabs((head(cRv(e)) - head(cLv(e))) * inv_dx(e));
                if (sl > smax)
                    smax = sl;
            }
            dw_slope(i) = smax;
        });
}

void ExplicitKokkosSurfaceSolver::fireCells(int k, double dt_c, bool global_step) {
    // The junction exchange law reads the surface this step's faces read, before any cell moves
    // (a second-order stage evaluated it when the stage started): see fireExchange.
    if (k == 0 && !rk_exchange_stage_)
        fireExchange(dt_c, 1);
    const int lo = global_step ? 0 : tier_off_[k];
    const int hi = global_step ? tier_off_[K_] : tier_off_[k + 1];
    auto list = d_cells_compact_;
    auto ctrl = d_ctrl_;
    auto frontier = d_frontier_;
    const bool front = front_rebuild_;
    const double h_on = h_on_front_;
    auto vol = d_volume_, head = d_head_, depth = d_depth_;
    auto faccL = d_faccL_, faccR = d_faccR_;
    auto ptr = d_cell_ptr_, edge = d_cell_edge_;
    auto sign = d_sign_;
    auto rain = d_rain_, coup = d_coup_, evap = d_evap_, infil = d_infil_;
    auto evap_app = d_evap_applied_;
    auto infil_app = d_infil_applied_;
    auto coup_app = d_coupling_applied_;
    auto qv = d_q_, xi = d_xi_, mx = d_mx_, my = d_my_, conv = d_conveyance_;
    auto qcx = d_qcx_, qcy = d_qcy_;
    auto area = d_tri_area_, cz = d_tri_cz_, cx = d_tri_cx_, cy = d_tri_cy_;
    auto vz = d_vz_;
    auto cvv = d_cell_v_;
    const bool vfr = (opts_->cell_closure == CellClosure2D::VFR);
    const bool perot = have_perot_;
    const bool swe = swe_, li = !swe_ && !diffusive_;
    const double dry = opts_->dry_depth;
    const CellClosure cell = closure();
    auto nvv = d_nv_;
    auto slot_dist = d_slot_dist_;
    auto fmxL = d_fmxL_, fmxR = d_fmxR_, fmyL = d_fmyL_, fmyR = d_fmyR_;
    auto wall_ptr = d_wall_ptr_, wall_slot = d_wall_slot_;
    auto slot_nx = d_slot_nx_, slot_ny = d_slot_ny_, slot_len = d_edge_length_;
    auto manning = d_mannings_n_;
    const bool so = muscl_;
    const bool hk = so && !rk2_; // HANCOCK: the wall traces advance half a step too
    auto hk_dh = d_hk_dh_, hk_du = d_hk_du_, hk_dv = d_hk_dv_;
    // A cell with boundary edges waits for their share: the boundary pass below
    // evaluates them at the beginning state stored here, the one the interior
    // faces used, then lands the whole balance at once (== serial).
    const bool has_open = swe_ && k == 0 && !bc_cell_host_.empty();
    auto open_run = d_open_run_;
    auto open_cell = d_open_;
    auto tier = d_tier_;
    const int ncell = mesh_->n_triangles();
    auto gex = d_gex_, gey = d_gey_, gux = d_gux_, guy = d_guy_, gvx = d_gvx_, gvy = d_gvy_;
    auto slot_mx = d_slot_mx_, slot_my = d_slot_my_;
    const bool species = species_;
    const SpeciesRows rows = speciesRows();
    const int ns = ns_;
    if (lo < hi) {
        Kokkos::parallel_for(
            "fireCells", Kokkos::RangePolicy<ExecSpace>(lo, hi), KOKKOS_LAMBDA(int idx) {
                const int i = list(idx);
                // The state the faces of this substep read, as the pre-firing scan examined it:
                // a non-finite momentum makes a NaN face flux, and the landing below would turn
                // that into an emptied cell with zero momentum, which no writer's check sees.
                if (swe && sweOutOfRange(depth(i), head(i), qcx(i), qcy(i), dry))
                    Kokkos::atomic_min(&ctrl(0), static_cast<double>(i));
                // FULL_SWE keeps the wall flux at the same beginning state as
                // the interior faces.
                const double wall_h0 = swe ? depth(i) : 0.0;
                const double wall_eta0 = swe ? head(i) : 0.0;
                double flux_m3 = 0.0;
                double dmx = 0.0, dmy = 0.0; // FULL_SWE momentum gather (m⁴/s)
                for (int p = ptr(i); p < ptr(i + 1); ++p) {
                    const int e = edge(p);
                    if (sign(p) > 0.0) {
                        flux_m3 += faccL(e);
                        faccL(e) = 0.0;
                        if (swe) {
                            dmx += fmxL(e);
                            fmxL(e) = 0.0;
                            dmy += fmyL(e);
                            fmyL(e) = 0.0;
                        }
                    } else {
                        flux_m3 += faccR(e);
                        faccR(e) = 0.0;
                        if (swe) {
                            dmx += fmxR(e);
                            fmxR(e) = 0.0;
                            dmy += fmyR(e);
                            fmyR(e) = 0.0;
                        }
                    }
                }
                // Rows land with the water, then mix the accepted arrivals and
                // pay the sinks at the mixed concentration (== serial).
                if (species)
                    rows.land(i, flux_m3);
                const double landed = vol(i) + flux_m3;
                const auto budget = sourceBudget(landed > 0.0 ? landed : 0.0, depth(i), area(i),
                                                 dt_c, dry, rain(i), coup(i), infil(i), evap(i));
                if (species && budget.applied)
                    rows.applySources(i, budget, area(i) * dt_c);
                infil_app(i) += budget.infiltration / area(i);
                coup_app(i) += budget.coupling;
                evap_app(i) += budget.evaporation;
                vol(i) = budget.volume;
                double e2, d2;
                cell.etaDepth(i, vol(i), e2, d2);
                head(i) = e2;
                depth(i) = d2;
                if (perot) {
                    double sx = 0.0, sy = 0.0;
                    for (int p = ptr(i); p < ptr(i + 1); ++p) {
                        const int e = edge(p);
                        // DIFFUSIVE_WAVE's face discharge already carries the conveyance.
                        double f = sign(p) * qv(e) * xi(e);
                        if (li)
                            f *= conv(e);
                        sx += f * (mx(e) - cx(i));
                        sy += f * (my(e) - cy(i));
                    }
                    const double inv_a = 1.0 / area(i);
                    qcx(i) = sx * inv_a;
                    qcy(i) = sy * inv_a;
                }
                // FULL_SWE momentum update: M = A·q + Σ face bookings, the
                // wall pressure fluxes at the beginning state, then
                // implicit friction against the NEW depth (== serial).
                if (swe) {
                    if (wall_h0 > dry) {
                        for (int w = wall_ptr(i); w < wall_ptr(i + 1); ++w) {
                            const int slot = wall_slot(w);
                            const double nx = slot_nx(slot), ny = slot_ny(slot);
                            double eta = wall_eta0, hf = wall_h0;
                            double ux = qcx(i) / wall_h0, uy = qcy(i) / wall_h0;
                            if (so) {
                                const double ax = slot_mx(slot) - cx(i), ay = slot_my(slot) - cy(i);
                                eta += gex(i) * ax + gey(i) * ay;
                                const double hr = hf + gex(ncell + i) * ax + gey(ncell + i) * ay;
                                hf = hr > 0. ? hr : 0.;
                                ux += gux(i) * ax + guy(i) * ay;
                                uy += gvx(i) * ax + gvy(i) * ay;
                            }
                            // Wall bed from the step-start trace; HANCOCK then advances the trace
                            // (and the cell depth of the bed term) half a step, and the ghost
                            // mirrors the advanced velocity (== serial).
                            const double zf = eta - hf;
                            double hc = wall_h0;
                            if (hk) {
                                eta += hk_dh(i);
                                ux += hk_du(i);
                                uy += hk_dv(i);
                                hc += hk_dh(i);
                            }
                            const double un = ux * nx + uy * ny, ut = -ux * ny + uy * nx;
                            const double ug = -un * nx - ut * ny, vg = -un * ny + ut * nx;
                            swe::FaceFlux F;
                            double cLx, cLy, cRx, cRy;
                            bool wet;
                            if (so) {
                                const double z = wall_eta0 - wall_h0;
                                wet = swe::faceFluxReconBed(eta, ux, uy, z, hc, eta, ug, vg, z, hc,
                                                            nx, ny, dry, F, cLx, cLy, cRx, cRy, zf,
                                                            zf);
                            } else {
                                wet = swe::faceFlux(eta, wall_h0, qcx(i), qcy(i), eta, wall_h0,
                                                    wall_h0 * ug, wall_h0 * vg, nx, ny, dry, F, cLx,
                                                    cLy, cRx, cRy);
                            }
                            if (wet) {
                                const double xdt = slot_len(slot) * dt_c;
                                dmx += (-F.mx + cLx) * xdt;
                                dmy += (-F.my + cLy) * xdt;
                            }
                        }
                    }
                    const int run = has_open && tier(i) == 0 ? open_run(i) : -1;
                    if (run >= 0) {
                        open_cell(6 * run) = wall_eta0;
                        open_cell(6 * run + 1) = wall_h0;
                        open_cell(6 * run + 2) = qcx(i);
                        open_cell(6 * run + 3) = qcy(i);
                        open_cell(6 * run + 4) = dmx;
                        open_cell(6 * run + 5) = dmy;
                    } else {
                        swe::landMomentum(qcx(i), qcy(i), dmx, dmy, area(i), depth(i), manning(i),
                                          dt_c, dry);
                        if (sweOutOfRange(depth(i), head(i), qcx(i), qcy(i), dry))
                            Kokkos::atomic_min(&ctrl(0), static_cast<double>(i));
                    }
                }
                // The wetting front reached the halo's outer ring: rebuild next cycle. Read by
                // pollControl() with the range check, in place of a reduction per firing.
                if (front && frontier(i) && depth(i) >= h_on)
                    Kokkos::atomic_store(&ctrl(1), 1.0);
            });
    }
    if (k != 0)
        return;

    // Boundary edges (tier-0 cadence). One thread per cell's run of edges
    // preserves the serial per-cell ordering for multi-edge cells.
    const int nbc = static_cast<int>(bc_cell_host_.size());
    if (nbc > 0) {
        auto run_ptr = d_bc_run_ptr_;
        auto bc_cell = d_bc_cell_, bc_slot = d_bc_slot_, bc_type = d_bc_type_;
        auto bc_accum = d_bc_accum_, bc_slope = d_bc_slope_;
        auto bc_in = d_bc_in_, bc_out = d_bc_out_;
        auto bc_requested = d_bc_requested_, bc_last_flow = d_bc_last_flow_;
        auto bc_last_dt = d_bc_last_dt_;
        auto bc_head = d_bc_head_, bc_flow = d_bc_flow_;
        auto bc_q = d_bc_q_;
        auto active = d_active_;
        auto edge_len = d_edge_length_;
        auto mann = d_mannings_n_;
        auto vxv = d_vx_, vyv = d_vy_;
        auto cxv = d_tri_cx_, cyv = d_tri_cy_;
        const bool vfr_face = (opts_->face_reconstruction == FaceDepth2D::VFR_FACE);
        const bool diffusive = diffusive_;
        auto bc_conv = d_bc_conv_;
        const double fr_max = opts_->froude_max, dh_eps = opts_->flux_dh_eps;
        const int bt_wall = static_cast<int>(BoundaryType::WALL);
        const int bt_normal = static_cast<int>(BoundaryType::NORMAL_FLOW);
        const int bt_flow = static_cast<int>(BoundaryType::SPECIFIED_FLOW);
        const int bt_rating = static_cast<int>(BoundaryType::RATING_CURVE);
        const int bt_stage = static_cast<int>(BoundaryType::SPECIFIED_STAGE);
        auto bc_conc = d_bc_conc_, bc_gain = d_bc_gain_, bc_loss = d_bc_loss_;
        auto bc_req_mass = d_bc_req_mass_, bc_app_mass = d_bc_app_mass_;
        Kokkos::parallel_for(
            "fireBc", Kokkos::RangePolicy<ExecSpace>(0, n_bc_runs_), KOKKOS_LAMBDA(int run) {
                for (int kk = run_ptr(run); kk < run_ptr(run + 1); ++kk) {
                    const int i = bc_cell(kk);
                    if (tier(i) != 0 || !active(i))
                        continue;
                    const int idx = bc_slot(kk);
                    const int ty = bc_type(kk);
                    const double L = edge_len(idx);
                    const double n = mann(i);
                    double f = 0.0;
                    // FULL_SWE: the momentum this edge booked (m⁴/s), so a clamp
                    // can take the rejected fraction back.
                    double side_mx = 0.0, side_my = 0.0;
                    if (swe) {
                        // Ghost-cell Riemann boundary: mass AND momentum
                        // (swe::boundaryFlux, shared with the serial marcher).
                        if (L > 1.0e-12) {
                            const swe::BoundaryFlux r = swe::boundaryFlux(
                                ty, L, slot_nx(idx), slot_ny(idx), open_cell(6 * run),
                                open_cell(6 * run + 1), open_cell(6 * run + 2),
                                open_cell(6 * run + 3), n, bc_slope(kk), bc_head(kk), bc_flow(kk),
                                bc_conv(kk), dry);
                            f = r.flow;
                            side_mx = r.fmx * L * dt_c;
                            side_my = r.fmy * L * dt_c;
                            open_cell(6 * run + 4) += side_mx;
                            open_cell(6 * run + 5) += side_my;
                        }
                    } else if (ty == bt_wall) {
                        f = 0.0;
                    } else if (ty == bt_normal) {
                        const double S = bc_slope(kk);
                        double h_out = depth(i);
                        if (vfr_face) {
                            const int e = idx % kMaxCellVerts, nvi = nvv(i);
                            const double za = vz(cvv(i * kMaxCellVerts + (e + 1) % nvi));
                            const double zb = vz(cvv(i * kMaxCellVerts + (e + 2) % nvi));
                            h_out = inertial::faceDepthFromEta(head(i), (za < zb) ? za : zb,
                                                               (za < zb) ? zb : za);
                        }
                        // Signed slope, as the two CPU marchers: positive
                        // drains the domain, negative feeds it.
                        if (S != 0.0 && depth(i) > 0.0 && h_out > 0.0 && n > 0.0) {
                            const double sgnS = (S > 0.0) ? 1.0 : -1.0;
                            const double h53 = h_out * ::openswmm::pmath::cbrt(h_out * h_out);
                            f = -sgnS * (h53 * std::sqrt(S < 0.0 ? -S : S) / n) * L;
                        }
                    } else if (ty == bt_flow || ty == bt_rating) {
                        f = -bc_flow(kk) * L;
                    } else if (ty == bt_stage && diffusive) {
                        // Diffusive-wave stage boundary: the collapsed Manning
                        // conductance against the prescribed stage (== serial
                        // boundaryEdgeFlux).
                        const double eta_bc = bc_head(kk);
                        const double dh = head(i) - eta_bc;
                        // Triangle expression retained verbatim; a quad uses the
                        // centroid-to-edge normal distance (== serial).
                        const double dx_b =
                            (nvv(i) == 3) ? ((L > 1.0e-12) ? (2.0 * area(i)) / (3.0 * L) : 0.0)
                                          : slot_dist(idx);
                        if (n > 0.0 && dx_b > 1.0e-12) {
                            double h_up;
                            if (vfr_face) {
                                const int e = idx % kMaxCellVerts, nvi = nvv(i);
                                const double za = vz(cvv(i * kMaxCellVerts + (e + 1) % nvi));
                                const double zb = vz(cvv(i * kMaxCellVerts + (e + 2) % nvi));
                                h_up = inertial::faceDepthFromEta((dh > 0.0) ? head(i) : eta_bc,
                                                                  (za < zb) ? za : zb,
                                                                  (za < zb) ? zb : za);
                            } else {
                                const double hb = eta_bc - cz(i);
                                h_up = (dh > 0.0) ? depth(i) : (hb > 0.0 ? hb : 0.0);
                            }
                            if (h_up > 0.0)
                                f = diffusive::stageBoundaryFlux(h_up, dh, n, dx_b, L, dh_eps);
                        }
                    } else if (ty == bt_stage) {
                        // Inertial stage boundary (mirrors the serial
                        // marcher): the interior momentum law integrated
                        // against a ghost held at η_bc, zero-gradient q.
                        const double eta_bc = bc_head(kk);
                        double hf;
                        if (vfr_face) {
                            const int e = idx % kMaxCellVerts, nvi = nvv(i);
                            const double za = vz(cvv(i * kMaxCellVerts + (e + 1) % nvi));
                            const double zb = vz(cvv(i * kMaxCellVerts + (e + 2) % nvi));
                            const double eta_hi = (head(i) > eta_bc) ? head(i) : eta_bc;
                            hf = inertial::faceDepthFromEta(eta_hi, (za < zb) ? za : zb,
                                                            (za < zb) ? zb : za);
                        } else {
                            hf = inertial::faceFlowDepth(head(i), eta_bc, cz(i));
                        }
                        if (hf <= dry || L <= 1.0e-12) {
                            bc_q(kk) = 0.0;
                            continue;
                        }
                        double deta = head(i) - eta_bc;
                        if (std::fabs(deta) < inertial::kEtaDeadband)
                            deta = 0.0;
                        // Ghost across the edge at the centroid→edge
                        // distance 2A/(3L).
                        const double slope = (nvv(i) == 3) ? deta * (3.0 * L) / (2.0 * area(i))
                                                           : deta / slot_dist(idx);
                        double qn1 = inertial::inertialFaceUpdate(
                            bc_q(kk), bc_q(kk), hf, dt_c, slope, n * n, std::fabs(bc_q(kk)));
                        qn1 = inertial::froudeCap(qn1, hf, fr_max);
                        f = qn1 * L; // inflow-positive
                    }
                    bc_last_dt(kk) = dt_c;
                    if (f == 0.0) {
                        bc_q(kk) = 0.0;
                        continue;
                    }
                    // Volume-space clamp; booked flux re-derived from the
                    // applied change (mirrors ExplicitInertialSolver).
                    const double requested_volume = dt_c * f;
                    bc_requested(kk) += requested_volume;
                    const double v_old = vol(i);
                    const double v_requested = v_old + dt_c * f;
                    double v_new = v_requested;
                    if (ty == bt_stage && !swe) {
                        // Equilibrium clamp, kept as the tiny-cell /
                        // overshoot backstop: one substep moves the cell AT
                        // MOST to the prescribed stage.
                        const double v_eq = cell.volumeFromEta(i, bc_head(kk));
                        if (f < 0.0) {
                            const double lo = (v_old < v_eq) ? v_old : v_eq;
                            if (v_new < lo)
                                v_new = lo;
                        } else {
                            const double hi = (v_old > v_eq) ? v_old : v_eq;
                            if (v_new > hi)
                                v_new = hi;
                        }
                    }
                    if (v_new < 0.0)
                        v_new = 0.0; // availability floor
                    f = (v_new - v_old) / dt_c;
                    bc_last_flow(kk) = f;
                    // FULL_SWE booked its momentum against the REQUESTED mass;
                    // when the clamp shrank the mass, take the same fraction of
                    // the momentum back (== serial: compare the volumes).
                    if (swe && v_new != v_requested) {
                        const double lam = (v_new - v_old) / requested_volume;
                        open_cell(6 * run + 4) += side_mx * (lam - 1.0);
                        open_cell(6 * run + 5) += side_my * (lam - 1.0);
                    }
                    // Momentum matches applied mass (== serial rescale).
                    bc_q(kk) = (L > 1.0e-12) ? f / L : 0.0;
                    if (species) {
                        // Receipts: outflow at the cell's concentration, inflow
                        // at the edge's (== serial).
                        const double applied_volume = v_new - v_old;
                        for (int r = 0; r < ns; ++r) {
                            const double c =
                                requested_volume < 0.0 ? rows.conc(r, i) : bc_conc(kk * ns + r);
                            bc_req_mass(kk * ns + r) += requested_volume * c;
                            bc_app_mass(kk * ns + r) += applied_volume * c;
                        }
                    }
                    if (f != 0.0) {
                        if (species) {
                            if (v_new < v_old)
                                rows.sink(i, v_old - v_new, bc_loss, kk * ns);
                            else
                                rows.arrive(i, v_new - v_old, bc_conc, kk * ns, bc_gain, kk * ns);
                        }
                        vol(i) = v_new;
                        bc_accum(kk) += dt_c * f;
                        const double applied = v_new - v_old;
                        if (applied > 0.0)
                            bc_in(kk) += applied;
                        else
                            bc_out(kk) -= applied;
                        double e2, d2;
                        cell.etaDepth(i, vol(i), e2, d2);
                        head(i) = e2;
                        depth(i) = d2;
                    }
                    // Perot completion: add the boundary edge's contribution
                    // the interior-only rebuild missed (== serial marcher).
                    if (perot && bc_q(kk) != 0.0) {
                        const int e = idx % kMaxCellVerts, nvi = nvv(i);
                        const int va = cvv(i * kMaxCellVerts + (e + 1) % nvi);
                        const int vb = cvv(i * kMaxCellVerts + (e + 2) % nvi);
                        const double mxb = 0.5 * (vxv(va) + vxv(vb));
                        const double myb = 0.5 * (vyv(va) + vyv(vb));
                        const double fo = -f; // outward flux (m³/s)
                        const double inv_a = 1.0 / area(i);
                        qcx(i) += fo * (mxb - cxv(i)) * inv_a;
                        qcy(i) += fo * (myb - cyv(i)) * inv_a;
                    }
                }
                const int i = bc_cell(run_ptr(run));
                if (swe && tier(i) == 0 && active(i)) {
                    swe::landMomentum(qcx(i), qcy(i), open_cell(6 * run + 4),
                                      open_cell(6 * run + 5), area(i), depth(i), mann(i), dt_c,
                                      dry);
                    if (sweOutOfRange(depth(i), head(i), qcx(i), qcy(i), dry))
                        Kokkos::atomic_min(&ctrl(0), static_cast<double>(i));
                }
            });
    }

    fireExchange(dt_c, rk_exchange_stage_ ? 2 : 3);
}

// The junction exchange of one tier-0 pass. `pass` selects what it does:
//   1  evaluate the law only and keep each point's rate (before the cells of a tier-0 step
//      move, or at the start of a second-order stage);
//   2  apply the kept rates, booking half of what moves (a second-order stage);
//   3  apply the kept rates, booking all of it (a first-order step).
// The law is evaluated on the surface the faces of the step read: evaluated after the cell
// update, a spill read the receiving cell one step of outflow low, and the steady exchange
// carried an error that grew with the step (issue #357). A second-order stage books half
// because the step is the average of its two stages (== ExplicitInertialSolver,
// evaluateExchange and rk_exchange_stage_).
// HANCOCK: a cell whose law asks for an exchange takes no half-step advance
// (ExplicitInertialSolver::holdExchangeCells, #357).
void ExplicitKokkosSurfaceSolver::holdExchangeCells(double dt_c) {
    const int np = static_cast<int>(exch_host_.size());
    if (np == 0 || !state_->nodes_1d)
        return;
    fireExchange(dt_c, 1);
    auto kept = d_rk_exq_;
    auto cp_cell = d_cp_cell_;
    auto active = d_active_;
    auto hk_dh = d_hk_dh_, hk_du = d_hk_du_, hk_dv = d_hk_dv_;
    // Points that share a cell all write zero.
    Kokkos::parallel_for(
        "hold_exchange_cells", Kokkos::RangePolicy<ExecSpace>(0, np), KOKKOS_LAMBDA(int kk) {
            const int ci = cp_cell(kk);
            if (ci >= 0 && active(ci) && kept(kk) != 0.0)
                hk_dh(ci) = hk_du(ci) = hk_dv(ci) = 0.0;
        });
}

void ExplicitKokkosSurfaceSolver::fireExchange(double dt_c, int pass) {
    auto vol = d_volume_, head = d_head_, depth = d_depth_;
    auto qcx = d_qcx_, qcy = d_qcy_;
    auto ctrl = d_ctrl_;
    const bool swe = swe_;
    const bool vfr = (opts_->cell_closure == CellClosure2D::VFR);
    const double dry = opts_->dry_depth;
    const CellClosure cell = closure();
    const bool species = species_;
    const SpeciesRows rows = speciesRows();
    const int ns = ns_;
    auto kept = d_rk_exq_, drawn_half = d_rk_drawn_half_;
    const double booked = pass == 2 ? 0.5 : 1.0;
    // Live junction exchange at tier-0 cadence. Shared-cell drains and
    // shared-node spill budgets are order-dependent by contract, so points
    // that share either fire in serial point order on one thread; the groups
    // built at initialize are mutually independent and fire concurrently.
    const int np = static_cast<int>(exch_host_.size());
    if (np > 0 && state_->nodes_1d) {
        auto group_ptr = d_cp_group_ptr_, group_item = d_cp_group_item_;
        auto cp_cell = d_cp_cell_, cp_vertex = d_cp_vertex_, cp_node = d_cp_node_;
        auto cp_cd = d_cp_cd_, cp_area = d_cp_area_;
        auto cp_law = d_cp_law_, cp_hb = d_cp_head_b_, cp_he = d_cp_head_e_;
        auto head_cells = d_head_cells_;
        auto cp_geo = d_cp_geo_, cp_coef = d_cp_coef_;
        auto cp_eq = d_cp_eq_;
        auto npa = d_node_pond_area_, nsealed = d_node_sealed_;
        const double eq_window = state_->node_pond_area_m2 ? state_->coupling_window_s : 0.0;
        auto exch = d_exch_, node_drawn = d_node_drawn_;
        auto spill_asked = d_node_spill_asked_, spill_withheld = d_node_spill_withheld_;
        auto coup_app = d_coupling_applied_;
        auto nh = d_node_head_, nd = d_node_depth_, nv = d_node_volume_;
        auto nfv = d_node_fullvol_;
        auto ninv = d_node_invert_, nfd = d_node_fulldepth_;
        auto active = d_active_;
        auto vs_ptr = d_vs_ptr_, vs_idx = d_vs_idx_;
        auto vs_wt = d_vs_wt_;
        auto vzv = d_vz_;
        const double len12 = opts_->len_1d_to_2d;
        const double vol12 = opts_->vol_1d_to_2d;
        const double beta = opts_->exchange_beta;
        auto exch_mass = d_exch_mass_, exch_spill = d_exch_spill_;
        auto cp_gain = d_cp_gain_, node_conc = d_node_conc_;
        const bool has_node_conc = has_node_conc_;
        Kokkos::parallel_for(
            "fireExchange", Kokkos::RangePolicy<ExecSpace>(0, n_cp_groups_),
            KOKKOS_LAMBDA(int group) {
                for (int gi = group_ptr(group); gi < group_ptr(group + 1); ++gi) {
                    const int kk = group_item(gi);
                    const int ci = cp_cell(kk);
                    if (ci < 0 || (pass != 1 && !active(ci)))
                        continue;
                    const int ni = cp_node(kk);
                    double Q;
                    if (pass != 1) {
                        Q = kept(kk);
                    } else {
                        const int vtx = cp_vertex(kk);

                        // couplingHead2D: pseudo-Laplacian vertex head (FLAT) /
                        // wet-masked depth-weighted η (VFR) / cell head.
                        double h_2d;
                        if (cp_he(kk) > cp_hb(kk)) {
                            // COUPLING_HEAD VERTEX / STENCIL_WET_MEAN (couplingHead2D).
                            double num = 0.0, den = 0.0;
                            for (int p = cp_hb(kk); p < cp_he(kk); ++p) {
                                const int t = head_cells(p);
                                const double h = depth(t);
                                if (!(h >= dry))
                                    continue;
                                num += h * head(t);
                                den += h;
                            }
                            h_2d = (den > 0.0) ? num / den : head(ci);
                        } else if (vtx < 0) {
                            h_2d = head(ci);
                        } else if (vfr) {
                            double num = 0.0, den = 0.0;
                            for (int p = vs_ptr(vtx); p < vs_ptr(vtx + 1); ++p) {
                                const int t = vs_idx(p);
                                const double h = depth(t);
                                if (!(h >= dry))
                                    continue;
                                num += h * head(t);
                                den += h;
                            }
                            h_2d = (den > 0.0) ? num / den : vzv(vtx);
                        } else {
                            double h = 0.0;
                            for (int p = vs_ptr(vtx); p < vs_ptr(vtx + 1); ++p)
                                h += vs_wt(p) * head(vs_idx(p));
                            h_2d = h;
                        }
                        const double h_1d = nh(ni) * len12;

                        double depth_2d_avail;
                        if (vtx >= 0) {
                            depth_2d_avail = 0.0;
                            for (int p = vs_ptr(vtx); p < vs_ptr(vtx + 1); ++p) {
                                const double dpt = depth(vs_idx(p));
                                if (dpt > depth_2d_avail)
                                    depth_2d_avail = dpt;
                            }
                        } else {
                            depth_2d_avail = depth(ci);
                        }
                        const double depth_1d_avail = nd(ni) * len12;

                        if (cp_law(kk) == 1) {
                            // WEIR_ORIFICE (computeNodeCouplingQ): no rim gate,
                            // no area ramp — the law is zero below the crest.
                            openswmm::twoD::exchange::Geometry g;
                            g.z_crest = cp_geo(3 * kk + 0);
                            g.l_weir = cp_geo(3 * kk + 1);
                            g.a_orif = cp_geo(3 * kk + 2);
                            openswmm::twoD::exchange::Coefficients c;
                            c.c_w = cp_coef(5 * kk + 0);
                            c.c_sw = cp_coef(5 * kk + 1);
                            c.c_oi = cp_coef(5 * kk + 2);
                            c.c_oo = cp_coef(5 * kk + 3);
                            c.h_eps = cp_coef(5 * kk + 4);
                            Q = openswmm::twoD::exchange::exchange(g, c, h_2d, h_1d).q;
                        } else {
                            const double crown = (ninv(ni) + nfd(ni)) * len12;
                            const double h_max = (h_1d > h_2d) ? h_1d : h_2d;
                            const double A_eff = devEffectiveArea(h_max, crown, nfd(ni),
                                                                  cp_area(kk), cp_area(kk) * 2.0);

                            Q = devOrificeFlow(h_2d - h_1d, cp_cd(kk), A_eff);

                            const double CAP_BAND = 0.05;
                            double ct = (h_max - crown) / CAP_BAND;
                            ct = (ct < 0.0) ? 0.0 : (ct > 1.0 ? 1.0 : ct);
                            Q *= ct * ct * (3.0 - 2.0 * ct);
                        }

                        Q *= (Q > 0.0) ? devWetRamp(depth_2d_avail, dry)
                                       : devWetRamp(depth_1d_avail, dry);
                        if (cp_eq(kk) && eq_window > 0.0) { // COUPLING_EQUALIZE
                            const double cap =
                                openswmm::twoD::pond::equalizeCap(h_2d - h_1d, eq_window, npa(ni));
                            Q = (Q > cap) ? cap : ((Q < -cap) ? -cap : Q);
                        }
                        if (nsealed(ni) != 0.0) // a sealed lid passes nothing either way
                            Q = 0.0;
                    }
                    if (pass == 1) {
                        kept(kk) = Q;
                        continue;
                    }
                    if (Q == 0.0)
                        continue;

                    if (Q > 0.0) { // 2D → 1D drain: availability share
                        const double vmax = vol(ci) > 0.0 ? vol(ci) : 0.0;
                        const double cap = beta * vmax / dt_c;
                        if (Q > cap)
                            Q = cap;
                    } else {
                        // 1D → 2D spill: PONDED budget only (C3). See the CPU
                        // marcher for why total node storage is wrong — the
                        // spill exits at the rim and cannot reach below-crown
                        // conveyance storage. The two backends must agree.
                        const double ponded = (nv(ni) > nfv(ni)) ? (nv(ni) - nfv(ni)) : 0.0;
                        const double avail0 = ponded * vol12 - node_drawn(ni);
                        const double avail = (avail0 > 0.0) ? avail0 : 0.0;
                        const double want = -Q * dt_c;
                        // #357: what the law asked for and what the budget withheld, at the
                        // stage weight (== the CPU marcher's per-node ledgers).
                        spill_asked(ni) += booked * want;
                        if (avail <= 0.0) {
                            spill_withheld(ni) += booked * want;
                            continue;
                        }
                        const double take = (want < avail) ? want : avail;
                        node_drawn(ni) += take;
                        spill_withheld(ni) += booked * (want - take);
                        if (pass == 2)
                            drawn_half(ni) += 0.5 * take;
                        Q = -take / dt_c;
                    }
                    // C1: mirror of the CPU marcher — book the signed
                    // per-cell abstraction where the node exchange actually
                    // moves water. The two sites above book `coup`, which
                    // only carries the FORCING API's prescribed rate.
                    // A drain leaves at the cell's concentration, booked per
                    // point for the node; a spill arrives at the node's
                    // published row values, frozen for the advance (== serial).
                    if (species) {
                        if (Q > 0.0) {
                            rows.sink(ci, Q * dt_c, exch_mass, kk * ns);
                        } else if (has_node_conc) {
                            const double v_in = -Q * dt_c;
                            rows.arrive(ci, v_in, node_conc, ni * ns, cp_gain, kk * ns);
                            exch_spill(kk) += v_in;
                        }
                    }
                    coup_app(ci) += -Q * dt_c;
                    vol(ci) -= Q * dt_c;
                    if (vol(ci) < 0.0)
                        vol(ci) = 0.0;
                    exch(kk) += booked * (Q * dt_c);
                    double e2, d2;
                    cell.etaDepth(ci, vol(ci), e2, d2);
                    head(ci) = e2;
                    depth(ci) = d2;
                    if (swe && sweOutOfRange(d2, e2, qcx(ci), qcy(ci), dry))
                        Kokkos::atomic_min(&ctrl(0), static_cast<double>(ci));
                }
            });
    }
}

void ExplicitKokkosSurfaceSolver::runMacroCycle(double dt0, int nsub) {
    kperf::count_macro_cycle();
    const int K = K_;
    // HANCOCK under LTS: the cycle fits the gradients and the half-step increments at the start
    // of each cell's interval, over the cell's own step; the face pass reads them (== serial).
    struct HancockCycle {
        bool& flag;
        HancockCycle(bool& f, bool on) : flag(f) { flag = on; }
        HancockCycle(const HancockCycle&) = delete;
        HancockCycle& operator=(const HancockCycle&) = delete;
        ~HancockCycle() { flag = false; }
    } hancock_cycle(hk_cycle_, hk_tiered_);
    for (int s = 0; s < nsub; ++s) {
        if (hk_tiered_) {
            hk_substep_ = s;
            // The vertex bounds depend on the state alone: once per substep, at the vertices the
            // due tiers' cells read (B3). Every cell starts an interval at s = 0; later only the
            // due tiers' cells do, and a frozen coarser neighbor keeps the gradients and
            // increments of its own start.
            int due = 0; // the due tiers are a prefix: 2^k divides s for every k up to the last
            while (due < K && s % (1 << due) == 0)
                ++due;
            computeVertexBoundsSwe(due);
            for (int k = 0; k < K; ++k) {
                if (s % (1 << k))
                    continue;
                computeLimitedGradientsSwe(tier_off_[k], tier_off_[k + 1]);
                computeHancockPredictorSwe(tier_off_[k], tier_off_[k + 1], (1 << k) * dt0);
            }
            holdExchangeCells(dt0); // a coupling point's cell is in tier 0, due at every substep
        }
        for (int k = 0; k < K; ++k) {
            if (s % (1 << k))
                continue;
            fireFaces(k, (1 << k) * dt0);
        }
        for (int k = 0; k < K; ++k) {
            if ((s + 1) % (1 << k))
                continue;
            fireCells(k, (1 << k) * dt0);
        }
        ++substeps_run_;
        ++last_steps_;
    }
}

// ===========================================================================
// Optional momentum physics: Coriolis, turbulent mixing, wall drag
// ===========================================================================
// Each routine follows its MomentumPhysics2D counterpart and keeps that code's
// summation orders, so the OpenMP backend reproduces the CPU marcher exactly.

void ExplicitKokkosSurfaceSolver::physicsRotate(double angle) {
    if (angle == 0)
        return;
    const double c = ::openswmm::pmath::cos(angle), s = ::openswmm::pmath::sin(angle);
    auto qx = d_qcx_, qy = d_qcy_;
    Kokkos::parallel_for(
        "ph_rotate", Kokkos::RangePolicy<ExecSpace>(0, mesh_->n_triangles()), KOKKOS_LAMBDA(int i) {
            const double x = qx(i), y = qy(i);
            qx(i) = c * x + s * y;
            qy(i) = c * y - s * x;
        });
}

double ExplicitKokkosSurfaceSolver::physicsWallDrag(double seconds) {
    const int n = n_wall_drag_;
    if (n == 0)
        return 0.0;
    auto slots = d_wd_slot_, group = d_wd_group_;
    auto cw = d_wd_cw_, removed = d_wd_removed_;
    auto h = d_depth_, eta = d_head_, qx = d_qcx_, qy = d_qcy_;
    auto area = d_tri_area_, len = d_edge_length_, snx = d_slot_nx_, sny = d_slot_ny_;
    auto vz = d_vz_;
    auto cvv = d_cell_v_, nvv = d_nv_;
    const double dry = opts_->dry_depth;
    const bool vfr = opts_->cell_closure == CellClosure2D::VFR;
    // The CPU sweeps every slot forward, then every slot in reverse. Slots of
    // different cells are independent, so each cell runs its own forward and
    // reverse sweep; the energy terms are folded below in the CPU's order.
    Kokkos::parallel_for(
        "ph_wall_drag", Kokkos::RangePolicy<ExecSpace>(0, n_wall_groups_), KOKKOS_LAMBDA(int g) {
            const int first = group(g), last = group(g + 1);
            for (int pass = 0; pass < 2; ++pass) {
                for (int step = 0; step < last - first; ++step) {
                    const int s = pass == 0 ? first + step : last - 1 - step;
                    const int out = pass == 0 ? s : n + s;
                    removed(out) = 0.0;
                    const int slot = slots(s);
                    const int i = slot / kMaxCellVerts;
                    if (h(i) <= dry)
                        continue;
                    double hw = h(i);
                    if (vfr) {
                        const int e = slot % kMaxCellVerts, nvi = nvv(i);
                        const double za = vz(cvv(i * kMaxCellVerts + (e + 1) % nvi));
                        const double zb = vz(cvv(i * kMaxCellVerts + (e + 2) % nvi));
                        hw = inertial::faceDepthFromEta(eta(i), (zb < za) ? zb : za,
                                                        (za < zb) ? zb : za);
                    }
                    const double k = cw(s) * len(slot) * hw / (area(i) * h(i));
                    if (k == 0)
                        continue;
                    const double tx = -sny(slot), ty = snx(slot);
                    const double ut = (qx(i) * tx + qy(i) * ty) / h(i);
                    if (ut == 0)
                        continue;
                    const double next =
                        Kokkos::copysign(1.0 / (1.0 / std::fabs(ut) + .5 * seconds * k), ut);
                    const double dq = h(i) * (next - ut);
                    qx(i) += dq * tx;
                    qy(i) += dq * ty;
                    removed(out) = .5 * area(i) * h(i) * (ut - next) * (ut + next);
                }
            }
        });
    auto removed_h = Kokkos::create_mirror_view_and_copy(Kokkos::HostSpace(), removed);
    double sum = 0;
    for (int s = 0; s < n; ++s)
        sum += removed_h(s);
    for (int s = n - 1; s >= 0; --s)
        sum += removed_h(n + s);
    return sum;
}

double ExplicitKokkosSurfaceSolver::physicsEnergy(const DView& qx, const DView& qy) {
    const int nt = mesh_->n_triangles();
    auto h = d_depth_, area = d_tri_area_, part = d_ph_energy_;
    const double dry = opts_->dry_depth;
    constexpr int block = MomentumPhysics2D::energy_block;
    // The total decides whether a mixing sub-step is accepted, so it is folded
    // in the CPU's order. Only the blocks' sums cross to the host.
    Kokkos::parallel_for(
        "ph_energy", Kokkos::RangePolicy<ExecSpace>(0, static_cast<int>(part.extent(0))),
        KOKKOS_LAMBDA(int b) {
            const int end = (b + 1) * block < nt ? (b + 1) * block : nt;
            double sum = 0;
            for (int i = b * block; i < end; ++i)
                if (h(i) > dry)
                    sum += .5 * area(i) * (qx(i) * qx(i) + qy(i) * qy(i)) / h(i);
            part(b) = sum;
        });
    Kokkos::deep_copy(ph_energy_host_, part);
    double sum = 0;
    for (std::size_t b = 0; b < ph_energy_host_.extent(0); ++b)
        sum += ph_energy_host_(b);
    return sum;
}

void ExplicitKokkosSurfaceSolver::physicsBuildStencils() {
    const int nt = mesh_->n_triangles();
    const int ne = edges_.ne;
    auto conn = d_ph_conn_, wetc = d_ph_wet_;
    auto cLv = d_cL_, cRv = d_cR_;
    auto ptr = d_cell_ptr_, edge = d_cell_edge_;
    auto cx = d_tri_cx_, cy = d_tri_cy_;
    auto stid = d_ph_stid_, stn = d_ph_stn_;
    auto stgx = d_ph_stgx_, stgy = d_ph_stgy_;
    Kokkos::parallel_for(
        "ph_stencil", Kokkos::RangePolicy<ExecSpace>(0, nt), KOKKOS_LAMBDA(int i) {
            for (int k = 0; k < 5; ++k) {
                stid(5 * i + k) = 0;
                stgx(5 * i + k) = 0;
                stgy(5 * i + k) = 0;
            }
            stn(i) = 0;
            if (!wetc(i))
                return;
            int ids[5] = {i, 0, 0, 0, 0};
            double gx[5] = {0, 0, 0, 0, 0}, gy[5] = {0, 0, 0, 0, 0};
            int count = 1;
            double xx = 0, xy = 0, yy = 0;
            for (int p = ptr(i); p < ptr(i + 1); ++p) {
                const int e = edge(p);
                if (!conn(e))
                    continue;
                const int j = cLv(e) == i ? cRv(e) : cLv(e);
                const double dx = cx(j) - cx(i), dy = cy(j) - cy(i);
                const double w = 1 / (dx * dx + dy * dy);
                ids[count] = j;
                gx[count] = w * dx;
                gy[count] = w * dy;
                ++count;
                xx += w * dx * dx;
                xy += w * dx * dy;
                yy += w * dy * dy;
            }
            const double det = xx * yy - xy * xy;
            const bool single = count < 3 || det <= 1e-10 * (xx + yy) * (xx + yy);
            if (!single) {
                for (int k = 1; k < count; ++k) {
                    const double x = gx[k], y = gy[k];
                    gx[k] = (yy * x - xy * y) / det;
                    gy[k] = (xx * y - xy * x) / det;
                    gx[0] -= gx[k];
                    gy[0] -= gy[k];
                }
            }
            for (int k = 0; k < 5; ++k) {
                stid(5 * i + k) = ids[k];
                stgx(5 * i + k) = gx[k];
                stgy(5 * i + k) = gy[k];
            }
            stn(i) = single ? 1 : count;
        });

    // A corner with one wet neighbor cannot determine a transverse gradient: it
    // borrows a connected neighbor's complete stencil. A borrowing cell can
    // serve a later one, so these few cells run in ascending order on one thread.
    auto single = d_ph_single_;
    int n_single = 0;
    Kokkos::parallel_scan(
        "ph_single_list", Kokkos::RangePolicy<ExecSpace>(0, nt),
        KOKKOS_LAMBDA(int i, int& upd, bool fin) {
            const int f = (wetc(i) && stn(i) == 1) ? 1 : 0;
            if (fin && f)
                single(upd) = i;
            upd += f;
        },
        n_single);
    if (n_single > 0)
        Kokkos::parallel_for(
            "ph_single", Kokkos::RangePolicy<ExecSpace>(0, 1), KOKKOS_LAMBDA(int) {
                for (int idx = 0; idx < n_single; ++idx) {
                    const int i = single(idx);
                    for (int p = ptr(i); p < ptr(i + 1); ++p) {
                        const int e = edge(p);
                        if (!conn(e))
                            continue;
                        const int j = cLv(e) == i ? cRv(e) : cLv(e);
                        if (stn(j) > 1) {
                            for (int k = 0; k < 5; ++k) {
                                stid(5 * i + k) = stid(5 * j + k);
                                stgx(5 * i + k) = stgx(5 * j + k);
                                stgy(5 * i + k) = stgy(5 * j + k);
                            }
                            stn(i) = stn(j);
                            break;
                        }
                    }
                }
            });

    // Each connected face's velocity gradient as weights on the cells of its two stencils, with
    // the correction that makes the normal derivative the centroid-to-centroid difference. A face
    // reads at most twelve cells; the arrays are as wide as the widest face found so far (six on
    // triangles, eight on quadrilaterals, more beside a borrowed stencil).
    auto nxv = d_nx_, nyv = d_ny_, emx = d_mx_, emy = d_my_;
    auto fn = d_ph_fn_;
    auto fwi = d_ph_fwi_, fbx = d_ph_fbx_, fby = d_ph_fby_;
    for (;;) {
        const int width = ph_face_width_;
        auto fid = d_ph_fid_;
        auto fgx = d_ph_fgx_, fgy = d_ph_fgy_;
        // Above 12: a face whose normal does not point from its left cell to its right.
        int widest = 0;
        Kokkos::parallel_reduce(
            "ph_face_weights", Kokkos::RangePolicy<ExecSpace>(0, ne),
            KOKKOS_LAMBDA(int e, int& most) {
                fn(e) = 0;
                fwi(e) = fbx(e) = fby(e) = 0;
                if (!conn(e))
                    return;
                const int i = cLv(e), j = cRv(e);
                const double nx = nxv(e), ny = nyv(e);
                const double dx = cx(j) - cx(i), dy = cy(j) - cy(i);
                const double dn = dx * nx + dy * ny;
                if (!(dn > 0)) {
                    most = 1 << 20;
                    return;
                }
                int ids[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
                double gx[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
                double gy[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
                int count = 0;
                const double fx = emx(e), fy = emy(e);
                const double di = ::openswmm::pmath::hypot(fx - cx(i), fy - cy(i));
                const double dj = ::openswmm::pmath::hypot(fx - cx(j), fy - cy(j));
                const double wi = dj / (di + dj), wj = 1 - wi;
                for (int side = 0; side < 2; ++side) {
                    const int cell = side == 0 ? i : j;
                    const double w = side == 0 ? wi : wj;
                    for (int k = 0; k < stn(cell); ++k) {
                        const int id = stid(5 * cell + k);
                        int m = 0;
                        while (m < count && ids[m] != id)
                            ++m;
                        if (m == count) {
                            ids[m] = id;
                            ++count;
                        }
                        gx[m] += w * stgx(5 * cell + k);
                        gy[m] += w * stgy(5 * cell + k);
                    }
                }
                for (int side = 0; side < 2; ++side) {
                    const int id = side == 0 ? i : j;
                    int m = 0;
                    while (m < count && ids[m] != id)
                        ++m;
                    if (m == count) {
                        ids[m] = id;
                        ++count;
                    }
                    gx[m] += 0.0; // the CPU's add(id, 0, 0): keeps the sign of a zero identical
                    gy[m] += 0.0;
                }
                if (most < count)
                    most = count;
                if (count > width)
                    return; // the arrays are widened and this pass is run again
                double bx = 0, by = 0;
                for (int k = 0; k < count; ++k) {
                    const int id = ids[k];
                    const double delta = (id == j ? 1. : 0.) - (id == i ? 1. : 0.);
                    const double correction = (delta - gx[k] * dx - gy[k] * dy) / dn;
                    gx[k] += nx * correction;
                    gy[k] += ny * correction;
                    bx += std::fabs(2 * nx * gx[k] + ny * gy[k]) + std::fabs(ny * gx[k]);
                    by += std::fabs(nx * gy[k]) + std::fabs(nx * gx[k] + 2 * ny * gy[k]);
                    fid(width * e + k) = id;
                    fgx(width * e + k) = gx[k];
                    fgy(width * e + k) = gy[k];
                }
                fn(e) = count;
                fwi(e) = wi;
                fbx(e) = bx;
                fby(e) = by;
            },
            Kokkos::Max<int>(widest));
        if (widest > 12)
            throw std::runtime_error("Invalid mixing face geometry.");
        if (widest <= width)
            break;
        ph_face_width_ = widest;
        d_ph_fid_ = IView("face_stencil_id", static_cast<std::size_t>(widest) * ne);
        d_ph_fgx_ = DView("face_stencil_gx", static_cast<std::size_t>(widest) * ne);
        d_ph_fgy_ = DView("face_stencil_gy", static_cast<std::size_t>(widest) * ne);
    }
}

double ExplicitKokkosSurfaceSolver::physicsEvaluate(const DView& qx, const DView& qy,
                                                    const DView& rx, const DView& ry, double cs,
                                                    double background, double depth_coefficient) {
    const int nt = mesh_->n_triangles();
    const int ne = edges_.ne;
    auto h = d_depth_, eta = d_head_;
    auto conn = d_ph_conn_;
    auto cLv = d_cL_, cRv = d_cR_;
    auto conv = d_conveyance_;
    const double dry = opts_->dry_depth;
    // Which cells are wet and which faces connect two of them. The stencils and the faces'
    // gradient weights depend on the mesh and on this pattern alone, so they are rebuilt only
    // when it changes (#475, == MomentumPhysics2D::evaluate): one read back here, where each
    // evaluation built them and read back three times.
    auto wetc = d_ph_wet_;
    int changed = 0;
    Kokkos::parallel_reduce(
        "ph_pattern", Kokkos::RangePolicy<ExecSpace>(0, nt + ne),
        KOKKOS_LAMBDA(int k, int& flag) {
            if (k < nt) {
                const int w = (h(k) <= dry) ? 0 : 1;
                if (wetc(k) != w) {
                    wetc(k) = w;
                    flag = 1;
                }
                return;
            }
            const int e = k - nt;
            const int i = cLv(e), j = cRv(e);
            const double bi = eta(i) - h(i), bj = eta(j) - h(j);
            const double sill = (bi < bj) ? bj : bi;
            const double low = (eta(j) < eta(i)) ? eta(j) : eta(i);
            const int v = (conv(e) > 0 && h(i) > dry && h(j) > dry && low - sill > dry) ? 1 : 0;
            if (conn(e) != v) {
                conn(e) = v;
                flag = 1;
            }
        },
        Kokkos::Max<int>(changed));
    if (changed > 0 || !ph_pattern_valid_) {
        ph_pattern_valid_ = false; // a throw below leaves no half-built cache in use
        physicsBuildStencils();
        ph_pattern_valid_ = true;
    }

    auto ptr = d_cell_ptr_;
    auto area = d_tri_area_;
    auto stid = d_ph_stid_, stn = d_ph_stn_;
    auto stgx = d_ph_stgx_, stgy = d_ph_stgy_;
    auto visc = d_ph_visc_, walld = d_ph_walld_;
    const double kappa = 0.41; // MomentumPhysics2D::kappa
    Kokkos::parallel_for(
        "ph_viscosity", Kokkos::RangePolicy<ExecSpace>(0, nt), KOKKOS_LAMBDA(int i) {
            visc(i) = 0;
            if (!wetc(i))
                return;
            double ux = 0, uy = 0, vx = 0, vy = 0;
            for (int k = 0; k < stn(i); ++k) {
                const int j = stid(5 * i + k);
                const double u = qx(j) / h(j), v = qy(j) / h(j);
                ux += stgx(5 * i + k) * u;
                uy += stgy(5 * i + k) * u;
                vx += stgx(5 * i + k) * v;
                vy += stgy(5 * i + k) * v;
            }
            const double strain = std::sqrt(2 * ux * ux + 2 * vy * vy + (uy + vx) * (uy + vx));
            const double vorticity = std::fabs(vx - uy);
            if (depth_coefficient > 0) {
                const double a = depth_coefficient * h(i), b = kappa * walld(i);
                const double l = (b < a) ? b : a; // squared as a product, as the CPU solver does
                visc(i) = background + l * l * vorticity;
            } else {
                visc(i) = background + cs * cs * area(i) * strain;
            }
        });

    // Face stress and its contribution to the step bound, one face each.
    auto nxv = d_nx_, nyv = d_ny_, xi = d_xi_;
    auto etx = d_ph_etx_, ety = d_ph_ety_, ebx = d_ph_ebx_, eby = d_ph_eby_;
    auto fid = d_ph_fid_, fn = d_ph_fn_;
    auto fgx = d_ph_fgx_, fgy = d_ph_fgy_, fwi = d_ph_fwi_, fbx = d_ph_fbx_, fby = d_ph_fby_;
    const int width = ph_face_width_;
    Kokkos::parallel_for(
        "ph_face_stress", Kokkos::RangePolicy<ExecSpace>(0, ne), KOKKOS_LAMBDA(int e) {
            etx(e) = ety(e) = ebx(e) = eby(e) = 0;
            if (!conn(e))
                return;
            const int i = cLv(e), j = cRv(e);
            const double nx = nxv(e), ny = nyv(e);
            const double wi = fwi(e), wj = 1 - wi;
            double ux = 0, uy = 0, vx = 0, vy = 0;
            const double nu = wi * visc(i) + wj * visc(j);
            const double low = (eta(j) < eta(i)) ? eta(j) : eta(i);
            const double bi = eta(i) - h(i), bj = eta(j) - h(j);
            const double span = low - ((bi < bj) ? bj : bi);
            const double wet = (0. < span) ? span : 0.;
            const double weight = xi(e) * wet * nu * conv(e);
            for (int k = 0; k < fn(e); ++k) {
                const int id = fid(width * e + k);
                const double gx = fgx(width * e + k), gy = fgy(width * e + k);
                ux += gx * qx(id) / h(id);
                uy += gy * qx(id) / h(id);
                vx += gx * qy(id) / h(id);
                vy += gy * qy(id) / h(id);
            }
            etx(e) = weight * (2 * ux * nx + (uy + vx) * ny);
            ety(e) = weight * (2 * vy * ny + (uy + vx) * nx);
            ebx(e) = weight * fbx(e);
            eby(e) = weight * fby(e);
        });

    // Each cell gathers its faces in ascending face order, the order in which
    // the CPU's face loop adds to it.
    auto sedge = d_ph_sedge_;
    double rate = 0;
    Kokkos::parallel_reduce(
        "ph_gather", Kokkos::RangePolicy<ExecSpace>(0, nt),
        KOKKOS_LAMBDA(int c, double& mx) {
            double sx = 0, sy = 0, bx = 0, by = 0;
            const double mass = area(c) * h(c);
            for (int p = ptr(c); p < ptr(c + 1); ++p) {
                const int e = sedge(p);
                if (!conn(e))
                    continue;
                if (cLv(e) == c) {
                    sx += etx(e) / area(c);
                    sy += ety(e) / area(c);
                } else {
                    sx -= etx(e) / area(c);
                    sy -= ety(e) / area(c);
                }
                bx += ebx(e) / mass;
                by += eby(e) / mass;
            }
            rx(c) = sx;
            ry(c) = sy;
            double b = (bx < by) ? by : bx;
            // A viscosity that is not finite stops the step here, with the bound.
            if (!Kokkos::isfinite(visc(c)))
                b = std::numeric_limits<double>::infinity();
            if (mx < b)
                mx = b;
        },
        Kokkos::Max<double>(rate));
    if (rate < 0)
        rate = 0;
    if (!std::isfinite(rate)) {
        // Which of the two it was is asked only here, off the path of a sound step.
        int bad = 0;
        Kokkos::parallel_reduce(
            "ph_viscosity_check", Kokkos::RangePolicy<ExecSpace>(0, nt),
            KOKKOS_LAMBDA(int i, int& flag) {
                if (!Kokkos::isfinite(visc(i)))
                    flag = 1;
            },
            Kokkos::Max<int>(bad));
        if (bad > 0)
            throw std::runtime_error("Nonfinite Smagorinsky viscosity.");
        throw std::runtime_error("Nonfinite mixing timestep bound.");
    }
    ph_last_limit_ = rate > 0 ? .4 / rate : std::numeric_limits<double>::infinity();
    return ph_last_limit_;
}

void ExplicitKokkosSurfaceSolver::physicsAdvance(double cs, double seconds, double background,
                                                 double depth_coefficient, bool prepared) {
    if (seconds <= 0 || (cs == 0 && background == 0 && depth_coefficient == 0))
        return;
    const int nt = mesh_->n_triangles();
    auto qx = d_qcx_, qy = d_qcy_;
    auto rx = d_ph_rx_, ry = d_ph_ry_, sx = d_ph_sx_, sy = d_ph_sy_;
    auto tx = d_ph_tx_, ty = d_ph_ty_;
    Kokkos::deep_copy(d_ph_oldx_, qx);
    Kokkos::deep_copy(d_ph_oldy_, qy);
    try {
        double elapsed = 0;
        double e0 = physicsEnergy(qx, qy);
        while (elapsed < seconds) {
            double bound = ph_start_bound_;
            if (!prepared || !ph_start_valid_ || elapsed > 0) {
                ph_start_valid_ = false;
                bound = physicsEvaluate(qx, qy, rx, ry, cs, background, depth_coefficient);
            }
            double dt = std::min(seconds - elapsed, bound);
            double e1 = 0;
            bool accepted = false;
            for (int retry = 0; retry < 40; ++retry) {
                Kokkos::parallel_for(
                    "ph_predict", Kokkos::RangePolicy<ExecSpace>(0, nt), KOKKOS_LAMBDA(int j) {
                        tx(j) = qx(j) + dt * rx(j);
                        ty(j) = qy(j) + dt * ry(j);
                    });
                const double stage_bound =
                    physicsEvaluate(tx, ty, sx, sy, cs, background, depth_coefficient);
                if (dt <= stage_bound) {
                    Kokkos::parallel_for(
                        "ph_correct", Kokkos::RangePolicy<ExecSpace>(0, nt), KOKKOS_LAMBDA(int j) {
                            tx(j) = .5 * (qx(j) + tx(j) + dt * sx(j));
                            ty(j) = .5 * (qy(j) + ty(j) + dt * sy(j));
                        });
                    e1 = physicsEnergy(tx, ty);
                    if (std::isfinite(e1) && e1 <= e0 + 1e-13 * std::max(e0, 1e-30)) {
                        accepted = true;
                        break;
                    }
                }
                dt *= .5;
                ++ph_retries_;
            }
            if (!accepted || elapsed + dt == elapsed)
                throw std::runtime_error("Smagorinsky mixing cannot find an admissible timestep.");
            Kokkos::deep_copy(qx, tx);
            Kokkos::deep_copy(qy, ty);
            e0 = e1;
            elapsed = dt == seconds - elapsed ? seconds : elapsed + dt;
            ++ph_substeps_;
        }
    } catch (...) {
        Kokkos::deep_copy(qx, d_ph_oldx_);
        Kokkos::deep_copy(qy, d_ph_oldy_);
        throw;
    }
}

void ExplicitKokkosSurfaceSolver::applyMomentumPhysics(double seconds, bool prepared) {
    wall_drag_energy_ += physicsWallDrag(.5 * seconds);
    const double f = opts_->coriolisParameter();
    physicsRotate(.5 * seconds * f);
    if (opts_->turbulence == Turbulence2D::SMAGORINSKY)
        physicsAdvance(opts_->smagorinsky_cs, seconds, opts_->eddy_viscosity_background, 0.0,
                       prepared);
    else if (opts_->turbulence == Turbulence2D::MIXING_LENGTH)
        physicsAdvance(0.0, seconds, opts_->eddy_viscosity_background,
                       opts_->mixing_length_coefficient, prepared);
    physicsRotate(.5 * seconds * f);
    wall_drag_energy_ += physicsWallDrag(.5 * seconds);
}

double ExplicitKokkosSurfaceSolver::runMomentumStep(double limit) {
    if (state_->transport.active() || state_->heat.enabled || state_->snow.active() ||
        (state_->node_coupling && !state_->node_coupling->empty()) ||
        state_->runtime_sources.active() || !state_->runtime_forcings.rows.empty())
        throw std::runtime_error(
            "Optional momentum physics has an unqualified coupled source owner.");
    const int nt = mesh_->n_triangles();
    double dt = limit;
    const double f = std::abs(opts_->coriolisParameter());
    if (f > 0)
        dt = std::min(dt, .25 / f);
    if (opts_->turbulence == Turbulence2D::SMAGORINSKY &&
        (opts_->smagorinsky_cs > 0 || opts_->eddy_viscosity_background > 0)) {
        ph_start_bound_ = physicsEvaluate(d_qcx_, d_qcy_, d_ph_rx_, d_ph_ry_, opts_->smagorinsky_cs,
                                          opts_->eddy_viscosity_background, 0.0);
        ph_start_valid_ = true;
        dt = std::min(dt, ph_start_bound_);
    } else if (opts_->turbulence == Turbulence2D::MIXING_LENGTH &&
               (opts_->mixing_length_coefficient > 0 || opts_->eddy_viscosity_background > 0)) {
        ph_start_bound_ =
            physicsEvaluate(d_qcx_, d_qcy_, d_ph_rx_, d_ph_ry_, 0.0,
                            opts_->eddy_viscosity_background, opts_->mixing_length_coefficient);
        ph_start_valid_ = true;
        dt = std::min(dt, ph_start_bound_);
    }
    // Drag and rotation move the momentum before the first half mixes it.
    const bool prepared = f == 0 && n_wall_drag_ == 0;
    // Only momentum changes during a trial. Tighten the hydrodynamic CFL after
    // the first split half.
    Kokkos::deep_copy(d_ph_x0_, d_qcx_);
    Kokkos::deep_copy(d_ph_y0_, d_qcy_);
    const double wall_energy0 = wall_drag_energy_;
    auto depth = d_depth_, lpos = d_lpos_, qcx = d_qcx_, qcy = d_qcy_;
    const double alpha = opts_->cfl_number, dry = opts_->dry_depth;
    for (int trial = 0;; ++trial) {
        Kokkos::deep_copy(d_qcx_, d_ph_x0_);
        Kokkos::deep_copy(d_qcy_, d_ph_y0_);
        wall_drag_energy_ = wall_energy0;
        applyMomentumPhysics(.5 * dt, prepared);
        double stable = 1.0e300;
        Kokkos::parallel_reduce(
            "ph_wave_cfl", Kokkos::RangePolicy<ExecSpace>(0, nt),
            KOKKOS_LAMBDA(int i, double& mn) {
                if (depth(i) > dry) {
                    const double s =
                        inertial::cellCflDt(alpha, lpos(i), depth(i),
                                            ::openswmm::pmath::hypot(qcx(i), qcy(i)) / depth(i));
                    if (s < mn)
                        mn = s;
                }
            },
            Kokkos::Min<double>(stable));
        stable = std::min(opts_->max_timestep, stable);
        if (dt <= stable)
            break;
        if (trial == 39) {
            Kokkos::deep_copy(d_qcx_, d_ph_x0_);
            Kokkos::deep_copy(d_qcy_, d_ph_y0_);
            wall_drag_energy_ = wall_energy0;
            throw std::runtime_error("Optional momentum physics cannot satisfy the wave CFL.");
        }
        // Step to the limit the mixed state allows; halve only if that misses again (== serial).
        dt = std::min(trial == 0 ? dt : .5 * dt, (1 - MomentumPhysics2D::wave_headroom) * stable);
    }
    if (rk2_)
        runRk2Step(dt);
    else
        runMacroCycle(dt, 1);
    applyMomentumPhysics(.5 * dt);
    return dt;
}

// ===========================================================================
// advance
// ===========================================================================

void ExplicitKokkosSurfaceSolver::pushForcings() {
    // Each forcing array crosses only when the host changed it (devRefreshIfChanged).
    if (state_->snow.active()) {
        const int nt = static_cast<int>(state_->rainfall.size());
        rain_snow_host_.resize(nt);
        evap_snow_host_.resize(nt);
        for (int i = 0; i < nt; ++i) {
            rain_snow_host_[i] = state_->liquidRainfall(i);
            evap_snow_host_[i] = state_->exposedEvaporation(i);
        }
        devRefreshIfChanged(d_rain_, rain_snow_host_, rain_shadow_);
        devRefreshIfChanged(d_evap_, evap_snow_host_, evap_shadow_);
    } else {
        refreshForcing(d_rain_, state_->rainfall, rain_shadow_, state_->rain_epoch,
                       rain_epoch_seen_, poison_stale_, "rainfall");
        refreshForcing(d_evap_, state_->evap_rate, evap_shadow_, state_->evap_epoch,
                       evap_epoch_seen_, poison_stale_, "evaporation");
    }
    refreshForcing(d_coup_, state_->coupling_flux, coup_shadow_, state_->coupling_epoch,
                   coup_epoch_seen_, poison_stale_, "coupling");
    // Held INFIL_STEP rate (plan §5.5, D-I1) — republished host-side by
    // Infil2D::updateRates, so it uploads with the other held forcings, unless the device
    // refreshes it itself (refreshInfiltration).
    if (!infil_on_device_)
        refreshForcing(d_infil_, state_->infil_rate, infil_shadow_, state_->infil_epoch,
                       infil_epoch_seen_, poison_stale_, "infiltration");
}

// ===========================================================================
// Window packets (plan S7)
// ===========================================================================
//
// The per-window arrays used to cross one at a time: the four boundary values and, under
// FULL_SWE, the boundary conveyance up; the four node arrays up; the exchange and the five
// boundary receipts down; and the registered reader cells' volume, head and depth whenever a
// reader asked (plan S4). On a device backend every one is a transfer with its own launch latency,
// about twenty per window. They now travel as two packets with the request and result layout of
// the Metal window protocol (FaceProtocol.hpp): the per-window arrays in table order, `count`
// doubles each, in one pinned host buffer and one device buffer each way. An unpack kernel
// scatters the request into the views the step kernels read and zeroes the window accumulators;
// a pack kernel gathers the result and zeroes the receipts it consumed. The nt-sized forcings keep
// their epoch-gated uploads (plan S1: an unchanged array crosses nothing, which a fixed packet
// could not offer) and the pinned-cell volume edits keep their list (syncPinnedVolumes: the router
// needs the device current before the next window), so what crosses per window is the two
// packets, the forcings that changed and the ledger fold.

void ExplicitKokkosSurfaceSolver::sizeWindowPackets() {
    const int nbc = static_cast<int>(bc_cell_host_.size());
    const int nn = static_cast<int>(d_node_head_.extent(0));
    const int np = static_cast<int>(exch_host_.size());
    const int nl = static_cast<int>(host_cells_.size());
    const auto size = [](PinnedView& h, DView& d, const char* name, int n) {
        if (static_cast<int>(d.extent(0)) == n)
            return;
        h = PinnedView(Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string(name) + "_host"),
                       static_cast<std::size_t>(n));
        d = DView(Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string(name)),
                  static_cast<std::size_t>(n));
    };
    size(req_host_, d_req_, "window_request", nbc * (swe_ ? 5 : 4) + 5 * nn);
    size(res_host_, d_res_, "window_result", np + 6 * nbc + 3 * nl + (np > 0 ? 2 * nn : 0));
}

void ExplicitKokkosSurfaceSolver::pushWindowRequest(bool new_window) {
    const int nbc = static_cast<int>(bc_cell_host_.size());
    const int nn = static_cast<int>(d_node_head_.extent(0));
    const int np = static_cast<int>(exch_host_.size());
    const int n = std::max({nbc, nn, np});
    if (n == 0)
        return; // no boundary, no nodes, no points: nothing crosses or accumulates per window
    const int node_off = nbc * (swe_ ? 5 : 4);
    // Boundary values were resolved host-side for this batch (perimeter-sized, every advance).
    // Boundary slots are not interior faces: under FULL_SWE their conveyance is read with them.
    const bool with_bc = nbc > 0 && state_->boundary != nullptr;
    if (with_bc) {
        const auto& b = *state_->boundary;
        for (int k = 0; k < nbc; ++k) {
            const int idx = bc_slot_host_[static_cast<std::size_t>(k)];
            req_host_(k) = static_cast<double>(static_cast<int>(b.edge_bc_type[idx]));
            req_host_(nbc + k) = b.edge_bed_slope[idx];
            req_host_(2 * nbc + k) = b.edge_bc_head[idx];
            req_host_(3 * nbc + k) = b.edge_bc_flow[idx];
            if (swe_)
                req_host_(4 * nbc + k) = mesh_->edge_conveyance[static_cast<std::size_t>(idx)];
        }
    }
    // The frozen live-junction node state for the window: head, depth, the spillable volume (or
    // the node volume), when the router publishes one the pond area, and with sealed lids the
    // lid flags.
    const bool with_nodes = nn > 0 && state_->nodes_1d != nullptr;
    const bool with_lids = with_nodes && state_->node_lid_sealed &&
                           state_->node_lid_sealed->size() == static_cast<std::size_t>(nn);
    bool with_pond = false;
    if (with_nodes) {
        const auto& nodes = *state_->nodes_1d;
        const std::vector<double>& volume =
            state_->node_spill_volume ? *state_->node_spill_volume : nodes.volume;
        with_pond = state_->node_pond_area_m2 &&
                    state_->node_pond_area_m2->size() == static_cast<std::size_t>(nn);
        for (int k = 0; k < nn; ++k) {
            const auto uk = static_cast<std::size_t>(k);
            req_host_(node_off + k) = nodes.head[uk];
            req_host_(node_off + nn + k) = nodes.depth[uk];
            req_host_(node_off + 2 * nn + k) = volume[uk];
            if (with_pond)
                req_host_(node_off + 3 * nn + k) = (*state_->node_pond_area_m2)[uk];
            if (with_lids)
                req_host_(node_off + 4 * nn + k) = (*state_->node_lid_sealed)[uk] ? 1.0 : 0.0;
        }
    }
    if (with_bc || with_nodes)
        packetToDevice(d_req_, req_host_);
    auto req = d_req_;
    auto bc_type = d_bc_type_;
    auto bc_slope = d_bc_slope_, bc_head = d_bc_head_, bc_flow = d_bc_flow_, bc_conv = d_bc_conv_;
    auto node_head = d_node_head_, node_depth = d_node_depth_, node_volume = d_node_volume_;
    auto node_pond = d_node_pond_area_, node_sealed = d_node_sealed_;
    auto bc_accum = d_bc_accum_, exch = d_exch_, node_drawn = d_node_drawn_;
    auto spill_asked = d_node_spill_asked_, spill_withheld = d_node_spill_withheld_;
    const bool swe = swe_, zero = new_window;
    Kokkos::parallel_for(
        "window_unpack", Kokkos::RangePolicy<ExecSpace>(0, n), KOKKOS_LAMBDA(int k) {
            if (k < nbc) {
                if (with_bc) {
                    bc_type(k) = static_cast<int>(req(k));
                    bc_slope(k) = req(nbc + k);
                    bc_head(k) = req(2 * nbc + k);
                    bc_flow(k) = req(3 * nbc + k);
                    if (swe)
                        bc_conv(k) = req(4 * nbc + k);
                }
                if (zero)
                    bc_accum(k) = 0.0;
            }
            if (k < nn) {
                if (with_nodes) {
                    node_head(k) = req(node_off + k);
                    node_depth(k) = req(node_off + nn + k);
                    node_volume(k) = req(node_off + 2 * nn + k);
                    if (with_pond)
                        node_pond(k) = req(node_off + 3 * nn + k);
                    if (with_lids)
                        node_sealed(k) = req(node_off + 4 * nn + k);
                }
                if (zero) {
                    node_drawn(k) = 0.0;
                    spill_asked(k) = 0.0;
                    spill_withheld(k) = 0.0;
                }
            }
            if (k < np && zero)
                exch(k) = 0.0;
        });
}

void ExplicitKokkosSurfaceSolver::pullWindowResult() {
    if (host_cells_dirty_) // a registration or a pin since the last publication
        rebuildHostCells();
    const int nbc = static_cast<int>(bc_cell_host_.size());
    const int np = static_cast<int>(exch_host_.size());
    const int nl = static_cast<int>(host_cells_.size());
    const int nn = np > 0 ? static_cast<int>(d_node_spill_asked_.extent(0)) : 0;
    const int n = std::max({nbc, np, nl, nn});
    if (n == 0)
        return;
    const int o_in = np, o_out = np + nbc, o_req = np + 2 * nbc, o_flow = np + 3 * nbc;
    const int o_dt = np + 4 * nbc, o_flux = np + 5 * nbc, o_vol = np + 6 * nbc;
    const int o_head = o_vol + nl, o_depth = o_vol + 2 * nl;
    const int o_asked = o_vol + 3 * nl, o_withheld = o_asked + nn;
    auto res = d_res_;
    auto exch = d_exch_;
    auto spill_asked = d_node_spill_asked_, spill_withheld = d_node_spill_withheld_;
    auto bc_in = d_bc_in_, bc_out = d_bc_out_, bc_requested = d_bc_requested_;
    auto bc_last_flow = d_bc_last_flow_, bc_last_dt = d_bc_last_dt_;
    auto bc_accum = d_bc_accum_; // the boundary slots of the edge flux, before it is formed
    const double span = exch_span_;
    auto vol = d_volume_, head = d_head_, depth = d_depth_;
    auto cells = d_host_cells_;
    Kokkos::parallel_for(
        "window_pack", Kokkos::RangePolicy<ExecSpace>(0, n), KOKKOS_LAMBDA(int k) {
            if (k < np)
                res(k) = exch(k);
            if (k < nbc) {
                // Gross receipts since the last publication: taken, then zeroed for the next.
                res(o_in + k) = bc_in(k);
                bc_in(k) = 0.0;
                res(o_out + k) = bc_out(k);
                bc_out(k) = 0.0;
                res(o_req + k) = bc_requested(k);
                bc_requested(k) = 0.0;
                res(o_flow + k) = bc_last_flow(k);
                res(o_dt + k) = bc_last_dt(k);
                res(o_flux + k) = span > 0.0 ? bc_accum(k) / span : 0.0;
            }
            if (k < nl) {
                const int c = cells(k);
                res(o_vol + k) = vol(c);
                res(o_head + k) = head(c);
                res(o_depth + k) = depth(c);
            }
            if (k < nn) {
                res(o_asked + k) = spill_asked(k);
                res(o_withheld + k) = spill_withheld(k);
            }
        });
    packetToHost(res_host_, d_res_);
    for (int k = 0; k < np; ++k)
        exch_host_[static_cast<std::size_t>(k)] = res_host_(k);
    for (int k = 0; k < nn; ++k) {
        spill_asked_host_[static_cast<std::size_t>(k)] = res_host_(o_asked + k);
        spill_withheld_host_[static_cast<std::size_t>(k)] = res_host_(o_withheld + k);
    }
    // Publish plain arrays across the plugin boundary; the engine owns and updates the receipt
    // map. Keep totals additive until the router consumes them, just like the applied cell
    // sources.
    for (int k = 0; k < nbc; ++k) {
        const auto uk = static_cast<std::size_t>(k);
        state_->boundary_in_applied[uk] += res_host_(o_in + k);
        state_->boundary_out_applied[uk] += res_host_(o_out + k);
        state_->boundary_requested[uk] += res_host_(o_req + k);
        state_->boundary_last_flow[uk] = res_host_(o_flow + k);
        state_->boundary_last_dt[uk] = res_host_(o_dt + k);
        state_->edge_flux[static_cast<std::size_t>(bc_slot_host_[uk])] = res_host_(o_flux + k);
    }
    // The registered reader cells (plan S4), current at publication: a reader's ensureHostCells
    // then finds them valid and crosses nothing.
    for (int k = 0; k < nl; ++k) {
        const auto c = static_cast<std::size_t>(host_cells_[static_cast<std::size_t>(k)]);
        state_->volume[c] = res_host_(o_vol + k);
        state_->head[c] = res_host_(o_head + k);
        state_->depth[c] = res_host_(o_depth + k);
    }
    host_list_valid_ |= kHostVolume | kHostHead | kHostDepth | kHostEdgeFlux;
}

void ExplicitKokkosSurfaceSolver::materializeEdgeFlux() {
    // The published edge flux is a function of the state the window left behind (head, discharge,
    // activity, conveyance, the boundary accumulators), so it is formed when a reader asks and
    // not at every publication. Whatever rewrites that state between windows calls this first.
    if (!edge_flux_pending_)
        return;
    edge_flux_pending_ = false;
    const int ne = edges_.ne;
    zeroFill(d_edge_flux_);
    {
        auto ef = d_edge_flux_;
        auto cLv = d_cL_, cRv = d_cR_, slotL = d_slotL_, slotR = d_slotR_;
        auto head = d_head_, zface = d_zface_, qv = d_q_, xi = d_xi_, conv = d_conveyance_;
        auto ze_lo = d_ze_lo_, ze_hi = d_ze_hi_;
        auto active = d_active_;
        const bool vfr_face = (opts_->face_reconstruction == FaceDepth2D::VFR_FACE);
        const double dry = opts_->dry_depth;
        const double fr_max = opts_->froude_max;
        // DIFFUSIVE_WAVE and FULL_SWE publish their last face mass flux, already
        // limited and scaled by the conveyance (== serial).
        const bool diffusive = diffusive_ || swe_;
        Kokkos::parallel_for(
            "publish_flux", Kokkos::RangePolicy<ExecSpace>(0, ne), KOKKOS_LAMBDA(int e) {
                // Like the serial marcher, publish only faces with both cells
                // active. An inactive face keeps the +0.0 fill; writing -F there
                // would publish -0.0 into its left slot.
                if (!active(cLv(e)) || !active(cRv(e)))
                    return;
                const double hf =
                    vfr_face
                        ? inertial::faceFlowDepthVfr(head(cLv(e)), head(cRv(e)), ze_lo(e), ze_hi(e))
                        : inertial::faceFlowDepth(head(cLv(e)), head(cRv(e)), zface(e));
                double qp = 0.0;
                if (hf > dry)
                    qp = inertial::froudeCap(qv(e), hf, fr_max);
                const double F = diffusive ? qv(e) * xi(e) : qp * xi(e) * conv(e);
                ef(slotL(e)) = -F;
                ef(slotR(e)) = +F;
            });
    }
    const double span = exch_span_;
    const int nbc = static_cast<int>(bc_cell_host_.size());
    if (span > 0.0 && nbc > 0) {
        auto ef = d_edge_flux_;
        auto bc_slot = d_bc_slot_;
        auto bc_accum = d_bc_accum_;
        Kokkos::parallel_for(
            "publish_bc", Kokkos::RangePolicy<ExecSpace>(0, nbc),
            KOKKOS_LAMBDA(int k) { ef(bc_slot(k)) = bc_accum(k) / span; });
    }
    Kokkos::fence();
}

void ExplicitKokkosSurfaceSolver::publishAndCopyBack(double t_current, double t_target) {
    const double span = t_target - t_current;
    edge_flux_pending_ = true;

    // Plan S4: volume, head, depth, edge_flux and the momentum stay on the device; the readers
    // pull them (ensureHost, ensureHostCells) at their own cadence.
    markHostStale();
    exch_span_ = span; // == ExplicitInertialSolver::exch_tau_ at publication
    // The exchange, the boundary receipts and the registered reader cells come back in the
    // result packet (plan S7), which also zeroes the receipts it consumed.
    pullWindowResult();

    // The applied infiltration, coupling and evaporation stay on the device (plan S3): the
    // router's mass-balance read folds them there (foldLedgers), and a direct reader drains
    // them into the state arrays with ensureHost(kLedgerApplied).
    publishSpecies();
}

void ExplicitKokkosSurfaceSolver::buildReactionProgram(const ReactionData& rx) {
    namespace rxk = openswmm::transport::rxk;
    rx_checked_ = true;
    rx_device_ = false;
    const int n = rx.n_species();
    const char* reason = nullptr;
    if (!rx.compiled || n <= 0 || n != state_->transport.n_msx ||
        rx.pipe_form.size() != std::size_t(n) || rx.pipe_expr.size() != std::size_t(n))
        reason = "the reaction system does not match the surface rows";
    else if (rx.solver != ReactionSolverKind::EUL && rx.solver != ReactionSolverKind::RK5)
        reason = "SOLVER is not EUL or RK5";
    else if (n > rxk::kDeviceMaxSpecies || rx.term_expr.size() > std::size_t(rxk::kDeviceMaxTerms))
        reason = "the system has more species or terms than the device kernel holds";
    for (int s = 0; s < n && !reason; ++s)
        if (rx.pipe_form[s] == ReactionExprForm::EQUIL)
            reason = "a species is declared EQUIL";
    if (reason) {
        std::fprintf(stderr,
                     "[openswmm 2D] surface reactions: device transport with host reactions "
                     "(%s).\n",
                     reason);
        return;
    }
    // The terms an active expression reaches, directly or through another
    // term (== ReactionIntegrator::step).
    std::vector<unsigned char> needed(rx.term_expr.size(), 0);
    std::vector<int> rate, formula;
    for (int s = 0; s < n; ++s) {
        if (rx.pipe_form[s] != ReactionExprForm::NONE)
            rxk::markTerms(rx.token_pool.data(), rx.pipe_expr[s], needed.data());
        if (rx.pipe_form[s] == ReactionExprForm::RATE)
            rate.push_back(s);
        else if (rx.pipe_form[s] == ReactionExprForm::FORMULA)
            formula.push_back(s);
    }
    for (int term = int(rx.term_expr.size()) - 1; term >= 0; --term)
        if (needed[term])
            rxk::markTerms(rx.token_pool.data(), rx.term_expr[term], needed.data());
    auto upload = [](auto& view, const char* name, const auto& values) {
        using View = std::decay_t<decltype(view)>;
        view =
            View(Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string(name)), values.size());
        Kokkos::View<const typename View::value_type*, Kokkos::HostSpace,
                     Kokkos::MemoryTraits<Kokkos::Unmanaged>>
            host(values.data(), values.size());
        Kokkos::deep_copy(view, host);
    };
    upload(d_rx_pool_, "rx_pool", rx.token_pool);
    upload(d_rx_term_, "rx_term_expr", rx.term_expr);
    upload(d_rx_expr_, "rx_species_expr", rx.pipe_expr);
    upload(d_rx_needed_, "rx_term_needed", needed);
    d_rx_rate_ = devCopy("rx_rate_idx", rate);
    d_rx_formula_ = devCopy("rx_formula_idx", formula);
    d_rx_atol_ = devCopy("rx_species_atol", rx.species_atol);
    d_rx_rtol_ = devCopy("rx_species_rtol", rx.species_rtol);
    d_rx_coef_ = devCopy("rx_coefficients", rx.coef_value);
    rx_device_ = true;
    std::fprintf(stderr,
                 "[openswmm 2D] surface reactions: device transport with device reactions "
                 "(%d species, %zu terms, %s).\n",
                 n, rx.term_expr.size(), rx.solver == ReactionSolverKind::EUL ? "EUL" : "RK5");
}

void ExplicitKokkosSurfaceSolver::runReactionStage() {
    namespace rxk = openswmm::transport::rxk;
    if (!species_)
        return;
    auto& tr = state_->transport;
    auto& stage = tr.stage;
    if (!stage.requested)
        return;
    const int nt = mesh_->n_triangles();
    const int np = tr.n_pollut, nm = tr.n_msx;
    if (np > rxk::kDeviceMaxPollutants || stage.decay_factor.size() != std::size_t(np) ||
        stage.decays.size() != std::size_t(np) || np + nm > ns_)
        return; // the host runs the stage
    const ReactionData* rx = stage.reactions;
    bool react = false;
    if (nm > 0 && rx) {
        if (!rx_checked_)
            buildReactionProgram(*rx);
        if (!rx_device_)
            return; // device transport, host reactions
        react = true;
    }
    bool any_decay = false;
    for (unsigned char d : stage.decays)
        any_decay = any_decay || d != 0;
    // The host stage converts wet cells to concentrations and back whenever
    // a pollutant decays or reaction rows exist; that round trip is part of
    // the result, so it is repeated here.
    const bool round_trip = any_decay || nm != 0;

    // Per pollutant: the factor, the loss fraction and whether it decays.
    std::vector<double> decay(3 * std::size_t(np), 0.0);
    for (int p = 0; p < np; ++p) {
        decay[3 * p] = stage.decay_factor[p];
        decay[3 * p + 1] = 1.0 - stage.decay_factor[p];
        decay[3 * p + 2] = stage.decays[p] ? 1.0 : 0.0;
    }
    if (d_rx_decay_.extent(0) != decay.size()) {
        d_rx_decay_ = DView("rx_decay", decay.size());
        rx_decay_shadow_.clear();
    }
    // Plan R1.1a: the factors change with the window length and the decay constants only, so on a
    // fixed-step run the S1 shadow compare skips this upload after the first window.
    devRefreshIfChanged(d_rx_decay_, decay, rx_decay_shadow_);
    if (round_trip && d_rx_removed_.extent(0) != std::size_t(np) * nt)
        d_rx_removed_ = DView("rx_removed", std::size_t(np) * nt);
    if (round_trip && d_rx_status_.extent(0) != std::size_t(nt))
        d_rx_status_ = IView("rx_status", nt);

    rxk::Program program;
    double default_temp = 0.0;
    if (react) {
        program.pool = d_rx_pool_.data();
        program.term_expr = d_rx_term_.data();
        program.needed = d_rx_needed_.data();
        program.expr = d_rx_expr_.data();
        program.rate_idx = d_rx_rate_.data();
        program.formula_idx = d_rx_formula_.data();
        program.species_atol = d_rx_atol_.data();
        program.species_rtol = d_rx_rtol_.data();
        program.n_terms = static_cast<int>(d_rx_term_.extent(0));
        program.n_species = nm;
        program.n_rate = static_cast<int>(d_rx_rate_.extent(0));
        program.n_formula = static_cast<int>(d_rx_formula_.extent(0));
        program.solver =
            rx->solver == ReactionSolverKind::EUL ? rxk::kSolverEuler : rxk::kSolverRk5;
        program.full_coupling = rx->coupling == ReactionCoupling::FULL;
        program.atol = rx->atol;
        program.rtol = rx->rtol;
        program.factor = rxk::rateUnitFactor(static_cast<int>(rx->rate_units));
        default_temp = rx->default_temp_c;
    }
    auto mass = d_cmass_, vol = d_volume_, area = d_tri_area_;
    auto decay_v = d_rx_decay_, removed = d_rx_removed_, coefs = d_rx_coef_;
    auto status = d_rx_status_;
    const int age_row = tr.age_row, temp_row = tr.temp_row;
    const double dt = stage.dt, scale = stage.volume_to_1d, dry_h = stage.dry_depth;
    Kokkos::parallel_for(
        "reactionStage", Kokkos::RangePolicy<ExecSpace>(0, nt), KOKKOS_LAMBDA(int i) {
            const double v = vol(i);
            // d(age)/dt = 1: the age row is an age-volume.
            if (age_row >= 0)
                mass(age_row * nt + i) += dt * v;
            if (!round_trip)
                return;
            for (int p = 0; p < np; ++p)
                removed(p * nt + i) = 0.0;
            status(i) = 0;
            if (!(v > dry_h * area(i)))
                return;                 // dry: untouched
            const double a = v * scale; // 1D volume units
            double phi[rxk::kDeviceMaxPollutants + rxk::kDeviceMaxSpecies];
            for (int s = 0; s < np + nm; ++s)
                phi[s] = mass(s * nt + i) / v;
            // Exact exponential decay; the removed mass is booked per cell.
            for (int p = 0; p < np; ++p) {
                if (decay_v(3 * p + 2) == 0.0)
                    continue;
                if (phi[p] > 0.0)
                    removed(p * nt + i) = a * phi[p] * decay_v(3 * p + 1);
                phi[p] *= decay_v(3 * p);
                if (phi[p] < 0.0)
                    phi[p] = 0.0;
            }
            if (react) {
                double species[rxk::kDeviceMaxSpecies], hydvar[static_cast<int>(RxHydVar::COUNT_)];
                double terms[rxk::kDeviceMaxTerms];
                double y[rxk::kDeviceMaxSpecies], ytmp[rxk::kDeviceMaxSpecies];
                double rates[rxk::kDeviceMaxSpecies], err[rxk::kDeviceMaxSpecies];
                double k1[rxk::kDeviceMaxSpecies], k2[rxk::kDeviceMaxSpecies];
                double k3[rxk::kDeviceMaxSpecies], k4[rxk::kDeviceMaxSpecies];
                double k5[rxk::kDeviceMaxSpecies], k6[rxk::kDeviceMaxSpecies];
                for (int m = 0; m < nm; ++m)
                    species[m] = phi[np + m];
                for (int h = 0; h < static_cast<int>(RxHydVar::COUNT_); ++h)
                    hydvar[h] = 0.0;
                hydvar[static_cast<int>(RxHydVar::DT)] = dt;
                // The cell's own temperature row when the mesh carries one.
                hydvar[static_cast<int>(RxHydVar::TEMP)] =
                    temp_row >= 0 ? mass(temp_row * nt + i) / v : default_temp;
                rxk::Work work;
                work.terms = terms;
                work.y = y;
                work.ytmp = ytmp;
                work.rates = rates;
                work.err = err;
                work.k1 = k1;
                work.k2 = k2;
                work.k3 = k3;
                work.k4 = k4;
                work.k5 = k5;
                work.k6 = k6;
                const rxk::Result done =
                    rxk::explicitStep(program, dt, species, hydvar, phi, coefs.data(), work);
                if (done.status == rxk::kOk) {
                    // A negative RATE species is floored where it is produced.
                    bool clamped = false;
                    for (int k = 0; k < program.n_rate; ++k) {
                        const int m = program.rate_idx[k];
                        if (species[m] < 0.0) {
                            species[m] = 0.0;
                            clamped = true;
                        }
                    }
                    if (clamped)
                        status(i) = -1;
                    for (int m = 0; m < nm; ++m)
                        phi[np + m] = species[m];
                } else {
                    status(i) = done.status; // the cell keeps its state
                }
            }
            for (int s = 0; s < np + nm; ++s)
                mass(s * nt + i) = phi[s] * v;
        });
    stage.removed.assign(std::size_t(np), 0.0);
    stage.failed_cells = stage.clamped_cells = 0;
    stage.first_failed_cell = -1;
    stage.first_failed_status = 0;
    if (round_trip && any_decay) {
        species_host_.resize(d_rx_removed_.extent(0));
        hostRefresh(species_host_, d_rx_removed_);
        for (int p = 0; p < np; ++p) {
            double sum = 0.0;
            const double* cells = species_host_.data() + std::size_t(p) * nt;
            for (int i = 0; i < nt; ++i)
                sum += cells[i];
            stage.removed[p] = sum;
        }
    }
    if (react) {
        long failed = 0, clamped = 0;
        int first = nt;
        Kokkos::parallel_reduce(
            "reactionStage_failed", Kokkos::RangePolicy<ExecSpace>(0, nt),
            KOKKOS_LAMBDA(int i, long& n) { n += status(i) > 0 ? 1 : 0; }, failed);
        Kokkos::parallel_reduce(
            "reactionStage_clamped", Kokkos::RangePolicy<ExecSpace>(0, nt),
            KOKKOS_LAMBDA(int i, long& n) { n += status(i) < 0 ? 1 : 0; }, clamped);
        stage.failed_cells = failed;
        stage.clamped_cells = clamped;
        if (failed > 0) {
            Kokkos::parallel_reduce(
                "reactionStage_first", Kokkos::RangePolicy<ExecSpace>(0, nt),
                KOKKOS_LAMBDA(int i, int& lowest) {
                    if (status(i) > 0 && i < lowest)
                        lowest = i;
                },
                Kokkos::Min<int>(first));
            auto one = Kokkos::create_mirror_view_and_copy(
                Kokkos::HostSpace(), Kokkos::subview(status, std::make_pair(first, first + 1)));
            stage.first_failed_cell = first;
            stage.first_failed_status = one(0);
        }
    }
    stage.done = true;
}

void ExplicitKokkosSurfaceSolver::pushSpecies() {
    if (!species_)
        return;
    auto& tr = state_->transport;
    if (state_->heat.enabled || state_->live_passive_exchange)
        throw std::runtime_error("Kokkos marcher: surface heat exchange and live passive "
                                 "exchange require the CPU marcher.");
    const std::size_t ns = static_cast<std::size_t>(ns_);
    const std::size_t nt = static_cast<std::size_t>(mesh_->n_triangles());
    // Plan R1.1: the masses live on the device. The host's copy goes up only after a host writer
    // announced a whole-array write (ledgersChangedOnHost(kHostMass)); the pinned-cell edits
    // travelled in the pinned pack as they were made.
    if (mass_host_dirty_) {
        devRefresh(d_cmass_, tr.cell_mass);
        mass_host_dirty_ = false;
    }
    species_host_.assign(ns, 0.0);
    for (std::size_t r = 0; r < ns && r < tr.rain_conc.size(); ++r)
        species_host_[r] = tr.rain_conc[r];
    devRefresh(d_rain_conc_, species_host_);
    has_csrc_ = tr.coupling_src.size() == ns * nt;
    if (has_csrc_) {
        if (d_csrc_.extent(0) != ns * nt)
            d_csrc_ =
                DView(Kokkos::view_alloc(Kokkos::WithoutInitializing, "coupling_src"), ns * nt);
        devRefresh(d_csrc_, tr.coupling_src);
    }
    has_runoff_ = tr.cell_runoff_vol.size() == nt;
    if (has_runoff_) {
        if (d_runoff_.extent(0) != nt) {
            d_runoff_ =
                DView(Kokkos::view_alloc(Kokkos::WithoutInitializing, "cell_runoff_vol"), nt);
            runoff_host_dirty_ = true;
        }
        if (runoff_host_dirty_) {
            devRefresh(d_runoff_, tr.cell_runoff_vol);
            runoff_host_dirty_ = false;
        }
    }
    if (tr.bc_conc.size() == d_bc_conc_.extent(0))
        devRefresh(d_bc_conc_, tr.bc_conc);
    else
        Kokkos::deep_copy(d_bc_conc_, 0.0);
    has_node_conc_ = state_->node_row_conc && d_node_conc_.extent(0) > 0 &&
                     state_->node_row_conc->size() == d_node_conc_.extent(0);
    if (has_node_conc_)
        devRefresh(d_node_conc_, *state_->node_row_conc);
}

void ExplicitKokkosSurfaceSolver::publishSpecies() {
    if (!species_)
        return;
    auto& tr = state_->transport;
    const std::size_t ns = static_cast<std::size_t>(ns_);
    const std::size_t nt = static_cast<std::size_t>(mesh_->n_triangles());
    // Plan R1.1: the masses and the runoff volumes stay on the device. A host reader asks
    // (ensureHost(kHostMass) whole, ensureHostCells at the registered cells); markHostStale marks
    // the host copies stale at this publication.

    // Plan R1.2: everything this publication brings back crosses in one packet, in the form of
    // the window result packet (plan S7). One kernel sums each ledger row over fixed runs of
    // cells (one kernel thread per run, in cell order, so a total does not depend on the thread
    // count), copies the boundary and point arrays and the limiter binds summed over runs of
    // faces, and zeroes every slot it read. The host then folds in the order it always did.
    const std::size_t rows = static_cast<std::size_t>(kSpeciesLedgers) * ns;
    const std::size_t runs = (nt + kSpeciesLedgerRun - 1) / kSpeciesLedgerRun;
    const std::size_t nbc = bc_slot_host_.size();
    const std::size_t np = exch_host_.size();
    const std::size_t ne = opts_->dispersion > 0.0 ? static_cast<std::size_t>(edges_.ne) : 0;
    const std::size_t bind_runs = (ne + kSpeciesLedgerRun - 1) / kSpeciesLedgerRun;
    const std::size_t n_ledger = rows * runs, n_bc = nbc * ns, n_pt = np * ns;
    const std::size_t o_gain = n_ledger, o_loss = o_gain + n_bc, o_req = o_loss + n_bc;
    const std::size_t o_app = o_req + n_bc, o_exch = o_app + n_bc, o_spill = o_exch + n_pt;
    const std::size_t o_cp = o_spill + np, o_binds = o_cp + n_pt, total = o_binds + bind_runs;
    if (d_species_res_.extent(0) != total) {
        species_res_host_ = PinnedView(
            Kokkos::view_alloc(Kokkos::WithoutInitializing, "species_result_host"), total);
        d_species_res_ =
            DView(Kokkos::view_alloc(Kokkos::WithoutInitializing, "species_result"), total);
    }
    {
        auto res = d_species_res_;
        auto ledger = d_species_ledger_;
        auto bc_gain = d_bc_gain_, bc_loss = d_bc_loss_;
        auto bc_req = d_bc_req_mass_, bc_app = d_bc_app_mass_;
        auto exch_mass = d_exch_mass_, exch_spill = d_exch_spill_, cp_gain = d_cp_gain_;
        auto binds = d_binds_;
        const std::size_t n = std::max({n_ledger, n_bc, n_pt, np, bind_runs});
        Kokkos::parallel_for(
            "species_pack", Kokkos::RangePolicy<ExecSpace>(0, static_cast<int>(n)),
            KOKKOS_LAMBDA(int k) {
                const std::size_t j = static_cast<std::size_t>(k);
                if (j < n_ledger) {
                    const std::size_t row = j / runs;
                    const std::size_t first = (j % runs) * kSpeciesLedgerRun;
                    const std::size_t last =
                        first + kSpeciesLedgerRun < nt ? first + kSpeciesLedgerRun : nt;
                    double sum = 0.0;
                    for (std::size_t i = first; i < last; ++i) {
                        sum += ledger(row * nt + i);
                        ledger(row * nt + i) = 0.0;
                    }
                    res(j) = sum;
                }
                if (j < n_bc) {
                    res(o_gain + j) = bc_gain(j);
                    bc_gain(j) = 0.0;
                    res(o_loss + j) = bc_loss(j);
                    bc_loss(j) = 0.0;
                    // Receipts since the last publication: taken, then zeroed for the next.
                    res(o_req + j) = bc_req(j);
                    bc_req(j) = 0.0;
                    res(o_app + j) = bc_app(j);
                    bc_app(j) = 0.0;
                }
                if (j < n_pt) {
                    // Per-advance exchange totals (== the serial marcher's reset at each advance).
                    res(o_exch + j) = exch_mass(j);
                    exch_mass(j) = 0.0;
                    res(o_cp + j) = cp_gain(j);
                    cp_gain(j) = 0.0;
                }
                if (j < np) {
                    res(o_spill + j) = exch_spill(j);
                    exch_spill(j) = 0.0;
                }
                if (j < bind_runs) {
                    const std::size_t first = j * kSpeciesLedgerRun;
                    const std::size_t last =
                        first + kSpeciesLedgerRun < ne ? first + kSpeciesLedgerRun : ne;
                    double count = 0.0; // an integer count per run: exact in a double
                    for (std::size_t e = first; e < last; ++e) {
                        count += static_cast<double>(binds(e));
                        binds(e) = 0;
                    }
                    res(o_binds + j) = count;
                }
            });
    }
    packetToHost(species_res_host_, d_species_res_);
    const double* host = species_res_host_.data();

    // `into` adds one row's fold to a ledger the model sized.
    auto into = [](std::vector<double>& ledger, std::size_t row, double amount) {
        if (row < ledger.size())
            ledger[row] += amount;
    };
    // A row's total over `count` entries laid out entry-major (entry * ns + row), in entry order.
    auto rowSum = [ns](const double* entries, std::size_t count, std::size_t row) {
        double sum = 0.0;
        for (std::size_t k = 0; k < count; ++k)
            sum += entries[k * ns + row];
        return sum;
    };
    {
        std::vector<double>* cell_ledgers[kSpeciesLedgers] = {
            &tr.gained_rainfall, &tr.gained_coupling, &tr.lost_infiltration, &tr.lost_coupling};
        for (std::size_t k = 0; k < static_cast<std::size_t>(kSpeciesLedgers); ++k)
            for (std::size_t r = 0; r < ns; ++r) {
                double sum = 0.0;
                const double* run_sums = host + (k * ns + r) * runs;
                for (std::size_t i = 0; i < runs; ++i)
                    sum += run_sums[i];
                into(*cell_ledgers[k], r, sum);
            }
    }
    if (nbc > 0) {
        for (std::size_t r = 0; r < ns; ++r)
            into(tr.gained_boundary, r, rowSum(host + o_gain, nbc, r));
        for (std::size_t r = 0; r < ns; ++r)
            into(tr.lost_boundary, r, rowSum(host + o_loss, nbc, r));
        // Receipts stay additive until the router drains them.
        auto receipts = [n_bc](const double* entries, std::vector<double>& pending) {
            for (std::size_t k = 0; k < n_bc && k < pending.size(); ++k)
                pending[k] += entries[k];
        };
        receipts(host + o_req, state_->boundary_requested_mass);
        receipts(host + o_app, state_->boundary_applied_mass);
    }
    if (np > 0) {
        // Drained mass per point this advance: the router hands it to the node.
        for (std::size_t r = 0; r < ns; ++r)
            into(tr.lost_coupling, r, rowSum(host + o_exch, np, r));
        if (tr.exch_mass.size() == n_pt)
            std::copy(host + o_exch, host + o_exch + n_pt, tr.exch_mass.begin());
        if (tr.exch_spill.size() == np)
            std::copy(host + o_spill, host + o_spill + np, tr.exch_spill.begin());
        for (std::size_t r = 0; r < ns; ++r)
            into(tr.gained_coupling, r, rowSum(host + o_cp, np, r));
    }
    if (bind_runs > 0) {
        long count = 0;
        for (std::size_t i = 0; i < bind_runs; ++i)
            count += static_cast<long>(host[o_binds + i]);
        tr.dispersion_limiter_binds += count;
    }
}

double ExplicitKokkosSurfaceSolver::advance(double t_current, double t_target) {
    kperf::Scope performance_scope(perf_counters_);
    throwPendingReaderError();
    if (!initialized_ || t_target <= t_current)
        return t_target;
    kperf::count_advance();
    edge_flux_pending_ = false; // nobody asked for the last window's
    applied_host_stale_ = true;

    double t = t_current;
    if (t_last_sync_ > t_current)
        t_last_sync_ = t_current;
    // Tools regions (perf review Phase A3): group the advance for external
    // profilers (nsys via the nvtx connector, kernel-logger). No-ops when no
    // tool is loaded.
    Kokkos::Profiling::pushRegion("openswmm_2d_advance_push");
    refreshConveyance();
    pushForcings();
    pushWindowRequest();
    pushSpecies();
    last_steps_ = 0;
    int cycles_since_rebuild = cycles_since_rebuild_;
    // LTS_WINDOW_ALIGN: the rebuilds this advance runs align the tiers to its window (== serial).
    align_span_ = t_target - t_current;
    bool ran_full_cycle = false;
#ifdef OPENSWMM_ENABLE_METAL_FACES
    if (!window_dump_dir_.empty()) {
        if (window_dump_count_ == 0) {
            const std::vector<char> init = packWindowInit();
            writeFile(window_dump_dir_ + "/init.req", init.data(), init.size());
        }
        const std::vector<char> req = packWindowRequest(t_current, t_target, true);
        writeFile(dumpName(window_dump_dir_, window_dump_count_, "req"), req.data(), req.size());
        window_dump_v0_ = hostValues(d_volume_);
        window_dump_passes0_ = face_passes_;
        window_dump_dts_.clear();
    }
    if (metal_window_) {
        Kokkos::Profiling::popRegion();
        Kokkos::Profiling::pushRegion("openswmm_2d_advance_metal_window");
        advanceWindow(t_current, t_target);
        if (!window_dump_dir_.empty())
            ++window_dump_count_; // the requests only: this solver ran no window of its own
        Kokkos::Profiling::popRegion();
        Kokkos::Profiling::pushRegion("openswmm_2d_advance_publish");
        runReactionStage();
        publishAndCopyBack(t_current, t_target);
        Kokkos::Profiling::popRegion();
        return t_target;
    }
#endif
    Kokkos::Profiling::popRegion();

    Kokkos::Profiling::pushRegion("openswmm_2d_advance_march");
    while (t < t_target) {
        // Plan S6: the cycle's CFL candidate is reduced into the control packet first, so the one
        // readback below carries it with the range check and the breach flag; a rebuild forms its
        // own dt0 and the candidate it read does not matter.
        launchDtCandidate();
        pollControl();
        if (cycles_since_rebuild >= kRebuildEveryCycles ||
            (front_breach_ && cycles_since_rebuild > 0)) {
            syncAndRebuild(t);
            cycles_since_rebuild = 0;
        }
        if (physics_) {
            const double wave =
                dt0_ < opts_->max_timestep ? (1 - MomentumPhysics2D::wave_headroom) * dt0_ : dt0_;
            const double dt = runMomentumStep(std::min(wave, t_target - t));
            if (!(dt > 0) || t + dt == t)
                throw std::runtime_error("Optional momentum physics cannot advance the clock.");
            t = dt == t_target - t ? t_target : t + dt;
            last_dt_ = dt;
            ++cycles_since_rebuild;
            continue;
        }
        const int nsub_full = 1 << (K_ - 1);
        const double remaining = t_target - t;

        if (n_active_ == 0) {
            t = t_target;
            last_dt_ = remaining;
            cycles_since_rebuild = kRebuildEveryCycles;
            break;
        }

        if (nsub_full * dt0_ <= remaining) {
            if (!ran_full_cycle && rebuild_aligned_ && windowAligned()) {
                // The base tightened past the aligned rebuild's plan: a full cycle fits where
                // the rebuild planned one aligned cycle (== serial).
                kperf::count_align_cliff();
                ++align_cliffs_;
            }
            ran_full_cycle = true;
            if (rk2_)
                runRk2Step(dt0_); // K == 1: one global step
            else
                runMacroCycle(dt0_, nsub_full);
            // Every tier fires its cells at a full cycle's last substep, and both RK2 stages
            // fire every cell: each side booked has been gathered.
            accumulators_pending_ = false;
            t += nsub_full * dt0_;
            last_dt_ = dt0_;
            ++cycles_since_rebuild;
#ifdef OPENSWMM_ENABLE_METAL_FACES
            if (!window_dump_dir_.empty())
                window_dump_dts_.push_back(dt0_);
#endif
            continue;
        }

        // Tail: split the WHOLE remaining span into nt EQUAL global
        // substeps (each in (dt0_/2, dt0_] for nt >= 2 — CFL-safe, never
        // degenerate) and land exactly. Fire all compact segments with the
        // global positivity budget, retaining the frozen tier assignments. Mirrors the
        // CPU marcher's tail (ExplicitInertialSolver::advance).
        if (remaining <= dt0_ * 1.0e-9) {
            // Sub-ulp residue of the macro landing: no physics.
            t = t_target;
            break;
        }
        if (windowAligned() && !ran_full_cycle) {
            // LTS_WINDOW_ALIGN (== serial advanceImpl): the window holds no macro cycle at
            // dt0_, so ONE tiered cycle of 2^j substeps, j the fewest halvings of the window
            // that fit dt0_, takes the place of the global tail steps. Every tier keeps its
            // cadence (tier k steps 2^k·dt0p <= 2^k·dt0_, inside its bound); the rebuild
            // assigned the tiers against this cycle's base and capped them at its own j, so a
            // populated tier above this j, left by a base the refresh has since tightened,
            // lengthens the cycle to its own count rather than firing past the window. A
            // complete cycle consumes every side it booked, so no settle precedes it.
            int j = 0;
            while ((1 << j) * dt0_ < remaining)
                ++j; // j < K_: no full cycle fits
            if (rebuild_aligned_ && j > align_j_) {
                // The base tightened past the rebuild's plan: the fine tiers fire twice as
                // often this window as the tiers were assigned for.
                kperf::count_align_cliff();
                ++align_cliffs_;
            }
            for (int k = j + 1; k < K_; ++k)
                if (tier_off_[k + 1] > tier_off_[k])
                    j = k;
            const int nsub = 1 << j;
            const double dt0p = remaining / nsub;
            runMacroCycle(dt0p, nsub);
            accumulators_pending_ = false; // every side gathered at the last substep (== serial)
            last_dt_ = dt0p;
            ++cycles_since_rebuild;
#ifdef OPENSWMM_ENABLE_METAL_FACES
            if (!window_dump_dir_.empty())
                window_dump_dts_.push_back(dt0p);
#endif
            t = t_target; // exact landing
            break;
        }
        settleAccumulatorsDev();
        const int nt = std::max(1, static_cast<int>(std::ceil(remaining / dt0_)));
        const double dt_tail = remaining / nt;
        for (int step = 0; step < nt; ++step) {
            kperf::count_tail_step();
            if (rk2_) {
                runRk2Step(dt_tail);
                continue;
            }
            fireFaces(0, dt_tail, true);
            fireCells(0, dt_tail, true);
            ++substeps_run_;
            ++last_steps_;
#ifdef OPENSWMM_ENABLE_METAL_FACES
            if (!window_dump_dir_.empty())
                window_dump_dts_.push_back(dt_tail);
#endif
        }
        accumulators_pending_ = false; // every side just gathered (== serial)
        last_dt_ = dt_tail;
        ++cycles_since_rebuild; // preserve the CPU rebuild cadence
        t = t_target;           // exact landing — no 1-ulp re-entry
        break;
    }
    pollControl(); // the last cycle's range check and breach, before anything is published

    cycles_since_rebuild_ = cycles_since_rebuild;
    settleAccumulatorsDev();
    if (t_target > t_last_sync_) {
        if (cycles_since_rebuild_ >= kRebuildEveryCycles) {
            syncAndRebuild(t_target);
            cycles_since_rebuild_ = 0;
        } else {
            lazySourcesDev(t_target);
        }
    }
#ifdef OPENSWMM_ENABLE_METAL_FACES
    if (!window_dump_dir_.empty())
        dumpWindowResult(t_target), ++window_dump_count_;
#endif
    Kokkos::Profiling::popRegion();

    Kokkos::Profiling::pushRegion("openswmm_2d_advance_publish");
    runReactionStage();
    publishAndCopyBack(t_current, t_target);
    Kokkos::Profiling::popRegion();
    return t_target;
}

// ===========================================================================
// reinitialize / resync / finalize / stats
// ===========================================================================

void ExplicitKokkosSurfaceSolver::reinitialize(double /*t0*/) {
    kperf::Scope performance_scope(perf_counters_);
    if (!initialized_)
        return;
    materializeEdgeFlux(); // the last window's, before its state is replaced
    // External state edit: volumes authoritative; momentum + pending stale.
    devRefresh(d_volume_, state_->volume);
    Kokkos::deep_copy(d_q_, 0.0);
    Kokkos::deep_copy(d_bc_q_, 0.0);
    Kokkos::deep_copy(d_faccL_, 0.0);
    Kokkos::deep_copy(d_faccR_, 0.0);
    if (swe_) {
        Kokkos::deep_copy(d_fmxL_, 0.0);
        Kokkos::deep_copy(d_fmxR_, 0.0);
        Kokkos::deep_copy(d_fmyL_, 0.0);
        Kokkos::deep_copy(d_fmyR_, 0.0);
        Kokkos::deep_copy(d_qcx_, 0.0);
        Kokkos::deep_copy(d_qcy_, 0.0);
        std::fill(qcx_host_.begin(), qcx_host_.end(), 0.0);
        std::fill(qcy_host_.begin(), qcy_host_.end(), 0.0);
    }
    reconstructAllDev();
    hostRefresh(state_->head, d_head_);
    hostRefresh(state_->depth, d_depth_);
    host_valid_ |= kHostVolume | kHostHead | kHostDepth | kHostMomentum;
    cycles_since_rebuild_ = 1000;
    accumulators_pending_ = true; // unknown after a restart: the next settle sweeps
#ifdef OPENSWMM_ENABLE_METAL_FACES
    if (metal_window_)
        resetWindow(true);
#endif
}

bool ExplicitKokkosSurfaceSolver::publishMomentumVelocity() {
    if (!initialized_ || !swe_)
        return false;
    // Plan S5: the velocity is formed where the momentum lives and pulled for the host reader.
    momentumVelocityDev();
    host_valid_ &= ~unsigned(kHostVelocity);
    ensureHost(kHostVelocity);
    return true;
}

void ExplicitKokkosSurfaceSolver::uploadAllVolumes() {
    materializeEdgeFlux(); // the last window's, before its heads are replaced
    devRefresh(d_volume_, state_->volume);
    reconstructAllDev();
    hostRefresh(state_->head, d_head_);
    hostRefresh(state_->depth, d_depth_);
    host_valid_ |= kHostVolume | kHostHead | kHostDepth;
}

void ExplicitKokkosSurfaceSolver::resyncFromVolumes(double /*t0*/) {
    kperf::Scope performance_scope(perf_counters_);
    if (!initialized_)
        return;
    // An arbitrary volume edit: any cell may have changed, pinned or not, so the whole array
    // goes up (never the pinned list of syncPinnedVolumes).
    uploadAllVolumes();
#ifdef OPENSWMM_ENABLE_METAL_FACES
    if (metal_window_)
        resetWindow(false);
#endif
    // The edit can wet an inactive cell: rebuild the active set and tiers at the next advance,
    // as the CPU marcher does.
    cycles_since_rebuild_ = 1000;
    accumulators_pending_ = true; // unknown after a restart: the next settle sweeps
}

void ExplicitKokkosSurfaceSolver::syncPinnedVolumes(double /*t0*/) {
    kperf::Scope performance_scope(perf_counters_);
    if (!initialized_)
        return;
    // No rebuild: the edited cells are pinned, so they are always active on
    // tier zero. Rebuilding after every transfer changed the dt0 schedule.
    const int np = static_cast<int>(pin_cells_host_.size());
    if (np == 0) {
        // Nothing is pinned, so under the contract nothing was edited; keep the whole-array path
        // for a caller outside it.
        uploadAllVolumes();
    } else {
        // The edit as a (cell, volume, head, depth) list (plans S1 and R6.1): only the pinned
        // cells changed on the host, and the host closed each cell as it edited it
        // (OutfallExchange::apply), so the device takes the host's three values whole. Every
        // other cell's head and depth already are the closure of its unchanged volume. The two
        // copies that brought the device's closure back were a guard that returned the bits the
        // host already held (S1 mutant B): one upload per sync now, nothing back.
        // Plan R1.1: each pinned cell's species masses and runoff volume ride in the same pack
        // (the outfall exchange edits them with the water), so no transport array crosses whole
        // for a pinned-cell edit.
        const int stride = pin_stride_;
        const std::size_t nt = static_cast<std::size_t>(mesh_->n_triangles());
        const int ns = species_ ? ns_ : 0;
        const bool runoff = species_ && has_runoff_;
        const auto& tr = state_->transport;
        for (int k = 0; k < np; ++k) {
            const int i = pin_cells_host_[k];
            double* slot = pin_pack_host_.data() + static_cast<std::size_t>(k) * stride;
            slot[0] = state_->volume[i];
            slot[1] = state_->head[i];
            slot[2] = state_->depth[i];
            for (int s = 0; s < ns; ++s)
                slot[3 + s] = tr.cell_mass[static_cast<std::size_t>(s) * nt + i];
            if (runoff)
                slot[3 + ns] = tr.cell_runoff_vol[i];
        }
        materializeEdgeFlux(); // the last window's, before these heads are replaced
        devRefresh(d_pin_pack_, pin_pack_host_);
        auto cells = d_pin_cells_;
        auto pack = d_pin_pack_;
        auto vol = d_volume_, head = d_head_, depth = d_depth_;
        auto mass = d_cmass_, runoff_vol = d_runoff_;
        Kokkos::parallel_for(
            "pinnedVolumes", Kokkos::RangePolicy<ExecSpace>(0, np), KOKKOS_LAMBDA(int k) {
                const int i = cells(k);
                const int base = k * stride;
                vol(i) = pack(base);
                head(i) = pack(base + 1);
                depth(i) = pack(base + 2);
                for (int s = 0; s < ns; ++s)
                    mass(static_cast<std::size_t>(s) * nt + i) = pack(base + 3 + s);
                if (runoff)
                    runoff_vol(i) = pack(base + 3 + ns);
            });
        Kokkos::fence();
    }
    // The Metal window needs no reset here: the next window request uploads the
    // volume, head and momentum again, and the worker runs nothing in between.
}

void ExplicitKokkosSurfaceSolver::syncCellMasses(const std::vector<int>& cells) {
    kperf::Scope performance_scope(perf_counters_);
    if (!initialized_ || !species_ || cells.empty())
        return;
    // The caller made these cells' host masses current and edited them; they go up whole, as
    // the pinned pack carries the outfall cells' masses.
    const std::size_t ns = static_cast<std::size_t>(ns_);
    const std::size_t nt = static_cast<std::size_t>(mesh_->n_triangles());
    const std::size_t nc = cells.size();
    const auto& cm = state_->transport.cell_mass;
    mass_edit_pack_host_.resize(ns * nc);
    for (std::size_t r = 0; r < ns; ++r)
        for (std::size_t k = 0; k < nc; ++k)
            mass_edit_pack_host_[r * nc + k] = cm[r * nt + static_cast<std::size_t>(cells[k])];
    if (d_mass_edit_cells_.extent(0) != nc) {
        d_mass_edit_cells_ =
            IView(Kokkos::view_alloc(Kokkos::WithoutInitializing, "mass_edit_cells"), nc);
        d_mass_edit_pack_ =
            DView(Kokkos::view_alloc(Kokkos::WithoutInitializing, "mass_edit_pack"), ns * nc);
    }
    devRefresh(d_mass_edit_cells_, cells);
    devRefresh(d_mass_edit_pack_, mass_edit_pack_host_);
    auto ids = d_mass_edit_cells_;
    auto pack = d_mass_edit_pack_;
    auto mass = d_cmass_;
    Kokkos::parallel_for(
        "cellMasses", Kokkos::RangePolicy<ExecSpace>(0, static_cast<int>(ns * nc)),
        KOKKOS_LAMBDA(int j) {
            const std::size_t r = static_cast<std::size_t>(j) / nc;
            const std::size_t k = static_cast<std::size_t>(j) % nc;
            mass(r * nt + static_cast<std::size_t>(ids(static_cast<int>(k)))) = pack(j);
        });
    Kokkos::fence();
}

// ===========================================================================
// Ledger residency (plan S3)
// ===========================================================================
//
// The applied ledgers (d_infil_applied_, d_coupling_applied_, d_evap_applied_) used to cross to
// the host at every publish, where the router drained them into its cumulative arrays and domain
// totals. They now stay on the device until the router asks for the fold, which adds them into
// device mirrors of the router's cumulative arrays and returns the window's totals as the block
// partials the router's own pass formed: cells in ascending order within a block of kLedgerBlock
// cells, blocks added in order on the host, so infiltration, coupling and storage keep their bits.
// Evaporation changes association (plan D2): the publish summed the cells in one serial order; the
// fold sums each block in cell order and the blocks in block order.
//
// The host's share of an applied ledger (the outfall edits of coupling_applied at pinned cells,
// or the whole state arrays after ensureHost or a restore) crosses to the device at the fold and
// is added before the device's share, as the host's drain `state[i] += device[i]` added it.

void ExplicitKokkosSurfaceSolver::bindLedgers(const LedgerBindings& bindings) {
    ledgers_ = bindings;
    if (initialized_)
        syncLedgerMirrors();
}

void ExplicitKokkosSurfaceSolver::syncLedgerMirrors() {
    const auto mirror = [](DView& d, const std::vector<double>* v, const char* name) {
        const std::size_t n = v ? v->size() : 0;
        if (d.extent(0) == n)
            return;
        d = DView(Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string(name)), n);
        if (n > 0)
            devRefresh(d, *v);
    };
    mirror(d_infil_cum_, ledgers_.infil_cumulative, "infil_cumulative");
    mirror(d_infil_since_, ledgers_.infil_applied_since, "infil_applied_since");
    mirror(d_coupling_cum_, ledgers_.coupling_cumulative, "coupling_cumulative");
    mirror(d_rain_cum_, ledgers_.rain_cumulative, "rain_cumulative");
    mirror(d_subcatch_recharge_, ledgers_.subcatch_recharge, "subcatch_recharge");
    const std::size_t nt = static_cast<std::size_t>(mesh_->n_triangles());
    const std::size_t nsub = d_subcatch_recharge_.extent(0);
    const std::vector<int>* cell_subcatch = ledgers_.cell_subcatch;
    if (nsub > 0 && cell_subcatch && cell_subcatch->size() == nt) {
        if (d_subcatch_ptr_.extent(0) != nsub + 1) {
            // The cells of each subcatchment in ascending order: the host pass visits them so.
            std::vector<int> ptr(nsub + 1, 0);
            for (std::size_t i = 0; i < nt; ++i) {
                const int s = (*cell_subcatch)[i];
                if (s >= 0 && static_cast<std::size_t>(s) < nsub)
                    ++ptr[static_cast<std::size_t>(s) + 1];
            }
            for (std::size_t s = 0; s < nsub; ++s)
                ptr[s + 1] += ptr[s];
            std::vector<int> cells(static_cast<std::size_t>(ptr[nsub]));
            std::vector<int> next(ptr.begin(), ptr.end() - 1);
            for (std::size_t i = 0; i < nt; ++i) {
                const int s = (*cell_subcatch)[i];
                if (s >= 0 && static_cast<std::size_t>(s) < nsub)
                    cells[static_cast<std::size_t>(next[static_cast<std::size_t>(s)]++)] =
                        static_cast<int>(i);
            }
            d_subcatch_ptr_ =
                IView(Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string("subcatch_ptr")),
                      nsub + 1);
            devRefresh(d_subcatch_ptr_, ptr);
            d_subcatch_cells_ = IView(
                Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string("subcatch_cells")),
                cells.size());
            devRefresh(d_subcatch_cells_, cells);
        }
    } else if (d_subcatch_ptr_.extent(0) != 0) {
        d_subcatch_ptr_ = IView();
        d_subcatch_cells_ = IView();
    }
    const std::size_t nblocks = (nt + kLedgerBlock - 1) / kLedgerBlock;
    if (d_fold_out_.extent(0) != kFoldSlots * nblocks + nsub) {
        d_fold_out_ =
            DView(Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string("ledger_fold_out")),
                  kFoldSlots * nblocks + nsub);
        fold_out_host_.assign(kFoldSlots * nblocks + nsub, 0.0);
    }
}

void ExplicitKokkosSurfaceSolver::ledgersChangedOnHostUnguarded(unsigned fields) {
    if (fields & kLedgerApplied)
        host_applied_dirty_ = true; // the state arrays hold pending values until the next fold
    // Plan R1.1: a host writer rewrote a whole transport array (the host reaction stage, the
    // washoff step, a restore): the host copy is current and goes up at the next advance.
    if (fields & kHostMass) {
        mass_host_dirty_ = true;
        host_valid_ |= kHostMass;
    }
    if (fields & kHostRunoff) {
        runoff_host_dirty_ = true;
        host_valid_ |= kHostRunoff;
    }
    if (!initialized_)
        return; // the first fold or ensureHost after initialize uploads the bound arrays
    syncLedgerMirrors();
    const auto upload = [](const DView& d, const std::vector<double>* v) {
        if (v && !v->empty() && v->size() == d.extent(0))
            devRefresh(d, *v);
    };
    if (fields & kLedgerCumulative) {
        upload(d_infil_cum_, ledgers_.infil_cumulative);
        upload(d_coupling_cum_, ledgers_.coupling_cumulative);
        upload(d_rain_cum_, ledgers_.rain_cumulative);
        rain_host_stale_ = false;
        cum_host_stale_ = false;
    }
    if (fields & kLedgerMemory) {
        upload(d_infil_since_, ledgers_.infil_applied_since);
        memory_host_stale_ = false;
    }
    if (fields & kLedgerSubcatch) {
        upload(d_subcatch_recharge_, ledgers_.subcatch_recharge);
        subcatch_host_stale_ = false;
    }
    // Plan S5: the host rewrote a refresh array (a host-side refresh, a restore): the device copy
    // follows, and the host copy counts as current.
    const auto pushIf = [](const DView& d, const std::vector<double>& host) {
        if (!host.empty() && host.size() == d.extent(0))
            devRefresh(d, host);
    };
    if ((fields & kHostInfilRate) && infil_on_device_) {
        pushIf(d_infil_, state_->infil_rate); // a restore rewrote the held rates
        infil_rate_host_stale_ = false;
    }
    if (fields & kHostEdgeFlux) {
        // A hot start rewrote the face fluxes on the host (plan W4).
        edge_flux_pending_ = false; // the host's fluxes replace the ones not yet formed
        pushIf(d_edge_flux_, state_->edge_flux);
        host_valid_ |= kHostEdgeFlux;
    }
    if (fields & kHostStats) {
        pushIf(d_cont_err_, state_->cell_continuity_err);
        pushIf(d_stat_max_depth_, state_->stat_max_depth);
        pushIf(d_stat_max_velocity_, state_->stat_max_velocity);
        pushIf(d_stat_max_cont_err_, state_->stat_max_cont_err);
        pushIf(d_stat_cum_volume_, state_->stat_cum_volume);
        pushIf(d_stat_max_head_, state_->stat_max_head);
        pushIf(d_stat_min_head_, state_->stat_min_head);
        pushIf(d_stat_depth_time_, state_->stat_depth_time);
        pushIf(d_stat_vx_time_, state_->stat_vx_time);
        pushIf(d_stat_vy_time_, state_->stat_vy_time);
        pushIf(d_stat_time_max_depth_, state_->stat_time_max_depth);
        pushIf(d_stat_time_max_velocity_, state_->stat_time_max_velocity);
        pushIf(d_stat_peak_vx_, state_->stat_peak_vx);
        pushIf(d_stat_peak_vy_, state_->stat_peak_vy);
        host_valid_ |= kHostStats;
    }
    if (fields & kHostVelocity) {
        pushIf(d_face_vx_, state_->face_vx);
        pushIf(d_face_vy_, state_->face_vy);
        host_valid_ |= kHostVelocity;
    }
    if (fields & kHostSpanStart) {
        pushIf(d_old_volume_, state_->old_volume);
        pushIf(d_old_depth_, state_->old_depth);
        host_valid_ |= kHostSpanStart;
    }
}

void ExplicitKokkosSurfaceSolver::noteReaderFailure(const char* entry, const char* what) noexcept {
    std::fprintf(stderr, "[openswmm 2D] plugin %s failed: %s\n", entry, what);
    if (reader_error_.empty())
        reader_error_ = std::string(entry) + ": " + what;
}

void ExplicitKokkosSurfaceSolver::throwPendingReaderError() const {
    if (!reader_error_.empty())
        throw std::runtime_error("2D plugin reader failed earlier in the run; " + reader_error_);
}

// The reader entry points are noexcept (ISurfaceSolver): a Kokkos exception inside one ended the
// process in std::terminate with nothing on stderr (Windows CUDA, a deep_copy extent mismatch).
// Each runs its body under a catch that records the first failure; the next advance or fold
// raises it, so the engine ends the run with an error that names the message.
void ExplicitKokkosSurfaceSolver::ensureHost(unsigned fields) noexcept {
    try {
        ensureHostUnguarded(fields);
    } catch (const std::exception& e) {
        noteReaderFailure("ensureHost", e.what());
    } catch (...) {
        noteReaderFailure("ensureHost", "unknown exception");
    }
}

void ExplicitKokkosSurfaceSolver::ensureHostCells(unsigned fields) noexcept {
    try {
        if (fail_reader_at_ > 0 && ++reader_calls_ == fail_reader_at_)
            throw std::runtime_error("test hook: OPENSWMM_2D_FAIL_READER reader failure");
        ensureHostCellsUnguarded(fields);
    } catch (const std::exception& e) {
        noteReaderFailure("ensureHostCells", e.what());
    } catch (...) {
        noteReaderFailure("ensureHostCells", "unknown exception");
    }
}

void ExplicitKokkosSurfaceSolver::ledgersChangedOnHost(unsigned fields) noexcept {
    try {
        ledgersChangedOnHostUnguarded(fields);
    } catch (const std::exception& e) {
        noteReaderFailure("ledgersChangedOnHost", e.what());
    } catch (...) {
        noteReaderFailure("ledgersChangedOnHost", "unknown exception");
    }
}

void ExplicitKokkosSurfaceSolver::ensureHostUnguarded(unsigned fields) {
    if (!initialized_)
        return;
    kperf::Scope performance_scope(perf_counters_);
    syncLedgerMirrors();
    const std::size_t nt = static_cast<std::size_t>(mesh_->n_triangles());
    const auto pull = [](std::vector<double>* v, const DView& d) {
        if (v && !v->empty() && v->size() == d.extent(0))
            hostRefresh(*v, d);
    };
    if ((fields & kLedgerApplied) && applied_host_stale_) {
        // What the publish drained before the ledgers stayed on the device: the pending applied
        // depths and volumes added into the state arrays, the evaporation into its total.
        Kokkos::fence();
        if (state_->infil_applied.size() == nt && state_->coupling_applied.size() == nt) {
            hostRefresh(infil_applied_host_, d_infil_applied_);
            for (std::size_t i = 0; i < nt; ++i)
                state_->infil_applied[i] += infil_applied_host_[i];
            zeroFill(d_infil_applied_);
            hostRefresh(coupling_applied_host_, d_coupling_applied_);
            for (std::size_t i = 0; i < nt; ++i)
                state_->coupling_applied[i] += coupling_applied_host_[i];
            zeroFill(d_coupling_applied_);
            host_applied_dirty_ = true;
        }
        const int nblocks = static_cast<int>((nt + kLedgerBlock - 1) / kLedgerBlock);
        ledgerBlockFold(false, false, nblocks);
        Kokkos::fence();
        hostRefresh(fold_out_host_, d_fold_out_);
        double evaporation = 0.0;
        for (int b = 0; b < nblocks; ++b)
            evaporation += fold_out_host_[kFoldSlots * static_cast<std::size_t>(b) + 2];
        state_->evap_loss_total += evaporation;
        applied_host_stale_ = false;
    }
    // Plan S4: the surface arrays, whole, when a reader wants more than the registered cells.
    if (const unsigned want = fields & (kHostSurface | kHostTransport) & ~host_valid_) {
        Kokkos::fence();
        if (want & kHostVolume)
            hostRefresh(state_->volume, d_volume_);
        if (want & kHostHead)
            hostRefresh(state_->head, d_head_);
        if (want & kHostDepth)
            hostRefresh(state_->depth, d_depth_);
        if (want & kHostEdgeFlux) {
            materializeEdgeFlux();
            hostRefresh(state_->edge_flux, d_edge_flux_);
        }
        if ((want & kHostMomentum) && swe_) {
            hostRefresh(qcx_host_, d_qcx_);
            hostRefresh(qcy_host_, d_qcy_);
        }
        // Plan S5: the refresh arrays, each only when its device copy exists.
        const auto pullIf = [](std::vector<double>& host, const DView& d) {
            if (!host.empty() && host.size() == d.extent(0))
                hostRefresh(host, d);
        };
        if (want & kHostStats) {
            pullIf(state_->cell_continuity_err, d_cont_err_);
            pullIf(state_->stat_max_depth, d_stat_max_depth_);
            pullIf(state_->stat_max_velocity, d_stat_max_velocity_);
            pullIf(state_->stat_max_cont_err, d_stat_max_cont_err_);
            pullIf(state_->stat_cum_volume, d_stat_cum_volume_);
            pullIf(state_->stat_max_head, d_stat_max_head_);
            pullIf(state_->stat_min_head, d_stat_min_head_);
            pullIf(state_->stat_depth_time, d_stat_depth_time_);
            pullIf(state_->stat_vx_time, d_stat_vx_time_);
            pullIf(state_->stat_vy_time, d_stat_vy_time_);
            pullIf(state_->stat_time_max_depth, d_stat_time_max_depth_);
            pullIf(state_->stat_time_max_velocity, d_stat_time_max_velocity_);
            pullIf(state_->stat_peak_vx, d_stat_peak_vx_);
            pullIf(state_->stat_peak_vy, d_stat_peak_vy_);
        }
        if (want & kHostVelocity) {
            pullIf(state_->face_vx, d_face_vx_);
            pullIf(state_->face_vy, d_face_vy_);
        }
        if (want & kHostSpanStart) {
            pullIf(state_->old_volume, d_old_volume_);
            pullIf(state_->old_depth, d_old_depth_);
        }
        // Plan R1.1: the transport rows, whole.
        if ((want & kHostMass) && species_)
            pullIf(state_->transport.cell_mass, d_cmass_);
        if ((want & kHostRunoff) && species_ && has_runoff_)
            pullIf(state_->transport.cell_runoff_vol, d_runoff_);
        host_valid_ |= want;
    }
    if ((fields & kLedgerCumulative) && cum_host_stale_) {
        pull(ledgers_.infil_cumulative, d_infil_cum_);
        pull(ledgers_.coupling_cumulative, d_coupling_cum_);
        cum_host_stale_ = false;
    }
    if ((fields & kLedgerCumulative) && rain_host_stale_) {
        pull(ledgers_.rain_cumulative, d_rain_cum_);
        rain_host_stale_ = false;
    }
    if ((fields & kHostInfilRate) && infil_rate_host_stale_) {
        hostRefresh(state_->infil_rate, d_infil_);
        infil_rate_host_stale_ = false;
    }
    if ((fields & kLedgerMemory) && memory_host_stale_) {
        pull(ledgers_.infil_applied_since, d_infil_since_);
        memory_host_stale_ = false;
    }
    if ((fields & kLedgerSubcatch) && subcatch_host_stale_) {
        pull(ledgers_.subcatch_recharge, d_subcatch_recharge_);
        subcatch_host_stale_ = false;
    }
}

bool ExplicitKokkosSurfaceSolver::foldLedgers(const LedgerFold& fold) {
    if (!initialized_ || !fold.block_partials)
        return false;
    throwPendingReaderError();
    kperf::Scope performance_scope(perf_counters_);
    const std::size_t nt = static_cast<std::size_t>(mesh_->n_triangles());
    const int nblocks = static_cast<int>((nt + kLedgerBlock - 1) / kLedgerBlock);
    if (fold.nblocks != nblocks || state_->infil_applied.size() != nt ||
        state_->coupling_applied.size() != nt)
        return false;
    syncLedgerMirrors();
    // 1. The host's share of the applied ledgers.
    if (host_applied_dirty_) {
        devRefresh(d_infil_host_, state_->infil_applied);
        devRefresh(d_coupling_host_, state_->coupling_applied);
        std::fill(state_->infil_applied.begin(), state_->infil_applied.end(), 0.0);
        std::fill(state_->coupling_applied.begin(), state_->coupling_applied.end(), 0.0);
        host_applied_dirty_ = false;
    } else if (const int np = static_cast<int>(pin_cells_host_.size()); np > 0) {
        // Under the pin contract (syncPinnedVolumes) the outfall edits are the only host writes
        // between folds, and they land at pinned cells.
        pin_coupling_host_.resize(static_cast<std::size_t>(np));
        for (int k = 0; k < np; ++k) {
            double& v = state_->coupling_applied[static_cast<std::size_t>(
                pin_cells_host_[static_cast<std::size_t>(k)])];
            pin_coupling_host_[static_cast<std::size_t>(k)] = v;
            v = 0.0;
        }
        if (d_pin_coupling_.extent(0) != static_cast<std::size_t>(np))
            d_pin_coupling_ = DView(
                Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string("pin_coupling")), np);
        devRefresh(d_pin_coupling_, pin_coupling_host_);
        auto cells = d_pin_cells_;
        auto pinned = d_pin_coupling_, host_share = d_coupling_host_;
        Kokkos::parallel_for(
            "pinnedCoupling", Kokkos::RangePolicy<ExecSpace>(0, np),
            KOKKOS_LAMBDA(int k) { host_share(cells(k)) = pinned(k); });
    }
    // 2. The subcatchment share, before the block fold clears the applied depths.
    const bool route_aq = fold.infiltration && d_subcatch_recharge_.extent(0) > 0 &&
                          d_subcatch_ptr_.extent(0) == d_subcatch_recharge_.extent(0) + 1;
    if (route_aq)
        ledgerSubcatchFold(nblocks);
    // 3. The block fold: cumulative arrays on the device, the partials out.
    ledgerBlockFold(true, fold.infiltration, nblocks, fold.dt, fold.rainfall);
    Kokkos::fence();
    hostRefresh(fold_out_host_, d_fold_out_);
    double evaporation = 0.0;
    for (int b = 0; b < nblocks; ++b) {
        const std::size_t ub = static_cast<std::size_t>(b);
        fold.block_partials[4 * ub + 1] = fold_out_host_[kFoldSlots * ub];
        fold.block_partials[4 * ub + 2] = fold_out_host_[kFoldSlots * ub + 1];
        evaporation += fold_out_host_[kFoldSlots * ub + 2];
        if (fold.rainfall)
            fold.block_partials[4 * ub] = fold_out_host_[kFoldSlots * ub + 3];
    }
    rain_host_stale_ = rain_host_stale_ || fold.rainfall;
    state_->evap_loss_total += evaporation;
    if (route_aq) {
        std::vector<double>& recharge = *ledgers_.subcatch_recharge;
        for (std::size_t s = 0; s < recharge.size(); ++s)
            recharge[s] = fold_out_host_[kFoldSlots * static_cast<std::size_t>(nblocks) + s];
        subcatch_host_stale_ = false;
    }
    cum_host_stale_ = memory_host_stale_ = true;
    return true;
}

// The held infiltration rates and the histories behind them (Infil2D::commitApplied, then
// updateRates), on the device: the kernels read the depths and rates that already live there, so
// a refresh crosses nothing. One kernel per method present (they share no branch), each cell
// reading and writing its own rows.

namespace {
/// One cell's rows of a method, as the state type its kernel takes.
template <int Method> struct InfiltrationCell {
    static constexpr auto kModel = static_cast<InfilModel>(Method);
    static constexpr bool kHorton =
        kModel == InfilModel::HORTON || kModel == InfilModel::MOD_HORTON;
    static constexpr bool kGreenAmpt =
        kModel == InfilModel::GREEN_AMPT || kModel == InfilModel::MOD_GREEN_AMPT;
    static constexpr bool kCurveNumber = kModel == InfilModel::CURVE_NUM;
    static constexpr int kSlots = kHorton ? 3 : kGreenAmpt ? 5 : kCurveNumber ? 6 : 0;

    /// Advance `s` (kSlots values) by one call of InfilBank::evaluate, in feet and seconds.
    KOKKOS_INLINE_FUNCTION static double step(const double (&p)[InfiltrationHistory::kParams],
                                              double (&s)[6], double precip, double depth,
                                              double dt, double fi, double fr) {
        namespace ik = infil::kernel;
        const double runon = 0.0;
        if constexpr (kHorton) {
            HortonState h;
            h.f0 = p[0], h.fmin = p[1], h.decay = p[2], h.regen = p[3], h.Fmax = p[4];
            h.tp = s[0], h.Fe = s[1], h.Fmh = s[2];
            const double f = ik::hortonStep(h, kModel == InfilModel::MOD_HORTON, precip, runon,
                                            depth, dt, fi, fr);
            s[0] = h.tp, s[1] = h.Fe, s[2] = h.Fmh;
            return f;
        } else if constexpr (kGreenAmpt) {
            GreenAmptState g;
            g.S = p[0], g.Ks = p[1], g.IMDmax = p[2], g.Lu = p[3];
            g.IMD = s[0], g.F = s[1], g.Fu = s[2], g.T = s[3], g.saturated = s[4] != 0.0;
            const double f = ik::greenAmpt(g, precip + runon, depth, dt, kModel, fi, fr);
            s[0] = g.IMD, s[1] = g.F, s[2] = g.Fu, s[3] = g.T, s[4] = g.saturated ? 1.0 : 0.0;
            return f;
        } else if constexpr (kCurveNumber) {
            CurveNumState c;
            c.Smax = p[0], c.regen = p[1], c.Tmax = p[2];
            c.S = s[0], c.Se = s[1], c.P = s[2], c.F = s[3], c.f = s[4], c.T = s[5];
            const double f = ik::curveNumber(c, precip, depth + runon * dt, dt, fr);
            s[0] = c.S, s[1] = c.Se, s[2] = c.P, s[3] = c.F, s[4] = c.f, s[5] = c.T;
            return f;
        } else {
            return ik::constantRate(p[0] * fi, precip + runon, depth, dt);
        }
    }
};
} // namespace

bool ExplicitKokkosSurfaceSolver::refreshInfiltration(const InfiltrationRefresh& r) {
    if (!initialized_ || r.dt <= 0.0)
        return infil_on_device_;
    throwPendingReaderError();
    kperf::Scope performance_scope(perf_counters_);
    const int nt = mesh_->n_triangles();
    const auto unt = static_cast<std::size_t>(nt);
    if (!infil_on_device_) {
        InfiltrationHistory h;
        r.export_history(h);
        if (h.n != nt || state_->infil_rate.size() != unt)
            return false;
        infil_slots_ = h.slots;
        infil_methods_.clear();
        for (int m = 0; m <= static_cast<int>(InfilModel::CONSTANT); ++m)
            if (std::find(h.method.begin(), h.method.end(), m) != h.method.end())
                infil_methods_.push_back(m);
        d_infil_method_ = devCopy("infil_method", h.method);
        d_infil_params_ = devCopy("infil_params", h.params);
        d_infil_state_ = devCopy("infil_state", h.state);
        d_infil_bank_cum_ = devCopy("infil_bank_cumulative", h.cumulative);
        d_infil_saved_ = devCopy("infil_saved", h.saved);
        d_infil_saved_valid_ = devCopy("infil_saved_valid", h.saved_valid);
        // The offers the host accumulated before this first refresh.
        d_infil_offered_ = r.offered_since ? devCopy("infil_offered", *r.offered_since)
                                           : DView("infil_offered", 0);
        devRefresh(d_infil_, state_->infil_rate); // the cells without a kernel keep their rate
        infil_on_device_ = true;
    }
    syncLedgerMirrors();
    // The kernels read the rainfall of this instant, which the next advance would upload anyway.
    refreshForcing(d_rain_, state_->rainfall, rain_shadow_, state_->rain_epoch, rain_epoch_seen_,
                   poison_stale_, "rainfall");
    for (const int m : infil_methods_)
        switch (static_cast<InfilModel>(m)) {
        case InfilModel::HORTON:
            refreshInfiltrationMethod<static_cast<int>(InfilModel::HORTON)>(r);
            break;
        case InfilModel::MOD_HORTON:
            refreshInfiltrationMethod<static_cast<int>(InfilModel::MOD_HORTON)>(r);
            break;
        case InfilModel::GREEN_AMPT:
            refreshInfiltrationMethod<static_cast<int>(InfilModel::GREEN_AMPT)>(r);
            break;
        case InfilModel::MOD_GREEN_AMPT:
            refreshInfiltrationMethod<static_cast<int>(InfilModel::MOD_GREEN_AMPT)>(r);
            break;
        case InfilModel::CURVE_NUM:
            refreshInfiltrationMethod<static_cast<int>(InfilModel::CURVE_NUM)>(r);
            break;
        case InfilModel::CONSTANT:
            refreshInfiltrationMethod<static_cast<int>(InfilModel::CONSTANT)>(r);
            break;
        }
    if (r.commit_span > 0.0 && d_infil_offered_.extent(0) == unt) {
        zeroFill(d_infil_offered_);
        if (d_infil_since_.extent(0) == unt)
            zeroFill(d_infil_since_);
        memory_host_stale_ = true;
    }
    infil_rate_host_stale_ = true;
    if (poison_stale_)
        std::fill(state_->infil_rate.begin(), state_->infil_rate.end(),
                  std::numeric_limits<double>::quiet_NaN());
    return true;
}

template <int Method>
void ExplicitKokkosSurfaceSolver::refreshInfiltrationMethod(const InfiltrationRefresh& r) {
    using Cell = InfiltrationCell<Method>;
    const std::size_t n = static_cast<std::size_t>(mesh_->n_triangles());
    const std::size_t rows = static_cast<std::size_t>(infil_slots_);
    auto method = d_infil_method_, valid = d_infil_saved_valid_;
    auto params = d_infil_params_, state = d_infil_state_, saved = d_infil_saved_;
    auto cum = d_infil_bank_cum_, offered = d_infil_offered_, applied = d_infil_since_;
    auto rain = d_rain_, depth = d_depth_, rate = d_infil_;
    const double dt = r.dt, span = r.commit_span, fi = r.infil_factor, fr = r.recovery_factor;
    const double to_feet = r.feet_per_metre, to_metres = r.metres_per_foot;
    const bool memory = r.applied_memory;
    const bool commit = memory && span > 0.0 && offered.extent(0) == n && applied.extent(0) == n;
    Kokkos::parallel_for(
        "infil_refresh", Kokkos::RangePolicy<ExecSpace>(0, static_cast<int>(n)),
        KOKKOS_LAMBDA(int c) {
            const std::size_t i = static_cast<std::size_t>(c);
            if (method(i) != Method)
                return;
            double p[InfiltrationHistory::kParams];
            for (int k = 0; k < InfiltrationHistory::kParams; ++k)
                p[k] = params(k * n + i);
            double s[6];
            double total = cum(i);
            // INFIL_MEMORY APPLIED (Infil2D::commitApplied): the surface took less than the
            // offer, so the history goes back to the snapshot and advances by what it took.
            if (commit && valid(i) && !(applied(i) >= offered(i) * (1.0 - 1.0e-9))) {
                for (int k = 0; k < Cell::kSlots; ++k)
                    s[k] = saved(k * n + i);
                total = saved(rows * n + i);
                const double supply = infil::kernel::kmax(0.0, applied(i)) / span;
                const double f = Cell::step(p, s, supply * to_feet, 0.0, span, fi, fr);
                total += infil::kernel::kmax(0.0, f * to_metres) * span;
            } else {
                for (int k = 0; k < Cell::kSlots; ++k)
                    s[k] = state(k * n + i);
            }
            // The next offer (Infil2D::updateRates), from the history before it.
            if (memory) {
                for (int k = 0; k < Cell::kSlots; ++k)
                    saved(k * n + i) = s[k];
                saved(rows * n + i) = total;
                valid(i) = 1;
            }
            const double f = Cell::step(p, s, rain(i) * to_feet, depth(i) * to_feet, dt, fi, fr);
            const double metres = infil::kernel::kmax(0.0, f * to_metres);
            cum(i) = total + metres * dt;
            rate(i) = metres;
            for (int k = 0; k < Cell::kSlots; ++k)
                state(k * n + i) = s[k];
        });
}

void ExplicitKokkosSurfaceSolver::ledgerSubcatchFold(int nblocks) {
    auto ptr = d_subcatch_ptr_, cells = d_subcatch_cells_;
    auto applied_dev = d_infil_applied_, applied_host = d_infil_host_;
    auto area = d_tri_area_;
    auto recharge = d_subcatch_recharge_, out = d_fold_out_;
    const int base = kFoldSlots * nblocks;
    Kokkos::parallel_for(
        "ledger_subcatch", Kokkos::RangePolicy<ExecSpace>(0, static_cast<int>(recharge.extent(0))),
        KOKKOS_LAMBDA(int s) {
            double r = recharge(s);
            for (int p = ptr(s); p < ptr(s + 1); ++p) {
                const int i = cells(p);
                const double applied = applied_host(i) + applied_dev(i);
                if (applied != 0.0)
                    r += applied * area(i);
            }
            recharge(s) = r;
            out(base + s) = r;
        });
}

void ExplicitKokkosSurfaceSolver::ledgerBlockFold(bool consume, bool infiltration, int nblocks,
                                                  double dt, bool rainfall) {
    const int nt = mesh_->n_triangles();
    const int block = kLedgerBlock;
    auto infil_dev = d_infil_applied_, infil_host = d_infil_host_;
    auto coupling_dev = d_coupling_applied_, coupling_host = d_coupling_host_;
    auto evap = d_evap_applied_;
    auto vol = d_volume_, area = d_tri_area_;
    auto cum = d_infil_cum_, since = d_infil_since_, coupling_cum = d_coupling_cum_;
    auto out = d_fold_out_;
    auto rain = d_rain_, rate = d_infil_, rain_cum = d_rain_cum_, offered = d_infil_offered_;
    const bool track_rain = rain_cum.extent(0) == static_cast<std::size_t>(nt);
    const bool track_offer =
        infil_on_device_ && infiltration && offered.extent(0) == static_cast<std::size_t>(nt);
    const bool track_cum = cum.extent(0) == static_cast<std::size_t>(nt);
    const bool track_memory = since.extent(0) == static_cast<std::size_t>(nt);
    const bool track_coupling = coupling_cum.extent(0) == static_cast<std::size_t>(nt);
    Kokkos::parallel_for(
        "ledger_fold", Kokkos::RangePolicy<ExecSpace>(0, nblocks), KOKKOS_LAMBDA(int b) {
            const int first = b * block;
            const int last = first + block < nt ? first + block : nt;
            double infil_b = 0.0, storage_b = 0.0, evap_b = 0.0, rain_b = 0.0;
            for (int i = first; i < last; ++i) {
                evap_b += evap(i);
                evap(i) = 0.0;
                if (!consume)
                    continue;
                if (rainfall) {
                    rain_b += rain(i) * area(i);
                    if (track_rain)
                        rain_cum(i) += rain(i) * area(i) * dt;
                }
                if (track_offer)
                    offered(i) += rate(i) * dt;
                // The host pass's `applied`: what its drain had added into state.infil_applied.
                const double applied = infil_host(i) + infil_dev(i);
                if (infiltration) {
                    if (track_memory)
                        since(i) += applied;
                    if (applied != 0.0) {
                        infil_b += applied * area(i);
                        if (track_cum)
                            cum(i) += applied;
                    }
                }
                if (track_coupling)
                    coupling_cum(i) += coupling_host(i) + coupling_dev(i);
                storage_b += vol(i);
                infil_dev(i) = 0.0;
                infil_host(i) = 0.0;
                coupling_dev(i) = 0.0;
                coupling_host(i) = 0.0;
            }
            out(kFoldSlots * b) = infil_b;
            out(kFoldSlots * b + 1) = storage_b;
            out(kFoldSlots * b + 2) = evap_b;
            out(kFoldSlots * b + 3) = rain_b;
        });
}

// ===========================================================================
// Host residency of the surface arrays (plan S4)
// ===========================================================================

// ===========================================================================
// The 30 s refresh on the device (plan S5)
// ===========================================================================
//
// computeCellContinuity, computeFaceVelocity and SurfaceStateData::update_statistics, expression
// for expression: each kernel visits one cell and its edge slots in the host loop's order, so the
// results carry the host's bits (the rates are the ones the plugin itself uploaded, which equal the
// host's resolved rates unless a runtime forcing overlay is active; the router keeps the host path
// then). The results stay on the device and cross at the report step.

void ExplicitKokkosSurfaceSolver::buildStatisticsArrays(const MeshData& mesh,
                                                        const SurfaceStateData& state) {
    const std::size_t nt = static_cast<std::size_t>(mesh.n_triangles());
    const std::size_t n3 = nt * static_cast<std::size_t>(kMaxCellVerts);
    const auto fresh = [](const char* name, const std::vector<double>& host) {
        DView d(Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string(name)), host.size());
        if (!host.empty())
            devRefresh(d, host); // the host arrays are the source at initialize
        return d;
    };
    d_old_volume_ = fresh("old_volume", state.old_volume);
    d_old_depth_ = fresh("old_depth", state.old_depth);
    d_cont_err_ = fresh("cell_continuity_err", state.cell_continuity_err);
    d_face_vx_ = fresh("face_vx", state.face_vx);
    d_face_vy_ = fresh("face_vy", state.face_vy);
    d_stat_max_depth_ = fresh("stat_max_depth", state.stat_max_depth);
    d_stat_max_velocity_ = fresh("stat_max_velocity", state.stat_max_velocity);
    d_stat_max_cont_err_ = fresh("stat_max_cont_err", state.stat_max_cont_err);
    d_stat_cum_volume_ = fresh("stat_cum_volume", state.stat_cum_volume);
    d_stat_max_head_ = fresh("stat_max_head", state.stat_max_head);
    d_stat_min_head_ = fresh("stat_min_head", state.stat_min_head);
    d_stat_depth_time_ = fresh("stat_depth_time", state.stat_depth_time);
    d_stat_vx_time_ = fresh("stat_vx_time", state.stat_vx_time);
    d_stat_vy_time_ = fresh("stat_vy_time", state.stat_vy_time);
    d_stat_time_max_depth_ = fresh("stat_time_max_depth", state.stat_time_max_depth);
    d_stat_time_max_velocity_ = fresh("stat_time_max_velocity", state.stat_time_max_velocity);
    d_stat_peak_vx_ = fresh("stat_peak_vx", state.stat_peak_vx);
    d_stat_peak_vy_ = fresh("stat_peak_vy", state.stat_peak_vy);
    // The per-slot geometry the velocity least squares reads, in MeshData::slot order.
    std::vector<int> nbr(n3, -1), bc(n3, -1), nv(nt, 0);
    std::vector<double> len(n3, 0.0), mz(n3, 0.0), conv(n3, 1.0), vnx(n3, 0.0), vny(n3, 0.0),
        zlo(n3, 0.0), zhi(n3, 0.0);
    for (std::size_t i = 0; i < nt; ++i) {
        const int c = static_cast<int>(i);
        nv[i] = mesh.cell_vertex_count(c);
        for (int k = 0; k < nv[i]; ++k) {
            const std::size_t s = static_cast<std::size_t>(MeshData::slot(c, k));
            nbr[s] = mesh.cell_neighbour(c, k);
            len[s] = mesh.edge_length[s];
            // Interior faces read the flux law's face bed, the higher centroid bed (#491);
            // boundary slots keep the edge bed, which the kernel does not read.
            mz[s] = nbr[s] >= 0
                        ? std::max(mesh.tri_cz[i], mesh.tri_cz[static_cast<std::size_t>(nbr[s])])
                        : mesh.edge_mz(s);
            conv[s] = s < mesh.edge_conveyance.size() ? mesh.edge_conveyance[s] : 1.0;
            vnx[s] = mesh.edge_nx[s];
            vny[s] = mesh.edge_ny[s];
            int va, vb;
            mesh.cell_edge_vertices(c, k, va, vb);
            const double za = mesh.vz[static_cast<std::size_t>(va)];
            const double zb = mesh.vz[static_cast<std::size_t>(vb)];
            zlo[s] = (za < zb) ? za : zb;
            zhi[s] = (za < zb) ? zb : za;
        }
    }
    for (std::size_t k = 0; k < bc_slot_host_.size(); ++k)
        bc[static_cast<std::size_t>(bc_slot_host_[k])] = static_cast<int>(k);
    d_slot_nbr_ = devCopy("slot_nbr", nbr);
    d_slot_bc_ = devCopy("slot_bc", bc);
    d_cell_nv_ = devCopy("cell_nv", nv);
    d_slot_len_ = devCopy("slot_len", len);
    d_slot_mz_ = devCopy("slot_mz", mz);
    d_slot_conv_ = devCopy("slot_conv", conv);
    d_slot_vnx_ = devCopy("slot_vnx", vnx);
    d_slot_vny_ = devCopy("slot_vny", vny);
    d_slot_zlo_ = devCopy("slot_zlo", zlo);
    d_slot_zhi_ = devCopy("slot_zhi", zhi);
}

bool ExplicitKokkosSurfaceSolver::saveStateOnDevice() {
    if (!initialized_ || d_old_volume_.extent(0) != d_volume_.extent(0) ||
        d_old_depth_.extent(0) != d_depth_.extent(0))
        return false;
    kperf::Scope performance_scope(perf_counters_);
    Kokkos::deep_copy(d_old_volume_, d_volume_);
    Kokkos::deep_copy(d_old_depth_, d_depth_);
    host_valid_ &= ~unsigned(kHostSpanStart);
    if (poison_stale_) {
        const double nan = std::numeric_limits<double>::quiet_NaN();
        std::fill(state_->old_volume.begin(), state_->old_volume.end(), nan);
        std::fill(state_->old_depth.begin(), state_->old_depth.end(), nan);
    }
    return true;
}

bool ExplicitKokkosSurfaceSolver::refreshStatisticsOnDevice(double dt, double span) {
    const std::size_t nt = static_cast<std::size_t>(mesh_->n_triangles());
    if (!initialized_ || d_cont_err_.extent(0) != nt || d_stat_max_depth_.extent(0) != nt ||
        d_face_vx_.extent(0) != nt || d_old_volume_.extent(0) != nt)
        return false;
    kperf::Scope performance_scope(perf_counters_);
    statsContinuityDev(dt);
    if (swe_)
        momentumVelocityDev();
    else
        statsVelocityDev();
    statsEnvelopesDev(span);
    Kokkos::fence();
    const double now = state_->stat_elapsed + span; // SurfaceStateData::update_statistics
    state_->stat_elapsed = now;
    host_valid_ &= ~unsigned(kHostStats | kHostVelocity);
    if (poison_stale_) {
        const double nan = std::numeric_limits<double>::quiet_NaN();
        for (std::vector<double>* v :
             {&state_->cell_continuity_err, &state_->face_vx, &state_->face_vy,
              &state_->stat_max_depth, &state_->stat_max_velocity, &state_->stat_max_cont_err,
              &state_->stat_cum_volume, &state_->stat_max_head, &state_->stat_min_head,
              &state_->stat_depth_time, &state_->stat_vx_time, &state_->stat_vy_time,
              &state_->stat_time_max_depth, &state_->stat_time_max_velocity, &state_->stat_peak_vx,
              &state_->stat_peak_vy})
            std::fill(v->begin(), v->end(), nan);
    }
    return true;
}

void ExplicitKokkosSurfaceSolver::statsContinuityDev(double dt) {
    const int nt = mesh_->n_triangles();
    auto err = d_cont_err_;
    if (dt <= 0.0) {
        Kokkos::deep_copy(err, 0.0);
        return;
    }
    const double inv_dt = 1.0 / dt;
    const double dry = opts_->dry_depth;
    const int kv = kMaxCellVerts;
    materializeEdgeFlux();
    auto ef = d_edge_flux_, vol = d_volume_, old_vol = d_old_volume_, depth = d_depth_;
    auto area = d_tri_area_, rain = d_rain_, coup = d_coup_, evap = d_evap_, infil = d_infil_;
    auto nv = d_cell_nv_;
    Kokkos::parallel_for(
        "stats_continuity", Kokkos::RangePolicy<ExecSpace>(0, nt), KOKKOS_LAMBDA(int i) {
            double flux_sum = 0.0;
            for (int e = 0; e < nv(i); ++e)
                flux_sum += ef(i * kv + e);
            const double source = (rain(i) + coup(i) - sourceSink(evap(i), depth(i), dry) -
                                   sourceSink(infil(i), depth(i), dry)) *
                                  area(i);
            const double storage_rate = (vol(i) - old_vol(i)) * inv_dt;
            err(i) = storage_rate - (flux_sum + source);
        });
}

void ExplicitKokkosSurfaceSolver::statsVelocityDev() {
    const int nt = mesh_->n_triangles();
    const double dry = opts_->dry_depth;
    const double missing = std::numeric_limits<double>::quiet_NaN();
    const bool vfr_face = opts_->face_reconstruction == FaceDepth2D::VFR_FACE;
    const bool diffusive = diffusive_;
    const int bt_stage = static_cast<int>(BoundaryType::SPECIFIED_STAGE);
    const int kv = kMaxCellVerts;
    materializeEdgeFlux();
    auto vx = d_face_vx_, vy = d_face_vy_, depth = d_depth_, head = d_head_, ef = d_edge_flux_;
    auto cz = d_tri_cz_;
    auto nv = d_cell_nv_, nbr = d_slot_nbr_, sbc = d_slot_bc_;
    auto len = d_slot_len_, mz = d_slot_mz_, conv = d_slot_conv_, nx = d_slot_vnx_;
    auto ny = d_slot_vny_, zlo = d_slot_zlo_, zhi = d_slot_zhi_;
    auto bc_type = d_bc_type_;
    auto bc_head = d_bc_head_;
    Kokkos::parallel_for(
        "stats_velocity", Kokkos::RangePolicy<ExecSpace>(0, nt), KOKKOS_LAMBDA(int i) {
            const double h = depth(i);
            vx(i) = missing;
            vy(i) = missing;
            if (!Kokkos::isfinite(h))
                return;
            if (h <= 0.0 || h < dry) {
                vx(i) = 0.0;
                vy(i) = 0.0;
                return;
            }
            double a00 = 0.0, a01 = 0.0, a11 = 0.0, b0 = 0.0, b1 = 0.0;
            bool known = true;
            for (int e = 0; e < nv(i); ++e) {
                const int idx = i * kv + e;
                const int j = nbr(idx);
                const double flow = ef(idx);
                const double length = len(idx);
                if (!Kokkos::isfinite(flow)) {
                    known = false;
                    break;
                }
                double eta = head(i);
                double hf = h;
                if (j >= 0) {
                    const double hj = head(j);
                    eta = (eta < hj) ? hj : eta; // std::max(eta, head[j])
                    hf = inertial::faceFlowDepth(eta, eta, mz(idx));
                } else if (sbc(idx) >= 0 && bc_type(sbc(idx)) == bt_stage) {
                    const double stage = bc_head(sbc(idx));
                    eta = (eta < stage) ? stage : eta;
                    if (diffusive) {
                        const double lift = stage - cz(i);
                        hf = head(i) > stage ? h : ((lift < 0.0) ? 0.0 : lift);
                    } else {
                        hf = inertial::faceFlowDepth(eta, eta, cz(i));
                    }
                }
                if (vfr_face)
                    hf = inertial::faceDepthFromEta(eta, zlo(idx), zhi(idx));
                const double porosity = j >= 0 ? conv(idx) : 1.0;
                const double area_e = length * hf * porosity;
                if (!Kokkos::isfinite(area_e)) {
                    known = false;
                    break;
                }
                if (length <= 1e-12 || hf <= dry || area_e <= 0.0) {
                    if (flow != 0.0) {
                        known = false;
                        break;
                    }
                    continue;
                }
                const double nxe = nx(idx), nye = ny(idx);
                a00 += area_e * nxe * nxe;
                a01 += area_e * nxe * nye;
                a11 += area_e * nye * nye;
                b0 += nxe * flow;
                b1 += nye * flow;
            }
            const double det = a00 * a11 - a01 * a01;
            const double trace = a00 + a11;
            if (!known || !(det > 1e-10 * trace * trace))
                return;
            const double ux = (a11 * b0 - a01 * b1) / det;
            const double uy = (a00 * b1 - a01 * b0) / det;
            if (Kokkos::isfinite(ux) && Kokkos::isfinite(uy)) {
                vx(i) = ux;
                vy(i) = uy;
            }
        });
}

void ExplicitKokkosSurfaceSolver::momentumVelocityDev() {
    const int nt = mesh_->n_triangles();
    const double dry = opts_->dry_depth;
    auto vx = d_face_vx_, vy = d_face_vy_, depth = d_depth_, qcx = d_qcx_, qcy = d_qcy_;
    Kokkos::parallel_for(
        "momentum_velocity", Kokkos::RangePolicy<ExecSpace>(0, nt), KOKKOS_LAMBDA(int i) {
            const double h = depth(i);
            vx(i) = h > dry ? -qcx(i) / h : 0.0;
            vy(i) = h > dry ? -qcy(i) / h : 0.0;
        });
}

void ExplicitKokkosSurfaceSolver::statsEnvelopesDev(double span) {
    const int nt = mesh_->n_triangles();
    const double dt = span;
    const double now = state_->stat_elapsed + dt; // the sample stands for the end of the span
    auto depth = d_depth_, head = d_head_, vol = d_volume_, vx = d_face_vx_, vy = d_face_vy_;
    auto err = d_cont_err_;
    auto smd = d_stat_max_depth_, smv = d_stat_max_velocity_, smce = d_stat_max_cont_err_;
    auto scv = d_stat_cum_volume_, smh = d_stat_max_head_, smnh = d_stat_min_head_;
    auto sdt = d_stat_depth_time_, svx = d_stat_vx_time_, svy = d_stat_vy_time_;
    auto stmd = d_stat_time_max_depth_, stmv = d_stat_time_max_velocity_;
    auto spx = d_stat_peak_vx_, spy = d_stat_peak_vy_;
    Kokkos::parallel_for(
        "stats_envelopes", Kokkos::RangePolicy<ExecSpace>(0, nt), KOKKOS_LAMBDA(int i) {
            if (depth(i) > smd(i)) {
                smd(i) = depth(i);
                stmd(i) = now;
            }
            const double speed = Kokkos::sqrt(vx(i) * vx(i) + vy(i) * vy(i));
            if (Kokkos::isfinite(speed) && (!Kokkos::isfinite(smv(i)) || speed > smv(i))) {
                smv(i) = speed;
                stmv(i) = now;
                spx(i) = vx(i);
                spy(i) = vy(i);
            }
            const double aerr = Kokkos::abs(err(i));
            if (aerr > smce(i))
                smce(i) = aerr;
            scv(i) += vol(i) * dt;
            if (Kokkos::isfinite(head(i))) {
                if (!(head(i) <= smh(i)))
                    smh(i) = head(i);
                if (!(head(i) >= smnh(i)))
                    smnh(i) = head(i);
            }
            sdt(i) += depth(i) * dt;
            if (Kokkos::isfinite(speed)) {
                svx(i) += vx(i) * dt;
                svy(i) += vy(i) * dt;
            }
        });
}

void ExplicitKokkosSurfaceSolver::markHostStale() {
    applied_host_stale_ = true; // again after advance(): a read during it cleared the flag
    host_valid_ = 0;
    host_list_valid_ = 0;
    // OPENSWMM_2D_HOST_EAGER=1: pull everything at every publish, as before plan S4. A fallback
    // for a host owner this plan has not routed, and the bisection switch of its gate.
    static const bool eager = std::getenv("OPENSWMM_2D_HOST_EAGER") != nullptr;
    if (eager) {
        ensureHost(kHostSurface | kHostTransport);
        return;
    }
    if (!poison_stale_)
        return;
    // The test switch: a reader that does not ask for the array sees NaN, not old water.
    const double nan = std::numeric_limits<double>::quiet_NaN();
    std::fill(state_->volume.begin(), state_->volume.end(), nan);
    std::fill(state_->head.begin(), state_->head.end(), nan);
    std::fill(state_->depth.begin(), state_->depth.end(), nan);
    std::fill(state_->edge_flux.begin(), state_->edge_flux.end(), nan);
    std::fill(qcx_host_.begin(), qcx_host_.end(), nan);
    std::fill(qcy_host_.begin(), qcy_host_.end(), nan);
    if (species_) {
        auto& tr = state_->transport;
        std::fill(tr.cell_mass.begin(), tr.cell_mass.end(), nan);
        if (has_runoff_)
            std::fill(tr.cell_runoff_vol.begin(), tr.cell_runoff_vol.end(), nan);
    }
}

void ExplicitKokkosSurfaceSolver::registerHostCells(const std::vector<int>& cells) {
    router_cells_ = cells;
    host_cells_dirty_ = true;
}

void ExplicitKokkosSurfaceSolver::rebuildHostCells() {
    const int nt = mesh_->n_triangles();
    host_cells_ = router_cells_;
    host_cells_.insert(host_cells_.end(), pin_cells_host_.begin(), pin_cells_host_.end());
    host_cells_.insert(host_cells_.end(), bc_cell_host_.begin(), bc_cell_host_.end());
    host_cells_.erase(std::remove_if(host_cells_.begin(), host_cells_.end(),
                                     [nt](int c) { return c < 0 || c >= nt; }),
                      host_cells_.end());
    std::sort(host_cells_.begin(), host_cells_.end());
    host_cells_.erase(std::unique(host_cells_.begin(), host_cells_.end()), host_cells_.end());
    d_host_cells_ = devCopy("host_cells", host_cells_);
    host_cells_dirty_ = false;
    // The result packet carries the reader cells (plan S7): it follows the list whoever rebuilt it
    // (pullWindowResult, or a cell read between windows), or the next unpack overruns it.
    sizeWindowPackets();
}

void ExplicitKokkosSurfaceSolver::gatherToHost(std::vector<double>& host, const DView& view,
                                               const IView& index, int n) {
    if (d_gather_.extent(0) < static_cast<std::size_t>(n))
        d_gather_ = DView(Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string("gather")),
                          static_cast<std::size_t>(n));
    auto out = d_gather_;
    Kokkos::parallel_for(
        "gather_host_cells", Kokkos::RangePolicy<ExecSpace>(0, n),
        KOKKOS_LAMBDA(int k) { out(k) = view(index(k)); });
    Kokkos::fence();
    host.resize(static_cast<std::size_t>(n));

    // d_gather_ only grows (reader cells, then boundary slots); copy its first n entries back
    // since deep_copy refuses views of different sizes. The host array is the one that the reader sees, so it must be updated.
    hostRefresh(host, Kokkos::subview(d_gather_, std::make_pair(static_cast<std::size_t>(0),
                                                                static_cast<std::size_t>(n))));
}

void ExplicitKokkosSurfaceSolver::ensureHostCellsUnguarded(unsigned fields) {
    if (!initialized_)
        return;
    const unsigned want = fields &
                          (kHostVolume | kHostHead | kHostDepth | kHostEdgeFlux | kHostTransport) &
                          ~host_valid_ & ~host_list_valid_;
    if (!want)
        return;
    kperf::Scope performance_scope(perf_counters_);
    if (host_cells_dirty_)
        rebuildHostCells();
    const int nl = static_cast<int>(host_cells_.size());
    const auto scatter = [&](std::vector<double>& array, const DView& view) {
        gatherToHost(gather_host_, view, d_host_cells_, nl);
        for (int k = 0; k < nl; ++k)
            array[static_cast<std::size_t>(host_cells_[static_cast<std::size_t>(k)])] =
                gather_host_[static_cast<std::size_t>(k)];
    };
    if (nl > 0) {
        if (want & kHostVolume)
            scatter(state_->volume, d_volume_);
        if (want & kHostHead)
            scatter(state_->head, d_head_);
        if (want & kHostDepth)
            scatter(state_->depth, d_depth_);
    }
    if (want & kHostEdgeFlux) {
        const int nbc = static_cast<int>(bc_slot_host_.size());
        if (nbc > 0) {
            materializeEdgeFlux();
            gatherToHost(gather_host_, d_edge_flux_, d_bc_slot_, nbc);
            for (int k = 0; k < nbc; ++k)
                state_->edge_flux[static_cast<std::size_t>(
                    bc_slot_host_[static_cast<std::size_t>(k)])] =
                    gather_host_[static_cast<std::size_t>(k)];
        }
    }
    // Plan R1.1: the species masses and the runoff volumes at the registered cells (the outfall
    // exchange edits them at the pinned cells every routing step).
    if ((want & kHostMass) && species_ && nl > 0) {
        const std::size_t ns = static_cast<std::size_t>(ns_);
        const std::size_t nt = static_cast<std::size_t>(mesh_->n_triangles());
        const std::size_t nl_sz = static_cast<std::size_t>(nl);
        const std::size_t total = ns * nl_sz;
        if (d_gather_.extent(0) < total)
            d_gather_ = DView(Kokkos::view_alloc(Kokkos::WithoutInitializing, "gather"), total);
        auto out = d_gather_, mass = d_cmass_;
        auto cells = d_host_cells_;
        Kokkos::parallel_for(
            "gather_mass", Kokkos::RangePolicy<ExecSpace>(0, static_cast<int>(total)),
            KOKKOS_LAMBDA(int j) {
                const std::size_t r = static_cast<std::size_t>(j) / nl_sz;
                const std::size_t k = static_cast<std::size_t>(j) % nl_sz;
                out(j) = mass(r * nt + static_cast<std::size_t>(cells(static_cast<int>(k))));
            });
        Kokkos::fence();
        gather_host_.resize(total);
        hostRefresh(gather_host_,
                    Kokkos::subview(d_gather_, std::make_pair(0, static_cast<int>(total))));
        auto& cm = state_->transport.cell_mass;
        for (std::size_t r = 0; r < ns; ++r)
            for (std::size_t k = 0; k < nl_sz; ++k)
                cm[r * nt + static_cast<std::size_t>(host_cells_[k])] = gather_host_[r * nl_sz + k];
    }
    if ((want & kHostRunoff) && species_ && has_runoff_ && nl > 0) {
        gatherToHost(gather_host_, d_runoff_, d_host_cells_, nl);
        auto& rv = state_->transport.cell_runoff_vol;
        for (int k = 0; k < nl; ++k)
            rv[static_cast<std::size_t>(host_cells_[static_cast<std::size_t>(k)])] =
                gather_host_[static_cast<std::size_t>(k)];
    }
    host_list_valid_ |= want;
}

void ExplicitKokkosSurfaceSolver::pinExternalSourceCells(const std::vector<int>& cells) {
    kperf::Scope performance_scope(perf_counters_);
    if (!initialized_)
        return;
    const int nt = mesh_->n_triangles();
    for (const int c : cells)
        if (c < 0 || c >= nt)
            throw std::out_of_range("pinExternalSourceCells: cell outside the mesh");
    auto pin = Kokkos::create_mirror_view_and_copy(Kokkos::HostSpace(), d_pin_t0_);
    for (const int c : cells)
        pin(c) = 1;
    Kokkos::deep_copy(d_pin_t0_, pin);
    // The list syncPinnedVolumes uploads: every pinned cell so far, ascending and unique.
    pin_cells_host_.insert(pin_cells_host_.end(), cells.begin(), cells.end());
    std::sort(pin_cells_host_.begin(), pin_cells_host_.end());
    pin_cells_host_.erase(std::unique(pin_cells_host_.begin(), pin_cells_host_.end()),
                          pin_cells_host_.end());
    const std::size_t np = pin_cells_host_.size();
    d_pin_cells_ = devCopy("pin_cells", pin_cells_host_);
    pin_stride_ = 3 + (species_ ? ns_ + 1 : 0); // + the species masses and a runoff slot (R1.1)
    d_pin_pack_ = DView("pin_pack", static_cast<std::size_t>(pin_stride_) * np);
    pin_pack_host_.assign(static_cast<std::size_t>(pin_stride_) * np, 0.0);
    host_cells_dirty_ = true; // the pinned cells belong to the reader cell list (plan S4)
#ifdef OPENSWMM_ENABLE_METAL_FACES
    window_static_stale_ = true;
#endif
    cycles_since_rebuild_ = 1000;
    accumulators_pending_ = true; // unknown after a restart: the next settle sweeps
}

void ExplicitKokkosSurfaceSolver::finalize() {
    kperf::Scope performance_scope(perf_counters_);
    if (!initialized_)
        return;
    ensureHost(kHostAll); // the end-of-run readers take everything from the host arrays
    kperf::dump();
    // The same end-of-run diagnostics as the serial marcher.
    if (n_wall_drag_ > 0)
        std::fprintf(
            stderr, "[openswmm 2D] quadratic wall drag: %d faces, energy removed/rho=%.17g m5/s2\n",
            n_wall_drag_, wall_drag_energy_);
    if (opts_ && opts_->turbulence != Turbulence2D::NONE)
        std::fprintf(stderr,
                     "[openswmm 2D] %s mixing: %llu substeps, %llu retries, "
                     "last diffusion bound %.17g s.\n",
                     turbulenceName(opts_->turbulence), ph_substeps_, ph_retries_, ph_last_limit_);
    // fireBc and fireExchange stay serial inside a run or group, so their
    // device latency follows the longest one rather than the mesh size.
    if (perf::enabled())
        std::fprintf(stderr,
                     "[PERF-2D-KOKKOS-SERIAL] bc_edges=%zu bc_runs=%d bc_run_max=%d "
                     "exchange_points=%zu exchange_groups=%d exchange_group_max=%d\n",
                     bc_cell_host_.size(), n_bc_runs_, bc_run_max_, exch_host_.size(), n_cp_groups_,
                     cp_group_max_);
    if (!telemetry_path_.empty() && !telemetry_.empty()) {
        if (std::FILE* f = openswmm::io::fopen_utf8(telemetry_path_, "w")) {
            std::fprintf(f, "t_s,active_cells,active_frac\n");
            const double nt = std::max(1, mesh_ ? mesh_->n_triangles() : 1);
            for (const auto& [t, n] : telemetry_)
                std::fprintf(f, "%.3f,%d,%.6f\n", t, n, n / nt);
            std::fclose(f);
        }
    }
    telemetry_.clear();
#ifdef OPENSWMM_ENABLE_METAL_FACES
    metal_faces_.reset();
    metal_swe_.reset();
    metal_window_.reset();
#endif
    initialized_ = false;
}

bool ExplicitKokkosSurfaceSolver::windowAligned() const noexcept {
    // The serial predicate (ExplicitInertialSolver::windowAligned) less the configurations a
    // plugin never serves (a coupled aquifer, the common source stage, channel ground), plus the
    // Metal face offload, which the aligned cycle would send about six times the requests of
    // the tail (X3 plan R14): there the switch keeps the global tail.
    bool metal_faces = false;
#ifdef OPENSWMM_ENABLE_METAL_FACES
    metal_faces = metal_faces_ != nullptr || metal_swe_ != nullptr;
#endif
    return lts_window_align_ && !second_order_ && !physics_ && K_ > 1 && !metal_faces;
}

ISurfaceSolver::RunStats ExplicitKokkosSurfaceSolver::run_stats() const noexcept {
    RunStats s;
    s.nsteps = substeps_run_;
    s.nrhs = face_passes_;
    s.last_h = last_dt_;
    s.align_cliffs = align_cliffs_;
    if (opts_ && opts_->turbulence != Turbulence2D::NONE) {
        s.mixing_substeps = static_cast<long>(ph_substeps_);
        s.mixing_retries = static_cast<long>(ph_retries_);
    }
    if (!telemetry_.empty() && mesh_ && mesh_->n_triangles() > 0) {
        const double nt = static_cast<double>(mesh_->n_triangles());
        double mn = 1.0e30, mx = -1.0e30, sum = 0.0;
        for (const auto& [t, n] : telemetry_) {
            const double frac = n / nt;
            mn = std::min(mn, frac);
            mx = std::max(mx, frac);
            sum += frac;
        }
        s.active_frac_min = mn;
        s.active_frac_max = mx;
        s.active_frac_mean = sum / static_cast<double>(telemetry_.size());
    }
    s.n_tiers = K_;
    for (int k = 0; k < s.n_tiers; ++k)
        s.tier_cells[k] = tier_occupancy_[static_cast<std::size_t>(k)];
    return s;
}

#ifdef OPENSWMM_ENABLE_METAL_FACES
void ExplicitKokkosSurfaceSolver::fillWindowScope(metal::WindowInit& init) const {
    init.momentum = swe_         ? mw::WindowMomentum::full_swe
                    : diffusive_ ? mw::WindowMomentum::diffusive_wave
                                 : mw::WindowMomentum::local_inertial;
    init.order = second_order_ ? 2u : 1u;
    init.tiers = static_cast<std::uint32_t>(K_);
    init.features = (species_ ? mw::feature_species : 0u) |
                    (physics_ ? mw::feature_momentum_physics : 0u) |
                    (opts_->advection ? mw::feature_advection : 0u) |
                    (state_->heat.enabled ? mw::feature_heat : 0u) |
                    (state_->node_lid_sealed ? mw::feature_sealed_lids : 0u);
}

std::vector<char> ExplicitKokkosSurfaceSolver::packWindowInit() const {
    const MeshData& m = *mesh_;
    const int nt = m.n_triangles();
    const std::size_t unt = static_cast<std::size_t>(nt);
    const auto& cz = m.tri_cz;
    WindowMessage msg;
    std::vector<double> vz(4 * unt, 0.0), qz(6 * unt, 0.0), qa(2 * unt, 0.0);
    std::vector<int> nv(unt);
    for (std::size_t i = 0; i < unt; ++i) {
        nv[i] = m.cell_nv[i];
        for (int k = 0; k < std::min(nv[i], kMaxCellVerts); ++k)
            vz[4 * i + k] = m.vz[static_cast<std::size_t>(m.cell_v[4 * i + k])] - cz[i];
        if (has_quads_ && nv[i] == 4) {
            for (int k = 0; k < 6; ++k)
                qz[6 * i + k] = m.quad_vfr_z[6 * i + k] - cz[i];
            qa[2 * i] = m.quad_vfr_a[2 * i];
            qa[2 * i + 1] = m.quad_vfr_a[2 * i + 1];
        }
    }
    msg.array("cell_area", m.tri_area);
    msg.array("cell_vertex_z", vz);
    msg.array("cell_quad_z", qz);
    msg.array("cell_quad_a", qa);
    msg.array("cell_nv", nv);
    msg.array("cell_lpos", edges_.cell_lpos);
    msg.array("cell_manning_n", m.mannings_n);
    const int ne = edges_.ne;
    std::vector<double> dz(static_cast<std::size_t>(ne));
    for (int e = 0; e < ne; ++e)
        dz[e] =
            cz[static_cast<std::size_t>(edges_.cR[e])] - cz[static_cast<std::size_t>(edges_.cL[e])];
    msg.array("face_cl", edges_.cL);
    msg.array("face_cr", edges_.cR);
    msg.array("face_xi", edges_.xi);
    msg.array("face_nx", edges_.nx);
    msg.array("face_ny", edges_.ny);
    msg.array("face_dz", dz);
    msg.array("face_skew", edges_.skew);
    msg.array("face_inv_dx", edges_.inv_dx_normal);
    msg.array("cell_ptr", edges_.cell_ptr);
    msg.array("cell_edge", edges_.cell_edge);
    msg.array("cell_sign", std::vector<double>(edges_.cell_sign.begin(), edges_.cell_sign.end()));
    msg.array("slot_length", m.edge_length);
    msg.array("slot_nx", m.edge_nx);
    msg.array("slot_ny", m.edge_ny);
    const std::vector<double> wall_ptr = hostValues(d_wall_ptr_),
                              wall_slot = hostValues(d_wall_slot_);
    msg.array("wall_ptr", wall_ptr);
    msg.array("wall_slot", wall_slot);
    msg.array("bc_cell", bc_cell_host_);
    msg.array("bc_slot", bc_slot_host_);
    msg.array("bc_run_ptr", hostValues(d_bc_run_ptr_));

    // Coupling points, each on the datum of its cell (as WebGpuSurfaceSolver::initialize): its
    // head stencil in couplingHead2D's order of precedence, its availability stencil, and every
    // elevation relative to that datum, the differences taken here in double.
    const std::size_t np = exch_host_.size();
    std::vector<int> cell(np), node(np), law(np), eq(np), mode(np), hb(np), he(np), ab(np), ae(np);
    std::vector<int> st_cell;
    std::vector<double> cst(np, 0.0), cd(np), area(np), geo(3 * np), coef(5 * np), crown(np, 0.0);
    std::vector<double> st_w, st_dz;
    const bool vfr = opts_->cell_closure == CellClosure2D::VFR;
    const std::vector<int>* head_cells = state_->coupling_head_cells;
    for (std::size_t k = 0; k < np; ++k) {
        const CouplingPoint& cp = (*state_->node_coupling)[k];
        const int ci = cp.cell_idx, vtx = cp.vertex_idx;
        const double zp = pointDatum(cp, m);
        auto entry = [&](int t, double w, double offset) {
            st_cell.push_back(t);
            st_w.push_back(w);
            st_dz.push_back(offset);
        };
        cell[k] = ci;
        node[k] = cp.node_idx;
        law[k] = cp.law;
        eq[k] = cp.equalize ? 1 : 0;
        hb[k] = static_cast<int>(st_cell.size());
        if (ci < 0) {
            mode[k] = mw::head_cell;
        } else if (cp.head_end > cp.head_begin && head_cells) {
            mode[k] = mw::head_wet_mean_cell;
            for (int p = cp.head_begin; p < cp.head_end; ++p) {
                const int t = (*head_cells)[static_cast<std::size_t>(p)];
                entry(t, 0.0, cz[static_cast<std::size_t>(t)] - zp);
            }
        } else if (vtx < 0) {
            mode[k] = mw::head_cell;
        } else if (vfr) {
            mode[k] = mw::head_wet_mean;
            cst[k] = m.vz[static_cast<std::size_t>(vtx)] - zp;
            for (int p = m.vert_stencil_ptr[vtx]; p < m.vert_stencil_ptr[vtx + 1]; ++p) {
                const int t = m.vert_stencil_idx[p];
                entry(t, 0.0, cz[static_cast<std::size_t>(t)] - zp);
            }
        } else {
            mode[k] = mw::head_weighted;
            double c = -zp;
            for (int p = m.vert_stencil_ptr[vtx]; p < m.vert_stencil_ptr[vtx + 1]; ++p) {
                const int t = m.vert_stencil_idx[p];
                entry(t, m.vert_stencil_wt[p], 0.0);
                c += m.vert_stencil_wt[p] * cz[static_cast<std::size_t>(t)];
            }
            cst[k] = c;
        }
        he[k] = static_cast<int>(st_cell.size());
        ab[k] = he[k];
        if (vtx >= 0) {
            for (int p = m.vert_stencil_ptr[vtx]; p < m.vert_stencil_ptr[vtx + 1]; ++p)
                entry(m.vert_stencil_idx[p], 0.0, 0.0);
        } else if (ci >= 0) {
            entry(ci, 0.0, 0.0);
        }
        ae[k] = static_cast<int>(st_cell.size());
        cd[k] = cp.cd;
        area[k] = cp.area;
        geo[3 * k + 0] = cp.geo.z_crest - zp;
        geo[3 * k + 1] = cp.geo.l_weir;
        geo[3 * k + 2] = cp.geo.a_orif;
        coef[5 * k + 0] = cp.coef.c_w;
        coef[5 * k + 1] = cp.coef.c_sw;
        coef[5 * k + 2] = cp.coef.c_oi;
        coef[5 * k + 3] = cp.coef.c_oo;
        coef[5 * k + 4] = cp.coef.h_eps;
        if (state_->nodes_1d) {
            const auto ni = static_cast<std::size_t>(cp.node_idx);
            const auto& nodes = *state_->nodes_1d;
            crown[k] = (nodes.invert_elev[ni] + nodes.full_depth[ni]) * opts_->len_1d_to_2d - zp;
        }
    }
    msg.array("cp_cell", cell);
    msg.array("cp_node", node);
    msg.array("cp_law", law);
    msg.array("cp_eq", eq);
    msg.array("cp_mode", mode);
    msg.array("cp_head_b", hb);
    msg.array("cp_head_e", he);
    msg.array("cp_avail_b", ab);
    msg.array("cp_avail_e", ae);
    msg.array("cp_const", cst);
    msg.array("cp_cd", cd);
    msg.array("cp_area", area);
    msg.array("cp_geo", geo);
    msg.array("cp_coef", coef);
    msg.array("cp_crown", crown);
    msg.array("cp_group_ptr", hostValues(d_cp_group_ptr_));
    msg.array("cp_group_item", hostValues(d_cp_group_item_));
    msg.array("st_cell", st_cell);
    msg.array("st_weight", st_w);
    msg.array("st_dz", st_dz);
    msg.array("pin_t0", hostValues(d_pin_t0_));
    msg.array("conveyance", hostValues(d_conveyance_));

    mw::WindowInit init{};
    init.n_cells = static_cast<std::uint32_t>(nt);
    init.n_faces = static_cast<std::uint32_t>(ne);
    init.n_csr = static_cast<std::uint32_t>(edges_.cell_ptr[unt]);
    init.n_walls = static_cast<std::uint32_t>(wall_slot.size());
    init.n_bc_slots = static_cast<std::uint32_t>(bc_cell_host_.size());
    init.n_bc_runs = static_cast<std::uint32_t>(n_bc_runs_);
    init.n_points = static_cast<std::uint32_t>(np);
    init.n_point_groups = static_cast<std::uint32_t>(n_cp_groups_);
    init.n_stencil = static_cast<std::uint32_t>(st_cell.size());
    init.n_nodes = static_cast<std::uint32_t>(d_node_head_.extent(0));
    fillWindowScope(init);
    init.vfr_closure = vfr ? 1u : 0u;
    init.front_rebuild = front_rebuild_ ? 1u : 0u;
    init.dry_depth = opts_->dry_depth;
    init.cfl_number = opts_->cfl_number;
    init.max_timestep = opts_->max_timestep;
    init.h_move = opts_->h_move;
    init.exchange_beta = opts_->exchange_beta;
    init.vfr_min_wet_frac = opts_->vfr_min_wet_frac;
    init.len_1d_to_2d = opts_->len_1d_to_2d;
    init.vol_1d_to_2d = opts_->vol_1d_to_2d;
    return msg.finish(mw::WindowOp::init, &init, sizeof init);
}

std::vector<char> ExplicitKokkosSurfaceSolver::packWindowRequest(double t_current, double t_target,
                                                                 bool with_static) const {
    const MeshData& m = *mesh_;
    const auto& cz = m.tri_cz;
    WindowMessage msg;
    std::vector<double> eta = hostValues(d_head_);
    for (std::size_t i = 0; i < eta.size(); ++i)
        eta[i] -= cz[i];
    msg.array("volume", hostValues(d_volume_));
    msg.array("eta", eta);
    msg.array("qx", hostValues(d_qcx_));
    msg.array("qy", hostValues(d_qcy_));
    if (with_static)
        msg.array("pin_t0", hostValues(d_pin_t0_));
    msg.array("rain", hostValues(d_rain_));
    msg.array("evaporation", hostValues(d_evap_));
    msg.array("coupling", hostValues(d_coup_));
    msg.array("infiltration", hostValues(d_infil_));
    const std::size_t nbc = bc_cell_host_.size();
    std::vector<double> bc_head = hostValues(d_bc_head_);
    for (std::size_t k = 0; k < nbc; ++k)
        bc_head[k] -= cz[static_cast<std::size_t>(bc_cell_host_[k])];
    msg.array("bc_type", hostValues(d_bc_type_));
    msg.array("bc_slope", hostValues(d_bc_slope_));
    msg.array("bc_head", bc_head);
    msg.array("bc_flow", hostValues(d_bc_flow_));
    msg.array("bc_conv", nbc > 0 ? hostValues(d_bc_conv_) : std::vector<double>{});
    const std::size_t np = exch_host_.size();
    const std::vector<double> nh = hostValues(d_node_head_);
    std::vector<double> h1d(np, 0.0);
    for (std::size_t k = 0; k < np && !nh.empty(); ++k) {
        const CouplingPoint& cp = (*state_->node_coupling)[k];
        h1d[k] =
            nh[static_cast<std::size_t>(cp.node_idx)] * opts_->len_1d_to_2d - pointDatum(cp, m);
    }
    const std::vector<double> nv = hostValues(d_node_volume_), nfv = hostValues(d_node_fullvol_);
    std::vector<double> ponded(nv.size());
    for (std::size_t n = 0; n < nv.size(); ++n)
        ponded[n] = nv[n] > nfv[n] ? nv[n] - nfv[n] : 0.0;
    msg.array("cp_head_1d", h1d);
    msg.array("node_depth", hostValues(d_node_depth_));
    msg.array("node_ponded", ponded);
    msg.array("node_pond_area", hostValues(d_node_pond_area_));
    if (with_static)
        msg.array("conveyance", hostValues(d_conveyance_));
    mw::WindowRequest req{};
    req.t_current = t_current;
    req.t_target = t_target;
    req.t_last_sync = t_last_sync_;
    req.coupling_window = state_->node_pond_area_m2 ? state_->coupling_window_s : 0.0;
    req.dt0 = dt0_;
    req.cycles_since_rebuild = cycles_since_rebuild_;
    return msg.finish(mw::WindowOp::window, &req, sizeof req);
}

// The reference: this solver's own result for the window, in double, in the layout of a window
// response (WindowResult, then every kResult array in table order, count doubles each); dvolume is
// the change of the double volume over the window.
void ExplicitKokkosSurfaceSolver::dumpWindowResult(double t_target) const {
    mw::WindowResult r{};
    r.t_end = t_target;
    r.last_dt = last_dt_;
    r.dt0 = dt0_;
    r.steps = r.substeps = static_cast<std::uint64_t>(last_steps_);
    r.face_passes = static_cast<std::uint64_t>(face_passes_ - window_dump_passes0_);
    r.cycles_since_rebuild = cycles_since_rebuild_;
    r.n_active = n_active_;
    r.front_breach = front_breach_ ? 1u : 0u;
    r.bad_cell = -1;
    std::vector<double> dv = hostValues(d_volume_);
    for (std::size_t i = 0; i < dv.size(); ++i)
        dv[i] -= window_dump_v0_[i];
    const std::size_t nbc = bc_cell_host_.size();
    const std::vector<std::vector<double>> arrays = {dv,
                                                     hostValues(d_qcx_),
                                                     hostValues(d_qcy_),
                                                     hostValues(d_q_),
                                                     hostValues(d_active_),
                                                     hostValues(d_bc_accum_),
                                                     hostValues(d_exch_),
                                                     hostValues(d_bc_in_),
                                                     hostValues(d_bc_out_),
                                                     hostValues(d_bc_requested_),
                                                     hostValues(d_bc_last_flow_),
                                                     nbc > 0 ? hostValues(d_bc_last_dt_)
                                                             : std::vector<double>{},
                                                     hostValues(d_evap_applied_),
                                                     hostValues(d_infil_applied_),
                                                     hostValues(d_coupling_applied_)};
    std::vector<char> out(sizeof r);
    std::memcpy(out.data(), &r, sizeof r);
    for (const auto& a : arrays) {
        const auto* c = reinterpret_cast<const char*>(a.data());
        out.insert(out.end(), c, c + a.size() * sizeof(double));
    }
    writeFile(dumpName(window_dump_dir_, window_dump_count_, "ref"), out.data(), out.size());
    // The step sizes, for a replay at matched steps (check_metal_window.py --matched).
    writeFile(dumpName(window_dump_dir_, window_dump_count_, "dts"), window_dump_dts_.data(),
              window_dump_dts_.size() * sizeof(double));
}

std::vector<char> ExplicitKokkosSurfaceSolver::packWindowReset(bool clear_face_discharge) const {
    const auto& cz = mesh_->tri_cz;
    WindowMessage msg;
    std::vector<double> eta = hostValues(d_head_);
    for (std::size_t i = 0; i < eta.size(); ++i)
        eta[i] -= cz[i];
    msg.array("volume", hostValues(d_volume_));
    msg.array("eta", eta);
    msg.array("qx", hostValues(d_qcx_));
    msg.array("qy", hostValues(d_qcy_));
    const mw::WindowReset reset{cycles_since_rebuild_,
                                clear_face_discharge ? mw::reset_clear_face_discharge : 0u};
    return msg.finish(mw::WindowOp::reset, &reset, sizeof reset);
}

// The window on the worker (FaceProtocol.hpp). The host keeps its double state: the window's
// volume change is added in double, head and depth come from this solver's own closure, and the
// momentum, face discharge, activity and ledgers land in the views publishAndCopyBack reads.
void ExplicitKokkosSurfaceSolver::advanceWindow(double t_current, double t_target) {
    std::vector<std::vector<std::uint32_t>> out;
    const mw::WindowResult r =
        metal_window_->request(packWindowRequest(t_current, t_target, window_static_stale_), &out);
    window_static_stale_ = false;
    if (r.bad_cell >= 0)
        throw std::runtime_error("FULL_SWE pressure or momentum exceeds finite range at cell " +
                                 std::to_string(r.bad_cell));
    const auto values = [&](std::string_view name) {
        const std::uint32_t id = mw::window_array(name);
        const std::vector<std::uint32_t>& words = out[id];
        std::vector<double> v(words.size());
        for (std::size_t k = 0; k < words.size(); ++k) {
            if (mw::kWindowArrays[id].type == mw::ElementType::f32) {
                float x;
                std::memcpy(&x, &words[k], sizeof x);
                v[k] = x;
            } else {
                std::int32_t x;
                std::memcpy(&x, &words[k], sizeof x);
                v[k] = x;
            }
        }
        return v;
    };
    std::vector<double> vol(static_cast<std::size_t>(mesh_->n_triangles()));
    hostRefresh(vol, d_volume_);
    const std::vector<double> dv = values("dvolume");
    for (std::size_t i = 0; i < vol.size(); ++i) {
        // A cell the device emptied can land a rounding below zero; the closure reads it as dry.
        const double v = vol[i] + dv[i];
        vol[i] = v > 0.0 ? v : 0.0;
    }
    devRefresh(d_volume_, vol);
    reconstructAllDev();
    devRefresh(d_qcx_, values("qx_out"));
    devRefresh(d_qcy_, values("qy_out"));
    devRefresh(d_q_, values("face_q"));
    {
        const std::vector<double> active = values("active");
        auto h = Kokkos::create_mirror_view(d_active_);
        for (std::size_t i = 0; i < active.size(); ++i)
            h(i) = static_cast<int>(active[i]);
        Kokkos::deep_copy(d_active_, h);
        lists_current_ = false;
    }
    // Zeroed at each advance's start (A8): the window's own.
    devRefresh(d_bc_accum_, values("bc_accum"));
    devRefresh(d_exch_, values("exchange"));
    devRefresh(d_node_spill_asked_, values("spill_asked"));
    devRefresh(d_node_spill_withheld_, values("spill_withheld"));
    devRefresh(d_bc_last_flow_, values("bc_last_flow"));
    devRefresh(d_bc_last_dt_, values("bc_last_dt"));
    // Drained by publishAndCopyBack (or kept accumulating there when it does not drain them).
    const auto accumulate = [&](const DView& d, std::string_view name) {
        std::vector<double> v(d.extent(0));
        hostRefresh(v, d);
        const std::vector<double> add = values(name);
        for (std::size_t k = 0; k < v.size(); ++k)
            v[k] += add[k];
        devRefresh(d, v);
    };
    accumulate(d_bc_in_, "bc_in");
    accumulate(d_bc_out_, "bc_out");
    accumulate(d_bc_requested_, "bc_requested");
    accumulate(d_evap_applied_, "evap_applied");
    accumulate(d_infil_applied_, "infil_applied");
    accumulate(d_coupling_applied_, "coupling_applied");
    last_dt_ = r.last_dt;
    dt0_ = r.dt0;
    last_steps_ = static_cast<long>(r.steps);
    substeps_run_ += static_cast<long>(r.substeps);
    face_passes_ += static_cast<long>(r.face_passes);
    cycles_since_rebuild_ = r.cycles_since_rebuild;
    accumulators_pending_ = true; // the window ran elsewhere: the next settle sweeps
    n_active_ = r.n_active;
    front_breach_ = r.front_breach != 0;
    t_last_sync_ = t_target; // the window ends with its lazy sources or a rebuild at t_target
    // One activity sample per window (the worker does not report its rebuilds).
    telemetry_.emplace_back(t_target, n_active_);
    tier_occupancy_[0] += n_active_;
}

void ExplicitKokkosSurfaceSolver::resetWindow(bool clear_face_discharge) {
    metal_window_->request(packWindowReset(clear_face_discharge));
}
#endif

} // namespace openswmm::twoD::gpu

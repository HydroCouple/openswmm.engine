// SPDX-License-Identifier: Apache-2.0
// The Metal worker's surface window (Phase 3 of the Metal 2D program, step P3.3): one whole
// advance window of ExplicitKokkosSurfaceSolver at FULL_SWE, first order, LTS_TIERS 1, water only,
// run on the device in FP32. The kernels follow the plugin's advance (the loop, its end-of-window
// settle and lazy sources or rebuild), syncAndRebuild, refreshDt0, lazySourcesDev, fireFacesSwe,
// fireCells, fireBc and fireExchange for that configuration, kernel for kernel, with these
// changes:
// - Every decision the plugin takes on the host between kernels (rebuild or refresh, dt0, the
//   full-step test, the residue rule, the tail, the end of the window) is taken by one-work-item
//   kernels on device scalars (WindowControl). Launches after the window ended do nothing, so the
//   host submits iterations in batches and reads the control back once per batch.
// - Time is an int64 count of 2^-32 s from the window start, exact, so the full-step test and the
//   residue rule see the window's own arithmetic rather than an FP32 clock.
// - The active set is a mask (no compaction scan) and every minimum or count is an integer atomic
//   on the device (Kokkos parallel_reduce and parallel_scan are wrong on Metal across workgroups,
//   HydroCouple/kokkos#1). The CFL minimum is an atomic_min on the bits of a nonnegative float.
// - Heads are cell-local (FaceProtocol.hpp): a face adds face_dz to its right cell's eta, and a
//   coupling point works on the datum of its cell.
// - Each cell's volume change over the window and every ledger are exact sums: each increment the
//   plugin books is rounded once to an integer number of depth units (2^-40 m) of the cell it
//   applies to and added as an int64, the idea of WebGpuKernels.hpp's integer water. Units of the
//   cell's depth rather than of volume keep the resolution in step with the cell: in 2^-30 m3 a
//   0.02 m2 laboratory cell resolved 4.7e-8 m per increment, and a thin front's small steps
//   rounded to nothing (P3.4, Rubinato S4_6). The host adds the window's change to its double
//   volume, and its ledgers agree with it. A compensated (Kahan)
//   FP32 sum would not do: the AdaptiveCpp Metal JIT compiles with fast math and folds the
//   compensation away (P3.3 probe, 2026-11-29). The FP32 volume the device steps with is not
//   returned.
// - The settles the plugin runs at K = 1 move nothing (inventory 5.6) and are not run; the tier
//   pull-down does nothing at K = 1 and is not run either.
// Each kernel takes one pointer to the window's struct, which lives in shared memory
// (FaceWorker.cpp): AdaptiveCpp expands a struct passed by value into one kernel argument per
// field, and on Metal more than six arguments cost an argument encoder and an argument buffer on
// every launch (P3.6: about 100 us of CPU each). The kernels run on an in-order queue with
// AdaptiveCpp's coarse-grained events.
#pragma once
#include <Kokkos_Core.hpp>
#include <cstdint>
#include <cstring>

#include "../KokkosSourceKernels.hpp"
#include "../../coupling/ExchangeLaw.hpp"
#include "../../coupling/PondModel.hpp"
#include "../../solver/InertialKernels.hpp"
#include "../../solver/SweKernels.hpp"

namespace openswmm::twoD::metal::window {

using Space = Kokkos::SYCL;
using Mem = Space::memory_space;

/// Window clock: one tick is 2^-32 s.
inline constexpr float kTickSeconds = 0x1p-32f;
inline constexpr float kTicksPerSecond = 0x1p32f;
/// Active-set and tier rebuild cadence in steps, and the halo rings (== the plugin's).
inline constexpr int kRebuildEveryCycles = 4;
inline constexpr int kFrontHaloRings = 5;
inline constexpr float kNoDt = 1.0e30f;

enum Phase : std::int32_t {
    loop = 0,      // stepping toward t_target
    end = 1,       // the loop ended: the next iteration settles the window's end
    finishing = 2, // this iteration runs the end-of-window lazy sources or rebuild
    finished = 3,
};

/// Device scalars of one window. The host sets them before the first iteration and reads them
/// after each batch.
struct WindowControl {
    std::int64_t t, t_target, sync; // ticks from the window start; sync = t_last_sync once set
    std::int64_t tr;                // the time of this iteration's lazy sources and rebuild
    std::uint64_t steps, face_passes;
    float dt0, dt, last_dt, lazy_base, dt_lazy, eq_window;
    std::int32_t phase, cycles, front_breach, n_active, n_faces_on, sync_set;
    std::int32_t rebuild, refresh, lazy, step;
    std::int32_t n_seed, n_active_new, n_faces_new, dt_bits, fresh_bits, bad_pending, bad;
};

/// Everything the kernels touch, by raw device pointer.
struct Window {
    int nc = 0, nf = 0, nruns = 0, ngroups = 0;
    float dry = 0, cfl = 0, dt_max = 0, beta = 0, beta3 = 0, beta4 = 0, mwf = 0;
    float len12 = 0, vol12 = 0, h_on = 0, h_off = 0;
    int vfr = 0, front = 0;
    // Static (init).
    const float *area, *vz, *qz, *qa, *lpos, *mann;
    const int* nv;
    const int *cl, *cr;
    const float *xi, *nx, *ny, *dz;
    const float *skew, *inv_dx; // #481: the face's chord skewness and 1 / centroid distance
    const int *cptr, *cedge;
    const float* csign;
    const float *slen, *snx, *sny;
    const int *wptr, *wslot;
    const int *bc_cell, *bc_slot, *bc_run;
    const int *cp_cell, *cp_node, *cp_law, *cp_eq, *cp_mode, *cp_hb, *cp_he, *cp_ab, *cp_ae;
    const float *cp_const, *cp_cd, *cp_area, *cp_geo, *cp_coef, *cp_crown;
    const int *g_ptr, *g_item, *st_cell;
    const float *st_w, *st_dz;
    // Per window.
    const float *rain, *evap, *coup, *infil;
    const int* bc_type;
    const float *bc_slope, *bc_head, *bc_flow, *bc_conv;
    const float *h1d, *nd, *ponded, *pond_area, *conv;
    const int* pin;
    // Replay only (FaceProtocol.hpp step_dt): forced = 1 takes these n_forced step sizes.
    const float* forced_dt;
    int forced, n_forced;
    // State: the uploaded volume, eta and momentum arrays are stepped in place.
    float *vol, *eta, *h, *qx, *qy;
    int *active, *seed, *frontier;
    float *q, *faccL, *faccR, *fmxL, *fmxR, *fmyL, *fmyR;
    // Window sums in depth units (kUnitsPerMeter) of their cell (a boundary slot's and a point's:
    // its cell's), and the boundary values that persist across windows.
    std::int64_t *dv, *evap_app, *infil_app, *coup_app, *bc_accum, *bc_in, *bc_out, *bc_req, *exch;
    float *bc_last_flow, *bc_last_dt, *drawn;
    // Per point: the exchange rate the law gave on the surface the step's faces read.
    float* cp_q;
    // A cell with boundary edges: its run (-1 without one), and per run the state its step began
    // with (eta, h, qx, qy) and the momentum its sides booked (x, y).
    int* open_run;
    float* open;
    float *spill_asked, *spill_withheld; // #357: per node, m3 over the window
    WindowControl* c;
};

KOKKOS_INLINE_FUNCTION std::int32_t floatBits(float x) {
    std::int32_t b;
    std::memcpy(&b, &x, sizeof b);
    return b;
}
KOKKOS_INLINE_FUNCTION float bitsFloat(std::int32_t b) {
    float x;
    std::memcpy(&x, &b, sizeof x);
    return x;
}
/// Volume units of the window sums: 2^30 per m3 (WebGpuKernels.hpp's unit).
inline constexpr float kUnitsPerMeter = 0x1p40f;
/// The volume x of a cell of area `area`, rounded once to whole depth units. Every increment is
/// converted once, and the same integer goes to the volume change and to its ledger, so the two
/// agree exactly whatever the compiler does with the FP32 expressions.
KOKKOS_INLINE_FUNCTION std::int64_t units(float x, float area) {
    return static_cast<std::int64_t>(Kokkos::round(x / area * kUnitsPerMeter));
}
/// The plugin's CellClosure::etaDepth in the cell's frame.
KOKKOS_INLINE_FUNCTION void close(const Window& w, int i) {
    float e, d;
    if (w.vfr && w.nv[i] == 4)
        inertial::etaDepthQuadScalar<float>(w.area[i], 0.0f, &w.qz[6 * i], w.qa[2 * i],
                                            w.qa[2 * i + 1], true, w.mwf, w.vol[i], e, d);
    else
        inertial::etaDepthScalar<float>(w.area[i], 0.0f, w.vz[4 * i], w.vz[4 * i + 1],
                                        w.vz[4 * i + 2], w.vfr != 0, w.mwf, w.vol[i], e, d);
    w.eta[i] = e;
    w.h[i] = d;
}
/// Books a source budget applied to the volume it was given: its ledgers, and the water it added
/// in units, from its booked parts (so the change agrees with the ledgers to the rounding of each
/// part, not of the volume).
KOKKOS_INLINE_FUNCTION std::int64_t bookSources(const Window& w, int i,
                                                const gpu::SourceBudgetT<float>& b, float given) {
    const float A = w.area[i];
    const std::int64_t coupling = units(b.coupling, A), evaporation = units(b.evaporation, A);
    const std::int64_t infiltration = units(b.infiltration, A); // infil_app is a depth
    w.infil_app[i] += infiltration;
    w.coup_app[i] += coupling;
    w.evap_app[i] += evaporation;
    if (!b.applied)
        return 0;
    if (b.volume == 0.0f)
        return units(-given, A);
    return units(b.rain, A) + coupling - infiltration - evaporation;
}
KOKKOS_INLINE_FUNCTION int neighbor(const Window& w, int i, int p) {
    const int e = w.cedge[p];
    return w.cl[e] == i ? w.cr[e] : w.cl[e];
}

// FP32 twins of the plugin's device orifice helpers (ExplicitKokkosSurfaceSolver.cpp
// devOrificePhi, devOrificeFlow, devEffectiveArea, devWetRamp): the same operations in order.
inline constexpr float kOrificeHEps = 0.02f;
KOKKOS_INLINE_FUNCTION float orificePhi(float a) {
    if (a >= kOrificeHEps)
        return Kokkos::sqrt(a);
    const float inv_sqrt_e = 1.0f / Kokkos::sqrt(kOrificeHEps);
    return (1.5f * inv_sqrt_e) * a - (0.5f * inv_sqrt_e / kOrificeHEps) * a * a;
}
KOKKOS_INLINE_FUNCTION float orificeFlow(float dh, float cd, float area) {
    const float a = Kokkos::fabs(dh);
    if (a < 1.0e-12f)
        return 0.0f;
    const float sign = (dh > 0.0f) ? 1.0f : -1.0f;
    return sign * cd * area * Kokkos::sqrt(2.0f * float(inertial::kGravity)) * orificePhi(a);
}
KOKKOS_INLINE_FUNCTION float effectiveArea(float h_max, float z_ground, float a_inlet,
                                           float a_manhole) {
    if (h_max < z_ground)
        return a_inlet;
    const float d_trans = 0.05f;
    const float frac = (h_max - z_ground) / d_trans < 1.0f ? (h_max - z_ground) / d_trans : 1.0f;
    return a_inlet + frac * (a_manhole - a_inlet);
}
KOKKOS_INLINE_FUNCTION float wetRamp(float d, float dry) {
    float t = d / dry;
    t = (t < 0.0f) ? 0.0f : (t > 1.0f ? 1.0f : t);
    return t * t * (3.0f - 2.0f * t);
}

template <class Body> void cells(const Space& sp, const char* name, int n, const Body& body) {
    if (n > 0)
        Kokkos::parallel_for(name, Kokkos::RangePolicy<Space>(sp, 0, n), body);
}
template <class Body> void single(const Space& sp, const char* name, const Body& body) {
    Kokkos::parallel_for(
        name, Kokkos::RangePolicy<Space>(sp, 0, 1), KOKKOS_LAMBDA(int) { body(); });
}

/// One iteration of the plugin's window loop: the rebuild or the dt0 refresh, then at most one
/// step (faces, cells, boundary runs, exchange), or the window's end. wp points to the window in
/// shared memory; the host reads only its sizes.
inline void iterate(const Space& sp, const Window* wp) {
    single(
        sp, "window_begin", KOKKOS_LAMBDA() {
            const Window& w = *wp;
            WindowControl& c = *w.c;
            c.rebuild = c.refresh = c.lazy = c.step = 0;
            if (c.phase == finished)
                return;
            if (c.phase == loop && c.t >= c.t_target)
                c.phase = end;
            if (c.phase == loop) {
                c.tr = c.t;
                if (c.cycles >= kRebuildEveryCycles || (c.front_breach && c.cycles > 0)) {
                    c.rebuild = 1;
                    c.cycles = 0;
                } else {
                    c.refresh = c.n_active != 0;
                }
            } else {
                // cycles_since_rebuild_ = cycles; then, if t_target > t_last_sync_, the rebuild or
                // the lazy sources at t_target.
                c.tr = c.t_target;
                if (!c.sync_set || c.t_target > c.sync) {
                    if (c.cycles >= kRebuildEveryCycles) {
                        c.rebuild = 1;
                        c.cycles = 0;
                    } else {
                        c.lazy = 1;
                    }
                }
                c.phase = finishing;
            }
            if (c.rebuild || c.lazy) {
                // syncAndRebuild runs lazySourcesDev(t) first; it returns early (and keeps
                // t_last_sync_) when no time passed.
                const float dt_lazy = c.sync_set ? float(c.tr - c.sync) * kTickSeconds
                                                 : c.lazy_base + float(c.tr) * kTickSeconds;
                c.lazy = dt_lazy > 0.0f;
                if (c.lazy) {
                    c.dt_lazy = dt_lazy;
                    c.sync = c.tr;
                    c.sync_set = 1;
                }
            }
            if (c.rebuild) {
                c.n_seed = c.n_active_new = c.n_faces_new = 0;
                c.dt_bits = floatBits(kNoDt);
                if (w.front)
                    c.front_breach = 0;
            }
            c.fresh_bits = floatBits(kNoDt);
            c.bad_pending = w.nc;
        });
    cells(
        sp, "window_lazy", wp->nc, KOKKOS_LAMBDA(int i) {
            const Window& w = *wp;
            const WindowControl& c = *w.c;
            if (!c.lazy || w.active[i])
                return;
            const auto b = gpu::sourceBudget<float>(w.vol[i], w.h[i], w.area[i], c.dt_lazy, w.dry,
                                                    w.rain[i], w.coup[i], w.infil[i], w.evap[i]);
            if (!b.applied)
                return;
            w.dv[i] += bookSources(w, i, b, w.vol[i]);
            w.vol[i] = b.volume;
            close(w, i);
        });
    cells(
        sp, "window_seed", wp->nc, KOKKOS_LAMBDA(int i) {
            const Window& w = *wp;
            WindowControl& c = *w.c;
            if (!c.rebuild)
                return;
            const float thresh = w.active[i] ? w.h_off : w.h_on;
            const int s = (w.h[i] >= thresh || w.coup[i] != 0.0f || w.pin[i]) ? 1 : 0;
            w.seed[i] = s;
            if (s)
                Kokkos::atomic_add(&c.n_seed, 1);
        });
    cells(
        sp, "window_halo", wp->nc, KOKKOS_LAMBDA(int i) {
            const Window& w = *wp;
            if (!w.c->rebuild)
                return;
            int on = w.seed[i];
            for (int p = w.cptr[i]; p < w.cptr[i + 1] && !on; ++p)
                on = w.seed[neighbor(w, i, p)];
            w.active[i] = on;
        });
    // FRONT_REBUILD rings 1..kFrontHaloRings-1 (Jacobi): ring r grows the set by one ring,
    // ping-ponging between the active mask and the seed scratch so the last ring lands in active.
    for (int ring = 1; ring < kFrontHaloRings; ++ring) {
        const bool to_seed = ring % 2 == 1;
        cells(
            sp, "window_ring", wp->nc, KOKKOS_LAMBDA(int i) {
                const Window& w = *wp;
                const WindowControl& c = *w.c;
                if (!c.rebuild || !w.front || c.n_seed == 0 || c.n_seed == w.nc)
                    return;
                const int* src = to_seed ? w.active : w.seed;
                int* dst = to_seed ? w.seed : w.active;
                int on = src[i];
                for (int p = w.cptr[i]; p < w.cptr[i + 1] && !on; ++p)
                    on = src[neighbor(w, i, p)];
                dst[i] = on;
            });
    }
    cells(
        sp, "window_frontier", wp->nc, KOKKOS_LAMBDA(int i) {
            const Window& w = *wp;
            if (!w.c->rebuild || !w.front)
                return;
            int f = 0;
            if (w.active[i])
                for (int p = w.cptr[i]; p < w.cptr[i + 1] && !f; ++p)
                    f = w.active[neighbor(w, i, p)] ? 0 : 1;
            w.frontier[i] = f;
        });
    cells(
        sp, "window_face_mask", wp->nf, KOKKOS_LAMBDA(int e) {
            const Window& w = *wp;
            WindowControl& c = *w.c;
            if (!c.rebuild)
                return;
            if (w.active[w.cl[e]] && w.active[w.cr[e]])
                Kokkos::atomic_add(&c.n_faces_new, 1);
            else
                w.q[e] = 0.0f;
        });
    cells(
        sp, "window_cfl", wp->nc, KOKKOS_LAMBDA(int i) {
            const Window& w = *wp;
            WindowControl& c = *w.c;
            if (!w.active[i])
                return;
            const float h = w.h[i], qx = w.qx[i], qy = w.qy[i];
            if (c.rebuild || c.refresh) {
                float dt = kNoDt;
                if (h > w.dry) {
                    const float speed = (h > 1.0e-6f) ? inertial::qMagnitude(qx, qy) / h : 0.0f;
                    dt = inertial::cellCflDt(w.cfl, w.lpos[i], h, speed);
                }
                if (c.rebuild) {
                    // An active dry cell contributes MAX_TIMESTEP (== cfl_min).
                    Kokkos::atomic_min(&c.dt_bits, floatBits(dt < w.dt_max ? dt : w.dt_max));
                    Kokkos::atomic_add(&c.n_active_new, 1);
                } else if (h > w.dry) {
                    Kokkos::atomic_min(&c.fresh_bits, floatBits(dt));
                }
            }
            // swe_range: the plugin refuses a step before booking any face.
            constexpr float g = float(swe::kGravity);
            if (c.phase != loop)
                return;
            if (!(h >= 0.0f) || !Kokkos::isfinite(w.eta[i]) || !Kokkos::isfinite(qx) ||
                !Kokkos::isfinite(qy) || !Kokkos::isfinite(0.5f * g * h * h) ||
                (h > w.dry && !Kokkos::isfinite((qx / h) * qx + (qy / h) * qy)))
                Kokkos::atomic_min(&c.bad_pending, i);
        });
    single(
        sp, "window_decide", KOKKOS_LAMBDA() {
            const Window& w = *wp;
            WindowControl& c = *w.c;
            if (c.rebuild) {
                const float mn = bitsFloat(c.dt_bits);
                c.dt0 = (mn >= kNoDt) ? w.dt_max : mn;
                c.n_active = c.n_active_new;
                c.n_faces_on = c.n_faces_new;
            } else if (c.refresh) {
                const float fresh = bitsFloat(c.fresh_bits);
                if (fresh < c.dt0)
                    c.dt0 = fresh;
            }
            if (c.phase == finishing) {
                c.phase = finished;
                return;
            }
            if (c.phase != loop)
                return;
            const std::int64_t remaining = c.t_target - c.t;
            if (c.n_active == 0) {
                c.t = c.t_target;
                c.last_dt = float(remaining) * kTickSeconds;
                c.cycles = kRebuildEveryCycles;
                c.phase = end;
                return;
            }
            const std::int64_t dt0_ticks = static_cast<std::int64_t>(c.dt0 * kTicksPerSecond);
            int step = 0;
            if (w.forced) {
                // Replay at matched steps: the plugin's k-th step size; its last one lands at
                // t_target. The rebuild cadence, the masks and every kernel stay as they are.
                const std::uint64_t k = c.steps;
                if (k < static_cast<std::uint64_t>(w.n_forced)) {
                    c.dt = w.forced_dt[k];
                    c.last_dt = c.dt;
                    step = 1;
                    if (k + 1 == static_cast<std::uint64_t>(w.n_forced)) {
                        c.t = c.t_target;
                        c.phase = end;
                    } else {
                        c.t += static_cast<std::int64_t>(Kokkos::round(c.dt * kTicksPerSecond));
                    }
                } else {
                    c.t = c.t_target;
                    c.phase = end;
                }
            } else if (dt0_ticks <= remaining) {
                c.dt = float(dt0_ticks) * kTickSeconds;
                c.t += dt0_ticks;
                c.last_dt = c.dt0;
                step = 1;
            } else if (remaining <= dt0_ticks / 1000000000) {
                // Sub-ulp residue of the landing (remaining <= dt0 * 1e-9): no physics.
                c.t = c.t_target;
                c.phase = end;
            } else {
                // The tail: at K = 1 always one step of the whole remaining span.
                c.dt = float(remaining) * kTickSeconds;
                c.last_dt = c.dt;
                c.t = c.t_target;
                c.phase = end;
                step = 1;
            }
            if (step && c.n_faces_on > 0 && c.bad_pending < w.nc) {
                c.bad = c.bad_pending;
                c.phase = finished;
                return;
            }
            if (step) {
                ++c.cycles;
                ++c.steps;
                c.face_passes += static_cast<std::uint64_t>(c.n_faces_on);
                c.step = 1;
            }
        });
    cells(
        sp, "window_faces", wp->nf, KOKKOS_LAMBDA(int e) {
            const Window& w = *wp;
            const WindowControl& c = *w.c;
            const int a = w.cl[e], b = w.cr[e];
            if (!c.step || !w.active[a] || !w.active[b])
                return;
            const float dt = c.dt;
            swe::FaceFluxT<float> F;
            float cLx, cLy, cRx, cRy;
            if (!swe::faceFlux<float>(w.eta[a], w.h[a], w.qx[a], w.qy[a], w.dz[e] + w.eta[b],
                                      w.h[b], w.qx[b], w.qy[b], w.nx[e], w.ny[e], w.dry, F, cLx,
                                      cLy, cRx, cRy)) {
                w.q[e] = 0.0f;
                return;
            }
            // #481: the friction-limited discharge where bed friction is stiff (== fireFacesSwe). The
            // depth is the higher surface over the higher cell bed, in cell a's frame.
            float f_mass = F.mass;
            const float d_head = w.dz[e] + (w.eta[b] - w.eta[a]);
            const float bed_step = d_head - w.h[b]; // cell b's bed above cell a's surface
            const float hf =
                (d_head > 0.0f ? d_head : 0.0f) - (-w.h[a] > bed_step ? -w.h[a] : bed_step);
            if (F.mass != 0.0f && hf > w.dry) {
                const float ra = swe::frictionRateDepth<float>(w.qx[a], w.qy[a], w.h[a], w.mann[a]);
                const float rb = swe::frictionRateDepth<float>(w.qx[b], w.qy[b], w.h[b], w.mann[b]);
                const float rqt = ra * (w.qy[a] * w.nx[e] - w.qx[a] * w.ny[e]) +
                                  rb * (w.qy[b] * w.nx[e] - w.qx[b] * w.ny[e]);
                f_mass = swe::frictionBlendedMassFlux<float>(
                    F.mass, hf, d_head, ra + rb, w.h[a] + w.h[b], w.inv_dx[e], w.skew[e] * rqt);
            }
            const float cv = w.conv[e];
            float fh = f_mass * cv, fmx = F.mx * cv, fmy = F.my * cv;
            if (cv < 1.0f) {
                // The closed share of the edge is a wall to each side (issue #473).
                float wLx, wLy, wRx, wRy;
                swe::wallSide<float>(w.eta[a], w.h[a], w.qx[a], w.qy[a], w.nx[e], w.ny[e], w.dry,
                                     wLx, wLy);
                swe::wallSide<float>(w.eta[b], w.h[b], w.qx[b], w.qy[b], -w.nx[e], -w.ny[e], w.dry,
                                     wRx, wRy);
                cLx = cv * cLx + (1.0f - cv) * wLx;
                cLy = cv * cLy + (1.0f - cv) * wLy;
                cRx = cv * cRx + (1.0f - cv) * wRx;
                cRy = cv * cRy + (1.0f - cv) * wRy;
            }
            if (fh != 0.0f) {
                // Positivity share (refire = 1 at K = 1).
                const int exp_cell = (fh > 0.0f) ? a : b;
                const float vmax = w.vol[exp_cell] > 0.0f ? w.vol[exp_cell] : 0.0f;
                const float share = (w.nv[exp_cell] == 4) ? w.beta4 : w.beta3;
                const float budget = share * vmax;
                const float take = Kokkos::fabs(fh) * w.xi[e] * dt;
                if (take > budget) {
                    const float lam = (take > 0.0f) ? budget / take : 0.0f;
                    fh *= lam;
                    fmx *= lam;
                    fmy *= lam;
                }
            }
            w.q[e] = fh;
            const float xdt = w.xi[e] * dt;
            const float dM = fh * xdt;
            w.faccL[e] -= dM;
            w.faccR[e] += dM;
            w.fmxL[e] += (-fmx + cLx) * xdt;
            w.fmyL[e] += (-fmy + cLy) * xdt;
            w.fmxR[e] += (fmx + cRx) * xdt;
            w.fmyR[e] += (fmy + cRy) * xdt;
        });
    // The junction exchange law on the surface this step's faces read, before any cell moves
    // (== ExplicitInertialSolver::evaluateExchange, issue #357); window_exchange applies it.
    cells(
        sp, "window_exchange_law", wp->ngroups, KOKKOS_LAMBDA(int group) {
            const Window& w = *wp;
            const WindowControl& c = *w.c;
            if (!c.step)
                return;
            for (int gi = w.g_ptr[group]; gi < w.g_ptr[group + 1]; ++gi) {
                const int kk = w.g_item[gi];
                const int ci = w.cp_cell[kk];
                if (ci < 0)
                    continue;
                const int ni = w.cp_node[kk];
                // couplingHead2D in the point's frame (FaceProtocol.hpp WindowHeadMode).
                const int mode = w.cp_mode[kk];
                float h2 = w.eta[ci];
                if (mode == head_weighted) {
                    float s = 0.0f;
                    for (int p = w.cp_hb[kk]; p < w.cp_he[kk]; ++p)
                        s += w.st_w[p] * w.eta[w.st_cell[p]];
                    h2 = s + w.cp_const[kk];
                } else if (mode == head_wet_mean || mode == head_wet_mean_cell) {
                    float num = 0.0f, den = 0.0f;
                    for (int p = w.cp_hb[kk]; p < w.cp_he[kk]; ++p) {
                        const int t = w.st_cell[p];
                        const float h = w.h[t];
                        if (!(h >= w.dry))
                            continue;
                        num += h * (w.eta[t] + w.st_dz[p]);
                        den += h;
                    }
                    h2 = (den > 0.0f) ? num / den
                                      : (mode == head_wet_mean ? w.cp_const[kk] : w.eta[ci]);
                }
                const float h1 = w.h1d[kk];
                float d2 = 0.0f;
                for (int p = w.cp_ab[kk]; p < w.cp_ae[kk]; ++p)
                    d2 = w.h[w.st_cell[p]] > d2 ? w.h[w.st_cell[p]] : d2;
                const float d1 = w.nd[ni] * w.len12;
                float Q;
                if (w.cp_law[kk] == 1) {
                    exchange::GeometryT<float> g;
                    g.z_crest = w.cp_geo[3 * kk + 0];
                    g.l_weir = w.cp_geo[3 * kk + 1];
                    g.a_orif = w.cp_geo[3 * kk + 2];
                    exchange::CoefficientsT<float> co;
                    co.c_w = w.cp_coef[5 * kk + 0];
                    co.c_sw = w.cp_coef[5 * kk + 1];
                    co.c_oi = w.cp_coef[5 * kk + 2];
                    co.c_oo = w.cp_coef[5 * kk + 3];
                    co.h_eps = w.cp_coef[5 * kk + 4];
                    Q = exchange::exchange<float>(g, co, h2, h1).q;
                } else {
                    const float crown = w.cp_crown[kk];
                    const float h_max = (h1 > h2) ? h1 : h2;
                    const float a_eff =
                        effectiveArea(h_max, crown, w.cp_area[kk], w.cp_area[kk] * 2.0f);
                    Q = orificeFlow(h2 - h1, w.cp_cd[kk], a_eff);
                    const float cap_band = 0.05f;
                    float ct = (h_max - crown) / cap_band;
                    ct = (ct < 0.0f) ? 0.0f : (ct > 1.0f ? 1.0f : ct);
                    Q *= ct * ct * (3.0f - 2.0f * ct);
                }
                Q *= (Q > 0.0f) ? wetRamp(d2, w.dry) : wetRamp(d1, w.dry);
                if (w.cp_eq[kk] && c.eq_window > 0.0f) { // COUPLING_EQUALIZE
                    const float cap =
                        pond::equalizeCap<float>(h2 - h1, c.eq_window, w.pond_area[ni]);
                    Q = (Q > cap) ? cap : ((Q < -cap) ? -cap : Q);
                }
                w.cp_q[kk] = Q;
            }
        });
    cells(
        sp, "window_cells", wp->nc, KOKKOS_LAMBDA(int i) {
            const Window& w = *wp;
            WindowControl& c = *w.c;
            if (!c.step || !w.active[i])
                return;
            const float dt = c.dt;
            const float h0 = w.h[i], eta0 = w.eta[i];
            float flux = 0.0f, dmx = 0.0f, dmy = 0.0f;
            for (int p = w.cptr[i]; p < w.cptr[i + 1]; ++p) {
                const int e = w.cedge[p];
                if (w.csign[p] > 0.0f) {
                    flux += w.faccL[e];
                    dmx += w.fmxL[e];
                    dmy += w.fmyL[e];
                    w.faccL[e] = w.fmxL[e] = w.fmyL[e] = 0.0f;
                } else {
                    flux += w.faccR[e];
                    dmx += w.fmxR[e];
                    dmy += w.fmyR[e];
                    w.faccR[e] = w.fmxR[e] = w.fmyR[e] = 0.0f;
                }
            }
            const float landed = w.vol[i] + flux;
            const float given = landed > 0.0f ? landed : 0.0f;
            const auto b = gpu::sourceBudget<float>(given, h0, w.area[i], dt, w.dry, w.rain[i],
                                                    w.coup[i], w.infil[i], w.evap[i]);
            w.dv[i] += units(flux, w.area[i]) + units(given - landed, w.area[i]) +
                       bookSources(w, i, b, given);
            w.vol[i] = b.volume;
            close(w, i);
            // Momentum: A q + the face bookings + the wall pressure at the beginning state, then
            // implicit friction against the new depth. A cell with boundary edges leaves
            // that landing to window_bc, which adds their share at the same beginning state.
            if (h0 > w.dry) {
                for (int k = w.wptr[i]; k < w.wptr[i + 1]; ++k) {
                    const int slot = w.wslot[k];
                    const float nx = w.snx[slot], ny = w.sny[slot];
                    const float ux = w.qx[i] / h0, uy = w.qy[i] / h0;
                    const float un = ux * nx + uy * ny, ut = -ux * ny + uy * nx;
                    const float ug = -un * nx - ut * ny, vg = -un * ny + ut * nx;
                    swe::FaceFluxT<float> F;
                    float cLx, cLy, cRx, cRy;
                    if (swe::faceFlux<float>(eta0, h0, w.qx[i], w.qy[i], eta0, h0, h0 * ug, h0 * vg,
                                             nx, ny, w.dry, F, cLx, cLy, cRx, cRy)) {
                        const float xdt = w.slen[slot] * dt;
                        dmx += (-F.mx + cLx) * xdt;
                        dmy += (-F.my + cLy) * xdt;
                    }
                }
            }
            if (w.open_run[i] >= 0) {
                float* o = w.open + 6 * w.open_run[i];
                o[0] = eta0;
                o[1] = h0;
                o[2] = w.qx[i];
                o[3] = w.qy[i];
                o[4] = dmx;
                o[5] = dmy;
            } else {
                swe::landMomentum(w.qx[i], w.qy[i], dmx, dmy, w.area[i], w.h[i], w.mann[i], dt,
                                  w.dry);
            }
            // The wetting front reached the halo's outer ring: rebuild next cycle.
            if (w.front && w.frontier[i] && w.h[i] >= w.h_on)
                Kokkos::atomic_max(&c.front_breach, 1);
        });
    cells(
        sp, "window_bc", wp->nruns, KOKKOS_LAMBDA(int run) {
            const Window& w = *wp;
            const WindowControl& c = *w.c;
            if (!c.step)
                return;
            const float dt = c.dt;
            const int i = w.bc_cell[w.bc_run[run]];
            if (!w.active[i])
                return;
            float* o = w.open + 6 * run;
            for (int kk = w.bc_run[run]; kk < w.bc_run[run + 1]; ++kk) {
                const int idx = w.bc_slot[kk];
                const float L = w.slen[idx];
                float f = 0.0f, side_mx = 0.0f, side_my = 0.0f;
                if (L > 1.0e-12f) {
                    const auto r = swe::boundaryFlux<float>(
                        w.bc_type[kk], L, w.snx[idx], w.sny[idx], o[0], o[1], o[2], o[3], w.mann[i],
                        w.bc_slope[kk], w.bc_head[kk], w.bc_flow[kk], w.bc_conv[kk], w.dry);
                    f = r.flow;
                    side_mx = r.fmx * L * dt;
                    side_my = r.fmy * L * dt;
                    o[4] += side_mx;
                    o[5] += side_my;
                }
                w.bc_last_dt[kk] = dt;
                if (f == 0.0f)
                    continue;
                const float requested = dt * f;
                w.bc_req[kk] += units(requested, w.area[i]);
                const float v_old = w.vol[i];
                float v_new = v_old + requested;
                if (v_new < 0.0f) {
                    v_new = 0.0f; // availability floor: the momentum shrinks with the mass
                    const float lam = -v_old / requested;
                    o[4] += side_mx * (lam - 1.0f);
                    o[5] += side_my * (lam - 1.0f);
                }
                f = (v_new - v_old) / dt;
                w.bc_last_flow[kk] = f;
                if (f != 0.0f) {
                    w.vol[i] = v_new;
                    w.bc_accum[kk] += units(dt * f, w.area[i]);
                    const std::int64_t applied = units(v_new - v_old, w.area[i]);
                    if (applied > 0)
                        w.bc_in[kk] += applied;
                    else
                        w.bc_out[kk] -= applied;
                    w.dv[i] += applied;
                    close(w, i);
                }
            }
            swe::landMomentum(w.qx[i], w.qy[i], o[4], o[5], w.area[i], w.h[i], w.mann[i], dt,
                              w.dry);
        });
    cells(
        sp, "window_exchange", wp->ngroups, KOKKOS_LAMBDA(int group) {
            const Window& w = *wp;
            const WindowControl& c = *w.c;
            if (!c.step)
                return;
            const float dt = c.dt;
            for (int gi = w.g_ptr[group]; gi < w.g_ptr[group + 1]; ++gi) {
                const int kk = w.g_item[gi];
                const int ci = w.cp_cell[kk];
                if (ci < 0 || !w.active[ci])
                    continue;
                const int ni = w.cp_node[kk];
                float Q = w.cp_q[kk];
                if (Q == 0.0f)
                    continue;
                if (Q > 0.0f) { // 2D -> 1D drain: availability share
                    const float vmax = w.vol[ci] > 0.0f ? w.vol[ci] : 0.0f;
                    const float cap = w.beta * vmax / dt;
                    if (Q > cap)
                        Q = cap;
                } else { // 1D -> 2D spill: the ponded budget only
                    const float avail0 = w.ponded[ni] * w.vol12 - w.drawn[ni];
                    const float avail = (avail0 > 0.0f) ? avail0 : 0.0f;
                    const float want = -Q * dt;
                    w.spill_asked[ni] += want; // #357: asked and withheld, as the CPU books them
                    if (avail <= 0.0f) {
                        w.spill_withheld[ni] += want;
                        continue;
                    }
                    const float take = (want < avail) ? want : avail;
                    w.drawn[ni] += take;
                    w.spill_withheld[ni] += want - take;
                    Q = -take / dt;
                }
                const std::int64_t moved = units(Q * dt, w.area[ci]); // + leaves the cell
                const float v_old = w.vol[ci];
                float v = v_old - Q * dt;
                std::int64_t taken = moved;
                if (v < 0.0f) {
                    v = 0.0f;
                    taken = units(v_old, w.area[ci]);
                }
                w.vol[ci] = v;
                w.coup_app[ci] -= moved;
                w.dv[ci] -= taken;
                w.exch[kk] += moved;
                close(w, ci);
            }
        });
}

} // namespace openswmm::twoD::metal::window

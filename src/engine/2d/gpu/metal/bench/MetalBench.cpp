// SPDX-License-Identifier: Apache-2.0
// Phase 1 of the Metal whole-substep program: how fast can the device run the whole first-order
// FULL_SWE step with the state resident and no host traffic? One global step (one tier) is
//   CFL min-reduce into a device scalar -> faces (shared swe::faceFlux + positivity share, per-side
//   slots) -> cells (CSR gather, VFR closure, wall pressure, momentum, semi-implicit friction),
// the arithmetic of ExplicitKokkosSurfaceSolver::fireFacesSwe/fireCells for that configuration, in
// FP32 (Apple GPUs have no FP64). Elevations are cell-local (relative to the cell-mean bed cz), as
// the face worker subtracts a datum, so FP32 keeps millimeter heads on a mesh at 50 m.
//
//   openswmm_metal_bench <mesh.bin> [--steps N] [--warmup W] [--breakdown M]
//                        [--until T --out depth.bin]
// --until runs a validation pass instead: the host reads dt every step, clips the last step to T,
// checks the device min-reduce against a host min of the per-cell dt, and writes the depths.
#include <Kokkos_Core.hpp>
#include <sycl/sycl.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if !defined(KOKKOS_IMPL_SYCL_ADAPTIVECPP_METAL) || !defined(SYCL_EXT_ACPP_BACKEND_METAL)
#error The Metal benchmark requires Kokkos SYCL with AdaptiveCpp Metal
#endif
#define OPENSWMM_KERNEL_FN KOKKOS_INLINE_FUNCTION
#include "../../../solver/SweKernels.hpp"
#include "BenchMesh.hpp"

namespace {
namespace swe = openswmm::twoD::swe;
namespace bench = openswmm::twoD::metal::bench;
using Space = Kokkos::SYCL;
using Mem = Space::memory_space;
using FView = Kokkos::View<float*, Mem>;
using IView = Kokkos::View<int*, Mem>;
using Scalar = Kokkos::View<float, Mem>;
constexpr float kG = static_cast<float>(swe::kGravity);

// FP32 ports (benchmark only) of the double kernels the cell update calls: mesh/VfrClosure.hpp
// vfrSort3 / vfrMeanDepthFromEtaExact / vfrStageAtWetFraction / vfrEtaFromMeanDepth,
// swe::frictionUpdate and inertial::cellCflDt. Same branches and order; the Newton tolerance is
// scaled to FP32 (the double code's 1e-12 is below FP32 resolution).
constexpr float kFlatRelief = 1.0e-9f;
KOKKOS_INLINE_FUNCTION void sort3(float& z1, float& z2, float& z3) {
    if (z1 > z2) {
        const float t = z1;
        z1 = z2;
        z2 = t;
    }
    if (z2 > z3) {
        const float t = z2;
        z2 = z3;
        z3 = t;
    }
    if (z1 > z2) {
        const float t = z1;
        z1 = z2;
        z2 = t;
    }
}
KOKKOS_INLINE_FUNCTION float meanDepthExact(float z1, float z2, float z3, float eta) {
    const float zbar = (z1 + z2 + z3) / 3.0f, relief = z3 - z1;
    if (relief < kFlatRelief)
        return eta > zbar ? eta - zbar : 0.0f;
    if (eta <= z1)
        return 0.0f;
    if (eta >= z3)
        return eta - zbar;
    if (eta <= z2) {
        const float d21 = z2 - z1;
        if (d21 < kFlatRelief)
            return 0.0f;
        const float t = eta - z1;
        return t * t * t / (3.0f * d21 * relief);
    }
    const float d32 = z3 - z2, t = z3 - eta;
    return (eta - zbar) + t * t * t / (3.0f * relief * d32);
}
KOKKOS_INLINE_FUNCTION float stageAtWetFraction(float z1, float z2, float z3, float eps) {
    const float relief = z3 - z1, d21 = z2 - z1;
    if (eps <= d21 / relief)
        return z1 + Kokkos::sqrt(eps * d21 * relief);
    return z3 - Kokkos::sqrt((1.0f - eps) * relief * (z3 - z2));
}
KOKKOS_INLINE_FUNCTION float etaFromMeanDepth(float z1, float z2, float z3, float h, float eps) {
    const float zbar = (z1 + z2 + z3) / 3.0f, relief = z3 - z1;
    if (relief < kFlatRelief)
        return zbar + (h > 0.0f ? h : 0.0f);
    if (h >= z3 - zbar)
        return zbar + h;
    if (eps > 0.0f) {
        const float eta_s = stageAtWetFraction(z1, z2, z3, eps);
        const float h_s = meanDepthExact(z1, z2, z3, eta_s);
        const float hp = h > 0.0f ? h : 0.0f;
        if (hp <= h_s)
            return eta_s - (h_s - hp) / eps;
    } else if (!(h > 0.0f)) {
        return z1;
    }
    const float d21 = z2 - z1;
    if (h <= d21 * d21 / (3.0f * relief))
        return z1 + Kokkos::cbrt(3.0f * h * d21 * relief);
    if (z3 - z2 < kFlatRelief)
        return zbar + h;
    const float d32 = z3 - z2, denom = 3.0f * relief * d32;
    float lo = z2, hi = z3, eta = zbar + h;
    if (eta <= lo || eta >= hi)
        eta = 0.5f * (lo + hi);
    for (int it = 0; it < 64; ++it) {
        const float dz3 = z3 - eta;
        const float f = (eta - zbar) + dz3 * dz3 * dz3 / denom - h;
        if (f > 0.0f)
            hi = eta;
        else
            lo = eta;
        const float df = 1.0f - dz3 * dz3 / (relief * d32);
        float next = df > 1.0e-12f ? eta - f / df : 0.5f * (lo + hi);
        if (next <= lo || next >= hi)
            next = 0.5f * (lo + hi);
        if (Kokkos::fabs(next - eta) < 1.0e-6f * (1.0f + relief))
            return next;
        eta = next;
    }
    return eta;
}
KOKKOS_INLINE_FUNCTION void friction(float& qx, float& qy, float h, float n, float dt) {
    if (!(h > 0.0f)) {
        qx = qy = 0.0f;
        return;
    }
    const float qm = Kokkos::sqrt(qx * qx + qy * qy);
    if (qm == 0.0f)
        return;
    const float den = 1.0f + kG * dt * n * n * qm / (h * h * Kokkos::cbrt(h));
    qx /= den;
    qy /= den;
}

struct Device {
    int n = 0, nf = 0;
    float dry = 0, cfl = 0, dt_max = 0, beta3 = 0, beta4 = 0, mwf = 0;
    FView area, inv_area, z1, z2, z3, manning, lpos, vol, h, eta, qx, qy, dtcell;
    IView nv, csr_ptr, csr_face, csr_side, wall_ptr, cL, cR;
    FView nx, ny, len, dcz, wnx, wny, wlen, mL, mR, mxL, mxR, myL, myR;
    // The CFL minimum, as the bits of a nonnegative float (they order like the floats), in two
    // slots: step k reduces into slot k&1 by atomic min and its cell kernel resets the other
    // slot for step k+1. Kokkos parallel_reduce is wrong on Metal once more than one workgroup
    // contributes (MetalBench --probe-reduce), so no reduction runs on the device.
    IView dt_bits, bad;
};

constexpr int kFloatMaxBits = 0x7f7fffff;
KOKKOS_INLINE_FUNCTION int floatBits(float v) {
    int b;
    std::memcpy(&b, &v, sizeof b);
    return b;
}
KOKKOS_INLINE_FUNCTION float bitsFloat(int b) {
    float v;
    std::memcpy(&v, &b, sizeof v);
    return v;
}

FView upload(const char* name, const std::vector<double>& v) {
    FView d(Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string(name)), v.size());
    auto m = Kokkos::create_mirror_view(d);
    for (std::size_t i = 0; i < v.size(); ++i)
        m(i) = static_cast<float>(v[i]);
    Kokkos::deep_copy(d, m);
    return d;
}
IView upload(const char* name, const std::vector<std::int32_t>& v) {
    IView d(Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string(name)), v.size());
    auto m = Kokkos::create_mirror_view(d);
    for (std::size_t i = 0; i < v.size(); ++i)
        m(i) = v[i];
    Kokkos::deep_copy(d, m);
    return d;
}

Device build(const bench::Mesh& m) {
    Device d;
    d.n = m.h.n_cells, d.nf = m.h.n_faces;
    d.dry = float(m.h.dry), d.cfl = float(m.h.cfl), d.dt_max = float(m.h.dt_max);
    d.beta3 = float(m.h.beta / 3.0), d.beta4 = float(m.h.beta / 4.0);
    d.mwf = float(m.h.vfr_min_wet_frac);
    std::vector<double> inv(d.n), z1(d.n), z2(d.n), z3(d.n);
    for (int i = 0; i < d.n; ++i) {
        inv[i] = m.area[i] > 1e-30 ? 1.0 / m.area[i] : 0.0;
        float a = float(m.dz[3 * i]), b = float(m.dz[3 * i + 1]), c = float(m.dz[3 * i + 2]);
        sort3(a, b, c);
        z1[i] = a, z2[i] = b, z3[i] = c;
    }
    d.area = upload("area", m.area), d.inv_area = upload("inv_area", inv);
    d.z1 = upload("z1", z1), d.z2 = upload("z2", z2), d.z3 = upload("z3", z3);
    d.manning = upload("manning", m.manning), d.lpos = upload("lpos", m.lpos);
    d.vol = upload("volume", m.volume), d.qx = upload("qx", m.qx), d.qy = upload("qy", m.qy);
    d.h = FView("depth", d.n), d.eta = FView("eta", d.n), d.dtcell = FView("dtcell", d.n);
    d.nv = upload("nv", m.nv), d.csr_ptr = upload("csr_ptr", m.csr_ptr);
    d.csr_face = upload("csr_face", m.csr_face), d.csr_side = upload("csr_side", m.csr_side);
    d.wall_ptr = upload("wall_ptr", m.wall_ptr);
    d.cL = upload("cL", m.cL), d.cR = upload("cR", m.cR);
    d.nx = upload("nx", m.nx), d.ny = upload("ny", m.ny), d.len = upload("len", m.len);
    d.dcz = upload("dcz", m.dcz);
    d.wnx = upload("wnx", m.wnx), d.wny = upload("wny", m.wny), d.wlen = upload("wlen", m.wlen);
    for (FView* s : {&d.mL, &d.mR, &d.mxL, &d.mxR, &d.myL, &d.myR})
        *s = FView("face_slot", d.nf);
    d.dt_bits = IView("dt_bits", 2);
    d.bad = IView("bad", 1);
    Kokkos::deep_copy(d.dt_bits, kFloatMaxBits);
    return d;
}

/// Depth and cell-local free surface from volume (the closure the cell update applies).
void closeCells(const Space& sp, const Device& d) {
    Kokkos::parallel_for(
        "close", Kokkos::RangePolicy<Space>(sp, 0, d.n), KOKKOS_LAMBDA(int i) {
            const float hn = d.vol(i) * d.inv_area(i);
            d.h(i) = hn;
            d.eta(i) = d.nv(i) == 4 ? hn : etaFromMeanDepth(d.z1(i), d.z2(i), d.z3(i), hn, d.mwf);
        });
}

void cfl(const Space& sp, const Device& d, int slot) {
    Kokkos::parallel_for(
        "cfl", Kokkos::RangePolicy<Space>(sp, 0, d.n), KOKKOS_LAMBDA(int i) {
            const float hi = d.h(i), qx = d.qx(i), qy = d.qy(i);
            if (!(hi >= 0.0f) || !Kokkos::isfinite(qx) || !Kokkos::isfinite(qy)) {
                d.dtcell(i) = -1.0f; // the plugin's swe_range refusal, flagged for the host
                d.bad(0) = 1;
                return;
            }
            float dt = 1.0e30f;
            if (hi > d.dry) {
                const float speed = hi > 1.0e-6f ? Kokkos::sqrt(qx * qx + qy * qy) / hi : 0.0f;
                const float c = Kokkos::sqrt(kG * hi) + speed;
                dt = c > 1.0e-12f ? d.cfl * d.lpos(i) / c : 1.0e30f;
            }
            dt = dt < d.dt_max ? dt : d.dt_max;
            d.dtcell(i) = dt;
            Kokkos::atomic_min(&d.dt_bits(slot), floatBits(dt));
        });
}

void faces(const Space& sp, const Device& d, int slot) {
    Kokkos::parallel_for(
        "faces", Kokkos::RangePolicy<Space>(sp, 0, d.nf), KOKKOS_LAMBDA(int f) {
            const float dt = bitsFloat(d.dt_bits(slot));
            const int a = d.cL(f), b = d.cR(f);
            swe::FaceFluxT<float> F;
            float cLx, cLy, cRx, cRy;
            if (!swe::faceFlux<float>(d.eta(a), d.h(a), d.qx(a), d.qy(a), d.dcz(f) + d.eta(b),
                                      d.h(b), d.qx(b), d.qy(b), d.nx(f), d.ny(f), d.dry, F, cLx,
                                      cLy, cRx, cRy))
                return;
            float fh = F.mass, fmx = F.mx, fmy = F.my;
            if (fh != 0.0f) {
                const int e = fh > 0.0f ? a : b;
                const float vmax = d.vol(e) > 0.0f ? d.vol(e) : 0.0f;
                const float budget = (d.nv(e) == 4 ? d.beta4 : d.beta3) * vmax;
                const float take = Kokkos::fabs(fh) * d.len(f) * dt;
                if (take > budget) {
                    const float lam = take > 0.0f ? budget / take : 0.0f;
                    fh *= lam, fmx *= lam, fmy *= lam;
                }
            }
            const float xdt = d.len(f) * dt, dM = fh * xdt;
            d.mL(f) -= dM;
            d.mR(f) += dM;
            d.mxL(f) += (-fmx + cLx) * xdt;
            d.myL(f) += (-fmy + cLy) * xdt;
            d.mxR(f) += (fmx + cRx) * xdt;
            d.myR(f) += (fmy + cRy) * xdt;
        });
}

void cells(const Space& sp, const Device& d, int slot) {
    Kokkos::parallel_for(
        "cells", Kokkos::RangePolicy<Space>(sp, 0, d.n), KOKKOS_LAMBDA(int i) {
            const float dt = bitsFloat(d.dt_bits(slot));
            if (i == 0)
                d.dt_bits(1 - slot) = kFloatMaxBits; // the next step's minimum starts empty
            const float h0 = d.h(i), eta0 = d.eta(i), qx0 = d.qx(i), qy0 = d.qy(i);
            float flux = 0.0f, dmx = 0.0f, dmy = 0.0f;
            for (int p = d.csr_ptr(i); p < d.csr_ptr(i + 1); ++p) {
                const int f = d.csr_face(p);
                if (d.csr_side(p) > 0) {
                    flux += d.mL(f), dmx += d.mxL(f), dmy += d.myL(f);
                    d.mL(f) = d.mxL(f) = d.myL(f) = 0.0f;
                } else {
                    flux += d.mR(f), dmx += d.mxR(f), dmy += d.myR(f);
                    d.mR(f) = d.mxR(f) = d.myR(f) = 0.0f;
                }
            }
            const float landed = d.vol(i) + flux;
            const float V = landed > 0.0f ? landed : 0.0f; // sourceBudget with no sources
            d.vol(i) = V;
            const float hn = V * d.inv_area(i);
            d.h(i) = hn;
            d.eta(i) = d.nv(i) == 4 ? hn : etaFromMeanDepth(d.z1(i), d.z2(i), d.z3(i), hn, d.mwf);
            if (h0 > d.dry) {
                for (int w = d.wall_ptr(i); w < d.wall_ptr(i + 1); ++w) {
                    const float nx = d.wnx(w), ny = d.wny(w);
                    const float ux = qx0 / h0, uy = qy0 / h0;
                    const float un = ux * nx + uy * ny, ut = -ux * ny + uy * nx;
                    const float ug = -un * nx - ut * ny, vg = -un * ny + ut * nx;
                    swe::FaceFluxT<float> F;
                    float cLx, cLy, cRx, cRy;
                    if (swe::faceFlux<float>(eta0, h0, qx0, qy0, eta0, h0, h0 * ug, h0 * vg, nx, ny,
                                             d.dry, F, cLx, cLy, cRx, cRy)) {
                        const float xdt = d.wlen(w) * dt;
                        dmx += (-F.mx + cLx) * xdt;
                        dmy += (-F.my + cLy) * xdt;
                    }
                }
            }
            if (hn > d.dry) {
                const float A = d.area(i);
                float qx = (A * qx0 + dmx) / A, qy = (A * qy0 + dmy) / A;
                friction(qx, qy, hn, d.manning(i), dt);
                d.qx(i) = qx;
                d.qy(i) = qy;
            } else {
                d.qx(i) = d.qy(i) = 0.0f;
            }
        });
}

double seconds(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

double hostVolume(const Device& d) {
    auto v = Kokkos::create_mirror_view_and_copy(Kokkos::HostSpace(), d.vol);
    double s = 0.0;
    for (int i = 0; i < d.n; ++i)
        s += v(i);
    return s;
}

/// --probe-reduce: which reductions return the right value on this device (the fork's
/// cross-workgroup reductions are under qualification on Metal).
int probeReductions(const Space& sp, int n) {
    FView x("probe", n);
    Kokkos::parallel_for(
        "probe_fill", Kokkos::RangePolicy<Space>(sp, 0, n),
        KOKKOS_LAMBDA(int i) { x(i) = 1.0f + float((i * 7919) % n) / float(n); });
    auto h = Kokkos::create_mirror_view_and_copy(Kokkos::HostSpace(), x);
    float want_min = 1e30f;
    double want_sum = 0.0;
    for (int i = 0; i < n; ++i)
        want_min = std::min(want_min, h(i)), want_sum += h(i);
    float host_min = -1.0f, host_sum = -1.0f;
    Kokkos::parallel_reduce(
        "probe_min_host", Kokkos::RangePolicy<Space>(sp, 0, n),
        KOKKOS_LAMBDA(int i, float& m) { m = x(i) < m ? x(i) : m; }, Kokkos::Min<float>(host_min));
    Kokkos::parallel_reduce(
        "probe_sum_host", Kokkos::RangePolicy<Space>(sp, 0, n),
        KOKKOS_LAMBDA(int i, float& s) { s += x(i); }, host_sum);
    Scalar dev_min("probe_min"), dev_sum("probe_sum");
    Kokkos::parallel_reduce(
        "probe_min_view", Kokkos::RangePolicy<Space>(sp, 0, n),
        KOKKOS_LAMBDA(int i, float& m) { m = x(i) < m ? x(i) : m; },
        Kokkos::Min<float, Mem>(dev_min));
    Kokkos::parallel_reduce(
        "probe_sum_view", Kokkos::RangePolicy<Space>(sp, 0, n),
        KOKKOS_LAMBDA(int i, float& s) { s += x(i); }, Kokkos::Sum<float, Mem>(dev_sum));
    Kokkos::View<int, Mem> bits("probe_atomic_min");
    Kokkos::deep_copy(bits, 0x7f7fffff); // FLT_MAX
    Kokkos::parallel_for(
        "probe_atomic_min", Kokkos::RangePolicy<Space>(sp, 0, n), KOKKOS_LAMBDA(int i) {
            const float v = x(i);
            int b;
            std::memcpy(&b, &v, sizeof b);
            Kokkos::atomic_min(&bits(), b);
        });
    sp.fence();
    float vm = 0, vs = 0, am = 0;
    int ab = 0;
    Kokkos::deep_copy(vm, dev_min);
    Kokkos::deep_copy(vs, dev_sum);
    Kokkos::deep_copy(ab, bits);
    std::memcpy(&am, &ab, sizeof am);
    std::printf("probe n=%d: want min %.7g sum %.7g | Min->host %.7g | Sum->host %.7g | "
                "Min->view %.7g | Sum->view %.7g | atomic_min(int bits) %.7g\n",
                n, want_min, want_sum, host_min, host_sum, vm, vs, am);
    return 0;
}

/// One launch path's cost: 2,000 launches back to back then one fence (throughput), and 500
/// launches each followed by a fence (latency), after 50 warm-up launches.
template <class Launch, class Fence>
void timeLaunches(const char* path, int items, const Launch& launch, const Fence& fence) {
    constexpr int reps = 2000;
    for (int w = 0; w < 50; ++w)
        launch(items);
    fence();
    auto t0 = std::chrono::steady_clock::now();
    for (int r = 0; r < reps; ++r)
        launch(items);
    fence();
    const double unfenced = seconds(t0) / reps;
    t0 = std::chrono::steady_clock::now();
    for (int r = 0; r < reps / 4; ++r) {
        launch(items);
        fence();
    }
    const double fenced = seconds(t0) / (reps / 4);
    std::printf("probe launch %-18s %6d items: %8.2f us unfenced, %8.2f us fenced\n", path, items,
                1e6 * unfenced, 1e6 * fenced);
}

/// An in-order queue on the same context and device with AdaptiveCpp's coarse-grained events.
sycl::queue coarseEventsQueue(const sycl::queue& like) {
    return sycl::queue(
        like.get_context(), like.get_device(),
        sycl::property_list{sycl::property::queue::in_order{},
                            sycl::property::queue::AdaptiveCpp_coarse_grained_events{}});
}

/// --probe-launch: the cost of a kernel launch, unfenced and fenced, for a one-statement body at
/// 1 and at n items, through five submission paths: Kokkos with a View capture (as the bench's
/// kernels), Kokkos with a raw-pointer capture, raw SYCL on Kokkos' own queue, raw SYCL on an
/// in-order queue with AdaptiveCpp's coarse-grained events, and Kokkos on that queue. It then
/// checks that every launch ran (each adds 1 to the cells it covers).
int probeLaunch(const Space& sp, int n) {
    FView x("probe_launch", n);
    float* const p = x.data();
    sycl::queue& kq = sp.sycl_queue();
    sycl::queue cq = coarseEventsQueue(kq);
    const Space csp(cq);
    const auto kokkosView = [&](int m) {
        Kokkos::parallel_for(
            "probe_launch", Kokkos::RangePolicy<Space>(sp, 0, m),
            KOKKOS_LAMBDA(int i) { x(i) += 1.0f; });
    };
    const auto kokkosPointer = [&](int m) {
        Kokkos::parallel_for(
            "probe_launch_pointer", Kokkos::RangePolicy<Space>(sp, 0, m),
            KOKKOS_LAMBDA(int i) { p[i] += 1.0f; });
    };
    const auto syclKokkosQueue = [&](int m) {
        kq.parallel_for(sycl::range<1>(m), [=](sycl::id<1> i) { p[i[0]] += 1.0f; });
    };
    const auto syclCoarseEvents = [&](int m) {
        cq.parallel_for(sycl::range<1>(m), [=](sycl::id<1> i) { p[i[0]] += 1.0f; });
    };
    const auto kokkosCoarseEvents = [&](int m) {
        Kokkos::parallel_for(
            "probe_launch_coarse", Kokkos::RangePolicy<Space>(csp, 0, m),
            KOKKOS_LAMBDA(int i) { x(i) += 1.0f; });
    };
    const auto kokkosFence = [&] { sp.fence(); };
    const auto kokkosQueueWait = [&] { kq.wait(); };
    const auto coarseQueueWait = [&] { cq.wait(); };
    const auto coarseSpaceFence = [&] { csp.fence(); };
    constexpr int paths = 5, launches_per_path = 50 + 2000 + 500;
    for (int items : {1, n}) {
        timeLaunches("kokkos_view", items, kokkosView, kokkosFence);
        timeLaunches("kokkos_pointer", items, kokkosPointer, kokkosFence);
        timeLaunches("sycl_kokkos_queue", items, syclKokkosQueue, kokkosQueueWait);
        timeLaunches("sycl_coarse_events", items, syclCoarseEvents, coarseQueueWait);
        timeLaunches("kokkos_coarse_events", items, kokkosCoarseEvents, coarseSpaceFence);
    }
    auto h = Kokkos::create_mirror_view_and_copy(Kokkos::HostSpace(), x);
    const float want_first = 2.0f * paths * launches_per_path,
                want_last = paths * launches_per_path;
    std::printf("probe launch completion: x[0] %.0f (want %.0f), x[n-1] %.0f (want %.0f) -> %s\n",
                h(0), want_first, h(n - 1), want_last,
                h(0) == want_first && h(n - 1) == want_last ? "every launch ran"
                                                            : "LAUNCHES MISSING");
    return 0;
}

int run(const Space& sp, const bench::Mesh& mesh, int argc, char** argv) {
    if (argc > 2 && std::string(argv[2]) == "--probe-launch")
        return probeLaunch(sp, mesh.h.n_cells);
    if (argc > 2 && std::string(argv[2]) == "--probe-reduce") {
        for (int n : {64, 256, 1000, 4096, mesh.h.n_cells})
            probeReductions(sp, n);
        return 0;
    }
    int steps = 1000, warmup = 20, breakdown = 0;
    double until = -1.0;
    float max_dt = -1.0f; // validation only: cap each step (to match the engine's step sequence)
    std::string out;
    for (int a = 2; a < argc; ++a) {
        const std::string k = argv[a];
        if (a + 1 >= argc)
            throw std::runtime_error("missing value for " + k);
        if (k == "--steps")
            steps = std::stoi(argv[++a]);
        else if (k == "--warmup")
            warmup = std::stoi(argv[++a]);
        else if (k == "--breakdown")
            breakdown = std::stoi(argv[++a]);
        else if (k == "--until")
            until = std::stod(argv[++a]);
        else if (k == "--out")
            out = argv[++a];
        else if (k == "--max-dt")
            max_dt = std::stof(argv[++a]);
        else
            throw std::runtime_error("unknown option " + k);
    }
    const Device d = build(mesh);
    closeCells(sp, d);
    sp.fence();
    const double v0 = hostVolume(d);
    std::printf("cells %d faces %d | initial volume %.6f m3\n", d.n, d.nf, v0);

    if (until > 0.0) {
        auto dtcell = Kokkos::create_mirror_view(d.dtcell);
        double t = 0.0;
        int k = 0;
        float worst_reduce = 0.0f;
        while (t < until - 1e-9) {
            const int slot = k & 1;
            const auto dt_slot = Kokkos::subview(d.dt_bits, slot);
            cfl(sp, d, slot);
            int bits = 0, bad_flag = 0;
            Kokkos::deep_copy(bits, dt_slot);
            Kokkos::deep_copy(bad_flag, Kokkos::subview(d.bad, 0));
            float dt = bad_flag ? -1.0f : bitsFloat(bits);
            Kokkos::deep_copy(dtcell, d.dtcell);
            float host_min = 1.0e30f;
            for (int i = 0; i < d.n; ++i)
                host_min = std::min(host_min, dtcell(i));
            worst_reduce = std::max(worst_reduce, std::fabs(dt - host_min));
            if (!(dt > 0.0f)) {
                int bad = 0;
                for (int i = 0; i < d.n; ++i)
                    bad += !(dtcell(i) > 0.0f);
                throw std::runtime_error("invalid state before step " + std::to_string(k) +
                                         ": device min " + std::to_string(dt) + ", host min " +
                                         std::to_string(host_min) + ", " + std::to_string(bad) +
                                         " cells with dt <= 0");
            }
            if (max_dt > 0.0f && dt > max_dt)
                dt = max_dt;
            if (t + dt > until)
                dt = static_cast<float>(until - t);
            std::printf("step %d: dt %.6g s\n", k, dt);
            Kokkos::deep_copy(dt_slot, floatBits(dt));
            faces(sp, d, slot);
            cells(sp, d, slot);
            sp.fence();
            t += dt;
            ++k;
        }
        auto h = Kokkos::create_mirror_view_and_copy(Kokkos::HostSpace(), d.h);
        std::vector<double> depth(d.n);
        for (int i = 0; i < d.n; ++i)
            depth[i] = h(i);
        if (!out.empty())
            bench::writeField(out, t, depth);
        const double v1 = hostVolume(d);
        std::printf("validation: %d steps to t=%.6f s | volume %.6f -> %.6f m3 (rel %.3e) | "
                    "device min-reduce vs host min: max |diff| %.3e s\n",
                    k, t, v0, v1, (v1 - v0) / v0, worst_reduce);
        return 0;
    }

    int k = 0; // step counter; picks the CFL slot
    auto step = [&] {
        const int slot = k++ & 1;
        cfl(sp, d, slot);
        faces(sp, d, slot);
        cells(sp, d, slot);
    };
    for (int w = 0; w < warmup; ++w)
        step();
    sp.fence();
    const auto t0 = std::chrono::steady_clock::now();
    for (int s = 0; s < steps; ++s)
        step();
    sp.fence();
    const double wall = seconds(t0);
    int last_bits = 0, bad_flag = 0;
    Kokkos::deep_copy(last_bits, Kokkos::subview(d.dt_bits, (k - 1) & 1));
    Kokkos::deep_copy(bad_flag, Kokkos::subview(d.bad, 0));
    std::printf("timed: %d steps in %.4f s = %.2f us/step (%.1f M face evals/s) | last dt %.4g s | "
                "volume rel change %.3e | invalid state %s\n",
                steps, wall, 1e6 * wall / steps, 1e-6 * double(d.nf) * steps / wall,
                bitsFloat(last_bits), (hostVolume(d) - v0) / v0, bad_flag ? "YES" : "no");
    if (breakdown > 0) {
        double tc = 0, tf = 0, tcell = 0;
        for (int b = 0; b < breakdown; ++b) {
            const int slot = k++ & 1;
            auto s = std::chrono::steady_clock::now();
            cfl(sp, d, slot);
            sp.fence();
            tc += seconds(s);
            s = std::chrono::steady_clock::now();
            faces(sp, d, slot);
            sp.fence();
            tf += seconds(s);
            s = std::chrono::steady_clock::now();
            cells(sp, d, slot);
            sp.fence();
            tcell += seconds(s);
        }
        std::printf("breakdown (fenced, %d steps): cfl %.2f us, faces %.2f us, cells %.2f us\n",
                    breakdown, 1e6 * tc / breakdown, 1e6 * tf / breakdown, 1e6 * tcell / breakdown);
    }
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc < 2) {
            std::fprintf(stderr,
                         "usage: %s <mesh.bin> [--steps N] [--warmup W] [--breakdown M] "
                         "[--until T --out depth.bin]\n",
                         argv[0]);
            return 2;
        }
        const bench::Mesh mesh = bench::readMesh(argv[1]);
        const auto devices = Kokkos::Impl::get_sycl_devices();
        const auto it = std::find_if(devices.begin(), devices.end(), [](const auto& dev) {
#ifdef OPENSWMM_FACE_CPU_CONTROL
            return dev.is_cpu();
#else
            return dev.is_gpu() && dev.get_backend() == sycl::backend::metal;
#endif
        });
        if (it == devices.end()) {
            std::fprintf(stderr, "UNAVAILABLE: no device for the Metal benchmark\n");
            return 77;
        }
        Kokkos::ScopeGuard guard(
            Kokkos::InitializationSettings{}.set_device_id(static_cast<int>(it - devices.begin())));
        // OPENSWMM_BENCH_COARSE_EVENTS=1 runs everything on an in-order queue with AdaptiveCpp's
        // coarse-grained events (same context and device as Kokkos' default queue).
        const char* coarse = std::getenv("OPENSWMM_BENCH_COARSE_EVENTS");
        const bool coarse_events = coarse != nullptr && std::string(coarse) == "1";
        const Space base;
        const Space sp = coarse_events ? Space(coarseEventsQueue(base.sycl_queue())) : base;
        std::printf("device: %s%s\n", it->get_info<sycl::info::device::name>().c_str(),
                    coarse_events ? " (coarse-grained events)" : "");
        return run(sp, mesh, argc, argv);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "openswmm_metal_bench: %s\n", e.what());
        return 1;
    }
}

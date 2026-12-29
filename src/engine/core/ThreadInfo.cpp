/**
 * @file      ThreadInfo.cpp
 * @brief     Process-wide hardware / OpenMP thread capability query.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ThreadInfo.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <thread>

#if defined(SWMM_USE_OPENMP)
#include <omp.h>
#endif

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

namespace openswmm {
namespace threadinfo {

namespace {
std::atomic<int> g_kokkos_omp_threads{0};
} // namespace

int logicalCpus() {
    const unsigned n = std::thread::hardware_concurrency();
    return static_cast<int>(n);
}

int ompMaxThreads() {
#if defined(SWMM_USE_OPENMP)
    const int n = omp_get_max_threads();
    return n > 0 ? n : 1;
#else
    return 1;
#endif
}

int ompAvailable() {
#if defined(SWMM_USE_OPENMP)
    return 1;
#else
    return 0;
#endif
}

int perfCores() {
#if defined(__APPLE__)
    int n = 0;
    std::size_t sz = sizeof(n);
    if (sysctlbyname("hw.perflevel0.logicalcpu", &n, &sz, nullptr, 0) != 0)
        return 0;
    return (n > 0) ? n : 0;
#else
    return 0;
#endif
}

int kokkosOmpThreads() {
    return g_kokkos_omp_threads.load(std::memory_order_relaxed);
}

void setKokkosOmpThreads(int n) {
    g_kokkos_omp_threads.store(n > 0 ? n : 0, std::memory_order_relaxed);
}

int hostReservedThreads() {
    const char* s = std::getenv("OPENSWMM_HOST_RESERVED_THREADS");
    if (!s || !*s)
        return 0;
    const int n = std::atoi(s);
    return n > 0 ? n : 0;
}

bool isOversubscribed(int threads) {
    const int logical = logicalCpus();
    // 64-bit sum: threads and the reservation are each at most INT_MAX.
    return logical > 0 && static_cast<long long>(threads) + hostReservedThreads() > logical;
}

int maxExplicitThreads() {
    const int logical = logicalCpus();
    if (logical <= 0)
        return kMaxThreadsUnknownCpus;
    const long long cap = static_cast<long long>(logical) * kMaxThreadsPerLogicalCpu;
    if (cap < kMaxThreadsUnknownCpus)
        return kMaxThreadsUnknownCpus;
    return cap > std::numeric_limits<int>::max() ? std::numeric_limits<int>::max()
                                                 : static_cast<int>(cap);
}

int resolveRequested(int requested, const char* what, std::vector<std::string>* warnings) {
    const int omp_max = ompMaxThreads();
    if (requested <= 0)
        return omp_max;

    // Ceiling on explicit requests: oversubscription stays the caller's
    // choice up to kMaxThreadsPerLogicalCpu threads per logical CPU, but a
    // typo such as THREADS 99999999 must not ask the runtime for a team that
    // large (start-up hung on a ~1.2e9 request).
    const int ceiling = maxExplicitThreads();
    const int nt = requested > ceiling ? ceiling : requested;
    if (!warnings)
        return nt;

    char buf[512];
    if (nt < requested) {
        std::snprintf(buf, sizeof buf,
                      "THREADS = %d is above this machine's ceiling of %d for the %s "
                      "(%d per logical processor, at least %d); using %d.",
                      requested, ceiling, what, kMaxThreadsPerLogicalCpu, kMaxThreadsUnknownCpus,
                      nt);
        warnings->emplace_back(buf);
    }
    const int logical = logicalCpus();
    const int reserved = hostReservedThreads();
    if (logical > 0 && static_cast<long long>(nt) + reserved > logical) {
        if (reserved > 0)
            std::snprintf(buf, sizeof buf,
                          "THREADS = %d plus the %d threads the host application reserves "
                          "for itself exceed the %d logical processors on this machine "
                          "(%s). The run is oversubscribed and is likely to be slower; "
                          "active spin-wait is disabled for this run.",
                          nt, reserved, logical, what);
        else
            std::snprintf(buf, sizeof buf,
                          "THREADS = %d exceeds the %d logical processors on this machine "
                          "(%s). The run will be oversubscribed and is likely to be slower; "
                          "active spin-wait is disabled for this run.",
                          nt, logical, what);
        warnings->emplace_back(buf);
    } else if (nt > omp_max) {
        std::snprintf(buf, sizeof buf,
                      "THREADS = %d exceeds the OpenMP limit of %d in this process "
                      "(OMP_NUM_THREADS / OMP_THREAD_LIMIT / CPU affinity) for the %s; "
                      "requesting %d anyway.",
                      nt, omp_max, what, nt);
        warnings->emplace_back(buf);
    }

#if defined(__APPLE__)
    const int pcores = perfCores();
    if (pcores > 0 && nt > pcores) {
        std::snprintf(buf, sizeof buf,
                      "THREADS = %d exceeds the %d performance cores on this Mac (%s). "
                      "Efficiency cores slow barrier-synchronised solvers (measured up "
                      "to 3-4x slower). Use THREADS = 0 (auto) or <= %d.",
                      nt, pcores, what, pcores);
        warnings->emplace_back(buf);
    }
#endif
    return nt;
}

int dwThreads(int requested, int n_conduits, std::vector<std::string>* warnings) {
    int nt = resolveRequested(requested, "dynamic wave", warnings);

    // Model-size gate: step the team down until each thread keeps
    // >= kMinConduitsPerThread conduits of momentum work. Applies to explicit
    // requests too — a 16-thread team on 40 conduits is never useful.
    if (nt > 1) {
        int cap = n_conduits / kMinConduitsPerThread;
        if (cap < 1)
            cap = 1;
        if (cap < nt) {
            if (requested > 0 && warnings) {
                char buf[256];
                std::snprintf(buf, sizeof buf,
                              "THREADS = %d reduced to %d for dynamic wave: the model has "
                              "only %d conduits (%d per thread minimum).",
                              requested, cap, n_conduits, kMinConduitsPerThread);
                warnings->emplace_back(buf);
            }
            nt = cap;
        }
    }

    // Auto only: Apple Silicon performance-core clamp. With active waiting a
    // team thread on an efficiency core turns every Picard barrier into a
    // straggler wait (measured T=8 on 8P+2E: 204 s vs 57 s at T=4). Leave two
    // P-cores for the OS / IO thread. Explicit requests bypass this and are
    // warned by resolveRequested() instead.
    if (requested == 0 && nt > 1) {
        const int pcores = perfCores();
        if (pcores > 2 && nt > pcores - 2)
            nt = pcores - 2;
    }
    return nt;
}

int twoDThreads(int requested, int n_triangles, std::vector<std::string>* warnings) {
    int nt = resolveRequested(requested, "2D surface", warnings);
    // Auto only: Apple Silicon performance-core clamp. The marcher forks
    // 2·(2^K−1) parallel regions per macro cycle (30 at LTS_TIERS 4), and a
    // team member on an efficiency core turns each barrier into a straggler
    // wait, so auto stops at the performance cores, but uses all of them: on
    // an 8P+2E M1 Max a 200,000-roof mesh ran 11% faster at 8 threads than at
    // 6 (99.0 vs 111.8 s) and a 20,000-roof mesh 5% faster.
    if (requested == 0 && nt > 1) {
        const int pcores = perfCores();
        if (pcores > 0 && nt > pcores)
            nt = pcores;
    }
    if (n_triangles < 4 * nt) {
        if (requested > 0 && nt > 1 && warnings) {
            char buf[256];
            std::snprintf(buf, sizeof buf,
                          "THREADS = %d reduced to 1 for the 2D surface: the mesh has only "
                          "%d triangles (need >= 4 per thread).",
                          requested, n_triangles);
            warnings->emplace_back(buf);
        }
        nt = 1;
    }
    return nt;
}

int perObjectThreads(int option_threads, int n) noexcept {
#if defined(SWMM_USE_OPENMP)
    if (n < kMinObjectsPerParallelPass || omp_in_parallel())
        return 1;
    return option_threads > 0 ? option_threads : ompMaxThreads();
#else
    (void)option_threads;
    (void)n;
    return 1;
#endif
}

int sectionCompileThreads(int option_threads, int n) noexcept {
#if defined(SWMM_USE_OPENMP)
    if (n < 2 || omp_in_parallel())
        return 1;
    int team = ompMaxThreads();
    if (option_threads > 0) {
        const int cores = perfCores() > 0 ? perfCores() : logicalCpus();
        const int half = std::max(1, std::min((cores - hostReservedThreads()) / 2, team));
        team = std::max(std::min(option_threads, maxExplicitThreads()), half);
    }
    return std::min(n, team);
#else
    (void)option_threads;
    (void)n;
    return 1;
#endif
}

} // namespace threadinfo
} // namespace openswmm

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
 * @file      KokkosPerfCounters.hpp
 * @brief     OPENSWMM_PERF=1 launch/fence/deep_copy counters for the Kokkos
 *        surface solver, riding the in-process Kokkos::Tools callbacks.
 *
 * @details Phase A2 of plans/CPU_GPU_PERF_REVIEW_PLAN_2026-09-02.md. The
 *          counters answer three questions the wall clock cannot: how many
 *          kernel launches an advance() costs, how long the host blocks in
 *          fences, and how many bytes cross host<->device per advance. They
 *          hook Kokkos::Tools::Experimental::set_*_callback rather than the
 *          ~25 dispatch sites so every launch — including implicit fences and
 *          the deep_copies inside devCopy/devRefresh — is counted without a
 *          line of code in the hot path.
 *
 *          Registration is skipped when an external tool is loaded
 *          (KOKKOS_TOOLS_LIBS / KOKKOS_PROFILE_LIBRARY): Kokkos holds ONE
 *          callback set, and stealing it would blind nsys/kernel-logger,
 *          which attribute by the same kernel labels (plan Phase A3). Use one
 *          or the other per run.
 *
 *          Per-kernel `s=` is HOST-SIDE wall between the begin/end dispatch
 *          callbacks: on the OpenMP backend that is the kernel's execution
 *          time (dispatch blocks); on CUDA/HIP it is launch overhead only —
 *          device time lives in the fence/nsys numbers, charged to whichever
 *          later call blocks. Setting OPENSWMM_PERF_FENCE as well fences at
 *          each end-of-dispatch callback, so `s=` becomes every kernel's own
 *          device time. That serializes host and device, so use it only to
 *          attribute time, not to measure the run.
 *
 *          Counters are plain (non-atomic) longs: the engine drives the
 *          solver from one thread, and Kokkos dispatch callbacks fire on the
 *          calling thread. Zero cost when OPENSWMM_PERF is unset (nothing is
 *          registered at all).
 *
 * @ingroup engine_2d_gpu
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_2D_GPU_KOKKOS_PERF_COUNTERS_HPP
#define OPENSWMM_ENGINE_2D_GPU_KOKKOS_PERF_COUNTERS_HPP

#include <Kokkos_Core.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "../../core/PerfTimers.hpp"

namespace openswmm::twoD::gpu::kperf {

struct KernelEntry {
    std::string label;
    long n = 0;       ///< launches
    double sec = 0.0; ///< host-side dispatch wall (== execution on OMP)
};

struct Counters {
    long n_advance = 0;
    /// Tiered macro cycles and global tail steps of the advance loop (X3-P1).
    long n_macro_cycle = 0, n_tail_step = 0;
    /// Windows whose base tightened past the aligned rebuild's plan (X3-P4; the CPU marcher's
    /// perf::ProcessCounter::lts_align_cliffs).
    long n_align_cliff = 0;
    long n_launch = 0; ///< parallel_for + reduce + scan
    long n_fence = 0;
    double sec_fence = 0.0;
    long n_deep_copy = 0;
    unsigned long long bytes_h2d = 0, bytes_d2h = 0, bytes_same = 0;
    unsigned long long bytes_fill = 0; ///< scalar fills of a view: no host array crosses
    /// Direct copies and fills on a host-resident space (devRefresh, hostRefresh, zeroFill):
    /// a memcpy or fill_n that never reaches the deep_copy callback above.
    long n_direct = 0;
    unsigned long long bytes_direct_h2d = 0, bytes_direct_d2h = 0, bytes_direct_fill = 0;
    /// Every copy that crossed between the host and the device, and every direct copy or fill on
    /// a host-resident space, per view label with an h2d:, d2h: or fill: prefix (plan S7).
    std::map<std::string, long> copies_by_label;
    std::vector<KernelEntry> kernels; ///< indexed by kernel id
    std::map<std::string, std::uint64_t> label_id;
};

// Each solver owns its counters. Only dispatches in its active call scope
// are attributed to it; calls from unrelated Kokkos clients are ignored.
inline thread_local Counters* active = nullptr;
class Scope {
public:
    /**
     * @brief Attribute this thread's nested Kokkos dispatches to one solver counter set.
     * @param[in,out] counters Borrowed per-solver counters; must outlive this scope and any
     * callbacks dispatched within it.
     * @post Saves the previous thread-local active pointer and installs counters. Supports
     * nested scopes on one thread; a counter object must not be used concurrently on multiple
     * threads. No allocation or runtime registration.
     */
    explicit Scope(Counters& counters) : previous_(active) { active = &counters; }
    /**
     * @brief Restore this thread's previous counter attribution on scope exit.
     * @post Restores the saved borrowed pointer; owns/deletes no Counters and invokes no Kokkos
     * fence. Every in-scope callback pair must have completed before destruction.
     */
    ~Scope() { active = previous_; }
    Scope(const Scope&) = delete;

private:
    Counters* previous_;
};

namespace detail {

using clock = std::chrono::steady_clock;

/// Dispatch begin/end pairs nest strictly on the calling thread, so a stack
/// of start times pairs them; the uint64_t Kokkos hands back carries the
/// kernel id assigned at begin.
inline thread_local std::vector<clock::time_point> dispatch_t0;
inline thread_local std::vector<clock::time_point> fence_t0;

/**
 * @brief Begin one paired host-dispatch timing record.
 * @param[in] name Required stable NUL-terminated kernel label supplied by Kokkos; copied on
 * first use.
 * @param[out] kID Required caller record, set to zero even without an active counter scope;
 * otherwise assigned the local kernel-label index.
 * @par Unnamed callback argument The middle uint32_t is Kokkos's device identifier; it is
 * ignored.
 * @post With an active scope, increments launch count and pushes a host-clock timestamp.
 * Requires strictly paired same-thread callbacks and exclusive counter access. First
 * labels/stack growth may allocate/throw; measures dispatch wall, not asynchronous device
 * execution.
 */
inline void begin_dispatch(const char* name, std::uint32_t /*devid*/, std::uint64_t* kID) {
    *kID = 0;
    if (!active)
        return;
    auto& g = *active;
    const auto it = g.label_id.find(name);
    std::uint64_t id;
    if (it == g.label_id.end()) {
        id = g.kernels.size();
        g.label_id.emplace(name, id);
        g.kernels.push_back({name, 0, 0.0});
    } else {
        id = it->second;
    }
    *kID = id;
    ++g.n_launch;
    dispatch_t0.push_back(clock::now());
}

/**
 * @brief Finish a paired host-side dispatch timing record.
 * @param[in] kID Kernel-label index supplied by begin_dispatch().
 * @post Pops the latest dispatch timestamp when an active scope/stack exists; valid indices
 * increment label count and elapsed seconds. Invalid indices still consume the timestamp. No-op
 * without active scope or a matching begin. No allocation; same-thread pairing required.
 */
inline void end_dispatch(std::uint64_t kID) {
    if (!active)
        return;
    auto& g = *active;
    if (dispatch_t0.empty())
        return;
    // OPENSWMM_PERF_FENCE=1: wait for the device before stopping the clock, so
    // `s=` is this kernel's execution time on CUDA/HIP/SYCL instead of its
    // launch overhead. Diagnostic only: it serializes host and device.
    static const bool fence_each = std::getenv("OPENSWMM_PERF_FENCE") != nullptr;
    if (fence_each)
        Kokkos::fence();
    const double dt = std::chrono::duration<double>(clock::now() - dispatch_t0.back()).count();
    dispatch_t0.pop_back();
    if (kID < g.kernels.size()) {
        ++g.kernels[kID].n;
        g.kernels[kID].sec += dt;
    }
}

/**
 * @brief Start timing a Kokkos fence callback pair.
 * @param[out] handle Required output, always set to zero; pairing uses the thread-local stack.
 * @par Unnamed callback arguments The label string and uint32_t device identifier are ignored
 * and not retained.
 * @post Pushes a clock timestamp only within an active Scope; stack growth may allocate/throw.
 * Must pair on the same thread before scope changes.
 */
inline void begin_fence(const char* /*name*/, std::uint32_t /*devid*/, std::uint64_t* handle) {
    *handle = 0;
    if (!active)
        return;
    fence_t0.push_back(clock::now());
}

/**
 * @brief Accumulate elapsed host wall for a paired Kokkos fence.
 * @par Unnamed callback argument The uint64_t handle is ignored; the newest same-thread fence
 * timestamp is used.
 * @post Within an active scope and nonempty timestamp stack, adds elapsed seconds, pops the
 * timestamp and increments fence count. Otherwise a no-op. No allocation; no fence is issued by
 * this callback.
 */
inline void end_fence(std::uint64_t /*handle*/) {
    if (!active)
        return;
    auto& g = *active;
    if (fence_t0.empty())
        return;
    g.sec_fence += std::chrono::duration<double>(clock::now() - fence_t0.back()).count();
    fence_t0.pop_back();
    ++g.n_fence;
}

/**
 * @brief Count a Kokkos deep-copy dispatch and its logical direction/bytes.
 * @param[in] dst Destination memory-space handle; a name starting with Host is classified as
 * host.
 * @param[in] src Source memory-space handle, classified by the same prefix rule.
 * @param[in] dst_label Destination label; a crossing copy to the device is tallied under it with
 * the h2d: prefix, and a fill under the fill: prefix.
 * @param[in] size Bytes transferred, accumulated without overflow checks.
 * @param[in] src_label Source label. Kokkos reports a scalar fill of a view as a copy from the
 * host space with the label "Scalar" and the whole view's size; those bytes are counted as fills,
 * not as host-to-device traffic.
 * @par Unnamed callback arguments The raw pointers are ignored; they are neither dereferenced
 * nor retained.
 * @post Active counters increment deep-copy count and fill, H2D, D2H or same-space bytes, and
 * with profiling on the crossing copies and fills are tallied under the view label they filled
 * or read. No fence/timing occurs. Same counter object requires serialized callback access.
 */
inline void begin_deep_copy(Kokkos_Profiling_SpaceHandle dst, const char* dst_label, const void*,
                            Kokkos_Profiling_SpaceHandle src, const char* src_label, const void*,
                            std::uint64_t size) {
    if (!active)
        return;
    auto& g = *active;
    ++g.n_deep_copy;
    const bool dst_host = std::strncmp(dst.name, "Host", 4) == 0;
    const bool src_host = std::strncmp(src.name, "Host", 4) == 0;
    const auto tally = [&g](const char* prefix, const char* label) {
        if (label != nullptr && perf::enabled())
            ++g.copies_by_label[std::string(prefix) + label];
    };
    if (src_label != nullptr && std::strcmp(src_label, "Scalar") == 0) {
        g.bytes_fill += size;
        tally("fill:", dst_label);
    } else if (src_host && !dst_host) {
        g.bytes_h2d += size;
        tally("h2d:", dst_label);
    } else if (dst_host && !src_host) {
        g.bytes_d2h += size;
        tally("d2h:", src_label);
    } else
        g.bytes_same += size; // OMP backend: all
}

} // namespace detail

/**
 * @brief Registers the counting callbacks once per process. No-op unless OPENSWMM_PERF is set;
 * defers to an external Kokkos tool if one is loaded.
 *
 * @note First-call initialization is process-wide and synchronized by C++ local-static
 * initialization. Skipping because performance is disabled or an external tool environment
 * variable exists is permanent for later calls. Registers callbacks globally but collects only
 * inside an active Scope; does not own counter objects or initialize Kokkos.
 */
inline void install() {
    static const bool done = [] {
        if (!perf::enabled())
            return false;
        if (std::getenv("KOKKOS_TOOLS_LIBS") || std::getenv("KOKKOS_PROFILE_LIBRARY")) {
            std::fprintf(stderr, "[PERF-2D-KOKKOS] external Kokkos tool loaded; in-process "
                                 "counters disabled for this run.\n");
            return false;
        }
        namespace KTE = Kokkos::Tools::Experimental;
        KTE::set_begin_parallel_for_callback(detail::begin_dispatch);
        KTE::set_end_parallel_for_callback(detail::end_dispatch);
        KTE::set_begin_parallel_reduce_callback(detail::begin_dispatch);
        KTE::set_end_parallel_reduce_callback(detail::end_dispatch);
        KTE::set_begin_parallel_scan_callback(detail::begin_dispatch);
        KTE::set_end_parallel_scan_callback(detail::end_dispatch);
        KTE::set_begin_fence_callback(detail::begin_fence);
        KTE::set_end_fence_callback(detail::end_fence);
        KTE::set_begin_deep_copy_callback(detail::begin_deep_copy);
        return true;
    }();
    (void)done;
}

/**
 * @brief Replace active solver counters with empty defaults.
 * @post No-op without an active Scope; otherwise clears all counts, labels and kernel entries.
 * Does not clear pairing timestamp stacks or remove global callbacks.
 * @pre No dispatch/fence timing pair may be open across reset. Requires exclusive active-counter
 * access; prior entry references are invalidated.
 */
inline void reset() {
    if (!active)
        return;
    auto& g = *active;
    g = Counters{};
}

/**
 * @brief Count one managed solver advance when profiling is enabled.
 * @post Increments the active n_advance counter only when both a Scope and perf::enabled()
 * exist. No allocation, synchronization or solver advancement.
 */
inline void count_advance() {
    if (!active)
        return;
    auto& g = *active;
    if (perf::enabled())
        ++g.n_advance;
}

/**
 * @brief Count one tiered macro cycle of the advance loop when profiling is enabled (X3-P1).
 * @post Increments the active n_macro_cycle counter only when both a Scope and perf::enabled()
 * exist.
 */
inline void count_macro_cycle() {
    if (!active)
        return;
    if (perf::enabled())
        ++active->n_macro_cycle;
}

/**
 * @brief Count one global tail step of the advance loop when profiling is enabled (X3-P1).
 * @post Increments the active n_tail_step counter only when both a Scope and perf::enabled()
 * exist.
 */
inline void count_tail_step() {
    if (!active)
        return;
    if (perf::enabled())
        ++active->n_tail_step;
}

/**
 * @brief Count one window whose base step tightened past the aligned rebuild's plan (X3-P4).
 * @post Increments the active n_align_cliff counter only when both a Scope and perf::enabled()
 * exist.
 */
inline void count_align_cliff() {
    if (!active)
        return;
    if (perf::enabled())
        ++active->n_align_cliff;
}

/// Which way a direct (non-Kokkos) copy moved bytes, for count_direct().
enum class Direct { ToDevice, ToHost, Fill };

/**
 * @brief Count one direct copy or fill of a host-resident device view.
 * @param[in] kind Host-to-device refresh, device-to-host refresh or a scalar fill.
 * @param[in] bytes Bytes moved or filled.
 * @post No-op without an active Scope or with profiling off; otherwise increments the direct
 * count and the matching byte total. These paths bypass Kokkos::deep_copy, so the deep_copy
 * callback never sees them.
 */
inline void count_direct(Direct kind, std::size_t bytes) {
    if (!active || !perf::enabled())
        return;
    auto& g = *active;
    ++g.n_direct;
    if (kind == Direct::ToDevice)
        g.bytes_direct_h2d += bytes;
    else if (kind == Direct::ToHost)
        g.bytes_direct_d2h += bytes;
    else
        g.bytes_direct_fill += bytes;
}

/// True while a Scope is active and profiling is on: the labeled tallies below are worth forming.
inline bool counting() noexcept {
    return active != nullptr && perf::enabled();
}

/**
 * @brief count_direct, with the copy tallied under the label of the view it wrote or read.
 * @param[in] kind Direction of the copy, or a fill, as count_direct(Direct, std::size_t).
 * @param[in] bytes Bytes transferred, as count_direct(Direct, std::size_t).
 * @param[in] view The execution-space view of the copy or fill; its label is read only while
 * counting().
 */
template <class View> inline void count_direct(Direct kind, std::size_t bytes, const View& view) {
    if (!counting())
        return;
    count_direct(kind, bytes);
    const char* prefix = kind == Direct::ToDevice ? "h2d:"
                         : kind == Direct::ToHost ? "d2h:"
                                                  : "fill:";
    ++active->copies_by_label[prefix + view.label()];
}

/**
 * @brief One [PERF-2D-KOKKOS] summary line plus one line per kernel label, sorted by host-side
 * dispatch wall descending. Same key=value contract as [PERF-FV] / [PERF-LOAD]; tests/benchmarks
 * scripts can scrape it.
 *
 * @note No-op without active counters, disabled profiling, or zero advances. Allocates a
 * temporary pointer vector to sort labels and may throw; counters remain unchanged. Output goes
 * to stderr and can interleave with other threads; label seconds measure host dispatch wall, not
 * device kernel time. Requires stable exclusive access while reading counters.
 */
inline void dump() {
    if (!active)
        return;
    auto& g = *active;
    if (!perf::enabled() || g.n_advance == 0)
        return;
    const double adv = static_cast<double>(g.n_advance);
    std::fprintf(stderr,
                 "[PERF-2D-KOKKOS] advances=%ld macro_cycles=%ld tail_steps=%ld align_cliffs=%ld "
                 "launches=%ld launches_per_advance=%.1f fences=%ld fence_s=%.4f deep_copies=%ld "
                 "h2d_bytes=%llu d2h_bytes=%llu samespace_bytes=%llu fill_bytes=%llu "
                 "h2d_bytes_per_advance=%.0f d2h_bytes_per_advance=%.0f\n",
                 g.n_advance, g.n_macro_cycle, g.n_tail_step, g.n_align_cliff, g.n_launch,
                 g.n_launch / adv, g.n_fence, g.sec_fence, g.n_deep_copy, g.bytes_h2d, g.bytes_d2h,
                 g.bytes_same, g.bytes_fill, g.bytes_h2d / adv, g.bytes_d2h / adv);
    // Host-resident backends copy outside Kokkos; the two lines together are every byte that
    // crossed between the host arrays and the solver's views.
    std::fprintf(stderr,
                 "[PERF-2D-KOKKOS-DIRECT] direct_copies=%ld direct_h2d_bytes=%llu "
                 "direct_d2h_bytes=%llu direct_fill_bytes=%llu direct_copies_per_advance=%.1f "
                 "direct_h2d_bytes_per_advance=%.0f direct_d2h_bytes_per_advance=%.0f "
                 "crossing_bytes_per_advance=%.0f\n",
                 g.n_direct, g.bytes_direct_h2d, g.bytes_direct_d2h, g.bytes_direct_fill,
                 g.n_direct / adv, g.bytes_direct_h2d / adv, g.bytes_direct_d2h / adv,
                 (g.bytes_h2d + g.bytes_d2h + g.bytes_direct_h2d + g.bytes_direct_d2h) / adv);
    // Every copy that crossed, by the view it filled or read: what the window packets carry
    // (plan S7) and what still crosses on its own.
    std::vector<std::pair<std::string, long>> copies(g.copies_by_label.begin(),
                                                     g.copies_by_label.end());
    std::sort(copies.begin(), copies.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });
    for (const auto& [name, n] : copies)
        std::fprintf(stderr, "[PERF-2D-KOKKOS-COPY] name=%s n=%ld per_advance=%.2f\n", name.c_str(),
                     n, n / adv);
    std::vector<const KernelEntry*> order;
    order.reserve(g.kernels.size());
    for (const auto& k : g.kernels)
        order.push_back(&k);
    std::sort(order.begin(), order.end(),
              [](const KernelEntry* a, const KernelEntry* b) { return a->sec > b->sec; });
    for (const KernelEntry* k : order)
        std::fprintf(stderr, "[PERF-2D-KOKKOS-KERNEL] name=%s n=%ld s=%.4f per_advance=%.1f\n",
                     k->label.c_str(), k->n, k->sec, k->n / adv);
}

} // namespace openswmm::twoD::gpu::kperf

#endif // OPENSWMM_ENGINE_2D_GPU_KOKKOS_PERF_COUNTERS_HPP

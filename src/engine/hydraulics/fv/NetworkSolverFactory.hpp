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
 * @file      NetworkSolverFactory.hpp
 * @brief     Runtime backend selection for the explicit FV 1D network solver.
 *
 * @details Mirrors 2d/solver/SurfaceSolverFactory.hpp: prefer a Kokkos plugin
 *          when one is present, is new enough, reports a usable device, and the
 *          problem is large enough to amortize per-kernel launch overhead;
 *          otherwise fall back to the serial/OpenMP CPU ExplicitFvSolver.
 *
 *          Lives in the core — it owns the CPU↔plugin decision — but pulls in
 *          no Kokkos or GPU dependency itself.
 *
 * @see plans/EXPLICIT_FV_KOKKOS_1D_SOLVER_PLAN.md §4, §5
 * @ingroup engine_fv
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_FV_NETWORK_SOLVER_FACTORY_HPP
#define OPENSWMM_ENGINE_FV_NETWORK_SOLVER_FACTORY_HPP

#include <memory>
#include <string>
#include <vector>

namespace openswmm::dynwave {
class IDwDeviceMarcher;
}

namespace openswmm::fv {

class INetworkSolver;
struct FvOptions;

/**
 * @brief Construct an uninitialized CPU or compatible plugin network solver.
 *
 * OPENSWMM_FV_BACKEND overrides opts.backend after lowercasing; unknown names fall back to CPU.
 * pressurized_implicit forces CPU even for an explicit plugin request. AUTO tries cuda, hip, sycl,
 * omp in order unless below min_parallel_cells (overridden by
 * atol(OPENSWMM_FV_MIN_PARALLEL_CELLS)). Plugin absence, load/probe/ABI/device/factory failures
 * fall through to CPU. Filesystem/string/allocation errors and plugin-thrown exceptions can
 * propagate; this is not a no-throw factory. Loaded modules remain mapped for process lifetime.
 *
 * @param[in] opts Options used synchronously for backend, minimum cell count and CPU-only
 *     pressurized_implicit selection; not retained.
 * @param[out] chosen Optional writable backend label, or nullptr; receives a CPU label or
 *     backend/device label before successful return.
 * @param[in] n_cells Mesh cell count for AUTO gating; <=0 disables that gate. Explicit backend
 *     requests bypass it.
 * @param[in] requested_threads Raw [OPTIONS] THREADS handed to a plugin backend; 0 lets it pick
 *     the machine's performance cores.
 * @param[out] fallback Optional; receives why an explicitly requested device backend was not
 *     used (the CPU solver is returned instead). Left empty when the request was served or none
 *     was made.
 * @param[out] notice Optional; receives a sentence when the backend serves the request on
 *     another GPU device than the one this process asks for (Kokkos already runs there; see
 *     core/GpuDevice.hpp). Left empty otherwise.
 * @return An owning non-null solver on normal return; caller initializes it against the actual
 *     mesh/state/options.
 */
std::unique_ptr<INetworkSolver> makeNetworkSolver(const FvOptions& opts, std::string* chosen,
                                                  int n_cells, int requested_threads = 0,
                                                  std::string* fallback = nullptr,
                                                  std::string* notice = nullptr);

/// Whether a compute backend can be used on this machine, and on what.
struct BackendProbe {
    bool usable = false;
    std::string device_name;                 ///< e.g. the GPU model, or "CPU"
    unsigned long long device_mem_bytes = 0; ///< 0 when unknown or a host backend
    std::string reason;                      ///< why not, when not usable
};

/**
 * @brief Ask whether a backend's plugin is installed, matches this engine and has a device.
 *
 * Loads the plugin module (it stays loaded) and calls its probe; no solver is created and no
 * parallel runtime is started. "cpu" and "auto" are always usable. A device backend answers for
 * the GPU device this process asks for (core/GpuDevice.hpp): a device the plugin cannot use makes
 * the backend unusable, with the plugin's reason.
 *
 * @param[in] backend "cpu", "auto", "omp", "cuda", "hip" or "sycl", in any case.
 * @param[in] surface True for the 2D surface solver, false for the 1D network solver. The two
 *     are served by the same plugin module but by different factories.
 * @return The probe result; `reason` is empty when usable.
 */
BackendProbe probeBackend(const std::string& backend, bool surface);

/// One device a backend's plugin can be asked to run on.
struct DeviceDescription {
    bool usable = false; ///< the plugin can run on it
    std::string name;    ///< e.g. the GPU model
    unsigned long long mem_bytes = 0;
    std::string compute;    ///< architecture, e.g. "8.9" or "gfx90a"; empty if unknown
    std::string pci_bus_id; ///< e.g. "0000:65:00.0"; empty if unknown
    std::string reason;     ///< why not, when not usable
};

/**
 * @brief List the devices a backend's plugin sees, without starting its parallel runtime.
 *
 * @param[in] backend "omp", "cuda", "hip" or "sycl", in any case. OpenMP has one device, the CPU.
 * @param[out] reason Optional; why the list is empty (no plugin, built for another engine, no
 *     device).
 * @return One entry per device, numbered as Kokkos and swmm_gpu_set_device() number them.
 */
std::vector<DeviceDescription> listDevices(const std::string& backend,
                                           std::string* reason = nullptr);

/**
 * @brief The device a backend's plugin runs on in this process.
 * @param[in] backend "omp", "cuda", "hip" or "sycl", in any case.
 * @return The device index, or -1 when the plugin has not started its runtime or is not
 *     installed. Kokkos starts once per process, so this stays fixed until a restart.
 */
int activeDevice(const std::string& backend);

/**
 * @brief Create the dynamic wave Picard loop of the first usable plugin for a device backend.
 *
 * Same discovery, build-contract, ABI and device checks as the network solver's plugins. A host
 * (OpenMP) plugin is told the thread count to initialize with. Module handles stay loaded for the
 * process lifetime, so the returned deleter stays valid.
 *
 * @param[in] backend "omp", "cuda", "hip" or "sycl", in any case.
 * @param[in] requested_threads Raw [OPTIONS] THREADS (0 = automatic).
 * @param[out] label Optional; receives "<backend> (<device name>)" on success.
 * @param[out] reason Optional; receives why no marcher was created.
 * @return Shared marcher released through its plugin, or null.
 */
std::shared_ptr<dynwave::IDwDeviceMarcher> makeDwDeviceMarcher(const std::string& backend,
                                                               int requested_threads,
                                                               std::string* label,
                                                               std::string* reason);

} // namespace openswmm::fv

#endif // OPENSWMM_ENGINE_FV_NETWORK_SOLVER_FACTORY_HPP

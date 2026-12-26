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
 * @file      GpuPluginHip.cpp
 * @brief     Plugin entry points for the Phase 5 Kokkos/HIP surface solver (AMD).
 *
 * @details Exports the GpuPluginAbi.h contract for the openswmm_gpu_hip
 *          plugin. Identical in shape to GpuPluginCuda.cpp — the probe advertises
 *          an AMD device and the factory constructs the Kokkos marcher
 *          — but the solver's execution space is Kokkos::HIP (selected by the
 *          OPENSWMM_GPU_EXECSPACE_HIP define the CMake target sets), so the
 *          whole RHS / preconditioner / vector pipeline runs device-resident.
 *
 *          Per strategy §6.1, this file plus a CMake branch, the ExecSpace
 *          typedef, and a vcpkg feature are the entire AMD delta: the solver and
 *          kernel sources are reused verbatim from the CUDA backend.
 *
 *          Kokkos is initialized lazily on first solver construction and is
 *          intentionally NOT finalized (same rationale as the CUDA plugin):
 *          only this plugin uses Kokkos, and finalizing at dlclose risks
 *          destroying device Views that outlive the call.
 *
 *          Compiles only with a ROCm toolchain (hipcc) against a HIP-enabled
 *          Kokkos. Not buildable on macOS/Apple Silicon.
 *
 * @ingroup engine_2d_gpu
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "../solver/GpuPluginAbi.h"
#include "../solver/SurfaceCapabilities.hpp"
#include "../solver/ISurfaceSolver.hpp"
#include "GpuPluginSupport.hpp"
#include <cstdio>
#include <mutex>
#include <stdexcept>

#include <Kokkos_Core.hpp>
#include <hip/hip_runtime.h>

#include <cstring>

namespace {
std::mutex initialization_mutex;

/**
 * @brief Describe one HIP device as the runtime numbers it, without initializing Kokkos.
 * @param[in] index Device index.
 * @param[out] out Record to fill.
 * @return 0 when the device exists; 1 when it does not, with the reason in out->reason.
 */
int describeDevice(int index, OpenSwmmGpuProbe* out) {
    openswmm::twoD::gpu::plugin::beginProbe(out, OPENSWMM_GPU_VENDOR_HIP,
                                            openswmm::twoD::kKokkosSurfaceCapabilities, index);
    int device_count = 0;
    if (hipGetDeviceCount(&device_count) != hipSuccess || device_count <= 0) {
        // No usable HIP device — tell the core to fall back to the CPU solver.
        std::snprintf(out->device_name, sizeof(out->device_name), "no HIP device");
        std::snprintf(out->reason, sizeof(out->reason), "no HIP device");
        return 1;
    }
    out->device_count = device_count;
    if (index < 0 || index >= device_count) {
        std::snprintf(out->reason, sizeof(out->reason),
                      "HIP device %d requested; this machine has %d (0 to %d)", index, device_count,
                      device_count - 1);
        return 1;
    }

    hipDeviceProp_t prop{};
    if (hipGetDeviceProperties(&prop, index) != hipSuccess) {
        std::snprintf(out->device_name, sizeof(out->device_name), "HIP device");
        return 0;
    }
    std::snprintf(out->device_name, sizeof(out->device_name), "%s", prop.name);
    out->device_mem_bytes = static_cast<unsigned long long>(prop.totalGlobalMem);
    std::snprintf(out->compute, sizeof(out->compute), "%s", prop.gcnArchName);
    char bus[sizeof(out->pci_bus_id)] = {};
    if (hipDeviceGetPCIBusId(bus, static_cast<int>(sizeof(bus)), index) == hipSuccess)
        std::snprintf(out->pci_bus_id, sizeof(out->pci_bus_id), "%s", bus);
    return 0; // usable device present
}

/**
 * @brief Initialize the plugin execution runtime once under a process-level mutex.
 * @param[in] requested Device index from the core, or -1 for the default device.
 * @throws std::runtime_error If Kokkos has already been finalized, or the requested device does
 * not exist.
 * @note Existing initialized Kokkos state is reused; this helper does not finalize it.
 * Initialization exceptions propagate to the enclosing factory/operation handler. Caller uses
 * the execution-owner thread.
 */
void ensureKokkosInitialized(int requested) {
    openswmm::twoD::gpu::plugin::initializeKokkosOnDevice(initialization_mutex, requested,
                                                          describeDevice);
}
} // namespace

extern "C" OPENSWMM_GPU_ABI int openswmm_gpu_probe(OpenSwmmGpuProbe* out) {
    return out == nullptr ? 1 : describeDevice(0, out);
}

extern "C" OPENSWMM_GPU_ABI int openswmm_gpu_probe_device(int index, OpenSwmmGpuProbe* out) {
    return out == nullptr ? 1 : describeDevice(index, out);
}

extern "C" OPENSWMM_GPU_ABI int openswmm_gpu_active_device(void) {
    return Kokkos::is_initialized() ? Kokkos::device_id() : -1;
}

extern "C" OPENSWMM_GPU_ABI void* openswmm_make_gpu_explicit_solver(const OpenSwmmGpuProbe* probe) {
    const int device = probe ? probe->requested_device : -1;
    return openswmm::twoD::gpu::plugin::make([device] { ensureKokkosInitialized(device); });
}

extern "C" OPENSWMM_GPU_ABI void* openswmm_make_gpu_network_marcher(const OpenSwmmGpuProbe* probe) {
    const int device = probe ? probe->requested_device : -1;
    return openswmm::twoD::gpu::plugin::makeNetworkMarcher(
        [device] { ensureKokkosInitialized(device); });
}

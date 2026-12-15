// SPDX-License-Identifier: Apache-2.0

/**
 * @file      GpuPluginSupport.hpp
 * @brief     Shared support for GPU execution plugins.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#pragma once
#include "../solver/GpuPluginAbi.h"
#include "ExplicitKokkosSurfaceSolver.hpp"
#include "../../hydraulics/fv/FvDeviceMarcher.hpp"
#include "../../hydraulics/fv/gpu/KokkosNetworkMarcher.hpp"
#if defined(OPENSWMM_GPU_EXECSPACE_OPENMP) || defined(OPENSWMM_GPU_EXECSPACE_CUDA)
#include "../../hydraulics/dw/DwDeviceMarcher.hpp"
#include "../../hydraulics/dw/gpu/KokkosDwMarcher.hpp"
#endif
#include <cstdio>
#include <cstring>
#include <exception>
#include <mutex>
#include <stdexcept>

#include <Kokkos_Core.hpp>

#ifndef OPENSWMM_GPU_BUILD_CONTRACT
#error "GPU plugins require the generated build contract"
#endif
namespace openswmm::twoD::gpu::plugin {
inline thread_local char error[512]{};

/**
 * @brief Start a probe record for one device: the fields every plugin fills the same way.
 * @param[out] out Caller record; zero-filled here.
 * @param[in] vendor An OpenSwmmGpuVendor value.
 * @param[in] capabilities OPENSWMM_GPU_CAP_* bits the plugin's solver implements.
 * @param[in] index Device the record describes.
 */
inline void beginProbe(OpenSwmmGpuProbe* out, int vendor, unsigned long long capabilities,
                       int index) noexcept {
    std::memset(out, 0, sizeof(*out));
    out->abi_version = OPENSWMM_GPU_ABI_VERSION;
    out->vendor = vendor;
    out->capabilities = capabilities;
    out->requested_device = -1;
    out->device_index = index;
}

/**
 * @brief Start the plugin's Kokkos runtime once per process, on the requested device.
 *
 * Kokkos aborts the process when asked for a device it cannot use, so a request is first checked
 * against the plugin's own description of that device and refused with an exception instead. A
 * runtime that already runs stays on its device; the core compares openswmm_gpu_active_device()
 * with its request and says a restart is needed.
 *
 * @tparam Describe Callable int(int index, OpenSwmmGpuProbe*), the plugin's device probe.
 * @param[in] mutex The plugin's initialization mutex.
 * @param[in] requested Device index, or a negative value for the backend's default device.
 * @param[in] describe Describes a device; nonzero with `reason` set when it cannot be used.
 * @throws std::runtime_error When Kokkos was finalized, or the requested device cannot be used.
 */
template <class Describe>
void initializeKokkosOnDevice(std::mutex& mutex, int requested, Describe describe) {
    std::lock_guard<std::mutex> lock(mutex);
    if (Kokkos::is_finalized())
        throw std::runtime_error("Kokkos runtime has already been finalized");
    if (Kokkos::is_initialized())
        return;
    Kokkos::InitializationSettings settings;
    if (requested >= 0) {
        OpenSwmmGpuProbe info{};
        if (describe(requested, &info) != 0)
            throw std::runtime_error(info.reason[0] ? info.reason : "the device cannot be used");
        settings.set_device_id(requested);
    }
    Kokkos::initialize(settings);
}
/**
 * @brief Construct a plugin-owned Kokkos surface marcher with thread-local diagnostics.
 * @tparam Initialize Callable type invocable with no arguments.
 * @param[in] initialize Borrowed/copied synchronous initialization callable; not retained. May
 * throw to refuse construction.
 * @param[in] metal True builds the Metal-backed marcher, false the default Kokkos one.
 * @return Owned ISurfaceSolver pointer as void*, or NULL on any exception, with bounded text
 * copied to the calling thread's error buffer.
 * @note Clears the previous diagnostic first. Requires the plugin's controlling thread;
 * destruction uses the matching plugin entry point. No exception escapes, and process-runtime
 * finalization is outside this helper.
 */
template <class Initialize> void* make(Initialize initialize, bool metal = false) noexcept {
    error[0] = '\0';
    try {
        initialize();
        return static_cast<ISurfaceSolver*>(new ExplicitKokkosSurfaceSolver(metal));
    } catch (const std::exception& e) {
        std::snprintf(error, sizeof error, "%s", e.what());
    } catch (...) {
        std::snprintf(error, sizeof error, "Unknown plugin initialization failure");
    }
    return nullptr;
}

/**
 * @brief Create the 1D network substep marcher after the backend runtime is initialized.
 *
 * @param[in] initialize Callable that initializes the backend's Kokkos runtime; may throw.
 * @param[in] metal True builds the Metal-backed network marcher, false the default Kokkos one.
 * @return Owning openswmm::fv::IFvDeviceMarcher* as void*, or nullptr with `error` set.
 */
template <class Initialize>
void* makeNetworkMarcher(Initialize initialize, bool metal = false) noexcept {
    error[0] = '\0';
    try {
        initialize();
        return static_cast<openswmm::fv::IFvDeviceMarcher*>(
            openswmm::fv::gpu::makeKokkosNetworkMarcher(metal));
    } catch (const std::exception& e) {
        std::snprintf(error, sizeof error, "%s", e.what());
    } catch (...) {
        std::snprintf(error, sizeof error, "Unknown plugin initialization failure");
    }
    return nullptr;
}

#if defined(OPENSWMM_GPU_EXECSPACE_OPENMP) || defined(OPENSWMM_GPU_EXECSPACE_CUDA)
/**
 * @brief Create the dynamic wave Picard loop after the backend runtime is initialized.
 *
 * @param[in] initialize Callable that initializes the backend's Kokkos runtime; may throw.
 * @return Owning openswmm::dynwave::IDwDeviceMarcher* as void*, or nullptr with `error` set.
 */
template <class Initialize> void* makeDwMarcher(Initialize initialize) noexcept {
    error[0] = '\0';
    try {
        initialize();
        return static_cast<openswmm::dynwave::IDwDeviceMarcher*>(
            openswmm::dynwave::gpu::makeKokkosDwMarcher());
    } catch (const std::exception& e) {
        std::snprintf(error, sizeof error, "%s", e.what());
    } catch (...) {
        std::snprintf(error, sizeof error, "Unknown plugin initialization failure");
    }
    return nullptr;
}
#endif
}
extern "C" OPENSWMM_GPU_ABI const char* openswmm_gpu_build_contract() {
    return OPENSWMM_GPU_BUILD_CONTRACT;
}
extern "C" OPENSWMM_GPU_ABI const char* openswmm_gpu_last_error() {
    return openswmm::twoD::gpu::plugin::error;
}
extern "C" OPENSWMM_GPU_ABI void openswmm_destroy_gpu_explicit_solver(void* solver) {
    delete static_cast<openswmm::twoD::ISurfaceSolver*>(solver);
}

extern "C" OPENSWMM_GPU_ABI void openswmm_destroy_gpu_network_marcher(void* marcher) {
    delete static_cast<openswmm::fv::IFvDeviceMarcher*>(marcher);
}

#if defined(OPENSWMM_GPU_EXECSPACE_OPENMP) || defined(OPENSWMM_GPU_EXECSPACE_CUDA)
extern "C" OPENSWMM_GPU_ABI void openswmm_destroy_gpu_dw_marcher(void* marcher) {
    delete static_cast<openswmm::dynwave::IDwDeviceMarcher*>(marcher);
}
#endif

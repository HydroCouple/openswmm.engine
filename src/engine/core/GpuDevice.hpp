/**
 * @file      GpuDevice.hpp
 * @brief     The GPU device this process asks its device backends (CUDA, HIP, SYCL) to run on.
 *
 * @details A machine can hold more than one GPU. Kokkos starts once per process, on one device,
 *          so the choice is a process setting, not a model option: swmm_gpu_set_device() sets
 *          it, and the OPENSWMM_GPU_DEVICE environment variable overrides it. Both factories (1D
 *          finite volume and 2D surface) read it before they start a device plugin. Host
 *          backends (OpenMP) have one device and ignore it.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_CORE_GPU_DEVICE_HPP
#define OPENSWMM_CORE_GPU_DEVICE_HPP

#include "../2d/solver/GpuPluginAbi.h"

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>

namespace openswmm::gpudevice {

/// The value swmm_gpu_set_device() stored: a device index, or -1 for the backend's default.
inline std::atomic<int>& stored() noexcept {
    static std::atomic<int> value{-1};
    return value;
}

/**
 * @brief Read OPENSWMM_GPU_DEVICE.
 * @param[out] index Receives the device index when the variable holds a whole number >= 0.
 * @return true when the variable is set to such a number; false when it is unset or holds
 * anything else (which is then ignored).
 */
inline bool fromEnvironment(int* index) noexcept {
    const char* text = std::getenv("OPENSWMM_GPU_DEVICE");
    if (!text || !*text)
        return false;
    char* end = nullptr;
    errno = 0;
    const long value = std::strtol(text, &end, 10);
    if (errno != 0 || *end != '\0' || value < 0 || value > 1024)
        return false;
    if (index)
        *index = static_cast<int>(value);
    return true;
}

/**
 * @brief The device the next device backend should start on.
 * @return OPENSWMM_GPU_DEVICE when set, else the stored choice; -1 means the backend's default
 * (its first device).
 */
inline int requested() noexcept {
    int index = -1;
    if (fromEnvironment(&index))
        return index;
    return stored().load(std::memory_order_relaxed);
}

using ProbeDeviceFn = int (*)(int, OpenSwmmGpuProbe*);
using ActiveDeviceFn = int (*)();

/**
 * @brief Point a plugin's probe record at the device this process asks for.
 *
 * Kokkos aborts the process when asked for a device it cannot use, so the plugin describes the
 * device first (openswmm_gpu_probe_device) and a device it refuses is reported, not requested.
 * Host backends and a default request leave the record as openswmm_gpu_probe() filled it.
 *
 * @param[in] probe_device The plugin's openswmm_gpu_probe_device, or null if it lacks one.
 * @param[in,out] info The record openswmm_gpu_probe() filled. On success with a device requested,
 * it describes that device and requested_device holds its index; otherwise requested_device is -1.
 * @param[out] reason Why the requested device cannot be used; untouched on success.
 * @return true when the plugin can run on the requested device, or none was requested.
 */
inline bool selectDevice(ProbeDeviceFn probe_device, OpenSwmmGpuProbe& info, std::string* reason) {
    info.requested_device = -1;
    const int device = requested();
    if (device < 0 || info.vendor == OPENSWMM_GPU_VENDOR_OPENMP)
        return true;
    OpenSwmmGpuProbe chosen{};
    const bool usable = probe_device && probe_device(device, &chosen) == 0 &&
                        chosen.abi_version == OPENSWMM_GPU_ABI_VERSION &&
                        chosen.vendor == info.vendor;
    if (!usable) {
        if (reason)
            *reason = !probe_device ? "the plugin cannot select a GPU device"
                      : chosen.reason[0] && std::memchr(chosen.reason, '\0', sizeof(chosen.reason))
                          ? std::string(chosen.reason)
                          : "GPU device " + std::to_string(device) + " cannot be used";
        return false;
    }
    chosen.capabilities = info.capabilities;
    chosen.requested_device = device;
    info = chosen;
    return true;
}

/**
 * @brief Name a selected plugin backend for reports and logs.
 * @param[in] backend Lower-case backend token, e.g. "cuda".
 * @param[in] info The record selectDevice() left.
 * @return "cuda (NAME)", or "cuda 1 (NAME)" when a device was requested.
 */
inline std::string label(const std::string& backend, const OpenSwmmGpuProbe& info) {
    const std::string index =
        info.requested_device >= 0 ? " " + std::to_string(info.requested_device) : std::string();
    return backend + index + " (" + info.device_name + ")";
}

/**
 * @brief Say when the plugin's Kokkos runs on another device than the one requested.
 *
 * Kokkos starts once per process, so a request made after a run started it elsewhere cannot take
 * effect until the process restarts.
 *
 * @param[in] active The plugin's openswmm_gpu_active_device, or null.
 * @param[in] backend Lower-case backend token.
 * @param[in] info The record the factory was given.
 * @return Empty when it runs where requested or nothing was requested; else one sentence.
 */
inline std::string mismatch(ActiveDeviceFn active, const std::string& backend,
                            const OpenSwmmGpuProbe& info) {
    if (info.requested_device < 0 || !active)
        return {};
    const int running = active();
    if (running < 0 || running == info.requested_device)
        return {};
    return "GPU device " + std::to_string(info.requested_device) +
           " was requested, but this process already runs " + backend + " on device " +
           std::to_string(running) + "; the change takes effect after a restart";
}

} // namespace openswmm::gpudevice

#endif // OPENSWMM_CORE_GPU_DEVICE_HPP

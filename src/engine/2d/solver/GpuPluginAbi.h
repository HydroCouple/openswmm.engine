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
 * @file      GpuPluginAbi.h
 * @brief     Stable C ABI between the core engine and an optional GPU solver plugin.
 *
 * @details The GPU backend
 *          ships as a SEPARATE shared library that the core discovers and
 *          dlopen()s at runtime; it is never linked into openswmm_engine.
 *          Discovery uses C symbols, but solver calls cross a C++ ABI.
 *          The core requires matching headers, host toolchain and build
 *          configuration before probing or constructing a solver.
 *
 *          The principal entry points are:
 *            - openswmm_gpu_probe()              — cheap capability query
 *            - openswmm_make_gpu_explicit_solver() — marcher factory
 *
 *          The factory returns an ISurfaceSolver* as a void* (the core casts
 *          it back); the core adapter dispatches calls and plugin-owned
 *          destruction through a single controlling thread.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_ENGINE_2D_GPU_PLUGIN_ABI_H
#define OPENSWMM_ENGINE_2D_GPU_PLUGIN_ABI_H

/*
 * Export/visibility marker for the two ABI entry points.
 *
 * The declaration here and the definition in each plugin .cpp must agree on
 * linkage or MSVC rejects the definition with C2375 ("redefinition; different
 * linkage") — a plain `extern "C"` declaration followed by an
 * `__declspec(dllexport)` definition is a mismatch. A plugin translation unit
 * defines OPENSWMM_GPU_PLUGIN_BUILD (see the gpu CMakeLists) so it both
 * declares and defines the symbols as dllexport. The core never link-imports
 * these (it resolves them via dlsym/GetProcAddress), so the non-plugin case is
 * a no-op marker.
 */
#if defined(_WIN32)
#if defined(OPENSWMM_GPU_PLUGIN_BUILD)
#define OPENSWMM_GPU_ABI __declspec(dllexport)
#else
#define OPENSWMM_GPU_ABI
#endif
#elif defined(__GNUC__)
#define OPENSWMM_GPU_ABI __attribute__((visibility("default")))
#else
#define OPENSWMM_GPU_ABI
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * v3: CVODE/ARKODE plugin solvers retired (D2, 2026-07-29) — the explicit marcher factory is the
 * only solver entry, and SurfaceStateData dropped the active_set pointer, so a v2 plugin would
 * mis-read the struct layout. v4: OpenSwmmGpuProbe gained requested_threads (core → plugin,
 * appended so the v3 prefix layout is unchanged) and the optional entry point
 */
/* v5: reject v3/v4 C++ vtables predating completedSourceTime and the current
 * state layouts. A matching build contract and plugin-owned destruction are
 * mandatory. Never accept an older version through a thread-count fallback. */
/* v6: SurfaceTransportState adds the canonical RK2 age-generation ledger;
 * SurfaceStateData offsets therefore change. Rebuild every surface plugin.
 * The independent C-only groundwater raw-recharge ABI remains v1. */
/* v7: SurfaceStateData adds accepted runtime-forcing rainfall receipts.
 * Rebuild surface plugins; independent raw groundwater recharge remains v1. */
/* v8: SurfaceStateData adds gross applied boundary-water transfer arrays.
 * Rebuild surface plugins; independent raw groundwater recharge remains v1. */
/* v9: SolverOptions2D adds the physical-time momentum smoothing reference
 * interval. Rebuild surface plugins to match the changed option layout. */
/* v10: ISurfaceSolver adds pinExternalSourceCells, so the vtable changes.
 * Rebuild surface plugins. */
/* v11: ISurfaceSolver adds last_coupling_interval (vtable change). */
/* v12: OpenSwmmGpuProbe gains capabilities (appended), the set of 2D configurations the plugin's
 * solver implements. The core refuses a plugin that lacks any capability the model requires.
 * ISurfaceSolver adds syncPinnedVolumes (vtable change). */
/* v13: ISurfaceSolver adds publishMomentumVelocity (vtable change). */
/* v14: SurfaceStateData adds the boundary species receipt arrays a plugin publishes
 * (boundary_requested_mass, boundary_applied_mass), so its layout changes. Capability bit 12
 * (surface heat exchange) is new. Rebuild surface plugins. */
/* v15: SurfaceTransportState adds the reaction stage request (SurfaceReactionStage), so the
 * SurfaceStateData layout changes. Rebuild surface plugins. */
/* v16: plugins export the 1D network substep marcher factory
 * (openswmm_make_gpu_network_marcher / openswmm_destroy_gpu_network_marcher). No existing
 * layout changes; the bump keeps a core from attaching a marcher built against other headers. */
/* v17: ISurfaceSolver adds the ledger residency entry points (bindLedgers, foldLedgers,
 * ensureHost, ledgersChangedOnHost), so the vtable changes. Rebuild surface plugins. */
/* v18: ISurfaceSolver adds registerHostCells and ensureHostCells (the surface arrays stay on the
 * device between publications), so the vtable changes. Rebuild surface plugins. */
/* v19: ISurfaceSolver adds saveStateOnDevice and refreshStatisticsOnDevice (the 30 s continuity,
 * velocity and statistics on the device), so the vtable changes. Rebuild surface plugins. */
/* v20: the 2D species masses and runoff volumes stay on the device (HostField gains kHostMass
 * and kHostRunoff). Rebuild surface plugins. */
/* v21: device selection. OpenSwmmGpuProbe gains requested_device (core -> plugin, like
 * requested_threads), device_index, compute, pci_bus_id and reason (appended). Plugins export
 * openswmm_gpu_probe_device and openswmm_gpu_active_device. */
/* v22: the 1D finite volume marcher runs the TPA pressure closure. fv::substep::Arrays gains the
 * tpa option, the cell_tpa flags and the flag pass's tpa_prev / tpa_eta_prev snapshots;
 * FvDeviceAdvance gains refresh_cells. */
/* v23: OpenMP and CUDA plugins export the dynamic wave Picard loop factory
 * (openswmm_make_gpu_dw_marcher / openswmm_destroy_gpu_dw_marcher). No existing layout changes;
 * the bump keeps a core from attaching a marcher built against other headers. */
#define OPENSWMM_GPU_ABI_VERSION 23

/**
 * @name Surface solver capabilities (OpenSwmmGpuProbe::capabilities)
 * One bit per 2D configuration a solver implements. The model's required set is computed by
 * requiredSurfaceCapabilities() (SurfaceCapabilities.hpp); a plugin serves a model only when it
 * advertises every required bit.
 * @{
 */
#define OPENSWMM_GPU_CAP_LOCAL_INERTIAL (1ull << 0)   /**< MOMENTUM_EQUATION LOCAL_INERTIAL */
#define OPENSWMM_GPU_CAP_DIFFUSIVE_WAVE (1ull << 1)   /**< MOMENTUM_EQUATION DIFFUSIVE_WAVE */
#define OPENSWMM_GPU_CAP_FULL_SWE (1ull << 2)         /**< MOMENTUM_EQUATION FULL_SWE, order 1 */
#define OPENSWMM_GPU_CAP_SWE_ORDER2 (1ull << 3)       /**< FULL_SWE with RECONSTRUCTION_ORDER 2 */
#define OPENSWMM_GPU_CAP_QUADS (1ull << 4)            /**< meshes with quadrilateral cells */
#define OPENSWMM_GPU_CAP_MOMENTUM_PHYSICS (1ull << 5) /**< Coriolis, turbulence, wall drag */
#define OPENSWMM_GPU_CAP_FRONT_REBUILD (1ull << 6)    /**< FRONT_REBUILD YES outside FULL_SWE */
#define OPENSWMM_GPU_CAP_TRANSPORT_LI (1ull << 7)     /**< transport rows, LOCAL_INERTIAL */
#define OPENSWMM_GPU_CAP_TRANSPORT_DW (1ull << 8)     /**< transport rows, DIFFUSIVE_WAVE */
#define OPENSWMM_GPU_CAP_TRANSPORT_SWE (1ull << 9)    /**< transport rows, FULL_SWE */
#define OPENSWMM_GPU_CAP_GROUNDWATER (1ull << 10)     /**< coupled 2D aquifer */
#define OPENSWMM_GPU_CAP_POROUS_HEAT (1ull << 11)     /**< porous ground heat */
#define OPENSWMM_GPU_CAP_SURFACE_HEAT (1ull << 12)    /**< surface heat exchange (COUPLED_HEAT) */
#define OPENSWMM_GPU_CAP_METAL_FACES (1ull << 13)     /**< Apple silicon Metal face worker */
#define OPENSWMM_GPU_CAP_SEALED_LIDS (1ull << 14)     /**< coupled nodes with a sealed lid */
#define OPENSWMM_GPU_CAP_SWE_HANCOCK (1ull << 15)     /**< ORDER2_TIME_SCHEME HANCOCK */
/** @} */

/** GPU vendor / backend identifier reported by a plugin. */
typedef enum OpenSwmmGpuVendor {
    OPENSWMM_GPU_VENDOR_NONE = 0,  /**< no usable device / stub          */
    OPENSWMM_GPU_VENDOR_CUDA = 1,  /**< NVIDIA (Kokkos CUDA)             */
    OPENSWMM_GPU_VENDOR_HIP = 2,   /**< AMD (Kokkos HIP)                 */
    OPENSWMM_GPU_VENDOR_SYCL = 3,  /**< Intel (Kokkos SYCL)             */
    OPENSWMM_GPU_VENDOR_OPENMP = 4 /**< CPU multithreaded (Kokkos OpenMP, Phase 1) */
} OpenSwmmGpuVendor;

/** Result of a capability probe. Filled by openswmm_gpu_probe(). */
typedef struct OpenSwmmGpuProbe {
    int abi_version;                     /**< must equal OPENSWMM_GPU_ABI_VERSION */
    int device_count;                    /**< number of usable devices (0 = none) */
    int vendor;                          /**< an OpenSwmmGpuVendor value           */
    char device_name[128];               /**< human-readable device name           */
    unsigned long long device_mem_bytes; /**< global memory of selected device     */
    /**
     * 0 = plugin default. Written by the core AFTER openswmm_gpu_probe() returns and BEFORE
     * openswmm_make_gpu_explicit_solver() is called; the plugin zero-fills it in the probe.
     * Device backends ignore it. The
     */
    int requested_threads;
    unsigned long long capabilities; /**< OPENSWMM_GPU_CAP_* bits the solver implements (v12) */
    /**
     * (v21) Device the plugin starts Kokkos on, as an index into the devices
     * openswmm_gpu_probe_device() describes; -1 is the backend's default (device 0). Written by
     * the core after the probe and before a factory call, like requested_threads; the probes set
     * it to -1. Host backends ignore it.
     */
    int requested_device;
    int device_index;    /**< (v21) device this record describes; 0 from openswmm_gpu_probe() */
    char compute[32];    /**< (v21) architecture, e.g. "8.9" or "gfx90a"; empty if unknown */
    char pci_bus_id[32]; /**< (v21) PCI address, e.g. "0000:65:00.0"; empty if unknown */
    char reason[256];    /**< (v21) why the device cannot be used; empty when it can */
} OpenSwmmGpuProbe;

/**
 * @brief Query the plugin for a usable GPU device.
 *
 * Must be cheap and side-effect-free beyond backend initialization.
 *
 * @param out  Caller-allocated struct to fill. Zero-initialized on entry by the plugin.
 * @return 0 on success with at least one usable device; non-zero if no device is available or
 * the probe failed. A non-zero return tells the core to fall back to the CPU solver.
 *
 * @note out must be non-NULL and point to a full current-ABI record; NULL returns nonzero.
 * Successful metadata strings are bounded NUL-terminated copies and requested_threads is reset
 * to zero.
 * @note Does not construct a solver or retain the record. Device probes may initialize driver
 * query state; the OpenMP probe advertises one host backend without initializing Kokkos. A
 * failed non-NULL probe can still overwrite metadata.
 */
OPENSWMM_GPU_ABI int openswmm_gpu_probe(OpenSwmmGpuProbe* out);

/**
 * @brief (v21) Describe one device the plugin can run on, without initializing Kokkos.
 *
 * Fills the record as openswmm_gpu_probe() does (device_count is the number of devices the
 * backend sees), for device @p index: its name, memory, compute architecture and PCI address.
 * A host backend has one device, index 0.
 *
 * @param[in] index Zero-based device index, as Kokkos numbers the backend's devices.
 * @param[out] out Caller-allocated record, zero-filled by the plugin; requested_device is -1.
 * @return 0 when the plugin can run on the device; nonzero when @p index is out of range, or the
 * plugin has no code for the device (the CUDA architecture check), with the reason in `reason`.
 * @note Starting Kokkos on a device it cannot use aborts the process, so the core asks here
 * before it requests a device.
 */
OPENSWMM_GPU_ABI int openswmm_gpu_probe_device(int index, OpenSwmmGpuProbe* out);

/**
 * @brief (v21) Device the plugin's Kokkos runtime runs on.
 *
 * Kokkos starts once per process, on one device, so a later request for another device runs on
 * this one until the process restarts.
 *
 * @return The device index, or -1 before Kokkos is initialized. A host backend returns 0 once
 * initialized. Read-only; initializes nothing.
 */
OPENSWMM_GPU_ABI int openswmm_gpu_active_device(void);

/**
 * @brief Construct the Kokkos explicit LTS marcher surface solver.
 *
 * The only solver factory in the contract: the core dlsym()s it and falls back to the serial CPU
 * ExplicitInertialSolver when a plugin does not export it. Implements BOTH cell closures (FLAT
 * and VFR). Returns an ISurfaceSolver* (as void*) owned by the caller, or NULL.
 *
 * @param[in] probe Optional borrowed current-ABI probe; OpenMP reads requested_threads and
 * device plugins ignore it. NULL selects backend defaults.
 * @return Plugin-allocated ISurfaceSolver pointer represented as void*, or NULL for
 * initialization/allocation failure. Obtain diagnostic text from openswmm_gpu_last_error().
 * @note No probe pointer is retained. The core must dispatch use and destruction on its
 * execution-owner thread, call openswmm_destroy_gpu_explicit_solver() exactly once, and keep the
 * library loaded until destruction. Kokkos initializes lazily and is not finalized by solver
 * destruction.
 */
OPENSWMM_GPU_ABI void* openswmm_make_gpu_explicit_solver(const OpenSwmmGpuProbe* probe);

/**
 * @brief v5 compatibility check, called BEFORE probe or factory.
 *
 * @details Borrow the plugin's generated C++ compatibility fingerprint.
 * @return Immutable NUL-terminated build-contract string owned by the loaded plugin, valid until
 * library unload. Do not modify/free it; copy if retained beyond unload.
 * @note Must be checked before probing or creating a solver. No runtime initialization,
 * allocation or solver ownership transfer.
 */
OPENSWMM_GPU_ABI const char* openswmm_gpu_build_contract(void);
/**
 * @brief Destroy on the execution owner through the allocating plugin.
 *
 * @details Destroy a solver using the same plugin that allocated it.
 * @param[in] solver Owned factory result from this loaded plugin; NULL is safe.
 * Foreign/already-destroyed pointers are unsupported.
 * @post Releases solver-owned host/device state without finalizing the process Kokkos runtime.
 * @note Call on the controlling execution-owner thread after all solver work/callers finish,
 * before unloading the plugin. Consumes the pointer; no status is returned.
 */
OPENSWMM_GPU_ABI void openswmm_destroy_gpu_explicit_solver(void* solver);
/**
 * @brief Last construction error on this controlling thread; plugin-owned text.
 *
 * @details Borrow the controlling thread's most recent factory diagnostic.
 * @return Plugin-owned NUL-terminated thread-local error text, empty after a successful factory
 * call. Do not free/modify; copy before the next factory call on that thread, thread exit, or
 * library unload.
 * @note Does not report arbitrary solver/runtime errors or clear the diagnostic.
 */
OPENSWMM_GPU_ABI const char* openswmm_gpu_last_error(void);

/**
 * @brief (v4, optional) Host thread count the plugin's Kokkos runtime is initialised with; 0
 * when not yet initialised or not a host backend.
 *
 * Kokkos initialises once per process, so this is the number every later solver in the process
 * will run with regardless of requested_threads. The core dlsym()s it optionally — a plugin that
 * does not export it is still accepted.
 *
 * @return Effective initialized host worker count, or zero before initialization/on a device
 * backend. Read-only process-level query; no runtime is initialized by this call.
 */
OPENSWMM_GPU_ABI int openswmm_gpu_host_threads(void);

/**
 * @brief (v16) Create the device substep marcher of the 1D finite volume network solver.
 *
 * @param[in] probe Probe record this plugin filled; requested_threads is honored by host backends.
 * @return Owning openswmm::fv::IFvDeviceMarcher* as void*, or NULL with the reason available from
 * openswmm_gpu_last_error. Destroy it with openswmm_destroy_gpu_network_marcher from this plugin.
 */
OPENSWMM_GPU_ABI void* openswmm_make_gpu_network_marcher(const OpenSwmmGpuProbe* probe);

/**
 * @brief (v16) Destroy a marcher through the plugin that allocated it; NULL is safe.
 * @param[in] marcher Owned result of openswmm_make_gpu_network_marcher from this loaded plugin.
 */
OPENSWMM_GPU_ABI void openswmm_destroy_gpu_network_marcher(void* marcher);

#if !defined(OPENSWMM_GPU_PLUGIN_BUILD) || defined(OPENSWMM_GPU_EXECSPACE_OPENMP) ||               \
    defined(OPENSWMM_GPU_EXECSPACE_CUDA)
/**
 * @brief (v23) Create the device Picard loop of the classic dynamic wave solver.
 *
 * @param[in] probe Probe record this plugin filled; requested_threads is honored by host backends.
 * @return Owning openswmm::dynwave::IDwDeviceMarcher* as void*, or NULL with the reason available
 * from openswmm_gpu_last_error. Destroy it with openswmm_destroy_gpu_dw_marcher from this plugin.
 */
OPENSWMM_GPU_ABI void* openswmm_make_gpu_dw_marcher(const OpenSwmmGpuProbe* probe);

/**
 * @brief (v23) Destroy a dynamic wave marcher through the plugin that allocated it; NULL is safe.
 * @param[in] marcher Owned result of openswmm_make_gpu_dw_marcher from this loaded plugin.
 */
OPENSWMM_GPU_ABI void openswmm_destroy_gpu_dw_marcher(void* marcher);
#endif

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* OPENSWMM_ENGINE_2D_GPU_PLUGIN_ABI_H */

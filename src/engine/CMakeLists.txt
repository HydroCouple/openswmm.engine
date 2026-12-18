#
# CMakeLists.txt - CMake configuration for the new openswmm_engine library
#
# Library name:    openswmm_engine
# CMake target:    openswmm::engine
# Output name:     openswmm.engine (libopenwmm.engine.so / openswmm.engine.dll)
#
# This is the new data-oriented, plugin-extensible, reentrant SWMM engine.
# It is built alongside the legacy engine (openswmm_legacy_engine) to allow
# side-by-side comparison during the transition period.
#
# Architecture:
#   - core/          : SWMMEngine lifecycle, SimulationContext (SoA), HotStartManager
#   - data/          : SoA data stores (NodeData, LinkData, SubcatchData, etc.)
#   - input/         : Tokenizer, SectionRegistry, CsvTimeSeriesReader
#   - hydrology/     : Runoff, Gage, Climate, Snow, Infiltration, LID
#   - hydraulics/    : Routing, DynamicWave, KinematicWave, TimestepController
#   - quality/       : QualityRouting, Treatment
#   - controls/      : Controls, RuleEngine
#   - output/        : IOThread, SimulationSnapshot, WriteTask
#   - plugins/       : PluginFactory, DefaultOutputPlugin, DefaultReportPlugin
#   - math/          : SIMD abstraction, OdeSolver, FindRoot
#
# See: docs/MASTER_IMPLEMENTATION_PLAN.md  Phase 2–7
#

cmake_minimum_required(VERSION 3.21)

# Collect all source files (excluding geopackage — built as a separate library)
file(GLOB_RECURSE OPENSWMM_ENGINE_SOURCES CONFIGURE_DEPENDS
    RELATIVE ${CMAKE_CURRENT_SOURCE_DIR}
    core/*.cpp
    data/*.cpp
    edit/*.cpp
    input/*.cpp
    hydrology/*.cpp
    hydraulics/*.cpp
    quality/*.cpp
    controls/*.cpp
    output/*.cpp
    plugins/*.cpp
    math/*.cpp
    transport/*.cpp
    io/*.cpp
)
list(FILTER OPENSWMM_ENGINE_SOURCES EXCLUDE REGEX "input/geopackage/.*")
# The Kokkos substep marcher of the 1D FV solver belongs to the GPU plugin
# (2d/gpu/CMakeLists.txt), never to the engine library.
list(FILTER OPENSWMM_ENGINE_SOURCES EXCLUDE REGEX "hydraulics/fv/gpu/.*")
# io/hdf5 is gated on OPENSWMM_WITH_HDF5 and re-added below when it is on.
list(FILTER OPENSWMM_ENGINE_SOURCES EXCLUDE REGEX "io/hdf5/.*")
# The checkpoint VFD is compiled with the optional mesh HDF5 writer below.
list(FILTER OPENSWMM_ENGINE_SOURCES EXCLUDE REGEX "io/CheckpointHdf5[.]cpp$")

# PORT v2 (2026-07-31): the uncertainty sidecar is being re-homed onto the
# explicit-marcher base incrementally (PORT_V2_PREFLIGHT.md). Its 1D sources
# (uncertainty/*.cpp) and 2D sources (2d/uncertainty/*) are NOT swept by these
# globs, so they sit inert until wired — each is listed explicitly as it lands.
# The one exception is hydraulics/SpectralCoarse.cpp (caught by hydraulics/*.cpp):
# it depends on the DW spectral_accel scaffolding that has not been re-applied to
# this base (and is flagged droppable), so exclude it until/unless that lands.
list(FILTER OPENSWMM_ENGINE_SOURCES EXCLUDE REGEX "hydraulics/SpectralCoarse.*")

# Shared graph-Laplacian eigensolver (reorthogonalized Lanczos + tridiagonal QL)
# backing both the 1D network ROM basis and the 2D MeshEigenBasis. Dimension-
# agnostic: it takes a CSR Laplacian and returns the k smallest nontrivial
# eigenpairs.
list(APPEND OPENSWMM_ENGINE_SOURCES uncertainty/GraphEigenBasis.cpp)

# 1D network spectral ROM. Built unconditionally: the 2D surface ROM links it
# for per-member 1D heads at coupling points (SpectralROM::applyCouplingFlux →
# SpectralROM1D::reconstructHead), and the 1D ROM stands alone without 2D.
list(APPEND OPENSWMM_ENGINE_SOURCES uncertainty/SpectralROM1D.cpp)

# Shared parameter-registry ensemble (PARAMETER_REGISTRY.md §6): generic LHS
# columns for any registered [UNCERTAINTY] source beyond the ROMs' built-in
# Manning/rainfall pair (e.g. a 1D INFLOW FORCING_VECTOR spec). Consumed by
# SWMMEngine::buildROM1D().
list(APPEND OPENSWMM_ENGINE_SOURCES uncertainty/UncertaintyEnsemble.cpp)
# SP3 (2026-10-03): CL-2b analytic SPDE (Whittle-Matern nu=2) reduced spatial
# basis. Consumer: COHERENCE CORR_LEN soft rainfall on both ROMs (SWMMEngine::
# buildRom1DSoftField, SurfaceRouter2D::buildGridSoftField). 2D-independent, so
# it lives in the base list like SpectralROM1D.cpp. Until SP3 it was compiled
# only into its own test targets; those direct compilations were removed when
# it landed here (two definitions of one class in one process is the ODR
# hazard this file's test notes already warn about).
list(APPEND OPENSWMM_ENGINE_SOURCES uncertainty/SpdeSpatialBasis.cpp)
# SR-6 (2026-10-05): per-subcatchment runoff elasticity for the soft-rain spread
# mapping (two perturbed runoff states through the unmodified kernel).
list(APPEND OPENSWMM_ENGINE_SOURCES uncertainty/RunoffElasticity.cpp)

file(GLOB_RECURSE OPENSWMM_ENGINE_HEADERS
    RELATIVE ${CMAKE_CURRENT_SOURCE_DIR}
    core/*.hpp
    data/*.hpp
    edit/*.hpp
    input/*.hpp
    hydrology/*.hpp
    hydraulics/*.hpp
    quality/*.hpp
    controls/*.hpp
    output/*.hpp
    plugins/*.hpp
    math/*.hpp
    transport/*.hpp
)
list(FILTER OPENSWMM_ENGINE_HEADERS EXCLUDE REGEX "input/geopackage/.*")

# ---- Library target ----
# WebAssembly (Emscripten) has no shared objects: the engine is built as a
# STATIC archive and linked into the consumer's .wasm (openswmm.engine.wasm).
# OPENSWMM_ENGINE_STATIC makes SWMM_ENGINE_API expand to nothing there.
if(EMSCRIPTEN)
    set(_OPENSWMM_ENGINE_LIB_TYPE STATIC)
else()
    set(_OPENSWMM_ENGINE_LIB_TYPE SHARED)
endif()

# NOTE: If there are no .cpp files yet (skeleton phase), use a placeholder.
# Remove this condition when real sources exist.
if(OPENSWMM_ENGINE_SOURCES)
    add_library(openswmm_engine ${_OPENSWMM_ENGINE_LIB_TYPE} ${OPENSWMM_ENGINE_SOURCES})
else()
    # Placeholder object library until sources are written
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/placeholder.cpp
         "// OpenSWMM Engine — placeholder (Phase 2+ sources not yet written)\n"
         "// See docs/MASTER_IMPLEMENTATION_PLAN.md\n")
    add_library(openswmm_engine ${_OPENSWMM_ENGINE_LIB_TYPE} ${CMAKE_CURRENT_BINARY_DIR}/placeholder.cpp)
endif()

if(EMSCRIPTEN)
    target_compile_definitions(openswmm_engine PUBLIC OPENSWMM_ENGINE_STATIC)
endif()

# ---- Alias targets ----
add_library(openswmm::engine ALIAS openswmm_engine)

include(${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/EngineAbi.cmake)
openswmm_configure_engine_abi()

include(${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/GpuContract.cmake)
openswmm_gpu_contract(openswmm_engine)

# ---- Output name ----
set_target_properties(openswmm_engine PROPERTIES
    OUTPUT_NAME   "openswmm.engine"
    VERSION       ${PROJECT_VERSION}
    SOVERSION     ${PROJECT_VERSION_MAJOR}
    CXX_VISIBILITY_PRESET      default
    C_VISIBILITY_PRESET        default
    VISIBILITY_INLINES_HIDDEN  OFF
    # Use explicit export macros instead of CMake auto-export scanning.
    # Auto-export invokes __create_def on object files and is brittle on
    # Windows CI toolchains.
    WINDOWS_EXPORT_ALL_SYMBOLS OFF
)

# ---- C++ standard ----
target_compile_features(openswmm_engine PUBLIC cxx_std_20)

# ---- Include directories ----
target_include_directories(openswmm_engine
    PUBLIC
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include/openswmm/engine>
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include/openswmm/plugin_sdk>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}>
        $<INSTALL_INTERFACE:include>
        $<INSTALL_INTERFACE:include/openswmm/engine>
        $<INSTALL_INTERFACE:include/openswmm/plugin_sdk>
        # Lets installed-engine consumers resolve the quoted
        # `#include "legacy_version.h"` (generated header installed by
        # src/legacy/engine) without referencing the legacy target's BINARY_DIR.
        $<INSTALL_INTERFACE:include/openswmm/legacy/engine>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
)

# ---- Link against common interface ----
target_link_libraries(openswmm_engine
    PUBLIC
        openswmm_common
    PRIVATE
        # On macOS, libm is part of libSystem and HDF5 already pulls in
        # -lm transitively — adding it here produces an "ignoring duplicate
        # libraries: '-lm'" ld warning. Restrict to non-APPLE UNIX.
        $<$<AND:$<NOT:$<BOOL:$<CXX_COMPILER_ID:MSVC>>>,$<NOT:$<PLATFORM_ID:Darwin>>>:m>
)

# ---- Threads (for IOThread) ----
# Emscripten: single-threaded build (no -pthread / SharedArrayBuffer);
# IOThread runs synchronously there (see output/IOThread.cpp).
if(NOT EMSCRIPTEN)
    find_package(Threads REQUIRED)
    target_link_libraries(openswmm_engine PRIVATE Threads::Threads)
endif()

# ---- OpenMP (for parallel solver loops) ----
# macOS/AppleClang is the only platform where the stock FindOpenMP cannot
# locate OpenMP on its own (Homebrew libomp): there we add the project cmake/
# dir to the module path and use the custom finder. On Linux/Windows the stock
# FindOpenMP discovers the compiler's OpenMP — and is also what Kokkos'
# find_dependency(OpenMP) resolves to at find_package(Kokkos) time — so we
# must NOT put cmake/FindOpenMP.cmake on the module path there (it is Apple-only
# and would shadow stock, breaking that transitive find).
if(APPLE)
    list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
    include(${PROJECT_SOURCE_DIR}/cmake/FindOpenMP.cmake)
elseif(NOT EMSCRIPTEN)
    find_package(OpenMP)
elseif(CMAKE_CXX_FLAGS MATCHES "-fopenmp")
    # Emscripten 6.0.9+ ships an OpenMP runtime over WebAssembly threads; a WASM
    # package opts in by compiling with -fopenmp -pthread, and only then do the
    # parallel solver loops make sense there.
    find_package(OpenMP)
endif()

if(OpenMP_FOUND OR TARGET OpenMP::OpenMP_CXX)
    target_link_libraries(openswmm_engine PRIVATE OpenMP::OpenMP_CXX)
    target_compile_definitions(openswmm_engine PRIVATE SWMM_USE_OPENMP)
    message(STATUS "OpenSWMM Engine: OpenMP enabled for parallel solver loops")
else()
    message(STATUS "OpenSWMM Engine: OpenMP not found — single-threaded solver")
endif()

# ---- Runoff / infiltration / 2D subsurface event counters ----
# core/RunoffProfile.hpp: per-subarea and per-layer counters printed on the
# [PERF-PROCESS-COUNTS] line under OPENSWMM_PERF=1. They sit in the hot kernels,
# so a shipping build compiles them out.
option(OPENSWMM_RUNOFF_PROFILE "Compile the runoff / infiltration / ODE / 2D subsurface event counters (profiling builds only)" OFF)
if(OPENSWMM_RUNOFF_PROFILE)
    target_compile_definitions(openswmm_engine PRIVATE OPENSWMM_RUNOFF_PROFILE)
    message(STATUS "OpenSWMM Engine: runoff profile counters compiled in")
endif()

# ---- Platform-specific DLL loading ----
# Emscripten: dlopen() is in libc (returns NULL without -sMAIN_MODULE), no -ldl.
if(UNIX AND NOT APPLE AND NOT EMSCRIPTEN)
    target_link_libraries(openswmm_engine PRIVATE dl)
elseif(APPLE)
    # dl is part of libSystem on macOS
endif()

# ---- CBLAS (PR H4 — quantile-reconstruction GEMM) ----
# Apple's Accelerate framework ships a full CBLAS implementation as part of
# the base OS (zero new deps, per the H4 spec) and is the only platform this
# PR wires up directly. Elsewhere, SpectralROM1D/SpectralROM fall back to a
# portable triple-loop GEMM (OPENSWMM_HAVE_CBLAS undefined) -- correct
# everywhere, just not BLAS-accelerated off Apple. Adding a system BLAS
# (OpenBLAS/MKL) dependency for Linux/Windows is explicitly out of scope here.
if(APPLE)
    find_library(ACCELERATE_FRAMEWORK Accelerate)
    if(ACCELERATE_FRAMEWORK)
        target_link_libraries(openswmm_engine PRIVATE ${ACCELERATE_FRAMEWORK})
        target_compile_definitions(openswmm_engine PRIVATE OPENSWMM_HAVE_CBLAS)
        message(STATUS "OpenSWMM Engine: CBLAS via Accelerate framework enabled (quantile-reconstruction GEMM)")
    else()
        message(STATUS "OpenSWMM Engine: Accelerate framework not found — quantile reconstruction uses the portable fallback")
    endif()
else()
    message(STATUS "OpenSWMM Engine: no CBLAS wired on this platform — quantile reconstruction uses the portable fallback")
endif()

# ---- SIMD compiler flags ----
option(OPENSWMM_FORCE_SCALAR "Disable SIMD intrinsics; use scalar fallback only" OFF)

if(OPENSWMM_FORCE_SCALAR)
    target_compile_definitions(openswmm_engine PRIVATE OPENSWMM_SIMD_SCALAR=1)
    message(STATUS "OpenSWMM Engine: SIMD disabled — using scalar fallback")
else()
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
            # Enable AVX2 + FMA for SIMD acceleration (x86_64)
            target_compile_options(openswmm_engine PRIVATE -mavx2 -mfma)
        elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
            # ARM64: NEON is part of the baseline ISA, so the default target
            # already vectorises the hot loops (XSectBatch, DynamicWave
            # momentum kernels). -mcpu=native is opt-in (OPENSWMM_NATIVE_CPU,
            # root CMakeLists.txt): on an SVE build host it emits SVE, and the
            # library then dies with SIGILL on CPUs without it.
            if(OPENSWMM_NATIVE_CPU)
                include(CheckCXXCompilerFlag)
                check_cxx_compiler_flag("-mcpu=native" OPENSWMM_HAVE_MCPU_NATIVE)
                if(OPENSWMM_HAVE_MCPU_NATIVE)
                    target_compile_options(openswmm_engine PRIVATE -mcpu=native)
                    message(STATUS "OpenSWMM Engine: -mcpu=native (OPENSWMM_NATIVE_CPU); "
                                   "the library needs this machine's CPU features")
                endif()
            endif()
        endif()
    elseif(MSVC)
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|x86")
            target_compile_options(openswmm_engine PRIVATE /arch:AVX2)
        endif()
        # MSVC ARM64: NEON always available, no flag needed
    endif()
endif()

# ---- Fast geometry / Manning kernels (opt-IN; default OFF) ----
# The fast cross-section table lookup (reciprocal-multiply + `*inv_delta`, no
# per-element IEEE divide) and the fast Manning friction (x*cbrt(x) instead of
# libm pow) are together ~10% faster DW routing, but they are NOT bit-exact vs
# legacy (ULP-level per lookup; the error accumulates over a long run — on the
# East Boston 5-day model, ON diverges from legacy at routing step 1, OFF stays
# bit-identical for 133,472 steps).
#
# They default OFF because the SHIPPED engine — the one the GUI loads — must be
# bit-identical to the legacy engine: that is what makes a v6-vs-5.x comparison
# in the GUI a parity comparison rather than an apples-to-oranges one. Perf is
# opt-in, via the `<Platform>-fast` configure presets (or -D...=ON directly).
#
# BOTH must be ON to get the speedup and BOTH OFF for parity; do not mix.
option(OPENSWMM_FAST_XSECT_LOOKUP
    "Fast cross-section table lookup (reciprocal-multiply; NOT bit-exact vs legacy)" OFF)
option(OPENSWMM_FAST_MANNING_POW
    "Fast Manning friction via cbrt instead of libm pow (NOT bit-exact vs legacy)" OFF)
if(OPENSWMM_FAST_XSECT_LOOKUP)
    target_compile_definitions(openswmm_engine PRIVATE SWMM_XSECT_FAST_LOOKUP)
endif()
if(OPENSWMM_FAST_MANNING_POW)
    target_compile_definitions(openswmm_engine PRIVATE SWMM_FAST_MANNING_POW)
endif()
if(OPENSWMM_FAST_XSECT_LOOKUP OR OPENSWMM_FAST_MANNING_POW)
    message(STATUS "OpenSWMM Engine: fast kernels — xsect_lookup=${OPENSWMM_FAST_XSECT_LOOKUP}"
            " manning_pow=${OPENSWMM_FAST_MANNING_POW}"
            " (~10% faster DW routing, NOT bit-exact vs legacy — do not ship)")
else()
    message(STATUS "OpenSWMM Engine: fast kernels OFF — bit-exact vs legacy (shipping default)")
endif()

# ---- Force-optimized override (for Debug parent builds) ----
# When the engine is consumed as a subdirectory by a parent project that's
# in Debug mode (e.g. a GUI under active development), CMAKE_BUILD_TYPE=Debug
# normally collapses -O3 to -O0 and disables LTO. The engine is a stable
# dependency in those scenarios — runtime perf, not engine debuggability,
# is what matters — so this option lets a parent force the engine targets
# to compile with the Darwin/Linux preset Release flags as PRIVATE target
# options, overriding the parent's Debug flags for engine TUs only.
option(OPENSWMM_ENGINE_FORCE_OPTIMIZED
    "Always compile engine targets with optimized flags, even in Debug builds" OFF)
if(OPENSWMM_ENGINE_FORCE_OPTIMIZED AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
    target_compile_options(openswmm_engine PRIVATE
        -O2 -fdata-sections -ffunction-sections
        -fno-fast-math -ffp-contract=off -fno-math-errno)
    message(STATUS "OpenSWMM Engine: OPENSWMM_ENGINE_FORCE_OPTIMIZED ON → "
            "compiling engine with -O2 + section-gc regardless of CMAKE_BUILD_TYPE")
endif()

# ---- Link-time optimization (IPO/LTO) ----
# Enables cross-translation-unit inlining and dead-code elimination. Critical
# for performance when hot-path functions (fastmath::pow4_3, SIMD helpers,
# per-conduit dispatch) cross TU boundaries. Guarded by compiler support check
# to avoid failures on toolchains that lack bitcode linkers.
if(NOT DEFINED OPENSWMM_ENABLE_LTO)
    set(OPENSWMM_ENABLE_LTO ON CACHE BOOL "Enable interprocedural / link-time optimization for Release builds")
endif()
# musl libc (Alpine / musllinux wheels): the `fortify-headers` package (pulled in
# by `build-base`) wraps stdio in `always_inline` gnu_inline functions that GCC
# cannot inline during the `-flto` link ("inlining failed in call to
# 'always_inline' 'vsnprintf': function body can be overwritten at link time"),
# which aborts the engine shared-library link. LTO + fortify-headers is a
# known-broken combination on musl; disable IPO there. glibc (manylinux),
# macOS, and Windows keep LTO. check_ipo_supported() does NOT catch this — its
# probe program never includes the fortify stdio wrappers.
if(OPENSWMM_ENABLE_LTO AND CMAKE_CXX_COMPILER)
    execute_process(COMMAND "${CMAKE_CXX_COMPILER}" -dumpmachine
                    OUTPUT_VARIABLE OPENSWMM_TARGET_TRIPLE
                    OUTPUT_STRIP_TRAILING_WHITESPACE
                    ERROR_QUIET)
    if(OPENSWMM_TARGET_TRIPLE MATCHES "musl")
        set(OPENSWMM_ENABLE_LTO OFF)
        message(STATUS "OpenSWMM Engine: IPO/LTO disabled on musl libc "
                       "(${OPENSWMM_TARGET_TRIPLE}) — fortify-headers + LTO incompatible")
    endif()
endif()
if(OPENSWMM_ENABLE_LTO AND
   (OPENSWMM_ENGINE_FORCE_OPTIMIZED OR NOT CMAKE_BUILD_TYPE STREQUAL "Debug"))
    include(CheckIPOSupported)
    check_ipo_supported(RESULT OPENSWMM_IPO_SUPPORTED OUTPUT OPENSWMM_IPO_ERROR)
    if(OPENSWMM_IPO_SUPPORTED)
        set_property(TARGET openswmm_engine PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
        message(STATUS "OpenSWMM Engine: IPO/LTO enabled")
    else()
        message(STATUS "OpenSWMM Engine: IPO/LTO not supported by toolchain (${OPENSWMM_IPO_ERROR}); skipping")
    endif()
endif()

# ---- Export macros ----
include(GenerateExportHeader)
set(OPENSWMM_ENGINE_EXPORT_DOCUMENTATION [=[
/**
 * @file      openswmm_engine_export.h
 * @brief     Build-generated visibility and deprecation macros for the engine API.
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */
]=])
generate_export_header(openswmm_engine
    BASE_NAME            openswmm_engine
    EXPORT_MACRO_NAME    SWMM_ENGINE_API
    EXPORT_FILE_NAME     openswmm_engine_export.h
    STATIC_DEFINE        OPENSWMM_ENGINE_STATIC
    CUSTOM_CONTENT_FROM_VARIABLE OPENSWMM_ENGINE_EXPORT_DOCUMENTATION
)

file(COPY ${CMAKE_CURRENT_BINARY_DIR}/openswmm_engine_export.h
    DESTINATION ${PROJECT_SOURCE_DIR}/include/openswmm/engine
)

# ---- Preprocessor definitions ----
if(WIN32)
    target_compile_definitions(openswmm_engine PRIVATE SWMM_OS_WINDOWS)
elseif(APPLE)
    target_compile_definitions(openswmm_engine PRIVATE SWMM_OS_MACOS)
elseif(UNIX)
    target_compile_definitions(openswmm_engine PRIVATE SWMM_OS_LINUX)
endif()

# ---- RPATH ----
# INSTALL_RPATH: wheel layout — external bundled deps (libomp etc.) placed by
# delocate/auditwheel land in openswmm/.dylibs/, one level above openswmm/engine/.
# For standalone cmake --install the system finds libomp via its own search path.
# CMAKE_INSTALL_RPATH_USE_LINK_PATH (set globally) appends the linked-library
# directory automatically, so consumers can always locate this dylib.
#
# BUILD_WITH_INSTALL_RPATH is left FALSE (the global default) so that the
# build-tree binary uses CMake's automatically-computed build rpath (link dirs)
# rather than the wheel-layout path that does not exist in the build tree.
if(APPLE)
    # @loader_path/../.dylibs : wheel layout (delocate places bundled deps there)
    # @loader_path             : sibling-co-located deps when consumer puts the
    #                            engine + its deps in the same dir
    # @loader_path/../bin      : standalone install (cmake --install) — deps are
    #                            bundled into bin/, engine .dylib lives in lib/
    # @loader_path/../lib      : sibling lib dir (engine.dylib's lib/)
    set(LIB_ROOT "@loader_path/../.dylibs;@loader_path;@loader_path/../bin;@loader_path/../lib")
elseif(UNIX)
    set(LIB_ROOT "$ORIGIN/../.dylibs;$ORIGIN;$ORIGIN/../bin;$ORIGIN/../lib")
else()
    set(LIB_ROOT "")
endif()

if(NOT WIN32)
    set_target_properties(openswmm_engine PROPERTIES
        MACOSX_RPATH  TRUE
        INSTALL_RPATH "${LIB_ROOT}"
    )
endif()

# Keep vendored static dependencies (HDF5, SQLite) PRIVATE at the dynamic-symbol
# level, not just the link interface. Linking them PRIVATE keeps them out of the
# CMake usage requirements, but the static archives' symbols still land in this
# dylib's export table with default visibility (e.g. ~3.5k _H5* symbols). A
# consumer that ALSO links its own copy — the GUI links HDF5 for its 2D mesh
# reader and SQLite transitively via GDAL — then cross-binds some calls to this
# dylib's copy and crashes in HDF5's atexit teardown (H5_term_library →
# H5I_clear_type operating on a foreign HDF5's global state). Hiding these from
# the export table makes each binary use its own copy end-to-end, regardless of
# version. (Kokkos is not hidden here: no current consumer links its
# own copy, and the GPU plugin carries its own statically.)
if(APPLE)
    target_link_options(openswmm_engine PRIVATE
        "LINKER:-unexported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/macos_unexported_symbols.txt")
endif()

# ---- Install ----
install(
    TARGETS openswmm_engine
    EXPORT  OpenSWMMEngineTargets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

# Bundle imported third-party runtime libraries next to the executables that
# consume openswmm_engine. The CLI install (src/cli/CMakeLists.txt) already
# captures the full closure via RUNTIME_DEPENDENCIES; this block exists for
# downstream consumers who install openswmm_engine without an executable
# (e.g. a Python wheel built standalone outside cibuildwheel, or a sibling
# C++ project that links the engine). Co-locating in bin/ matches the RPATH
# already configured on the engine ("@loader_path/../.dylibs" stays for the
# wheel path; "@loader_path" + "$ORIGIN" cover the standalone-install path).
openswmm_install_runtime_deps(${CMAKE_INSTALL_BINDIR}
    hdf5::hdf5-shared
    unofficial::sqlite3::sqlite3
    SQLite::SQLite3
)

install(
    DIRECTORY ${PROJECT_SOURCE_DIR}/include/openswmm/engine
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/openswmm
    FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp"
)

# ---- Copy to build tree for testing ----
add_custom_command(TARGET openswmm_engine POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy
        $<TARGET_FILE:openswmm_engine>
        ${CMAKE_BINARY_DIR}/bin/$<CONFIG>/$<TARGET_FILE_NAME:openswmm_engine>
)

# ---- Internal static library for MSVC unit tests ----
# On Windows, unit tests that exercise internal (non-exported) C++ symbols
# cannot link against the shared DLL since WINDOWS_EXPORT_ALL_SYMBOLS is OFF.
# We build a matching STATIC library with OPENSWMM_ENGINE_STATIC defined so
# SWMM_ENGINE_API resolves to nothing, making all symbols directly available.
# This avoids fragile per-test target_sources tracking of transitive deps.
if(MSVC AND OPENSWMM_BUILD_UNIT_TESTS)
    add_library(openswmm_engine_internal STATIC ${OPENSWMM_ENGINE_SOURCES})
    add_library(openswmm::engine_internal ALIAS openswmm_engine_internal)
    openswmm_gpu_contract(openswmm_engine_internal)
    target_link_libraries(openswmm_engine_internal PRIVATE Threads::Threads)

    target_compile_features(openswmm_engine_internal PUBLIC cxx_std_20)
    target_compile_definitions(openswmm_engine_internal
        PUBLIC  OPENSWMM_ENGINE_STATIC
        PRIVATE SWMM_OS_WINDOWS
    )

    target_include_directories(openswmm_engine_internal
        PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include/openswmm/engine>
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include/openswmm/plugin_sdk>
            $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}>
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}
    )

    target_link_libraries(openswmm_engine_internal
        PUBLIC  openswmm_common
        PRIVATE Threads::Threads
    )

    if(OpenMP_FOUND OR TARGET OpenMP::OpenMP_CXX)
        target_link_libraries(openswmm_engine_internal PRIVATE OpenMP::OpenMP_CXX)
        target_compile_definitions(openswmm_engine_internal PRIVATE SWMM_USE_OPENMP)
    endif()

    if(OPENSWMM_FORCE_SCALAR)
        target_compile_definitions(openswmm_engine_internal PRIVATE OPENSWMM_SIMD_SCALAR=1)
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|x86")
        target_compile_options(openswmm_engine_internal PRIVATE /arch:AVX2)
    endif()

    # Fast kernels (default ON) — must match the shared engine so MSVC unit
    # tests exercise the same build variant.
    if(OPENSWMM_FAST_XSECT_LOOKUP)
        target_compile_definitions(openswmm_engine_internal PRIVATE SWMM_XSECT_FAST_LOOKUP)
    endif()
    if(OPENSWMM_FAST_MANNING_POW)
        target_compile_definitions(openswmm_engine_internal PRIVATE SWMM_FAST_MANNING_POW)
    endif()

    message(STATUS "OpenSWMM Engine: internal STATIC library enabled for MSVC unit tests")
endif()

# ---- D2: HydroCouple component discovery (program plan §B.2.2) ----
# The interface headers only (D-C6: never HydroCoupleSDK). PRIVATE: the
# engine's public headers expose no HydroCouple type, so consumers of the
# engine do not inherit the dependency. Applied to the MSVC test twin too,
# since it compiles the same sources.
if(OPENSWMM_WITH_HYDROCOUPLE)
    find_package(nlohmann_json CONFIG REQUIRED)
    foreach(_hc_tgt openswmm_engine openswmm_engine_internal)
        if(TARGET ${_hc_tgt})
            target_link_libraries(${_hc_tgt} PRIVATE HydroCouple::HydroCouple nlohmann_json::nlohmann_json)
            target_compile_definitions(${_hc_tgt} PRIVATE OPENSWMM_HAS_HYDROCOUPLE=1)
        endif()
    endforeach()
endif()

# ---- Optional 2D Surface Routing Module ----
if(OPENSWMM_BUILD_2D)
    # Collect 2D source files. The explicit local-inertial LTS marcher is the
    # only integrator (D2 retirement, 2026-07-29): no SUNDIALS, no hypre, no
    # global linear solve anywhere in the 2D module.
    file(GLOB_RECURSE OPENSWMM_2D_SOURCES CONFIGURE_DEPENDS
        RELATIVE ${CMAKE_CURRENT_SOURCE_DIR}
        2d/data/*.cpp
        2d/gw/*.cpp
        2d/quality/*.cpp   # S7
        2d/heat/*.cpp
        2d/infil/*.cpp
        2d/subsurface/*.cpp
        2d/mesh/*.cpp
        2d/solver/SurfaceFluxCalculator.cpp
        2d/coupling/*.cpp
        2d/input/*.cpp
        2d/SurfaceRouter2D.cpp
        2d/SurfaceRouterCheckpoint.cpp
        2d/api/*.cpp
    )

    # Explicit local-inertial marcher (the 2D integrator) + its unique-edge
    # CSR layout.
    list(APPEND OPENSWMM_2D_SOURCES 2d/solver/InertialEdges.cpp)
    list(APPEND OPENSWMM_2D_SOURCES 2d/solver/MomentumPhysics2D.cpp)
    list(APPEND OPENSWMM_2D_SOURCES 2d/solver/ExplicitInertialSolver.cpp)
    list(APPEND OPENSWMM_2D_SOURCES 2d/solver/ExplicitInertialCheckpoint.cpp)

    # Runtime backend selector (dlopen of the optional GPU plugin; serial CPU
    # fallback). Lives in the core — it owns the CPU↔plugin decision — but
    # pulls in no Kokkos/GPU dependency itself.
    list(APPEND OPENSWMM_2D_SOURCES 2d/solver/SurfaceSolverFactory.cpp)
    if(OPENSWMM_ENABLE_METAL_FACES)
        set_property(SOURCE 2d/solver/SurfaceSolverFactory.cpp APPEND PROPERTY
            COMPILE_DEFINITIONS OPENSWMM_ENABLE_METAL_FACES)
    endif()
    # WebGPU marcher (browser build). Only its own TU includes webgpu.h; the factory sees a
    # plain C++ header. The emdawnwebgpu port supplies the C API and its JavaScript glue.
    if(OPENSWMM_ENABLE_WEBGPU)
        list(APPEND OPENSWMM_2D_SOURCES 2d/webgpu/WebGpuSurfaceSolver.cpp)
        set_property(SOURCE 2d/solver/SurfaceSolverFactory.cpp APPEND PROPERTY
            COMPILE_DEFINITIONS OPENSWMM_ENABLE_WEBGPU)
        set_property(SOURCE 2d/webgpu/WebGpuSurfaceSolver.cpp APPEND PROPERTY
            COMPILE_OPTIONS --use-port=emdawnwebgpu)
        target_link_options(openswmm_engine PUBLIC --use-port=emdawnwebgpu)
    endif()

    # Default2DOutputPlugin writes the [2D_OPTIONS] OUTPUT_FILE results as
    # CF-1.11/UGRID-1.0 HDF5. It is the 2D module's only HDF5 user, so
    # OPENSWMM_2D_HDF5_OUTPUT=OFF builds the solver without HDF5 (the
    # WebAssembly build does): OUTPUT_FILE is then ignored with a warning and
    # results are read through the swmm_2d_* API.
    if(OPENSWMM_2D_HDF5_OUTPUT)
        list(APPEND OPENSWMM_2D_SOURCES 2d/output/Default2DOutputPlugin.cpp
            2d/output/Default2DOutputCheckpoint.cpp
            io/CheckpointHdf5.cpp)
    endif()
    # Surface uncertainty ROM: the mesh eigenbasis it projects onto, the
    # deviation-form ensemble integrator itself, and the correlated-field
    # generator for spatial parameter perturbation. All read mesh + state only
    # (never solver internals), so they are integrator-independent and owned by
    # SurfaceRouter2D rather than by any backend.
    list(APPEND OPENSWMM_2D_SOURCES 2d/uncertainty/MeshEigenBasis.cpp)
    list(APPEND OPENSWMM_2D_SOURCES 2d/uncertainty/DeviationOperator2D.cpp)
    list(APPEND OPENSWMM_2D_SOURCES 2d/uncertainty/SpectralROM.cpp)
    list(APPEND OPENSWMM_2D_SOURCES 2d/uncertainty/CorrelatedFieldGenerator.cpp)

    # SR-2c deterministic gridded rainfall: the HDF5 grid-plane reader
    # (already required by Default2DOutputPlugin below, so no new dependency)
    # consumed by SurfaceRouter2D::initGridRainfall(), and the [SOFT_RAINFALL_GRID]
    # parser (registerSoftRainfallGridSection) that produces the grid-source specs
    # it's called with. NOT registerQualityUncertaintySection from the same file
    # (superseded by register2DSections' own general LAYER-aware [UNCERTAINTY]
    # handler) — the file compiles as a unit regardless, only the one function
    # is ever called.
    list(APPEND OPENSWMM_2D_SOURCES uncertainty/GridFileReader.cpp)
    list(APPEND OPENSWMM_2D_SOURCES uncertainty/QualityUncertaintyHandler.cpp)

    target_sources(openswmm_engine PRIVATE ${OPENSWMM_2D_SOURCES})

    if(OPENSWMM_PORTABLE_2D_MATH)
        # 2d/Math2D.hpp routes the subsurface's exp/expm1/log/log1p/pow to math/PortableMath.
        target_compile_definitions(openswmm_engine PRIVATE OPENSWMM_PORTABLE_2D_MATH=1)
        if(TARGET openswmm_engine_internal)
            target_compile_definitions(openswmm_engine_internal PRIVATE OPENSWMM_PORTABLE_2D_MATH=1)
        endif()
    endif()

    if(OPENSWMM_2D_HDF5_OUTPUT)
        # Prefer vcpkg's hdf5-config.cmake (CONFIG mode) since CMake's bundled
        # FindHDF5.cmake hunts for h5cc/well-known layouts and misses vcpkg installs.
        # Fall back to FindHDF5 for system installs (Linux distros, Homebrew) that
        # don't ship hdf5-config.cmake.
        find_package(hdf5 CONFIG QUIET)
        set(_OPENSWMM_HDF5_TARGET "")
        if(hdf5_FOUND)
            if(TARGET hdf5::hdf5-shared)
                set(_OPENSWMM_HDF5_TARGET hdf5::hdf5-shared)
            elseif(TARGET hdf5::hdf5-static)
                set(_OPENSWMM_HDF5_TARGET hdf5::hdf5-static)
            endif()
        endif()
        if(_OPENSWMM_HDF5_TARGET)
            target_link_libraries(openswmm_engine PRIVATE ${_OPENSWMM_HDF5_TARGET})
        else()
            # A CONFIG package that defines NEITHER canonical target is not an error
            # — several HDF5 distributions (Homebrew among them) ship an
            # hdf5-config.cmake exporting other names, and this used to abort the
            # whole configure with FATAL_ERROR, making -DOPENSWMM_BUILD_2D=ON
            # unusable on those machines even though FindHDF5 resolves them fine.
            # Fall through to the module path instead, which is the same route
            # taken when no CONFIG package exists at all.
            if(hdf5_FOUND)
                message(STATUS "OpenSWMM Engine: hdf5 CONFIG package defines neither "
                        "hdf5::hdf5-shared nor hdf5::hdf5-static — falling back to FindHDF5")
            endif()
            find_package(HDF5 REQUIRED COMPONENTS C)
            target_link_libraries(openswmm_engine PRIVATE ${HDF5_C_LIBRARIES})
            target_include_directories(openswmm_engine PRIVATE ${HDF5_INCLUDE_DIRS})
        endif()
        # PRIVATE: only SWMMEngine.cpp's OUTPUT_FILE wiring reads it. The
        # engine's headers keep the same layout either way.
        target_compile_definitions(openswmm_engine PRIVATE OPENSWMM_HAS_2D_HDF5_OUTPUT=1)
    endif()

    target_compile_definitions(openswmm_engine PUBLIC OPENSWMM_HAS_2D=1)

    # Also add to the internal static library for MSVC unit tests
    if(TARGET openswmm_engine_internal)
        target_sources(openswmm_engine_internal PRIVATE ${OPENSWMM_2D_SOURCES})
        if(OPENSWMM_2D_HDF5_OUTPUT)
            if(_OPENSWMM_HDF5_TARGET)
                target_link_libraries(openswmm_engine_internal PRIVATE ${_OPENSWMM_HDF5_TARGET})
            else()
                target_link_libraries(openswmm_engine_internal PRIVATE ${HDF5_C_LIBRARIES})
                target_include_directories(openswmm_engine_internal PRIVATE ${HDF5_INCLUDE_DIRS})
            endif()
            target_compile_definitions(openswmm_engine_internal PRIVATE OPENSWMM_HAS_2D_HDF5_OUTPUT=1)
        endif()
        target_compile_definitions(openswmm_engine_internal PUBLIC OPENSWMM_HAS_2D=1)
    endif()

    if(OPENSWMM_2D_HDF5_OUTPUT)
        message(STATUS "OpenSWMM Engine: 2D surface routing module enabled (explicit LTS marcher + HDF5)")
    else()
        message(STATUS "OpenSWMM Engine: 2D surface routing module enabled (explicit LTS marcher; no HDF5 results writer)")
    endif()

    # Optional GPU surface-solver plugin (standalone shared lib, dlopen()ed
    # at runtime — NOT linked into openswmm_engine). Phase 0 stub for now.
    # See docs/2D_GPU_PORTABLE_CVODE_STRATEGY.md.
    if(OPENSWMM_BUILD_GPU_PLUGIN)
        add_subdirectory(2d/gpu)
    endif()
else()
    message(STATUS "OpenSWMM Engine: 2D surface routing disabled (set -DOPENSWMM_BUILD_2D=ON to enable)")
endif()

# ---- Optional HDF5 model I/O ----
#
# Compiled straight into the engine rather than as a separate static library
# (the GeoPackage pattern): it is a few translation units, it needs no
# dependency of its own beyond HDF5, and HDF5 is already PRIVATE-linked here
# when the 2D module is on. Its own option exists so a 2D-less build can still
# write .h5 models. See src/engine/io/hdf5/STRATEGY.md §8.
if(OPENSWMM_WITH_HDF5)
    file(GLOB OPENSWMM_HDF5_SOURCES
        RELATIVE ${CMAKE_CURRENT_SOURCE_DIR}
        io/hdf5/*.cpp
    )
    target_sources(openswmm_engine PRIVATE ${OPENSWMM_HDF5_SOURCES})

    # The 2D block above already resolved HDF5 when its results writer is
    # built; only look again when it is not, so the two paths cannot disagree
    # about which HDF5 the engine links.
    if(NOT (OPENSWMM_BUILD_2D AND OPENSWMM_2D_HDF5_OUTPUT))
        find_package(hdf5 CONFIG QUIET)
        set(_OPENSWMM_HDF5_TARGET "")
        if(hdf5_FOUND)
            if(TARGET hdf5::hdf5-shared)
                set(_OPENSWMM_HDF5_TARGET hdf5::hdf5-shared)
            elseif(TARGET hdf5::hdf5-static)
                set(_OPENSWMM_HDF5_TARGET hdf5::hdf5-static)
            endif()
        endif()
        if(NOT _OPENSWMM_HDF5_TARGET)
            # Same rationale as the 2D block above: a CONFIG package that
            # defines NEITHER canonical target is not an error. Homebrew's
            # hdf5-config.cmake exports no hdf5:: targets at all, and
            # FATAL_ERROR here made OPENSWMM_WITH_HDF5 (default ON)
            # unconfigurable on those machines. Fall through to FindHDF5,
            # the same route taken when no CONFIG package exists.
            if(hdf5_FOUND)
                message(STATUS "OpenSWMM Engine: hdf5 CONFIG package defines neither "
                        "hdf5::hdf5-shared nor hdf5::hdf5-static — falling back to FindHDF5")
            endif()
            find_package(HDF5 REQUIRED COMPONENTS C)
        endif()
    endif()

    # Key off the resolved TARGET, not hdf5_FOUND: the CONFIG package can be
    # found while exporting neither canonical target, in which case the
    # module-mode variables above are what actually link.
    if(_OPENSWMM_HDF5_TARGET)
        target_link_libraries(openswmm_engine PRIVATE ${_OPENSWMM_HDF5_TARGET})
    else()
        target_link_libraries(openswmm_engine PRIVATE ${HDF5_C_LIBRARIES})
        target_include_directories(openswmm_engine PRIVATE ${HDF5_INCLUDE_DIRS})
    endif()

    # PUBLIC so PluginFactory's own TU sees it and registers the singleton.
    target_compile_definitions(openswmm_engine PUBLIC OPENSWMM_HAS_HDF5_MODEL=1)

    if(TARGET openswmm_engine_internal)
        target_sources(openswmm_engine_internal PRIVATE ${OPENSWMM_HDF5_SOURCES})
        if(_OPENSWMM_HDF5_TARGET)
            target_link_libraries(openswmm_engine_internal PRIVATE ${_OPENSWMM_HDF5_TARGET})
        else()
            target_link_libraries(openswmm_engine_internal PRIVATE ${HDF5_C_LIBRARIES})
            target_include_directories(openswmm_engine_internal PRIVATE ${HDF5_INCLUDE_DIRS})
        endif()
        target_compile_definitions(openswmm_engine_internal PUBLIC OPENSWMM_HAS_HDF5_MODEL=1)
    endif()

    message(STATUS "OpenSWMM Engine: HDF5 model I/O enabled")
else()
    message(STATUS "OpenSWMM Engine: HDF5 model I/O disabled (set -DOPENSWMM_WITH_HDF5=ON to enable)")
endif()

# ---- Optional GeoPackage I/O library ----
if(OPENSWMM_WITH_GEOPACKAGE)
    add_subdirectory(input/geopackage)
    # Slice RC.1 (APPROVED 2026-05-25, see §R.3 of openswmm.gui's
    # GUI_IMPLEMENTATION_PLAN.md) — link the static GeoPackage lib into
    # the engine SHARED so its IPluginComponentInfo singleton is
    # resolvable from PluginFactory::register_builtin_infos AND so the
    # PUBLIC OPENSWMM_HAS_GEOPACKAGE define propagates to the engine's
    # own TUs (gating the explicit register_one call).
    # PRIVATE because the cycle (engine ←→ geopackage PRIVATE both
    # directions) collapses cleanly when geopackage's STATIC archive is
    # absorbed into the engine SHARED at link time.
    target_link_libraries(openswmm_engine PRIVATE openswmm_geopackage)
    if(TARGET openswmm_engine_internal)
        target_link_libraries(openswmm_engine_internal PRIVATE openswmm_geopackage)
    endif()

    # Linkers on every platform we target drop .obj/.o files from a static
    # archive when no source in the consumer references their symbols. The
    # swmm_gpkg_* C API exists solely for external consumers (Cython
    # _geopackage, host apps) — nothing inside the engine itself calls it —
    # so the openswmm_geopackage_impl translation unit is pruned and the
    # C API never reaches the engine shared library's export table.
    #
    # On Windows the failure is loud: 27 LNK2019 errors at the Cython
    # _geopackage link step (openswmm.engine.lib has no swmm_gpkg_* in it).
    # On Linux/macOS the failure is silent: the wheel builds fine, but
    # `from openswmm.engine._geopackage import GeoPackage` raises
    # ImportError at runtime (undefined symbol), and test_geopackage.py
    # wraps that import in try/except and skips its tests.
    #
    # Force whole-archive linking so every translation unit in the
    # geopackage static archive is retained in the engine shared library:
    #   - MSVC:    /WHOLEARCHIVE:<archive-name>
    #   - Apple:   -Wl,-force_load,<archive-path>
    #   - GNU ld:  -Wl,--whole-archive <archive-path> -Wl,--no-whole-archive
    # The visibility attributes on swmm_gpkg_* (SWMM_ENGINE_API → either
    # __declspec(dllexport) on MSVC or __attribute__((visibility("default")))
    # elsewhere — see input/geopackage/CMakeLists.txt) then ensure the
    # retained symbols are also exported.
    if(MSVC)
        target_link_options(openswmm_engine PRIVATE
            "/WHOLEARCHIVE:$<TARGET_FILE_NAME:openswmm_geopackage>"
        )
    elseif(APPLE)
        target_link_options(openswmm_engine PRIVATE
            "LINKER:-force_load,$<TARGET_FILE:openswmm_geopackage>"
        )
    elseif(EMSCRIPTEN)
        # Engine is STATIC here; link options on a static archive are not
        # applied. The wasm consumer retains swmm_gpkg_* by naming them in
        # -sEXPORTED_FUNCTIONS, which forces wasm-ld to pull the objects.
    else()
        # GNU ld / lld accept bracketed --whole-archive; the archive path
        # must appear between the two flags.
        target_link_options(openswmm_engine PRIVATE
            "LINKER:--whole-archive"
            "$<TARGET_FILE:openswmm_geopackage>"
            "LINKER:--no-whole-archive"
        )
    endif()
    # Re-export OPENSWMM_HAS_GEOPACKAGE on the engine target so consumers
    # (tests, host apps) can compile-time gate on engine capabilities.
    # The PRIVATE link above hides geopackage's own PUBLIC defines from
    # engine consumers, but the capability is an engine-level fact once
    # geopackage is absorbed into the engine SHARED.
    target_compile_definitions(openswmm_engine PUBLIC OPENSWMM_HAS_GEOPACKAGE=1)
    if(TARGET openswmm_engine_internal)
        target_compile_definitions(openswmm_engine_internal PUBLIC OPENSWMM_HAS_GEOPACKAGE=1)
    endif()
    message(STATUS "OpenSWMM Engine: GeoPackage I/O library enabled (built-in plugin)")
else()
    message(STATUS "OpenSWMM Engine: GeoPackage I/O disabled (set -DOPENSWMM_WITH_GEOPACKAGE=ON to enable)")
endif()

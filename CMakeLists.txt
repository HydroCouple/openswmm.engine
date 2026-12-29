#
# CMakeLists.txt - CMake configuration file for OpenSWMM Engine
#
# Project:     openswmm.engine
# Description: Open Storm Water Management Model Engine
# Version:     6.0.0-alpha.4 (refactored engine) / 5.3.0-beta.3 (legacy engine wrapper)
#
# This is the root CMake file for the openswmm.engine project which contains:
#   - openswmm_legacy_engine : Original EPA SWMM 5.x C solver (preserved unmodified)
#   - openswmm_legacy_output : Original EPA SWMM 5.x binary output reader
#   - openswmm_engine        : New refactored C++20 engine with plugin I/O
#   - openswmm_plugin_sdk    : Header-only plugin development kit
#
# Build system: CMake 3.21+ with vcpkg for dependency management
# Test framework: Google Test + Google Benchmark
#
# See docs/MASTER_IMPLEMENTATION_PLAN.md for the full refactoring roadmap.
#

cmake_minimum_required(VERSION 3.21...4.2)

# Prevent in-source builds
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
    message(FATAL_ERROR "In-source builds not allowed. Please make a new directory (called a build directory) and run CMake from there.")
endif()

# Modern project declaration with metadata
project(
    openswmm
    VERSION 6.0.0
    DESCRIPTION "Open Storm Water Management Model Engine"
    HOMEPAGE_URL "https://hydrocouple.org/projects/openswmm"
    LANGUAGES C CXX
)

# Pre-release label for the refactored engine (e.g. "alpha.1", "beta.1", "rc.1"). Leave empty for a final release.
set(OPENSWMM_PRERELEASE "alpha.4" CACHE STRING "Pre-release tag for the refactored engine (e.g. alpha.1, beta.1, rc.1). Empty for a final release.")

# Legacy SWMM engine version (EPA SWMM 5.x lineage, independent of the OpenSWMM
# Engine version). Single source of truth: src/legacy/engine/CMakeLists.txt
# derives the generated legacy_version.h from these.
set(LEGACY_SWMM_VERSION_MAJOR 5)
set(LEGACY_SWMM_VERSION_MINOR 3)
set(LEGACY_SWMM_VERSION_PATCH 0)
set(LEGACY_SWMM_VERSION "${LEGACY_SWMM_VERSION_MAJOR}.${LEGACY_SWMM_VERSION_MINOR}.${LEGACY_SWMM_VERSION_PATCH}")

# Pre-release label for the legacy engine wrapper, applied to the legacy 5.3.0 base.
# Stays on the beta track (the legacy solver is feature-frozen), ahead of the refactored engine.
set(OPENSWMM_LEGACY_PRERELEASE "beta.3" CACHE STRING "Pre-release tag for the legacy engine wrapper (e.g. alpha.1, beta.1, rc.1). Empty for a final release.")

if(OPENSWMM_PRERELEASE)
    set(OPENSWMM_FULL_VERSION "${PROJECT_VERSION}-${OPENSWMM_PRERELEASE}")
else()
    set(OPENSWMM_FULL_VERSION "${PROJECT_VERSION}")
endif()

if(OPENSWMM_LEGACY_PRERELEASE)
    set(OPENSWMM_LEGACY_FULL_VERSION "${LEGACY_SWMM_VERSION}-${OPENSWMM_LEGACY_PRERELEASE}")
else()
    set(OPENSWMM_LEGACY_FULL_VERSION "${LEGACY_SWMM_VERSION}")
endif()

message(STATUS "OpenSWMM Engine version (refactored): ${OPENSWMM_FULL_VERSION}")
message(STATUS "OpenSWMM Engine version (legacy):     ${OPENSWMM_LEGACY_FULL_VERSION}")


# Modern build type handling
# Only default to Release when no build type was supplied (via preset, -D, or
# parent project). Using FORCE here unconditionally would clobber an explicit
# CMAKE_BUILD_TYPE=Debug from a preset and silently mix Debug CMAKE_C_FLAGS
# with the default Release -O3 -DNDEBUG flag set.
get_property(isMultiConfig GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(NOT isMultiConfig)
    if(NOT CMAKE_BUILD_TYPE)
        set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Build type" FORCE)
    endif()
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS
        "Debug" "Release" "MinSizeRel" "RelWithDebInfo")
endif()

# Essential global settings
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# No source here is a C++ module. CMake 4.5 gives every scanned C++20 target
# `import std`; with MSVC 19.52 every C++ try_compile of a Debug configure then
# failed before compiling, FindOpenMP's among them. try_compile inherits this.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Bit-exact parity with the legacy engine needs FMA contraction off in BOTH
# languages: legacy xsect.c is C. The platform presets set it; a configure
# without a preset (bare cmake -S/-B, a local pip build) would otherwise get
# clang/GCC's default contraction and the legacy kernels drift by 1 ulp.
# MSVC's default /fp:precise already does not contract.
foreach(_lang C CXX)
    if(CMAKE_${_lang}_COMPILER_ID MATCHES "Clang|GNU"
       AND NOT CMAKE_${_lang}_FLAGS MATCHES "-ffp-contract=off")
        string(APPEND CMAKE_${_lang}_FLAGS " -ffp-contract=off")
    endif()
endforeach()

# The Windows presets set CMAKE_CXX_FLAGS, which replaces CMake's default MSVC flags and
# with them /EHsc. Without it MSVC still catches exceptions but runs no destructors while
# unwinding (warning C4530): locks stay held and scoped cleanups are skipped after any throw.
if(MSVC AND NOT CMAKE_CXX_FLAGS MATCHES "/EH")
    string(APPEND CMAKE_CXX_FLAGS " /EHsc")
endif()

# Modern feature options with namespacing
option(OPENSWMM_BUILD_TESTS       "Build all tests (unit + regression). Convenience flag." OFF)
option(OPENSWMM_BUILD_UNIT_TESTS  "Build unit tests only" OFF)
option(OPENSWMM_BUILD_GPU_TESTS "Build Kokkos parity tests against the current engine (requires unit tests and GPU plugin)" OFF)
option(OPENSWMM_BUILD_REGRESSION_TESTS "Build regression tests only" OFF)
option(OPENSWMM_BUILD_BENCHMARKS  "Build Google Benchmark performance tests" OFF)
option(OPENSWMM_BUILD_FUZZERS     "Build fuzz targets for untrusted inputs (tests/fuzz; libFuzzer when available)" OFF)
option(OPENSWMM_BUILD_FV_BASELINE "Build the native implicit-FV feasibility baseline driver" OFF)
option(OPENSWMM_DEV_TRACE        "Honor the developer trace environment variables (SWMM_TRACE_*, SWMM_TPA_BUDGET, OPENSWMM_FV_*_TRACE) that write trace files; leave OFF for released builds" OFF)
option(OPENSWMM_INSTALL           "Install openswmm libraries" ON)
option(OPENSWMM_BUILD_PYTHON      "Build Python bindings" OFF)
option(OPENSWMM_WITH_GEOPACKAGE   "Build GeoPackage I/O library (requires sqlite3)" ON)
option(OPENSWMM_WITH_HDF5         "Build HDF5 model I/O (requires hdf5)" ON)
option(OPENSWMM_BUILD_2D          "Build optional 2D surface routing module (explicit local-inertial marcher; HDF5 output)" ON)
option(OPENSWMM_2D_HDF5_OUTPUT    "With OPENSWMM_BUILD_2D: build the 2D HDF5 results writer ([2D_OPTIONS] OUTPUT_FILE; requires hdf5). OFF builds the 2D module without HDF5 (e.g. WebAssembly); OUTPUT_FILE is then ignored with a warning and 2D results are read through the swmm_2d_* API" ON)
option(OPENSWMM_PORTABLE_2D_MATH  "With OPENSWMM_BUILD_2D: the 2D subsurface (soil laws, sigma and closed-form columns, layer transport decay), the 2D surface quality, the mesh and porous heat and the surface decay call the portable exp/expm1/log/log1p/pow of math/PortableMath.hpp, which give the same bits on every platform, instead of the system libm; the surface marcher's cbrt and hypot and the Coriolis term's sin and cos are portable in every build (math/PortableMathKernels.hpp). ON is the default since 2026-11-29 and is meant to make a 2D-only model one result on every platform: Aquifer2D.TwoDimensionalOnlyRunIsOneResultOnEveryPlatform pins its final state on arm64 macOS and every CI platform must reproduce it. A model coupled to the 1D network inherits the system libm through the 1D side, which keeps legacy parity; the reported cell slope and aspect (atan2) are the system's. OFF keeps the system libm for the five functions, which is faster where it uses the hardware fused multiply-add that portability forbids: the portable log, log1p and pow cost 1.5-1.9x per call and a one-thread sigma aquifer deck 1.2-1.5x on an M1 Max (2026-11-28). The two differ in the last bit only" ON)
option(OPENSWMM_BUILD_GPU_PLUGIN  "Build the GPU/Kokkos surface-solver plugin (standalone, dlopen()ed at runtime — never linked into the core). ON by default: a from-source build gets the Kokkos-OpenMP plugin and runtime `auto` uses it (the `gpu` vcpkg feature is in default-features, supplying Kokkos). The portable base build/wheel turns this OFF explicitly and excludes the `gpu` feature (VCPKG_MANIFEST_NO_DEFAULT_FEATURES) to stay Kokkos-free; pip users get OpenMP via the separate `openswmm-gpu-omp` companion wheel. Backend selected via OPENSWMM_GPU_BACKEND (default omp)." ON)

# Developer trace files are written wherever an environment variable points, so only builds that
# ask for them honor those variables (core/FileIO.hpp io::trace_env).
if(OPENSWMM_DEV_TRACE)
    add_compile_definitions(OPENSWMM_DEV_TRACE)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    set(_openswmm_metal_default OFF)
    if(OPENSWMM_BUILD_2D AND OPENSWMM_BUILD_GPU_PLUGIN AND
       (NOT DEFINED OPENSWMM_GPU_BACKEND OR OPENSWMM_GPU_BACKEND STREQUAL "omp") AND
       (CMAKE_OSX_ARCHITECTURES STREQUAL "arm64" OR
        (NOT CMAKE_OSX_ARCHITECTURES AND CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64")))
        find_program(OPENSWMM_ACPP_EXECUTABLE NAMES acpp
            HINTS "${CMAKE_CURRENT_LIST_DIR}/toolchains/metal/install/bin")
        if(OPENSWMM_ACPP_EXECUTABLE)
            get_filename_component(_openswmm_acpp_bin "${OPENSWMM_ACPP_EXECUTABLE}" REALPATH)
            get_filename_component(_openswmm_acpp_bin "${_openswmm_acpp_bin}" DIRECTORY)
            if(EXISTS "${_openswmm_acpp_bin}/../lib/hipSYCL/librt-backend-metal.dylib")
                set(_openswmm_metal_default ON)
            endif()
        endif()
    endif()
    option(OPENSWMM_ENABLE_METAL_FACES "Build the Apple silicon Kokkos Metal face worker" ${_openswmm_metal_default})
endif()
if(OPENSWMM_ENABLE_METAL_FACES)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Darwin" OR NOT OPENSWMM_BUILD_2D OR NOT OPENSWMM_BUILD_GPU_PLUGIN)
        message(FATAL_ERROR "Metal face flow requires a macOS build with the 2D module and GPU plugin enabled")
    endif()
    if(CMAKE_OSX_ARCHITECTURES)
        set(_openswmm_metal_arch "${CMAKE_OSX_ARCHITECTURES}")
    else()
        set(_openswmm_metal_arch "${CMAKE_SYSTEM_PROCESSOR}")
    endif()
    if(NOT _openswmm_metal_arch STREQUAL "arm64")
        message(FATAL_ERROR "Metal face flow requires a single arm64 macOS target")
    endif()
endif()

# The browser build's WebGPU 2D marcher (src/engine/2d/webgpu, [2D_OPTIONS] BACKEND WEBGPU).
# Emscripten only, and useful only in a threads build: the engine thread blocks while a
# dedicated GPU pthread drives WebGPU (without threads the marcher reports no device and the
# CPU marcher runs).
option(OPENSWMM_ENABLE_WEBGPU "Build the WebGPU 2D surface marcher (Emscripten builds only)" OFF)
if(OPENSWMM_ENABLE_WEBGPU AND (NOT EMSCRIPTEN OR NOT OPENSWMM_BUILD_2D))
    message(FATAL_ERROR "OPENSWMM_ENABLE_WEBGPU requires an Emscripten build with the 2D module")
endif()

# Portable binaries by default. ON adds -mcpu=native to both engines on arm64,
# tuning them for the build machine: on a host with SVE (Graviton3/4, Neoverse
# N2/V2, Azure Cobalt) the compiler then emits SVE, and the libraries die with
# SIGILL on CPUs without it (Graviton2, Ampere Altra, Apple Silicon VMs). That
# is what broke the 6.0.0a4.dev1 aarch64 wheel. For local benchmarking only;
# never for wheels or release packages.
option(OPENSWMM_NATIVE_CPU        "Tune both engines for the build machine's CPU (arm64 -mcpu=native); the binaries are not portable" OFF)

# HC-1 (2026-09-27): the HydroCouple component layer. OFF by default — the
# engine has shipped without it and a from-source build should not suddenly
# acquire a git fetch. Program plan D-C1 puts ONE `integrated2d` component
# behind this (surface + two-zone groundwater + all transport, GW as capability
# toggles), D-C2 puts the wrappers in `src/couplers/`, and D-C6 restricts the
# dependency to the header-only interfaces — never `HydroCoupleSDK`.
option(OPENSWMM_WITH_HYDROCOUPLE   "Build the HydroCouple component wrappers (src/couplers) — header-only interfaces only, no HydroCoupleSDK (D-C6)" OFF)

# OPENSWMM_BUILD_TESTS is a convenience flag that enables both unit and regression
if(OPENSWMM_BUILD_TESTS)
    set(OPENSWMM_BUILD_UNIT_TESTS ON CACHE BOOL "" FORCE)
    set(OPENSWMM_BUILD_REGRESSION_TESTS ON CACHE BOOL "" FORCE)
endif()

# Include essential modules
include(CMakePackageConfigHelpers)
include(GNUInstallDirs)
include(GenerateExportHeader)

# ---- Runtime-dependency bundling ----------------------------------------
# Regexes shared by every install(RUNTIME_DEPENDENCY_SET …) call to keep the
# OS-provided libraries out of the package (bundling libc / libGL.so.1 /
# opengl32.dll would break dispatch on the target machine and is forbidden
# by Apple's bundle rules). Anything NOT matched here — HDF5,
# libomp, sqlite3, and any vcpkg-provided OpenGL-stack wrappers (GLEW,
# GLFW, ANGLE, glbinding) — will be copied next to the executable.
set(OPENSWMM_RUNTIME_DEP_PRE_EXCLUDES
    # Windows OS contract DLLs (MSVC redists not in this list — we bundle them)
    "api-ms-.*" "ext-ms-.*"
    # Windows system DLLs by basename. These get pulled in transitively
    # by Win32 API surface (shell, ACL UI, networking, theming, etc.) and
    # must NOT be bundled — Windows always provides them. Critically,
    # excluding them via POST is too late: one bundle pass copies them
    # into the staging bin/ dir, the next pass then finds them in TWO
    # places (system32 + staging/bin) and file(GET_RUNTIME_DEPENDENCIES)
    # errors with "Multiple conflicting paths" before POST filters run.
    # Add to this list when a new system DLL surfaces in CI warnings.
    # NB1: must be ONE quoted string — CMake parses each "" as a separate
    #      list element, so splitting across lines breaks the alternation.
    # NB2: char-class form is intentional. CMake regex is case-SENSITIVE,
    #      and PE import tables typically store system DLL names UPPERCASE
    #      (e.g. ACLUI.dll, KERNEL32.dll). A plain lowercase alternation
    #      silently fails to match — verified by cmake -P testing.
    "^([Aa][Cc][Ll][Uu][Ii]|[Aa][Dd][Vv][Aa][Pp][Ii]32|[Bb][Cc][Rr][Yy][Pp][Tt]|[Bb][Cc][Rr][Yy][Pp][Tt][Pp][Rr][Ii][Mm][Ii][Tt][Ii][Vv][Ee][Ss]|[Cc][Oo][Mm][Bb][Aa][Ss][Ee]|[Cc][Oo][Mm][Cc][Tt][Ll]32|[Cc][Oo][Mm][Dd][Ll][Gg]32|[Cc][Rr][Yy][Pp][Tt]32|[Cc][Rr][Yy][Pp][Tt][Bb][Aa][Ss][Ee]|[Cc][Rr][Yy][Pp][Tt][Ss][Pp]|[Dd][Bb][Gg][Cc][Oo][Rr][Ee]|[Dd][Bb][Gg][Hh][Ee][Ll][Pp]|[Dd][Nn][Ss][Aa][Pp][Ii]|[Dd][Ww][Mm][Aa][Pp][Ii]|[Dd][Ww][Rr][Ii][Tt][Ee]|[Ff][Ww][Pp][Uu][Cc][Ll][Nn][Tt]|[Gg][Dd][Ii]32|[Gg][Dd][Ii]32[Ff][Uu][Ll][Ll]|[Ii][Mm][Aa][Gg][Ee][Hh][Ll][Pp]|[Ii][Mm][Mm]32|[Ii][Pp][Hh][Ll][Pp][Aa][Pp][Ii]|[Kk][Ee][Rr][Nn][Ee][Ll]32|[Kk][Ee][Rr][Nn][Ee][Ll][Bb][Aa][Ss][Ee]|[Mm][Pp][Rr]|[Mm][Ss][Aa][Ss][Nn]1|[Mm][Ss][Cc][Oo][Rr][Ee][Ee]|[Mm][Ss][Ii]|[Mm][Ss][Vv][Cc][Pp]_[Ww][Ii][Nn]|[Mm][Ss][Vv][Cc][Rr][Tt]|[Mm][Ss][Ww][Ss][Oo][Cc][Kk]|[Nn][Ee][Tt][Aa][Pp][Ii]32|[Nn][Ee][Tt][Uu][Tt][Ii][Ll][Ss]|[Nn][Oo][Rr][Mm][Aa][Ll][Ii][Zz]|[Nn][Tt][Dd][Ll][Ll]|[Nn][Tt][Mm][Aa][Rr][Tt][Aa]|[Oo][Ll][Ee]32|[Oo][Ll][Ee][Aa][Cc][Cc]|[Oo][Ll][Ee][Aa][Uu][Tt]32|[Pp][Oo][Ww][Rr][Pp][Rr][Oo][Ff]|[Pp][Rr][Oo][Ff][Aa][Pp][Ii]|[Pp][Rr][Oo][Pp][Ss][Yy][Ss]|[Pp][Ss][Aa][Pp][Ii]|[Rr][Pp][Cc][Rr][Tt]4|[Ss][Aa][Mm][Cc][Ll][Ii]|[Ss][Ee][Cc][Hh][Oo][Ss][Tt]|[Ss][Ee][Cc][Uu][Rr]32|[Ss][Ee][Tt][Uu][Pp][Aa][Pp][Ii]|[Ss][Ff][Cc]|[Ss][Ff][Cc]_[Oo][Ss]|[Ss][Hh][Cc][Oo][Rr][Ee]|[Ss][Hh][Ee][Ll][Ll]32|[Ss][Hh][Ll][Ww][Aa][Pp][Ii]|[Ss][Rr][Vv][Cc][Ll][Ii]|[Uu][Ss][Ee][Rr]32|[Uu][Ss][Ee][Rr][Ee][Nn][Vv]|[Uu][Ss][Pp]10|[Uu][Xx][Tt][Hh][Ee][Mm][Ee]|[Vv][Ee][Rr][Ss][Ii][Oo][Nn]|[Ww][Ee][Rr]|[Ww][Ii][Nn]32[Uu]|[Ww][Ii][Nn][Ii][Nn][Ee][Tt]|[Ww][Ii][Nn][Mm][Mm]|[Ww][Ii][Nn][Nn][Ss][Ii]|[Ww][Ii][Nn][Tt][Rr][Uu][Ss][Tt]|[Ww][Kk][Ss][Cc][Ll][Ii]|[Ww][Ll][Dd][Aa][Pp]32|[Ww][Ss]2_32|[Ww][Ss][Oo][Cc][Kk]32|[Ww][Tt][Ss][Aa][Pp][Ii]32|[Zz][Ll][Ii][Bb][Ww][Aa][Pp][Ii])\\.[Dd][Ll][Ll]"
    # macOS / Linux system search paths
    "^/usr/lib/.*" "^/lib/.*" "^/lib64/.*"
    "^/System/Library/.*" "^/usr/lib/system/.*"
    # Unix system libs by basename
    "^libc\\..*" "^libm\\..*" "^libdl\\..*"
    "^libpthread\\..*" "^librt\\..*" "^libutil\\..*"
    "^libresolv\\..*" "^libnsl\\..*"
    "^libstdc\\+\\+\\..*" "^libgcc_s\\..*"
    # OpenGL loader / driver dispatch — must come from the OS, never bundled.
    # vcpkg's GLEW/GLFW/ANGLE wrappers do NOT match these (different names).
    # `$` end-anchor is dropped on purpose: CMake's variable-reference parser
    # (CMP0010) treats stray `$` characters as bad references when these
    # regex strings get interpolated into install(CODE "...") bodies.
    "^libGL\\..*" "^libGLX\\..*" "^libEGL\\..*" "^libGLdispatch\\..*"
    "^opengl32\\.dll" "^glu32\\.dll"
)

set(OPENSWMM_RUNTIME_DEP_POST_EXCLUDES
    ".*[/\\\\][Ss]ystem32[/\\\\].*\\.dll"
    ".*[/\\\\][Ss]ys[Ww][Oo][Ww]64[/\\\\].*\\.dll"
)

# Install runtime files for a list of imported targets into the given
# destination. Skips targets that are not defined in the current
# configuration, which lets callers list optional deps unconditionally.
#
# `IMPORTED_RUNTIME_ARTIFACTS` requires SHARED_LIBRARY / MODULE_LIBRARY /
# EXECUTABLE targets. We allowlist those explicitly and skip everything
# else — covers STATIC_LIBRARY (vcpkg static triplets), INTERFACE_LIBRARY
# (header-only deps), OBJECT_LIBRARY, and notably UNKNOWN_LIBRARY (the
# type reported by `FindSQLite3.cmake` and other classic Find modules
# that don't classify the artifact). Without this filter, configure
# aborts with "given target X which is not an executable, library, or
# module."
function(openswmm_install_runtime_deps DESTINATION)
    foreach(_target IN LISTS ARGN)
        if(NOT TARGET ${_target})
            continue()
        endif()
        get_target_property(_type ${_target} TYPE)
        if(NOT (_type STREQUAL "SHARED_LIBRARY" OR
                _type STREQUAL "MODULE_LIBRARY" OR
                _type STREQUAL "EXECUTABLE"))
            continue()
        endif()
        install(IMPORTED_RUNTIME_ARTIFACTS ${_target}
            RUNTIME DESTINATION ${DESTINATION}
            LIBRARY DESTINATION ${DESTINATION}
        )
    endforeach()
endfunction()

# Bundle the full runtime-dependency closure of an installed executable into
# the given subdir of CMAKE_INSTALL_PREFIX. Runs at install time as an
# install(SCRIPT …) — configure_file produces a per-target script from
# cmake/BundleRuntimeDeps.cmake.in. The template approach avoids escape-
# hell with backslashes in the regex strings inside install(CODE "…").
#
# Why a custom script instead of install(TARGETS … RUNTIME_DEPENDENCY_SET …):
# when openswmm_engine is itself installed by another install(TARGETS …)
# rule, CMake auto-adds the build-tree engine dylib to the set's
# POST_EXCLUDE_FILES_STRICT. That strict exclusion prunes the dep walk
# *through* the engine, so libomp / HDF5 — which are deps of
# the engine, not of the CLI — never appear in the resolved set. Probing
# the installed exe via the template sidesteps that auto-exclusion entirely.
function(openswmm_bundle_runtime_deps TARGET_NAME SUBDIR)
    # Resolve the executable's installed file name at configure time so the
    # template substitution baked into the script is a plain path, not a
    # genex (configure_file doesn't evaluate $<…>).
    get_target_property(_out_name ${TARGET_NAME} OUTPUT_NAME)
    if(NOT _out_name)
        set(_out_name "${TARGET_NAME}")
    endif()
    if(WIN32)
        set(_file_name "${_out_name}.exe")
    else()
        set(_file_name "${_out_name}")
    endif()

    set(OPENSWMM_BUNDLE_TARGET_NAME      "${TARGET_NAME}")
    set(OPENSWMM_BUNDLE_TARGET_FILE_NAME "${_file_name}")
    set(OPENSWMM_BUNDLE_SUBDIR           "${SUBDIR}")
    set(OPENSWMM_BUNDLE_PRE_EXCLUDES     "[==[${OPENSWMM_RUNTIME_DEP_PRE_EXCLUDES}]==]")
    set(OPENSWMM_BUNDLE_POST_EXCLUDES    "[==[${OPENSWMM_RUNTIME_DEP_POST_EXCLUDES}]==]")

    # Extra DIRECTORIES that file(GET_RUNTIME_DEPENDENCIES) should search
    # when resolving transitive dependencies of the executable. Critically
    # this is where we point at vcpkg's installed/<triplet>/bin so HDF5,
    # HDF5, sqlite3, etc. (linked by openswmm_engine) get found and copied
    # into the package. Without this, those DLLs show up in the bundle's
    # unresolved-deps warnings on Windows and never get included in the
    # cpack zip. Linux/macOS usually resolve them via rpath, but the extra
    # dir is harmless on those platforms.
    #
    # vcpkg's DEBUG binaries live in <triplet>/debug/bin, not <triplet>/bin, so
    # both trees are captured and the install script picks the order by config
    # (issue #9). Searching only the release tree left Debug installs broken in
    # two different ways:
    #
    #   - HDF5's debug DLLs carry a _D suffix (hdf5_D.dll, hdf5_hl_D.dll). The
    #     name in the import table has no match under bin/, so it surfaced as
    #     "unresolved runtime dep: hdf5_D.dll" and the installed exe died at
    #     startup with STATUS_DLL_NOT_FOUND (0xC0000135).
    #   - sqlite3's debug DLL keeps the release NAME, so it resolved happily —
    #     against the RELEASE copy, quietly mixing a release sqlite3 into a
    #     Debug package. That one never warned, which is why it looked fine.
    #
    set(OPENSWMM_BUNDLE_EXTRA_DIRS "")
    set(OPENSWMM_BUNDLE_EXTRA_DIRS_DEBUG "")
    if(DEFINED VCPKG_INSTALLED_DIR AND DEFINED VCPKG_TARGET_TRIPLET)
        list(APPEND OPENSWMM_BUNDLE_EXTRA_DIRS
            "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/bin")
        list(APPEND OPENSWMM_BUNDLE_EXTRA_DIRS_DEBUG
            "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/debug/bin")
    elseif(DEFINED ENV{VCPKG_ROOT})
        # Fallback: use the env-var-rooted classic-mode layout.
        set(_triplet "${VCPKG_TARGET_TRIPLET}")
        if(NOT _triplet AND WIN32)
            set(_triplet "x64-windows")
        endif()
        if(_triplet)
            list(APPEND OPENSWMM_BUNDLE_EXTRA_DIRS
                "$ENV{VCPKG_ROOT}/installed/${_triplet}/bin")
            list(APPEND OPENSWMM_BUNDLE_EXTRA_DIRS_DEBUG
                "$ENV{VCPKG_ROOT}/installed/${_triplet}/debug/bin")
        endif()
    endif()

    # Use PROJECT_SOURCE_DIR (not CMAKE_SOURCE_DIR): the engine has its own
    # project() at line 28, so this resolves to the engine root even when the
    # engine is pulled in via add_subdirectory(..) from python/CMakeLists.txt.
    # With CMAKE_SOURCE_DIR, the lookup would (incorrectly) start at the
    # top-level CMakeLists — which under scikit-build-core is python/.
    set(_script_in  "${PROJECT_SOURCE_DIR}/cmake/BundleRuntimeDeps.cmake.in")
    set(_script_out "${CMAKE_CURRENT_BINARY_DIR}/BundleRuntimeDeps-${TARGET_NAME}.cmake")
    configure_file("${_script_in}" "${_script_out}" @ONLY)
    install(SCRIPT "${_script_out}")
endfunction()

# ---- RPATH / runtime-library search-path policy -------------------------
# Separate build-tree and install rpaths so developers can run binaries
# directly from the build dir without extra environment variables, while
# installed binaries locate their dylibs via relative paths.
#
# CMAKE_INSTALL_RPATH_USE_LINK_PATH appends every linked-library directory
# that is not an implicit system path to each target's install rpath
# automatically — this ensures editable Python installs and standalone
# cmake --install both find the engine dylibs without manual DYLD/LD setup.
#
# Per-target INSTALL_RPATH settings (wheel layout etc.) override the global
# CMAKE_INSTALL_RPATH value but are still AUGMENTED by USE_LINK_PATH.
#
# Windows has no rpath; DLL resolution uses PATH / the executable directory.
if(NOT WIN32)
    set(CMAKE_SKIP_BUILD_RPATH            FALSE)
    set(CMAKE_BUILD_WITH_INSTALL_RPATH    FALSE)
    set(CMAKE_INSTALL_RPATH_USE_LINK_PATH TRUE)
    if(APPLE)
        set(CMAKE_MACOSX_RPATH ON)
        # Executables/libs that do NOT set their own INSTALL_RPATH use this.
        # @loader_path      — same directory as the binary (co-located dylibs)
        # @loader_path/../lib — standard prefix layout (bin/ → ../lib/)
        set(CMAKE_INSTALL_RPATH "@loader_path;@loader_path/../lib")
    else()
        set(CMAKE_INSTALL_RPATH "$ORIGIN;$ORIGIN/../lib")
    endif()
endif()

# Build information (improved)
find_package(Git QUIET)
if(Git_FOUND)
    execute_process(
        COMMAND ${GIT_EXECUTABLE} rev-parse --short HEAD
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE OPENSWMM_GIT_HASH
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE GIT_RESULT
    )
    if(NOT GIT_RESULT EQUAL 0)
        set(OPENSWMM_GIT_HASH "unknown")
    endif()
else()
    set(OPENSWMM_GIT_HASH "unknown")
endif()

# Create interface library for global headers
add_library(openswmm_common INTERFACE)
add_library(openswmm::common ALIAS openswmm_common)

# Configure global version header
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/include/version.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/include/version.h
)

# Set include directories for the common interface
target_include_directories(openswmm_common
    INTERFACE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

# Install generated headers
install(
    FILES
        ${CMAKE_CURRENT_BINARY_DIR}/include/version.h
    DESTINATION
        ${CMAKE_INSTALL_INCLUDEDIR}/openswmm
)

# Install all public headers
install(
    DIRECTORY include/openswmm
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp"
)

# Add testing subdirectories conditionally.
# Note: testing/benchmarks subdirs are added AFTER add_subdirectory(src) below
# so that imported third-party targets (OpenMP::OpenMP_CXX,
# hdf5::hdf5-shared, sqlite3) created during the engine configure are visible
# to the test-tree dependency-staging helper (openswmm_stage_test_runtime_deps).
# CMake permits forward target references in target_link_libraries, so this
# reorder is safe.
if(OPENSWMM_BUILD_UNIT_TESTS OR OPENSWMM_BUILD_REGRESSION_TESTS)
    enable_testing()
    find_package(GTest CONFIG REQUIRED)
endif()

# Modern package configuration
if(OPENSWMM_INSTALL OR OPENSWMMCORE_INSTALL)
    configure_package_config_file(
        cmake/OpenSWMMEngineConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/OpenSWMMEngineConfig.cmake
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/OpenSWMMEngine
        PATH_VARS CMAKE_INSTALL_INCLUDEDIR CMAKE_INSTALL_LIBDIR
    )

    write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/OpenSWMMEngineConfigVersion.cmake
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMinorVersion  # ✅ More appropriate than AnyNewerVersion
    )

    install(
        FILES
            ${CMAKE_CURRENT_BINARY_DIR}/OpenSWMMEngineConfig.cmake
            ${CMAKE_CURRENT_BINARY_DIR}/OpenSWMMEngineConfigVersion.cmake
        DESTINATION
            ${CMAKE_INSTALL_LIBDIR}/cmake/OpenSWMMEngine
    )

    install(
        EXPORT OpenSWMMEngineTargets
        FILE OpenSWMMEngineTargets.cmake
        NAMESPACE OpenSWMMEngine::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/OpenSWMMEngine
    )

    install(
        TARGETS openswmm_common
        EXPORT OpenSWMMEngineTargets
    )
endif()

# HC-1: resolve the HydroCouple interface headers before src/, so
# src/couplers/ can link HydroCouple::HydroCouple. Guarded, so a default build
# neither fetches nor requires anything. See cmake/FetchHydroCouple.cmake for
# why the pin is a SHA.
if(OPENSWMM_WITH_HYDROCOUPLE)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/FetchHydroCouple.cmake)
endif()

# Add subdirectories
add_subdirectory(src)

# Test / benchmark subdirs are added here (after src/) so the staging helper
# sees the imported runtime targets created during the engine configure.
if(OPENSWMM_BUILD_UNIT_TESTS OR OPENSWMM_BUILD_REGRESSION_TESTS)
    add_subdirectory(tests)
endif()

if(OPENSWMM_BUILD_FUZZERS)
    add_subdirectory(tests/fuzz)
endif()

if(OPENSWMM_BUILD_BENCHMARKS)
    find_package(benchmark CONFIG REQUIRED)
    add_subdirectory(tests/benchmarks)
endif()

if(OPENSWMM_BUILD_GPU_TESTS)
    if(NOT OPENSWMM_BUILD_UNIT_TESTS)
        message(FATAL_ERROR "OPENSWMM_BUILD_GPU_TESTS requires OPENSWMM_BUILD_UNIT_TESTS")
    endif()
    add_subdirectory(tests/gpu)
endif()

if(OPENSWMM_BUILD_FV_BASELINE)
    add_subdirectory(tests/verification/fv_implicit_phase0)
endif()

# Optional Python bindings (Cython extensions compiled via scikit-build).
# Typically invoked indirectly by `pip install ./python`, but can also be
# enabled as part of a top-level CMake build:
#   cmake -DOPENSWMM_BUILD_PYTHON=ON ..
if(OPENSWMM_BUILD_PYTHON)
    # Discover Python and extension-building dependencies without making them
    # hard requirements for a plain C/C++ build. If any of these packages are
    # missing, the Python bindings will be skipped with a warning instead of
    # causing CMake configuration to fail.
    find_package(Python3 QUIET COMPONENTS Interpreter Development.Module)
    find_package(PythonExtensions QUIET)
    find_package(Cython QUIET)

    if(Python3_FOUND AND PythonExtensions_FOUND AND Cython_FOUND)
        add_subdirectory(python/openswmm)
    else()
        message(WARNING
            "OPENSWMM_BUILD_PYTHON is enabled, but required Python build "
            "dependencies (Python3, PythonExtensions, Cython) were not found. "
            "Skipping build of Python bindings."
        )
    endif()
endif()

# Simplified CPack.
# Generators: Windows ships a .zip; Unix ships BOTH .tar.gz (idiomatic) and .zip
# so the deployment workflow's `*.tar.gz` + `*.zip` upload globs both resolve.
set(CPACK_PACKAGE_NAME "openswmm-engine")
if(WIN32)
    set(CPACK_GENERATOR "ZIP")
else()
    set(CPACK_GENERATOR "TGZ;ZIP")
endif()
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
# The platform is part of the name: the release workflow uploads every
# platform's package to one GitHub Release, where a name can be used once.
if(WIN32)
    set(_openswmm_package_os "windows")
elseif(APPLE)
    set(_openswmm_package_os "macos")
else()
    string(TOLOWER "${CMAKE_SYSTEM_NAME}" _openswmm_package_os)
endif()
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    list(LENGTH CMAKE_OSX_ARCHITECTURES _openswmm_package_arch_count)
    if(_openswmm_package_arch_count GREATER 1)
        set(_openswmm_package_arch "universal")
    else()
        set(_openswmm_package_arch "${CMAKE_OSX_ARCHITECTURES}")
    endif()
else()
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _openswmm_package_arch)
endif()
if(_openswmm_package_arch MATCHES "^(x86_64|amd64)$")
    set(_openswmm_package_arch "x64")
elseif(_openswmm_package_arch STREQUAL "aarch64")
    set(_openswmm_package_arch "arm64")
endif()
set(CPACK_PACKAGE_FILE_NAME
    "openswmm-engine-${OPENSWMM_FULL_VERSION}-${_openswmm_package_os}-${_openswmm_package_arch}")
set(CPACK_PACKAGE_VENDOR "https://hydrocouple.org")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "${PROJECT_DESCRIPTION}")
include(CPack)

# The HydroCouple components as an archive of their own, for a host that has no engine
# (HydroCouple Composer) and for the HydroCouple Registry. It installs the build tree, so it is
# not part of `all`: build everything first, then
#   cmake --build <dir> --target hydrocouple_component_archive
if(OPENSWMM_WITH_HYDROCOUPLE)
    # NOTICE holds the license text of the libraries compiled into the components.
    install(FILES LICENSE NOTICE DESTINATION ${CMAKE_INSTALL_DATADIR}/openswmm)
    add_custom_target(hydrocouple_component_archive
        COMMAND ${CMAKE_COMMAND}
            -DBUILD_DIR=${CMAKE_BINARY_DIR} -DCONFIG=$<CONFIG>
            -DARCHIVE=${CMAKE_BINARY_DIR}/hydrocouple-component/openswmm-engine-hydrocouple-component-${OPENSWMM_FULL_VERSION}-${_openswmm_package_os}-${_openswmm_package_arch}.zip
            -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/PackageHydroCoupleComponent.cmake
        VERBATIM)
endif()

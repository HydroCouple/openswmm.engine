# ============================================================================
# CMake entry point for the openswmm Python package (scikit-build-core)
#
# Invoked by `pip install .`, `pip install -e .`, or `python -m build`.
# Responsibilities:
#   1. Resolve the OpenSWMM engine (pre-built CI or from-source local dev).
#   2. Find Python, locate Cython, and discover NumPy include paths.
#   3. Include cmake/CythonHelpers.cmake (shared directives + helpers).
#   4. Delegate extension builds to openswmm/CMakeLists.txt.
# ============================================================================

cmake_minimum_required(VERSION 3.24)

# ============================================================================
# Source-distribution guard: the sdist on PyPI is metadata-only and does NOT
# carry the OpenSWMM C/C++ engine source tree.  Detect that we have neither a
# pre-built engine prefix nor the parent project's CMakeLists.txt reachable
# via add_subdirectory(..) and fail with a clear, actionable error rather
# than letting vcpkg or the C compiler emit a confusing one.  Without this
# guard, a stray VCPKG_ROOT in the user's environment causes the auto-load
# block below to fire and vcpkg then tries to read a vcpkg.json next to the
# unpacked sdist that does not exist.
# ============================================================================
if(NOT DEFINED OPENSWMM_ENGINE_INSTALL_PREFIX
        AND NOT DEFINED ENV{OPENSWMM_ENGINE_INSTALL_PREFIX}
        AND NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../CMakeLists.txt")
    message(FATAL_ERROR
        "openswmm cannot be built from this source distribution: the sdist "
        "does not bundle the OpenSWMM C/C++ engine sources, and no pre-built "
        "engine was supplied via -DOPENSWMM_ENGINE_INSTALL_PREFIX=<path>.\n"
        "\n"
        "Install a pre-built wheel instead:\n"
        "    python -m pip install openswmm\n"
        "\n"
        "Wheels are published for Python 3.10-3.13 on Linux x86_64 and "
        "aarch64 (manylinux and musllinux), macOS 11+ (arm64 and x86_64), "
        "and Windows x64. If pip fell back to this "
        "sdist, no wheel matched your platform/interpreter -- check the "
        "available files at https://pypi.org/project/openswmm/#files and, "
        "if needed, switch to a supported Python version.\n"
        "\n"
        "Source builds are supported only from a full git checkout of the "
        "openswmm.engine repository:\n"
        "    git clone https://github.com/hydrocouple/openswmm.engine\n"
        "    cd openswmm.engine/python\n"
        "    pip install . --no-build-isolation")
endif()

# ============================================================================
# vcpkg manifest directory: the vcpkg.json lives one directory above python/.
# Set VCPKG_MANIFEST_DIR before project() so vcpkg's toolchain file sees it.
# Users who install without vcpkg (e.g. system-lib builds) can ignore this.
# ============================================================================
if(NOT DEFINED CACHE{VCPKG_MANIFEST_DIR})
    set(VCPKG_MANIFEST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.."
        CACHE PATH "Directory containing vcpkg.json" FORCE)
endif()

# ============================================================================
# Base wheel builds the Kokkos-OpenMP plugin, like every other build.
#
# The engine's vcpkg.json lists "gpu" in default-features (pulling Kokkos) and
# OPENSWMM_BUILD_GPU_PLUGIN defaults ON. The wheel follows that default rather
# than opting out of it: OpenMP acceleration of the 2D surface solver is a
# shipped default everywhere, not something a user has to go and find.
#
# The `openswmm-gpu-omp` companion wheel (packages/gpu-omp/) still exists and
# still builds the same plugin — it remains the way to add or refresh the
# plugin against an already-installed base. Both copies are the same artifact
# from the same source; the discovery shim in openswmm/__init__.py prefers the
# in-wheel one, so exactly one is ever dlopen()ed (see the note there about
# OpenMP runtimes).
#
# The features are still pinned explicitly rather than left to
# default-features, so the wheel's dependency set is stated here and does not
# silently follow a future edit of vcpkg.json.
# ============================================================================
if(NOT DEFINED CACHE{VCPKG_MANIFEST_NO_DEFAULT_FEATURES})
    set(VCPKG_MANIFEST_NO_DEFAULT_FEATURES ON CACHE BOOL
        "Wheel states its vcpkg features explicitly instead of following default-features" FORCE)
endif()
if(NOT DEFINED CACHE{VCPKG_MANIFEST_FEATURES})
    # 2d  → HDF5 for the CF-1.11/UGRID output of the explicit marcher (the only
    #       2D integrator since the D2 retirement — no SUNDIALS, no hypre).
    # gpu → Kokkos, for the OpenMP surface-solver plugin built below.
    set(VCPKG_MANIFEST_FEATURES "2d;gpu" CACHE STRING
        "Explicit vcpkg features for the base wheel (2d, gpu)" FORCE)
endif()

# Auto-load vcpkg toolchain when VCPKG_ROOT is set in the environment.
# Must be done before project() so the toolchain is processed at language
# enable time.  Users can override by passing -DCMAKE_TOOLCHAIN_FILE=...
# on the command line or via CMAKE_ARGS / SKBUILD_CMAKE_ARGS.
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE AND DEFINED ENV{VCPKG_ROOT})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake"
        CACHE PATH "vcpkg toolchain file (auto-detected from VCPKG_ROOT)")
    message(STATUS "openswmm-python: auto-loaded vcpkg toolchain from $ENV{VCPKG_ROOT}")
endif()

project(
    openswmm-python
    VERSION 6.0.0
    LANGUAGES C CXX
)

# ============================================================================
# 1. Engine library: find_package (CI pre-built) OR add_subdirectory (local)
# ============================================================================
if(NOT DEFINED OPENSWMM_ENGINE_INSTALL_PREFIX
        AND DEFINED ENV{OPENSWMM_ENGINE_INSTALL_PREFIX})
    set(OPENSWMM_ENGINE_INSTALL_PREFIX "$ENV{OPENSWMM_ENGINE_INSTALL_PREFIX}"
        CACHE PATH "Install prefix of a pre-built OpenSWMM engine")
endif()

if(OPENSWMM_ENGINE_INSTALL_PREFIX)
    message(STATUS "openswmm-python: using pre-built engine from ${OPENSWMM_ENGINE_INSTALL_PREFIX}")
    set(OPENSWMM_USE_PREBUILT_ENGINE TRUE CACHE BOOL "" FORCE)

    find_package(OpenSWMMEngine CONFIG REQUIRED
        PATHS "${OPENSWMM_ENGINE_INSTALL_PREFIX}"
        NO_DEFAULT_PATH
    )

    # Provide openswmm:: ALIAS names consumed by all sub-CMakeLists.
    add_library(openswmm::engine         ALIAS OpenSWMMEngine::openswmm_engine)
    add_library(openswmm::legacy::engine ALIAS OpenSWMMEngine::openswmm_legacy_engine)
    add_library(openswmm::legacy::output ALIAS OpenSWMMEngine::openswmm_legacy_output)
    add_library(openswmm::common         ALIAS OpenSWMMEngine::openswmm_common)
    add_library(openswmm::plugin_sdk     ALIAS OpenSWMMEngine::openswmm_plugin_sdk)

    set(OPENSWMM_ENGINE_ABI_MANIFEST
        "${OPENSWMM_ENGINE_INSTALL_PREFIX}/share/openswmm/engine-abi.json")
    if(NOT EXISTS "${OPENSWMM_ENGINE_ABI_MANIFEST}")
        message(FATAL_ERROR "The pre-built engine has no engine-owned ABI manifest. Rebuild and install the matching engine before compiling these bindings.")
    endif()

    # A prebuilt engine carries its compiled feature set on the imported
    # target. Mirror those features when deciding which optional Python
    # extensions to build; otherwise a 2D engine wheel silently omits the
    # 2D wrappers simply because the parent project's cache options were not
    # evaluated in this standalone package build.
    get_target_property(_openswmm_engine_definitions
        OpenSWMMEngine::openswmm_engine INTERFACE_COMPILE_DEFINITIONS)
    if(NOT DEFINED OPENSWMM_BUILD_2D)
        if("OPENSWMM_HAS_2D=1" IN_LIST _openswmm_engine_definitions)
            set(OPENSWMM_BUILD_2D ON)
        else()
            set(OPENSWMM_BUILD_2D OFF)
        endif()
    endif()
    if(NOT DEFINED OPENSWMM_WITH_GEOPACKAGE)
        if("OPENSWMM_HAS_GEOPACKAGE=1" IN_LIST _openswmm_engine_definitions)
            set(OPENSWMM_WITH_GEOPACKAGE ON)
        else()
            set(OPENSWMM_WITH_GEOPACKAGE OFF)
        endif()
    endif()
    unset(_openswmm_engine_definitions)

    if(NOT DEFINED LIBRARY_VERSION)
        set(LIBRARY_VERSION   "${PROJECT_VERSION}")
        set(LIBRARY_SOVERSION "${PROJECT_VERSION_MAJOR}")
    endif()

else()
    message(STATUS "openswmm-python: building engine from source")
    set(OPENSWMM_USE_PREBUILT_ENGINE FALSE CACHE BOOL "" FORCE)

    set(OPENSWMM_BUILD_TESTS             OFF CACHE BOOL "" FORCE)
    set(OPENSWMM_BUILD_UNIT_TESTS        OFF CACHE BOOL "" FORCE)
    set(OPENSWMM_BUILD_REGRESSION_TESTS  OFF CACHE BOOL "" FORCE)
    set(OPENSWMM_BUILD_BENCHMARKS        OFF CACHE BOOL "" FORCE)
    set(OPENSWMM_BUILD_PYTHON            OFF CACHE BOOL "" FORCE)
    # Build the Kokkos-OpenMP surface plugin into the wheel. Pairs with the
    # "gpu" vcpkg feature selected above.
    if(NOT DEFINED CACHE{OPENSWMM_BUILD_GPU_PLUGIN})
        set(OPENSWMM_BUILD_GPU_PLUGIN    ON CACHE BOOL "" FORCE)
    endif()
    # The plugin is dlopen()ed by path, so it has to land inside the import
    # package rather than at the engine's installed-tree default of lib/ (or
    # bin/ on Windows) — src/engine/2d/gpu/CMakeLists.txt exposes this cache
    # variable for exactly this purpose, and packages/gpu-omp/ overrides it the
    # same way to its own package dir.
    #
    # openswmm/engine specifically: it is where openswmm_engine and its bundled
    # runtime dependencies (libomp included) already install, so the plugin sits
    # beside the one libomp copy the wheel carries — the arrangement the macOS
    # @rpath rewrite in the engine's plugin CMake assumes — and the factory's
    # engine-directory search finds it with no environment variable at all.
    if(NOT DEFINED CACHE{OPENSWMM_GPU_PLUGIN_INSTALL_DESTINATION})
        set(OPENSWMM_GPU_PLUGIN_INSTALL_DESTINATION "openswmm/engine"
            CACHE STRING "" FORCE)
    endif()
    # A wheel build has one GPU backend. The release wheels for Linux x86_64 and
    # Windows also carry the CUDA plugin: scripts/build_wheel_cuda_plugin.py
    # builds it from this project in a second build tree and stages it in the
    # directory this environment variable names, and openswmm/CMakeLists.txt
    # installs the staged files beside the engine. cibuildwheel sets the variable
    # for every Linux container of a run, and only the container that built the
    # plugin has the directory, so a directory that does not exist adds nothing;
    # the release workflow checks the wheels that must carry the plugin.
    if(NOT OPENSWMM_GPU_EXTRA_PLUGIN_DIR
       AND IS_DIRECTORY "$ENV{OPENSWMM_WHEEL_GPU_PLUGIN_DIR}")
        set(OPENSWMM_GPU_EXTRA_PLUGIN_DIR "$ENV{OPENSWMM_WHEEL_GPU_PLUGIN_DIR}"
            CACHE PATH "" FORCE)
    endif()

    # Disable WINDOWS_EXPORT_ALL_SYMBOLS: the cmake -E __create_def step
    # cannot parse /GL (LTCG) object files on Windows CI.
    set(CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS OFF)

    add_subdirectory(
        "${CMAKE_CURRENT_SOURCE_DIR}/.."
        "${CMAKE_BINARY_DIR}/parent_build"
        EXCLUDE_FROM_ALL
    )
endif()

# ============================================================================
# 1a. External engine: bindings for a host process that loads the engine
#
# An application that embeds Python and links the engine itself (SWMMVis) needs
# bindings that use its engine image. The extensions already reference the
# engine by install name (@rpath/libopenswmm.engine.6.dylib, the SONAME, the
# DLL's module name), which the loader matches to the image the host loaded;
# this build ships no engine and no legacy library beside them. Build the wheel
# with python/scripts/build_external_engine_wheel.py: it runs no repair tool
# (delocate, auditwheel and delvewheel copy the engine in under a new name,
# which loads a second engine) and stamps a local version naming the ABI.
# ============================================================================
option(OPENSWMM_EXTERNAL_ENGINE
    "Use the engine the host process loads; ship no engine or legacy library" OFF)
if(OPENSWMM_EXTERNAL_ENGINE AND NOT OPENSWMM_USE_PREBUILT_ENGINE)
    message(FATAL_ERROR "OPENSWMM_EXTERNAL_ENGINE builds against a pre-built engine: "
        "set OPENSWMM_ENGINE_INSTALL_PREFIX to the engine install the host uses.")
endif()

# ============================================================================
# 2. Global settings
# ============================================================================
set(CMAKE_MACOSX_RPATH          ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
# Append the linked engine dylib directory to each extension's install rpath
# automatically.  For a pre-built engine install (OPENSWMM_ENGINE_INSTALL_PREFIX)
# this adds prefix/lib; for an editable build it adds the build-tree dir.
# delocate/auditwheel rewrite all rpaths for wheel distribution anyway.
if(NOT WIN32)
    set(CMAKE_SKIP_BUILD_RPATH            FALSE)
    set(CMAKE_BUILD_WITH_INSTALL_RPATH    FALSE)
    set(CMAKE_INSTALL_RPATH_USE_LINK_PATH TRUE)
endif()
set(CMAKE_INSTALL_OPENMP_LIBRARIES  TRUE)
include(InstallRequiredSystemLibraries)

# ============================================================================
# 2a. OpenMP — use the same custom FindOpenMP.cmake as the parent project.
#
# In source mode the parent's src/engine/CMakeLists.txt already includes it,
# so the OpenMP::OpenMP_C/CXX targets exist when we reach here.
# In pre-built mode the parent is skipped, so we must ensure the targets exist
# ourselves before any Cython extension is linked.
# ============================================================================
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../cmake")
if(NOT TARGET OpenMP::OpenMP_CXX)
    include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/FindOpenMP.cmake")
endif()

# ============================================================================
# 3. Python (standard CMake FindPython — scikit-build-core populates hints)
# ============================================================================
find_package(Python REQUIRED COMPONENTS Interpreter Development.Module)
message(STATUS "Python executable : ${Python_EXECUTABLE}")
message(STATUS "Python version    : ${Python_VERSION}")

# ============================================================================
# 4. Cython driver — invoked as `python -m cython` so the cython that runs
#    is ALWAYS the one installed in the active interpreter.  Calling a
#    `cython` binary discovered on PATH is a footgun: the binary may shebang
#    a different interpreter (e.g. a system / conda Python), in which case
#    `cimport numpy` resolves to that interpreter's numpy/*.cython-3?.pxd
#    instead of the venv's, producing ABI mismatches at compile time
#    (e.g. _PyArray_Descr.subarray on numpy 2.x).
# ============================================================================
execute_process(
    COMMAND "${Python_EXECUTABLE}" -c "import Cython, sys; sys.stdout.write(Cython.__version__)"
    OUTPUT_VARIABLE _cython_version
    RESULT_VARIABLE _cython_check_rc
    OUTPUT_STRIP_TRAILING_WHITESPACE
)
if(NOT _cython_check_rc EQUAL 0)
    message(FATAL_ERROR
        "Cython is not importable from the active Python (${Python_EXECUTABLE}).\n"
        "Install it with:  ${Python_EXECUTABLE} -m pip install 'cython>=3.0.12'")
endif()
# OPENSWMM_CYTHON_EXECUTABLE is treated as a list so add_custom_command's
# COMMAND expansion runs `<python> -m cython ...`.
set(OPENSWMM_CYTHON_EXECUTABLE "${Python_EXECUTABLE};-m;cython"
    CACHE STRING "Cython driver (python -m cython) for the active interpreter" FORCE)
message(STATUS "Cython driver     : ${Python_EXECUTABLE} -m cython (Cython ${_cython_version})")

# ============================================================================
# 5. NumPy include directory + pxd patch
#
# numpy.get_include() returns the C headers used by the .cxx compiler.
# Separately, numpy ships Cython declaration files (numpy/__init__.cython-30.pxd
# etc.) that have a known incompatibility with numpy 2.x — see
# cmake/PatchNumpyPxd.cmake for the full story.  We materialise patched
# copies into the build tree and prepend them to Cython's --include-dir so
# our extensions compile against numpy 2.x without modifying the user's
# numpy install.
# ============================================================================
execute_process(
    COMMAND "${Python_EXECUTABLE}" -c "import numpy; print(numpy.get_include())"
    OUTPUT_VARIABLE NUMPY_INCLUDE_DIR
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE _numpy_rc
)
if(NOT _numpy_rc EQUAL 0)
    message(FATAL_ERROR "Could not determine NumPy include directory")
endif()
message(STATUS "NumPy include dir : ${NUMPY_INCLUDE_DIR}")
set(NUMPY_INCLUDE_DIR "${NUMPY_INCLUDE_DIR}" CACHE PATH "" FORCE)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/PatchNumpyPxd.cmake")
openswmm_patch_numpy_pxd()
set(OPENSWMM_NUMPY_PATCHED_INCLUDE_DIR
    "${OPENSWMM_NUMPY_PATCHED_INCLUDE_DIR}" CACHE PATH "" FORCE)

# ============================================================================
# 6. Cython helper functions (shared directives + add_cython_extension)
# ============================================================================
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/CythonHelpers.cmake")

# ============================================================================
# 7. Cython extensions
# ============================================================================
add_subdirectory(openswmm)

# Kokkos overlay port — Serial + OpenMP (default) or CUDA (Phase 2 `cuda` feature).
#
# vcpkg ships no kokkos port, so the project's `gpu` feature (kokkos + sundials)
# cannot resolve against the stock registry. This overlay supplies one.
#
# Default build: Serial + OpenMP host backends (on AppleClang OpenMP needs the
# Homebrew libomp wiring below). With the `cuda` feature: Serial + CUDA device
# backend — requires the CUDA toolkit and the target GPU architecture, supplied
# via the OPENSWMM_KOKKOS_CUDA_ARCH env var (a Kokkos_ARCH_* suffix, e.g.
# AMPERE80, HOPPER90). The cuda feature CANNOT build on macOS/Apple Silicon
# (no nvcc); build it on a CUDA host/CI. Device code is compiled by nvcc through
# CMake's CUDA language, on Windows and Linux alike; the host C++ compiler is unchanged.

vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO kokkos/kokkos
    REF "${VERSION}"
    SHA512 34825f2d0f202f49fecc24050a4790cb721f3a4cca21381fd0eb0c302bbafe90f997dc96130c2b2479c4344d11dbb062d4b41f2aaab11e49f5bd1da2c9e5d929
    HEAD_REF master
    PATCHES
        # MSVC defines `_OPENMP` as 200203 even under `/openmp:llvm`, so Kokkos'
        # `execute_in_serial()` falls back to the deprecated `omp_get_nested()`.
        # MSVC's LLVM runtime (libomp140) prints "OMP: Info #276 ... deprecated"
        # on every call (every kernel launch); in a GUI host it AllocConsole()s a
        # console window to print it, and closing that window terminates the
        # host (HydroCouple/openswmm.engine#160). The patch takes the
        # `omp_get_max_active_levels()` path on MSVC. Drop once fixed upstream.
        msvc-openmp-active-levels.patch
        # Lets the CUDA build carry device code for several GPU architectures
        # (OPENSWMM_KOKKOS_CUDA_ARCHITECTURES, CMake CUDA language only). Kokkos
        # accepts one Kokkos_ARCH_* and builds for that architecture alone, and
        # its relocatable device code does not run on another GPU generation.
        cuda-multi-architecture.patch
        # MSVC 14.52 behind nvcc rejects a ViewCtorProp constructor with "C3520:
        # 'P': parameter pack must be expanded in this context". Upstream fix
        # c61b9c7b6, in Kokkos 5.3.0. Drop when the port moves to 5.3 or later.
        msvc-cuda-view-ctor-prop.patch
)

# Kokkos' shared (DLL) build is broken on MSVC: kokkoscore.dll exports no
# symbols, so MSVC produces no import library and the dependent Kokkos DLLs
# fail to link ("LNK1104: cannot open file 'kokkoscore.lib'"). Kokkos upstream
# recommends static linkage on Windows. The only consumer of the Kokkos library
# here is the openswmm_gpu_omp plugin DLL (SUNDIALS' Kokkos N_Vector is
# header-only and links no Kokkos library of its own), so a single static
# Kokkos copy is safe — there is no second runtime to clash with.
if(VCPKG_TARGET_IS_WINDOWS)
    vcpkg_check_linkage(ONLY_STATIC_LIBRARY)
endif()

string(COMPARE EQUAL "${VCPKG_LIBRARY_LINKAGE}" "dynamic" KOKKOS_SHARED)

# AppleClang's stock CMake FindOpenMP cannot locate Homebrew libomp on its own.
# Rather than duplicate that search here, route Kokkos' internal
# find_package(OpenMP) through the project's own finder — the SAME
# cmake/FindOpenMP.cmake the engine build uses (src/engine/CMakeLists.txt) — by
# putting the project cmake/ dir on CMAKE_MODULE_PATH for the Kokkos
# sub-configure. This keeps a single source of truth for how macOS locates
# libomp; if that finder changes, both the engine and this overlay follow.
#
# Apple-gated on purpose: the project finder only acts on APPLE and is a no-op
# elsewhere, so injecting it on Linux/Windows would shadow the working stock
# FindOpenMP and break Kokkos' OpenMP detection there. The overlay lives at
# <repo>/vcpkg-overlays/kokkos, so the finder is two levels up in <repo>/cmake.
set(OPENMP_HINTS)
if(VCPKG_TARGET_IS_OSX)
    get_filename_component(OPENSWMM_CMAKE_DIR
        "${CMAKE_CURRENT_LIST_DIR}/../../cmake" ABSOLUTE)
    if(EXISTS "${OPENSWMM_CMAKE_DIR}/FindOpenMP.cmake")
        list(APPEND OPENMP_HINTS "-DCMAKE_MODULE_PATH=${OPENSWMM_CMAKE_DIR}")
    else()
        message(WARNING
            "kokkos overlay: expected the project OpenMP finder at "
            "'${OPENSWMM_CMAKE_DIR}/FindOpenMP.cmake' but it was not found; "
            "falling back to CMake's stock FindOpenMP (may fail to locate "
            "Homebrew libomp under AppleClang).")
    endif()
endif()

# Backend selection. Serial is always on (host fallback space). A device feature
# (`cuda`/`rocm`/`sycl`) swaps the host-parallel OpenMP backend for that device
# backend; with no device feature, the default OpenMP host backend is built.
set(BACKEND_OPTIONS -DKokkos_ENABLE_SERIAL=ON)
if("cuda" IN_LIST FEATURES)
    list(APPEND BACKEND_OPTIONS
        -DKokkos_ENABLE_CUDA=ON
        -DKokkos_ENABLE_CUDA_LAMBDA=ON
        -DKokkos_ENABLE_CUDA_CONSTEXPR=ON
        -DKokkos_ENABLE_CUDA_RELOCATABLE_DEVICE_CODE=ON)
    # nvcc and its release. CUDA_PATH (on Windows the installer points it at the
    # newest toolkit; vcpkg passes it through) picks the toolkit. Without it,
    # Windows takes the newest installed v<major>.<minor>, and Linux the nvcc on
    # PATH or in /usr/local/cuda. The release decides which GPU architectures the
    # default build below can target.
    set(_kokkos_nvcc "")
    set(_kokkos_cuda_version "")
    if(VCPKG_TARGET_IS_WINDOWS)
        if(DEFINED ENV{CUDA_PATH} AND EXISTS "$ENV{CUDA_PATH}/bin/nvcc.exe")
            set(_kokkos_nvcc "$ENV{CUDA_PATH}/bin/nvcc.exe")
        else()
            file(GLOB _cuda_dirs LIST_DIRECTORIES true
                "C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v*")
            list(SORT _cuda_dirs COMPARE NATURAL ORDER DESCENDING)
            foreach(_cuda_dir IN LISTS _cuda_dirs)
                if(EXISTS "${_cuda_dir}/bin/nvcc.exe")
                    set(_kokkos_nvcc "${_cuda_dir}/bin/nvcc.exe")
                    break()
                endif()
            endforeach()
        endif()
        if(NOT _kokkos_nvcc)
            message(FATAL_ERROR
                "kokkos[cuda] on Windows: nvcc.exe not found. "
                "Install the CUDA Toolkit and set CUDA_PATH, or install to the "
                "default path (C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v<ver>).")
        endif()
    else()
        if(DEFINED ENV{CUDA_PATH} AND EXISTS "$ENV{CUDA_PATH}/bin/nvcc")
            set(_kokkos_nvcc "$ENV{CUDA_PATH}/bin/nvcc")
        else()
            find_program(_kokkos_nvcc_program nvcc PATHS /usr/local/cuda/bin)
            if(_kokkos_nvcc_program)
                set(_kokkos_nvcc "${_kokkos_nvcc_program}")
            endif()
        endif()
        if(NOT _kokkos_nvcc)
            message(FATAL_ERROR
                "kokkos[cuda]: nvcc not found. Install the CUDA Toolkit and set "
                "CUDA_PATH to it, or put its bin directory on PATH.")
        endif()
    endif()
    if(_kokkos_nvcc)
        execute_process(COMMAND "${_kokkos_nvcc}" --version
            OUTPUT_VARIABLE _nvcc_out RESULT_VARIABLE _nvcc_rc)
        if(NOT _nvcc_rc EQUAL 0 OR NOT _nvcc_out MATCHES "release ([0-9]+\\.[0-9]+)")
            message(FATAL_ERROR "kokkos[cuda]: could not read the CUDA release of ${_kokkos_nvcc}")
        endif()
        set(_kokkos_cuda_version "${CMAKE_MATCH_1}")
        # The device code is C++20 (CMAKE_CUDA_STANDARD below), which nvcc accepts from 12.0.
        if(_kokkos_cuda_version VERSION_LESS 12.0)
            message(FATAL_ERROR
                "kokkos[cuda]: CUDA ${_kokkos_cuda_version} (${_kokkos_nvcc}) is too old; "
                "the C++20 device code needs CUDA 12.0 or newer. Set CUDA_PATH to a newer toolkit.")
        endif()
    endif()
    # GPU architecture. An explicit OPENSWMM_KOKKOS_CUDA_ARCH (a Kokkos_ARCH_*
    # suffix, e.g. AMPERE80) builds for that one architecture; vcpkg clears the
    # environment of its builds, so it only arrives when VCPKG_KEEP_ENV_VARS
    # names it. Kokkos' own detection cannot run a device program inside vcpkg.
    set(_kokkos_cuda_arch "")
    if(DEFINED ENV{OPENSWMM_KOKKOS_CUDA_ARCH} AND NOT "$ENV{OPENSWMM_KOKKOS_CUDA_ARCH}" STREQUAL "")
        set(_kokkos_cuda_arch "$ENV{OPENSWMM_KOKKOS_CUDA_ARCH}")
    elseif(DEFINED ENV{OPENSWMMENGINE_KOKKOS_CUDA_ARCH} AND NOT "$ENV{OPENSWMMENGINE_KOKKOS_CUDA_ARCH}" STREQUAL "")
        set(_kokkos_cuda_arch "$ENV{OPENSWMMENGINE_KOKKOS_CUDA_ARCH}")
    endif()
    if(_kokkos_cuda_arch)
        list(APPEND BACKEND_OPTIONS "-DKokkos_ARCH_${_kokkos_cuda_arch}=ON")
    else()
        # Default: one device binary for each GPU generation from
        # Turing (RTX 20) to Blackwell (RTX 50), so a build made on one card
        # runs on another. A binary for X.y runs on X.z with z >= y, hence one
        # entry per major revision plus 8.9. Kokkos_ARCH_* names the lowest so
        # Kokkos assumes no newer instruction. 10.0 and 12.0 need CUDA 12.8+,
        # so an older toolkit stops at 9.0 (a Blackwell card then runs the CPU solver).
        set(_kokkos_cuda_archs "75,80,89,90")
        if(_kokkos_cuda_version VERSION_GREATER_EQUAL 12.8)
            string(APPEND _kokkos_cuda_archs ",100,120")
        endif()
        list(APPEND BACKEND_OPTIONS
            "-DKokkos_ARCH_TURING75=ON"
            "-DOPENSWMM_KOKKOS_CUDA_ARCHITECTURES=${_kokkos_cuda_archs}")
        message(STATUS "kokkos[cuda]: CUDA ${_kokkos_cuda_version}, building for CUDA architectures ${_kokkos_cuda_archs}")
    endif()
    # nvcc_wrapper is a bash script (absent on Windows), builds for one GPU
    # architecture, and would have to compile every consumer's C++ as well, so
    # no platform uses it here. Kokkos 4.7 offers a built-in path: set
    # Kokkos_ENABLE_COMPILE_AS_CMAKE_LANGUAGE=ON (cmake/kokkos_enable_options.cmake:87).
    # This tells Kokkos to check CMAKE_CUDA_COMPILER (nvcc) instead of
    # CMAKE_CXX_COMPILER (cl.exe) when identifying the compiler, which sets
    # KOKKOS_CXX_COMPILER_ID=NVIDIA and satisfies kokkos_test_cxx_std.cmake:140
    # without requiring nvcc_wrapper or Clang. cmake's native CUDA language then
    # compiles device code with nvcc and host C++ with the host compiler (MSVC,
    # GCC); its flags (e.g. -std:c++20 with MSVC colon syntax) are never forwarded to nvcc.
    message(STATUS "kokkos[cuda]: CUDA language mode, nvcc=${_kokkos_nvcc}")
    list(APPEND BACKEND_OPTIONS
        "-DKokkos_ENABLE_COMPILE_AS_CMAKE_LANGUAGE=ON"
        "-DCMAKE_CUDA_COMPILER=${_kokkos_nvcc}"
        "-DCMAKE_CUDA_STANDARD=20"
        "-DCMAKE_CUDA_STANDARD_REQUIRED=ON")
    if(VCPKG_TARGET_IS_WINDOWS)
        list(APPEND BACKEND_OPTIONS
            # CUDA 13.x CCCL headers require MSVC standard-conforming preprocessor.
            # cmake's CUDA language does NOT auto-wrap CMAKE_CXX_FLAGS into -Xcompiler
            # for nvcc, so the flag must be injected directly via CMAKE_CUDA_FLAGS.
            # VCPKG_CXX_FLAGS (below) covers regular CXX-only translation units.
            "-DCMAKE_CUDA_FLAGS=-Xcompiler=/Zc:preprocessor")
    else()
        # The static Kokkos libraries are linked into the plugin, a shared
        # library. vcpkg's toolchain adds -fPIC for C and C++ only.
        list(APPEND BACKEND_OPTIONS "-DCMAKE_POSITION_INDEPENDENT_CODE=ON")
    endif()
    set(OPENMP_HINTS)  # no libomp needed for the device build
elseif("rocm" IN_LIST FEATURES)
    # Phase 5 AMD backend. Build with ROCm's hipcc as the C++ compiler.
    list(APPEND BACKEND_OPTIONS -DKokkos_ENABLE_HIP=ON)
    if(DEFINED ENV{OPENSWMM_KOKKOS_HIP_ARCH})
        list(APPEND BACKEND_OPTIONS "-DKokkos_ARCH_$ENV{OPENSWMM_KOKKOS_HIP_ARCH}=ON")
    else()
        message(WARNING
            "kokkos[rocm]: OPENSWMM_KOKKOS_HIP_ARCH not set — letting Kokkos "
            "auto-detect the GPU arch (may fail in CI without a visible device).")
    endif()
    set(OPENMP_HINTS)  # no libomp needed for the device build
elseif("sycl" IN_LIST FEATURES)
    # Phase 5 Intel backend. Build with oneAPI's icpx as the C++ compiler.
    list(APPEND BACKEND_OPTIONS -DKokkos_ENABLE_SYCL=ON)
    if(DEFINED ENV{OPENSWMM_KOKKOS_SYCL_ARCH})
        list(APPEND BACKEND_OPTIONS "-DKokkos_ARCH_$ENV{OPENSWMM_KOKKOS_SYCL_ARCH}=ON")
    else()
        message(WARNING
            "kokkos[sycl]: OPENSWMM_KOKKOS_SYCL_ARCH not set — letting Kokkos "
            "auto-detect the GPU arch (may fail in CI without a visible device).")
    endif()
    set(OPENMP_HINTS)  # no libomp needed for the device build
else()
    list(APPEND BACKEND_OPTIONS -DKokkos_ENABLE_OPENMP=ON)
    # MSVC's default `/openmp` advertises only OpenMP 2.0, but Kokkos requires
    # >= 3.0, so stock FindOpenMP rejects it ("Found unsuitable version 2.0").
    # Route the Kokkos host backend through MSVC's LLVM OpenMP runtime
    # (`/openmp:llvm`), which implements the OpenMP 3.x constructs Kokkos uses,
    # and tell FindOpenMP no extra link library is needed — the runtime is
    # supplied by the compiler switch.
    #
    # The catch: even under `/openmp:llvm`, MSVC still defines the `_OPENMP`
    # macro as `200203` (2.0), so FindOpenMP's version probe computes 2.0 and
    # rejects it against Kokkos' >= 3.0 requirement. The macro is the only thing
    # that is stale — the runtime/codegen support the newer constructs — so we
    # pin OpenMP_<lang>_SPEC_DATE to an OpenMP 4.5 date (2015-11). FindOpenMP
    # skips its `_OPENMP` probe when SPEC_DATE is already set, computes 4.5, and
    # accepts the toolchain. This keeps the OpenMP host backend enabled on
    # Windows (OpenMP is the default backend on every platform).
    if(VCPKG_TARGET_IS_WINDOWS)
        list(APPEND OPENMP_HINTS
            "-DOpenMP_C_FLAGS=-openmp:llvm"
            "-DOpenMP_C_LIB_NAMES="
            "-DOpenMP_C_SPEC_DATE=201511"
            "-DOpenMP_CXX_FLAGS=-openmp:llvm"
            "-DOpenMP_CXX_LIB_NAMES="
            "-DOpenMP_CXX_SPEC_DATE=201511")
    endif()
endif()

# CUDA 13.x CCCL headers (bundled in the CUDA toolkit) require the MSVC
# standard-conforming preprocessor. cl.exe's legacy default preprocessor
# triggers a fatal #error in cuda/std/__cccl/preprocessor.h(23):
#   "MSVC/cl.exe with traditional preprocessor is used ... pass /Zc:preprocessor"
# When nvcc uses cl.exe as the host compiler it forwards CMAKE_CXX_FLAGS via
# -Xcompiler, so adding /Zc:preprocessor to VCPKG_CXX_FLAGS (which flows into
# CMAKE_CXX_FLAGS via the vcpkg toolchain) silences the error and enables the
# conforming preprocessor for all Kokkos compilation units.
if(VCPKG_TARGET_IS_WINDOWS AND "cuda" IN_LIST FEATURES)
    string(APPEND VCPKG_CXX_FLAGS " /Zc:preprocessor")
    string(APPEND VCPKG_C_FLAGS " /Zc:preprocessor")
endif()

# Keep Kokkos' internal debug instrumentation OFF in BOTH the debug and release
# sub-builds. vcpkg installs a single (release) header set, but under a Debug
# CMAKE_BUILD_TYPE Kokkos turns KOKKOS_ENABLE_DEBUG on, which changes the
# SharedAllocationRecord ABI — so the debug lib loses the out-of-line ctor the
# (release) installed headers reference, and a Debug consumer fails to link
# (undefined SharedAllocationRecord(...,std::string)). Forcing it OFF makes the
# debug lib match the installed headers so Debug builds of the plugin link.
vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        ${BACKEND_OPTIONS}
        -DKokkos_ENABLE_DEBUG=OFF
        -DKokkos_ENABLE_DEBUG_BOUNDS_CHECK=OFF
        -DKokkos_ENABLE_DEBUG_DUALVIEW_MODIFY_CHECK=OFF
        -DKokkos_ENABLE_TESTS=OFF
        -DKokkos_ENABLE_EXAMPLES=OFF
        -DKokkos_ENABLE_BENCHMARKS=OFF
        -DBUILD_SHARED_LIBS=${KOKKOS_SHARED}
        -DCMAKE_CXX_STANDARD=20
        ${OPENMP_HINTS}
)

vcpkg_cmake_install()
vcpkg_cmake_config_fixup(PACKAGE_NAME Kokkos CONFIG_PATH lib/cmake/Kokkos)

file(REMOVE_RECURSE
    "${CURRENT_PACKAGES_DIR}/debug/include"
    "${CURRENT_PACKAGES_DIR}/debug/share")

# Kokkos installs helper scripts (hpcbind, nvcc_wrapper, kokkos_launch_compiler)
# into bin/. For a host build these are unused and trip vcpkg's static-lib bin/
# policy, so drop them. The CUDA build uses cmake's native CUDA language mode
# (Kokkos_ENABLE_COMPILE_AS_CMAKE_LANGUAGE=ON), so consumers use cmake's CUDA
# language directly instead of nvcc_wrapper or kokkos_launch_compiler -- drop
# bin/ there too. The rocm/sycl backends drop bin/ like the host build.
file(REMOVE_RECURSE
    "${CURRENT_PACKAGES_DIR}/bin"
    "${CURRENT_PACKAGES_DIR}/debug/bin")

vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE")

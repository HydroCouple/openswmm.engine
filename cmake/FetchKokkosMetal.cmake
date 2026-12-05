include_guard(GLOBAL)
set(OPENSWMM_KOKKOS_SOURCE_DIR "" CACHE PATH "Override the Apple GPU Kokkos source checkout")
set(OPENSWMM_KOKKOS_GIT_REPOSITORY "https://github.com/HydroCouple/kokkos.git" CACHE STRING "Apple GPU Kokkos fork")
set(OPENSWMM_KOKKOS_GIT_TAG "" CACHE STRING "Override the pinned Apple GPU Kokkos revision")
if(NOT OPENSWMM_KOKKOS_GIT_TAG)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/KokkosMetalRevision.txt")
    file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/KokkosMetalRevision.txt" OPENSWMM_KOKKOS_GIT_TAG LIMIT_COUNT 1)
endif()

# The local Kokkos checkout for the worker: OPENSWMM_KOKKOS_SOURCE_DIR, else the engine's
# toolchains/metal/kokkos (a local, untracked toolchain folder), else none (fetch the pin).
# A local checkout must sit at the pinned revision: one at any other revision would build
# the worker against a different Kokkos with no other sign.
function(openswmm_metal_kokkos_source out)
    get_filename_component(local "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../toolchains/metal/kokkos" ABSOLUTE)
    if(OPENSWMM_KOKKOS_SOURCE_DIR)
        if(NOT EXISTS "${OPENSWMM_KOKKOS_SOURCE_DIR}/CMakeLists.txt")
            message(FATAL_ERROR "Invalid OPENSWMM_KOKKOS_SOURCE_DIR: ${OPENSWMM_KOKKOS_SOURCE_DIR}")
        endif()
        set(source "${OPENSWMM_KOKKOS_SOURCE_DIR}")
    elseif(EXISTS "${local}/CMakeLists.txt")
        set(source "${local}")
    else()
        set(${out} "" PARENT_SCOPE)
        return()
    endif()
    find_package(Git REQUIRED)
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${source}" rev-parse --show-toplevel
        OUTPUT_VARIABLE top OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    file(REAL_PATH "${source}" real)
    set(head "")
    if(top STREQUAL real)  # not a plain copy inside some other repository
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${source}" rev-parse --verify --quiet HEAD
            OUTPUT_VARIABLE head OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    endif()
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${source}" rev-parse --verify --quiet
        "${OPENSWMM_KOKKOS_GIT_TAG}^{commit}"
        OUTPUT_VARIABLE pinned OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(NOT head OR NOT head STREQUAL pinned)
        if(NOT head)
            set(head "not a Git checkout")
        endif()
        message(FATAL_ERROR "Kokkos checkout ${source} (HEAD: ${head}) is not at the pinned "
            "revision ${OPENSWMM_KOKKOS_GIT_TAG}. Check out the pin there, or point "
            "OPENSWMM_KOKKOS_SOURCE_DIR at a checkout that is at it.")
    endif()
    set(${out} "${source}" PARENT_SCOPE)
endfunction()

# Called only from the AdaptiveCpp child build. The host plugin owns a different Kokkos ABI.
function(openswmm_fetch_metal_kokkos)
    include(FetchContent)
    openswmm_metal_kokkos_source(source)
    if(source)
        message(STATUS "Metal worker: using Kokkos checkout ${source}")
        FetchContent_Declare(kokkos SOURCE_DIR "${source}")
    else()
        message(STATUS "Metal worker: fetching ${OPENSWMM_KOKKOS_GIT_REPOSITORY} @ ${OPENSWMM_KOKKOS_GIT_TAG}")
        FetchContent_Declare(kokkos GIT_REPOSITORY "${OPENSWMM_KOKKOS_GIT_REPOSITORY}"
            GIT_TAG "${OPENSWMM_KOKKOS_GIT_TAG}")
    endif()
    FetchContent_MakeAvailable(kokkos)
endfunction()

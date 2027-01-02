# SPDX-License-Identifier: Apache-2.0
#
# Builds the host of test_engine_component_installed by itself: no engine, no vcpkg, on a
# machine that has never built the engine. The release workflow runs it there against each
# HydroCouple component archive (scripts/check_hydrocouple_component_archive.py).
#
#   cmake -S tests/components/installed_host -B <build>
#   cmake --build <build> --config Release        ->  <build>/component_installed_host
cmake_minimum_required(VERSION 3.21)
project(openswmm_component_installed_host LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()

# The pinned HydroCouple interfaces the components are built against.
include(${CMAKE_CURRENT_SOURCE_DIR}/../../../cmake/FetchHydroCouple.cmake)
find_package(nlohmann_json CONFIG QUIET)
if(NOT nlohmann_json_FOUND)
    include(FetchContent)
    set(JSON_BuildTests OFF CACHE INTERNAL "")
    # The version vcpkg builds the engine with.
    FetchContent_Declare(nlohmann_json
        GIT_REPOSITORY https://github.com/nlohmann/json.git
        GIT_TAG        v3.12.0
        GIT_SHALLOW    TRUE
        EXCLUDE_FROM_ALL)
    FetchContent_MakeAvailable(nlohmann_json)
endif()

add_executable(component_installed_host ../../unit/engine/test_component_installed_host.cpp)
target_link_libraries(component_installed_host PRIVATE
    HydroCouple::HydroCouple nlohmann_json::nlohmann_json ${CMAKE_DL_LIBS})
# One place on every generator; $<1:...> stops a per-configuration subfolder.
set_target_properties(component_installed_host PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY $<1:${CMAKE_BINARY_DIR}>)

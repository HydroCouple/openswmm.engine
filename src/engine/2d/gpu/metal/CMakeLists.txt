cmake_minimum_required(VERSION 3.22)
project(OpenSwmmMetalFaces LANGUAGES CXX)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    message(FATAL_ERROR "The OpenSWMM Metal worker is macOS-only")
endif()
set(Kokkos_ENABLE_SYCL ON CACHE BOOL "Enable SYCL in the worker's Kokkos build")
set(Kokkos_ENABLE_ONEDPL OFF CACHE BOOL "Use AdaptiveCpp without oneDPL")
set(BUILD_SHARED_LIBS OFF CACHE BOOL "Link the worker's private Kokkos libraries statically")
include("${CMAKE_CURRENT_LIST_DIR}/../../../../../cmake/FetchKokkosMetal.cmake")
openswmm_fetch_metal_kokkos()
add_executable(openswmm_metal_faces FaceWorker.cpp)
target_compile_features(openswmm_metal_faces PRIVATE cxx_std_20)
target_link_libraries(openswmm_metal_faces PRIVATE Kokkos::kokkos)

# CI runs the same kernels on hosted Macs whose GPU is unavailable.
# The installed worker always enforces sycl::backend::metal.
add_executable(openswmm_faces_cpu_control EXCLUDE_FROM_ALL FaceWorker.cpp)
target_compile_definitions(openswmm_faces_cpu_control PRIVATE OPENSWMM_FACE_CPU_CONTROL)
target_link_libraries(openswmm_faces_cpu_control PRIVATE Kokkos::kokkos)
target_compile_features(openswmm_faces_cpu_control PRIVATE cxx_std_20)

# Device-resident first-order FULL_SWE step benchmark (whole-substep program, phase 1), on Metal
# and on the CPU control. Its mesh comes from bench/bench_scenario.cpp, built against the engine.
foreach(_bench openswmm_metal_bench openswmm_metal_bench_cpu_control)
    add_executable(${_bench} EXCLUDE_FROM_ALL bench/MetalBench.cpp)
    target_link_libraries(${_bench} PRIVATE Kokkos::kokkos)
    target_compile_features(${_bench} PRIVATE cxx_std_20)
endforeach()
target_compile_definitions(openswmm_metal_bench_cpu_control PRIVATE OPENSWMM_FACE_CPU_CONTROL)

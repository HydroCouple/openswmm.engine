#
# tests/unit/output/CMakeLists.txt
#
# Unit tests for the new openswmm_engine output layer.
# Add add_gtest_unit() calls here as output unit tests are created.
#

cmake_minimum_required(VERSION 3.21)

find_package(GTest CONFIG REQUIRED)
add_executable(test_flowtrace test_flowtrace.cpp)
target_link_libraries(test_flowtrace PRIVATE openswmm_engine GTest::gtest_main)
target_compile_features(test_flowtrace PRIVATE cxx_std_20)
openswmm_stage_test_runtime_deps(test_flowtrace)
add_test(NAME test_flowtrace COMMAND test_flowtrace)
set_tests_properties(test_flowtrace PROPERTIES LABELS "unit;output;trace")
target_compile_definitions(test_flowtrace PRIVATE TRACE_TEST_OUTPUT="${CMAKE_SOURCE_DIR}/plans/artifacts/flow_trace_2026-10-01")
add_subdirectory(reader)

# Particle tracking: the headless tracker compiled on its own (no HDF5, no engine link), and
# the C API end to end over a synthetic 2D results file written with raw HDF5.
add_executable(test_particle_tracker
    test_particle_tracker.cpp
    ${CMAKE_SOURCE_DIR}/src/engine/output/ParticleTracker.cpp
    ${CMAKE_SOURCE_DIR}/src/engine/output/ParticleTraceJson.cpp
    ${CMAKE_SOURCE_DIR}/src/engine/output/ParticleTraceFile.cpp)
target_compile_features(test_particle_tracker PRIVATE cxx_std_20)
target_include_directories(test_particle_tracker PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/output)
target_link_libraries(test_particle_tracker PRIVATE GTest::gtest_main)
add_test(NAME test_particle_tracker COMMAND test_particle_tracker)
set_tests_properties(test_particle_tracker PROPERTIES LABELS "unit;output;ptrack")

if(OPENSWMM_BUILD_2D AND OPENSWMM_2D_HDF5_OUTPUT)
    add_executable(test_particle_tracking_api test_particle_tracking_api.cpp)
    target_compile_features(test_particle_tracking_api PRIVATE cxx_std_20)
    target_link_libraries(test_particle_tracking_api PRIVATE openswmm_engine GTest::gtest_main)
    target_compile_definitions(test_particle_tracking_api PRIVATE
        PTRACK_TEST_OUTPUT="${CMAKE_SOURCE_DIR}/tests/output/particle_tracking_2026-12-21")
    # The fixture writer needs its own HDF5; the engine's copy is private to it.
    if(TARGET hdf5::hdf5-shared)
        target_link_libraries(test_particle_tracking_api PRIVATE hdf5::hdf5-shared)
    elseif(TARGET hdf5::hdf5-static)
        target_link_libraries(test_particle_tracking_api PRIVATE hdf5::hdf5-static)
    else()
        if(NOT HDF5_FOUND)
            find_package(HDF5 REQUIRED COMPONENTS C)
        endif()
        target_link_libraries(test_particle_tracking_api PRIVATE ${HDF5_C_LIBRARIES})
        target_include_directories(test_particle_tracking_api PRIVATE ${HDF5_INCLUDE_DIRS})
    endif()
    openswmm_stage_test_runtime_deps(test_particle_tracking_api)
    add_test(NAME test_particle_tracking_api COMMAND test_particle_tracking_api)
    set_tests_properties(test_particle_tracking_api PROPERTIES LABELS "unit;output;ptrack;2d")
endif()

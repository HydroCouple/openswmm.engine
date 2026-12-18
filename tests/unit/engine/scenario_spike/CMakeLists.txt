# Scenario provenance, phase 0 spike (plans/SCENARIO_PROVENANCE_HANDOFF_2026-12-17.md).
# Test-only: a static library with the natural-key registry, canonical hash, commit and compare
# prototypes, a GoogleTest suite and a driver for the corpus round trip and the measurements.
# Nothing in the engine links it.
add_library(openswmm_scenario_spike STATIC ScenarioSpike.cpp)
target_include_directories(openswmm_scenario_spike
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${PROJECT_SOURCE_DIR}/include
        ${PROJECT_SOURCE_DIR}/src/engine
)
# SQLite comes through openswmm_geopackage; the SHA-256 is the engine's own.
target_link_libraries(openswmm_scenario_spike
    PUBLIC
        openswmm_geopackage
        $<IF:$<BOOL:${MSVC}>,openswmm_engine_internal,openswmm_engine>
)
set_target_properties(openswmm_scenario_spike PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)

add_gtest_unit(test_engine_scenario_spike test_scenario_spike.cpp)
target_link_libraries(test_engine_scenario_spike PRIVATE openswmm_scenario_spike)
# add_gtest_unit runs a test in ./data; this folder has none.
set_tests_properties(test_engine_scenario_spike PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

add_executable(scenario_spike_tool scenario_spike_tool.cpp)
target_link_libraries(scenario_spike_tool PRIVATE openswmm_scenario_spike)
set_target_properties(scenario_spike_tool PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY}
    INSTALL_RPATH "${LIB_ROOT}"
)
openswmm_stage_test_runtime_deps(scenario_spike_tool)

#
# tests/legacy/engine/CMakeLists.txt
#
# Google Test unit tests for the openswmm_legacy_engine (legacy SWMM solver API).
# Converted from Boost.Test to Google Test 2026-03-25.
# Moved from tests/solver/ to tests/legacy/engine/ 2026-03-25.
#

cmake_minimum_required(VERSION 3.21)

find_package(GTest CONFIG REQUIRED)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(APPLE)
    set(LIB_ROOT "@loader_path;@rpath;@executable_path;@loader_path/../lib;@rpath/../lib;@executable_path/../lib;@executable_path/$CMAKE_BUILD_TYPE")
elseif(UNIX)
    set(LIB_ROOT "$ORIGIN;$ORIGIN/../lib;$ORIGIN/$CMAKE_BUILD_TYPE")
endif()

# Helper function to create a solver test executable
function(add_solver_test TEST_NAME SOURCE_FILE)
    add_executable(${TEST_NAME} ${SOURCE_FILE})

    target_include_directories(${TEST_NAME}
        PRIVATE
            ${PROJECT_SOURCE_DIR}/tests
            ${PROJECT_SOURCE_DIR}/include/openswmm/legacy/engine
            ${PROJECT_SOURCE_DIR}/include/openswmm/legacy/output
    )

    target_link_libraries(${TEST_NAME}
        PRIVATE
            GTest::gtest
            GTest::gtest_main
            openswmm_legacy_engine
            openswmm_legacy_output
    )

    if(MSVC)
        target_compile_options(${TEST_NAME} PRIVATE /EHsc)
    endif()

    set_target_properties(${TEST_NAME}
        PROPERTIES
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
            RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY}
            INSTALL_RPATH "${LIB_ROOT}"
    )

    openswmm_stage_test_runtime_deps(${TEST_NAME})
endfunction()

add_solver_test(test_solver_api          test_solver_api.cpp)
# An empty link's pollutant concentration is 0, not NaN (qualrout.c flux block).
add_solver_test(test_solver_empty_link_quality test_solver_empty_link_quality.cpp)
add_solver_test(test_solver_errors       test_solver_errors.cpp)
add_solver_test(test_solver_hotstart     test_solver_hotstart.cpp)
add_solver_test(test_solver_shapes       test_solver_shapes.cpp)
add_solver_test(test_solver_expanded_api test_solver_expanded_api.cpp)
add_solver_test(test_gage_scalefactor     test_gage_scalefactor.cpp)
add_solver_test(test_solver_storage_shapes test_solver_storage_shapes.cpp)
add_solver_test(test_solver_transect_nc    test_solver_transect_nc.cpp)
add_solver_test(test_solver_backflow_quality test_solver_backflow_quality.cpp)
add_solver_test(test_solver_xsect_lookup_out_of_range test_solver_xsect_lookup_out_of_range.cpp)
add_solver_test(test_solver_transect_x1_layouts test_solver_transect_x1_layouts.cpp)
add_solver_test(test_solver_xsect_error_names_link test_solver_xsect_error_names_link.cpp)
# Control rule premises and actions on sentinel decks (#278).
add_solver_test(test_solver_controls test_solver_controls.cpp)
# MINIMUM_STEP rounded up to a whole millisecond (#283).
add_solver_test(test_solver_minimum_step test_solver_minimum_step.cpp)
# Culvert inlet control against HDS-5 hand values (#281).
add_solver_test(test_solver_culvert_inlet test_solver_culvert_inlet.cpp)
add_solver_test(test_solver_grate_splash_over test_solver_grate_splash_over.cpp)
# Storage-unit Green-Ampt seepage in SI and US units (#280).
add_solver_test(test_solver_storage_seepage test_solver_storage_seepage.cpp)
add_solver_test(test_solver_size_code_overrides test_solver_size_code_overrides.cpp)
add_solver_test(test_solver_slot_area_monotonic test_solver_slot_area_monotonic.cpp)
add_solver_test(test_solver_slot_rapid_fill test_solver_slot_rapid_fill.cpp)
add_solver_test(test_solver_inlet_backflow_ratio test_solver_inlet_backflow_ratio.cpp)
add_solver_test(test_solver_inlet_submergence test_solver_inlet_submergence.cpp)
add_solver_test(test_solver_custom_ellipse test_solver_custom_ellipse.cpp)
add_solver_test(test_solver_transect_right_wall test_solver_transect_right_wall.cpp)
add_solver_test(test_solver_transect_si_width_factor test_solver_transect_si_width_factor.cpp)
add_solver_test(test_solver_arch_size_codes test_solver_arch_size_codes.cpp)
add_solver_test(test_solver_force_main_full_flow test_solver_force_main_full_flow.cpp)
add_solver_test(test_solver_storage_crown_warning test_solver_storage_crown_warning.cpp)
add_solver_test(test_solver_exfil_chamber test_solver_exfil_chamber.cpp)
add_solver_test(test_solver_temp_interpolation test_solver_temp_interpolation.cpp)
add_solver_test(test_solver_cn_interevent test_solver_cn_interevent.cpp)
add_solver_test(test_solver_link_load_reversal test_solver_link_load_reversal.cpp)
add_solver_test(test_solver_rain_interface_layout test_solver_rain_interface_layout.cpp)
add_solver_test(test_solver_pollut_inflow_concen test_solver_pollut_inflow_concen.cpp)
add_solver_test(test_solver_report_wide_numbers test_solver_report_wide_numbers.cpp)
add_solver_test(test_solver_report_stats_lists test_solver_report_stats_lists.cpp)
# A land use with a buildup function washes off (#330, USEPA #249).
add_solver_test(test_solver_washoff_buildup_guard test_solver_washoff_buildup_guard.cpp)
add_solver_test(test_solver_rdii_chunks test_solver_rdii_chunks.cpp)
add_solver_test(test_solver_outlet_bare_rating test_solver_outlet_bare_rating.cpp)

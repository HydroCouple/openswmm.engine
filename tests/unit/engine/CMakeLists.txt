#
# tests/unit/engine/CMakeLists.txt
#
# Google Test unit tests for the openswmm_engine library.
#
# Each test file compiles to its own executable registered with CTest.
# Tests are fast (< 1 second each) and do not require external data files.
#
# Adding a new test file:
#   1. Create tests/unit/engine/test_<component>.cpp
#   2. Add it to the list below
#   3. Run cmake --build and ctest
#
# Moved from tests/unit/ 2026-03-25.
# See: docs/MASTER_IMPLEMENTATION_PLAN.md Phase 9
#

cmake_minimum_required(VERSION 3.21)

find_package(GTest CONFIG REQUIRED)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Platform-specific RPATH so the test executable can find shared libraries
# at runtime (mirrors the legacy test configuration).
if(APPLE)
    set(LIB_ROOT "@loader_path;@rpath;@executable_path;@loader_path/../lib;@rpath/../lib;@executable_path/../lib;@executable_path/$CMAKE_BUILD_TYPE")
elseif(UNIX)
    set(LIB_ROOT "$ORIGIN;$ORIGIN/../lib;$ORIGIN/$CMAKE_BUILD_TYPE")
endif()

# Helper function to create a unit test executable
# One executable from one or more test sources. Sources that share a feature are
# listed together: each executable links the whole engine, so fewer executables
# means a shorter build.
function(add_gtest_unit TEST_NAME)
    add_executable(${TEST_NAME} ${ARGN})

    target_link_libraries(${TEST_NAME}
        PRIVATE
            GTest::gtest
            GTest::gtest_main
            GTest::gmock
            # On MSVC, link against the internal static library so tests can
            # call non-exported C++ symbols without per-test source tracking.
            $<IF:$<BOOL:${MSVC}>,openswmm_engine_internal,openswmm_engine>
            openswmm_legacy_engine
    )

    target_include_directories(${TEST_NAME}
        PRIVATE
            ${PROJECT_SOURCE_DIR}/include
            ${PROJECT_SOURCE_DIR}/src/engine
    )

    if(MSVC)
        # Large Google Test translation units exceed the default COFF section limit.
        target_compile_options(${TEST_NAME} PRIVATE /EHsc /bigobj)
        # Debug frames are large (one checkpoint test body alone takes about 800 KB), and
        # the default 1 MB stack overflows. 8 MB matches the Linux and macOS main thread.
        target_link_options(${TEST_NAME} PRIVATE /STACK:8388608)
    endif()

    set_target_properties(${TEST_NAME} PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY}
        INSTALL_RPATH "${LIB_ROOT}"
    )

    openswmm_stage_test_runtime_deps(${TEST_NAME})

    add_test(
        NAME    ${TEST_NAME}
        COMMAND $<TARGET_FILE:${TEST_NAME}>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data
    )
    # Pin the serial CPU 2D solver so unit assertions are deterministic and
    # bit-exact. With the GPU plugin now built+installed by default, runtime
    # `auto` would otherwise pick the Kokkos-OpenMP backend (results agree only
    # to ~1e-13, not bit-identical). The dedicated `test_engine_2d_omp_default`
    # test below exercises the omp default path explicitly.
    set_tests_properties(${TEST_NAME} PROPERTIES
        LABELS "unit"
        ENVIRONMENT "OPENSWMM_2D_BACKEND=cpu")
endfunction()

# ---- Unit test targets ----
add_gtest_unit(test_engine_abi test_engine_abi.cpp)
add_test(NAME test_engine_abi_features
    COMMAND ${CMAKE_COMMAND}
        "-DENGINE_ROOT=${PROJECT_SOURCE_DIR}"
        "-DEVIDENCE=${PROJECT_SOURCE_DIR}/tests/verification/extension_sdk_2026-10/feature-abi"
        -P "${PROJECT_SOURCE_DIR}/tests/cmake/test_engine_abi_features.cmake")
set_tests_properties(test_engine_abi_features PROPERTIES LABELS "unit;abi")
add_gtest_unit(test_engine_outfalls
    test_outfall_export_receipts.cpp
    test_outfall_stage_data.cpp
    test_outfall_nonconduit_depth.cpp
)
target_compile_definitions(test_engine_outfalls PRIVATE
    OUTFALL_DEPTH_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/outfall_nonconduit_depth_out")
add_gtest_unit(test_engine_component_metadata test_component_metadata.cpp)
# NODE_CONTINUITY SEMI_IMPLICIT changes the iteration path, not the converged answer.
add_gtest_unit(test_engine_semi_implicit_continuity test_semi_implicit_continuity.cpp)
target_compile_definitions(test_engine_semi_implicit_continuity PRIVATE
    SEMI_IMPLICIT_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/semi_implicit_continuity_out")
# NODE_CONTINUITY SEMI_IMPLICIT structure laws: fixed points and slopes; EXPLICIT stays legacy.
add_gtest_unit(test_engine_si_structure_laws test_si_structure_laws.cpp)
target_compile_definitions(test_engine_si_structure_laws PRIVATE
    SI_STRUCTURE_LAWS_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/si_structure_laws_out")
# Side-orifice crown-transition linear fade-out blend (USEPA SWMM #248): legacy + v6 parity.
add_gtest_unit(test_engine_side_orifice_crown_transition test_side_orifice_crown_transition.cpp)
target_compile_definitions(test_engine_side_orifice_crown_transition PRIVATE
    SIDE_ORIFICE_TEST_OUT_DIR="${CMAKE_CURRENT_BINARY_DIR}/side_orifice_crown_transition_out")
# NOTE: Files are created as stubs initially. Implement when the corresponding
#       engine component is written (see MASTER_IMPLEMENTATION_PLAN.md phases).

add_gtest_unit(test_engine_parser_core
    test_tokenizer.cpp
    test_name_index.cpp
    test_name_case_parity.cpp
    test_postparse_resolver.cpp
    test_warning_error_parity.cpp
    test_sentinel_parity.cpp
    test_section_order_parity.cpp
    test_section_registry.cpp
    test_ignore_flags.cpp
)
# Issue #96: keywords and section headers are read as legacy findmatch() reads them.
add_gtest_unit(test_engine_keyword_prefix test_keyword_prefix_parity.cpp)
target_compile_definitions(test_engine_keyword_prefix PRIVATE
    KEYWORD_PREFIX_DATA_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/keyword_prefix"
    KEYWORD_PREFIX_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/keyword_prefix_out")
add_gtest_unit(test_engine_inp_path_spaces   test_inp_path_spaces.cpp)
# Flow-units change (gui plan FLOW_UNITS_AND_OFFSET_MODE_CONVERSION_AUDIT_PLAN_2026-12-16,
# engine plan FLOW_UNITS_CHANGE_API_PLAN_2026-12-16): a change must restate every value.
add_gtest_unit(test_engine_units_change_convert test_units_change_convert.cpp)
target_compile_definitions(test_engine_units_change_convert PRIVATE
    UNITS_CHANGE_DATA_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/units_change"
    UNITS_CHANGE_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/units_change/out")
add_gtest_unit(test_engine_units_change_roundtrip test_units_change_roundtrip.cpp)
target_compile_definitions(test_engine_units_change_roundtrip PRIVATE
    UNITS_CHANGE_DATA_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/units_change"
    UNITS_CHANGE_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/units_change/out")
add_gtest_unit(test_engine_units_change_keep test_units_change_keep.cpp)
target_compile_definitions(test_engine_units_change_keep PRIVATE
    UNITS_CHANGE_DATA_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/units_change"
    UNITS_CHANGE_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/units_change/out")
if(OPENSWMM_WITH_GEOPACKAGE AND OPENSWMM_WITH_HDF5)
    target_compile_definitions(test_engine_units_change_keep PRIVATE UNITS_CHANGE_HAS_CONTAINERS=1)
endif()
add_gtest_unit(test_engine_units_change_physics test_units_change_physics.cpp)
target_compile_definitions(test_engine_units_change_physics PRIVATE
    UNITS_CHANGE_DATA_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/units_change"
    UNITS_CHANGE_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/units_change/out"
    UNITS_CHANGE_REGRESSION_DIR="${PROJECT_SOURCE_DIR}/tests/regression/data")
add_gtest_unit(test_engine_units_change_symmetry test_units_change_symmetry.cpp)
target_compile_definitions(test_engine_units_change_symmetry PRIVATE
    UNITS_CHANGE_DATA_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/units_change"
    UNITS_CHANGE_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/units_change/out"
    UNITS_CHANGE_INCLUDE_DIR="${PROJECT_SOURCE_DIR}/include/openswmm/engine")
add_gtest_unit(test_engine_units_change_table test_units_change_table.cpp)
target_compile_definitions(test_engine_units_change_table PRIVATE
    UNITS_CHANGE_DATA_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/units_change"
    UNITS_CHANGE_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/units_change/out"
    UNITS_CHANGE_SRC_DIR="${PROJECT_SOURCE_DIR}/src/engine")
if(OPENSWMM_BUILD_2D)
    add_gtest_unit(test_engine_units_change_2d test_units_change_2d.cpp)
    target_compile_definitions(test_engine_units_change_2d PRIVATE
        UNITS_CHANGE_DATA_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/units_change"
        UNITS_CHANGE_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/units_change/out")
endif()
add_gtest_unit(test_engine_binary_model_refused test_binary_model_refused.cpp)
add_gtest_unit(test_engine_curve_one_token_row test_curve_one_token_row.cpp)
add_gtest_unit(test_engine_link_validate_checks test_link_validate_checks.cpp)
add_gtest_unit(test_engine_climate_file_missing test_climate_file_missing.cpp)
add_gtest_unit(test_engine_routing_loop test_routing_loop.cpp)
add_gtest_unit(test_engine_input_error_order test_input_error_order.cpp)
# Benchmarks #10: a word where legacy reads a number gets legacy's error.
add_gtest_unit(test_engine_input_number_fields test_input_number_fields.cpp)
add_gtest_unit(test_engine_options
    test_options_parser.cpp
    test_report_options_api.cpp
    test_transport_options_api.cpp
    test_options_malformed_values.cpp
    test_options_api_units.cpp
)
add_gtest_unit(test_engine_gages
    test_timeseries_file_roundtrip.cpp
    test_timeseries_time_modes.cpp
    test_gage_scalefactor.cpp
    test_gage_attributes.cpp
    test_gage_file_roundtrip.cpp
    test_gage_rain_series.cpp
    test_multicolumn_series_file.cpp
    test_gage_format_preservation.cpp
)
add_gtest_unit(test_engine_pathresolver      test_pathresolver.cpp)
add_gtest_unit(test_engine_inp_writer_relative_paths test_inp_writer_relative_paths.cpp)
add_gtest_unit(test_engine_inp_writer_saveas_paths test_inp_writer_saveas_paths.cpp)
add_gtest_unit(test_engine_inp_writer_roundtrip test_inp_writer_roundtrip.cpp)
# Storage footprints in [POLYGONS] (EPA SWMM 5.2.4 GUI layout), read, written, edited, and carried
# by the GeoPackage and HDF5 containers when both are built.
add_gtest_unit(test_engine_storage_polygons test_storage_polygons.cpp)
if(OPENSWMM_WITH_GEOPACKAGE AND OPENSWMM_WITH_HDF5)
    target_compile_definitions(test_engine_storage_polygons PRIVATE OPENSWMM_TEST_CONTAINERS=1)
    # SQLite (through openswmm_geopackage) counts the rows of the footprint layer.
    target_link_libraries(test_engine_storage_polygons PRIVATE openswmm_geopackage)
endif()
add_gtest_unit(test_engine_ui_file_io_roundtrip test_ui_file_io_roundtrip.cpp)
add_gtest_unit(test_engine_inp_writer_atomic test_inp_writer_atomic.cpp)
add_gtest_unit(test_engine_filled_circular_offset_api test_filled_circular_offset_api.cpp)
add_gtest_unit(test_engine_plugin_lifecycle      test_plugin_lifecycle.cpp)
add_gtest_unit(test_engine_plugin_filter_invariant test_plugin_filter_invariant.cpp)
# PR H3 — Froude band-trust diagnostic (fr_trust / surcharge_frac).
add_gtest_unit(test_engine_rom_diag_trust    test_rom_diag_trust.cpp)
add_gtest_unit(test_engine_spectral_rom1d    test_spectral_rom1d.cpp)
# PR H10 — threshold-crossing probability + gap-statistic bimodality flag.
add_gtest_unit(test_engine_rom_threshold     test_rom_threshold.cpp)
add_gtest_unit(test_engine_rom_flow_response test_rom_flow_response.cpp)
add_gtest_unit(test_engine_rom_flow_split test_rom_flow_split.cpp)
add_gtest_unit(test_engine_rom_additive_channel test_rom_additive_channel.cpp)
add_gtest_unit(test_engine_rom_manning_plane test_rom_manning_plane.cpp)
add_gtest_unit(test_engine_rom_outfall_store test_rom_outfall_store.cpp)
add_gtest_unit(test_engine_rom_outlet_chord test_rom_outlet_chord.cpp)
add_gtest_unit(test_engine_ph_operator test_ph_operator.cpp)
# PR H5 — surcharged-regime sensitivity attenuation (alpha ramp).
# PR H11 — per-member phase coordinate (travel-time accumulation + history ring).
add_gtest_unit(test_engine_rom_directional_operator test_rom_directional_operator.cpp)
# Slice RC.5 — GeoPackage explicit-builtin registration + is_builtin flag.
add_gtest_unit(test_engine_pluginfactory_builtins test_pluginfactory_builtins.cpp)
if(NOT EMSCRIPTEN)
    foreach(_abi RANGE 0 2)
        add_library(test_io_abi_${_abi} SHARED fake_io_abi_plugin.cpp)
        target_include_directories(test_io_abi_${_abi} PRIVATE "${PROJECT_SOURCE_DIR}/include"
            "${PROJECT_BINARY_DIR}/src/engine")
        target_compile_definitions(test_io_abi_${_abi} PRIVATE TEST_PLUGIN_ABI=${_abi})
        set_target_properties(test_io_abi_${_abi} PROPERTIES
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/io-abi-fakes"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/io-abi-fakes")
        add_dependencies(test_engine_pluginfactory_builtins test_io_abi_${_abi})
        target_compile_definitions(test_engine_pluginfactory_builtins PRIVATE
            TEST_IO_ABI_${_abi}="$<TARGET_FILE:test_io_abi_${_abi}>")
    endforeach()
endif()

# Slice QA-01.4 — per-node summary stats read from a SWMM_Output handle.
add_gtest_unit(test_engine_output_node_stats     test_output_node_stats.cpp)
add_gtest_unit(test_engine_output_system_vars    test_output_system_vars.cpp)
# Live (footer-less) .out reading — swmm_output_open_live / _refresh.
add_gtest_unit(test_engine_output_reader_live    test_output_reader_live.cpp)
add_gtest_unit(test_engine_model_write_with_plugin test_model_write_with_plugin.cpp)
add_gtest_unit(test_engine_files_section          test_files_section.cpp)
add_gtest_unit(test_engine_iface_routing          test_iface_routing.cpp)
add_gtest_unit(test_engine_files_iface_gaps       test_files_iface_gaps.cpp)
add_gtest_unit(test_engine_capi_file_paths        test_capi_file_paths.cpp)
add_gtest_unit(test_engine_events_section         test_events_section.cpp)
# Legacy parity for the .rpt analysis-timing block: the wall clock starts at
# open() (before parsing) as in report_writeLogo(), and elapsed time rolls
# whole days into a "d." prefix as in report_writeSysTime().
add_gtest_unit(test_engine_report
    test_report_timing.cpp
    test_mc_report_parity.cpp
    test_report_link_steps.cpp
    test_report_section.cpp
    test_report_tables.cpp
    test_report_stats_lists.cpp
)
# OpenSWMM 6.0 takes openswmm-legacy's dynamic-wave variable steps; the [INFLOWS] Mfactor column
# converts a MASS rate only (legacy inflow_readExtInflow).
add_gtest_unit(test_engine_dw_variable_step_parity test_dw_variable_step_parity.cpp)
add_gtest_unit(test_engine_slot_variable_step_surcharged test_slot_variable_step_surcharged.cpp)
target_compile_definitions(test_engine_slot_variable_step_surcharged PRIVATE
    SLOT_VARSTEP_TEST_OUT_DIR="${CMAKE_CURRENT_BINARY_DIR}/slot_variable_step_surcharged_out"
    SLOT_VARSTEP_TEST_DATA_DIR="${PROJECT_SOURCE_DIR}/tests"
    $<$<BOOL:${OPENSWMM_BUILD_2D}>:SLOT_VARSTEP_HAS_2D=1>)
add_gtest_unit(test_engine_ard
    test_ard_transport.cpp
    test_ard_dispersion.cpp
    test_reaction_ard_binding.cpp
    test_ard_transport_bcs.cpp
    test_ard_e5b.cpp
    test_ard_node_store.cpp
    test_heat_ard_binding.cpp
)
add_gtest_unit(test_engine_quality
    test_initial_quality.cpp
    test_outfall_backflow_quality.cpp
    test_negative_sources.cpp
    test_quality_closeout_bindings.cpp
    test_treatment.cpp
    test_quality_roundtrip.cpp
)
add_gtest_unit(test_engine_process_components     test_process_components.cpp)
add_gtest_unit(test_engine_reactions
    test_reactions_config.cpp
    test_reactions_api.cpp
    test_reaction_expressions.cpp
    test_reaction_integrators.cpp
    test_reaction_legacy_binding.cpp
)
# BW-MSX (2026-09-19): reactions-component species build up / wash off by the
# pollutant relations (OVERLAND plan §8.9).
add_gtest_unit(test_engine_msx_buildup_washoff    test_msx_buildup_washoff.cpp)
add_gtest_unit(test_engine_lard
    test_lard_wiring.cpp
    test_lard_heat.cpp
    test_lard_transport.cpp
    test_lard_age.cpp
    test_lard_dt_reference.cpp
    test_lard_rwpt.cpp
    test_transport_dt_reference.cpp
)
add_gtest_unit(test_engine_kinwave_storage        test_kinwave_storage_outlets.cpp)
add_gtest_unit(test_engine_water_age
    test_water_age_api.cpp
    test_water_age.cpp
    test_water_age_watershed.cpp
    test_water_age_lid.cpp
)
add_gtest_unit(test_engine_capi_gap_closures     test_capi_gap_closures.cpp)
add_gtest_unit(test_engine_heat_watershed         test_heat_watershed.cpp)
add_gtest_unit(test_engine_heat_integrator        test_heat_integrator.cpp)
add_gtest_unit(test_engine_heat_lid               test_heat_lid.cpp)
add_gtest_unit(test_engine_transport_snow       test_transport_snow.cpp)
add_gtest_unit(test_engine_heat_transport         test_heat_transport.cpp)
add_gtest_unit(test_engine_heat_surface_exchange  test_heat_surface_exchange.cpp)
add_gtest_unit(test_engine_heat_radiative_exchange test_heat_radiative_exchange.cpp)
# Step 3 — the [HEAT_SOURCES] C API (the one heat section H6a left without one).
add_gtest_unit(test_engine_heat_sources_api       test_heat_sources_api.cpp)
add_gtest_unit(test_engine_heat_solar_radiation   test_heat_solar_radiation.cpp)
# H6b — the coupled bed / hyporheic stepper (pure-function gates).
add_gtest_unit(test_engine_bed_exchange           test_bed_exchange.cpp)
# 2026-09-01 closeout — five bindings, one gate each.
# PE1/PE2/PE4 — per-element heat attributes and per-element climate forcing.
add_gtest_unit(test_engine_heat_per_element       test_heat_per_element.cpp)
add_gtest_unit(test_engine_output_quality         test_output_quality.cpp)
# In-place rename for snow packs / aquifers / inlets / streets / LID controls.
# Without these APIs the GUI registries flushed a renamed object as a NEW one,
# duplicating it in the engine and orphaning the original.
add_gtest_unit(test_engine_object_edit
    test_object_rename.cpp
    test_table_rename_api.cpp
    test_object_deletion.cpp
    test_object_deletion_ext.cpp
    test_object_deletion_many.cpp
    test_table_delete_curve_users.cpp
    test_transect_delete_section_users.cpp
    test_type_conversion.cpp
)
# CRS lives in two stores (spatial frame + [OPTIONS]); every C-API write path
# must fill both and the .inp writer must emit whichever is set.
add_gtest_unit(test_engine_crs_api_roundtrip      test_crs_api_roundtrip.cpp)
add_gtest_unit(test_engine_climate
    test_climate_api.cpp
    test_climate_humidity.cpp
    test_climate.cpp
)
# [TEMPERATURE] HUMIDITY: CONSTANT/MONTHLY/TIMESERIES, DEWPOINT -> RH, writer
# round-trip. The heat model's met input the GUI Climatology dialog edits.
# Issue #7: a model under a non-ASCII path (…/模拟情景8/模拟情景[8].inp) must
# open, run and write its .rpt/.out. Windows' narrow file APIs decode in the
# ANSI code page, so every engine open goes through core/FileIO.hpp.
add_gtest_unit(test_engine_utf8_paths        test_utf8_paths.cpp)
# Checkpoint and trace files are created through io::fopen_write, which never leaves
# them world-writable (CodeQL cpp/world-writable-file-creation) and keeps the "w"/"wbx"
# semantics the writers rely on.
add_gtest_unit(test_engine_file_create_mode  test_file_create_mode.cpp)
add_gtest_unit(test_engine_hotstart          test_hotstart.cpp)
add_gtest_unit(test_engine_hotstart_save_failures test_hotstart_save_failures.cpp)
add_gtest_unit(test_engine_restart_records test_restart_records.cpp)
add_gtest_unit(test_engine_simd_math         test_simd_math.cpp)
add_gtest_unit(test_engine_mathexpr          test_mathexpr.cpp)
add_gtest_unit(test_engine_user_flags
    test_user_flags.cpp
    test_user_flags_capi.cpp
    test_tags.cpp
)
# User-flags C API surface for the GUI (Phase 0 of
# openswmm.gui/docs/USER_FLAGS_UI_PLAN_2026-06-03.md).
add_gtest_unit(test_engine_xsection          test_xsection.cpp)
target_compile_definitions(test_engine_xsection PRIVATE
    "BENCHMARK_DATA_DIR=\"${PROJECT_SOURCE_DIR}/tests/benchmarks\""
)
# STREET cross-section end-to-end (parse → street transect → routing).
add_gtest_unit(test_engine_xsect
    test_street_xsect.cpp
    test_street_xsect_api.cpp
    test_xsect_api.cpp
)
# ctx.transect_tables must keep cached element pointers valid as it grows —
# XSectBatch and Link cache raw double* into its elements at initialize() and
# swmm_link_set_xsect can append afterwards. Guards the deque choice.
add_gtest_unit(test_engine_transect_table_stability test_transect_table_stability.cpp)
# Edits to SHAPE curves, streets and transects rebuild the sections that use them (#319).
add_gtest_unit(test_engine_section_rebuild_on_edit test_section_rebuild_on_edit.cpp)
# Transects renamed, removed or added in an opened model keep their conduits' references (#350).
add_gtest_unit(test_engine_transect_edit_refs test_transect_edit_refs.cpp)
# A street renamed in an opened model keeps its conduits in the report's street summaries (#355).
add_gtest_unit(test_engine_street_rename_report test_street_rename_report.cpp)
# An edit in an opened model that changes a conduit's drop or length refreshes its slope (#354).
add_gtest_unit(test_engine_slope_on_edit test_slope_on_edit.cpp)
add_gtest_unit(test_engine_2d_options_always_built test_2d_options_always_built.cpp)
# STREET cross-section programmatic builder API (set/get xsect + get_params).
# Standalone cross-section geometry API + SWMM_XSectShape enum parity guard.
# Table lookups with an out-of-range or NaN ratio survive (code review CRASH-07, #174).
add_gtest_unit(test_engine_xsect_lookup_out_of_range test_xsect_lookup_out_of_range.cpp)
# Invalid cross-section geometry is reported against its conduit (code review IO-13, #175).
add_gtest_unit(test_engine_xsect_error_names_link test_xsect_error_names_link.cpp)
# Ellipse/arch size code in Geom3 vs. a zero Geom2, fractional codes (code review IO-12, #172).
add_gtest_unit(test_engine_xsect_size_code_overrides test_xsect_size_code_overrides.cpp)
# Custom elliptical pipes take the area of their own axes (code review CON-17, #170).
add_gtest_unit(test_engine_xsect_custom_ellipse test_xsect_custom_ellipse.cpp)
# Standard ARCH size code 31 full hydraulic radius (code review NUM-20, #167).
add_gtest_unit(test_engine_xsect_arch_size_codes test_xsect_arch_size_codes.cpp)
# FORCE_MAIN full flow under Manning (code review NUM-07, #166).
add_gtest_unit(test_engine_xsect_force_main_full_flow test_xsect_force_main_full_flow.cpp)
# Portable cross-section kernels (plan §5.1): the public accessors route through
# the moved bodies, and an evaluator over INDEPENDENT copies of the geometry
# tables reproduces the host one at ULP zero — the device-rebinding claim,
# checked on the host across the full shape catalog and depth range.
add_gtest_unit(test_engine_xsect_kernels_parity test_xsect_kernels_parity.cpp)
# Same reason as test_engine_xsect_parity below: XSectLookup.hpp switches its
# normalization and interpolation arithmetic on SWMM_XSECT_FAST_LOOKUP, so a
# test TU built without the engine's setting would compare the header compiled
# in one numerical mode against the library compiled in the other.
if(OPENSWMM_FAST_XSECT_LOOKUP)
    target_compile_definitions(test_engine_xsect_kernels_parity
                               PRIVATE SWMM_XSECT_FAST_LOOKUP)
endif()
# Exact circular-arc/line boundary primitives (Green's theorem area/moment,
# height queries, evalExact, and the polyline/bulge construction). Build-time
# geometry compiler input for POLYGON sections — no FvGeometry/XsectEval
# dependency, so it is a standalone target.
add_gtest_unit(test_engine_xsect_boundary    test_xsect_boundary.cpp)
# Piecewise-Chebyshev compression of an exact boundary: the numerical routines,
# the coordinate map, and the two trap-setters guarding the critical-height
# split and the sqrt-end stretch.
add_gtest_unit(test_engine_cheb_section      test_cheb_section.cpp)
# Batched evaluation of compiled sections (Phase 5B). Speed-only change, so
# the whole safety argument is that it returns the SAME BITS as the scalar
# accessors — asserted exactly, not to a tolerance, at dry / below-crown /
# at-crown / above-crown depths across the shape catalog.
add_gtest_unit(test_engine_cheb_section_batch test_cheb_section_batch.cpp)
# Built-in shapes reconstructed as an exact boundary by LegacyShapeBoundary:
# CIRCULAR/FORCE_MAIN as a true circle (what XSECT_GEOMETRY EXACT compiles),
# and the 10 classic tabulated shapes from their own width table (which EXACT
# leaves on their LEGACY tables: the rebuilt polyline is 2-8 % smaller than
# the catalog shape). See the file header for the real bug this suite exists
# to catch (a silently-declining boundary construction is indistinguishable
# from LEGACY at full depth, invisible without a partial-depth check or a
# full-network run).
add_gtest_unit(test_engine_legacy_shape_boundary test_legacy_shape_boundary.cpp)
# promptperf.md Phase C: PostParseResolver's POLYGON compiled-section dedup
# key must cover every parameter chebsec::compile() actually takes, not just
# (curve, scale) — see the file header for the is_open gap this pins.
add_gtest_unit(test_engine_xsect_polygon_dedup test_xsect_polygon_dedup.cpp)
# Phase 7: run-time cross-section change through swmm_link_set_polygon --
# the CONSERVE_DEPTH/CONSERVE_VOLUME reconciliation, the FV-only refusal
# (Gap D), boundary rejects, and the get_polygon round-trip.
add_gtest_unit(test_engine_link_polygon_runtime test_link_polygon_runtime.cpp)
target_compile_definitions(test_engine_link_polygon_runtime PRIVATE
    OPENSWMM_FV_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")
# A POLYGON section and its XPOLYGON curve (scale, open flag, bulges) survive
# swmm_model_write and the saved file reopens to the same boundaries and the
# same binary results. Writes under tests/output/polygon_roundtrip.
add_gtest_unit(test_engine_polygon_roundtrip test_polygon_roundtrip.cpp)
target_compile_definitions(test_engine_polygon_roundtrip PRIVATE
    OPENSWMM_FV_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")
# The curve API carries an XPOLYGON boundary's bulges (add/get/set vertices) and
# the point calls keep the bulge column parallel.
add_gtest_unit(test_engine_xpolygon_curve_api test_xpolygon_curve_api.cpp)
# POLYGON sections through the link API: swmm_link_set_xsect with an XPOLYGON
# curve on an opened model routes as the authored deck, the section boundary
# calls carry bulges and the open flag, and a boundary installed without a
# curve saves as <link>_XSECT and reopens. Writes under tests/output/polygon_link_api.
add_gtest_unit(test_engine_polygon_link_api test_polygon_link_api.cpp)
target_compile_definitions(test_engine_polygon_link_api PRIVATE
    OPENSWMM_FV_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")
# CUSTOM sections through the link API: get/set carry the shape curve's table
# index in geom2, a set on an opened model routes as the authored deck, and a
# link handle of a tabulated shape answers at every depth before initialize.
# Writes under tests/output/custom_xsect_api.
add_gtest_unit(test_engine_custom_xsect_api test_custom_xsect_api.cpp)
target_compile_definitions(test_engine_custom_xsect_api PRIVATE
    OPENSWMM_FV_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")

# An open POLYGON channel is classified by its compiled boundary everywhere the
# solver keys on open vs closed: Courant lengthening, the free surface the heat
# and solute modules see, the section API. Writes under tests/output/polygon_open_channel.
add_gtest_unit(test_engine_polygon_open_channel test_polygon_open_channel.cpp)
target_compile_definitions(test_engine_polygon_open_channel PRIVATE
    OPENSWMM_FV_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")

# Repeated run-time section changes reuse their slot in ctx.cheb_sections instead of
# appending a section per call: an unshared section is overwritten in place
# before the run, a change during an FV run takes a free slot and releases the old
# one after the reconciliation, and leaving POLYGON frees the slot. Writes under
# tests/output/polygon_section_growth.
add_gtest_unit(test_engine_polygon_section_growth test_polygon_section_growth.cpp)
target_compile_definitions(test_engine_polygon_section_growth PRIVATE
    OPENSWMM_FV_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")

# The resolver compiles distinct sections on up to THREADS threads; the same deck opened with
# THREADS 1, 4 and 0 must give the same sections. Writes under tests/output/section_compile_threads.
add_gtest_unit(test_engine_section_compile_threads test_section_compile_threads.cpp)
target_compile_definitions(test_engine_section_compile_threads PRIVATE
    OPENSWMM_FV_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")

# An XPOLYGON data row is one vertex, X Y or X Y Bulge; any other count is an error
# naming the curve and the row. Writes under tests/output/xpolygon_row_rule.
add_gtest_unit(test_engine_xpolygon_row_rule test_xpolygon_row_rule.cpp)
target_compile_definitions(test_engine_xpolygon_row_rule PRIVATE
    OPENSWMM_FV_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")

# A POLYGON section that cannot be built is an error naming the link, the curve and
# the reason; an unknown XSECT_GEOMETRY value is an error; the EXACT fallback has a
# warning of its own. Writes under tests/output/polygon_diagnostics.
add_gtest_unit(test_engine_polygon_diagnostics test_polygon_diagnostics.cpp)
target_compile_definitions(test_engine_polygon_diagnostics PRIVATE
    OPENSWMM_FV_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")

# The hydraulic checkpoint fingerprint covers a link's compiled section boundary, so a
# checkpoint restores only into the same geometry. Writes under
# tests/output/polygon_checkpoint.
add_gtest_unit(test_engine_polygon_checkpoint test_polygon_checkpoint.cpp)
target_compile_definitions(test_engine_polygon_checkpoint PRIVATE
    OPENSWMM_FV_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")

# Property test: random polygons, arc sections and open channels that fromArcSpec accepts
# compile (refused only for capacity), their area, width and perimeter match the exact
# boundary integrals at generic depths, and y(A) returns a depth that carries A.
add_gtest_unit(test_engine_cheb_section_property test_cheb_section_property.cpp)

# XSECT_GEOMETRY EXACT against LEGACY on a circular network: the option engages,
# results stay close, continuity holds, EXACT is deterministic. Writes under
# tests/output/exact_geometry_run.
add_gtest_unit(test_engine_exact_geometry_run test_exact_geometry_run.cpp)
target_compile_definitions(test_engine_exact_geometry_run PRIVATE
    OPENSWMM_FV_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")
# The saved-option case also reopens the model from a GeoPackage and an HDF5 container.
if(OPENSWMM_WITH_GEOPACKAGE AND OPENSWMM_WITH_HDF5)
    target_compile_definitions(test_engine_exact_geometry_run PRIVATE EXACT_RUN_HAS_CONTAINERS=1)
endif()

# The compiled inverse y(A) where an arc is tangent to the horizontal beside an open width
# (rounded corners, a raised floor, a sagging roof) returns the depth that carries A.
add_gtest_unit(test_engine_cheb_inverse_root_order test_cheb_inverse_root_order.cpp)

# Simple arc sections whose area never falls compile: the monotone guard checks values.
add_gtest_unit(test_engine_cheb_monotone_check test_cheb_monotone_check.cpp)

# fromArcSpec tests arcs, not chords, for crossings; smooth joints stay accepted.
add_gtest_unit(test_engine_xsect_arc_crossing test_xsect_arc_crossing.cpp)

# XSECT_GEOMETRY through the generic options key API (round trip, refusal
# after open). Writes its one-conduit model under tests/output/options_api.
add_gtest_unit(test_engine_xsect_geometry_option test_xsect_geometry_option.cpp)
target_compile_definitions(test_engine_xsect_geometry_option PRIVATE
    OPENSWMM_FV_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")
# GUI editor round-trip getters/setters (pollutant units, aquifer ET pattern,
# snowpack surfaces, inlet params/type, LID layers/type).
add_gtest_unit(test_engine_editor_roundtrip_api test_editor_roundtrip_api.cpp)
add_gtest_unit(test_engine_inlets
    test_virtual_junction.cpp
    test_virtual_junction_quality.cpp
)
# HEC-22 inlet capture kernel + end-to-end capture for both host kinds
# (plans/INLET_JUNCTION_IMPLEMENTATION_PLAN_2026-09-05.md).
add_gtest_unit(test_engine_inlet_capture test_inlet_capture.cpp)
# Inlet designs, inlet usage rows and [INLET_JUNCTIONS] IO / validation / edits
# (plans/INLET_JUNCTION_IMPLEMENTATION_PLAN_2026-09-05.md).
add_gtest_unit(test_engine_inlet_junction_io test_inlet_junction_io.cpp)
# IGNORE_ROUTING skips the routing-layout checks, as legacy does (benchmarks
# 3525-nodes: KINWAVE adverse conduits with routing ignored).
add_gtest_unit(test_engine_ignore_routing_layout test_ignore_routing_layout.cpp)
# Species/age loads carried by a lateral at a virtual junction, every routing
# x quality-solver pair (plans/VJ_LATERAL_INFLOW_PLAN_2026-09-04.md E4).
add_gtest_unit(test_engine_fv_node_head_consistency test_fv_node_head_consistency.cpp)
add_gtest_unit(test_engine_fv_closure
    test_fv_slot_volume.cpp
    test_fv_closure_shapes.cpp
    test_fv_solver_closure.cpp
    test_fv_unsteady_friction.cpp
    test_dw_unsteady_friction.cpp
    test_fv_tpa_closure.cpp
    test_dw_tpa.cpp
    test_tpa_continuity.cpp
)
add_gtest_unit(test_engine_fv_pressurized_implicit test_fv_pressurized_implicit.cpp)
add_gtest_unit(test_engine_fv_pressure_reference test_fv_pressure_reference.cpp)
add_gtest_unit(test_engine_fv_nonlinear_pressure_storage test_fv_nonlinear_pressure_storage.cpp)
add_gtest_unit(test_engine_fv_pressure_candidate_adapter test_fv_pressure_candidate_adapter.cpp)
add_gtest_unit(test_engine_fv_implicit_reach test_fv_implicit_reach.cpp)
# A run-time section change on a solver whose cells live on a device marcher pulls
# them before the reconciliation and binds the grown mesh to the device afterwards
# (a recording marcher plays the device).
add_gtest_unit(test_engine_fv_device_geometry_refresh test_fv_device_geometry_refresh.cpp)
add_gtest_unit(test_engine_native_gmres test_native_gmres.cpp)
add_gtest_unit(test_engine_fv_implicit_network test_fv_implicit_network.cpp)
add_gtest_unit(test_engine_fv_conduit_condensation test_fv_conduit_condensation.cpp)
add_gtest_unit(test_engine_fv_interface_tree test_fv_interface_tree.cpp)
add_gtest_unit(test_engine_fv_block_ilu test_fv_block_ilu.cpp)
add_gtest_unit(test_engine_fv_linear_workspace test_fv_linear_workspace.cpp)
add_gtest_unit(test_engine_fv_physical_storage test_fv_physical_storage.cpp)
add_gtest_unit(test_engine_fv_wet_slot test_fv_wet_slot.cpp)

add_gtest_unit(test_engine_frozen_ground    test_frozen_ground.cpp)
add_gtest_unit(test_engine_infiltration     test_infiltration.cpp)
target_compile_definitions(test_engine_infiltration PRIVATE
    "BENCHMARK_DATA_DIR=\"${PROJECT_SOURCE_DIR}/tests/benchmarks\""
)
# Issue #7: the Curve Number inter-event clock runs through ponded no-rain periods.
add_gtest_unit(test_engine_cn_interevent test_cn_interevent.cpp)
# Issue #20: the Link Pollutant Load Summary is the net load in the link's direction.
add_gtest_unit(test_engine_link_load_reversal test_link_load_reversal.cpp)
add_gtest_unit(test_engine_ode_solver       test_ode_solver.cpp)
target_compile_definitions(test_engine_ode_solver PRIVATE
    "BENCHMARK_DATA_DIR=\"${PROJECT_SOURCE_DIR}/tests/benchmarks\""
)
add_gtest_unit(test_engine_massbalance      test_massbalance.cpp)
add_gtest_unit(test_engine_report_continuity_cutoff test_report_continuity_cutoff.cpp)
# Runtime-effect coverage for the [OPTIONS] IGNORE_* process flags (closes the
# gap that left five of the six flags as parsed-but-dead no-ops).
add_gtest_unit(test_engine_runoff           test_runoff.cpp)
if(TARGET OpenMP::OpenMP_CXX)
    target_link_libraries(test_engine_runoff PRIVATE OpenMP::OpenMP_CXX)
    target_compile_definitions(test_engine_runoff PRIVATE SWMM_USE_OPENMP)
endif()
add_gtest_unit(test_engine_snow             test_snow.cpp)
if(TARGET OpenMP::OpenMP_CXX)
    target_link_libraries(test_engine_snow PRIVATE OpenMP::OpenMP_CXX)
    target_compile_definitions(test_engine_snow PRIVATE SWMM_USE_OPENMP)
endif()
# RUNOFF_ODE_SOLVER EXACT (Track 1C): the exact ponded-depth step against a tight reference,
# the drain-through branch, and the option through the input file and the C API.
add_gtest_unit(test_engine_runoff_ode_exact test_runoff_ode_exact.cpp)
# [2D_OPTIONS] LAZY_SOURCE_LANDING (Track 3D): REBUILD closes continuity and matches STEP.
add_gtest_unit(test_engine_2d_lazy_landing test_2d_lazy_landing.cpp)
# [2D_OPTIONS] INFIL_MEMORY (Track 3C): APPLIED keeps the kernel history consistent with the ledger.
add_gtest_unit(test_engine_2d_infil_memory test_2d_infil_memory.cpp)
add_gtest_unit(test_engine_subcatch_scale_factors test_subcatch_scale_factors.cpp)

# Issue #158 — CUMULATIVE rain-gage format. The intensity is the rise since the
# previous record over the RECORDING INTERVAL, applied for that whole interval;
# alpha.3 applied it for a single runoff step at each table entry, which spiked
# the hydrograph and booked interval/step less rain (3600/300 = the reported
# "factor of 12"). Guards both symptoms analytically and against legacy.
add_gtest_unit(test_engine_gage_cumulative  test_gage_cumulative.cpp)

# USER_CSV rain-file loading (documented in the manual, previously never read —
# such a gage contributed zero rainfall silently) plus the guard that the
# resolved-series API cannot drift from what updateAllGages applies.
# Parse-once multi-column series files (CSV/TSV/PCSWMM TSF) — wide rows,
# AM/PM datetimes, delimiter sniff, single-read cache. See
# plans/MULTICOLUMN_SERIES_SINGLE_READ_2026-08-17.md.
# B1 regression: set_station_id / set_filename must not corrupt a USER_CSV
# gage's file format or column binding; new file-column accessors.
add_gtest_unit(test_engine_lid              test_lid.cpp)
target_compile_definitions(test_engine_lid PRIVATE
    "BENCHMARK_DATA_DIR=\"${PROJECT_SOURCE_DIR}/tests/benchmarks\""
)
add_gtest_unit(test_engine_groundwater      test_groundwater.cpp)
add_gtest_unit(test_engine_groundwater_family
    test_groundwater_parallel.cpp
    test_groundwater_init.cpp
)
target_compile_definitions(test_engine_groundwater PRIVATE
    "BENCHMARK_DATA_DIR=\"${PROJECT_SOURCE_DIR}/tests/benchmarks\""
)
add_gtest_unit(test_engine_routing          test_routing.cpp)
add_gtest_unit(test_engine_checkpoint       test_engine_checkpoint.cpp)
# This executable bundles hundreds of complete checkpoint/continuation runs, up to an hour on a
# slow CI runner. Google Test sharding runs it as two tests that take alternate cases, each with
# its own budget, separate from CTest's shorter per-suite CI default. Each half writes to its own
# folder, so CTest may run both at once. The second half repeats add_gtest_unit's test settings.
add_test(
    NAME    test_engine_checkpoint_2
    COMMAND $<TARGET_FILE:test_engine_checkpoint>
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data
)
set_tests_properties(test_engine_checkpoint_2 PROPERTIES
    LABELS "unit"
    ENVIRONMENT "OPENSWMM_2D_BACKEND=cpu")
set_property(TEST test_engine_checkpoint APPEND PROPERTY ENVIRONMENT
    "GTEST_TOTAL_SHARDS=2" "GTEST_SHARD_INDEX=0")
set_property(TEST test_engine_checkpoint_2 APPEND PROPERTY ENVIRONMENT
    "GTEST_TOTAL_SHARDS=2" "GTEST_SHARD_INDEX=1")
set_tests_properties(test_engine_checkpoint test_engine_checkpoint_2 PROPERTIES TIMEOUT 5400)
if(MSVC)
    # An MSVC Debug build runs these two cases in about 40 and 50 minutes (5 and 8 minutes on
    # Linux), which puts the whole executable past two hours. The other platforms run them.
    set_property(TEST test_engine_checkpoint test_engine_checkpoint_2 APPEND PROPERTY ENVIRONMENT
        "GTEST_FILTER=-EngineCheckpoint.SpatialSourcesOwnGraphsDeliverWetWeatherAndContinueVariableEngineSteps:EngineCheckpoint.CombinedOutputContinuesPairedHistoriesAndVectorRichardsBackwater")
endif()
target_compile_definitions(test_engine_routing PRIVATE
    "BENCHMARK_DATA_DIR=\"${PROJECT_SOURCE_DIR}/tests/benchmarks\""
)
add_gtest_unit(test_engine_quality_routing  test_quality_routing.cpp)
add_executable(test_engine_passive_exchange_c test_passive_exchange_c.c)
target_link_libraries(test_engine_passive_exchange_c PRIVATE openswmm_engine)
set_target_properties(test_engine_passive_exchange_c PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF LINKER_LANGUAGE CXX RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY})
openswmm_stage_test_runtime_deps(test_engine_passive_exchange_c)
add_executable(test_engine_material_split_c test_material_split_c.c)
target_link_libraries(test_engine_material_split_c PRIVATE openswmm_engine)
set_target_properties(test_engine_material_split_c PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF LINKER_LANGUAGE CXX RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY})
openswmm_stage_test_runtime_deps(test_engine_material_split_c)
add_executable(test_engine_material_checkpoint_c test_material_checkpoint_c.c)
target_link_libraries(test_engine_material_checkpoint_c PRIVATE openswmm_engine)
set_target_properties(test_engine_material_checkpoint_c PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF LINKER_LANGUAGE CXX RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY})
openswmm_stage_test_runtime_deps(test_engine_material_checkpoint_c)
if(NOT OPENSWMM_BUILD_2D OR NOT OPENSWMM_WITH_HYDROCOUPLE)
    target_compile_definitions(test_engine_material_checkpoint_c PRIVATE MATERIAL_RECOVERY_OFF)
endif()
add_test(NAME test_engine_material_checkpoint_guards COMMAND test_engine_material_checkpoint_c --guards)
set_tests_properties(test_engine_material_checkpoint_guards PROPERTIES LABELS unit)
if(OPENSWMM_BUILD_2D)
    add_gtest_unit(test_engine_material_pair test_material_pair.cpp)
    if(OPENSWMM_2D_HDF5_OUTPUT)
        target_compile_definitions(test_engine_material_pair PRIVATE MATERIAL_OUTPUT_CHECKPOINT_TESTS)
    endif()
    add_library(material_test_transport OBJECT test_material_split_c.c)
    target_link_libraries(material_test_transport PRIVATE openswmm_engine)
    target_compile_definitions(material_test_transport PRIVATE MATERIAL_TRANSPORT_ONLY)
    set_target_properties(material_test_transport PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
    target_sources(test_engine_material_pair PRIVATE $<TARGET_OBJECTS:material_test_transport>)
    target_sources(test_engine_material_checkpoint_c PRIVATE $<TARGET_OBJECTS:material_test_transport>)
    if(OPENSWMM_WITH_HYDROCOUPLE)
        target_compile_definitions(test_engine_material_pair PRIVATE MATERIAL_PACKET_TESTS)
        target_link_libraries(test_engine_material_pair PRIVATE nlohmann_json::nlohmann_json)
        add_test(NAME test_engine_material_split_guards COMMAND test_engine_material_split_c --guards)
    else()
        target_compile_definitions(test_engine_material_split_c PRIVATE MATERIAL_SPLIT_OFF)
        add_test(NAME test_engine_material_split_guards COMMAND test_engine_material_split_c --off)
    endif()
    target_compile_definitions(test_engine_material_pair PRIVATE
        MATERIAL_PAIR_DATA="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/passive_exchange_c"
        MATERIAL_PAIR_EVIDENCE="${PROJECT_SOURCE_DIR}/tests/verification/component_material_pair_2026-11-07/native")
    add_test(NAME test_engine_public_passive_guards COMMAND test_engine_passive_exchange_c --guards)
else()
    target_compile_definitions(test_engine_material_split_c PRIVATE MATERIAL_SPLIT_OFF)
    add_test(NAME test_engine_material_split_guards COMMAND test_engine_material_split_c --off)
    add_test(NAME test_engine_public_passive_guards COMMAND test_engine_passive_exchange_c --off)
endif()
set_tests_properties(test_engine_public_passive_guards PROPERTIES LABELS unit)
add_gtest_unit(test_engine_passive_storage_exchange test_passive_storage_exchange.cpp)
if(OPENSWMM_BUILD_2D)
    add_gtest_unit(test_engine_peer_passive_storage_exchange test_peer_passive_storage_exchange.cpp)
    target_compile_definitions(test_engine_peer_passive_storage_exchange PRIVATE
        PEER_FUNDING_EVIDENCE="${PROJECT_SOURCE_DIR}/tests/verification/component_peer_funding_2026-11-07/native")
    if(OPENSWMM_WITH_HYDROCOUPLE)
        target_compile_definitions(test_engine_peer_passive_storage_exchange PRIVATE PEER_RECOVERY_PACKET_TESTS)
    endif()
    add_gtest_unit(test_engine_coupled_water_checkpoint test_coupled_water_checkpoint.cpp)
    add_gtest_unit(test_engine_changing_volume_storage_exchange test_changing_volume_storage_exchange.cpp)
    target_sources(test_engine_changing_volume_storage_exchange PRIVATE test_passive_storage_funding.cpp)
    target_compile_definitions(test_engine_changing_volume_storage_exchange PRIVATE
        CHANGING_VOLUME_TEST_OUTPUT="${PROJECT_SOURCE_DIR}/tests/verification/component_species_changing_volume_2026-11-06/native-fixtures")
    target_compile_definitions(test_engine_coupled_water_checkpoint PRIVATE
        COUPLED_WATER_TEST_OUTPUT="${PROJECT_SOURCE_DIR}/tests/verification/component_species_variable_volume_2026-11-06/native-fixtures")
    add_gtest_unit(test_engine_live_passive_storage_exchange test_live_passive_storage_exchange.cpp)
    target_compile_definitions(test_engine_live_passive_storage_exchange PRIVATE
        LIVE_EXCHANGE_TEST_OUTPUT="${PROJECT_SOURCE_DIR}/tests/verification/component_species_halves_2026-11-05/native-fixtures")
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        if(OPENSWMM_WITH_HYDROCOUPLE)
            set(_material_checkpoint_options "")
            if(NOT OPENSWMM_2D_HDF5_OUTPUT)
                list(APPEND _material_checkpoint_options --numeric-only)
            endif()
            add_test(NAME test_engine_material_checkpoint_c
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/verify_material_checkpoint_c.py
                    --caller $<TARGET_FILE:test_engine_material_checkpoint_c>
                    --output ${PROJECT_SOURCE_DIR}/tests/verification/component_pair_recovery_c_2026-11-08/ctest
                    ${_material_checkpoint_options})
            set_tests_properties(test_engine_material_checkpoint_c PROPERTIES LABELS unit TIMEOUT 600)
        endif()
        if(OPENSWMM_WITH_HYDROCOUPLE)
            add_test(NAME test_engine_material_split_packets
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/verify_material_split_c.py
                    --caller $<TARGET_FILE:test_engine_material_split_c>
                    --output ${PROJECT_SOURCE_DIR}/tests/verification/component_material_packet_2026-11-07/c-split)
            set_tests_properties(test_engine_material_split_packets PROPERTIES LABELS unit TIMEOUT 180)
        endif()
        add_test(NAME test_engine_public_passive_accounting
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/verify_public_passive.py
                --engine $<TARGET_FILE:test_engine_changing_volume_storage_exchange>
                --caller $<TARGET_FILE:test_engine_passive_exchange_c>
                --output ${PROJECT_SOURCE_DIR}/tests/verification/component_public_passive_2026-11-07/public-c)
        set_tests_properties(test_engine_public_passive_accounting PROPERTIES LABELS unit)
        add_test(NAME test_engine_native_basis_accounting
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/verify_native_bases.py
                --engine $<TARGET_FILE:test_engine_changing_volume_storage_exchange>
                --output ${PROJECT_SOURCE_DIR}/tests/verification/component_species_bases_2026-11-07/exact-bases)
        set_tests_properties(test_engine_native_basis_accounting PROPERTIES LABELS unit)
        add_test(NAME test_engine_exact_slice_accounting
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/verify_exact_slices.py
                --engine $<TARGET_FILE:test_engine_changing_volume_storage_exchange>
                --output ${PROJECT_SOURCE_DIR}/tests/verification/component_species_exact_slices_2026-11-07/exact-slices)
        set_tests_properties(test_engine_exact_slice_accounting PROPERTIES LABELS unit)
        add_test(NAME test_engine_water_aggregate_exact_accounting
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/verify_water_aggregates.py
                --engine $<TARGET_FILE:test_engine_changing_volume_storage_exchange>
                --output ${PROJECT_SOURCE_DIR}/tests/verification/component_species_water_aggregates_2026-11-06/exact-water)
        set_tests_properties(test_engine_water_aggregate_exact_accounting PROPERTIES LABELS unit)
        add_test(NAME test_engine_changing_volume_exact_accounting
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/verify_changing_volume.py
                --engine $<TARGET_FILE:test_engine_changing_volume_storage_exchange>
                --output ${PROJECT_SOURCE_DIR}/tests/verification/component_species_changing_volume_2026-11-06/exact-accounting)
        set_tests_properties(test_engine_changing_volume_exact_accounting PROPERTIES LABELS unit)
        add_test(NAME test_engine_coupled_water_exact_accounting
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/verify_coupled_water.py
                --engine $<TARGET_FILE:test_engine_coupled_water_checkpoint>
                --output ${PROJECT_SOURCE_DIR}/tests/verification/component_species_variable_volume_2026-11-06/exact-water)
        set_tests_properties(test_engine_coupled_water_exact_accounting PROPERTIES LABELS unit)
        add_test(NAME test_engine_passive_roundoff_exact_accounting
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/verify_passive_roundoff.py
                --owner $<TARGET_FILE:test_engine_passive_storage_exchange>
                --live $<TARGET_FILE:test_engine_live_passive_storage_exchange>
                --output ${PROJECT_SOURCE_DIR}/tests/verification/component_species_halves_2026-11-05/exact-audit)
        set_tests_properties(test_engine_passive_roundoff_exact_accounting PROPERTIES LABELS unit)
    endif()
endif()
add_gtest_unit(test_engine_fv_conservative_mixing test_fv_conservative_mixing.cpp)
add_gtest_unit(test_engine_fv_transport_allocations test_fv_transport_allocations.cpp)
add_gtest_unit(test_engine_fv_accepted_water test_fv_accepted_water.cpp)
add_gtest_unit(test_engine_fv_scalar_dry_inventory test_fv_scalar_dry_inventory.cpp)
add_gtest_unit(test_engine_fv_dry_restart test_fv_dry_restart.cpp)
target_compile_definitions(test_engine_fv_dry_restart PRIVATE
    OPENSWMM_FV_DRY_RESTART_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output/fv_dry_restart")
add_gtest_unit(test_engine_fv_conservative_quality test_fv_conservative_quality.cpp)
target_compile_definitions(test_engine_fv_conservative_quality PRIVATE
    OPENSWMM_FV_CONSERVATIVE_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output/fv_conservative_quality")
target_compile_definitions(test_engine_quality_routing PRIVATE
    "BENCHMARK_DATA_DIR=\"${PROJECT_SOURCE_DIR}/tests/benchmarks\""
)
add_gtest_unit(test_engine_exfiltration      test_exfiltration.cpp)
target_compile_definitions(test_engine_exfiltration PRIVATE
    "BENCHMARK_DATA_DIR=\"${PROJECT_SOURCE_DIR}/tests/benchmarks\""
)
# Issue #14: [TEMPERATURE] INTERPOLATION LEGACY|CONTINUOUS of a climate file's daily extremes.
add_gtest_unit(test_engine_temp_interpolation test_temp_interpolation.cpp)
add_gtest_unit(test_engine_pollut_inflow_concen test_pollut_inflow_concen.cpp)
add_gtest_unit(test_engine_report_wide_numbers test_report_wide_numbers.cpp)
# Presence guard: fails (does not skip) if any manufactured benchmark
# reference.csv is missing or truncated, so the data-driven benchmark tests'
# GTEST_SKIP()-on-missing fallback cannot silently drop coverage in CI.
add_gtest_unit(test_engine_benchmark_corpus  test_benchmark_corpus.cpp)
target_compile_definitions(test_engine_benchmark_corpus PRIVATE
    "BENCHMARK_DATA_DIR=\"${PROJECT_SOURCE_DIR}/tests/benchmarks\""
)
# [GWF] expression C API + validator (AQUIFER_GROUNDWATER_EXCHANGE_GUI_PLAN E1).
add_gtest_unit(test_engine_gwf_api          test_gwf_api.cpp)
add_gtest_unit(test_engine_rdii             test_rdii.cpp)
# Issue #220: the RDII chunk cursor follows legacy's DateTime arithmetic, which
# processes two rain chunks on every third tick once a run is 8192 days old.
add_gtest_unit(test_engine_rdii_cursor_parity test_rdii_cursor_parity.cpp)
add_gtest_unit(test_engine_rdii_chunks test_rdii_chunks.cpp)
add_gtest_unit(test_engine_table_mutation
    test_hydrograph_mutation_api.cpp
    test_pattern_mutation_api.cpp
    test_transect_mutation_api.cpp
    test_transect_inp_parser.cpp
    test_da4_engine_api.cpp
)
add_gtest_unit(test_engine_controls
    test_controls.cpp
    test_control_rule_validate_api.cpp
    test_control_rule_runtime_add.cpp
    test_controls_legacy_parity.cpp
)
# Culvert inlet control against HDS-5 hand values (#281).
add_gtest_unit(test_engine_culvert_inlet test_culvert_inlet.cpp)
# Every closed shape's section-factor cap is at or above its table's peak (#289).
add_gtest_unit(test_engine_xsect_smax_caps test_xsect_smax_caps.cpp)
# Both [TRANSECTS] X1 line layouts, 10 items (GUI) and 11 (manual) (code review IO-29, #173).
add_gtest_unit(test_engine_transect_x1_layouts test_transect_x1_layouts.cpp)
# Transect right end wall in the wetted perimeter (code review NUM-24, #169).
add_gtest_unit(test_engine_transect_right_wall test_transect_right_wall.cpp)
# Transect bank stations in SI with a width factor (code review NUM-23, #168).
add_gtest_unit(test_engine_transect_si_width_factor test_transect_si_width_factor.cpp)
add_gtest_unit(test_engine_gap_fixes       test_gap_fixes.cpp)
# The legacy-faithful constants equal consts.h / swmm5.c bit for bit. consts.h's
# macros (PI, TINY, MISSING, TRUE, ...) collide with the C++ names, so a C shim
# exposes them as doubles instead of the test including the header.
add_gtest_unit(test_engine_constants_legacy_parity
    test_constants_legacy_parity.cpp
    legacy_consts_values.c)
target_include_directories(test_engine_constants_legacy_parity
    PRIVATE ${PROJECT_SOURCE_DIR}/src/legacy/engine)
add_gtest_unit(test_engine_storage
    test_storage_shapes.cpp
    test_pump_ideal_curve.cpp
)
add_gtest_unit(test_engine_storage_shape_roundtrip test_storage_shape_roundtrip.cpp)
add_gtest_unit(test_engine_links_pump_stats_bulk test_links_pump_stats_bulk.cpp)
add_gtest_unit(test_engine_nodes_bulk_phase3 test_nodes_bulk_phase3.cpp)
add_gtest_unit(test_engine_site_drainage_model test_site_drainage_model.cpp)
set_property(TEST test_engine_site_drainage_model APPEND PROPERTY RESOURCE_LOCK site_drainage_model_out)
add_gtest_unit(test_engine_links_bulk_phase3 test_links_bulk_phase3.cpp)
add_gtest_unit(test_engine_subcatchments_bulk_phase3 test_subcatchments_bulk_phase3.cpp)
add_gtest_unit(test_engine_subcatch_editor_api test_subcatch_editor_api.cpp)
add_gtest_unit(test_engine_statistics_bulk_phase3 test_statistics_bulk_phase3.cpp)
add_gtest_unit(test_engine_runoff_interface_capi test_runoff_interface_capi.cpp)
# G-08: the end-of-run summary tables as data (swmm_summary_*), checked against the .rpt
# of the same run. Inputs and outputs go to data/report_tables/.
add_gtest_unit(test_engine_concurrent       test_concurrent_engines.cpp)
# Perf plan Phase A1 — swmm_*_delete_many parity with sequential descending
# per-object deletes, all-or-nothing validation, and the one-rehash batch.
# Recorded deletes: swmm_*_delete_recorded + swmm_delete_record_restore put the
# model back exactly. Each case writes its input and saved .inp files under
# tests/output/delete_record_2026-11-12/<case>/ for review.
add_gtest_unit(test_engine_delete_record test_delete_record.cpp)
target_compile_definitions(test_engine_delete_record PRIVATE
    OPENSWMM_DELETE_RECORD_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output/delete_record_2026-11-12")
# Engine gaps BN-LINK-01a / -01b — symmetric getters for initial-flow /
# max-flow (added 2026-05-25 for Slice SB of the GUI plan).
add_gtest_unit(test_engine_link_flow_roundtrip test_link_flow_roundtrip.cpp)

# End-to-end model-builder parity: build site_drainage_model.inp via the
# programmatic API, run it, write it back out, and confirm result parity
# against a fresh run of the reference .inp.
add_gtest_unit(test_engine_site_drainage_builder test_site_drainage_builder.cpp)

# ---- Serialize tests that share the site_drainage_model.out fixture ----
# These targets all run site_drainage_model.inp with site_drainage_model.out as
# the output path (swmm_engine_open truncates/recreates it), while
# test_engine_output_node_stats opens that same file read-only as its fixture.
# All share data/ as their WORKING_DIRECTORY, so under `ctest -jN` a writer
# truncating the file races the reader's open → intermittent
# "Failed to open fixture 'site_drainage_model.out'" failures. A shared
# RESOURCE_LOCK makes CTest never schedule these concurrently; they still run in
# parallel with the rest of the suite.
set_property(TEST
    test_engine_output_node_stats
    test_engine_output_system_vars
    test_engine_links_bulk_phase3
    test_engine_links_pump_stats_bulk
    test_engine_nodes_bulk_phase3
    test_engine_subcatchments_bulk_phase3
    test_engine_subcatch_editor_api
    test_engine_statistics_bulk_phase3
    test_engine_runoff_interface_capi
    test_engine_site_drainage_builder
    APPEND PROPERTY RESOURCE_LOCK site_drainage_model_out)

# ---- Same defect, second fixture: REMOVED AT THE ROOT, not locked ----
# `test_engine_heat_watershed` and `test_engine_heat_lid` both WROTE
# `_h5b.inp` / `_h5b.heat` into the shared data/ working directory and then
# opened them. Under `ctest -jN` one suite's config landed between the other's
# write and its open: measured 8 failures in 8 concurrent runs, every one
# `SURFACE_EXCHANGE did not parse` — the gate's SETUP catching the WRONG FILE
# rather than a wrong number. Both passed alone.
#
# A RESOURCE_LOCK fixed it by serialising the pair. The names are now unique
# instead (`_h5lid.*` in the LID suite), which is strictly better for an
# ACCIDENTAL collision: it costs no parallelism, and it protects against the
# next test to pick the same name rather than only the pair someone noticed.
#
# The site_drainage lock above stays, because that case is different in kind —
# a real committed fixture that nine tests genuinely share. You cannot rename
# your way out of that one.
#
# A sweep at the time found a SECOND, unlocked instance nobody had hit:
# `_out.inp`, shared by test_object_deletion_ext and test_quality_roundtrip.
# Also renamed. The check below is what stops a third.

# Water/source/checkpoint tests can run without the mesh results writer.
# These surface/output suites require the writer and read back its HDF5 file.
if(OPENSWMM_BUILD_2D AND OPENSWMM_2D_HDF5_OUTPUT)
    add_gtest_unit(test_engine_split_reports test_split_reports.cpp)
    target_compile_definitions(test_engine_split_reports PRIVATE
        SPLIT_REPORT_EVIDENCE="${PROJECT_SOURCE_DIR}/tests/verification/component_split_reports_2026-11-07/native")
    add_gtest_unit(test_engine_split test_engine_split.cpp)
    set(_split_evidence "${PROJECT_SOURCE_DIR}/tests/verification/component_split_2026-11-03")
    target_compile_definitions(test_engine_split PRIVATE SPLIT_EVIDENCE="${_split_evidence}")
    find_program(OPENSWMM_SPLIT_H5DIFF NAMES h5diff)
    set_tests_properties(test_engine_split PROPERTIES FIXTURES_SETUP engine_split)
    if(OPENSWMM_SPLIT_H5DIFF)
        set(_split_json_cases)
        if(OPENSWMM_WITH_HYDROCOUPLE)
            # JSON split packets are compiled only into HydroCouple builds (SplitPacket.cpp).
            set(_split_json_cases SealedLidRecapsAlikeThroughJsonPackets)
        endif()
        foreach(_case DrainingSurface SpillingNetwork PerStepExchange VariableRouting DrySurface
                      SealedLidBlowsOutAlike SealedLidRecapsAlike ${_split_json_cases}
                      EarlyFinishFlushesPendingBatch CompetingWithdrawals
                      OutfallDischarge OutfallWithdrawal OutfallFlapGate OutfallOverlap
                      OutfallSpreadRelaxation OutfallMixedNodeExchange OutfallEarlyFinish
                      WatershedRainfall WatershedOutfall ConventionalLidOutlets ConventionalLidOverflow ConventionalLidCascade WatershedEarlyFinish
                      GroundwaterNodeGain GroundwaterNodeLoss GroundwaterIndependent GroundwaterEnslaved GroundwaterSigma GroundwaterLinkGain GroundwaterLinkLoss GroundwaterCompetingLinks GroundwaterOneWayLoss GroundwaterUSUnits GroundwaterEarlyFinish GroundwaterWatershed
                      ReviewedFootprintSources ReviewedFootprintIndependent ReviewedFootprintEnslaved ReviewedFootprintSigma ReviewedFootprintEvaporation ReviewedFootprintEarlyFinish
                      JointRichardsClosedShared JointRichardsClosedIndependent JointRichardsEnslavedShared JointRichardsEnslavedIndependent JointRichardsSigmaShared JointRichardsSigmaIndependent JointRichardsCompeting JointRichardsAquiferGain JointRichardsEarlyFinish
                      ReviewedMappedDischarge ReviewedMappedWithdrawal ReviewedMappedFlapGate ReviewedMappedRichards ReviewedReturnClosedShared ReviewedReturnIndependent ReviewedReturnEnslaved ReviewedReturnSigma ReviewedReturnRichards ReviewedReturnEarlyFinish ReviewedReturnMixedMapped ReviewedReturnOrdinary
                      ClassicalMeshReviewedShared ClassicalMeshReviewedIndependent ClassicalMeshReviewedEnslaved ClassicalMeshReviewedSigma ClassicalMeshReviewedGain ClassicalMeshOrdinarySources ClassicalMeshConduit ClassicalSealedReviewed ClassicalCurrentReviewed ClassicalMixedRichards ClassicalMixedRichardsSigma ClassicalEarlyFinish
                      ReviewedBedLossShared ReviewedBedLossIndependent ReviewedBedGainIndependent ReviewedBedEnslaved ReviewedBedSigma ReviewedConduitLoss ReviewedConduitGain ReviewedConduitOneWay ReviewedBedConduit ReviewedClassicalBedConduit ReviewedRichardsBedConduit ReviewedBedsEarlyFinish ReviewedBedWithoutSurfacePort ReviewedConduitWithoutSurfacePort)
            add_test(NAME test_engine_split_${_case}_hdf5
                COMMAND "${OPENSWMM_SPLIT_H5DIFF}" "${_split_evidence}/${_case}/native.h5"
                        "${_split_evidence}/${_case}/surface.h5")
            set_tests_properties(test_engine_split_${_case}_hdf5 PROPERTIES FIXTURES_REQUIRED engine_split LABELS "unit")
        endforeach()
    endif()

# Mesh geometric graph-Laplacian eigenbasis (the surface uncertainty ROM's
# reduced basis). Links the engine library rather than compiling MeshEigenBasis
# into the exe, for the ODR reason documented on test_engine_2d_surface below.
if(OPENSWMM_BUILD_2D)
    add_gtest_unit(test_engine_2d_mesh_eigen_basis test_2d_mesh_eigen_basis.cpp)

    # Guard on the ROM's read-only contract: the deterministic 2D run must be
    # bit-identical with the ensemble on or off.
    add_gtest_unit(test_engine_2d_rom_nonintrusive test_2d_rom_nonintrusive.cpp)

    # L-9 (L8L9_JOINT_SPEC.md section 9, T23/T25/T26/T27): the Manning plane and the
    # outfall store through the engine.
    add_gtest_unit(test_engine_rom_l9 test_engine_rom_l9.cpp)
    target_compile_definitions(test_engine_rom_l9 PRIVATE OPENSWMM_L9_EX8_INP="${CMAKE_SOURCE_DIR}/tests/regression/data/Example8.inp")

    # Unit tests for the 2D SpectralROM itself (linear ensemble ROM math).
    # Present on disk since an early mechanical-port pass but never wired
    # into this file until PR H4 needed a home for its GEMM-vs-naive
    # quantile-reconstruction equivalence tests -- found dormant, registered.
    add_gtest_unit(test_engine_2d_spectral_rom test_2d_spectral_rom.cpp)

    # Soft-forcing (SR-3a) API on BOTH ROMs -- 1D and 2D in one binary, which
    # is why it lives in the 2D-gated block rather than next to
    # test_engine_spectral_rom1d. Same dormant-file story as the line above:
    # on disk since the mechanical port, never registered until PR H7 needed
    # a home for its per-family-coefficient-plane tests.
    add_gtest_unit(test_engine_soft_forcing_rom test_soft_forcing_rom.cpp)

    # SurfaceRouter2D's wiring of the calibrated reduced operator: production
    # default vs rom_legacy_operator fallback, and open-boundary grounding
    # reachable through the router's own boundary_ (not just at the
    # DeviationOperator2D/MeshEigenBasis unit level).
    add_gtest_unit(test_engine_2d_rom_router_operator test_2d_rom_router_operator.cpp)

    # [2D_ROM] / [UNCERTAINTY] input-section parsing.
    add_gtest_unit(test_engine_2d_rom_input_parser test_2d_rom_input_parser.cpp)

    # 1D network spectral ROM lifecycle: build/advance/quantile/CSV through
    # the real engine, and the HSnapshot-driven weighted-Laplacian re-solve.
    add_gtest_unit(test_engine_1d_rom_lifecycle test_engine_1d_rom_lifecycle.cpp)
    target_compile_definitions(test_engine_1d_rom_lifecycle PRIVATE
        "REGRESSION_DATA_DIR=\"${PROJECT_SOURCE_DIR}/tests/regression/data\"")

    # SR-2c deterministic gridded rainfall: the HDF5 grid-plane reader
    # (GridFileReader) writes its own fixture files with the raw HDF5 C API,
    # so it needs hdf5 include dirs + link libs directly, same as
    # test_engine_2d_surface below (openswmm_engine links HDF5 PRIVATEly).
    add_executable(test_engine_grid_file_reader test_grid_file_reader.cpp)
    target_link_libraries(test_engine_grid_file_reader
        PRIVATE
            GTest::gtest GTest::gtest_main GTest::gmock
            openswmm_engine
    )
    # This test calls H5Fcreate/H5Dcreate2/etc directly (writing its own HDF5
    # fixtures), unlike test_engine_2d_surface below — which only calls into
    # openswmm_engine.dylib and so never actually needs its own hdf5 link
    # regardless of which branch here resolves. re-run find_package (cheap,
    # idempotent) rather than assume the imported target from src/engine's
    # own invocation is visible in this sibling directory scope.
    find_package(hdf5 CONFIG QUIET)
    if(TARGET hdf5::hdf5-shared)
        target_link_libraries(test_engine_grid_file_reader PRIVATE hdf5::hdf5-shared)
    elseif(TARGET hdf5::hdf5-static)
        target_link_libraries(test_engine_grid_file_reader PRIVATE hdf5::hdf5-static)
    else()
        find_package(HDF5 REQUIRED COMPONENTS C)
        target_link_libraries(test_engine_grid_file_reader PRIVATE ${HDF5_C_LIBRARIES})
        target_include_directories(test_engine_grid_file_reader PRIVATE ${HDF5_INCLUDE_DIRS})
    endif()
    target_include_directories(test_engine_grid_file_reader
        PRIVATE
            ${PROJECT_SOURCE_DIR}/include
            ${PROJECT_SOURCE_DIR}/src/engine
    )
    set_target_properties(test_engine_grid_file_reader PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY}
        INSTALL_RPATH "${LIB_ROOT}"
    )
    openswmm_stage_test_runtime_deps(test_engine_grid_file_reader)
    add_test(
        NAME    test_engine_grid_file_reader
        COMMAND $<TARGET_FILE:test_engine_grid_file_reader>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data
    )
    set_tests_properties(test_engine_grid_file_reader PROPERTIES LABELS "unit")

    # SR-2c: SurfaceRouter2D::initGridRainfall()/gridRainfallActive() and the
    # /location-overrides-gages path in updateRainfall(). Also writes its own
    # HDF5 fixtures directly, so it needs the same direct hdf5 link as above.
    add_executable(test_engine_soft_rain_grid_2d test_soft_rain_grid_2d.cpp)
    target_link_libraries(test_engine_soft_rain_grid_2d
        PRIVATE
            GTest::gtest GTest::gtest_main GTest::gmock
            openswmm_engine
    )
    find_package(hdf5 CONFIG QUIET)
    if(TARGET hdf5::hdf5-shared)
        target_link_libraries(test_engine_soft_rain_grid_2d PRIVATE hdf5::hdf5-shared)
    elseif(TARGET hdf5::hdf5-static)
        target_link_libraries(test_engine_soft_rain_grid_2d PRIVATE hdf5::hdf5-static)
    else()
        find_package(HDF5 REQUIRED COMPONENTS C)
        target_link_libraries(test_engine_soft_rain_grid_2d PRIVATE ${HDF5_C_LIBRARIES})
        target_include_directories(test_engine_soft_rain_grid_2d PRIVATE ${HDF5_INCLUDE_DIRS})
    endif()
    target_include_directories(test_engine_soft_rain_grid_2d
        PRIVATE
            ${PROJECT_SOURCE_DIR}/include
            ${PROJECT_SOURCE_DIR}/src/engine
    )
    set_target_properties(test_engine_soft_rain_grid_2d PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY}
        INSTALL_RPATH "${LIB_ROOT}"
    )
    openswmm_stage_test_runtime_deps(test_engine_soft_rain_grid_2d)
    add_test(
        NAME    test_engine_soft_rain_grid_2d
        COMMAND $<TARGET_FILE:test_engine_soft_rain_grid_2d>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data
    )
    set_tests_properties(test_engine_soft_rain_grid_2d PROPERTIES LABELS "unit")

    # SP4 (SR-2d re-port): RUNOFF/INFLOWS grid targets. Writes its own HDF5
    # fixtures, so the same direct hdf5 link as test_engine_soft_rain_grid_2d.
    add_executable(test_engine_soft_rain_grid_engine test_soft_rain_grid_engine.cpp)
    target_link_libraries(test_engine_soft_rain_grid_engine
        PRIVATE
            GTest::gtest GTest::gtest_main GTest::gmock
            openswmm_engine
    )
    find_package(hdf5 CONFIG QUIET)
    if(TARGET hdf5::hdf5-shared)
        target_link_libraries(test_engine_soft_rain_grid_engine PRIVATE hdf5::hdf5-shared)
    elseif(TARGET hdf5::hdf5-static)
        target_link_libraries(test_engine_soft_rain_grid_engine PRIVATE hdf5::hdf5-static)
    else()
        find_package(HDF5 REQUIRED COMPONENTS C)
        target_link_libraries(test_engine_soft_rain_grid_engine PRIVATE ${HDF5_C_LIBRARIES})
        target_include_directories(test_engine_soft_rain_grid_engine PRIVATE ${HDF5_INCLUDE_DIRS})
    endif()
    target_include_directories(test_engine_soft_rain_grid_engine
        PRIVATE
            ${PROJECT_SOURCE_DIR}/include
            ${PROJECT_SOURCE_DIR}/src/engine
    )
    set_target_properties(test_engine_soft_rain_grid_engine PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY}
        INSTALL_RPATH "${LIB_ROOT}"
    )
    openswmm_stage_test_runtime_deps(test_engine_soft_rain_grid_engine)
    add_test(
        NAME    test_engine_soft_rain_grid_engine
        COMMAND $<TARGET_FILE:test_engine_soft_rain_grid_engine>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data
    )
    set_tests_properties(test_engine_soft_rain_grid_engine PROPERTIES LABELS "unit")

    # SP4 (SR-2d re-port): RUNOFF/INFLOWS grid targets. Writes its own HDF5
    # fixtures, so the same direct hdf5 link as test_engine_soft_rain_grid_2d.
    add_executable(test_engine_soft_rain_grid_targets test_soft_rain_grid_targets.cpp)
    target_link_libraries(test_engine_soft_rain_grid_targets
        PRIVATE
            GTest::gtest GTest::gtest_main GTest::gmock
            openswmm_engine
    )
    find_package(hdf5 CONFIG QUIET)
    if(TARGET hdf5::hdf5-shared)
        target_link_libraries(test_engine_soft_rain_grid_targets PRIVATE hdf5::hdf5-shared)
    elseif(TARGET hdf5::hdf5-static)
        target_link_libraries(test_engine_soft_rain_grid_targets PRIVATE hdf5::hdf5-static)
    else()
        find_package(HDF5 REQUIRED COMPONENTS C)
        target_link_libraries(test_engine_soft_rain_grid_targets PRIVATE ${HDF5_C_LIBRARIES})
        target_include_directories(test_engine_soft_rain_grid_targets PRIVATE ${HDF5_INCLUDE_DIRS})
    endif()
    target_include_directories(test_engine_soft_rain_grid_targets
        PRIVATE
            ${PROJECT_SOURCE_DIR}/include
            ${PROJECT_SOURCE_DIR}/src/engine
    )
    set_target_properties(test_engine_soft_rain_grid_targets PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY}
        INSTALL_RPATH "${LIB_ROOT}"
    )
    openswmm_stage_test_runtime_deps(test_engine_soft_rain_grid_targets)
    add_test(
        NAME    test_engine_soft_rain_grid_targets
        COMMAND $<TARGET_FILE:test_engine_soft_rain_grid_targets>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data
    )
    set_tests_properties(test_engine_soft_rain_grid_targets PROPERTIES LABELS "unit")

    # Reduced k×k deviation operator: expm/φ₁ propagator, anisotropic assembly
    # structure, and the SpectralROM matrix-path ≡ diagonal-path parity pin.
    add_gtest_unit(test_engine_2d_deviation_operator test_2d_deviation_operator.cpp)
endif()

# 2D surface routing tests — geometry, gradients, flux, parsing.
# The 2D engine sources (MeshBuilder, VertexReconstruction, SurfaceFluxCalculator,
# SectionHandlers2D, Default2DOutputPlugin) are NOT compiled into the test here:
# the target links the engine library, which exports them. Compiling them into
# the exe AS WELL produced duplicate definitions across the exe and the engine
# dylib — an ODR violation whose UB surfaced as heap corruption in the CVODE
# solver path once 2D struct sizes changed. The test calls the engine's copies.
set(TEST_2D_SOURCES
    test_2d_surface_routing.cpp
)
add_executable(test_engine_2d_surface ${TEST_2D_SOURCES})
target_link_libraries(test_engine_2d_surface
    PRIVATE
        GTest::gtest GTest::gtest_main GTest::gmock
        $<IF:$<BOOL:${MSVC}>,openswmm_engine_internal,openswmm_engine>
        openswmm_legacy_engine
)
if(OPENSWMM_BUILD_2D)
    # HDF5 is required by Default2DOutputPlugin. The engine target resolves it
    # at configure time — prefer the imported target it set up (visible globally),
    # falling back to FindHDF5 variables for system installs.
    if(TARGET hdf5::hdf5-shared)
        target_link_libraries(test_engine_2d_surface PRIVATE hdf5::hdf5-shared)
    elseif(TARGET hdf5::hdf5-static)
        target_link_libraries(test_engine_2d_surface PRIVATE hdf5::hdf5-static)
    else()
        if(NOT HDF5_FOUND)
            find_package(HDF5 REQUIRED COMPONENTS C)
        endif()
        target_link_libraries(test_engine_2d_surface PRIVATE ${HDF5_C_LIBRARIES})
        target_include_directories(test_engine_2d_surface PRIVATE ${HDF5_INCLUDE_DIRS})
    endif()
endif()
target_include_directories(test_engine_2d_surface
    PRIVATE
        ${PROJECT_SOURCE_DIR}/include
        ${PROJECT_SOURCE_DIR}/src/engine
)
if(MSVC)
    target_compile_options(test_engine_2d_surface PRIVATE /EHsc)
endif()
set_target_properties(test_engine_2d_surface PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY}
    INSTALL_RPATH "${LIB_ROOT}"
)
openswmm_stage_test_runtime_deps(test_engine_2d_surface)
add_test(
    NAME    test_engine_2d_surface
    COMMAND $<TARGET_FILE:test_engine_2d_surface>
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data
)
set_tests_properties(test_engine_2d_surface PROPERTIES
    LABELS "unit"
    ENVIRONMENT "OPENSWMM_2D_BACKEND=cpu")

endif()

# The generated variants of the complete example (VFR closure, an outfall cell, a mixed mesh)
# are written for every 2D build: a plugin backend without the OpenMP target (CUDA) runs the same
# continuity cases by hand (plan WINDOWS_CUDA_FOLLOWUP_2026-12-01, W2).
if(OPENSWMM_BUILD_2D)
    file(READ ${PROJECT_SOURCE_DIR}/examples/2d_complete_example.inp _omp_vfr_inp)
    string(REPLACE "[2D_OPTIONS]" "[2D_OPTIONS]\nCELL_CLOSURE           VFR"
           _omp_vfr_inp "${_omp_vfr_inp}")
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/2d_complete_example_vfr.inp "${_omp_vfr_inp}")
    # Outfall OUT1 also discharges into triangle 2. Its cell must be pinned to
    # tier zero on both backends; the plugin used to miss the pin and rebuild
    # after every transfer instead (1D -> 2D spill 26,562 vs 40,489 m3).
    # Anchored on the section line: the header comment names the section too.
    file(READ ${PROJECT_SOURCE_DIR}/examples/2d_complete_example.inp _omp_outfall_inp)
    string(REPLACE "\n[2D_TRIANGLE_NODE_MAP]\n" "\n[2D_TRIANGLE_NODE_MAP]\n2 OUT1 0.60 10.0\n"
           _omp_outfall_inp "${_omp_outfall_inp}")
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/2d_complete_example_outfall.inp "${_omp_outfall_inp}")
    # A mixed mesh: the two NE triangles (T6, T7) become one quad, cell 6,
    # which keeps the "vault" coupling tag and owns both of their boundary
    # edges (east = local edge 0, north = local edge 1).
    file(READ ${PROJECT_SOURCE_DIR}/examples/2d_complete_example.inp _omp_quad_inp)
    string(REPLACE "   4   5   8    0.018  vault ;; T6 — NE lower (couples to ST1)\n   4   8   7    0.018        ;; T7 — NE upper\n"
           "\n[2D_QUADS]\n   4   5   8   7    0.018  vault\n" _omp_quad_inp "${_omp_quad_inp}")
    string(REPLACE "\n   7     0      SPECIFIED_FLOW " "\n   6     1      SPECIFIED_FLOW "
           _omp_quad_inp "${_omp_quad_inp}")
    string(FIND "${_omp_quad_inp}" "[2D_QUADS]" _omp_quad_at)
    string(FIND "${_omp_quad_inp}" "   6     1      SPECIFIED_FLOW " _omp_quad_bc_at)
    if(_omp_quad_at EQUAL -1 OR _omp_quad_bc_at EQUAL -1)
        message(FATAL_ERROR "The mixed-mesh variant of 2d_complete_example.inp was not produced")
    endif()
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/2d_complete_example_quad.inp "${_omp_quad_inp}")
endif()

# Numeric end-to-end gates require the actual OpenMP plugin, exercise both
# closures and compare every 2D continuity term against the CPU reference.
if(OPENSWMM_BUILD_2D AND TARGET openswmm_gpu_omp)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    # The species cases add transport rows (--quality): a decaying pollutant with a rain
    # concentration, water age and dispersion. Their binary output and quality continuity
    # tables must match the CPU run exactly.
    foreach(_case default vfr evaporation outfall dw dw_vfr swe swe_vfr quad quad_dw quad_swe
                  swe_o2 quad_swe_o2 species species_dw species_swe species_quad_swe_o2
                  reactions reactions_swe species_outfall)
        set(_input "${PROJECT_SOURCE_DIR}/examples/2d_complete_example.inp")
        set(_extra)
        if(_case STREQUAL "vfr")
            set(_input "${CMAKE_CURRENT_BINARY_DIR}/2d_complete_example_vfr.inp")
        elseif(_case STREQUAL "outfall")
            set(_input "${CMAKE_CURRENT_BINARY_DIR}/2d_complete_example_outfall.inp")
        elseif(_case STREQUAL "evaporation")
            set(_extra --evaporation)
        elseif(_case STREQUAL "dw")
            set(_extra --momentum DIFFUSIVE_WAVE)
        elseif(_case STREQUAL "dw_vfr")
            set(_input "${CMAKE_CURRENT_BINARY_DIR}/2d_complete_example_vfr.inp")
            set(_extra --momentum DIFFUSIVE_WAVE --option "FACE_RECONSTRUCTION VFR_FACE")
        elseif(_case STREQUAL "swe")
            set(_extra --momentum FULL_SWE)
        elseif(_case STREQUAL "swe_vfr")
            set(_input "${CMAKE_CURRENT_BINARY_DIR}/2d_complete_example_vfr.inp")
            set(_extra --momentum FULL_SWE)
        elseif(_case STREQUAL "quad")
            set(_input "${CMAKE_CURRENT_BINARY_DIR}/2d_complete_example_quad.inp")
            set(_extra --option "CELL_CLOSURE VFR" --option "FACE_RECONSTRUCTION VFR_FACE")
        elseif(_case STREQUAL "quad_dw")
            set(_input "${CMAKE_CURRENT_BINARY_DIR}/2d_complete_example_quad.inp")
            set(_extra --momentum DIFFUSIVE_WAVE)
        elseif(_case STREQUAL "quad_swe")
            set(_input "${CMAKE_CURRENT_BINARY_DIR}/2d_complete_example_quad.inp")
            set(_extra --momentum FULL_SWE --option "CELL_CLOSURE VFR")
        elseif(_case STREQUAL "swe_o2")
            set(_extra --momentum FULL_SWE --option "RECONSTRUCTION_ORDER 2")
        elseif(_case STREQUAL "quad_swe_o2")
            set(_input "${CMAKE_CURRENT_BINARY_DIR}/2d_complete_example_quad.inp")
            set(_extra --momentum FULL_SWE --option "RECONSTRUCTION_ORDER 2"
                --option "CELL_CLOSURE VFR")
        elseif(_case STREQUAL "species")
            set(_extra --quality)
        elseif(_case STREQUAL "species_outfall")
            # Plan R1.1: the outfall cell is pinned and its species masses are edited on the host
            # every routing step; the device must take them with the water.
            set(_input "${CMAKE_CURRENT_BINARY_DIR}/2d_complete_example_outfall.inp")
            set(_extra --quality)
        elseif(_case STREQUAL "species_dw")
            set(_extra --quality --momentum DIFFUSIVE_WAVE)
        elseif(_case STREQUAL "species_swe")
            set(_extra --quality --momentum FULL_SWE)
        elseif(_case STREQUAL "species_quad_swe_o2")
            set(_input "${CMAKE_CURRENT_BINARY_DIR}/2d_complete_example_quad.inp")
            set(_extra --quality --momentum FULL_SWE --option "RECONSTRUCTION_ORDER 2"
                --option "CELL_CLOSURE VFR")
        elseif(_case STREQUAL "reactions")
            # The reaction species ride the surface and react in the plugin's own stage.
            set(_extra --quality --reactions --expect-log "device transport with device reactions")
        elseif(_case STREQUAL "reactions_swe")
            set(_extra --quality --reactions --momentum FULL_SWE
                --expect-log "device transport with device reactions")
        endif()
        add_test(NAME test_engine_2d_omp_${_case}
            COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/tests/gpu/check_engine_continuity.py
                --engine $<TARGET_FILE:openswmm>
                --plugin-dir $<TARGET_FILE_DIR:openswmm_gpu_omp>
                --input ${_input}
                --output ${CMAKE_CURRENT_BINARY_DIR}/omp_continuity_${_case}
                ${_extra})
        set_tests_properties(test_engine_2d_omp_${_case} PROPERTIES
            LABELS "unit;gpu;parity" TIMEOUT 400)
    endforeach()
    # Configurations outside the Kokkos marcher's capabilities
    # (SurfaceCapabilities.hpp). Each must be refused by name and served by
    # the CPU marcher. When a capability lands, its case moves to the parity
    # loop above; a case left here then fails because the plugin is selected.
    set(_refuse_front_rebuild --option "FRONT_REBUILD YES"
        --expect-refusal "does not implement FRONT_REBUILD YES")
    foreach(_case front_rebuild)
        add_test(NAME test_engine_2d_omp_refuses_${_case}
            COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/tests/gpu/check_engine_continuity.py
                --engine $<TARGET_FILE:openswmm>
                --plugin-dir $<TARGET_FILE_DIR:openswmm_gpu_omp>
                --input ${PROJECT_SOURCE_DIR}/examples/2d_complete_example.inp
                --output ${CMAKE_CURRENT_BINARY_DIR}/omp_refuses_${_case}
                ${_refuse_${_case}})
        set_tests_properties(test_engine_2d_omp_refuses_${_case} PROPERTIES
            LABELS "unit;gpu;parity" TIMEOUT 400)
    endforeach()
endif()

# Compute-backend queries (swmm_backend_info, swmm_fv_device_supported): what a
# client asks before offering a backend. With the OpenMP plugin built here the
# test also requires that plugin to be found for both solvers.
add_gtest_unit(test_engine_backend_info test_backend_info.cpp)
if(OPENSWMM_BUILD_GPU_PLUGIN AND OPENSWMM_GPU_BACKEND STREQUAL "omp" AND TARGET openswmm_gpu_omp)
    target_compile_definitions(test_engine_backend_info PRIVATE OPENSWMM_TEST_HAVE_OMP_PLUGIN)
    add_dependencies(test_engine_backend_info openswmm_gpu_omp)
    # MSVC tests link the engine statically, so it looks beside the test
    # executable, and the plugin is built elsewhere.
    if(WIN32)
        set_tests_properties(test_engine_backend_info PROPERTIES
            ENVIRONMENT "OPENSWMM_GPU_PLUGIN_PATH=$<TARGET_FILE_DIR:openswmm_gpu_omp>")
    endif()
endif()

# 1D finite volume device backend (hydraulics/fv/gpu): the plugin's substep
# loop must reproduce the CPU solver bit for bit on the configuration it
# integrates, at one thread and at several, and must name what it does not
# integrate and leave it to the CPU solver.
if(OPENSWMM_BUILD_GPU_PLUGIN AND OPENSWMM_GPU_BACKEND STREQUAL "omp" AND TARGET openswmm
        AND TARGET openswmm_gpu_omp)
    set(_fv_device_corpus "${PROJECT_SOURCE_DIR}/tests/parity/corpus/decks")
    set(_fv_device_slot "${PROJECT_SOURCE_DIR}/tests/parity/slot_program/decks")
    set(_fv_device_own "${PROJECT_SOURCE_DIR}/tests/gpu/data/fv_device")
    set(_fv_device_agree_pass "${_fv_device_corpus}/agree_pass.inp")
    set(_fv_device_steep_pass "${_fv_device_corpus}/steep_pass.inp")
    set(_fv_device_slot_capped "${_fv_device_corpus}/slot_capped.inp")
    set(_fv_device_agree_vj "${_fv_device_corpus}/agree_vj.inp")
    set(_fv_device_storage_bucket "${_fv_device_corpus}/storage_bucket_fv.inp")
    set(_fv_device_vj_invert_collision "${_fv_device_corpus}/vj_fv_invert_collision.inp")
    set(_fv_device_surcharged_tee "${_fv_device_slot}/surcharged_tee.inp")
    set(_fv_device_transmission_main "${_fv_device_slot}/transmission_main.inp")
    set(_fv_device_valve_closure "${_fv_device_slot}/valve_closure.inp")
    # A junction ponding onto a 2D mesh, and a street inlet with a surcharged
    # sewer: the node paths the pipe-only decks above do not reach.
    set(_fv_device_coupled_chamber "${_fv_device_own}/coupled_chamber.inp")
    set(_fv_device_street_pond "${_fv_device_own}/street_pond_surcharge.inp")
    foreach(_case agree_pass steep_pass slot_capped agree_vj storage_bucket
            vj_invert_collision surcharged_tee transmission_main valve_closure coupled_chamber
            street_pond)
        add_test(NAME test_engine_fv_device_${_case}_t1
            COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/tests/gpu/check_fv_device_identity.py
                --engine $<TARGET_FILE:openswmm>
                --plugin-dir $<TARGET_FILE_DIR:openswmm_gpu_omp>
                --input ${_fv_device_${_case}}
                --threads 1
                --output ${CMAKE_CURRENT_BINARY_DIR}/fv_device_${_case}_t1)
        set_tests_properties(test_engine_fv_device_${_case}_t1 PROPERTIES
            LABELS "unit;gpu;parity" TIMEOUT 400)
    endforeach()
    # Several threads: the kernels write only the element they are called
    # with, so the result may not depend on the thread count. Short decks only;
    # a small mesh pays a team wake-up in every kernel of every substep.
    foreach(_case agree_vj vj_invert_collision surcharged_tee)
        add_test(NAME test_engine_fv_device_${_case}_t4
            COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/tests/gpu/check_fv_device_identity.py
                --engine $<TARGET_FILE:openswmm>
                --plugin-dir $<TARGET_FILE_DIR:openswmm_gpu_omp>
                --input ${_fv_device_${_case}}
                --threads 4
                --output ${CMAKE_CURRENT_BINARY_DIR}/fv_device_${_case}_t4)
        set_tests_properties(test_engine_fv_device_${_case}_t4 PROPERTIES
            LABELS "unit;gpu;parity" TIMEOUT 600 RUN_SERIAL TRUE)
    endforeach()
    add_test(NAME test_engine_fv_device_refuses_order2
        COMMAND ${Python3_EXECUTABLE}
            ${PROJECT_SOURCE_DIR}/tests/gpu/check_fv_device_identity.py
            --engine $<TARGET_FILE:openswmm>
            --plugin-dir $<TARGET_FILE_DIR:openswmm_gpu_omp>
            --input ${_fv_device_agree_pass}
            --option FV_ORDER=2
            --expect-refusal "outside its scope: FV_ORDER 2"
            --output ${CMAKE_CURRENT_BINARY_DIR}/fv_device_refuses_order2)
    set_tests_properties(test_engine_fv_device_refuses_order2 PROPERTIES
        LABELS "unit;gpu;parity" TIMEOUT 400)
    # FV_PRESSURE_CLOSURE TPA: a filling front entering the regime (it also rejects substeps), a
    # sealed apex holding a sub-atmospheric column, a tall sealed three-way apex (a solved
    # junction, a force main) whose column separates, and the pressurized slot decks run under
    # TPA. Each changes its result against SLOT.
    set(_fv_device_tpa_filling_surge "${_fv_device_own}/tpa_filling_surge.inp")
    set(_fv_device_tpa_siphon_apex "${_fv_device_own}/tpa_siphon_apex_drain.inp")
    set(_fv_device_tpa_tall_siphon_tee "${_fv_device_own}/tpa_tall_siphon_tee.inp")
    foreach(_case tpa_filling_surge tpa_siphon_apex tpa_tall_siphon_tee)
        add_test(NAME test_engine_fv_device_${_case}_t1
            COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/tests/gpu/check_fv_device_identity.py
                --engine $<TARGET_FILE:openswmm>
                --plugin-dir $<TARGET_FILE_DIR:openswmm_gpu_omp>
                --input ${_fv_device_${_case}}
                --threads 1
                --output ${CMAKE_CURRENT_BINARY_DIR}/fv_device_${_case}_t1)
        set_tests_properties(test_engine_fv_device_${_case}_t1 PROPERTIES
            LABELS "unit;gpu;parity" TIMEOUT 400)
    endforeach()
    foreach(_case surcharged_tee transmission_main valve_closure)
        add_test(NAME test_engine_fv_device_${_case}_tpa_t1
            COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/tests/gpu/check_fv_device_identity.py
                --engine $<TARGET_FILE:openswmm>
                --plugin-dir $<TARGET_FILE_DIR:openswmm_gpu_omp>
                --input ${_fv_device_${_case}}
                --option FV_PRESSURE_CLOSURE=TPA
                --threads 1
                --output ${CMAKE_CURRENT_BINARY_DIR}/fv_device_${_case}_tpa_t1)
        set_tests_properties(test_engine_fv_device_${_case}_tpa_t1 PROPERTIES
            LABELS "unit;gpu;parity" TIMEOUT 400)
    endforeach()
    add_test(NAME test_engine_fv_device_tpa_siphon_apex_t4
        COMMAND ${Python3_EXECUTABLE}
            ${PROJECT_SOURCE_DIR}/tests/gpu/check_fv_device_identity.py
            --engine $<TARGET_FILE:openswmm>
            --plugin-dir $<TARGET_FILE_DIR:openswmm_gpu_omp>
            --input ${_fv_device_tpa_siphon_apex}
            --threads 4
            --output ${CMAKE_CURRENT_BINARY_DIR}/fv_device_tpa_siphon_apex_t4)
    set_tests_properties(test_engine_fv_device_tpa_siphon_apex_t4 PROPERTIES
        LABELS "unit;gpu;parity" TIMEOUT 600 RUN_SERIAL TRUE)
    # Every other routing step on the CPU loop: the TPA entry refresh moves between the device
    # and the host with the cells.
    add_test(NAME test_engine_fv_device_tpa_siphon_apex_alternate
        COMMAND ${Python3_EXECUTABLE}
            ${PROJECT_SOURCE_DIR}/tests/gpu/check_fv_device_identity.py
            --engine $<TARGET_FILE:openswmm>
            --plugin-dir $<TARGET_FILE_DIR:openswmm_gpu_omp>
            --input ${_fv_device_tpa_siphon_apex}
            --threads 1
            --device-env OPENSWMM_FV_DEVICE_ALTERNATE=1
            --output ${CMAKE_CURRENT_BINARY_DIR}/fv_device_tpa_siphon_apex_alternate)
    set_tests_properties(test_engine_fv_device_tpa_siphon_apex_alternate PROPERTIES
        LABELS "unit;gpu;parity" TIMEOUT 400)
endif()

# InpWriter [2D_*] emission — end-to-end through the public C API (open a
# 2D .inp → swmm_model_write → reopen → compare via swmm_2d_* accessors,
# plus the GeoPackage write→reopen end-to-end). Needs the full 2D module.
if(OPENSWMM_BUILD_2D)
    add_gtest_unit(test_engine_inp_writer_2d test_inp_writer_2d.cpp)
    # Repeated-row [2D_TRIANGLE_NODE_MAP] (MESH-REMAP-01) — several nodes may
    # couple to ONE cell (weir/orifice endpoints). Guards the parser's append
    # semantics (was last-line-wins), the InpWriter row emission, and the new
    # swmm_2d_add/clear/rows/get_triangle_coupling_row C API the GUI's
    # Remap 1D↔2D pushes through.
    add_gtest_unit(test_engine_2d_triangle_coupling_rows
                   test_2d_triangle_coupling_rows.cpp)
    # [2D_NODE_COUPLING] per-node coupling type: parse, defaults, validation,
    # C API, node delete, .inp/GeoPackage round trip, router filter.
    add_gtest_unit(test_engine_2d_node_coupling_section
                   test_2d_node_coupling_section.cpp)
    # COUPLING_LAW WEIR_ORIFICE: the pure law, the Rubinato (2017) Table 2/3
    # slopes, and the engine path (structure resolution, conservation).
    add_gtest_unit(test_engine_2d_exchange_law test_2d_exchange_law.cpp)
    add_gtest_unit(test_engine_2d_exchange_rubinato_steady
                   test_2d_exchange_rubinato_steady.cpp)
    # Table 2 rows in the full engine (flume rebuilt from rig_geometry.yaml);
    # report-only agreement, writes ./rubinato2017_model_out/.
    add_gtest_unit(test_engine_2d_exchange_rubinato_model
                   test_2d_exchange_rubinato_model.cpp)
    add_gtest_unit(test_engine_2d_weir_orifice_coupling
                   test_2d_weir_orifice_coupling.cpp)
    # Coupled-junction ponds (COUPLING_POND_MODE / RIM_BAND) and the
    # head-equalisation cap: pure geometry, then engine runs.
    add_gtest_unit(test_engine_2d_pond_continuity test_2d_pond_continuity.cpp)
    add_gtest_unit(test_engine_2d_coupling_ponds test_2d_coupling_ponds.cpp)
    # A 2D-coupled junction under FLOW_ROUTING FV ponds on the footprint the
    # 2D router assigns at start (the FV mesh must re-read it) and its head
    # follows the surface.
    add_gtest_unit(test_engine_fv_coupled_ponding test_fv_coupled_ponding.cpp)
    # Outfalls on the 2D surface: flap-gated tailwater, TAILWATER_RELAX,
    # COUPLING_HEAD sampling, SPREAD delivery, the tailwater report.
    add_gtest_unit(test_engine_2d_outfall_boundary test_2d_outfall_boundary.cpp)
    # A SPECIFIED_FLOW inflow under FULL_SWE admits at most a critical inflow
    # (issue #214): kernel pin of swe::boundaryFlux plus two mild-slope strips
    # whose steady inlet depth is the Manning normal depth.
    add_gtest_unit(test_engine_2d_inflow_boundary test_2d_inflow_boundary.cpp)
    target_compile_definitions(test_engine_2d_inflow_boundary PRIVATE
        OPENSWMM_INFLOW_BC_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")
    # 1D↔2D coupling unit-system equivalence — runs the same physical coupled
    # model in CMS and CFS and asserts matching 2D depths/continuity. Guards the
    # always-feet⇄metres coupling factors (the 1D side is always feet-internal).
    add_gtest_unit(test_engine_2d_units_and_options
        test_2d_coupling_units.cpp
        test_2d_init_depth_units.cpp
        test_2d_decoupled_stepping.cpp
        test_2d_timestep_reduction.cpp
        test_2d_plain_sources.cpp
        test_2d_lts_equivalence.cpp
        test_2d_run_stats.cpp
    )
    # [2D_TRIANGLES] INIT_DEPTH unit-system regression — the column shares the
    # mesh's vertical datum (project display units), so initialize() must scale
    # it by mesh_to_si like vz. It was consumed raw as metres before the fix.
    # [2D_INITIAL_HGL] — initial water-surface elevation as an alternative to
    # INIT_DEPTH: resolved depth is clamped at the cell invert, HGL overrides
    # depth per cell, follows mesh units, and round-trips through the writer.
    add_gtest_unit(test_engine_2d_init_hgl test_2d_init_hgl.cpp)
    target_compile_definitions(test_engine_2d_init_hgl PRIVATE
        OPENSWMM_INIT_HGL_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")
    # Two-way 1D↔2D OUTFALL coupling regression — a coupled outfall's pipe
    # discharge must reach the 2D mesh (it read nodes.outflow≈0 before the fix)
    # and both the 2D and 1D continuity ledgers must close.
    add_gtest_unit(test_engine_2d_outfall_coupling test_2d_outfall_coupling.cpp)
    # [2D_SUBCATCHMENT_CELL_MAP]: roofs cut out of the mesh as holes deliver straight to the
    # cells around the hole (no outfall, junction or conduit per roof); equals the outfall
    # path's delivered volume and storage.
    add_gtest_unit(test_engine_2d_subcatch_cell_map test_2d_subcatch_cell_map.cpp)
    # Two-way 1D↔2D JUNCTION coupling regression — a coupled junction must
    # surcharge above its crown to spill onto the 2D mesh and recapture ponded
    # surface water through its inlet (both blocked when ponded_area was zeroed).
    add_gtest_unit(test_engine_2d_junction_coupling test_2d_junction_coupling.cpp)
    # Cross-domain volume conservation of 1D↔2D coupling under VARIABLE_STEP —
    # guards the per-window-volume carry that keeps the staggered exchange
    # mass-conservative when the routing dt varies between produce and consume.
    add_gtest_unit(test_engine_2d_coupling_conservation test_2d_coupling_conservation.cpp)
    # Decoupled 1D/2D timesteps (2026-07 plan): per-step accumulated exchange
    # across the marcher's multi-step sync batches, queue-spread delivery, and
    # the withdrawal budget. The macro-window cases retired with the implicit
    # solvers.
    # Rainfall→mesh interpolation (natural-neighbour / IDW) + RAINFALL_MODE
    # option round-trip. Pure geometry over the engine-exported interpolator.
    add_gtest_unit(test_engine_2d_rainfall_interp test_2d_rainfall_interp.cpp)
    # [2D_RAINFALL] gage and factor per region tag (#411): parse, C API, gage delete and undo,
    # .inp / GeoPackage round trip, the rain on the cells, and the bulk rainfall setter.
    add_gtest_unit(test_engine_2d_rainfall_tags test_2d_rainfall_tags.cpp)
    if(NOT WIN32 AND OPENSWMM_BUILD_GPU_PLUGIN AND OPENSWMM_GPU_BACKEND STREQUAL "omp"
            AND TARGET openswmm_gpu_omp)
        target_compile_definitions(test_engine_2d_rainfall_tags PRIVATE OPENSWMM_TEST_HAVE_OMP_PLUGIN)
        add_dependencies(test_engine_2d_rainfall_tags openswmm_gpu_omp)
    endif()
    # VFR (volume–free-surface) closure + VFR_FACE edge gate: closure math
    # (round-trip / monotone / C¹ / dry anchor), lake-at-rest C-property at a
    # shoreline (zero fluxes under VFR, spurious under FLAT — the uphill-creep
    # driver), Eq. 14 wetting gate, and option round-trip. See
    # plans/2d/2D_VFR_SOLVER_CLOSURE_PLAN.md.
    add_gtest_unit(test_engine_2d_vfr_closure test_2d_vfr_closure.cpp)
    # Explicit local-inertial marcher analytic gates:
    # exact lake-at-rest (FLAT + VFR), dry-neighbour wall / C-property,
    # closed-basin conservation + positivity through a dam-break, Manning
    # steady-slope rain/outflow ledger + normal depth, Froude clamp.
    add_gtest_unit(test_engine_2d_inertial_marcher test_2d_inertial_marcher.cpp)
    add_gtest_unit(test_engine_2d_cpu_correctness test_2d_cpu_correctness.cpp)
    add_gtest_unit(test_engine_2d_swe_reconstruction test_2d_swe_reconstruction.cpp)
    # RECONSTRUCTION_ORDER 2 lake at rest on walled strips (#228): the wall faces take the
    # Barth-Jespersen bound.
    add_gtest_unit(test_engine_2d_lake_at_rest_order2 test_2d_lake_at_rest_order2.cpp)
    # ORDER2_TIME_SCHEME HANCOCK: the key, its writers, the capability bit and its refusals.
    add_gtest_unit(test_engine_2d_order2_hancock test_2d_order2_hancock.cpp)
    # The results-file test reads the scheme's root attribute back; without the 2D HDF5
    # writer it is not built.
    if(OPENSWMM_2D_HDF5_OUTPUT)
        target_compile_definitions(test_engine_2d_order2_hancock PRIVATE
            OPENSWMM_ORDER2_RESULTS_FILE_TEST)
        if(TARGET hdf5::hdf5-shared)
            target_link_libraries(test_engine_2d_order2_hancock PRIVATE hdf5::hdf5-shared)
        elseif(TARGET hdf5::hdf5-static)
            target_link_libraries(test_engine_2d_order2_hancock PRIVATE hdf5::hdf5-static)
        else()
            if(NOT HDF5_FOUND)
                find_package(HDF5 REQUIRED COMPONENTS C)
            endif()
            target_link_libraries(test_engine_2d_order2_hancock PRIVATE ${HDF5_C_LIBRARIES})
            target_include_directories(test_engine_2d_order2_hancock PRIVATE ${HDF5_INCLUDE_DIRS})
        endif()
    endif()
    add_gtest_unit(test_engine_2d_momentum_physics test_2d_momentum_physics.cpp)
    # ORDER2_TIME_SCHEME HANCOCK keeps the LTS tiers on the CPU marcher: tiers kept (RK2 not),
    # conservation, lake at rest with mixed tiers, convergence, accuracy across a tier interface.
    add_gtest_unit(test_engine_2d_order2_hancock_lts test_2d_order2_hancock_lts.cpp)
    # Tiered LTS gates: exact conservation at every tier count through a
    # multiscale dam-break, K-tier ≈ global-dt equivalence, and the
    # fine-patch-in-coarse-watershed stability case.
    # Mixed triangle/quad meshes (plans/2D_TRI_QUAD_MESH_PLAN_2026-09-06.md):
    # padded stride-4 layout, quad geometry, B&S 2007 quad VFR closure vs a
    # brute-force integration oracle, marcher gates on quads / mixed strips
    # (lake at rest, dry wall, positivity with four exporting faces, Manning
    # quad strip), [2D_QUADS] parser + MOMENTUM_EQUATION option contract.
    add_gtest_unit(test_engine_2d_quad_mesh test_2d_quad_mesh.cpp)
    # MOMENTUM_EQUATION FULL_SWE / DIFFUSIVE_WAVE closures
    # (plans/2D_FULL_SWE_SHOCK_CAPTURING_PLAN_2026-09-05.md): HLLC kernel
    # properties, well-balanced rest, Stoker / Ritter dam breaks vs exact
    # solutions (first and second order), Manning steady slope, conservation.
    add_gtest_unit(test_engine_2d_momentum_modes test_2d_momentum_modes.cpp)
    add_gtest_unit(test_engine_2d_edge_conveyance test_2d_edge_conveyance.cpp)
    # P4 prep epochs: every writer of the held forcing arrays and the edge conveyance bumps
    # its change epoch (the WebGPU host resolves a column only when its epoch moved).
    add_gtest_unit(test_engine_2d_prep_epochs test_2d_prep_epochs.cpp)
    # X3-P1 LTS schedule counters: macro cycles, tail steps and the FULL_SWE range scan
    # as [PERF-2D] phases (inert without OPENSWMM_PERF).
    add_gtest_unit(test_engine_2d_lts_counters test_2d_lts_counters.cpp)
    # AMR A0': the [2D_OPTIONS] AMR keys, their writers, and AMR DYNAMIC refused until built
    # (plans/2D_AMR_COARSENING_REFRAME_PLAN_2026-12-19.md).
    add_gtest_unit(test_engine_2d_amr_options test_2d_amr_options.cpp)
    # AMR A1': RefinementForest, red-green refinement and coarsening of the triangles, the
    # attach from [2D_REFINEMENT] rows, terrain error and overlap shares (geometry only).
    add_gtest_unit(test_engine_2d_amr_forest test_2d_amr_forest.cpp)
    # AMR A2': [2D_REFINEMENT] through the parser, the .inp/.2dm/GeoPackage writers, the check
    # at initialize and the swmm_2d_forest_* / swmm_2d_refinement_* C API.
    add_gtest_unit(test_engine_2d_amr_refinement_io test_2d_amr_refinement_io.cpp)
    # AMR A3': the run mesh of the forest's leaves over the authored mesh, pinned cells and
    # the mesh-side family rule (geometry only).
    add_gtest_unit(test_engine_2d_amr_run_mesh test_2d_amr_run_mesh.cpp)
    # AMR A3': state transfer between run meshes (volume exact, η* split, momentum rules).
    add_gtest_unit(test_engine_2d_amr_transfer test_2d_amr_transfer.cpp)
    # AMR A3': AMR DYNAMIC through the router and the engine (R1' identity, 1,000 forced
    # adapts under rain, a stage boundary and a coupled node, lake at rest, dam-break front).
    add_gtest_unit(test_engine_2d_amr_dynamic test_2d_amr_dynamic.cpp)
    if(OPENSWMM_2D_HDF5_OUTPUT)
        target_compile_definitions(test_engine_2d_amr_dynamic PRIVATE
            OPENSWMM_AMR_RESULTS_FILE_TESTS)
    endif()
    # X3-P3 LTS_WINDOW_ALIGN: the key, its writers, the capability bit, the schedule the engine
    # reports under it and its checkpoint identity (the marcher gates sit with the LTS fixtures
    # in test_engine_2d_units_and_options).
    add_gtest_unit(test_engine_2d_lts_window_align test_2d_lts_window_align.cpp)
    if(TARGET openswmm_gpu_omp)
        # The OpenMP plugin's aligned cycle against the CPU marcher's, in process.
        add_dependencies(test_engine_2d_lts_window_align openswmm_gpu_omp)
        target_compile_definitions(test_engine_2d_lts_window_align PRIVATE
            OPENSWMM_TEST_OMP_DIRECTORY="$<TARGET_FILE_DIR:openswmm_gpu_omp>")
    endif()
    if(OPENSWMM_2D_HDF5_OUTPUT)
        target_compile_definitions(test_engine_2d_lts_window_align PRIVATE
            OPENSWMM_WINDOW_ALIGN_RESULTS_FILE_TEST)
        if(TARGET hdf5::hdf5-shared)
            target_link_libraries(test_engine_2d_lts_window_align PRIVATE hdf5::hdf5-shared)
        elseif(TARGET hdf5::hdf5-static)
            target_link_libraries(test_engine_2d_lts_window_align PRIVATE hdf5::hdf5-static)
        else()
            if(NOT HDF5_FOUND)
                find_package(HDF5 REQUIRED COMPONENTS C)
            endif()
            target_link_libraries(test_engine_2d_lts_window_align PRIVATE ${HDF5_C_LIBRARIES})
            target_include_directories(test_engine_2d_lts_window_align PRIVATE ${HDF5_INCLUDE_DIRS})
        endif()
    endif()
    # swmm_2d_get_run_stats: backend label, closure, LTS tiers and the
    # cumulative marcher counters the GUI shows during a run, plus the
    # "2D solver: …" advisory in the report.
    # Overland transport S1 (D-2DT1..D-2DT3): species MASS rides the marcher's
    # own face accumulators on the face's tier. The uniform-concentration
    # property to round-off across a 6-tier dam-break with a wet/dry front is
    # the whole of S1's claim; its single-tier control tells a tier defect
    # from a donor-timing one. Plus mass conservation, the max principle,
    # two-species stride isolation, infiltration ledgering vs evaporative
    # up-concentration, and species-as-passenger bit-identity.
    add_gtest_unit(test_engine_2d_transport
        test_2d_transport_s1.cpp
        test_2d_transport_s2.cpp
        test_2d_transport_s3.cpp
    )
    # Overland transport S2: rain and boundary-inflow source concentrations
    # (uniformity to round-off when the source matches the pond), limited
    # explicit isotropic dispersion on the face cadence (conservation, max
    # principle, Fickian 2·D·t rate, limiter bind at unstable D, D=0 inert),
    # and [2D_BOUNDARY_QUALITY] refusal on a WALL edge.
    # Overland transport S3 (D-2DT4): the 1D↔2D coupling carries species —
    # drain at the cell's concentration through the node mass queue (junction
    # reads exactly c0), spill at nodes.conc (pan stays uniform), outfall
    # discharge through coupling_src (max principle + bound), cross-domain
    # mass identity, and species-as-passenger bit-identity on coupled decks.
    # Overland transport S4: age / temperature / MSX rows in the 1D layout —
    # evaporation concentrates solutes but not temperature, the temperature
    # row is signed end-to-end, a still pan ages exactly, the coupling tuple
    # delivers temperature (not the EXTERNAL_INFLOW stand-in), spill arrives
    # at the node temperature, kdecay applies and is ledgered, rows are
    # passengers on the hydraulics.
    add_gtest_unit(test_engine_2d_transport_s4 test_2d_transport_s4.cpp)
    # S7 (2026-09-19): cell coverages / buildup / washoff / sweeping on the 2D
    # surface (OVERLAND plan §8).
    add_gtest_unit(test_engine_2d_surface_quality test_2d_surface_quality.cpp)
    # Windowless co-advance coupling gates: cross-domain conservation through
    # the live in-marcher exchange + batch queue delivery, COUPLING_AREA AUTO
    # rederivation, conductance sign + FD parity.
    add_gtest_unit(test_engine_2d_windowless_coupling
                   test_2d_windowless_coupling.cpp)
    # Sealed lids (SurDepth on a 2D-coupled node): no ponding or exchange while sealed, the
    # blowout at rim + SurDepth, the blowout duration, DW and FV routing.
    add_gtest_unit(test_engine_2d_sealed_lid_blowout test_2d_sealed_lid_blowout.cpp)
    target_compile_definitions(test_engine_2d_sealed_lid_blowout PRIVATE
        OPENSWMM_SEALED_LID_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")
    # The results-file tests need the 2D HDF5 writer; without it they skip.
    if(OPENSWMM_2D_HDF5_OUTPUT)
        target_compile_definitions(test_engine_2d_sealed_lid_blowout PRIVATE
            OPENSWMM_SEALED_LID_RESULTS_FILE_TESTS)
    endif()
    # The per-routing-step spill cap of the live junction exchange (eq. 9-30b, #357): the per-node
    # asked and withheld volumes, the Coupled Node Spill Cap Summary, the WARNING, the router
    # checkpoint rows and the C API bulk getter.
    add_gtest_unit(test_engine_2d_spill_cap test_2d_spill_cap.cpp)
    target_compile_definitions(test_engine_2d_spill_cap PRIVATE
        OPENSWMM_SPILL_CAP_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")
    # Reads the coupling_node_lid_state series back from the 2D results file.
    if(TARGET hdf5::hdf5-shared)
        target_link_libraries(test_engine_2d_sealed_lid_blowout PRIVATE hdf5::hdf5-shared)
    elseif(TARGET hdf5::hdf5-static)
        target_link_libraries(test_engine_2d_sealed_lid_blowout PRIVATE hdf5::hdf5-static)
    else()
        if(NOT HDF5_FOUND)
            find_package(HDF5 REQUIRED COMPONENTS C)
        endif()
        target_link_libraries(test_engine_2d_sealed_lid_blowout PRIVATE ${HDF5_C_LIBRARIES})
        target_include_directories(test_engine_2d_sealed_lid_blowout PRIVATE ${HDF5_INCLUDE_DIRS})
    endif()
    # Track I — per-cell 2D infiltration (plan §5.5, D-I1…D-I6). Unit gates
    # over Infil2D itself: the SI⇄ft/project-unit adapter (anchored on
    # hand-computed SI values, not on a re-derivation of the adapter), the
    # D-I3 override>tag>'*'>none resolution order, and D-I4 validation.
    add_gtest_unit(test_engine_2d_infil
        test_2d_infil.cpp
        test_2d_infil_integration.cpp
    )
    # Track I end-to-end: mass-balance ledger closure, the per-cell continuity
    # residual (the silent call site 4), lazy/inactive-cell equivalence,
    # section round-trip and the C API surface.
    # 1D↔2D unit exchange for boundary conditions on a US (ft / CFS) project:
    # constant stage follows the mesh units, TS/rating stage follows
    # FLOW_UNITS only, flows follow FLOW_UNITS, writers emit display units,
    # and neither reopen nor a repeated initialize() converts twice.
    add_gtest_unit(test_engine_2d_bc_units test_2d_bc_units.cpp)
    target_compile_definitions(test_engine_2d_bc_units PRIVATE
        OPENSWMM_BC_UNITS_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")
    # Fuzz findings (#217) as unit tests: each deck under tests/fuzz/regressions
    # is a crash or hang fuzz_inp_open found and must be refused or complete.
    add_gtest_unit(test_engine_fuzz_regressions test_fuzz_regressions.cpp)
    # Pinned outputs of the 2D mesh readers: every field the [2D_MESH_FILE]
    # loader and the .inp reader fill, for the edge cases under
    # data/mesh_snapshots/ (mesh open plan; regenerate on purpose only).
    add_gtest_unit(test_engine_mesh_snapshots test_mesh_snapshots.cpp)
    target_compile_definitions(test_engine_mesh_snapshots PRIVATE
        OPENSWMM_MESH_SNAPSHOT_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")
    if(OPENSWMM_2D_HDF5_OUTPUT)
    # Live output reads, open-handle replacement, rollback and HDF5 interoperability.
    # Compile the helpers here so access-property IDs and HDF5 calls use one
    # library instance even when the engine embeds a separate static HDF5 copy.
    add_executable(test_checkpoint_output_io test_checkpoint_output_io.cpp
        ${PROJECT_SOURCE_DIR}/src/engine/io/CheckpointOutputPublication.cpp
        ${PROJECT_SOURCE_DIR}/src/engine/io/CheckpointFile.cpp
        ${PROJECT_SOURCE_DIR}/src/engine/io/CheckpointHdf5.cpp)
    target_link_libraries(test_checkpoint_output_io PRIVATE GTest::gtest_main)
    target_include_directories(test_checkpoint_output_io PRIVATE ${PROJECT_SOURCE_DIR}/src/engine)
    set_target_properties(test_checkpoint_output_io PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY})
    add_test(NAME test_checkpoint_output_io COMMAND $<TARGET_FILE:test_checkpoint_output_io>)
    set_tests_properties(test_checkpoint_output_io PROPERTIES LABELS "unit")
    target_compile_definitions(test_checkpoint_output_io PRIVATE
        CHECKPOINT_OUTPUT_IO_DIR="${CMAKE_CURRENT_BINARY_DIR}/checkpoint-output-io")
    if(TARGET hdf5::hdf5-shared)
        target_link_libraries(test_checkpoint_output_io PRIVATE hdf5::hdf5-shared)
    elseif(TARGET hdf5::hdf5-static)
        target_link_libraries(test_checkpoint_output_io PRIVATE hdf5::hdf5-static)
    else()
        target_link_libraries(test_checkpoint_output_io PRIVATE ${HDF5_C_LIBRARIES})
        target_include_directories(test_checkpoint_output_io PRIVATE ${HDF5_INCLUDE_DIRS})
    endif()
    openswmm_stage_test_runtime_deps(test_checkpoint_output_io)
    # Results-file size controls ([2D_OPTIONS] OUTPUT_PRECISION /
    # OUTPUT_COMPRESSION / REPORT_2D_VARIABLES / REPORT_2D_SPECIES /
    # REPORT_2D_STEP): grammar + C API round trip, float32 storage, unselected
    # datasets absent, species subset, 2D report cadence. Reads the HDF5 file
    # back, so it links HDF5 like test_engine_2d_surface.
    add_gtest_unit(test_engine_2d_output_options test_2d_output_options.cpp)
    target_compile_definitions(test_engine_2d_output_options PRIVATE
        OPENSWMM_2D_OUTPUT_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")
    if(TARGET hdf5::hdf5-shared)
        target_link_libraries(test_engine_2d_output_options PRIVATE hdf5::hdf5-shared)
    elseif(TARGET hdf5::hdf5-static)
        target_link_libraries(test_engine_2d_output_options PRIVATE hdf5::hdf5-static)
    else()
        if(NOT HDF5_FOUND)
            find_package(HDF5 REQUIRED COMPONENTS C)
        endif()
        target_link_libraries(test_engine_2d_output_options PRIVATE ${HDF5_C_LIBRARIES})
        target_include_directories(test_engine_2d_output_options PRIVATE ${HDF5_INCLUDE_DIRS})
    endif()
        target_compile_definitions(test_engine_checkpoint PRIVATE OPENSWMM_MESH_OUTPUT_CHECKPOINT_TEST=1)
        if(TARGET hdf5::hdf5-shared)
            target_link_libraries(test_engine_checkpoint PRIVATE hdf5::hdf5-shared)
        elseif(TARGET hdf5::hdf5-static)
            target_link_libraries(test_engine_checkpoint PRIVATE hdf5::hdf5-static)
        else()
            target_link_libraries(test_engine_checkpoint PRIVATE ${HDF5_C_LIBRARIES})
            target_include_directories(test_engine_checkpoint PRIVATE ${HDF5_INCLUDE_DIRS})
        endif()
    endif()
    # E2 (2026-09-07) — TransportPolicy (Domain x Species matrix),
    # swmm_get_transport_matrix, the .rpt matrix block and the [2D_OPTIONS]
    # process keys (TRANSPORT_*, INFILTRATION, INFIL_STEP alias,
    # INFIL_DEFAULT_METHOD, INFIL_DESTINATION, EVAPORATION). Decks and
    # reports land under tests/output/transport_policy.
    add_gtest_unit(test_engine_transport_policy test_transport_policy.cpp)
    target_compile_definitions(test_engine_transport_policy PRIVATE
        OPENSWMM_TRANSPORT_POLICY_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")
    # U3 (track I-b, 2026-09-07) — [2D_OPTIONS] INFIL_DESTINATION
    # SUBCATCH_AQUIFER: cell→subcatchment containment, the recharge into the
    # legacy aquifer, the outside-every-polygon warning and the one-owner
    # refusal. Decks under tests/output/infil_subcatch_aquifer.
    add_gtest_unit(test_engine_2d_infil_subcatch_aquifer
                   test_2d_infil_subcatch_aquifer.cpp)
    target_compile_definitions(test_engine_2d_infil_subcatch_aquifer PRIVATE
        OPENSWMM_INFIL_AQ_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")
    # U4 + U5 (2026-09-07) — [GW_*] subsurface-transport authoring sections
    # (round trip, cell-generic EDGE on a mixed tri/quad mesh, species/series
    # resolution, one inert warning, the C API) and the 2D groundwater page
    # keys (GROUNDWATER / GW_ET). Decks under tests/output/gw_transport.
    add_gtest_unit(test_engine_gw_transport_authoring
                   test_gw_transport_authoring.cpp)
    add_gtest_unit(test_engine_gw_authoring_index test_gw_authoring_index.cpp)
    target_compile_definitions(test_engine_gw_transport_authoring PRIVATE
        OPENSWMM_GW_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")
    # G1 (2026-09-07) — the [2D_AQUIFER*] authoring surface, its round trip
    # and the swmm_gw2d_* C API, on a model. The kernel's own conservation
    # gates are tests/verification/gw2d_gates, which needs no engine; this is
    # everything between a user's .inp and that kernel. Decks under
    # tests/output/aquifer_2d.
    add_gtest_unit(test_engine_2d_aquifer test_2d_aquifer.cpp)
    add_gtest_unit(test_engine_surface_ownership test_surface_ownership.cpp)
    add_gtest_unit(test_engine_surface_exchange test_surface_exchange.cpp)
    add_gtest_unit(test_engine_source_clock_groups test_source_clock_groups.cpp)
    add_gtest_unit(test_engine_source_water_driver test_source_water_driver.cpp)
    add_gtest_unit(test_engine_source_water_delivery_bridge test_source_water_delivery_bridge.cpp)
    add_gtest_unit(test_engine_common_source_stage test_common_source_stage.cpp)
    add_gtest_unit(test_engine_sigma_conservation test_sigma_conservation.cpp)
    add_gtest_unit(test_engine_sigma_porewater_map test_sigma_porewater_map.cpp)
    # Track 4A (2026-11-26): the parallel cell sweep and the ratio face loop
    # equal the serial answers bit for bit; lateral Darcy converges under mesh
    # refinement. Outputs under tests/output/gw2d_parallel_sweeps.
    add_gtest_unit(test_engine_gw2d_parallel_sweeps test_gw2d_parallel_sweeps.cpp)
    target_compile_definitions(test_engine_gw2d_parallel_sweeps PRIVATE
        OPENSWMM_GW2D_SWEEP_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")
    target_compile_definitions(test_engine_common_source_stage PRIVATE OPENSWMM_R4_STAGE_OUT="${PROJECT_SOURCE_DIR}/tests/verification/surface_r4_stage_2026-10-06/models")
    target_compile_definitions(test_engine_source_water_driver PRIVATE OPENSWMM_R4_WATER_OUT="${PROJECT_SOURCE_DIR}/tests/verification/surface_r4_water_2026-10-05/models")
    target_compile_definitions(test_engine_source_clock_groups PRIVATE OPENSWMM_R4_CLOCK_OUT="${PROJECT_SOURCE_DIR}/tests/verification/surface_r4_clocks_2026-10-05/models")
    target_compile_definitions(test_engine_surface_exchange PRIVATE OPENSWMM_R4_EXCHANGE_OUT="${PROJECT_SOURCE_DIR}/tests/verification/surface_r4_exchange_2026-10-05/models")
    target_compile_definitions(test_engine_surface_ownership PRIVATE OPENSWMM_R4_OUT="${PROJECT_SOURCE_DIR}/tests/verification/surface_r4_2026-10-05/models")
    add_gtest_unit(test_engine_surface_et_budget test_surface_et_budget.cpp)
    target_compile_definitions(test_engine_surface_et_budget PRIVATE OPENSWMM_R3_OUT="${PROJECT_SOURCE_DIR}/tests/verification/surface_r3_2026-10-05/models")
    add_gtest_unit(test_engine_surface_aquifer_receiving test_surface_aquifer_receiving.cpp)
    target_compile_definitions(test_engine_surface_aquifer_receiving PRIVATE OPENSWMM_R2_OUT="${PROJECT_SOURCE_DIR}/tests/verification/surface_r2_2026-10-05/models")
    # AQUIFER_2D_ONE_RESULT_HASHES: the final-state hashes of the 2D-only run
    # (Aquifer2D.TwoDimensionalOnlyRunIsOneResultOnEveryPlatform), CLOSED_FORM, SIGMA, then
    # the surface alone with Coriolis, taken on arm64 macOS; every CI platform must reproduce them.
    target_compile_definitions(test_engine_2d_aquifer PRIVATE
        OPENSWMM_AQUIFER_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output"
        AQUIFER_2D_ONE_RESULT_HASHES="ebb2198c34471ed4 31fe3d7535682068 9b98b20c8a771d4c ")
    # T7.1 (2026-09-20) — the transported tuple INSIDE the two-zone kernel:
    # the gate-6 conservation stub on tri / quad / mixed meshes, the surface
    # seam in both directions, ET up-concentration, and the groundwater row
    # of the transport matrix. Decks under tests/output/gw_transport_kernel.
    add_gtest_unit(test_engine_gw_source_forcing test_gw_source_forcing.cpp)
    add_gtest_unit(test_engine_runtime_coupling_api test_runtime_coupling_api.cpp)
    add_gtest_unit(test_engine_runtime_water_checkpoint test_runtime_water_checkpoint.cpp)
    add_gtest_unit(test_engine_gw_transport_kernel test_gw_transport_kernel.cpp)
    # Closure audit C1 (2026-10-17): pre-run groundwater resolution and the
    # atomic hydrothermal edit contracts. Decks under
    # tests/output/hydrothermal_config_api.
    add_gtest_unit(test_engine_hydrothermal_config_api test_hydrothermal_config_api.cpp)
    add_gtest_unit(test_engine_mesh_heat test_mesh_heat.cpp)
    add_gtest_unit(test_engine_porous_heat test_porous_heat.cpp)
    add_gtest_unit(test_engine_column_scratch test_column_scratch.cpp)
    target_compile_definitions(test_engine_column_scratch PRIVATE
        OPENSWMM_TEST_COLUMN_SCRATCH=1
        OPENSWMM_COLUMN_SCRATCH_TEST_DIR="${PROJECT_SOURCE_DIR}/tests/output/column_scratch")
    add_gtest_unit(test_engine_ground_heat test_ground_heat.cpp)
    add_gtest_unit(test_engine_channel_heat_contacts test_channel_heat_contacts.cpp)
    target_compile_definitions(test_engine_ground_heat PRIVATE OPENSWMM_GROUND_HEAT_OUT="${PROJECT_SOURCE_DIR}/tests/output")
    target_compile_definitions(test_engine_mesh_heat PRIVATE OPENSWMM_MESH_HEAT_OUT="${PROJECT_SOURCE_DIR}/tests/output")
    target_compile_definitions(test_engine_hydrothermal_config_api PRIVATE
        OPENSWMM_HYDROTHERMAL_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")
    target_compile_definitions(test_engine_gw_transport_kernel PRIVATE
        OPENSWMM_GW_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")
    if(OPENSWMM_2D_HDF5_OUTPUT)
        target_compile_definitions(test_engine_gw_transport_kernel PRIVATE OPENSWMM_GW_RESULTS_FILE_TEST=1)
    endif()
    # T7.5 reads the .h5 the run wrote, so it links HDF5 the same way the
    # 2D surface suite does.
    if(TARGET hdf5::hdf5-shared)
        target_link_libraries(test_engine_gw_transport_kernel PRIVATE hdf5::hdf5-shared)
    elseif(TARGET hdf5::hdf5-static)
        target_link_libraries(test_engine_gw_transport_kernel PRIVATE hdf5::hdf5-static)
    else()
        if(NOT HDF5_FOUND)
            find_package(HDF5 REQUIRED COMPONENTS C)
        endif()
        target_link_libraries(test_engine_gw_transport_kernel PRIVATE ${HDF5_C_LIBRARIES})
        target_include_directories(test_engine_gw_transport_kernel PRIVATE ${HDF5_INCLUDE_DIRS})
    endif()
endif()

# U2 (2026-09-07) — MSX parity at the authoring seams: [INITIAL_QUALITY]
# species rows (all three quality solvers), [INFLOWS] CONCEN/MASS and [DWF]
# species rows, the [INITIAL_QUALITY] FILE sidecar, the V4 hotstart species
# block, and swmm_forcing_node_temperature / _age. Decks and CSVs land under
# tests/output/msx_parity.
add_gtest_unit(test_engine_msx_parity test_msx_parity.cpp)
target_compile_definitions(test_engine_msx_parity PRIVATE
    OPENSWMM_MSX_PARITY_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")

# ---------------------------------------------------------------------------
# Explicit finite-volume 1D network solver (FLOW_ROUTING FV).
# See plans/EXPLICIT_FV_KOKKOS_1D_SOLVER_PLAN.md §6.
# ---------------------------------------------------------------------------
# Cross-section closure: A(h) monotone and C⁰ through the crown, dA/dh == T
# (the tapered slot mouth), A↔h round-trip incl. the taper band and deep slot,
# I₁ as the antiderivative of A with an analytic above-crown extension, and the
# FV_SLOT_CELERITY design value actually delivered.
# Exact-geometry closure (plans/FV1D_CLOSURE_KERNEL_PERF_PLAN_2026-09-11 §2c):
# SectionGeometry's closed forms are self-consistent (A = ∫W) and match the
# legacy full-depth properties; the monotone cubic closure reproduces the exact
# section to interpolation accuracy, inverts to its tolerance, integrates to
# its own I₁, the open polynomial class is exact, and a byte copy of the POD
# closure evaluates bit-identically (the device-capture contract).
add_gtest_unit(test_engine_fv_section_geometry test_fv_section_geometry.cpp)
add_gtest_unit(test_engine_perf_timers test_perf_timers.cpp)
set_tests_properties(test_engine_perf_timers PROPERTIES ENVIRONMENT "OPENSWMM_PERF=1")
add_test(NAME test_engine_perf_timers_disabled
    COMMAND ${CMAKE_COMMAND} -E env --unset=OPENSWMM_PERF
        $<TARGET_FILE:test_engine_perf_timers>
        --gtest_filter=PerfCounters.DisabledProfilingDoesNotAccumulate:ProcessPerf.DisabledProfilingDoesNotAccumulate)
set_tests_properties(test_engine_perf_timers_disabled PROPERTIES LABELS "unit")
add_gtest_unit(test_engine_fv_tpa_closure test_fv_tpa_closure.cpp)
add_gtest_unit(test_engine_dw_tpa test_dw_tpa.cpp)
# TPA conserves water on a pumped force main at least as well as EXTRAN (TPA mass-conservation plan).
add_gtest_unit(test_engine_tpa_continuity test_tpa_continuity.cpp)
# Preissmann slot area monotonic in head under SURCHARGE_METHOD SLOT (code review CON-18, #171).
add_gtest_unit(test_engine_dw_slot_area_monotonic test_dw_slot_area_monotonic.cpp)
# SLOT routing continuity when a bore front carries nodes across the crown (#225).
add_gtest_unit(test_engine_dw_slot_rapid_fill test_dw_slot_rapid_fill.cpp)
# A capture node's overflow returns through its own inlets, as in EPA SWMM 5.2.4 (#32).
add_gtest_unit(test_engine_inlet_backflow_ratio test_inlet_backflow_ratio.cpp)
# A street inlet's sewer node rises above the street under dynamic wave (#32, EPA dae725b1).
add_gtest_unit(test_engine_inlet_submergence test_inlet_submergence.cpp)
# An on-sag inlet captures no more than reaches it, under dynamic wave too (#272).
add_gtest_unit(test_engine_inlet_sag_capture test_inlet_sag_capture.cpp)
# A kinematic wave conduit above full flow passes on only the inflow it books (#273).
add_gtest_unit(test_engine_kinwave_above_full_flow test_kinwave_above_full_flow.cpp)
# Analytic scheme gates: exact lake-at-rest over a slope break AND while
# pressurized, Ritter (dry) and Stoker (wet) dam break vs. the closed-form
# solutions incl. shock SPEED, and mass conservation to machine precision over
# 10⁵ substeps.
add_gtest_unit(test_engine_fv_analytic test_fv_solver_analytic.cpp)
# Network gates: virtual-junction equivalence (single conduit vs. split), node
# coupling and continuity, mixed-flow filling bore vs. Rankine–Hugoniot,
# compaction results-transparency, and the scalar-transport contracts.
add_gtest_unit(test_engine_fv_network test_fv_solver_network.cpp)
# Plan test 22: a POLYGON cross-section routed through a full FV network run,
# compared against the built-in CIRCULAR conduit it replaces. The only test
# that exercises POLYGON through the whole input path ([CURVES] parsing ->
# fromArcSpec -> compile() -> PostParseResolver -> mesh -> FV routing).
add_gtest_unit(test_engine_fv_polygon_network test_fv_polygon_network.cpp)
target_compile_definitions(test_engine_fv_polygon_network PRIVATE
    OPENSWMM_FV_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")

# The junction head root find, costed with the engine's own counters.
add_gtest_unit(test_engine_fv_junction_root test_fv_junction_root.cpp)
set_tests_properties(test_engine_fv_junction_root PROPERTIES ENVIRONMENT "OPENSWMM_PERF=1")
# Local time stepping (§6.12): fall-through to global stepping bit-for-bit on an
# untiered mesh, tier-interface conservation exact at every tier count, a
# wetting front crossing tier boundaries without loss, and the substep-count
# relief a 100x graded reach actually delivers.
add_gtest_unit(test_engine_fv_lts test_fv_lts.cpp)
if(TARGET OpenMP::OpenMP_CXX)
    target_link_libraries(test_engine_fv_lts PRIVATE OpenMP::OpenMP_CXX)
endif()
# Engine-level gates (§6.7): FLOW_ROUTING FV end-to-end on the reference
# drainage model — routing continuity vs DYNWAVE, routed-volume agreement,
# mesh-refinement CONVERGENCE toward the DW hydrograph (the consistency gate),
# conservation independent of resolution, and the FV_* .inp round-trip.
add_gtest_unit(test_engine_fv_integration test_fv_engine_integration.cpp)
target_compile_definitions(test_engine_fv_integration PRIVATE
    OPENSWMM_FV_TEST_DATA_DIR="${PROJECT_SOURCE_DIR}/tests/regression/data"
    OPENSWMM_FV_UNIT_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
    OPENSWMM_FV_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")
# A filled FV pipe chain keeps the friction head drop across its junctions (#224).
add_gtest_unit(test_engine_fv_rapid_fill_head_drop test_fv_rapid_fill_head_drop.cpp)
# Friction above a closed conduit's crown is the conveyance velocity's, whatever
# the slot width (benchmarks #2).
add_gtest_unit(test_engine_fv_slot_friction test_fv_slot_friction.cpp)

# Thread-capability query + THREADS resolution rules
# (THREAD_LIMITS_AND_OVERSUBSCRIPTION_PLAN_2026-09-03): explicit THREADS is
# honoured above the hardware limit with a warning, size gates still apply,
# and an oversubscribed run matches the serial continuity block.
add_gtest_unit(test_engine_thread_info test_thread_info.cpp)
target_compile_definitions(test_engine_thread_info PRIVATE
    OPENSWMM_THREAD_TEST_DATA_DIR="${PROJECT_SOURCE_DIR}/tests/regression/data"
    OPENSWMM_THREAD_TEST_OUT_DIR="${PROJECT_SOURCE_DIR}/tests/output")

# Golden cross-section parity harness — diffs the new xsect:: implementation
# against the legacy xsect.c. The legacy dylib hides its internal xsect_*
# symbols, so we compile xsect.c (+ findroot.c + stub globals) directly into the
# test executable. The stub globals satisfy the linker for the IRREGULAR/CUSTOM/
# STREET code paths the harness does not exercise.
add_executable(test_engine_xsect_parity
    test_xsect_parity.cpp
    ${PROJECT_SOURCE_DIR}/src/legacy/engine/xsect.c
    ${PROJECT_SOURCE_DIR}/src/legacy/engine/findroot.c
    legacy_xsect_stubs.c
)
target_link_libraries(test_engine_xsect_parity
    PRIVATE
        GTest::gtest GTest::gtest_main GTest::gmock
        $<IF:$<BOOL:${MSVC}>,openswmm_engine_internal,openswmm_engine>
)
target_include_directories(test_engine_xsect_parity
    PRIVATE
        ${PROJECT_SOURCE_DIR}/include
        ${PROJECT_SOURCE_DIR}/src/engine
        ${PROJECT_SOURCE_DIR}/src/legacy/engine
        ${PROJECT_BINARY_DIR}/src/legacy/engine   # generated legacy_version.h
)
if(MSVC)
    target_compile_options(test_engine_xsect_parity PRIVATE /EHsc)
endif()
# Mirror the engine's fast-lookup build variant into the test TU so the
# BitExact batch/golden checks adapt (ULP==0 when bit-exact, tolerance when
# the default fast lookup is on). The scalar lookup_exact checks stay ULP==0
# either way (XSection.cpp's scalar accessor always uses the exact core).
if(OPENSWMM_FAST_XSECT_LOOKUP)
    target_compile_definitions(test_engine_xsect_parity PRIVATE SWMM_XSECT_FAST_LOOKUP)
endif()
set_target_properties(test_engine_xsect_parity PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY}
    INSTALL_RPATH "${LIB_ROOT}"
)
openswmm_stage_test_runtime_deps(test_engine_xsect_parity)
add_test(
    NAME    test_engine_xsect_parity
    COMMAND $<TARGET_FILE:test_engine_xsect_parity>
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data
)
set_tests_properties(test_engine_xsect_parity PROPERTIES LABELS "unit")

# Issue #27 (USEPA #160): the masonry shape tables of both engines agree with one
# another and the egg and horseshoe with their geometry. Built like
# test_engine_xsect_parity above: legacy xsect.c compiled in, with the stub globals.
add_executable(test_engine_xsect_masonry_tables
    test_xsect_masonry_tables.cpp
    ${PROJECT_SOURCE_DIR}/src/legacy/engine/xsect.c
    ${PROJECT_SOURCE_DIR}/src/legacy/engine/findroot.c
    legacy_xsect_stubs.c
)
target_link_libraries(test_engine_xsect_masonry_tables
    PRIVATE
        GTest::gtest GTest::gtest_main GTest::gmock
        $<IF:$<BOOL:${MSVC}>,openswmm_engine_internal,openswmm_engine>
)
target_include_directories(test_engine_xsect_masonry_tables
    PRIVATE
        ${PROJECT_SOURCE_DIR}/include
        ${PROJECT_SOURCE_DIR}/src/engine
        ${PROJECT_SOURCE_DIR}/src/legacy/engine
        ${PROJECT_BINARY_DIR}/src/legacy/engine   # generated legacy_version.h
)
if(MSVC)
    target_compile_options(test_engine_xsect_masonry_tables PRIVATE /EHsc)
endif()
if(OPENSWMM_FAST_XSECT_LOOKUP)
    target_compile_definitions(test_engine_xsect_masonry_tables PRIVATE SWMM_XSECT_FAST_LOOKUP)
endif()
set_target_properties(test_engine_xsect_masonry_tables PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY}
    INSTALL_RPATH "${LIB_ROOT}"
)
openswmm_stage_test_runtime_deps(test_engine_xsect_masonry_tables)
add_test(
    NAME    test_engine_xsect_masonry_tables
    COMMAND $<TARGET_FILE:test_engine_xsect_masonry_tables>
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data
)
set_tests_properties(test_engine_xsect_masonry_tables PROPERTIES LABELS "unit")
# The generator's check mode: both engines' masonry tables, their constants and the
# manual's Appendix F are what the script writes (about 2 s).
find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME test_engine_xsect_masonry_tables_generated
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/scripts/gen_xsect_masonry_tables.py --check)
    set_tests_properties(test_engine_xsect_masonry_tables_generated PROPERTIES LABELS "unit")
endif()

# Portable exp/expm1/log/log1p/pow/cbrt/hypot/sin/cos: reference cases, Annex F specials, a libm
# sweep and the cross-platform hash; the generator's check mode keeps the tables and the cases current.
add_gtest_unit(test_engine_portable_math test_portable_math.cpp)
target_compile_definitions(test_engine_portable_math PRIVATE
    PORTABLE_MATH_DATA_DIR="${PROJECT_SOURCE_DIR}/tests/unit/engine/data/portable_math"
    PORTABLE_MATH_HASH_INPUTS=0x49e3e084bf791fe5ULL
    PORTABLE_MATH_HASH_EXP=0x1427074f9da2aa62ULL PORTABLE_MATH_HASH_EXPM1=0x0c2b408c4a352715ULL
    PORTABLE_MATH_HASH_LOG=0xf10d05d12d0cf29dULL
    PORTABLE_MATH_HASH_LOG1P=0x9adfb14cd9294b36ULL PORTABLE_MATH_HASH_POW=0x27b3c2f7ec7604abULL
    PORTABLE_MATH_HASH_INPUTS2=0x0eb56c5ad1c5298cULL PORTABLE_MATH_HASH_CBRT=0xd3dc001392856109ULL
    PORTABLE_MATH_HASH_HYPOT=0x0f574b799ea8f0aeULL
    PORTABLE_MATH_HASH_INPUTS3=0xac58e360a6ed3b88ULL PORTABLE_MATH_HASH_SIN=0x4636f330c5fd6f1fULL
    PORTABLE_MATH_HASH_COS=0x9ee82e82b03dfc19ULL)
if(Python3_Interpreter_FOUND)
    add_test(NAME test_engine_portable_math_generated
        COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/scripts/gen_portable_math_tables.py --check)
    set_tests_properties(test_engine_portable_math_generated PROPERTIES LABELS "unit")
endif()

# HDF5 model writer (only when the format is built). Links the HDF5 headers
# directly: the engine keeps them PRIVATE, because a consumer with its own
# HDF5 otherwise dies in H5_term_library on foreign global state.
if(OPENSWMM_WITH_HDF5)
    add_executable(test_engine_hdf5_model test_hdf5_model.cpp)
    target_link_libraries(test_engine_hdf5_model
        PRIVATE
            GTest::gtest GTest::gtest_main GTest::gmock
            $<IF:$<BOOL:${MSVC}>,openswmm_engine_internal,openswmm_engine>
    )
    # HEADERS ONLY, never the library. HDF5 is PRIVATE-linked into the engine
    # with hidden symbols; a test that linked its own copy would run two HDF5
    # instances with separate global state, and an id opened by one is
    # meaningless to the other — which presents exactly as a corrupt file.
    # Every H5* call therefore lives behind the h5io helpers in the engine.
    if(hdf5_FOUND)
        # _OPENSWMM_HDF5_TARGET is set in src/engine's scope, not this one;
        # hdf5_FOUND is TRUE here because the uncertainty grid tests above
        # re-run find_package(hdf5) in this directory. Resolve the imported
        # target locally (headers only, as below).
        if(TARGET hdf5::hdf5-shared)
            set(_OPENSWMM_HDF5_TARGET hdf5::hdf5-shared)
        elseif(TARGET hdf5::hdf5-static)
            set(_OPENSWMM_HDF5_TARGET hdf5::hdf5-static)
        endif()
        get_target_property(_h5_inc ${_OPENSWMM_HDF5_TARGET} INTERFACE_INCLUDE_DIRECTORIES)
        if(_h5_inc)
            target_include_directories(test_engine_hdf5_model PRIVATE ${_h5_inc})
        endif()
    else()
        target_include_directories(test_engine_hdf5_model PRIVATE ${HDF5_INCLUDE_DIRS})
    endif()
    target_include_directories(test_engine_hdf5_model
        PRIVATE
            ${PROJECT_SOURCE_DIR}/include
            ${PROJECT_SOURCE_DIR}/src/engine
    )
    set_target_properties(test_engine_hdf5_model PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY}
        INSTALL_RPATH "${LIB_ROOT}"
    )
    openswmm_stage_test_runtime_deps(test_engine_hdf5_model)
    add_test(
        NAME    test_engine_hdf5_model
        COMMAND $<TARGET_FILE:test_engine_hdf5_model>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data
    )
    set_tests_properties(test_engine_hdf5_model PROPERTIES LABELS "unit")
endif()

# Whole-model round trip through the GeoPackage and HDF5 model containers, through the
# public C API only (test_model_container_roundtrip.cpp describes the corpus).
if(OPENSWMM_WITH_GEOPACKAGE AND OPENSWMM_WITH_HDF5)
    add_gtest_unit(test_engine_model_container_roundtrip test_model_container_roundtrip.cpp)
    # SQLite (through openswmm_geopackage) edits a saved .gpkg into the form an older writer left.
    target_link_libraries(test_engine_model_container_roundtrip PRIVATE openswmm_geopackage)
endif()

# GeoPackage tests (only if the library is built)
if(OPENSWMM_WITH_GEOPACKAGE)
    # Scenario provenance (plans: SCENARIO_PROVENANCE_PLAN). Each test links the
    # GeoPackage objects for its schema calls and for SQLite, which it uses on a file only
    # while no engine handle has that file open.
    foreach(scenario_test schema hash history compare capi patch_format patch_apply prov merge update
                          shared_tables)
        add_gtest_unit(test_engine_scenario_${scenario_test} test_scenario_${scenario_test}.cpp)
        target_link_libraries(test_engine_scenario_${scenario_test} PRIVATE openswmm_geopackage)
    endforeach()
    # What controls did during a run, kept with the run (#399).
    add_gtest_unit(test_engine_run_control_record test_run_control_record.cpp)
    target_link_libraries(test_engine_run_control_record PRIVATE openswmm_geopackage)
    # A save into a file that holds the model keeps every row that stays (#400).
    add_gtest_unit(test_engine_geopackage_save_in_place test_geopackage_save_in_place.cpp)
    target_link_libraries(test_engine_geopackage_save_in_place PRIVATE openswmm_geopackage)
    if(NOT WIN32) # runs the CLI through a POSIX shell
        add_gtest_unit(test_engine_scenario_cli test_scenario_cli.cpp)
        target_link_libraries(test_engine_scenario_cli PRIVATE openswmm_geopackage)
        target_compile_definitions(test_engine_scenario_cli
            PRIVATE OPENSWMM_CLI_PATH="$<TARGET_FILE:openswmm>")
        add_dependencies(test_engine_scenario_cli openswmm)
    endif()
    # The CLI's own arguments outside the ANSI code page, on every platform.
    add_test(NAME test_engine_cli_utf8_names
        COMMAND ${CMAKE_COMMAND}
            -DCLI=$<TARGET_FILE:openswmm>
            -DMODEL=provenance/base.inp
            -DOUT=cli_utf8_names_out
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cli_utf8_names.cmake
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data)
    set_tests_properties(test_engine_cli_utf8_names PROPERTIES LABELS "unit")

    add_executable(test_engine_geopackage test_geopackage.cpp)
    target_link_libraries(test_engine_geopackage
        PRIVATE
            GTest::gtest GTest::gtest_main GTest::gmock
            $<IF:$<BOOL:${MSVC}>,openswmm_engine_internal,openswmm_engine>
            openswmm_geopackage
            openswmm_legacy_engine
    )
    target_include_directories(test_engine_geopackage
        PRIVATE
            ${PROJECT_SOURCE_DIR}/include
            ${PROJECT_SOURCE_DIR}/src/engine
    )
    set_target_properties(test_engine_geopackage PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY}
        INSTALL_RPATH "${LIB_ROOT}"
    )
    openswmm_stage_test_runtime_deps(test_engine_geopackage)
    add_test(
        NAME    test_engine_geopackage
        COMMAND $<TARGET_FILE:test_engine_geopackage>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data
    )
    set_tests_properties(test_engine_geopackage PROPERTIES LABELS "unit")

    # Part E — 2D mesh persistence round-trip (data-level: the fixture wires
    # ctx.twod_io at locally-owned 2D structs, so this runs in both 2D and
    # non-2D builds).
    add_executable(test_engine_geopackage_mesh2d test_geopackage_mesh2d.cpp)
    # The static geopackage archive goes before the engine it calls into: with
    # --as-needed (the Linux default) an engine listed first is dropped, since
    # the test object itself only calls the geopackage API.
    target_link_libraries(test_engine_geopackage_mesh2d
        PRIVATE
            GTest::gtest GTest::gtest_main GTest::gmock
            openswmm_geopackage
            $<IF:$<BOOL:${MSVC}>,openswmm_engine_internal,openswmm_engine>
            openswmm_legacy_engine
    )
    target_include_directories(test_engine_geopackage_mesh2d
        PRIVATE
            ${PROJECT_SOURCE_DIR}/include
            ${PROJECT_SOURCE_DIR}/src/engine
    )
    set_target_properties(test_engine_geopackage_mesh2d PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY}
        INSTALL_RPATH "${LIB_ROOT}"
    )
    openswmm_stage_test_runtime_deps(test_engine_geopackage_mesh2d)
    add_test(
        NAME    test_engine_geopackage_mesh2d
        COMMAND $<TARGET_FILE:test_engine_geopackage_mesh2d>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data
    )
    set_tests_properties(test_engine_geopackage_mesh2d PROPERTIES LABELS "unit")

    # Slice IO-6 — external-file format parsers/materialisers.
    add_executable(test_engine_geopackage_formats
        test_geopackage_formats.cpp)
    target_link_libraries(test_engine_geopackage_formats
        PRIVATE
            GTest::gtest GTest::gtest_main
            $<IF:$<BOOL:${MSVC}>,openswmm_engine_internal,openswmm_engine>
            openswmm_geopackage
    )
    target_include_directories(test_engine_geopackage_formats
        PRIVATE
            ${PROJECT_SOURCE_DIR}/include
            ${PROJECT_SOURCE_DIR}/src/engine
    )
    set_target_properties(test_engine_geopackage_formats PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY}
        INSTALL_RPATH "${LIB_ROOT}"
    )
    openswmm_stage_test_runtime_deps(test_engine_geopackage_formats)
    add_test(
        NAME    test_engine_geopackage_formats
        COMMAND $<TARGET_FILE:test_engine_geopackage_formats>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data
    )
    set_tests_properties(test_engine_geopackage_formats PROPERTIES LABELS "unit")

    # Slice IO-5 — structured external-file content schema + FK integrity.
    add_executable(test_engine_geopackage_schema_external_content
        test_geopackage_schema_external_content.cpp)
    target_link_libraries(test_engine_geopackage_schema_external_content
        PRIVATE
            GTest::gtest GTest::gtest_main
            $<IF:$<BOOL:${MSVC}>,openswmm_engine_internal,openswmm_engine>
            openswmm_geopackage
    )
    target_include_directories(test_engine_geopackage_schema_external_content
        PRIVATE
            ${PROJECT_SOURCE_DIR}/include
            ${PROJECT_SOURCE_DIR}/src/engine
    )
    set_target_properties(test_engine_geopackage_schema_external_content
        PROPERTIES
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
            RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY}
            INSTALL_RPATH "${LIB_ROOT}"
    )
    openswmm_stage_test_runtime_deps(
        test_engine_geopackage_schema_external_content)
    add_test(
        NAME    test_engine_geopackage_schema_external_content
        COMMAND $<TARGET_FILE:test_engine_geopackage_schema_external_content>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data
    )
    set_tests_properties(test_engine_geopackage_schema_external_content
        PROPERTIES LABELS "unit")

    # Slice IO-7 — external-content fan-out from SimulationContext slots
    # into the Part D tables.
    add_executable(test_engine_geopackage_external_content_writer
        test_geopackage_external_content_writer.cpp)
    target_link_libraries(test_engine_geopackage_external_content_writer
        PRIVATE
            GTest::gtest GTest::gtest_main
            $<IF:$<BOOL:${MSVC}>,openswmm_engine_internal,openswmm_engine>
            openswmm_geopackage
    )
    target_include_directories(test_engine_geopackage_external_content_writer
        PRIVATE
            ${PROJECT_SOURCE_DIR}/include
            ${PROJECT_SOURCE_DIR}/src/engine
    )
    set_target_properties(test_engine_geopackage_external_content_writer
        PROPERTIES
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
            RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY}
            INSTALL_RPATH "${LIB_ROOT}"
    )
    openswmm_stage_test_runtime_deps(
        test_engine_geopackage_external_content_writer)
    add_test(
        NAME    test_engine_geopackage_external_content_writer
        COMMAND $<TARGET_FILE:test_engine_geopackage_external_content_writer>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data
    )
    set_tests_properties(test_engine_geopackage_external_content_writer
        PROPERTIES LABELS "unit")

    # Project saves and runs through the public C API, with no parent row planted.
    add_executable(test_engine_geopackage_run_lifecycle test_geopackage_run_lifecycle.cpp)
    target_link_libraries(test_engine_geopackage_run_lifecycle
        PRIVATE
            GTest::gtest GTest::gtest_main
            $<IF:$<BOOL:${MSVC}>,openswmm_engine_internal,openswmm_engine>
            openswmm_geopackage
    )
    target_include_directories(test_engine_geopackage_run_lifecycle
        PRIVATE
            ${PROJECT_SOURCE_DIR}/include
            ${PROJECT_SOURCE_DIR}/src/engine
    )
    set_target_properties(test_engine_geopackage_run_lifecycle
        PROPERTIES
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
            RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY}
            INSTALL_RPATH "${LIB_ROOT}"
    )
    openswmm_stage_test_runtime_deps(test_engine_geopackage_run_lifecycle)
    add_test(
        NAME    test_engine_geopackage_run_lifecycle
        COMMAND $<TARGET_FILE:test_engine_geopackage_run_lifecycle>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data
    )
    set_tests_properties(test_engine_geopackage_run_lifecycle PROPERTIES LABELS "unit")

    # Slice IO-8 — Part D content → ctx slot hydration + scratch materialise.
    add_executable(test_engine_geopackage_external_content_reader
        test_geopackage_external_content_reader.cpp)
    target_link_libraries(test_engine_geopackage_external_content_reader
        PRIVATE
            GTest::gtest GTest::gtest_main
            $<IF:$<BOOL:${MSVC}>,openswmm_engine_internal,openswmm_engine>
            openswmm_geopackage
    )
    target_include_directories(test_engine_geopackage_external_content_reader
        PRIVATE
            ${PROJECT_SOURCE_DIR}/include
            ${PROJECT_SOURCE_DIR}/src/engine
    )
    set_target_properties(test_engine_geopackage_external_content_reader
        PROPERTIES
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON
            RUNTIME_OUTPUT_DIRECTORY ${TEST_BIN_DIRECTORY}
            INSTALL_RPATH "${LIB_ROOT}"
    )
    openswmm_stage_test_runtime_deps(
        test_engine_geopackage_external_content_reader)
    add_test(
        NAME    test_engine_geopackage_external_content_reader
        COMMAND $<TARGET_FILE:test_engine_geopackage_external_content_reader>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data
    )
    set_tests_properties(test_engine_geopackage_external_content_reader
        PROPERTIES LABELS "unit")
endif()


# ---- D2 (program plan §C.1): HydroCouple component discovery, Gate D-a ----
# Only with the option: the test doubles and the engine's stamp both come
# from HydroCouple's headers. SMOKE_*_DIR are exported by
# tests/components/smoke, which tests/CMakeLists.txt adds before unit/.
if(OPENSWMM_WITH_HYDROCOUPLE)
    add_gtest_unit(test_engine_process_component_loader test_process_component_loader.cpp)
    target_link_libraries(test_engine_process_component_loader PRIVATE HydroCouple::HydroCouple)
    target_compile_definitions(test_engine_process_component_loader PRIVATE
        SMOKE_ENV_DIR="${SMOKE_ENV_DIR}"
        SMOKE_EXPLICIT_DIR="${SMOKE_EXPLICIT_DIR}"
        PC_OUTPUT_DIR="${PROJECT_SOURCE_DIR}/tests/output/process_components")
    # The libraries must exist on disk before the test scans for them.
    add_dependencies(test_engine_process_component_loader hc_smoke_components)
    find_package(nlohmann_json CONFIG REQUIRED)
    add_gtest_unit(test_engine_component test_engine_component.cpp)
    target_link_libraries(test_engine_component PRIVATE HydroCouple::HydroCouple nlohmann_json::nlohmann_json ${CMAKE_DL_LIBS})
    target_compile_definitions(test_engine_component PRIVATE ENGINE_COMPONENT_LIBRARY="$<TARGET_FILE:openswmm_engine_component>")
    add_dependencies(test_engine_component openswmm_engine_component)
    add_gtest_unit(test_engine_model_component_mapping test_model_component_mapping.cpp)
    target_link_libraries(test_engine_model_component_mapping PRIVATE HydroCouple::HydroCouple nlohmann_json::nlohmann_json ${CMAKE_DL_LIBS})
    target_compile_definitions(test_engine_model_component_mapping PRIVATE
        MODEL_COMPONENT_LIBRARY="$<TARGET_FILE:openswmm_model_component>"
        MODEL_COMPONENT_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data"
        MODEL_COMPONENT_OUTPUT="${PROJECT_SOURCE_DIR}/tests/output/model_component_mapping")
    add_dependencies(test_engine_model_component_mapping openswmm_model_component)
    if(OPENSWMM_BUILD_2D AND OPENSWMM_2D_HDF5_OUTPUT)
        add_gtest_unit(test_engine_material_components test_material_components.cpp)
        target_link_libraries(test_engine_material_components PRIVATE HydroCouple::HydroCouple nlohmann_json::nlohmann_json ${CMAKE_DL_LIBS})
        target_compile_definitions(test_engine_material_components PRIVATE
            ENGINE_COMPONENT_LIBRARY="$<TARGET_FILE:openswmm_engine_component>"
            MATERIAL_COMPONENT_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data/passive_exchange_c"
            MATERIAL_COMPONENT_EVIDENCE="${PROJECT_SOURCE_DIR}/tests/verification/component_material_components_2026-11-08/direct")
        add_dependencies(test_engine_material_components openswmm_engine_component)
        add_executable(test_engine_material_group_recovery test_material_group_recovery.cpp)
        target_link_libraries(test_engine_material_group_recovery PRIVATE openswmm::engine HydroCouple::HydroCouple nlohmann_json::nlohmann_json ${CMAKE_DL_LIBS})
        target_compile_definitions(test_engine_material_group_recovery PRIVATE
            ENGINE_COMPONENT_LIBRARY="$<TARGET_FILE:openswmm_engine_component>")
        add_dependencies(test_engine_material_group_recovery openswmm_engine_component)
        if(Python3_Interpreter_FOUND)
            add_test(NAME test_engine_material_group_recovery
                COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/verify_material_group_recovery.py
                    --caller $<TARGET_FILE:test_engine_material_group_recovery>
                    --output ${PROJECT_SOURCE_DIR}/tests/verification/component_group_recovery_2026-11-08/ctest)
            set_tests_properties(test_engine_material_group_recovery PROPERTIES LABELS unit TIMEOUT 600)
        endif()
        target_compile_definitions(test_engine_component PRIVATE OPENSWMM_COMPONENT_2D_RESULTS=1
            SPLIT_WITNESS="${_split_evidence}")
        set_tests_properties(test_engine_component PROPERTIES FIXTURES_REQUIRED engine_split)
        add_dependencies(test_engine_component test_engine_split)
        find_program(OPENSWMM_H5DIFF_EXECUTABLE NAMES h5diff)
        if(OPENSWMM_H5DIFF_EXECUTABLE)
            set_tests_properties(test_engine_material_components PROPERTIES FIXTURES_SETUP engine_material_components)
            set(_material_outputs "${PROJECT_SOURCE_DIR}/tests/verification/component_material_components_2026-11-08/direct")
            set(_material_comparisons "")
            foreach(_basis mg ug count)
                foreach(_sign positive negative)
                    list(APPEND _material_comparisons "FullDurationAllBasesBothSignsAndOrdersMatchNative/${_basis}-${_sign}")
                    foreach(_steps 5 8)
                        list(APPEND _material_comparisons "ShortSlicesAndPendingReportWindowsMatchNative/${_basis}-${_sign}-${_steps}")
                    endforeach()
                endforeach()
            endforeach()
            foreach(_order network-first source-first)
                list(APPEND _material_comparisons "EarlyFinishInBothOrdersFlushesOnlyPendingNativeWindow/${_order}")
            endforeach()
            foreach(_comparison IN LISTS _material_comparisons)
                string(REPLACE "/" "_" _name "${_comparison}")
                add_test(NAME test_engine_material_component_${_name}_hdf5
                    COMMAND "${OPENSWMM_H5DIFF_EXECUTABLE}" "${_material_outputs}/${_comparison}-native.h5"
                        "${_material_outputs}/${_comparison}-surface/model.2d.h5")
                set_tests_properties(test_engine_material_component_${_name}_hdf5 PROPERTIES
                    FIXTURES_REQUIRED engine_material_components LABELS unit)
            endforeach()
            set_tests_properties(test_engine_component PROPERTIES FIXTURES_SETUP engine_component_surface)
            set(_surface_cases "${CMAKE_CURRENT_SOURCE_DIR}/data/component_engine")
            foreach(_case DrainingSurface SpillingNetwork PerStepExchange VariableRouting DrySurface
                      SealedLidBlowsOutAlike SealedLidRecapsAlike
                          EarlyFinishFlushesPendingBatch CompetingWithdrawals
                      OutfallDischarge OutfallWithdrawal OutfallFlapGate OutfallOverlap
                      OutfallSpreadRelaxation OutfallMixedNodeExchange OutfallEarlyFinish
                      WatershedRainfall WatershedOutfall ConventionalLidOutlets ConventionalLidOverflow ConventionalLidCascade WatershedEarlyFinish
                      GroundwaterNodeGain GroundwaterNodeLoss GroundwaterIndependent GroundwaterEnslaved GroundwaterSigma GroundwaterLinkGain GroundwaterLinkLoss GroundwaterCompetingLinks GroundwaterOneWayLoss GroundwaterUSUnits GroundwaterEarlyFinish GroundwaterWatershed
                      ReviewedFootprintSources ReviewedFootprintIndependent ReviewedFootprintEnslaved ReviewedFootprintSigma ReviewedFootprintEvaporation ReviewedFootprintEarlyFinish
                      JointRichardsClosedShared JointRichardsClosedIndependent JointRichardsEnslavedShared JointRichardsEnslavedIndependent JointRichardsSigmaShared JointRichardsSigmaIndependent JointRichardsCompeting JointRichardsAquiferGain JointRichardsEarlyFinish
                      ReviewedMappedDischarge ReviewedMappedWithdrawal ReviewedMappedFlapGate ReviewedMappedRichards ReviewedReturnClosedShared ReviewedReturnIndependent ReviewedReturnEnslaved ReviewedReturnSigma ReviewedReturnRichards ReviewedReturnEarlyFinish ReviewedReturnMixedMapped ReviewedReturnOrdinary
                      ClassicalMeshReviewedShared ClassicalMeshReviewedIndependent ClassicalMeshReviewedEnslaved ClassicalMeshReviewedSigma ClassicalMeshReviewedGain ClassicalMeshOrdinarySources ClassicalMeshConduit ClassicalSealedReviewed ClassicalCurrentReviewed ClassicalMixedRichards ClassicalMixedRichardsSigma ClassicalEarlyFinish
                      ReviewedBedLossShared ReviewedBedLossIndependent ReviewedBedGainIndependent ReviewedBedEnslaved ReviewedBedSigma ReviewedConduitLoss ReviewedConduitGain ReviewedConduitOneWay ReviewedBedConduit ReviewedClassicalBedConduit ReviewedRichardsBedConduit ReviewedBedsEarlyFinish ReviewedBedWithoutSurfacePort ReviewedConduitWithoutSurfacePort)
                add_test(NAME test_engine_component_split_${_case}_parity
                    COMMAND "${OPENSWMM_H5DIFF_EXECUTABLE}" "${_split_evidence}/${_case}/native.h5"
                        "${_surface_cases}/SplitWaterComponentsMatchIndependentNativeRuns/wrapped/${_case}/surface/model.2d.h5")
                set_tests_properties(test_engine_component_split_${_case}_parity PROPERTIES
                    FIXTURES_REQUIRED engine_component_surface LABELS "unit")
            endforeach()
            add_test(NAME test_engine_component_surface_hdf5_parity
                COMMAND "${OPENSWMM_H5DIFF_EXECUTABLE}"
                    "${_surface_cases}/CompleteSurfaceWaterMatchesNativeWithoutTouchingAuthoredDestination/native/model.2d.h5"
                    "${_surface_cases}/CompleteSurfaceWaterMatchesNativeWithoutTouchingAuthoredDestination/wrapped/model.2d.h5")
            add_test(NAME test_engine_component_surface_instance_parity
                COMMAND "${OPENSWMM_H5DIFF_EXECUTABLE}"
                    "${_surface_cases}/SurfaceInstancesKeepIndependentResultsWhenAdvancedTogether/wrapped/model.2d.h5"
                    "${_surface_cases}/SurfaceInstancesKeepIndependentResultsWhenAdvancedTogether/peer/model.2d.h5")
            add_test(NAME test_engine_component_surface_coupled_parity
                COMMAND "${OPENSWMM_H5DIFF_EXECUTABLE}"
                    "${_surface_cases}/CompleteCoupledSurfaceWaterMatchesNativeWithActualExchange/native/model.2d.h5"
                    "${_surface_cases}/CompleteCoupledSurfaceWaterMatchesNativeWithActualExchange/wrapped/model.2d.h5")
            foreach(_case IN ITEMS
                GroundwaterSharedRecharge
                GroundwaterIndependentRecharge
                GroundwaterSharedNodeIn
                GroundwaterIndependentNodeIn
                GroundwaterSharedNodeOut
                GroundwaterIndependentNodeOut
                GroundwaterSharedLinkIn
                GroundwaterIndependentLinkIn
                GroundwaterSharedLinkOut
                GroundwaterIndependentLinkOut
                GroundwaterUsProject
                GroundwaterUsProjectSiMesh)
                add_test(NAME test_engine_component_gw_${_case}_parity
                    COMMAND "${OPENSWMM_H5DIFF_EXECUTABLE}"
                        "${_surface_cases}/${_case}/native/model.2d.h5"
                        "${_surface_cases}/${_case}/wrapped/model.2d.h5")
                set_tests_properties(test_engine_component_gw_${_case}_parity PROPERTIES
                    FIXTURES_REQUIRED engine_component_surface LABELS unit)
            endforeach()
            foreach(_case RANGE 0 17)
                add_test(NAME test_engine_component_managed_${_case}_parity
                    COMMAND "${OPENSWMM_H5DIFF_EXECUTABLE}"
                        "${_surface_cases}/NativeSourceOwners/${_case}/native/model.2d.h5"
                        "${_surface_cases}/NativeSourceOwners/${_case}/wrapped/model.2d.h5")
                set_tests_properties(test_engine_component_managed_${_case}_parity PROPERTIES
                    FIXTURES_REQUIRED engine_component_surface LABELS unit)
            endforeach()
            foreach(_case IN ITEMS 0 1 4 5 8 9)
                add_test(NAME test_engine_component_mesh_transport_${_case}_parity
                    COMMAND "${OPENSWMM_H5DIFF_EXECUTABLE}"
                        "${_surface_cases}/MatchedMeshGroundTransport/${_case}/native/model.2d.h5"
                        "${_surface_cases}/MatchedMeshGroundTransport/${_case}/wrapped/model.2d.h5")
                set_tests_properties(test_engine_component_mesh_transport_${_case}_parity PROPERTIES
                    FIXTURES_REQUIRED engine_component_surface LABELS unit)
            endforeach()
            foreach(_case RANGE 0 5)
                add_test(NAME test_engine_component_joint_lid_${_case}_parity
                    COMMAND "${OPENSWMM_H5DIFF_EXECUTABLE}"
                        "${_surface_cases}/NativeRichardsAquiferAcceptance/${_case}/native/model.2d.h5"
                        "${_surface_cases}/NativeRichardsAquiferAcceptance/${_case}/wrapped/model.2d.h5")
                set_tests_properties(test_engine_component_joint_lid_${_case}_parity PROPERTIES
                    FIXTURES_REQUIRED engine_component_surface LABELS unit)
            endforeach()
            set_tests_properties(test_engine_component_surface_hdf5_parity
                test_engine_component_surface_instance_parity
                test_engine_component_surface_coupled_parity PROPERTIES
                FIXTURES_REQUIRED engine_component_surface LABELS unit)
        endif()
    endif()
    set(OPENSWMM_COMPONENT_RECEIVER_LIBRARY "" CACHE FILEPATH "Optional CF2 receiver for direct engine-component acceptance")
    if(OPENSWMM_COMPONENT_RECEIVER_LIBRARY)
        if(NOT EXISTS "${OPENSWMM_COMPONENT_RECEIVER_LIBRARY}")
            message(FATAL_ERROR "OPENSWMM_COMPONENT_RECEIVER_LIBRARY does not exist")
        endif()
        target_compile_definitions(test_engine_component PRIVATE ENGINE_RECEIVER_LIBRARY="${OPENSWMM_COMPONENT_RECEIVER_LIBRARY}")
    endif()
endif()

# ---- No two test sources may share a scratch-fixture name ----
# Every test here runs with data/ as its WORKING_DIRECTORY, so two files that
# write the same "_name.ext" are one test wearing two names: under -jN they
# race, and the failure surfaces as a CONTENT error (a parse failure, a wrong
# value) rather than as a file conflict. That disguise is why the first
# instance was written off as a flake and the second went unnoticed entirely.
#
# Fails at CONFIGURE time, before anything runs.
# CONFIGURE_DEPENDS so ADDING a test file re-runs this check. Without it
# the guard only sees the files that existed at the last configure — and
# a new file is exactly when a name gets reused.
file(GLOB _osw_test_sources CONFIGURE_DEPENDS
     "${CMAKE_CURRENT_SOURCE_DIR}/test_*.cpp")
set(_osw_seen_fixtures "")
set(_osw_seen_owners "")
set(_osw_fixture_clashes "")
foreach(_src IN LISTS _osw_test_sources)
    get_filename_component(_srcname "${_src}" NAME)
    file(READ "${_src}" _content)
    string(REGEX MATCHALL "\"_[A-Za-z0-9_]+\\.[A-Za-z0-9]+\"" _lits "${_content}")
    list(REMOVE_DUPLICATES _lits)
    foreach(_lit IN LISTS _lits)
        list(FIND _osw_seen_fixtures "${_lit}" _idx)
        if(_idx EQUAL -1)
            list(APPEND _osw_seen_fixtures "${_lit}")
            list(APPEND _osw_seen_owners "${_srcname}")
        else()
            list(GET _osw_seen_owners ${_idx} _first)
            list(APPEND _osw_fixture_clashes
                 "  ${_lit} written by both ${_first} and ${_srcname}")
        endif()
    endforeach()
endforeach()
if(_osw_fixture_clashes)
    string(REPLACE ";" "\n" _osw_clash_text "${_osw_fixture_clashes}")
    message(FATAL_ERROR
        "Two or more unit tests share a scratch-fixture name, and they all run "
        "with data/ as their working directory:\n${_osw_clash_text}\n"
        "Rename one of them. A RESOURCE_LOCK also works but costs parallelism "
        "and only protects the pair you noticed. See the note above this check.")
endif()

add_gtest_unit(test_engine_lid_nodes test_lid_nodes.cpp)
add_gtest_unit(test_engine_richards_column test_richards_column.cpp)
add_gtest_unit(test_engine_richards_batch_parallel test_richards_batch_parallel.cpp)
target_compile_definitions(test_engine_richards_batch_parallel PRIVATE
    OPENSWMM_RICHARDS_BATCH_TEST_DIR="${PROJECT_SOURCE_DIR}/tests/output/richards_batch_parallel")
if(NOT TARGET OpenMP::OpenMP_CXX)
    find_package(OpenMP QUIET)
endif()
if(TARGET OpenMP::OpenMP_CXX)
    target_link_libraries(test_engine_richards_batch_parallel PRIVATE OpenMP::OpenMP_CXX)
    target_compile_definitions(test_engine_richards_batch_parallel PRIVATE OPENSWMM_TEST_HAS_OPENMP=1)
endif()
target_compile_definitions(test_engine_lid_nodes PRIVATE OPENSWMM_TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")

if(OPENSWMM_WITH_GEOPACKAGE)
    target_link_libraries(test_engine_lid_nodes PRIVATE openswmm_geopackage)
    target_compile_definitions(test_engine_lid_nodes PRIVATE LID_TEST_GEOPACKAGE)
endif()

# R1 shared surface-process contracts and cross-driver parity.
if(OPENSWMM_BUILD_2D)
    add_gtest_unit(test_engine_surface_processes test_surface_processes.cpp)
    target_compile_definitions(test_engine_surface_processes PRIVATE
        OPENSWMM_TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
endif()
# ===========================================================================
# DORMANT-TEST SWEEP (2026-08-18)
#
# Every test source under tests/unit/engine/ that was present on disk but
# referenced by no CMakeLists -- i.e. had never run under ctest on this line.
# Four such files had already been found one at a time (PR-10's coverage
# harness before P4, test_spectral_rom1d.cpp before H1, test_2d_spectral_rom.cpp
# before H4, test_soft_forcing_rom.cpp before H7), each passing immediately once
# switched on. This block is the deliberate sweep for the rest of them rather
# than waiting to trip over the next one.
#
# Files that genuinely cannot build on this base (they reference APIs the R0
# port deliberately left behind) are listed at the bottom of this block, NOT
# registered, with the reason -- so the gap stays visible instead of silently
# reverting to "present on disk, never run".
# ===========================================================================

if(OPENSWMM_BUILD_2D)
    # Depends on 2d/uncertainty/CorrelatedFieldGenerator.cpp, which
    # src/engine/CMakeLists.txt only compiles into OPENSWMM_2D_SOURCES --
    # undefined-reference at link time with -DOPENSWMM_BUILD_2D=OFF otherwise.
    add_gtest_unit(test_engine_2d_spatial_field   test_2d_spatial_field.cpp)
endif()
if(OPENSWMM_BUILD_2D)
    # SWMMEngine::rom1d() is itself declared inside #ifdef OPENSWMM_HAS_2D in
    # SWMMEngine.hpp (a pre-existing quirk -- the 1D ROM member is unconditional,
    # only its accessor is gated), so this test cannot build without 2D.
    add_gtest_unit(test_engine_1d_rom_integration test_engine_1d_rom_integration.cpp)
    # PORT_HAMILTONIAN phase 5: per-member stores and monotone ports
    # (docs/uncertainty/PH_STORES_AND_PORTS.md). Pure laws and solver plus
    # engine checks through rom1d(), hence 2D-gated like the test above.
    add_gtest_unit(test_engine_rom_member_ports test_rom_member_ports.cpp)
    # PORT_HAMILTONIAN O-6: replay of per-member solve failure dumps
    # (uncertainty/RomPortGraphDump.hpp); committed Bellinge subset in data/ph_dumps.
    add_gtest_unit(test_engine_rom_port_graph_replay test_rom_port_graph_replay.cpp)
    target_compile_definitions(test_engine_rom_port_graph_replay PRIVATE
        "PH_DUMP_DATA_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/data/ph_dumps\""
        "PH_TEST_OUTPUT_DIR=\"${PROJECT_SOURCE_DIR}/tests/output\"")
endif()
# Two independently-written PR 11 regression tests for the same fix, same
# subject, different fixtures -- kept as two targets rather than merged.
# Named after each file's own stem (not the usual test_engine_<x> <- test_<x>.cpp
# convention) because that convention collides here: stripping "test_" from
# both stems and re-prefixing would make both targets "test_engine_final_boundary_stall".
add_gtest_unit(test_engine_final_boundary_stall   test_engine_final_boundary_stall.cpp)
add_gtest_unit(test_final_boundary_stall          test_final_boundary_stall.cpp)
add_gtest_unit(test_engine_grid_mapping_weights   test_grid_mapping_weights.cpp)
# RunoffEnsemble.cpp is NOT in the engine library -- src/engine/CMakeLists.txt
# lists uncertainty/*.cpp explicitly "as each lands", and it has no ported
# consumer yet. Compile it straight into its own test target (the same pattern
# test_engine_spectral_rom1d used before its source was wired) so the code is
# exercised without pre-empting the port decision about whether to link it
# into the engine. (SpdeSpatialBasis.cpp left this list in SP3.)
add_gtest_unit(test_engine_runoff_ensemble        test_runoff_ensemble.cpp)
target_sources(test_engine_runoff_ensemble PRIVATE
    ${PROJECT_SOURCE_DIR}/src/engine/uncertainty/RunoffEnsemble.cpp)
# test_engine_site_drainage_model: registered upstream (swmm6_rel, with its
# site_drainage_model_out RESOURCE_LOCK) -- the sweep's duplicate was dropped at the 2026-11 merge.
if(OPENSWMM_BUILD_2D)
    # parseSoftRainfallGridLine is defined in uncertainty/QualityUncertaintyHandler.cpp,
    # which src/engine/CMakeLists.txt only compiles into OPENSWMM_2D_SOURCES --
    # undefined-reference at link time with -DOPENSWMM_BUILD_2D=OFF otherwise.
    add_gtest_unit(test_engine_soft_rain_grid_parser test_soft_rain_grid_parser.cpp)
endif()
# SpdeSpatialBasis.cpp is in the engine library since SP3; link it, don't
# recompile it (ODR).
add_gtest_unit(test_engine_spde_spatial_basis     test_spde_spatial_basis.cpp)
if(OPENSWMM_BUILD_2D)
    add_gtest_unit(test_engine_2d_rom_integration test_engine_2d_rom_integration.cpp)
endif()

# SP1 (gage-level soft rainfall re-port). Both were ready-made acceptance gates
# for exactly this port: the parser test needs ctx.soft_rain +
# parseSoftRaingagesLine, and the gage-engine test drives [SOFT_RAINGAGES]
# end to end through the 1D ROM. Both live in the 2D-only QualityUncertainty
# handler and the 2D-gated 1D-ROM block, so they are gated the same way.
if(OPENSWMM_BUILD_2D)
    add_gtest_unit(test_engine_soft_rain_parser      test_soft_rain_parser.cpp)
    add_gtest_unit(test_engine_soft_rain_gage_engine test_soft_rain_gage_engine.cpp)
    # PR 13b / H6 (2026-10-10): the WQ QUALITY uncertainty layer is now wired
    # (SWMMEngine::wq_unc_active / wq_conc_prev_ / <rpt>.wq_uncertainty.csv).
    # 2D-gated only because the [UNCERTAINTY] parser lives in the 2D-compiled
    # SectionHandlers2D -- the layer itself has no 2D dependency.
    add_gtest_unit(test_engine_wq_uncertainty        test_engine_wq_uncertainty.cpp)
endif()

# ---- Deliberately NOT registered: these do not build on this base ----------
# Each was compile-checked during the 2026-08-18 sweep; the blocker is a
# genuinely un-ported feature, not a broken test.
#
#   test_spectral_correction.cpp    -- needs hydraulics/SpectralCoarse.cpp,
#       which src/engine/CMakeLists.txt EXCLUDES on purpose (the DW
#       spectral_accel scaffolding is unported and the feature itself was
#       closed as unsafe for large networks -- see .memory/current.md).
#       Registering this would mean un-excluding closed code; leave it off.

# Loader/runtime safety is hardware independent. The fake CUDA library never
# allocates a device; it fails deliberately after a matched capability probe.
if(OPENSWMM_BUILD_2D)
    add_library(test_gpu_failure_plugin SHARED fake_gpu_plugin.cpp)
    target_include_directories(test_gpu_failure_plugin PRIVATE "${PROJECT_SOURCE_DIR}/src/engine")
    target_compile_definitions(test_gpu_failure_plugin PRIVATE OPENSWMM_GPU_PLUGIN_BUILD=1)
    include("${PROJECT_SOURCE_DIR}/cmake/GpuContract.cmake")
    openswmm_gpu_contract(test_gpu_failure_plugin)
    set_target_properties(test_gpu_failure_plugin PROPERTIES OUTPUT_NAME openswmm_gpu_cuda
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/gpu-fakes"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/gpu-fakes")
    add_gtest_unit(test_engine_2d_backend_safety test_2d_backend_safety.cpp)
    target_link_libraries(test_engine_2d_backend_safety PRIVATE test_gpu_failure_plugin)
    if(TARGET openswmm_gpu_omp)
        add_dependencies(test_engine_2d_backend_safety openswmm_gpu_omp)
        target_compile_definitions(test_engine_2d_backend_safety PRIVATE
            OPENSWMM_TEST_OMP_DIRECTORY="$<TARGET_FILE_DIR:openswmm_gpu_omp>")
    endif()
    # Windows stages the linked DLL beside the executable. Load that same
    # instance so the injected probe counters observe the calls made by the host.
    if(WIN32)
        set(_failure_plugin_dir "$<TARGET_FILE_DIR:test_engine_2d_backend_safety>")
    else()
        set(_failure_plugin_dir "$<TARGET_FILE_DIR:test_gpu_failure_plugin>")
    endif()
    set_tests_properties(test_engine_2d_backend_safety PROPERTIES
        ENVIRONMENT "OPENSWMM_GPU_PLUGIN_PATH=${_failure_plugin_dir}"
        TIMEOUT 60)
endif()

# These gates must execute the real packed recharge operator. A missing
# plugin is a failure, not a skipped comparison or a successful CPU fallback.
if(OPENSWMM_BUILD_2D AND TARGET openswmm_gpu_omp)
    foreach(_threads IN ITEMS 1 4)
        add_test(NAME gw_recharge_plugin_${_threads}_threads
            COMMAND test_engine_gw_transport_kernel --gtest_filter=GwRechargePlugin.*
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data)
        add_test(NAME gw_rk2_plugin_${_threads}_threads
            COMMAND test_engine_2d_inertial_marcher
                --gtest_filter=CoupledGroundwaterRk2.OptionalOpenmpRechargePreservesStagesRestartAndRollback
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/data)
        set_tests_properties(gw_recharge_plugin_${_threads}_threads gw_rk2_plugin_${_threads}_threads PROPERTIES
            ENVIRONMENT "OPENSWMM_2D_BACKEND=omp;OPENSWMM_GPU_PLUGIN_PATH=$<TARGET_FILE_DIR:openswmm_gpu_omp>;OPENSWMM_GW_TEST_REQUIRE_PLUGIN=1;OPENSWMM_GW_TEST_EXPECT_THREADS=${_threads};OPENSWMM_2D_THREADS=${_threads};OMP_NUM_THREADS=${_threads};OMP_PROC_BIND=false"
            LABELS "gpu;groundwater" RUN_SERIAL TRUE TIMEOUT 120)
    endforeach()
endif()

if(OPENSWMM_BUILD_2D)
    add_gtest_unit(test_engine_portability_regressions test_portability_regressions.cpp)
    target_compile_definitions(test_engine_portability_regressions PRIVATE
        OPENSWMM_PORTABILITY_OUT="${CMAKE_CURRENT_BINARY_DIR}/portability-output")
endif()

# OpenSWMM issue #2 / USEPA #216 and #234: conduit loss conservation.
# A kinematic-wave conduit with an initial flow starts carrying it, as in
# legacy (benchmarks 193-h-h-si-units-elements).
add_gtest_unit(test_engine_kw_initial_flow test_kw_initial_flow.cpp)
# A kinematic-wave solve brackets the outlet area where legacy does
# (benchmarks 487-nodes-copper).
add_gtest_unit(test_engine_kw_bracket_area test_kw_bracket_area.cpp)
# A legacy hot start gives junctions and outfalls the volume legacy does
# (benchmarks wq-extran1).
add_gtest_unit(test_engine_hotstart_legacy_node_volume test_hotstart_legacy_node_volume.cpp)
# A weir between two equal heads runs in reverse, as in legacy
# (benchmarks 392-nodes).
add_gtest_unit(test_engine_weir_equal_heads test_weir_equal_heads.cpp)
# A partly open V-notch weir's submerged center uses the rectangle's
# exponent (#288); both engines on one deck.
add_gtest_unit(test_engine_weir_partly_open_vnotch test_weir_partly_open_vnotch.cpp)
# Under IGNORE_ROUTING a conduit with an initial flow starts as legacy's
# does (benchmarks 3525-nodes).
add_gtest_unit(test_engine_ignore_routing_initial_state test_ignore_routing_initial_state.cpp)
# A pollutant name in a treatment expression reads the concentration the
# expression's type calls for (Reference Manual Vol. III 5.4.2), in both
# engines (benchmarks 193-h-h-si-units-elements).
add_gtest_unit(test_engine_treatment_expression_type test_treatment_expression_type.cpp)
# A concentration treatment without DT treats the inflow once, so the treated
# concentration does not depend on the routing step (#275).
add_gtest_unit(test_engine_treatment_concen_step test_treatment_concen_step.cpp)
# Water an outfall routes onto a subcatchment carries its pollutants, as in
# legacy (benchmarks kembla).
add_gtest_unit(test_engine_outfall_runon_quality test_outfall_runon_quality.cpp)
# A LID unit that starts with water makes the first runoff step a wet one,
# as in legacy (benchmarks greenroofs).
add_gtest_unit(test_engine_lid_initial_wet_step test_lid_initial_wet_step.cpp)
add_gtest_unit(test_engine_conduit_losses test_conduit_losses.cpp)
target_compile_definitions(test_engine_conduit_losses PRIVATE
    ISSUE2_DATA_DIR="${PROJECT_SOURCE_DIR}/tests/manual/issue2_seepage")

# Physical ordinary-junction chamber storage (engine #10 / USEPA #200).
add_gtest_unit(test_engine_junction_storage test_junction_storage.cpp)
target_compile_definitions(test_engine_junction_storage PRIVATE
    ISSUE10_OUTPUT_DIR="${PROJECT_SOURCE_DIR}/tests/verification/junction_storage_issue10/runs")

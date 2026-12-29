#
# tests/CMakeLists.txt - Test suite for openswmm.engine
#
# Test framework: Google Test (all tests)
#                 Google Benchmark (performance)
#
# Directory layout:
#   unit/
#     legacy/
#       engine/   — tests for openswmm_legacy_engine  (legacy SWMM solver API)
#       output/   — tests for openswmm_legacy_output  (legacy SWMM binary output)
#     engine/     — unit tests for the new openswmm_engine library
#     output/     — unit tests for the new openswmm_engine output layer
#   regression/ — full-simulation regression tests (new engine vs. legacy)
#   benchmarks/ — performance benchmarks (added from root when OPENSWMM_BUILD_BENCHMARKS is ON)
#
# Build flags:
#   -DOPENSWMM_BUILD_TESTS=ON             Build everything (default)
#   -DOPENSWMM_BUILD_UNIT_TESTS=ON        Build unit tests only
#   -DOPENSWMM_BUILD_REGRESSION_TESTS=ON  Build regression tests only
#
# CTest labels:
#   ctest -L unit          Run unit tests only
#   ctest -L regression    Run regression tests only
#   ctest                  Run all tests
#
# Updated: 2026-03-25 — removed Boost.Test dependency; all tests now use Google Test.
# Updated: 2026-03-25 — reorganised into unit/ subtree (legacy/ moved under unit/).
# Updated: 2026-03-27 — split OPENSWMM_BUILD_TESTS into unit / regression flags.
#

cmake_minimum_required(VERSION 3.21)

# ---- Google Test (required for any test target) ----
find_package(GTest CONFIG REQUIRED)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Directory with test input data files
set(TEST_BIN_DIRECTORY ${CMAKE_BINARY_DIR}/bin/$<CONFIG>)
set(TEST_DATA_ROOT     ${CMAKE_CURRENT_SOURCE_DIR})

# Stage every shared-library dependency next to a test executable so ctest
# can launch it without DYLD/LD/PATH gymnastics. Generalises the Windows-only
# recipe that previously lived in tests/regression/CMakeLists.txt — it was
# necessary there because the loader searches the EXE's directory, not the
# importing DLL's directory, for transitive imports.
#
# Why three TARGET_RUNTIME_DLLS lookups on Windows: $<TARGET_RUNTIME_DLLS:T>
# walks PRIVATE deps of T itself but only INTERFACE deps when recursing.
# openswmm_engine links SUNDIALS / HDF5 / sqlite3 PRIVATELY, so without the
# extra lookups against each engine target the third-party DLLs are missed.
#
# On Unix the test exes already have $ORIGIN / @loader_path in RPATH (see
# the LIB_ROOT blocks in every test CMakeLists), so colocating dylibs by
# copying the imported targets' $<TARGET_FILE:…> is enough.
function(openswmm_stage_test_runtime_deps TARGET_NAME)
    if(WIN32)
        # Tests that share an output directory copy the same DLLs into it and are
        # linked in parallel, and vcpkg's z-applocal reads that directory after every
        # link. `cmake -E copy_if_different` wrote the DLLs in place, which stopped a
        # z-applocal that met one half written; StageRuntimeDlls.cmake renames a whole
        # file into place instead.
        add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND}
                -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/StageRuntimeDlls.cmake" --
                $<TARGET_FILE_DIR:${TARGET_NAME}>
                $<TARGET_RUNTIME_DLLS:${TARGET_NAME}>
                $<TARGET_RUNTIME_DLLS:openswmm_engine>
                $<TARGET_RUNTIME_DLLS:openswmm_legacy_engine>
            COMMAND_EXPAND_LISTS
        )
    else()
        # Unix: copy each imported third-party shared lib (when defined)
        # next to the exe. Targets that don't exist in this configuration
        # are silently skipped via $<TARGET_NAME_IF_EXISTS:…>.
        set(_imported_deps
            SUNDIALS::cvode
            SUNDIALS::nvecserial
            SUNDIALS::sunmatrixdense
            SUNDIALS::sunlinsoldense
            hdf5::hdf5-shared
            OpenMP::OpenMP_CXX
            unofficial::sqlite3::sqlite3
            SQLite::SQLite3
        )
        foreach(_dep IN LISTS _imported_deps)
            if(TARGET ${_dep})
                # Wrap each copy in its own command so a missing IMPORTED_LOCATION
                # on one target doesn't break the whole step (e.g. interface
                # libraries that point to OpenMP_CXX_FLAGS only).
                get_target_property(_dep_type ${_dep} TYPE)
                if(_dep_type STREQUAL "SHARED_LIBRARY")
                    add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
                        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                            $<TARGET_FILE:${_dep}>
                            $<TARGET_FILE_DIR:${TARGET_NAME}>
                    )
                endif()
            endif()
        endforeach()

        # Apple Homebrew libomp is exposed via OpenMP::OpenMP_CXX as an
        # INTERFACE library, not a SHARED imported target — its dylib path
        # lives in the OpenMP_omp_LIBRARY cache variable.
        if(APPLE AND OpenMP_omp_LIBRARY AND EXISTS "${OpenMP_omp_LIBRARY}")
            add_custom_command(TARGET ${TARGET_NAME} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${OpenMP_omp_LIBRARY}"
                    $<TARGET_FILE_DIR:${TARGET_NAME}>
            )
        endif()
    endif()
endfunction()

# ---- Unit tests (legacy + new engine) ----
if(OPENSWMM_BUILD_UNIT_TESTS)
    # D2: the component-discovery test doubles. Added BEFORE unit/, because
    # they export SMOKE_ENV_DIR / SMOKE_EXPLICIT_DIR into this scope and
    # unit/engine's loader gate reads them.
    if(OPENSWMM_WITH_HYDROCOUPLE)
        add_subdirectory(components/smoke)
    endif()

    add_subdirectory(unit)

    # G1 — the two-zone groundwater numerical gates. Deliberately NOT under
    # unit/: it needs no gtest and no model, so it can be built and run first
    # when the kernel is under suspicion.
    if(OPENSWMM_BUILD_2D)
        add_subdirectory(verification/gw2d_gates)
    endif()

    # Legacy solver tests
    add_test(NAME test_legacy_solver_api
        COMMAND $<TARGET_FILE:test_solver_api>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_errors
        COMMAND $<TARGET_FILE:test_solver_errors>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_hotstart
        COMMAND $<TARGET_FILE:test_solver_hotstart>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_shapes
        COMMAND $<TARGET_FILE:test_solver_shapes>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_expanded_api
        COMMAND $<TARGET_FILE:test_solver_expanded_api>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_storage_shapes
        COMMAND $<TARGET_FILE:test_solver_storage_shapes>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    # These two are built by add_solver_test() like the rest, but that helper
    # only creates the executable -- ctest registration is this hand-kept list,
    # so a target added there and not here BUILDS AND NEVER RUNS.
    add_test(NAME test_legacy_solver_transect_nc
        COMMAND $<TARGET_FILE:test_solver_transect_nc>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_backflow_quality
        COMMAND $<TARGET_FILE:test_solver_backflow_quality>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_empty_link_quality
        COMMAND $<TARGET_FILE:test_solver_empty_link_quality>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_xsect_lookup_out_of_range
        COMMAND $<TARGET_FILE:test_solver_xsect_lookup_out_of_range>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_transect_x1_layouts
        COMMAND $<TARGET_FILE:test_solver_transect_x1_layouts>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_xsect_error_names_link
        COMMAND $<TARGET_FILE:test_solver_xsect_error_names_link>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_controls
        COMMAND $<TARGET_FILE:test_solver_controls>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_minimum_step
        COMMAND $<TARGET_FILE:test_solver_minimum_step>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_culvert_inlet
        COMMAND $<TARGET_FILE:test_solver_culvert_inlet>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_grate_splash_over
        COMMAND $<TARGET_FILE:test_solver_grate_splash_over>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_storage_seepage
        COMMAND $<TARGET_FILE:test_solver_storage_seepage>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_size_code_overrides
        COMMAND $<TARGET_FILE:test_solver_size_code_overrides>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_slot_area_monotonic
        COMMAND $<TARGET_FILE:test_solver_slot_area_monotonic>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_slot_rapid_fill
        COMMAND $<TARGET_FILE:test_solver_slot_rapid_fill>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_inlet_backflow_ratio
        COMMAND $<TARGET_FILE:test_solver_inlet_backflow_ratio>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_inlet_submergence
        COMMAND $<TARGET_FILE:test_solver_inlet_submergence>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_custom_ellipse
        COMMAND $<TARGET_FILE:test_solver_custom_ellipse>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_transect_right_wall
        COMMAND $<TARGET_FILE:test_solver_transect_right_wall>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_transect_si_width_factor
        COMMAND $<TARGET_FILE:test_solver_transect_si_width_factor>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_arch_size_codes
        COMMAND $<TARGET_FILE:test_solver_arch_size_codes>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_force_main_full_flow
        COMMAND $<TARGET_FILE:test_solver_force_main_full_flow>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_storage_crown_warning
        COMMAND $<TARGET_FILE:test_solver_storage_crown_warning>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_exfil_chamber
        COMMAND $<TARGET_FILE:test_solver_exfil_chamber>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_temp_interpolation
        COMMAND $<TARGET_FILE:test_solver_temp_interpolation>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_cn_interevent
        COMMAND $<TARGET_FILE:test_solver_cn_interevent>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_link_load_reversal
        COMMAND $<TARGET_FILE:test_solver_link_load_reversal>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_rain_interface_layout
        COMMAND $<TARGET_FILE:test_solver_rain_interface_layout>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_pollut_inflow_concen
        COMMAND $<TARGET_FILE:test_solver_pollut_inflow_concen>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_report_wide_numbers
        COMMAND $<TARGET_FILE:test_solver_report_wide_numbers>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_report_stats_lists
        COMMAND $<TARGET_FILE:test_solver_report_stats_lists>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_washoff_buildup_guard
        COMMAND $<TARGET_FILE:test_solver_washoff_buildup_guard>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    add_test(NAME test_legacy_solver_rdii_chunks
        COMMAND $<TARGET_FILE:test_solver_rdii_chunks>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine/data)
    # NOT the data directory: this one reads "./data/gage_scalefactor.inp",
    # so its working directory is the PARENT of the others'.
    add_test(NAME test_legacy_gage_scalefactor
        COMMAND $<TARGET_FILE:test_gage_scalefactor>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/engine)
    add_test(NAME test_legacy_output
        COMMAND $<TARGET_FILE:test_output>
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/unit/legacy/output/data)

    # Label all unit tests
    set_tests_properties(
        test_legacy_solver_api
        test_legacy_solver_errors
        test_legacy_solver_hotstart
        test_legacy_solver_shapes
        test_legacy_solver_expanded_api
        test_legacy_solver_storage_shapes
        test_legacy_solver_transect_nc
        test_legacy_solver_backflow_quality
        test_legacy_solver_xsect_lookup_out_of_range
        test_legacy_solver_transect_x1_layouts
        test_legacy_solver_xsect_error_names_link
        test_legacy_solver_controls
        test_legacy_solver_minimum_step
        test_legacy_solver_culvert_inlet
        test_legacy_solver_grate_splash_over
        test_legacy_solver_storage_seepage
        test_legacy_solver_size_code_overrides
        test_legacy_solver_slot_area_monotonic
        test_legacy_solver_slot_rapid_fill
        test_legacy_solver_inlet_backflow_ratio
        test_legacy_solver_inlet_submergence
        test_legacy_solver_custom_ellipse
        test_legacy_solver_transect_right_wall
        test_legacy_solver_transect_si_width_factor
        test_legacy_solver_arch_size_codes
        test_legacy_solver_force_main_full_flow
        test_legacy_solver_storage_crown_warning
        test_legacy_solver_exfil_chamber
        test_legacy_solver_temp_interpolation
        test_legacy_solver_cn_interevent
        test_legacy_solver_link_load_reversal
        test_legacy_solver_rain_interface_layout
        test_legacy_solver_pollut_inflow_concen
        test_legacy_solver_report_wide_numbers
        test_legacy_solver_report_stats_lists
        test_legacy_solver_washoff_buildup_guard
        test_legacy_solver_rdii_chunks
        test_legacy_gage_scalefactor
        test_legacy_output
        PROPERTIES LABELS "unit"
    )

    # ---- Load-optimization gates -------------------------------------------
    # Sources live under benchmarks/ but the gates belong here: neither needs
    # Google Benchmark, and tests/benchmarks/ is only added when
    # OPENSWMM_BUILD_BENCHMARKS is ON — a configuration that has
    # enable_testing() off, so add_test() there would silently register
    # nothing. See plans/MODEL_LOAD_INIT_OPTIMIZATION_PLAN_2026-08-12.md §0.4.

    # parity_probe emits the .rpt / .out / written-back .inp that the parity
    # gate diffs; the shipped CLI has no write-back flag.
    add_executable(parity_probe ${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/parity_probe.cpp)
    target_link_libraries(parity_probe PRIVATE openswmm_engine)
    target_include_directories(parity_probe PRIVATE ${PROJECT_SOURCE_DIR}/include)
    set_target_properties(parity_probe PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON)
    openswmm_stage_test_runtime_deps(parity_probe)

    # bench_fv_closure: per-op cost of the explicit-FV cross-section closure
    # (plans/FV1D_CLOSURE_KERNEL_PERF_PLAN_2026-09-11.md, Phase 0). Same
    # reasoning as parity_probe: it needs no Google Benchmark, and the
    # numbers must come from the SAME build the FV gates run in, so it is
    # built here rather than only in the benchmarks-only tree. tests/benchmarks
    # guards its own registration with `if(NOT TARGET ...)`.
    if(NOT TARGET bench_fv_closure)
        add_executable(bench_fv_closure ${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/bench_fv_closure.cpp)
        # Same link rule as the unit tests, for the same reason: this TU
        # includes src/engine/core/SWMMEngine.hpp and calls xsect::isOpen,
        # xsect::setParams, link::translateShape, link::buildXSectParams and
        # fv::buildGeometry, none of which are dllexported — the DLL is built
        # with WINDOWS_EXPORT_ALL_SYMBOLS OFF, so on MSVC those are 8
        # unresolved externals at link. parity_probe above can link
        # openswmm_engine because it only touches the exported C API. Inside
        # OPENSWMM_BUILD_UNIT_TESTS, so openswmm_engine_internal exists.
        target_link_libraries(bench_fv_closure PRIVATE
            $<IF:$<BOOL:${MSVC}>,openswmm_engine_internal,openswmm_engine>)
        target_include_directories(bench_fv_closure PRIVATE ${PROJECT_SOURCE_DIR}/include)
        if(OPENSWMM_FAST_XSECT_LOOKUP)
            target_compile_definitions(bench_fv_closure PRIVATE SWMM_XSECT_FAST_LOOKUP)
        endif()
        set_target_properties(bench_fv_closure PROPERTIES
            CXX_STANDARD 20
            CXX_STANDARD_REQUIRED ON)
        openswmm_stage_test_runtime_deps(bench_fv_closure)
    endif()

    # Determinism gate: two runs of the same build must produce identical
    # artifacts. Without this, a `check` failure after an optimization could
    # not be distinguished from run-to-run noise.
    if(UNIX)
        add_test(NAME load_parity_selfcheck
            COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/scripts/load_parity.sh
                    selfcheck $<TARGET_FILE:parity_probe>)
        set_tests_properties(load_parity_selfcheck PROPERTIES LABELS "unit")
    endif()

    # Generator gate: proves gen_load_bench.py still emits every corpus model.
    # Uses the tiny --smoke sizes so it costs seconds, not gigabytes.
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME bench_corpus_generator_smoke
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/benchmarks/scripts/gen_load_bench.py
                    --smoke --force
                    --out-dir ${CMAKE_CURRENT_BINARY_DIR}/corpus_smoke)
        set_tests_properties(bench_corpus_generator_smoke PROPERTIES LABELS "unit")
    endif()
endif()

# ---- D1 (program plan §C.1): the HydroCouple dependency's two checks ----
if(OPENSWMM_BUILD_UNIT_TESTS)
    # (a) The D-C6 guard: no engine target includes or links HydroCoupleSDK.
    #     Registered in BOTH option states — the rule does not switch off with
    #     the feature. Two-sided: the real tree must pass AND the planted
    #     fixtures must fail, or the guard proves nothing (a guard that scans
    #     nothing also "passes"). `prose_only` pins the other side: files that
    #     state D-C6 name the SDK, and the guard must not fire on the word.
    set(_d1_guard  ${PROJECT_SOURCE_DIR}/cmake/CheckNoHydroCoupleSDK.cmake)
    set(_d1_fix    ${CMAKE_CURRENT_SOURCE_DIR}/unit/engine/data/d1_sdk_guard)
    # The roots engine TARGETS are built from. Not the whole repository:
    # tests/output alone is ~118k result files, docs/ and python/build are
    # not target source, and a guard that takes minutes gets disabled.
    set(_d1_roots
        "${PROJECT_SOURCE_DIR}/src;${PROJECT_SOURCE_DIR}/include;${PROJECT_SOURCE_DIR}/cmake;${CMAKE_CURRENT_SOURCE_DIR}/unit;${CMAKE_CURRENT_SOURCE_DIR}/regression;${CMAKE_CURRENT_SOURCE_DIR}/benchmarks;${CMAKE_CURRENT_SOURCE_DIR}/verification;${CMAKE_CURRENT_SOURCE_DIR}/compile_check;${PROJECT_SOURCE_DIR}/python/openswmm;${PROJECT_SOURCE_DIR}/python/cmake")
    set(_d1_files
        "${PROJECT_SOURCE_DIR}/CMakeLists.txt;${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt;${PROJECT_SOURCE_DIR}/python/CMakeLists.txt")
    add_test(NAME d1_no_hydrocouplesdk
        COMMAND ${CMAKE_COMMAND} "-DROOTS=${_d1_roots}" "-DFILES=${_d1_files}"
                "-DEXCLUDE=${_d1_fix}" -P ${_d1_guard})
    add_test(NAME d1_guard_catches_planted_include
        COMMAND ${CMAKE_COMMAND} -DROOTS=${_d1_fix}/planted_include -P ${_d1_guard})
    add_test(NAME d1_guard_catches_planted_link
        COMMAND ${CMAKE_COMMAND} -DROOTS=${_d1_fix}/planted_link -P ${_d1_guard})
    add_test(NAME d1_guard_ignores_prose
        COMMAND ${CMAKE_COMMAND} -DROOTS=${_d1_fix}/prose_only -P ${_d1_guard})
    set_tests_properties(d1_guard_catches_planted_include d1_guard_catches_planted_link
        PROPERTIES WILL_FAIL TRUE)
    set_tests_properties(d1_no_hydrocouplesdk d1_guard_catches_planted_include
        d1_guard_catches_planted_link d1_guard_ignores_prose PROPERTIES LABELS "unit")

    # (b) Compile-check of every HydroCouple header, plus the pin's ABI as a
    #     static_assert. Only with the option ON (the headers are absent
    #     otherwise). An OBJECT library in ALL: if it builds, it passed; if the
    #     headers found are not the pin's ABI, the build fails naming both.
    if(OPENSWMM_WITH_HYDROCOUPLE)
        add_library(openswmm_hydrocouple_header_check OBJECT
            ${CMAKE_CURRENT_SOURCE_DIR}/compile_check/hydrocouple_headers.cpp)
        target_link_libraries(openswmm_hydrocouple_header_check
            PRIVATE HydroCouple::HydroCouple)
        target_compile_definitions(openswmm_hydrocouple_header_check PRIVATE
            OPENSWMM_HYDROCOUPLE_EXPECTED_ABI=${OPENSWMM_HYDROCOUPLE_EXPECTED_ABI})
    endif()
endif()

# ---- Regression tests ----
if(OPENSWMM_BUILD_REGRESSION_TESTS)
    add_subdirectory(regression)
endif()

# Benchmarks are added from root CMakeLists when OPENSWMM_BUILD_BENCHMARKS is ON.
# Do not add_subdirectory(benchmarks) here.

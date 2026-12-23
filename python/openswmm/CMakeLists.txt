# ============================================================================
# openswmm package — top-level Cython extension + subpackage delegation
#
# Builds the root _openswmm stub (if ever re-added) and delegates to:
#   engine/    — new 6.x bindings
#   legacy/    — legacy 5.x solver + output reader
#
# Shared libraries installed via CMake are placed next to each extension:
#   openswmm/engine/libopenswmm.engine.*
#   openswmm/legacy/engine/libopenswmm.legacy.engine.*
#   openswmm/legacy/output/libopenswmm.legacy.output.*
# ============================================================================

add_subdirectory(engine)
# The legacy 5.x libraries are separate images a host does not load in process;
# an external-engine build leaves them and openswmm.legacy's extensions out.
if(NOT OPENSWMM_EXTERNAL_ENGINE)
    add_subdirectory(legacy)
endif()

# ---------------------------------------------------------------------------
# Install shared libraries alongside the Cython extensions so that
# @loader_path / $ORIGIN RPATH entries resolve at runtime.
#
# In pre-built mode the targets are IMPORTED; cmake forbids install(TARGETS)
# on imported targets, so we resolve the path via IMPORTED_LOCATION instead.
# ---------------------------------------------------------------------------
if(NOT OPENSWMM_USE_PREBUILT_ENGINE)
    # On Windows, gather the transitive runtime DLL closure of every engine
    # library into a single RUNTIME_DEPENDENCY_SET so it gets bundled into
    # the wheel alongside the .pyd files.  Without this, `pip install .` on
    # Windows produces a wheel where the engine DLL is present but its
    # dependencies (OpenMP vcomp140.dll, vcpkg-installed runtime libs, etc.)
    # are absent — Python's loader then fails with
    #     "DLL load failed while importing _solver: The specified module
    #      could not be found."
    # The cibuildwheel path uses delvewheel, which performs the same bundling
    # at wheel-repair time; this CMake-level rule mirrors that behaviour for
    # the `pip install .` (no delvewheel) path.
    set(_openswmm_runtime_dep_set "")
    if(WIN32)
        set(_openswmm_runtime_dep_set
            RUNTIME_DEPENDENCY_SET openswmm_runtime_deps)
    endif()

    install(TARGETS openswmm_engine
        ${_openswmm_runtime_dep_set}
        LIBRARY DESTINATION openswmm/engine
        ARCHIVE DESTINATION openswmm/engine
        RUNTIME DESTINATION openswmm/engine
    )
    install(TARGETS openswmm_legacy_engine
        ${_openswmm_runtime_dep_set}
        LIBRARY DESTINATION openswmm/legacy/engine
        ARCHIVE DESTINATION openswmm/legacy/engine
        RUNTIME DESTINATION openswmm/legacy/engine
    )
    install(TARGETS openswmm_legacy_output
        ${_openswmm_runtime_dep_set}
        LIBRARY DESTINATION openswmm/legacy/output
        ARCHIVE DESTINATION openswmm/legacy/output
        RUNTIME DESTINATION openswmm/legacy/output
    )

    if(WIN32)
        install(RUNTIME_DEPENDENCY_SET openswmm_runtime_deps
            DESTINATION openswmm/engine
            # Skip OS-supplied DLLs that ship with every Windows installation
            # (Python loader finds them in System32 anyway, and shipping them
            # into a wheel would conflict with the loaded copies).
            PRE_EXCLUDE_REGEXES
                "api-ms-.*\\.dll"
                "ext-ms-.*\\.dll"
                "[Kk]ernel32\\.dll"
                "[Nn]tdll\\.dll"
                "[Mm]svcrt\\.dll"
                "ucrtbase\\.dll"
                "vcruntime[0-9]+\\.dll"
                "msvcp[0-9]+\\.dll"
                "concrt[0-9]+\\.dll"
                "[Pp]ython[0-9]+\\.dll"
            POST_EXCLUDE_REGEXES
                ".*[Ww]indows[/\\\\][Ss]ystem32.*"
                ".*[Ww]indows[/\\\\][Ss]ys[Ww][Oo][Ww]64.*"
        )
    endif()

    # The engine is added EXCLUDE_FROM_ALL, so its plugin is neither built nor installed here; the other
    # wheels take it from the openswmm-gpu-omp companion. A Metal build (the macOS 26 arm64 wheels) ships
    # the plugin with the Apple GPU worker and its runtime beside the engine, since the plugin starts the
    # worker from its own directory: build the plugin and run its directory's install rules.
    if(OPENSWMM_ENABLE_METAL_FACES)
        set_target_properties(openswmm_gpu_omp PROPERTIES EXCLUDE_FROM_ALL FALSE)
        get_target_property(_openswmm_gpu_dir openswmm_gpu_omp BINARY_DIR)
        install(SCRIPT "${_openswmm_gpu_dir}/cmake_install.cmake")
    elseif(OPENSWMM_GPU_EXTRA_PLUGIN_DIR)
        # Plugins for other backends, built from this project in another build tree with the same
        # compiler and flags (scripts/build_wheel_cuda_plugin.py; the build contract in
        # cmake/GpuContract.cmake). The plugin directory's rule for this variable is among the
        # install rules that do not run here, so the files are installed from here.
        file(TO_CMAKE_PATH "${OPENSWMM_GPU_EXTRA_PLUGIN_DIR}" _openswmm_gpu_extra_dir)
        file(GLOB _openswmm_gpu_extra_files LIST_DIRECTORIES false "${_openswmm_gpu_extra_dir}/*")
        if(NOT _openswmm_gpu_extra_files)
            message(FATAL_ERROR "OPENSWMM_GPU_EXTRA_PLUGIN_DIR holds no files: ${_openswmm_gpu_extra_dir}")
        endif()
        message(STATUS "GPU plugins added to the wheel: ${_openswmm_gpu_extra_files}")
        install(PROGRAMS ${_openswmm_gpu_extra_files}
            DESTINATION "${OPENSWMM_GPU_PLUGIN_INSTALL_DESTINATION}")
    endif()
elseif(OPENSWMM_EXTERNAL_ENGINE)
    # No engine library in the wheel. A marker records the ABI tag the
    # extensions were compiled against, for the host's check and the wheel's
    # local version label.
    file(READ "${OPENSWMM_ENGINE_ABI_MANIFEST}" _openswmm_abi_json)
    string(JSON _openswmm_abi_tag GET "${_openswmm_abi_json}" tag)
    file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/_external_engine.py" CONTENT [=[
"""Marks an external-engine build: openswmm uses the engine its host process loads.

Written by python/openswmm/CMakeLists.txt. The wheel carries no engine library;
ENGINE_ABI_TAG is the ABI tag of the engine the extensions were compiled
against. A host compares it with ``openswmm.engine.abi_tag()``, the tag of the
engine actually loaded.
"""

ENGINE_ABI_TAG = "@_openswmm_abi_tag@"
]=] @ONLY)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/_external_engine.py" DESTINATION openswmm)
else()
    foreach(_entry
        "OpenSWMMEngine::openswmm_engine|openswmm/engine"
        "OpenSWMMEngine::openswmm_legacy_engine|openswmm/legacy/engine"
        "OpenSWMMEngine::openswmm_legacy_output|openswmm/legacy/output"
    )
        string(REPLACE "|" ";" _pair "${_entry}")
        list(GET _pair 0 _tgt)
        list(GET _pair 1 _dest)

        get_target_property(_loc "${_tgt}" IMPORTED_LOCATION)
        if(NOT _loc)
            get_target_property(_loc "${_tgt}" IMPORTED_LOCATION_RELEASE)
        endif()
        if(_loc)
            install(FILES "${_loc}" DESTINATION "${_dest}")
        else()
            message(WARNING "IMPORTED_LOCATION not found for ${_tgt} — dylib missing from wheel")
        endif()

        if(WIN32)
            get_target_property(_imp "${_tgt}" IMPORTED_IMPLIB)
            if(NOT _imp)
                get_target_property(_imp "${_tgt}" IMPORTED_IMPLIB_RELEASE)
            endif()
            if(_imp)
                install(FILES "${_imp}" DESTINATION "${_dest}")
            endif()
        endif()
    endforeach()
endif()

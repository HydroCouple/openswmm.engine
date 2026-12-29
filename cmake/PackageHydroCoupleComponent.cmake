# SPDX-License-Identifier: Apache-2.0
#
# Writes the archive of the HydroCouple components that a release carries beside the engine
# archive. It is for a host that has no engine of its own (HydroCouple Composer) and for the
# HydroCouple Registry, whose readers install a component from one .zip.
#
#   cmake -DBUILD_DIR=<build tree> -DCONFIG=<configuration> -DARCHIVE=<absolute path>.zip
#         [-DSOURCE_DIR=<source tree>] -P cmake/PackageHydroCoupleComponent.cmake
#
# The build tree is installed first and the files are taken from the installed tree, so they are
# the files a release ships. The archive is one flat folder:
#   - the component libraries and the files installed beside them;
#   - the component's manifest as hydrocouple-component.json, the name an installer looks for;
#   - the engine library under the name the components link, and every library of the installed
#     tree that those depend on. A component looks beside itself for the engine first;
#   - engine-abi.json, which names the toolchain the libraries were built with;
#   - LICENSE and NOTICE, when the source tree is given.
# No links and no folders: SWMMVis's installer accepts neither a link nor a deep path.

foreach(_required BUILD_DIR CONFIG ARCHIVE)
    if(NOT DEFINED ${_required})
        message(FATAL_ERROR "PackageHydroCoupleComponent.cmake needs -D${_required}=...")
    endif()
endforeach()
get_filename_component(_work "${ARCHIVE}" DIRECTORY)
set(_prefix "${_work}/installed")
set(_stage "${_work}/files")
file(REMOVE_RECURSE "${_prefix}" "${_stage}" "${ARCHIVE}")
file(MAKE_DIRECTORY "${_stage}")
execute_process(
    COMMAND "${CMAKE_COMMAND}" --install "${BUILD_DIR}" --config "${CONFIG}" --prefix "${_prefix}"
    OUTPUT_FILE "${_work}/install.log" ERROR_FILE "${_work}/install.log"
    COMMAND_ERROR_IS_FATAL ANY)

set(_libraries "")
set(_manifests 0)
file(GLOB _beside "${_prefix}/lib/hydrocouple/components/*")
foreach(_file IN LISTS _beside)
    get_filename_component(_name "${_file}" NAME)
    if(_name MATCHES "\\.hydrocouple-component\\.json$")
        file(COPY_FILE "${_file}" "${_stage}/hydrocouple-component.json")
        math(EXPR _manifests "${_manifests} + 1")
    else()
        file(COPY "${_file}" DESTINATION "${_stage}")
        if(_name MATCHES "\\.(so|dylib|dll)$")
            list(APPEND _libraries "${_file}")
        endif()
    endif()
endforeach()
if(NOT _libraries OR NOT _manifests EQUAL 1)
    message(FATAL_ERROR "${_prefix}/lib/hydrocouple/components must hold the component "
        "libraries and one manifest. Was the build configured with OPENSWMM_WITH_HYDROCOUPLE=ON?")
endif()

if(POLICY CMP0207)
    cmake_policy(SET CMP0207 NEW)
endif()
# A dependency is taken from the installed tree whenever the tree has a file of that name,
# wherever this machine would find it: a build machine also has the copies it built against.
file(GET_RUNTIME_DEPENDENCIES
    MODULES ${_libraries}
    RESOLVED_DEPENDENCIES_VAR _resolved
    UNRESOLVED_DEPENDENCIES_VAR _unresolved
    CONFLICTING_DEPENDENCIES_PREFIX _conflicting
    # Never the dynamic loader, which the Linux engine package carries in bin.
    PRE_EXCLUDE_REGEXES "^ld-linux"
    DIRECTORIES "${_prefix}/bin" "${_prefix}/lib" "${_prefix}/lib64")
set(_engine FALSE)
foreach(_path IN LISTS _resolved _unresolved _conflicting_FILENAMES)
    get_filename_component(_name "${_path}" NAME)
    foreach(_folder bin lib lib64)
        if(EXISTS "${_prefix}/${_folder}/${_name}" AND NOT EXISTS "${_stage}/${_name}")
            file(REAL_PATH "${_prefix}/${_folder}/${_name}" _real)
            file(COPY_FILE "${_real}" "${_stage}/${_name}")
            if(_name MATCHES "openswmm\\.engine")
                set(_engine TRUE)
            endif()
        endif()
    endforeach()
endforeach()
if(NOT _engine)
    message(FATAL_ERROR "The engine library was not found among the components' dependencies.")
endif()

file(COPY "${_prefix}/share/openswmm/engine-abi.json" DESTINATION "${_stage}")
if(DEFINED SOURCE_DIR)
    file(COPY "${SOURCE_DIR}/LICENSE" "${SOURCE_DIR}/NOTICE" DESTINATION "${_stage}")
endif()

file(GLOB _files RELATIVE "${_stage}" "${_stage}/*")
list(SORT _files)
execute_process(
    COMMAND "${CMAKE_COMMAND}" -E tar cf "${ARCHIVE}" --format=zip -- ${_files}
    WORKING_DIRECTORY "${_stage}"
    COMMAND_ERROR_IS_FATAL ANY)
file(REMOVE_RECURSE "${_prefix}")
message(STATUS "HydroCouple component archive: ${ARCHIVE}")
foreach(_file IN LISTS _files)
    message(STATUS "  ${_file}")
endforeach()

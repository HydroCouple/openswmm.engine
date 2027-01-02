# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Caleb Buahin
# @file test_engine_compatibility_key.cmake
# @brief Verify what the stable compatibility key depends on, and what it does not.
# @details Configures the real identity helper, without building the engine, in five trees:
#   first, second   the same source tree in two build folders: one key
#   changed_header  a copy of the public headers with one declaration added: another API piece
#   crlf            a copy of the public headers with CRLF line endings: the same API piece
#   no_surface      the same tree without the 2D module: another API piece
# The toolchain piece is the same in all five. The copies are made under EVIDENCE, so no tracked
# header is touched. Every input, generated manifest and compiler log stays in EVIDENCE for review.
cmake_minimum_required(VERSION 3.21)
if(NOT ENGINE_ROOT OR NOT EVIDENCE)
    message(FATAL_ERROR "ENGINE_ROOT and EVIDENCE are required")
endif()
file(MAKE_DIRECTORY "${EVIDENCE}")

# Configure the fixture against the engine sources in <root> and read back what it published.
function(configure_identity name root surface)
    set(_directory "${EVIDENCE}/${name}")
    file(REMOVE_RECURSE "${_directory}")
    execute_process(COMMAND "${CMAKE_COMMAND}"
        -S "${ENGINE_ROOT}/tests/cmake/engine_abi_fixture" -B "${_directory}"
        "-DENGINE_ROOT=${root}"
        "-DOPENSWMM_BUILD_2D=${surface}" "-DOPENSWMM_WITH_GEOPACKAGE=ON"
        "-DOPENSWMM_WITH_HDF5=ON" "-DOPENSWMM_2D_HDF5_OUTPUT=OFF"
        RESULT_VARIABLE _status OUTPUT_FILE "${EVIDENCE}/${name}.log"
        ERROR_FILE "${EVIDENCE}/${name}.stderr.log")
    if(NOT _status EQUAL 0)
        message(FATAL_ERROR "Fixture ${name} failed; inspect ${EVIDENCE}/${name}.log")
    endif()
    file(READ "${_directory}/engine-abi.json" _manifest)
    foreach(_member key api toolchain)
        string(JSON _value GET "${_manifest}" compatibility ${_member})
        set(${name}_${_member} "${_value}" PARENT_SCOPE)
    endforeach()
    foreach(_member tag apiHeadersSha256 buildSha256)
        string(JSON _value GET "${_manifest}" ${_member})
        set(${name}_${_member} "${_value}" PARENT_SCOPE)
    endforeach()
endfunction()

# Copy what the helper reads from an engine source tree into <root>.
function(copy_engine_sources root)
    file(REMOVE_RECURSE "${root}")
    file(COPY "${ENGINE_ROOT}/cmake/EngineAbi.cmake" "${ENGINE_ROOT}/cmake/openswmm_abi_tag.h.in"
        "${ENGINE_ROOT}/cmake/EngineToolchainProbe.cpp" DESTINATION "${root}/cmake")
    file(COPY "${ENGINE_ROOT}/include/openswmm/engine" "${ENGINE_ROOT}/include/openswmm/plugin_sdk"
        DESTINATION "${root}/include/openswmm")
endfunction()

configure_identity(first "${ENGINE_ROOT}" ON)
configure_identity(second "${ENGINE_ROOT}" ON)

set(_changed "${EVIDENCE}/changed_header_sources")
copy_engine_sources("${_changed}")
file(APPEND "${_changed}/include/openswmm/engine/openswmm_engine.h"
    "\nSWMM_ENGINE_API int swmm_compatibility_key_check_added_function(void);\n")
configure_identity(changed_header "${_changed}" ON)

set(_crlf "${EVIDENCE}/crlf_sources")
copy_engine_sources("${_crlf}")
file(GLOB_RECURSE _headers "${_crlf}/include/*.h" "${_crlf}/include/*.hpp")
foreach(_header IN LISTS _headers)
    file(READ "${_header}" _text)
    string(REPLACE "\r\n" "\n" _text "${_text}")
    string(REPLACE "\n" "\r\n" _text "${_text}")
    file(WRITE "${_header}" "${_text}")
endforeach()
configure_identity(crlf "${_crlf}" ON)

configure_identity(no_surface "${ENGINE_ROOT}" OFF)

if(NOT "${first_key}" STREQUAL "${second_key}")
    message(FATAL_ERROR "Two build folders of one tree must publish one compatibility key:\n"
        "  ${first_key}\n  ${second_key}")
endif()
foreach(_name first second changed_header crlf no_surface)
    if(NOT "${${_name}_key}" STREQUAL "${${_name}_api}:${${_name}_toolchain}")
        message(FATAL_ERROR "${_name}: the key must be the API piece, a colon, the toolchain piece")
    endif()
    if(NOT "${${_name}_api}" MATCHES "^openswmm-engine-compat/1:[0-9a-f]+$" OR
       NOT "${${_name}_toolchain}" MATCHES "^[a-z0-9_.+-]+$")
        message(FATAL_ERROR "${_name}: unexpected form: ${${_name}_key}")
    endif()
    string(FIND "${${_name}_key}" "${${_name}_buildSha256}" _at)
    if(NOT _at EQUAL -1)
        message(FATAL_ERROR "${_name}: the compatibility key must not hold the per-build hash")
    endif()
    if(NOT "${${_name}_toolchain}" STREQUAL "${first_toolchain}")
        message(FATAL_ERROR "${_name}: one toolchain must give one toolchain piece")
    endif()
    if(NOT "${${_name}_tag}" STREQUAL
       "openswmm-engine-abi/1:${${_name}_apiHeadersSha256}:${${_name}_buildSha256}")
        message(FATAL_ERROR "${_name}: the engine ABI tag changed its form")
    endif()
endforeach()
if("${changed_header_api}" STREQUAL "${first_api}")
    message(FATAL_ERROR "A changed public header must change the API piece")
endif()
if("${no_surface_api}" STREQUAL "${first_api}")
    message(FATAL_ERROR "Leaving out the 2D module must change the API piece")
endif()
if(NOT "${crlf_api}" STREQUAL "${first_api}")
    message(FATAL_ERROR "Line endings must not change the API piece:\n"
        "  ${first_api}\n  ${crlf_api}")
endif()

set(_report "{\n  \"ok\": true")
foreach(_name first second changed_header crlf no_surface)
    string(APPEND _report ",\n  \"${_name}\": {\"key\": \"${${_name}_key}\", "
        "\"apiHeadersSha256\": \"${${_name}_apiHeadersSha256}\", "
        "\"buildSha256\": \"${${_name}_buildSha256}\"}")
endforeach()
file(WRITE "${EVIDENCE}/verification.json" "${_report}\n}\n")
message(STATUS "Engine compatibility key checks passed; evidence: ${EVIDENCE}")

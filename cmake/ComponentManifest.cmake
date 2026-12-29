# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Caleb Buahin
# Write a HydroCouple component manifest for a component this build provides.
#
# The HydroCouple Registry (https://github.com/HydroCouple/hydrocouple.registry) lists a
# component from the manifest attached to its repository's release. The file is written here,
# at configure time, so nothing has to be loaded to describe the component.
# Schema: hydrocouple.component/1 (schema/component-1.schema.json in the registry).
#
#   openswmm_write_component_manifest(
#       ID <reverse-domain id>  CAPTION <text>  DESCRIPTION <text>  VERSION <text>
#       VENDOR <text>  LICENSE <SPDX expression>  KIND <part kind>
#       [URL <https address>]  [CITATION <https address>])
#
# Written to  ${PROJECT_BINARY_DIR}/component-manifests/<id>.hydrocouple-component.json
# Installed to ${CMAKE_INSTALL_DATADIR}/openswmm/component-manifests
# (Not "components": the HydroCouple component libraries are built into that folder.)
#
# The values must equal what the component reports about itself at run time
# (IPluginComponentInfo). tests/unit/engine/test_component_manifests.cpp checks that.
# No compatibility key is written: these plugins are compiled into the engine library. A component
# built as its own library would carry the API piece of the engine's compatibility key
# (cmake/EngineAbi.cmake) as "compatibility": {"engineApi": ...} of its part.

# Quote a CMake string as a JSON string.
function(_openswmm_json_string out value)
    string(REPLACE "\\" "\\\\" value "${value}")
    string(REPLACE "\"" "\\\"" value "${value}")
    string(REPLACE "\n" "\\n" value "${value}")
    string(REPLACE "\t" "\\t" value "${value}")
    set(${out} "\"${value}\"" PARENT_SCOPE)
endfunction()

function(openswmm_write_component_manifest)
    set(_required ID CAPTION DESCRIPTION VERSION VENDOR LICENSE KIND)
    cmake_parse_arguments(PARSE_ARGV 0 _arg "" "${_required};URL;CITATION" "")
    foreach(_name IN LISTS _required)
        if("${_arg_${_name}}" STREQUAL "")
            message(FATAL_ERROR "openswmm_write_component_manifest: ${_name} is required")
        endif()
    endforeach()
    if(_arg_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR
            "openswmm_write_component_manifest: unknown arguments: ${_arg_UNPARSED_ARGUMENTS}")
    endif()

    set(_json "{\n  \"schema\": \"hydrocouple.component/1\"")
    foreach(_pair "id;ID" "caption;CAPTION" "description;DESCRIPTION" "version;VERSION"
                  "vendor;VENDOR" "license;LICENSE" "url;URL" "citation;CITATION")
        list(GET _pair 0 _key)
        list(GET _pair 1 _name)
        if(NOT "${_arg_${_name}}" STREQUAL "")
            _openswmm_json_string(_value "${_arg_${_name}}")
            string(APPEND _json ",\n  \"${_key}\": ${_value}")
        endif()
    endforeach()
    _openswmm_json_string(_kind "${_arg_KIND}")
    string(APPEND _json ",\n  \"parts\": [\n    {\n      \"kind\": ${_kind}\n    }\n  ]\n}\n")

    # Refuse to write text that is not JSON.
    string(JSON _read ERROR_VARIABLE _error GET "${_json}" id)
    if(_error OR NOT _read STREQUAL _arg_ID)
        message(FATAL_ERROR
            "openswmm_write_component_manifest: ${_arg_ID}: the manifest is not valid JSON: ${_error}")
    endif()

    set(_file "${PROJECT_BINARY_DIR}/component-manifests/${_arg_ID}.hydrocouple-component.json")
    file(WRITE "${_file}" "${_json}")
    install(FILES "${_file}" DESTINATION "${CMAKE_INSTALL_DATADIR}/openswmm/component-manifests")
endfunction()

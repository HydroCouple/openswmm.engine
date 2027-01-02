# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Caleb Buahin
# Generate the engine-owned ABI identity from the exact public headers, build ABI and features.
# Header edits trigger reconfiguration; private implementation edits do not change this identity.
# The same step publishes the stable compatibility key, which leaves out the compiler's version.

# Name this build's toolchain for the compatibility key: what two builds must share before a C++
# interface (virtual calls, std::string, std::vector) may cross a shared-library boundary.
#   platform       object format, loader and system calling convention
#   processor      instruction set and register calling convention
#   pointer bits   an ILP32 data model shares its processor's name (x32, arm64_32)
#   C++ ABI        name mangling, class and vtable layout, exceptions: "itanium" for GCC, Clang and
#                  Apple Clang, whose releases all keep it; "msvc14" for the Microsoft toolsets
#                  v140 to v145 (compilers 19.x), which Microsoft keeps binary compatible
#   C++ library    layout of the standard types an interface passes: libc++ with its ABI version,
#                  libstdc++ with its std::string layout. With the Microsoft ABI it is the runtime
#                  library (/MD, /MDd, /MT, /MTd), which also decides the heap
#   C library      Linux only: a library linked against glibc does not load under musl
# The compiler's own version is left out on purpose. A patch release changes none of the above,
# and it is what makes OPENSWMM_ENGINE_ABI_TAG differ between two builds of the same headers.
#
# <out>          the piece without the Microsoft runtime library, which openswmm_abi_tag.h asks
#                the compiler for, since a multi-configuration build tree holds more than one
# <out_runtime>  that runtime library as far as the configure step knows it, for engine-abi.json:
#                CMAKE_MSVC_RUNTIME_LIBRARY, and the debug runtime when CMAKE_BUILD_TYPE is Debug
function(_openswmm_engine_toolchain out out_runtime)
    get_filename_component(_root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.." ABSOLUTE)
    # Platform and processor take the HydroCouple Registry's names where it has one.
    string(TOLOWER "${CMAKE_SYSTEM_NAME}" _platform)
    if(_platform STREQUAL "darwin")
        set(_platform "macos")
    endif()
    if(MSVC OR "${CMAKE_CXX_SIMULATE_ID}" STREQUAL "MSVC")
        set(_microsoft TRUE)
    else()
        set(_microsoft FALSE)
    endif()
    if(APPLE AND CMAKE_OSX_ARCHITECTURES)
        set(_names ${CMAKE_OSX_ARCHITECTURES})
    elseif(_microsoft AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID)
        # CMAKE_SYSTEM_PROCESSOR is the build machine's here, not the target's.
        set(_names "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}")
    else()
        set(_names "${CMAKE_SYSTEM_PROCESSOR}")
    endif()
    set(_processors "")
    foreach(_name IN LISTS _names)
        string(TOLOWER "${_name}" _name)
        if(_name MATCHES "^(x64|amd64)$")
            set(_name "x86_64")
        elseif(_name STREQUAL "aarch64")
            set(_name "arm64")
        endif()
        list(APPEND _processors "${_name}")
    endforeach()
    list(REMOVE_DUPLICATES _processors)
    list(SORT _processors)
    list(JOIN _processors "+" _processor)
    set(_bits "")
    if(CMAKE_SIZEOF_VOID_P)
        math(EXPR _bits "8 * ${CMAKE_SIZEOF_VOID_P}")
    endif()

    set(_runtime "")
    if(_microsoft)
        if(MSVC_VERSION GREATER_EQUAL 1900 AND MSVC_VERSION LESS 2000)
            set(_library "msvc14")
        else()
            set(_library "msvc.${MSVC_VERSION}")
        endif()
        # Unset means CMake's default, MultiThreaded$<$<CONFIG:Debug>:Debug>DLL.
        if("${CMAKE_MSVC_RUNTIME_LIBRARY}" STREQUAL "" OR "${CMAKE_MSVC_RUNTIME_LIBRARY}" MATCHES "DLL")
            set(_runtime "-md")
        else()
            set(_runtime "-mt")
        endif()
        string(TOUPPER "${CMAKE_BUILD_TYPE}" _configuration)
        if("${CMAKE_MSVC_RUNTIME_LIBRARY}" MATCHES "^MultiThreadedDebug(DLL)?$")
            string(APPEND _runtime "d")
        elseif(NOT "${CMAKE_MSVC_RUNTIME_LIBRARY}" MATCHES "^MultiThreaded(DLL)?$"
               AND _configuration STREQUAL "DEBUG")
            string(APPEND _runtime "d")
        endif()
    else()
        # Compile cmake/EngineToolchainProbe.cpp and read what it found from the object file. A
        # static library needs no link step, and an object compiled for link-time optimization
        # holds no readable text.
        set(_probe "${_root}/cmake/EngineToolchainProbe.cpp")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_probe}")
        set(_object "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/openswmm_toolchain_probe.a")
        file(REMOVE "${_object}")
        set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
        try_compile(OPENSWMM_TOOLCHAIN_PROBE_COMPILED
            "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/openswmm_toolchain_probe"
            SOURCES "${_probe}"
            COMPILE_DEFINITIONS -fno-lto
            OUTPUT_VARIABLE _log
            COPY_FILE "${_object}" COPY_FILE_ERROR _copy_error)
        set(_found "")
        if(EXISTS "${_object}")
            file(STRINGS "${_object}" _found REGEX "OPENSWMM-PROBE:")
        endif()
        if("${_found}" MATCHES "OPENSWMM-PROBE:cxx-library\\[([^]]+)\\]")
            set(_library "itanium-${CMAKE_MATCH_1}")
            if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
                # musl defines no macro of its own: a Linux C library that is not glibc is
                # taken to be musl, the other one the wheels are built for.
                if("${_found}" MATCHES "OPENSWMM-PROBE:c-library\\[glibc\\]")
                    string(APPEND _library "-glibc")
                else()
                    string(APPEND _library "-musl")
                endif()
            endif()
        else()
            # Name the exact compiler instead, so the key can only match the same toolchain.
            string(TOLOWER "itanium-unidentified.${CMAKE_CXX_COMPILER_ID}.${CMAKE_CXX_COMPILER_VERSION}"
                _library)
            message(WARNING "The C++ library of this toolchain could not be identified, so the "
                "OpenSWMM compatibility key names the compiler version in its place and fits no "
                "other toolchain.\n${_copy_error}\n${_log}")
        endif()
    endif()
    string(REGEX REPLACE "[^a-z0-9_.+-]" "_" _toolchain
        "${_platform}-${_processor}-${_bits}-${_library}")
    set(${out} "${_toolchain}" PARENT_SCOPE)
    set(${out_runtime} "${_runtime}" PARENT_SCOPE)
endfunction()

function(openswmm_configure_engine_abi)
    get_filename_component(_root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.." ABSOLUTE)
    file(GLOB _headers CONFIGURE_DEPENDS "${_root}/include/openswmm/engine/*.h")
    list(FILTER _headers EXCLUDE REGEX "openswmm_(engine_impl|engine_internal|engine_export|abi_tag)[.]h$")
    file(GLOB_RECURSE _sdk_headers CONFIGURE_DEPENDS "${_root}/include/openswmm/plugin_sdk/*.hpp"
                                                   "${_root}/include/openswmm/plugin_sdk/*.h")
    list(APPEND _headers ${_sdk_headers})
    list(SORT _headers)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_headers})
    set(_api "")
    set(_api_text "")
    foreach(_header IN LISTS _headers)
        file(RELATIVE_PATH _name "${_root}/include" "${_header}")
        file(SHA256 "${_header}" _hash)
        string(APPEND _api "${_name}\n${_hash}\n")
        # The compatibility key reads the same headers as text with LF line endings, so a
        # checkout that converts them (core.autocrlf on Windows) still names the same API.
        file(READ "${_header}" _text)
        string(REPLACE "\r\n" "\n" _text "${_text}")
        string(SHA256 _hash "${_text}")
        string(APPEND _api_text "${_name}\n${_hash}\n")
    endforeach()
    string(SHA256 OPENSWMM_ABI_API_SHA256 "${_api}")
    # Public headers are an inventory of every supported module. Their text alone cannot
    # distinguish a binary that omits optional exported APIs (notably 2D and GeoPackage).
    # Canonical booleans also make equivalent CMake spellings (ON/TRUE/1) identical.
    foreach(_feature OPENSWMM_BUILD_2D OPENSWMM_WITH_GEOPACKAGE OPENSWMM_WITH_HDF5)
        if(${_feature})
            set(_${_feature} true)
        else()
            set(_${_feature} false)
        endif()
    endforeach()
    if(OPENSWMM_BUILD_2D AND OPENSWMM_2D_HDF5_OUTPUT)
        set(_surface_hdf5 true)
    else()
        set(_surface_hdf5 false)
    endif()
    set(_features "{\"surface2d\":${_OPENSWMM_BUILD_2D},\"geopackage\":${_OPENSWMM_WITH_GEOPACKAGE},\"hdf5Model\":${_OPENSWMM_WITH_HDF5},\"surfaceHdf5\":${_surface_hdf5}}")
    string(REPLACE ";" "+" _arch "${CMAKE_OSX_ARCHITECTURES}")
    set(_build "${CMAKE_CXX_COMPILER_ID};${CMAKE_CXX_COMPILER_VERSION};${CMAKE_SIZEOF_VOID_P};${CMAKE_SYSTEM_NAME};${CMAKE_SYSTEM_PROCESSOR};${_arch};${_features}")
    string(SHA256 _build_hash "${_build}")
    set(OPENSWMM_ENGINE_ABI_TAG "openswmm-engine-abi/1:${OPENSWMM_ABI_API_SHA256}:${_build_hash}")
    # Stable compatibility key: the API piece, a colon, the toolchain piece. Two builds of the
    # same headers and modules share the API piece on every platform, and two builds with one
    # toolchain share the toolchain piece whatever the compiler's patch version.
    string(SHA256 _compatibility_api "openswmm-engine-compat/1\n${_api_text}${_features}")
    set(OPENSWMM_ENGINE_COMPATIBILITY_API "openswmm-engine-compat/1:${_compatibility_api}")
    _openswmm_engine_toolchain(OPENSWMM_ENGINE_COMPATIBILITY_TOOLCHAIN_BASE _runtime)
    set(_toolchain "${OPENSWMM_ENGINE_COMPATIBILITY_TOOLCHAIN_BASE}${_runtime}")
    set(_compatibility "{\"key\":\"${OPENSWMM_ENGINE_COMPATIBILITY_API}:${_toolchain}\",\"api\":\"${OPENSWMM_ENGINE_COMPATIBILITY_API}\",\"toolchain\":\"${_toolchain}\"}")
    configure_file("${_root}/cmake/openswmm_abi_tag.h.in"
        "${CMAKE_CURRENT_BINARY_DIR}/openswmm_abi_tag.h" @ONLY)
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/engine-abi.json"
        "{\"schema\":1,\"tag\":\"${OPENSWMM_ENGINE_ABI_TAG}\",\"apiHeadersSha256\":\"${OPENSWMM_ABI_API_SHA256}\",\"buildSha256\":\"${_build_hash}\",\"features\":${_features},\"compatibility\":${_compatibility}}\n")
    set(OPENSWMM_ENGINE_ABI_MANIFEST "${CMAKE_CURRENT_BINARY_DIR}/engine-abi.json"
        CACHE INTERNAL "Engine-owned ABI manifest for native/Python consumers" FORCE)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/openswmm_abi_tag.h"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/openswmm/engine")
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/engine-abi.json"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/openswmm")
endfunction()

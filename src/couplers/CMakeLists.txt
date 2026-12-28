# SPDX-License-Identifier: Apache-2.0
find_package(nlohmann_json CONFIG REQUIRED)
add_library(openswmm_model_component MODULE OpenSWMMModelComponent.cpp)
target_link_libraries(openswmm_model_component PRIVATE openswmm::engine HydroCouple::HydroCouple nlohmann_json::nlohmann_json)
set_target_properties(openswmm_model_component PROPERTIES
    CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/components")
install(TARGETS openswmm_model_component LIBRARY DESTINATION lib/hydrocouple/components)
# Composer reads <component_info_id>.workflow.json beside the plugin for the guided workflow
# (Model file, Outfall mapping on the receiving mesh, Exchange schedule, Run).
configure_file(org.hydrocouple.openswmm.model.workflow.json
    "${CMAKE_BINARY_DIR}/components/org.hydrocouple.openswmm.model.workflow.json" COPYONLY)
install(FILES org.hydrocouple.openswmm.model.workflow.json DESTINATION lib/hydrocouple/components)
# A multi-configuration generator (the Windows presets) builds each plugin into
# components/<configuration>, so the files that must sit beside a plugin are copied there too.
get_property(_components_per_configuration GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(_components_per_configuration)
    add_custom_command(TARGET openswmm_model_component POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_BINARY_DIR}/components/org.hydrocouple.openswmm.model.workflow.json"
            "$<TARGET_FILE_DIR:openswmm_model_component>")
endif()

# Generic component; the existing FVQual module remains independently available.
add_library(openswmm_engine_component MODULE OpenSWMMEngineComponent.cpp)
if(OPENSWMM_BUILD_2D AND OPENSWMM_2D_HDF5_OUTPUT)
    target_compile_definitions(openswmm_engine_component PRIVATE OPENSWMM_COMPONENT_2D_RESULTS=1)
endif()
target_link_libraries(openswmm_engine_component PRIVATE openswmm::engine HydroCouple::HydroCouple nlohmann_json::nlohmann_json)
set_target_properties(openswmm_engine_component PROPERTIES
    CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/components")
install(TARGETS openswmm_engine_component LIBRARY DESTINATION lib/hydrocouple/components)
# The HydroCouple Registry lists this component from the manifest a release carries. It is written
# beside the library. The text is repeated from OpenSWMMEngineInfo, and
# test_engine_hydrocouple_component_manifest fails when the manifest and the built library differ.
# hydrocoupleAbi and hydrocoupleInterfaceAbi are the two parts of the library's HydroCouple stamp
# that do not depend on the toolchain; each downloadable file names its own toolchain.
include(${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/ComponentManifest.cmake)
file(READ "${OPENSWMM_ENGINE_ABI_MANIFEST}" _engine_abi)
string(JSON _engine_api GET "${_engine_abi}" compatibility api)
openswmm_write_component_manifest(
    ID "org.hydrocouple.openswmm.engine"
    CAPTION "OpenSWMM engine"
    DESCRIPTION "Runs an OpenSWMM model as a HydroCouple component on the CPU: the 1D drainage network, 2D surface water and mesh groundwater. One instance can run a whole model, or two instances can run the network and the surface as coupled components. Outfall discharge can be passed to other components. A coupled run cannot be checkpointed."
    VERSION "${OPENSWMM_FULL_VERSION}" VENDOR "HydroCouple" LICENSE "Apache-2.0"
    KIND "model-component"
    URL "https://hydrocouple.org"
    CITATION "https://github.com/HydroCouple/openswmm.engine/blob/develop/CITATION.cff"
    CAPABILITIES complete_model network_only split_network integrated2d
    COMPATIBILITY "hydrocoupleAbi=2" "hydrocoupleInterfaceAbi=5" "engineApi=${_engine_api}"
    INPUTS "node-surface-water-exchange@point"
    OUTPUTS "outfall-discharge@point" "node-surface-water-exchange@point"
    DIRECTORY "${CMAKE_BINARY_DIR}/components"
    INSTALL_DESTINATION lib/hydrocouple/components)
if(_components_per_configuration)
    add_custom_command(TARGET openswmm_engine_component POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_BINARY_DIR}/components/org.hydrocouple.openswmm.engine.hydrocouple-component.json"
            "$<TARGET_FILE_DIR:openswmm_engine_component>")
endif()

# Optional collective service contract; no HydroCoupleSDK dependency.
install(FILES "${PROJECT_SOURCE_DIR}/include/openswmm/components/openswmm_component_recovery.h"
    DESTINATION include/openswmm/components)

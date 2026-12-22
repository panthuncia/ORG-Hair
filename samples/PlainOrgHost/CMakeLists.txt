# HairPlainOrgHost: the hair module on plain OpenRenderGraph, ORGModuleServices and BasicRHI, with no BasicRenderer header
# or library (main.cpp). It needs ORGModuleServices' pipeline service (ORGModuleServices::ModulePipelines: DXC and the
# named-slot scanner); without it the sample is left out.
if(NOT WIN32 OR NOT TARGET ORGModuleServices::ModulePipelines)
    message(STATUS "HairPlainOrgHost: left out (needs Windows and ORGModuleServices::ModulePipelines)")
    return()
endif()

if(NOT TARGET nlohmann_json::nlohmann_json)
    find_package(nlohmann_json CONFIG REQUIRED)
endif()

add_executable(HairPlainOrgHost main.cpp)
target_compile_features(HairPlainOrgHost PRIVATE cxx_std_20)
target_compile_definitions(HairPlainOrgHost PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
if(MSVC)
    target_compile_options(HairPlainOrgHost PRIVATE /utf-8 /bigobj)
endif()
target_link_libraries(HairPlainOrgHost PRIVATE
    HairModule
    ORGModuleServices::ModulePipelines
    ORGModuleServices::ORGModuleServices
    OpenRenderGraph::OpenRenderGraph
    BasicRHI::BasicRHI
    nlohmann_json::nlohmann_json)

org_module_device_executable(HairPlainOrgHost)
if(ORG_MODULE_AGILITY_SDK_HairPlainOrgHost)
    target_compile_definitions(HairPlainOrgHost PRIVATE HAIR_PLAIN_ORG_HOST_AGILITY_SDK=1)
endif()

# The shaders: hair's (with its fallback interfaces) under HairShaders/, the host's own under PlainOrgHostShaders/.
hair_stage_module_shaders(HairPlainOrgHost "$<TARGET_FILE_DIR:HairPlainOrgHost>/HairShaders")
add_custom_command(TARGET HairPlainOrgHost POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:HairPlainOrgHost>/PlainOrgHostShaders"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/shaders/plainOrgHost.hlsl"
        "$<TARGET_FILE_DIR:HairPlainOrgHost>/PlainOrgHostShaders"
    VERBATIM)

# Skipped (77) without a hardware adapter with mesh shaders and wave operations, or without DXC. --write-golden rewrites
# golden.json from a run.
add_test(NAME HairPlainOrgHost COMMAND HairPlainOrgHost --golden "${CMAKE_CURRENT_SOURCE_DIR}/golden.json")
set_tests_properties(HairPlainOrgHost PROPERTIES SKIP_RETURN_CODE 77)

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
    nlohmann_json::nlohmann_json
    d3d12 dxgi)

# The runtime files BasicRenderer ships beside BasicRHI: DXC (the pipeline service compiles at run time), the Agility SDK and
# the PIX runtime, as OpenRenderGraph's GPU tests take them.
get_target_property(_hairHostRhi BasicRHI::BasicRHI ALIASED_TARGET)
if(NOT _hairHostRhi)
    set(_hairHostRhi BasicRHI::BasicRHI)
endif()
get_target_property(_hairHostRhiDir ${_hairHostRhi} SOURCE_DIR)
get_filename_component(_hairHostRuntime "${_hairHostRhiDir}/../BasicRenderer" ABSOLUTE)
if(BASICRHI_ENABLE_STREAMLINE AND EXISTS "${_hairHostRhiDir}/tests/StreamlineStubs.cpp")
    target_sources(HairPlainOrgHost PRIVATE "${_hairHostRhiDir}/tests/StreamlineStubs.cpp")
    if(TARGET Streamline::headers)
        target_link_libraries(HairPlainOrgHost PRIVATE Streamline::headers)
    endif()
endif()
if(TARGET Pix::headers)
    find_library(HAIR_PLAIN_ORG_HOST_PIX_RUNTIME NAMES WinPixEventRuntime HINTS "${_hairHostRuntime}")
    if(HAIR_PLAIN_ORG_HOST_PIX_RUNTIME)
        target_link_libraries(HairPlainOrgHost PRIVATE "${HAIR_PLAIN_ORG_HOST_PIX_RUNTIME}")
    endif()
endif()
foreach(_hairHostDll WinPixEventRuntime.dll dxcompiler.dll dxil.dll)
    if(EXISTS "${_hairHostRuntime}/${_hairHostDll}")
        add_custom_command(TARGET HairPlainOrgHost POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_hairHostRuntime}/${_hairHostDll}" "$<TARGET_FILE_DIR:HairPlainOrgHost>"
            VERBATIM)
    endif()
endforeach()
# The DLLs of imported libraries it links (a shared oneTBB, through ORGModuleServices), if any.
add_custom_command(TARGET HairPlainOrgHost POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E $<IF:$<BOOL:$<TARGET_RUNTIME_DLLS:HairPlainOrgHost>>,copy_if_different,true> $<TARGET_RUNTIME_DLLS:HairPlainOrgHost> "$<TARGET_FILE_DIR:HairPlainOrgHost>"
    COMMAND_EXPAND_LISTS
    VERBATIM)
if(EXISTS "${_hairHostRuntime}/D3D/D3D12Core.dll")
    target_compile_definitions(HairPlainOrgHost PRIVATE HAIR_PLAIN_ORG_HOST_AGILITY_SDK=1)
    add_custom_command(TARGET HairPlainOrgHost POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_directory "${_hairHostRuntime}/D3D" "$<TARGET_FILE_DIR:HairPlainOrgHost>/D3D"
        VERBATIM)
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

# The hair module: HairCore (groom import, CPU solvers), HairModule (the ORG module: runtime, frame graph extension, commands)
# and its shaders. This directory is the root of the ORGHair repository: it builds as a subdirectory of a host
# (BasicRenderer adds it, and binds hair in its own BasicRenderer/src/Integrations/Hair/) or on its own against OpenRenderGraph and
# ORGModuleServices. Nothing here may include a host's headers; HairModuleBoundaryAudit enforces that.
cmake_minimum_required(VERSION 3.25)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(ORGHair LANGUAGES C CXX)
    enable_testing()
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    # Standalone, the module's dependencies come from source trees (the repository's submodules by default).
    set(ORGHAIR_OPENRENDERGRAPH_DIR "${CMAKE_CURRENT_LIST_DIR}/external/OpenRenderGraph" CACHE PATH "OpenRenderGraph source tree")
    set(ORGHAIR_MODULE_SERVICES_DIR "${CMAKE_CURRENT_LIST_DIR}/external/ORGModuleServices" CACHE PATH "ORGModuleServices source tree")
    find_package(nlohmann_json CONFIG REQUIRED)
    if(NOT TARGET OpenRenderGraph::OpenRenderGraph)
        add_subdirectory("${ORGHAIR_OPENRENDERGRAPH_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/_deps/OpenRenderGraph")
    endif()
    if(NOT TARGET ORGModuleServices::ORGModuleServices)
        add_subdirectory("${ORGHAIR_MODULE_SERVICES_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/_deps/ORGModuleServices")
    endif()
    set(ORG_MODULE_SERVICES_SHADER_DIR "${ORGHAIR_MODULE_SERVICES_DIR}/shaders")
endif()

# Alembic (and its Imath) is used only by HairCore's groom importer.
find_package(Alembic CONFIG REQUIRED)
if(COMMAND basicrenderer_use_release_library_for_debug)
    basicrenderer_use_release_library_for_debug(Alembic::Alembic)
    basicrenderer_use_release_library_for_debug(Imath::Imath)
endif()

add_library(HairCore STATIC
    include/ORGHair/AlembicGroomReader.h
    include/ORGHair/GroomBuilder.h
    include/ORGHair/GroomFile.h
    include/ORGHair/GroomRig.h
    include/ORGHair/GroomSource.h
    include/ORGHair/GroomVariation.h
    include/ORGHair/HairAirShared.h
    include/ORGHair/HairBendRowShared.h
    include/ORGHair/HairBsdfShared.h
    include/ORGHair/HairContactCpu.h
    include/ORGHair/HairContactShared.h
    include/ORGHair/HairCosseratShared.h
    include/ORGHair/HairDragShared.h
    include/ORGHair/HairFastCpu.h
    include/ORGHair/HairFileReader.h
    include/ORGHair/HairGridShared.h
    include/ORGHair/HairScatterShared.h
    include/ORGHair/HairVolumeShared.h
    include/ORGHair/HairGPUTypes.h
    include/ORGHair/HairInterpShared.h
    include/ORGHair/HairLod.h
    include/ORGHair/HairLodShared.h
    include/ORGHair/HairMath.h
    include/ORGHair/HairMeshField.h
    include/ORGHair/HairMeshFieldShared.h
    include/ORGHair/HairRod.h
    include/ORGHair/HairRodCpu.h
    include/ORGHair/HairRodShared.h
    include/ORGHair/ProceduralGroom.h
    src/AlembicGroomReader.cpp
    src/GroomBuilder.cpp
    src/GroomFile.cpp
    src/GroomRig.cpp
    src/GroomSource.cpp
    src/GroomVariation.cpp
    src/HairFileReader.cpp
    src/HairMeshField.cpp
    src/HairRod.cpp
    src/HairFastRest.cpp
    src/HairRodInverse.cpp
    src/ProceduralGroom.cpp)
add_library(ORGHair::HairCore ALIAS HairCore)
target_compile_features(HairCore PUBLIC cxx_std_20)
target_include_directories(HairCore PUBLIC "${CMAKE_CURRENT_LIST_DIR}/include")
# Step S7: the rig sidecar is JSON.
target_link_libraries(HairCore PRIVATE Alembic::Alembic nlohmann_json::nlohmann_json)

# The tests link Alembic themselves to write the archives they import.
add_executable(HairCoreTests
    tests/AlembicGroomTests.cpp
    tests/GroomBuilderTests.cpp
    tests/HairBsdfTests.cpp
    tests/HairContactTests.cpp
    tests/HairCoreTests.cpp
    tests/HairCosseratCpu.h
    tests/HairCosseratTests.cpp
    tests/HairDragTests.cpp
    tests/HairFastTests.cpp
    tests/HairGridTests.cpp
    tests/HairInterpTests.cpp
    tests/HairMeshFieldTests.cpp
    tests/HairRodContactTests.cpp
    tests/HairRodCpu.h
    tests/HairRodFramesTests.cpp
    tests/HairRodLingerTests.cpp
    tests/HairRodPhysicsTests.cpp
    tests/HairRodRestTests.cpp
    tests/HairRodStretchTests.cpp
    tests/HairRodTests.cpp
    tests/HairScatterTests.cpp
    tests/HairTieTests.cpp
    tests/HairVariationTests.cpp)
target_link_libraries(HairCoreTests PRIVATE HairCore Alembic::Alembic)
# One ctest test per group (HairCoreTests --group <name>), each its own process, so ctest -j runs them in parallel: the CPU
# simulations are single-threaded. HairCoreTests.List fails when this list and the executable's (tests/HairCoreTests.cpp,
# kGroups) disagree.
set(HAIR_CORE_TEST_GROUPS
    Core
    GroomBuilder
    AlembicGroom
    Bsdf
    Scatter
    Grid
    Variation
    Tie
    MeshField
    Interp
    Drag
    Contact
    Rod
    RodPhysics
    RodContact
    Cosserat
    RodRest
    RodLinger
    RodStretch
    RodFriction
    RodFrames
    Fast)
string(REPLACE ";" "," _hair_test_groups "${HAIR_CORE_TEST_GROUPS}")
add_test(NAME HairCoreTests.List COMMAND HairCoreTests --check-list "${_hair_test_groups}")
set(_hair_core_tests HairCoreTests.List)
foreach(_group IN LISTS HAIR_CORE_TEST_GROUPS)
    add_test(NAME HairCoreTests.${_group} COMMAND HairCoreTests --group ${_group})
    list(APPEND _hair_core_tests HairCoreTests.${_group})
endforeach()
set_tests_properties(${_hair_core_tests} PROPERTIES LABELS Hair)

# Standalone distributed-load experiment. Build explicitly to compare integrators on the same guides.
add_executable(HairLoadProbe EXCLUDE_FROM_ALL tools/HairLoadProbe.cpp)
target_link_libraries(HairLoadProbe PRIVATE HairCore)

# Step S4f: the CPU groom validation tool (docs/hair.md, "`HairGroomCheck`").
add_executable(HairGroomCheck tools/HairGroomCheck.cpp)
target_link_libraries(HairGroomCheck PRIVATE HairCore)

# The module: runtime, frame graph extension and control commands. It reaches its host only through OpenRenderGraph
# (IRenderGraphExtension, ModuleBindings) and ORGModuleServices (org::modules services, shader interfaces), and the scene
# through IHairSceneSource (include/ORGHair/HairSceneSource.h).
add_library(HairModule STATIC
    include/ORGHair/HairCommands.h
    include/ORGHair/HairExtension.h
    include/ORGHair/HairFallbackInterfaces.h
    include/ORGHair/HairRuntime.h
    include/ORGHair/HairRuntimeGPUTypes.h
    include/ORGHair/HairSceneSource.h
    src/HairCommands.cpp
    src/HairExtension.cpp
    src/HairFallbackInterfaces.cpp
    src/HairGpuBuffers.h
    src/HairRuntime.cpp)
add_library(ORGHair::HairModule ALIAS HairModule)
target_compile_features(HairModule PUBLIC cxx_std_20)
target_include_directories(HairModule PRIVATE "${CMAKE_CURRENT_LIST_DIR}/src")
target_link_libraries(HairModule PUBLIC HairCore ORGModuleServices::ORGModuleServices OpenRenderGraph::OpenRenderGraph)


# The shaders are compiled at run time by the host, from a directory it chooses:
#   <dir>/            the module's shaders (shaders/*.hlsl, *.hlsli)
#   <dir>/ORGHair/    the C++/HLSL headers they share with the module (include/ORGHair/*Shared.h, GPU types)
#   <dir>/interfaces/ the shader interfaces hair includes (org::modules::IShaderInterfaceService), as the module documents them
#   <dir>/fallback/   the module's own implementations of them, for hosts that have nothing better (HairFallbackInterfaces.h)
#   <dir>/ORGModuleServices/Modules/  the OMS module ABI headers the shaders include
# A host provides its own implementations of the interfaces itself (BasicRenderer: shaders/host/hair/, as "HairHost/").
set(HAIR_SHADER_SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/shaders")
set(HAIR_SHARED_HEADER_DIR "${CMAKE_CURRENT_LIST_DIR}/include/ORGHair")
if(DEFINED ORG_MODULE_SERVICES_SHADER_DIR)
    set(HAIR_ORG_MODULE_SHADER_DIR "${ORG_MODULE_SERVICES_SHADER_DIR}")
else()
    set(HAIR_ORG_MODULE_SHADER_DIR "${CMAKE_CURRENT_LIST_DIR}/../../ORGModuleServices/shaders")
endif()
set(HAIR_SHADER_FILES
    "${HAIR_SHADER_SOURCE_DIR}/hairAir.hlsl"
    "${HAIR_SHADER_SOURCE_DIR}/hairAir.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairBsdf.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairColliders.hlsl"
    "${HAIR_SHADER_SOURCE_DIR}/hairColliders.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairCommon.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairComposite.hlsl"
    "${HAIR_SHADER_SOURCE_DIR}/hairContact.hlsl"
    "${HAIR_SHADER_SOURCE_DIR}/hairContact.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairCosserat.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairDebugOverlay.hlsl"
    "${HAIR_SHADER_SOURCE_DIR}/hairDrag.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairFullscreen.hlsl"
    "${HAIR_SHADER_SOURCE_DIR}/hairGrid.hlsl"
    "${HAIR_SHADER_SOURCE_DIR}/hairGrid.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairGuideLevels.hlsl"
    "${HAIR_SHADER_SOURCE_DIR}/hairGuideSkin.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairHit.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairMeshField.hlsl"
    "${HAIR_SHADER_SOURCE_DIR}/hairMeshField.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairRaster.hlsl"
    "${HAIR_SHADER_SOURCE_DIR}/hairRasterCulled.hlsl"
    "${HAIR_SHADER_SOURCE_DIR}/hairResolve.hlsl"
    "${HAIR_SHADER_SOURCE_DIR}/hairRod.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairRootCheck.hlsl"
    "${HAIR_SHADER_SOURCE_DIR}/hairRootFrame.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairSelectEvaluate.hlsl"
    "${HAIR_SHADER_SOURCE_DIR}/hairShade.hlsl"
    "${HAIR_SHADER_SOURCE_DIR}/hairShadeList.hlsl"
    "${HAIR_SHADER_SOURCE_DIR}/hairShading.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairShadow.hlsl"
    "${HAIR_SHADER_SOURCE_DIR}/hairSimulate.hlsl"
    "${HAIR_SHADER_SOURCE_DIR}/hairSimulateBegin.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairSimulateEnd.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairSimulateOrder.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairSimulateShared.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairSimulateSplit.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairSimulateSplitKernels.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairSimulateSplitState.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairSimulateTeam.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairStructs.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/hairVolume.hlsl"
    "${HAIR_SHADER_SOURCE_DIR}/hairVolume.hlsli")
set(HAIR_SHADER_INTERFACE_FILES
    "${HAIR_SHADER_SOURCE_DIR}/interfaces/hairLighting.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/interfaces/hairScene.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/interfaces/hairShadowCaster.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/interfaces/hairSurfaceRead.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/interfaces/hairSurfaceWrite.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/interfaces/hairView.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/interfaces/hairWind.hlsli")
set(HAIR_SHADER_FALLBACK_FILES
    "${HAIR_SHADER_SOURCE_DIR}/fallback/hairLighting.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/fallback/hairScene.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/fallback/hairSurfaceRead.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/fallback/hairSurfaceWrite.hlsli"
    "${HAIR_SHADER_SOURCE_DIR}/fallback/hairView.hlsli")
set(HAIR_SHADER_SHARED_HEADERS
    "${HAIR_SHARED_HEADER_DIR}/HairAirShared.h"
    "${HAIR_SHARED_HEADER_DIR}/HairBendRowShared.h"
    "${HAIR_SHARED_HEADER_DIR}/HairBsdfShared.h"
    "${HAIR_SHARED_HEADER_DIR}/HairCosseratShared.h"
    "${HAIR_SHARED_HEADER_DIR}/HairDragShared.h"
    "${HAIR_SHARED_HEADER_DIR}/HairGPUTypes.h"
    "${HAIR_SHARED_HEADER_DIR}/HairContactShared.h"
    "${HAIR_SHARED_HEADER_DIR}/HairGridShared.h"
    "${HAIR_SHARED_HEADER_DIR}/HairInterpShared.h"
    "${HAIR_SHARED_HEADER_DIR}/HairLodShared.h"
    "${HAIR_SHARED_HEADER_DIR}/HairMeshFieldShared.h"
    "${HAIR_SHARED_HEADER_DIR}/HairRodShared.h"
    "${HAIR_SHARED_HEADER_DIR}/HairRuntimeGPUTypes.h"
    "${HAIR_SHARED_HEADER_DIR}/HairScatterShared.h"
    "${HAIR_SHARED_HEADER_DIR}/HairVolumeShared.h")
set(HAIR_SHADER_ORG_MODULE_FILES
    "${HAIR_ORG_MODULE_SHADER_DIR}/Modules/orgModuleAbi.hlsli"
    "${HAIR_ORG_MODULE_SHADER_DIR}/Modules/orgSceneContracts.hlsli")

# The lists are kept as global properties, because hosts call hair_stage_module_shaders from their own directories.
foreach(_hairList HAIR_SHADER_FILES HAIR_SHADER_INTERFACE_FILES HAIR_SHADER_FALLBACK_FILES HAIR_SHADER_SHARED_HEADERS
        HAIR_SHADER_ORG_MODULE_FILES)
    set_property(GLOBAL PROPERTY ${_hairList} ${${_hairList}})
endforeach()

# hair_stage_module_shaders(<target> <stage dir>): stages the module's shaders into <stage dir> before <target> builds.
function(hair_stage_module_shaders target stage_dir)
    foreach(_hairList HAIR_SHADER_FILES HAIR_SHADER_INTERFACE_FILES HAIR_SHADER_FALLBACK_FILES HAIR_SHADER_SHARED_HEADERS
            HAIR_SHADER_ORG_MODULE_FILES)
        get_property(${_hairList} GLOBAL PROPERTY ${_hairList})
    endforeach()
    string(MAKE_C_IDENTIFIER "${target}" _id)
    set(_stamp "${CMAKE_CURRENT_BINARY_DIR}/${_id}_HairShaders.stamp")
    set(_fallback_copy)
    if(HAIR_SHADER_FALLBACK_FILES)
        set(_fallback_copy COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${HAIR_SHADER_FALLBACK_FILES} "${stage_dir}/fallback")
    endif()
    add_custom_command(
        OUTPUT "${_stamp}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${stage_dir}/ORGHair"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${stage_dir}/interfaces"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${stage_dir}/fallback"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${stage_dir}/ORGModuleServices/Modules"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${HAIR_SHADER_FILES} "${stage_dir}"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${HAIR_SHADER_SHARED_HEADERS} "${stage_dir}/ORGHair"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${HAIR_SHADER_INTERFACE_FILES} "${stage_dir}/interfaces"
        ${_fallback_copy}
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${HAIR_SHADER_ORG_MODULE_FILES} "${stage_dir}/ORGModuleServices/Modules"
        COMMAND "${CMAKE_COMMAND}" -E touch "${_stamp}"
        DEPENDS ${HAIR_SHADER_FILES} ${HAIR_SHADER_SHARED_HEADERS} ${HAIR_SHADER_INTERFACE_FILES} ${HAIR_SHADER_FALLBACK_FILES}
            ${HAIR_SHADER_ORG_MODULE_FILES}
        COMMENT "Staging the hair module shaders for ${target}"
        VERBATIM)
    add_custom_target(${_id}_HairShaders DEPENDS "${_stamp}")
    add_dependencies(${target} ${_id}_HairShaders)
endfunction()

# The second host: hair on plain ORG + OMS, headless, against golden statistics (samples/PlainOrgHost/).
add_subdirectory(samples/PlainOrgHost)

# The module boundary: the module side names no host header and no host resource (BasicRenderer's Builtin:: names), and
# HairModule/HairCore link no host library.
add_test(NAME HairModuleBoundaryAudit
    COMMAND "${CMAKE_COMMAND}"
        "-DHAIR_ROOT=${CMAKE_CURRENT_LIST_DIR}"
        "-DHAIR_LINKS=$<JOIN:$<TARGET_PROPERTY:HairModule,LINK_LIBRARIES>;$<TARGET_PROPERTY:HairCore,LINK_LIBRARIES>,|>"
        -P "${CMAKE_CURRENT_LIST_DIR}/cmake/HairModuleBoundaryAudit.cmake")

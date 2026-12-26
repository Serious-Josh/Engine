cmake_minimum_required(VERSION 3.25)

project(Engine
    VERSION 0.1.0
    LANGUAGES CXX
)

# Editor SVG decoding uses ID2D1DeviceContext5 (Windows 10 Creators Update).
if(CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION AND
   CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION VERSION_LESS "10.0.15063.0")
    message(FATAL_ERROR "Editor SVG icons require Windows SDK 10.0.15063.0 or newer.")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Release builds write a .pdb next to each executable and DLL so crash dumps resolve to source lines. /Zi only adds
# debug information; /DEBUG would switch the linker's /OPT:REF and /OPT:ICF defaults off, so both are restated to keep
# the generated code unchanged. Set before any subproject is added so the DLLs built here get the same treatment.
if(MSVC)
    add_compile_options("$<$<CONFIG:Release>:/Zi>")
    add_link_options("$<$<CONFIG:Release>:/DEBUG;/OPT:REF;/OPT:ICF>")
endif()

option(ENGINE_BUILD_DIAGNOSTICS "Build local regression diagnostics (Debug only)" OFF)

# NVIDIA RTXDI - required rendering dependency.
# Kept outside the Engine repository under NVIDIA's own license.
set(ENGINE_RTXDI_ROOT
    "${CMAKE_CURRENT_SOURCE_DIR}/../RTXDI-Library"
    CACHE PATH "Path to NVIDIA RTXDI-Library"
)

if(NOT EXISTS "${ENGINE_RTXDI_ROOT}/CMakeLists.txt"
   OR NOT EXISTS "${ENGINE_RTXDI_ROOT}/Include/Rtxdi/DI/ReSTIRDI.h")
    message(FATAL_ERROR
        "RTXDI-Library not found at '${ENGINE_RTXDI_ROOT}'. "
        "Set ENGINE_RTXDI_ROOT to your RTXDI-Library checkout."
    )
endif()

add_subdirectory(
    "${ENGINE_RTXDI_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/RTXDI"
)

# NVIDIA SHARC v1.8.3 (NVIDIA-RTX/SHARC 4e21b585) - optional shader-only dependency, kept outside the Engine repository
# under NVIDIA's RTX SDK license. Its unmodified headers are deployed beside the Editor's shaders for runtime DXC
# compilation only: never into EngineRuntime, packaged games or any redistributable folder while source redistribution
# rights are unconfirmed (Documentation/Rendering/NVIDIA_SHARC_Integration_A.md). Without the checkout, NVIDIA SHARC is
# unavailable at run time and every other rendering path is unchanged.
set(ENGINE_SHARC_ROOT
    "${CMAKE_CURRENT_SOURCE_DIR}/../SHARC"
    CACHE PATH "Path to the NVIDIA SHARC checkout (v1.8.3, commit 4e21b585)"
)
set(ENGINE_SHARC_HEADERS SharcCommon.h SharcTypes.h HashGridCommon.h HashGridTypes.h)
set(ENGINE_SHARC_AVAILABLE ON)

foreach(header IN LISTS ENGINE_SHARC_HEADERS)
    if(NOT EXISTS "${ENGINE_SHARC_ROOT}/include/${header}")
        set(ENGINE_SHARC_AVAILABLE OFF)
    endif()
endforeach()

if(ENGINE_SHARC_AVAILABLE)
    file(STRINGS "${ENGINE_SHARC_ROOT}/include/SharcCommon.h" ENGINE_SHARC_VERSION_LINES REGEX "#define SHARC_VERSION_(MAJOR|MINOR|BUILD) ")
    string(REGEX REPLACE "[^0-9;]" "" ENGINE_SHARC_VERSION_DIGITS "${ENGINE_SHARC_VERSION_LINES}")

    if(NOT ENGINE_SHARC_VERSION_DIGITS STREQUAL "1;8;3")
        message(WARNING "NVIDIA SHARC at '${ENGINE_SHARC_ROOT}' is not v1.8.3 (found ${ENGINE_SHARC_VERSION_DIGITS}); "
            "NVIDIA SHARC stays unavailable.")
        set(ENGINE_SHARC_AVAILABLE OFF)
    endif()
else()
    message(STATUS "NVIDIA SHARC not found at '${ENGINE_SHARC_ROOT}'; NVIDIA SHARC is unavailable in this build.")
endif()

list(TRANSFORM ENGINE_SHARC_HEADERS PREPEND "${ENGINE_SHARC_ROOT}/include/" OUTPUT_VARIABLE ENGINE_SHARC_HEADER_PATHS)

include(FetchContent)

# Assimp
set(ASSIMP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_ASSIMP_TOOLS OFF CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_SAMPLES OFF CACHE BOOL "" FORCE)
set(ASSIMP_INSTALL OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    assimp
    URL https://github.com/assimp/assimp/archive/refs/tags/v6.0.2.tar.gz
)

FetchContent_MakeAvailable(assimp)

# DirectXTex - DDS loading and texture processing
set(BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(BUILD_SAMPLE OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    directxtex
    GIT_REPOSITORY https://github.com/microsoft/DirectXTex.git
    # Pinned (M-13): the main-branch commit Engine was built and benchmarked against (may2026-55-g368b2d8).
    GIT_TAG 368b2d89c2278fd59bec49b04abb1159183ce1ab
)

FetchContent_MakeAvailable(directxtex)

# JSON serialization for persistent scene and material assets
FetchContent_Declare(
    nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
)

FetchContent_MakeAvailable(nlohmann_json)

include(cmake/AgilitySDK.cmake)
include(cmake/DXC.cmake)
include(cmake/DirectStorage.cmake)
include(cmake/DLSS.cmake)
include(cmake/NVAPI.cmake)
include(cmake/OMM.cmake)
include(cmake/FMOD.cmake)
include(cmake/SteamAudio.cmake)

include(cmake/UFBX.cmake)
include(cmake/Meshoptimizer.cmake)
include(cmake/Zstd.cmake)

include(cmake/Box3D.cmake)
add_subdirectory(src/Physics)
# Atmosphere follow-up: the weather simulation core (optimised in Debug too; src/Weather/CMakeLists.txt).
add_subdirectory(src/Weather)
include(cmake/AngelScript.cmake)

add_library(EngineScripting STATIC src/Scripting/ScriptHost.cpp src/Scripting/ScriptSources.cpp
    src/Scripting/ScriptApiDeclarations.cpp src/Scripting/ScriptApiExport.cpp)
target_include_directories(EngineScripting PUBLIC src)
target_link_libraries(EngineScripting PRIVATE EngineScriptString EngineScriptBuilder bcrypt)

# ECS phase 1: the entity/component core (Documentation/Architecture/ECS_Phase1_Core.md). Self-contained: it knows
# nothing about rendering, physics or files, and no Engine system stores data in it yet.
add_library(EngineEcs STATIC src/Ecs/Entity.cpp src/Ecs/ComponentType.cpp src/Ecs/EcsMemory.cpp src/Ecs/Registry.cpp
    src/Ecs/EditTransaction.cpp src/Ecs/ComponentDescriptor.cpp src/Ecs/EntityRef.cpp)
target_include_directories(EngineEcs PUBLIC src)
target_compile_options(EngineEcs PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/W4>)

# Local-only ECS core tests and microbenchmarks; clean clones do not need test sources.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Ecs/tests/EcsCoreTests.cpp")
    add_executable(EcsCoreTests src/Ecs/tests/EcsCoreTests.cpp)
    target_link_libraries(EcsCoreTests PRIVATE EngineEcs)
    target_compile_options(EcsCoreTests PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/W4>)
endif()

# Shared asset JobPool (M-13 / T-10): priorities, admission, ParallelFor. Local-only diagnostic.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Core/tests/JobPool/JobPoolTests.cpp")
    add_executable(JobPoolTests src/Core/tests/JobPool/JobPoolTests.cpp src/Core/JobPool.cpp)
    target_include_directories(JobPoolTests PRIVATE src)
endif()

# Streaming reads (p1-06): DirectStorage and ReadFile give the same bytes. Local-only diagnostic.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Core/tests/StreamingIO/StreamingIOTests.cpp")
    add_executable(StreamingIOTests src/Core/tests/StreamingIO/StreamingIOTests.cpp)
    target_link_libraries(StreamingIOTests PRIVATE EngineCore)
    engine_deploy_directstorage(StreamingIOTests)
endif()

# Mesh residency pacing (batch cost fit, batches on the GPU). Local-only diagnostic.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Scene/tests/ResidencyPacingTests.cpp")
    add_executable(ResidencyPacingTests src/Scene/tests/ResidencyPacingTests.cpp)
    target_include_directories(ResidencyPacingTests PRIVATE src)
endif()

# The object tree: appending a batch in place against rebuilding. Local-only diagnostic.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Scene/tests/SceneHierarchyAppendTests.cpp")
    add_executable(SceneHierarchyAppendTests src/Scene/tests/SceneHierarchyAppendTests.cpp)
    target_include_directories(SceneHierarchyAppendTests PRIVATE src)
endif()

# Threads: curve math, tube and cell meshes, Thread Set data. Local-only diagnostics like the other tests.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/ThreadMathTests.cpp")
    add_executable(ThreadMathTests src/Renderer/tests/ThreadMathTests.cpp src/Renderer/Geometry/ThreadMath.cpp)
    target_include_directories(ThreadMathTests PRIVATE src)
    add_executable(ThreadMeshTests src/Renderer/tests/ThreadMeshTests.cpp src/Renderer/Geometry/ThreadMath.cpp
        src/Renderer/Geometry/ThreadMeshGenerator.cpp)
    target_include_directories(ThreadMeshTests PRIVATE src)
    add_executable(ThreadSetDataTests src/Scene/tests/ThreadSetDataTests.cpp src/Scene/ThreadSetComponent.cpp
        src/Renderer/Geometry/ThreadMath.cpp)
    target_include_directories(ThreadSetDataTests PRIVATE src)
    target_link_libraries(ThreadSetDataTests PRIVATE nlohmann_json)
    add_executable(ThreadSetGeneratorTests src/Scene/tests/ThreadSetGeneratorTests.cpp src/Scene/ThreadSetGenerator.cpp
        src/Scene/ThreadSetComponent.cpp src/Renderer/Geometry/ThreadMath.cpp src/Renderer/Geometry/ThreadMeshGenerator.cpp)
    target_include_directories(ThreadSetGeneratorTests PRIVATE src)
    target_link_libraries(ThreadSetGeneratorTests PRIVATE nlohmann_json)
    add_executable(ThreadSettleTests src/Scene/tests/ThreadSettleTests.cpp src/Scene/ThreadSettle.cpp src/Scene/ThreadSetGenerator.cpp
        src/Scene/ThreadSetComponent.cpp src/Renderer/Geometry/ThreadMath.cpp src/Renderer/Geometry/ThreadMeshGenerator.cpp)
    target_include_directories(ThreadSettleTests PRIVATE src)
    target_link_libraries(ThreadSettleTests PRIVATE nlohmann_json)
    add_executable(ThreadSetEditingTests src/Scene/tests/ThreadSetEditingTests.cpp src/Scene/ThreadSetEditing.cpp
        src/Scene/ThreadSetGenerator.cpp src/Scene/ThreadSetComponent.cpp src/Renderer/Geometry/ThreadMath.cpp
        src/Renderer/Geometry/ThreadMeshGenerator.cpp)
    target_include_directories(ThreadSetEditingTests PRIVATE src)
    target_link_libraries(ThreadSetEditingTests PRIVATE nlohmann_json)
    add_executable(ThreadStrandsTests src/Scene/tests/ThreadStrandsTests.cpp src/Scene/ThreadStrands.cpp src/Scene/ThreadSetEditing.cpp
        src/Scene/ThreadSetGenerator.cpp src/Scene/ThreadSetComponent.cpp src/Renderer/Geometry/ThreadMath.cpp
        src/Renderer/Geometry/ThreadMeshGenerator.cpp)
    target_include_directories(ThreadStrandsTests PRIVATE src)
    target_link_libraries(ThreadStrandsTests PRIVATE nlohmann_json)
endif()

# Developer tooling: writes as.predefined (Engine's script API for the AngelScript Language Server) from the live
# ScriptHost registrations. Needs no renderer, audio or project. `cmake --build build --target
# UpdateScriptApiDeclarations` refreshes Projects/as.predefined; it never runs as part of a normal build.
add_executable(ScriptApiExport src/Scripting/ScriptApiExportMain.cpp src/Core/Log.cpp)
target_link_libraries(ScriptApiExport PRIVATE EngineScripting)
add_custom_target(UpdateScriptApiDeclarations
    COMMAND ScriptApiExport "${CMAKE_CURRENT_SOURCE_DIR}/Projects/as.predefined"
    DEPENDS ScriptApiExport
    COMMENT "Writing Projects/as.predefined from the registered AngelScript API"
    VERBATIM)

# Audio.1A: the only target compiled against FMOD headers. Without the SDK it builds a backend-free AudioSystem
# that reports audio as disabled, so no other target needs to know whether FMOD is present.
#
# SA.1: Steam Audio's FMOD plugin and C API live behind the same target; without the SDK (or with FMOD disabled)
# EngineAudio reports Steam Audio as not compiled and every project runs FMOD-only.
add_library(EngineAudio STATIC src/Audio/AudioSystem.cpp src/Audio/AudioBanks.cpp src/Audio/AudioControl.cpp
    src/Audio/SteamAudioMixerAllocator.cpp src/Audio/ProbeSolidClassifier.cpp src/Audio/SteamAudioProbes.cpp src/Audio/SteamAudioReflectionBaker.cpp src/Audio/SteamAudioRuntime.cpp src/Audio/SteamAudioSimulation.cpp src/Audio/SteamAudioSnapshotSource.cpp)
target_include_directories(EngineAudio PUBLIC src)
engine_configure_fmod(EngineAudio)
engine_configure_steamaudio(EngineAudio)

if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Audio/tests/AudioSystemTests.cpp")
    add_executable(AudioSystemTests src/Audio/tests/AudioSystemTests.cpp src/Core/Log.cpp)
    target_link_libraries(AudioSystemTests PRIVATE EngineAudio)
    set_target_properties(AudioSystemTests PROPERTIES ENGINE_FMOD_LOGGING ON)
    engine_deploy_fmod(AudioSystemTests)
endif()

# SA.1/SA.2 local-only regression: Steam Audio enablement, failure fallback, lifecycle, spatializer identification,
# coordinate conversion and gameplay-session spatialization.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Audio/tests/SteamAudioTests.cpp")
    add_executable(SteamAudioTests src/Audio/tests/SteamAudioTests.cpp src/Engine/GameAudioSession.cpp src/Core/Log.cpp
        src/Engine/AcousticGeometry.cpp src/Engine/ProbeVolumes.cpp src/assets/ProbeBatchAsset.cpp src/assets/AcousticMaterial.cpp src/assets/AssetID.cpp src/assets/AssetRecord.cpp
        src/assets/ProjectAssetRegistry.cpp src/assets/ProjectAssetResolver.cpp src/assets/AssetRegistrySerializer.cpp src/assets/AssetMeta.cpp
        src/Project/ProjectPaths.cpp)
    target_include_directories(SteamAudioTests PRIVATE src)
    target_link_libraries(SteamAudioTests PRIVATE EngineAudio EngineScripting EngineScriptString psapi nlohmann_json ole32)
    target_compile_definitions(SteamAudioTests PRIVATE NOMINMAX)
    # SA.3 checks reach the plugin's DSPs and build test geometry with the SDKs directly.
    target_include_directories(SteamAudioTests PRIVATE "${ENGINE_STEAMAUDIO_INCLUDE_DIR}" "${ENGINE_FMOD_CORE_INCLUDE_DIR}"
        "${ENGINE_FMOD_STUDIO_INCLUDE_DIR}")

    if(ENGINE_STEAMAUDIO_AVAILABLE)
        target_compile_definitions(SteamAudioTests PRIVATE ENGINE_HAS_STEAMAUDIO=1)
    endif()
    set_target_properties(SteamAudioTests PROPERTIES ENGINE_FMOD_LOGGING ON)
    engine_deploy_fmod(SteamAudioTests)
    engine_deploy_steamaudio(SteamAudioTests)
endif()

# Audio.1C local-only regression: AngelScript -> GameAudioSession -> AudioSystem with real FMOD banks.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/AudioSessionTests.cpp")
    add_executable(AudioSessionTests src/Engine/tests/AudioSessionTests.cpp src/Engine/GameAudioSession.cpp
        src/Core/Log.cpp)
    target_include_directories(AudioSessionTests PRIVATE src)
    target_link_libraries(AudioSessionTests PRIVATE EngineAudio EngineScripting EngineScriptString)
    set_target_properties(AudioSessionTests PROPERTIES ENGINE_FMOD_LOGGING ON)
    engine_deploy_fmod(AudioSessionTests)
endif()

add_library(EngineScriptAssets STATIC src/assets/ProjectScriptAssets.cpp)
target_include_directories(EngineScriptAssets PUBLIC src)
target_link_libraries(EngineScriptAssets PUBLIC EngineScripting PRIVATE nlohmann_json)

if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/ScriptHostTests.cpp")
    add_executable(ScriptHostTests src/Engine/tests/ScriptHostTests.cpp src/Core/Log.cpp)
    target_link_libraries(ScriptHostTests PRIVATE EngineScripting EngineScriptString)
endif()

if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/ScriptApiDeclarationTests.cpp")
    add_executable(ScriptApiDeclarationTests src/Engine/tests/ScriptApiDeclarationTests.cpp src/Core/Log.cpp)
    target_link_libraries(ScriptApiDeclarationTests PRIVATE EngineScripting EngineScriptString)
endif()

if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/tests/ScriptAssetTests.cpp")
    add_executable(ScriptAssetTests src/assets/tests/ScriptAssetTests.cpp
        src/Project/ProjectPaths.cpp src/assets/AssetID.cpp src/assets/AssetRecord.cpp
        src/assets/ProjectAssetRegistry.cpp src/assets/AssetRegistrySerializer.cpp src/assets/AssetMeta.cpp
        src/assets/ProjectAssetResolver.cpp src/assets/ProjectAssetReconciliation.cpp
        src/assets/AssetReconciliationTransaction.cpp src/assets/ProjectAssetRename.cpp
        src/assets/ProjectAssetDeletion.cpp src/assets/MaterialAssetSerializer.cpp src/Core/Log.cpp)
    target_link_libraries(ScriptAssetTests PRIVATE EngineScriptAssets nlohmann_json ole32)
endif()

# Masked materials M1 local-only: coverage-preserving opacity mips and the serializer's opacity fields.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/OpacityTexturePreparationTests.cpp")
    add_executable(OpacityTexturePreparationTests src/Renderer/tests/OpacityTexturePreparationTests.cpp
        src/Renderer/OpacityTexturePreparation.cpp src/assets/MaterialAssetSerializer.cpp src/assets/AssetID.cpp)
    target_include_directories(OpacityTexturePreparationTests PRIVATE src)
    target_link_libraries(OpacityTexturePreparationTests PRIVATE nlohmann_json ole32)
endif()

# Audio.1B local-only regression: AudioBank discovery and registry persistence (no FMOD needed).
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/tests/AudioBankAssetTests.cpp")
    add_executable(AudioBankAssetTests src/assets/tests/AudioBankAssetTests.cpp src/assets/ProjectAudioBankAssets.cpp
        src/Engine/PackagedAudioBanks.cpp
        src/Project/ProjectPaths.cpp src/assets/AssetID.cpp src/assets/AssetRecord.cpp
        src/assets/ProjectAssetRegistry.cpp src/assets/AssetRegistrySerializer.cpp src/assets/AssetMeta.cpp
        src/assets/ProjectAssetResolver.cpp src/assets/ProjectAssetReconciliation.cpp
        src/assets/AssetReconciliationTransaction.cpp src/assets/ProjectAssetRename.cpp
        src/assets/ProjectAssetDeletion.cpp src/assets/MaterialAssetSerializer.cpp src/Core/Log.cpp)
    target_link_libraries(AudioBankAssetTests PRIVATE EngineScriptAssets nlohmann_json ole32)
endif()

# VX.1 local-only diagnostics: voxel lattice, region and manifest formats. No other Engine dependency.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Voxel/tests/VoxelFormatTests.cpp")
    add_executable(VoxelFormatTests src/Voxel/tests/VoxelFormatTests.cpp src/Voxel/VoxelRegion.cpp src/Voxel/VoxelManifest.cpp)
    target_include_directories(VoxelFormatTests PRIVATE src)
    target_compile_options(VoxelFormatTests PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/W4>)
endif()

# VX.2 local-only diagnostics: CPU voxelization. Links the audio probe classifier read-only, as an equivalence reference.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Voxel/tests/VoxelBakeTests.cpp")
    add_executable(VoxelBakeTests src/Voxel/tests/VoxelBakeTests.cpp src/Voxel/VoxelBake.cpp src/Voxel/VoxelGeometry.cpp
        src/Voxel/VoxelAcceleration.cpp src/Voxel/VoxelRegion.cpp src/Audio/ProbeSolidClassifier.cpp)
    target_include_directories(VoxelBakeTests PRIVATE src)
    target_compile_options(VoxelBakeTests PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/W4>)
endif()

# VX.4A local-only diagnostics: world partitioning, bake orchestration and publication. Run in Release.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Voxel/tests/VoxelWorldBakeTests.cpp")
    add_executable(VoxelWorldBakeTests src/Voxel/tests/VoxelWorldBakeTests.cpp src/Voxel/VoxelWorldBake.cpp src/Voxel/VoxelAssetStore.cpp
        src/Voxel/VoxelBake.cpp src/Voxel/VoxelGeometry.cpp src/Voxel/VoxelAcceleration.cpp src/Voxel/VoxelRegion.cpp src/Voxel/VoxelManifest.cpp)
    target_include_directories(VoxelWorldBakeTests PRIVATE src)
    target_compile_options(VoxelWorldBakeTests PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/W4>)
endif()

# VX.3b local-only benchmark: per-stage Release timings of the voxel bake scenes.
# VX.5 local-only regression: residency packing, lookup and planning against an independent oracle. Run in Release.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Voxel/tests/VoxelResidencyTests.cpp")
    add_executable(VoxelResidencyTests src/Voxel/tests/VoxelResidencyTests.cpp src/Voxel/VoxelResidency.cpp src/Voxel/VoxelWorldBake.cpp
        src/Voxel/VoxelAssetStore.cpp src/Voxel/VoxelBake.cpp src/Voxel/VoxelGeometry.cpp src/Voxel/VoxelAcceleration.cpp
        src/Voxel/VoxelRegion.cpp src/Voxel/VoxelManifest.cpp)
    target_include_directories(VoxelResidencyTests PRIVATE src)
    target_compile_options(VoxelResidencyTests PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/W4>)
endif()

if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Voxel/tests/VoxelBakeBenchmark.cpp")
    add_executable(VoxelBakeBenchmark src/Voxel/tests/VoxelBakeBenchmark.cpp src/Voxel/VoxelBake.cpp src/Voxel/VoxelGeometry.cpp
        src/Voxel/VoxelAcceleration.cpp src/Voxel/VoxelRegion.cpp)
    target_include_directories(VoxelBakeBenchmark PRIVATE src)
    target_compile_options(VoxelBakeBenchmark PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/W4>)
endif()

# RTXPT.1A.1 offline generator for the bundled GGX single-scatter complement tables
# (assets/MaterialTables). Off by default: normal builds neither need nor run it.
option(ENGINE_BUILD_MATERIAL_TABLE_GENERATOR "Build the offline material table generator" OFF)

if(ENGINE_BUILD_MATERIAL_TABLE_GENERATOR)
    add_executable(MaterialTableGenerator
        src/Tools/MaterialTableGenerator/main.cpp
        src/Tools/MaterialTableGenerator/MaterialTableGeneration.cpp
        src/Renderer/MaterialTables/MaterialTableFile.cpp)
    target_include_directories(MaterialTableGenerator PRIVATE src)
    target_link_libraries(MaterialTableGenerator PRIVATE bcrypt)
endif()

# Streaming phase 1 (p1-01) local-only test: material table slot reuse and generations. CPU only.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/MaterialSlotTableTests.cpp")
    add_executable(MaterialSlotTableTests src/Renderer/tests/MaterialSlotTableTests.cpp)
    target_include_directories(MaterialSlotTableTests PRIVATE src)
endif()

# Decal phase P0 local-only test: the decal cell hash, decal slots, the decal material codec. CPU only.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/DecalTests.cpp")
    add_executable(DecalTests src/Renderer/tests/DecalTests.cpp src/Renderer/Decals/DecalCellHash.cpp
        src/Renderer/Decals/DecalScene.cpp src/Renderer/Decals/DecalLights.cpp src/assets/DecalMaterialAsset.cpp
        src/assets/AssetID.cpp
        src/assets/AssetRecord.cpp src/assets/ProjectAssetRegistry.cpp src/assets/AssetRegistrySerializer.cpp src/assets/AssetMeta.cpp
        src/Project/ProjectPaths.cpp src/Scene/DecalComponent.cpp src/Scene/Accumulation/AccumulationBricks.cpp
        src/Scene/Accumulation/PaintCanvas.cpp
        src/assets/AssetReferenceScan.cpp src/Editor/AccumulationBrushShapes.cpp src/Editor/Brush/BrushStroke.cpp
        src/Editor/Brush/BrushTips.cpp)
    target_include_directories(DecalTests PRIVATE src)
    target_link_libraries(DecalTests PRIVATE bcrypt nlohmann_json zstd)
endif()

# Working color space CS-P3 local-only test: matrices, luminance, light colors, the setting, sky coefficients. CPU only.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/ColorSpaceTests.cpp")
    add_executable(ColorSpaceTests src/Renderer/tests/ColorSpaceTests.cpp src/Renderer/SkyAtmosphereModel.cpp
        src/Project/ProjectSettings.cpp src/Project/PersonalSettingsFile.cpp src/Platform/Windows/AtomicFileWrite.cpp
        src/Core/tests/NoErrorDialogs.cpp)
    target_include_directories(ColorSpaceTests PRIVATE src)
    target_link_libraries(ColorSpaceTests PRIVATE nlohmann_json)
endif()

if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Tools/MaterialTableGenerator/tests/MaterialTableTests.cpp")
    add_executable(MaterialTableTests
        src/Tools/MaterialTableGenerator/tests/MaterialTableTests.cpp
        src/Tools/MaterialTableGenerator/MaterialTableGeneration.cpp
        src/Renderer/MaterialTables/MaterialTableFile.cpp)
    target_include_directories(MaterialTableTests PRIVATE src)
    target_link_libraries(MaterialTableTests PRIVATE bcrypt)
    target_compile_definitions(MaterialTableTests PRIVATE ENGINE_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
endif()

# M0b.1: empty memory-registry functions. Packaged games and tools link only these; see src/Debug/MemoryRegistry.h.
add_library(EngineMemoryRegistryDisabled STATIC src/Debug/MemoryRegistryDisabled.cpp src/Debug/MemoryMonitorDisabled.cpp
    src/Debug/MemoryProfilerWindowDisabled.cpp)
target_include_directories(EngineMemoryRegistryDisabled PRIVATE src)

add_library(EngineCore OBJECT
    src/Engine/Engine.cpp
    src/Engine/AssetPreviewStage.cpp
    src/Engine/BuildGame.cpp
    src/Engine/DxrPreparationTasks.cpp
    src/Engine/SceneEnvironment.cpp
    src/assets/CookedEnvironment.cpp
    src/Editor/BuildGameWindow.cpp
    src/Engine/ArchiveSurfaceAdmission.cpp
    src/Engine/ArchiveSceneBootstrap.cpp
    src/Engine/PackagedBootstrap.cpp
    src/Engine/PackagedRenderingSettings.cpp
    src/Renderer/PackagedShaderInventory.cpp
    src/assets/ProjectTexturePreparationService.cpp
    src/assets/ProjectMaterialPreparationService.cpp
    src/Renderer/MaterialAdmission.cpp
    src/assets/ProjectMeshPreparationService.cpp
    src/assets/ProjectMeshDiskCache.cpp
    src/assets/SourceDigestMemo.cpp
    src/assets/ContentDigestCache.cpp
    src/assets/CookedSurface.cpp
    src/assets/AssetReferenceScan.cpp
    src/assets/CookedScene.cpp
    src/assets/CookedValidation.cpp
    src/assets/CookedLevel.cpp
    src/Scene/ArchiveSceneActivation.cpp
    src/assets/CookedMeshProvider.cpp
    src/assets/ArchiveCookedMeshProvider.cpp
    src/assets/EngineAssetPak.cpp
    src/assets/CookedMesh.cpp
    src/assets/MeshWind.cpp
    src/assets/DevelopmentCookedMeshProvider.cpp
    $<$<CONFIG:Debug>:src/assets/OfflineMeshCooker.cpp>
    src/Scene/FileSceneTextureStreaming.cpp
    src/Scene/FileSceneMipStreaming.cpp
    src/Scene/FileSceneDecalTextures.cpp
    src/Scene/SceneRuntimeDecals.cpp
    src/Scene/Accumulation/AccumulationBricks.cpp
    src/Scene/Accumulation/PaintCanvas.cpp
    src/Scene/SceneAccumulation.cpp
    src/Scene/FileSceneWarmCache.cpp
    src/Platform/Windows/WindowsWindow.cpp
    src/Platform/Windows/EditorDistributionPaths.cpp
    src/Platform/Windows/CommandLineArguments.cpp
    src/Platform/Windows/AtomicFileWrite.cpp
    src/Platform/Windows/ProjectFileAssociation.cpp
    src/Core/Time.cpp
    src/Core/Input.cpp
    src/Core/Log.cpp
    src/Core/BackgroundTasks.cpp
    src/Renderer/Renderer.cpp
    src/Renderer/RendererColorSpaceSwitch.cpp
    src/Renderer/LegacyLightingResources.cpp
    src/Renderer/Passes/AreaLightShadowPass.cpp
    src/Renderer/RendererReadiness.cpp
    src/Renderer/RendererConfigurationPreparation.cpp
    src/Renderer/ConfigurationPreparation.cpp
    src/Renderer/Diagnostics/ConfigurationReadiness.cpp
    src/Renderer/RenderingConfiguration.cpp
    src/Renderer/RenderingConfigurationApply.cpp
    src/Renderer/Upscaling/DlssBackend.cpp
    src/Renderer/Latency/ReflexLatency.cpp
    src/Renderer/Presentation/FramePresenter.cpp
    src/Renderer/Preview/MaterialPreviewRenderer.cpp
    src/Renderer/Preview/MaterialPreviewInteractive.cpp
    src/Renderer/Preview/MaterialThumbnailDiskCache.cpp
    src/Renderer/Preview/MaterialThumbnailValidation.cpp
    src/Renderer/Preview/MaterialThumbnailWorker.cpp
    src/Renderer/ProjectTextureLoader.cpp
    src/Renderer/OpacityTexturePreparation.cpp
    src/Renderer/TextureCompression.cpp
    src/assets/TextureImportSettings.cpp
    src/Core/JobPool.cpp
    src/Core/StreamingIO.cpp
    external/bc7e/basisu_bc7e_scalar.cpp
    src/Renderer/Diagnostics/FrameHitchDiagnostics.cpp
    src/Renderer/Buffer.cpp
    src/Renderer/ResourceStateTransaction.cpp
    src/Renderer/Mesh.cpp
    src/Renderer/MeshClusters.cpp
    src/Renderer/MeshDisplacementAdjacency.cpp
    src/Renderer/Displacement/DisplacementMeshData.cpp
    src/Renderer/Displacement/DisplacementPass.cpp
    src/Renderer/Wind/WindField.cpp
    src/Renderer/Wind/WindAirSampler.cpp
    src/Renderer/Wind/WindPass.cpp
    src/Renderer/Wind/WindSway.cpp
    src/Renderer/RayTracing/RayClusters.cpp
    src/Renderer/GeometryCulling.cpp
    src/Renderer/Pipeline.cpp
    src/Renderer/Vertex.cpp
    src/Renderer/VertexLayout.cpp
    src/Renderer/Shader/Shader.cpp
    src/Renderer/Texture.cpp
    src/Renderer/DiscriptorHeap.cpp
    src/Renderer/ResourceUploader.cpp
    src/Renderer/SwapChain.cpp
    src/Renderer/DisplayInfo.cpp
    src/Renderer/CommandContext.cpp
    src/Renderer/CopyUploadRing.cpp
    src/Renderer/GraphicsDevice.cpp
    src/Renderer/RenderTarget.cpp
    src/Renderer/GBuffer.cpp
    src/Renderer/DepthBuffer.cpp
    src/Renderer/UploadBuffer.cpp
    src/Renderer/Shader/ShaderCompiler.cpp
    src/Renderer/Shader/DxilLibraryCache.cpp
    src/Renderer/Shader/ShaderLibrary.cpp
    src/Renderer/Shader/ShaderLibraryCompileWorker.cpp
    src/Renderer/Shader/ShaderVariants.cpp
    src/Renderer/RayTracing/RayTracingPipelineWorker.cpp
    src/Renderer/LightingModeTransition.cpp
    external/imgui/imgui.cpp
    external/imgui/imgui_draw.cpp
    external/imgui/imgui_tables.cpp
    external/imgui/imgui_widgets.cpp
    external/imgui/imgui_impl_win32.cpp
    external/imgui/imgui_impl_dx12.cpp
    external/ImGuizmo/ImGuizmo.cpp
    src/Debug/DebugUI.cpp
    src/Debug/StreamingTelemetry.cpp
    src/Debug/MeshLoadTiming.cpp
    src/Scene/Scene.cpp
    src/Scene/RenderSlotTable.cpp
    src/Scene/SceneHierarchyTransforms.cpp
    src/Scene/SceneHierarchyPublication.cpp
    src/Renderer/Geometry/SphereGenerator.cpp
    src/Renderer/Geometry/ThreadMath.cpp
    src/Renderer/Geometry/ThreadMeshGenerator.cpp
    src/Renderer/StructuredBuffer.cpp
    src/Renderer/ImageLoader.cpp
    src/Renderer/Passes/ToneMapPass.cpp
    src/Renderer/PostProcess/ApertureDiffraction.cpp
    src/Renderer/PostProcess/ColorGrading.cpp
    src/Renderer/PostProcess/GradingFrameExport.cpp
    src/Renderer/PostProcess/MotionBlur.cpp
    src/Renderer/PostProcess/DepthOfField.cpp
    src/Renderer/PostProcess/PostProcessing.cpp
    src/Renderer/Passes/DeferrerLightingPass.cpp
    src/Renderer/EnvironmentMap.cpp
    src/Renderer/EnvironmentPreparation.cpp
    src/Renderer/SkyAtmosphere.cpp
    src/Renderer/SkyAtmosphereModel.cpp
    src/Renderer/SkyHdriPreparation.cpp
    src/Renderer/Passes/EquirectangularToCubemapPass.cpp
    src/Renderer/Passes/EnvironmentMipPass.cpp
    src/Renderer/Passes/BRDFIntegrationpass.cpp
    src/Renderer/Passes/DiffuseIrradiancePass.cpp
    src/Renderer/Passes/GGXAverageAlbedoPass.cpp
    src/Renderer/Passes/GGXMultiscatterIrradiancePass.cpp
    src/Renderer/RayTracing/BottomLevelAccelerationStructure.cpp
    src/Renderer/RayTracing/BLASMemoryPool.cpp
    src/Renderer/MeshArena.cpp
    src/Renderer/RayTracing/OpacityMicromapBaker.cpp
    src/Renderer/RayTracing/OpacityMicromapCache.cpp
    src/Renderer/RayTracing/TopLevelAccelerationStructure.cpp
    src/Renderer/RayTracing/RayTracingPipeline.cpp
    src/Renderer/RayTracing/ShaderTable.cpp
    src/Renderer/MeshLevelSelection.cpp
    src/Renderer/ViewModes.cpp
    src/Renderer/RayTracing/RayTracingLevels.cpp
    src/Renderer/RayTracing/RayTracingSceneResources.cpp
    src/Renderer/RayTracing/RayTracingMembershipCandidate.cpp
    src/Renderer/RendererMembershipCandidate.cpp
    src/Renderer/TextureMemoryAllocator.cpp
    src/Renderer/MemoryBudget.cpp
    src/Renderer/MipFeedback.cpp
    src/Renderer/RendererEnvironmentPreparation.cpp
    src/Renderer/RendererPhysicalSky.cpp
    src/Renderer/RendererGeometryUploads.cpp
    src/Renderer/RendererSceneSlots.cpp
    src/Renderer/RendererLatency.cpp
    src/Renderer/RendererPresentation.cpp
    src/Renderer/RendererDisplay.cpp
    src/Renderer/Passes/RayTracedShadowPass.cpp
    src/Renderer/Passes/PathTraceReferencePass.cpp
    src/Renderer/Passes/PathTraceSpatialPass.cpp
    src/Renderer/Passes/PathTraceTemporalPass.cpp
    src/Renderer/Passes/ReSTIRPTPass.cpp
    src/Renderer/Sharc/SharcCache.cpp
    src/Renderer/PreviousGBufferHistory.cpp
    src/Renderer/Rtxdi/RtxdiLightBridge.cpp
    src/Renderer/Rtxdi/RtxdiResources.cpp
    src/Renderer/MaterialTables/MaterialTableFile.cpp
    src/Renderer/MaterialTables/MaterialTableResources.cpp
    src/Renderer/Passes/ShadowDenoisePass.cpp
    src/Renderer/ComputePipeline.cpp
    src/Renderer/PipelineStateCache.cpp
    src/Editor/Editor.cpp
    src/Editor/EditorPreferences.cpp
    src/Editor/ProjectBrowser.cpp
    src/Editor/ProjectSettingsWindow.cpp
    src/Editor/TriggerColliderControls.cpp
    src/Editor/CharacterControllerControls.cpp
    src/Editor/GenericComponentDrawer.cpp
    src/Editor/CameraControls.cpp
    src/Editor/LightControls.cpp
    src/Editor/AreaLightHandles.cpp
    src/Editor/CharacterControllerDiagnosticsControls.cpp
    src/Editor/ViewportMaterialDrop.cpp
    src/Editor/EditorWorkspace.cpp
    src/Editor/BackgroundTasksUI.cpp
    src/Editor/ViewportMarquee.cpp
    src/Editor/ViewportMarqueeControls.cpp
    src/Editor/SceneHierarchyPanel.cpp
    src/Editor/EditorIcons.cpp
    src/Editor/EditorViewportIcons.cpp
    src/Editor/SvgIconRasterizer.cpp
    src/Editor/InspectorPanel.cpp
    src/Editor/InspectorPanelTextureImport.cpp
    src/Editor/MaterialDetailsPanel.cpp
    src/Editor/AssetEditorTabs.cpp
    src/Editor/AssetPreviewViewport.cpp
    src/Editor/AssetEditorTabsEditor.cpp
    src/Editor/MeshDetailsPanel.cpp
    src/Editor/MeshImportUnitsEditor.cpp
    src/Editor/InspectorNumericDrag.cpp
    src/Editor/InspectorLayout.cpp
    src/assets/ProjectAssetDeletion.cpp
    src/assets/ProjectAssetRename.cpp
    src/assets/AssetReconciliationTransaction.cpp
    src/assets/ProjectAssetReconciliation.cpp
    src/assets/ProjectAudioBankAssets.cpp
    src/assets/AcousticMaterial.cpp
    src/assets/DecalMaterialAsset.cpp
    src/Scene/DecalComponent.cpp
    src/assets/SubstanceAsset.cpp
    src/Scene/Matter/MatterComponents.cpp
    src/Renderer/Matter/MatterReference.cpp
    src/Renderer/Matter/MatterSystem.cpp
    src/Scene/SceneMatterCapture.cpp
    src/Engine/EngineMatterSurfaces.cpp
    src/Engine/EngineMatterAudio.cpp
    src/Engine/EngineMatterSave.cpp
    src/Engine/EngineMatterWeather.cpp
    src/Engine/MatterScripting.cpp
    src/Scene/Matter/MatterSubstanceRows.cpp
    src/Renderer/Decals/DecalCellHash.cpp
    src/Renderer/Decals/DecalScene.cpp
    src/Renderer/Decals/DecalLights.cpp
    src/Renderer/Passes/DecalResolvePass.cpp
    src/Renderer/Accumulation/AccumulationVolume.cpp
    src/Renderer/Accumulation/PaintCanvasTextures.cpp
    src/Renderer/Decals/DecalSpawnQueue.cpp
    src/Scene/SceneDecalCapture.cpp
    src/Editor/DecalControls.cpp
    src/Editor/MatterControls.cpp
    src/Editor/SubstanceEditorPanel.cpp
    src/Editor/PostProcessControls.cpp
    src/Editor/PostVolumeControls.cpp
    src/Editor/AccumulationBrushControls.cpp
    src/Editor/AccumulationBrushShapes.cpp
    src/Editor/Brush/BrushStroke.cpp
    src/Editor/Brush/BrushPanel.cpp
    src/Editor/Brush/BrushTips.cpp
    src/assets/ProbeBatchAsset.cpp
    src/assets/BakedReflectionsAsset.cpp
    src/Engine/ReflectionBakes.cpp
    src/Engine/ReflectionBakeJobs.cpp
    src/Engine/ReflectionBakeStatus.cpp
    src/assets/BakedPathingAsset.cpp
    src/Engine/PathingBakes.cpp
    src/Engine/BakedReverbRuntime.cpp
    src/Engine/AcousticGeometry.cpp
    src/Engine/ProbeVolumes.cpp
    src/Engine/ProbeAssetCleanup.cpp
    src/Editor/TextureThumbnailCache.cpp
    src/Editor/TextureThumbnailDiskCache.cpp
    src/Editor/AssetBrowser.cpp
    src/Editor/AssetPicker.cpp
    src/Editor/MissingAssetCleanupDialog.cpp
    src/Editor/SceneMembershipPanel.cpp
    src/Editor/EnvironmentOverrideControls.cpp
    src/Editor/SkyControls.cpp
    src/Editor/WeatherControls.cpp
    src/Engine/PackagedWeather.cpp
    src/Editor/CompositeWorldInspection.cpp
    src/Editor/LevelStreamingControls.cpp
    src/Editor/WorldMap.cpp
    src/Editor/ThumbnailAdmission.cpp
    src/Renderer/Passes/RayTracedReflectionPass.cpp
    src/Renderer/Passes/NrdDenoiser.cpp
    src/Renderer/Passes/NrdPreparePass.cpp
    src/Renderer/Passes/ReflectionContributionLimitPass.cpp
    src/Renderer/Passes/NrdReflectionResolvePass.cpp
    src/DemoContent/DemoSceneManager.cpp
    src/Renderer/GpuTimestampProfiler.cpp
    src/assets/LevelProxyBuilder.cpp
    src/assets/MeshLevels.cpp
    src/assets/MeshFoliageLevels.cpp
    src/assets/ModelImporter.cpp
    src/Renderer/Preview/MeshThumbnailPreparation.cpp
    src/Renderer/EditorColliderOverlay.cpp
    src/Renderer/FrameLighting.cpp
    src/Renderer/SceneLightBuffer.cpp
    src/Renderer/AreaLightTextures.cpp
    src/Renderer/CelestialDisk.cpp
    src/Renderer/RendererAreaLights.cpp
    src/Renderer/MeshLights.cpp
    src/Renderer/LightSampling/LightSamplingData.cpp
    src/Renderer/LightSampling/LightSamplingBuffer.cpp
    src/Renderer/LightSampling/ReGIRPresampling.cpp
    src/Renderer/Passes/EditorColliderPass.cpp
    src/Renderer/Passes/EditorVoxelPass.cpp
    src/Renderer/Passes/EditorAirPass.cpp
    src/Renderer/Passes/EditorMistPass.cpp
    src/Renderer/Passes/ForwardTransparencyPass.cpp
    src/Renderer/VoxelResidencyResources.cpp
    src/Renderer/AirField.cpp
    src/Renderer/AirPressure.cpp
    src/Renderer/Passes/SelectionMaskPass.cpp
    src/Renderer/Passes/DirectionalShadowMaps.cpp
    src/Renderer/Passes/LightTilesPass.cpp
    src/Renderer/Passes/LocalShadowAtlas.cpp
    src/Renderer/Passes/GIProbeVolume.cpp
    src/Renderer/Passes/RayTracedGIPass.cpp
    src/Renderer/Passes/NrdDiffuseResolvePass.cpp
    src/Renderer/Passes/RayTracedAOPass.cpp
    src/Renderer/Passes/AOTemporalPass.cpp
    src/Renderer/Passes/AODenoisePass.cpp
    src/Renderer/Passes/GISpatialDenoisePass.cpp
    src/Renderer/Passes/AOResolvePass.cpp
    src/Renderer/DDSLoader.cpp
    src/Scene/SceneDocument.cpp
    src/Scene/VoxelComponents.cpp
    src/Scene/AirMotorComponent.cpp
    src/Scene/MistEmitterComponent.cpp
    src/Scene/StreamingComponents.cpp
    src/Scene/StreamingCrossings.cpp
    src/Scene/ThreadSetComponent.cpp
    src/Scene/ThreadSetGenerator.cpp
    src/Scene/ThreadSettle.cpp
    src/Scene/ThreadStrands.cpp
    src/Scene/ThreadSetEditing.cpp
    src/Scene/ThreadCellPresenter.cpp
    src/Scene/SurfaceUVPresenter.cpp
    src/Scene/SurfaceUVDocument.cpp
    src/Scene/FileSceneDerivedMeshes.cpp
    src/Voxel/VoxelAcceleration.cpp
    src/Voxel/VoxelAssetStore.cpp
    src/Voxel/VoxelBake.cpp
    src/Voxel/VoxelGeometry.cpp
    src/Voxel/VoxelManifest.cpp
    src/Voxel/VoxelRegion.cpp
    src/Voxel/VoxelResidency.cpp
    src/Voxel/VoxelWorldBake.cpp
    src/Engine/VoxelArchiveStore.cpp
    src/Engine/VoxelProjectStore.cpp
    src/Engine/VoxelScene.cpp
    src/Engine/VoxelVisualization.cpp
    src/Engine/VoxelResidencyController.cpp
    src/Scene/RenderView.cpp
    src/Scene/SceneLighting.cpp
    src/Scene/SceneSerializer.cpp
    src/Scene/PostProcessSettings.cpp
    src/Scene/ScenePostVolumes.cpp
    src/Scene/CloudPresets.cpp
    src/Scene/WeatherSettings.cpp
    src/Scene/WeatherSettingsJson.cpp
    src/Weather/WeatherField.cpp
    src/Weather/WeatherProfiles.cpp
    src/Weather/WeatherSystem.cpp
    src/Weather/WeatherGenera.cpp
    src/Weather/WeatherSimulated.cpp
    src/Engine/WeatherScripting.cpp
    src/Engine/LevelScripting.cpp
    src/Engine/GameSaves.cpp
    src/Scene/SceneDocumentCache.cpp
    src/Scene/SceneAssetIdentity.cpp
    src/Scene/SceneEnvironmentResolution.cpp
    src/Scene/CompositeWorld.cpp
    src/Scene/LevelStaging.cpp
    src/Scene/LevelProxyPresenter.cpp
    src/Scene/LevelStreaming.cpp
    src/Scene/LevelWarnings.cpp
    src/Scene/LevelEnvironment.cpp
    src/Scene/LevelRequests.cpp
    src/assets/ProjectSceneAssets.cpp
    src/assets/ProjectSceneMigration.cpp
    src/assets/ProjectLevelEditing.cpp
    src/assets/ProjectSceneMembership.cpp
    src/assets/ProjectCompositeWorld.cpp
    src/Scene/ColliderScaleMigration.cpp
    src/Scene/SceneFileCreation.cpp
    src/Project/ProjectPaths.cpp
    src/Project/ProjectLocator.cpp
    src/Project/ProjectContext.cpp
    src/Project/ProjectManifest.cpp
    src/Project/ProjectCreation.cpp
    src/Project/ProjectLock.cpp
    src/Project/ProjectLoader.cpp
    src/Project/EditorCommandLine.cpp
    src/Project/PersonalSettingsFile.cpp
    src/Project/ProjectSettings.cpp
    src/Project/ProjectWorkspace.cpp
    src/Scene/FileScene.cpp
    src/Scene/SceneDocumentAdapter.cpp
    src/Scene/SceneObjectResolver.cpp
    src/Scene/PreparedScene.cpp
    src/Scene/SceneCommit.cpp
    src/Scene/FileSceneRuntime.cpp
    src/Scene/SceneEcsComponents.cpp
    src/Scene/DescriptorJson.cpp
    src/Scene/DescriptorBinary.cpp
    src/Scene/SaveGame.cpp
    src/Scene/DescriptorComponentOps.cpp
    src/Scene/SceneEcsShadow.cpp
    src/Scene/SceneExtraction.cpp
    src/Scene/SceneComponentEdit.cpp
    src/Scene/SceneComponentEditing.cpp
    src/Scene/SceneStructureDelta.cpp
    src/Scene/SceneTransformSystem.cpp
    src/Scene/SceneStructureEditing.cpp
    src/Scene/SceneGameplayInputs.cpp
    src/Scene/SceneRegistryReaders.cpp
    src/Scene/TriggerColliderEditing.cpp
    src/Scene/CharacterControllerEditing.cpp
    src/Scene/PhysicsPresentation.cpp
    src/Scene/CameraFrustumOverlay.cpp
    src/Scene/SceneLightCapture.cpp
    src/Scene/AirMotorCapture.cpp
    src/Engine/PhysicsSimulationController.cpp
    src/Engine/PhysicsCollisionPreparation.cpp
    src/Engine/MeshCollisionLibrary.cpp
    src/Engine/EditorPhysicsSimulation.cpp
    src/Engine/PackagedGame.cpp
    src/Engine/GameRuntime.cpp
    src/Engine/GameRuntimeSpawning.cpp
    src/Engine/GameRuntimeSaves.cpp
    src/Engine/GameRuntimeAudio.cpp
    src/Engine/FrameOrder.cpp
    src/Engine/GameAudioSession.cpp
    src/Engine/PackagedAudioBanks.cpp
    src/Engine/PackagedCollision.cpp
    src/Engine/PackagedOpacityMicromaps.cpp
    src/Engine/EditorGamePlay.cpp
    src/Engine/CharacterDriveScheduling.cpp
    src/Editor/PhysicsSimulationControls.cpp
    src/Editor/GamePlayControls.cpp
    src/Editor/ScriptControls.cpp
    src/Editor/ScriptSourceWatcher.cpp
    src/Engine/ProjectFileWatcher.cpp
    src/Engine/ProjectAssetWatcher.cpp
    src/Editor/AudioControls.cpp
    src/Editor/AcousticControls.cpp
    src/Editor/VoxelControls.cpp
    src/Editor/ThreadsControls.cpp
    src/Editor/AirMotorControls.cpp
    src/Editor/MistEmitterControls.cpp
    src/Editor/StreamingComponentControls.cpp
    src/Editor/CollisionControls.cpp
    src/Editor/AirControls.cpp
    src/Editor/ProbeVolumeControls.cpp
    src/Editor/ReflectionBakeControls.cpp
    src/Editor/PathingBakeControls.cpp
    src/Scene/FileSceneAssetCatalog.cpp
    src/Scene/SceneMetadataPreparation.cpp
    src/Scene/MeshResidency.cpp
    src/Scene/CookedMeshCatalogPreparation.cpp
    src/Editor/MaterialLocate.cpp
    src/Editor/SceneObjectDuplication.cpp
    src/Editor/SceneObjectDuplicationControls.cpp
    src/Engine/EditorMembership.cpp
    src/Engine/LevelFiles.cpp
    src/Engine/LevelProxyBake.cpp
    src/Engine/WorldBakes.cpp
    src/Engine/WorldVoxelBake.cpp
    src/Engine/LevelStreamingControl.cpp
    src/Engine/EditorPersonalSettings.cpp
    src/Engine/EditorSceneLifecycle.cpp
    src/Engine/EditorProjectSettings.cpp
    src/Engine/RenderingConfigurationResolver.cpp
    src/Engine/RenderingOverrides.cpp
    src/Platform/Windows/EditorFileDialogs.cpp
    src/Scene/SceneMembershipPublication.cpp
    src/Scene/MeshResidencyPublication.cpp
    src/Scene/SceneMaterialBindingPublication.cpp
    src/Engine/ViewportMaterialAssignment.cpp
    src/DemoContent/FileBackedDemoScene.cpp
    src/assets/AssetID.cpp
    src/assets/AssetRecord.cpp
    src/assets/ProjectAssetRegistry.cpp
    src/assets/AssetRegistrySerializer.cpp
    src/assets/AssetMeta.cpp
    src/assets/ProjectAssetDiscovery.cpp
    src/assets/ProjectMissingAssetCleanup.cpp
    src/assets/ProjectAssetResolver.cpp
    src/assets/MaterialAssetSerializer.cpp
    src/assets/ProjectTextureImportService.cpp
    src/assets/PrimitiveMeshAssets.cpp
    src/assets/SurfaceUV.cpp
    src/Editor/UVTransformControls.cpp
    src/Editor/SurfaceUVControls.cpp
    src/Editor/UVTilingMigration.cpp
    src/Editor/ScenePrimitiveCreation.cpp
    src/assets/ProjectMeshImportService.cpp
    src/assets/ProjectMeshCPUCache.cpp
    src/assets/ProjectMaterialAssetService.cpp
)
# Engine.cpp exceeds the default COFF section limit (C1128): in Debug, and since AIR humidity H3 in the diagnostics-on Release too.
if(MSVC)
    set_source_files_properties(src/Engine/Engine.cpp PROPERTIES COMPILE_OPTIONS "/bigobj")
endif()

target_compile_definitions(EngineCore PRIVATE
    ENGINE_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}"
)
# Local regression code stays outside the production object library and is opt-in.
set(ENGINE_VERIFICATION_AVAILABLE OFF)
if(ENGINE_BUILD_DIAGNOSTICS)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/PackagedBootstrapVerification.cpp" OR
       NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/tests/CookedMeshVerification.cpp")
        message(FATAL_ERROR "ENGINE_BUILD_DIAGNOSTICS requires the local Git-ignored test sources.")
    endif()

    set(ENGINE_VERIFICATION_AVAILABLE ON)
    # A consistent definition across core, tests and entry points guards test-only access.
    target_compile_definitions(EngineCore PUBLIC $<$<CONFIG:Debug>:ENGINE_HAS_VERIFICATION=1>)
    # S0.1 local-only Release streaming driver (Git-ignored file; inert unless ENGINE_S0_DRIVER_LOADS is set).
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/S0ReleaseDriver.inl")
        target_compile_definitions(EngineCore PRIVATE ENGINE_HAS_S0_RELEASE_DRIVER=1)
    endif()
    # PS.3 UI verification: Dear ImGui's item hooks, recorded by the ignored verifiers (Debug only, inert by default).
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/ImGuiTestEngineHooks.cpp")
        target_compile_definitions(EngineCore PRIVATE $<$<CONFIG:Debug>:IMGUI_ENABLE_TEST_ENGINE>)
        target_sources(EngineCore PRIVATE $<$<CONFIG:Debug>:src/Engine/tests/ImGuiTestEngineHooks.cpp>)
    endif()
    add_library(EngineVerification OBJECT)
    target_link_libraries(EngineVerification PRIVATE EngineCore)
    # The hook declarations and item status flags the PS.3 UI verifier reads (declarations only; no layout change).
    target_compile_definitions(EngineVerification PRIVATE $<$<CONFIG:Debug>:IMGUI_ENABLE_TEST_ENGINE>)
    target_compile_definitions(EngineVerification PRIVATE
        ENGINE_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}"
        ENGINE_RUNTIME_DEPLOY_DIR="$<TARGET_FILE_DIR:EngineRuntime>"
    )
    # The scene-hierarchy verification unit exceeds the default COFF section limit (C1128).
    if(MSVC)
        target_compile_options(EngineVerification PRIVATE /bigobj)
    endif()
    target_sources(EngineVerification PRIVATE
        $<$<CONFIG:Debug>:src/Engine/tests/SceneEnvironmentVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/BuildGameVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/CookedMeshGPUVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/ArchiveCookedMeshVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/CookedSceneArchiveVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/PackagedSurfaceVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/CookedMeshLifecycleVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/MaterialAdmissionVerification.cpp>
        $<$<CONFIG:Debug>:src/assets/tests/CookedMeshVerification.cpp>
        $<$<CONFIG:Debug>:src/assets/tests/DevelopmentCookedMeshProviderVerification.cpp>
        $<$<CONFIG:Debug>:src/assets/tests/CookedMeshPreparationVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/MaterialLocateVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/AssetEditorTabsVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/SceneSlotVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/ViewportPanVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/VoxelEditorVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/VoxelOverlayVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/VoxelResidencyVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/VoxelQueryVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/VoxelStreamingVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/VoxelResidencyParityVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/AirPackagedParityVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/MemoryRegistryVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/AirFieldVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/AirMotorEditorVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/SceneDuplicationVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/ScenePhysicsDataVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/PrimitiveCreationVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/ColliderVisualizationVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/MarqueeSelectionVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/ScenePhysicsPersistenceVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/ColliderScaleMigrationVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/PresentationTransformVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/SceneMembershipVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/ResidencyBatchVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/MaterialBindingVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/ViewportMaterialDropVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/PackagedBootstrapVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/SceneHierarchyVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/DescriptorRecoveryVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/ThumbnailSchedulingVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/MeshImportUnitsVerification.cpp>
        $<$<CONFIG:Debug>:src/assets/tests/FbxImportParityVerification.cpp>
        $<$<CONFIG:Debug>:src/assets/tests/MeshDiskCacheVerification.cpp>
        $<$<CONFIG:Debug>:src/Engine/tests/NormalMapVerification.cpp>
    )
endif()

# Object sharing also retains static scene-registration units for editor startup.
# Both executables use one implementation; only the entry point selects capabilities.
# M0b.1 local-only Release smoke test: the real memory registry, linked as in the Editor.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Debug/tests/MemoryRegistryReleaseSmoke.cpp")
    add_executable(MemoryRegistryReleaseSmoke src/Debug/tests/MemoryRegistryReleaseSmoke.cpp src/Debug/MemoryRegistry.cpp
        src/Debug/MemoryMonitor.cpp)
    target_link_libraries(MemoryRegistryReleaseSmoke PRIVATE EngineCore)
endif()

add_executable(Engine src/main.cpp)
# main.cpp exceeds the Debug section limit in diagnostics-on builds (C1128), as Engine.cpp does.
set_source_files_properties(src/main.cpp PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Debug>:/bigobj>")
# M0b.1: the Editor alone links the real GPU memory registry. As an object file it takes precedence over the
# EngineMemoryRegistryDisabled library member that every other EngineCore consumer (EngineRuntime, tests) resolves.
target_sources(Engine PRIVATE src/Debug/MemoryRegistry.cpp src/Debug/MemoryMonitor.cpp src/Debug/MemoryProfilerWindow.cpp)
target_link_libraries(Engine PRIVATE EngineCore)
engine_use_agility(Engine)

if(ENGINE_VERIFICATION_AVAILABLE)
    target_link_libraries(Engine PRIVATE $<$<CONFIG:Debug>:EngineVerification>)
endif()
add_executable(EngineRuntime WIN32 src/runtime_main.cpp)
# Asset editor stage 2: Engine.h's includes put runtime_main.cpp over the Debug section limit, as for Engine.cpp.
set_source_files_properties(src/runtime_main.cpp PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Debug>:/bigobj>")
target_link_libraries(EngineRuntime PRIVATE EngineCore shell32)
engine_use_agility(EngineRuntime)
if(ENGINE_VERIFICATION_AVAILABLE)
    target_link_libraries(EngineRuntime PRIVATE $<$<CONFIG:Debug>:EngineVerification>)
endif()
add_dependencies(Engine EngineRuntime)

if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/AS2ApplicationSmokeTests.cpp")
    add_executable(AS2ApplicationSmokeTests src/Engine/tests/AS2ApplicationSmokeTests.cpp)
    target_link_libraries(AS2ApplicationSmokeTests PRIVATE EngineCore)
    engine_use_agility(AS2ApplicationSmokeTests)
    if(ENGINE_VERIFICATION_AVAILABLE)
        target_link_libraries(AS2ApplicationSmokeTests PRIVATE $<$<CONFIG:Debug>:EngineVerification>)
    endif()
endif()
target_compile_definitions(EngineCore PRIVATE ENGINE_RUNTIME_DEPLOY_DIR="$<TARGET_FILE_DIR:EngineRuntime>")

# Local-only Camera data/persistence regression; clean clones do not need test sources.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/CameraDataTests.cpp")
    add_executable(CameraDataTests src/Engine/tests/CameraDataTests.cpp)
    target_link_libraries(CameraDataTests PRIVATE EngineCore)

    if(ENGINE_VERIFICATION_AVAILABLE)
        target_link_libraries(CameraDataTests PRIVATE $<$<CONFIG:Debug>:EngineVerification>)
    endif()
endif()

# Local-only Audio.2A scene audio data regression (components, codecs, audio world poses).
# AIR.3 local-only regression: Air Motor validation, scene and cooked round trips. Run in Release.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/AirMotorSceneTests.cpp")
    add_executable(AirMotorSceneTests src/Engine/tests/AirMotorSceneTests.cpp)
    target_link_libraries(AirMotorSceneTests PRIVATE EngineCore)
    target_compile_definitions(AirMotorSceneTests PRIVATE ENGINE_SOURCE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}")
endif()

if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/AudioSceneDataTests.cpp")
    add_executable(AudioSceneDataTests src/Engine/tests/AudioSceneDataTests.cpp)
    target_link_libraries(AudioSceneDataTests PRIVATE EngineCore)
endif()

# M8.2 local-only regression: baked reflection assets, fingerprints, stale detection, planning and cleanup, same guard.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/ReflectionBakeTests.cpp")
    add_executable(ReflectionBakeTests src/Engine/tests/ReflectionBakeTests.cpp)
    target_link_libraries(ReflectionBakeTests PRIVATE EngineCore)
endif()

# World streaming local-only regression: a World's voxel bake in parts against one bake of everything. CPU only; run in Release.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/WorldVoxelBakeTests.cpp")
    add_executable(WorldVoxelBakeTests src/Engine/tests/WorldVoxelBakeTests.cpp)
    target_link_libraries(WorldVoxelBakeTests PRIVATE EngineCore)
endif()

# VX.4B local-only regression: voxel participation, scene capture, bake jobs and project persistence. Run in Release.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/VoxelSceneTests.cpp")
    add_executable(VoxelSceneTests src/Engine/tests/VoxelSceneTests.cpp)
    target_link_libraries(VoxelSceneTests PRIVATE EngineCore)
endif()

# R1.5 local-only regression: moving-solid participation policy, scene schema 27 and cooked payload 37, request-level parity.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/MovingSolidParticipationTests.cpp")
    add_executable(MovingSolidParticipationTests src/Engine/tests/MovingSolidParticipationTests.cpp)
    target_link_libraries(MovingSolidParticipationTests PRIVATE EngineCore)
endif()

# W1.1 local-only regression: scene schema 28 (explicit kind, canonical GUID ids when written), historical schemas as Local
# Levels, refused legacy saves, the World open guard and BuildGame::SceneIdentity. Run with an output directory.
# ECS phase 3 local-only differential test of the scene component codec (hand-written blocks vs descriptors, then goldens).
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Scene/tests/SceneCodecDifferentialTests.cpp")
    add_executable(SceneCodecDifferentialTests src/Scene/tests/SceneCodecDifferentialTests.cpp)
    target_link_libraries(SceneCodecDifferentialTests PRIVATE EngineCore)
endif()

# ECS phase 9 (9g-1) local-only test of the cooked component codec (DescriptorBinary): round trips over scene corpora, determinism,
# and the reader's refusals. Usage: DescriptorBinaryTests <scene dir> [<scene dir> ...]
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Scene/tests/DescriptorBinaryTests.cpp")
    add_executable(DescriptorBinaryTests src/Scene/tests/DescriptorBinaryTests.cpp)
    target_link_libraries(DescriptorBinaryTests PRIVATE EngineCore)
    # No incremental link file (about 260 MB per Debug test exe).
    target_link_options(DescriptorBinaryTests PRIVATE "$<$<CONFIG:Debug>:/INCREMENTAL:NO>")
endif()

# Matter MP0, local-only CPU tests (substances, Matter components, the pool's ranges and eviction, edges, drag, spawn clocks).
# Usage: MatterTests, or MatterTests --write-presets <dir>
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/MatterTests.cpp")
    add_executable(MatterTests src/Renderer/tests/MatterTests.cpp)
    target_link_libraries(MatterTests PRIVATE EngineCore)
    target_link_options(MatterTests PRIVATE "$<$<CONFIG:Debug>:/INCREMENTAL:NO>")
endif()

# World streaming, local-only test of saved games (SaveGames): round trip, an older version, refusals, slots. Usage: SaveGameTests <output dir>
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Scene/tests/SaveGameTests.cpp")
    add_executable(SaveGameTests src/Scene/tests/SaveGameTests.cpp)
    target_link_libraries(SaveGameTests PRIVATE EngineCore)
    target_link_options(SaveGameTests PRIVATE "$<$<CONFIG:Debug>:/INCREMENTAL:NO>")
endif()

# ECS phase 9 (9g-2) local-only pins: the v1 cooked-scene bytes (CookedSceneV1BytesTests) and the v2 cooked level codec
# (CookedLevelTests). Usage: <exe> <scene dir> [<scene dir> ...]
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/tests/CookedSceneV1BytesTests.cpp")
    add_executable(CookedSceneV1BytesTests src/assets/tests/CookedSceneV1BytesTests.cpp)
    target_link_libraries(CookedSceneV1BytesTests PRIVATE EngineCore)
    # No incremental link file (about 260 MB per Debug test exe).
    target_link_options(CookedSceneV1BytesTests PRIVATE "$<$<CONFIG:Debug>:/INCREMENTAL:NO>")
endif()

if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/tests/CookedLevelTests.cpp")
    add_executable(CookedLevelTests src/assets/tests/CookedLevelTests.cpp)
    target_link_libraries(CookedLevelTests PRIVATE EngineCore)
    # No incremental link file (about 260 MB per Debug test exe).
    target_link_options(CookedLevelTests PRIVATE "$<$<CONFIG:Debug>:/INCREMENTAL:NO>")
endif()

# UV tiling per mesh and object (U1-U3): data, resolution, primitive and bake checks (no GPU). Usage: SurfaceUVTests
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/tests/SurfaceUVTests.cpp")
    add_executable(SurfaceUVTests src/assets/tests/SurfaceUVTests.cpp)
    target_link_libraries(SurfaceUVTests PRIVATE EngineCore)
    target_link_options(SurfaceUVTests PRIVATE "$<$<CONFIG:Debug>:/INCREMENTAL:NO>")
endif()

# M-14 local-only: the cook's source material key check (CookedSurface::ReadSourceMaterial). Usage: <exe>
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/tests/CookedSurfaceSourceMaterialTests.cpp")
    add_executable(CookedSurfaceSourceMaterialTests src/assets/tests/CookedSurfaceSourceMaterialTests.cpp)
    target_link_libraries(CookedSurfaceSourceMaterialTests PRIVATE EngineCore)
    # No incremental link file (about 260 MB per Debug test exe).
    target_link_options(CookedSurfaceSourceMaterialTests PRIVATE "$<$<CONFIG:Debug>:/INCREMENTAL:NO>")
endif()

if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/tests/CookedArchiveDispatchTests.cpp")
    add_executable(CookedArchiveDispatchTests src/assets/tests/CookedArchiveDispatchTests.cpp)
    target_link_libraries(CookedArchiveDispatchTests PRIVATE EngineCore)
    # No incremental link file (about 260 MB per Debug test exe).
    target_link_options(CookedArchiveDispatchTests PRIVATE "$<$<CONFIG:Debug>:/INCREMENTAL:NO>")
endif()

# ECS phase 9 (9h-6) local-only one-off: writes the built-in scenes (Sphere Grid, Mirror Test) into assets/.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/DemoContent/tests/BuiltinSceneGenerator.cpp")
    add_executable(BuiltinSceneGenerator src/DemoContent/tests/BuiltinSceneGenerator.cpp)
    target_link_libraries(BuiltinSceneGenerator PRIVATE EngineCore)
    target_link_options(BuiltinSceneGenerator PRIVATE "$<$<CONFIG:Debug>:/INCREMENTAL:NO>")
endif()

if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Scene/tests/SceneKindTests.cpp")
    add_executable(SceneKindTests src/Scene/tests/SceneKindTests.cpp)
    target_link_libraries(SceneKindTests PRIVATE EngineCore)
endif()

# W1.2/W1.3 local-only regression: scene asset registration (AssetType::Scene, ProjectSceneAssets) and legacy scene migration
# on isolated projects. Run with an output directory.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/tests/SceneAssetTests.cpp")
    add_executable(SceneAssetTests src/assets/tests/SceneAssetTests.cpp)
    target_link_libraries(SceneAssetTests PRIVATE EngineCore)
endif()

# Assets in any folder local-only regression: materials, meshes and scripts in any folder, reserved Engine folders, registry
# schema 12. Run with an output directory and a fixture .fbx.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/tests/AssetFoldersTests.cpp")
    add_executable(AssetFoldersTests src/assets/tests/AssetFoldersTests.cpp)
    target_link_libraries(AssetFoldersTests PRIVATE EngineCore)
endif()

# Assets in any folder stage B+C local-only regression: .meta sidecars, migration, discovery (moves, deletes, duplicates, D7
# relinks), registry rebuilt from .meta files and the live watcher. Run with an output directory.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/tests/AssetMetaTests.cpp")
    add_executable(AssetMetaTests src/assets/tests/AssetMetaTests.cpp)
    target_link_libraries(AssetMetaTests PRIVATE EngineCore)
endif()

# Assets in any folder stage D local-only regression: the shared flat asset picker on a headless ImGui context.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Editor/tests/AssetPickerTests.cpp")
    add_executable(AssetPickerTests src/Editor/tests/AssetPickerTests.cpp)
    target_link_libraries(AssetPickerTests PRIVATE EngineCore)
endif()

# Assets in any folder follow-up F2 local-only regression: "Clean up missing assets" (module + confirmation dialog on a headless
# ImGui context). Run with an output directory.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/tests/MissingAssetCleanupTests.cpp")
    add_executable(MissingAssetCleanupTests src/assets/tests/MissingAssetCleanupTests.cpp)
    target_link_libraries(MissingAssetCleanupTests PRIVATE EngineCore)
endif()

# W2 local-only regression: World/Local membership schema, ProjectSceneMembership operations, invariants and recovery.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/tests/SceneMembershipTests.cpp")
    add_executable(SceneMembershipTests src/assets/tests/SceneMembershipTests.cpp)
    target_link_libraries(SceneMembershipTests PRIVATE EngineCore)
endif()

# World streaming local-only regression: a Local Level's distant stand-in, its mesh and baked textures. CPU only.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/tests/LevelProxyTests.cpp")
    add_executable(LevelProxyTests src/assets/tests/LevelProxyTests.cpp)
    target_link_libraries(LevelProxyTests PRIVATE EngineCore)
endif()

if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/tests/LevelProxyBakeTests.cpp")
    add_executable(LevelProxyBakeTests src/assets/tests/LevelProxyBakeTests.cpp)
    target_link_libraries(LevelProxyBakeTests PRIVATE EngineCore)
endif()

# World streaming local-only regression: moving objects between levels and splitting a level into a grid. CPU only.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/tests/LevelEditingTests.cpp")
    add_executable(LevelEditingTests src/assets/tests/LevelEditingTests.cpp)
    target_link_libraries(LevelEditingTests PRIVATE EngineCore)
endif()

# W3 local-only regression: Local Level environment overrides and standalone environment resolution.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Scene/tests/SceneEnvironmentTests.cpp")
    add_executable(SceneEnvironmentTests src/Scene/tests/SceneEnvironmentTests.cpp)
    target_link_libraries(SceneEnvironmentTests PRIVATE EngineCore)
endif()

# Physical sky S0/S1 local-only regression: PhysicalSkySettings validation, scene JSON and cooked round trips and old files, the
# Sky group's World/Local resolution, and the float64 atmosphere's transmittance against the design's reference model. CPU only.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Scene/tests/PhysicalSkyTests.cpp")
    add_executable(PhysicalSkyTests src/Scene/tests/PhysicalSkyTests.cpp)
    target_link_libraries(PhysicalSkyTests PRIVATE EngineCore)
    target_compile_definitions(PhysicalSkyTests PRIVATE ENGINE_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
endif()

# Post processing (build/postfx) local-only regression: settings defaults (all off), validation, scene JSON / cooked / project round
# trips, Post Volume blending; later the grading LUT bake and depth of field maths. CPU only.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Scene/tests/PostProcessTests.cpp")
    add_executable(PostProcessTests src/Scene/tests/PostProcessTests.cpp)
    target_link_libraries(PostProcessTests PRIVATE EngineCore)
endif()

# Atmosphere and weather S-20 local-only regression: weather settings and profiles, the field and its planner, the column physics
# (LCL, CAPE, conservation) and the simulation tiers. CPU only.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Weather/tests/WeatherTests.cpp")
    add_executable(WeatherTests src/Weather/tests/WeatherTests.cpp)
    target_link_libraries(WeatherTests PRIVATE EngineCore zstd)
    target_compile_definitions(WeatherTests PRIVATE ENGINE_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
endif()

# Streaming phase 1 (p1-04) local-only regression: texture preparation (source pins, mip ranges from the cache, DDS sources and
# archives). Its own build of the service has the test hooks, so it links EngineCore's objects without that one. CPU only.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/tests/TexturePreparation/TexturePreparationTests.cpp")
    add_executable(TexturePreparationTests src/assets/tests/TexturePreparation/TexturePreparationTests.cpp
        src/assets/ProjectTexturePreparationService.cpp src/Core/tests/NoErrorDialogs.cpp
        $<FILTER:$<TARGET_OBJECTS:EngineCore>,EXCLUDE,ProjectTexturePreparationService>)
    target_include_directories(TexturePreparationTests PRIVATE $<TARGET_PROPERTY:EngineCore,INTERFACE_INCLUDE_DIRECTORIES>)
    target_link_libraries(TexturePreparationTests PRIVATE $<GENEX_EVAL:$<TARGET_PROPERTY:EngineCore,INTERFACE_LINK_LIBRARIES>>)
    target_compile_definitions(TexturePreparationTests PRIVATE NOMINMAX ENGINE_TEXTURE_PREPARATION_TESTS)
endif()

# W4 local-only regression: composite World construction (identity, placement roots, sun policy, refusals).
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Scene/tests/CompositeWorldTests.cpp")
    add_executable(CompositeWorldTests src/Scene/tests/CompositeWorldTests.cpp)
    target_link_libraries(CompositeWorldTests PRIVATE EngineCore)
    target_compile_definitions(CompositeWorldTests PRIVATE ENGINE_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
endif()

# Streaming local-only check: reads a generated test World (src/Engine/tests/StreamingWorld) with the project and scene readers.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/StreamingWorld/GeneratedWorldTests.cpp")
    add_executable(GeneratedWorldTests src/Engine/tests/StreamingWorld/GeneratedWorldTests.cpp)
    target_link_libraries(GeneratedWorldTests PRIVATE EngineCore)
    engine_use_agility(GeneratedWorldTests)
    target_compile_definitions(GeneratedWorldTests PRIVATE ENGINE_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
endif()

# ECS phase 9 (9h-5) local-only regression: the render slot table's dual writes against Scene over corpus scenes and a World.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Scene/tests/RenderSlotTableTests.cpp")
    add_executable(RenderSlotTableTests src/Scene/tests/RenderSlotTableTests.cpp)
    target_link_libraries(RenderSlotTableTests PRIVATE EngineCore)
endif()

# B5 local-only regression: project asset reconciliation startup services (missing assets, transaction recovery). Run with an
# output directory.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/tests/ProjectAssetReconciliationVerification.cpp")
    add_executable(ProjectAssetReconciliationVerification src/assets/tests/ProjectAssetReconciliationVerification.cpp)
    target_link_libraries(ProjectAssetReconciliationVerification PRIVATE EngineCore)
    target_compile_definitions(ProjectAssetReconciliationVerification PRIVATE NOMINMAX)
endif()

# R1.4a local-only regression: cooked voxel bake (payload 36), Build Game's voxel bake check and entries, the archive voxel store.
# Run in Release with an output directory, the deployed shader directory and the runtime directory.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/VoxelArchiveTests.cpp")
    add_executable(VoxelArchiveTests src/Engine/tests/VoxelArchiveTests.cpp)
    target_link_libraries(VoxelArchiveTests PRIVATE EngineCore)
endif()

# VX.4C.2 local-only regression: the voxel overlay build against an independent oracle. Run in Release.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/VoxelOverlayTests.cpp")
    add_executable(VoxelOverlayTests src/Engine/tests/VoxelOverlayTests.cpp)
    target_link_libraries(VoxelOverlayTests PRIVATE EngineCore)
endif()

# M8.3 local-only regression: real Steam Audio baking through AudioSystem and ReflectionBakeJobs, same guard.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/ReflectionBakeJobTests.cpp")
    add_executable(ReflectionBakeJobTests src/Engine/tests/ReflectionBakeJobTests.cpp)
    target_link_libraries(ReflectionBakeJobTests PRIVATE EngineCore)
    target_include_directories(ReflectionBakeJobTests PRIVATE "${ENGINE_STEAMAUDIO_INCLUDE_DIR}")

    if(ENGINE_STEAMAUDIO_AVAILABLE)
        target_compile_definitions(ReflectionBakeJobTests PRIVATE ENGINE_HAS_STEAMAUDIO=1)
    endif()

    engine_deploy_fmod(ReflectionBakeJobTests)
    engine_deploy_steamaudio(ReflectionBakeJobTests)
endif()

# M9.4 local-only regression: pathing bakes through AudioSystem, the .bakedpathing asset and PathingBakes, same guard.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/PathingBakeTests.cpp")
    add_executable(PathingBakeTests src/Engine/tests/PathingBakeTests.cpp)
    target_link_libraries(PathingBakeTests PRIVATE EngineCore)
    target_include_directories(PathingBakeTests PRIVATE "${ENGINE_STEAMAUDIO_INCLUDE_DIR}")

    if(ENGINE_STEAMAUDIO_AVAILABLE)
        target_compile_definitions(PathingBakeTests PRIVATE ENGINE_HAS_STEAMAUDIO=1)
    endif()

    engine_deploy_fmod(PathingBakeTests)
    engine_deploy_steamaudio(PathingBakeTests)
endif()

# Local-only E.4 regression: single-object inspection capture equals the full-scene capture, same guard as CameraDataTests.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/ObjectInspectionCaptureTests.cpp")
    add_executable(ObjectInspectionCaptureTests src/Engine/tests/ObjectInspectionCaptureTests.cpp)
    target_link_libraries(ObjectInspectionCaptureTests PRIVATE EngineCore)

    if(ENGINE_VERIFICATION_AVAILABLE)
        target_link_libraries(ObjectInspectionCaptureTests PRIVATE $<$<CONFIG:Debug>:EngineVerification>)
    endif()
endif()

# Local-only F.3 asset-browser script-lookup regression, same guard as the other diagnostics tests.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/AssetBrowserScriptLookupTests.cpp")
    add_executable(AssetBrowserScriptLookupTests src/Engine/tests/AssetBrowserScriptLookupTests.cpp)
    target_link_libraries(AssetBrowserScriptLookupTests PRIVATE EngineCore)
endif()

# Local-only LIGHT.1 data/persistence/lighting/wireframe regression, same guard as CameraDataTests.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/LightDataTests.cpp")
    add_executable(LightDataTests src/Engine/tests/LightDataTests.cpp)
    target_link_libraries(LightDataTests PRIVATE EngineCore)

    if(ENGINE_VERIFICATION_AVAILABLE)
        target_link_libraries(LightDataTests PRIVATE $<$<CONFIG:Debug>:EngineVerification>)
    endif()
endif()
# Local-only R.9I.3A classification verification; no production shader dependency.
# Local-only RTXPT.3 Batch 1 RTXDI foundation verification (headless D3D12), same guard as LightDataTests.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/RtxdiFoundationTests.cpp")
    add_executable(RtxdiFoundationTests src/Renderer/tests/RtxdiFoundationTests.cpp)
    target_link_libraries(RtxdiFoundationTests PRIVATE EngineCore)
    engine_use_agility(RtxdiFoundationTests)
    target_compile_definitions(RtxdiFoundationTests PRIVATE ENGINE_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}"
        ENGINE_RTXDI_INCLUDE="${ENGINE_RTXDI_ROOT}/Include")
endif()
# Local-only M4.1 shared light-sampling verification (headless D3D12), same guard as RtxdiFoundationTests.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/LightSamplingTests.cpp")
    add_executable(LightSamplingTests src/Renderer/tests/LightSamplingTests.cpp)
    target_link_libraries(LightSamplingTests PRIVATE EngineCore)
    engine_use_agility(LightSamplingTests)
    target_compile_definitions(LightSamplingTests PRIVATE ENGINE_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
endif()
# Local-only NVIDIA SHARC Checkpoint A radiance precision probe (headless D3D12), same guard; needs the SHARC checkout.
if(ENGINE_BUILD_DIAGNOSTICS AND ENGINE_SHARC_AVAILABLE AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/SharcPrecisionTests.cpp")
    add_executable(SharcPrecisionTests src/Renderer/tests/SharcPrecisionTests.cpp)
    target_link_libraries(SharcPrecisionTests PRIVATE EngineCore)
    engine_use_agility(SharcPrecisionTests)
    target_compile_definitions(SharcPrecisionTests PRIVATE ENGINE_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}"
        ENGINE_SHARC_INCLUDE="${ENGINE_SHARC_ROOT}/include")
endif()
# Local-only path-trace DXR library reuse regression (headless D3D12), same guard.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/PathTraceLibraryReuseTests.cpp")
    add_executable(PathTraceLibraryReuseTests src/Renderer/tests/PathTraceLibraryReuseTests.cpp)
    target_link_libraries(PathTraceLibraryReuseTests PRIVATE EngineCore)
    engine_use_agility(PathTraceLibraryReuseTests)
endif()
# Local-only ReGIR presampling regression (CPU), same guard.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/ReGIRTests.cpp")
    add_executable(ReGIRTests src/Renderer/tests/ReGIRTests.cpp)
    target_link_libraries(ReGIRTests PRIVATE EngineCore)
    engine_use_agility(ReGIRTests)
endif()
# Local-only BSDF-aware temporal NEE T0 CPU prototype study, same guard.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/NeeT0Study.cpp")
    add_executable(NeeT0Study src/Renderer/tests/NeeT0Study.cpp)
    target_link_libraries(NeeT0Study PRIVATE EngineCore)
    engine_use_agility(NeeT0Study)
endif()
# Local-only workload guard estimate regression (pure arithmetic), same guard.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/WorkloadGuardTests.cpp")
    add_executable(WorkloadGuardTests src/Renderer/tests/WorkloadGuardTests.cpp)
    target_link_libraries(WorkloadGuardTests PRIVATE EngineCore)
    engine_use_agility(WorkloadGuardTests)
endif()
# Local-only shader-variant table regression (headless DXC), same guard.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/ShaderVariantTests.cpp")
    add_executable(ShaderVariantTests src/Renderer/tests/ShaderVariantTests.cpp)
    target_link_libraries(ShaderVariantTests PRIVATE EngineCore)
    engine_use_agility(ShaderVariantTests)
endif()
# Local-only async DXR preparation Gate 1 compile-worker regression (headless DXC), same guard.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/ShaderLibraryCompileWorkerTests.cpp")
    add_executable(ShaderLibraryCompileWorkerTests src/Renderer/tests/ShaderLibraryCompileWorkerTests.cpp)
    target_link_libraries(ShaderLibraryCompileWorkerTests PRIVATE EngineCore)
    engine_use_agility(ShaderLibraryCompileWorkerTests)
endif()
# Local-only async DXR preparation Gate 2 regressions: transition logic (pure) and pass preparation
# (headless D3D12), same guard.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/LightingModeTransitionTests.cpp")
    add_executable(LightingModeTransitionTests src/Renderer/tests/LightingModeTransitionTests.cpp)
    target_link_libraries(LightingModeTransitionTests PRIVATE EngineCore)
    engine_use_agility(LightingModeTransitionTests)
endif()
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/PathTraceAsyncPreparationTests.cpp")
    add_executable(PathTraceAsyncPreparationTests src/Renderer/tests/PathTraceAsyncPreparationTests.cpp)
    target_link_libraries(PathTraceAsyncPreparationTests PRIVATE EngineCore)
    engine_use_agility(PathTraceAsyncPreparationTests)
endif()
# Local-only BT.3 regression: DXR worker activity counters on the real workers, same guard.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/DxrWorkerActivityTests.cpp")
    add_executable(DxrWorkerActivityTests src/Renderer/tests/DxrWorkerActivityTests.cpp)
    target_link_libraries(DxrWorkerActivityTests PRIVATE EngineCore)
    engine_use_agility(DxrWorkerActivityTests)
endif()
# Local-only async DXR preparation Gate 3 Editor presentation regression (pure logic), same guard.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Debug/tests/LightingModeTransitionPresentationTests.cpp")
    add_executable(LightingModeTransitionPresentationTests src/Debug/tests/LightingModeTransitionPresentationTests.cpp)
    target_link_libraries(LightingModeTransitionPresentationTests PRIVATE EngineCore)
    engine_use_agility(LightingModeTransitionPresentationTests)
endif()
# Local-only Phase 0 residency candidate allocator-wait regression (headless D3D12), same guard.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/CommandContextFrameFenceTests.cpp")
    add_executable(CommandContextFrameFenceTests src/Renderer/tests/CommandContextFrameFenceTests.cpp)
    target_link_libraries(CommandContextFrameFenceTests PRIVATE EngineCore)
    engine_use_agility(CommandContextFrameFenceTests)
endif()
# Local-only close-range displacement CPU reference (watertightness, nesting, pops, edge rule), same guard.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/DisplacementReferenceTests.cpp")
    add_executable(DisplacementReferenceTests src/Renderer/tests/DisplacementReferenceTests.cpp
        src/Renderer/MeshDisplacementAdjacency.cpp)
    target_include_directories(DisplacementReferenceTests PRIVATE src)
    target_link_libraries(DisplacementReferenceTests PRIVATE meshoptimizer)
    target_compile_definitions(DisplacementReferenceTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
# Local-only Phase 1 shared residency validation regression (headless D3D12), same guard.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Scene/tests/ResidencyValidationPassTests.cpp")
    add_executable(ResidencyValidationPassTests src/Scene/tests/ResidencyValidationPassTests.cpp)
    target_link_libraries(ResidencyValidationPassTests PRIVATE EngineCore)
    engine_use_agility(ResidencyValidationPassTests)
    target_compile_definitions(ResidencyValidationPassTests PRIVATE ENGINE_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
endif()
# Local-only acceleration-structure memory pool regression (software D3D12 device), same guard.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer/tests/BLASMemoryPoolTests.cpp")
    add_executable(BLASMemoryPoolTests src/Renderer/tests/BLASMemoryPoolTests.cpp)
    target_link_libraries(BLASMemoryPoolTests PRIVATE EngineCore)
    engine_use_agility(BLASMemoryPoolTests)
endif()
# Local-only headless Build Game Agility deployment and ownership regression, same guard.
if(ENGINE_BUILD_DIAGNOSTICS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Engine/tests/BuildGameDeploymentTests.cpp")
    add_executable(BuildGameDeploymentTests src/Engine/tests/BuildGameDeploymentTests.cpp)
    target_link_libraries(BuildGameDeploymentTests PRIVATE EngineCore)
endif()
set_target_properties(EngineRuntime PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/Game/$<CONFIG>"
)

# Runtime deployment contains binaries only. Archives are supplied by the offline cook.
add_custom_command(TARGET EngineRuntime POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/external/NRD/Lib/$<CONFIG>/NRD.dll"
        "${CMAKE_CURRENT_SOURCE_DIR}/external/NRI/Lib/$<CONFIG>/NRI.dll"
        $<TARGET_FILE:assimp>
        $<TARGET_FILE:DirectXTex>
        $<TARGET_FILE_DIR:EngineRuntime>
    COMMENT "Copying packaged runtime DLL dependencies (no development assets)"
    VERBATIM
)
engine_deploy_dxc(EngineRuntime)
engine_deploy_directstorage(EngineRuntime)

add_custom_command(
    TARGET Engine
    POST_BUILD

    COMMAND ${CMAKE_COMMAND} -E remove_directory
        "$<TARGET_FILE_DIR:Engine>/assets"

    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/assets"
        "$<TARGET_FILE_DIR:Engine>/assets"

    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/external/NRD/Lib/$<CONFIG>/NRD.dll"
        "$<TARGET_FILE_DIR:Engine>/NRD.dll"

    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/external/NRI/Lib/$<CONFIG>/NRI.dll"
        "$<TARGET_FILE_DIR:Engine>/NRI.dll"

    COMMAND ${CMAKE_COMMAND} -E make_directory
        "$<TARGET_FILE_DIR:Engine>/assets/Shaders/NRD"

    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/external/NRD/Shaders/NRD.hlsli"
        "${CMAKE_CURRENT_SOURCE_DIR}/external/NRD/Shaders/NRDConfig.hlsli"
        "$<TARGET_FILE_DIR:Engine>/assets/Shaders/NRD"

    # Deploy NVIDIA RTXDI shader headers for runtime DXC compilation.
    # The SDK remains outside the Engine source repository.
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${ENGINE_RTXDI_ROOT}/Include/Rtxdi"
        "$<TARGET_FILE_DIR:Engine>/assets/Shaders/Rtxdi"

    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:assimp>
        $<TARGET_FILE_DIR:Engine>

    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:DirectXTex>
        $<TARGET_FILE_DIR:Engine>

    COMMENT "Copying runtime assets and dependencies"
)

# NVIDIA SHARC headers, Editor only (after the asset copy above, which replaces assets/). See ENGINE_SHARC_ROOT.
if(ENGINE_SHARC_AVAILABLE)
    add_custom_command(
        TARGET Engine
        POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:Engine>/assets/Shaders/Sharc"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ENGINE_SHARC_HEADER_PATHS}
            "$<TARGET_FILE_DIR:Engine>/assets/Shaders/Sharc"
        COMMENT "Deploying NVIDIA SHARC v1.8.3 shader headers (Editor only)"
        VERBATIM
    )
endif()

engine_deploy_dxc(Engine)
engine_deploy_directstorage(Engine)
# The Editor and (PS.5E) the packaged runtime both initialize DLSS. EngineRuntime's directory gets the SDK's production
# runtime too; Build Game ships it only in games whose saved settings can use DLSS (BuildGame.cpp DeployRuntimeFiles).
engine_deploy_dlss(Engine)
engine_deploy_dlss(EngineRuntime)
# RR.1A, cooked-game port: DLSS Ray Reconstruction's and Frame Generation's runtimes beside both executables. Build Game
# ships each from EngineRuntime's directory only in games whose saved settings use it (BuildGame.cpp DeployRuntimeFiles).
engine_deploy_dlss_rr(Engine)
engine_deploy_omm(Engine)
engine_deploy_dlss_rr(EngineRuntime)
engine_deploy_dlss_fg(Engine)
engine_deploy_dlss_fg(EngineRuntime)
# Both executables start audio. The Editor uses FMOD's logging DLLs in Debug; EngineRuntime, whose directory Build Game
# deploys games from, always uses the production DLLs (cmake/FMOD.cmake, ENGINE_FMOD_LOGGING).
set_target_properties(Engine PROPERTIES ENGINE_FMOD_LOGGING ON)
engine_deploy_fmod(Engine)
engine_deploy_fmod(EngineRuntime)
# SA.1: both executables run Steam Audio. EngineRuntime's directory is Build Game's source; a game receives the runtime only when
# its saved settings enable Steam Audio (BuildGame.cpp DeployRuntimeFiles).
engine_deploy_steamaudio(Engine)
engine_deploy_steamaudio(EngineRuntime)

# Agility SDK D3D12 headers take precedence over the Windows SDK copies.
target_include_directories(EngineCore BEFORE PUBLIC "${ENGINE_AGILITY_SDK_INCLUDE_DIR}")
engine_configure_dlss(EngineCore)
engine_configure_nvapi(EngineCore)
engine_configure_omm(EngineCore)
target_compile_definitions(EngineCore PRIVATE ENGINE_AGILITY_SDK_VERSION=${ENGINE_AGILITY_SDK_VERSION}
    ENGINE_AGILITY_SDK_PACKAGE_VERSION="${ENGINE_AGILITY_SDK_PACKAGE_VERSION}")

# Mesh loading P2b: ModelImporter's ufbx path triangulates polygons with Assimp's earcut header.
target_include_directories(EngineCore PRIVATE "${assimp_SOURCE_DIR}/contrib/earcut-hpp")

target_include_directories(EngineCore
    PUBLIC
        src
        external/imgui
        external/ImGuizmo
        external/stb
        external/bc7e
        external/NRD/Include
        external/NRD/Integration
        external/NRI/Include
    PRIVATE
        "${ENGINE_DIRECTSTORAGE_INCLUDE_DIR}"
)

target_link_libraries(EngineCore
    PUBLIC
        EngineMemoryRegistryDisabled
        EnginePhysics
        EngineWeatherCore
        EngineScripting
        EngineScriptAssets
        EngineAudio
        EngineEcs
        Rtxdi
        shell32
        ole32
        bcrypt
        dxgi
        d3d12
        d2d1
        windowscodecs
        EngineDXC

        "$<$<CONFIG:Debug>:${CMAKE_CURRENT_SOURCE_DIR}/external/NRD/Lib/Debug/NRD.lib>"
        "$<$<CONFIG:Release>:${CMAKE_CURRENT_SOURCE_DIR}/external/NRD/Lib/Release/NRD.lib>"

        "$<$<CONFIG:Debug>:${CMAKE_CURRENT_SOURCE_DIR}/external/NRI/Lib/Debug/NRI.lib>"
        "$<$<CONFIG:Release>:${CMAKE_CURRENT_SOURCE_DIR}/external/NRI/Lib/Release/NRI.lib>"

        assimp
        ufbx
        meshoptimizer
        zstd
        DirectXTex
        nlohmann_json
)

include(cmake/RuntimeNotices.cmake)

foreach(application IN ITEMS Engine EngineRuntime)
    add_custom_command(TARGET ${application} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_BINARY_DIR}/AngelScriptNotices.txt" "$<TARGET_FILE_DIR:${application}>/AngelScriptNotices.txt"
        VERBATIM
    )
endforeach()

# MSVC compiles the C++ sources of each Engine-owned target in parallel (/MP12; MSBuild -m still runs
# targets side by side). Only targets defined in Engine's own directories are changed: FetchContent
# dependencies and RTXDI live in their own directories, and the AngelScript add-on targets compile
# third-party sources. /MP changes scheduling only, never generated code.
set(engine_serial_compile_targets EngineScriptString EngineScriptBuilder)

foreach(engine_directory IN ITEMS "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/src/Physics")
    get_property(engine_directory_targets DIRECTORY "${engine_directory}" PROPERTY BUILDSYSTEM_TARGETS)

    foreach(engine_target IN LISTS engine_directory_targets)
        get_target_property(engine_target_type ${engine_target} TYPE)
        set(engine_compiled_types EXECUTABLE STATIC_LIBRARY SHARED_LIBRARY MODULE_LIBRARY OBJECT_LIBRARY)

        if(engine_target_type IN_LIST engine_compiled_types AND NOT engine_target IN_LIST engine_serial_compile_targets)
            target_compile_options(${engine_target} PRIVATE $<$<COMPILE_LANG_AND_ID:CXX,MSVC>:/MP12>)
        endif()
    endforeach()
endforeach()

# Scene environment persistence, GPU binding and RTXDI light-set regression.
if(ENGINE_BUILD_DIAGNOSTICS)
    add_executable(SceneLightingEnvironmentTests tools/validation/SceneLightingEnvironmentCheck.cpp)
    target_link_libraries(SceneLightingEnvironmentTests PRIVATE EngineCore)
    engine_use_agility(SceneLightingEnvironmentTests)
endif()

# Local test executables never open a dialog on the desktop (abort, CRT assert, Windows Error Reporting): every executable target
# built from a tests/ source also compiles the local-only src/Core/tests/NoErrorDialogs.cpp, when it exists. The Engine and
# EngineRuntime executables (which compile verification sources too) are left as they are.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/Core/tests/NoErrorDialogs.cpp")
    get_property(ENGINE_ALL_TARGETS DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)

    foreach(ENGINE_TEST_TARGET IN LISTS ENGINE_ALL_TARGETS)
        get_target_property(ENGINE_TEST_TYPE ${ENGINE_TEST_TARGET} TYPE)
        get_target_property(ENGINE_TEST_SOURCES ${ENGINE_TEST_TARGET} SOURCES)

        if(ENGINE_TEST_TYPE STREQUAL "EXECUTABLE" AND NOT ENGINE_TEST_TARGET MATCHES "^(Engine|EngineRuntime)$" AND
            ENGINE_TEST_SOURCES MATCHES "(^|;)[^;]*/tests/[^;]*")
            target_sources(${ENGINE_TEST_TARGET} PRIVATE src/Core/tests/NoErrorDialogs.cpp)
        endif()
    endforeach()
endif()

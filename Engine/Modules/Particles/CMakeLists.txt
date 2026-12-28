cmake_minimum_required(VERSION 3.20)

project(Particles LANGUAGES CXX)

add_library(Particles OBJECT
    Include/Components/Rendering/Particles.h
    Include/Components/Rendering/ParticleRenderer.h
    Source/Particles.cpp
    Source/ParticleChannels.cpp
    Source/ParticleValue.cpp
    Source/ParticleProcessor/ParticleProcessorRegistry.cpp
    Source/ParticleProcessor/ParticleProcessorContext.cpp
    Source/ParticleParameterAccess.cpp
    Source/ParticleStack/ParticleStackDocument.cpp
    Source/ParticleStack/ParticleStackValidation.cpp
    Source/ParticleStack/ParticleStackCompiler.cpp
    Source/ParticleStack/ParticleStackBinary.cpp
    Source/ParticleTrailStore.cpp
    Source/ParticleRuntime.cpp
    Source/Processors/ParticleBuiltInProcessors.cpp
    Source/Processors/ParticlePropertyProcessor.cpp
    Source/Processors/ParticleAccelerationProcessor.cpp
    Source/Processors/ParticleAnchorPlace.cpp
    Source/Processors/ParticleAttractProcessor.cpp
    Source/Processors/ParticleDragProcessor.cpp
    Source/Processors/ParticleLimitSpeedProcessor.cpp
    Source/Processors/ParticleNoiseProcessor.cpp
    Source/Processors/ParticleCollisionProcessor.cpp
    Source/Processors/ParticleLightProcessor.cpp
    Source/Processors/ParticleShapeProcessor.cpp
    Source/Processors/ParticleVelocityConeProcessor.cpp
    Source/Processors/ParticleOrbitProcessor.cpp
    Source/Processors/ParticleEmitRateProcessor.cpp
    Source/Processors/ParticleEmitBurstProcessor.cpp
    Source/Processors/ParticleEventProcessor.cpp
    Source/Processors/ParticleTrailProcessor.cpp
)

target_compile_features(Particles PUBLIC cxx_std_20)

target_include_directories(Particles
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/Include
        # Rendering/RenderLayerMask.h (header-only, Types only): ParticleRenderer's layers.
        ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source
        ${CMAKE_SOURCE_DIR}/Engine/Include
)

target_link_libraries(Particles
    PUBLIC
        AssetCore
        ECS
        Mathematics
        Types
    PRIVATE
        Noise
)

# JSON conversion is used by scene ingestion and editor authoring, not simulation.
add_library(ParticlesAuthoring OBJECT
    Source/ParticleStack/ParticleStackAuthoring.cpp
    Include/Particles/ParticleStack/ParticleStackAuthoring.h
)
target_compile_features(ParticlesAuthoring PUBLIC cxx_std_20)
target_link_libraries(ParticlesAuthoring PUBLIC Particles Serialization)

# The particle stack and Particle Sheet assets and their parsers. Engine supplies the asset and parser
# interfaces and the generated Core/EngineVersion.h.
add_library(ParticlesAssets OBJECT
    Source/Assets/ParticleStackAsset.cpp
    Source/Assets/ParticleStackParser.cpp
    Source/Assets/ParticleSheet/ParticleSheetAsset.cpp
    Source/Assets/ParticleSheet/ParticleSheetAuthoring.cpp
    Source/Assets/ParticleSheet/ParticleSheetDetection.cpp
    Source/Assets/ParticleSheet/ParticleSheetParser.cpp
    Include/Particles/Assets/ParticleStackAsset.h
    Include/Particles/Assets/ParticleStackParser.h
    Include/Particles/Assets/ParticleSheet/ParticleSheetAsset.h
    Include/Particles/Assets/ParticleSheet/ParticleSheetAuthoring.h
    Include/Particles/Assets/ParticleSheet/ParticleSheetDetection.h
    Include/Particles/Assets/ParticleSheet/ParticleSheetDocument.h
    Include/Particles/Assets/ParticleSheet/ParticleSheetParser.h
)
target_compile_features(ParticlesAssets PUBLIC cxx_std_20)
target_include_directories(ParticlesAssets
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/Include
    PRIVATE
        $<TARGET_PROPERTY:Engine,INTERFACE_INCLUDE_DIRECTORIES>
)
target_link_libraries(ParticlesAssets PUBLIC ParticlesAuthoring AssetCore)

# ECS scheduling + physics sweep stay module-owned but separate from the
# headless runtime/stack library so ParticleRuntimeTests stay Engine-free.
add_library(ParticlesSystems OBJECT
    Source/ParticleWorkSplit.h
    Source/Systems/ParticleEmitterJobs.cpp
    Source/Systems/ParticleEmitterJobs.h
    Source/Systems/ParticleSimulationSystem.cpp
    Include/Particles/Systems/ParticleSimulationSystem.h
)
target_compile_features(ParticlesSystems PUBLIC cxx_std_20)
target_include_directories(ParticlesSystems
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/Include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source
        $<TARGET_PROPERTY:Engine,INTERFACE_INCLUDE_DIRECTORIES>
)
target_link_libraries(ParticlesSystems
    PUBLIC
        Particles
    PRIVATE
        ParticlesAssets
        PhysicsECS
)

# Extraction + materials. Like Ocean: PUBLIC Particles, do NOT link Engine
# (SHARED cycle). Reach Engine headers via INTERFACE include directories.
add_library(ParticlesRendering OBJECT
    Source/ParticleWorkSplit.h
    Source/Rendering/ParticleDraw/ParticleDrawBuild.cpp
    Source/Rendering/ParticleDraw/ParticleDrawBuild.h
    Source/Rendering/ParticleDraw/ParticleDrawClasses.cpp
    Source/Rendering/ParticleDraw/ParticleDrawClasses.h
    Source/Rendering/ParticleDraw/ParticleDrawSort.cpp
    Source/Rendering/ParticleDraw/ParticleRecords.cpp
    Source/Rendering/ParticleDraw/ParticleRecords.h
    Source/Rendering/ParticleExtraction.cpp
    Source/Rendering/ParticleMaterials.cpp
    Source/Rendering/ParticleRunRegroup.cpp
    Source/Rendering/ParticleRunRegroup.h
    Include/Particles/Rendering/ParticleDrawSort.h
    Include/Particles/Rendering/ParticleExtraction.h
    Include/Particles/Rendering/ParticleMaterials.h
    Include/Particles/Rendering/ParticleRenderData.h
)
target_compile_features(ParticlesRendering PUBLIC cxx_std_20)
target_include_directories(ParticlesRendering
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/Include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source
        $<TARGET_PROPERTY:Engine,INTERFACE_INCLUDE_DIRECTORIES>
)
target_link_libraries(ParticlesRendering
    PUBLIC
        Particles
    PRIVATE
        PhysicsECS
        GPUFogParticles
)

if(MSVC)
    target_compile_options(Particles PRIVATE /W4)
    target_compile_options(ParticlesAuthoring PRIVATE /W4)
    target_compile_options(ParticlesAssets PRIVATE /W4)
    target_compile_options(ParticlesSystems PRIVATE /W4)
    target_compile_options(ParticlesRendering PRIVATE /W4)
else()
    target_compile_options(Particles PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(ParticlesAuthoring PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(ParticlesAssets PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(ParticlesSystems PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(ParticlesRendering PRIVATE -Wall -Wextra -Wpedantic)
endif()

message(STATUS "Particles: Configured as object module (Particles / ParticlesAuthoring / ParticlesAssets / ParticlesSystems / ParticlesRendering)")

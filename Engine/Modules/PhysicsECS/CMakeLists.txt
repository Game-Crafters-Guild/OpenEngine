cmake_minimum_required(VERSION 3.20)

project(PhysicsECS LANGUAGES CXX)

add_library(PhysicsECS OBJECT
    Source/PhysicsComponentInstantiations.cpp
    Source/PhysicsECSModule.cpp
    Source/PhysicsEntityEventCallbacks.cpp
    Source/PhysicsScriptApi.cpp
    Source/PhysicsWorldService.cpp
    Source/ProceduralMeshColliders.cpp
    Source/HeightFieldDataProvider.cpp
    Source/PendingGround.cpp
    Source/PhysicsWorldSettingsHelpers.cpp
    Source/Systems/PhysicsWorldBootstrapSystem.cpp
    Source/Systems/PhysicsEventsSystem.cpp
    Source/Systems/PhysicsInitSystem.cpp
    Source/Systems/CharacterControllerSystem.cpp
    Source/Systems/CharacterControllerWritebackSystem.cpp
    Source/Systems/GroundHold.cpp
    Source/Systems/KinematicParentPoses.cpp
    Source/Systems/OrdinaryAncestorPoses.cpp
    Source/Systems/PhysicsAwakeAndMovedBodies.cpp
    Source/Systems/PhysicsStepSystem.cpp
    Source/Systems/PhysicsPoseWriteback.cpp
    Source/Systems/PhysicsWritebackSystem.cpp
    Source/Systems/StepPoseWritebackSystem.cpp
    Source/Systems/PhysicsWorldHooks.cpp
    Source/Systems/RegisterPhysicsSystems.cpp
)

target_compile_features(PhysicsECS PUBLIC cxx_std_20)

target_include_directories(PhysicsECS
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/Include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source
)

# Core/CpuProfiler.h gates ScopedCpuProfile's layout on GE_ENABLE_CPU_PROFILING and defaults it to 1 when
# undefined. PhysicsECS cannot link Engine (it is part of it), so it replays Engine's INTERFACE definitions,
# as Scene and MeshPicking do.
target_compile_definitions(PhysicsECS PRIVATE
    $<TARGET_PROPERTY:Engine,INTERFACE_COMPILE_DEFINITIONS>
)

target_link_libraries(PhysicsECS
    PUBLIC
        Physics
        GenerationalVector
        ECS
        ECSComponents
        Types
        Mathematics
        Logger
    PRIVATE
        JobSystem
)

if(BUILD_TESTING AND NOT EMSCRIPTEN)
    # Headless Release micro-benchmark for writeback and kinematic stepping; built on request, not run as a test.
    add_executable(PhysicsWritebackBenchmark EXCLUDE_FROM_ALL Benchmarks/PhysicsWritebackBenchmark.cpp)
    target_link_libraries(PhysicsWritebackBenchmark PRIVATE Engine)
    ge_set_output_tests(PhysicsWritebackBenchmark)
    ge_stage_runtime_dependencies(PhysicsWritebackBenchmark)
    add_dependencies(PhysicsWritebackBenchmark BuildCommit)
    target_include_directories(PhysicsWritebackBenchmark PRIVATE "${GE_BUILD_COMMIT_INCLUDE_DIR}")
    target_compile_definitions(PhysicsWritebackBenchmark PRIVATE GE_BUILD_CONFIG="$<CONFIG>")
endif()

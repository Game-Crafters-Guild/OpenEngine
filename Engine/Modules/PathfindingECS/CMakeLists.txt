cmake_minimum_required(VERSION 3.20)

project(PathfindingECS LANGUAGES CXX)

add_library(PathfindingECS OBJECT
    Source/Navigation.cpp
    Source/NavigationAgentRequests.cpp
    Source/NavigationBakedData.cpp
    Source/NavigationComponentInstantiations.cpp
    Source/NavigationGridBake.cpp
    Source/NavigationMeshBake.cpp
    Source/NavigationService.cpp
    Source/NavigationSourceCollector.cpp
    Source/NavigationSurfaceRuntime.cpp
    Source/Systems/NavigationSurfaceSystem.cpp
    Source/Systems/NavigationPathfindingSystem.cpp
    Source/Systems/NavigationMovementSystem.cpp
    Source/Systems/Navigation/NavigationAgentReservations.cpp
    Source/Systems/Navigation/NavigationCrowdMembership.cpp
    Source/Systems/Navigation/NavigationMakeWay.cpp
    Source/Systems/Navigation/NavigationMakeWaySearch.cpp
    Source/Systems/Navigation/NavigationMeshMakeWay.cpp
    Source/Systems/Navigation/NavigationPassiveMembers.cpp
    Source/Systems/Navigation/NavigationStandingMakeWay.cpp
    Source/Systems/Navigation/NavigationPoseBlendSystem.cpp
    Source/Systems/Navigation/NavigationStepPosition.cpp
    Source/Systems/NavigationDebugSystem.cpp
    Source/Systems/RegisterPathfindingSystems.cpp
    Source/Systems/NavigationWorldHooks.cpp
    Source/Scene/NavigationSceneSchemas.cpp
)

target_compile_features(PathfindingECS PUBLIC cxx_std_20)

target_include_directories(PathfindingECS
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/Include
        # NavigationSurfaceSystem.h includes Assets/FileWatchingService.h, which
        # includes FileWatcher/FileWatcher.h. Headers only: the FileWatcher
        # objects reach the binary through the Engine module splice.
        $<TARGET_PROPERTY:FileWatcher,INTERFACE_INCLUDE_DIRECTORIES>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source
        # The bake waits for the spline recipes (SplineRecipesScriptApi.h). Headers only: the
        # SplineRecipes objects reach the binary through the Engine module splice.
        $<TARGET_PROPERTY:SplineRecipes,INTERFACE_INCLUDE_DIRECTORIES>
)

target_link_libraries(PathfindingECS
    PUBLIC
        Pathfinding
        ECS
        ECSComponents
        Types
        Mathematics
        Logger
    PRIVATE
        # Engine intentionally NOT listed: Engine is now SHARED (Phase 1) and
        # PRIVATE-links PathfindingECS itself. A direct PathfindingECS -> Engine
        # link would create a SHARED↔STATIC cycle, which CMake forbids. Engine's
        # symbols get resolved when Engine.dll links PathfindingECS.lib. The
        # Engine/Include headers the sources use arrive through ECSComponents.
        # AssetManager.h includes Events/Event.h (header-only).
        Events
        PhysicsECS
        # The surface bake reads the terrain's height (SurfaceHeightQuery).
        TerrainECS
        JobSystem
        # A tile's copy of the static geometry remaps in the job thread's scratch (Memory/ScratchScope.h).
        Memory
)

# Tests
if(BUILD_TESTING)
    find_package(GTest REQUIRED)
    add_executable(PathfindingECSTests
        Tests/NavigationAgentTests.cpp
        Tests/NavigationAgentCopyTests.cpp
        Tests/NavigationAgentStepTests.cpp
        Tests/NavigationArrivalTests.cpp
        Tests/NavigationServiceTests.cpp
        Tests/NavSystemIntegrationTests.cpp
        Tests/NavigationComprehensiveTests.cpp
        Tests/NavigationRepathingTests.cpp
        Tests/NavigationSolveBudgetTests.cpp
        Tests/NavigationParallelSolveTests.cpp
        Tests/NavigationInitialOccupancyTests.cpp
        Tests/NavigationOccupiedStartTests.cpp
        Tests/AssetSerializationTests.cpp
        Tests/PathfindingScheduleTests.cpp
        Tests/NavigationSurfaceGatingTests.cpp
        Tests/NavigationSurfaceOwnershipTests.cpp
        Tests/NavigationSurfaceTests.cpp
        Tests/NavigationTileGeometryTests.cpp
        Tests/NavigationSurfacePagedTerrainTests.cpp
        Tests/NavigationSurfaceBakedDataTests.cpp
        Tests/NavigationSurfaceDirtyTileTests.cpp
        Tests/NavigationGridJobTests.cpp
        Tests/NavigationTerrainLatticeTests.cpp
        Tests/NavigationPassiveObstacleTests.cpp
        Tests/NavigationMeshMakeWayTests.cpp
        Tests/NavigationMeshHeldWayTests.cpp
        ${CMAKE_SOURCE_DIR}/Tests/EngineShutdownTestEnvironment.cpp
    )
    # Test files each declare anonymous-namespace constants (kDeltaTime,
    # kDefaultCellSize, ...) that collide across TUs when unity-merged.
    set_target_properties(PathfindingECSTests PROPERTIES UNITY_BUILD OFF)
    # Engine ONLY — PathfindingECS is an OBJECT module already spliced into
    # Engine.dll; linking it here as well would give the exe a second copy of
    # the module's file-scope state (issue #356, same disease as #340).
    # Headers propagate via Engine's re-exported INTERFACE, and Engine.dll
    # exports the GE_* hot-reload dispatcher, so no local stub compile is
    # needed either.
    target_link_libraries(PathfindingECSTests PRIVATE Engine GTest::gtest GTest::gtest_main)
    target_include_directories(PathfindingECSTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source # NavigationSourceCollector.h
        ${CMAKE_SOURCE_DIR}/Tests          # TestTempDir.h
        ${CMAKE_SOURCE_DIR}/Engine/Tests)  # EngineLogCapture.h
    ge_set_output_tests(PathfindingECSTests)
    ge_stage_runtime_dependencies(PathfindingECSTests)
    add_test(NAME PathfindingECSTests COMMAND PathfindingECSTests)

    # NavigationEngineBench: a play step of navigation in an ECS world (NavigationPathfindingSystem and
    # NavigationMovementSystem with the engine's crowd of 128 places) on the hill patch of NavigationBench. A Release
    # bench, built only by name; no ctest entry. It links Engine alone, as the suite above does.
    add_executable(NavigationEngineBench EXCLUDE_FROM_ALL Tests/NavigationEngineBench.cpp)
    target_link_libraries(NavigationEngineBench PRIVATE Engine GTest::gtest GTest::gtest_main)
    ge_set_output_tests(NavigationEngineBench)
    ge_stage_runtime_dependencies(NavigationEngineBench)
endif()

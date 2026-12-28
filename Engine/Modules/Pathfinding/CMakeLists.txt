cmake_minimum_required(VERSION 3.20)

project(Pathfinding LANGUAGES CXX)

add_library(Pathfinding OBJECT
    Source/PathBuffer.cpp
    Source/GridMap.cpp
    Source/GridRegions.cpp
    Source/AStarSolver.cpp
    Source/AStarSolverPool.cpp
    Source/HexGridHelpers.cpp
    Source/DetourNavMap.cpp
    Source/GroundDetail/NavGroundTriangles.cpp
    Source/GroundDetail/NavPolygonGroundDetail.cpp
    Source/GroundDetail/NavTileGroundDetail.cpp
    Source/NavSurfaceFile.cpp
    Source/CrowdBypassSearch.cpp
    Source/ObstacleAvoidance.cpp
    Source/NavigationWorld.cpp
    Source/PathSmoother.cpp
)

target_compile_features(Pathfinding PUBLIC cxx_std_20)

target_include_directories(Pathfinding
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/Include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source
)

# Core dependencies
target_link_libraries(Pathfinding
    PUBLIC
        Types
        Mathematics
        Logger
        JobSystem
        AssetCore
    PRIVATE
        FileSystem
)

# Recast/Detour via vcpkg. vcpkg manifest feature: `nav`.
# Auto-detect availability and gracefully degrade to A* / stub fallbacks if
# the user opted out of the `nav` feature in VCPKG_MANIFEST_FEATURES.
# Source files (DetourNavMap.cpp, ObstacleAvoidance.cpp) already guard their
# Recast/Detour usage with `#if GE_PATHFINDING_BACKEND_DETOUR`.
option(GE_PATHFINDING_BACKEND_DETOUR "Enable Recast/Detour backend for Pathfinding module" ON)
if(GE_PATHFINDING_BACKEND_DETOUR)
    find_package(RecastNavigation CONFIG QUIET)
    if(NOT RecastNavigation_FOUND)
        message(STATUS "Pathfinding: RecastNavigation not found (vcpkg manifest feature 'nav' disabled?) — using stub backend")
        set(GE_PATHFINDING_BACKEND_DETOUR OFF CACHE BOOL "Enable Recast/Detour backend for Pathfinding module" FORCE)
    endif()
endif()

if(GE_PATHFINDING_BACKEND_DETOUR)
    target_link_libraries(Pathfinding PRIVATE
        RecastNavigation::Recast
        RecastNavigation::Detour
        RecastNavigation::DetourCrowd
    )
    target_compile_definitions(Pathfinding PUBLIC GE_PATHFINDING_BACKEND_DETOUR=1)
else()
    target_compile_definitions(Pathfinding PUBLIC GE_PATHFINDING_BACKEND_DETOUR=0)
endif()

# Tests
if(BUILD_TESTING)
    find_package(GTest REQUIRED)
    add_executable(PathfindingTests
        Tests/PathBufferTests.cpp
        Tests/GridMapTests.cpp
        Tests/AStarSolverTests.cpp
        Tests/AStarSolverPoolTests.cpp
        Tests/HexGridHelpersTests.cpp
        Tests/NavigationWorldTests.cpp
        Tests/DetourNavMapTests.cpp
        Tests/DetourNavMapChartTests.cpp
        Tests/DetourNavMapGroundHeightTests.cpp
        Tests/CrowdBypassSearchTests.cpp
        Tests/NavSurfaceFileTests.cpp
        Tests/PathSmootherTests.cpp
    )
    # CMake contributes an OBJECT library's .obj files only for DIRECT link
    # dependencies, so Pathfinding's own PUBLIC OBJECT deps (and JobSystem's
    # Memory) must be named again here or their definitions never reach the exe.
    target_link_libraries(PathfindingTests PRIVATE
        Pathfinding
        Logger
        JobSystem
        Memory
        AssetCore
        FileSystemObjects
        GTest::gtest
        GTest::gtest_main
    )
    target_include_directories(PathfindingTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    # The chart tests hold raw Detour polygon references; the ground height tests bake a mesh; CrowdBypassSearch.h
    # includes Detour.
    if(GE_PATHFINDING_BACKEND_DETOUR)
        target_link_libraries(PathfindingTests PRIVATE RecastNavigation::Detour)
    else()
        set_source_files_properties(Tests/DetourNavMapChartTests.cpp Tests/DetourNavMapGroundHeightTests.cpp
            Tests/CrowdBypassSearchTests.cpp PROPERTIES HEADER_FILE_ONLY ON)
    endif()
    ge_set_output_tests(PathfindingTests)
    ge_stage_runtime_dependencies(PathfindingTests)
    add_test(NAME PathfindingTests COMMAND PathfindingTests)

    # NavigationBench: the crowd step and the tile bake on flat and on rolling ground. A Release bench, built only by
    # name; no ctest entry.
    if(GE_PATHFINDING_BACKEND_DETOUR)
        add_executable(NavigationBench EXCLUDE_FROM_ALL Tests/NavigationBench.cpp)
        target_link_libraries(NavigationBench PRIVATE
            Pathfinding
            Logger
            JobSystem
            Memory
            AssetCore
            FileSystemObjects
            RecastNavigation::Detour
            GTest::gtest
            GTest::gtest_main
        )
        ge_set_output_tests(NavigationBench)
        ge_stage_runtime_dependencies(NavigationBench)
    endif()
endif()

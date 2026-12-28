cmake_minimum_required(VERSION 3.20)

project(WindECS LANGUAGES CXX)

# Builds the Wind Volume field and exposes its script queries.
add_library(WindECS OBJECT
    Source/SceneWindSystem.cpp
    Source/WindComponentInstantiations.cpp
    Source/WindScriptApi.cpp
)

target_compile_features(WindECS PUBLIC cxx_std_20)

target_include_directories(WindECS
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/Include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source
)

target_link_libraries(WindECS
    PUBLIC
        Wind
        ECS
        Types
    PRIVATE
        # Engine is not listed: Engine.dll splices the WindECS objects (Engine/CMakeLists.txt).
        # ECSComponents gives the Engine/Include headers (Components/Transform.h, Core/Time.h).
        ECSComponents
        Logger
        # The planet frame reads the Terrain component (Components/Terrain/Terrain.h) of TerrainECS.
        TerrainECS
)

if(BUILD_TESTING)
    find_package(GTest REQUIRED)
    add_executable(WindECSTests
        Tests/SceneWindSceneTests.cpp
        Tests/SceneWindSystemTests.cpp
    )
    # Engine only: Wind and WindECS are OBJECT modules inside Engine.dll.
    target_include_directories(WindECSTests PRIVATE ${CMAKE_SOURCE_DIR}/Engine/Tests)
    target_link_libraries(WindECSTests PRIVATE Engine GTest::gtest GTest::gtest_main)
    set_target_properties(WindECSTests PROPERTIES FOLDER "Engine/Tests")
    ge_set_output_tests(WindECSTests)
    ge_stage_runtime_dependencies(WindECSTests)
    add_test(NAME WindECSTests COMMAND WindECSTests)
endif()

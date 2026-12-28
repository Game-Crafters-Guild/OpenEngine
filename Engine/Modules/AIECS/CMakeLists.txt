cmake_minimum_required(VERSION 3.20)

project(AIECS LANGUAGES CXX)

# The AI in a world: the agent components, the registry, the four AI systems and the engine's tasks.
add_library(AIECS OBJECT
    Source/AiComponentInstantiations.cpp
    Source/Assets/AiJsonFields.cpp
    Source/Assets/AiOptionSetData.cpp
    Source/Assets/AiStateTreeData.cpp
    Source/AiGroup/AiGroupKnowledge.cpp
    Source/AiGroup/AiGroupStore.cpp
    Source/Events/AiEventQueue.cpp
    Source/AiArgumentResolver.cpp
    Source/AiArguments.cpp
    Source/AiCells.cpp
    Source/AiProgramAccess.cpp
    Source/AiRegistry.cpp
    Source/AiScriptApi.cpp
    Source/AiScriptNames.cpp
    Source/AiScriptCommand/AiScriptCommandCalls.cpp
    Source/AiScriptTask/AiScriptArgumentBytes.cpp
    Source/AiScriptTask/AiScriptTaskBatch.cpp
    Source/AiTaskContext.cpp
    Source/AiTestWorld.cpp
    Source/Scene/AiAgentSceneSchema.cpp
    Source/Scene/AiCellsSceneSchema.cpp
    Source/Scene/AiEntityParametersSceneSchema.cpp
    Source/Scene/AiGroupSceneSchema.cpp
    Source/Scene/AiSceneText.cpp
    Source/Scene/AiStateTreeSceneSchema.cpp
    Source/StateTree/AiEntityParameterBinder.cpp
    Source/StateTree/Link/AiStateTreeLinker.cpp
    Source/StateTree/Save/AiStatePathRestorer.cpp
    Source/StateTree/AiStateTreeDecider.cpp
    Source/Systems/AiApplySystem.cpp
    Source/Systems/AiDecideSystem.cpp
    Source/Systems/AiKnowledgeSystem.cpp
    Source/Systems/AiTickSystem.cpp
    Source/Systems/AiWorldHooks.cpp
    Source/Tasks/AiMoveToTask.cpp
    Source/Tasks/AiWaitTask.cpp
)

target_compile_features(AIECS PUBLIC cxx_std_20)

target_include_directories(AIECS
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/Include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source
)

find_package(nlohmann_json CONFIG REQUIRED)

target_link_libraries(AIECS
    PUBLIC
        AI
        AssetCore
        ECS
        GenerationalVector
        Types
    PRIVATE
        nlohmann_json::nlohmann_json
        Serialization
        # Engine is not listed: Engine.dll splices the AIECS objects (Engine/CMakeLists.txt).
        # ECSComponents gives the Engine/Include headers (ECS/SystemScheduling.h).
        ECSComponents
        JobSystem
        Logger
        # The engine's MoveTo task orders a NavigationAgent.
        PathfindingECS
)

if(BUILD_TESTING)
    find_package(GTest REQUIRED)
    add_executable(AiEcsTests
        Tests/AiAgentLayoutTests.cpp
        Tests/AiArgumentReferenceTests.cpp
        Tests/AiArgumentTests.cpp
        Tests/AiCellsTests.cpp
        Tests/AiDecideTests.cpp
        Tests/AiDeterminismTests.cpp
        Tests/AiEventTests.cpp
        Tests/AiGroupTickTests.cpp
        Tests/AiKnowledgeTests.cpp
        Tests/AiModuleRegistrationTests.cpp
        Tests/AiMoveToTaskTests.cpp
        Tests/AiNestedProgramTests.cpp
        Tests/AiOptionSetAssetTests.cpp
        Tests/AiOptionSetReloadTests.cpp
        Tests/AiRegistryTests.cpp
        Tests/AiSaveTests.cpp
        Tests/AiSceneProgramTests.cpp
        Tests/AiScheduleTests.cpp
        Tests/AiScriptApiTests.cpp
        Tests/AiScriptArgumentTests.cpp
        Tests/AiScriptCommandTests.cpp
        Tests/AiScriptNamesTests.cpp
        Tests/AiScriptTaskTests.cpp
        Tests/AiSignalTests.cpp
        Tests/AiStateTreeAssetTests.cpp
        Tests/AiStateTreeBindingTests.cpp
        Tests/AiStateTreeReloadTests.cpp
        Tests/AiStateTreeSaveTests.cpp
        Tests/AiTaskMemoryTests.cpp
        Tests/AiTraceTests.cpp
        Tests/AiWaitTaskTests.cpp
    )
    # Engine only: AIECS and AI are OBJECT modules inside Engine.dll; a second link would give
    # the executable a second AiRegistry.
    target_link_libraries(AiEcsTests PRIVATE Engine GTest::gtest GTest::gtest_main)
    target_include_directories(AiEcsTests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/Source # AiScriptTask/AiScriptTaskBatch.h
        ${CMAKE_SOURCE_DIR}/Engine/Tests  # EngineLogCapture.h
        ${CMAKE_SOURCE_DIR}/Engine/Source # Engine/AI/AiProgramLoader.h
        ${CMAKE_SOURCE_DIR}/Engine/Modules/PathfindingECS/Tests # NavigationTestSurfaces.h
        ${CMAKE_SOURCE_DIR}/Tests)        # TestTempDir.h
    ge_set_output_tests(AiEcsTests)
    ge_stage_runtime_dependencies(AiEcsTests)
    add_test(NAME AiEcsTests COMMAND AiEcsTests)

    # Release timings of the decision loop; built on request, not run as a test.
    add_executable(AiTickBenchmark EXCLUDE_FROM_ALL Benchmarks/AiTickBenchmark.cpp)
    target_link_libraries(AiTickBenchmark PRIVATE Engine)
    ge_set_output_tests(AiTickBenchmark)
    ge_stage_runtime_dependencies(AiTickBenchmark)
    # The managed twin of the twin input rows (--arm managed), with the scripting assemblies and GameEngine.Native that
    # it registers through, beside the benchmark, which loads it from its own folder. The stamp skips an unchanged build.
    if(ENABLE_SCRIPTING AND DOTNET_EXECUTABLE)
        set(_ge_twin_dir "${CMAKE_CURRENT_SOURCE_DIR}/Benchmarks/ManagedTwin")
        set(_ge_twin_config "$<CONFIG>")
        set(_ge_twin_stamp "${CMAKE_CURRENT_BINARY_DIR}/AiBenchmarkTwin.$<CONFIG>.stamp")
        file(GLOB _ge_twin_sources CONFIGURE_DEPENDS "${_ge_twin_dir}/*.cs" "${_ge_twin_dir}/*.csproj")
        ge_track_file_list(_ge_twin_sources ai-benchmark-twin)
        add_custom_command(
            OUTPUT "${_ge_twin_stamp}"
            COMMAND ${CMAKE_COMMAND} -E env --unset=TargetName --unset=Platform
                "${DOTNET_EXECUTABLE}" build "${_ge_twin_dir}/AiBenchmarkTwin.csproj" -c "${_ge_twin_config}"
            COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different "${_ge_twin_dir}/bin/${_ge_twin_config}"
                "$<TARGET_FILE_DIR:AiTickBenchmark>"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:GameEngine.Native> "$<TARGET_FILE_DIR:AiTickBenchmark>"
            COMMAND ${CMAKE_COMMAND} -E touch "${_ge_twin_stamp}"
            DEPENDS ${_ge_twin_sources} "${CMAKE_BINARY_DIR}/_managed_stamps/ScriptingAbiAssembly.$<CONFIG>.stamp"
                GameEngine.Native
            COMMENT "Building the managed twin of AiTickBenchmark (AiBenchmarkTwin.dll)"
            VERBATIM)
        add_custom_target(AiBenchmarkTwinAssembly DEPENDS "${_ge_twin_stamp}")
        set_target_properties(AiBenchmarkTwinAssembly PROPERTIES FOLDER "Benchmarks")
        # The twin's build visits Scripting.ABI's projects again; ScriptingAbiAssembly builds them first (CS2012).
        add_dependencies(AiBenchmarkTwinAssembly ScriptingAbiAssembly GameEngine.Native)
        add_dependencies(AiTickBenchmark AiBenchmarkTwinAssembly)
    endif()
endif()

# ForestBench: StageForestBench (and StageForestBench400k) generate the forest content into
# FOREST_BENCH_STAGED_ROOT with the same bytes on every platform; ForestBenchTests pins them.
# README.md has the steps, the scenes and the poses.

set(FOREST_BENCH_STAGED_ROOT "${CMAKE_CURRENT_BINARY_DIR}/Project")

find_package(nlohmann_json CONFIG REQUIRED)

add_library(ForestBenchContent STATIC
    Generator/BenchFiles.cpp
    Generator/BenchMesh.cpp
    Generator/ForestBenchContent.cpp
    Generator/ForestLayout.cpp
    Generator/GlbWriter.cpp
    Generator/PropContent.cpp
    Generator/PropLayout.cpp
    Generator/PropModels.cpp
    Generator/TreeLevel.cpp
    Generator/TreeTextures.cpp)
target_compile_features(ForestBenchContent PUBLIC cxx_std_20)
target_include_directories(ForestBenchContent PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/Generator)
# GltfTestFiles.h: the GLB container the engine tests write.
target_include_directories(ForestBenchContent PRIVATE ${CMAKE_SOURCE_DIR}/Engine/Tests)
target_link_libraries(ForestBenchContent PUBLIC Engine PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(ForestBenchContent PROPERTIES FOLDER "Tests/Scenes")

add_executable(ForestBenchGenerate Generator/ForestBenchGenerateMain.cpp)
target_link_libraries(ForestBenchGenerate PRIVATE ForestBenchContent)
set_target_properties(ForestBenchGenerate PROPERTIES FOLDER "Tests/Scenes")
ge_set_output_tools(ForestBenchGenerate)
ge_stage_runtime_dependencies(ForestBenchGenerate)

# The default scenes are generated again only when the generator or the poses change.
set(_forest_bench_stamp "${CMAKE_CURRENT_BINARY_DIR}/ForestBench.staged")
add_custom_command(OUTPUT "${_forest_bench_stamp}"
    COMMAND ForestBenchGenerate "${FOREST_BENCH_STAGED_ROOT}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/Poses.json" "${CMAKE_CURRENT_SOURCE_DIR}/README.md"
            "${FOREST_BENCH_STAGED_ROOT}"
    COMMAND ${CMAKE_COMMAND} -E touch "${_forest_bench_stamp}"
    DEPENDS ForestBenchGenerate "${CMAKE_CURRENT_SOURCE_DIR}/Poses.json" "${CMAKE_CURRENT_SOURCE_DIR}/README.md"
    COMMENT "Generating the ForestBench project in ${FOREST_BENCH_STAGED_ROOT}"
    VERBATIM)
add_custom_target(StageForestBench DEPENDS "${_forest_bench_stamp}")
set_target_properties(StageForestBench PROPERTIES FOLDER "Tests/Scenes")

add_custom_target(StageForestBench400k
    COMMAND ForestBenchGenerate "${FOREST_BENCH_STAGED_ROOT}" --largest
    COMMENT "Generating the 400,000 tree ForestBench scene in ${FOREST_BENCH_STAGED_ROOT}"
    VERBATIM)
add_dependencies(StageForestBench400k StageForestBench)
set_target_properties(StageForestBench400k PROPERTIES FOLDER "Tests/Scenes")

find_package(GTest REQUIRED)
add_executable(ForestBenchTests Tests/ForestBenchTests.cpp)
target_include_directories(ForestBenchTests PRIVATE ${CMAKE_SOURCE_DIR}/Tests ${CMAKE_SOURCE_DIR}/Engine/Tests)
target_link_libraries(ForestBenchTests PRIVATE ForestBenchContent nlohmann_json::nlohmann_json GTest::gtest GTest::gtest_main)
set_target_properties(ForestBenchTests PROPERTIES FOLDER "Tests/Scenes")
ge_set_output_tests(ForestBenchTests)
ge_stage_runtime_dependencies(ForestBenchTests)
ge_stage_test_asset(ForestBenchTests "${CMAKE_CURRENT_SOURCE_DIR}/Poses.json" "Fixtures/ForestBench/Poses.json")
add_test(NAME ForestBenchTests COMMAND $<TARGET_FILE:ForestBenchTests>)

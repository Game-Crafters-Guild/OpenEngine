# AnimationBench: StageAnimationBench generates the crowd scenes of the animation design's bench cells into
# ANIMATION_BENCH_STAGED_ROOT; AnimationUnitCostBench prints the unit costs. README.md has the cells and the steps.

set(ANIMATION_BENCH_STAGED_ROOT "${CMAKE_CURRENT_BINARY_DIR}/Project")
set(_animation_bench_profile "${CMAKE_SOURCE_DIR}/Engine/Assets/SkeletonProfiles/HumanoidStandard.profile.json")

find_package(nlohmann_json CONFIG REQUIRED)
find_package(GTest REQUIRED)

add_library(AnimationBenchContent STATIC Generator/AnimationBenchContent.cpp)
target_compile_features(AnimationBenchContent PUBLIC cxx_std_20)
target_include_directories(AnimationBenchContent PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/Generator)
# The generator uses the FBX fixture writers without the mesh assertion helpers.
target_include_directories(AnimationBenchContent PRIVATE ${CMAKE_SOURCE_DIR}/Engine/Tests)
target_link_libraries(AnimationBenchContent PUBLIC ForestBenchContent Engine
    PRIVATE nlohmann_json::nlohmann_json)
set_target_properties(AnimationBenchContent PROPERTIES FOLDER "Tests/Scenes")

add_executable(AnimationBenchGenerate Generator/AnimationBenchGenerateMain.cpp)
target_link_libraries(AnimationBenchGenerate PRIVATE AnimationBenchContent)
set_target_properties(AnimationBenchGenerate PROPERTIES FOLDER "Tests/Scenes")
ge_set_output_tools(AnimationBenchGenerate)
ge_stage_runtime_dependencies(AnimationBenchGenerate)

# The scenes are generated again only when the generator or the README changes.
set(_animation_bench_stamp "${CMAKE_CURRENT_BINARY_DIR}/AnimationBench.staged")
add_custom_command(OUTPUT "${_animation_bench_stamp}"
    COMMAND AnimationBenchGenerate "${ANIMATION_BENCH_STAGED_ROOT}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/README.md" "${ANIMATION_BENCH_STAGED_ROOT}"
    COMMAND ${CMAKE_COMMAND} -E touch "${_animation_bench_stamp}"
    DEPENDS AnimationBenchGenerate "${CMAKE_CURRENT_SOURCE_DIR}/README.md"
    COMMENT "Generating the AnimationBench project in ${ANIMATION_BENCH_STAGED_ROOT}"
    VERBATIM)
add_custom_target(StageAnimationBench DEPENDS "${_animation_bench_stamp}")
set_target_properties(StageAnimationBench PROPERTIES FOLDER "Tests/Scenes")

# Each line names the build commit (BuildInfo/BuildCommit.h) and the configuration. A model's load reads the humanoid
# profile from the editor assets staged beside the executable.
add_executable(AnimationUnitCostBench Bench/AnimationUnitCostBench.cpp)
target_include_directories(AnimationUnitCostBench PRIVATE ${CMAKE_SOURCE_DIR}/Engine/Tests ${CMAKE_SOURCE_DIR}/Tests
    "${GE_BUILD_COMMIT_INCLUDE_DIR}")
target_link_libraries(AnimationUnitCostBench PRIVATE AnimationBenchContent)
target_compile_definitions(AnimationUnitCostBench PRIVATE GE_BUILD_CONFIG="$<CONFIG>")
add_dependencies(AnimationUnitCostBench BuildCommit)
set_target_properties(AnimationUnitCostBench PROPERTIES FOLDER "Tests/Scenes")
ge_set_output_tests(AnimationUnitCostBench)
ge_stage_runtime_dependencies(AnimationUnitCostBench)
ge_stage_test_asset(AnimationUnitCostBench "${_animation_bench_profile}"
    "Fixtures/AnimationBench/EditorAssets/SkeletonProfiles/HumanoidStandard.profile.json")

add_executable(AnimationBenchTests Tests/AnimationBenchTests.cpp)
target_include_directories(AnimationBenchTests PRIVATE ${CMAKE_SOURCE_DIR}/Tests)
target_link_libraries(AnimationBenchTests PRIVATE AnimationBenchContent nlohmann_json::nlohmann_json GTest::gtest
    GTest::gtest_main)
set_target_properties(AnimationBenchTests PROPERTIES FOLDER "Tests/Scenes")
ge_set_output_tests(AnimationBenchTests)
ge_stage_runtime_dependencies(AnimationBenchTests)
add_test(NAME AnimationBenchTests COMMAND $<TARGET_FILE:AnimationBenchTests>)
set_tests_properties(AnimationBenchTests PROPERTIES LABELS "Animation")
